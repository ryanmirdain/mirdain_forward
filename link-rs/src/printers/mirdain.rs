//! Printers run by a Mirdain Link Client (mirdain_link_client), which streams the G-code itself
//! (MirdainSender.cpp, MirdainMonitor.cpp).

use super::*;
use crate::json::{compact, now_ms, parse, text_or_null, J};
use serde_json::json;
use std::sync::{Arc, Mutex};
use tokio::time::sleep;

const DEFAULT_PORT: u16 = 8780;
const POLL_INTERVAL: Duration = Duration::from_millis(2000);
const RECONNECT_DELAY: Duration = Duration::from_millis(5000);

pub struct MirdainSender;

impl Sender for MirdainSender {
    fn create_monitor(&self, connection: &Value) -> Result<Option<Box<dyn Monitor>>, String> {
        Ok(Some(Box::new(MirdainMonitor::new(connection)?)))
    }

    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let origin = address(connection, DEFAULT_PORT);
        Box::pin(async move { send(file, origin?, progress).await })
    }
}

fn percent_encode(text: &str) -> String {
    text.bytes()
        .map(|b| if b.is_ascii_alphanumeric() || b"-._~".contains(&b) { (b as char).to_string() } else { format!("%{b:02X}") })
        .collect()
}

/// The client's "error" from a failed reply's body, or the transport's reason.
async fn failure(result: Result<reqwest::Response, reqwest::Error>) -> Option<String> {
    match result {
        Ok(response) if response.status().is_success() => None,
        Ok(response) => {
            let reason = response.status().canonical_reason().unwrap_or("").to_string();
            let body = parse(&response.bytes().await.unwrap_or_default());
            let error = body.at("error").text();
            Some(if error.is_empty() { format!("Error transferring - server replied: {reason}") } else { error.to_string() })
        }
        Err(error) => Some(error_string(&error)),
    }
}

// One request uploads the G-code and starts it; the client answers 409 while it prints.
async fn send(file: PrinterFile, origin: Address, progress: Progress) -> SendResult {
    progress.report(SendStage::Uploading, "Sending to Mirdain Link Client…");
    let url = origin.url("http", &format!("/print?filename={}", percent_encode(&file.filename)));
    let result = http()
        .post(url)
        .header("Content-Type", "text/x-gcode")
        .body(upload_body(file.data.clone(), progress, "G-code"))
        .send()
        .await;
    match failure(result).await {
        None => Ok(()),
        Some(reason) => Err(SendError::new(format!("Mirdain Link Client didn't start the print: {reason}"))),
    }
}

#[derive(Default)]
struct State {
    retries: i64, // Polls since the client last reported.
    online: bool,
    report: Value, // GET /status
    error: String,
    updated_at: i64,
}

/// Polls a Mirdain Link Client (mirdain_link_client) for its status over HTTP.
pub struct MirdainMonitor {
    origin: Address,
    state: Arc<Mutex<State>>,
    tasks: Tasks,
}

impl MirdainMonitor {
    pub fn new(connection: &Value) -> Result<Self, String> {
        Ok(Self { origin: address(connection, DEFAULT_PORT)?, state: Default::default(), tasks: Tasks::default() })
    }
}

async fn run(origin: Address, state: Arc<Mutex<State>>) {
    loop {
        let result = http()
            .get(origin.url("http", "/status"))
            .timeout(Duration::from_secs(10))
            .send()
            .await
            .and_then(|r| r.error_for_status());
        let body = match result {
            Ok(response) => Ok(response.bytes().await.unwrap_or_default()),
            Err(error) => Err(error_string(&error)),
        };
        let delay = {
            let mut state = state.lock().unwrap();
            match body {
                Err(error) => {
                    state.online = false;
                    state.retries += 1;
                    state.error = format!("Mirdain Link Client request failed: {error}");
                    RECONNECT_DELAY
                }
                Ok(bytes) => {
                    let report = parse(&bytes);
                    state.report = if report.is_object() { report } else { json!({}) };
                    // The client answers while its printer's serial port is down; that's a printer
                    // that isn't connected.
                    state.online = state.report.at("connected").flag();
                    // A print's own failure goes to errors.print_error; error is only for reaching the printer.
                    state.error = if state.online { String::new() } else { state.report.at("error").text().to_string() };
                    state.retries = if state.online { 0 } else { state.retries + 1 };
                    if state.online {
                        state.updated_at = now_ms();
                    }
                    if state.online { POLL_INTERVAL } else { RECONNECT_DELAY }
                }
            }
        };
        sleep(delay).await;
    }
}

impl Monitor for MirdainMonitor {
    fn start(&mut self) {
        self.tasks.spawn(run(self.origin.clone(), self.state.clone()));
    }

    fn control(&self, command: &Value) -> Result<(), String> {
        if !self.state.lock().unwrap().online {
            return Err("The printer is not connected yet.".into());
        }
        let action = command.at("action").text().to_string();
        if !["pause", "resume", "stop"].contains(&action.as_str()) {
            return Err("action must be pause, resume, or stop.".into());
        }
        let url = self.origin.url("http", "/control");
        let state = self.state.clone();
        tokio::spawn(async move {
            let result = http()
                .post(url)
                .timeout(Duration::from_secs(10))
                .header("Content-Type", "application/json")
                .body(compact(&json!({"action": action})))
                .send()
                .await;
            if let Some(reason) = failure(result).await {
                state.lock().unwrap().error = format!("Mirdain Link Client rejected {action}: {reason}");
            }
        });
        Ok(())
    }

    fn status(&self) -> Value {
        let s = self.state.lock().unwrap();
        let connected = s.online && s.updated_at != 0;
        let job = s.report.at("job");
        let temperatures = s.report.at("temperatures");
        let state = s.report.at("state").text();
        json!({
            "connected": connected,
            "retrying": !connected && s.retries > 0,
            "attempt": s.retries,
            "error": text_or_null(&s.error),
            "updated_at": if s.updated_at != 0 { json!(s.updated_at) } else { Value::Null },
            "state": if state.is_empty() || !connected { Value::Null } else { json!(state) },
            "job": {
                "name": job.at("file").clone(),
                "file": job.at("file").clone(),
                "progress": job.at("progress").clone(),
                "remaining_minutes": Value::Null,
                "layer": job.at("layer").clone(),
                "total_layers": job.at("total_layers").clone(),
                "stage": Value::Null,
                "speed_level": Value::Null,
            },
            "temperatures": {
                "bed": temperatures.at("bed").clone(),
                "bed_target": temperatures.at("bed_target").clone(),
                "nozzle": temperatures.at("nozzle").clone(),
                "nozzle_target": temperatures.at("nozzle_target").clone(),
                "chamber": Value::Null,
            },
            "fans": {},
            "errors": {
                "print_error": if state == "FAILED" { s.report.at("error").clone() } else { Value::Null },
                "hms": Value::Null,
            },
            "filaments": [],
            "camera": {"connected": false, "image": Value::Null, "captured_at": Value::Null, "error": Value::Null},
            "capabilities": {"move": false, "speed": false, "camera": false, "z": "head"},
            "report": if s.report.is_null() { json!({}) } else { s.report.clone() },
        })
    }
}
