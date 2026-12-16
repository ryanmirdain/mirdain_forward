//! Klipper printers through Moonraker's HTTP API (MoonrakerSender.cpp, MoonrakerMonitor.cpp).

use super::*;
use crate::json::{num, now_ms, parse, text_or_null, J};
use serde_json::{json, Map};
use std::sync::{Arc, Mutex};
use tokio::time::sleep;

const DEFAULT_PORT: u16 = 7125;
// After a failed or dropped connection, wait this long before connecting again.
const RECONNECT_DELAY: Duration = Duration::from_millis(5000);
const POLL_INTERVAL: Duration = Duration::from_millis(2000);
const SNAPSHOT_INTERVAL: Duration = Duration::from_millis(1500);

pub struct MoonrakerSender;

impl Sender for MoonrakerSender {
    fn create_monitor(&self, connection: &Value) -> Result<Option<Box<dyn Monitor>>, String> {
        Ok(Some(Box::new(MoonrakerMonitor::new(connection)?)))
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
        Ok(Self { origin: address(connection, DEFAULT_PORT)?, api_key: connection.at("api_key").text().trim().to_string() })
    }

    fn request(&self, method: reqwest::Method, path: &str, query: &str, timeout: Option<Duration>) -> reqwest::RequestBuilder {
        let mut url = self.origin.url("http", path);
        if !query.is_empty() {
            url = format!("{url}?{query}");
        }
        let mut request = http().request(method, url).header("Accept", "application/json");
        if let Some(timeout) = timeout {
            request = request.timeout(timeout);
        }
        if !self.api_key.is_empty() {
            request = request.header("X-Api-Key", &self.api_key);
        }
        request
    }
}

fn hint(status: u16) -> &'static str {
    if status == 401 { " Add the Moonraker API key or trust this computer's address." } else { "" }
}

// Moonraker wraps successful JSON-RPC style HTTP responses in {"result": …}.
async fn get(api: &Api, path: &str, query: &str) -> Result<Value, SendError> {
    let result = api.request(reqwest::Method::GET, path, query, Some(Duration::from_secs(15))).send().await;
    let status = status_of(&result);
    let response = result.and_then(|r| r.error_for_status());
    match response {
        Ok(response) => Ok(parse(&response.bytes().await.unwrap_or_default()).at("result").clone()),
        Err(error) => Err(SendError::new(format!(
            "Moonraker request failed (HTTP {status}): {}{}",
            error_string(&error),
            hint(status)
        ))),
    }
}

async fn send(mut file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let api = Api::new(connection)?;
    // Moonraker overwrites same-named files; a unique name never replaces another queued or saved job.
    let stem: String = file.filename.chars().take(file.filename.chars().count().saturating_sub(6)).take(48).collect();
    file.filename = format!("{stem}-{}.gcode", random_hex8());
    progress.report(SendStage::Connecting, "Connecting to Moonraker…");
    let info = get(&api, "/printer/info", "").await?;
    let state = info.at("state").text();
    if state != "ready" {
        return Err(SendError::new(format!(
            "Klipper is not ready ({}). Check the printer for errors before sending.",
            if state.is_empty() { "unknown" } else { state }
        )));
    }
    progress.report(SendStage::Connecting, "Checking Klipper printer…");
    let result = get(&api, "/printer/objects/query", "print_stats=state").await?;
    let state = result.at("status").at("print_stats").at("state").text();
    if !["standby", "complete", "cancelled", "error"].contains(&state) {
        return Err(SendError::new(format!("Klipper printer is busy ({state}). The current job was left running.")));
    }

    let form = reqwest::multipart::Form::new()
        .text("root", "gcodes")
        .text("print", "true")
        .part("file", upload_part(file.data.clone(), &file.filename, progress.clone(), "Klipper G-code"));
    // Large uploads on slow Wi-Fi exceed the 15-second request limit, so no timeout.
    let result = api.request(reqwest::Method::POST, "/server/files/upload", "", None).multipart(form).send().await;
    let status = status_of(&result);
    let response = match result.and_then(|r| r.error_for_status()) {
        Ok(response) => response,
        Err(error) => {
            return Err(SendError::new(format!("Moonraker upload failed (HTTP {status}): {}", error_string(&error))));
        }
    };
    // Moonraker versions differ on whether the upload result has a "result" wrapper.
    let mut result = parse(&response.bytes().await.unwrap_or_default());
    if result.at("result").is_object() {
        result = result.at("result").clone();
    }
    if result.at("print_started").flag() {
        Ok(())
    } else if result.at("print_queued").flag() {
        Err(SendError::new("Uploaded, but Moonraker queued the print instead of starting it. Check the job queue."))
    } else {
        Err(SendError::new("Uploaded, but Moonraker did not start the print. Check the printer before retrying."))
    }
}

