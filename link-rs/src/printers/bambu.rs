//! Bambu Lab printers on the LAN: MQTT over TLS, FTPS uploads and the P1/A1 camera
//! (BambuSender.cpp, BambuMonitor.cpp).

mod filaments;
mod ftps;
mod net;

use super::*;
use crate::json::{now_ms, parse, J};
use filaments::{id_string, AmsMapping};
use net::{mqtt_error, mqtt_error_code, wake, CameraFrame, WAKE_ATTEMPTS, WAKE_DELAY};
use rumqttc::{AsyncClient, Event, MqttOptions, Packet, QoS, SubscribeReasonCode, TlsConfiguration, Transport};
use serde_json::{json, Map};
use std::sync::{Arc, Mutex};
use tokio::time::{sleep, sleep_until};

const BINDINGS_MEMBER: &str = "Metadata/mirdain_filament_bindings.json";
// Bambu's reports are larger than rumqttc's 10 KiB default.
const MAX_PACKET: usize = 4 * 1024 * 1024;

pub struct BambuSender;

impl Sender for BambuSender {
    fn file_format(&self) -> FileFormat {
        FileFormat::Gcode3mf
    }

    fn create_monitor(&self, connection: &Value) -> Result<Option<Box<dyn Monitor>>, String> {
        Ok(Some(Box::new(BambuMonitor::new(connection, "")?)))
    }

    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

fn client_id() -> String {
    format!("mirdain_{}", &uuid::Uuid::new_v4().simple().to_string()[..12])
}

fn mqtt_options(address: &Address, access_code: &str, keep_alive: Option<Duration>) -> MqttOptions {
    let mut options = MqttOptions::new(client_id(), address.host.clone(), address.port);
    options.set_credentials("bblp", access_code);
    options.set_max_packet_size(MAX_PACKET, MAX_PACKET);
    if let Some(keep_alive) = keep_alive {
        options.set_keep_alive(keep_alive);
    }
    // Bambu LAN services use the printer's self-signed certificate.
    options.set_transport(Transport::tls_with_config(TlsConfiguration::Rustls(net::tls())));
    options
}

fn pushall() -> Vec<u8> {
    crate::json::compact(&json!({"pushing": {"command": "pushall", "sequence_id": "0", "version": 1, "push_target": 1}}))
        .into_bytes()
}

fn valid_serial(serial: &str) -> bool {
    !serial.is_empty() && !serial.contains(['/', '+', '#'])
}

// ---------------------------------------------------------------------------------------------
// Sending

struct Job {
    mqtt: Address,
    ftp: Address,
    serial: String,
    access_code: String,
    // Set when the connection fixes the mapping; otherwise resolved from the printer's spools.
    fixed_mapping: Option<AmsMapping>,
    color_overrides: Value,
}

impl Job {
    fn new(connection: &Value) -> Result<Self, String> {
        let mqtt = address(connection, 8883)?;
        let ftp = connection_address(connection, 990, "ftp_port")?;
        let serial = connection.at("serial_number").text().trim().to_string();
        let access_code = connection.at("access_code").text().trim().to_string();
        if !valid_serial(&serial) || access_code.is_empty() || access_code.contains(['\r', '\n']) {
            return Err("Bambu LAN requires serial_number and access_code from the printer's LAN settings.".into());
        }
        let mut fixed_mapping = None;
        if connection.get("ams_mapping").is_some() {
            let use_ams = connection.at("use_ams").flag();
            let ams_mapping = connection.at("ams_mapping").items().to_vec();
            if use_ams && ams_mapping.is_empty() {
                return Err("Set ams_mapping when use_ams is true (one slot ID per sliced filament).".into());
            }
            for slot in &ams_mapping {
                let n = slot.num();
                if !slot.is_number() || n.fract() != 0.0 || !(-1.0..=254.0).contains(&n) {
                    return Err("ams_mapping must contain integer slot IDs from -1 to 254.".into());
                }
            }
            fixed_mapping = Some(AmsMapping {
                use_ams,
                ams_mapping: if use_ams { ams_mapping } else { vec![json!(254)] },
                ams_mapping2: Vec::new(),
            });
        }
        Ok(Self { mqtt, ftp, serial, access_code, fixed_mapping, color_overrides: connection.at("color_overrides").clone() })
    }
}

async fn send(file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let job = Job::new(connection)?;
    // Match the printer client's paths using the model from the native archive.
    let mut plate = plate_file::open(file.data.clone())?;
    let members = plate_file::members(&plate);
    let printer_model = if members.iter().any(|m| m == "Metadata/project_settings.config") {
        parse(&plate_file::read(&mut plate, "Metadata/project_settings.config")?).at("printer_model").text().to_string()
    } else {
        String::new()
    };
    if job.fixed_mapping.is_none() && !members.iter().any(|m| m == BINDINGS_MEMBER) {
        return Err(SendError::new(
            "The plate has no Mirdain filament bindings, so Forward cannot match its filaments to the printer's spools. Reslice it in the Mirdain slicer, or set ams_mapping on the connection.",
        ));
    }
    let bindings = if job.fixed_mapping.is_none() { plate_file::read(&mut plate, BINDINGS_MEMBER)? } else { Vec::new() };
    drop(plate);
    let root = printer_model == "Bambu Lab H2D" || printer_model == "Bambu Lab X2D";
    let print_url_prefix = if root { "ftp:///" } else { "file:///sdcard/cache/" };
    let start_timeout =
        Duration::from_millis(if printer_model == "Bambu Lab P1P" || printer_model == "Bambu Lab P1S" { 180000 } else { 30000 });
    progress.report(SendStage::Connecting, "Connecting to Bambu LAN…");

    let report_topic = format!("device/{}/report", job.serial);
    let request_topic = format!("device/{}/request", job.serial);
    let (client, mut events) = AsyncClient::new(mqtt_options(&job.mqtt, &job.access_code, None), 16);
    let result = run_job(
        &job,
        &file,
        &printer_model,
        &bindings,
        print_url_prefix,
        start_timeout,
        &client,
        &mut events,
        &report_topic,
        &request_topic,
        &progress,
    )
    .await;
    let _ = client.try_disconnect();
    result
}

#[allow(clippy::too_many_arguments)]
async fn run_job(
    job: &Job,
    file: &PrinterFile,
    printer_model: &str,
    bindings: &[u8],
    print_url_prefix: &str,
    start_timeout: Duration,
    client: &AsyncClient,
    events: &mut rumqttc::EventLoop,
    report_topic: &str,
    request_topic: &str,
    progress: &Progress,
) -> SendResult {
    let mut connect_attempts = 1;
    let mut deadline = tokio::time::Instant::now() + Duration::from_millis(15000);
    let mut connected = false;
    let mut awaiting_idle = false;
    let mut uploaded = false;
    let mut start_sent = false;
    let mut sequence = String::new();
    let mut inventory = Map::new();
    let mut filaments = AmsMapping::default();
    let mut upload: Option<Pin<Box<dyn Future<Output = Result<(), String>> + Send + '_>>> = None;
    let publish = |message: Value| {
        client
            .try_publish(request_topic, QoS::AtMostOnce, false, crate::json::compact(&message).into_bytes())
            .map_err(|_| SendError::new("Could not send the Bambu command."))
    };
    let timed_out = |start_sent: bool| {
        SendError::new(if start_sent {
            "Bambu print confirmation timed out. Check the printer before retrying; start is not retried."
        } else {
            "Bambu connection or status timed out. Check the address, serial number, LAN access code, and Developer Mode."
        })
    };
    let check_printer = |awaiting_idle: &mut bool, deadline: &mut tokio::time::Instant| {
        *awaiting_idle = true;
        *deadline = tokio::time::Instant::now() + Duration::from_millis(15000);
        publish(json!({"pushing": {"command": "pushall", "sequence_id": "0", "version": 1, "push_target": 1}}))
    };
    loop {
        tokio::select! {
            _ = sleep_until(deadline), if upload.is_none() => return Err(timed_out(start_sent)),
            result = async { upload.as_mut().unwrap().await }, if upload.is_some() => {
                upload = None;
                // An upload that failed left at most a partial file; nothing started, so it can be sent again.
                result.map_err(SendError::retry)?;
                uploaded = true;
                progress.report(SendStage::Starting, "Bambu upload complete - Checking printer…");
                check_printer(&mut awaiting_idle, &mut deadline)?;
            }
            event = events.poll() => match event {
                Err(error) => {
                    if connected {
                        return Err(SendError::new(mqtt_error(&job.mqtt.host, job.mqtt.port, &error)));
                    }
                    // A failed connection attempt.
                    if mqtt_error_code(&error) == 256 && connect_attempts < WAKE_ATTEMPTS {
                        progress.report(SendStage::Connecting, "Waking the Bambu printer…");
                        wake(&job.mqtt.host);
                        sleep(WAKE_DELAY).await;
                        connect_attempts += 1;
                        deadline = tokio::time::Instant::now() + Duration::from_millis(15000);
                        continue;
                    }
                    return Err(SendError::new(mqtt_error(&job.mqtt.host, job.mqtt.port, &error)));
                }
                Ok(Event::Incoming(Packet::ConnAck(_))) if !connected => {
                    connected = true;
                    client.try_subscribe(report_topic, QoS::AtMostOnce).map_err(|_| SendError::new("Bambu report subscription failed."))?;
                }
                Ok(Event::Incoming(Packet::SubAck(ack))) => {
                    if ack.return_codes.iter().any(|code| matches!(code, SubscribeReasonCode::Failure)) {
                        return Err(SendError::new("Bambu report subscription was rejected."));
                    }
                    check_printer(&mut awaiting_idle, &mut deadline)?;
                }
                Ok(Event::Incoming(Packet::Publish(message))) => {
                    let report = parse(&message.payload).at("print").clone();
                    for key in ["ams", "vt_tray", "vir_slot"] {
                        if let Some(value) = report.get(key) {
                            let merged = filaments::merge(inventory.get(key).unwrap_or(&Value::Null), value);
                            inventory.insert(key.to_string(), merged);
                        }
                    }
                    if awaiting_idle && report.get("gcode_state").is_some() {
                        awaiting_idle = false;
                        let state = report.at("gcode_state").text();
                        if !["IDLE", "FINISH", "FAILED"].contains(&state) {
                            return Err(SendError::new("Bambu printer is busy. The current job was left running."));
                        }
                        if uploaded {
                            // Start the print.
                            sequence = (rand_u32() % 0x7fff_fffe + 1).to_string();
                            start_sent = true;
                            progress.report(SendStage::Starting, "Starting Bambu print…");
                            deadline = tokio::time::Instant::now() + start_timeout;
                            let mut command = json!({
                                "sequence_id": sequence, "command": "project_file",
                                "param": file.gcode_path, "url": format!("{print_url_prefix}{}", file.filename), "file": file.filename,
                                "md5": file.gcode_md5.to_uppercase(),
                                "project_id": "0", "profile_id": "0", "task_id": "0", "subtask_id": "0",
                                "subtask_name": file.filename, "plate_idx": 0, "bed_type": "auto",
                                "bed_leveling": true, "bed_levelling": true, "flow_cali": false, "vibration_cali": false,
                                "layer_inspect": false, "timelapse": false, "use_ams": filaments.use_ams, "ams_mapping": filaments.ams_mapping,
                            });
                            if !filaments.ams_mapping2.is_empty() {
                                command["ams_mapping2"] = Value::Array(filaments.ams_mapping2.clone());
                            }
                            publish(json!({"print": command}))?;
                            continue;
                        }
                        // Match spools before uploading, as the printer client does.
                        filaments = filaments_for(job, &inventory, printer_model, bindings, &file.filename)?;
                        progress.report_upload("Uploading Bambu plate over FTPS…", 0, file.data.len() as i64);
                        let directory = if print_url_prefix == "ftp:///" { "/" } else { "/cache" };
                        upload = Some(Box::pin(ftps::upload(
                            &job.ftp, &job.access_code, directory, &file.filename, file.data.clone(), progress.clone(),
                        )));
                        continue;
                    }
                    if start_sent && id_string(report.at("sequence_id")) == sequence {
                        let result = report.at("result").text();
                        let code = id_string(report.at("err_code"));
                        if (!code.is_empty() && code != "0") || (!result.is_empty() && !result.eq_ignore_ascii_case("success")) {
                            return Err(SendError::new(format!("Bambu rejected start: {}", crate::json::compact(&report))));
                        } else if result.eq_ignore_ascii_case("success") {
                            return Ok(());
                        }
                    }
                }
                Ok(Event::Incoming(Packet::Disconnect)) if connected => {
                    return Err(SendError::new("Bambu disconnected before print confirmation. Check the printer before retrying."));
                }
                Ok(_) => {}
            }
        }
    }
}

/// The start command's filament fields: the connection's fixed mapping, or the plate's bindings
/// matched against the printer's spools.
fn filaments_for(
    job: &Job,
    inventory: &Map<String, Value>,
    printer_model: &str,
    bindings: &[u8],
    filename: &str,
) -> Result<AmsMapping, String> {
    if let Some(fixed) = &job.fixed_mapping {
        return Ok(fixed.clone());
    }
    let units = filaments::units(inventory, printer_model);
    let filaments = filaments::resolve(bindings, &units, &job.color_overrides)?;
    crate::info!(
        "Bambu filament mapping for {filename} ({printer_model}): use_ams {} ams_mapping {} ams_mapping2 {} spools {}",
        filaments.use_ams,
        crate::json::compact(&Value::Array(filaments.ams_mapping.clone())),
        crate::json::compact(&Value::Array(filaments.ams_mapping2.clone())),
        crate::json::compact(&units)
    );
    Ok(filaments)
}

fn rand_u32() -> u32 {
    let bytes = uuid::Uuid::new_v4().into_bytes();
    u32::from_le_bytes([bytes[0], bytes[1], bytes[2], bytes[3]])
}

// ---------------------------------------------------------------------------------------------
// Monitoring

// After a dropped MQTT or camera connection, wait this long before connecting again. A printer that
// cannot be reached is woken and retried sooner, and the monitor reports an error only after those
// attempts fail.
const RECONNECT_DELAY: Duration = Duration::from_millis(5000);
// An attempt that hasn't connected by now counts as a printer that can't be reached. Without it, an
// address that drops packets, as the old one does after a network change, waits out the system's
// TCP timeout (about 75 seconds on macOS).
const CONNECT_TIMEOUT: Duration = Duration::from_millis(10000);
// MQTT keepalive. A session left on a network this computer moved off goes silent rather than
// failing; the client drops it after unanswered pings.
const KEEP_ALIVE: Duration = Duration::from_secs(10);

struct Config {
    address: Address,
    serial: String,
    access_code: String,
}

#[derive(Default)]
struct State {
    client: Option<AsyncClient>,
    mqtt_connected: bool,
    retries: i64, // Reconnects since the printer last reported.
    reconnecting: bool,
    report: Value, // The merged "print" report.
    error: String,
    updated_at: i64,
    camera_chosen: bool,
    camera_wanted: bool,
    camera_active: bool,
    camera_error: String,
    // The RTSP stream the printer reported (X1, H2, X2), or empty for the port 6000 camera.
    rtsp_url: String,
    sequence: i64,
}

/// Keeps a Bambu printer's LAN MQTT report, merged from its status deltas, and the latest chamber
/// camera frame. The camera starts after the first full report, which says whether the printer
/// streams RTSP (X1, H2, X2; read through FFmpeg) or JPEG on port 6000 (P1, A1).
pub struct BambuMonitor {
    config: Arc<Config>,
    printer_model: String,
    state: Arc<Mutex<State>>,
    camera: Arc<Mutex<CameraFrame>>,
    tasks: Tasks,
}

impl BambuMonitor {
    pub fn new(connection: &Value, printer_model: &str) -> Result<Self, String> {
        let address = address(connection, 8883)?;
        let serial = connection.at("serial_number").text().trim().to_string();
        let access_code = connection.at("access_code").text().trim().to_string();
        if !valid_serial(&serial) || access_code.is_empty() {
            return Err("Bambu LAN requires serial_number and access_code from the printer's LAN settings.".into());
        }
        Ok(Self {
            config: Arc::new(Config { address, serial, access_code }),
            printer_model: printer_model.to_string(),
            state: Arc::new(Mutex::new(State { report: json!({}), ..Default::default() })),
            camera: Default::default(),
            tasks: Tasks::default(),
        })
    }
}

/// How an MQTT session ended.
enum Ended {
    /// A failed or dropped connection: unreachable says whether it was the connection itself.
    Failed { unreachable: bool, message: String },
    /// Dropped by the monitor itself (a rejected subscription).
    Dropped,
}

/// One MQTT session, a new client for each so subscriptions from a dropped one never carry over.
async fn session(config: &Config, state: &Arc<Mutex<State>>, camera: &Arc<Mutex<CameraFrame>>, camera_task: &mut Option<AbortOnDrop>) -> Ended {
    let (client, mut events) = AsyncClient::new(mqtt_options(&config.address, &config.access_code, Some(KEEP_ALIVE)), 16);
    let report_topic = format!("device/{}/report", config.serial);
    let request_topic = format!("device/{}/request", config.serial);
    let deadline = sleep(CONNECT_TIMEOUT);
    tokio::pin!(deadline);
    let mut connected = false;
    loop {
        let event = tokio::select! {
            _ = &mut deadline, if !connected => {
                return Ended::Failed {
                    unreachable: true,
                    message: format!("Nothing answered at {}:{} within {} seconds.", config.address.host, config.address.port, CONNECT_TIMEOUT.as_secs()),
                };
            }
            event = events.poll() => event,
        };
        match event {
            Err(error) => {
                return Ended::Failed {
                    unreachable: mqtt_error_code(&error) == 256,
                    message: mqtt_error(&config.address.host, config.address.port, &error),
                };
            }
            Ok(Event::Incoming(Packet::ConnAck(_))) if !connected => {
                connected = true;
                {
                    let mut state = state.lock().unwrap();
                    state.client = Some(client.clone());
                    state.mqtt_connected = true;
                }
                // A session without reports is useless: dropping it retries.
                if client.try_subscribe(&report_topic, QoS::AtMostOnce).is_err() {
                    state.lock().unwrap().error = "Bambu report subscription failed.".into();
                    return Ended::Dropped;
                }
            }
            Ok(Event::Incoming(Packet::SubAck(ack))) => {
                if ack.return_codes.iter().any(|code| matches!(code, SubscribeReasonCode::Failure)) {
                    state.lock().unwrap().error = "Bambu report subscription was rejected.".into();
                    return Ended::Dropped;
                }
                let _ = client.try_publish(&request_topic, QoS::AtMostOnce, false, pushall());
            }
            Ok(Event::Incoming(Packet::Publish(message))) => {
                receive(state, parse(&message.payload).at("print"));
                if std::mem::take(&mut state.lock().unwrap().camera_wanted) {
                    *camera_task = Some(AbortOnDrop::spawn(run_camera(config.address.host.clone(), config.access_code.clone(), state.clone(), camera.clone())));
                }
            }
            Ok(Event::Incoming(Packet::Disconnect)) => return Ended::Dropped,
            Ok(_) => {}
        }
    }
}

fn receive(state: &Mutex<State>, print: &Value) {
    if print.is_empty_object() {
        return;
    }
    let mut state = state.lock().unwrap();
    // P1 and A1 printers send only changed fields between full reports.
    state.report = filaments::merge(&state.report, print);
    state.error.clear();
    state.retries = 0;
    state.updated_at = now_ms();
    if !state.camera_chosen && state.report.get("gcode_state").is_some() {
        state.camera_chosen = true;
        // RTSP printers report their stream's URL, or "disable" while LAN Only Liveview is off.
        let ipcam = state.report.at("ipcam").clone();
        let rtsp_url = ipcam.at("rtsp_url").text().to_string();
        if ipcam.get("rtsp_url").is_some() && !rtsp_url.starts_with("rtsp") {
            state.camera_error = "Turn on LAN Only Liveview in the printer's settings to see its camera.".into();
        } else {
            state.rtsp_url = rtsp_url;
            state.camera_wanted = true;
        }
    }
}

async fn run_camera(host: String, access_code: String, state: Arc<Mutex<State>>, camera: Arc<Mutex<CameraFrame>>) {
    loop {
        let rtsp_url = {
            let mut state = state.lock().unwrap();
            state.camera_active = true;
            state.rtsp_url.clone()
        };
        let message = if rtsp_url.is_empty() {
            net::read_camera(&host, &access_code, &camera).await
        } else {
            // Signed in as bblp with the LAN access code; the printer's LAN Only Liveview must be on.
            let mut url = reqwest::Url::parse(&rtsp_url).expect("the printer's RTSP URL");
            let _ = url.set_username("bblp");
            let _ = url.set_password(Some(&access_code));
            if url.port().is_none() {
                let _ = url.set_port(Some(322));
            }
            let latest = camera.clone();
            super::rtsp::read(url.as_str(), "Bambu camera", "Turn on LAN Only Liveview in the printer's settings.", move |jpeg| {
                let mut latest = latest.lock().unwrap();
                latest.frame = jpeg;
                latest.frame_at = now_ms();
                latest.connected = true;
            })
            .await
        };
        *camera.lock().unwrap() = CameraFrame::default();
        {
            let mut state = state.lock().unwrap();
            state.camera_active = false;
            state.camera_error = message;
        }
        wake(&host);
        sleep(RECONNECT_DELAY).await;
    }
}

async fn run(config: Arc<Config>, state: Arc<Mutex<State>>, camera: Arc<Mutex<CameraFrame>>) {
    let mut camera_task: Option<AbortOnDrop> = None;
    loop {
        let ended = session(&config, &state, &camera, &mut camera_task).await;
        let delay = {
            let mut state = state.lock().unwrap();
            state.client = None;
            state.mqtt_connected = false;
            state.reconnecting = true;
            match ended {
                // A connection that fails before it opens may be a sleeping printer: it's woken and
                // retried without reporting an error until the wake attempts run out.
                Ended::Failed { unreachable, message } => {
                    if unreachable {
                        wake(&config.address.host);
                    }
                    if unreachable && state.retries + 1 < WAKE_ATTEMPTS {
                        WAKE_DELAY
                    } else {
                        state.error = message;
                        RECONNECT_DELAY
                    }
                }
                Ended::Dropped => RECONNECT_DELAY,
            }
        };
        sleep(delay).await;
        let mut state = state.lock().unwrap();
        state.reconnecting = false;
        state.retries += 1;
    }
}

impl Monitor for BambuMonitor {
    fn start(&mut self) {
        self.tasks.spawn(run(self.config.clone(), self.state.clone(), self.camera.clone()));
    }

