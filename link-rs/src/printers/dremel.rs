//! Dremel 3D45 and 3D40 through the printer's HTTP command interface (DremelSender.cpp).

use super::creality::stem;
use super::*;
use crate::json::{parse, J};
use tokio::time::sleep;

pub struct DremelSender;

impl Sender for DremelSender {
    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

/// Posts a /command body and gives the JSON reply after HTTP success.
async fn command(origin: &Address, body: &str, action: &str) -> Result<Value, SendError> {
    let result = http()
        .post(origin.url("http", "/command"))
        .timeout(Duration::from_secs(30))
        .header("Content-Type", "application/x-www-form-urlencoded")
        .body(body.to_string())
        .send()
        .await;
    let status = status_of(&result);
    let response = result
        .and_then(|r| r.error_for_status())
        .map_err(|e| SendError::new(format!("Dremel {action} failed (HTTP {status}): {}", error_string(&e))))?;
    Ok(parse(&response.bytes().await.unwrap_or_default()))
}

async fn send(mut file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let origin = address(connection, 80)?;
    // The printer's file list shows short names; keep a readable stem with a unique suffix.
    file.filename = format!("{}-{}.gcode", stem(&file.filename, 24), &random_hex8()[..6]);
    progress.report(SendStage::Connecting, "Checking Dremel printer…");
    let status = command(&origin, "GETPRINTERSTATUS", "status request").await?;
    let state = status.at("status").text();
    if state != "ready" {
        return Err(SendError::new(format!(
            "Dremel printer is busy or not ready ({}). The current job was left running.",
            if state.is_empty() { "unknown" } else { state }
        )));
    }
    if status.at("door_open").int() == 1 {
        return Err(SendError::new("The Dremel printer's door is open. Close it before sending a print."));
    }

    let form = reqwest::multipart::Form::new()
        .part("print_file", upload_part(file.data.clone(), &file.filename, progress.clone(), "Dremel G-code"));
    // Large uploads over the printer's Wi-Fi exceed the request limit, so no timeout.
    let result = http().post(origin.url("http", "/print_file_uploads")).multipart(form).send().await;
    let code = status_of(&result);
    if let Err(error) = result.and_then(|r| r.error_for_status()) {
        return Err(SendError::new(format!("Dremel upload failed (HTTP {code}): {}", error_string(&error))));
    }

    progress.report(SendStage::Starting, "Starting print…");
    let result = command(&origin, &format!("PRINT={}", file.filename), "start command").await?;
    if result.get("error_code").is_some() && result.at("error_code").int() != 200 {
        return Err(SendError::new(format!(
            "Uploaded, but the Dremel rejected the start: {}",
            result.at("message").text()
        )));
    }
    // PRINT returns before the job begins, so confirm the printer reports the job building or preparing.
    for poll in 1.. {
        let status = command(&origin, "GETPRINTERSTATUS", "status request").await?;
        let job = status.at("jobstatus").text();
        if status.at("status").text() == "busy" || job == "building" || job == "preparing" {
            return Ok(());
        }
        if poll >= 20 {
            break;
        }
        sleep(Duration::from_secs(1)).await;
    }
    Err(SendError::new("Uploaded, but the Dremel did not start within 20 seconds. Check the printer before retrying."))
}
