//! UltiMaker S-line printers (S3, S5, S7) through their local HTTP API (UltimakerSender.cpp,
//! UltimakerMonitor.cpp).

use super::prusa::common::{self, reply, Digest};
use super::*;
use crate::json::{num, now_ms, parse, text_or_null, J};
use serde_json::json;
use std::collections::HashMap;
use std::sync::{Arc, Mutex};
use tokio::time::sleep;

const POLL_INTERVAL: Duration = Duration::from_millis(2000);
const RECONNECT_DELAY: Duration = Duration::from_millis(5000);

/// The id and key approved on an UltiMaker's touchscreen for its Digest-authenticated writes.
#[derive(Clone, Default)]
struct Credentials {
    id: String,
    key: String,
}

type Approved = Arc<Mutex<Credentials>>;

// Approvals live for the process, by printer address, so later sends and monitors need none.
fn approved_for(origin: &Address) -> Approved {
    static APPROVED: std::sync::LazyLock<Mutex<HashMap<String, Approved>>> = std::sync::LazyLock::new(Default::default);
    APPROVED.lock().unwrap().entry(origin.url("ultimaker-api", "")).or_default().clone()
}

pub struct UltimakerSender;

impl Sender for UltimakerSender {
    fn create_monitor(&self, connection: &Value) -> Result<Option<Box<dyn Monitor>>, String> {
        Ok(Some(Box::new(UltimakerMonitor::new(connection)?)))
    }

    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

/// A request with Digest auth from the given credentials when the printer asks for it.
async fn request(
    origin: &Address,
    digest: &Digest,
    method: reqwest::Method,
    path: &str,
    timeout: Option<Duration>,
    build: impl Fn(reqwest::RequestBuilder) -> reqwest::RequestBuilder,
) -> common::Reply {
    let url = origin.url("http", path);
    let result = common::send(http(), method, &url, Some(digest), |mut request| {
        if let Some(timeout) = timeout {
            request = request.timeout(timeout);
        }
        build(request)
    })
    .await;
    reply(result).await
}

// 401 and 404 pass through to the caller; other failures end the send.
async fn get(origin: &Address, digest: &Digest, path: &str) -> Result<(u16, Value), SendError> {
    let reply = request(origin, digest, reqwest::Method::GET, path, Some(Duration::from_secs(15)), |r| r).await;
    match &reply.error {
        Some(error) if reply.status != 401 && reply.status != 404 => {
            Err(SendError::new(format!("UltiMaker request failed (HTTP {}): {error}", reply.status)))
        }
        _ => Ok((reply.status, parse(&reply.body))),
    }
}

async fn send(file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let origin = address(connection, 80)?;
    let approved = approved_for(&origin);
    {
        let mut credentials = approved.lock().unwrap();
        if credentials.id.is_empty() {
            credentials.id = connection.at("auth_id").text().trim().to_string();
            credentials.key = connection.at("auth_key").text().trim().to_string();
        }
    }
    let timeout = Some(Duration::from_secs(15));
    let current = || approved.lock().unwrap().clone();
    let digest_for = |credentials: &Credentials| Digest::new(&credentials.id, &credentials.key);
    let mut digest = digest_for(&current());

    progress.report(SendStage::Connecting, "Connecting to UltiMaker…");
    // GET /auth/verify needs Digest credentials and answers 401 when the printer no longer knows them.
    let verified = !current().id.is_empty() && get(&origin, &digest, "/api/v1/auth/verify").await?.0 == 200;
    if !verified {
        let anonymous = digest_for(&Credentials::default());
        let reply = request(&origin, &anonymous, reqwest::Method::POST, "/api/v1/auth/request", timeout, |r| {
            r.header("Content-Type", "application/x-www-form-urlencoded")
                .body("application=Mirdain%20Forward&user=Mirdain%20Forward")
        })
        .await;
        if let Some(error) = reply.error {
            return Err(SendError::new(format!("UltiMaker authorization request failed: {error}")));
        }
        let result = parse(&reply.body);
        let credentials = Credentials { id: result.at("id").text().to_string(), key: result.at("key").text().to_string() };
        *approved.lock().unwrap() = credentials.clone();
        if credentials.id.is_empty() || credentials.key.is_empty() {
            return Err(SendError::new("UltiMaker did not return authorization credentials."));
        }
        digest = digest_for(&credentials);
        progress.report(SendStage::Connecting, "Allow Mirdain Forward on the UltiMaker's touchscreen…");
        let mut polls = 0;
        loop {
            let (_, result) = get(&origin, &digest, &format!("/api/v1/auth/check/{}", credentials.id)).await?;
            let message = result.at("message").text();
            if message == "authorized" {
                break;
            }
            polls += 1;
            if message == "unauthorized" || polls >= 30 {
                *approved.lock().unwrap() = Credentials::default();
                return Err(SendError::new(if message == "unauthorized" {
                    "Mirdain Forward was denied on the UltiMaker's touchscreen."
                } else {
                    "Mirdain Forward was not allowed on the UltiMaker's touchscreen within 60 seconds."
                }));
            }
            sleep(Duration::from_millis(2000)).await;
        }
    }

    progress.report(SendStage::Connecting, "Checking UltiMaker printer…");
    let reply = request(&origin, &digest, reqwest::Method::GET, "/api/v1/printer/status", timeout, |r| r).await;
    if let Some(error) = reply.error {
        return Err(SendError::new(format!("UltiMaker status request failed: {error}")));
    }
    // A bare JSON string such as "idle", "printing", "error", "maintenance", or "booting".
    let status = String::from_utf8_lossy(&reply.body).trim().replace('"', "");
    if status != "idle" {
        return Err(SendError::new(format!("UltiMaker is busy or not ready ({status}). The current job was left running.")));
    }

    // Large uploads exceed the 15-second request limit, so no timeout.
    let reply = request(&origin, &digest, reqwest::Method::POST, "/api/v1/print_job", None, |r| {
        r.multipart(reqwest::multipart::Form::new().part(
            "file",
            upload_part(file.data.clone(), &file.filename, progress.clone(), "UltiMaker G-code"),
        ))
    })
    .await;
    if let Some(error) = reply.error {
        return Err(SendError::new(format!("UltiMaker rejected the print job (HTTP {}): {error}", reply.status)));
    }
    Ok(())
}

#[derive(Default)]
struct State {
    online: bool,
    retries: i64, // Reconnects since the printer last reported.
    reconnecting: bool,
    error: String,
    updated_at: i64,
    printer: Value, // GET /api/v1/printer
    job: Value,     // GET /api/v1/print_job, empty without a job
    frame: Vec<u8>,
    frame_at: i64,
    camera_connected: bool,
    camera_error: String,
}

struct Shared {
    origin: Address,
    configured: Credentials,
    approved: Approved,
}

impl Shared {
    // Like the sender: credentials a send approved win over the connection's.
    fn credentials(&self) -> Credentials {
        let approved = self.approved.lock().unwrap();
        if approved.id.is_empty() { self.configured.clone() } else { approved.clone() }
    }

