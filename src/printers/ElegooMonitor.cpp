#include "printers/ElegooMonitor.h"
#include "printers/PrinterSendJob.h"

#include <QDateTime>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QUuid>

#include <cmath>
#include <stdexcept>

// After a failed or dropped connection, wait this long before connecting again.
constexpr int ReconnectDelay = 5000;
constexpr int HeartbeatInterval = 10000;
// A socket with no message, not even a pong, for this long is dead.
constexpr int HeartbeatTimeout = 30000;
// The camera's frames arrive about 10 a second; without one for this long it isn't connected.
constexpr int FrameTimeout = 10000;
// ELEGOO's own speed presets (silent, balanced, sport, ludicrous); the printer takes up to 160 %.
constexpr int SpeedPercent[] = {50, 100, 130, 160};

// Status messages may carry only part of the status; nested objects such as PrintInfo merge too.
static QJsonObject merge(QJsonObject base, const QJsonObject &delta)
{
    for (auto it = delta.begin(); it != delta.end(); ++it)
        base.insert(it.key(), it->isObject() && base.value(it.key()).isObject()
            ? QJsonValue(merge(base.value(it.key()).toObject(), it->toObject())) : it.value());
    return base;
}

ElegooMonitor::ElegooMonitor(const QJsonObject &connection)
{
    url = PrinterSendJob::connectionUrl(connection, "ws", 3030);
    url.setPath("/websocket");
    reconnect.setSingleShot(true);
    connect(&reconnect, &QTimer::timeout, this, [this] {
        ++retries;
        connectPrinter();
    });
    discoveryTimeout.setSingleShot(true);
    connect(&discoveryTimeout, &QTimer::timeout, this, [this] {
        error = "The printer did not answer SDCP discovery on UDP port 3000.";
        discovery.abort();
        reconnect.start(ReconnectDelay);
    });
    connect(&discovery, &QUdpSocket::connected, this, [this] { discovery.write("M99999"); });
    connect(&discovery, &QUdpSocket::readyRead, this, [this] {
        QByteArray bytes(discovery.pendingDatagramSize(), Qt::Uninitialized);
        discovery.readDatagram(bytes.data(), bytes.size());
        const auto id = QJsonDocument::fromJson(bytes).object().value("Data").toObject().value("MainboardID").toString();
        if (id.isEmpty()) return; // Not a discovery reply; the timeout still applies.
        mainboardId = id;
        discoveryTimeout.stop();
        discovery.abort();
        connectSocket();
    });
    heartbeat.setInterval(HeartbeatInterval);
    connect(&heartbeat, &QTimer::timeout, this, [this] {
        if (QDateTime::currentMSecsSinceEpoch() - lastMessageAt > HeartbeatTimeout) {
            error = "The printer stopped answering.";
            socket->abort();
            return;
        }
        socket->sendTextMessage("ping");
        // An idle printer can stop pushing status for good, so ask for it with each heartbeat.
        sendCommand(0);
    });
}

ElegooMonitor::~ElegooMonitor()
{
    discovery.disconnect(this);
    if (socket) socket->disconnect(this);
    if (video) video->disconnect(this);
}

void ElegooMonitor::start()
{
    connectPrinter();
}

// The MainboardID does not change, so discovery runs only until it is known.
void ElegooMonitor::connectPrinter()
{
    if (!mainboardId.isEmpty()) {
        connectSocket();
        return;
    }
    discovery.abort();
    discoveryTimeout.start(ReconnectDelay);
    discovery.connectToHost(url.host(), 3000);
}

// A new socket for each attempt, so nothing from a dropped one carries over.
void ElegooMonitor::connectSocket()
{
    if (socket) {
        socket->disconnect(this);
        socket.release()->deleteLater();
    }
    socket = std::make_unique<QWebSocket>();
    connect(socket.get(), &QWebSocket::connected, this, [this] {
        lastMessageAt = QDateTime::currentMSecsSinceEpoch();
        heartbeat.start();
        sendCommand(0); // Status refresh: the printer otherwise reports only on change.
        sendCommand(1);
    });
    connect(socket.get(), &QWebSocket::errorOccurred, this, [this] {
        error = "ELEGOO connection failed: " + socket->errorString();
        reconnect.start(ReconnectDelay);
    });
    connect(socket.get(), &QWebSocket::disconnected, this, [this] {
        heartbeat.stop();
        if (error.isEmpty()) error = "ELEGOO disconnected. Reconnecting…";
        reconnect.start(ReconnectDelay);
    });
    connect(socket.get(), &QWebSocket::textMessageReceived, this, &ElegooMonitor::receive);
    socket->open(url);
}

