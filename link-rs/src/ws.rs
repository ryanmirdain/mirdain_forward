//! A WebSocket to Mirdain, reporting what happens to it as events, as QWebSocket's signals do.

use crate::printers::AbortOnDrop;
use futures_util::{SinkExt, StreamExt};
use tokio::sync::mpsc::{unbounded_channel, UnboundedSender};
use tokio_tungstenite::tungstenite::Message;

pub enum WsEvent {
    Connected,
    Text(String),
    /// A failure; connected says whether the socket had opened (it closes next if so).
    Error(String, bool),
    /// The socket closed, with the close frame's reason or "".
    Closed(String),
}

pub struct Ws {
    writer: UnboundedSender<Message>,
    _reader: AbortOnDrop,
}

impl Ws {
    /// Opens url, telling events what happens, until the socket closes or this is dropped.
    pub fn open(url: &str, events: impl Fn(WsEvent) + Send + 'static) -> Self {
        let (writer, mut outgoing) = unbounded_channel::<Message>();
        let url = url.to_string();
        let reader = AbortOnDrop::spawn(async move {
            let socket = match tokio_tungstenite::connect_async(url.as_str()).await {
                Ok((socket, _)) => socket,
                Err(error) => {
                    events(WsEvent::Error(error.to_string(), false));
                    return;
                }
            };
            let (mut sink, mut stream) = socket.split();
            // Sends until this is dropped or closed, then closes the connection.
            tokio::spawn(async move {
                while let Some(message) = outgoing.recv().await {
                    let close = matches!(message, Message::Close(_));
                    if sink.send(message).await.is_err() || close {
                        break;
                    }
                }
                let _ = sink.close().await;
            });
            events(WsEvent::Connected);
            let mut reason = String::new();
            while let Some(message) = stream.next().await {
                match message {
                    Ok(Message::Text(text)) => events(WsEvent::Text(text.to_string())),
                    Ok(Message::Close(frame)) => {
                        if let Some(frame) = frame {
                            reason = frame.reason.to_string();
                        }
                    }
                    Ok(_) => {}
                    Err(tokio_tungstenite::tungstenite::Error::ConnectionClosed) => break,
                    Err(error) => {
                        events(WsEvent::Error(error.to_string(), true));
                        break;
                    }
                }
            }
            events(WsEvent::Closed(reason));
        });
        Self { writer, _reader: reader }
    }

    pub fn send_text(&self, text: String) {
        let _ = self.writer.send(Message::Text(text.into()));
    }

    pub fn send_binary(&self, bytes: Vec<u8>) {
        let _ = self.writer.send(Message::Binary(bytes.into()));
    }

    /// Closes the socket with a close frame. Its Closed event still follows.
    pub fn close(&self) {
        let _ = self.writer.send(Message::Close(None));
    }
}

/// ws(s)://… on the same host as the API, at path.
pub fn socket_url(api_url: &str, path: &str) -> String {
    let mut url = reqwest::Url::parse(api_url).expect("API URL");
    let scheme = if url.scheme() == "https" { "wss" } else { "ws" };
    url.set_scheme(scheme).expect("ws scheme");
    let base = url.path().strip_suffix('/').unwrap_or(url.path()).to_string();
    url.set_path(&format!("{base}{path}"));
    url.to_string()
}
