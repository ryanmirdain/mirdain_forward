#include "printers/MoonrakerMonitor.h"
#include "printers/PrinterSendJob.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QRegularExpression>

#include <cmath>
#include <stdexcept>
#include <utility>

// After a failed or dropped connection, wait this long before connecting again.
constexpr int ReconnectDelay = 5000;
constexpr int PollInterval = 2000;
constexpr int SnapshotInterval = 1500;

MoonrakerMonitor::MoonrakerMonitor(const QJsonObject &connection, const QString &)
{
    origin = PrinterSendJob::connectionUrl(connection, "http", 7125);
    apiKey = connection.value("api_key").toString().trimmed().toUtf8();
    poll.setSingleShot(true);
    connect(&poll, &QTimer::timeout, this, &MoonrakerMonitor::refresh);
    reconnect.setSingleShot(true);
    connect(&reconnect, &QTimer::timeout, this, [this] {
        ++retries;
        refresh();
    });
    snapshot.setSingleShot(true);
    connect(&snapshot, &QTimer::timeout, this, &MoonrakerMonitor::fetchSnapshot);
}

MoonrakerMonitor::~MoonrakerMonitor()
{
    // Replies still in flight are aborted when network is destroyed; their handlers must not run.
    for (auto *reply : network.findChildren<QNetworkReply *>()) reply->disconnect(this);
}

void MoonrakerMonitor::start()
{
    refresh();
}

QNetworkRequest MoonrakerMonitor::request(const QString &path, const QString &query) const
{
    auto url = origin;
    url.setPath(path);
    if (!query.isEmpty()) url.setQuery(query);
    QNetworkRequest request(url);
    request.setTransferTimeout(10000);
    request.setRawHeader("Accept", "application/json");
    if (!apiKey.isEmpty()) request.setRawHeader("X-Api-Key", apiKey);
    return request;
}

// Moonraker wraps results in {"result": …} and failures in {"error": {"message": …}}.
void MoonrakerMonitor::call(QNetworkReply *reply, std::function<void(const QJsonObject &)> next,
    std::function<void(const QString &)> fail)
{
    connect(reply, &QNetworkReply::finished, this, [reply, next = std::move(next), fail = std::move(fail)] {
        reply->deleteLater();
        const auto body = QJsonDocument::fromJson(reply->readAll()).object();
        if (reply->error() == QNetworkReply::NoError) {
            next(body.value("result").toObject());
            return;
        }
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto message = body.value("error").toObject().value("message").toString();
        fail(QString("Moonraker request failed (HTTP %1): %2").arg(status).arg(message.isEmpty() ? reply->errorString() : message)
            + (status == 401 ? " Add the Moonraker API key or trust this computer's address." : ""));
    });
}

void MoonrakerMonitor::dropped(const QString &message)
{
    online = false;
    error = message;
    // Klipper may come back with a different config, so choose objects again.
    objects.clear();
    reconnect.start(ReconnectDelay);
}

void MoonrakerMonitor::refresh()
{
    if (objects.isEmpty()) {
        listObjects();
        return;
    }
    QStringList query;
    for (const auto &object : std::as_const(objects)) query << QString::fromLatin1(QUrl::toPercentEncoding(object));
    call(network.get(request("/printer/objects/query", query.join('&'))), [this](const QJsonObject &result) {
        const bool reconnected = !online;
        online = true;
        report = result.value("status").toObject();
        error.clear();
        retries = 0;
        updatedAt = QDateTime::currentMSecsSinceEpoch();
        if (reconnected) listWebcams();
        // Until Klipper is ready, Moonraker lists only a few objects; list them again each poll so
        // the printer's heaters and print stats appear once it is, without waiting for a failure.
        if (report.value("webhooks").toObject().value("state").toString() != "ready" || !objects.contains("print_stats"))
            objects.clear();
        poll.start(PollInterval);
    }, [this](const QString &message) { dropped(message); });
}

void MoonrakerMonitor::listObjects()
{
    call(network.get(request("/printer/objects/list")), [this](const QJsonObject &result) {
        const auto available = result.value("objects").toVariant().toStringList();
        objects = {"webhooks"};
        for (const char *name : {"print_stats", "display_status", "virtual_sdcard", "heater_bed", "extruder",
                 "toolhead", "gcode_move", "fan"})
            if (available.contains(name)) objects << name;
        chamber.clear();
        fanObjects.clear();
        for (const auto &name : available) {
            const auto type = name.section(' ', 0, 0);
            if (chamber.isEmpty() && name.contains("chamber", Qt::CaseInsensitive)
                && (type == "temperature_sensor" || type == "temperature_fan" || type == "heater_generic"))
                chamber = name;
            if (name == "fan" || ((type == "fan_generic" || type == "heater_fan" || type == "controller_fan") && name.contains(' ')))
                fanObjects << name;
        }
        if (!chamber.isEmpty()) objects << chamber;
        for (const auto &fan : std::as_const(fanObjects))
            if (!objects.contains(fan)) objects << fan;
        refresh();
    }, [this](const QString &message) { dropped(message); });
}

