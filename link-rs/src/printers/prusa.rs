//! Prusa printers through PrusaLink (PrusaSender.cpp, PrusaMonitor.cpp). Mirdain's
//! slicer sends plain G-code, which goes to the printer as it is: no BGCODE conversion.

pub mod common;

use super::*;
use crate::json::{now_ms, parse, text_or_null, J};
use common::{reply, Digest};
use serde_json::json;
use std::sync::{Arc, Mutex};
use tokio::time::sleep;

const POLL_INTERVAL: Duration = Duration::from_millis(2000);
const RECONNECT_DELAY: Duration = Duration::from_millis(5000);

pub struct PrusaSender;

impl Sender for PrusaSender {
    fn create_monitor(&self, connection: &Value) -> Result<Option<Box<dyn Monitor>>, String> {
        Ok(Some(Box::new(PrusaMonitor::new(connection)?)))
    }

    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

/// PrusaLink's redirects aren't followed (ManualRedirectPolicy in C++).
fn client() -> &'static reqwest::Client {
    static CLIENT: std::sync::LazyLock<reqwest::Client> = std::sync::LazyLock::new(|| {
        reqwest::Client::builder()
            .no_proxy()
            .connect_timeout(Duration::from_secs(10))
            .redirect(reqwest::redirect::Policy::none())
            .build()
            .expect("HTTP client")
    });
    &CLIENT
}

/// PrusaLink's address and its credentials: an API key, or a Digest user and password.
struct Link {
    origin: Address,
    api_key: String,
    digest: Option<Digest>,
}

impl Link {
    fn new(connection: &Value) -> Result<Self, String> {
        let origin = address(connection, 80)?;
        let api_key = connection.at("api_key").text().trim().to_string();
        let password = connection.at("password").text();
        if api_key.is_empty() && password.is_empty() {
            return Err("PrusaLink requires api_key or a Digest password (username defaults to maker).".into());
        }
        let username = connection.at("username").as_str().unwrap_or("maker");
        let digest = if api_key.is_empty() { Some(Digest::new(username, password)) } else { None };
        Ok(Self { origin, api_key, digest })
    }

    async fn request(
        &self,
        method: reqwest::Method,
        path: &str,
        json_accept: bool,
        timeout: Option<Duration>,
        build: impl Fn(reqwest::RequestBuilder) -> reqwest::RequestBuilder,
    ) -> common::Reply {
        let url = self.origin.url("http", path);
        let result = common::send(client(), method, &url, self.digest.as_ref(), |mut request| {
            if let Some(timeout) = timeout {
                request = request.timeout(timeout);
            }
            if json_accept {
                request = request.header("Accept", "application/json");
            }
            if !self.api_key.is_empty() {
                request = request.header("X-Api-Key", &self.api_key);
            }
            build(request)
        })
        .await;
        reply(result).await
    }
}

fn accepted(reply: &common::Reply) -> Result<(), SendError> {
    if reply.error.is_none() && (200..300).contains(&reply.status) {
        return Ok(());
    }
    Err(SendError::new(format!(
        "PrusaLink request failed (HTTP {}): {}",
        reply.status,
        reply.error.clone().unwrap_or_else(|| format!("HTTP {}", reply.status))
    )))
}

async fn get(link: &Link, path: &str) -> Result<Value, SendError> {
    let reply = link.request(reqwest::Method::GET, path, true, Some(Duration::from_secs(15)), |r| r).await;
    accepted(&reply)?;
    let document = parse(&reply.body);
    if !document.is_object() {
        return Err(SendError::new("PrusaLink returned an invalid JSON response."));
    }
    Ok(document)
}

fn strip_slashes(text: &str) -> String {
    let text = text.strip_prefix('/').unwrap_or(text);
    text.strip_suffix('/').unwrap_or(text).to_string()
}

