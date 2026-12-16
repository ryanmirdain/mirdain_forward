//! Marlin printers with an ESP3D Wi-Fi module (Esp3dSender.cpp, Esp3dMonitor.cpp), which writes
//! uploads to the printer's SD card.

use super::*;
use crate::json::{num, now_ms, text_or_null, J};
use futures_util::StreamExt;
use regex::Regex;
use serde_json::{json, Map};
use std::sync::{Arc, Mutex};
use tokio::time::sleep;
use tokio_tungstenite::tungstenite::client::IntoClientRequest;
use tokio_tungstenite::tungstenite::Message;

// After a failed or dropped connection, wait this long before connecting again.
const RECONNECT_DELAY: Duration = Duration::from_millis(5000);
const POLL_INTERVAL: Duration = Duration::from_millis(2000);
const STALL_TIMEOUT: Duration = Duration::from_millis(15000);
// Feed-rate percentages for the contract's speed levels 1-4.
const SPEED_PERCENT: [i64; 4] = [50, 100, 124, 166];

pub struct Esp3dSender;

impl Sender for Esp3dSender {
    fn create_monitor(&self, connection: &Value) -> Result<Option<Box<dyn Monitor>>, String> {
        Ok(Some(Box::new(Esp3dMonitor::new(connection)?)))
    }

    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

fn query_encode(text: &str) -> String {
    text.bytes()
        .map(|b| if b.is_ascii_alphanumeric() || b"-._~".contains(&b) { (b as char).to_string() } else { format!("%{b:02X}") })
        .collect()
}

/// Sends one G-code line through /command?plain= and gives the module's reply text.
async fn command(origin: &Address, gcode: &str) -> Result<Vec<u8>, String> {
    let url = format!("{}?plain={}", origin.url("http", "/command"), query_encode(gcode));
    let result = http().get(url).timeout(Duration::from_secs(15)).send().await.and_then(|r| r.error_for_status());
    let response = result.map_err(|e| format!("ESP3D command {gcode} failed: {}", error_string(&e)))?;
    Ok(response.bytes().await.unwrap_or_default().to_vec())
}

async fn send(mut file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let origin = address(connection, 80)?;
    // ESP3D and Marlin's SD support need 8.3 names; longer names can crash the firmware.
    // 8.3 names: a Mirdain task's token, or a random one, takes the whole name.
    let token = if file.job_token.is_empty() { random_hex8()[..6].to_string() } else { file.job_token.clone() };
    file.filename = format!("MF{}.GCO", token.to_uppercase());
    progress.report(SendStage::Connecting, "Checking printer through ESP3D…");
    // Marlin answers M27 with "SD printing byte …" or "Not SD printing"; ESP3D versions that don't
    // relay the reply return neither, and the check is then skipped.
    let reply = String::from_utf8_lossy(&command(&origin, "M27").await?).to_lowercase();
    if reply.contains("sd printing byte") {
        return Err(SendError::new("The printer is printing from its SD card. The current job was left running."));
    }

    let form = reqwest::multipart::Form::new()
        .part("file", upload_part(file.data.clone(), &file.filename, progress.clone(), "ESP3D G-code"));
    // No transfer timeout: serial SD writes are slow.
    let result = http().post(origin.url("http", "/upload_serial")).multipart(form).send().await;
    let status = status_of(&result);
    if let Err(error) = result.and_then(|r| r.error_for_status()) {
        return Err(SendError::new(format!("ESP3D upload failed (HTTP {status}): {}", error_string(&error))));
    }
    progress.report(SendStage::Starting, "Starting print…");
    // The printer doesn't accept commands immediately after an SD transfer.
    sleep(Duration::from_millis(1500)).await;
    command(&origin, &format!("M23 {}", file.filename)).await?;
    command(&origin, "M24").await?;
    Ok(())
}

struct State {
    socket_connected: bool,
    reconnecting: bool,
    retries: i64, // Reconnects since the printer last reported.
    buffer: Vec<u8>, // Serial output up to the next line break.
    report: Map<String, Value>, // What the replies said: temperatures, sd, file, position, feedrate.
    error: String,
    updated_at: i64,
    // No printer reply until then: the socket is dead or no longer ours.
    stall_at: tokio::time::Instant,
}

impl State {
    fn state(&self) -> &'static str {
        // Marlin's M27 reports a paused SD print as printing, so PAUSE can't be told apart.
        match self.report.get("sd_printing") {
            None => "",
            Some(printing) if printing.flag() => "RUNNING",
            Some(_) => "IDLE",
        }
    }

