//! Mirdain's connection for one organization printer (PrinterLink.cpp), made with the user's
//! token, for one try: the service replaces a link that ends. It starts the printer's monitor and,
//! once the printer reports, opens the WebSocket to /api/v1/mirdain/ws and signs in with
//! mirdain:user_auth, so a Forward that can't reach the printer never becomes its connection. As
//! the printer's connection (the leader), it sends the monitor's status as mirdain:status_update
//! and runs the printer's task queue (Queue, MirdainPrinter.cpp); as a standby, while another
//! Forward leads, it holds no connection to the printer at all and waits for mirdain:leader. It
//! ends when the monitor gives up on the printer, the socket closes, Mirdain stops answering its
//! pings, or Mirdain refuses the sign-in. It answers the camera and pause, resume and cancel, and
//! sends camera previews while someone in the organization views the printer.

use crate::account::Account;
use crate::json::{compact, num, parse, J};
use crate::link_service::{Outputs, ServiceEvent};
use crate::printers::{self, plate_file, AbortOnDrop, FileFormat, Monitor, PrinterFile, Progress, SendProgress, Sender};
use crate::status_report::status_report;
use crate::ws::{Ws, WsEvent};
use crate::{info, warn};
use base64::Engine;
use bytes::Bytes;
use futures_util::StreamExt;
use serde_json::{json, Map, Value};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;
use tokio::sync::mpsc::{unbounded_channel, UnboundedReceiver, UnboundedSender};
use tokio::time::{sleep, sleep_until, Instant};

// The server answers a socket that stays quiet for long, as paired printers do, every 30 seconds.
const KEEPALIVE: Duration = Duration::from_millis(30000);
// The server answers each ping with mirdain:pong; a socket with no answer this long is dead.
const PONG_TIMEOUT: Duration = Duration::from_millis(10000);
// The monitor's status is checked this often; as leader, it's sent when it changes, and at least
// every keepalive interval while it stays the same.
const REPORT: Duration = Duration::from_millis(2000);
// Camera previews while someone views the printer, as Mirdain's printer client sends them.
const PREVIEW: Duration = Duration::from_millis(1000);
// The server closes a socket that sends a larger preview.
const MAX_PREVIEW_BYTES: usize = 2_000_000;

const START_TIMEOUT: Duration = Duration::from_millis(2 * 60 * 1000);
// A send that fails in a way that allows it is tried this many times in all, this long apart.
const MAX_SEND_ATTEMPTS: u32 = 3;
const SEND_RETRY: Duration = Duration::from_millis(5000);

// LinkStatus.h's printer states and task stages.
pub const CHECKING: &str = "checking";
pub const CONNECTING: &str = "connecting";
pub const CONNECTED: &str = "connected";
pub const STANDBY: &str = "standby";
pub const NOT_CONNECTED: &str = "not_connected";
pub const TASK_RECEIVED: &str = "received";
pub const TASK_DOWNLOADING: &str = "downloading";
pub const TASK_SENDING: &str = "sending";
pub const TASK_PRINTING: &str = "printing";
pub const TASK_COMPLETE: &str = "complete";
pub const TASK_FAILED: &str = "failed";
pub const TASK_CANCELLED: &str = "cancelled";

pub struct LinkContext {
    pub account: Arc<Account>,
    pub socket_url: String,
    pub service: UnboundedSender<ServiceEvent>,
    pub outputs: Arc<Outputs>,
}

#[derive(Default)]
struct Shared {
    state: String,
    detail: String,
    ended: bool,
}

/// The service's hold on a printer link; dropping it stops the link.
pub struct LinkHandle {
    /// The organization's listing of the printer the link was made from.
    pub listing: Value,
    shared: Arc<Mutex<Shared>>,
    _task: Option<AbortOnDrop>,
}

impl LinkHandle {
    pub fn connection(&self) -> &Value {
        self.listing.at("overrides").at("mirdain_connection")
    }

    /// checking, connecting, connected, standby or not_connected (once ended); why, for
    /// not_connected; and whether the link ended.
    pub fn state(&self) -> (String, String, bool) {
        let shared = self.shared.lock().unwrap();
        (shared.state.clone(), shared.detail.clone(), shared.ended)
    }
}

