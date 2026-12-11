#include "link/OrganizationSocket.h"
#include "app/Account.h"

#include <QDebug>
#include <QJsonDocument>
#include <QPointer>

// The server closes a client socket that stays quiet for 70 seconds.
static constexpr int pingMs = 15000;
// The server answers each ping with client:pong; a socket with no answer this long is dead.
static constexpr int pongTimeoutMs = 10000;
static constexpr int reconnectMs = 5000;
// After the server refuses the sign-in (the user lost access), Link waits longer before trying again.
static constexpr int rejectedReconnectMs = 60000;

// ws(s)://…/api/v1/client/organizations/{id}/ws on the same host as the API.
static QUrl socketUrlFor(const QString &apiUrl, int organization)
{
    QUrl url(apiUrl);
    url.setScheme(url.scheme() == "https" ? "wss" : "ws");
    url.setPath(url.path().chopped(url.path().endsWith('/') ? 1 : 0)
        + QString("/api/v1/client/organizations/%1/ws").arg(organization));
    return url;
}

OrganizationSocket::OrganizationSocket(Account &account, const QString &apiUrl, int organization)
    : account(account), url(socketUrlFor(apiUrl, organization))
{
    ping.setInterval(pingMs);
    connect(&ping, &QTimer::timeout, this, [this] { checkAlive(pongTimeoutMs); });
    reconnect.setSingleShot(true);
    connect(&reconnect, &QTimer::timeout, this, [this] { open(); });
    connect(&socket, &QWebSocket::textMessageReceived, this, [this](const QString &text) {
        ++heard;
        receive(text);
    });
    connect(&socket, &QWebSocket::connected, this, [this] { ping.start(); });
    connect(&socket, &QWebSocket::disconnected, this, [this] {
        ping.stop();
        qInfo().noquote() << "Organization socket closed:" << socket.closeReason();
        if (!reconnect.isActive()) reconnect.start(reconnectMs);
    });
    // A socket that never opened may not report disconnected.
    connect(&socket, &QWebSocket::errorOccurred, this, [this] {
        qWarning().noquote() << "Organization socket error:" << socket.errorString();
        if (socket.state() == QAbstractSocket::UnconnectedState && !reconnect.isActive()) reconnect.start(reconnectMs);
    });
}

void OrganizationSocket::start()
{
    open();
}

void OrganizationSocket::subscribe(const QString &ns, std::function<void(const QJsonObject &)> handler)
{
    handlers[ns].push_back(std::move(handler));
}

void OrganizationSocket::open()
{
    socket.open(url);
}

void OrganizationSocket::checkAlive(int withinMs)
{
    if (socket.state() != QAbstractSocket::ConnectedState) return;
    send("client:ping", {});
    QTimer::singleShot(withinMs, this, [this, before = heard] {
        if (heard != before || socket.state() != QAbstractSocket::ConnectedState) return;
        qWarning() << "Organization socket: Mirdain stopped answering; reconnecting";
        // Reported as disconnected, which reconnects.
        socket.abort();
    });
}

void OrganizationSocket::send(const QString &ns, const QJsonObject &message)
{
    socket.sendTextMessage(QString::fromUtf8(QJsonDocument(QJsonObject{{"namespace", ns}, {"message", message}})
        .toJson(QJsonDocument::Compact)));
}

void OrganizationSocket::receive(const QString &text)
{
    const auto envelope = QJsonDocument::fromJson(text.toUtf8()).object();
    const auto ns = envelope.value("namespace").toString();
    const auto message = envelope.value("message").toObject();
    if (ns == "client:welcome") {
        // A fresh token for each sign-in; Account refreshes it as needed.
        account.session([self = QPointer<OrganizationSocket>(this)](const QString &token, qint64) {
            if (!self) return;
            if (token.isEmpty()) {
                qWarning() << "Organization socket has no Mirdain session; signed out or Mirdain is unreachable";
                self->socket.close();
                return;
            }
            self->send("client:auth", {{"access_token", token}, {"watch", "printers"}});
        });
    } else if (ns == "client:auth_success") {
        for (const auto &handler : connectedHandlers) handler();
    } else if (ns == "client:auth_rejected") {
        qWarning().noquote() << "Organization socket sign-in refused:" << message.value("reason").toString();
        reconnect.start(rejectedReconnectMs);
        socket.close();
    } else {
        for (const auto &handler : handlers.value(ns)) handler(message);
    }
}
