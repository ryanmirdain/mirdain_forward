#include "printers/BambuMonitor.h"
#ifdef FORWARD_RTSP
#include "printers/RtspCamera.h"
#endif
#include "printers/BambuDiscovery.h"
#include "printers/BambuFilaments.h"
#include "printers/BambuMqtt.h"
#include "printers/PrinterSendJob.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QMqttSubscription>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QUuid>

#include <cmath>
#include <stdexcept>

// After a dropped MQTT or camera connection, wait this long before connecting again. A printer
// that cannot be reached is woken and retried sooner, as BambuDiscovery.h describes, and the
// monitor reports an error only after those attempts fail.
constexpr int ReconnectDelay = 5000;
// An attempt that hasn't connected by now counts as a printer that can't be reached. Without it,
// an address that drops packets, as the old one does after a network change, waits out the
// system's TCP timeout (about 75 seconds on macOS).
constexpr int ConnectTimeout = 10000;
// MQTT keepalive in seconds. A session left on a network this computer moved off goes silent
// rather than failing; the client drops it after unanswered pings.
constexpr int KeepAliveSeconds = 10;

BambuMonitor::BambuMonitor(const QJsonObject &connection, const QString &printerModel)
    : printerModel(printerModel)
{
    const auto url = PrinterSendJob::connectionUrl(connection, "mqtts", 8883);
    host = url.host();
    port = url.port();
    serial = connection.value("serial_number").toString().trimmed();
    accessCode = connection.value("access_code").toString().trimmed();
    if (serial.isEmpty() || serial.contains('/') || serial.contains('+') || serial.contains('#') || accessCode.isEmpty())
        throw std::runtime_error("Bambu LAN requires serial_number and access_code from the printer's LAN settings.");
    reconnect.setSingleShot(true);
    connect(&reconnect, &QTimer::timeout, this, [this] {
        ++retries;
        connectMqtt();
    });
    connectTimeout.setSingleShot(true);
    connect(&connectTimeout, &QTimer::timeout, this, [this] {
        // The next attempt replaces the client; this one's late signals must not count.
        mqtt->disconnect(this);
        retry(true, QString("Nothing answered at %1:%2 within %3 seconds.").arg(host).arg(port).arg(ConnectTimeout / 1000));
    });
}

BambuMonitor::~BambuMonitor()
{
    if (mqtt) {
        mqtt->disconnect(this);
        mqtt->disconnectFromHost();
    }
    if (camera) camera->disconnect(this);
}

void BambuMonitor::start()
{
    connectMqtt();
}

// A new client for each attempt, so subscriptions from a dropped session never carry over.
void BambuMonitor::connectMqtt()
{
    if (mqtt) {
        mqtt->disconnect(this);
        mqtt.release()->deleteLater();
    }
    mqtt = std::make_unique<QMqttClient>();
    mqtt->setHostname(host);
    mqtt->setPort(port);
    mqtt->setProtocolVersion(QMqttClient::MQTT_3_1_1);
    mqtt->setClientId("mirdain_" + QUuid::createUuid().toString(QUuid::Id128).left(12));
    mqtt->setUsername("bblp");
    mqtt->setPassword(accessCode);
    mqtt->setKeepAlive(KeepAliveSeconds);
    connect(mqtt.get(), &QMqttClient::connected, this, [this] {
        connectTimeout.stop();
        auto *subscription = mqtt->subscribe(QMqttTopicFilter("device/" + serial + "/report"));
        // A session without reports is useless: dropping it makes the disconnect handler retry.
        if (!subscription) {
            error = "Bambu report subscription failed.";
            mqtt->disconnectFromHost();
            return;
        }
        connect(subscription, &QMqttSubscription::stateChanged, this, [this](QMqttSubscription::SubscriptionState state) {
            if (state == QMqttSubscription::Subscribed)
                mqtt->publish(QMqttTopicName("device/" + serial + "/request"), QJsonDocument(QJsonObject{{"pushing",
                    QJsonObject{{"command", "pushall"}, {"sequence_id", "0"}, {"version", 1}, {"push_target", 1}}}})
                    .toJson(QJsonDocument::Compact), 0);
            else if (state == QMqttSubscription::Error) {
                error = "Bambu report subscription was rejected.";
                mqtt->disconnectFromHost();
            }
        });
    });
    connect(mqtt.get(), &QMqttClient::errorChanged, this, [this](QMqttClient::ClientError clientError) {
        if (clientError == QMqttClient::NoError) return;
        retry(clientError == QMqttClient::TransportInvalid, bambuMqttError(*mqtt, clientError));
    });
    // A dropped session reports nothing yet: its reconnects say whether the printer is gone. A
    // failed attempt already scheduled its retry.
    connect(mqtt.get(), &QMqttClient::disconnected, this, [this] {
        if (!reconnect.isActive()) reconnect.start(ReconnectDelay);
    });
    connect(mqtt.get(), &QMqttClient::messageReceived, this, [this](const QByteArray &bytes, const QMqttTopicName &) {
        receive(QJsonDocument::fromJson(bytes).object().value("print").toObject());
    });
    // Bambu LAN services use the printer's self-signed certificate.
    auto tls = QSslConfiguration::defaultConfiguration();
    tls.setPeerVerifyMode(QSslSocket::VerifyNone);
    mqtt->connectToHostEncrypted(tls);
    connectTimeout.start(ConnectTimeout);
}

