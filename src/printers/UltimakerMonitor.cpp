#include "printers/UltimakerMonitor.h"
#include "printers/PrinterSendJob.h"

#include <QAuthenticator>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>

#include <stdexcept>
#include <utility>

constexpr int PollInterval = 2000;
constexpr int ReconnectDelay = 5000;

static QJsonValue orNull(const QJsonValue &value)
{
    return value.isUndefined() ? QJsonValue(QJsonValue::Null) : value;
}

UltimakerMonitor::UltimakerMonitor(const QJsonObject &connection, std::shared_ptr<const UltimakerCredentials> approved)
    : approved(std::move(approved))
{
    origin = PrinterSendJob::connectionUrl(connection, "http", 80);
    configured = {connection.value("auth_id").toString().trimmed(), connection.value("auth_key").toString().trimmed()};
    // Write requests use HTTP Digest with the approved id and key.
    connect(&network, &QNetworkAccessManager::authenticationRequired, this, [this](QNetworkReply *reply, QAuthenticator *auth) {
        if (reply->property("digestAttempted").toBool()) return;
        reply->setProperty("digestAttempted", true);
        const auto current = credentials();
        auth->setUser(current.id);
        auth->setPassword(current.key);
    });
    nextPoll.setSingleShot(true);
    connect(&nextPoll, &QTimer::timeout, this, &UltimakerMonitor::poll);
    reconnect.setSingleShot(true);
    connect(&reconnect, &QTimer::timeout, this, [this] {
        ++retries;
        poll();
    });
    snapshot.setSingleShot(true);
    connect(&snapshot, &QTimer::timeout, this, &UltimakerMonitor::fetchSnapshot);
}

UltimakerMonitor::~UltimakerMonitor()
{
    // Replies still in flight are aborted when network is destroyed; their handlers must not run.
    for (auto *reply : network.findChildren<QNetworkReply *>()) reply->disconnect(this);
}

void UltimakerMonitor::start()
{
    poll();
    fetchSnapshot();
}

// Like the sender: credentials a send approved win over the connection's.
UltimakerCredentials UltimakerMonitor::credentials() const
{
    return approved->id.isEmpty() ? configured : *approved;
}

QNetworkRequest UltimakerMonitor::request(const QString &path) const
{
    auto url = origin;
    url.setPath(path);
    QNetworkRequest request(url);
    request.setTransferTimeout(10000);
    return request;
}

// 404 passes through: print_job answers it when there is no job.
void UltimakerMonitor::get(const QString &path, std::function<void(int, const QByteArray &)> handle)
{
    auto *reply = network.get(request(path));
    connect(reply, &QNetworkReply::finished, this, [this, reply, handle = std::move(handle)] {
        reply->deleteLater();
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (reply->error() != QNetworkReply::NoError && code != 404) {
            fail(QString("UltiMaker request failed (HTTP %1): %2").arg(code).arg(reply->errorString()));
            return;
        }
        handle(code, reply->readAll());
    });
}

void UltimakerMonitor::poll()
{
    get("/api/v1/printer", [this](int code, const QByteArray &body) {
        const auto printerStatus = QJsonDocument::fromJson(body).object();
        if (code != 200 || !printerStatus.contains("status")) {
            fail("UltiMaker returned an invalid printer status.");
            return;
        }
        get("/api/v1/print_job", [this, printerStatus](int code, const QByteArray &body) {
            received(printerStatus, code == 200 ? QJsonDocument::fromJson(body).object() : QJsonObject());
        });
    });
}

void UltimakerMonitor::received(const QJsonObject &printerStatus, const QJsonObject &printJob)
{
    printer = printerStatus;
    job = printJob;
    online = true;
    error.clear();
    retries = 0;
    updatedAt = QDateTime::currentMSecsSinceEpoch();
    nextPoll.start(PollInterval);
}

void UltimakerMonitor::fail(const QString &message)
{
    online = false;
    error = message;
    reconnect.start(ReconnectDelay);
}

// The API redirects to the camera's JPEG snapshot on port 8080, which QNetworkAccessManager follows.
void UltimakerMonitor::fetchSnapshot()
{
    auto *reply = network.get(request("/api/v1/camera/0/snapshot"));
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto image = reply->readAll();
        cameraConnected = reply->error() == QNetworkReply::NoError && code == 200 && image.startsWith("\xFF\xD8");
        if (cameraConnected) {
            frame = image;
            frameAt = QDateTime::currentMSecsSinceEpoch();
        } else {
            cameraError = code == 404 ? QString("UltiMaker has no camera.")
                : QString("UltiMaker camera snapshot failed (HTTP %1): %2").arg(code).arg(reply->errorString());
        }
        snapshot.start(cameraConnected ? PollInterval : ReconnectDelay);
    });
}

