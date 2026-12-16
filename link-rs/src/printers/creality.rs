//! Creality K1 and K2 family printers on stock firmware (CrealitySender.cpp): HTTP upload and a
//! WebSocket control channel, as used by Creality Print.

use super::*;
use crate::json::{compact, parse, J};
use futures_util::{SinkExt, StreamExt};
use serde_json::json;
use tokio::time::timeout;
use tokio_tungstenite::tungstenite::Message;

pub struct CrealitySender;

impl Sender for CrealitySender {
    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

// K1-family firmware stores G-code under /usr/data; K2-family and newer under /mnt/UDISK.
fn is_k1_family(model: &str) -> bool {
    ["K1", "K1 Max", "K1 Max_CFS-C", "K1 SE", "K1 SE_CFS-C", "K1C", "K1C_CFS-C", "K1_CFS-C"].contains(&model)
}

/// QString::chopped(6).left(count): the name without its 6-character extension, cut to count.
pub(super) fn stem(name: &str, count: usize) -> String {
    let length = name.chars().count();
    name.chars().take(length.saturating_sub(6)).take(count).collect()
}

/// Status messages carry "state" as a number or a string of one.
fn state_of(status: &Value) -> i64 {
    match status.at("state") {
        Value::String(text) => text.trim().parse().unwrap_or(0),
        Value::Bool(flag) => *flag as i64,
        other => other.num() as i64,
    }
}

async fn send(mut file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let origin = address(connection, 80)?;
    let control = connection_address(connection, 9999, "ws_port")?.url("ws", "/");
    file.filename = format!("{}-{}.gcode", stem(&file.filename, 48), random_hex8());

    progress.report(SendStage::Connecting, "Connecting to Creality printer…");
    let info = http()
        .get(origin.url("http", "/info"))
        .timeout(Duration::from_secs(15))
        .send()
        .await
        .and_then(|r| r.error_for_status())
        .map_err(|e| SendError::new(format!("Creality printer info request failed: {}", error_string(&e))))?;
    let model = parse(&info.bytes().await.unwrap_or_default()).at("model").text().to_string();
    let gcode_root = format!("{}/printer_data/gcodes/", if is_k1_family(&model) { "/usr/data" } else { "/mnt/UDISK" });

    match timeout(Duration::from_secs(15), check_idle(&control)).await {
        Ok(result) => result?,
        Err(_) => {
            return Err(SendError::new(
                "The Creality printer did not report its status. Check that it is on and reachable.",
            ));
        }
    }

    let form = reqwest::multipart::Form::new().part(
        "file",
        upload_part(file.data.clone(), &file.filename, progress.clone(), "Creality G-code"),
    );
    let result = http().post(origin.url("http", &format!("/upload/{}", file.filename))).multipart(form).send().await;
    let status = status_of(&result);
    if let Err(error) = result.and_then(|r| r.error_for_status()) {
        return Err(SendError::new(format!("Creality upload failed (HTTP {status}): {}", error_string(&error))));
    }

    match timeout(Duration::from_secs(30), start(&control, &gcode_root, &file.filename, &progress)).await {
        Ok(result) => result,
        Err(_) => Err(SendError::new("Uploaded, but print confirmation timed out. Check the printer before retrying.")),
    }
}

// Status messages carry "state": 1 printing and 5 paused; 0 idle, 2 finished, 3 failed, and 4
// stopped are idle.
async fn check_idle(control: &str) -> SendResult {
    let failed = |e: tokio_tungstenite::tungstenite::Error| SendError::new(format!("Creality connection failed: {e}"));
    let (mut socket, _) = tokio_tungstenite::connect_async(control).await.map_err(failed)?;
    socket.send(Message::text(r#"{"method":"get","params":{"reqPrinterPara":1}}"#)).await.map_err(failed)?;
    while let Some(message) = socket.next().await {
        let text = match message.map_err(failed)? {
            Message::Text(text) => text.as_str().to_string(),
            Message::Close(_) => break,
            _ => continue,
        };
        if text.contains("heart_beat") {
            // K1-family firmware disconnects clients that do not acknowledge heartbeats.
            socket.send(Message::text("ok")).await.map_err(failed)?;
            continue;
        }
        let status = parse(text.as_bytes());
        if status.get("state").is_none() {
            continue;
        }
        let state = state_of(&status);
        if state == 1 || state == 5 {
            return Err(SendError::new("Creality printer is busy. The current job was left running."));
        }
        let _ = socket.close(None).await;
        return Ok(());
    }
    // A closed status connection leaves the check to its timeout.
    std::future::pending().await
}

async fn start(control: &str, gcode_root: &str, filename: &str, progress: &Progress) -> SendResult {
    let (mut socket, _) = tokio_tungstenite::connect_async(control)
        .await
        .map_err(|e| SendError::new(format!("Uploaded, but the print connection failed: {e}")))?;
    progress.report(SendStage::Starting, "Starting print…");
    let start = json!({"method": "set", "params": {"opGcodeFile": format!("printprt:{gcode_root}{filename}")}});
    // Once the start is sent, K1-family firmware may drop the connection right after accepting it,
    // so a closed or failed connection counts as started.
    if socket.send(Message::text(compact(&start))).await.is_err() {
        return Ok(());
    }
    while let Some(message) = socket.next().await {
        let text = match message {
            Ok(Message::Text(text)) => text.as_str().to_string(),
            Ok(Message::Close(_)) | Err(_) => return Ok(()),
            Ok(_) => continue,
        };
        if text.contains("heart_beat") {
            if socket.send(Message::text("ok")).await.is_err() {
                return Ok(());
            }
            continue;
        }
        let status = parse(text.as_bytes());
        if status.get("state").is_some() && state_of(&status) == 1 {
            let _ = socket.close(None).await;
            return Ok(());
        }
    }
    Ok(())
}
