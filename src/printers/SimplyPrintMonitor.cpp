#include "printers/SimplyPrintMonitor.h"
#include "printers/PrinterSendJob.h"

#include <QDateTime>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QRegularExpression>

#include <cmath>
#include <stdexcept>

// After a failed poll, or while SimplyPrint reports the printer offline, wait this long.
constexpr int ReconnectDelay = 5000;
constexpr int PollInterval = 3000;

SimplyPrintMonitor::SimplyPrintMonitor(const QJsonObject &connection)
{
    // Same connection fields as SimplyPrintSendJob: host is SimplyPrint's API host.
    api = PrinterSendJob::connectionUrl(connection, "https", 443);
    const auto company = connection.value("company_id").toVariant().toString().trimmed();
    printerId = connection.value("printer_id").toVariant().toString().trimmed();
    apiKey = connection.value("api_key").toString().trimmed().toUtf8();
    const QRegularExpression digits("^\\d+$");
    if (!digits.match(company).hasMatch() || !digits.match(printerId).hasMatch() || apiKey.isEmpty())
        throw std::runtime_error("SimplyPrint requires a numeric company_id and printer_id, and an api_key.");
    api.setPath("/" + company + "/");
    poll.setSingleShot(true);
    connect(&poll, &QTimer::timeout, this, [this] {
        if (failing) ++retries;
        fetch();
    });
}

SimplyPrintMonitor::~SimplyPrintMonitor()
{
    // Replies still in flight are aborted when network is destroyed; their handlers must not run.
    for (auto *reply : network.findChildren<QNetworkReply *>()) reply->disconnect(this);
}

void SimplyPrintMonitor::start()
{
    fetch();
}

QNetworkRequest SimplyPrintMonitor::request(const QString &path) const
{
    auto url = api;
    url.setPath(api.path() + path);
    url.setQuery("pid=" + printerId);
    QNetworkRequest request(url);
    request.setTransferTimeout(15000);
    request.setRawHeader("X-API-KEY", apiKey);
    request.setRawHeader("Accept", "application/json");
    return request;
}

void SimplyPrintMonitor::fetch()
{
    auto *reply = network.get(request("printers/Get"));
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto body = QJsonDocument::fromJson(reply->readAll()).object();
        if (reply->error() != QNetworkReply::NoError || !body.value("status").toBool()) {
            const auto message = body.value("message").toString();
            error = QString("SimplyPrint printer status failed (HTTP %1): %2").arg(code)
                .arg(message.isEmpty() ? reply->errorString() : message);
            failing = true;
            // Over the printers/Get budget SimplyPrint refuses every request until Retry-After passes.
            const int wait = code == 429 ? reply->rawHeader("Retry-After").toInt() * 1000 : 0;
            poll.start(std::max(ReconnectDelay, wait));
            return;
        }
        row = body.value("data").toObject();
        if (!row.value("printer").toObject().value("online").toBool()) {
            error = "SimplyPrint reports the printer is offline.";
            failing = true;
            poll.start(ReconnectDelay);
            return;
        }
        failing = false;
        retries = 0;
        error.clear();
        updatedAt = QDateTime::currentMSecsSinceEpoch();
        poll.start(PollInterval);
    });
}

// SimplyPrint's printer.state values mapped to the contract's; offline, in_maintenance, and
// unknown have none.
QString SimplyPrintMonitor::state() const
{
    const auto printer = row.value("printer").toObject();
    const auto state = printer.value("state").toString();
    if (state == "operational") return printer.value("awaitingBedClear").toBool() ? "FINISH" : "IDLE";
    if (state == "printing" || state == "resuming" || state == "cancelling") return "RUNNING";
    if (state == "paused" || state == "pausing") return "PAUSE";
    if (state == "downloading") return "PREPARE";
    if (state == "error") return "FAILED";
    return {};
}

