//! Flashforge printers with the LAN-mode HTTP API, Adventurer 5M series and AD5X
//! (FlashforgeSender.cpp).

use super::*;
use crate::json::{compact, parse, J};
use base64::Engine;
use serde_json::json;

pub struct FlashforgeSender;

impl Sender for FlashforgeSender {
    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

/// The printer answers {"code": 0, "message": "Success", …}; any other code is a rejection.
async fn result(result: Result<reqwest::Response, reqwest::Error>, action: &str) -> Result<Value, SendError> {
    let status = status_of(&result);
    let response = result
        .and_then(|r| r.error_for_status())
        .map_err(|e| SendError::new(format!("Flashforge {action} failed (HTTP {status}): {}", error_string(&e))))?;
    let body = parse(&response.bytes().await.unwrap_or_default());
    if body.is_empty_object() {
        return Err(SendError::new(format!("Flashforge returned an invalid response to the {action}.")));
    }
    let code = match body.at("code") {
        Value::String(text) => text.trim().parse().unwrap_or(0),
        other => other.num() as i64,
    };
    if code != 0 {
        return Err(SendError::new(format!(
            "Flashforge rejected the {action} (code {code}): {} Check the serial number and check code.",
            body.at("message").text()
        )));
    }
    Ok(body)
}

async fn send(file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let origin = address(connection, 8898)?;
    let serial = connection.at("serial_number").text().trim().to_string();
    let check_code = connection.at("check_code").text().trim().to_string();
    if serial.is_empty() || check_code.is_empty() {
        return Err(SendError::new(
            "Flashforge LAN mode requires serial_number and check_code from the printer's network settings.",
        ));
    }
    progress.report(SendStage::Connecting, "Checking Flashforge printer…");
    let detail = http()
        .post(origin.url("http", "/detail"))
        .timeout(Duration::from_secs(15))
        .header("Content-Type", "application/json")
        .body(compact(&json!({"serialNumber": serial, "checkCode": check_code})))
        .send()
        .await;
    let body = result(detail, "status request").await?;
    let status = body.at("detail").at("status").text();
    if !["ready", "completed", "cancel"].contains(&status) {
        return Err(SendError::new(format!(
            "Flashforge printer is busy or not ready ({}). The current job was left running.",
            if status.is_empty() { "unknown" } else { status }
        )));
    }

    let form = reqwest::multipart::Form::new()
        .part("gcodeFile", upload_part(file.data.clone(), &file.filename, progress.clone(), "Flashforge G-code"));
    // Large uploads over the printer's Wi-Fi exceed the 15-second request limit, so no timeout.
    let upload = http()
        .post(origin.url("http", "/uploadGcode"))
        .header("serialNumber", &serial)
        .header("checkCode", &check_code)
        .header("fileSize", file.data.len().to_string())
        .header("printNow", "true")
        .header("levelingBeforePrint", "true")
        .header("flowCalibration", "false")
        .header("firstLayerInspection", "false")
        .header("timeLapseVideo", "false")
        // Single-filament printing; AD5X material station mappings are not derived from the slice.
        .header("useMatlStation", "false")
        .header("gcodeToolCnt", "0")
        .header("materialMappings", base64::engine::general_purpose::STANDARD.encode("[]"))
        .multipart(form)
        .send()
        .await;
    result(upload, "upload and print").await?;
    Ok(())
}
