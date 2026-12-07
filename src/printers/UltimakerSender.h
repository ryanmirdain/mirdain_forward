#pragma once

#include "printers/PrinterSendJob.h"
#include "printers/UltimakerMonitor.h"

#include <QNetworkAccessManager>
#include <QJsonDocument>
#include <QNetworkRequest>
#include <QTimer>

#include <functional>
#include <memory>

class QNetworkReply;

// UltiMaker S-line printers (S3, S5, S7) through their local HTTP API.
class UltimakerSender : public PrinterSender {
public:
    QString protocol() const override { return "ultimaker_api"; }
    std::unique_ptr<PrinterMonitor> createMonitor(const QJsonObject &connection,
        const QString &) const override
    {
        return std::make_unique<UltimakerMonitor>(connection, approvedFor(connection));
    }

    // The id and key approved on the printer, kept in memory so later sends and monitors need
    // no approval.
    using Credentials = UltimakerCredentials;

protected:
    int defaultPort() const override { return 80; }
    std::unique_ptr<PrinterSendJob> createJob(const QJsonObject &connection) const override;

private:
    // The printer's approved credentials, shared by every sender and monitor for its address.
    std::shared_ptr<Credentials> approvedFor(const QJsonObject &connection) const;
};

class UltimakerSendJob : public PrinterSendJob {
public:
    UltimakerSendJob(const QJsonObject &connection, std::shared_ptr<UltimakerSender::Credentials> approved);
    void send(PrinterFile file) override;

private:
    QNetworkAccessManager network;
    QTimer approval;
    QUrl origin;
    std::shared_ptr<UltimakerSender::Credentials> credentials;
    PrinterFile file;
    int approvalPolls = 0;

    QNetworkRequest request(const QString &path) const;
    void get(const QString &path, std::function<void(int, const QJsonDocument &)> next);
    void verifyCredentials();
    void requestCredentials();
    void awaitApproval();
    void checkIdle();
    void upload();
};