async fn send(mut file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let link = Link::new(connection)?;
    let mut storage = connection.at("storage").text().to_string();
    if connection.get("storage").is_some() {
        let inner = storage.strip_prefix('/').unwrap_or(&storage);
        let inner = inner.strip_suffix('/').unwrap_or(inner);
        if inner.is_empty() || inner.contains('/') {
            return Err(SendError::new("PrusaLink storage must name a storage such as usb, local, or sdcard."));
        }
    }
    storage = strip_slashes(&storage);

    // Buddy firmware has a 168-byte URL buffer; archive member names can exceed it.
    let stem: String = file.filename.chars().take(file.filename.chars().count().saturating_sub(6)).take(32).collect();
    file.filename = format!("{stem}-{}.gcode", uuid::Uuid::new_v4().simple());
    progress.report(SendStage::Connecting, "Connecting to PrusaLink…");
    let info = get(&link, "/api/version").await?;
    let modern = info.at("capabilities").at("upload-by-put").flag();

    progress.report(SendStage::Connecting, "Checking Prusa printer…");
    let status = get(&link, if modern { "/api/v1/status" } else { "/api/printer" }).await?;
    let ready = if modern {
        ["IDLE", "READY", "FINISHED", "STOPPED"].contains(&status.at("printer").at("state").text())
    } else {
        let flags = status.at("state").at("flags");
        flags.at("operational").flag()
            && !["printing", "paused", "cancelling", "pausing", "error"].iter().any(|f| flags.at(f).flag())
    };
    if !ready {
        return Err(SendError::new("PrusaLink printer is busy or not ready to print."));
    }

    progress.report(SendStage::Connecting, "Selecting Prusa storage…");
    if !modern {
        if storage.is_empty() {
            storage = "local".into();
        }
        if storage != "local" && storage != "sdcard" {
            return Err(SendError::new("This PrusaLink version requires local or sdcard storage."));
        }
    } else {
        let result = get(&link, "/api/v1/storage").await?;
        let chosen = result.at("storage_list").items().iter().find_map(|item| {
            let name = strip_slashes(item.at("path").text());
            (item.at("available").flag()
                && !item.at("read_only").flag()
                && !name.is_empty()
                && (storage.is_empty() || storage == name))
                .then_some(name)
        });
        match chosen {
            Some(name) => storage = name,
            None => {
                return Err(SendError::new(
                    "PrusaLink has no available writable storage. Check the USB drive or connection.storage.",
                ))
            }
        }
    }

    let upload_name = "Prusa";
    let reply = if modern {
        let path = format!("/api/v1/files/{storage}/{}", file.filename);
        link.request(reqwest::Method::PUT, &path, true, None, |request| {
            request
                .header("Content-Type", "application/octet-stream")
                .header("Print-After-Upload", "?1")
                .header("Overwrite", "?0")
                .body(upload_body(file.data.clone(), progress.clone(), upload_name))
        })
        .await
    } else {
        link.request(reqwest::Method::POST, &format!("/api/files/{storage}"), true, None, |request| {
            let form = reqwest::multipart::Form::new().text("select", "true").text("print", "true").part(
                "file",
                upload_part(file.data.clone(), &file.filename, progress.clone(), upload_name),
            );
            request.multipart(form)
        })
        .await
    };
    accepted(&reply)
}

#[derive(Default)]
struct State {
    online: bool,
    retries: i64, // Reconnects since the printer last reported.
    reconnecting: bool,
    error: String,
    updated_at: i64,
    report: Value, // GET /api/v1/status
    job: Value,    // GET /api/v1/job, fetched once per job id
    frame: Vec<u8>,
    frame_type: String,
    frame_at: i64,
    camera_connected: bool,
    camera_error: String,
}

/// Polls PrusaLink's v1 status, the current job's file, and the default camera's snapshot. A
/// connection with camera_ip names an RTSP camera (a Buddy3D's rtsp://<camera_ip>/live), read
/// through FFmpeg. PrusaLink has no G-code, jog, or speed endpoint, so control() takes
/// only pause, resume, and stop.
pub struct PrusaMonitor {
    link: Arc<Link>,
    camera_url: String, // The RTSP camera from camera_ip; empty to use PrusaLink's snapshots.
    camera_name: String,
    state: Arc<Mutex<State>>,
    tasks: Tasks,
}

impl PrusaMonitor {
    pub fn new(connection: &Value) -> Result<Self, String> {
        let link = Link::new(connection)?;
        // A bare address is a Buddy3D, whose local stream is rtsp://<address>/live; a full URL is any RTSP camera.
        let camera_address = connection.at("camera_ip").text().trim();
        let (camera_url, camera_name) = if camera_address.starts_with("rtsp://") || camera_address.starts_with("rtsps://") {
            (camera_address.to_string(), "camera".to_string())
        } else if !camera_address.is_empty() {
            (format!("rtsp://{camera_address}/live"), "Buddy3D camera".to_string())
        } else {
            (String::new(), String::new())
        };
        Ok(Self { link: Arc::new(link), camera_url, camera_name, state: Default::default(), tasks: Tasks::default() })
    }
}

async fn monitor_get(link: &Link, path: &str) -> Result<common::Reply, String> {
    let reply = link.request(reqwest::Method::GET, path, false, Some(Duration::from_secs(10)), |r| r).await;
    match &reply.error {
        Some(error) => Err(format!("PrusaLink request failed (HTTP {}): {error}", reply.status)),
        None => Ok(reply),
    }
}

