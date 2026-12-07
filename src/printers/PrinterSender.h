#pragma once

#include "printers/PrinterFilaments.h"
#include "printers/PrinterMonitor.h"

#include <QByteArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QUrl>

#include <memory>

struct PrinterFile {
    enum class Format { Gcode, Gcode3mf };
    QByteArray data;
    QString filename;
    QString bedType;
    QString gcodePath; // Member inside a native .gcode.3mf archive.
    QByteArray gcodeMd5;
};

class PrinterSendJob;

// The printer-side stages of a send, in order.
enum class SendStage { Preparing, Connecting, Uploading, Starting };

struct SendProgress {
    SendStage stage;
    QString message;
    // Upload bytes, or -1 outside SendStage::Uploading and before the size is known.
    qint64 sent = -1;
    qint64 total = -1;
};

// One sender per registered printer. Construction and JSON loading stay offline.
class PrinterSender : public QObject {
    Q_OBJECT

public:
    PrinterSender();
    ~PrinterSender() override;
    static std::unique_ptr<PrinterSender> create(const QString &protocol);
    virtual QString protocol() const = 0;
    virtual PrinterFile::Format fileFormat() const { return PrinterFile::Format::Gcode; }
    virtual bool supportsAutoLevelBed() const { return false; }
    bool autoLevelBedEnabled() const { return autoLevelBed; }
    void setAutoLevelBedEnabled(bool enabled) { autoLevelBed = enabled; }
    virtual void loadJson(const QJsonObject &json);
    virtual QJsonObject toJson() const;
    QString name() const { return printerName; }
    QString customPrinterId() const { return printerId; }
    void setIdentity(const QString &id, const QString &customName, const QString &fallbackName);
    QString connectionKey(const QJsonObject &connection) const;
    void send(PrinterFile file, const QJsonObject &connection);
    // A query for the printer's loaded spools, or null when the protocol cannot read them.
    // printerModel is the slicer's printer_model, e.g. "Bambu Lab P1S".
    virtual std::unique_ptr<PrinterFilaments> createFilamentsQuery(const QJsonObject &,
        const QString &) const { return nullptr; }
    // A monitor for the printer's status and camera, or null when the protocol has none.
    virtual std::unique_ptr<PrinterMonitor> createMonitor(const QJsonObject &,
        const QString &) const { return nullptr; }

signals:
    void progress(const SendProgress &progress);
    void completed(); // The printer accepted the print request.
    void failed(const QString &message);

protected:
    virtual int defaultPort() const = 0;
    virtual std::unique_ptr<PrinterSendJob> createJob(const QJsonObject &connection) const = 0;

private:
    QString printerId;
    QString customName;
    QString printerName;
    bool autoLevelBed = true;
    std::unique_ptr<PrinterSendJob> activeJob;
};