void ElegooMonitor::receive(const QString &text)
{
    lastMessageAt = QDateTime::currentMSecsSinceEpoch();
    if (text == "pong") return;
    // Some firmware puts a number before the JSON.
    auto bytes = text.toUtf8();
    qsizetype start = 0;
    while (start < bytes.size() && bytes[start] >= '0' && bytes[start] <= '9') ++start;
    const auto message = QJsonDocument::fromJson(bytes.mid(start)).object();
    if (message.contains("Status")) {
        report = merge(report, message.value("Status").toObject());
        error.clear();
        retries = 0;
        updatedAt = lastMessageAt;
        if (!videoStarted) {
            videoStarted = true;
            sendCommand(386, {{"Enable", 1}}); // Turns the camera stream on.
            startVideo();
        }
    }
    if (message.contains("Attributes")) attributes = message.value("Attributes").toObject();
    // Print control answers on the response topic; a nonzero Ack is a rejection.
    const auto data = message.value("Data").toObject();
    const int command = data.value("Cmd").toInt();
    const int ack = data.value("Data").toObject().value("Ack").toInt();
    if (((command >= 129 && command <= 131) || command == 403) && ack != 0)
        error = QString("The printer rejected %1 (Ack %2).")
            .arg(command == 129 ? "pause" : command == 130 ? "stop" : command == 131 ? "resume" : "the speed change").arg(ack);
}

// Keeps the latest whole JPEG from the multipart stream; each part is one frame.
void ElegooMonitor::startVideo()
{
    QUrl stream(url);
    stream.setScheme("http");
    stream.setPort(3031);
    stream.setPath("/video");
    video = network.get(QNetworkRequest(stream));
    connect(video, &QNetworkReply::readyRead, this, [this] {
        videoBuffer += video->readAll();
        for (;;) {
            const auto begin = videoBuffer.indexOf("\xFF\xD8");
            const auto end = begin < 0 ? -1 : videoBuffer.indexOf("\xFF\xD9", begin + 2);
            if (end < 0) break;
            frame = videoBuffer.mid(begin, end + 2 - begin);
            frameAt = QDateTime::currentMSecsSinceEpoch();
            cameraError.clear();
            videoBuffer.remove(0, end + 2);
        }
        if (videoBuffer.size() > 4 * 1024 * 1024) videoBuffer.clear(); // Not a JPEG stream.
    });
    connect(video, &QNetworkReply::finished, this, [this] {
        cameraError = "The camera stream ended: " + video->errorString();
        video->deleteLater();
        video = nullptr;
        videoBuffer.clear();
        QTimer::singleShot(ReconnectDelay, this, &ElegooMonitor::startVideo);
    });
}

void ElegooMonitor::sendCommand(int command, const QJsonObject &parameters)
{
    // The same request envelope ElegooSendJob uses.
    const QJsonObject data{{"Cmd", command}, {"Data", parameters},
        {"RequestID", QUuid::createUuid().toString(QUuid::Id128).left(16)},
        {"MainboardID", mainboardId}, {"TimeStamp", QDateTime::currentMSecsSinceEpoch()}, {"From", 1}};
    const QJsonObject message{{"Id", mainboardId}, {"Topic", "sdcp/request/" + mainboardId}, {"Data", data}};
    socket->sendTextMessage(QString::fromUtf8(QJsonDocument(message).toJson(QJsonDocument::Compact)));
}

// CurrentStatus is the machine's activity (0 idle, 1 printing, 2 file transfer, 4 self-check,
// 5 leveling, 6 resonance test, 7 busy, 8 file check, 9 homing, 10 unloading); as ELEGOO's SDK
// does, a file transfer gives way to the second activity. PrintInfo.Status is the print's step,
// which keeps the last print's end (8 stopped, 9 complete, 14 error) once the printer is idle.
QString ElegooMonitor::state() const
{
    if (!updatedAt) return {};
    const auto current = report.value("CurrentStatus");
    const auto flags = current.isArray() ? current.toArray() : QJsonArray{current};
    int machine = flags.at(0).toInt(0);
    if (machine == 2 && flags.size() > 1) machine = flags.at(1).toInt(0);
    const int print = report.value("PrintInfo").toObject().value("Status").toInt(-1);
    if (machine == 1) {
        if (print == 5 || print == 6) return "PAUSE"; // Pausing, paused.
        if (print == 8 || print == 14) return "FAILED"; // Stopped, stopped by an error.
        if (print == 9) return "FINISH";
        // Idle, homing, file check, printer check, leveling, preheating, resonance test. The
        // "… completed" steps (18-22) last the whole print, so they count as running.
        if (print == 0 || print == 1 || print == 10 || print == 11 || print == 15 || print == 16 || print == 17)
            return "PREPARE";
        return "RUNNING";
    }
    if (print == 8 || print == 14) return "FAILED";
    if (print == 9) return "FINISH";
    if (machine >= 4 && machine <= 10) return "PREPARE"; // Self-check, leveling, homing, and the like.
    return "IDLE";
}

