//! Link's side of the status socket Forward listens on (LinkStatus.h, StatusChannel.cpp): one line
//! of compact JSON per message. Without Forward listening (Link running on its own), it tries
//! again every few seconds and sends nothing. The latest printers list goes out whenever it
//! connects, so Forward never misses the current state; task, notice and printers_changed lines
//! go out only while connected and aren't kept for later.

use crate::json::compact;
use serde_json::{json, Value};
use std::time::Duration;
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt};
use tokio::sync::mpsc::{unbounded_channel, UnboundedReceiver, UnboundedSender};
use tokio::time::{sleep_until, Instant};

/// The local socket's name: $TMPDIR/mirdain-forward-link on macOS and Linux (QLocalSocket's
/// path for a plain name), \\.\pipe\mirdain-forward-link on Windows.
pub const SOCKET_NAME: &str = "mirdain-forward-link";
const RETRY: Duration = Duration::from_millis(3000);

enum Message {
    Printers(Value, String),
    Line(Value),
}

#[derive(Clone)]
pub struct StatusChannel(UnboundedSender<Message>);

trait Stream: AsyncRead + AsyncWrite + Send + Unpin {}
impl<T: AsyncRead + AsyncWrite + Send + Unpin> Stream for T {}

#[cfg(unix)]
async fn connect() -> std::io::Result<Box<dyn Stream>> {
    let path = std::env::temp_dir().join(SOCKET_NAME);
    Ok(Box::new(tokio::net::UnixStream::connect(path).await?))
}

#[cfg(windows)]
async fn connect() -> std::io::Result<Box<dyn Stream>> {
    let pipe = tokio::net::windows::named_pipe::ClientOptions::new().open(format!(r"\\.\pipe\{SOCKET_NAME}"))?;
    Ok(Box::new(pipe))
}

impl StatusChannel {
    /// Starts connecting to Forward in the background.
    pub fn start() -> Self {
        let (sender, receiver) = unbounded_channel();
        tokio::spawn(run(receiver));
        Self(sender)
    }

    /// Every printer Link handles, and why listing them failed or "".
    pub fn send(&self, printers: &Value, error: &str) {
        let _ = self.0.send(Message::Printers(printers.clone(), error.to_string()));
    }

    /// A task's step, sent only while Forward is connected.
    pub fn send_task(&self, event: &Value) {
        let _ = self.0.send(Message::Line(json!({"task": event})));
    }

    /// A notice, sent only while Forward is connected. Part of the protocol, though nothing in
    /// Link sends one yet (as in the C++ Link).
    #[allow(dead_code)]
    pub fn send_notice(&self, notice: &Value) {
        let _ = self.0.send(Message::Line(json!({"notice": notice})));
    }

    /// The organization's printers changed; sent only while Forward is connected.
    pub fn send_printers_changed(&self) {
        let _ = self.0.send(Message::Line(json!({"printers_changed": true})));
    }
}

fn line(value: &Value) -> Vec<u8> {
    let mut bytes = compact(value).into_bytes();
    bytes.push(b'\n');
    bytes
}

async fn run(mut messages: UnboundedReceiver<Message>) {
    // Nothing goes out before Link first lists its printers, so Forward shows it still looking.
    let mut latest: Option<Value> = None;
    loop {
        if let Ok(stream) = connect().await {
            let (mut reader, mut writer) = tokio::io::split(stream);
            let mut ok = match &latest {
                Some(printers) => writer.write_all(&line(printers)).await.is_ok(),
                None => true,
            };
            let mut buffer = [0u8; 256];
            while ok {
                tokio::select! {
                    message = messages.recv() => {
                        let bytes = match message {
                            Some(Message::Printers(printers, error)) => {
                                let value = json!({"printers": printers, "error": error});
                                let bytes = line(&value);
                                latest = Some(value);
                                bytes
                            }
                            Some(Message::Line(value)) => line(&value),
                            None => return,
                        };
                        ok = writer.write_all(&bytes).await.is_ok();
                    }
                    // Forward never writes; a read ending means it closed the socket.
                    read = reader.read(&mut buffer) => ok = matches!(read, Ok(n) if n > 0),
                }
            }
        }
        // Not connected: keep the latest printers for the next connection and drop the rest.
        let retry_at = Instant::now() + RETRY;
        loop {
            tokio::select! {
                message = messages.recv() => match message {
                    Some(Message::Printers(printers, error)) => latest = Some(json!({"printers": printers, "error": error})),
                    Some(Message::Line(_)) => {}
                    None => return,
                },
                _ = sleep_until(retry_at) => break,
            }
        }
    }
}
