//! Snapmaker 2.0 (A150, A250, A350) through the HTTP API on port 8080 (SnapmakerSender.cpp).

use super::*;
use crate::json::{parse, J};
use std::collections::HashMap;
use std::sync::Mutex;
use tokio::time::sleep;

pub struct SnapmakerSender;

impl Sender for SnapmakerSender {
    fn send(&self, file: PrinterFile, connection: &Value, progress: Progress) -> SendFuture {
        let connection = connection.clone();
        Box::pin(async move { send(file, &connection, progress).await })
    }
}

// The token approved on the touchscreen, by printer address, kept in memory so later sends need
// no approval.
static APPROVED: LazyLock<Mutex<HashMap<String, String>>> = LazyLock::new(Default::default);

fn set_token(origin: &Address, token: &str) {
    APPROVED.lock().unwrap().insert(origin.authority(), token.to_string());
}

fn form_encode(pairs: &[(&str, &str)]) -> String {
    let encode = |text: &str| -> String {
        text.bytes()
            .map(|b| if b.is_ascii_alphanumeric() || b"-._~".contains(&b) { (b as char).to_string() } else { format!("%{b:02X}") })
            .collect()
    };
    pairs.iter().map(|(k, v)| format!("{}={}", encode(k), encode(v))).collect::<Vec<_>>().join("&")
}

/// GET /api/v1/status: the HTTP status and status JSON; 204 means the token awaits approval.
async fn read_status(origin: &Address, token: &str) -> Result<(u16, Value), SendError> {
    let url = format!("{}?{}", origin.url("http", "/api/v1/status"), form_encode(&[("token", token)]));
    let result = http().get(url).timeout(Duration::from_secs(15)).send().await;
    let status = status_of(&result);
    match result {
        Ok(response) if response.status().is_success() || status == 401 => {
            Ok((status, parse(&response.bytes().await.unwrap_or_default())))
        }
        Ok(response) => Err(SendError::new(format!(
            "Snapmaker status request failed (HTTP {status}): {}",
            error_string(&response.error_for_status().unwrap_err())
        ))),
        Err(error) => Err(SendError::new(format!("Snapmaker status request failed (HTTP {status}): {}", error_string(&error)))),
    }
}

/// POST /api/v1/connect returns a token the touchscreen must approve before it's usable; waits
/// for that approval, polling every 2 seconds, and gives the status once approved.
async fn connect(origin: &Address, progress: &Progress) -> Result<(String, Value), SendError> {
    let response = http()
        .post(origin.url("http", "/api/v1/connect"))
        .timeout(Duration::from_secs(15))
        .header("Content-Type", "application/x-www-form-urlencoded")
        .body("")
        .send()
        .await
        .and_then(|r| r.error_for_status())
        .map_err(|e| SendError::new(format!("Snapmaker connection failed: {}", error_string(&e))))?;
    let token = parse(&response.bytes().await.unwrap_or_default()).at("token").text().to_string();
    set_token(origin, &token);
    if token.is_empty() {
        return Err(SendError::new("Snapmaker did not return a connection token."));
    }
    progress.report(SendStage::Connecting, "Approve Mirdain Forward on the Snapmaker touchscreen…");
    let mut polls = 0;
    loop {
        let (status, json) = read_status(origin, &token).await?;
        if status == 200 {
            return Ok((token, json));
        }
        if status == 401 {
            set_token(origin, "");
            return Err(SendError::new("The connection was declined on the Snapmaker touchscreen."));
        }
        polls += 1;
        if polls >= 30 {
            set_token(origin, "");
            return Err(SendError::new("Snapmaker connection was not approved on the touchscreen within 60 seconds."));
        }
        sleep(Duration::from_secs(2)).await;
    }
}

async fn send(file: PrinterFile, connection: &Value, progress: Progress) -> SendResult {
    let origin = address(connection, 8080)?;
    let saved = APPROVED.lock().unwrap().get(&origin.authority()).cloned().unwrap_or_default();
    if saved.is_empty() {
        set_token(&origin, connection.at("token").text().trim());
    }
    let token = APPROVED.lock().unwrap().get(&origin.authority()).cloned().unwrap_or_default();
    progress.report(SendStage::Connecting, "Connecting to Snapmaker…");
    let (token, status) = if token.is_empty() {
        connect(&origin, &progress).await?
    } else {
        match read_status(&origin, &token).await? {
            (200, json) => (token, json),
            // The saved token was revoked or the printer restarted.
            _ => connect(&origin, &progress).await?,
        }
    };

    let state = status.at("status").text();
    if !["IDLE", "FINISHED", "STOPPED"].contains(&state) {
        return Err(SendError::new(format!(
            "Snapmaker is busy or not ready ({}). The current job was left running.",
            if state.is_empty() { "unknown" } else { state }
        )));
    }

    let form = reqwest::multipart::Form::new()
        .text("token", token.clone())
        .text("type", "3DP")
        .part("file", upload_part(file.data.clone(), &file.filename, progress.clone(), "Snapmaker G-code"));
    // Large uploads over the printer's Wi-Fi exceed the 15-second request limit, so no timeout.
    let result = http().post(origin.url("http", "/api/v1/prepare_print")).multipart(form).send().await;
    let code = status_of(&result);
    if let Err(error) = result.and_then(|r| r.error_for_status()) {
        return Err(SendError::new(format!("Snapmaker upload failed (HTTP {code}): {}", error_string(&error))));
    }

    progress.report(SendStage::Starting, "Starting print…");
    let result = http()
        .post(origin.url("http", "/api/v1/start_print"))
        .timeout(Duration::from_secs(15))
        .header("Content-Type", "application/x-www-form-urlencoded")
        .body(form_encode(&[("token", &token)]))
        .send()
        .await;
    let code = status_of(&result);
    if let Err(error) = result.and_then(|r| r.error_for_status()) {
        return Err(SendError::new(format!(
            "Uploaded, but Snapmaker rejected the start (HTTP {code}): {}. Check the touchscreen before retrying.",
            error_string(&error)
        )));
    }
    Ok(())
}
