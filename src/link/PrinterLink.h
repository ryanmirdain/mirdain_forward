#pragma once

#include "link/MirdainPrinter.h"
#include "printers/PrinterMonitor.h"

#include <QElapsedTimer>
#include <QJsonObject>
#include <QTimer>
#include <QWebSocket>

#include <functional>
#include <memory>

class Account;

// Mirdain's connection for one organization printer, made with the user's token: the WebSocket
// to /api/v1/mirdain/ws, signed in with mirdain:user_auth. As the printer's connection (the
// leader), it runs the printer's monitor and sends its status as mirdain:status_update; as a
// standby, while another Forward leads, it holds no connection to the printer at all and waits
// for mirdain:leader. As leader it also runs the printer's task queue (MirdainPrinter). Reconnects
// with a fresh token after the socket closes. It answers the camera and pause, resume and cancel,
// and sends camera previews while someone in the organization views the printer.
class PrinterLink : public QObject {
public:
    // printer: an item of /organizations/{id}/printers with overrides.mirdain_connection.
    PrinterLink(const QJsonObject &printer, Account &account, const QUrl &socketUrl);
    ~PrinterLink() override;
    void start();
    QJsonObject connection() const;
    // LinkStatus's connecting, connected, standby or not_connected, and why for not_connected.
    QString state() const { return currentState; }
    QString detail() const { return currentDetail; }
    // Runs when the state or its detail changes.
    std::function<void()> changed;
    // Each step of a task this printer prints while Link leads it: LinkStatus.h's task line.
    std::function<void(const QJsonObject &)> taskEvent;

private:
    QJsonObject printer;
    Account &account;
    QUrl socketUrl;
    QWebSocket socket;
    QTimer reconnect;
    QTimer keepalive;
    QTimer report;
    // Sends camera previews while someone views this printer's page (the server's viewing tier "printer").
    QTimer preview;
    QString lastPreview;
    std::unique_ptr<PrinterMonitor> monitor;
    // Destroyed before the monitor it reads.
    std::unique_ptr<MirdainPrinter> queue;
    QJsonObject lastReport;
    QElapsedTimer sinceReport;
    QString currentState;
    QString currentDetail;

    void open();
    void receive(const QString &text);
    void answer(const QString &ns, const QString &responseId);
    void authenticate(const QString &token);
    void send(const QString &ns, const QJsonObject &message);
    void lead();
    void standBy();
    void sendStatus();
    void sendPreview();
    QString name() const;
    void setState(const QString &state, const QString &detail = {});
};