// A connection that fails before it opens may be a sleeping printer: it's woken and retried
// without reporting an error until the wake attempts run out.
void BambuMonitor::retry(bool unreachable, const QString &message)
{
    connectTimeout.stop();
    if (unreachable) {
        wakeBambu(host);
        if (retries + 1 < BambuWakeAttempts) {
            reconnect.start(BambuWakeDelay);
            return;
        }
    }
    error = message;
    reconnect.start(ReconnectDelay);
}

void BambuMonitor::receive(const QJsonObject &print)
{
    if (print.isEmpty()) return;
    // P1 and A1 printers send only changed fields between full reports.
    report = BambuFilaments::merge(report, print).toObject();
    error.clear();
    retries = 0;
    updatedAt = QDateTime::currentMSecsSinceEpoch();
    if (!cameraChosen && report.contains("gcode_state")) {
        cameraChosen = true;
        // RTSP printers report their stream's URL, or "disable" while LAN Only Liveview is off.
        const auto ipcam = report.value("ipcam").toObject();
        rtspUrl = ipcam.value("rtsp_url").toString();
        if (ipcam.contains("rtsp_url") && !rtspUrl.startsWith("rtsp"))
            cameraError = "Turn on LAN Only Liveview in the printer's settings to see its camera.";
#ifndef FORWARD_RTSP
        else if (!rtspUrl.isEmpty())
            cameraError = "This printer's camera streams RTSP, which this build of Forward does not read.";
#endif
        else connectCamera();
    }
}

void BambuMonitor::connectCamera()
{
#ifdef FORWARD_RTSP
    if (!rtspUrl.isEmpty()) {
        // Signed in as bblp with the LAN access code; the printer's LAN Only Liveview must be on.
        QUrl url(rtspUrl);
        url.setUserName("bblp");
        url.setPassword(accessCode);
        if (url.port() == -1) url.setPort(322);
        camera = std::make_unique<RtspCamera>(url, "Bambu camera", "Turn on LAN Only Liveview in the printer's settings.");
    } else
#endif
    camera = std::make_unique<BambuCamera>(host, accessCode);
    connect(camera.get(), &CameraFeed::failed, this, [this](const QString &message) {
        cameraError = message;
        camera.release()->deleteLater();
        wakeBambu(host);
        QTimer::singleShot(ReconnectDelay, this, &BambuMonitor::connectCamera);
    });
    camera->start();
}

