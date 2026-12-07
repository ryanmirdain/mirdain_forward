#pragma once

#include "printers/PrinterMonitor.h"

#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QTimer>
#include <QUrl>

#include <functional>

// Polls one printer of a Repetier-Server through its web API (printer/api/<slug>), and the
// printer's first webcam's snapshot URL for camera frames.
class RepetierMonitor : public PrinterMonitor {
public:
    explicit RepetierMonitor(const QJsonObject &connection);
    ~RepetierMonitor() override;
    void start() override;
    QJsonObject status() const override;
    void control(const QJsonObject &command) override;

private:
    QNetworkAccessManager network;
    QUrl origin;
    QByteArray apiKey;
    QString slug;
    QTimer poller;
    QTimer reconnect;
    int retries = 0; // Reconnects since the printer last reported.
    bool online = false; // The last poll reached the printer, connected to the server.
    QJsonObject printer; // This printer's listPrinter entry.
    QJsonObject state; // This printer's stateList entry.
    QJsonObject lastJob; // The listPrinter entry of the last job seen printing.
    QString error;
    qint64 updatedAt = 0;
    bool cameraChosen = false;
    QUrl cameraUrl;
    QUrl fallbackCameraUrl; // The webcam's staticUrl, tried if the server's snapshot proxy fails.
    QByteArray frame;
    qint64 frameAt = 0;
    bool cameraConnected = false;
    QString cameraError;

    // Calls a web API action; next gets the JSON body, and a message when the request failed.
    void api(const QString &action, const QJsonObject &data,
        std::function<void(const QJsonDocument &, const QString &)> next);
    void poll();
    void fail(const QString &message);
    void chooseCamera();
    void snapshot();
    void sendGcode(QStringList lines);
    QString gcodeState() const;
};
