//! Printers attached to a Repetier-Server, through its HTTP API (RepetierSender.cpp,
//! RepetierMonitor.cpp).

use super::*;
use crate::json::{compact, now_ms, num, parse, text_or_null, J};
use serde_json::{json, Map};
use std::sync::{Arc, Mutex};
use tokio::time::sleep;

const DEFAULT_PORT: u16 = 3344;
const POLL_INTERVAL: Duration = Duration::from_millis(2000);
// After a failed poll or snapshot, wait this long before trying again.
const RECONNECT_DELAY: Duration = Duration::from_millis(5000);
const SNAPSHOT_INTERVAL: Duration = Duration::from_millis(1500);

pub struct RepetierSender;

impl Sender for RepetierSender {
    fn create_monitor(&self, connection: &Value) -> Result<Option<Box<dyn Monitor>>, String> {
        Ok(Some(Box::new(RepetierMonitor::new(connection)?)))
    }

    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

struct Server {
    origin: Address,
    api_key: String,
    slug: String,
}

impl Server {
    fn new(connection: &Value) -> Result<Self, String> {
        let origin = address(connection, DEFAULT_PORT)?;
        let api_key = connection.at("api_key").text().trim().to_string();
        let slug = connection.at("printer_slug").text().trim().to_string();
        if api_key.is_empty() || slug.is_empty() {
            return Err(
                "Repetier-Server requires api_key and printer_slug (the printer's slug in Repetier-Server).".into()
            );
        }
        Ok(Self { origin, api_key, slug })
    }
}

fn percent_encode(text: &str) -> String {
    text.bytes()
        .map(|b| if b.is_ascii_alphanumeric() || b"-._~".contains(&b) { (b as char).to_string() } else { format!("%{b:02X}") })
        .collect()
}

/// A JSON value's job name: the string, or "none" when it isn't one (toString("none")).
fn job_of(entry: &Value) -> &str {
    entry.at("job").as_str().unwrap_or("none")
}

/// Qt's toVariant().toInt(): a number, or a string holding one.
fn variant_int(value: &Value) -> i64 {
    match value {
        Value::String(text) => text.trim().parse().unwrap_or(0),
        Value::Bool(b) => *b as i64,
        other => other.num() as i64,
    }
}

async fn send(mut file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let server = Server::new(connection)?;
    let stem: String = file.filename.chars().take(file.filename.chars().count().saturating_sub(6)).take(48).collect();
    file.filename = format!("{stem}-{}.gcode", &random_hex8()[..6]);
    progress.report(SendStage::Connecting, "Checking printer in Repetier-Server…");
    let result = http()
        .get(server.origin.url("http", "/printer/list"))
        .timeout(Duration::from_secs(15))
        .header("X-Api-Key", &server.api_key)
        .send()
        .await;
    let status = status_of(&result);
    let response = match result.and_then(|r| r.error_for_status()) {
        Ok(response) => response,
        Err(error) => {
            return Err(SendError::new(format!("Repetier-Server request failed (HTTP {status}): {}", error_string(&error))));
        }
    };
    let body = parse(&response.bytes().await.unwrap_or_default());
    if body.get("error").is_some() {
        return Err(SendError::new(format!("Repetier-Server: {} Check the API key.", body.at("error").text())));
    }
    let Some(printer) = body.at("data").items().iter().find(|p| p.at("slug").text() == server.slug) else {
        return Err(SendError::new(format!("Repetier-Server has no printer with slug {}.", server.slug)));
    };
    // job is "none" when nothing is printing.
    if printer.at("online").int() != 1 || printer.at("job").text() != "none" || printer.at("paused").flag() {
        return Err(SendError::new("The Repetier-Server printer is offline or busy. The current job was left running."));
    }

    let form = reqwest::multipart::Form::new()
        .text("a", "upload")
        .text("name", file.filename.clone())
        .text("autostart", "true")
        .part("filename", upload_part(file.data.clone(), &file.filename, progress.clone(), "Repetier G-code"));
    let result = http()
        .post(server.origin.url("http", &format!("/printer/job/{}", server.slug)))
        .header("X-Api-Key", &server.api_key)
        .multipart(form)
        .send()
        .await;
    let status = status_of(&result);
    let (error, body) = match result.and_then(|r| r.error_for_status()) {
        Ok(response) => (String::new(), parse(&response.bytes().await.unwrap_or_default())),
        Err(error) => (error_string(&error), Value::Null),
    };
    if !error.is_empty() || body.get("error").is_some() {
        return Err(SendError::new(format!(
            "Repetier-Server rejected the job (HTTP {status}): {}",
            if body.get("error").is_some() { body.at("error").text().to_string() } else { error }
        )));
    }
    Ok(())
}

#[derive(Default)]
struct State {
    retries: i64, // Reconnects since the printer last reported.
    reconnecting: bool,
    online: bool,   // The last poll reached the printer, connected to the server.
    printer: Value, // This printer's listPrinter entry.
    state: Value,   // This printer's stateList entry.
    last_job: Value, // The listPrinter entry of the last job seen printing.
    error: String,
    updated_at: i64,
    camera_chosen: bool,
    camera_url: String,
    fallback_camera_url: String, // The webcam's staticUrl, tried if the server's snapshot proxy fails.
    frame: Vec<u8>,
    frame_at: i64,
    camera_connected: bool,
    camera_error: String,
}

/// Polls one printer of a Repetier-Server through its web API (printer/api/<slug>), and the
/// printer's first webcam's snapshot for camera frames.
pub struct RepetierMonitor {
    server: Arc<Server>,
    state: Arc<Mutex<State>>,
    tasks: Tasks,
}

impl RepetierMonitor {
    pub fn new(connection: &Value) -> Result<Self, String> {
        Ok(Self { server: Arc::new(Server::new(connection)?), state: Default::default(), tasks: Tasks::default() })
    }
}

/// The documented REST form of a websocket command: printer/api/<slug>?a=<action>&data=<json>.
/// Returns the JSON body, or a message when the request failed.
async fn api(server: &Server, action: &str, data: Value) -> Result<Value, String> {
    let url = server.origin.url(
        "http",
        &format!("/printer/api/{}?a={action}&data={}", server.slug, percent_encode(&compact(&data))),
    );
    let result =
        http().get(url).timeout(Duration::from_secs(10)).header("X-Api-Key", &server.api_key).send().await;
    let status = status_of(&result);
    match result.and_then(|r| r.error_for_status()) {
        Ok(response) => {
            let body = parse(&response.bytes().await.unwrap_or_default());
            if body.get("error").is_some() {
                return Err(format!("Repetier-Server: {} Check the API key.", body.at("error").text()));
            }
            Ok(body)
        }
        Err(error) => Err(format!("Repetier-Server request failed (HTTP {status}): {}", error_string(&error))),
    }
}

async fn poll(server: &Server, state: &Mutex<State>) -> Result<(), String> {
    let list = api(server, "listPrinter", json!({})).await?;
    let entry = list.items().iter().filter(|value| value.at("slug").text() == server.slug).last().cloned();
    let Some(entry) = entry else {
        return Err(format!("Repetier-Server has no printer with slug {}.", server.slug));
    };
    if variant_int(entry.at("online")) != 1 {
        return Err("Repetier-Server reports the printer offline. Connect it in Repetier-Server.".into());
    }
    let states = api(server, "stateList", json!({})).await?;
    let mut state = state.lock().unwrap();
    state.state = states.at(&server.slug).clone();
    // job is "none" when nothing is printing.
    if job_of(&entry) != "none" {
        state.last_job = entry.clone();
    }
    state.printer = entry;
    state.online = true;
    state.error.clear();
    state.retries = 0;
    state.updated_at = now_ms();
    Ok(())
}

fn is_loopback(host: &str) -> bool {
    host == "localhost"
        || host.trim_matches(|c| c == '[' || c == ']').parse::<std::net::IpAddr>().is_ok_and(|ip| ip.is_loopback())
}

// Newer servers list webcams; older ones have a single webcam object. Frames come through the
// server's own snapshot proxy, /printer/camjpg/<slug>, so the webcam's port needn't be reachable
// from here; the webcam's staticUrl is the fallback for servers without the proxy. True when
// there's a camera to take snapshots from.
async fn choose_camera(server: &Server, state: &Mutex<State>) -> bool {
    let config = api(server, "getPrinterConfig", json!({})).await;
    let mut state = state.lock().unwrap();
    if state.camera_chosen {
        return false;
    }
    let config = match config {
        Ok(config) => config,
        Err(failure) => {
            state.camera_error = failure; // Asked again after the next poll.
            return false;
        }
    };
    state.camera_chosen = true;
    let mut webcams = config.at("webcams").items().to_vec();
    if webcams.is_empty() && config.at("webcam").is_object() {
        webcams.push(config.at("webcam").clone());
    }
    if webcams.is_empty() {
        state.camera_error = "Repetier-Server has no webcam for this printer (Printer Settings > Webcam).".into();
        return false;
    }
    state.camera_url = server.origin.url("http", &format!("/printer/camjpg/{}?cam=0", server.slug));
    let static_url = webcams[0].at("staticUrl").text().trim();
    if !static_url.is_empty() {
        let base = reqwest::Url::parse(&server.origin.url("http", "/")).expect("valid origin");
        if let Ok(mut url) = base.join(static_url) {
            // The usual mjpg-streamer URL, http://127.0.0.1:8080/?action=snapshot, is local to the server.
            if url.host_str().is_some_and(is_loopback) {
                let _ = url.set_host(Some(&server.origin.host));
            }
            state.fallback_camera_url = url.to_string();
        }
    }
    true
}

async fn snapshots(server: Arc<Server>, state: Arc<Mutex<State>>) {
    loop {
        let url = state.lock().unwrap().camera_url.clone();
        let mut request = http().get(&url).timeout(Duration::from_secs(5));
        // A snapshot the server itself serves needs the API key; a webcam streamer's doesn't.
        let parsed = reqwest::Url::parse(&url).ok();
        if parsed.as_ref().is_some_and(|u| {
            u.host_str().map(|h| h.trim_matches(|c| c == '[' || c == ']')) == Some(server.origin.host.as_str())
                && u.port_or_known_default() == Some(server.origin.port)
        }) {
            request = request.header("X-Api-Key", &server.api_key);
        }
        let result = match request.send().await.and_then(|r| r.error_for_status()) {
            Ok(response) => response.bytes().await.map_err(|e| error_string(&e)),
            Err(error) => Err(error_string(&error)),
        };
        let connected = {
            let mut state = state.lock().unwrap();
            // A misconfigured URL often answers with an HTML page rather than an error.
            match result {
                Ok(bytes) if bytes.starts_with(b"\xFF\xD8") => {
                    state.camera_connected = true;
                    state.frame = bytes.to_vec();
                    state.frame_at = now_ms();
                    state.camera_error.clear();
                }
                result => {
                    state.camera_connected = false;
                    let reason = match result {
                        Ok(_) => "not a JPEG image".to_string(),
                        Err(error) => error,
                    };
                    let display = parsed.map(|mut u| {
                        let _ = u.set_password(None);
                        u.to_string()
                    });
                    state.camera_error =
                        format!("Webcam snapshot from {} failed: {reason}", display.unwrap_or(url.clone()));
                    // A server without the snapshot proxy: try the webcam's own URL from now on.
                    if !state.fallback_camera_url.is_empty() && state.frame.is_empty() {
                        state.camera_url = std::mem::take(&mut state.fallback_camera_url);
                    }
                }
            }
            state.camera_connected
        };
        sleep(if connected { SNAPSHOT_INTERVAL } else { RECONNECT_DELAY }).await;
    }
}

async fn run(server: Arc<Server>, state: Arc<Mutex<State>>) {
    let mut snapshot: Option<AbortOnDrop> = None;
    loop {
        match poll(&server, &state).await {
            Ok(()) => {
                if !state.lock().unwrap().camera_chosen && choose_camera(&server, &state).await && snapshot.is_none() {
                    snapshot = Some(AbortOnDrop::spawn(snapshots(server.clone(), state.clone())));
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

// A job that disappears stays FINISH, or FAILED if it ended early, until the next one starts, as
// on Bambu. Repetier-Server doesn't say how a job ended, so it is judged by its last progress.
fn gcode_state(state: &State) -> &'static str {
    if state.printer.is_empty_object() {
        return "";
    }
    if job_of(&state.printer) != "none" {
        return if state.printer.at("paused").flag() { "PAUSE" } else { "RUNNING" };
    }
    if !state.last_job.is_empty_object() {
        return if state.last_job.at("done").num() >= 99.0 { "FINISH" } else { "FAILED" };
    }
    "IDLE"
}

/// Sends G-code one line per request, each after the last was accepted, so relative moves stay
/// in order; a failure goes to the status's error.
fn send_gcode(server: Arc<Server>, state: Arc<Mutex<State>>, lines: Vec<String>) {
    tokio::spawn(async move {
        for line in lines {
            if let Err(failure) = api(&server, "send", json!({"cmd": line})).await {
                state.lock().unwrap().error = failure;
                return;
            }
        }
    });
}

impl Monitor for RepetierMonitor {
    fn start(&mut self) {
        self.tasks.spawn(run(self.server.clone(), self.state.clone()));
    }

    fn control(&self, command: &Value) -> Result<(), String> {
        let s = self.state.lock().unwrap();
        if !s.online {
            return Err("The printer is not connected yet.".into());
        }
        let action = command.at("action").text();
        let current = gcode_state(&s);
        drop(s);
        let call = |action: &'static str, data: Value| {
            let server = self.server.clone();
            let state = self.state.clone();
            tokio::spawn(async move {
                if let Err(failure) = api(&server, action, data).await {
                    state.lock().unwrap().error = failure;
                }
            });
        };
        match action {
            // @pause is Repetier-Server's own command: it pauses the job and runs the pause script.
            "pause" => send_gcode(self.server.clone(), self.state.clone(), vec!["@pause".into()]),
            "resume" => call("continueJob", json!({})),
            "stop" => call("stopJob", json!({})),
            "speed" => {
                let level = command.at("level");
                let value = level.num();
                if !level.is_number() || value.fract() != 0.0 || !(1.0..=4.0).contains(&value) {
                    return Err("speed needs a level from 1 (silent) to 4 (ludicrous).".into());
                }
                if current != "RUNNING" && current != "PAUSE" {
                    return Err("The printer is not printing.".into());
                }
                let percent = [50, 100, 124, 166];
                call("setSpeedMultiply", json!({"speed": percent[value as usize - 1]}));
            }
            "home" | "move" => {
                // Jogging during a print would ruin it, and while paused too: Marlin keeps a jog's
                // G90/M83 for the rest of the print, which over-extrudes a print sliced with absolute E.
                if current == "RUNNING" || current == "PAUSE" {
                    return Err("The printer is printing. Stop the print before moving it.".into());
                }
                let mut gcode = vec!["G28".to_string()];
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
                        vec!["M83".into(), format!("G1 E{step} F300")]
                    } else {
                        vec![
                            "G91".into(),
                            format!("G1 {}{step}{}", axis.to_uppercase(), if axis == "z" { " F600" } else { " F3000" }),
                            "G90".into(),
                        ]
                    };
                }
                send_gcode(self.server.clone(), self.state.clone(), gcode);
            }
            _ => return Err("action must be pause, resume, stop, home, move, or speed.".into()),
        }
        Ok(())
    }

    fn status(&self) -> Value {
        let s = self.state.lock().unwrap();
        let current = gcode_state(&s);
        let running = current == "RUNNING" || current == "PAUSE";
        let job = if running { &s.printer } else { &s.last_job };
        let name = job.at("job").text();

        // printTime is the job's estimated total and printedTimeComp the time printed so far, in seconds.
        let remaining = if running && job.at("printTime").num() > 0.0 {
            json!(((job.at("printTime").num() - job.at("printedTimeComp").num()).max(0.0) / 60.0).round() as i64)
        } else {
            Value::Null
        };
        let speed_multiply = s.state.at("speedMultiply");
        let speed_level = if speed_multiply.is_number() {
            let percent = speed_multiply.num();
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

        // Older servers report one heated bed and fan as heatedBed and fanOn/fanVoltage.
        let first = |list: &str, single: &str| {
            let values = s.state.at(list).items();
            if values.is_empty() { s.state.at(single).clone() } else { values[0].clone() }
        };
        let extruders = s.state.at("extruder").items();
        let index = s.state.at("activeExtruder").int().clamp(0, (extruders.len() as i64 - 1).max(0)) as usize;
        let extruder = extruders.get(index).cloned().unwrap_or(Value::Null);
        let bed = first("heatedBeds", "heatedBed");
        let chamber = first("heatedChambers", "heatedChamber");
        let mut fans = Map::new();
        let fan_list = s.state.at("fans").items();
        for (i, fan) in fan_list.iter().enumerate() {
            fans.insert(format!("fan{i}"), if fan.at("on").flag() { fan.at("voltage").clone() } else { json!(0) });
        }
        if fan_list.is_empty() && s.state.get("fanVoltage").is_some() {
            fans.insert("fan0".into(), if s.state.at("fanOn").flag() { s.state.at("fanVoltage").clone() } else { json!(0) });
        }

        json!({
            "connected": s.online,
            "retrying": !s.online && (s.retries > 0 || s.reconnecting),
            "attempt": s.retries,
            "error": text_or_null(&s.error),
            "updated_at": if s.updated_at != 0 { json!(s.updated_at) } else { Value::Null },
            "state": text_or_null(current),
            "job": {
                "name": text_or_null(name.strip_suffix(".gcode").unwrap_or(name)),
                "file": text_or_null(name),
                "progress": if job.at("done").is_number() { num((job.at("done").num() * 10.0).round() / 10.0) } else { Value::Null },
                "remaining_minutes": remaining,
                "layer": if running { s.state.at("layer").clone() } else { Value::Null },
                "total_layers": if job.at("ofLayer").int() > 0 { job.at("ofLayer").clone() } else { Value::Null },
                "stage": Value::Null,
                "speed_level": speed_level,
            },
            "temperatures": {
                "bed": bed.at("tempRead").clone(),
                "bed_target": bed.at("tempSet").clone(),
                "nozzle": extruder.at("tempRead").clone(),
                "nozzle_target": extruder.at("tempSet").clone(),
                "chamber": chamber.at("tempRead").clone(),
            },
            "fans": fans,
            "errors": {"print_error": Value::Null, "hms": Value::Null},
            "filaments": [],
            "camera": camera_status(&s.frame, s.frame_at, s.camera_connected, &s.camera_error),
            "capabilities": {"move": true, "speed": true, "camera": !s.camera_url.is_empty(), "z": "head"},
            "report": {
                "printer": if s.printer.is_null() { json!({}) } else { s.printer.clone() },
                "state": if s.state.is_null() { json!({}) } else { s.state.clone() },
            },
        })
    }
}