    fn control(&self, command: &Value) -> Result<(), String> {
        let mut state = self.state.lock().unwrap();
        let client = match (&state.client, state.mqtt_connected, state.updated_at) {
            (Some(client), true, at) if at != 0 => client.clone(),
            _ => return Err("The printer is not connected yet.".into()),
        };
        let action = command.at("action").text();
        let print_state = state.report.at("gcode_state").text().to_string();
        state.sequence += 1;
        let mut print = json!({"sequence_id": state.sequence.to_string()});
        match action {
            "pause" | "resume" | "stop" => {
                print["command"] = json!(action);
                print["param"] = json!("");
            }
            "speed" => {
                // Bambu's speed profiles: 1 silent, 2 standard, 3 sport, 4 ludicrous. Only a print has a speed.
                let level = command.at("level");
                let value = level.num();
                if !level.is_number() || value.fract() != 0.0 || !(1.0..=4.0).contains(&value) {
                    return Err("speed needs a level from 1 (silent) to 4 (ludicrous).".into());
                }
                if !["RUNNING", "PAUSE", "PREPARE"].contains(&print_state.as_str()) {
                    return Err("The printer is not printing.".into());
                }
                print["command"] = json!("print_speed");
                print["param"] = json!((value as i64).to_string());
            }
            "home" | "move" => {
                // Jogging during a print would ruin it; while paused the firmware restores the position.
                if ["RUNNING", "PREPARE", "SLICING"].contains(&print_state.as_str()) {
                    return Err("The printer is printing. Pause or stop the print before moving it.".into());
                }
                let mut gcode = "G28\n".to_string();
                if action == "move" {
                    let axis = command.at("axis").text();
                    let distance = command.at("distance").num();
                    let limit = if axis == "e" { 50.0 } else { 100.0 };
                    if !["x", "y", "z", "e"].contains(&axis) || !command.at("distance").is_number() || distance == 0.0 || distance.abs() > limit {
                        return Err(format!("move needs an axis (x, y, z, or e) and a nonzero distance up to {limit} mm."));
                    }
                    let step = format!("{distance:.2}");
                    gcode = if axis == "e" {
                        format!("M83\nG1 E{step} F300\n")
                    } else {
                        format!("G91\nG1 {}{step}{}\nG90\n", axis.to_uppercase(), if axis == "z" { " F600" } else { " F3000" })
                    };
                }
                print["command"] = json!("gcode_line");
                print["param"] = json!(gcode);
            }
            _ => return Err("action must be pause, resume, stop, home, move, or speed.".into()),
        }
        let topic = format!("device/{}/request", self.config.serial);
        let _ = client.try_publish(topic, QoS::AtLeastOnce, false, crate::json::compact(&json!({"print": print})).into_bytes());
        Ok(())
    }

