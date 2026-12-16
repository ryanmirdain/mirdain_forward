//! Printers attached to an OctoPrint server, through its REST API (OctoPrintSender.cpp,
//! OctoPrintMonitor.cpp).

use super::*;
use crate::json::{now_ms, parse, text_or_null, J};
use serde_json::json;
use std::sync::{Arc, Mutex};
use tokio::time::sleep;

const POLL_INTERVAL: Duration = Duration::from_millis(2000);
// After a failed poll, wait this long before polling again.
const RECONNECT_DELAY: Duration = Duration::from_millis(5000);
const SNAPSHOT_INTERVAL: Duration = Duration::from_millis(1500);

pub struct OctoPrintSender;

impl Sender for OctoPrintSender {
    fn create_monitor(&self, connection: &Value) -> Result<Option<Box<dyn Monitor>>, String> {
        Ok(Some(Box::new(OctoPrintMonitor::new(connection)?)))
    }

    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

struct Api {
    origin: Address,
    api_key: String,
}

impl Api {
    fn new(connection: &Value) -> Result<Self, String> {
        let origin = address(connection, 80)?;
        let api_key = connection.at("api_key").text().trim().to_string();
        if api_key.is_empty() {
            return Err("OctoPrint requires api_key (Settings > Application Keys or API).".into());
        }
        Ok(Self { origin, api_key })
    }

    fn request(&self, method: reqwest::Method, path: &str, timeout: Option<Duration>) -> reqwest::RequestBuilder {
        let mut request = http()
            .request(method, self.origin.url("http", path))
            .header("Accept", "application/json")
            .header("X-Api-Key", &self.api_key);
        if let Some(timeout) = timeout {
            request = request.timeout(timeout);
        }
        request
    }
}

fn key_hint(status: u16) -> &'static str {
    if status == 403 { " Check the OctoPrint API key." } else { "" }
}

/// GET with HTTP 409 passed through: OctoPrint uses it for a printer that is not connected.
/// Returns the status, the body, and a message when the request failed.
async fn get(api: &Api, path: &str, timeout: Duration) -> (u16, Value, String) {
    let result = api.request(reqwest::Method::GET, path, Some(timeout)).send().await;
    let status = status_of(&result);
    match result {
        Ok(response) => {
            let ok = response.status().is_success();
            let reason = response.status().canonical_reason().unwrap_or("").to_string();
            let body = parse(&response.bytes().await.unwrap_or_default());
            let failure = if ok || status == 409 {
                String::new()
            } else {
                format!(
                    "OctoPrint request failed (HTTP {status}): Error transferring - server replied: {reason}{}",
                    key_hint(status)
                )
            };
            (status, body, failure)
        }
        Err(error) => (
            status,
            Value::Null,
            format!("OctoPrint request failed (HTTP {status}): {}{}", error_string(&error), key_hint(status)),
        ),
    }
}

async fn send(mut file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let api = Api::new(connection)?;
    let stem: String = file.filename.chars().take(file.filename.chars().count().saturating_sub(6)).take(48).collect();
    file.filename = format!("{stem}-{}.gcode", random_hex8());
    progress.report(SendStage::Connecting, "Connecting to OctoPrint…");
    let (_, _, failure) = get(&api, "/api/version", Duration::from_secs(15)).await;
    if !failure.is_empty() {
        return Err(SendError::new(failure));
    }
    progress.report(SendStage::Connecting, "Checking OctoPrint printer…");
    let (status, printer, failure) = get(&api, "/api/printer", Duration::from_secs(15)).await;
    if !failure.is_empty() {
        return Err(SendError::new(failure));
    }
    if status == 409 {
        return Err(SendError::new("OctoPrint is not connected to the printer. Connect it in OctoPrint before sending."));
    }
    let flags = printer.at("state").at("flags");
    let ready = flags.at("operational").flag()
        && flags.at("ready").as_bool().unwrap_or(true)
        && !flags.at("printing").flag()
        && !flags.at("paused").flag()
        && !flags.at("pausing").flag()
        && !flags.at("cancelling").flag()
        && !flags.at("error").flag();
    if !ready {
        return Err(SendError::new("OctoPrint printer is busy or not ready to print. The current job was left running."));
    }

    let form = reqwest::multipart::Form::new()
        .text("select", "true")
        .text("print", "true")
        .part("file", upload_part(file.data.clone(), &file.filename, progress.clone(), "OctoPrint G-code"));
    // Large uploads on a Raspberry Pi exceed the 15-second request limit, so no timeout.
    let result = api.request(reqwest::Method::POST, "/api/files/local", None).multipart(form).send().await;
    let status = status_of(&result);
    let response = match result.and_then(|r| r.error_for_status()) {
        Ok(response) => response,
        Err(error) => {
            return Err(SendError::new(format!("OctoPrint upload failed (HTTP {status}): {}", error_string(&error))));
        }
    };
    // effectivePrint is false when OctoPrint stored the file but could not start it.
    let result = parse(&response.bytes().await.unwrap_or_default());
    if result.at("effectivePrint").as_bool().unwrap_or(result.at("done").flag()) {
        Ok(())
    } else {
        Err(SendError::new("Uploaded, but OctoPrint did not start the print. Check the printer before retrying."))
    }
}

