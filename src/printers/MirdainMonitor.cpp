#include "printers/MirdainMonitor.h"
#include "printers/PrinterSendJob.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QNetworkRequest>

#include <stdexcept>

constexpr int PollInterval = 2000;
constexpr int ReconnectDelay = 5000;

MirdainMonitor::MirdainMonitor(const QJsonObject &connection)
{
    origin = PrinterSendJob::connectionUrl(connection, "http", 8780);
    poller.setSingleShot(true);
    connect(&poller, &QTimer::timeout, this, &MirdainMonitor::poll);
}

// Replies still in flight finish while the manager is destroyed, after this object's members are gone.
MirdainMonitor::~MirdainMonitor()
{
    for (auto *reply : network.findChildren<QNetworkReply *>()) reply->disconnect(this);
}

void MirdainMonitor::start()
{
    poll();
}

void MirdainMonitor::poll()
{
    auto url = origin;
    url.setPath("/status");
    QNetworkRequest request(url);
    request.setTransferTimeout(10000);
    auto *reply = network.get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            online = false;
            ++retries;
            error = "Mirdain Link Client request failed: " + reply->errorString();
            poller.start(ReconnectDelay);
            return;
        }
        report = QJsonDocument::fromJson(reply->readAll()).object();
        // The client answers while its printer's serial port is down; that's a printer that isn't connected.
        online = report.value("connected").toBool();
        // A print's own failure goes to errors.print_error; error is only for reaching the printer.
        error = online ? QString() : report.value("error").toString();
        retries = online ? 0 : retries + 1;
        if (online) updatedAt = QDateTime::currentMSecsSinceEpoch();
        poller.start(online ? PollInterval : ReconnectDelay);
    });
}

void MirdainMonitor::control(const QJsonObject &command)
{
    if (!online) throw std::runtime_error("The printer is not connected yet.");
    const auto action = command.value("action").toString();
    if (action != "pause" && action != "resume" && action != "stop")
        throw std::runtime_error("action must be pause, resume, or stop.");
    auto url = origin;
    url.setPath("/control");
    QNetworkRequest request(url);
    request.setTransferTimeout(10000);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    auto *reply = network.post(request, QJsonDocument(QJsonObject{{"action", action}}).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, action] {
        reply->deleteLater();
        if (reply->error() == QNetworkReply::NoError) return;
        auto reason = QJsonDocument::fromJson(reply->readAll()).object().value("error").toString();
        error = QString("Mirdain Link Client rejected %1: %2").arg(action, reason.isEmpty() ? reply->errorString() : reason);
    });
}

QJsonObject MirdainMonitor::status() const
{
    const auto connected = online && updatedAt;
    const auto job = report.value("job").toObject();
    const auto temperatures = report.value("temperatures").toObject();
    const auto state = report.value("state").toString();
    const auto null = QJsonValue(QJsonValue::Null);
    return {
        {"connected", bool(connected)},
        {"retrying", !connected && retries > 0},
        {"attempt", retries},
        {"error", error.isEmpty() ? null : QJsonValue(error)},
        {"updated_at", updatedAt ? QJsonValue(updatedAt) : null},
        {"state", state.isEmpty() || !connected ? null : QJsonValue(state)},
        {"job", QJsonObject{{"name", job.value("file")}, {"file", job.value("file")},
            {"progress", job.value("progress")}, {"remaining_minutes", null},
            {"layer", job.value("layer")}, {"total_layers", job.value("total_layers")},
            {"stage", null}, {"speed_level", null}}},
        {"temperatures", QJsonObject{{"bed", temperatures.value("bed")}, {"bed_target", temperatures.value("bed_target")},
            {"nozzle", temperatures.value("nozzle")}, {"nozzle_target", temperatures.value("nozzle_target")},
            {"chamber", null}}},
        {"fans", QJsonObject{}},
        {"errors", QJsonObject{{"print_error", state == "FAILED" ? report.value("error") : null}, {"hms", null}}},
        {"filaments", QJsonArray{}},
        {"camera", QJsonObject{{"connected", false}, {"image", null}, {"captured_at", null}, {"error", null}}},
        {"capabilities", QJsonObject{{"move", false}, {"speed", false}, {"camera", false}, {"z", "head"}}},
        {"report", report},
    };
}
