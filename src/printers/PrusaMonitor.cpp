#include "printers/PrusaMonitor.h"
#include "printers/PrinterSendJob.h"
#ifdef FORWARD_RTSP
#include "printers/RtspCamera.h"
#endif

#include <QAuthenticator>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>

#include <cmath>
#include <stdexcept>
#include <utility>

constexpr int PollInterval = 2000;
constexpr int ReconnectDelay = 5000;

static QJsonValue orNull(const QJsonValue &value)
{
    return value.isUndefined() ? QJsonValue(QJsonValue::Null) : value;
}

PrusaMonitor::PrusaMonitor(const QJsonObject &connection)
{
    origin = PrinterSendJob::connectionUrl(connection, "http", 80);
    apiKey = connection.value("api_key").toString().trimmed().toUtf8();
    const auto password = connection.value("password").toString();
    if (apiKey.isEmpty() && password.isEmpty())
        throw std::runtime_error("PrusaLink requires api_key or a Digest password (username defaults to maker).");
    if (apiKey.isEmpty()) {
        connect(&network, &QNetworkAccessManager::authenticationRequired, this,
            [username = connection.value("username").toString("maker"), password](QNetworkReply *reply, QAuthenticator *auth) {
                if (reply->property("digestAttempted").toBool()) return;
                reply->setProperty("digestAttempted", true);
                auth->setUser(username);
                auth->setPassword(password);
            });
    }
    nextPoll.setSingleShot(true);
    connect(&nextPoll, &QTimer::timeout, this, &PrusaMonitor::poll);
    reconnect.setSingleShot(true);
    connect(&reconnect, &QTimer::timeout, this, [this] {
        ++retries;
        poll();
    });
    snapshot.setSingleShot(true);
    connect(&snapshot, &QTimer::timeout, this, &PrusaMonitor::fetchSnapshot);
    // A bare address is a Buddy3D, whose local stream is rtsp://<address>/live; a full URL is any RTSP camera.
    const auto cameraAddress = connection.value("camera_ip").toString().trimmed();
    if (cameraAddress.startsWith("rtsp://") || cameraAddress.startsWith("rtsps://")) {
        cameraUrl = QUrl(cameraAddress);
        cameraName = "camera";
    } else if (!cameraAddress.isEmpty()) {
        cameraUrl = QUrl("rtsp://" + cameraAddress + "/live");
        cameraName = "Buddy3D camera";
    }
}

PrusaMonitor::~PrusaMonitor()
{
    // Replies still in flight are aborted when network is destroyed; their handlers must not run.
    for (auto *reply : network.findChildren<QNetworkReply *>()) reply->disconnect(this);
}

void PrusaMonitor::start()
{
    poll();
    if (cameraUrl.isEmpty()) fetchSnapshot();
    else connectCamera();
}

QNetworkRequest PrusaMonitor::request(const QString &path) const
{
    auto url = origin;
    url.setPath(path);
    QNetworkRequest request(url);
    request.setTransferTimeout(10000);
    if (!apiKey.isEmpty()) request.setRawHeader("X-Api-Key", apiKey);
    return request;
}

void PrusaMonitor::get(const QString &path, std::function<void(const QByteArray &)> handle)
{
    auto *reply = network.get(request(path));
    connect(reply, &QNetworkReply::finished, this, [this, reply, handle = std::move(handle)] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            fail(QString("PrusaLink request failed (HTTP %1): %2")
                .arg(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()).arg(reply->errorString()));
            return;
        }
        handle(reply->readAll());
    });
}

void PrusaMonitor::poll()
{
    get("/api/v1/status", [this](const QByteArray &body) {
        const auto status = QJsonDocument::fromJson(body).object();
        if (!status.value("printer").isObject()) {
            fail("PrusaLink returned an invalid status.");
            return;
        }
        const auto id = status.value("job").toObject().value("id");
        if (id.isUndefined()) job = {};
        // The status has no file name; a job's file never changes, so fetch it once per job.
        if (id.isUndefined() || job.value("id") == id) {
            received(status);
            return;
        }
        get("/api/v1/job", [this, status](const QByteArray &body) {
            job = QJsonDocument::fromJson(body).object(); // 204 (the job just ended) leaves it empty.
            received(status);
        });
    });
}