    async fn get(&self, path: &str) -> common::Reply {
        let credentials = self.credentials();
        request(&self.origin, &Digest::new(&credentials.id, &credentials.key), reqwest::Method::GET, path, Some(Duration::from_secs(10)), |r| r).await
    }
}

/// Polls an UltiMaker S-line printer's local API (printer and print job) and its camera snapshot.
/// Reads need no credentials; pause, resume, and stop use the connection's auth_id and auth_key,
/// or those a send approved.
pub struct UltimakerMonitor {
    shared: Arc<Shared>,
    state: Arc<Mutex<State>>,
    tasks: Tasks,
}

impl UltimakerMonitor {
    pub fn new(connection: &Value) -> Result<Self, String> {
        let origin = address(connection, 80)?;
        let configured = Credentials {
            id: connection.at("auth_id").text().trim().to_string(),
            key: connection.at("auth_key").text().trim().to_string(),
        };
        let approved = approved_for(&origin);
        Ok(Self { shared: Arc::new(Shared { origin, configured, approved }), state: Default::default(), tasks: Tasks::default() })
    }
}

// 404 passes through: print_job answers it when there is no job.
fn checked(reply: common::Reply) -> Result<common::Reply, String> {
    match &reply.error {
        Some(error) if reply.status != 404 => Err(format!("UltiMaker request failed (HTTP {}): {error}", reply.status)),
        _ => Ok(reply),
    }
}

async fn poll(shared: &Shared, state: &Mutex<State>) -> Result<(), String> {
    let reply = checked(shared.get("/api/v1/printer").await)?;
    let printer = parse(&reply.body);
    if reply.status != 200 || printer.get("status").is_none() {
        return Err("UltiMaker returned an invalid printer status.".into());
    }
    let reply = checked(shared.get("/api/v1/print_job").await)?;
    let job = if reply.status == 200 { parse(&reply.body) } else { Value::Null };
    let mut state = state.lock().unwrap();
    state.printer = printer;
    state.job = if job.is_object() { job } else { Value::Null };
    state.online = true;
    state.error.clear();
    state.retries = 0;
    state.updated_at = now_ms();
    Ok(())
}

async fn run(shared: Arc<Shared>, state: Arc<Mutex<State>>) {
    loop {
        match poll(&shared, &state).await {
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

// The API redirects to the camera's JPEG snapshot on port 8080, which the client follows.
async fn snapshots(shared: Arc<Shared>, state: Arc<Mutex<State>>) {
    loop {
        let reply = shared.get("/api/v1/camera/0/snapshot").await;
        let connected = {
            let mut state = state.lock().unwrap();
            state.camera_connected = reply.error.is_none() && reply.status == 200 && reply.body.starts_with(b"\xFF\xD8");
            if state.camera_connected {
                state.frame = reply.body.to_vec();
                state.frame_at = now_ms();
            } else {
                state.camera_error = if reply.status == 404 {
                    "UltiMaker has no camera.".into()
                } else {
                    format!(
                        "UltiMaker camera snapshot failed (HTTP {}): {}",
                        reply.status,
                        reply.error.clone().unwrap_or_else(|| "Unknown error".into())
                    )
                };
            }
            state.camera_connected
        };
        sleep(if connected { POLL_INTERVAL } else { RECONNECT_DELAY }).await;
    }
}

// UltiMaker's print_job.state, or the printer status without a job, to Bambu's gcode_state names.
fn map_state(printer_status: &str, job: &Value) -> Value {
    match job.at("state").text() {
        "pre_print" => return json!("PREPARE"),
        "printing" | "resuming" | "post_print" => return json!("RUNNING"),
        "pausing" | "paused" | "wait_user_action" => return json!("PAUSE"),
        // The print is over and waits for the build plate to be cleared; result is "Finished",
        // "Aborted", or "Failed".
        "wait_cleanup" => return json!(if job.at("result").text() == "Finished" { "FINISH" } else { "FAILED" }),
        _ => {}
    }
    match printer_status {
        "printing" => json!("RUNNING"),
        "error" => json!("FAILED"),
        "idle" | "maintenance" | "booting" | "waiting_for_peripherals" => json!("IDLE"),
        _ => Value::Null,
    }
}

impl Monitor for UltimakerMonitor {
    fn start(&mut self) {
        self.tasks.spawn(run(self.shared.clone(), self.state.clone()));
        self.tasks.spawn(snapshots(self.shared.clone(), self.state.clone()));
    }

    fn control(&self, command: &Value) -> Result<(), String> {
        let state = self.state.lock().unwrap();
        if !state.online {
            return Err("The printer is not connected yet.".into());
        }
        let action = command.at("action").text().to_string();
        if action == "home" || action == "move" {
            return Err("The UltiMaker API has no command for moving the printer.".into());
        }
        if action == "speed" {
            return Err("The UltiMaker API cannot set the print speed.".into());
        }
        if !["pause", "resume", "stop"].contains(&action.as_str()) {
            return Err("action must be pause, resume, or stop.".into());
        }
        if state.job.is_empty_object() {
            return Err("The printer has no print job.".into());
        }
        let credentials = self.shared.credentials();
        if credentials.id.is_empty() {
            return Err("UltiMaker control needs auth_id and auth_key. Send a print from Forward once to approve it on \
                the printer's touchscreen, or add them to the connection."
                .into());
        }
        drop(state);
        let target = match action.as_str() {
            "pause" => "pause",
            "resume" => "print",
            _ => "abort",
        };
        let shared = self.shared.clone();
        let state = self.state.clone();
        tokio::spawn(async move {
            let body = crate::json::compact(&json!({"target": target}));
            let reply = request(
                &shared.origin,
                &Digest::new(&credentials.id, &credentials.key),
                reqwest::Method::PUT,
                "/api/v1/print_job/state",
                Some(Duration::from_secs(10)),
                |r| r.header("Content-Type", "application/json").body(body.clone()),
            )
            .await;
            if let Some(error) = reply.error {
                state.lock().unwrap().error = format!("UltiMaker rejected {action} (HTTP {}): {error}", reply.status);
            }
        });
        Ok(())
    }

    fn status(&self) -> Value {
        let s = self.state.lock().unwrap();
        let printer_status = s.printer.at("status").text();
        let bed = s.printer.at("bed").at("temperature");
        let head = s.printer.at("heads").items().first().unwrap_or(&Value::Null).clone();
        let extruders = head.at("extruders").items().to_vec();
        let nozzle = extruders.first().unwrap_or(&Value::Null).at("hotend").at("temperature").clone();

        // The printer reports each loaded material only by GUID, which is not a Mirdain material id.
        // Firmware names the key "guid" (what Cura reads) or "GUID" (the API spec).
        let loaded: Vec<Value> = extruders
            .iter()
            .enumerate()
            .filter(|(_, extruder)| {
                let material = extruder.at("active_material");
                !material.at("guid").text().is_empty() || !material.at("GUID").text().is_empty()
            })
            .map(|(i, _)| json!({"slot_id": i.to_string(), "material_id": Value::Null, "color": Value::Null, "extruder": i}))
            .collect();
        let filaments =
            if loaded.is_empty() { json!([]) } else { json!([{"id": Value::Null, "ams_type": Value::Null, "filaments": loaded}]) };

        let progress = s.job.at("progress");
        let elapsed = s.job.at("time_elapsed").num();
        let total = s.job.at("time_total").num();

        json!({
            "connected": s.online,
            "retrying": !s.online && (s.retries > 0 || s.reconnecting),
            "attempt": s.retries,
            "error": text_or_null(&s.error),
            "updated_at": if s.updated_at != 0 { json!(s.updated_at) } else { Value::Null },
            "state": if s.updated_at != 0 { map_state(printer_status, &s.job) } else { Value::Null },
            "job": {
                "name": s.job.at("name").clone(),
                "file": Value::Null,
                "progress": if progress.is_number() { num(progress.num() * 100.0) } else { Value::Null },
                "remaining_minutes": if total > 0.0 { json!(((total - elapsed).max(0.0) / 60.0).round() as i64) } else { Value::Null },
                "layer": Value::Null,
                "total_layers": Value::Null,
                "stage": Value::Null,
                "speed_level": Value::Null,
            },
            "temperatures": {
                "bed": bed.at("current").clone(),
                "bed_target": bed.at("target").clone(),
                "nozzle": nozzle.at("current").clone(),
                "nozzle_target": nozzle.at("target").clone(),
                "chamber": Value::Null,
            },
            "fans": {"head": head.at("fan").clone()},
            "errors": {
                "print_error": if printer_status == "error" { json!("The UltiMaker reports an error. Check its touchscreen.") } else { Value::Null },
                "hms": Value::Null,
            },
            "filaments": filaments,
            "camera": camera_status(&s.frame, s.frame_at, s.camera_connected, &s.camera_error),
            "capabilities": {"move": false, "speed": false, "camera": !s.frame.is_empty(), "z": "bed"},
            "report": {"printer": if s.printer.is_null() { json!({}) } else { s.printer.clone() },
                       "print_job": if s.job.is_empty_object() { Value::Null } else { s.job.clone() }},
        })
    }
}
