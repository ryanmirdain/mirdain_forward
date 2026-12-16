//! An RTSP or RTSPS camera, such as a Bambu X1, H2 or X2 chamber camera or a Prusa Buddy3D
//! (RtspCamera.cpp). FFmpeg reads and decodes the stream, about one JPEG a second. It runs as its
//! own process, the ffmpeg executable shipped beside mirdain_link (or on PATH), and is never linked
//! into Link: Link only reads the JPEGs it writes to its stdout.

use std::path::PathBuf;
use std::process::Stdio;
use std::time::Duration;
use tokio::io::{AsyncBufReadExt, AsyncReadExt, BufReader};
use tokio::process::Command;
use tokio::time::timeout;

// The stream sends many frames a second; silence this long means it stopped.
const STALL_TIMEOUT: Duration = Duration::from_millis(20000);
// One JPEG a second, as the port 6000 cameras send, at most this wide.
const MAX_WIDTH: u32 = 1280;

/// The ffmpeg executable beside this one, as packaging ships it, else ffmpeg on PATH.
fn ffmpeg() -> PathBuf {
    let name = if cfg!(windows) { "ffmpeg.exe" } else { "ffmpeg" };
    std::env::current_exe()
        .ok()
        .and_then(|exe| exe.parent().map(|dir| dir.join(name)))
        .filter(|path| path.is_file())
        .unwrap_or_else(|| PathBuf::from(name))
}

/// The next complete JPEG in buffer (from its SOI to its EOI marker), removed from it.
fn take_jpeg(buffer: &mut Vec<u8>) -> Option<Vec<u8>> {
    let start = buffer.windows(2).position(|pair| pair == [0xFF, 0xD8])?;
    let end = buffer[start + 2..].windows(2).position(|pair| pair == [0xFF, 0xD9])? + start + 4;
    let jpeg = buffer[start..end].to_vec();
    buffer.drain(..end);
    Some(jpeg)
}

/// Reads the camera at url until it fails, giving on_frame each JPEG, and returns why it stopped.
/// name: the camera in messages, such as "Bambu camera". open_hint: what to check when the stream
/// won't open, added to that message.
pub async fn read(url: &str, name: &str, open_hint: &str, mut on_frame: impl FnMut(Vec<u8>) + Send) -> String {
    let parsed = reqwest::Url::parse(url).ok();
    let host = parsed.as_ref().and_then(|u| u.host_str()).unwrap_or("").to_string();
    let port = parsed.as_ref().and_then(|u| u.port()).unwrap_or(if url.starts_with("rtsps") { 322 } else { 554 });
    let place = format!("{host}:{port}");

    let mut command = Command::new(ffmpeg());
    command
        .args(["-hide_banner", "-nostdin", "-loglevel", "error"])
        .args(["-rtsp_transport", "tcp", "-timeout", "10000000", "-fflags", "nobuffer"])
        // RTSPS cameras (Bambu's) have self-signed certificates, which FFmpeg verifies by default.
        .args(["-tls_verify", "0"])
        .args(["-i", url, "-an"])
        // Scaled to at most MAX_WIDTH, even in both dimensions, full-range YUV as JPEG stores it.
        .args(["-vf", &format!("fps=1,scale='trunc(min({MAX_WIDTH},iw)/2)*2':-2:flags=bilinear,format=yuvj420p")])
        // Quality 5 of 2 (best) to 31.
        .args(["-c:v", "mjpeg", "-q:v", "5", "-f", "image2pipe", "-"])
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .kill_on_drop(true);
    #[cfg(windows)]
    command.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
    let mut child = match command.spawn() {
        Ok(child) => child,
        Err(error) => {
            return format!("Couldn’t start FFmpeg to read the {name} at {place} ({error}). It ships beside mirdain_link.");
        }
    };

    // FFmpeg's last error line, for the message.
    let stderr = child.stderr.take().expect("piped stderr");
    let reason = tokio::spawn(async move {
        let mut lines = BufReader::new(stderr).lines();
        let mut last = String::new();
        while let Ok(Some(line)) = lines.next_line().await {
            if !line.trim().is_empty() {
                last = line.trim().to_string();
            }
        }
        last
    });

    let mut stdout = child.stdout.take().expect("piped stdout");
    let mut buffer = Vec::new();
    let mut chunk = vec![0u8; 64 * 1024];
    let mut frames = 0u64;
    let stalled = loop {
        match timeout(STALL_TIMEOUT, stdout.read(&mut chunk)).await {
            Err(_) => break true,
            Ok(Ok(0)) | Ok(Err(_)) => break false,
            Ok(Ok(count)) => {
                buffer.extend_from_slice(&chunk[..count]);
                while let Some(jpeg) = take_jpeg(&mut buffer) {
                    frames += 1;
                    on_frame(jpeg);
                }
            }
        }
    };
    let _ = child.kill().await;
    let mut reason = reason.await.unwrap_or_default();
    // FFmpeg's lines start with "[rtsp @ 0x…] " and may repeat the URL, whose password (a Bambu
    // access code) never goes into a message.
    if reason.starts_with('[') {
        if let Some(end) = reason.find("] ") {
            reason = reason[end + 2..].to_string();
        }
    }
    if let Some(password) = parsed.as_ref().and_then(|u| u.password()).filter(|p| !p.is_empty()) {
        reason = reason.replace(password, "***");
    }
    if stalled {
        format!("The {name} at {place} sent no image. Check that the camera is on.")
    } else if frames == 0 {
        let reason = if reason.is_empty() { "no image".to_string() } else { reason };
        format!("Couldn’t open the {name} stream at {place} ({reason}). {open_hint}")
    } else if reason.is_empty() {
        format!("The {name} stream at {place} ended.")
    } else {
        format!("The {name} stream at {place} ended ({reason}).")
    }
}
