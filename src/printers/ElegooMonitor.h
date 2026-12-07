#pragma once

#include "printers/PrinterMonitor.h"

#include <QNetworkAccessManager>
#include <QTimer>
#include <QUdpSocket>
#include <QUrl>
#include <QWebSocket>

#include <memory>

// Keeps an ELEGOO printer's SDCP status over its WebSocket on port 3030, merged from the status
// messages the printer pushes on every change. SDCP addresses requests by MainboardID, which
// the printer only gives in its UDP discovery reply on port 3000. The published SDCP spec covers
// resin printers; the FDM fields, codes, and commands here follow ELEGOO's own SDK
// (github.com/elegooofficial/elegoo-link, elegoo_fdm_cc) and Centauri Carbon captures.
class ElegooMonitor : public PrinterMonitor {
public:
    explicit ElegooMonitor(const QJsonObject &connection);
    ~ElegooMonitor() override;
    void start() override;
    QJsonObject status() const override;
    void control(const QJsonObject &command) override;

private:
    QUrl url;
    QUdpSocket discovery;
    QTimer discoveryTimeout;
    std::unique_ptr<QWebSocket> socket;
    QTimer reconnect;
    QTimer heartbeat;
    qint64 lastMessageAt = 0;
    int retries = 0; // Reconnects since the printer last reported.
    QString mainboardId;
    QJsonObject report; // The merged "Status" object.
    QJsonObject attributes;
    QString error;
    qint64 updatedAt = 0;
    // The camera's MJPEG stream on port 3031, held open: the camera server has few connection
    // slots and leaks closed ones, so one long-lived stream beats a request per frame.
    QNetworkAccessManager network;
    QNetworkReply *video = nullptr;
    QByteArray videoBuffer;
    QByteArray frame;
    qint64 frameAt = 0;
    QString cameraError;
    bool videoStarted = false;

    void connectPrinter();
    void connectSocket();
    void receive(const QString &text);
    void sendCommand(int command, const QJsonObject &parameters = {});
    void startVideo();
    QString state() const;
};
