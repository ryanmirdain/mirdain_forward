//! ELEGOO printers over SDCP (ElegooSender.cpp, ElegooMonitor.cpp): HTTP chunked upload on port
//! 3030, the MainboardID from UDP discovery on port 3000, and commands on the WebSocket.

use super::*;
use crate::json::{compact, now_ms, parse, text_or_null, J};
use futures_util::{SinkExt, StreamExt};
use serde_json::{json, Map};
use std::sync::{Arc, Mutex};
use tokio::net::UdpSocket;
use tokio::sync::mpsc;
use tokio::time::{sleep, timeout};
use tokio_tungstenite::tungstenite::Message;

const DEFAULT_PORT: u16 = 3030;
// After a failed or dropped connection, wait this long before connecting again.
const RECONNECT_DELAY: Duration = Duration::from_millis(5000);
const HEARTBEAT_INTERVAL: Duration = Duration::from_millis(10000);
// A socket with no message, not even a pong, for this long is dead.
const HEARTBEAT_TIMEOUT: i64 = 30000;
// The camera's frames arrive about 10 a second; without one for this long it isn't connected.
const FRAME_TIMEOUT: i64 = 10000;
// ELEGOO's own speed presets (silent, balanced, sport, ludicrous); the printer takes up to 160 %.
const SPEED_PERCENT: [i64; 4] = [50, 100, 130, 160];

pub struct ElegooSender;

