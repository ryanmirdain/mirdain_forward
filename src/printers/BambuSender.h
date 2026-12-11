#pragma once

#include "printers/PrinterSendJob.h"
#include "printers/BambuFilaments.h"
#include "printers/BambuFtpsUpload.h"
#include "printers/BambuMonitor.h"
#include "printers/BambuProbe.h"

#include <QMqttClient>
#include <QSslConfiguration>
#include <QJsonArray>
#include <QTimer>

#include <optional>

class BambuSender : public PrinterSender {
public:
    QString protocol() const override { return "bambu_lan"; }
    PrinterFile::Format fileFormat() const override { return PrinterFile::Format::Gcode3mf; }
    std::unique_ptr<PrinterMonitor> createMonitor(const QJsonObject &connection,
        const QString &printerModel) const override
    {
        return std::make_unique<BambuMonitor>(connection, printerModel);
    }
    // MQTT only: the monitor would also open the camera, which P1 and A1 printers serve to one client.
    std::unique_ptr<PrinterProbe> createProbe(const QJsonObject &connection) const override
    {
        return std::make_unique<BambuProbe>(connection);
    }

protected:
    int defaultPort() const override { return 8883; }
    std::unique_ptr<PrinterSendJob> createJob(const QJsonObject &connection) const override;
};

class BambuSendJob : public PrinterSendJob {
public:
    explicit BambuSendJob(const QJsonObject &connection, bool autoLevelBed);
    void send(PrinterFile file) override;

private:
    QMqttClient mqtt;
    BambuFtpsUpload transfer;
    QTimer timeout;
    QUrl ftpUrl;
    QString serial;
    QString accessCode;
    QString sequence;
    QString printUrlPrefix;
    int startTimeout = 30000;
    QString printerModel;
    // Set when the connection fixes the mapping; otherwise resolved from the printer's spools.
    std::optional<BambuAmsMapping> fixedMapping;
    QJsonObject colorOverrides;
    QByteArray bindings; // Metadata/mirdain_filament_bindings.json from the plate.
    BambuAmsMapping filaments;
    QJsonObject inventory; // Merged "ams", "vt_tray", and "vir_slot" reports.
    PrinterFile file;
    bool awaitingIdle = false;
    bool uploaded = false;
    bool startSent = false;
    bool connected = false;
    int connectAttempts = 0;
    QSslConfiguration tls;
    void connectMqtt();
    bool done = false;

    bool publish(const QJsonObject &message);
    void checkPrinter();
    void receive(const QJsonObject &report);
    void upload();
    void startPrint();
    void finish(const QString &error = {}, bool retry = false);
};
