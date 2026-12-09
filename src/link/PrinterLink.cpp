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
static constexpr int reconnectMs = 5000;
// After the server refuses the sign-in (the printer was removed, or the user lost access), Link
// waits longer before trying again.
static constexpr int rejectedReconnectMs = 60000;
// The monitor's status is checked this often and sent when it changes, and at least every
// keepalive interval while it stays the same.
static constexpr int reportMs = 2000;
// Camera previews while someone views the printer, as Mirdain's printer client sends them.
static constexpr int previewMs = 1000;
// The server closes a socket that sends a larger preview.
static constexpr qsizetype maxPreviewBytes = 2'000'000;

PrinterLink::PrinterLink(const QJsonObject &printer, Account &account, const QUrl &socketUrl)
    : printer(printer), account(account), socketUrl(socketUrl)
{
    reconnect.setSingleShot(true);
    connect(&reconnect, &QTimer::timeout, this, [this] { open(); });
    keepalive.setInterval(keepaliveMs);
    connect(&keepalive, &QTimer::timeout, this, [this] { send("mirdain:ping", {}); });
    report.setInterval(reportMs);
    connect(&report, &QTimer::timeout, this, [this] { sendStatus(); });
    preview.setInterval(previewMs);
    connect(&preview, &QTimer::timeout, this, [this] { sendPreview(); });
    connect(&socket, &QWebSocket::textMessageReceived, this, [this](const QString &text) { receive(text); });
    connect(&socket, &QWebSocket::connected, this, [this] { keepalive.start(); });
    // A socket that never opened may not report disconnected.
    connect(&socket, &QWebSocket::errorOccurred, this, [this] {
        qWarning().noquote() << name() << "socket error:" << socket.errorString();
        if (socket.state() != QAbstractSocket::UnconnectedState) return;
        setState(LinkStatus::NotConnected, "Couldn’t reach Mirdain: " + socket.errorString());
        if (!reconnect.isActive()) reconnect.start(reconnectMs);
    });
    connect(&socket, &QWebSocket::disconnected, this, [this] {
        keepalive.stop();
        standBy();
        // A refused sign-in already said why.
        if (currentState != LinkStatus::NotConnected)
            setState(LinkStatus::NotConnected, socket.closeReason().isEmpty() ? "Lost the connection to Mirdain." : socket.closeReason());
        if (!reconnect.isActive()) reconnect.start(reconnectMs);
        qInfo().noquote() << name() << "disconnected:" << socket.closeReason();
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
    open();
}

void PrinterLink::open()
{
    setState(LinkStatus::Connecting);
    socket.open(socketUrl);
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
            qInfo().noquote() << name() << "is standing by: another Mirdain Forward is its connection";
            standBy();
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
        qWarning().noquote() << name() << "sign-in refused:" << message.value("reason").toString();
        setState(LinkStatus::NotConnected, "Mirdain refused the connection (" + message.value("reason").toString() + ").");
        reconnect.start(rejectedReconnectMs);
        socket.close();
    }
}

// Answers a command the server waits on: the camera's latest frame, or pause, resume and cancel
// through the printer's monitor. Only the leader runs a monitor, so a standby takes none.
void PrinterLink::answer(const QString &ns, const QString &responseId)
{
    static const QMap<QString, QString> actions{
        {"mirdain:pause_print", "pause"}, {"mirdain:resume_print", "resume"}, {"mirdain:cancel_print", "stop"}};
    QJsonObject response{{"outcome", "rejected"}, {"reason_code", "command_unavailable"}};
    if (monitor && ns == "mirdain:camera_image") {
        // "data:image/jpeg;base64,…", or empty before the first frame.
        const auto image = monitor->status().value("camera").toObject().value("image").toString();
        response = {{"outcome", "succeeded"},
            {"image_base64", image.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(image.section(',', 1))}};
    } else if (monitor && actions.contains(ns)) {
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
        qWarning().noquote() << name() << "has no Mirdain session; signed out or Mirdain is unreachable";
        setState(LinkStatus::NotConnected, "No Mirdain session: Forward is signed out, or Mirdain is unreachable.");
        socket.close();
        return;
    }
    send("mirdain:user_auth", {{"access_token", token}, {"printer_id", printer.value("id").toString()}});
}

void PrinterLink::lead()
{
    if (monitor) return;
    qInfo().noquote() << name() << "is the printer's connection";
    setState(LinkStatus::Connected);
    try {
        monitor = PrinterSender::create(connection().value("protocol").toString())->createMonitor(connection(), {});
    } catch (const std::exception &error) {
        qWarning().noquote() << name() << "can’t be monitored:" << error.what();
        return;
    }
    if (!monitor) {
        qWarning().noquote() << name() << "has no monitor for its protocol";
        return;
    }
    monitor->start();
    queue = std::make_unique<MirdainPrinter>(printer.value("id").toString(), connection(), *monitor, account);
    queue->taskEvent = [this](QJsonObject event) {
        event.insert("printer_id", printer.value("id").toString());
        event.insert("printer", printer.value("name").toString());
        if (taskEvent) taskEvent(event);
    };
    lastReport = {};
    report.start();
}

void PrinterLink::standBy()
{
    report.stop();
    preview.stop();
    queue.reset();
    monitor.reset();
}

void PrinterLink::sendStatus()
{
    queue->update();
    const auto next = statusReport(monitor->status());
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
