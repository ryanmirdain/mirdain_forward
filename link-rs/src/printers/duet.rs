//! RepRapFirmware 3 printers on Duet boards, standalone (rr_ requests) or with an SBC (DSF)
//! (DuetSender.cpp, DuetMonitor.cpp).

use super::prusa::common::{encode, reply, Reply};
use super::*;
use crate::json::{now_ms, parse, text_or_null, J};
use serde_json::{json, Map};
use std::sync::{Arc, Mutex};
use tokio::time::sleep;

const POLL_INTERVAL: Duration = Duration::from_millis(2000);
const RECONNECT_DELAY: Duration = Duration::from_millis(5000);

// rr_model keys polled on a standalone board; DSF returns the whole model at once. A dotted key
// returns one value, which keeps the large move object out of every poll.
const MODEL_KEYS: [&str; 6] = ["state", "job", "heat", "tools", "fans", "move.speedFactor"];

// RepRapFirmware's state.status values during a print, when jogging would ruin it.
const PRINTING_STATUSES: [&str; 6] = ["processing", "simulating", "pausing", "resuming", "changingTool", "cancelling"];

pub struct DuetSender;

impl Sender for DuetSender {
    fn create_monitor(&self, connection: &Value) -> Result<Option<Box<dyn Monitor>>, String> {
        Ok(Some(Box::new(DuetMonitor::new(connection)?)))
    }

    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

/// The local time as yyyy-MM-ddTHH:mm:ss, which rr_connect and rr_upload take.
fn local_time() -> String {
    let now = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).expect("clock after 1970").as_secs() as libc::time_t;
    let mut tm: libc::tm = unsafe { std::mem::zeroed() };
    #[cfg(unix)]
    unsafe {
        libc::localtime_r(&now, &mut tm);
    }
    #[cfg(windows)]
    unsafe {
        libc::localtime_s(&mut tm, &now);
    }
    format!(
        "{:04}-{:02}-{:02}T{:02}:{:02}:{:02}",
        tm.tm_year + 1900,
        tm.tm_mon + 1,
        tm.tm_mday,
        tm.tm_hour,
        tm.tm_min,
        tm.tm_sec
    )
}

/// A board's address and its HTTP session.
struct Board {
    origin: Address,
    // RepRapFirmware accepts any password when none is set; "reprap" is its documented default.
    password: String,
    session_key: String,
    sbc: bool,
}

impl Board {
    fn new(connection: &Value) -> Result<Self, String> {
        Ok(Self {
            origin: address(connection, 80)?,
            password: connection.at("password").as_str().unwrap_or("reprap").to_string(),
            session_key: String::new(),
            sbc: false,
        })
    }

    fn request(&self, method: reqwest::Method, path: &str, query: &str, timeout: Option<Duration>) -> reqwest::RequestBuilder {
        let mut url = self.origin.url("http", path);
        if !query.is_empty() {
            url = format!("{url}?{query}");
        }
        let mut request = http().request(method, url);
        if let Some(timeout) = timeout {
            request = request.timeout(timeout);
        }
        if !self.session_key.is_empty() {
            request = request.header("X-Session-Key", &self.session_key);
        }
        request
    }

    async fn get(&self, path: &str, query: &str) -> Reply {
        reply(self.request(reqwest::Method::GET, path, query, Some(Duration::from_secs(15))).send().await).await
    }

    /// The session key from rr_connect (a number) or DSF's /machine/connect.
    fn key_of(value: &Value) -> String {
        match value {
            Value::String(text) => text.clone(),
            Value::Number(n) => n.as_i64().map(|n| n.to_string()).unwrap_or_else(|| (n.as_f64().unwrap_or(0.0) as i64).to_string()),
            _ => String::new(),
        }
    }

