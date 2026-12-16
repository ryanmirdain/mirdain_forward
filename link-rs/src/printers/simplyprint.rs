//! Printers linked to a SimplyPrint account, through SimplyPrint's cloud API
//! (SimplyPrintSender.cpp, SimplyPrintMonitor.cpp).

use super::*;
use crate::json::{compact, now_ms, parse, text_or_null, J};
use serde_json::json;
use std::sync::{Arc, Mutex};
use tokio::time::sleep;

// After a failed poll, or while SimplyPrint reports the printer offline, wait this long.
const RECONNECT_DELAY: Duration = Duration::from_millis(5000);
const POLL_INTERVAL: Duration = Duration::from_millis(3000);

pub struct SimplyPrintSender;

impl Sender for SimplyPrintSender {
    fn create_monitor(&self, connection: &Value) -> Result<Option<Box<dyn Monitor>>, String> {
        Ok(Some(Box::new(SimplyPrintMonitor::new(connection)?)))
    }

    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

/// Qt's toVariant().toString(): a string, or a number written out.
fn variant_string(value: &Value) -> String {
    match value {
        Value::String(text) => text.clone(),
        Value::Number(n) => match n.as_f64() {
            Some(f) if f.fract() == 0.0 && f.abs() < 9.0e15 => (f as i64).to_string(),
            _ => n.to_string(),
        },
        Value::Bool(b) => b.to_string(),
        _ => String::new(),
    }
}

struct Account {
    /// https://host:port/company/
    api: String,
    /// The same on SimplyPrint's files host.
    files: String,
    api_key: String,
    printer_id: String,
}

impl Account {
    fn new(connection: &Value) -> Result<Self, String> {
        // host is SimplyPrint's API host, api.simplyprint.io; uploads go to its files host.
        let origin = address(connection, 443)?;
        let company = variant_string(connection.at("company_id")).trim().to_string();
        let printer_id = variant_string(connection.at("printer_id")).trim().to_string();
        let api_key = connection.at("api_key").text().trim().to_string();
        let digits = |text: &str| !text.is_empty() && text.chars().all(|c| c.is_ascii_digit());
        if !digits(&company) || !digits(&printer_id) || api_key.is_empty() {
            return Err("SimplyPrint requires a numeric company_id and printer_id, and an api_key.".into());
        }
        let path = format!("/{company}/");
        let files_host = match origin.host.strip_prefix("api.") {
            Some(rest) => format!("files.{rest}"),
            None => origin.host.clone(),
        };
        let files = Address { host: files_host, port: origin.port };
        Ok(Self { api: origin.url("https", &path), files: files.url("https", &path), api_key, printer_id })
    }