async fn poll(link: &Link, state: &Mutex<State>) -> Result<(), String> {
    let status = parse(&monitor_get(link, "/api/v1/status").await?.body);
    if !status.at("printer").is_object() {
        return Err("PrusaLink returned an invalid status.".into());
    }
    let id = status.at("job").get("id").cloned();
    let fetch = {
        let mut state = state.lock().unwrap();
        if id.is_none() {
            state.job = Value::Null;
        }
        // The status has no file name; a job's file never changes, so fetch it once per job.
        id.as_ref().is_some_and(|id| state.job.get("id") != Some(id))
    };
    let job = if fetch {
        // 204 (the job just ended) leaves it empty.
        let body = parse(&monitor_get(link, "/api/v1/job").await?.body);
        Some(if body.is_object() { body } else { Value::Null })
    } else {
        None
    };
    let mut state = state.lock().unwrap();
    if let Some(job) = job {
        state.job = job;
    }
    state.report = status;
    state.online = true;
    state.error.clear();
    state.retries = 0;
    state.updated_at = now_ms();
    Ok(())
}

async fn run(link: Arc<Link>, state: Arc<Mutex<State>>) {
    loop {
        match poll(&link, &state).await {
            Ok(()) => sleep(POLL_INTERVAL).await,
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

// Snapshots come from the default camera, which only some PrusaLink installs have; the rest
// answer 404 or 204, and are asked again at the reconnect delay.
async fn snapshots(link: Arc<Link>, state: Arc<Mutex<State>>) {
    loop {
        let reply = link.request(reqwest::Method::GET, "/api/v1/cameras/snap", false, Some(Duration::from_secs(10)), |r| r).await;
        let connected = {
            let mut state = state.lock().unwrap();
            state.camera_connected = reply.error.is_none() && reply.status == 200 && !reply.body.is_empty();
            if state.camera_connected {
                state.frame = reply.body.to_vec();
                state.frame_type =
                    if reply.content_type.starts_with("image/") { reply.content_type.clone() } else { "image/jpeg".into() };
                state.frame_at = now_ms();
            } else {
                state.camera_error = match reply.status {
                    404 => "PrusaLink has no camera.".into(),
                    204 => "PrusaLink's camera has no image yet.".into(),
                    code => format!(
                        "PrusaLink camera snapshot failed (HTTP {code}): {}",
                        reply.error.clone().unwrap_or_else(|| "Unknown error".into())
                    ),
                };
            }
            state.camera_connected
        };
        sleep(if connected { POLL_INTERVAL } else { RECONNECT_DELAY }).await;
    }
}

// PrusaLink printer.state to Bambu's gcode_state names.
fn map_state(state: &str, has_job: bool) -> Value {
    match state {
        "IDLE" | "READY" => json!("IDLE"),
        "BUSY" => json!(if has_job { "PREPARE" } else { "IDLE" }),
        "PRINTING" => json!("RUNNING"),
        // ATTENTION waits for the user mid-print, e.g. after a filament runout.
        "PAUSED" | "ATTENTION" => json!("PAUSE"),
        "FINISHED" => json!("FINISH"),
        "STOPPED" | "ERROR" => json!("FAILED"),
        _ => Value::Null,
    }
}

/// The RTSP camera's JPEGs, through FFmpeg; after a failure, a new try 5 seconds later.
async fn rtsp_camera(url: String, name: String, state: Arc<Mutex<State>>) {
    loop {
        let latest = state.clone();
        let message = rtsp::read(&url, &name, "Check the camera's address, and turn on its RTSP stream in the Prusa app.", move |jpeg| {
            let mut state = latest.lock().unwrap();
            state.frame = jpeg;
            state.frame_type = "image/jpeg".into();
            state.frame_at = now_ms();
            state.camera_connected = true;
        })
        .await;
        {
            let mut state = state.lock().unwrap();
            state.frame.clear();
            state.camera_connected = false;
            state.camera_error = message;
        }
        sleep(RECONNECT_DELAY).await;
    }
}

impl Monitor for PrusaMonitor {
    fn start(&mut self) {
        self.tasks.spawn(run(self.link.clone(), self.state.clone()));
        if self.camera_url.is_empty() {
            self.tasks.spawn(snapshots(self.link.clone(), self.state.clone()));
        } else {
            self.tasks.spawn(rtsp_camera(self.camera_url.clone(), self.camera_name.clone(), self.state.clone()));
        }
    }

    fn control(&self, command: &Value) -> Result<(), String> {
        let state = self.state.lock().unwrap();
        if !state.online {
            return Err("The printer is not connected yet.".into());
        }
        let action = command.at("action").text().to_string();
        if action == "home" || action == "move" {
            return Err("PrusaLink has no API for moving the printer.".into());
        }
        if action == "speed" {
            return Err("PrusaLink cannot set the print speed.".into());
        }
        if !["pause", "resume", "stop"].contains(&action.as_str()) {
            return Err("action must be pause, resume, or stop.".into());
        }
        let id = state.report.at("job").at("id");
        if !id.is_number() {
            return Err("The printer has no print job.".into());
        }
        let path = format!("/api/v1/job/{}", id.num() as i64);
        drop(state);
        let link = self.link.clone();
        let state = self.state.clone();
        tokio::spawn(async move {
            let reply = if action == "stop" {
                link.request(reqwest::Method::DELETE, &path, false, Some(Duration::from_secs(10)), |r| r).await
            } else {
                link.request(reqwest::Method::PUT, &format!("{path}/{action}"), false, Some(Duration::from_secs(10)), |r| r.body(""))
                    .await
            };
            if let Some(error) = reply.error {
                state.lock().unwrap().error = format!("PrusaLink rejected {action} (HTTP {}): {error}", reply.status);
            }
        });
        Ok(())
    }

    fn status(&self) -> Value {
        let s = self.state.lock().unwrap();
        let printer = s.report.at("printer");
        let current = s.report.at("job");
        let file = s.job.at("file");
        let state = printer.at("state").text();

        // The nearest of the contract's feed-rate levels to PrusaLink's speed percentage.
        let speed = printer.at("speed");
        let speed_level = if speed.is_number() {
            let levels = [50.0, 100.0, 124.0, 166.0];
            let mut nearest = 0;
            for i in 1..4 {
                if (levels[i] - speed.num()).abs() < (levels[nearest] - speed.num()).abs() {
                    nearest = i;
                }
            }
            json!(nearest + 1)
        } else {
            Value::Null
        };
        let remaining = current.at("time_remaining");
        let problem = printer.at("status_printer");
        let print_error = if problem.get("ok") == Some(&json!(false)) && problem.get("message").is_some() {
            problem.at("message").clone()
        } else if state == "ERROR" || state == "ATTENTION" {
            json!(state)
        } else {
            Value::Null
        };
        let file_path = if file.get("name").is_some() {
            json!(format!("{}/{}", file.at("path").text(), file.at("name").text()))
        } else {
            Value::Null
        };
        let name = file.at(if file.get("display_name").is_some() { "display_name" } else { "name" }).clone();

        json!({
            "connected": s.online,
            "retrying": !s.online && (s.retries > 0 || s.reconnecting),
            "attempt": s.retries,
            "error": text_or_null(&s.error),
            "updated_at": if s.updated_at != 0 { json!(s.updated_at) } else { Value::Null },
            "state": if s.updated_at != 0 { map_state(state, current.get("id").is_some()) } else { Value::Null },
            "job": {
                "name": name,
                "file": file_path,
                "progress": current.at("progress").clone(),
                "remaining_minutes": if remaining.is_number() { json!((remaining.num() / 60.0).round() as i64) } else { Value::Null },
                "layer": Value::Null,
                "total_layers": Value::Null,
                "stage": Value::Null,
                "speed_level": speed_level,
            },
            "temperatures": {
                "bed": printer.at("temp_bed").clone(),
                "bed_target": printer.at("target_bed").clone(),
                "nozzle": printer.at("temp_nozzle").clone(),
                "nozzle_target": printer.at("target_nozzle").clone(),
                "chamber": Value::Null,
            },
            "fans": {"hotend": printer.at("fan_hotend").clone(), "print": printer.at("fan_print").clone()},
            "errors": {"print_error": print_error, "hms": Value::Null},
            "filaments": [],
            "camera": {
                "connected": s.camera_connected,
                "image": if s.frame.is_empty() { Value::Null } else {
                    use base64::Engine;
                    json!(format!("data:{};base64,{}", s.frame_type, base64::engine::general_purpose::STANDARD.encode(&s.frame)))
                },
                "captured_at": if s.frame_at != 0 { json!(s.frame_at) } else { Value::Null },
                "error": if s.camera_connected || s.camera_error.is_empty() { Value::Null } else { json!(s.camera_error) },
            },
            "capabilities": {"move": false, "speed": false, "camera": !s.frame.is_empty() || !self.camera_url.is_empty(), "z": "head"},
            "report": {"status": if s.report.is_null() { json!({}) } else { s.report.clone() },
                       "job": if s.job.is_null() { json!({}) } else { s.job.clone() }},
        })
    }
}