#[derive(Default)]
struct State {
    retries: i64, // Reconnects since the printer last reported.
    reconnecting: bool,
    online: bool,
    objects: Vec<String>, // Printer objects to query, chosen from Klipper's object list.
    chamber: String,      // The temperature object named for the chamber, if any.
    fan_objects: Vec<String>,
    report: Value, // printer/objects/query's status.
    error: String,
    updated_at: i64,
    snapshot_url: String,
    frame: Vec<u8>,
    frame_at: i64,
    camera_connected: bool,
    camera_error: String,
}

/// Polls a Klipper printer's objects through Moonraker's HTTP API, and the first webcam's JPEG
/// snapshot.
pub struct MoonrakerMonitor {
    api: Arc<Api>,
    state: Arc<Mutex<State>>,
    tasks: Tasks,
}

impl MoonrakerMonitor {
    pub fn new(connection: &Value) -> Result<Self, String> {
        Ok(Self { api: Arc::new(Api::new(connection)?), state: Default::default(), tasks: Tasks::default() })
    }
}

// Moonraker wraps results in {"result": …} and failures in {"error": {"message": …}}.
async fn call(request: reqwest::RequestBuilder) -> Result<Value, String> {
    let result = request.send().await;
    let status = status_of(&result);
    match result {
        Ok(response) => {
            let ok = response.status().is_success();
            let reason = response.status().canonical_reason().unwrap_or("").to_string();
            let body = parse(&response.bytes().await.unwrap_or_default());
            if ok {
                return Ok(body.at("result").clone());
            }
            let message = body.at("error").at("message").text();
            let message =
                if message.is_empty() { format!("Error transferring - server replied: {reason}") } else { message.to_string() };
            Err(format!("Moonraker request failed (HTTP {status}): {message}{}", hint(status)))
        }
        Err(error) => Err(format!("Moonraker request failed (HTTP {status}): {}{}", error_string(&error), hint(status))),
    }
}

fn percent_encode(text: &str) -> String {
    text.bytes()
        .map(|b| {
            if b.is_ascii_alphanumeric() || b"-._~".contains(&b) { (b as char).to_string() } else { format!("%{b:02X}") }
        })
        .collect()
}

async fn list_objects(api: &Api, state: &Mutex<State>) -> Result<(), String> {
    let result = call(api.request(reqwest::Method::GET, "/printer/objects/list", "", Some(Duration::from_secs(10)))).await?;
    let available: Vec<String> = result.at("objects").items().iter().map(|v| v.text().to_string()).collect();
    let mut state = state.lock().unwrap();
    let mut objects = vec!["webhooks".to_string()];
    for name in ["print_stats", "display_status", "virtual_sdcard", "heater_bed", "extruder", "toolhead", "gcode_move", "fan"] {
        if available.iter().any(|a| a == name) {
            objects.push(name.to_string());
        }
    }
    state.chamber.clear();
    state.fan_objects.clear();
    for name in &available {
        let kind = name.split(' ').next().unwrap_or("");
        if state.chamber.is_empty()
            && name.to_lowercase().contains("chamber")
            && ["temperature_sensor", "temperature_fan", "heater_generic"].contains(&kind)
        {
            state.chamber = name.clone();
        }
        if name == "fan" || (["fan_generic", "heater_fan", "controller_fan"].contains(&kind) && name.contains(' ')) {
            state.fan_objects.push(name.clone());
        }
    }
    if !state.chamber.is_empty() {
        objects.push(state.chamber.clone());
    }
    for fan in state.fan_objects.clone() {
        if !objects.contains(&fan) {
            objects.push(fan);
        }
    }
    state.objects = objects;
    Ok(())
}

