#pragma once

#include "printers/PrinterMonitor.h"

#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QTimer>
#include <QUrl>

#include <functional>
#include <memory>

// The id and key approved on an UltiMaker's touchscreen for its Digest-authenticated writes.
struct UltimakerCredentials { QString id; QString key; };

// Polls an UltiMaker S-line printer's local API (printer and print job) and its camera snapshot.
// Reads need no credentials; pause, resume, and stop use the connection's auth_id and auth_key,
// or those a send approved.
class UltimakerMonitor : public PrinterMonitor {
public:
    UltimakerMonitor(const QJsonObject &connection, std::shared_ptr<const UltimakerCredentials> approved);
    ~UltimakerMonitor() override;
    void start() override;
    QJsonObject status() const override;
    void control(const QJsonObject &command) override;

private:
    QNetworkAccessManager network;
    QUrl origin;
    UltimakerCredentials configured;
    std::shared_ptr<const UltimakerCredentials> approved;
    QTimer nextPoll; // The next poll after a report.
    QTimer reconnect; // The next poll after a failure.
    QTimer snapshot;
    bool online = false;
    int retries = 0; // Reconnects since the printer last reported.
    QString error;
    qint64 updatedAt = 0;
    QJsonObject printer; // GET /api/v1/printer
    QJsonObject job; // GET /api/v1/print_job, empty without a job
    QByteArray frame;
    qint64 frameAt = 0;
    bool cameraConnected = false;
    QString cameraError;

    UltimakerCredentials credentials() const;
    QNetworkRequest request(const QString &path) const;
    void get(const QString &path, std::function<void(int, const QByteArray &)> handle);
    void poll();
    void received(const QJsonObject &printerStatus, const QJsonObject &printJob);
    void fail(const QString &message);
    void fetchSnapshot();
};
