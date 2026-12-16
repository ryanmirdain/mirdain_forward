//! Printer protocols, as src/printers in the C++ Forward: a Sender per protocol sends a print and
//! makes the printer's Monitor, which keeps its latest status (see Monitor).

pub mod plate_file;

pub mod bambu;
pub mod creality;
pub mod dremel;
pub mod duet;
pub mod elegoo;
pub mod esp3d;
pub mod flashforge;
pub mod flashforge_legacy;
pub mod mirdain;
pub mod mks;
pub mod moonraker;
pub mod octoprint;
pub mod prusa;
pub mod qidi_legacy;
pub mod repetier;
pub mod rtsp;
pub mod simplyprint;
pub mod snapmaker;
pub mod ultimaker;

use crate::json::J;
use base64::Engine;
use bytes::Bytes;
use serde_json::Value;
use std::future::Future;
use std::pin::Pin;
use std::sync::LazyLock;
use std::time::{Duration, Instant};
use tokio::sync::mpsc::UnboundedSender;
use tokio::task::JoinHandle;

/// A long-lived connection to one printer that keeps its latest status, and camera frame, in
/// memory until it's dropped. Creating one doesn't connect (it may reject the connection object);
/// start() does, and must be called inside the tokio runtime. After a failed or dropped connection
/// the monitor reconnects on its own every 5 seconds until it's dropped, which stops every task
/// it started.
///
/// status() has the same shape for every printer; a value the printer doesn't report is null:
///   connected      bool: the printer has reported and the connection is up.
///   retrying       bool: reconnecting, or waiting to, after a failed or dropped connection.
///   attempt        int: reconnects since the printer last reported (0 once it reports).
///   error          string | null: the last failure, cleared when the printer reports again.
///   updated_at     ms since the epoch of the printer's last report.
///   state          "IDLE" | "PREPARE" | "RUNNING" | "PAUSE" | "FINISH" | "FAILED": Bambu's
///                  gcode_state names, to which other printers map their own states.
///   job            {name, file, progress (0-100), remaining_minutes, layer, total_layers, stage,
///                  speed_level (1-4)}
///   temperatures   {bed, bed_target, nozzle, nozzle_target, chamber} in °C
///   fans           {name: value}, as the printer reports them
///   errors         {print_error, hms}: Bambu's codes; other printers put their error message in
///                  print_error (string or code) and leave hms null
///   filaments      mirdain_server's PrinterFilamentUnit list; [] when the printer doesn't report
///                  loaded spools
///   camera         {connected, image ("data:image/jpeg;base64,…" or null), captured_at, error}
///   capabilities   {move, speed, camera: bool, z: "bed" | "head"}
///   report         the printer's raw status, for anything not mapped above
pub trait Monitor: Send {
    fn start(&mut self);
    fn status(&self) -> Value;
    /// Sends one command:
    ///   {"action": "pause" | "resume" | "stop"}             every printer
    ///   {"action": "home"}, {"action": "move", "axis": "x" | "y" | "z" | "e", "distance": mm}
    ///   {"action": "speed", "level": 1 | 2 | 3 | 4}
    /// Errs for a command the printer doesn't support or can't take now. Ok means it was sent; a
    /// rejection the printer answers with later goes to status().error. Never retried.
    fn control(&self, command: &Value) -> Result<(), String>;
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum FileFormat {
    Gcode,
    Gcode3mf,
}

#[derive(Clone, Default, Debug)]
pub struct PrinterFile {
    pub data: Bytes,
    pub filename: String,
    pub bed_type: String,
    /// Member inside a native .gcode.3mf archive.
    pub gcode_path: String,
    /// The G-code's MD5, as lowercase hex.
    pub gcode_md5: String,
    /// The Mirdain task's token, already at the start of filename, which job_matches finds in the
    /// printer's job. A sender that replaces the whole name puts it in the new name instead.
    pub job_token: String,
}

/// The printer-side stages of a send, in order.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum SendStage {
    Connecting,
    Uploading,
    Starting,
}