struct State {
    retries: i64, // Reconnects since the printer last reported.
    reconnecting: bool,
    online: bool, // The last poll reached a printer connected to OctoPrint.
    job: Value,     // GET /api/job
    printer: Value, // GET /api/printer
    error: String,
    updated_at: i64,
    speed_level: i64, // OctoPrint doesn't report the feed rate, so this is the last one set.
    camera_chosen: bool,
    camera_available: bool,
    frame: Vec<u8>,
    frame_at: i64,
    camera_connected: bool,
    camera_error: String,
}

/// Polls an OctoPrint server's job and printer state over its REST API, and its webcam's snapshot
/// for camera frames.
pub struct OctoPrintMonitor {
    api: Arc<Api>,
    state: Arc<Mutex<State>>,
    tasks: Tasks,
}

impl OctoPrintMonitor {
    pub fn new(connection: &Value) -> Result<Self, String> {
        Ok(Self {
            api: Arc::new(Api::new(connection)?),
            state: Arc::new(Mutex::new(State {
                retries: 0,
                reconnecting: false,
                online: false,
                job: json!({}),
                printer: json!({}),
                error: String::new(),
                updated_at: 0,
                speed_level: 2,
                camera_chosen: false,
                camera_available: false,
                frame: Vec::new(),
                frame_at: 0,
                camera_connected: false,
                camera_error: String::new(),
            })),
            tasks: Tasks::default(),
        })
    }
}

/// One poll; Ok when the printer reported.
async fn poll(api: &Api, state: &Mutex<State>) -> Result<(), String> {
    let (_, job_report, failure) = get(api, "/api/job", Duration::from_secs(10)).await;
    if !failure.is_empty() {
        return Err(failure);
    }
    let (status, printer_report, failure) = get(api, "/api/printer", Duration::from_secs(10)).await;
    if !failure.is_empty() {
        return Err(failure);
    }
    let mut state = state.lock().unwrap();
    state.job = job_report.clone();
    // 409: OctoPrint isn't operational, either unconnected or in an error state, which the job
    // report still describes.
    if status == 409 {
        state.printer = json!({});
        let job_state = job_report.at("state").text();
        let job_error = job_report.at("error").text();
        if !job_error.is_empty() {
            return Err(format!("OctoPrint reports a printer error: {job_error}"));
        }
        if job_state.starts_with("Error") || job_state.starts_with("Offline after error") {
            return Err(format!("OctoPrint reports: {job_state}"));
        }
        return Err("OctoPrint is not connected to the printer. Connect it in OctoPrint.".into());
    }
    state.printer = printer_report;
    state.online = true;
    state.error.clear();
    state.retries = 0;
    state.updated_at = now_ms();
    Ok(())
}

// Settings only say whether there's a webcam to show: frames come from OctoPrint's own snapshot
// route, /downloads/camera/current (1.8+), which takes the API key, works for webcam plugins with
// no snapshot URL, and handles 1.11's snapshot authentication. Settings' webcam object is empty
// without the WEBCAM permission. True when there's a camera to take snapshots from.
async fn choose_camera(api: &Api, state: &Mutex<State>) -> bool {
    let (_, settings, failure) = get(api, "/api/settings", Duration::from_secs(10)).await;
    let mut state = state.lock().unwrap();
    if state.camera_chosen {
        return false;
    }
    if !failure.is_empty() {
        state.camera_error = failure; // Asked again after the next poll.
        return false;
    }
    state.camera_chosen = true;
    let webcam = settings.at("webcam");
    if webcam.is_empty_object() {
        state.camera_error = "OctoPrint's API key lacks the webcam permission.".into();
        return false;
    }
    if !webcam.at("webcamEnabled").as_bool().unwrap_or(true) {
        state.camera_error = "The webcam is disabled in OctoPrint.".into();
        return false;
    }
    // 1.9+ lists webcams; 1.8 has only the one snapshotUrl.
    let can_snapshot = !webcam.at("snapshotUrl").text().is_empty()
        || webcam.at("webcams").items().iter().any(|value| value.at("canSnapshot").flag());
    if !can_snapshot {
        state.camera_error = "OctoPrint has no webcam that takes snapshots (Settings > Webcam & Timelapse).".into();
        return false;
    }
    state.camera_available = true;
    true
}