void MoonrakerMonitor::listWebcams()
{
    call(network.get(request("/server/webcams/list")), [this](const QJsonObject &result) {
        snapshotUrl.clear();
        for (const auto &value : result.value("webcams").toArray()) {
            const auto webcam = value.toObject();
            const auto url = webcam.value("snapshot_url").toString().trimmed();
            if (webcam.value("enabled").toBool(true) && !url.isEmpty()) {
                snapshotUrl = QUrl(url);
                break;
            }
        }
        if (snapshotUrl.isEmpty()) {
            cameraError = "No webcam with a snapshot URL is configured in Moonraker.";
            snapshot.stop();
            return;
        }
        // Webcam URLs are written for the browser: relative ones go through the web frontend (port
        // 80, not Moonraker's 7125), and localhost means the printer's host.
        auto base = origin;
        if (base.port() == 7125) base.setPort(-1);
        if (snapshotUrl.isRelative()) snapshotUrl = base.resolved(snapshotUrl);
        else if (snapshotUrl.host() == "localhost" || snapshotUrl.host() == "127.0.0.1") snapshotUrl.setHost(origin.host());
        snapshot.start(0);
    }, [this](const QString &message) {
        snapshotUrl.clear();
        snapshot.stop();
        cameraError = "Moonraker did not list webcams. " + message;
    });
}

void MoonrakerMonitor::fetchSnapshot()
{
    QNetworkRequest request(snapshotUrl);
    request.setTransferTimeout(5000);
    auto *reply = network.get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        const auto data = reply->readAll();
        if (reply->error() != QNetworkReply::NoError) cameraError = "Webcam snapshot failed: " + reply->errorString();
        else if (!data.startsWith("\xFF\xD8")) cameraError = "The webcam snapshot is not a JPEG.";
        else {
            frame = data;
            frameAt = QDateTime::currentMSecsSinceEpoch();
            cameraConnected = true;
            cameraError.clear();
            snapshot.start(SnapshotInterval);
            return;
        }
        cameraConnected = false;
        snapshot.start(ReconnectDelay);
    });
}

void MoonrakerMonitor::post(const QString &path, const QJsonObject &body)
{
    auto request = this->request(path);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    // Moonraker answers a G-code script only once it finishes; homing or a long move takes a while.
    request.setTransferTimeout(120000);
    call(network.post(request, QJsonDocument(body).toJson(QJsonDocument::Compact)), [](const QJsonObject &) {},
        [this](const QString &message) { error = message; });
}

void MoonrakerMonitor::control(const QJsonObject &command)
{
    if (!online) throw std::runtime_error("The printer is not connected yet.");
    const auto action = command.value("action").toString();
    const auto state = report.value("print_stats").toObject().value("state").toString();
    if (action == "pause" || action == "resume") {
        post("/printer/print/" + action);
    } else if (action == "stop") {
        post("/printer/print/cancel");
    } else if (action == "speed") {
        const auto level = command.value("level");
        if (!level.isDouble() || level.toDouble() != level.toInt() || level.toInt() < 1 || level.toInt() > 4)
            throw std::runtime_error("speed needs a level from 1 (silent) to 4 (ludicrous).");
        if (state != "printing" && state != "paused") throw std::runtime_error("The printer is not printing.");
        constexpr int percents[] = {50, 100, 124, 166};
        post("/printer/gcode/script", {{"script", QString("M220 S%1").arg(percents[level.toInt() - 1])}});
    } else if (action == "home" || action == "move") {
        // Jogging during a print would ruin it; Klipper's PAUSE/RESUME macros restore the position.
        if (state == "printing")
            throw std::runtime_error("The printer is printing. Pause or stop the print before moving it.");
        QString gcode = "G28";
        if (action == "move") {
            const auto axis = command.value("axis").toString();
            const auto distance = command.value("distance").toDouble();
            const double limit = axis == "e" ? 50 : 100;
            if (!QStringList{"x", "y", "z", "e"}.contains(axis) || !command.value("distance").isDouble()
                || distance == 0 || std::abs(distance) > limit)
                throw std::runtime_error(QString("move needs an axis (x, y, z, or e) and a nonzero distance "
                    "up to %1 mm.").arg(limit).toStdString());
            // Klipper refuses to jog an unhomed axis; say so now instead of in a later error.
            if (axis != "e" && !report.value("toolhead").toObject().value("homed_axes").toString().contains(axis))
                throw std::runtime_error("Home the printer before moving " + axis.toUpper().toStdString() + ".");
            const auto step = QString::number(distance, 'f', 2);
            // Klipper keeps G91/M83 after a jog, which would corrupt a paused print on resume;
            // saving and restoring the G-code state leaves the print's modes untouched.
            gcode = "SAVE_GCODE_STATE NAME=mirdain_jog\n" + (axis == "e" ? "M83\nG1 E" + step + " F300"
                : "G91\nG1 " + axis.toUpper() + step + (axis == "z" ? " F600" : " F3000"))
                + "\nRESTORE_GCODE_STATE NAME=mirdain_jog";
        }
        post("/printer/gcode/script", {{"script", gcode}});
    } else {
        throw std::runtime_error("action must be pause, resume, stop, home, move, or speed.");
    }
}

