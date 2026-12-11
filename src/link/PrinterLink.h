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

// Mirdain's connection for one organization printer, made with the user's token, for one try:
// LinkService replaces a link that ends. It starts the printer's monitor and, once the printer
// reports, opens the WebSocket to /api/v1/mirdain/ws and signs in with mirdain:user_auth, so a
// Forward that can't reach the printer never becomes its connection. As the printer's connection
// (the leader), it sends the monitor's status as mirdain:status_update and runs the printer's
// task queue (MirdainPrinter); as a standby, while another Forward leads, it holds no connection
// to the printer at all and waits for mirdain:leader. It ends when the monitor gives up on the
// printer, the socket closes, Mirdain stops answering its pings (as a socket left on a network
// this computer moved off does), or Mirdain refuses the sign-in. It answers the camera and pause,
// resume and cancel, and sends camera previews while someone in the organization views the
// printer.
class PrinterLink : public QObject {
public:
    // printer: an item of /organizations/{id}/printers with overrides.mirdain_connection.
    PrinterLink(const QJsonObject &printer, Account &account, const QUrl &socketUrl);
    ~PrinterLink() override;
    void start();
    QJsonObject connection() const;
    // LinkStatus's checking, connecting, connected, standby or not_connected (once ended), and why
    // for not_connected.
    QString state() const { return currentState; }
    QString detail() const { return currentDetail; }
    // Runs when the state or its detail changes.
    std::function<void()> changed;
    // Ended links hold nothing open; LinkService replaces them at its next listing.
    bool ended() const { return hasEnded; }
    // The organization's listing of the printer this link was made from.
    QJsonObject listing() const { return printer; }
    // Each step of a task this printer prints while Link leads it: LinkStatus.h's task line.
    std::function<void(const QJsonObject &)> taskEvent;

private:
    QJsonObject printer;
    Account &account;
    QUrl socketUrl;
    QWebSocket socket;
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
    // Counts messages from Mirdain, so checkAlive can tell whether any came.
    int heard = 0;
    bool hasEnded = false;

    // Creates and starts the printer's monitor, or ends the link if it can't.
    bool startMonitor();
    // Closes everything and reports the link ended, once.
    void end(const QString &detail);
    // Pings Mirdain and drops the socket, to reconnect, unless something arrives within withinMs.
    void checkAlive(int withinMs);
    void receive(const QString &text);
    void answer(const QString &ns, const QString &responseId);
    void authenticate(const QString &token);
    void send(const QString &ns, const QJsonObject &message);
    void lead();
    void check();
    void sendPreview();
    QString name() const;
    void setState(const QString &state, const QString &detail = {});
};