impl Sender for ElegooSender {
    fn create_monitor(&self, connection: &Value) -> Result<Option<Box<dyn Monitor>>, String> {
        Ok(Some(Box::new(ElegooMonitor::new(connection)?)))
    }

    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

fn uuid_hex() -> String {
    uuid::Uuid::new_v4().simple().to_string()
}

/// The SDCP request envelope for command.
fn command_message(mainboard_id: &str, command: i64, parameters: Value, request_id: &str) -> Message {
    let data = json!({"Cmd": command, "Data": parameters, "RequestID": request_id, "MainboardID": mainboard_id,
        "TimeStamp": now_ms(), "From": 1});
    let message = json!({"Id": mainboard_id, "Topic": format!("sdcp/request/{mainboard_id}"), "Data": data});
    Message::text(compact(&message))
}

/// The printer's MainboardID from its UDP discovery reply on port 3000: replies without one are
/// skipped when skip_others, else they're an empty ID.
async fn discover(host: &str, skip_others: bool) -> Result<String, String> {
    let socket = UdpSocket::bind(if host.contains(':') { "[::]:0" } else { "0.0.0.0:0" }).await.map_err(|e| e.to_string())?;
    socket.connect((host, 3000)).await.map_err(|e| e.to_string())?;
    socket.send(b"M99999").await.map_err(|e| e.to_string())?;
    let mut buffer = vec![0u8; 65536];
    loop {
        let size = match socket.recv(&mut buffer).await {
            Ok(size) => size,
            // An ICMP refusal would repeat at once; discovery keeps waiting until its timeout.
            Err(_) if skip_others => {
                sleep(Duration::from_millis(200)).await;
                continue;
            }
            Err(error) => return Err(error.to_string()),
        };
        let id = parse(&buffer[..size]).at("Data").at("MainboardID").text().to_string();
        if !id.is_empty() || !skip_others {
            return Ok(id);
        }
    }
}

async fn send(file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let origin = address(connection, DEFAULT_PORT)?;
    let md5 = file.gcode_md5.clone();
    let uuid = uuid_hex();
    let size = file.data.len();
    let mut offset = 0usize;
    loop {
        let chunk = file.data.slice(offset..(offset + 1024 * 1024).min(size));
        let form = reqwest::multipart::Form::new()
            .text("Check", "1")
            .text("S-File-MD5", md5.clone())
            .text("Offset", offset.to_string())
            .text("Uuid", uuid.clone())
            .text("TotalSize", size.to_string())
            .part(
                "File",
                reqwest::multipart::Part::stream_with_length(chunk.clone(), chunk.len() as u64)
                    .file_name(file.filename.clone())
                    .mime_str("application/octet-stream")
                    .expect("valid MIME type"),
            );
        progress.report_upload(format!("Uploading {}%…", offset * 100 / size.max(1)), offset as i64, size as i64);
        let result = http()
            .post(origin.url("http", "/uploadFile/upload"))
            .timeout(Duration::from_secs(180))
            .multipart(form)
            .send()
            .await
            .and_then(|r| r.error_for_status());
        let response = result.map_err(|e| SendError::new(format!("Upload failed: {}", error_string(&e))))?;
        let result = parse(&response.bytes().await.unwrap_or_default());
        if result.at("code").text() != "000000" {
            let shown = if result.is_object() { compact(&result) } else { "{}".to_string() };
            return Err(SendError::new(format!("Printer rejected upload: {shown}")));
        }
        offset += chunk.len();
        if offset >= size {
            break;
        }
    }
    progress.report(SendStage::Starting, "Upload complete - Preparing to print…");
    // Give the printer time to index and parse the completed file.
    sleep(Duration::from_millis(1500)).await;
    progress.report(SendStage::Connecting, "Connecting to printer controls…");
    match timeout(Duration::from_secs(15), start_print(&file, &origin, &progress)).await {
        Ok(result) => result,
        Err(_) => Err(SendError::new("Uploaded, but print confirmation timed out. Check the printer before retrying.")),
    }
}

async fn start_print(file: &PrinterFile, origin: &Address, progress: &Progress) -> SendResult {
    let mainboard_id = discover(&origin.host, false)
        .await
        .map_err(|e| SendError::new(format!("Uploaded, but printer discovery failed: {e}")))?;
    if mainboard_id.is_empty() {
        return Err(SendError::new("Uploaded, but the printer did not return its MainboardID."));
    }
    let (mut socket, _) = tokio_tungstenite::connect_async(origin.url("ws", "/websocket"))
        .await
        .map_err(|e| SendError::new(format!("Uploaded, but the print connection failed: {e}")))?;
    let mut command_id = uuid_hex()[..16].to_string();
    let connection_failed = |e: tokio_tungstenite::tungstenite::Error| {
        SendError::new(format!("Uploaded, but the print connection failed: {e}"))
    };
    socket.send(command_message(&mainboard_id, 0, json!({}), &command_id)).await.map_err(connection_failed)?;
    let mut start_sent = false;
    while let Some(message) = socket.next().await {
        let text = match message.map_err(connection_failed)? {
            Message::Text(text) => text.as_str().to_string(),
            Message::Close(_) => break,
            _ => continue,
        };
        let message = parse(text.as_bytes());
        if message.get("Status").is_some() && !start_sent {
            let flags = message.at("Status").at("CurrentStatus").items();
            let idle = !flags.is_empty() && flags.iter().all(|flag| flag.int() == 0);
            if !idle {
                return Err(SendError::new("Uploaded, but the printer is busy. The current job was left running."));
            }
            start_sent = true;
            progress.report(SendStage::Starting, "Starting print…");
            let platform_type = if file.bed_type.to_lowercase().contains("textured") { 0 } else { 1 };
            command_id = uuid_hex()[..16].to_string();
            let parameters = json!({"Filename": format!("/local/{}", file.filename), "StartLayer": 0,
                "Calibration_switch": 1, "PrintPlatformType": platform_type, "Tlp_Switch": 0, "slot_map": []});
            socket.send(command_message(&mainboard_id, 128, parameters, &command_id)).await.map_err(connection_failed)?;
        }
        let data = message.at("Data");
        if start_sent && data.at("Cmd").int() == 128 && data.at("RequestID").text() == command_id {
            let ack = data.at("Data").at("Ack");
            let ack = if ack.is_number() { ack.int() } else { -1 };
            let _ = socket.close(None).await;
            return if ack == 0 {
                Ok(())
            } else {
                Err(SendError::new(format!("Uploaded, but the printer rejected start (Ack {ack}).")))
            };
        }
    }
    Err(SendError::new("Uploaded, but the connection closed before print confirmation. Check the printer before retrying."))
}

#[derive(Default)]
struct State {
    retries: i64, // Reconnects since the printer last reported.
    reconnecting: bool,
    socket_connected: bool,
    socket: Option<mpsc::UnboundedSender<Message>>,
    last_message_at: i64,
    mainboard_id: String,
    report: Map<String, Value>, // The merged "Status" object.
    attributes: Value,
    error: String,
    updated_at: i64,
    frame: Vec<u8>,
    frame_at: i64,
    camera_error: String,
    video_started: bool,
}

impl State {
    fn send_command(&self, command: i64, parameters: Value) {
        if let Some(socket) = &self.socket {
            let _ = socket.send(command_message(&self.mainboard_id, command, parameters, &uuid_hex()[..16]));
        }
    }

