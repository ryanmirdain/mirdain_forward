//! Bambu's implicit FTPS upload, with TLS session reuse on the data connection and the
//! model-specific data shutdown (BambuFtpsUpload.cpp).

use super::net::{connect_tls, tls_over, wake, WAKE_ATTEMPTS, WAKE_DELAY};
use crate::printers::{Address, Progress};
use bytes::Bytes;
use std::future::Future;
use std::time::{Duration, Instant};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::TcpStream;
use tokio::time::{sleep, timeout};

const STALL: Duration = Duration::from_millis(15000);

#[derive(Clone, Copy)]
enum Step {
    Welcome,
    User,
    Password,
    Pbsz,
    Prot,
    Type,
    Directory,
    Passive,
    Store,
    Complete,
}

type Control = BufReader<tokio_rustls::client::TlsStream<TcpStream>>;

async fn stalled<T, E: std::fmt::Display>(future: impl Future<Output = Result<T, E>>) -> Result<T, String> {
    match timeout(STALL, future).await {
        Err(_) => Err("connection or transfer stalled.".into()),
        Ok(result) => result.map_err(|error| error.to_string()),
    }
}

struct Session {
    control: Control,
    step: Step,
    vs_ftpd: bool,
}

impl Session {
    async fn command(&mut self, next: Step, value: &str) -> Result<(), String> {
        self.step = next;
        stalled(self.control.get_mut().write_all(format!("{value}\r\n").as_bytes())).await
    }

    /// The next complete reply's code and its last line, skipping multiline continuations.
    async fn reply(&mut self) -> Result<(i64, String), String> {
        let mut multiline = String::new();
        loop {
            let mut line = String::new();
            if stalled(self.control.read_line(&mut line)).await? == 0 {
                return Err("control connection closed before upload confirmation.".into());
            }
            let line = line.trim().to_string();
            if matches!(self.step, Step::Welcome) && line.contains("vsFTPd") {
                self.vs_ftpd = true;
            }
            if !multiline.is_empty() {
                if !line.starts_with(&format!("{multiline} ")) {
                    continue;
                }
            } else if line.len() >= 4 && line.as_bytes()[3] == b'-' {
                multiline = line[..3].to_string();
                continue;
            }
            return Ok((line.get(..3).and_then(|c| c.parse().ok()).unwrap_or(0), line));
        }
    }

    /// Never includes server text from USER/PASS replies: it may echo credentials.
    fn reject(&self, code: i64) -> String {
        format!(
            "FTP reply {code} at stage {}. Check the LAN access code and writable printer storage.",
            self.step as i32
        )
    }

    async fn expect(&mut self, codes: &[i64]) -> Result<(i64, String), String> {
        let (code, line) = self.reply().await?;
        if !codes.contains(&code) {
            return Err(self.reject(code));
        }
        Ok((code, line))
    }
}

fn passive_port(line: &str) -> Option<u16> {
    let inner = &line[line.find('(')? + 1..];
    let inner = &inner[..inner.find(')')?];
    let numbers: Vec<&str> = inner.split(',').collect();
    if numbers.len() != 6 || !numbers.iter().all(|n| !n.is_empty() && n.chars().all(|c| c.is_ascii_digit())) {
        return None;
    }
    let (high, low): (u32, u32) = (numbers[4].parse().ok()?, numbers[5].parse().ok()?);
    if high > 255 || low > 255 {
        return None;
    }
    Some((high * 256 + low) as u16)
}

/// Uploads archive as directory/filename to the printer's FTPS server at address, reporting the
/// data bytes sent. Errs with the message the send fails with.
pub async fn upload(
    address: &Address,
    access_code: &str,
    directory: &str,
    filename: &str,
    archive: Bytes,
    progress: Progress,
) -> Result<(), String> {
    upload_steps(address, access_code, directory, filename, archive, progress)
        .await
        .map_err(|message| format!("Bambu FTPS upload failed: {message}"))
}

