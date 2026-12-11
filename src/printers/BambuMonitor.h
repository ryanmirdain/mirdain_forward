#pragma once

#include "printers/BambuCamera.h"
#include "printers/PrinterMonitor.h"

#include <QMqttClient>
#include <QTimer>

#include <memory>

// Keeps a Bambu printer's LAN MQTT report, merged from its status deltas, and the latest
// chamber camera frame. The camera starts after the first full report, which says whether the
// printer streams RTSP (X1, H2, X2; read with FFmpeg where Forward is built with it) or JPEG on
// port 6000 (P1, A1).
class BambuMonitor : public PrinterMonitor {
public:
    BambuMonitor(const QJsonObject &connection, const QString &printerModel);
    ~BambuMonitor() override;
    void start() override;
    QJsonObject status() const override;
    void control(const QJsonObject &command) override;

private:
    QString host;
    int port;
    QString serial;
    QString accessCode;
    QString printerModel;
    std::unique_ptr<QMqttClient> mqtt;
    QTimer reconnect;
    QTimer connectTimeout;
    int retries = 0; // Reconnects since the printer last reported.
    QJsonObject report; // The merged "print" report.
    QString error;
    qint64 updatedAt = 0;
    bool cameraChosen = false;
    std::unique_ptr<CameraFeed> camera;
    // The printer's ipcam.rtsp_url, for printers whose camera streams RTSP.
    QString rtspUrl;
    QString cameraError;
    int sequence = 0;

    void connectMqtt();
    // Schedules the next attempt after a failed one; unreachable wakes the printer first.
    void retry(bool unreachable, const QString &message);
    void receive(const QJsonObject &print);
    void connectCamera();
};