    fn receive(&mut self, bytes: &[u8]) {
        self.buffer.extend_from_slice(bytes);
        loop {
            let end = match self.buffer.iter().position(|&b| b == b'\n').or_else(|| self.buffer.iter().position(|&b| b == b'\r')) {
                Some(end) => end,
                None => break,
            };
            let line: String = self.buffer[..end].iter().map(|&b| b as char).collect();
            self.buffer.drain(..=end);
            self.parse(line.trim());
        }
    }

    // Marlin replies: "ok T:210.0 /210.0 B:60.0 /60.0 @:127", "SD printing byte 1234/56789",
    // "Not SD printing", "Current file: NAME", "X:10.00 Y:20.00 Z:0.30 E:0.00 Count …", "FR:100%".
    fn parse(&mut self, line: &str) {
        static TEMPERATURE: LazyLock<Regex> =
            LazyLock::new(|| Regex::new(r"(?:^|\s)([TBC]):\s*(-?\d+(?:\.\d+)?)\s*/\s*(-?\d+(?:\.\d+)?)").unwrap());
        static SD_BYTE: LazyLock<Regex> = LazyLock::new(|| Regex::new(r"SD printing byte (\d+)\s*/\s*(\d+)").unwrap());
        static POSITION: LazyLock<Regex> = LazyLock::new(|| {
            Regex::new(r"^X:\s*(-?[\d.]+)\s+Y:\s*(-?[\d.]+)\s+Z:\s*(-?[\d.]+)(?:\s+E:\s*(-?[\d.]+))?").unwrap()
        });
        static FEEDRATE: LazyLock<Regex> = LazyLock::new(|| Regex::new(r"FR:\s*(\d+)%").unwrap());
        let number = |text: &str| num(text.parse::<f64>().unwrap_or(0.0));
        let mut reported = false;
        if line.contains("T:") {
            let mut temperatures = Map::new();
            for capture in TEMPERATURE.captures_iter(line) {
                let key = &capture[1];
                if temperatures.contains_key(key) {
                    continue; // The first T is the active tool.
                }
                temperatures.insert(key.to_string(), number(&capture[2]));
                temperatures.insert(format!("{key}_target"), number(&capture[3]));
            }
            if temperatures.contains_key("T") {
                self.report.insert("temperatures".into(), Value::Object(temperatures));
                reported = true;
            }
        }
        if let Some(capture) = SD_BYTE.captures(line) {
            self.report.insert("sd_printing".into(), json!(true));
            self.report.insert("sd_byte".into(), number(&capture[1]));
            self.report.insert("sd_total".into(), number(&capture[2]));
            reported = true;
        } else if line.to_lowercase().contains("not sd printing") {
            self.report.insert("sd_printing".into(), json!(false));
            self.report.remove("sd_byte");
            self.report.remove("sd_total");
            self.report.remove("file");
            reported = true;
        } else if let Some(file) = line.strip_prefix("Current file:") {
            let file = file.trim();
            if file != "(no file)" {
                self.report.insert("file".into(), json!(file));
            }
            reported = true;
        } else if let Some(capture) = POSITION.captures(line) {
            self.report.insert(
                "position".into(),
                json!({"x": number(&capture[1]), "y": number(&capture[2]), "z": number(&capture[3]),
                    "e": capture.get(4).map(|e| number(e.as_str())).unwrap_or(Value::Null)}),
            );
            reported = true;
        } else if let Some(capture) = FEEDRATE.captures(line) {
            self.report.insert("feedrate".into(), json!(capture[1].parse::<i64>().unwrap_or(0)));
            reported = true;
        }
        if !reported {
            return;
        }
        self.error.clear();
        self.retries = 0;
        self.updated_at = now_ms();
        self.stall_at = tokio::time::Instant::now() + STALL_TIMEOUT;
    }
}

/// Polls a Marlin printer behind an ESP3D module. ESP3D's /command only forwards G-code; the
/// firmware's replies reach clients on the WebUI terminal WebSocket, so the monitor holds that
/// socket and parses M105, M27, M114, and M220 replies from it. Older modules that answer /command
/// with the reply text are parsed the same way.
pub struct Esp3dMonitor {
    origin: Address,
    terminal: String,
    state: Arc<Mutex<State>>,
    tasks: Tasks,
}