/// One poll; true when the printer just came back online.
async fn refresh(api: &Api, state: &Mutex<State>) -> Result<bool, String> {
    if state.lock().unwrap().objects.is_empty() {
        list_objects(api, state).await?;
    }
    let query = state.lock().unwrap().objects.iter().map(|o| percent_encode(o)).collect::<Vec<_>>().join("&");
    let result = call(api.request(reqwest::Method::GET, "/printer/objects/query", &query, Some(Duration::from_secs(10)))).await?;
    let mut state = state.lock().unwrap();
    let reconnected = !state.online;
    state.online = true;
    state.report = result.at("status").clone();
    state.error.clear();
    state.retries = 0;
    state.updated_at = now_ms();
    // Until Klipper is ready, Moonraker lists only a few objects; list them again each poll so the
    // printer's heaters and print stats appear once it is, without waiting for a failure.
    if state.report.at("webhooks").at("state").text() != "ready" || !state.objects.iter().any(|o| o == "print_stats") {
        state.objects.clear();
    }
    Ok(reconnected)
}

async fn list_webcams(api: &Api, state: &Mutex<State>) -> bool {
    let result = call(api.request(reqwest::Method::GET, "/server/webcams/list", "", Some(Duration::from_secs(10)))).await;
    let mut state = state.lock().unwrap();
    let result = match result {
        Ok(result) => result,
        Err(message) => {
            state.snapshot_url.clear();
            state.camera_error = format!("Moonraker did not list webcams. {message}");
            return false;
        }
    };
    state.snapshot_url.clear();
    let mut found = String::new();
    for webcam in result.at("webcams").items() {
        let url = webcam.at("snapshot_url").text().trim();
        if webcam.at("enabled").as_bool().unwrap_or(true) && !url.is_empty() {
            found = url.to_string();
            break;
        }
    }
    if found.is_empty() {
        state.camera_error = "No webcam with a snapshot URL is configured in Moonraker.".into();
        return false;
    }
    // Webcam URLs are written for the browser: relative ones go through the web frontend (port 80,
    // not Moonraker's 7125), and localhost means the printer's host.
    let base = if api.origin.port == 7125 {
        format!("http://{}/", if api.origin.host.contains(':') { format!("[{}]", api.origin.host) } else { api.origin.host.clone() })
    } else {
        api.origin.url("http", "/")
    };
    state.snapshot_url = match reqwest::Url::parse(&found) {
        Ok(mut url) => {
            if matches!(url.host_str(), Some("localhost") | Some("127.0.0.1")) {
                let _ = url.set_host(Some(&api.origin.host));
            }
            url.to_string()
        }
        Err(_) => reqwest::Url::parse(&base).and_then(|b| b.join(&found)).map(|u| u.to_string()).unwrap_or_default(),
    };
    !state.snapshot_url.is_empty()
}

async fn snapshots(state: Arc<Mutex<State>>) {
    loop {
        let url = state.lock().unwrap().snapshot_url.clone();
        let result = http().get(&url).timeout(Duration::from_secs(5)).send().await.and_then(|r| r.error_for_status());
        let data = match result {
            Ok(response) => response.bytes().await.map_err(|e| e.to_string()),
            Err(error) => Err(error_string(&error)),
        };
        let delay = {
            let mut state = state.lock().unwrap();
            match data {
                Err(error) => state.camera_error = format!("Webcam snapshot failed: {error}"),
                Ok(data) if !data.starts_with(b"\xFF\xD8") => state.camera_error = "The webcam snapshot is not a JPEG.".into(),
                Ok(data) => {
                    state.frame = data.to_vec();
                    state.frame_at = now_ms();
                    state.camera_connected = true;
                    state.camera_error.clear();
                }
            }
            if state.camera_error.is_empty() {
                SNAPSHOT_INTERVAL
            } else {
                state.camera_connected = false;
                RECONNECT_DELAY
            }
        };
        sleep(delay).await;
    }
}

