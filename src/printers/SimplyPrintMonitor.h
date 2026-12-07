#pragma once

#include "printers/PrinterMonitor.h"

#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QTimer>

class QNetworkReply;

// Polls one printer's row from SimplyPrint's cloud API (printers/Get?pid=). SimplyPrint budgets
// printers/Get at 100 requests per 5 minutes, so the poll runs every 3 seconds.
class SimplyPrintMonitor : public PrinterMonitor {
public:
    explicit SimplyPrintMonitor(const QJsonObject &connection);
    ~SimplyPrintMonitor() override;
    void start() override;
    QJsonObject status() const override;
    void control(const QJsonObject &command) override;

private:
    QNetworkAccessManager network;
    QUrl api;
    QByteArray apiKey;
    QString printerId;
    QTimer poll;
    bool failing = false; // The last poll failed or found the printer offline.
    int retries = 0; // Polls since the printer last reported.
    QJsonObject row; // printers/Get's data: {id, printer, job, filament, notifications}.
    QString error;
    qint64 updatedAt = 0;

    QNetworkRequest request(const QString &path) const;
    void fetch();
    QString state() const;
};
