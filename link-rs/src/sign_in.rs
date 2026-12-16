//! Link's own sign-in, for computers without Forward or a browser (LinkSignIn.cpp): the device
//! code flow at /api/v1/link. Link asks for a code and prints it; a member enters it in the web
//! slicer and approves the computer for one of their organizations; Link, polling meanwhile, then
//! collects a Link token. A code that expires is replaced by a new one, so a headless Link waits
//! as long as it takes.

use crate::account::Account;
use crate::console::Console;
use crate::json::J;
use crate::{critical, info, warn};
use serde_json::{json, Value};
use std::time::Duration;
use tokio::time::sleep;

// Asking for a code again after Mirdain couldn't be reached.
const RETRY: Duration = Duration::from_millis(15000);

/// The grant, /token's answer: {"token", "id", "org_id", "name"}; None when the code was declined.
pub async fn sign_in(account: &Account, console: Option<&Console>) -> Option<Value> {
    loop {
        let device_code = request_code(account, console).await;
        let (code, interval) = device_code;
        let device = code.at("device_code").text().to_string();
        loop {
            sleep(interval).await;
            let (status, reply) =
                account.request("POST", "/api/v1/link/token", Some(&json!({"device_code": device})), false, &[]).await;
            if status == 200 {
                return Some(reply);
            }
            let error = reply.at("detail").text();
            if status == 400 && error == "access_denied" {
                critical!("Linking this computer was declined.");
                return None;
            }
            if status == 400 && error == "expired_token" {
                info!("The code expired; here's a new one.");
                break;
            }
            // authorization_pending, or Mirdain is unreachable for now.
        }
    }
}

async fn request_code(account: &Account, console: Option<&Console>) -> (Value, Duration) {
    loop {
        // The computer's name, shown to whoever enters the code.
        let body = json!({"name": gethostname::gethostname().to_string_lossy()});
        let (status, code) = account.request("POST", "/api/v1/link/device-codes", Some(&body), false, &[]).await;
        if status != 200 {
            warn!("Couldn’t get a code to link this computer: HTTP {status} - trying again");
            sleep(RETRY).await;
            continue;
        }
        match console {
            Some(console) => console.show_code(&code),
            None => info!(
                "To link this computer to a Mirdain organization, open {} and approve it, or enter the code {} under Link a computer at {}. The code expires in {} minutes.",
                code.at("verification_uri_complete").text(),
                code.at("user_code").text(),
                code.at("verification_uri").text(),
                code.at("expires_in").int() / 60
            ),
        }
        let interval = Duration::from_millis((code.at("interval").int().max(0) * 1000) as u64);
        return (code, interval);
    }
}