async fn connect_control(address: &Address) -> Result<Control, String> {
    let mut attempts = 0;
    loop {
        attempts += 1;
        match timeout(STALL, connect_tls(&address.host, address.port)).await {
            Err(_) => return Err("connection or transfer stalled.".into()),
            Ok(Ok(stream)) => return Ok(BufReader::new(stream)),
            Ok(Err(error)) => {
                // Before the control connection opens, an unreachable printer may be asleep: wake it and retry.
                let refused = error.kind() == std::io::ErrorKind::ConnectionRefused;
                let not_found = tokio::net::lookup_host((address.host.as_str(), 0)).await.is_err();
                if !refused && !not_found && attempts < WAKE_ATTEMPTS {
                    wake(&address.host);
                    sleep(WAKE_DELAY).await;
                    continue;
                }
                return Err(error.to_string());
            }
        }
    }
}

async fn upload_steps(
    address: &Address,
    access_code: &str,
    directory: &str,
    filename: &str,
    archive: Bytes,
    progress: Progress,
) -> Result<(), String> {
    let mut session = Session { control: connect_control(address).await?, step: Step::Welcome, vs_ftpd: false };
    loop {
        let (code, _) = session.reply().await?;
        if code == 120 {
            continue;
        }
        if code != 220 {
            return Err(session.reject(code));
        }
        break;
    }
    session.command(Step::User, "USER bblp").await?;
    let (code, _) = session.reply().await?;
    if code == 331 {
        session.command(Step::Password, &format!("PASS {access_code}")).await?;
        session.expect(&[230]).await?;
    } else if code != 230 {
        return Err(session.reject(code));
    }
    session.command(Step::Pbsz, "PBSZ 0").await?;
    session.expect(&[200]).await?;
    session.command(Step::Prot, "PROT P").await?;
    session.expect(&[200]).await?;
    session.command(Step::Type, "TYPE I").await?;
    session.expect(&[200]).await?;
    session.command(Step::Directory, &format!("CWD {directory}")).await?;
    session.expect(&[250]).await?;
    session.command(Step::Passive, "PASV").await?;
    let (_, line) = session.expect(&[227]).await?;
    let port = passive_port(&line).ok_or("invalid passive port reply.")?;
    // Ignore the PASV address; use the same printer as the control socket.
    let peer = session.control.get_ref().get_ref().0.peer_addr().map_err(|e| e.to_string())?;
    let data = stalled(TcpStream::connect((peer.ip(), port))).await?;
    // As in ftplib, open TCP first, send STOR, then negotiate data TLS after the server's
    // preliminary transfer reply.
    session.command(Step::Store, &format!("STOR {filename}")).await?;
    session.expect(&[125, 150]).await?;
    session.step = Step::Complete;
    // Named as the control connection, so the data connection resumes its TLS session.
    let mut data = stalled(tls_over(data, &address.host)).await?;

    // The same 8 KiB writes as the printer client's storbinary_bambu.
    let total = archive.len() as i64;
    let mut sent = 0i64;
    let mut last_bytes = 0i64;
    let mut clock = Instant::now();
    let report = |sent: i64, last_bytes: i64, elapsed: Duration| {
        let ms = elapsed.as_millis() as f64;
        let kib_per_second = if ms > 0.0 { (sent - last_bytes) as f64 * 1000.0 / ms / 1024.0 } else { 0.0 };
        let percent = if total == 0 { 100 } else { sent * 100 / total };
        progress.report_upload(
            format!(
                "Uploading Bambu… {percent}% · {:.1}/{:.1} MiB · {kib_per_second:.0} KiB/s",
                sent as f64 / 1048576.0,
                total as f64 / 1048576.0
            ),
            sent,
            total,
        );
    };
    report(0, 0, Duration::ZERO);
    for chunk in archive.chunks(8192) {
        stalled(data.write_all(chunk)).await?;
        sent += chunk.len() as i64;
        if clock.elapsed() >= Duration::from_secs(1) && sent < total {
            report(sent, last_bytes, clock.elapsed());
            last_bytes = sent;
            clock = Instant::now();
        }
    }
    stalled(data.flush()).await?;
    progress.report_upload("Waiting for Bambu FTPS upload confirmation…", total, total);
    // Port the printer client's storbinary_bambu workaround: P1P hangs on TLS unwrap, while vsFTPd
    // needs close_notify to accept the upload.
    if session.vs_ftpd {
        let _ = timeout(STALL, data.shutdown()).await;
    }
    drop(data);
    session.expect(&[226, 250]).await?;
    Ok(())
}