    /// A standalone board answers rr_connect; a board with an SBC answers DSF's /machine/connect
    /// instead. Errs with the message to report.
    async fn connect(&mut self, busy_hint: &str) -> Result<(), String> {
        self.session_key.clear();
        let query = format!("password={}&time={}", encode(&self.password), encode(&local_time()));
        let reply = self.get("/rr_connect", &query).await;
        if reply.error.is_none() {
            self.sbc = false;
            let result = parse(&reply.body);
            let err = result.at("err").as_f64().map(|e| e as i64).unwrap_or(-1);
            if err != 0 {
                return Err(match err {
                    1 => "Duet rejected the password.".into(),
                    2 => format!("Duet has no free HTTP sessions. Close a browser tab running Duet Web Control{busy_hint}."),
                    _ => "Duet returned an unexpected connect response.".into(),
                });
            }
            if result.get("sessionKey").is_some() {
                self.session_key = Self::key_of(result.at("sessionKey"));
            }
            return Ok(());
        }
        self.sbc = true;
        let reply = self.get("/machine/connect", &format!("password={}", encode(&self.password))).await;
        if let Some(error) = reply.error {
            return Err(format!("Duet SBC connection failed (HTTP {}): {error}", reply.status));
        }
        self.session_key = Self::key_of(parse(&reply.body).at("sessionKey"));
        Ok(())
    }
}

fn failure(action: &str, reply: &Reply) -> Option<String> {
    reply.error.as_ref().map(|error| format!("Duet {action} failed (HTTP {}): {error}", reply.status))
}

async fn read_status(board: &Board) -> Result<String, SendError> {
    let reply = if board.sbc {
        board.get("/machine/status", "").await
    } else {
        board.get("/rr_model", "key=state&flags=d99f").await
    };
    if let Some(message) = failure("status request", &reply) {
        return Err(SendError::new(message));
    }
    let json = parse(&reply.body);
    // rr_model wraps the requested key in "result"; DSF returns the whole object model.
    let status = if board.sbc { json.at("state").at("status") } else { json.at("result").at("status") }.text().to_string();
    if status.is_empty() {
        return Err(SendError::new("Duet did not report its status. RepRapFirmware 3 or newer is required."));
    }
    Ok(status)
}

async fn send(mut file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let mut board = Board::new(connection)?;
    let stem: String = file.filename.chars().take(file.filename.chars().count().saturating_sub(6)).take(48).collect();
    file.filename = format!("{stem}-{}.gcode", random_hex8());
    progress.report(SendStage::Connecting, "Connecting to Duet…");
    board.connect(" and retry").await.map_err(SendError::new)?;

    progress.report(SendStage::Connecting, "Checking Duet printer…");
    let status = read_status(&board).await?;
    if status != "idle" {
        return Err(SendError::new(format!("Duet printer is busy or not ready ({status}). The current job was left running.")));
    }

    let target = format!("0:/gcodes/{}", file.filename);
    // Large uploads over the board's Wi-Fi exceed the 15-second request limit, so no timeout.
    let body = upload_body(file.data.clone(), progress.clone(), "Duet G-code");
    let request = if board.sbc {
        board.request(reqwest::Method::PUT, &format!("/machine/file/{target}"), "", None)
    } else {
        let query = format!("name={}&time={}", encode(&target), encode(&local_time()));
        board.request(reqwest::Method::POST, "/rr_upload", &query, None)
    };
    let reply = super::prusa::common::reply(request.header("Content-Type", "application/octet-stream").body(body).send().await).await;
    if let Some(message) = failure("upload", &reply) {
        return Err(SendError::new(message));
    }
    if !board.sbc && parse(&reply.body).at("err").as_f64().map(|e| e as i64).unwrap_or(-1) != 0 {
        return Err(SendError::new("Duet rejected the upload. Check the SD card."));
    }

    progress.report(SendStage::Starting, "Starting print…");
    let command = format!("M32 \"{target}\"");
    let reply = if board.sbc {
        let request = board.request(reqwest::Method::POST, "/machine/code", "", Some(Duration::from_secs(15)));
        super::prusa::common::reply(request.header("Content-Type", "text/plain").body(command).send().await).await
    } else {
        board.get("/rr_gcode", &format!("gcode={}", encode(&command))).await
    };
    if let Some(message) = failure("start command", &reply) {
        return Err(SendError::new(message));
    }
    // DSF replies with the command's output, which is empty unless M32 reported an error.
    let output = String::from_utf8_lossy(&reply.body).trim().to_string();
    if board.sbc && output.starts_with("Error") {
        return Err(SendError::new(format!("Uploaded, but Duet rejected the start: {output}")));
    }
    // rr_gcode only queues the command, so confirm the printer started from its status.
    for _ in 0..20 {
        sleep(Duration::from_millis(1000)).await;
        if read_status(&board).await? == "processing" {
            return Ok(());
        }
    }
    Err(SendError::new("Uploaded, but the print did not start within 20 seconds. Check the printer before retrying."))
}

