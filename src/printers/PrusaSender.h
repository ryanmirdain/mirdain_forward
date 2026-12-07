#pragma once

#include "printers/PrinterSendJob.h"
#include "printers/PrusaMonitor.h"

#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>

#include <functional>

class PrusaSender : public PrinterSender {
public:
    QString protocol() const override { return "prusalink"; }
    std::unique_ptr<PrinterMonitor> createMonitor(const QJsonObject &connection,
        const QString &) const override
    {
        return std::make_unique<PrusaMonitor>(connection);
    }

protected:
    int defaultPort() const override { return 80; }
    std::unique_ptr<PrinterSendJob> createJob(const QJsonObject &connection) const override;
};

class PrusaSendJob : public PrinterSendJob {
public:
    explicit PrusaSendJob(const QJsonObject &connection, bool autoLevelBed);
    void send(PrinterFile file) override;

private:
    QNetworkAccessManager network;
    QUrl origin;
    QByteArray apiKey;
    QString storage;
    PrinterFile file;
    bool modern = false;
    bool binaryGcode = false;

    QNetworkRequest request(const QString &path) const;
    bool accepted(QNetworkReply *reply);
    void get(const QString &path, std::function<void(const QJsonObject &)> next);
    void checkPrinter();
    void chooseStorage();
    void prepareUpload();
    void upload();
};