impl Esp3dMonitor {
    pub fn new(connection: &Value) -> Result<Self, String> {
        let origin = address(connection, 80)?;
        // Arduino builds serve the terminal socket on the HTTP port + 1; ESP-IDF builds serve it on
        // the HTTP port itself, which websocket_port can name.
        let terminal = connection_address(connection, origin.port.wrapping_add(1), "websocket_port")?.url("ws", "/ws");
        let state = State {
            socket_connected: false,
            reconnecting: false,
            retries: 0,
            buffer: Vec::new(),
            report: Map::new(),
            error: String::new(),
            updated_at: 0,
            stall_at: tokio::time::Instant::now(),
        };
        Ok(Self { origin, terminal, state: Arc::new(Mutex::new(state)), tasks: Tasks::default() })
    }
}

/// Sends lines one at a time through /command, in order, parsing each reply. Errs on the first
/// failure, which is also the monitor's error.
async fn send_lines(origin: &Address, state: &Mutex<State>, lines: Vec<String>) -> Result<(), ()> {
    for gcode in lines {
        match command(origin, &gcode).await {
            Ok(mut reply) => {
                reply.push(b'\n');
                state.lock().unwrap().receive(&reply);
            }
            Err(error) => {
                state.lock().unwrap().error = error;
                return Err(());
            }
        }
    }
    Ok(())
}

// A failed poll drops the connection.
async fn poll(origin: Address, state: Arc<Mutex<State>>) {
    let mut ticks = tokio::time::interval(POLL_INTERVAL);
    ticks.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
    loop {
        ticks.tick().await;
        let mut lines: Vec<String> = ["M105", "M27", "M114", "M220"].map(String::from).to_vec();
        {
            let s = state.lock().unwrap();
            // Marlin's M27 C names the open file; ask once per print.
            if s.report.get("sd_printing").is_some_and(J::flag) && !s.report.contains_key("file") {
                lines.push("M27 C".into());
            }
        }
        if send_lines(&origin, &state, lines).await.is_err() {
            return;
        }
    }
}

async fn run(origin: Address, terminal: String, state: Arc<Mutex<State>>) {
    let mut first = true;
    loop {
        if !first {
            state.lock().unwrap().reconnecting = true;
            sleep(RECONNECT_DELAY).await;
            let mut s = state.lock().unwrap();
            s.reconnecting = false;
            s.retries += 1;
        }
        first = false;
        state.lock().unwrap().buffer.clear();
        // ESP3D 3.x names its terminal subprotocol webui-v3; 2.x names it arduino.
        let mut request = terminal.as_str().into_client_request().expect("valid terminal URL");
        request.headers_mut().insert("Sec-WebSocket-Protocol", "webui-v3, arduino".parse().unwrap());
        let socket = match tokio_tungstenite::connect_async(request).await {
            Ok((socket, _)) => socket,
            Err(error) => {
                state.lock().unwrap().error = format!("ESP3D connection failed: {error}");
                continue;
            }
        };
        let (_write, mut read) = socket.split();
        {
            let mut s = state.lock().unwrap();
            s.socket_connected = true;
            s.stall_at = tokio::time::Instant::now() + STALL_TIMEOUT;
        }
        let mut poller = AbortOnDrop::spawn(poll(origin.clone(), state.clone()));
        let mut stall_check = tokio::time::interval(Duration::from_millis(500));
        loop {
            tokio::select! {
                message = read.next() => match message {
                    // ESP3D 3.x streams serial output in binary frames; 2.x versions use either kind.
                    Some(Ok(Message::Binary(bytes))) => state.lock().unwrap().receive(&bytes),
                    Some(Ok(Message::Text(text))) => {
                        let mut bytes = text.as_bytes().to_vec();
                        bytes.push(b'\n');
                        state.lock().unwrap().receive(&bytes);
                    }
                    Some(Ok(Message::Close(_))) | None => break,
                    Some(Ok(_)) => {}
                    Some(Err(error)) => {
                        state.lock().unwrap().error = format!("ESP3D connection failed: {error}");
                        break;
                    }
                },
                _ = &mut poller.0 => break,
                _ = stall_check.tick() => {
                    let mut s = state.lock().unwrap();
                    if tokio::time::Instant::now() >= s.stall_at {
                        s.error = "ESP3D relayed no printer replies for 15 seconds.".into();
                        break;
                    }
                }
            }
        }
        drop(poller);
        let mut s = state.lock().unwrap();
        s.socket_connected = false;
        // A newer WebUI client takes the terminal socket over and the module closes this one.
        if s.error.is_empty() {
            s.error = "ESP3D disconnected. Reconnecting…".into();
        }
    }
}