#[derive(Default)]
struct State {
    retries: i64, // Reconnects since the printer last reported.
    reconnecting: bool,
    online: bool,
    cancel_after_pause: bool,
    report: Value, // The object model keys Forward reads.
    error: String,
    updated_at: i64,
}

/// Polls a RepRapFirmware 3 printer's object model, standalone (rr_ requests) or with an SBC
/// (DSF), as DuetSender connects to it. Duet boards have no camera.
pub struct DuetMonitor {
    board: Arc<tokio::sync::Mutex<Board>>,
    state: Arc<Mutex<State>>,
    tasks: Tasks,
}

impl DuetMonitor {
    pub fn new(connection: &Value) -> Result<Self, String> {
        Ok(Self {
            board: Arc::new(tokio::sync::Mutex::new(Board::new(connection)?)),
            state: Default::default(),
            tasks: Tasks::default(),
        })
    }
}

async fn poll(board: &Board) -> Result<Value, String> {
    if board.sbc {
        let reply = board.get("/machine/status", "").await;
        if let Some(message) = failure("status request", &reply) {
            return Err(message);
        }
        return Ok(parse(&reply.body));
    }
    // One key at a time: standalone boards serve few concurrent HTTP connections.
    let mut model = Map::new();
    for key in MODEL_KEYS {
        let reply = board.get("/rr_model", &format!("key={key}&flags=d99v")).await;
        if let Some(message) = failure("status request", &reply) {
            return Err(message);
        }
        let result = parse(&reply.body).at("result").clone();
        match key.split_once('.') {
            Some((parent, child)) => model.insert(parent.to_string(), json!({ child: result })),
            None => model.insert(key.to_string(), result),
        };
    }
    Ok(Value::Object(model))
}

