#pragma once

#include "printers/PrinterMonitor.h"

#include <QNetworkAccessManager>
#include <QTimer>
#include <QUrl>
#include <QWebSocket>

#include <memory>

// Polls a Marlin printer behind an ESP3D module. ESP3D's /command only forwards G-code ("ESP3D
// says: command forwarded"); the firmware's replies reach clients on the WebUI terminal
// WebSocket, so the monitor holds that socket and parses M105, M27, M114, and M220 replies from
// it. Older modules that answer /command with the reply text are parsed the same way.
class Esp3dMonitor : public PrinterMonitor {
public:
    explicit Esp3dMonitor(const QJsonObject &connection);
    ~Esp3dMonitor() override;
    void start() override;
    QJsonObject status() const override;
    void control(const QJsonObject &command) override;

private:
    QNetworkAccessManager network;
    QUrl origin;
    QUrl terminal;
    std::unique_ptr<QWebSocket> socket;
    QTimer reconnect;
    QTimer poll;
    QTimer stalled; // No printer reply for a while: the socket is dead or no longer ours.
    bool polling = false;
    int retries = 0; // Reconnects since the printer last reported.
    QByteArray buffer; // Serial output up to the next line break.
    QJsonObject report; // What the replies said: temperatures, sd, file, position, feedrate.
    QString error;
    qint64 updatedAt = 0;

    void connectSocket();
    // Sends lines one at a time through /command, in order. A failed poll drops the connection.
    void send(QStringList lines, bool isPoll);
    void receive(const QByteArray &bytes);
    void parse(const QString &line);
    QString state() const;
};
