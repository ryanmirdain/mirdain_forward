#include "printers/DuetMonitor.h"
#include "printers/PrinterSendJob.h"

#include <QDateTime>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>

#include <cmath>
#include <stdexcept>
#include <utility>

constexpr int PollInterval = 2000;
constexpr int ReconnectDelay = 5000;

// rr_model keys polled on a standalone board; DSF returns the whole model at once. A dotted key
// returns one value, which keeps the large move object out of every poll.
static const QStringList ModelKeys{"state", "job", "heat", "tools", "fans", "move.speedFactor"};

// RepRapFirmware's state.status values during a print, when jogging would ruin it.
static const QStringList PrintingStatuses{"processing", "simulating", "pausing", "resuming", "changingTool", "cancelling"};

static QJsonValue orNull(const QJsonValue &value)
{
    return value.isUndefined() ? QJsonValue(QJsonValue::Null) : value;
}

DuetMonitor::DuetMonitor(const QJsonObject &connection)
{
    origin = PrinterSendJob::connectionUrl(connection, "http", 80);
    // RepRapFirmware accepts any password when none is set; "reprap" is its documented default.
    password = connection.value("password").toString("reprap");
    poller.setSingleShot(true);
    connect(&poller, &QTimer::timeout, this, &DuetMonitor::poll);
    reconnect.setSingleShot(true);
    connect(&reconnect, &QTimer::timeout, this, [this] {
        ++retries;
        connectBoard();
    });
}

DuetMonitor::~DuetMonitor()
{
    // Replies still in flight are aborted with the network manager; their handlers must not run.
    for (auto *reply : network.findChildren<QNetworkReply *>()) reply->disconnect(this);
}

void DuetMonitor::start()
{
    connectBoard();
}

QNetworkRequest DuetMonitor::request(const QString &path, const QString &query) const
{
    auto url = origin;
    url.setPath(path);
    if (!query.isEmpty()) url.setQuery(query, QUrl::StrictMode);
    QNetworkRequest request(url);
    request.setTransferTimeout(15000);
    if (!sessionKey.isEmpty()) request.setRawHeader("X-Session-Key", sessionKey);
    return request;
}

void DuetMonitor::call(QNetworkReply *reply, const QString &action, bool polling, std::function<void(const QByteArray &)> next)
{
    connect(reply, &QNetworkReply::finished, this, [this, reply, action, polling, next = std::move(next)] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            const auto message = QString("Duet %1 failed (HTTP %2): %3").arg(action)
                .arg(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()).arg(reply->errorString());
            if (polling) fail(message);
            else error = message;
            return;
        }
        next(reply->readAll());
    });
}

// A standalone board answers rr_connect; a board with an SBC answers DSF's /machine/connect
// instead. Every reconnect opens a new session, since a failed poll is usually an expired one.
void DuetMonitor::connectBoard()
{
    sessionKey.clear();
    const auto query = "password=" + QUrl::toPercentEncoding(password) + "&time="
        + QDateTime::currentDateTime().toString("yyyy-MM-ddTHH:mm:ss");
    auto *reply = network.get(request("/rr_connect", query));
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        if (reply->error() == QNetworkReply::NoError) {
            sbc = false;
            const auto result = QJsonDocument::fromJson(reply->readAll()).object();
            const int err = result.value("err").toInt(-1);
            if (err != 0) {
                fail(err == 1 ? QString("Duet rejected the password.")
                    : err == 2 ? QString("Duet has no free HTTP sessions. Close a browser tab running Duet Web Control.")
                    : QString("Duet returned an unexpected connect response."));
                return;
            }
            if (result.contains("sessionKey"))
                sessionKey = QByteArray::number(result.value("sessionKey").toVariant().toLongLong());
            poll();
            return;
        }
        sbc = true;
        call(network.get(request("/machine/connect", "password=" + QUrl::toPercentEncoding(password))),
            "SBC connection", true, [this](const QByteArray &body) {
                sessionKey = QJsonDocument::fromJson(body).object().value("sessionKey").toVariant().toByteArray();
                poll();
            });
    });
}

void DuetMonitor::poll()
{
    if (sbc)
        call(network.get(request("/machine/status")), "status request", true, [this](const QByteArray &body) {
            receive(QJsonDocument::fromJson(body).object());
        });
    else pollKey(0, {});
}

// One key at a time: standalone boards serve few concurrent HTTP connections.
void DuetMonitor::pollKey(int index, QJsonObject model)
{
    if (index == ModelKeys.size()) {
        receive(model);
        return;
    }
    const auto key = ModelKeys[index];
    call(network.get(request("/rr_model", "key=" + key + "&flags=d99v")), "status request", true,
        [this, index, key, model = std::move(model)](const QByteArray &body) mutable {
            const auto result = QJsonDocument::fromJson(body).object().value("result");
            const auto path = key.split('.');
            if (path.size() == 2) model.insert(path[0], QJsonObject{{path[1], result}});
            else model.insert(key, result);
            pollKey(index + 1, std::move(model));
        });
}

