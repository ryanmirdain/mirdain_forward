//! Connects Mirdain for the organization's printers this computer can reach (LinkService.cpp):
//! lists the organization's printers and keeps a printer link for each one added from the web
//! slicer (its connection in overrides.mirdain_connection). It lists them again whenever Mirdain
//! says a printer was added, edited or removed (printers:changed on the organization socket),
//! after that socket reconnects, and every 5 minutes besides: new printers get a link, as do a
//! changed connection and a link that ended, and removed ones are dropped. It checks this
//! computer's network every 30 seconds, and when it changed, gives every printer a new link at once.

use crate::account::Account;
use crate::console::Console;
use crate::json::{now_ms, J};
use crate::printer_link::{self, LinkContext, LinkHandle};
use crate::status_channel::StatusChannel;
use crate::{info, warn};
use serde_json::{json, Value};
use std::collections::{BTreeMap, BTreeSet};
use std::sync::Arc;
use std::time::Duration;
use tokio::sync::mpsc::{unbounded_channel, UnboundedSender};
use tokio::time::{interval_at, Instant};

// The network is checked this often; every few checks the printers are listed again, which
// retries those that ended.
const CHECK_MS: i64 = 30000;
const CHECKS_PER_LISTING: i64 = 10;

pub enum ServiceEvent {
    /// A printer link's state or detail changed.
    LinkChanged,
    /// Mirdain said a printer was added, edited or removed.
    PrintersChanged(Value),
    /// The organization socket signed in, the first time included.
    OrganizationConnected,
    /// The organization's printers, as /printers answered.
    Listed(u16, Value),
}

/// Where Link tells Forward, and the console, what it's doing.
pub struct Outputs {
    pub channel: StatusChannel,
    pub console: Option<Arc<Console>>,
}

impl Outputs {
    fn printers(&self, printers: &Value, error: &str) {
        self.channel.send(printers, error);
        if let Some(console) = &self.console {
            console.set_printers(printers, error);
        }
    }

    pub fn task(&self, event: &Value) {
        self.channel.send_task(event);
        if let Some(console) = &self.console {
            console.task(event);
        }
    }

    fn printers_changed(&self) {
        self.channel.send_printers_changed();
    }
}

/// This computer's IPv4 addresses on each interface that's up, which change when it joins another
/// network. IPv6 is left out: its temporary addresses rotate on their own.
fn network_addresses() -> String {
    let mut addresses: Vec<String> = if_addrs::get_if_addrs()
        .unwrap_or_default()
        .into_iter()
        .filter(|interface| !interface.is_loopback() && interface.is_oper_up())
        .filter_map(|interface| match &interface.addr {
            if_addrs::IfAddr::V4(v4) => {
                Some(format!("{} {}/{}", interface.name, v4.ip, u32::from(v4.netmask).count_ones()))
            }
            _ => None,
        })
        .collect();
    addresses.sort();
    addresses.join(", ")
}

struct Service {
    account: Arc<Account>,
    organization: i64,
    context: Arc<LinkContext>,
    events: UnboundedSender<ServiceEvent>,
    outputs: Arc<Outputs>,
    // network_addresses() at the last check.
    addresses: String,
    // When the printers are next listed, in ms since the epoch.
    next_listing_at: i64,
    links: BTreeMap<String, LinkHandle>,
    // The printers' names, by ID, from the latest listing.
    names: BTreeMap<String, String>,
    reported: Value,
    // The first list always goes out, even an empty one.
    has_reported: bool,
    last_list_error: String,
    reported_error: String,
}

pub async fn run(account: Arc<Account>, api_url: String, organization: i64, outputs: Arc<Outputs>) {
    let (events, mut received) = unbounded_channel();
    let context = Arc::new(LinkContext {
        account: account.clone(),
        socket_url: crate::ws::socket_url(&api_url, "/api/v1/mirdain/ws"),
        service: events.clone(),
        outputs: outputs.clone(),
    });
    let _organization_socket = crate::org_socket::start(account.clone(), &api_url, organization, events.clone());
    let mut service = Service {
        account,
        organization,
        context,
        events,
        outputs,
        addresses: network_addresses(),
        next_listing_at: 0,
        links: BTreeMap::new(),
        names: BTreeMap::new(),
        reported: Value::Null,
        has_reported: false,
        last_list_error: String::new(),
        reported_error: String::new(),
    };
    service.refresh();
    service.schedule_listing();
    let period = Duration::from_millis(CHECK_MS as u64);
    let mut check = interval_at(Instant::now() + period, period);
    loop {
        tokio::select! {
            _ = check.tick() => service.check(),
            event = received.recv() => service.handle(event.expect("service events")).await,
        }
    }
}

