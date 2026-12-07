#include "printers/OctoPrintMonitor.h"
#include "printers/PrinterSendJob.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>

#include <cmath>
#include <stdexcept>
#include <utility>

constexpr int PollInterval = 2000;
// After a failed poll, wait this long before polling again.
constexpr int ReconnectDelay = 5000;
constexpr int SnapshotInterval = 1500;

static QJsonValue orNull(const QJsonValue &value)
{
    return value.isUndefined() ? QJsonValue(QJsonValue::Null) : value;
}

OctoPrintMonitor::OctoPrintMonitor(const QJsonObject &connection, const QString &)
{
    origin = PrinterSendJob::connectionUrl(connection, "http", 80);
    apiKey = connection.value("api_key").toString().trimmed().toUtf8();
    if (apiKey.isEmpty())
        throw std::runtime_error("OctoPrint requires api_key (Settings > Application Keys or API).");
    poller.setSingleShot(true);
    connect(&poller, &QTimer::timeout, this, &OctoPrintMonitor::poll);
    reconnect.setSingleShot(true);
    connect(&reconnect, &QTimer::timeout, this, [this] {
        ++retries;
        poll();
    });
}

// Replies still in flight finish while the manager is destroyed, after this object's members are gone.
OctoPrintMonitor::~OctoPrintMonitor()
{
    for (auto *reply : network.findChildren<QNetworkReply *>()) reply->disconnect(this);
}

void OctoPrintMonitor::start()
{
    poll();
}

QNetworkRequest OctoPrintMonitor::request(const QString &path) const
{
    auto url = origin;
    url.setPath(path);
    QNetworkRequest request(url);
    request.setTransferTimeout(10000);
    request.setRawHeader("Accept", "application/json");
    request.setRawHeader("X-Api-Key", apiKey);
    return request;
}

// Passes HTTP 409 through: OctoPrint uses it for a printer that is not connected.
void OctoPrintMonitor::get(const QString &path, std::function<void(int, const QJsonObject &, const QString &)> next)
{
    auto *reply = network.get(request(path));
    connect(reply, &QNetworkReply::finished, this, [reply, next = std::move(next)] {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QString failure;
        if (reply->error() != QNetworkReply::NoError && status != 409)
            failure = QString("OctoPrint request failed (HTTP %1): %2").arg(status).arg(reply->errorString())
                + (status == 403 ? " Check the OctoPrint API key." : "");
        next(status, QJsonDocument::fromJson(reply->readAll()).object(), failure);
    });
}

void OctoPrintMonitor::post(const QString &path, const QJsonObject &body, std::function<void()> done)
{
    auto post = request(path);
    post.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    auto *reply = network.post(post, QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, path, done = std::move(done)] {
        reply->deleteLater();
        if (reply->error() == QNetworkReply::NoError) {
            if (done) done();
            return;
        }
        // OctoPrint explains a rejected command (409 while printing, for example) in the body.
        const auto bytes = reply->readAll();
        auto reason = QJsonDocument::fromJson(bytes).object().value("error").toString();
        if (reason.isEmpty()) reason = QString::fromUtf8(bytes).trimmed().left(200);
        if (reason.isEmpty()) reason = reply->errorString();
        error = QString("OctoPrint rejected %1 (HTTP %2): %3").arg(path)
            .arg(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()).arg(reason);
    });
}

void OctoPrintMonitor::poll()
{
    get("/api/job", [this](int, const QJsonObject &jobReport, const QString &failure) {
        if (!failure.isEmpty()) return fail(failure);
        get("/api/printer", [this, jobReport](int status, const QJsonObject &printerReport, const QString &failure) {
            if (!failure.isEmpty()) return fail(failure);
            job = jobReport;
            // 409: OctoPrint isn't operational, either unconnected or in an error state, which the job
            // report still describes.
            if (status == 409) {
                printer = {};
                const auto state = jobReport.value("state").toString();
                if (!jobReport.value("error").toString().isEmpty())
                    return fail("OctoPrint reports a printer error: " + jobReport.value("error").toString());
                if (state.startsWith("Error") || state.startsWith("Offline after error"))
                    return fail("OctoPrint reports: " + state);
                return fail("OctoPrint is not connected to the printer. Connect it in OctoPrint.");
            }
            printer = printerReport;
            online = true;
            error.clear();
            retries = 0;
            updatedAt = QDateTime::currentMSecsSinceEpoch();
            if (!cameraChosen) chooseCamera();
            poller.start(PollInterval);
        });
    });
}