void PrusaMonitor::received(const QJsonObject &status)
{
    report = status;
    online = true;
    error.clear();
    retries = 0;
    updatedAt = QDateTime::currentMSecsSinceEpoch();
    nextPoll.start(PollInterval);
}

void PrusaMonitor::fail(const QString &message)
{
    online = false;
    error = message;
    reconnect.start(ReconnectDelay);
}

// Snapshots come from the default camera, which only some PrusaLink installs have; the rest
// answer 404 or 204, and are asked again at the reconnect delay.
void PrusaMonitor::fetchSnapshot()
{
    auto *reply = network.get(request("/api/v1/cameras/snap"));
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto image = reply->readAll();
        cameraConnected = reply->error() == QNetworkReply::NoError && code == 200 && !image.isEmpty();
        if (cameraConnected) {
            frame = image;
            frameType = reply->header(QNetworkRequest::ContentTypeHeader).toString();
            if (!frameType.startsWith("image/")) frameType = "image/jpeg";
            frameAt = QDateTime::currentMSecsSinceEpoch();
        } else {
            cameraError = code == 404 ? QString("PrusaLink has no camera.")
                : code == 204 ? QString("PrusaLink's camera has no image yet.")
                : QString("PrusaLink camera snapshot failed (HTTP %1): %2").arg(code).arg(reply->errorString());
        }
        snapshot.start(cameraConnected ? PollInterval : ReconnectDelay);
    });
}

void PrusaMonitor::connectCamera()
{
#ifdef FORWARD_RTSP
    camera = std::make_unique<RtspCamera>(cameraUrl, cameraName,
        "Check the camera's address, and turn on its RTSP stream in the Prusa app.");
    connect(camera.get(), &CameraFeed::failed, this, [this](const QString &message) {
        cameraError = message;
        camera.release()->deleteLater();
        QTimer::singleShot(ReconnectDelay, this, &PrusaMonitor::connectCamera);
    });
    camera->start();
#else
    cameraError = QString("This %1 streams RTSP, which this build of Forward does not read.").arg(cameraName);
#endif
}

void PrusaMonitor::control(const QJsonObject &command)
{
    if (!online) throw std::runtime_error("The printer is not connected yet.");
    const auto action = command.value("action").toString();
    if (action == "home" || action == "move")
        throw std::runtime_error("PrusaLink has no API for moving the printer.");
    if (action == "speed") throw std::runtime_error("PrusaLink cannot set the print speed.");
    if (action != "pause" && action != "resume" && action != "stop")
        throw std::runtime_error("action must be pause, resume, or stop.");
    const auto id = report.value("job").toObject().value("id");
    if (!id.isDouble()) throw std::runtime_error("The printer has no print job.");
    const auto path = "/api/v1/job/" + QString::number(id.toInteger());
    auto *reply = action == "stop" ? network.deleteResource(request(path))
        : network.put(request(path + "/" + action), QByteArray());
    connect(reply, &QNetworkReply::finished, this, [this, reply, action] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError)
            error = QString("PrusaLink rejected %1 (HTTP %2): %3").arg(action)
                .arg(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()).arg(reply->errorString());
    });
}

// PrusaLink printer.state to Bambu's gcode_state names.
static QJsonValue mapState(const QString &state, bool hasJob)
{
    if (state == "IDLE" || state == "READY") return "IDLE";
    if (state == "BUSY") return hasJob ? "PREPARE" : "IDLE";
    if (state == "PRINTING") return "RUNNING";
    // ATTENTION waits for the user mid-print, e.g. after a filament runout.
    if (state == "PAUSED" || state == "ATTENTION") return "PAUSE";
    if (state == "FINISHED") return "FINISH";
    if (state == "STOPPED" || state == "ERROR") return "FAILED";
    return QJsonValue::Null;
}

