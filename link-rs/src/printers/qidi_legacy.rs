//! Older QIDI printers (X-Plus, X-Max, X-CF Pro) through QIDI's UDP protocol on port 3000
//! (QidiLegacySender.cpp).

use super::creality::stem;
use super::*;
use regex::Regex;
use tokio::net::UdpSocket;
use tokio::time::timeout;

const BLOCK_SIZE: usize = 1280;
const MAX_ATTEMPTS: u32 = 3;

pub struct QidiLegacySender;

impl Sender for QidiLegacySender {
    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

fn no_answer() -> SendError {
    SendError::new("The QIDI printer did not answer. Check its address and that it is on.")
}

/// Sends one datagram and gives the reply, retrying up to three times, 2 seconds apart.
async fn request(socket: &UdpSocket, datagram: &[u8]) -> Result<String, SendError> {
    let mut buffer = vec![0u8; 65536];
    for _ in 0..MAX_ATTEMPTS {
        // A send or receive error (an ICMP refusal) counts as no answer, as Qt's would go unheard.
        let _ = socket.send(datagram).await;
        if let Ok(Ok(size)) = timeout(Duration::from_secs(2), socket.recv(&mut buffer)).await {
            return Ok(buffer[..size].iter().map(|&b| b as char).collect());
        }
    }
    Err(no_answer())
}

/// As request(), but fails on a reply containing "Error".
async fn command(socket: &UdpSocket, text: &str, action: &str) -> Result<String, SendError> {
    let reply = request(socket, text.as_bytes()).await?;
    if reply.contains("Error") {
        return Err(SendError::new(format!("QIDI rejected the {action}: {}", reply.trim())));
    }
    Ok(reply)
}

fn mib(bytes: usize) -> String {
    format!("{:.1}", bytes as f64 / 1048576.0)
}

async fn send(mut file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let address = address(connection, 3000)?;
    let socket = UdpSocket::bind(if address.host.contains(':') { "[::]:0" } else { "0.0.0.0:0" })
        .await
        .map_err(|e| SendError::new(e.to_string()))?;
    socket.connect((address.host.as_str(), address.port)).await.map_err(|_| no_answer())?;
    file.filename = format!("{}-{}.gcode", stem(&file.filename, 24), &random_hex8()[..6]);
    progress.report(SendStage::Connecting, "Connecting to QIDI printer…");
    command(&socket, "M4001", "connection").await?;
    let status = command(&socket, "M4000", "status request").await?;
    // "D:<printed>/<total>/<idle>": the last field is 1 while the printer is idle.
    static PROGRESS: LazyLock<Regex> = LazyLock::new(|| Regex::new(r"D:(\d+)/(\d+)/(\d+)").unwrap());
    if PROGRESS.captures(&status).is_none_or(|capture| &capture[3] != "1") {
        return Err(SendError::new("The QIDI printer is busy or did not report its status. The current job was left running."));
    }
    let size = file.data.len();
    progress.report_upload(format!("Uploading QIDI G-code… 0% · 0.0/{} MiB", mib(size)), 0, size as i64);
    command(&socket, &format!("M28 {}", file.filename), "upload").await?;

    // Each block is the data, its file offset (4 bytes, little-endian), an XOR checksum of both,
    // and 0x83.
    static RESEND: LazyLock<Regex> = LazyLock::new(|| Regex::new(r"resend (\d+)").unwrap());
    let mut offset = 0usize;
    while offset < size {
        let mut block = file.data[offset..(offset + BLOCK_SIZE).min(size)].to_vec();
        block.extend_from_slice(&(offset as u32).to_le_bytes());
        let checksum = block.iter().fold(0u8, |sum, byte| sum ^ byte);
        block.push(checksum);
        block.push(0x83);
        let next = (offset + BLOCK_SIZE).min(size);
        let reply = request(&socket, &block).await?;
        if let Some(resend) = RESEND.captures(&reply) {
            offset = resend[1].parse().unwrap_or(0);
        } else if reply.contains("ok") {
            offset = next;
            if offset % (BLOCK_SIZE * 800) == 0 {
                progress.report_upload(
                    format!("Uploading QIDI G-code… {}% · {}/{} MiB", offset * 100 / size, mib(offset), mib(size)),
                    offset as i64,
                    size as i64,
                );
            }
        } else {
            return Err(SendError::new(format!("QIDI rejected an upload block: {}", reply.trim())));
        }
    }
    progress.report(SendStage::Starting, "QIDI upload complete - Starting print…");
    command(&socket, &format!("M29 {}", file.filename), "file save").await?;
    command(&socket, &format!("M6030 \":{}\" I1", file.filename), "print start").await?;
    Ok(())
}