void BambuMonitor::control(const QJsonObject &command)
{
    if (!mqtt || mqtt->state() != QMqttClient::Connected || !updatedAt)
        throw std::runtime_error("The printer is not connected yet.");
    const auto action = command.value("action").toString();
    const auto state = report.value("gcode_state").toString();
    QJsonObject print{{"sequence_id", QString::number(++sequence)}};
    if (action == "pause" || action == "resume" || action == "stop") {
        print.insert("command", action);
        print.insert("param", "");
    } else if (action == "speed") {
        // Bambu's speed profiles: 1 silent, 2 standard, 3 sport, 4 ludicrous. Only a print has a speed.
        const auto level = command.value("level");
        if (!level.isDouble() || level.toDouble() != level.toInt() || level.toInt() < 1 || level.toInt() > 4)
            throw std::runtime_error("speed needs a level from 1 (silent) to 4 (ludicrous).");
        if (state != "RUNNING" && state != "PAUSE" && state != "PREPARE")
            throw std::runtime_error("The printer is not printing.");
        print.insert("command", "print_speed");
        print.insert("param", QString::number(level.toInt()));
    } else if (action == "home" || action == "move") {
        // Jogging during a print would ruin it; while paused the firmware restores the position.
        if (state == "RUNNING" || state == "PREPARE" || state == "SLICING")
            throw std::runtime_error("The printer is printing. Pause or stop the print before moving it.");
        QString gcode = "G28\n";
        if (action == "move") {
            const auto axis = command.value("axis").toString();
            const auto distance = command.value("distance").toDouble();
            const double limit = axis == "e" ? 50 : 100;
            if (!QStringList{"x", "y", "z", "e"}.contains(axis) || !command.value("distance").isDouble()
                || distance == 0 || std::abs(distance) > limit)
                throw std::runtime_error(QString("move needs an axis (x, y, z, or e) and a nonzero distance "
                    "up to %1 mm.").arg(limit).toStdString());
            const auto step = QString::number(distance, 'f', 2);
            gcode = axis == "e" ? "M83\nG1 E" + step + " F300\n"
                : "G91\nG1 " + axis.toUpper() + step + (axis == "z" ? " F600" : " F3000") + "\nG90\n";
        }
        print.insert("command", "gcode_line");
        print.insert("param", gcode);
    } else {
        throw std::runtime_error("action must be pause, resume, stop, home, move, or speed.");
    }
    mqtt->publish(QMqttTopicName("device/" + serial + "/request"),
        QJsonDocument(QJsonObject{{"print", print}}).toJson(QJsonDocument::Compact), 1);
}

QJsonObject BambuMonitor::status() const
{
    const auto value = [this](const char *key) { return report.value(key); };
    const auto connected = mqtt && mqtt->state() == QMqttClient::Connected && updatedAt;
    QJsonObject inventory;
    for (const char *key : {"ams", "vt_tray", "vir_slot"})
        if (report.contains(key)) inventory.insert(key, report.value(key));
    const auto frame = camera ? camera->frame() : QByteArray();
    return {
        {"connected", bool(connected)},
        // Waiting to reconnect, or reconnecting, after a failed or dropped connection; attempt counts
        // the reconnects since the printer last reported.
        {"retrying", !connected && (retries > 0 || reconnect.isActive())},
        {"attempt", retries},
        {"error", error.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(error)},
        {"updated_at", updatedAt ? QJsonValue(updatedAt) : QJsonValue(QJsonValue::Null)},
        {"state", value("gcode_state")},
        {"job", QJsonObject{{"name", value("subtask_name")}, {"file", value("gcode_file")},
            {"progress", value("mc_percent")}, {"remaining_minutes", value("mc_remaining_time")},
            {"layer", value("layer_num")}, {"total_layers", value("total_layer_num")},
            {"stage", value("stg_cur")}, {"speed_level", value("spd_lvl")}}},
        {"temperatures", QJsonObject{{"bed", value("bed_temper")}, {"bed_target", value("bed_target_temper")},
            {"nozzle", value("nozzle_temper")}, {"nozzle_target", value("nozzle_target_temper")},
            {"chamber", value("chamber_temper")}}},
        {"fans", QJsonObject{{"part", value("cooling_fan_speed")}, {"aux", value("big_fan1_speed")},
            {"chamber", value("big_fan2_speed")}, {"heatbreak", value("heatbreak_fan_speed")}}},
        {"errors", QJsonObject{{"print_error", value("print_error")}, {"hms", value("hms")}}},
        {"filaments", BambuFilaments::units(inventory, printerModel)},
        {"camera", QJsonObject{{"connected", camera && camera->connected()},
            {"image", frame.isEmpty() ? QJsonValue(QJsonValue::Null)
                : QJsonValue(QString("data:image/jpeg;base64,") + QString::fromLatin1(frame.toBase64()))},
            {"captured_at", frame.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(camera->frameAt())},
            {"error", cameraError.isEmpty() || (camera && camera->connected())
                ? QJsonValue(QJsonValue::Null) : QJsonValue(cameraError)}}},
        // The A1 series moves its gantry in Z; the other Bambu printers move the bed.
        {"capabilities", QJsonObject{{"move", true}, {"speed", true},
#ifdef FORWARD_RTSP
            {"camera", true},
#else
            {"camera", !report.value("ipcam").toObject().value("rtsp_url").toString().startsWith("rtsp")},
#endif
            {"z", printerModel.contains("A1") ? "head" : "bed"}}},
        {"report", report},
    };
}