#[derive(Clone, Debug)]
pub struct SendProgress {
    #[allow(dead_code)] // Link reports the message and bytes; Forward's own sends show the stage.
    pub stage: SendStage,
    pub message: String,
    /// Upload bytes, or -1 outside Uploading and before the size is known.
    pub sent: i64,
    pub total: i64,
}

/// Where a send reports its steps (PrinterSendJob::report in C++).
#[derive(Clone)]
pub struct Progress(pub UnboundedSender<SendProgress>);

impl Progress {
    pub fn report(&self, stage: SendStage, message: impl Into<String>) {
        let _ = self.0.send(SendProgress { stage, message: message.into(), sent: -1, total: -1 });
    }
    /// Bytes of the printer upload sent so far, out of total.
    pub fn report_upload(&self, message: impl Into<String>, sent: i64, total: i64) {
        let _ = self.0.send(SendProgress { stage: SendStage::Uploading, message: message.into(), sent, total });
    }
}

/// Why a send failed. retry: nothing was started on the printer, so sending the same file again is
/// safe and may work (an interrupted upload). A failure after the start command was sent never
/// retries, as the printer may print it twice.
#[derive(Clone, Debug)]
pub struct SendError {
    pub message: String,
    pub retry: bool,
}

impl SendError {
    pub fn new(message: impl Into<String>) -> Self {
        Self { message: message.into(), retry: false }
    }
    pub fn retry(message: impl Into<String>) -> Self {
        Self { message: message.into(), retry: true }
    }
}

impl From<String> for SendError {
    fn from(message: String) -> Self {
        Self::new(message)
    }
}

impl From<&str> for SendError {
    fn from(message: &str) -> Self {
        Self::new(message)
    }
}

pub type SendResult = Result<(), SendError>;
pub type SendFuture = Pin<Box<dyn Future<Output = SendResult> + Send>>;

/// One sender per printer protocol. Construction stays offline.
pub trait Sender: Send + Sync {
    fn file_format(&self) -> FileFormat {
        FileFormat::Gcode
    }
    /// A monitor for the printer's status and camera, or None when the protocol has none. Errs for
    /// connection settings it can't use.
    fn create_monitor(&self, _connection: &Value) -> Result<Option<Box<dyn Monitor>>, String> {
        Ok(None)
    }
    /// Whether the job a monitor reports (status().job) is the one sent with this token: by default,
    /// whether its file or name contains the token, ignoring case.
    fn job_matches(&self, job: &Value, token: &str) -> bool {
        default_job_matches(job, token)
    }
    /// Sends the file and asks the printer to print it, reporting each step to progress. Ok once
    /// the printer accepted the print request. Dropping the future cancels the send.
    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture;
}

pub fn default_job_matches(job: &Value, token: &str) -> bool {
    let token = token.to_lowercase();
    !token.is_empty()
        && (job.at("file").text().to_lowercase().contains(&token) || job.at("name").text().to_lowercase().contains(&token))
}

pub fn create(protocol: &str) -> Result<Box<dyn Sender>, String> {
    Ok(match protocol {
        "elegoo_sdcp" => Box::new(elegoo::ElegooSender),
        "prusalink" => Box::new(prusa::PrusaSender),
        "bambu_lan" => Box::new(bambu::BambuSender),
        "moonraker" => Box::new(moonraker::MoonrakerSender),
        "octoprint" => Box::new(octoprint::OctoPrintSender),
        "flashforge_lan" => Box::new(flashforge::FlashforgeSender),
        "creality_lan" => Box::new(creality::CrealitySender),
        "duet" => Box::new(duet::DuetSender),
        "snapmaker_http" => Box::new(snapmaker::SnapmakerSender),
        "ultimaker_api" => Box::new(ultimaker::UltimakerSender),
        "dremel_lan" => Box::new(dremel::DremelSender),
        "esp3d" => Box::new(esp3d::Esp3dSender),
        "mks_wifi" => Box::new(mks::MksSender),
        "simplyprint" => Box::new(simplyprint::SimplyPrintSender),
        "flashforge_legacy" => Box::new(flashforge_legacy::FlashforgeLegacySender),
        "qidi_legacy" => Box::new(qidi_legacy::QidiLegacySender),
        "repetier" => Box::new(repetier::RepetierSender),
        "mirdain" => Box::new(mirdain::MirdainSender),
        _ => return Err(format!("Unsupported printer protocol: {protocol}")),
    })
}

