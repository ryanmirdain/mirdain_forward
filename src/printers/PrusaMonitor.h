#pragma once

#include "printers/CameraFeed.h"
#include "printers/PrinterMonitor.h"

#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QTimer>
#include <QUrl>

#include <functional>
#include <memory>

// Polls PrusaLink's v1 status, the current job's file, and the default camera's snapshot. A
// connection with camera_ip reads that camera's RTSP stream instead, such as a Buddy3D's
// rtsp://<camera_ip>/live, since Buddy3D cameras pair with Prusa Connect rather than PrusaLink.
// PrusaLink has no G-code, jog, or speed endpoint, so control() takes only pause, resume, and stop.
class PrusaMonitor : public PrinterMonitor {
public:
    explicit PrusaMonitor(const QJsonObject &connection);
    ~PrusaMonitor() override;
    void start() override;
    QJsonObject status() const override;
    void control(const QJsonObject &command) override;

private:
    QNetworkAccessManager network;
    QUrl origin;
    QByteArray apiKey;
    QTimer nextPoll; // The next poll after a report.
    QTimer reconnect; // The next poll after a failure.
    QTimer snapshot;
    bool online = false;
    int retries = 0; // Reconnects since the printer last reported.
    QString error;
    qint64 updatedAt = 0;
    QJsonObject report; // GET /api/v1/status
    QJsonObject job; // GET /api/v1/job, fetched once per job id
    QByteArray frame;
    QString frameType;
    qint64 frameAt = 0;
    bool cameraConnected = false;
    QString cameraError;
    QUrl cameraUrl; // The RTSP camera from camera_ip; empty to use PrusaLink's snapshots.
    QString cameraName;
    std::unique_ptr<CameraFeed> camera;

    QNetworkRequest request(const QString &path) const;
    void get(const QString &path, std::function<void(const QByteArray &)> next);
    void poll();
    void received(const QJsonObject &status);
    void fail(const QString &message);
    void fetchSnapshot();
    void connectCamera();
};
