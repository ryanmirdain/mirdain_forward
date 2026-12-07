#pragma once

#include "printers/PrinterMonitor.h"

#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QStringList>
#include <QTimer>
#include <QUrl>

#include <functional>

class QNetworkReply;

// Polls a Klipper printer's objects through Moonraker's HTTP API, and the first webcam's JPEG
// snapshot. Moonraker's websocket would push changes, but polling keeps one code path for
// status and reconnects.
class MoonrakerMonitor : public PrinterMonitor {
public:
    MoonrakerMonitor(const QJsonObject &connection, const QString &printerModel);
    ~MoonrakerMonitor() override;
    void start() override;
    QJsonObject status() const override;
    void control(const QJsonObject &command) override;

private:
    QUrl origin;
    QByteArray apiKey;
    QTimer poll;
    QTimer reconnect;
    QTimer snapshot;
    int retries = 0; // Reconnects since the printer last reported.
    bool online = false;
    QStringList objects; // Printer objects to query, chosen from Klipper's object list.
    QString chamber; // The temperature object named for the chamber, if any.
    QStringList fanObjects;
    QJsonObject report; // printer/objects/query's status.
    QString error;
    qint64 updatedAt = 0;
    QUrl snapshotUrl;
    QByteArray frame;
    qint64 frameAt = 0;
    bool cameraConnected = false;
    QString cameraError;
    // Last, so it is destroyed first: replies it aborts never reach a destroyed member.
    QNetworkAccessManager network;

    QNetworkRequest request(const QString &path, const QString &query = {}) const;
    void call(QNetworkReply *reply, std::function<void(const QJsonObject &)> next,
        std::function<void(const QString &)> fail);
    void refresh();
    void listObjects();
    void dropped(const QString &message);
    void listWebcams();
    void fetchSnapshot();
    void post(const QString &path, const QJsonObject &body = {});
};
