#pragma once

#include "link/OrganizationSocket.h"
#include "link/PrinterLink.h"
#include "printers/PrinterProbe.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QTimer>
#include <QUrl>

#include <functional>
#include <map>
#include <memory>

class Account;

// Connects Mirdain for the organization's printers this computer can reach: lists the
// organization's printers, probes those added from the web slicer (their connection in
// overrides.mirdain_connection), and opens a PrinterLink for each one the probe confirms. It lists
// them again whenever Mirdain says a printer was added, edited or removed (printers:changed on the
// organization socket), after that socket reconnects, and every few minutes besides: new and
// changed printers are probed, removed ones dropped, and printers that didn't answer are probed
// again. A connected printer isn't probed again while its link stands.
class LinkService : public QObject {
public:
    LinkService(Account &account, const QString &apiUrl, int organization);
    void start();
    // Every printer Link handles and its state, as LinkStatus.h's printers list.
    QJsonArray printers() const;
    // Why the last listing of the organization's printers failed, or empty.
    QString listError() const { return lastListError; }
    // Runs when printers() changes.
    std::function<void()> changed;
    // Each step of a task a printer Link leads prints: LinkStatus.h's task line.
    std::function<void(const QJsonObject &)> taskEvent;
    // Mirdain said the organization's printers changed, or the organization socket reconnected.
    std::function<void()> organizationPrintersChanged;

private:
    Account &account;
    QUrl socketUrl;
    int organization;
    QTimer cycle;
    OrganizationSocket organizationSocket;
    std::map<QString, std::unique_ptr<PrinterLink>> links;
    std::map<QString, std::unique_ptr<PrinterProbe>> probes;
    // The printers Link handles, by ID: their names, and their state while there is no link
    // (checking, or not_connected with why).
    struct Entry {
        QString name;
        QString state;
        QString detail;
    };
    std::map<QString, Entry> entries;
    QJsonArray reported;
    // The first list always goes out, even an empty one.
    bool hasReported = false;
    QString lastListError;
    QString reportedError;
    void report();

    void refresh();
    void probe(const QJsonObject &printer);
};