async fn snapshots(api: Arc<Api>, state: Arc<Mutex<State>>) {
    loop {
        let result = api.request(reqwest::Method::GET, "/downloads/camera/current", Some(Duration::from_secs(5))).send().await;
        let status = status_of(&result);
        let outcome = match result.and_then(|r| r.error_for_status()) {
            Ok(response) => response.bytes().await.map_err(|e| error_string(&e)),
            Err(error) => Err(error_string(&error)),
        };
        let connected = {
            let mut state = state.lock().unwrap();
            match outcome {
                Ok(bytes) if !bytes.is_empty() => {
                    state.frame = bytes.to_vec();
                    state.frame_at = now_ms();
                    state.camera_error.clear();
                    state.camera_connected = true;
                }
                outcome => {
                    state.camera_connected = false;
                    state.camera_error = match status {
                        404 => "OctoPrint has no webcam that takes snapshots.".into(),
                        403 => "OctoPrint's API key lacks the webcam permission.".into(),
                        _ => format!("OctoPrint's webcam snapshot failed: {}", outcome.err().unwrap_or_default()),
                    };
                }
            }
            state.camera_connected
        };
        sleep(if connected { SNAPSHOT_INTERVAL } else { RECONNECT_DELAY }).await;
    }
}

async fn run(api: Arc<Api>, state: Arc<Mutex<State>>) {
    let mut snapshot: Option<AbortOnDrop> = None;
    loop {
        match poll(&api, &state).await {
            Ok(()) => {
                if !state.lock().unwrap().camera_chosen && choose_camera(&api, &state).await && snapshot.is_none() {
                    snapshot = Some(AbortOnDrop::spawn(snapshots(api.clone(), state.clone())));
                }
                sleep(POLL_INTERVAL).await;
            }
            Err(message) => {
                {
                    let mut state = state.lock().unwrap();
                    state.online = false;
                    state.error = message;
                    state.reconnecting = true;
                }
                sleep(RECONNECT_DELAY).await;
                let mut state = state.lock().unwrap();
                state.reconnecting = false;
                state.retries += 1;
            }
        }
    }
}

// Maps OctoPrint's state flags, or its state text when the printer is not connected, to the
// contract's Bambu names. A finished job stays FINISH until another file is selected, as on Bambu.
fn printer_state(state: &State) -> &'static str {
    let printer_state = state.printer.at("state");
    let flags = printer_state.at("flags");
    let text = printer_state.at("text").as_str().unwrap_or(state.job.at("state").text());
    let flag = |name: &str| flags.at(name).flag();
    if flag("error") || text.starts_with("Error") || text.starts_with("Offline after error") {
        return "FAILED";
    }
    if flag("cancelling") || text.starts_with("Cancelling") {
        return "FAILED";
    }
    if flag("paused") || text.starts_with("Paused") {
        return "PAUSE";
    }
    if text.starts_with("Starting") {
        return "PREPARE";
    }
    if flag("printing")
        || flag("pausing")
        || flag("finishing")
        || text.starts_with("Printing")
        || text.starts_with("Pausing")
        || text.starts_with("Finishing")
    {
        return "RUNNING";
    }
    if flag("operational") || text.starts_with("Operational") {
        return if state.job.at("progress").at("completion").num() >= 100.0 { "FINISH" } else { "IDLE" };
    }
    ""
}

impl Monitor for OctoPrintMonitor {
    fn start(&mut self) {
        self.tasks.spawn(run(self.api.clone(), self.state.clone()));
    }

