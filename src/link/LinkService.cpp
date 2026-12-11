#include "link/LinkService.h"
#include "app/Account.h"
#include "link/LinkStatus.h"
#include "printers/PrinterSender.h"

#include <QDateTime>
#include <QDebug>
#include <QJsonArray>
#include <QNetworkInterface>
#include <QSet>

#include <stdexcept>

// The network is checked this often; every few checks the printers are listed again, which
// retries those that ended.
static constexpr int checkMs = 30000;
static constexpr int checksPerListing = 10;

// This computer's IPv4 addresses on each interface that's up, which change when it joins another
// network. IPv6 is left out: its temporary addresses rotate on their own.
static QString networkAddresses()
{
    QStringList addresses;
    for (const auto &interface : QNetworkInterface::allInterfaces()) {
        if (!(interface.flags() & QNetworkInterface::IsUp) || (interface.flags() & QNetworkInterface::IsLoopBack)) continue;
        for (const auto &entry : interface.addressEntries())
            if (entry.ip().protocol() == QAbstractSocket::IPv4Protocol)
                addresses << QString("%1 %2/%3").arg(interface.name(), entry.ip().toString()).arg(entry.prefixLength());
    }
    addresses.sort();
    return addresses.join(", ");
}

// ws(s)://…/api/v1/mirdain/ws on the same host as the API.
static QUrl socketUrlFor(const QString &apiUrl)
{
    QUrl url(apiUrl);
    url.setScheme(url.scheme() == "https" ? "wss" : "ws");
    url.setPath(url.path().chopped(url.path().endsWith('/') ? 1 : 0) + "/api/v1/mirdain/ws");
    return url;
}

LinkService::LinkService(Account &account, const QString &apiUrl, int organization)
    : account(account), socketUrl(socketUrlFor(apiUrl)), organization(organization),
      organizationSocket(account, apiUrl, organization)
{
    check.setInterval(checkMs);
    connect(&check, &QTimer::timeout, this, [this] {
        const auto current = networkAddresses();
        // After a network change, printers that were out of reach may answer and connected ones
        // may have gone silent, so every printer starts again.
        if (current != addresses) {
            qInfo().noquote() << "Network changed to" << current << "- reconnecting every printer";
            addresses = current;
            // Collected first: spawning replaces entries of links.
            QList<QJsonObject> listings;
            for (const auto &[id, link] : links) listings.append(link->listing());
            for (const auto &listing : listings) spawn(listing);
            scheduleListing();
        } else if (QDateTime::currentMSecsSinceEpoch() >= nextListingAt) {
            refresh();
            scheduleListing();
        }
    });
    organizationSocket.subscribe("printers:changed", [this](const QJsonObject &message) {
        qInfo().noquote() << "Printer" << message.value("printer_id").toString() << message.value("change").toString();
        refresh();
        if (organizationPrintersChanged) organizationPrintersChanged();
    });
    // Changes made while the socket was away were missed.
    organizationSocket.onConnected([this] {
        refresh();
        if (organizationPrintersChanged) organizationPrintersChanged();
    });
}

void LinkService::start()
{
    addresses = networkAddresses();
    refresh();
    scheduleListing();
    check.start();
    organizationSocket.start();
}

QJsonArray LinkService::printers() const
{
    QJsonArray printers;
    for (const auto &[id, link] : links) {
        QJsonObject printer{{"id", id}, {"name", names.at(id)}, {"state", link->state()}, {"detail", link->detail()}};
        if (link->ended()) printer.insert("retry_at", nextListingAt);
        printers.append(printer);
    }
    return printers;
}

void LinkService::report()
{
    const auto next = printers();
    if (hasReported && next == reported && lastListError == reportedError) return;
    hasReported = true;
    reported = next;
    reportedError = lastListError;
    if (changed) changed();
}

void LinkService::refresh()
{
    // A Link token lists its own organization's printers, the same way.
    const auto path = account.usesLinkToken() ? QString("/api/v1/link/printers")
        : QString("/api/v1/client/organizations/%1/printers").arg(organization);
    account.request("GET", path, {}, [this](int status, const QJsonDocument &body) {
        // The Link token was revoked, or its creator left the organization.
        if (status == 401 && account.usesLinkToken()) {
            account.signOut();
            return;
        }
        if (status != 200) {
            qWarning() << "Couldn’t list the organization's printers: HTTP" << status;
            lastListError = status ? QString("Mirdain answered HTTP %1.").arg(status) : "Couldn’t reach Mirdain.";
            report();
            return;
        }
        lastListError.clear();
        QSet<QString> listed;
        for (const auto &value : body.array()) {
            const auto printer = value.toObject();
            const auto connection = printer.value("overrides").toObject().value("mirdain_connection").toObject();
            // Paired devices connect themselves, and a printer without a connection has nothing to reach.
            if (printer.value("base_printer_preset_id").isNull() || connection.isEmpty()) continue;
            const auto id = printer.value("id").toString();
            listed.insert(id);
            names[id] = printer.value("name").toString();
            const auto link = links.find(id);
            // A changed connection starts again from scratch.
            if (link != links.end() && !link->second->ended() && link->second->connection() == connection) continue;
            spawn(printer);
        }
        for (auto it = links.begin(); it != links.end();) {
            if (listed.contains(it->first)) ++it;
            else {
                qInfo().noquote() << "Dropping" << it->first << "- no longer in the organization";
                it = links.erase(it);
            }
        }
        for (auto it = names.begin(); it != names.end();)
            it = listed.contains(it->first) ? std::next(it) : names.erase(it);
        report();
    });
}

void LinkService::spawn(const QJsonObject &printer)
{
    const auto id = printer.value("id").toString();
    auto &link = links[id];
    link = std::make_unique<PrinterLink>(printer, account, socketUrl);
    link->changed = [this] { report(); };
    link->taskEvent = [this](const QJsonObject &event) { if (taskEvent) taskEvent(event); };
    link->start();
}

void LinkService::scheduleListing()
{
    nextListingAt = QDateTime::currentMSecsSinceEpoch() + qint64(checkMs) * checksPerListing;
    // Before the first listing, the app keeps showing that Link is looking for printers.
    if (hasReported) report();
}
