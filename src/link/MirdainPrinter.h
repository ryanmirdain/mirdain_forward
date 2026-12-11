#pragma once

#include "printers/PrinterMonitor.h"
#include "printers/PrinterSender.h"

#include <QElapsedTimer>
#include <QJsonObject>
#include <QNetworkAccessManager>

#include <memory>

class Account;

// Mirdain's task queue on one printer, kept in step with what the printer itself reports. Only
// the printer's leader runs one. update() follows each monitor poll:
//   Starting  the first report: a printer running the in-progress task is Printing, one running
//             anything else Busy. An in-progress task it isn't running is complete if the printer
//             shows it finished, else failed; either way it's never sent again.
//   Idle      the printer runs nothing. The first waiting task is claimed, downloaded and sent,
//             on entering Idle and whenever add_task arrives (taskAdded): Sending.
//   Sending   until the printer reports the task's job: Printing, or failed after two minutes.
//   Printing  the printer runs the in-progress task: its job carries the task's token (see
//             PrinterSender::jobMatches). Each new printer error goes to the task's log
//             without changing its status. Once it stops, the task is complete, or failed if
//             the printer says so: Idle.
//   Busy      the printer runs something else: Idle once it stops.
class MirdainPrinter : public QObject {
public:
    MirdainPrinter(const QString &printerId, const QJsonObject &connection, PrinterMonitor &monitor, Account &account);
    void update();
    void taskAdded();
    // A cancel was sent to the printer: the running task ends cancelled once the printer stops.
    void cancelRequested() { cancelling = true; }
    // A task is downloading or being sent, and the printer hasn't started it yet.
    bool preparing() const { return state == State::Sending; }
    // Each step of a task this queue prints, as LinkStatus.h's task line without the printer.
    std::function<void(const QJsonObject &)> taskEvent;

private:
    enum class State { Starting, Idle, Sending, Printing, Busy };
    QString printerId;
    QJsonObject connection;
    PrinterMonitor &monitor;
    Account &account;
    std::unique_ptr<PrinterSender> sender;
    QNetworkAccessManager network;
    State state = State::Starting;
    // The in-progress task, while Sending or Printing, and its plate's name once known.
    QJsonObject task;
    QString taskName;
    // The last step reported, with its progress in whole percent, so progress goes out at most
    // 100 times a stage.
    QString reportedStage;
    int reportedPercent = -1;
    // The printer's last error sent to the in-progress task's log, so each goes out once.
    QJsonObject reportedError;
    QElapsedTimer sentAt;
    // The in-progress task's file, kept to send again when a send fails in a way that allows it.
    PrinterFile file;
    int sendAttempts = 0;
    // A request is out; polls don't move the state meanwhile.
    bool waiting = false;
    bool cancelling = false;

    static QString token(const QJsonObject &task);
    void enterIdle();
    void startNext(const QJsonArray &tasks);
    void send(const QJsonObject &claimed);
    void sendFile();
    void sendFailed(const QString &message, bool retry);
    void finish(const QString &status, const QString &reason = {}, const QJsonObject &error = {});
    void notify(const QString &stage, const QString &message = {}, double progress = -1);
    void api(const QByteArray &verb, const QString &path, const QJsonObject &body,
        std::function<void(int status, const QJsonDocument &body)> done);
};
