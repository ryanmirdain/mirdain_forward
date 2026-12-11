#include "link/MirdainPrinter.h"
#include "app/Account.h"
#include "link/LinkStatus.h"
#include "printers/PlateFile.h"

#include <QCryptographicHash>
#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>

#include <stdexcept>

static constexpr qint64 startTimeoutMs = 2 * 60 * 1000;
// A send that fails in a way that allows it (see PrinterSendJob::failed) is tried this many times
// in all, this long apart.
static constexpr int maxSendAttempts = 3;
static constexpr int sendRetryMs = 5000;

// The printer's current error as mirdain_server's PrinterTaskError, without fatal; empty when
// it reports none. Bambu's print_error and HMS codes go out as 8-digit hex, as
// mirdain_printer_client sends them; other printers' errors are messages.
static QJsonObject printerError(const QJsonObject &status, bool bambu)
{
    const auto errors = status.value("errors").toObject();
    const auto printError = errors.value("print_error");
    const auto hex = [](const QJsonValue &value) {
        return QString("%1").arg(quint32(value.toDouble()), 8, 16, QChar('0')).toUpper();
    };
    QJsonObject error;
    if (bambu) {
        QStringList hms;
        for (const auto &item : errors.value("hms").toArray())
            hms << hex(item.toObject().value("attr")) + hex(item.toObject().value("code"));
        hms.sort();
        hms.removeDuplicates();
        const bool coded = printError.toDouble() != 0;
        if (!coded && hms.isEmpty()) return {};
        error.insert("code", coded ? QJsonValue(hex(printError)) : QJsonValue(QJsonValue::Null));
        error.insert("hms", QJsonArray::fromStringList(hms));
    } else if (printError.isString() && !printError.toString().isEmpty()) {
        error.insert("message", printError);
    } else if (printError.toDouble() != 0) {
        error.insert("message", QString("The printer reports error %1.").arg(printError.toDouble()));
    }
    return error;
}

static bool running(const QJsonObject &status)
{
    const auto state = status.value("state").toString();
    return state == "RUNNING" || state == "PREPARE" || state == "PAUSE";
}

MirdainPrinter::MirdainPrinter(const QString &printerId, const QJsonObject &connection, PrinterMonitor &monitor, Account &account)
    : printerId(printerId), connection(connection), monitor(monitor), account(account),
      sender(PrinterSender::create(connection.value("protocol").toString()))
{
    connect(sender.get(), &PrinterSender::completed, this, [this] { sentAt.start(); });
    connect(sender.get(), &PrinterSender::progress, this, [this](const SendProgress &progress) {
        if (state == State::Sending) notify(LinkStatus::Task::Sending, progress.message,
            progress.total > 0 ? double(progress.sent) / progress.total : -1);
    });
    connect(sender.get(), &PrinterSender::failed, this, &MirdainPrinter::sendFailed);
}

// Six hex digits of the task's ID, at the start of the uploaded file's name.
QString MirdainPrinter::token(const QJsonObject &task)
{
    return task.value("id").toString().remove('-').left(6).toLower();
}

void MirdainPrinter::api(const QByteArray &verb, const QString &path, const QJsonObject &body,
    std::function<void(int status, const QJsonDocument &body)> done)
{
    waiting = true;
    account.request(verb, "/api/v1/mirdain" + path, body.isEmpty() ? QJsonDocument() : QJsonDocument(body),
        [self = QPointer<MirdainPrinter>(this), done](int status, const QJsonDocument &reply) {
            if (!self) return;
            self->waiting = false;
            done(status, reply);
        }, true, {{"X-Mirdain-Printer-Id", printerId.toUtf8()}});
}

