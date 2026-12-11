#include "printers/BambuSender.h"
#include "archive/ZipArchive.h"
#include "printers/BambuDiscovery.h"
#include "printers/BambuMqtt.h"

#include <QBuffer>
#include <QDebug>
#include <QJsonDocument>
#include <QMqttSubscription>
#include <QRandomGenerator>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QUuid>

#include <stdexcept>
#include <utility>

static const QString bindingsMember = "Metadata/mirdain_filament_bindings.json";

std::unique_ptr<PrinterSendJob> BambuSender::createJob(const QJsonObject &connection) const
{
    return std::make_unique<BambuSendJob>(connection, autoLevelBedEnabled());
}

BambuSendJob::BambuSendJob(const QJsonObject &connection, bool autoLevelBed)
    : PrinterSendJob(autoLevelBed)
{
    const auto mqttUrl = connectionUrl(connection, "mqtts", 8883);
    ftpUrl = connectionUrl(connection, "ftps", 990, "ftp_port");
    serial = connection.value("serial_number").toString().trimmed();
    accessCode = connection.value("access_code").toString().trimmed();
    if (serial.isEmpty() || serial.contains('/') || serial.contains('+') || serial.contains('#')
        || accessCode.isEmpty() || accessCode.contains('\r') || accessCode.contains('\n'))
        throw std::runtime_error("Bambu LAN requires serial_number and access_code from the printer's LAN settings.");
    if (connection.contains("ams_mapping")) {
        const bool useAms = connection.value("use_ams").toBool();
        const auto amsMapping = connection.value("ams_mapping").toArray();
        if (useAms && amsMapping.isEmpty())
            throw std::runtime_error("Set ams_mapping when use_ams is true (one slot ID per sliced filament).");
        for (const auto &slot : amsMapping)
            if (!slot.isDouble() || slot.toDouble() != slot.toInt() || slot.toInt() < -1 || slot.toInt() > 254)
                throw std::runtime_error("ams_mapping must contain integer slot IDs from -1 to 254.");
        fixedMapping = BambuAmsMapping{useAms, useAms ? amsMapping : QJsonArray{254}, {}};
    }
    colorOverrides = connection.value("color_overrides").toObject();
    mqtt.setHostname(mqttUrl.host());
    mqtt.setPort(mqttUrl.port());
    mqtt.setProtocolVersion(QMqttClient::MQTT_3_1_1);
    mqtt.setClientId("mirdain_" + QUuid::createUuid().toString(QUuid::Id128).left(12));
    mqtt.setUsername("bblp");
    mqtt.setPassword(accessCode);
    timeout.setSingleShot(true);
    connect(&timeout, &QTimer::timeout, this, [this] {
        finish(startSent
            ? "Bambu print confirmation timed out. Check the printer before retrying; start is not retried."
            : "Bambu connection or status timed out. Check the address, serial number, LAN access code, and Developer Mode.");
    });
}

void BambuSendJob::send(PrinterFile input)
{
    file = std::move(input);
    // Match the printer client's paths using the model from the native archive.
    QBuffer buffer(&file.data);
    buffer.open(QIODevice::ReadOnly);
    ZipArchive plate(buffer);
    const auto members = plate.members();
    if (members.contains("Metadata/project_settings.config"))
        printerModel = QJsonDocument::fromJson(plate.read("Metadata/project_settings.config"))
            .object().value("printer_model").toString();
    const auto &model = printerModel;
    if (!fixedMapping && !members.contains(bindingsMember)) {
        finish("The plate has no Mirdain filament bindings, so Forward cannot match its filaments to the "
               "printer's spools. Reslice it in the Mirdain slicer, or set ams_mapping on the connection.");
        return;
    }
    if (!fixedMapping) bindings = plate.read(bindingsMember);
    const bool root = model == "Bambu Lab H2D" || model == "Bambu Lab X2D";
    printUrlPrefix = root ? "ftp:///" : "file:///sdcard/cache/";
    if (model == "Bambu Lab P1P" || model == "Bambu Lab P1S") startTimeout = 180000;
    report(SendStage::Connecting, "Connecting to Bambu LAN…");
    connect(&mqtt, &QMqttClient::connected, this, [this] {
        connected = true;
        auto *subscription = mqtt.subscribe(QMqttTopicFilter("device/" + serial + "/report"));
        if (!subscription) {
            finish("Bambu report subscription failed.");
            return;
        }
        connect(subscription, &QMqttSubscription::stateChanged, this, [this](QMqttSubscription::SubscriptionState state) {
            if (state == QMqttSubscription::Subscribed) checkPrinter();
            else if (state == QMqttSubscription::Error) finish("Bambu report subscription was rejected.");
        });
    });
    connect(&mqtt, &QMqttClient::errorChanged, this, [this](QMqttClient::ClientError error) {
        if (connected && error != QMqttClient::NoError)
            finish(bambuMqttError(mqtt, error));
    });
    connect(&mqtt, &QMqttClient::disconnected, this, [this] {
        if (connected) {
            finish("Bambu disconnected before print confirmation. Check the printer before retrying.");
            return;
        }
        // A failed connection attempt. Qt reports the error after the state change.
        QTimer::singleShot(0, this, [this] {
            if (done) return;
            if (mqtt.error() == QMqttClient::TransportInvalid && connectAttempts < BambuWakeAttempts) {
                report(SendStage::Connecting, "Waking the Bambu printer…");
                wakeBambu(mqtt.hostname());
                QTimer::singleShot(BambuWakeDelay, this, [this] { if (!done) connectMqtt(); });
                return;
            }
            finish(bambuMqttError(mqtt, mqtt.error()));
        });
    });
    connect(&mqtt, &QMqttClient::messageReceived, this, [this](const QByteArray &bytes, const QMqttTopicName &) {
        receive(QJsonDocument::fromJson(bytes).object().value("print").toObject());
    });
    // Bambu LAN services use the printer's self-signed certificate.
    tls = QSslConfiguration::defaultConfiguration();
    tls.setPeerVerifyMode(QSslSocket::VerifyNone);
    connectMqtt();
}