    // CurrentStatus is the machine's activity (0 idle, 1 printing, 2 file transfer, 4 self-check,
    // 5 leveling, 6 resonance test, 7 busy, 8 file check, 9 homing, 10 unloading); as ELEGOO's SDK
    // does, a file transfer gives way to the second activity. PrintInfo.Status is the print's
    // step, which keeps the last print's end (8 stopped, 9 complete, 14 error) once idle.
    fn state(&self) -> &'static str {
        if self.updated_at == 0 {
            return "";
        }
        let current = self.report.get("CurrentStatus").unwrap_or(&crate::json::NULL);
        let flags: Vec<Value> = if current.is_array() { current.items().to_vec() } else { vec![current.clone()] };
        let mut machine = flags.first().map(J::int).unwrap_or(0);
        if machine == 2 && flags.len() > 1 {
            machine = flags[1].int();
        }
        let info = self.report.get("PrintInfo").unwrap_or(&crate::json::NULL);
        let print = if info.at("Status").is_number() { info.at("Status").int() } else { -1 };
        if machine == 1 {
            return match print {
                5 | 6 => "PAUSE",   // Pausing, paused.
                8 | 14 => "FAILED", // Stopped, stopped by an error.
                9 => "FINISH",
                // Idle, homing, file check, printer check, leveling, preheating, resonance test. The
                // "… completed" steps (18-22) last the whole print, so they count as running.
                0 | 1 | 10 | 11 | 15 | 16 | 17 => "PREPARE",
                _ => "RUNNING",
            };
        }
        if print == 8 || print == 14 {
            return "FAILED";
        }
        if print == 9 {
            return "FINISH";
        }
        if (4..=10).contains(&machine) {
            return "PREPARE"; // Self-check, leveling, homing, and the like.
        }
        "IDLE"
    }
}

/// Keeps an ELEGOO printer's SDCP status over its WebSocket on port 3030, merged from the status
/// messages the printer pushes on every change. SDCP addresses requests by MainboardID, which the
/// printer only gives in its UDP discovery reply on port 3000.
pub struct ElegooMonitor {
    origin: Address,
    state: Arc<Mutex<State>>,
    tasks: Tasks,
}

impl ElegooMonitor {
    pub fn new(connection: &Value) -> Result<Self, String> {
        Ok(Self { origin: address(connection, DEFAULT_PORT)?, state: Default::default(), tasks: Tasks::default() })
    }
}

// Status messages may carry only part of the status; nested objects such as PrintInfo merge too.
fn merge(base: &mut Map<String, Value>, delta: &Map<String, Value>) {
    for (key, value) in delta {
        match (base.get_mut(key), value) {
            (Some(Value::Object(existing)), Value::Object(inner)) => merge(existing, inner),
            _ => {
                base.insert(key.clone(), value.clone());
            }
        }
    }
}

// Keeps the latest whole JPEG from the camera's MJPEG stream on port 3031, held open: the camera
// server has few connection slots and leaks closed ones, so one long-lived stream beats a request
// per frame.
async fn stream_video(host: String, state: Arc<Mutex<State>>) {
    let origin = Address { host, port: 3031 };
    loop {
        let mut buffer: Vec<u8> = Vec::new();
        let error = match http().get(origin.url("http", "/video")).send().await.and_then(|r| r.error_for_status()) {
            Err(error) => error_string(&error),
            Ok(response) => {
                let mut stream = response.bytes_stream();
                loop {
                    match stream.next().await {
                        None => break "Unknown error".to_string(),
                        Some(Err(error)) => break error_string(&error),
                        Some(Ok(bytes)) => {
                            buffer.extend_from_slice(&bytes);
                            loop {
                                let Some(begin) = find(&buffer, b"\xFF\xD8", 0) else { break };
                                let Some(end) = find(&buffer, b"\xFF\xD9", begin + 2) else { break };
                                let mut s = state.lock().unwrap();
                                s.frame = buffer[begin..end + 2].to_vec();
                                s.frame_at = now_ms();
                                s.camera_error.clear();
                                drop(s);
                                buffer.drain(..end + 2);
                            }
                            if buffer.len() > 4 * 1024 * 1024 {
                                buffer.clear(); // Not a JPEG stream.
                            }
                        }
                    }
                }
            }
        };
        state.lock().unwrap().camera_error = format!("The camera stream ended: {error}");
        sleep(RECONNECT_DELAY).await;
    }
}

fn find(haystack: &[u8], needle: &[u8], from: usize) -> Option<usize> {
    if from >= haystack.len() {
        return None;
    }
    haystack[from..].windows(needle.len()).position(|w| w == needle).map(|at| at + from)
}