/// A printer's address from its connection: {"host", port_key (optional)}.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Address {
    pub host: String,
    pub port: u16,
}

impl Address {
    /// "host:port", with an IPv6 host in brackets.
    pub fn authority(&self) -> String {
        if self.host.contains(':') { format!("[{}]:{}", self.host, self.port) } else { format!("{}:{}", self.host, self.port) }
    }
    /// scheme://host:port followed by path (which starts with / or is empty).
    pub fn url(&self, scheme: &str, path: &str) -> String {
        format!("{scheme}://{}{path}", self.authority())
    }
}

/// PrinterSendJob::connectionUrl: the connection's host and port (port_key, default_port when
/// absent). Errs for a missing host or a port that isn't a whole number from 1 to 65535.
pub fn connection_address(connection: &Value, default_port: u16, port_key: &str) -> Result<Address, String> {
    let host = connection.at("host").text().trim().to_string();
    let value = connection.at(port_key);
    let port = value.num_or(default_port as f64);
    let valid_host = !host.is_empty() && !host.chars().any(|c| c.is_whitespace() || "/?#@".contains(c));
    if !valid_host || (connection.get(port_key).is_some() && !value.is_number()) || port < 1.0 || port > 65535.0 || port.fract() != 0.0 {
        return Err(format!(
            "connection requires a hostname/IP and an optional integer {port_key} (default {default_port})."
        ));
    }
    Ok(Address { host, port: port as u16 })
}

/// connection_address with the usual "port" key.
pub fn address(connection: &Value, default_port: u16) -> Result<Address, String> {
    connection_address(connection, default_port, "port")
}

/// The HTTP client for printers on the local network: no proxy, the system's certificates.
pub fn http() -> &'static reqwest::Client {
    static CLIENT: LazyLock<reqwest::Client> = LazyLock::new(|| {
        reqwest::Client::builder()
            .no_proxy()
            .connect_timeout(Duration::from_secs(10))
            .build()
            .expect("HTTP client")
    });
    &CLIENT
}

/// A frame as the monitor's camera.image: "data:image/jpeg;base64,…".
pub fn jpeg_data_url(frame: &[u8]) -> String {
    format!("data:image/jpeg;base64,{}", base64::engine::general_purpose::STANDARD.encode(frame))
}

/// The monitor's camera object.
pub fn camera_status(frame: &[u8], frame_at: i64, connected: bool, error: &str) -> Value {
    serde_json::json!({
        "connected": connected,
        "image": if frame.is_empty() { Value::Null } else { Value::from(jpeg_data_url(frame)) },
        "captured_at": if frame.is_empty() { Value::Null } else { Value::from(frame_at) },
        "error": if error.is_empty() || connected { Value::Null } else { Value::from(error) },
    })
}

/// Tasks a monitor or send started, aborted when this is dropped.
#[derive(Default)]
pub struct Tasks(Vec<JoinHandle<()>>);

impl Tasks {
    pub fn spawn(&mut self, future: impl Future<Output = ()> + Send + 'static) {
        self.0.retain(|task| !task.is_finished());
        self.0.push(tokio::spawn(future));
    }
}

impl Drop for Tasks {
    fn drop(&mut self) {
        for task in &self.0 {
            task.abort();
        }
    }
}

/// One task, aborted when this is dropped.
pub struct AbortOnDrop(pub JoinHandle<()>);