void BambuSendJob::connectMqtt()
{
    ++connectAttempts;
    timeout.start(15000);
    mqtt.connectToHostEncrypted(tls);
}

bool BambuSendJob::publish(const QJsonObject &message)
{
    if (mqtt.publish(QMqttTopicName("device/" + serial + "/request"),
            QJsonDocument(message).toJson(QJsonDocument::Compact), 0) >= 0) return true;
    finish("Could not send the Bambu command.");
    return false;
}

void BambuSendJob::checkPrinter()
{
    awaitingIdle = true;
    timeout.start(15000);
    publish({{"pushing", QJsonObject{{"command", "pushall"}, {"sequence_id", "0"}, {"version", 1}, {"push_target", 1}}}});
}

void BambuSendJob::receive(const QJsonObject &report)
{
    if (done) return;
    for (const QString &key : QStringList{"ams", "vt_tray", "vir_slot"})
        if (report.contains(key)) inventory.insert(key, BambuFilaments::merge(inventory.value(key), report.value(key)));
    if (awaitingIdle && report.contains("gcode_state")) {
        awaitingIdle = false;
        const auto state = report.value("gcode_state").toString();
        if (state != "IDLE" && state != "FINISH" && state != "FAILED") {
            finish("Bambu printer is busy. The current job was left running.");
            return;
        }
        if (uploaded) {
            startPrint();
            return;
        }
        // Match spools before uploading, as the printer client does.
        if (fixedMapping) {
            filaments = *fixedMapping;
        } else {
            try {
                const auto units = BambuFilaments::units(inventory, printerModel);
                filaments = BambuFilaments::resolve(bindings, units, colorOverrides);
                qInfo().noquote() << "Bambu filament mapping for" << file.filename << "(" + printerModel + "): use_ams"
                    << filaments.useAms << "ams_mapping" << QJsonDocument(filaments.amsMapping).toJson(QJsonDocument::Compact)
                    << "ams_mapping2" << QJsonDocument(filaments.amsMapping2).toJson(QJsonDocument::Compact)
                    << "spools" << QJsonDocument(units).toJson(QJsonDocument::Compact);
            } catch (const std::exception &error) {
                finish(QString::fromUtf8(error.what()));
                return;
            }
        }
        upload();
        return;
    }
    if (startSent && report.value("sequence_id").toVariant().toString() == sequence) {
        const auto result = report.value("result").toString();
        const auto code = report.value("err_code").toVariant().toString();
        if ((!code.isEmpty() && code != "0") || (!result.isEmpty() && result.compare("success", Qt::CaseInsensitive) != 0)) {
            finish("Bambu rejected start: " + QString::fromUtf8(QJsonDocument(report).toJson(QJsonDocument::Compact)));
        } else if (result.compare("success", Qt::CaseInsensitive) == 0) {
            finish();
        }
    }
}

void BambuSendJob::upload()
{
    timeout.stop();
    reportUpload("Uploading Bambu plate over FTPS…", 0, file.data.size());
    connect(&transfer, &BambuFtpsUpload::progress, this, &PrinterSendJob::reportUpload);
    // An upload that failed left at most a partial file; nothing started, so it can be sent again.
    connect(&transfer, &BambuFtpsUpload::failed, this, [this](const QString &message) { finish(message, true); });
    connect(&transfer, &BambuFtpsUpload::completed, this, [this] {
        if (done) return;
        uploaded = true;
        report(SendStage::Starting, "Bambu upload complete - Checking printer…");
        checkPrinter();
    });
    transfer.start(ftpUrl, accessCode, printUrlPrefix == "ftp:///" ? "/" : "/cache", file.filename, file.data);
}

void BambuSendJob::startPrint()
{
    sequence = QString::number(QRandomGenerator::global()->bounded(1u, 0x7fffffffu));
    startSent = true;
    report(SendStage::Starting, "Starting Bambu print…");
    timeout.start(startTimeout);
    QJsonObject command{{"sequence_id", sequence}, {"command", "project_file"},
        {"param", file.gcodePath}, {"url", printUrlPrefix + file.filename}, {"file", file.filename},
        {"md5", QString::fromLatin1(file.gcodeMd5).toUpper()},
        {"project_id", "0"}, {"profile_id", "0"}, {"task_id", "0"}, {"subtask_id", "0"},
        {"subtask_name", file.filename}, {"plate_idx", 0}, {"bed_type", "auto"},
        {"bed_leveling", autoLevelBed}, {"bed_levelling", autoLevelBed}, {"flow_cali", false}, {"vibration_cali", false},
        {"layer_inspect", false}, {"timelapse", false}, {"use_ams", filaments.useAms}, {"ams_mapping", filaments.amsMapping}};
    if (!filaments.amsMapping2.isEmpty()) command.insert("ams_mapping2", filaments.amsMapping2);
    publish({{"print", command}});
}

void BambuSendJob::finish(const QString &error, bool retry)
{
    if (done) return;
    done = true;
    timeout.stop();
    mqtt.disconnect(this);
    mqtt.disconnectFromHost();
    transfer.disconnect(this);
    transfer.stop();
    if (error.isEmpty()) emit completed();
    else emit failed(error, retry);
}