async fn run(origin: Address, state: Arc<Mutex<State>>) {
    let mut video: Option<AbortOnDrop> = None;
    let mut first = true;
    loop {
        if !first {
            {
                let mut s = state.lock().unwrap();
                s.reconnecting = true;
            }
            sleep(RECONNECT_DELAY).await;
            let mut s = state.lock().unwrap();
            s.reconnecting = false;
            s.retries += 1;
        }
        first = false;
        // The MainboardID does not change, so discovery runs only until it is known.
        if state.lock().unwrap().mainboard_id.is_empty() {
            match timeout(RECONNECT_DELAY, discover(&origin.host, true)).await {
                Ok(Ok(id)) => state.lock().unwrap().mainboard_id = id,
                // Discovery waits for an answer until its timeout, as Qt's socket errors go unheard.
                _ => {
                    state.lock().unwrap().error = "The printer did not answer SDCP discovery on UDP port 3000.".into();
                    continue;
                }
            }
        }
        let socket = match tokio_tungstenite::connect_async(origin.url("ws", "/websocket")).await {
            Ok((socket, _)) => socket,
            Err(error) => {
                state.lock().unwrap().error = format!("ELEGOO connection failed: {error}");
                continue;
            }
        };
        let (mut write, mut read) = socket.split();
        let (tx, mut rx) = mpsc::unbounded_channel::<Message>();
        {
            let mut s = state.lock().unwrap();
            s.last_message_at = now_ms();
            s.socket_connected = true;
            s.socket = Some(tx);
            s.send_command(0, json!({})); // Status refresh: the printer otherwise reports only on change.
            s.send_command(1, json!({}));
        }
        let mut heartbeat = tokio::time::interval_at(tokio::time::Instant::now() + HEARTBEAT_INTERVAL, HEARTBEAT_INTERVAL);
        loop {
            tokio::select! {
                message = read.next() => match message {
                    Some(Ok(Message::Text(text))) => receive_with(&state, text.as_str(), &origin, &mut video),
                    Some(Ok(Message::Close(_))) | None => break,
                    Some(Ok(_)) => {}
                    Some(Err(error)) => {
                        state.lock().unwrap().error = format!("ELEGOO connection failed: {error}");
                        break;
                    }
                },
                Some(message) = rx.recv() => {
                    if let Err(error) = write.send(message).await {
                        state.lock().unwrap().error = format!("ELEGOO connection failed: {error}");
                        break;
                    }
                }
                _ = heartbeat.tick() => {
                    let s = state.lock().unwrap();
                    if now_ms() - s.last_message_at > HEARTBEAT_TIMEOUT {
                        drop(s);
                        state.lock().unwrap().error = "The printer stopped answering.".into();
                        break;
                    }
                    if let Some(socket) = &s.socket {
                        let _ = socket.send(Message::text("ping"));
                    }
                    // An idle printer can stop pushing status for good, so ask for it with each heartbeat.
                    s.send_command(0, json!({}));
                }
            }
        }
        let mut s = state.lock().unwrap();
        s.socket_connected = false;
        s.socket = None;
        if s.error.is_empty() {
            s.error = "ELEGOO disconnected. Reconnecting…".into();
        }
    }
}

