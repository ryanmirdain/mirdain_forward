#pragma once

#include "printers/PrinterMonitor.h"

#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QTimer>
#include <QUrl>

#include <functional>

// Polls an OctoPrint server's job and printer state over its REST API, and its webcam's
// snapshot URL for camera frames.
class OctoPrintMonitor : public PrinterMonitor {
public:
    OctoPrintMonitor(const QJsonObject &connection, const QString &printerModel);
    ~OctoPrintMonitor() override;
    void start() override;
    QJsonObject status() const override;
    void control(const QJsonObject &command) override;

private:
    QNetworkAccessManager network;
    QUrl origin;
    QByteArray apiKey;
    QTimer poller;
    QTimer reconnect;
    int retries = 0; // Reconnects since the printer last reported.
    bool online = false; // The last poll reached a printer connected to OctoPrint.
    QJsonObject job; // GET /api/job
    QJsonObject printer; // GET /api/printer
    QString error;
    qint64 updatedAt = 0;
    int speedLevel = 2; // OctoPrint doesn't report the feed rate, so this is the last one set.
    bool cameraChosen = false;
    bool cameraAvailable = false;
    QByteArray frame;
    qint64 frameAt = 0;
    bool cameraConnected = false;
    QString cameraError;

    QNetworkRequest request(const QString &path) const;
    // next gets the HTTP status, the JSON body, and a message when the request failed.
    void get(const QString &path, std::function<void(int, const QJsonObject &, const QString &)> next);
    void post(const QString &path, const QJsonObject &body, std::function<void()> done = {});
    void poll();
    void fail(const QString &message);
    void chooseCamera();
    void snapshot();
    QString state() const;
};