async fn run(api: Arc<Api>, state: Arc<Mutex<State>>) {
    let mut _snapshot: Option<AbortOnDrop> = None;
    loop {
        match refresh(&api, &state).await {
            Ok(reconnected) => {
                if reconnected {
                    _snapshot = None;
                    if list_webcams(&api, &state).await {
                        _snapshot = Some(AbortOnDrop::spawn(snapshots(state.clone())));
                    }
                }
                sleep(POLL_INTERVAL).await;
            }
            Err(message) => {
                {
                    let mut state = state.lock().unwrap();
                    state.online = false;
                    state.error = message;
                    // Klipper may come back with a different config, so choose objects again.
                    state.objects.clear();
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

impl Monitor for MoonrakerMonitor {
    fn start(&mut self) {
        self.tasks.spawn(run(self.api.clone(), self.state.clone()));
    }

    fn control(&self, command: &Value) -> Result<(), String> {
        let state = self.state.lock().unwrap();
        if !state.online {
            return Err("The printer is not connected yet.".into());
        }
        let action = command.at("action").text();
        let print_state = state.report.at("print_stats").at("state").text().to_string();
        let (path, body) = match action {
            "pause" | "resume" => (format!("/printer/print/{action}"), json!({})),
            "stop" => ("/printer/print/cancel".to_string(), json!({})),
            "speed" => {
                let level = command.at("level");
                let value = level.num();
                if !level.is_number() || value.fract() != 0.0 || !(1.0..=4.0).contains(&value) {
                    return Err("speed needs a level from 1 (silent) to 4 (ludicrous).".into());
                }
                if print_state != "printing" && print_state != "paused" {
                    return Err("The printer is not printing.".into());
                }
                let percents = [50, 100, 124, 166];
                ("/printer/gcode/script".into(), json!({"script": format!("M220 S{}", percents[value as usize - 1])}))
            }
            "home" | "move" => {
                // Jogging during a print would ruin it; Klipper's PAUSE/RESUME macros restore the position.
                if print_state == "printing" {
                    return Err("The printer is printing. Pause or stop the print before moving it.".into());
                }
                let mut gcode = "G28".to_string();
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
                    // Klipper refuses to jog an unhomed axis; say so now instead of in a later error.
                    if axis != "e" && !state.report.at("toolhead").at("homed_axes").text().contains(axis) {
                        return Err(format!("Home the printer before moving {}.", axis.to_uppercase()));
                    }
                    let step = format!("{distance:.2}");
                    // Klipper keeps G91/M83 after a jog, which would corrupt a paused print on resume;
                    // saving and restoring the G-code state leaves the print's modes untouched.
                    let jog = if axis == "e" {
                        format!("M83\nG1 E{step} F300")
                    } else {
                        format!("G91\nG1 {}{step}{}", axis.to_uppercase(), if axis == "z" { " F600" } else { " F3000" })
                    };
                    gcode = format!("SAVE_GCODE_STATE NAME=mirdain_jog\n{jog}\nRESTORE_GCODE_STATE NAME=mirdain_jog");
                }
                ("/printer/gcode/script".into(), json!({"script": gcode}))
            }
            _ => return Err("action must be pause, resume, stop, home, move, or speed.".into()),
        };
        drop(state);
        let api = self.api.clone();
        let state = self.state.clone();
        tokio::spawn(async move {
            // Moonraker answers a G-code script only once it finishes; homing or a long move takes a while.
            let request = api
                .request(reqwest::Method::POST, &path, "", Some(Duration::from_secs(120)))
                .header("Content-Type", "application/json")
                .body(crate::json::compact(&body));
            if let Err(message) = call(request).await {
                state.lock().unwrap().error = message;
            }
        });
        Ok(())
    }

    fn status(&self) -> Value {
        let s = self.state.lock().unwrap();
        let object = |name: &str| s.report.at(name);
        let rounded = |value: &Value| if value.is_number() { num((value.num() * 10.0).round() / 10.0) } else { Value::Null };
        let print_stats = object("print_stats");
        let klipper_state = object("webhooks").at("state").text();
        let print_state = print_stats.at("state").text();

        // Klipper's print states, mapped to Bambu's names; a cancelled print reads as FAILED, as on Bambu.
        let state = if ["shutdown", "error"].contains(&klipper_state) || ["error", "cancelled"].contains(&print_state) {
            json!("FAILED")
        } else {
            match print_state {
                "standby" => json!("IDLE"),
                "printing" => json!("RUNNING"),
                "paused" => json!("PAUSE"),
                "complete" => json!("FINISH"),
                _ => Value::Null,
            }
        };
        let print_error = if ["shutdown", "error"].contains(&klipper_state) {
            json!(object("webhooks").at("state_message").text())
        } else if print_state == "error" {
            json!(print_stats.at("message").text())
        } else {
            Value::Null
        };

        // display_status falls back to the file position when the G-code sends no M73.
        let progress_value =
            if s.report.get("display_status").is_some() { object("display_status").at("progress") } else { object("virtual_sdcard").at("progress") };
        let progress = progress_value.num();
        let duration = print_stats.at("print_duration").num();
        let remaining = if print_state == "complete" {
            json!(0)
        } else if (print_state == "printing" || print_state == "paused") && progress > 0.0 && duration > 0.0 {
            json!(((duration / progress - duration) / 60.0).round() as i64)
        } else {
            Value::Null
        };

        let file = print_stats.at("filename").text();
        // Forward's sender appends "-" and 8 hex digits so uploads never overwrite each other.
        let mut name = file.rsplit('/').next().unwrap_or("").to_string();
        if name.to_lowercase().ends_with(".gcode") {
            name.truncate(name.len() - 6);
        }
        if name.len() >= 9 {
            let tail = &name[name.len() - 9..];
            if tail.starts_with('-') && tail[1..].chars().all(|c| c.is_ascii_digit() || ('a'..='f').contains(&c)) {
                name.truncate(name.len() - 9);
            }
        }
        let info = print_stats.at("info");

        let speed_factor = object("gcode_move").at("speed_factor");
        let speed_level = if speed_factor.is_number() {
            let factors = [0.5, 1.0, 1.24, 1.66];
            let mut nearest = 0;
            for i in 1..4 {
                if (factors[i] - speed_factor.num()).abs() < (factors[nearest] - speed_factor.num()).abs() {
                    nearest = i;
                }
            }
            json!(nearest + 1)
        } else {
            Value::Null
        };

        let mut fans = Map::new();
        for fan in &s.fan_objects {
            let key = if fan == "fan" { "part".to_string() } else { fan.split(' ').nth(1).unwrap_or("").to_string() };
            fans.insert(key, object(fan).at("speed").clone());
        }

        let connected = s.online && s.updated_at != 0;
        let number_or_null = |v: &Value| if v.is_number() { v.clone() } else { Value::Null };
        json!({
            "connected": connected,
            // Waiting to reconnect, or reconnecting, after a failed or dropped connection; attempt
            // counts the reconnects since the printer last reported.
            "retrying": !connected && (s.retries > 0 || s.reconnecting),
            "attempt": s.retries,
            "error": text_or_null(&s.error),
            "updated_at": if s.updated_at != 0 { json!(s.updated_at) } else { Value::Null },
            "state": state,
            "job": {
                "name": text_or_null(&name),
                "file": text_or_null(file),
                "progress": if progress_value.is_number() { num((progress * 1000.0).round() / 10.0) } else { Value::Null },
                "remaining_minutes": remaining,
                "layer": number_or_null(info.at("current_layer")),
                "total_layers": number_or_null(info.at("total_layer")),
                "stage": Value::Null,
                "speed_level": speed_level,
            },
            "temperatures": {
                "bed": rounded(object("heater_bed").at("temperature")),
                "bed_target": rounded(object("heater_bed").at("target")),
                "nozzle": rounded(object("extruder").at("temperature")),
                "nozzle_target": rounded(object("extruder").at("target")),
                "chamber": if s.chamber.is_empty() { Value::Null } else { rounded(object(&s.chamber).at("temperature")) },
            },
            "fans": fans,
            "errors": {"print_error": print_error, "hms": Value::Null},
            "filaments": [],
            "camera": camera_status(&s.frame, s.frame_at, s.camera_connected, &s.camera_error),
            "capabilities": {"move": true, "speed": true, "camera": !s.snapshot_url.is_empty(), "z": "head"},
            "report": s.report,
        })
    }
}