    fn status(&self) -> Value {
        let s = self.state.lock().unwrap();
        let camera = self.camera.lock().unwrap();
        let report = &s.report;
        // Qt leaves out a key whose value the report lacks.
        let pick = |keys: &[(&str, &str)]| {
            let mut object = Map::new();
            for (name, key) in keys {
                if let Some(value) = report.get(*key) {
                    object.insert(name.to_string(), value.clone());
                }
            }
            Value::Object(object)
        };
        let connected = s.client.is_some() && s.mqtt_connected && s.updated_at != 0;
        let mut inventory = Map::new();
        for key in ["ams", "vt_tray", "vir_slot"] {
            if let Some(value) = report.get(key) {
                inventory.insert(key.to_string(), value.clone());
            }
        }
        let camera_connected = s.camera_active && camera.connected;
        let mut status = json!({
            "connected": connected,
            // Waiting to reconnect, or reconnecting, after a failed or dropped connection; attempt
            // counts the reconnects since the printer last reported.
            "retrying": !connected && (s.retries > 0 || s.reconnecting),
            "attempt": s.retries,
            "error": crate::json::text_or_null(&s.error),
            "updated_at": if s.updated_at != 0 { json!(s.updated_at) } else { Value::Null },
            "job": pick(&[("name", "subtask_name"), ("file", "gcode_file"), ("progress", "mc_percent"),
                ("remaining_minutes", "mc_remaining_time"), ("layer", "layer_num"), ("total_layers", "total_layer_num"),
                ("stage", "stg_cur"), ("speed_level", "spd_lvl")]),
            "temperatures": pick(&[("bed", "bed_temper"), ("bed_target", "bed_target_temper"), ("nozzle", "nozzle_temper"),
                ("nozzle_target", "nozzle_target_temper"), ("chamber", "chamber_temper")]),
            "fans": pick(&[("part", "cooling_fan_speed"), ("aux", "big_fan1_speed"), ("chamber", "big_fan2_speed"),
                ("heatbreak", "heatbreak_fan_speed")]),
            "errors": pick(&[("print_error", "print_error"), ("hms", "hms")]),
            "filaments": filaments::units(&inventory, &self.printer_model),
            "camera": camera_status(&camera.frame, camera.frame_at, camera_connected, &s.camera_error),
            // The A1 series moves its gantry in Z; the other Bambu printers move the bed.
            "capabilities": {"move": true, "speed": true,
                "camera": true,
                "z": if self.printer_model.contains("A1") { "head" } else { "bed" }},
            "report": report,
        });
        if let Some(state) = report.get("gcode_state") {
            status["state"] = state.clone();
        }
        status
    }
}