void UltimakerMonitor::control(const QJsonObject &command)
{
    if (!online) throw std::runtime_error("The printer is not connected yet.");
    const auto action = command.value("action").toString();
    if (action == "home" || action == "move")
        throw std::runtime_error("The UltiMaker API has no command for moving the printer.");
    if (action == "speed") throw std::runtime_error("The UltiMaker API cannot set the print speed.");
    if (action != "pause" && action != "resume" && action != "stop")
        throw std::runtime_error("action must be pause, resume, or stop.");
    if (job.isEmpty()) throw std::runtime_error("The printer has no print job.");
    if (credentials().id.isEmpty())
        throw std::runtime_error("UltiMaker control needs auth_id and auth_key. Send a print from Forward once "
            "to approve it on the printer's touchscreen, or add them to the connection.");
    const QString target = action == "pause" ? "pause" : action == "resume" ? "print" : "abort";
    auto put = request("/api/v1/print_job/state");
    put.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    auto *reply = network.put(put, QJsonDocument(QJsonObject{{"target", target}}).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, action] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError)
            error = QString("UltiMaker rejected %1 (HTTP %2): %3").arg(action)
                .arg(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()).arg(reply->errorString());
    });
}

// UltiMaker's print_job.state, or the printer status without a job, to Bambu's gcode_state names.
static QJsonValue mapState(const QString &printerStatus, const QJsonObject &job)
{
    const auto state = job.value("state").toString();
    if (state == "pre_print") return "PREPARE";
    if (state == "printing" || state == "resuming" || state == "post_print") return "RUNNING";
    if (state == "pausing" || state == "paused" || state == "wait_user_action") return "PAUSE";
    // The print is over and waits for the build plate to be cleared.
    // result is "Finished", "Aborted", or "Failed".
    if (state == "wait_cleanup") return job.value("result").toString() == "Finished" ? "FINISH" : "FAILED";
    if (printerStatus == "printing") return "RUNNING";
    if (printerStatus == "error") return "FAILED";
    if (printerStatus == "idle" || printerStatus == "maintenance" || printerStatus == "booting"
        || printerStatus == "waiting_for_peripherals") return "IDLE";
    return QJsonValue::Null;
}

QJsonObject UltimakerMonitor::status() const
{
    const QJsonValue null(QJsonValue::Null);
    const auto printerStatus = printer.value("status").toString();
    const auto bed = printer.value("bed").toObject().value("temperature").toObject();
    const auto head = printer.value("heads").toArray().at(0).toObject();
    const auto extruders = head.value("extruders").toArray();
    const auto nozzle = extruders.at(0).toObject().value("hotend").toObject().value("temperature").toObject();

    // The printer reports each loaded material only by GUID, which is not a Mirdain material id.
    // Firmware names the key "guid" (what Cura reads) or "GUID" (the API spec).
    QJsonArray loaded;
    for (int i = 0; i < extruders.size(); ++i)
        if (const auto material = extruders.at(i).toObject().value("active_material").toObject();
            !material.value("guid").toString().isEmpty() || !material.value("GUID").toString().isEmpty())
            loaded.append(QJsonObject{{"slot_id", QString::number(i)}, {"material_id", null}, {"color", null}, {"extruder", i}});
    QJsonArray filaments;
    if (!loaded.isEmpty()) filaments.append(QJsonObject{{"id", null}, {"ams_type", null}, {"filaments", loaded}});

    const auto progress = job.value("progress");
    const auto elapsed = job.value("time_elapsed").toDouble();
    const auto total = job.value("time_total").toDouble();

    return {
        {"connected", online},
        {"retrying", !online && (retries > 0 || reconnect.isActive())},
        {"attempt", retries},
        {"error", error.isEmpty() ? null : QJsonValue(error)},
        {"updated_at", updatedAt ? QJsonValue(updatedAt) : null},
        {"state", updatedAt ? mapState(printerStatus, job) : null},
        {"job", QJsonObject{{"name", orNull(job.value("name"))}, {"file", null},
            {"progress", progress.isDouble() ? QJsonValue(progress.toDouble() * 100) : null},
            {"remaining_minutes", total > 0 ? QJsonValue(qRound(qMax(0.0, total - elapsed) / 60)) : null},
            {"layer", null}, {"total_layers", null}, {"stage", null}, {"speed_level", null}}},
        {"temperatures", QJsonObject{{"bed", orNull(bed.value("current"))}, {"bed_target", orNull(bed.value("target"))},
            {"nozzle", orNull(nozzle.value("current"))}, {"nozzle_target", orNull(nozzle.value("target"))},
            {"chamber", null}}},
        {"fans", QJsonObject{{"head", orNull(head.value("fan"))}}},
        {"errors", QJsonObject{{"print_error", printerStatus == "error"
            ? QJsonValue("The UltiMaker reports an error. Check its touchscreen.") : null}, {"hms", null}}},
        {"filaments", filaments},
        {"camera", QJsonObject{{"connected", cameraConnected},
            {"image", frame.isEmpty() ? null
                : QJsonValue(QString("data:image/jpeg;base64,") + QString::fromLatin1(frame.toBase64()))},
            {"captured_at", frameAt ? QJsonValue(frameAt) : null},
            {"error", cameraConnected || cameraError.isEmpty() ? null : QJsonValue(cameraError)}}},
        {"capabilities", QJsonObject{{"move", false}, {"speed", false}, {"camera", !frame.isEmpty()}, {"z", "bed"}}},
        {"report", QJsonObject{{"printer", printer}, {"print_job", job.isEmpty() ? null : QJsonValue(job)}}},
    };
}