/// Starts a link for printer, an item of the organization's printers with
/// overrides.mirdain_connection.
pub fn spawn(printer: Value, context: Arc<LinkContext>) -> LinkHandle {
    let shared = Arc::new(Mutex::new(Shared::default()));
    let (events, received) = unbounded_channel();
    let mut link = Link {
        printer: printer.clone(),
        context,
        shared: shared.clone(),
        events,
        monitor: None,
        queue: None,
        socket: None,
        socket_connected: false,
        socket_generation: 0,
        heard: 0,
        keepalive_at: None,
        pong_deadline: None,
        report_at: None,
        preview_at: None,
        last_preview: String::new(),
        last_report: Value::Null,
        since_report: None,
        ended: false,
    };
    link.start();
    let task = if link.ended { None } else { Some(AbortOnDrop::spawn(link.run(received))) };
    LinkHandle { listing: printer, shared, _task: task }
}

enum Event {
    Socket(u64, WsEvent),
    Session(String),
    Queue(u64, QueueEvent),
}

enum QueueEvent {
    Api(ApiCall, u16, Value),
    DownloadProgress(i64, i64),
    Downloaded(Result<Bytes, String>, String),
    SendProgress(SendProgress),
    SendCompleted,
    SendFailed(String, bool),
    RetrySend(String),
}

struct Link {
    printer: Value,
    context: Arc<LinkContext>,
    shared: Arc<Mutex<Shared>>,
    events: UnboundedSender<Event>,
    monitor: Option<Box<dyn Monitor>>,
    // Dropped before the monitor it reads.
    queue: Option<Queue>,
    socket: Option<Ws>,
    socket_connected: bool,
    // Tells the current socket's events from those of one already dropped.
    socket_generation: u64,
    // Counts messages from Mirdain, so a ping can tell whether any came.
    heard: u64,
    keepalive_at: Option<Instant>,
    pong_deadline: Option<(Instant, u64)>,
    report_at: Option<Instant>,
    // Sends camera previews while someone views this printer's page (the server's viewing tier "printer").
    preview_at: Option<Instant>,
    last_preview: String,
    last_report: Value,
    since_report: Option<Instant>,
    ended: bool,
}

async fn until(deadline: Option<Instant>) {
    match deadline {
        Some(at) => sleep_until(at).await,
        None => std::future::pending().await,
    }
}

impl Link {
    fn id(&self) -> &str {
        self.printer.at("id").text()
    }

    fn name(&self) -> String {
        format!("{} ({})", self.printer.at("name").text(), self.id())
    }

    fn connection(&self) -> &Value {
        self.printer.at("overrides").at("mirdain_connection")
    }

    fn start(&mut self) {
        self.set_state(CHECKING, "");
        if self.start_monitor() {
            self.report_at = Some(Instant::now() + REPORT);
        }
    }

    async fn run(mut self, mut received: UnboundedReceiver<Event>) {
        while !self.ended {
            tokio::select! {
                event = received.recv() => self.handle(event.expect("link events")),
                _ = until(self.report_at) => {
                    self.report_at = Some(Instant::now() + REPORT);
                    self.check();
                }
                _ = until(self.keepalive_at) => {
                    self.keepalive_at = Some(Instant::now() + KEEPALIVE);
                    self.check_alive();
                }
                _ = until(self.pong_deadline.map(|(at, _)| at)) => {
                    let (_, before) = self.pong_deadline.take().unwrap();
                    if self.heard == before && self.socket_connected {
                        warn!("{} - Mirdain stopped answering", self.name());
                        // Dropped as disconnected, which ends the link.
                        self.socket = None;
                        self.socket_disconnected(String::new());
                    }
                }
                _ = until(self.preview_at) => {
                    self.preview_at = Some(Instant::now() + PREVIEW);
                    self.send_preview();
                }
            }
        }
    }

    /// Creates and starts the printer's monitor, or ends the link if it can't.
    fn start_monitor(&mut self) -> bool {
        let monitor = printers::create(self.connection().at("protocol").text())
            .and_then(|sender| sender.create_monitor(self.connection()));
        match monitor {
            Err(error) => {
                self.end(&format!("Its connection settings can’t be used: {error}"));
                false
            }
            // Without a monitor nothing confirms the printer is the one at this address.
            Ok(None) => {
                self.end("Mirdain Forward can’t confirm this kind of printer, so it doesn’t connect it to Mirdain.");
                false
            }
            Ok(Some(mut monitor)) => {
                monitor.start();
                self.monitor = Some(monitor);
                true
            }
        }
    }

    /// Closes everything and reports the link ended, once.
    fn end(&mut self, detail: &str) {
        if self.ended {
            return;
        }
        self.ended = true;
        warn!("{} ended: {detail}", self.name());
        self.keepalive_at = None;
        self.report_at = None;
        self.preview_at = None;
        self.queue = None;
        self.monitor = None;
        if let Some(socket) = self.socket.take() {
            socket.close();
        }
        self.set_state(NOT_CONNECTED, detail);
    }

