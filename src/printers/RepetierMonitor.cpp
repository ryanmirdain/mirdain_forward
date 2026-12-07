#include "printers/RepetierMonitor.h"
#include "printers/PrinterSendJob.h"

#include <QDateTime>
#include <QHostAddress>
#include <QJsonArray>
#include <QNetworkReply>
#include <QNetworkRequest>

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

constexpr int PollInterval = 2000;
// After a failed poll or snapshot, wait this long before trying again.
constexpr int ReconnectDelay = 5000;
constexpr int SnapshotInterval = 1500;

static QJsonValue orNull(const QJsonValue &value)
{
    return value.isUndefined() ? QJsonValue(QJsonValue::Null) : value;
}

RepetierMonitor::RepetierMonitor(const QJsonObject &connection)
{
    origin = PrinterSendJob::connectionUrl(connection, "http", 3344);
    apiKey = connection.value("api_key").toString().trimmed().toUtf8();
    slug = connection.value("printer_slug").toString().trimmed();
    if (apiKey.isEmpty() || slug.isEmpty())
        throw std::runtime_error("Repetier-Server requires api_key and printer_slug (the printer's slug in Repetier-Server).");
    poller.setSingleShot(true);
    connect(&poller, &QTimer::timeout, this, &RepetierMonitor::poll);
    reconnect.setSingleShot(true);
    connect(&reconnect, &QTimer::timeout, this, [this] {
        ++retries;
        poll();
    });
}

// Replies still in flight finish while the manager is destroyed, after this object's members are gone.
RepetierMonitor::~RepetierMonitor()
{
    for (auto *reply : network.findChildren<QNetworkReply *>()) reply->disconnect(this);
}

void RepetierMonitor::start()
{
    poll();
}

// The documented REST form of a websocket command: printer/api/<slug>?a=<action>&data=<json>.
void RepetierMonitor::api(const QString &action, const QJsonObject &data,
    std::function<void(const QJsonDocument &, const QString &)> next)
{
    auto url = origin;
    url.setPath("/printer/api/" + slug);
    url.setQuery("a=" + action + "&data="
        + QString::fromLatin1(QUrl::toPercentEncoding(QJsonDocument(data).toJson(QJsonDocument::Compact))), QUrl::StrictMode);
    QNetworkRequest request(url);
    request.setTransferTimeout(10000);
    request.setRawHeader("X-Api-Key", apiKey);
    auto *reply = network.get(request);
    connect(reply, &QNetworkReply::finished, this, [reply, next = std::move(next)] {
        reply->deleteLater();
        const auto body = QJsonDocument::fromJson(reply->readAll());
        QString failure;
        if (reply->error() != QNetworkReply::NoError)
            failure = QString("Repetier-Server request failed (HTTP %1): %2")
                .arg(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()).arg(reply->errorString());
        else if (body.object().contains("error"))
            failure = "Repetier-Server: " + body.object().value("error").toString() + " Check the API key.";
        next(body, failure);
    });
}

void RepetierMonitor::poll()
{
    api("listPrinter", {}, [this](const QJsonDocument &list, const QString &failure) {
        if (!failure.isEmpty()) return fail(failure);
        QJsonObject entry;
        for (const auto &value : list.array())
            if (value.toObject().value("slug").toString() == slug) entry = value.toObject();
        if (entry.isEmpty()) return fail("Repetier-Server has no printer with slug " + slug + ".");
        if (entry.value("online").toVariant().toInt() != 1)
            return fail("Repetier-Server reports the printer offline. Connect it in Repetier-Server.");
        api("stateList", {}, [this, entry](const QJsonDocument &states, const QString &failure) {
            if (!failure.isEmpty()) return fail(failure);
            printer = entry;
            state = states.object().value(slug).toObject();
            // job is "none" when nothing is printing.
            if (printer.value("job").toString("none") != "none") lastJob = printer;
            online = true;
            error.clear();
            retries = 0;
            updatedAt = QDateTime::currentMSecsSinceEpoch();
            if (!cameraChosen) chooseCamera();
            poller.start(PollInterval);
        });
    });
}

void RepetierMonitor::fail(const QString &message)
{
    online = false;
    error = message;
    reconnect.start(ReconnectDelay);
}