/// QFileInfo::completeBaseName: the file name without its directory and last suffix.
fn complete_base_name(path: &str) -> String {
    let name = path.rsplit('/').next().unwrap_or("");
    match name.rfind('.') {
        Some(at) => name[..at].to_string(),
        None => name.to_string(),
    }
}

impl Monitor for Esp3dMonitor {
    fn start(&mut self) {
        self.tasks.spawn(run(self.origin.clone(), self.terminal.clone(), self.state.clone()));
    }

    fn control(&self, command: &Value) -> Result<(), String> {
        let s = self.state.lock().unwrap();
        if !s.socket_connected || s.updated_at == 0 {
            return Err("The printer is not connected yet.".into());
        }
        let lines: Vec<String> = match command.at("action").text() {
            "pause" => vec!["M25".into()],
            "resume" => vec!["M24".into()],
            "stop" => vec!["M524".into()], // Marlin's abort SD print.
            "speed" => {
                let level = command.at("level");
                let value = level.num();
                if !level.is_number() || value.fract() != 0.0 || !(1.0..=4.0).contains(&value) {
                    return Err("speed needs a level from 1 (silent) to 4 (ludicrous).".into());
                }
                if s.state() != "RUNNING" {
                    return Err("The printer is not printing.".into());
                }
                vec![format!("M220 S{}", SPEED_PERCENT[value as usize - 1])]
            }
            action @ ("home" | "move") => {
                // A paused SD print also reads as RUNNING, so jogging waits until the print is stopped.
                if s.state() == "RUNNING" {
                    return Err("The printer is printing. Stop the print before moving it.".into());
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
                        return Err(format!(
                            "move needs an axis (x, y, z, or e) and a nonzero distance up to {limit} mm."
                        ));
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
        drop(s);
        let origin = self.origin.clone();
        let state = self.state.clone();
        tokio::spawn(async move {
            let _ = send_lines(&origin, &state, lines).await;
        });
        Ok(())
    }

    fn status(&self) -> Value {
        let s = self.state.lock().unwrap();
        let value = |v: Option<&Value>| v.cloned().unwrap_or(Value::Null);
        let connected = s.socket_connected && s.updated_at != 0;
        let temperatures = s.report.get("temperatures").cloned().unwrap_or(Value::Null);
        let temperature = |key: &str| value(temperatures.get(key));
        let state = s.state();
        let total = s.report.get("sd_total").map(J::num).unwrap_or(0.0);
        let file = s.report.get("file").map(|f| f.text().to_string()).unwrap_or_default();
        let speed_level = s.report.get("feedrate").map(|feedrate| {
            // The level whose percentage is nearest the printer's feed rate.
            let percent = feedrate.int();
            let mut nearest = 0;
            for i in 1..4 {
                if (SPEED_PERCENT[i] - percent).abs() < (SPEED_PERCENT[nearest] - percent).abs() {
                    nearest = i;
                }
            }
            json!(nearest + 1)
        });
        let sd_byte = s.report.get("sd_byte").map(J::num).unwrap_or(0.0);
        json!({
            "connected": connected,
            "retrying": !connected && (s.retries > 0 || s.reconnecting),
            "attempt": s.retries,
            "error": text_or_null(&s.error),
            "updated_at": if s.updated_at != 0 { json!(s.updated_at) } else { Value::Null },
            "state": text_or_null(state),
            "job": {
                "name": if file.is_empty() { Value::Null } else { json!(complete_base_name(&file)) },
                "file": text_or_null(&file),
                "progress": if total > 0.0 { json!((sd_byte * 100.0 / total) as i64) } else { Value::Null },
                "remaining_minutes": Value::Null, "layer": Value::Null, "total_layers": Value::Null, "stage": Value::Null,
                "speed_level": speed_level.unwrap_or(Value::Null),
            },
            "temperatures": {"bed": temperature("B"), "bed_target": temperature("B_target"), "nozzle": temperature("T"),
                "nozzle_target": temperature("T_target"), "chamber": temperature("C")},
            "fans": {},
            "errors": {"print_error": Value::Null, "hms": Value::Null},
            "filaments": [],
            "camera": {"connected": false, "image": Value::Null, "captured_at": Value::Null, "error": Value::Null},
            "capabilities": {"move": true, "speed": true, "camera": false, "z": "head"},
            "report": Value::Object(s.report.clone()),
        })
    }
}