    fn check_alive(&mut self) {
        if !self.socket_connected {
            return;
        }
        self.send("mirdain:ping", json!({}));
        self.pong_deadline = Some((Instant::now() + PONG_TIMEOUT, self.heard));
    }

    fn set_state(&mut self, state: &str, detail: &str) {
        let mut shared = self.shared.lock().unwrap();
        if shared.state == state && shared.detail == detail {
            return;
        }
        shared.state = state.to_string();
        shared.detail = detail.to_string();
        shared.ended = self.ended;
        drop(shared);
        let _ = self.context.service.send(ServiceEvent::LinkChanged);
    }

    fn send(&self, namespace: &str, message: Value) {
        if let (Some(socket), true) = (&self.socket, self.socket_connected) {
            socket.send_text(compact(&json!({"namespace": namespace, "message": message})));
        }
    }

    fn open_socket(&mut self) {
        self.socket_generation += 1;
        let generation = self.socket_generation;
        let events = self.events.clone();
        self.socket = Some(Ws::open(&self.context.socket_url, move |event| {
            let _ = events.send(Event::Socket(generation, event));
        }));
    }

    fn socket_disconnected(&mut self, reason: String) {
        info!("{} disconnected: {reason}", self.name());
        self.socket_connected = false;
        self.end(if reason.is_empty() { "Lost the connection to Mirdain." } else { &reason });
    }

    fn handle(&mut self, event: Event) {
        match event {
            Event::Socket(generation, event) => {
                if generation != self.socket_generation || self.socket.is_none() {
                    return;
                }
                match event {
                    WsEvent::Connected => {
                        self.socket_connected = true;
                        self.keepalive_at = Some(Instant::now() + KEEPALIVE);
                    }
                    WsEvent::Text(text) => {
                        self.heard += 1;
                        self.receive(&text);
                    }
                    WsEvent::Error(error, connected) => {
                        warn!("{} socket error: {error}", self.name());
                        // A socket that never opened reports no close.
                        if !connected {
                            self.socket = None;
                            self.end(&format!("Couldn’t reach Mirdain: {error}"));
                        }
                    }
                    WsEvent::Closed(reason) => {
                        self.socket = None;
                        self.socket_disconnected(reason);
                    }
                }
            }
            Event::Session(token) => self.authenticate(&token),
            Event::Queue(generation, event) => {
                if let Some(queue) = self.queue.as_mut().filter(|queue| queue.generation == generation) {
                    queue.handle(event);
                }
            }
        }
    }

    fn receive(&mut self, text: &str) {
        let envelope = parse(text.as_bytes());
        let namespace = envelope.at("namespace").text();
        let message = envelope.at("message");
        if envelope.at("blocking").flag() {
            self.answer(namespace, envelope.at("response_id").text());
            return;
        }
        match namespace {
            "mirdain:welcome" => {
                // A fresh token for each sign-in; Account refreshes it as needed.
                let account = self.context.account.clone();
                let events = self.events.clone();
                tokio::spawn(async move {
                    let (token, _) = account.session().await;
                    let _ = events.send(Event::Session(token));
                });
            }
            "mirdain:auth_success" => {
                if message.at("standby").flag() {
                    // Bambu printers take only a few LAN clients, so a standby holds no connection to the printer.
                    info!("{} is standing by: another Mirdain Forward is its connection", self.name());
                    self.report_at = None;
                    self.queue = None;
                    self.monitor = None;
                    self.set_state(STANDBY, "");
                } else {
                    self.lead();
                }
            }
            "mirdain:leader" => self.lead(),
            "viewing" => {
                // "printer" while someone has this printer's page open, "organization" or "none" otherwise.
                if message.at("tier").text() == "printer" {
                    self.last_preview.clear();
                    self.preview_at = Some(Instant::now() + PREVIEW);
                } else {
                    self.preview_at = None;
                }
            }
            "mirdain:add_task" => {
                if let Some(queue) = self.queue.as_mut() {
                    queue.task_added();
                }
            }
            "mirdain:auth_rejected" => {
                let reason = message.at("reason").text().to_string();
                self.end(&format!("Mirdain refused the connection ({reason})."));
            }
            _ => {}
        }
    }

