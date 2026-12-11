#include "link/StatusChannel.h"
#include "link/LinkStatus.h"

#include <QJsonDocument>
#include <QJsonObject>

static constexpr int retryMs = 3000;

StatusChannel::StatusChannel()
{
    retry.setSingleShot(true);
    connect(&retry, &QTimer::timeout, this, [this] { socket.connectToServer(LinkStatus::SocketName); });
    connect(&socket, &QLocalSocket::connected, this, [this] { write(); });
    connect(&socket, &QLocalSocket::disconnected, this, [this] { retry.start(retryMs); });
    connect(&socket, &QLocalSocket::errorOccurred, this, [this] {
        if (socket.state() == QLocalSocket::UnconnectedState && !retry.isActive()) retry.start(retryMs);
    });
}

void StatusChannel::start()
{
    socket.connectToServer(LinkStatus::SocketName);
}

void StatusChannel::send(const QJsonArray &printers, const QString &error)
{
    latest = printers;
    latestError = error;
    listed = true;
    write();
}

void StatusChannel::write()
{
    if (!listed || socket.state() != QLocalSocket::ConnectedState) return;
    socket.write(QJsonDocument(QJsonObject{{"printers", latest}, {"error", latestError}}).toJson(QJsonDocument::Compact) + '\n');
}

void StatusChannel::sendTask(const QJsonObject &event)
{
    if (socket.state() != QLocalSocket::ConnectedState) return;
    socket.write(QJsonDocument(QJsonObject{{"task", event}}).toJson(QJsonDocument::Compact) + '\n');
}

void StatusChannel::sendNotice(const QJsonObject &notice)
{
    if (socket.state() != QLocalSocket::ConnectedState) return;
    socket.write(QJsonDocument(QJsonObject{{"notice", notice}}).toJson(QJsonDocument::Compact) + '\n');
}

void StatusChannel::sendPrintersChanged()
{
    if (socket.state() != QLocalSocket::ConnectedState) return;
    socket.write(QJsonDocument(QJsonObject{{"printers_changed", true}}).toJson(QJsonDocument::Compact) + '\n');
}