void ElegooMonitor::control(const QJsonObject &command)
{
    if (!socket || socket->state() != QAbstractSocket::ConnectedState || !updatedAt)
        throw std::runtime_error("The printer is not connected yet.");
    const auto action = command.value("action").toString();
    if (action == "pause") sendCommand(129);
    else if (action == "stop") sendCommand(130);
    else if (action == "resume") sendCommand(131);
    else if (action == "speed") {
        const auto level = command.value("level");
        if (!level.isDouble() || level.toDouble() != level.toInt() || level.toInt() < 1 || level.toInt() > 4)
            throw std::runtime_error("speed needs a level from 1 (silent) to 4 (ludicrous).");
        const auto state = this->state();
        if (state != "RUNNING" && state != "PAUSE" && state != "PREPARE") throw std::runtime_error("The printer is not printing.");
        sendCommand(403, {{"PrintSpeedPct", SpeedPercent[level.toInt() - 1]}});
    }
    // ELEGOO's motion commands (401, 402) are unconfirmed on these printers, and a wrong command
    // can crash the printer's firmware mid-print.
    else if (action == "home" || action == "move") throw std::runtime_error("This printer can't be moved through Mirdain Forward.");
    else throw std::runtime_error("action must be pause, resume, stop, or speed.");
}

QJsonObject ElegooMonitor::status() const
{
    const auto null = QJsonValue(QJsonValue::Null);
    const auto value = [](const QJsonValue &value) { return value.isUndefined() ? QJsonValue(QJsonValue::Null) : value; };
    const auto connected = socket && socket->state() == QAbstractSocket::ConnectedState && updatedAt;
    const auto info = report.value("PrintInfo").toObject();
    const auto state = this->state();
    const auto file = info.value("Filename").toString();
    // FDM printers give print time in seconds (the resin spec's ms don't apply). Progress is only
    // reported by some printers (Centauri Carbon).
    const auto current = info.value("CurrentTicks").toDouble();
    const auto total = info.value("TotalTicks").toDouble();
    const auto progress = info.contains("Progress") ? info.value("Progress")
        : total > 0 ? QJsonValue(int(current * 100 / total)) : null;
    // The nearest of ELEGOO's speed presets to the print's speed.
    QJsonValue speedLevel = null;
    if (info.contains("PrintSpeedPct")) {
        const auto percent = info.value("PrintSpeedPct").toDouble();
        int nearest = 0;
        for (int i = 1; i < 4; ++i)
            if (std::abs(SpeedPercent[i] - percent) < std::abs(SpeedPercent[nearest] - percent)) nearest = i;
        speedLevel = nearest + 1;
    }
    const bool cameraConnected = frameAt && QDateTime::currentMSecsSinceEpoch() - frameAt < FrameTimeout;
    // Nozzle and bed temperatures and fan speeds are fields FDM printers such as the Centauri
    // Carbon add to the published (resin) SDCP status; they stay null when missing.
    return {
        {"connected", bool(connected)},
        {"retrying", !connected && (retries > 0 || reconnect.isActive())},
        {"attempt", retries},
        {"error", error.isEmpty() ? null : QJsonValue(error)},
        {"updated_at", updatedAt ? QJsonValue(updatedAt) : null},
        {"state", state.isEmpty() ? null : QJsonValue(state)},
        {"job", QJsonObject{{"name", file.isEmpty() ? null : QJsonValue(QFileInfo(file).completeBaseName())},
            {"file", file.isEmpty() ? null : QJsonValue(file)}, {"progress", progress},
            {"remaining_minutes", total > 0 ? QJsonValue(qRound(std::max(0.0, total - current) / 60)) : null},
            {"layer", value(info.value("CurrentLayer"))}, {"total_layers", value(info.value("TotalLayer"))},
            {"stage", value(info.value("Status"))}, {"speed_level", speedLevel}}},
        {"temperatures", QJsonObject{{"bed", value(report.value("TempOfHotbed"))},
            {"bed_target", value(report.value("TempTargetHotbed"))}, {"nozzle", value(report.value("TempOfNozzle"))},
            {"nozzle_target", value(report.value("TempTargetNozzle"))}, {"chamber", value(report.value("TempOfBox"))}}},
        {"fans", report.value("CurrentFanSpeed").toObject()},
        {"errors", QJsonObject{{"print_error", value(info.value("ErrorNumber"))}, {"hms", null}}},
        {"filaments", QJsonArray{}},
        {"camera", QJsonObject{{"connected", cameraConnected},
            {"image", frame.isEmpty() ? null : QJsonValue("data:image/jpeg;base64," + QString::fromLatin1(frame.toBase64()))},
            {"captured_at", frameAt ? QJsonValue(frameAt) : null},
            {"error", cameraConnected || cameraError.isEmpty() ? null : QJsonValue(cameraError)}}},
        // The Centauri Carbon, like other ELEGOO CoreXY printers, moves the bed in Z.
        {"capabilities", QJsonObject{{"move", false}, {"speed", true}, {"camera", true}, {"z", "bed"}}},
        {"report", QJsonObject{{"Status", report}, {"Attributes", attributes}, {"MainboardID", mainboardId}}},
    };
}
