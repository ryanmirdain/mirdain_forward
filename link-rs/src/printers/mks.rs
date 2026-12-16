//! Printers with an MKS Robin Wi-Fi module (MksSender.cpp): HTTP upload to the SD card and a TCP
//! G-code console.

use super::creality::stem;
use super::*;
use crate::json::{parse, J};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::TcpStream;
use tokio::time::{sleep, timeout};

pub struct MksSender;

impl Sender for MksSender {
    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

/// Connects to the console, sends each G-code line, waiting for its "ok", and gives every reply line.
async fn run_commands(console: &Address, commands: &[String]) -> Result<Vec<String>, SendError> {
    let stream = TcpStream::connect((console.host.as_str(), console.port))
        .await
        .map_err(|e| SendError::new(format!("MKS Wi-Fi console connection failed: {e}")))?;
    let (read, mut write) = stream.into_split();
    let mut reader = BufReader::new(read);
    let mut replies = Vec::new();
    for command in commands {
        let failed = |e: std::io::Error| SendError::new(format!("MKS Wi-Fi console connection failed: {e}"));
        write.write_all(format!("{command}\n").as_bytes()).await.map_err(failed)?;
        let answered = timeout(Duration::from_secs(10), async {
            loop {
                let mut bytes = Vec::new();
                match reader.read_until(b'\n', &mut bytes).await {
                    Ok(0) => {
                        return Err(SendError::new("MKS Wi-Fi console connection failed: The remote host closed the connection"));
                    }
                    Ok(_) => {
                        let line = String::from_utf8_lossy(&bytes).trim().to_string();
                        let ok = line.starts_with("ok");
                        replies.push(line);
                        if ok {
                            return Ok(());
                        }
                    }
                    Err(error) => return Err(failed(error)),
                }
            }
        })
        .await;
        match answered {
            Ok(result) => result?,
            Err(_) => return Err(SendError::new("The MKS Wi-Fi console did not answer within 10 seconds.")),
        }
    }
    Ok(replies)
}

async fn send(mut file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let origin = address(connection, 80)?;
    let console = connection_address(connection, 8080, "console_port")?;
    file.filename = format!("{}-{}.gcode", stem(&file.filename, 24), &random_hex8()[..6]);
    progress.report(SendStage::Connecting, "Checking printer through MKS Wi-Fi…");
    // Marlin-style firmware answers "SD printing byte N/M" while printing and "Not SD printing" otherwise.
    // The console is opened again for the start; an idle one may be dropped during the upload.
    for line in run_commands(&console, &["M27".into()]).await? {
        if line.to_lowercase().starts_with("sd printing byte") && !line.contains(" 0/") {
            return Err(SendError::new("The printer is printing from its SD card. The current job was left running."));
        }
    }

    let filename: String = file
        .filename
        .bytes()
        .map(|b| if b.is_ascii_alphanumeric() || b"-._~".contains(&b) { (b as char).to_string() } else { format!("%{b:02X}") })
        .collect();
    let size = file.data.len() as u64;
    // No transfer timeout: SD writes over the module are slow.
    let result = http()
        .post(format!("{}?X-Filename={filename}", origin.url("http", "/upload")))
        .header("Content-Type", "application/octet-stream")
        .header("Content-Length", size)
        .body(upload_body(file.data.clone(), progress.clone(), "MKS G-code"))
        .send()
        .await;
    let status = status_of(&result);
    let response = result
        .and_then(|r| r.error_for_status())
        .map_err(|e| SendError::new(format!("MKS upload failed (HTTP {status}): {}", error_string(&e))))?;
    let result = parse(&response.bytes().await.unwrap_or_default());
    if result.get("err").is_some() && result.at("err").int() != 0 {
        return Err(SendError::new(format!("MKS rejected the upload (err {}).", result.at("err").int())));
    }
    progress.report(SendStage::Starting, "Starting print…");
    // The firmware doesn't answer commands immediately after an upload.
    sleep(Duration::from_millis(1500)).await;
    run_commands(&console, &[format!("M23 {}", file.filename), "M24".into()]).await?;
    Ok(())
}