    /// Answers a command the server waits on: the camera's latest frame, or pause, resume and
    /// cancel through the printer's monitor. Only the leader answers them.
    fn answer(&mut self, namespace: &str, response_id: &str) {
        let action = match namespace {
            "mirdain:pause_print" => Some("pause"),
            "mirdain:resume_print" => Some("resume"),
            "mirdain:cancel_print" => Some("stop"),
            _ => None,
        };
        let mut response = json!({"outcome": "rejected", "reason_code": "command_unavailable"});
        if let (Some(queue), Some(monitor)) = (self.queue.as_mut(), self.monitor.as_ref()) {
            if namespace == "mirdain:camera_image" {
                // "data:image/jpeg;base64,…", or empty before the first frame.
                let status = monitor.status();
                let image = status.at("camera").at("image").text();
                let data = image.split(',').nth(1).unwrap_or("");
                response = json!({"outcome": "succeeded", "image_base64": if image.is_empty() { Value::Null } else { json!(data) }});
            } else if let Some(action) = action {
                response = match monitor.control(&json!({"action": action})) {
                    Ok(()) => {
                        if namespace == "mirdain:cancel_print" {
                            queue.cancelling = true;
                        }
                        json!({"outcome": "succeeded"})
                    }
                    Err(error) => json!({"outcome": "failed", "reason_code": "command_failed", "reason": error}),
                };
            }
        }
        self.send("mirdain:blocking_response", json!({"response_id": response_id, "response": response}));
    }

    fn authenticate(&mut self, token: &str) {
        if self.ended {
            return;
        }
        if token.is_empty() {
            self.end("No Mirdain session: Forward is signed out, or Mirdain is unreachable.");
            return;
        }
        let id = self.id().to_string();
        self.send("mirdain:user_auth", json!({"access_token": token, "printer_id": id}));
    }

    /// A standby taking over starts the monitor again; it reports, or fails, as the leader.
    fn lead(&mut self) {
        if self.queue.is_some() {
            return;
        }
        info!("{} is the printer's connection", self.name());
        if self.monitor.is_none() {
            if !self.start_monitor() {
                return;
            }
            self.report_at = Some(Instant::now() + REPORT);
        }
        let connected = self.monitor.as_ref().unwrap().status().at("connected").flag();
        self.set_state(if connected { CONNECTED } else { CONNECTING }, "");
        self.queue = Some(Queue::new(self));
        self.last_report = Value::Null;
        self.since_report = None;
    }

    /// Checks the monitor. Until the printer first reports, the socket isn't opened, so a Forward
    /// that can't reach the printer never becomes its leader; once it reports, Link signs in, and
    /// as leader sends its status.
    fn check(&mut self) {
        let Some(monitor) = self.monitor.as_ref() else { return };
        let status = monitor.status();
        let error = status.at("error").text().to_string();
        let connected = status.at("connected").flag();
        // The monitor reports an error only once it has given up on the printer for now (Bambu
        // after trying to wake it), and a first error waits for the monitor's own retry, as some
        // printers (a Core One L) miss one request and answer the next.
        if !connected && !error.is_empty() && status.at("attempt").int() > 0 {
            self.end(&format!("Can’t reach the printer: {error}"));
            return;
        }
        if self.socket.is_none() {
            if connected {
                self.set_state(CONNECTING, "");
                self.open_socket();
            }
            return;
        }
        if !self.socket_connected {
            return;
        }
        let Some(queue) = self.queue.as_mut() else { return };
        queue.update(&status);
        let preparing = queue.preparing();
        if connected {
            self.set_state(CONNECTED, "");
        }
        // Mirdain keeps the last report while a first error waits for its retry.
        if !connected && !error.is_empty() {
            return;
        }
        let next = status_report(&status, preparing);
        if next == self.last_report && self.since_report.is_some_and(|since| since.elapsed() < KEEPALIVE) {
            return;
        }
        self.send("mirdain:status_update", next.clone());
        self.last_report = next;
        self.since_report = Some(Instant::now());
    }

