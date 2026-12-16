//! HTTP helpers shared by the PrusaLink, UltiMaker and Duet ports: a finished reply as Qt's
//! QNetworkReply reads it, and HTTP Digest authentication (QAuthenticator's MD5, qop=auth).

use super::super::{error_string, md5_hex};
use bytes::Bytes;
use std::sync::Mutex;

/// A finished request: its HTTP status (0 without a response), the error Qt would report (a
/// transport failure or a status outside 2xx), its body and Content-Type.
pub struct Reply {
    pub status: u16,
    pub error: Option<String>,
    pub body: Bytes,
    pub content_type: String,
}

pub async fn reply(result: Result<reqwest::Response, reqwest::Error>) -> Reply {
    match result {
        Err(error) => Reply {
            status: error.status().map(|s| s.as_u16()).unwrap_or(0),
            error: Some(error_string(&error)),
            body: Bytes::new(),
            content_type: String::new(),
        },
        Ok(response) => {
            let status = response.status().as_u16();
            let error = response.error_for_status_ref().err().map(|e| error_string(&e));
            let content_type = response
                .headers()
                .get(reqwest::header::CONTENT_TYPE)
                .and_then(|v| v.to_str().ok())
                .unwrap_or("")
                .to_string();
            match response.bytes().await {
                Ok(body) => Reply { status, error, body, content_type },
                Err(e) => Reply { status, error: Some(error.unwrap_or_else(|| error_string(&e))), body: Bytes::new(), content_type },
            }
        }
    }
}

#[derive(Clone)]
struct Challenge {
    realm: String,
    nonce: String,
    opaque: Option<String>,
    qop_auth: bool,
    algorithm: Option<String>,
    count: u32,
}

/// HTTP Digest credentials and the server's latest challenge, so later requests (uploads in
/// particular) authenticate up front as QAuthenticator does once it has a nonce.
pub struct Digest {
    user: String,
    password: String,
    challenge: Mutex<Option<Challenge>>,
}

fn param(header: &str, name: &str) -> Option<String> {
    let mut rest = header;
    while let Some(at) = rest.find(name) {
        let before_ok = at == 0 || matches!(rest.as_bytes()[at - 1], b' ' | b',' | b'\t');
        let after = &rest[at + name.len()..];
        let after_trim = after.trim_start();
        if before_ok && after_trim.starts_with('=') {
            let value = after_trim[1..].trim_start();
            if let Some(quoted) = value.strip_prefix('"') {
                return quoted.find('"').map(|end| quoted[..end].to_string());
            }
            return Some(value.split(',').next().unwrap_or("").trim().to_string());
        }
        rest = &rest[at + name.len()..];
    }
    None
}

impl Digest {
    pub fn new(user: &str, password: &str) -> Self {
        Self { user: user.to_string(), password: password.to_string(), challenge: Mutex::new(None) }
    }

    fn learn(&self, response: &reqwest::Response) -> bool {
        let header = response
            .headers()
            .get_all(reqwest::header::WWW_AUTHENTICATE)
            .iter()
            .filter_map(|v| v.to_str().ok())
            .find(|v| v.trim_start().to_lowercase().starts_with("digest"));
        let Some(header) = header else { return false };
        let header = header.trim_start()[6..].to_string();
        let Some(nonce) = param(&header, "nonce") else { return false };
        *self.challenge.lock().unwrap() = Some(Challenge {
            realm: param(&header, "realm").unwrap_or_default(),
            nonce,
            opaque: param(&header, "opaque"),
            qop_auth: param(&header, "qop").is_some_and(|q| q.split(',').any(|q| q.trim() == "auth")),
            algorithm: param(&header, "algorithm"),
            count: 0,
        });
        true
    }

    fn authorization(&self, method: &str, uri: &str) -> Option<String> {
        let mut guard = self.challenge.lock().unwrap();
        let challenge = guard.as_mut()?;
        challenge.count += 1;
        let cnonce = super::super::random_hex8() + &super::super::random_hex8();
        let nc = format!("{:08x}", challenge.count);
        let mut ha1 = md5_hex(format!("{}:{}:{}", self.user, challenge.realm, self.password).as_bytes());
        if challenge.algorithm.as_deref().is_some_and(|a| a.eq_ignore_ascii_case("MD5-sess")) {
            ha1 = md5_hex(format!("{ha1}:{}:{cnonce}", challenge.nonce).as_bytes());
        }
        let ha2 = md5_hex(format!("{method}:{uri}").as_bytes());
        let response = if challenge.qop_auth {
            md5_hex(format!("{ha1}:{}:{nc}:{cnonce}:auth:{ha2}", challenge.nonce).as_bytes())
        } else {
            md5_hex(format!("{ha1}:{}:{ha2}", challenge.nonce).as_bytes())
        };
        let mut header = format!(
            "Digest username=\"{}\", realm=\"{}\", nonce=\"{}\", uri=\"{uri}\", response=\"{response}\"",
            self.user, challenge.realm, challenge.nonce
        );
        if let Some(algorithm) = &challenge.algorithm {
            header += &format!(", algorithm={algorithm}");
        }
        if let Some(opaque) = &challenge.opaque {
            header += &format!(", opaque=\"{opaque}\"");
        }
        if challenge.qop_auth {
            header += &format!(", qop=auth, nc={nc}, cnonce=\"{cnonce}\"");
        }
        Some(header)
    }
}

/// Sends a request built by build (called again for a retry), authenticating with Digest when
/// given: up front with a known challenge, and once more when the server answers 401 with a new one.
pub async fn send(
    client: &reqwest::Client,
    method: reqwest::Method,
    url: &str,
    digest: Option<&Digest>,
    build: impl Fn(reqwest::RequestBuilder) -> reqwest::RequestBuilder,
) -> Result<reqwest::Response, reqwest::Error> {
    let uri = reqwest::Url::parse(url)
        .map(|u| match u.query() {
            Some(query) => format!("{}?{query}", u.path()),
            None => u.path().to_string(),
        })
        .unwrap_or_default();
    let request = |authorization: Option<String>| {
        let mut request = build(client.request(method.clone(), url));
        if let Some(authorization) = authorization {
            request = request.header(reqwest::header::AUTHORIZATION, authorization);
        }
        request
    };
    let Some(digest) = digest else { return request(None).send().await };
    let response = request(digest.authorization(method.as_str(), &uri)).send().await?;
    if response.status() != reqwest::StatusCode::UNAUTHORIZED || !digest.learn(&response) {
        return Ok(response);
    }
    // A stale nonce, or the first challenge: one more try, as Qt's digestAttempted allows.
    request(digest.authorization(method.as_str(), &uri)).send().await
}

/// Percent-encodes a query value (QUrl::toPercentEncoding).
pub fn encode(text: &str) -> String {
    text.bytes()
        .map(|b| if b.is_ascii_alphanumeric() || b"-._~".contains(&b) { (b as char).to_string() } else { format!("%{b:02X}") })
        .collect()
}
