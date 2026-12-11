#pragma once

#include "link/OrganizationSocket.h"
#include "link/PrinterLink.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QTimer>
#include <QUrl>

#include <functional>
#include <map>
#include <memory>

class Account;

// Connects Mirdain for the organization's printers this computer can reach: lists the
// organization's printers and keeps a PrinterLink for each one added from the web slicer (its
// connection in overrides.mirdain_connection). The link reaches the printer, then connects it.
// It lists them again whenever Mirdain says a printer was added, edited or removed
// (printers:changed on the organization socket), after that socket reconnects, and every 5
// minutes besides: new printers get a link, as do a changed connection and a link that ended, and
// removed ones are dropped. It checks this computer's network every 30 seconds, and when it
// changed, gives every printer a new link at once.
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
    // A notice for the app to show, even over its slicer window: LinkStatus.h's notice line.
    std::function<void(const QJsonObject &)> notice;
    // Mirdain said the organization's printers changed, or the organization socket reconnected.
    std::function<void()> organizationPrintersChanged;

private:
    Account &account;
    QUrl socketUrl;
    int organization;
    QTimer check;
    // networkAddresses() at the last check.
    QString addresses;
    // When the printers are next listed, in ms since the epoch.
    qint64 nextListingAt = 0;
    OrganizationSocket organizationSocket;
    std::map<QString, std::unique_ptr<PrinterLink>> links;
    // The printers' names, by ID, from the latest listing.
    std::map<QString, QString> names;
    QJsonArray reported;
    // The first list always goes out, even an empty one.
    bool hasReported = false;
    QString lastListError;
    QString reportedError;
    void report();

    void refresh();
    // Lists the printers again 10 checks from now, and tells the app when.
    void scheduleListing();
    // Starts a link for the printer, replacing any it had.
    void spawn(const QJsonObject &printer);
};