    /// The monitor's latest camera frame as a binary JPEG message, when it changed since the last.
    fn send_preview(&mut self) {
        let Some(monitor) = self.monitor.as_ref() else { return };
        let status = monitor.status();
        let image = status.at("camera").at("image").text();
        if image.is_empty() || image == self.last_preview {
            return;
        }
        self.last_preview = image.to_string();
        let jpeg = base64::engine::general_purpose::STANDARD.decode(image.split(',').nth(1).unwrap_or("")).unwrap_or_default();
        if jpeg.len() <= MAX_PREVIEW_BYTES {
            if let (Some(socket), true) = (&self.socket, self.socket_connected) {
                socket.send_binary(jpeg);
            }
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum QueueState {
    Starting,
    Idle,
    Sending,
    Printing,
    Busy,
}

enum ApiCall {
    // The first report's look at the tasks, with what the printer showed then.
    Start { active: bool, job: Value, printer_state: String },
    Next,
    Claim(Value),
    DownloadUrl,
    Finish,
    Log,
}

static QUEUE_GENERATION: AtomicU64 = AtomicU64::new(0);

/// Mirdain's task queue on one printer, kept in step with what the printer itself reports
/// (MirdainPrinter.cpp). Only the printer's leader runs one. update() follows each monitor poll:
///   Starting  the first report: a printer running the in-progress task is Printing, one running
///             anything else Busy. An in-progress task it isn't running is complete if the printer
///             shows it finished, else failed; either way it's never sent again.
///   Idle      the printer runs nothing. The first waiting task is claimed, downloaded and sent,
///             on entering Idle and whenever add_task arrives: Sending.
///   Sending   until the printer reports the task's job: Printing, or failed after two minutes.
///   Printing  the printer runs the in-progress task: its job carries the task's token. Each new
///             printer error goes to the task's log without changing its status. Once it stops,
///             the task is complete, or failed if the printer says so: Idle.
///   Busy      the printer runs something else: Idle once it stops.
struct Queue {
    generation: u64,
    printer_id: String,
    printer_name: String,
    connection: Value,
    account: Arc<Account>,
    outputs: Arc<Outputs>,
    events: UnboundedSender<Event>,
    sender: Box<dyn Sender>,
    state: QueueState,
    // The in-progress task, while Sending or Printing, and its plate's name once known.
    task: Value,
    task_name: String,
    // The last step reported, with its progress in whole percent, so progress goes out at most
    // 100 times a stage.
    reported_stage: String,
    reported_percent: i64,
    // The printer's last error sent to the in-progress task's log, so each goes out once.
    reported_error: Value,
    sent_at: Option<Instant>,
    // The in-progress task's file, kept to send again when a send fails in a way that allows it.
    file: PrinterFile,
    send_attempts: u32,
    // A request is out; polls don't move the state meanwhile.
    waiting: bool,
    // A cancel was sent to the printer: the running task ends cancelled once the printer stops.
    cancelling: bool,
    download: Option<AbortOnDrop>,
    sending: Option<AbortOnDrop>,
}

/// The printer's current error as mirdain_server's PrinterTaskError, without fatal; {} when it
/// reports none. Bambu's print_error and HMS codes go out as 8-digit hex, as
/// mirdain_printer_client sends them; other printers' errors are messages.
fn printer_error(status: &Value, bambu: bool) -> Value {
    let errors = status.at("errors");
    let print_error = errors.at("print_error");
    let hex = |value: &Value| format!("{:08X}", value.num() as i64 as u32);
    let mut error = Map::new();
    if bambu {
        let mut hms: Vec<String> =
            errors.at("hms").items().iter().map(|item| hex(item.at("attr")) + &hex(item.at("code"))).collect();
        hms.sort();
        hms.dedup();
        let coded = print_error.num() != 0.0;
        if !coded && hms.is_empty() {
            return json!({});
        }
        error.insert("code".into(), if coded { json!(hex(print_error)) } else { Value::Null });
        error.insert("hms".into(), json!(hms));
    } else if print_error.is_string() && !print_error.text().is_empty() {
        error.insert("message".into(), print_error.clone());
    } else if print_error.num() != 0.0 {
        error.insert("message".into(), json!(format!("The printer reports error {}.", fmt_number(print_error.num()))));
    }
    Value::Object(error)
}

/// A number as QString::number writes it.
fn fmt_number(value: f64) -> String {
    if value.fract() == 0.0 { format!("{}", value as i64) } else { format!("{value}") }
}

fn running(status: &Value) -> bool {
    matches!(status.at("state").text(), "RUNNING" | "PREPARE" | "PAUSE")
}

/// Six hex digits of the task's ID, at the start of the uploaded file's name.
fn token(task: &Value) -> String {
    task.at("id").text().replace('-', "").chars().take(6).collect::<String>().to_lowercase()
}

impl Queue {
    fn new(link: &Link) -> Self {
        let connection = link.connection().clone();
        Self {
            generation: QUEUE_GENERATION.fetch_add(1, Ordering::Relaxed) + 1,
            printer_id: link.id().to_string(),
            printer_name: link.printer.at("name").text().to_string(),
            sender: printers::create(connection.at("protocol").text()).expect("the monitor's protocol has a sender"),
            connection,
            account: link.context.account.clone(),
            outputs: link.context.outputs.clone(),
            events: link.events.clone(),
            state: QueueState::Starting,
            task: json!({}),
            task_name: String::new(),
            reported_stage: String::new(),
            reported_percent: -1,
            reported_error: json!({}),
            sent_at: None,
            file: PrinterFile::default(),
            send_attempts: 0,
            waiting: false,
            cancelling: false,
            download: None,
            sending: None,
        }
    }

    /// A task is downloading or being sent, and the printer hasn't started it yet.
    fn preparing(&self) -> bool {
        self.state == QueueState::Sending
    }

    fn task_id(&self) -> String {
        self.task.at("id").text().to_string()
    }

    fn api(&mut self, method: &'static str, path: String, body: Option<Value>, call: ApiCall) {
        self.waiting = true;
        let account = self.account.clone();
        let events = self.events.clone();
        let generation = self.generation;
        let printer_id = self.printer_id.clone();
        tokio::spawn(async move {
            let (status, reply) = account
                .request(method, &format!("/api/v1/mirdain{path}"), body.as_ref(), true, &[("X-Mirdain-Printer-Id", printer_id)])
                .await;
            let _ = events.send(Event::Queue(generation, QueueEvent::Api(call, status, reply)));
        });
    }

    fn handle(&mut self, event: QueueEvent) {
        match event {
            QueueEvent::Api(call, code, body) => {
                self.waiting = false;
                self.answered(call, code, body);
            }
            QueueEvent::DownloadProgress(received, total) => {
                if total > 0 {
                    self.notify(TASK_DOWNLOADING, "", received as f64 / total as f64);
                }
            }
            QueueEvent::Downloaded(result, filename) => {
                self.download = None;
                self.downloaded(result, &filename);
            }
            QueueEvent::SendProgress(progress) => {
                if self.state == QueueState::Sending {
                    let fraction = if progress.total > 0 { progress.sent as f64 / progress.total as f64 } else { -1.0 };
                    self.notify(TASK_SENDING, &progress.message, fraction);
                }
            }
            QueueEvent::SendCompleted => {
                self.sending = None;
                self.sent_at = Some(Instant::now());
            }
            QueueEvent::SendFailed(message, retry) => {
                self.sending = None;
                self.send_failed(&message, retry);
            }
            QueueEvent::RetrySend(id) => {
                // The task may have ended meanwhile (cancelled through Mirdain).
                if self.state == QueueState::Sending && self.task_id() == id {
                    self.send_file();
                }
            }
        }
    }

    fn answered(&mut self, call: ApiCall, code: u16, body: Value) {
        match call {
            ApiCall::Start { active, job, printer_state } => {
                if code != 200 {
                    return;
                }
                let mut current = json!({});
                for value in body.items() {
                    if value.at("status").text() == "in_progress" {
                        current = value.clone();
                    }
                }
                let has_current = !current.is_empty_object();
                if active && has_current && self.sender.job_matches(&job, &token(&current)) {
                    self.task = current;
                    self.state = QueueState::Printing;
                } else if active {
                    self.state = QueueState::Busy;
                } else if has_current {
                    // A printer that keeps its last job (Bambu, Klipper) shows the task finished meanwhile.
                    let finished = printer_state == "FINISH" && self.sender.job_matches(&job, &token(&current));
                    self.task = current;
                    if finished {
                        self.finish(TASK_COMPLETE, "", json!({}));
                    } else {
                        self.finish(
                            TASK_FAILED,
                            "The printer wasn’t printing this task when Mirdain Forward reconnected to it.",
                            json!({}),
                        );
                    }
                } else {
                    self.enter_idle();
                }
            }
            ApiCall::Next => {
                if code == 200 {
                    self.start_next(&body);
                }
            }
            ApiCall::Claim(next) => {
                if code == 200 {
                    self.send(next);
                }
            }
            ApiCall::DownloadUrl => {
                if code != 200 {
                    self.finish(TASK_FAILED, &format!("Mirdain Forward couldn’t get the task's file (HTTP {code})."), json!({}));
                    return;
                }
                let filename = body.at("filename").text().to_string();
                self.task_name = filename
                    .strip_suffix(".gcode.3mf")
                    .or_else(|| filename.strip_suffix(".gcode"))
                    .unwrap_or(&filename)
                    .to_string();
                self.notify(TASK_DOWNLOADING, "", 0.0);
                let url = body.at("gcode_url").text().to_string();
                let http = self.account.http().clone();
                let events = self.events.clone();
                let generation = self.generation;
                self.download = Some(AbortOnDrop::spawn(async move {
                    let emit = |event| {
                        let _ = events.send(Event::Queue(generation, event));
                    };
                    let result = async {
                        let response = http.get(&url).send().await.and_then(|r| r.error_for_status()).map_err(|e| printers::error_string(&e))?;
                        let total = response.content_length().map(|n| n as i64).unwrap_or(-1);
                        let mut data = Vec::new();
                        let mut stream = response.bytes_stream();
                        while let Some(chunk) = stream.next().await {
                            data.extend_from_slice(&chunk.map_err(|e| printers::error_string(&e))?);
                            emit(QueueEvent::DownloadProgress(data.len() as i64, total));
                        }
                        Ok(Bytes::from(data))
                    }
                    .await;
                    emit(QueueEvent::Downloaded(result, filename));
                }));
            }
            ApiCall::Finish => {
                if self.state == QueueState::Idle {
                    self.enter_idle();
                }
            }
            ApiCall::Log => {}
        }
    }

    fn update(&mut self, status: &Value) {
        if self.waiting || !status.at("connected").flag() {
            return;
        }
        let job = status.at("job").clone();
        let active = running(status);
        let printer_state = status.at("state").text().to_string();
        match self.state {
            QueueState::Starting => {
                self.api("GET", "/tasks/next".into(), None, ApiCall::Start { active, job, printer_state });
            }
            QueueState::Idle => {
                if active {
                    self.state = QueueState::Busy;
                }
            }
            QueueState::Sending => {
                if active && self.sender.job_matches(&job, &token(&self.task)) {
                    self.state = QueueState::Printing;
                    self.notify(TASK_PRINTING, "", -1.0);
                } else if self.sent_at.is_some_and(|at| at.elapsed() > START_TIMEOUT) {
                    self.finish(TASK_FAILED, "The printer accepted the file but didn’t start printing it.", json!({}));
                }
            }
            QueueState::Printing => {
                let error = printer_error(status, self.connection.at("protocol").text() == "bambu_lan");
                if !active {
                    let failed = !self.cancelling && printer_state == "FAILED";
                    let outcome = if self.cancelling { TASK_CANCELLED } else if failed { TASK_FAILED } else { TASK_COMPLETE };
                    let error = if failed {
                        if error.is_empty_object() { self.reported_error.clone() } else { error }
                    } else {
                        json!({})
                    };
                    let reason = status.at("error").text().to_string();
                    self.finish(outcome, &reason, error);
                } else if !self.sender.job_matches(&job, &token(&self.task)) {
                    self.finish(TASK_FAILED, "The printer started another job.", json!({}));
                    // Not Idle, so the finish doesn't look for the next task yet.
                    self.state = QueueState::Busy;
                } else if !error.is_empty_object() && error != self.reported_error {
                    // Reported to the task's log as it appears; the task's status stays as it is.
                    self.reported_error = error.clone();
                    let mut body = error;
                    body["fatal"] = json!(false);
                    let path = format!("/tasks/{}/update", self.task_id());
                    self.api("POST", path, Some(json!({"print_error": body})), ApiCall::Log);
                }
            }
            QueueState::Busy => {
                if !active {
                    self.enter_idle();
                }
            }
        }
    }

    fn task_added(&mut self) {
        if self.state == QueueState::Idle && !self.waiting {
            self.enter_idle();
        }
    }

    fn enter_idle(&mut self) {
        self.state = QueueState::Idle;
        self.api("GET", "/tasks/next".into(), None, ApiCall::Next);
    }

    fn start_next(&mut self, tasks: &Value) {
        if self.state != QueueState::Idle {
            return;
        }
        if let Some(next) = tasks.items().iter().find(|task| task.at("status").text() == "not_started") {
            // Claimed only while still not started, so two Forwards never send the same task.
            let path = format!("/tasks/{}/update", next.at("id").text());
            self.api(
                "POST",
                path,
                Some(json!({"status": "in_progress", "expected_status": "not_started"})),
                ApiCall::Claim(next.clone()),
            );
        }
    }

    fn send(&mut self, claimed: Value) {
        self.task = claimed;
        self.task_name.clear();
        self.state = QueueState::Sending;
        self.sent_at = None;
        self.notify(TASK_RECEIVED, "", -1.0);
        info!("Sending task {} to printer {}", self.task_id(), self.printer_id);
        let path = format!("/parts/{}/download-url?task_id={}", self.task.at("part_id").text(), self.task_id());
        self.api("GET", path, None, ApiCall::DownloadUrl);
    }

    fn downloaded(&mut self, result: Result<Bytes, String>, filename: &str) {
        let data = match result {
            Ok(data) => data,
            Err(error) => {
                self.finish(TASK_FAILED, &format!("Mirdain Forward couldn’t download the task's file: {error}"), json!({}));
                return;
            }
        };
        let native = self.sender.file_format() == FileFormat::Gcode3mf;
        let file = if filename.ends_with(".gcode.3mf") {
            plate_file::plate_file(data, filename, native, "")
        } else if native {
            Err("This printer needs a .gcode.3mf slice.".to_string())
        } else {
            let md5 = printers::md5_hex(&data);
            Ok(PrinterFile { data, filename: filename.to_string(), gcode_md5: md5, ..Default::default() })
        };
        let mut file = match file {
            Ok(file) => file,
            Err(error) => {
                self.finish(TASK_FAILED, &error, json!({}));
                return;
            }
        };
        file.job_token = token(&self.task);
        file.filename = format!("{}-{}", file.job_token, file.filename);
        self.file = file;
        self.send_attempts = 0;
        self.send_file();
    }

    fn send_file(&mut self) {
        self.send_attempts += 1;
        let (progress, mut steps) = unbounded_channel();
        let mut sending = self.sender.send(self.file.clone(), &self.connection, Progress(progress));
        let events = self.events.clone();
        let generation = self.generation;
        self.sending = Some(AbortOnDrop::spawn(async move {
            let emit = |event| {
                let _ = events.send(Event::Queue(generation, event));
            };
            let result = loop {
                tokio::select! {
                    biased;
                    Some(step) = steps.recv() => emit(QueueEvent::SendProgress(step)),
                    result = &mut sending => break result,
                }
            };
            while let Ok(step) = steps.try_recv() {
                emit(QueueEvent::SendProgress(step));
            }
            match result {
                Ok(()) => emit(QueueEvent::SendCompleted),
                Err(error) => emit(QueueEvent::SendFailed(error.message, error.retry)),
            }
        }));
    }

    fn send_failed(&mut self, message: &str, retry: bool) {
        if !retry || self.send_attempts >= MAX_SEND_ATTEMPTS {
            self.finish(TASK_FAILED, message, json!({}));
            return;
        }
        warn!("Task {} send failed, retrying: {message}", self.task_id());
        self.notify(
            TASK_SENDING,
            &format!("{message} Retrying ({} of {MAX_SEND_ATTEMPTS})…", self.send_attempts + 1),
            -1.0,
        );
        let id = self.task_id();
        let events = self.events.clone();
        let generation = self.generation;
        tokio::spawn(async move {
            sleep(SEND_RETRY).await;
            let _ = events.send(Event::Queue(generation, QueueEvent::RetrySend(id)));
        });
    }

    /// Ends the in-progress task with status, and its reason and the printer's error (see
    /// printer_error) as the task's error, fatal when the task failed.
    fn finish(&mut self, status: &str, reason: &str, error: Value) {
        let id = self.task_id();
        info!("Task {id} {status}{}", if reason.is_empty() { String::new() } else { format!(" - {reason}") });
        self.notify(status, reason, -1.0);
        let mut body = json!({"status": status});
        if !reason.is_empty() || !error.is_empty_object() {
            let mut print_error = if error.is_object() { error } else { json!({}) };
            if !reason.is_empty() {
                print_error["message"] = json!(reason);
            }
            print_error["fatal"] = json!(status == TASK_FAILED);
            body["print_error"] = print_error;
        }
        self.task = json!({});
        self.reported_error = json!({});
        self.file = PrinterFile::default();
        self.cancelling = false;
        self.download = None;
        self.sending = None;
        self.state = QueueState::Idle;
        self.api("POST", format!("/tasks/{id}/update"), Some(body), ApiCall::Finish);
    }

    /// Tells Forward about the in-progress task's step. Progress goes out only when its whole
    /// percent changes, and a new stage always goes out.
    fn notify(&mut self, stage: &str, message: &str, progress: f64) {
        let percent = if progress < 0.0 { -1 } else { (progress * 100.0) as i64 };
        if percent >= 0 && stage == self.reported_stage && percent == self.reported_percent {
            return;
        }
        self.reported_stage = stage.to_string();
        self.reported_percent = percent;
        let event = json!({
            "id": self.task_id(),
            "name": self.task_name,
            "stage": stage,
            "message": message,
            "progress": num(if progress < 0.0 { -1.0 } else { progress.min(1.0) }),
            "printer_id": self.printer_id,
            "printer": self.printer_name,
        });
        self.outputs.task(&event);
    }
}
