#include "link/PrinterLink.h"
#include "link/LinkStatus.h"
#include "link/StatusReport.h"
#include "app/Account.h"
#include "printers/PrinterSender.h"

#include <QDebug>
#include <QJsonDocument>
#include <QMap>
#include <QPointer>

#include <stdexcept>

// The server answers a socket that stays quiet for long, as paired printers do, every 30 seconds.
static constexpr int keepaliveMs = 30000;
// The server answers each ping with mirdain:pong; a socket with no answer this long is dead.
static constexpr int pongTimeoutMs = 10000;
// The monitor's status is checked this often; as leader, it's sent when it changes, and at least
// every keepalive interval while it stays the same.
static constexpr int reportMs = 2000;
// Camera previews while someone views the printer, as Mirdain's printer client sends them.
static constexpr int previewMs = 1000;
// The server closes a socket that sends a larger preview.
static constexpr qsizetype maxPreviewBytes = 2'000'000;

PrinterLink::PrinterLink(const QJsonObject &printer, Account &account, const QUrl &socketUrl)
    : printer(printer), account(account), socketUrl(socketUrl)
{
    keepalive.setInterval(keepaliveMs);
    connect(&keepalive, &QTimer::timeout, this, [this] { checkAlive(pongTimeoutMs); });
    report.setInterval(reportMs);
    connect(&report, &QTimer::timeout, this, [this] { check(); });
    preview.setInterval(previewMs);
    connect(&preview, &QTimer::timeout, this, [this] { sendPreview(); });
    connect(&socket, &QWebSocket::textMessageReceived, this, [this](const QString &text) {
        ++heard;
        receive(text);
    });
    connect(&socket, &QWebSocket::connected, this, [this] { keepalive.start(); });
    // A socket that never opened may not report disconnected.
    connect(&socket, &QWebSocket::errorOccurred, this, [this] {
        qWarning().noquote() << name() << "socket error:" << socket.errorString();
        if (socket.state() == QAbstractSocket::UnconnectedState) end("Couldn’t reach Mirdain: " + socket.errorString());
    });
    connect(&socket, &QWebSocket::disconnected, this, [this] {
        qInfo().noquote() << name() << "disconnected:" << socket.closeReason();
        end(socket.closeReason().isEmpty() ? "Lost the connection to Mirdain." : socket.closeReason());
    });
}

PrinterLink::~PrinterLink()
{
    socket.disconnect(this);
    socket.close();
}

QJsonObject PrinterLink::connection() const
{
    return printer.value("overrides").toObject().value("mirdain_connection").toObject();
}

QString PrinterLink::name() const
{
    return QString("%1 (%2)").arg(printer.value("name").toString(), printer.value("id").toString());
}

void PrinterLink::start()
{
    setState(LinkStatus::Checking);
    if (startMonitor()) report.start();
}

bool PrinterLink::startMonitor()
{
    try {
        monitor = PrinterSender::create(connection().value("protocol").toString())->createMonitor(connection(), {});
    } catch (const std::exception &error) {
        end(QString("Its connection settings can’t be used: %1").arg(error.what()));
        return false;
    }
    // Without a monitor nothing confirms the printer is the one at this address.
    if (!monitor) {
        end("Mirdain Forward can’t confirm this kind of printer, so it doesn’t connect it to Mirdain.");
        return false;
    }
    monitor->start();
    return true;
}

void PrinterLink::end(const QString &detail)
{
    if (hasEnded) return;
    hasEnded = true;
    qWarning().noquote() << name() << "ended:" << detail;
    keepalive.stop();
    report.stop();
    preview.stop();
    queue.reset();
    monitor.reset();
    socket.disconnect(this);
    socket.close();
    setState(LinkStatus::NotConnected, detail);
}

void PrinterLink::checkAlive(int withinMs)
{
    if (socket.state() != QAbstractSocket::ConnectedState) return;
    send("mirdain:ping", {});
    QTimer::singleShot(withinMs, this, [this, before = heard] {
        if (heard != before || socket.state() != QAbstractSocket::ConnectedState) return;
        qWarning().noquote() << name() << "- Mirdain stopped answering";
        // Reported as disconnected, which ends the link.
        socket.abort();
    });
}

void PrinterLink::setState(const QString &state, const QString &detail)
{
    if (state == currentState && detail == currentDetail) return;
    currentState = state;
    currentDetail = detail;
    if (changed) changed();
}

void PrinterLink::send(const QString &ns, const QJsonObject &message)
{
    socket.sendTextMessage(QString::fromUtf8(QJsonDocument(QJsonObject{{"namespace", ns}, {"message", message}})
        .toJson(QJsonDocument::Compact)));
}