void OctoPrintMonitor::fail(const QString &message)
{
    online = false;
    error = message;
    reconnect.start(ReconnectDelay);
}

// Settings only say whether there's a webcam to show: frames come from OctoPrint's own snapshot
// route, /downloads/camera/current (1.8+), which takes the API key, works for webcam plugins with
// no snapshot URL, and handles 1.11's snapshot authentication. Settings' webcam object is empty
// without the WEBCAM permission.
void OctoPrintMonitor::chooseCamera()
{
    get("/api/settings", [this](int, const QJsonObject &settings, const QString &failure) {
        if (cameraChosen) return;
        if (!failure.isEmpty()) {
            cameraError = failure; // Asked again after the next poll.
            return;
        }
        cameraChosen = true;
        const auto webcam = settings.value("webcam").toObject();
        if (webcam.isEmpty()) {
            cameraError = "OctoPrint's API key lacks the webcam permission.";
            return;
        }
        if (!webcam.value("webcamEnabled").toBool(true)) {
            cameraError = "The webcam is disabled in OctoPrint.";
            return;
        }
        // 1.9+ lists webcams; 1.8 has only the one snapshotUrl.
        bool canSnapshot = !webcam.value("snapshotUrl").toString().isEmpty();
        for (const auto &value : webcam.value("webcams").toArray())
            canSnapshot = canSnapshot || value.toObject().value("canSnapshot").toBool();
        if (!canSnapshot) {
            cameraError = "OctoPrint has no webcam that takes snapshots (Settings > Webcam & Timelapse).";
            return;
        }
        cameraAvailable = true;
        snapshot();
    });
}

void OctoPrintMonitor::snapshot()
{
    auto camera = request("/downloads/camera/current");
    camera.setTransferTimeout(5000);
    auto *reply = network.get(camera);
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        const auto bytes = reply->readAll();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        cameraConnected = reply->error() == QNetworkReply::NoError && !bytes.isEmpty();
        if (cameraConnected) {
            frame = bytes;
            frameAt = QDateTime::currentMSecsSinceEpoch();
            cameraError.clear();
        } else if (status == 404) {
            cameraError = "OctoPrint has no webcam that takes snapshots.";
        } else if (status == 403) {
            cameraError = "OctoPrint's API key lacks the webcam permission.";
        } else {
            cameraError = "OctoPrint's webcam snapshot failed: " + reply->errorString();
        }
        QTimer::singleShot(cameraConnected ? SnapshotInterval : ReconnectDelay, this, &OctoPrintMonitor::snapshot);
    });
}

// Maps OctoPrint's state flags, or its state text when the printer is not connected, to the
// contract's Bambu names. A finished job stays FINISH until another file is selected, as on Bambu.
QString OctoPrintMonitor::state() const
{
    const auto printerState = printer.value("state").toObject();
    const auto flags = printerState.value("flags").toObject();
    const auto text = printerState.value("text").toString(job.value("state").toString());
    const auto flag = [&flags](const char *name) { return flags.value(name).toBool(); };
    if (flag("error") || text.startsWith("Error") || text.startsWith("Offline after error")) return "FAILED";
    if (flag("cancelling") || text.startsWith("Cancelling")) return "FAILED";
    if (flag("paused") || text.startsWith("Paused")) return "PAUSE";
    if (text.startsWith("Starting")) return "PREPARE";
    if (flag("printing") || flag("pausing") || flag("finishing") || text.startsWith("Printing")
        || text.startsWith("Pausing") || text.startsWith("Finishing"))
        return "RUNNING";
    if (flag("operational") || text.startsWith("Operational"))
        return job.value("progress").toObject().value("completion").toDouble() >= 100 ? "FINISH" : "IDLE";
    return {};
}