// Newer servers list webcams; older ones have a single webcam object. Frames come through the
// server's own snapshot proxy, /printer/camjpg/<slug>, so the webcam's port needn't be reachable
// from here; the webcam's staticUrl is the fallback for servers without the proxy.
void RepetierMonitor::chooseCamera()
{
    api("getPrinterConfig", {}, [this](const QJsonDocument &config, const QString &failure) {
        if (cameraChosen) return;
        if (!failure.isEmpty()) {
            cameraError = failure; // Asked again after the next poll.
            return;
        }
        cameraChosen = true;
        auto webcams = config.object().value("webcams").toArray();
        if (webcams.isEmpty() && config.object().value("webcam").isObject()) webcams.append(config.object().value("webcam"));
        if (webcams.isEmpty()) {
            cameraError = "Repetier-Server has no webcam for this printer (Printer Settings > Webcam).";
            return;
        }
        cameraUrl = origin;
        cameraUrl.setPath("/printer/camjpg/" + slug);
        cameraUrl.setQuery("cam=0");
        const auto staticUrl = webcams.first().toObject().value("staticUrl").toString().trimmed();
        if (!staticUrl.isEmpty()) {
            fallbackCameraUrl = origin.resolved(QUrl(staticUrl));
            // The usual mjpg-streamer URL, http://127.0.0.1:8080/?action=snapshot, is local to the server.
            if (fallbackCameraUrl.host() == "localhost" || QHostAddress(fallbackCameraUrl.host()).isLoopback())
                fallbackCameraUrl.setHost(origin.host());
        }
        snapshot();
    });
}

void RepetierMonitor::snapshot()
{
    QNetworkRequest request(cameraUrl);
    request.setTransferTimeout(5000);
    // A snapshot the server itself serves needs the API key; a webcam streamer's doesn't.
    if (cameraUrl.host() == origin.host() && cameraUrl.port() == origin.port()) request.setRawHeader("X-Api-Key", apiKey);
    auto *reply = network.get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        const auto bytes = reply->readAll();
        // A misconfigured URL often answers with an HTML page rather than an error.
        cameraConnected = reply->error() == QNetworkReply::NoError && bytes.startsWith("\xFF\xD8");
        if (cameraConnected) {
            frame = bytes;
            frameAt = QDateTime::currentMSecsSinceEpoch();
            cameraError.clear();
        } else {
            cameraError = QString("Webcam snapshot from %1 failed: %2").arg(cameraUrl.toDisplayString(),
                reply->error() == QNetworkReply::NoError ? QString("not a JPEG image") : reply->errorString());
            // A server without the snapshot proxy: try the webcam's own URL from now on.
            if (!fallbackCameraUrl.isEmpty() && frame.isEmpty()) {
                cameraUrl = fallbackCameraUrl;
                fallbackCameraUrl.clear();
            }
        }
        QTimer::singleShot(cameraConnected ? SnapshotInterval : ReconnectDelay, this, &RepetierMonitor::snapshot);
    });
}

// One line per send, each after the last was accepted, so relative moves stay in order.
void RepetierMonitor::sendGcode(QStringList lines)
{
    if (lines.isEmpty()) return;
    const auto line = lines.takeFirst();
    api("send", {{"cmd", line}}, [this, lines = std::move(lines)](const QJsonDocument &, const QString &failure) {
        if (!failure.isEmpty()) error = failure;
        else sendGcode(lines);
    });
}

// A job that disappears stays FINISH, or FAILED if it ended early, until the next one starts,
// as on Bambu. Repetier-Server doesn't say how a job ended, so it is judged by its last progress.
QString RepetierMonitor::gcodeState() const
{
    if (printer.isEmpty()) return {};
    if (printer.value("job").toString("none") != "none") return printer.value("paused").toBool() ? "PAUSE" : "RUNNING";
    if (!lastJob.isEmpty()) return lastJob.value("done").toDouble() >= 99 ? "FINISH" : "FAILED";
    return "IDLE";
}