void DuetMonitor::receive(const QJsonObject &model)
{
    const auto status = model.value("state").toObject().value("status").toString();
    if (status.isEmpty()) {
        fail("Duet did not report its status. RepRapFirmware 3 or newer is required.");
        return;
    }
    report = model;
    online = true;
    error.clear();
    retries = 0;
    updatedAt = QDateTime::currentMSecsSinceEpoch();
    // RepRapFirmware cancels only a paused print, so stop pauses first and cancels here.
    if (cancelAfterPause && status == "paused") {
        cancelAfterPause = false;
        sendGcode({"M0"});
    } else if (!PrintingStatuses.contains(status)) cancelAfterPause = false;
    poller.start(PollInterval);
}

void DuetMonitor::fail(const QString &message)
{
    online = false;
    cancelAfterPause = false;
    error = message;
    poller.stop();
    reconnect.start(ReconnectDelay);
}

// Sent one line at a time, in order, so DSF (which runs each request as one code) and rr_gcode
// both take them.
void DuetMonitor::sendGcode(QStringList lines)
{
    if (lines.isEmpty()) return;
    const auto line = lines.takeFirst();
    QNetworkReply *reply;
    if (sbc) {
        auto code = request("/machine/code");
        code.setTransferTimeout(120000); // DSF answers when the code finishes; homing can take a while.
        code.setHeader(QNetworkRequest::ContentTypeHeader, "text/plain");
        reply = network.post(code, line.toUtf8());
    } else {
        reply = network.get(request("/rr_gcode", "gcode=" + QUrl::toPercentEncoding(line)));
    }
    call(reply, "command", false, [this, line, lines = std::move(lines)](const QByteArray &body) {
        // DSF replies with the code's output; rr_gcode only queues it and replies with buffer space.
        if (sbc && body.trimmed().startsWith("Error")) {
            error = line + ": " + QString::fromUtf8(body.trimmed());
            return;
        }
        sendGcode(lines);
    });
}

void DuetMonitor::control(const QJsonObject &command)
{
    if (!online) throw std::runtime_error("The printer is not connected yet.");
    const auto action = command.value("action").toString();
    const auto status = report.value("state").toObject().value("status").toString();
    const auto printing = PrintingStatuses.contains(status);
    if (action == "pause") {
        sendGcode({"M25"});
    } else if (action == "resume") {
        sendGcode({"M24"});
    } else if (action == "stop") {
        if (status == "paused") sendGcode({"M0"});
        else if (status == "cancelling") return;
        else if (printing) {
            cancelAfterPause = true;
            if (status != "pausing") sendGcode({"M25"});
        } else throw std::runtime_error("The printer is not printing.");
    } else if (action == "speed") {
        const auto level = command.value("level");
        if (!level.isDouble() || level.toDouble() != level.toInt() || level.toInt() < 1 || level.toInt() > 4)
            throw std::runtime_error("speed needs a level from 1 (silent) to 4 (ludicrous).");
        if (!printing && status != "paused") throw std::runtime_error("The printer is not printing.");
        constexpr int percent[] = {50, 100, 124, 166};
        sendGcode({QString("M220 S%1").arg(percent[level.toInt() - 1])});
    } else if (action == "home" || action == "move") {
        // Jogging during a print would ruin it; RepRapFirmware restores the position after a pause.
        if (printing) throw std::runtime_error("The printer is printing. Pause or stop the print before moving it.");
        QStringList gcode{"G28"};
        if (action == "move") {
            const auto axis = command.value("axis").toString();
            const auto distance = command.value("distance").toDouble();
            const double limit = axis == "e" ? 50 : 100;
            if (!QStringList{"x", "y", "z", "e"}.contains(axis) || !command.value("distance").isDouble()
                || distance == 0 || std::abs(distance) > limit)
                throw std::runtime_error(QString("move needs an axis (x, y, z, or e) and a nonzero distance "
                    "up to %1 mm.").arg(limit).toStdString());
            const auto step = QString::number(distance, 'f', 2);
            gcode = axis == "e" ? QStringList{"M83", "G1 E" + step + " F300"}
                : QStringList{"G91", "G1 " + axis.toUpper() + step + (axis == "z" ? " F600" : " F3000"), "G90"};
        }
        sendGcode(gcode);
    } else {
        throw std::runtime_error("action must be pause, resume, stop, home, move, or speed.");
    }
}