void SimplyPrintMonitor::control(const QJsonObject &command)
{
    if (failing || !updatedAt) throw std::runtime_error("The printer is not connected yet.");
    const auto action = command.value("action").toString();
    QString path;
    QJsonObject body;
    if (action == "pause") path = "printers/actions/Pause";
    else if (action == "resume") path = "printers/actions/Resume";
    else if (action == "stop") path = "printers/actions/Cancel";
    else if (action == "home" || action == "move") {
        // SendGcode only takes operational printers, so a paused print can't be jogged either.
        if (row.value("printer").toObject().value("state").toString() != "operational")
            throw std::runtime_error("SimplyPrint only sends moves to an idle printer. Stop the print before moving it.");
        QJsonArray gcode{"G28"};
        if (action == "move") {
            const auto axis = command.value("axis").toString();
            const auto distance = command.value("distance").toDouble();
            const double limit = axis == "e" ? 50 : 100;
            if (!QStringList{"x", "y", "z", "e"}.contains(axis) || !command.value("distance").isDouble()
                || distance == 0 || std::abs(distance) > limit)
                throw std::runtime_error(QString("move needs an axis (x, y, z, or e) and a nonzero distance "
                    "up to %1 mm.").arg(limit).toStdString());
            const auto step = QString::number(distance, 'f', 2);
            gcode = axis == "e" ? QJsonArray{"M83", "G1 E" + step + " F300"}
                : QJsonArray{"G91", "G1 " + axis.toUpper() + step + (axis == "z" ? " F600" : " F3000"), "G90"};
        }
        path = "printers/actions/SendGcode";
        body.insert("gcode", gcode);
    } else if (action == "speed") {
        // SendGcode refuses printing printers, so there is no way to send M220 during a print.
        throw std::runtime_error("SimplyPrint cannot change the print speed.");
    } else {
        throw std::runtime_error("action must be pause, resume, stop, home, or move.");
    }
    auto post = request(path);
    post.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    auto *reply = network.post(post, QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, action] {
        reply->deleteLater();
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto result = QJsonDocument::fromJson(reply->readAll()).object();
        if (reply->error() != QNetworkReply::NoError || !result.value("status").toBool()) {
            const auto message = result.value("message").toString();
            error = QString("SimplyPrint %1 failed (HTTP %2): %3").arg(action).arg(code)
                .arg(message.isEmpty() ? reply->errorString() : message);
        }
    });
}

QJsonObject SimplyPrintMonitor::status() const
{
    const auto printer = row.value("printer").toObject();
    const auto job = row.value("job").toObject();
    const auto temps = printer.value("temps").toObject();
    const auto current = temps.value("current").toObject();
    const auto target = temps.value("target").toObject();
    const int tool = printer.value("activeExtruder").toInt();
    const auto connected = !failing && updatedAt;
    const auto state = this->state();
    const auto file = job.value("file").toString();
    const auto timeLeft = job.value("time");
    const auto null = QJsonValue(QJsonValue::Null);
    // A field SimplyPrint leaves out is null, not missing.
    const auto value = [](const QJsonValue &value) { return value.isUndefined() ? QJsonValue(QJsonValue::Null) : value; };
    return {
        {"connected", bool(connected)},
        {"retrying", failing},
        {"attempt", retries},
        {"error", error.isEmpty() ? null : QJsonValue(error)},
        {"updated_at", updatedAt ? QJsonValue(updatedAt) : null},
        {"state", state.isEmpty() ? null : QJsonValue(state)},
        // job.time is the seconds left while printing.
        {"job", QJsonObject{{"name", file.isEmpty() ? null : QJsonValue(QFileInfo(file).completeBaseName())},
            {"file", file.isEmpty() ? null : QJsonValue(file)}, {"progress", value(job.value("percentage"))},
            {"remaining_minutes", timeLeft.isDouble() ? QJsonValue(qRound(timeLeft.toDouble() / 60)) : null},
            {"layer", value(job.value("layer"))}, {"total_layers", null}, {"stage", null}, {"speed_level", null}}},
        {"temperatures", QJsonObject{{"bed", value(current.value("bed"))}, {"bed_target", value(target.value("bed"))},
            {"nozzle", value(current.value("tool").toArray().at(tool))}, {"nozzle_target", value(target.value("tool").toArray().at(tool))},
            {"chamber", null}}},
        {"fans", QJsonObject{}},
        {"errors", QJsonObject{{"print_error", state == "FAILED" ? QJsonValue("SimplyPrint reports a printer error.") : null},
            {"hms", null}}},
        {"filaments", QJsonArray{}},
        // GetCameraSnapshot only returns pictures taken for print notifications, not a live frame.
        {"camera", QJsonObject{{"connected", false}, {"image", null}, {"captured_at", null},
            {"error", "SimplyPrint's API has no live camera snapshot."}}},
        {"capabilities", QJsonObject{{"move", true}, {"speed", false}, {"camera", false}, {"z", "head"}}},
        {"report", row},
    };
}
