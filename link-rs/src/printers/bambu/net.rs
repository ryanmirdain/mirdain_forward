//! Bambu LAN plumbing: TLS without certificate checks, waking a sleeping printer
//! (BambuDiscovery.cpp), MQTT error messages (BambuMqtt.h) and the P1/A1 camera (BambuCamera.cpp).

use crate::json::now_ms;
use rumqttc::{ConnectReturnCode, ConnectionError};
use rustls::client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier};
use rustls::pki_types::{CertificateDer, ServerName, UnixTime};
use rustls::{ClientConfig, DigitallySignedStruct, SignatureScheme};
use std::sync::{Arc, LazyLock, Mutex};
use std::time::Duration;
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpStream, UdpSocket};
use tokio::time::timeout;
use tokio_rustls::TlsConnector;

// An idle P1P's Wi-Fi sleeps, and macOS then fails connections to it with Host unreachable until
// traffic wakes it. Every Bambu LAN connection that fails before it opens calls wake and retries
// WAKE_DELAY later, for up to WAKE_ATTEMPTS attempts in all.
pub const WAKE_ATTEMPTS: i64 = 4;
pub const WAKE_DELAY: Duration = Duration::from_millis(2000);

/// Accepts any certificate: Bambu LAN services use the printer's self-signed certificate.
#[derive(Debug)]
struct AnyCertificate(Arc<rustls::crypto::CryptoProvider>);

impl ServerCertVerifier for AnyCertificate {
    fn verify_server_cert(
        &self,
        _end_entity: &CertificateDer<'_>,
        _intermediates: &[CertificateDer<'_>],
        _server_name: &ServerName<'_>,
        _ocsp_response: &[u8],
        _now: UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        Ok(ServerCertVerified::assertion())
    }
    fn verify_tls12_signature(
        &self,
        _message: &[u8],
        _cert: &CertificateDer<'_>,
        _dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Ok(HandshakeSignatureValid::assertion())
    }
    fn verify_tls13_signature(
        &self,
        _message: &[u8],
        _cert: &CertificateDer<'_>,
        _dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Ok(HandshakeSignatureValid::assertion())
    }
    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        self.0.signature_verification_algorithms.supported_schemes()
    }
}

/// One TLS configuration for every Bambu connection, so its session cache lets the FTPS data
/// connection resume the control connection's session, as Bambu's FTP server requires.
pub fn tls() -> Arc<ClientConfig> {
    static CONFIG: LazyLock<Arc<ClientConfig>> = LazyLock::new(|| {
        // ring, not aws-lc-rs, keeps the dependencies permissively licensed.
        #[allow(deprecated)]
        let provider = Arc::new(rustls::crypto::ring::default_provider());
        let config = ClientConfig::builder_with_provider(provider.clone())
            .with_safe_default_protocol_versions()
            .expect("TLS versions")
            .dangerous()
            .with_custom_certificate_verifier(Arc::new(AnyCertificate(provider)))
            .with_no_client_auth();
        Arc::new(config)
    });
    CONFIG.clone()
}

/// Opens a TLS connection to host:port without checking the certificate.
pub async fn connect_tls(host: &str, port: u16) -> std::io::Result<tokio_rustls::client::TlsStream<TcpStream>> {
    let tcp = TcpStream::connect((host, port)).await?;
    tls_over(tcp, host).await
}

/// Starts TLS on an open connection, named host for session resumption.
pub async fn tls_over(tcp: TcpStream, host: &str) -> std::io::Result<tokio_rustls::client::TlsStream<TcpStream>> {
    let name = ServerName::try_from(host.to_string()).map_err(|e| std::io::Error::new(std::io::ErrorKind::InvalidInput, e))?;
    TlsConnector::from(tls()).connect(name, tcp).await
}

fn search(port: u16) -> String {
    format!(
        "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:{port}\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\nST: urn:bambulab-com:device:3dprinter:1\r\n\r\n"
    )
}

/// Sends the printer at host an SSDP search on UDP 2021 and 1990, without waiting for a reply,
/// which wakes a printer whose Wi-Fi sleeps.
pub fn wake(host: &str) {
    let host = host.to_string();
    tokio::spawn(async move {
        let Ok(addresses) = tokio::net::lookup_host((host.as_str(), 0)).await else { return };
        let Some(address) = addresses.into_iter().find(|a| a.is_ipv4()) else { return };
        let Ok(socket) = UdpSocket::bind("0.0.0.0:0").await else { return };
        for port in [2021u16, 1990] {
            let _ = socket.send_to(search(port).as_bytes(), (address.ip(), port)).await;
        }
    });
}