void MirdainPrinter::update()
{
    const auto status = monitor.status();
    if (waiting || !status.value("connected").toBool()) return;
    const auto job = status.value("job").toObject();
    const bool active = running(status);
    const auto printerState = status.value("state").toString();
    switch (state) {
    case State::Starting:
        api("GET", "/tasks/next", {}, [this, active, job, printerState](int code, const QJsonDocument &body) {
            if (code != 200) return;
            QJsonObject current;
            for (const auto &value : body.array())
                if (value.toObject().value("status").toString() == "in_progress") current = value.toObject();
            if (active && !current.isEmpty() && sender->jobMatches(job, token(current))) {
                task = current;
                state = State::Printing;
            } else if (active) {
                state = State::Busy;
            } else if (!current.isEmpty()) {
                task = current;
                // A printer that keeps its last job (Bambu, Klipper) shows the task finished meanwhile.
                if (printerState == "FINISH" && sender->jobMatches(job, token(current))) finish("complete");
                else finish("failed", "The printer wasn’t printing this task when Mirdain Forward reconnected to it.");
            } else enterIdle();
        });
        break;
    case State::Idle:
        if (active) state = State::Busy;
        break;
    case State::Sending:
        if (active && sender->jobMatches(job, token(task))) {
            state = State::Printing;
            notify(LinkStatus::Task::Printing);
        }
        else if (sentAt.isValid() && sentAt.elapsed() > startTimeoutMs)
            finish("failed", "The printer accepted the file but didn’t start printing it.");
        break;
    case State::Printing: {
        const auto error = printerError(status, connection.value("protocol").toString() == "bambu_lan");
        if (!active) {
            const bool failed = !cancelling && printerState == "FAILED";
            finish(cancelling ? "cancelled" : failed ? "failed" : "complete", status.value("error").toString(),
                failed ? (error.isEmpty() ? reportedError : error) : QJsonObject());
        } else if (!sender->jobMatches(job, token(task))) {
            finish("failed", "The printer started another job.");
            state = State::Busy;  // Not Idle, so finish doesn't look for the next task yet.
        } else if (!error.isEmpty() && error != reportedError) {
            // Reported to the task's log as it appears; the task's status stays as it is.
            reportedError = error;
            auto body = error;
            body.insert("fatal", false);
            api("POST", "/tasks/" + task.value("id").toString() + "/update", {{"print_error", body}},
                [](int, const QJsonDocument &) {});
        }
        break;
    }
    case State::Busy:
        if (!active) enterIdle();
        break;
    }
}

void MirdainPrinter::taskAdded()
{
    if (state == State::Idle && !waiting) enterIdle();
}

void MirdainPrinter::enterIdle()
{
    state = State::Idle;
    api("GET", "/tasks/next", {}, [this](int code, const QJsonDocument &body) {
        if (code == 200) startNext(body.array());
    });
}

void MirdainPrinter::startNext(const QJsonArray &tasks)
{
    if (state != State::Idle) return;
    for (const auto &value : tasks) {
        const auto next = value.toObject();
        if (next.value("status").toString() != "not_started") continue;
        // Claimed only while still not started, so two Forwards never send the same task.
        api("POST", "/tasks/" + next.value("id").toString() + "/update",
            {{"status", "in_progress"}, {"expected_status", "not_started"}}, [this, next](int code, const QJsonDocument &) {
                if (code == 200) send(next);
            });
        return;
    }
}