QJsonObject DuetMonitor::status() const
{
    const auto state = report.value("state").toObject();
    const auto job = report.value("job").toObject();
    const auto file = job.value("file").toObject();
    const auto heat = report.value("heat").toObject();
    const auto heaters = heat.value("heaters").toArray();
    const auto rrfStatus = state.value("status").toString();

    QJsonValue gcodeState = QJsonValue::Null;
    if (rrfStatus == "idle" || rrfStatus == "busy" || rrfStatus == "off") {
        // After a print RepRapFirmware keeps the last file's name and how it ended (3.4 and newer).
        if (rrfStatus == "idle" && job.value("lastFileName").isString())
            gcodeState = job.value("lastFileAborted").toBool() || job.value("lastFileCancelled").toBool() ? "FAILED" : "FINISH";
        else gcodeState = "IDLE";
    } else if (rrfStatus == "pausing" || rrfStatus == "paused") gcodeState = "PAUSE";
    else if (rrfStatus == "cancelling" || rrfStatus == "halted") gcodeState = "FAILED";
    else if (PrintingStatuses.contains(rrfStatus)) gcodeState = "RUNNING";

    // Heater indices of -1 mean none is configured; tools entries are null for unconfigured tools.
    const auto heater = [&heaters](const QJsonValue &index) {
        return index.isDouble() && index.toInt() >= 0 ? heaters.at(index.toInt()).toObject() : QJsonObject();
    };
    const auto current = [](const QJsonObject &h) { return h.isEmpty() ? QJsonValue(QJsonValue::Null) : h.value("current"); };
    const auto target = [](const QJsonObject &h) {
        if (h.isEmpty()) return QJsonValue(QJsonValue::Null);
        const auto mode = h.value("state").toString();
        return mode == "off" ? QJsonValue(0) : h.value(mode == "standby" ? "standby" : "active");
    };
    // The selected tool's first heater, or the first tool's when none is selected.
    QJsonObject tool;
    for (const auto &entry : report.value("tools").toArray()) {
        const auto candidate = entry.toObject();
        if (!candidate.isEmpty() && (tool.isEmpty() || candidate.value("number") == state.value("currentTool")))
            tool = candidate;
    }
    const auto bed = heater(heat.value("bedHeaters").toArray().at(0));
    const auto chamber = heater(heat.value("chamberHeaters").toArray().at(0));
    const auto nozzle = heater(tool.value("heaters").toArray().at(0));

    QJsonValue progress = QJsonValue::Null;
    if (file.value("size").toDouble() > 0 && job.value("filePosition").isDouble())
        progress = std::round(job.value("filePosition").toDouble() / file.value("size").toDouble() * 1000) / 10;
    QJsonValue remaining = QJsonValue::Null;
    const auto timesLeft = job.value("timesLeft").toObject();
    for (const char *source : {"slicer", "file", "filament"})
        if (timesLeft.value(source).isDouble()) {
            remaining = int(std::round(timesLeft.value(source).toDouble() / 60));
            break;
        }
    QJsonValue speedLevel = QJsonValue::Null;
    const auto speedFactor = report.value("move").toObject().value("speedFactor");
    if (speedFactor.isDouble()) {
        // RepRapFirmware 3 reports a fraction (1 is 100 %).
        const double percent = speedFactor.toDouble() * 100;
        constexpr double levels[] = {50, 100, 124, 166};
        int nearest = 0;
        for (int i = 1; i < 4; ++i)
            if (std::abs(percent - levels[i]) < std::abs(percent - levels[nearest])) nearest = i;
        speedLevel = nearest + 1;
    }
    const auto fileName = file.value("fileName").toString();

    QJsonObject fans;
    const auto fanList = report.value("fans").toArray();
    for (int i = 0; i < fanList.size(); ++i) {
        const auto fan = fanList.at(i).toObject();
        if (fan.isEmpty()) continue;
        const auto name = fan.value("name").toString();
        fans.insert(name.isEmpty() ? QString("fan%1").arg(i) : name, fan.value("requestedValue"));
    }

    return {
        {"connected", online},
        {"retrying", !online && (retries > 0 || reconnect.isActive())},
        {"attempt", retries},
        {"error", error.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(error)},
        {"updated_at", updatedAt ? QJsonValue(updatedAt) : QJsonValue(QJsonValue::Null)},
        {"state", gcodeState},
        {"job", QJsonObject{
            {"name", fileName.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(QFileInfo(fileName).completeBaseName())},
            {"file", fileName.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(fileName)},
            {"progress", progress}, {"remaining_minutes", remaining},
            {"layer", orNull(job.value("layer"))},
            {"total_layers", file.value("numLayers").toInt() > 0 ? file.value("numLayers") : QJsonValue(QJsonValue::Null)},
            {"stage", QJsonValue::Null}, {"speed_level", speedLevel}}},
        {"temperatures", QJsonObject{{"bed", current(bed)}, {"bed_target", target(bed)},
            {"nozzle", current(nozzle)}, {"nozzle_target", target(nozzle)}, {"chamber", current(chamber)}}},
        {"fans", fans},
        {"errors", QJsonObject{{"print_error", rrfStatus == "halted"
            ? QJsonValue("The printer is halted (emergency stop). Reset it before printing.") : QJsonValue(QJsonValue::Null)},
            {"hms", QJsonValue::Null}}},
        {"filaments", QJsonArray()},
        {"camera", QJsonObject{{"connected", false}, {"image", QJsonValue::Null},
            {"captured_at", QJsonValue::Null}, {"error", QJsonValue::Null}}},
        {"capabilities", QJsonObject{{"move", true}, {"speed", true}, {"camera", false}, {"z", "head"}}},
        {"report", report},
    };
}