void RepetierMonitor::control(const QJsonObject &command)
{
    if (!online) throw std::runtime_error("The printer is not connected yet.");
    const auto action = command.value("action").toString();
    const auto current = gcodeState();
    const auto recordFailure = [this](const QJsonDocument &, const QString &failure) {
        if (!failure.isEmpty()) error = failure;
    };
    if (action == "pause") {
        // @pause is Repetier-Server's own command: it pauses the job and runs the pause script.
        sendGcode({"@pause"});
    } else if (action == "resume") {
        api("continueJob", {}, recordFailure);
    } else if (action == "stop") {
        api("stopJob", {}, recordFailure);
    } else if (action == "speed") {
        const auto level = command.value("level");
        if (!level.isDouble() || level.toDouble() != level.toInt() || level.toInt() < 1 || level.toInt() > 4)
            throw std::runtime_error("speed needs a level from 1 (silent) to 4 (ludicrous).");
        if (current != "RUNNING" && current != "PAUSE") throw std::runtime_error("The printer is not printing.");
        constexpr int percent[] = {50, 100, 124, 166};
        api("setSpeedMultiply", {{"speed", percent[level.toInt() - 1]}}, recordFailure);
    } else if (action == "home" || action == "move") {
        // Jogging during a print would ruin it, and while paused too: Marlin keeps a jog's G90/M83
        // for the rest of the print, which over-extrudes a print sliced with absolute E.
        if (current == "RUNNING" || current == "PAUSE")
            throw std::runtime_error("The printer is printing. Stop the print before moving it.");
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

QJsonObject RepetierMonitor::status() const
{
    const auto current = gcodeState();
    const auto running = current == "RUNNING" || current == "PAUSE";
    const auto &job = running ? printer : lastJob;
    const auto name = job.value("job").toString();

    QJsonValue remaining = QJsonValue::Null;
    // printTime is the job's estimated total and printedTimeComp the time printed so far, in seconds.
    if (running && job.value("printTime").toDouble() > 0)
        remaining = int(std::round(std::max(0.0, job.value("printTime").toDouble() - job.value("printedTimeComp").toDouble()) / 60));
    QJsonValue speedLevel = QJsonValue::Null;
    if (state.value("speedMultiply").isDouble()) {
        const double percent = state.value("speedMultiply").toDouble();
        constexpr double levels[] = {50, 100, 124, 166};
        int nearest = 0;
        for (int i = 1; i < 4; ++i)
            if (std::abs(percent - levels[i]) < std::abs(percent - levels[nearest])) nearest = i;
        speedLevel = nearest + 1;
    }

    // Older servers report one heated bed and fan as heatedBed and fanOn/fanVoltage.
    const auto first = [this](const char *list, const char *single) {
        const auto values = state.value(list).toArray();
        return values.isEmpty() ? state.value(single).toObject() : values.at(0).toObject();
    };
    const auto extruders = state.value("extruder").toArray();
    const auto extruder = extruders.at(qBound(0, state.value("activeExtruder").toInt(), std::max<int>(0, extruders.size() - 1))).toObject();
    const auto bed = first("heatedBeds", "heatedBed");
    const auto chamber = first("heatedChambers", "heatedChamber");
    QJsonObject fans;
    const auto fanList = state.value("fans").toArray();
    for (int i = 0; i < fanList.size(); ++i) {
        const auto fan = fanList.at(i).toObject();
        fans.insert(QString("fan%1").arg(i), fan.value("on").toBool() ? fan.value("voltage") : QJsonValue(0));
    }
    if (fanList.isEmpty() && state.contains("fanVoltage"))
        fans.insert("fan0", state.value("fanOn").toBool() ? state.value("fanVoltage") : QJsonValue(0));

    const auto frameValue = frame.isEmpty() ? QJsonValue(QJsonValue::Null)
        : QJsonValue(QString("data:image/jpeg;base64,") + QString::fromLatin1(frame.toBase64()));
    return {
        {"connected", online},
        {"retrying", !online && (retries > 0 || reconnect.isActive())},
        {"attempt", retries},
        {"error", error.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(error)},
        {"updated_at", updatedAt ? QJsonValue(updatedAt) : QJsonValue(QJsonValue::Null)},
        {"state", current.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(current)},
        {"job", QJsonObject{
            {"name", name.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(name.endsWith(".gcode") ? name.chopped(6) : name)},
            {"file", name.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(name)},
            {"progress", job.value("done").isDouble() ? QJsonValue(std::round(job.value("done").toDouble() * 10) / 10)
                : QJsonValue(QJsonValue::Null)},
            {"remaining_minutes", remaining},
            {"layer", running ? orNull(state.value("layer")) : QJsonValue(QJsonValue::Null)},
            {"total_layers", job.value("ofLayer").toInt() > 0 ? job.value("ofLayer") : QJsonValue(QJsonValue::Null)},
            {"stage", QJsonValue::Null}, {"speed_level", speedLevel}}},
        {"temperatures", QJsonObject{{"bed", orNull(bed.value("tempRead"))}, {"bed_target", orNull(bed.value("tempSet"))},
            {"nozzle", orNull(extruder.value("tempRead"))}, {"nozzle_target", orNull(extruder.value("tempSet"))},
            {"chamber", orNull(chamber.value("tempRead"))}}},
        {"fans", fans},
        {"errors", QJsonObject{{"print_error", QJsonValue::Null}, {"hms", QJsonValue::Null}}},
        {"filaments", QJsonArray()},
        {"camera", QJsonObject{{"connected", cameraConnected}, {"image", frameValue},
            {"captured_at", frame.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(frameAt)},
            {"error", cameraError.isEmpty() || cameraConnected ? QJsonValue(QJsonValue::Null) : QJsonValue(cameraError)}}},
        {"capabilities", QJsonObject{{"move", true}, {"speed", true}, {"camera", !cameraUrl.isEmpty()}, {"z", "head"}}},
        {"report", QJsonObject{{"printer", printer}, {"state", state}}},
    };
}