QJsonObject PrusaMonitor::status() const
{
    const QJsonValue null(QJsonValue::Null);
    const auto printer = report.value("printer").toObject();
    const auto current = report.value("job").toObject();
    const auto file = job.value("file").toObject();
    const auto state = printer.value("state").toString();

    // The nearest of the contract's feed-rate levels to PrusaLink's speed percentage.
    QJsonValue speedLevel = null;
    if (printer.value("speed").isDouble()) {
        const double levels[] = {50, 100, 124, 166};
        int nearest = 0;
        for (int i = 1; i < 4; ++i)
            if (std::abs(levels[i] - printer.value("speed").toDouble())
                < std::abs(levels[nearest] - printer.value("speed").toDouble())) nearest = i;
        speedLevel = nearest + 1;
    }
    const auto remaining = current.value("time_remaining");
    const auto problem = printer.value("status_printer").toObject();
    QJsonValue printError = null;
    // The RTSP camera's latest JPEG, or PrusaLink's last snapshot.
    const auto image = camera ? camera->frame() : frame;
    const auto imageType = camera ? QString("image/jpeg") : frameType;
    const qint64 imageAt = camera ? camera->frameAt() : frameAt;
    const bool imageConnected = camera ? camera->connected() : cameraConnected;
    if (problem.value("ok") == false && problem.contains("message")) printError = problem.value("message");
    else if (state == "ERROR" || state == "ATTENTION") printError = state;
    QJsonValue filePath = null;
    if (file.contains("name")) filePath = file.value("path").toString() + "/" + file.value("name").toString();

    return {
        {"connected", online},
        {"retrying", !online && (retries > 0 || reconnect.isActive())},
        {"attempt", retries},
        {"error", error.isEmpty() ? null : QJsonValue(error)},
        {"updated_at", updatedAt ? QJsonValue(updatedAt) : null},
        {"state", updatedAt ? mapState(state, current.contains("id")) : null},
        {"job", QJsonObject{{"name", orNull(file.value(file.contains("display_name") ? "display_name" : "name"))},
            {"file", filePath}, {"progress", orNull(current.value("progress"))},
            {"remaining_minutes", remaining.isDouble() ? QJsonValue(qRound(remaining.toDouble() / 60)) : null},
            {"layer", null}, {"total_layers", null}, {"stage", null}, {"speed_level", speedLevel}}},
        {"temperatures", QJsonObject{{"bed", orNull(printer.value("temp_bed"))},
            {"bed_target", orNull(printer.value("target_bed"))}, {"nozzle", orNull(printer.value("temp_nozzle"))},
            {"nozzle_target", orNull(printer.value("target_nozzle"))}, {"chamber", null}}},
        {"fans", QJsonObject{{"hotend", orNull(printer.value("fan_hotend"))}, {"print", orNull(printer.value("fan_print"))}}},
        {"errors", QJsonObject{{"print_error", printError}, {"hms", null}}},
        {"filaments", QJsonArray()},
        {"camera", QJsonObject{{"connected", imageConnected},
            {"image", image.isEmpty() ? null
                : QJsonValue("data:" + imageType + ";base64," + QString::fromLatin1(image.toBase64()))},
            {"captured_at", imageAt ? QJsonValue(imageAt) : null},
            {"error", imageConnected || cameraError.isEmpty() ? null : QJsonValue(cameraError)}}},
        {"capabilities", QJsonObject{{"move", false}, {"speed", false},
            {"camera", !image.isEmpty() || !cameraUrl.isEmpty()}, {"z", "head"}}},
        {"report", QJsonObject{{"status", report}, {"job", job}}},
    };
}
