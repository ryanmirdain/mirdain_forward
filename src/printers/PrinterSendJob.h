#pragma once

#include "printers/PrinterSender.h"

// Temporary transport state for one print. Constructing a job does not connect.
class PrinterSendJob : public QObject {
    Q_OBJECT

public:
    explicit PrinterSendJob(bool autoLevelBed) : autoLevelBed(autoLevelBed) {}
    virtual void send(PrinterFile file) = 0;
    static QUrl connectionUrl(const QJsonObject &connection, const QString &scheme,
        int defaultPort, const QString &portKey = "port");
    void report(SendStage stage, const QString &message) { emit progress({stage, message}); }
    // Bytes of the printer upload sent so far, out of total.
    void reportUpload(const QString &message, qint64 sent, qint64 total)
    {
        emit progress({SendStage::Uploading, message, sent, total});
    }

signals:
    void progress(const SendProgress &progress);
    void completed();
    void failed(const QString &message);

protected:
    bool autoLevelBed;
};