void OctoPrintMonitor::control(const QJsonObject &command)
{
    if (!online || !updatedAt) throw std::runtime_error("The printer is not connected yet.");
    const auto action = command.value("action").toString();
    const auto current = state();
    if (action == "pause" || action == "resume") {
        post("/api/job", {{"command", "pause"}, {"action", action}});
    } else if (action == "stop") {
        post("/api/job", {{"command", "cancel"}});
    } else if (action == "speed") {
        const auto level = command.value("level");
        if (!level.isDouble() || level.toDouble() != level.toInt() || level.toInt() < 1 || level.toInt() > 4)
            throw std::runtime_error("speed needs a level from 1 (silent) to 4 (ludicrous).");
        if (current != "RUNNING" && current != "PAUSE" && current != "PREPARE")
            throw std::runtime_error("The printer is not printing.");
        const int factors[] = {50, 100, 124, 166};
        const int chosen = level.toInt();
        post("/api/printer/printhead", {{"command", "feedrate"}, {"factor", factors[chosen - 1]}},
            [this, chosen] { speedLevel = chosen; });
    } else if (action == "home" || action == "move") {
        // Jogging during a print would ruin it; while paused the firmware restores the position.
        if (current == "RUNNING" || current == "PREPARE")
            throw std::runtime_error("The printer is printing. Pause or stop the print before moving it.");
        if (action == "home") {
            post("/api/printer/printhead", {{"command", "home"}, {"axes", QJsonArray{"x", "y", "z"}}});
            return;
        }
        const auto axis = command.value("axis").toString();
        const auto distance = command.value("distance").toDouble();
        const double limit = axis == "e" ? 50 : 100;
        if (!QStringList{"x", "y", "z", "e"}.contains(axis) || !command.value("distance").isDouble()
            || distance == 0 || std::abs(distance) > limit)
            throw std::runtime_error(QString("move needs an axis (x, y, z, or e) and a nonzero distance "
                "up to %1 mm.").arg(limit).toStdString());
        if (axis == "e") post("/api/printer/tool", {{"command", "extrude"}, {"amount", distance}});
        else post("/api/printer/printhead", {{"command", "jog"}, {axis, distance}, {"absolute", false}});
    } else {
        throw std::runtime_error("action must be pause, resume, stop, home, move, or speed.");
    }
}

QJsonObject OctoPrintMonitor::status() const
{
    const auto connected = online && updatedAt;
    const auto file = job.value("job").toObject().value("file").toObject();
    const auto progress = job.value("progress").toObject();
    const auto timeLeft = progress.value("printTimeLeft");
    const auto temperature = printer.value("temperature").toObject();
    const auto heater = [&temperature](const char *name, const char *field) {
        return orNull(temperature.value(name).toObject().value(field));
    };
    auto printError = printer.value("state").toObject().value("error").toString();
    if (printError.isEmpty()) printError = job.value("error").toString();
    const auto current = state();
    return {
        {"connected", bool(connected)},
        // Waiting to poll again, or polling, after a failed poll; attempt counts the polls since
        // the printer last reported.
        {"retrying", !connected && (retries > 0 || reconnect.isActive())},
        {"attempt", retries},
        {"error", error.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(error)},
        {"updated_at", updatedAt ? QJsonValue(updatedAt) : QJsonValue(QJsonValue::Null)},
        {"state", current.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(current)},
        {"job", QJsonObject{{"name", orNull(file.contains("display") ? file.value("display") : file.value("name"))},
            {"file", orNull(file.contains("path") ? file.value("path") : file.value("name"))},
            {"progress", orNull(progress.value("completion"))},
            {"remaining_minutes", timeLeft.isDouble() ? QJsonValue(std::round(timeLeft.toDouble() / 60))
                : QJsonValue(QJsonValue::Null)},
            {"layer", QJsonValue::Null}, {"total_layers", QJsonValue::Null}, {"stage", QJsonValue::Null},
            {"speed_level", speedLevel}}},
        {"temperatures", QJsonObject{{"bed", heater("bed", "actual")}, {"bed_target", heater("bed", "target")},
            {"nozzle", heater("tool0", "actual")}, {"nozzle_target", heater("tool0", "target")},
            {"chamber", heater("chamber", "actual")}}},
        {"fans", QJsonObject{}},
        {"errors", QJsonObject{{"print_error", printError.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(printError)},
            {"hms", QJsonValue::Null}}},
        {"filaments", QJsonArray{}},
        {"camera", QJsonObject{{"connected", cameraConnected},
            {"image", frame.isEmpty() ? QJsonValue(QJsonValue::Null)
                : QJsonValue(QString("data:image/jpeg;base64,") + QString::fromLatin1(frame.toBase64()))},
            {"captured_at", frame.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(frameAt)},
            {"error", cameraError.isEmpty() || cameraConnected ? QJsonValue(QJsonValue::Null) : QJsonValue(cameraError)}}},
        {"capabilities", QJsonObject{{"move", true}, {"speed", true}, {"camera", cameraAvailable}, {"z", "head"}}},
        {"report", QJsonObject{{"job", job}, {"printer", printer}}},
    };
}