    fn request(&self, method: reqwest::Method, base: &str, path: &str, query: &str, timeout: Option<Duration>) -> reqwest::RequestBuilder {
        let mut url = format!("{base}{path}");
        if !query.is_empty() {
            url = format!("{url}?{query}");
        }
        let mut request = http().request(method, url).header("X-API-KEY", &self.api_key).header("Accept", "application/json");
        if let Some(timeout) = timeout {
            request = request.timeout(timeout);
        }
        request
    }
}

/// A SimplyPrint call: the HTTP status, the body, and a message when the request failed or
/// SimplyPrint didn't report status true.
async fn call(request: reqwest::RequestBuilder, action: &str) -> (u16, Option<String>, Result<Value, String>) {
    let result = request.send().await;
    let status = status_of(&result);
    match result {
        Ok(response) => {
            let ok = response.status().is_success();
            let reason = response.status().canonical_reason().unwrap_or("").to_string();
            let retry_after = response.headers().get("Retry-After").and_then(|v| v.to_str().ok()).map(str::to_string);
            let body = parse(&response.bytes().await.unwrap_or_default());
            if ok && body.at("status").flag() {
                return (status, retry_after, Ok(body));
            }
            let message = body.at("message").text();
            let message = if !message.is_empty() {
                message.to_string()
            } else if ok {
                String::new()
            } else {
                format!("Error transferring - server replied: {reason}")
            };
            (status, retry_after, Err(format!("SimplyPrint {action} failed (HTTP {status}): {message}")))
        }
        Err(error) => (status, None, Err(format!("SimplyPrint {action} failed (HTTP {status}): {}", error_string(&error)))),
    }
}

async fn send(file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let account = Account::new(connection)?;
    progress.report(SendStage::Connecting, "Checking printer in SimplyPrint…");
    let pid = format!("pid={}", account.printer_id);
    let (_, _, body) = call(
        account.request(reqwest::Method::GET, &account.api, "printers/Get", &pid, Some(Duration::from_secs(30))),
        "printer status",
    )
    .await;
    let body = body?;
    let printer = body.at("data").at("printer");
    let state = printer.at("state").text();
    if !printer.at("online").flag() || state != "operational" || printer.at("awaitingBedClear").flag() {
        let reason = if printer.at("awaitingBedClear").flag() {
            "awaiting bed clear"
        } else if state.is_empty() {
            "unknown"
        } else {
            state
        };
        return Err(SendError::new(format!(
            "SimplyPrint reports the printer is not ready ({reason}). The current job was left running."
        )));
    }

    let form = reqwest::multipart::Form::new().part(
        "file",
        upload_part(file.data.clone(), &file.filename, progress.clone(), "SimplyPrint G-code"),
    );
    let (_, _, body) =
        call(account.request(reqwest::Method::POST, &account.files, "files/Upload", "", None).multipart(form), "upload").await;
    let body = body?;
    let file_id = variant_string(body.at("file").at("id"));
    if file_id.is_empty() {
        return Err(SendError::new("SimplyPrint did not return an uploaded file ID."));
    }

    progress.report(SendStage::Starting, "Starting print through SimplyPrint…");
    let (_, _, body) = call(
        account
            .request(reqwest::Method::POST, &account.api, "printers/actions/CreateJob", &pid, Some(Duration::from_secs(30)))
            .header("Content-Type", "application/json")
            .body(compact(&json!({"file_id": file_id}))),
        "print start",
    )
    .await;
    body?;
    Ok(())
}

#[derive(Default)]
struct State {
    failing: bool, // The last poll failed or found the printer offline.
    retries: i64,  // Polls since the printer last reported.
    row: Value,    // printers/Get's data: {id, printer, job, filament, notifications}.
    error: String,
    updated_at: i64,
}

/// Polls one printer's row from SimplyPrint's cloud API (printers/Get?pid=). SimplyPrint budgets
/// printers/Get at 100 requests per 5 minutes, so the poll runs every 3 seconds.
pub struct SimplyPrintMonitor {
    account: Arc<Account>,
    state: Arc<Mutex<State>>,
    tasks: Tasks,
}

impl SimplyPrintMonitor {
    pub fn new(connection: &Value) -> Result<Self, String> {
        Ok(Self { account: Arc::new(Account::new(connection)?), state: Default::default(), tasks: Tasks::default() })
    }
}

async fn run(account: Arc<Account>, state: Arc<Mutex<State>>) {
    let pid = format!("pid={}", account.printer_id);
    loop {
        let (code, retry_after, body) = call(
            account.request(reqwest::Method::GET, &account.api, "printers/Get", &pid, Some(Duration::from_secs(15))),
            "printer status",
        )
        .await;
        let delay = {
            let mut state = state.lock().unwrap();
            match body {
                Err(error) => {
                    state.error = error;
                    state.failing = true;
                    // Over the printers/Get budget SimplyPrint refuses every request until Retry-After passes.
                    let wait = if code == 429 {
                        retry_after.and_then(|v| v.trim().parse::<u64>().ok()).unwrap_or(0) * 1000
                    } else {
                        0
                    };
                    RECONNECT_DELAY.max(Duration::from_millis(wait))
                }
                Ok(body) => {
                    state.row = body.at("data").clone();
                    if !state.row.at("printer").at("online").flag() {
                        state.error = "SimplyPrint reports the printer is offline.".into();
                        state.failing = true;
                        RECONNECT_DELAY
                    } else {
                        state.failing = false;
                        state.retries = 0;
                        state.error.clear();
                        state.updated_at = now_ms();
                        POLL_INTERVAL
                    }
                }
            }
        };
        sleep(delay).await;
        let mut state = state.lock().unwrap();
        if state.failing {
            state.retries += 1;
        }
    }
}

// SimplyPrint's printer.state values mapped to the contract's; offline, in_maintenance, and
// unknown have none.
fn gcode_state(row: &Value) -> &'static str {
    let printer = row.at("printer");
    match printer.at("state").text() {
        "operational" => {
            if printer.at("awaitingBedClear").flag() { "FINISH" } else { "IDLE" }
        }
        "printing" | "resuming" | "cancelling" => "RUNNING",
        "paused" | "pausing" => "PAUSE",
        "downloading" => "PREPARE",
        "error" => "FAILED",
        _ => "",
    }
}

/// QFileInfo::completeBaseName: the file name without its path and last suffix.
fn complete_base_name(file: &str) -> &str {
    let name = file.rsplit('/').next().unwrap_or(file);
    match name.rfind('.') {
        Some(dot) => &name[..dot],
        None => name,
    }
}

impl Monitor for SimplyPrintMonitor {
    fn start(&mut self) {
        self.tasks.spawn(run(self.account.clone(), self.state.clone()));
    }