void PrinterLink::receive(const QString &text)
{
    const auto envelope = QJsonDocument::fromJson(text.toUtf8()).object();
    const auto ns = envelope.value("namespace").toString();
    const auto message = envelope.value("message").toObject();
    if (envelope.value("blocking").toBool()) {
        answer(ns, envelope.value("response_id").toString());
        return;
    }
    if (ns == "mirdain:welcome") {
        // A fresh token for each sign-in; Account refreshes it as needed.
        // The link may be gone by the time a refreshed token arrives.
        account.session([self = QPointer<PrinterLink>(this)](const QString &token, qint64) {
            if (!self) return;
            self->authenticate(token);
        });
    } else if (ns == "mirdain:auth_success") {
        if (message.value("standby").toBool()) {
            // Bambu printers take only a few LAN clients, so a standby holds no connection to the printer.
            qInfo().noquote() << name() << "is standing by: another Mirdain Forward is its connection";
            report.stop();
            monitor.reset();
            setState(LinkStatus::Standby);
        } else lead();
    } else if (ns == "mirdain:leader") {
        lead();
    } else if (ns == "viewing") {
        // "printer" while someone has this printer's page open, "organization" or "none" otherwise.
        if (message.value("tier").toString() == "printer") {
            lastPreview.clear();
            preview.start();
        } else preview.stop();
    } else if (ns == "mirdain:add_task") {
        if (queue) queue->taskAdded();
    } else if (ns == "mirdain:auth_rejected") {
        end("Mirdain refused the connection (" + message.value("reason").toString() + ").");
    }
}

// Answers a command the server waits on: the camera's latest frame, or pause, resume and cancel
// through the printer's monitor. Only the leader answers them.
void PrinterLink::answer(const QString &ns, const QString &responseId)
{
    static const QMap<QString, QString> actions{
        {"mirdain:pause_print", "pause"}, {"mirdain:resume_print", "resume"}, {"mirdain:cancel_print", "stop"}};
    QJsonObject response{{"outcome", "rejected"}, {"reason_code", "command_unavailable"}};
    if (queue && ns == "mirdain:camera_image") {
        // "data:image/jpeg;base64,…", or empty before the first frame.
        const auto image = monitor->status().value("camera").toObject().value("image").toString();
        response = {{"outcome", "succeeded"},
            {"image_base64", image.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(image.section(',', 1))}};
    } else if (queue && actions.contains(ns)) {
        try {
            monitor->control({{"action", actions.value(ns)}});
            if (ns == "mirdain:cancel_print") queue->cancelRequested();
            response = {{"outcome", "succeeded"}};
        } catch (const std::exception &error) {
            response = {{"outcome", "failed"}, {"reason_code", "command_failed"}, {"reason", QString::fromUtf8(error.what())}};
        }
    }
    send("mirdain:blocking_response", {{"response_id", responseId}, {"response", response}});
}

void PrinterLink::authenticate(const QString &token)
{
    if (token.isEmpty()) {
        end("No Mirdain session: Forward is signed out, or Mirdain is unreachable.");
        return;
    }
    send("mirdain:user_auth", {{"access_token", token}, {"printer_id", printer.value("id").toString()}});
}

// A standby taking over starts the monitor again; it reports, or fails, as the leader.
void PrinterLink::lead()
{
    if (queue) return;
    qInfo().noquote() << name() << "is the printer's connection";
    if (!monitor) {
        if (!startMonitor()) return;
        report.start();
    }
    setState(monitor->status().value("connected").toBool() ? LinkStatus::Connected : LinkStatus::Connecting);
    queue = std::make_unique<MirdainPrinter>(printer.value("id").toString(), connection(), *monitor, account);
    queue->taskEvent = [this](QJsonObject event) {
        event.insert("printer_id", printer.value("id").toString());
        event.insert("printer", printer.value("name").toString());
        if (taskEvent) taskEvent(event);
    };
    lastReport = {};
    sinceReport.invalidate();
}

// Checks the monitor. Until the printer first reports, the socket isn't opened, so a Forward that
// can't reach the printer never becomes its leader; once it reports, Link signs in, and as leader
// sends its status.
void PrinterLink::check()
{
    const auto status = monitor->status();
    const auto error = status.value("error").toString();
    const auto connected = status.value("connected").toBool();
    // The monitor reports an error only once it has given up on the printer for now (Bambu after
    // trying to wake it), and a first error waits for the monitor's own retry, as some printers (a
    // Core One L) miss one request and answer the next.
    if (!connected && !error.isEmpty() && status.value("attempt").toInt() > 0) {
        end("Can’t reach the printer: " + error);
        return;
    }
    if (socket.state() == QAbstractSocket::UnconnectedState) {
        if (connected) {
            setState(LinkStatus::Connecting);
            socket.open(socketUrl);
        }
        return;
    }
    if (!queue) return;
    queue->update();
    if (connected) setState(LinkStatus::Connected);
    // Mirdain keeps the last report while a first error waits for its retry.
    if (!connected && !error.isEmpty()) return;
    const auto next = statusReport(status, queue->preparing());
    if (next == lastReport && sinceReport.isValid() && sinceReport.elapsed() < keepaliveMs) return;
    send("mirdain:status_update", next);
    lastReport = next;
    sinceReport.start();
}

// The monitor's latest camera frame as a binary JPEG message, when it changed since the last.
void PrinterLink::sendPreview()
{
    if (!monitor) return;
    // "data:image/jpeg;base64,…", or empty before the first frame.
    const auto image = monitor->status().value("camera").toObject().value("image").toString();
    if (image.isEmpty() || image == lastPreview) return;
    lastPreview = image;
    const auto jpeg = QByteArray::fromBase64(image.section(',', 1).toLatin1());
    if (jpeg.size() <= maxPreviewBytes) socket.sendBinaryMessage(jpeg);
}