fn receive_with(state: &Arc<Mutex<State>>, text: &str, origin: &Address, video: &mut Option<AbortOnDrop>) {
    let mut s = state.lock().unwrap();
    s.last_message_at = now_ms();
    if text == "pong" {
        return;
    }
    // Some firmware puts a number before the JSON.
    let message = parse(text.trim_start_matches(|c: char| c.is_ascii_digit()).as_bytes());
    if let Some(status) = message.get("Status") {
        merge(&mut s.report, status.members());
        s.error.clear();
        s.retries = 0;
        s.updated_at = s.last_message_at;
        if !s.video_started {
            s.video_started = true;
            s.send_command(386, json!({"Enable": 1})); // Turns the camera stream on.
            *video = Some(AbortOnDrop::spawn(stream_video(origin.host.clone(), state.clone())));
        }
    }
    if let Some(attributes) = message.get("Attributes") {
        s.attributes = if attributes.is_object() { attributes.clone() } else { json!({}) };
    }
    // Print control answers on the response topic; a nonzero Ack is a rejection.
    let data = message.at("Data");
    let command = data.at("Cmd").int();
    let ack = data.at("Data").at("Ack").int();
    if ((129..=131).contains(&command) || command == 403) && ack != 0 {
        let what = match command {
            129 => "pause",
            130 => "stop",
            131 => "resume",
            _ => "the speed change",
        };
        s.error = format!("The printer rejected {what} (Ack {ack}).");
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

impl Monitor for ElegooMonitor {
    fn start(&mut self) {
        self.tasks.spawn(run(self.origin.clone(), self.state.clone()));
    }

    fn control(&self, command: &Value) -> Result<(), String> {
        let s = self.state.lock().unwrap();
        if !s.socket_connected || s.updated_at == 0 {
            return Err("The printer is not connected yet.".into());
        }
        match command.at("action").text() {
            "pause" => s.send_command(129, json!({})),
            "stop" => s.send_command(130, json!({})),
            "resume" => s.send_command(131, json!({})),
            "speed" => {
                let level = command.at("level");
                let value = level.num();
                if !level.is_number() || value.fract() != 0.0 || !(1.0..=4.0).contains(&value) {
                    return Err("speed needs a level from 1 (silent) to 4 (ludicrous).".into());
                }
                if !["RUNNING", "PAUSE", "PREPARE"].contains(&s.state()) {
                    return Err("The printer is not printing.".into());
                }
                s.send_command(403, json!({"PrintSpeedPct": SPEED_PERCENT[value as usize - 1]}));
            }
            // ELEGOO's motion commands (401, 402) are unconfirmed on these printers, and a wrong
            // command can crash the printer's firmware mid-print.
            "home" | "move" => return Err("This printer can't be moved through Mirdain Forward.".into()),
            _ => return Err("action must be pause, resume, stop, or speed.".into()),
        }
        Ok(())
    }

    fn status(&self) -> Value {
        let s = self.state.lock().unwrap();
        let value = |v: Option<&Value>| v.cloned().unwrap_or(Value::Null);
        let report = |key: &str| value(s.report.get(key));
        let connected = s.socket_connected && s.updated_at != 0;
        let info = report("PrintInfo");
        let state = s.state();
        let file = info.at("Filename").text();
        // FDM printers give print time in seconds. Progress is only reported by some printers.
        let current = info.at("CurrentTicks").num();
        let total = info.at("TotalTicks").num();
        let progress = if info.get("Progress").is_some() {
            info.at("Progress").clone()
        } else if total > 0.0 {
            json!((current * 100.0 / total) as i64)
        } else {
            Value::Null
        };
        // The nearest of ELEGOO's speed presets to the print's speed.
        let speed_level = if info.get("PrintSpeedPct").is_some() {
            let percent = info.at("PrintSpeedPct").num();
            let mut nearest = 0;
            for i in 1..4 {
                if (SPEED_PERCENT[i] as f64 - percent).abs() < (SPEED_PERCENT[nearest] as f64 - percent).abs() {
                    nearest = i;
                }
            }
            json!(nearest + 1)
        } else {
            Value::Null
        };
        let camera_connected = s.frame_at != 0 && now_ms() - s.frame_at < FRAME_TIMEOUT;
        let fans = report("CurrentFanSpeed");
        json!({
            "connected": connected,
            "retrying": !connected && (s.retries > 0 || s.reconnecting),
            "attempt": s.retries,
            "error": text_or_null(&s.error),
            "updated_at": if s.updated_at != 0 { json!(s.updated_at) } else { Value::Null },
            "state": text_or_null(state),
            "job": {
                "name": if file.is_empty() { Value::Null } else { json!(complete_base_name(file)) },
                "file": text_or_null(file),
                "progress": progress,
                "remaining_minutes": if total > 0.0 { json!(((total - current).max(0.0) / 60.0).round() as i64) } else { Value::Null },
                "layer": value(info.get("CurrentLayer")),
                "total_layers": value(info.get("TotalLayer")),
                "stage": value(info.get("Status")),
                "speed_level": speed_level,
            },
            "temperatures": {
                "bed": report("TempOfHotbed"),
                "bed_target": report("TempTargetHotbed"),
                "nozzle": report("TempOfNozzle"),
                "nozzle_target": report("TempTargetNozzle"),
                "chamber": report("TempOfBox"),
            },
            "fans": if fans.is_object() { fans } else { json!({}) },
            "errors": {"print_error": value(info.get("ErrorNumber")), "hms": Value::Null},
            "filaments": [],
            "camera": camera_status(&s.frame, s.frame_at, camera_connected, &s.camera_error),
            // The Centauri Carbon, like other ELEGOO CoreXY printers, moves the bed in Z.
            "capabilities": {"move": false, "speed": true, "camera": true, "z": "bed"},
            "report": {"Status": Value::Object(s.report.clone()),
                "Attributes": if s.attributes.is_object() { s.attributes.clone() } else { json!({}) },
                "MainboardID": s.mainboard_id},
        })
    }
}