impl Service {
    fn check(&mut self) {
        let current = network_addresses();
        // After a network change, printers that were out of reach may answer and connected ones
        // may have gone silent, so every printer starts again.
        if current != self.addresses {
            info!("Network changed to {current} - reconnecting every printer");
            self.addresses = current;
            let listings: Vec<Value> = self.links.values().map(|link| link.listing.clone()).collect();
            for listing in listings {
                self.spawn(listing);
            }
            self.schedule_listing();
        } else if now_ms() >= self.next_listing_at {
            self.refresh();
            self.schedule_listing();
        }
    }

    async fn handle(&mut self, event: ServiceEvent) {
        match event {
            ServiceEvent::LinkChanged => self.report(),
            ServiceEvent::PrintersChanged(message) => {
                info!("Printer {} {}", message.at("printer_id").text(), message.at("change").text());
                self.refresh();
                self.outputs.printers_changed();
            }
            // Changes made while the socket was away were missed.
            ServiceEvent::OrganizationConnected => {
                self.refresh();
                self.outputs.printers_changed();
            }
            ServiceEvent::Listed(status, body) => self.listed(status, body).await,
        }
    }

    /// Every printer Link handles and its state, as the status socket's printers list.
    fn printers(&self) -> Value {
        Value::Array(
            self.links
                .iter()
                .map(|(id, link)| {
                    let (state, detail, ended) = link.state();
                    let mut printer = json!({
                        "id": id,
                        "name": self.names.get(id).cloned().unwrap_or_default(),
                        "state": state,
                        "detail": detail,
                    });
                    if ended {
                        printer["retry_at"] = json!(self.next_listing_at);
                    }
                    printer
                })
                .collect(),
        )
    }

    fn report(&mut self) {
        let next = self.printers();
        if self.has_reported && next == self.reported && self.last_list_error == self.reported_error {
            return;
        }
        self.has_reported = true;
        self.reported = next;
        self.reported_error = self.last_list_error.clone();
        self.outputs.printers(&self.reported, &self.reported_error);
    }

    fn refresh(&self) {
        // A Link token lists its own organization's printers, the same way.
        let path = if self.account.uses_link_token() {
            "/api/v1/link/printers".to_string()
        } else {
            format!("/api/v1/client/organizations/{}/printers", self.organization)
        };
        let account = self.account.clone();
        let events = self.events.clone();
        tokio::spawn(async move {
            let (status, body) = account.request("GET", &path, None, true, &[]).await;
            let _ = events.send(ServiceEvent::Listed(status, body));
        });
    }

    async fn listed(&mut self, status: u16, body: Value) {
        // The Link token was revoked, or its creator left the organization.
        if status == 401 && self.account.uses_link_token() {
            self.account.sign_out().await;
            return;
        }
        if status != 200 {
            warn!("Couldn’t list the organization's printers: HTTP {status}");
            self.last_list_error = if status != 0 {
                format!("Mirdain answered HTTP {status}.")
            } else {
                "Couldn’t reach Mirdain.".to_string()
            };
            self.report();
            return;
        }
        self.last_list_error.clear();
        let mut listed = BTreeSet::new();
        for printer in body.items() {
            let connection = printer.at("overrides").at("mirdain_connection");
            // Paired devices connect themselves, and a printer without a connection has nothing to reach.
            if printer.at("base_printer_preset_id").is_null() || connection.is_empty_object() {
                continue;
            }
            let id = printer.at("id").text().to_string();
            listed.insert(id.clone());
            self.names.insert(id.clone(), printer.at("name").text().to_string());
            // A changed connection starts again from scratch.
            if let Some(link) = self.links.get(&id) {
                if !link.state().2 && link.connection() == connection {
                    continue;
                }
            }
            self.spawn(printer.clone());
        }
        let dropped: Vec<String> = self.links.keys().filter(|id| !listed.contains(*id)).cloned().collect();
        for id in dropped {
            info!("Dropping {id} - no longer in the organization");
            self.links.remove(&id);
        }
        self.names.retain(|id, _| listed.contains(id));
        self.report();
    }

    /// Starts a link for the printer, replacing any it had.
    fn spawn(&mut self, printer: Value) {
        let id = printer.at("id").text().to_string();
        // The old link stops before the new one starts.
        self.links.remove(&id);
        let link = printer_link::spawn(printer, self.context.clone());
        self.links.insert(id, link);
        self.report();
    }

    /// Lists the printers again 10 checks from now, and tells Forward when.
    fn schedule_listing(&mut self) {
        self.next_listing_at = now_ms() + CHECK_MS * CHECKS_PER_LISTING;
        // Before the first listing, Forward keeps showing that Link is looking for printers.
        if self.has_reported {
            self.report();
        }
    }
}
