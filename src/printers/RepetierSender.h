#pragma once

#include "printers/PrinterSendJob.h"
#include "printers/RepetierMonitor.h"

#include <QNetworkAccessManager>

// Printers attached to a Repetier-Server, through its HTTP API.
class RepetierSender : public PrinterSender {
public:
    QString protocol() const override { return "repetier"; }
    std::unique_ptr<PrinterMonitor> createMonitor(const QJsonObject &connection,
        const QString &) const override
    {
        return std::make_unique<RepetierMonitor>(connection);
    }

protected:
    int defaultPort() const override { return 3344; }
    std::unique_ptr<PrinterSendJob> createJob(const QJsonObject &connection) const override;
};

class RepetierSendJob : public PrinterSendJob {
public:
    explicit RepetierSendJob(const QJsonObject &connection, bool autoLevelBed);
    void send(PrinterFile file) override;

private:
    QNetworkAccessManager network;
    QUrl origin;
    QByteArray apiKey;
    QString slug;
    PrinterFile file;

    void upload();
};