    fn control(&self, command: &Value) -> Result<(), String> {
        let s = self.state.lock().unwrap();
        if s.failing || s.updated_at == 0 {
            return Err("The printer is not connected yet.".into());
        }
        let action = command.at("action").text().to_string();
        let mut body = json!({});
        let path = match action.as_str() {
            "pause" => "printers/actions/Pause",
            "resume" => "printers/actions/Resume",
            "stop" => "printers/actions/Cancel",
            "home" | "move" => {
                // SendGcode only takes operational printers, so a paused print can't be jogged either.
                if s.row.at("printer").at("state").text() != "operational" {
                    return Err(
                        "SimplyPrint only sends moves to an idle printer. Stop the print before moving it.".into()
                    );
                }
                let mut gcode = json!(["G28"]);
                if action == "move" {
                    let axis = command.at("axis").text();
                    let distance = command.at("distance").num();
                    let limit = if axis == "e" { 50.0 } else { 100.0 };
                    if !["x", "y", "z", "e"].contains(&axis)
                        || !command.at("distance").is_number()
                        || distance == 0.0
                        || distance.abs() > limit
                    {
                        return Err(format!(
                            "move needs an axis (x, y, z, or e) and a nonzero distance up to {limit} mm."
                        ));
                    }
                    let step = format!("{distance:.2}");
                    gcode = if axis == "e" {
                        json!(["M83", format!("G1 E{step} F300")])
                    } else {
                        json!([
                            "G91",
                            format!("G1 {}{step}{}", axis.to_uppercase(), if axis == "z" { " F600" } else { " F3000" }),
                            "G90"
                        ])
                    };
                }
                body = json!({"gcode": gcode});
                "printers/actions/SendGcode"
            }
            // SendGcode refuses printing printers, so there is no way to send M220 during a print.
            "speed" => return Err("SimplyPrint cannot change the print speed.".into()),
            _ => return Err("action must be pause, resume, stop, home, or move.".into()),
        };
        drop(s);
        let account = self.account.clone();
        let state = self.state.clone();
        tokio::spawn(async move {
            let pid = format!("pid={}", account.printer_id);
            let request = account
                .request(reqwest::Method::POST, &account.api, path, &pid, Some(Duration::from_secs(15)))
                .header("Content-Type", "application/json")
                .body(compact(&body));
            if let (_, _, Err(error)) = call(request, &action).await {
                state.lock().unwrap().error = error;
            }
        });
        Ok(())
    }

    fn status(&self) -> Value {
        let s = self.state.lock().unwrap();
        let printer = s.row.at("printer");
        let job = s.row.at("job");
        let temps = printer.at("temps");
        let current = temps.at("current");
        let target = temps.at("target");
        let tool = printer.at("activeExtruder").int();
        let tool_at = |list: &Value| {
            usize::try_from(tool).ok().and_then(|i| list.at("tool").items().get(i)).cloned().unwrap_or(Value::Null)
        };
        let connected = !s.failing && s.updated_at != 0;
        let state = gcode_state(&s.row);
        let file = job.at("file").text();
        let time_left = job.at("time");
        json!({
            "connected": connected,
            "retrying": s.failing,
            "attempt": s.retries,
            "error": text_or_null(&s.error),
            "updated_at": if s.updated_at != 0 { json!(s.updated_at) } else { Value::Null },
            "state": text_or_null(state),
            // job.time is the seconds left while printing.
            "job": {
                "name": if file.is_empty() { Value::Null } else { json!(complete_base_name(file)) },
                "file": text_or_null(file),
                "progress": job.at("percentage").clone(),
                "remaining_minutes": if time_left.is_number() { json!((time_left.num() / 60.0).round() as i64) } else { Value::Null },
                "layer": job.at("layer").clone(),
                "total_layers": Value::Null,
                "stage": Value::Null,
                "speed_level": Value::Null,
            },
            "temperatures": {
                "bed": current.at("bed").clone(),
                "bed_target": target.at("bed").clone(),
                "nozzle": tool_at(current),
                "nozzle_target": tool_at(target),
                "chamber": Value::Null,
            },
            "fans": {},
            "errors": {
                "print_error": if state == "FAILED" { json!("SimplyPrint reports a printer error.") } else { Value::Null },
                "hms": Value::Null,
            },
            "filaments": [],
            // GetCameraSnapshot only returns pictures taken for print notifications, not a live frame.
            "camera": {"connected": false, "image": Value::Null, "captured_at": Value::Null,
                "error": "SimplyPrint's API has no live camera snapshot."},
            "capabilities": {"move": true, "speed": false, "camera": false, "z": "head"},
            "report": if s.row.is_null() { json!({}) } else { s.row.clone() },
        })
    }
}
