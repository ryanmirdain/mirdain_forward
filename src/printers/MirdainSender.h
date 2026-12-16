#pragma once

#include "printers/MirdainMonitor.h"
#include "printers/PrinterSendJob.h"

#include <QNetworkAccessManager>

// Printers run by a Mirdain Link Client (mirdain_link_client), which streams the G-code itself.
class MirdainSender : public PrinterSender {
public:
    QString protocol() const override { return "mirdain"; }
    std::unique_ptr<PrinterMonitor> createMonitor(const QJsonObject &connection,
        const QString &) const override
    {
        return std::make_unique<MirdainMonitor>(connection);
    }

protected:
    int defaultPort() const override { return 8780; }
    std::unique_ptr<PrinterSendJob> createJob(const QJsonObject &connection) const override;
};

class MirdainSendJob : public PrinterSendJob {
public:
    explicit MirdainSendJob(const QJsonObject &connection, bool autoLevelBed);
    void send(PrinterFile file) override;

private:
    QNetworkAccessManager network;
    QUrl origin;
};