/// Qt's QMqttClient::ClientError for a failed connection: 4 and 5 for a rejected login, 1 to 3
/// for other refusals, 256 (TransportInvalid) for the connection itself.
pub fn mqtt_error_code(error: &ConnectionError) -> i64 {
    match error {
        ConnectionError::ConnectionRefused(code) => match code {
            ConnectReturnCode::RefusedProtocolVersion => 1,
            ConnectReturnCode::BadClientId => 2,
            ConnectReturnCode::ServiceUnavailable => 3,
            ConnectReturnCode::BadUserNamePassword => 4,
            ConnectReturnCode::NotAuthorized => 5,
            ConnectReturnCode::Success => 0,
        },
        _ => 256,
    }
}

/// Why a Bambu printer's MQTT connection failed, naming the address tried. A transport error gives
/// the socket's reason and points at the address; a rejected login points at the access code.
pub fn mqtt_error(host: &str, port: u16, error: &ConnectionError) -> String {
    let code = mqtt_error_code(error);
    let address = format!("{host}:{port}");
    if code == 4 || code == 5 {
        return format!("Bambu at {address} rejected the LAN access code ({code}). Check the access code and Developer Mode.");
    }
    let reason = if code == 256 { error.to_string() } else { String::new() };
    format!(
        "Couldn’t connect to the Bambu printer at {address} (MQTT error {code}{}). Check the printer’s address and that it’s on this network, in LAN mode.",
        if reason.is_empty() { String::new() } else { format!(": {reason}") }
    )
}

const CAMERA_PORT: u16 = 6000;
// The camera sends about one frame a second; silence this long means it stopped.
const STALL_TIMEOUT: Duration = Duration::from_millis(20000);

/// The camera's latest frame, shared with the monitor.
#[derive(Default)]
pub struct CameraFrame {
    pub frame: Vec<u8>,
    pub frame_at: i64,
    /// Connected and sent a frame.
    pub connected: bool,
}

/// A Bambu P1/A1 chamber camera: JPEG frames over TLS on port 6000, after an 80-byte login with
/// the LAN access code. Runs until the camera fails, and returns why.
pub async fn read_camera(host: &str, access_code: &str, latest: &Mutex<CameraFrame>) -> String {
    let stalled = || format!("The Bambu camera at {host}:{CAMERA_PORT} sent no image. Check that the camera is on.");
    let failed = |error: std::io::Error| format!("Couldn’t read the Bambu camera at {host}:{CAMERA_PORT}: {error}");
    let mut socket = match timeout(STALL_TIMEOUT, connect_tls(host, CAMERA_PORT)).await {
        Err(_) => return stalled(),
        Ok(Err(error)) => return failed(error),
        Ok(Ok(socket)) => socket,
    };
    // Login: 0x40, 0x3000, two zero words, then the user and access code, each padded to 32 bytes.
    let mut login = [0u8; 80];
    login[0..4].copy_from_slice(&0x40u32.to_le_bytes());
    login[4..8].copy_from_slice(&0x3000u32.to_le_bytes());
    login[16..20].copy_from_slice(b"bblp");
    let code = access_code.as_bytes();
    let length = code.len().min(32);
    login[48..48 + length].copy_from_slice(&code[..length]);
    if let Err(error) = socket.write_all(&login).await {
        return failed(error);
    }
    // Each frame is a 16-byte header, starting with the little-endian JPEG size, then the JPEG.
    let mut buffer: Vec<u8> = Vec::new();
    let mut chunk = vec![0u8; 64 * 1024];
    let mut deadline = tokio::time::Instant::now() + STALL_TIMEOUT;
    loop {
        let count = match tokio::time::timeout_at(deadline, socket.read(&mut chunk)).await {
            Err(_) => return stalled(),
            Ok(Err(error)) => return failed(error),
            Ok(Ok(0)) => return "The Bambu camera disconnected.".into(),
            Ok(Ok(count)) => count,
        };
        buffer.extend_from_slice(&chunk[..count]);
        while buffer.len() >= 16 {
            let size = u32::from_le_bytes(buffer[0..4].try_into().unwrap()) as usize;
            if size == 0 || size > 16 * 1024 * 1024 {
                return "The Bambu camera sent data Forward does not recognize.".into();
            }
            if buffer.len() < 16 + size {
                break;
            }
            let jpeg: Vec<u8> = buffer[16..16 + size].to_vec();
            buffer.drain(..16 + size);
            if !jpeg.starts_with(b"\xFF\xD8") || !jpeg.ends_with(b"\xFF\xD9") {
                return "The Bambu camera sent an image Forward could not read.".into();
            }
            let mut latest = latest.lock().unwrap();
            latest.frame = jpeg;
            latest.frame_at = now_ms();
            latest.connected = true;
            deadline = tokio::time::Instant::now() + STALL_TIMEOUT;
        }
    }
}