void MirdainPrinter::send(const QJsonObject &claimed)
{
    task = claimed;
    taskName.clear();
    state = State::Sending;
    sentAt.invalidate();
    notify(LinkStatus::Task::Received);
    qInfo().noquote() << "Sending task" << task.value("id").toString() << "to printer" << printerId;
    api("GET", QString("/parts/%1/download-url?task_id=%2").arg(task.value("part_id").toString(), task.value("id").toString()), {},
        [this](int code, const QJsonDocument &body) {
            if (code != 200) {
                finish("failed", QString("Mirdain Forward couldn’t get the task's file (HTTP %1).").arg(code));
                return;
            }
            const auto filename = body.object().value("filename").toString();
            taskName = QString(filename).remove(QRegularExpression("\\.gcode(\\.3mf)?$"));
            notify(LinkStatus::Task::Downloading, {}, 0);
            auto *reply = network.get(QNetworkRequest(QUrl(body.object().value("gcode_url").toString())));
            connect(reply, &QNetworkReply::downloadProgress, this, [this](qint64 received, qint64 total) {
                if (total > 0) notify(LinkStatus::Task::Downloading, {}, double(received) / total);
            });
            connect(reply, &QNetworkReply::finished, this, [this, reply, filename] {
                reply->deleteLater();
                if (reply->error() != QNetworkReply::NoError) {
                    finish("failed", "Mirdain Forward couldn’t download the task's file: " + reply->errorString());
                    return;
                }
                const bool native = sender->fileFormat() == PrinterFile::Format::Gcode3mf;
                file = {};
                try {
                    if (filename.endsWith(".gcode.3mf")) file = plateFile(reply->readAll(), filename, native);
                    else if (native) throw std::runtime_error("This printer needs a .gcode.3mf slice.");
                    else {
                        file.data = reply->readAll();
                        file.filename = filename;
                        file.gcodeMd5 = QCryptographicHash::hash(file.data, QCryptographicHash::Md5).toHex();
                    }
                } catch (const std::exception &error) {
                    finish("failed", QString::fromUtf8(error.what()));
                    return;
                }
                file.jobToken = token(task);
                file.filename = file.jobToken + "-" + file.filename;
                sendAttempts = 0;
                sendFile();
            });
        });
}

void MirdainPrinter::sendFile()
{
    ++sendAttempts;
    sender->send(file, connection);
}

void MirdainPrinter::sendFailed(const QString &message, bool retry)
{
    if (!retry || sendAttempts >= maxSendAttempts) {
        finish("failed", message);
        return;
    }
    qWarning().noquote() << "Task" << task.value("id").toString() << "send failed, retrying:" << message;
    notify(LinkStatus::Task::Sending, QString("%1 Retrying (%2 of %3)…").arg(message).arg(sendAttempts + 1).arg(maxSendAttempts));
    QTimer::singleShot(sendRetryMs, this, [this, id = task.value("id").toString()] {
        // The task may have ended meanwhile (cancelled through Mirdain).
        if (state == State::Sending && task.value("id").toString() == id) sendFile();
    });
}

// Ends the in-progress task with status, and its reason and the printer's error (see
// printerError) as the task's error, fatal when the task failed.
void MirdainPrinter::finish(const QString &status, const QString &reason, const QJsonObject &error)
{
    const auto id = task.value("id").toString();
    qInfo().noquote() << "Task" << id << status << (reason.isEmpty() ? QString() : "- " + reason);
    notify(status, reason);
    QJsonObject body{{"status", status}};
    if (!reason.isEmpty() || !error.isEmpty()) {
        auto printError = error;
        if (!reason.isEmpty()) printError.insert("message", reason);
        printError.insert("fatal", status == "failed");
        body.insert("print_error", printError);
    }
    task = {};
    reportedError = {};
    file = {};
    cancelling = false;
    state = State::Idle;
    api("POST", "/tasks/" + id + "/update", body, [this](int, const QJsonDocument &) {
        if (state == State::Idle) enterIdle();
    });
}

// Tells taskEvent about the in-progress task's step. Progress goes out only when its whole
// percent changes, and a new stage always goes out.
void MirdainPrinter::notify(const QString &stage, const QString &message, double progress)
{
    if (!taskEvent) return;
    const int percent = progress < 0 ? -1 : int(progress * 100);
    if (percent >= 0 && stage == reportedStage && percent == reportedPercent) return;
    reportedStage = stage;
    reportedPercent = percent;
    taskEvent({{"id", task.value("id").toString()}, {"name", taskName}, {"stage", stage},
        {"message", message}, {"progress", progress < 0 ? -1 : std::min(progress, 1.0)}});
}