    fn control(&self, command: &Value) -> Result<(), String> {
        let state = self.state.lock().unwrap();
        if !state.online || state.updated_at == 0 {
            return Err("The printer is not connected yet.".into());
        }
        let action = command.at("action").text();
        let current = printer_state(&state);
        let mut chosen_speed = None;
        let (path, body) = match action {
            "pause" | "resume" => ("/api/job", json!({"command": "pause", "action": action})),
            "stop" => ("/api/job", json!({"command": "cancel"})),
            "speed" => {
                let level = command.at("level");
                let value = level.num();
                if !level.is_number() || value.fract() != 0.0 || !(1.0..=4.0).contains(&value) {
                    return Err("speed needs a level from 1 (silent) to 4 (ludicrous).".into());
                }
                if !["RUNNING", "PAUSE", "PREPARE"].contains(&current) {
                    return Err("The printer is not printing.".into());
                }
                let factors = [50, 100, 124, 166];
                chosen_speed = Some(value as i64);
                ("/api/printer/printhead", json!({"command": "feedrate", "factor": factors[value as usize - 1]}))
            }
            "home" | "move" => {
                // Jogging during a print would ruin it; while paused the firmware restores the position.
                if current == "RUNNING" || current == "PREPARE" {
                    return Err("The printer is printing. Pause or stop the print before moving it.".into());
                }
                if action == "home" {
                    ("/api/printer/printhead", json!({"command": "home", "axes": ["x", "y", "z"]}))
                } else {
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
                    if axis == "e" {
                        ("/api/printer/tool", json!({"command": "extrude", "amount": distance}))
                    } else {
                        ("/api/printer/printhead", json!({"command": "jog", axis: distance, "absolute": false}))
                    }
                }
            }
            _ => return Err("action must be pause, resume, stop, home, move, or speed.".into()),
        };
        drop(state);
        let api = self.api.clone();
        let state = self.state.clone();
        tokio::spawn(async move {
            let result = api
                .request(reqwest::Method::POST, path, Some(Duration::from_secs(10)))
                .header("Content-Type", "application/json")
                .body(crate::json::compact(&body))
                .send()
                .await;
            let status = status_of(&result);
            let reason = match result {
                Ok(response) if response.status().is_success() => {
                    if let Some(level) = chosen_speed {
                        state.lock().unwrap().speed_level = level;
                    }
                    return;
                }
                // OctoPrint explains a rejected command (409 while printing, for example) in the body.
                Ok(response) => {
                    let canonical = response.status().canonical_reason().unwrap_or("").to_string();
                    let bytes = response.bytes().await.unwrap_or_default();
                    let mut reason = parse(&bytes).at("error").text().to_string();
                    if reason.is_empty() {
                        reason = String::from_utf8_lossy(&bytes).trim().chars().take(200).collect();
                    }
                    if reason.is_empty() {
                        reason = format!("Error transferring - server replied: {canonical}");
                    }
                    reason
                }
                Err(error) => error_string(&error),
            };
            state.lock().unwrap().error = format!("OctoPrint rejected {path} (HTTP {status}): {reason}");
        });
        Ok(())
    }

    fn status(&self) -> Value {
        let s = self.state.lock().unwrap();
        let connected = s.online && s.updated_at != 0;
        let file = s.job.at("job").at("file");
        let progress = s.job.at("progress");
        let time_left = progress.at("printTimeLeft");
        let temperature = s.printer.at("temperature");
        let heater = |name: &str, field: &str| temperature.at(name).at(field).clone();
        let mut print_error = s.printer.at("state").at("error").text();
        if print_error.is_empty() {
            print_error = s.job.at("error").text();
        }
        let current = printer_state(&s);
        json!({
            "connected": connected,
            // Waiting to poll again, or polling, after a failed poll; attempt counts the polls since
            // the printer last reported.
            "retrying": !connected && (s.retries > 0 || s.reconnecting),
            "attempt": s.retries,
            "error": text_or_null(&s.error),
            "updated_at": if s.updated_at != 0 { json!(s.updated_at) } else { Value::Null },
            "state": text_or_null(current),
            "job": {
                "name": if file.get("display").is_some() { file.at("display").clone() } else { file.at("name").clone() },
                "file": if file.get("path").is_some() { file.at("path").clone() } else { file.at("name").clone() },
                "progress": progress.at("completion").clone(),
                "remaining_minutes": if time_left.is_number() { crate::json::num((time_left.num() / 60.0).round()) } else { Value::Null },
                "layer": Value::Null,
                "total_layers": Value::Null,
                "stage": Value::Null,
                "speed_level": s.speed_level,
            },
            "temperatures": {
                "bed": heater("bed", "actual"),
                "bed_target": heater("bed", "target"),
                "nozzle": heater("tool0", "actual"),
                "nozzle_target": heater("tool0", "target"),
                "chamber": heater("chamber", "actual"),
            },
            "fans": {},
            "errors": {"print_error": text_or_null(print_error), "hms": Value::Null},
            "filaments": [],
            "camera": camera_status(&s.frame, s.frame_at, s.camera_connected, &s.camera_error),
            "capabilities": {"move": true, "speed": true, "camera": s.camera_available, "z": "head"},
            "report": {"job": s.job, "printer": s.printer},
        })
    }
}
