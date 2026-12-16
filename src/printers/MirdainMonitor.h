#pragma once

#include "printers/PrinterMonitor.h"

#include <QNetworkAccessManager>
#include <QTimer>
#include <QUrl>

// Polls a Mirdain Link Client (mirdain_link_client) for its status over HTTP.
class MirdainMonitor : public PrinterMonitor {
public:
    explicit MirdainMonitor(const QJsonObject &connection);
    ~MirdainMonitor() override;
    void start() override;
    QJsonObject status() const override;
    void control(const QJsonObject &command) override;

private:
    QNetworkAccessManager network;
    QUrl origin;
    QTimer poller;
    int retries = 0; // Polls since the client last reported.
    bool online = false;
    QJsonObject report; // GET /status
    QString error;
    qint64 updatedAt = 0;

    void poll();
};