impl AbortOnDrop {
    pub fn spawn(future: impl Future<Output = ()> + Send + 'static) -> Self {
        Self(tokio::spawn(future))
    }
}

impl Drop for AbortOnDrop {
    fn drop(&mut self) {
        self.0.abort();
    }
}

fn mib(bytes: i64) -> String {
    format!("{:.1}", bytes as f64 / 1048576.0)
}

/// An HTTP upload body that reports its bytes, percentage, MiB and KiB/s through progress at most
/// once per second, then that the upload finished and the printer's response is pending
/// (reportUploadProgress in C++).
pub fn upload_body(data: Bytes, progress: Progress, label: impl Into<String>) -> reqwest::Body {
    let label = label.into();
    let total = data.len() as i64;
    progress.report_upload(format!("Uploading {label}… 0% · 0.0/{} MiB · 0 KiB/s", mib(total)), 0, total);
    const CHUNK: usize = 64 * 1024;
    let chunks: Vec<Bytes> = (0..data.len()).step_by(CHUNK).map(|at| data.slice(at..(at + CHUNK).min(data.len()))).collect();
    let mut sent = 0i64;
    let mut last_bytes = 0i64;
    let mut clock = Instant::now();
    let stream = futures_util::stream::iter(chunks.into_iter().map(move |chunk| {
        sent += chunk.len() as i64;
        if sent == total {
            progress.report_upload(format!("{label} upload complete - Waiting for print response…"), sent, total);
        } else if clock.elapsed() >= Duration::from_secs(1) {
            let elapsed = clock.elapsed().as_secs_f64();
            let kib_per_second = (sent - last_bytes).max(0) as f64 / elapsed / 1024.0;
            last_bytes = sent;
            clock = Instant::now();
            progress.report_upload(
                format!(
                    "Uploading {label}… {}% · {}/{} MiB · {:.0} KiB/s",
                    sent * 100 / total,
                    mib(sent),
                    mib(total),
                    kib_per_second
                ),
                sent,
                total,
            );
        }
        Ok::<Bytes, std::io::Error>(chunk)
    }));
    reqwest::Body::wrap_stream(stream)
}

/// A multipart file part with upload_body's progress, as application/octet-stream.
pub fn upload_part(data: Bytes, filename: &str, progress: Progress, label: impl Into<String>) -> reqwest::multipart::Part {
    let length = data.len() as u64;
    reqwest::multipart::Part::stream_with_length(upload_body(data, progress, label), length)
        .file_name(filename.to_string())
        .mime_str("application/octet-stream")
        .expect("valid MIME type")
}

/// HTTP status of a response, or 0 when there was none (Qt's HttpStatusCodeAttribute).
pub fn status_of(result: &Result<reqwest::Response, reqwest::Error>) -> u16 {
    match result {
        Ok(response) => response.status().as_u16(),
        Err(error) => error.status().map(|s| s.as_u16()).unwrap_or(0),
    }
}

/// Qt's QNetworkReply::errorString for a failed request: the transport error, or the HTTP
/// status's reason ("Not Found") for an HTTP error.
pub fn error_string(error: &reqwest::Error) -> String {
    if let Some(status) = error.status() {
        return format!("Error transferring - server replied: {}", status.canonical_reason().unwrap_or(""));
    }
    let mut message = error.to_string();
    let mut source = std::error::Error::source(error);
    while let Some(inner) = source {
        message = format!("{message}: {inner}");
        source = inner.source();
    }
    message
}

/// The MD5 of bytes as lowercase hex.
pub fn md5_hex(bytes: &[u8]) -> String {
    use md5::Digest;
    let digest = md5::Md5::digest(bytes);
    digest.iter().map(|b| format!("{b:02x}")).collect()
}

/// Eight random hex digits (QUuid::createUuid().toString(Id128).left(8)).
pub fn random_hex8() -> String {
    uuid::Uuid::new_v4().simple().to_string()[..8].to_string()
}
