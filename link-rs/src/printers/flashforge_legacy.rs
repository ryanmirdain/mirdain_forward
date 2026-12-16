//! Older Flashforge printers (Adventurer 3/4, Guider, Creator, Artemis) through the FlashPrint
//! G-code console on TCP port 8899 (FlashforgeLegacySender.cpp).

use super::creality::stem;
use super::*;
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::tcp::{OwnedReadHalf, OwnedWriteHalf};
use tokio::net::TcpStream;
use tokio::time::{sleep, timeout};

const CHUNK_SIZE: usize = 4096;
const ANSWER_TIMEOUT: Duration = Duration::from_secs(15);

pub struct FlashforgeLegacySender;

impl Sender for FlashforgeLegacySender {
    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

fn no_answer() -> SendError {
    SendError::new("The Flashforge printer did not answer within 15 seconds.")
}

fn failed(error: std::io::Error) -> SendError {
    SendError::new(format!("Flashforge connection failed: {error}"))
}

struct Console {
    reader: BufReader<OwnedReadHalf>,
    writer: OwnedWriteHalf,
}

impl Console {
    /// Sends one ~-prefixed command and gives its reply lines once "ok" arrives.
    async fn command(&mut self, text: &str) -> Result<Vec<String>, SendError> {
        self.writer.write_all(format!("~{text}\r\n").as_bytes()).await.map_err(failed)?;
        let reader = &mut self.reader;
        timeout(ANSWER_TIMEOUT, async move {
            let mut lines = Vec::new();
            loop {
                let mut bytes = Vec::new();
                if reader.read_until(b'\n', &mut bytes).await.map_err(failed)? == 0 {
                    return Err(SendError::new("Flashforge connection failed: The remote host closed the connection"));
                }
                let line = String::from_utf8_lossy(&bytes).trim().to_string();
                let ok = line.eq_ignore_ascii_case("ok");
                lines.push(line);
                if ok {
                    return Ok(lines);
                }
            }
        })
        .await
        .map_err(|_| no_answer())?
    }
}

fn mib(bytes: usize) -> String {
    format!("{:.1}", bytes as f64 / 1048576.0)
}

async fn send(mut file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let address = address(connection, 8899)?;
    // The firmware stores files under 0:/user/ and accepts only plain ASCII names.
    file.filename = format!("{}-{}.gcode", stem(&file.filename, 32), &random_hex8()[..6]);
    progress.report(SendStage::Connecting, "Connecting to Flashforge…");
    let stream = TcpStream::connect((address.host.as_str(), address.port)).await.map_err(failed)?;
    let (read, writer) = stream.into_split();
    let mut console = Console { reader: BufReader::new(read), writer };
    console.command("M601 S1").await?; // take control of the printer
    console.command("M650").await?; // legacy (non-Klipper) firmware session
    let status = console.command("M119").await?; // endstop and machine status
    if !status.join("\n").to_lowercase().contains("machinestatus: ready") {
        return Err(SendError::new("The Flashforge printer is busy or not ready. The current job was left running."));
    }
    let size = file.data.len();
    progress.report_upload(format!("Uploading Flashforge G-code… 0% · 0.0/{} MiB", mib(size)), 0, size as i64);
    console.command(&format!("M28 {size} 0:/user/{}", file.filename)).await?;

    // Written in chunks; each must leave within 15 seconds, so this fails only when the printer
    // stops accepting data.
    let mut sent = 0;
    while sent < size {
        let chunk = &file.data[sent..(sent + CHUNK_SIZE).min(size)];
        timeout(ANSWER_TIMEOUT, console.writer.write_all(chunk)).await.map_err(|_| no_answer())?.map_err(failed)?;
        sent += chunk.len();
        if sent % (CHUNK_SIZE * 256) == 0 {
            progress.report_upload(
                format!("Uploading Flashforge G-code… {}% · {}/{} MiB", sent * 100 / size, mib(sent), mib(size)),
                sent as i64,
                size as i64,
            );
        }
    }
    progress.report_upload("Flashforge upload complete - Saving file…", sent as i64, size as i64);
    // The firmware needs time to flush the file before it accepts ~M29.
    sleep(Duration::from_secs(3)).await;
    console.command("M29").await?;
    progress.report(SendStage::Starting, "Starting print…");
    console.command(&format!("M23 0:/user/{}", file.filename)).await?;
    Ok(())
}