QJsonObject MoonrakerMonitor::status() const
{
    const auto object = [this](const QString &name) { return report.value(name).toObject(); };
    const auto null = QJsonValue(QJsonValue::Null);
    const auto rounded = [null](const QJsonValue &value) {
        return value.isDouble() ? QJsonValue(std::round(value.toDouble() * 10) / 10) : null;
    };
    const auto printStats = object("print_stats");
    const auto klipperState = object("webhooks").value("state").toString();
    const auto printState = printStats.value("state").toString();

    // Klipper's print states, mapped to Bambu's names; a cancelled print reads as FAILED, as on Bambu.
    QJsonValue state = null;
    if (klipperState == "shutdown" || klipperState == "error" || printState == "error" || printState == "cancelled")
        state = "FAILED";
    else if (printState == "standby") state = "IDLE";
    else if (printState == "printing") state = "RUNNING";
    else if (printState == "paused") state = "PAUSE";
    else if (printState == "complete") state = "FINISH";
    QJsonValue printError = null;
    if (klipperState == "shutdown" || klipperState == "error")
        printError = object("webhooks").value("state_message").toString();
    else if (printState == "error") printError = printStats.value("message").toString();

    // display_status falls back to the file position when the G-code sends no M73.
    const auto progressValue = report.contains("display_status") ? object("display_status").value("progress")
        : object("virtual_sdcard").value("progress");
    const double progress = progressValue.toDouble();
    const double duration = printStats.value("print_duration").toDouble();
    QJsonValue remaining = null;
    if (printState == "complete") remaining = 0;
    else if ((printState == "printing" || printState == "paused") && progress > 0 && duration > 0)
        remaining = qRound((duration / progress - duration) / 60);

    const auto file = printStats.value("filename").toString();
    // Forward's sender appends "-" and 8 hex digits so uploads never overwrite each other.
    auto name = file.section('/', -1).remove(QRegularExpression("\\.gcode$", QRegularExpression::CaseInsensitiveOption))
        .remove(QRegularExpression("-[0-9a-f]{8}$"));
    const auto info = printStats.value("info").toObject();

    QJsonValue speedLevel = null;
    const auto speedFactor = object("gcode_move").value("speed_factor");
    if (speedFactor.isDouble()) {
        constexpr double factors[] = {0.5, 1.0, 1.24, 1.66};
        int nearest = 0;
        for (int i = 1; i < 4; ++i)
            if (std::abs(factors[i] - speedFactor.toDouble()) < std::abs(factors[nearest] - speedFactor.toDouble())) nearest = i;
        speedLevel = nearest + 1;
    }

    QJsonObject fans;
    for (const auto &fan : fanObjects)
        fans.insert(fan == "fan" ? "part" : fan.section(' ', 1), object(fan).value("speed"));

    const bool connected = online && updatedAt;
    return {
        {"connected", connected},
        // Waiting to reconnect, or reconnecting, after a failed or dropped connection; attempt counts
        // the reconnects since the printer last reported.
        {"retrying", !connected && (retries > 0 || reconnect.isActive())},
        {"attempt", retries},
        {"error", error.isEmpty() ? null : QJsonValue(error)},
        {"updated_at", updatedAt ? QJsonValue(updatedAt) : null},
        {"state", state},
        {"job", QJsonObject{{"name", name.isEmpty() ? null : QJsonValue(name)},
            {"file", file.isEmpty() ? null : QJsonValue(file)},
            {"progress", progressValue.isDouble() ? QJsonValue(std::round(progress * 1000) / 10) : null},
            {"remaining_minutes", remaining}, {"layer", info.value("current_layer").isDouble() ? info.value("current_layer") : null},
            {"total_layers", info.value("total_layer").isDouble() ? info.value("total_layer") : null},
            {"stage", null}, {"speed_level", speedLevel}}},
        {"temperatures", QJsonObject{{"bed", rounded(object("heater_bed").value("temperature"))},
            {"bed_target", rounded(object("heater_bed").value("target"))},
            {"nozzle", rounded(object("extruder").value("temperature"))},
            {"nozzle_target", rounded(object("extruder").value("target"))},
            {"chamber", chamber.isEmpty() ? null : rounded(object(chamber).value("temperature"))}}},
        {"fans", fans},
        {"errors", QJsonObject{{"print_error", printError}, {"hms", null}}},
        {"filaments", QJsonArray()},
        {"camera", QJsonObject{{"connected", cameraConnected},
            {"image", frame.isEmpty() ? null
                : QJsonValue(QString("data:image/jpeg;base64,") + QString::fromLatin1(frame.toBase64()))},
            {"captured_at", frame.isEmpty() ? null : QJsonValue(frameAt)},
            {"error", cameraError.isEmpty() || cameraConnected ? null : QJsonValue(cameraError)}}},
        {"capabilities", QJsonObject{{"move", true}, {"speed", true}, {"camera", !snapshotUrl.isEmpty()}, {"z", "head"}}},
        {"report", report},
    };
}
