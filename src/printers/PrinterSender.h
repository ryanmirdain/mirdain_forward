#pragma once

#include "printers/PrinterMonitor.h"
#include "printers/PrinterProbe.h"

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
    // The Mirdain task's token, already at the start of filename, which jobMatches finds in the
    // printer's job. A sender that replaces the whole name puts it in the new name instead.
    QString jobToken;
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
    // Every print starts with the printer's bed leveling where the protocol can ask for it.
    bool autoLevelBedEnabled() const { return true; }
    QString connectionKey(const QJsonObject &connection) const;
    void send(PrinterFile file, const QJsonObject &connection);
    // A monitor for the printer's status and camera, or null when the protocol has none.
    virtual std::unique_ptr<PrinterMonitor> createMonitor(const QJsonObject &,
        const QString &) const { return nullptr; }
    // A check that the printer answers at the connection, and is the printer it names. By default
    // it waits for the protocol's monitor to report, after checking the port; a protocol with no
    // monitor only learns whether the port accepts connections.
    virtual std::unique_ptr<PrinterProbe> createProbe(const QJsonObject &connection) const;
    // Whether the job a monitor reports (status().job) is the one sent with this jobToken: by
    // default, whether its file or name contains the token, ignoring case.
    virtual bool jobMatches(const QJsonObject &job, const QString &token) const;

signals:
    void progress(const SendProgress &progress);
    void completed(); // The printer accepted the print request.
    // retry as PrinterSendJob::failed says.
    void failed(const QString &message, bool retry = false);

protected:
    virtual int defaultPort() const = 0;
    virtual std::unique_ptr<PrinterSendJob> createJob(const QJsonObject &connection) const = 0;

private:
    std::unique_ptr<PrinterSendJob> activeJob;
};
