//! Link's one connection to Mirdain for the organization (OrganizationSocket.cpp): the client
//! WebSocket at /api/v1/client/organizations/{id}/ws, signed in printers-only ("watch":
//! "printers"), so it never counts as someone viewing the organization. It forwards
//! printers:changed, and says when each sign-in succeeds, since messages sent while it was away
//! are lost. It pings to stay open and reconnects with a fresh token after it closes, or after
//! Mirdain stops answering its pings, as a socket left on a network this computer moved off does.

use crate::account::Account;
use crate::json::{compact, parse, J};
use crate::link_service::ServiceEvent;
use crate::printers::AbortOnDrop;
use crate::ws::{socket_url, Ws, WsEvent};
use crate::{info, warn};
use serde_json::{json, Value};
use std::sync::Arc;
use std::time::Duration;
use tokio::sync::mpsc::{unbounded_channel, UnboundedSender};
use tokio::time::{interval_at, sleep, sleep_until, Instant};

// The server closes a client socket that stays quiet for 70 seconds.
const PING: Duration = Duration::from_millis(15000);
// The server answers each ping with client:pong; a socket with no answer this long is dead.
const PONG_TIMEOUT: Duration = Duration::from_millis(10000);
const RECONNECT: Duration = Duration::from_millis(5000);
// After the server refuses the sign-in (the user lost access), Link waits longer before trying again.
const REJECTED_RECONNECT: Duration = Duration::from_millis(60000);

pub fn start(account: Arc<Account>, api_url: &str, organization: i64, service: UnboundedSender<ServiceEvent>) -> AbortOnDrop {
    let url = socket_url(api_url, &format!("/api/v1/client/organizations/{organization}/ws"));
    AbortOnDrop::spawn(run(account, url, service))
}

fn send(socket: &Ws, namespace: &str, message: Value) {
    socket.send_text(compact(&json!({"namespace": namespace, "message": message})));
}

async fn run(account: Arc<Account>, url: String, service: UnboundedSender<ServiceEvent>) {
    loop {
        let (events, mut received) = unbounded_channel();
        let socket = Ws::open(&url, move |event| {
            let _ = events.send(event);
        });
        let mut reconnect = RECONNECT;
        // Counts messages from Mirdain, so a ping can tell whether any came.
        let mut heard = 0u64;
        let mut ping: Option<tokio::time::Interval> = None;
        let mut pong_deadline: Option<(Instant, u64)> = None;
        let far = || Instant::now() + Duration::from_secs(86400 * 365);
        loop {
            tokio::select! {
                event = received.recv() => match event.expect("socket events") {
                    WsEvent::Connected => ping = Some(interval_at(Instant::now() + PING, PING)),
                    WsEvent::Text(text) => {
                        heard += 1;
                        let envelope = parse(text.as_bytes());
                        let namespace = envelope.at("namespace").text();
                        let message = envelope.at("message");
                        match namespace {
                            "client:welcome" => {
                                // A fresh token for each sign-in; Account refreshes it as needed.
                                let (token, _) = account.session().await;
                                if token.is_empty() {
                                    warn!("Organization socket has no Mirdain session; signed out or Mirdain is unreachable");
                                    socket.close();
                                } else {
                                    send(&socket, "client:auth", json!({"access_token": token, "watch": "printers"}));
                                }
                            }
                            "client:auth_success" => {
                                let _ = service.send(ServiceEvent::OrganizationConnected);
                            }
                            "client:auth_rejected" => {
                                warn!("Organization socket sign-in refused: {}", message.at("reason").text());
                                reconnect = REJECTED_RECONNECT;
                                socket.close();
                            }
                            "printers:changed" => {
                                let _ = service.send(ServiceEvent::PrintersChanged(message.clone()));
                            }
                            _ => {}
                        }
                    }
                    WsEvent::Error(error, connected) => {
                        warn!("Organization socket error: {error}");
                        // A socket that never opened reports no close.
                        if !connected {
                            break;
                        }
                    }
                    WsEvent::Closed(reason) => {
                        info!("Organization socket closed: {reason}");
                        break;
                    }
                },
                _ = async { ping.as_mut().unwrap().tick().await }, if ping.is_some() => {
                    send(&socket, "client:ping", json!({}));
                    pong_deadline = Some((Instant::now() + PONG_TIMEOUT, heard));
                }
                _ = sleep_until(pong_deadline.map(|(at, _)| at).unwrap_or_else(far)), if pong_deadline.is_some() => {
                    let (_, before) = pong_deadline.take().unwrap();
                    if heard == before {
                        warn!("Organization socket: Mirdain stopped answering; reconnecting");
                        break;
                    }
                }
            }
        }
        drop(socket);
        sleep(reconnect).await;
    }
}
