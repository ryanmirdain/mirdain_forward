#include "printers/Esp3dMonitor.h"
#include "printers/PrinterSendJob.h"

#include <QDateTime>
#include <QFileInfo>
#include <QJsonArray>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QUrlQuery>
#include <QWebSocketHandshakeOptions>

#include <cmath>
#include <stdexcept>
#include <utility>

// After a failed or dropped connection, wait this long before connecting again.
constexpr int ReconnectDelay = 5000;
constexpr int PollInterval = 2000;
constexpr int StallTimeout = 15000;
// Feed-rate percentages for the contract's speed levels 1-4.
constexpr int SpeedPercent[] = {50, 100, 124, 166};

Esp3dMonitor::Esp3dMonitor(const QJsonObject &connection)
{
    origin = PrinterSendJob::connectionUrl(connection, "http", 80);
    // Arduino builds serve the terminal socket on the HTTP port + 1; ESP-IDF builds serve it on
    // the HTTP port itself, which websocket_port can name.
    terminal = PrinterSendJob::connectionUrl(connection, "ws", origin.port() + 1, "websocket_port");
    terminal.setPath("/ws");
    reconnect.setSingleShot(true);
    connect(&reconnect, &QTimer::timeout, this, [this] {
        ++retries;
        connectSocket();
    });
    connect(&poll, &QTimer::timeout, this, [this] {
        if (polling) return;
        QStringList lines{"M105", "M27", "M114", "M220"};
        // Marlin's M27 C names the open file; ask once per print.
        if (report.value("sd_printing").toBool() && !report.contains("file")) lines << "M27 C";
        send(lines, true);
    });
    stalled.setSingleShot(true);
    connect(&stalled, &QTimer::timeout, this, [this] {
        error = "ESP3D relayed no printer replies for 15 seconds.";
        socket->abort();
    });
}

Esp3dMonitor::~Esp3dMonitor()
{
    // Replies still in flight are aborted when network is destroyed; their handlers must not run.
    for (auto *reply : network.findChildren<QNetworkReply *>()) reply->disconnect(this);
    if (socket) socket->disconnect(this);
}

void Esp3dMonitor::start()
{
    connectSocket();
}

// A new socket for each attempt, so nothing from a dropped one carries over.
void Esp3dMonitor::connectSocket()
{
    if (socket) {
        socket->disconnect(this);
        socket.release()->deleteLater();
    }
    buffer.clear();
    socket = std::make_unique<QWebSocket>();
    connect(socket.get(), &QWebSocket::connected, this, [this] {
        stalled.start(StallTimeout);
        poll.start(PollInterval);
        send({"M105", "M27", "M114", "M220"}, true);
    });
    connect(socket.get(), &QWebSocket::errorOccurred, this, [this] {
        error = "ESP3D connection failed: " + socket->errorString();
        reconnect.start(ReconnectDelay);
    });
    connect(socket.get(), &QWebSocket::disconnected, this, [this] {
        poll.stop();
        stalled.stop();
        // A newer WebUI client takes the terminal socket over and the module closes this one.
        if (error.isEmpty()) error = "ESP3D disconnected. Reconnecting…";
        reconnect.start(ReconnectDelay);
    });
    // ESP3D 3.x streams serial output in binary frames; 2.x versions use either kind.
    connect(socket.get(), &QWebSocket::binaryMessageReceived, this, &Esp3dMonitor::receive);
    connect(socket.get(), &QWebSocket::textMessageReceived, this, [this](const QString &text) {
        receive(text.toUtf8() + '\n');
    });
    // ESP3D 3.x names its terminal subprotocol webui-v3; 2.x names it arduino.
    QWebSocketHandshakeOptions options;
    options.setSubprotocols({"webui-v3", "arduino"});
    socket->open(QNetworkRequest(terminal), options);
}

void Esp3dMonitor::send(QStringList lines, bool isPoll)
{
    if (lines.isEmpty()) {
        if (isPoll) polling = false;
        return;
    }
    if (isPoll) polling = true;
    const auto gcode = lines.takeFirst();
    auto url = origin;
    url.setPath("/command");
    url.setQuery(QUrlQuery{{"plain", gcode}});
    QNetworkRequest request(url);
    request.setTransferTimeout(15000);
    auto *reply = network.get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, gcode, lines = std::move(lines), isPoll] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            error = QString("ESP3D command %1 failed: %2").arg(gcode, reply->errorString());
            if (isPoll) {
                polling = false;
                if (socket) socket->abort();
            }
            return;
        }
        receive(reply->readAll() + '\n');
        send(lines, isPoll);
    });
}