async fn run(board: Arc<tokio::sync::Mutex<Board>>, state: Arc<Mutex<State>>) {
    let mut connected = false;
    loop {
        let result = {
            let mut board = board.lock().await;
            // Every reconnect opens a new session, since a failed poll is usually an expired one.
            let session = if connected { Ok(()) } else { board.connect("").await };
            match session {
                Ok(()) => poll(&board).await,
                Err(message) => Err(message),
            }
        };
        let result = result.and_then(|model| {
            let status = model.at("state").at("status").text().to_string();
            if status.is_empty() {
                Err("Duet did not report its status. RepRapFirmware 3 or newer is required.".to_string())
            } else {
                Ok((model, status))
            }
        });
        match result {
            Ok((model, status)) => {
                connected = true;
                let cancel = {
                    let mut state = state.lock().unwrap();
                    state.report = model;
                    state.online = true;
                    state.error.clear();
                    state.retries = 0;
                    state.updated_at = now_ms();
                    // RepRapFirmware cancels only a paused print, so stop pauses first and cancels here.
                    if state.cancel_after_pause && status == "paused" {
                        state.cancel_after_pause = false;
                        true
                    } else {
                        if !PRINTING_STATUSES.contains(&status.as_str()) {
                            state.cancel_after_pause = false;
                        }
                        false
                    }
                };
                if cancel {
                    tokio::spawn(send_gcode(board.clone(), state.clone(), vec!["M0".into()]));
                }
                sleep(POLL_INTERVAL).await;
            }
            Err(message) => {
                connected = false;
                {
                    let mut state = state.lock().unwrap();
                    state.online = false;
                    state.cancel_after_pause = false;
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

// Sent one line at a time, in order, so DSF (which runs each request as one code) and rr_gcode
// both take them. A failure only records the error.
async fn send_gcode(board: Arc<tokio::sync::Mutex<Board>>, state: Arc<Mutex<State>>, lines: Vec<String>) {
    for line in lines {
        let (reply, sbc) = {
            let board = board.lock().await;
            let reply = if board.sbc {
                // DSF answers when the code finishes; homing can take a while.
                let request = board.request(reqwest::Method::POST, "/machine/code", "", Some(Duration::from_secs(120)));
                reply(request.header("Content-Type", "text/plain").body(line.clone()).send().await).await
            } else {
                board.get("/rr_gcode", &format!("gcode={}", encode(&line))).await
            };
            (reply, board.sbc)
        };
        if let Some(message) = failure("command", &reply) {
            state.lock().unwrap().error = message;
            return;
        }
        // DSF replies with the code's output; rr_gcode only queues it and replies with buffer space.
        let output = String::from_utf8_lossy(&reply.body).trim().to_string();
        if sbc && output.starts_with("Error") {
            state.lock().unwrap().error = format!("{line}: {output}");
            return;
        }
    }
}

impl Monitor for DuetMonitor {
    fn start(&mut self) {
        self.tasks.spawn(run(self.board.clone(), self.state.clone()));
    }

    fn control(&self, command: &Value) -> Result<(), String> {
        let mut state = self.state.lock().unwrap();
        if !state.online {
            return Err("The printer is not connected yet.".into());
        }
        let action = command.at("action").text();
        let status = state.report.at("state").at("status").text().to_string();
        let printing = PRINTING_STATUSES.contains(&status.as_str());
        let gcode: Vec<String> = match action {
            "pause" => vec!["M25".into()],
            "resume" => vec!["M24".into()],
            "stop" => {
                if status == "paused" {
                    vec!["M0".into()]
                } else if status == "cancelling" {
                    return Ok(());
                } else if printing {
                    state.cancel_after_pause = true;
                    if status != "pausing" { vec!["M25".into()] } else { vec![] }
                } else {
                    return Err("The printer is not printing.".into());
                }
            }
            "speed" => {
                let level = command.at("level");
                let value = level.num();
                if !level.is_number() || value.fract() != 0.0 || !(1.0..=4.0).contains(&value) {
                    return Err("speed needs a level from 1 (silent) to 4 (ludicrous).".into());
                }
                if !printing && status != "paused" {
                    return Err("The printer is not printing.".into());
                }
                let percent = [50, 100, 124, 166];
                vec![format!("M220 S{}", percent[value as usize - 1])]
            }
            "home" | "move" => {
                // Jogging during a print would ruin it; RepRapFirmware restores the position after a pause.
                if printing {
                    return Err("The printer is printing. Pause or stop the print before moving it.".into());
                }
                if action == "home" {
                    vec!["G28".into()]
                } else {
                    let axis = command.at("axis").text();
                    let distance = command.at("distance").num();
                    let limit = if axis == "e" { 50.0 } else { 100.0 };
                    if !["x", "y", "z", "e"].contains(&axis)
                        || !command.at("distance").is_number()
                        || distance == 0.0
                        || distance.abs() > limit
                    {
                        return Err(format!("move needs an axis (x, y, z, or e) and a nonzero distance up to {limit} mm."));
                    }
                    let step = format!("{distance:.2}");
                    if axis == "e" {
                        vec!["M83".into(), format!("G1 E{step} F300")]
                    } else {
                        vec![
                            "G91".into(),
                            format!("G1 {}{step}{}", axis.to_uppercase(), if axis == "z" { " F600" } else { " F3000" }),
                            "G90".into(),
                        ]
                    }
                }
            }
            _ => return Err("action must be pause, resume, stop, home, move, or speed.".into()),
        };
        drop(state);
        if !gcode.is_empty() {
            tokio::spawn(send_gcode(self.board.clone(), self.state.clone(), gcode));
        }
        Ok(())
    }

    fn status(&self) -> Value {
        let s = self.state.lock().unwrap();
        let state = s.report.at("state");
        let job = s.report.at("job");
        let file = job.at("file");
        let heat = s.report.at("heat");
        let heaters = heat.at("heaters").items();
        let rrf_status = state.at("status").text();

        let gcode_state = match rrf_status {
            "idle" | "busy" | "off" => {
                // After a print RepRapFirmware keeps the last file's name and how it ended (3.4 and newer).
                if rrf_status == "idle" && job.at("lastFileName").is_string() {
                    json!(if job.at("lastFileAborted").flag() || job.at("lastFileCancelled").flag() { "FAILED" } else { "FINISH" })
                } else {
                    json!("IDLE")
                }
            }
            "pausing" | "paused" => json!("PAUSE"),
            "cancelling" | "halted" => json!("FAILED"),
            status if PRINTING_STATUSES.contains(&status) => json!("RUNNING"),
            _ => Value::Null,
        };

        // Heater indices of -1 mean none is configured; tools entries are null for unconfigured tools.
        let heater = |index: &Value| -> Value {
            if index.is_number() && index.int() >= 0 {
                heaters.get(index.int() as usize).filter(|h| h.is_object()).cloned().unwrap_or(Value::Null)
            } else {
                Value::Null
            }
        };
        let current = |h: &Value| if h.is_empty_object() { Value::Null } else { h.at("current").clone() };
        let target = |h: &Value| {
            if h.is_empty_object() {
                return Value::Null;
            }
            let mode = h.at("state").text();
            if mode == "off" { json!(0) } else { h.at(if mode == "standby" { "standby" } else { "active" }).clone() }
        };
        // The selected tool's first heater, or the first tool's when none is selected.
        let mut tool = &Value::Null;
        for candidate in s.report.at("tools").items() {
            if !candidate.is_empty_object() && (tool.is_empty_object() || candidate.get("number") == state.get("currentTool")) {
                tool = candidate;
            }
        }
        let first = |list: &Value| list.items().first().cloned().unwrap_or(Value::Null);
        let bed = heater(&first(heat.at("bedHeaters")));
        let chamber = heater(&first(heat.at("chamberHeaters")));
        let nozzle = heater(&first(tool.at("heaters")));

        let progress = if file.at("size").num() > 0.0 && job.at("filePosition").is_number() {
            crate::json::num((job.at("filePosition").num() / file.at("size").num() * 1000.0).round() / 10.0)
        } else {
            Value::Null
        };
        let times_left = job.at("timesLeft");
        let remaining = ["slicer", "file", "filament"]
            .iter()
            .find(|source| times_left.at(source).is_number())
            .map(|source| json!((times_left.at(source).num() / 60.0).round() as i64))
            .unwrap_or(Value::Null);
        let speed_factor = s.report.at("move").at("speedFactor");
        let speed_level = if speed_factor.is_number() {
            // RepRapFirmware 3 reports a fraction (1 is 100 %).
            let percent = speed_factor.num() * 100.0;
            let levels = [50.0, 100.0, 124.0, 166.0];
            let mut nearest = 0;
            for i in 1..4 {
                if (percent - levels[i]).abs() < (percent - levels[nearest]).abs() {
                    nearest = i;
                }
            }
            json!(nearest + 1)
        } else {
            Value::Null
        };
        let file_name = file.at("fileName").text();
        // QFileInfo::completeBaseName: the name without its directory and last extension.
        let base = file_name.rsplit('/').next().unwrap_or("");
        let base = base.rfind('.').map(|at| &base[..at]).unwrap_or(base);

        let mut fans = Map::new();
        for (i, fan) in s.report.at("fans").items().iter().enumerate() {
            if fan.is_empty_object() {
                continue;
            }
            let name = fan.at("name").text();
            fans.insert(if name.is_empty() { format!("fan{i}") } else { name.to_string() }, fan.at("requestedValue").clone());
        }

        json!({
            "connected": s.online,
            "retrying": !s.online && (s.retries > 0 || s.reconnecting),
            "attempt": s.retries,
            "error": text_or_null(&s.error),
            "updated_at": if s.updated_at != 0 { json!(s.updated_at) } else { Value::Null },
            "state": gcode_state,
            "job": {
                "name": if file_name.is_empty() { Value::Null } else { json!(base) },
                "file": text_or_null(file_name),
                "progress": progress,
                "remaining_minutes": remaining,
                "layer": job.at("layer").clone(),
                "total_layers": if file.at("numLayers").int() > 0 { file.at("numLayers").clone() } else { Value::Null },
                "stage": Value::Null,
                "speed_level": speed_level,
            },
            "temperatures": {
                "bed": current(&bed),
                "bed_target": target(&bed),
                "nozzle": current(&nozzle),
                "nozzle_target": target(&nozzle),
                "chamber": current(&chamber),
            },
            "fans": fans,
            "errors": {
                "print_error": if rrf_status == "halted" { json!("The printer is halted (emergency stop). Reset it before printing.") } else { Value::Null },
                "hms": Value::Null,
            },
            "filaments": [],
            "camera": {"connected": false, "image": Value::Null, "captured_at": Value::Null, "error": Value::Null},
            "capabilities": {"move": true, "speed": true, "camera": false, "z": "head"},
            "report": if s.report.is_null() { json!({}) } else { s.report.clone() },
        })
    }
}
