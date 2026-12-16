//! Link's Mirdain session (Account.cpp, read-only as Link uses it): Forward's refresh token from
//! printers.json, refreshed into access tokens in memory and never written back, or Link's own
//! Link token. A rejected refresh token signs Link out without clearing Forward's sign-in.

use crate::json::{compact, parse, J};
use base64::Engine;
use serde_json::Value;
use std::sync::Mutex;
use std::time::Duration;
use tokio::sync::Notify;

// The public Cognito client the Mirdain sites and slicer share.
const AUTH_DOMAIN: &str = "https://auth.mirdainsystems.com";
const CLIENT_ID: &str = "60vq9lui8oji9egopaj0v0idl9";

#[derive(Default)]
struct Access {
    token: String,
    // Seconds since the epoch.
    expiry: i64,
}

pub struct Account {
    api_url: String,
    http: reqwest::Client,
    refresh_token: String,
    organization_id: i64,
    link_token: Mutex<String>,
    // Held while refreshing, so callers waiting for a token share one refresh.
    access: tokio::sync::Mutex<Access>,
    /// Notified when Link is signed out: the refresh token or Link token was rejected.
    pub signed_out: Notify,
}

/// A JWT's payload. Cognito signed it, and Link only reads its expiry.
fn claims(token: &str) -> Value {
    let payload = token.split('.').nth(1).unwrap_or("");
    let bytes = base64::engine::general_purpose::URL_SAFE_NO_PAD.decode(payload.trim_end_matches('=')).unwrap_or_default();
    parse(&bytes)
}

fn now_secs() -> i64 {
    crate::json::now_ms() / 1000
}

impl Account {
    /// account: printers.json's account section, or {} for Link signed in with its own token.
    pub fn new(account: &Value, api_url: &str) -> Self {
        Self {
            api_url: api_url.to_string(),
            http: reqwest::Client::builder().build().expect("HTTP client"),
            refresh_token: account.at("refresh_token").text().to_string(),
            organization_id: account.at("organization").at("id").int(),
            link_token: Mutex::new(String::new()),
            access: Default::default(),
            signed_out: Notify::new(),
        }
    }

    pub fn signed_in(&self) -> bool {
        self.uses_link_token() || !self.refresh_token.is_empty()
    }

    /// Forward's chosen organization's ID, or 0.
    pub fn organization(&self) -> i64 {
        self.organization_id
    }

    /// Link's own token (/api/v1/link on the server), used as is in place of an access token: it
    /// doesn't expire, and Mirdain answers 401 once it's revoked.
    pub fn use_link_token(&self, token: &str) {
        *self.link_token.lock().unwrap() = token.to_string();
    }

    pub fn uses_link_token(&self) -> bool {
        !self.link_token.lock().unwrap().is_empty()
    }

    pub async fn sign_out(&self) {
        self.access.lock().await.token.clear();
        self.signed_out.notify_one();
    }

    /// A current access token and its expiry (seconds since the epoch), refreshed as needed. The
    /// token is empty when signed out or when Mirdain is unreachable.
    pub async fn session(&self) -> (String, i64) {
        if self.uses_link_token() {
            return (self.link_token.lock().unwrap().clone(), 0);
        }
        let mut access = self.access.lock().await;
        if !access.token.is_empty() && access.expiry > now_secs() + 60 {
            return (access.token.clone(), access.expiry);
        }
        if self.refresh_token.is_empty() {
            return (String::new(), 0);
        }
        let form = format!(
            "grant_type=refresh_token&refresh_token={}&client_id={CLIENT_ID}",
            form_encode(&self.refresh_token)
        );
        let result = self
            .http
            .post(format!("{AUTH_DOMAIN}/oauth2/token"))
            .header("Content-Type", "application/x-www-form-urlencoded")
            .timeout(Duration::from_secs(30))
            .body(form)
            .send()
            .await;
        let status = result.as_ref().map(|r| r.status().as_u16()).unwrap_or(0);
        if status == 200 {
            let tokens = parse(&result.unwrap().bytes().await.unwrap_or_default());
            access.token = tokens.at("access_token").text().to_string();
            access.expiry = claims(&access.token).at("exp").num() as i64;
        } else {
            access.token.clear();
            // Cognito rejects a revoked or expired refresh token: sign in again.
            if status == 400 {
                self.signed_out.notify_one();
            }
        }
        let expiry = if access.token.is_empty() { 0 } else { access.expiry };
        (access.token.clone(), expiry)
    }

    /// Calls the Mirdain API at path (e.g. /api/v1/link/printers). status is 0 when the API is
    /// unreachable and 401 when Link is signed out. The body is null when it isn't JSON.
    pub async fn request(
        &self,
        method: &str,
        path: &str,
        body: Option<&Value>,
        authenticated: bool,
        headers: &[(&str, String)],
    ) -> (u16, Value) {
        let mut token = String::new();
        if authenticated {
            token = self.session().await.0;
            if token.is_empty() {
                return (if self.signed_in() { 0 } else { 401 }, Value::Null);
            }
        }
        let method = reqwest::Method::from_bytes(method.as_bytes()).expect("HTTP method");
        let mut request = self.http.request(method, format!("{}{path}", self.api_url)).timeout(Duration::from_secs(30));
        if !token.is_empty() {
            request = request.header("Authorization", format!("Bearer {token}"));
        }
        for (name, value) in headers {
            request = request.header(*name, value);
        }
        if let Some(body) = body {
            request = request.header("Content-Type", "application/json").body(compact(body));
        }
        match request.send().await {
            Ok(response) => {
                let status = response.status().as_u16();
                (status, parse(&response.bytes().await.unwrap_or_default()))
            }
            Err(_) => (0, Value::Null),
        }
    }

    /// The HTTP client, for downloads that need no Mirdain token.
    pub fn http(&self) -> &reqwest::Client {
        &self.http
    }
}

/// application/x-www-form-urlencoded value encoding.
fn form_encode(text: &str) -> String {
    text.bytes()
        .map(|b| {
            if b.is_ascii_alphanumeric() || b"-._~".contains(&b) { (b as char).to_string() } else { format!("%{b:02X}") }
        })
        .collect()
}