void Esp3dMonitor::receive(const QByteArray &bytes)
{
    buffer += bytes;
    qsizetype end;
    while ((end = buffer.indexOf('\n')) >= 0 || (end = buffer.indexOf('\r')) >= 0) {
        parse(QString::fromLatin1(buffer.left(end)).trimmed());
        buffer.remove(0, end + 1);
    }
}

// Marlin replies: "ok T:210.0 /210.0 B:60.0 /60.0 @:127", "SD printing byte 1234/56789",
// "Not SD printing", "Current file: NAME", "X:10.00 Y:20.00 Z:0.30 E:0.00 Count …", "FR:100%".
void Esp3dMonitor::parse(const QString &line)
{
    static const QRegularExpression temperature("(?:^|\\s)([TBC]):\\s*(-?\\d+(?:\\.\\d+)?)\\s*/\\s*(-?\\d+(?:\\.\\d+)?)");
    static const QRegularExpression sdByte("SD printing byte (\\d+)\\s*/\\s*(\\d+)");
    static const QRegularExpression position("^X:\\s*(-?[\\d.]+)\\s+Y:\\s*(-?[\\d.]+)\\s+Z:\\s*(-?[\\d.]+)(?:\\s+E:\\s*(-?[\\d.]+))?");
    static const QRegularExpression feedrate("FR:\\s*(\\d+)%");
    bool reported = false;
    if (line.contains("T:")) {
        QJsonObject temperatures;
        for (auto matches = temperature.globalMatch(line); matches.hasNext();) {
            const auto match = matches.next();
            const auto key = match.captured(1);
            if (temperatures.contains(key)) continue; // The first T is the active tool.
            temperatures.insert(key, match.captured(2).toDouble());
            temperatures.insert(key + "_target", match.captured(3).toDouble());
        }
        if (temperatures.contains("T")) {
            report.insert("temperatures", temperatures);
            reported = true;
        }
    }
    if (const auto match = sdByte.match(line); match.hasMatch()) {
        report.insert("sd_printing", true);
        report.insert("sd_byte", match.captured(1).toDouble());
        report.insert("sd_total", match.captured(2).toDouble());
        reported = true;
    } else if (line.contains("Not SD printing", Qt::CaseInsensitive)) {
        report.insert("sd_printing", false);
        report.remove("sd_byte");
        report.remove("sd_total");
        report.remove("file");
        reported = true;
    } else if (line.startsWith("Current file:")) {
        const auto file = line.mid(13).trimmed();
        if (file != "(no file)") report.insert("file", file);
        reported = true;
    } else if (const auto match = position.match(line); match.hasMatch()) {
        report.insert("position", QJsonObject{{"x", match.captured(1).toDouble()}, {"y", match.captured(2).toDouble()},
            {"z", match.captured(3).toDouble()}, {"e", match.captured(4).isEmpty() ? QJsonValue(QJsonValue::Null)
                : QJsonValue(match.captured(4).toDouble())}});
        reported = true;
    } else if (const auto match = feedrate.match(line); match.hasMatch()) {
        report.insert("feedrate", match.captured(1).toInt());
        reported = true;
    }
    if (!reported) return;
    error.clear();
    retries = 0;
    updatedAt = QDateTime::currentMSecsSinceEpoch();
    stalled.start(StallTimeout);
}

// Marlin's M27 reports a paused SD print as printing, so PAUSE can't be told apart.
QString Esp3dMonitor::state() const
{
    if (!report.contains("sd_printing")) return {};
    return report.value("sd_printing").toBool() ? "RUNNING" : "IDLE";
}

void Esp3dMonitor::control(const QJsonObject &command)
{
    if (!socket || socket->state() != QAbstractSocket::ConnectedState || !updatedAt)
        throw std::runtime_error("The printer is not connected yet.");
    const auto action = command.value("action").toString();
    QStringList lines;
    if (action == "pause") lines << "M25";
    else if (action == "resume") lines << "M24";
    else if (action == "stop") lines << "M524"; // Marlin's abort SD print.
    else if (action == "speed") {
        const auto level = command.value("level");
        if (!level.isDouble() || level.toDouble() != level.toInt() || level.toInt() < 1 || level.toInt() > 4)
            throw std::runtime_error("speed needs a level from 1 (silent) to 4 (ludicrous).");
        if (state() != "RUNNING") throw std::runtime_error("The printer is not printing.");
        lines << "M220 S" + QString::number(SpeedPercent[level.toInt() - 1]);
    } else if (action == "home" || action == "move") {
        // A paused SD print also reads as RUNNING, so jogging waits until the print is stopped.
        if (state() == "RUNNING")
            throw std::runtime_error("The printer is printing. Stop the print before moving it.");
        lines << "G28";
        if (action == "move") {
            const auto axis = command.value("axis").toString();
            const auto distance = command.value("distance").toDouble();
            const double limit = axis == "e" ? 50 : 100;
            if (!QStringList{"x", "y", "z", "e"}.contains(axis) || !command.value("distance").isDouble()
                || distance == 0 || std::abs(distance) > limit)
                throw std::runtime_error(QString("move needs an axis (x, y, z, or e) and a nonzero distance "
                    "up to %1 mm.").arg(limit).toStdString());
            const auto step = QString::number(distance, 'f', 2);
            lines = axis == "e" ? QStringList{"M83", "G1 E" + step + " F300"}
                : QStringList{"G91", "G1 " + axis.toUpper() + step + (axis == "z" ? " F600" : " F3000"), "G90"};
        }
    } else {
        throw std::runtime_error("action must be pause, resume, stop, home, move, or speed.");
    }
    send(lines, false);
}

QJsonObject Esp3dMonitor::status() const
{
    const auto null = QJsonValue(QJsonValue::Null);
    const auto value = [](const QJsonValue &value) { return value.isUndefined() ? QJsonValue(QJsonValue::Null) : value; };
    const auto connected = socket && socket->state() == QAbstractSocket::ConnectedState && updatedAt;
    const auto temperatures = report.value("temperatures").toObject();
    const auto state = this->state();
    const auto total = report.value("sd_total").toDouble();
    const auto file = report.value("file").toString();
    QJsonValue speedLevel = null;
    if (report.contains("feedrate")) {
        // The level whose percentage is nearest the printer's feed rate.
        int nearest = 0;
        const auto percent = report.value("feedrate").toInt();
        for (int i = 1; i < 4; ++i)
            if (std::abs(SpeedPercent[i] - percent) < std::abs(SpeedPercent[nearest] - percent)) nearest = i;
        speedLevel = nearest + 1;
    }
    return {
        {"connected", bool(connected)},
        {"retrying", !connected && (retries > 0 || reconnect.isActive())},
        {"attempt", retries},
        {"error", error.isEmpty() ? null : QJsonValue(error)},
        {"updated_at", updatedAt ? QJsonValue(updatedAt) : null},
        {"state", state.isEmpty() ? null : QJsonValue(state)},
        {"job", QJsonObject{{"name", file.isEmpty() ? null : QJsonValue(QFileInfo(file).completeBaseName())},
            {"file", file.isEmpty() ? null : QJsonValue(file)},
            {"progress", total > 0 ? QJsonValue(int(report.value("sd_byte").toDouble() * 100 / total)) : null},
            {"remaining_minutes", null}, {"layer", null}, {"total_layers", null}, {"stage", null},
            {"speed_level", speedLevel}}},
        {"temperatures", QJsonObject{{"bed", value(temperatures.value("B"))}, {"bed_target", value(temperatures.value("B_target"))},
            {"nozzle", value(temperatures.value("T"))}, {"nozzle_target", value(temperatures.value("T_target"))},
            {"chamber", value(temperatures.value("C"))}}},
        {"fans", QJsonObject{}},
        {"errors", QJsonObject{{"print_error", null}, {"hms", null}}},
        {"filaments", QJsonArray{}},
        {"camera", QJsonObject{{"connected", false}, {"image", null}, {"captured_at", null}, {"error", null}}},
        {"capabilities", QJsonObject{{"move", true}, {"speed", true}, {"camera", false}, {"z", "head"}}},
        {"report", report},
    };
}
