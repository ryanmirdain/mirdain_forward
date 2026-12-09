#include "link/LinkService.h"
#include "app/Account.h"
#include "link/LinkStatus.h"
#include "printers/PrinterSender.h"

#include <QDebug>
#include <QJsonArray>
#include <QSet>

#include <stdexcept>

static constexpr int cycleMs = 5 * 60 * 1000;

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
    cycle.setInterval(cycleMs);
    connect(&cycle, &QTimer::timeout, this, [this] { refresh(); });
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
    refresh();
    cycle.start();
    organizationSocket.start();
}

QJsonArray LinkService::printers() const
{
    QJsonArray printers;
    for (const auto &[id, entry] : entries) {
        const auto link = links.find(id);
        const auto linked = link != links.end();
        printers.append(QJsonObject{{"id", id}, {"name", entry.name},
            {"state", linked ? link->second->state() : entry.state}, {"detail", linked ? link->second->detail() : entry.detail}});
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
    const auto path = QString("/api/v1/client/organizations/%1/printers").arg(organization);
    account.request("GET", path, {}, [this](int status, const QJsonDocument &body) {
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
            entries[id].name = printer.value("name").toString();
            const auto link = links.find(id);
            if (link != links.end()) {
                // A changed connection is probed again from scratch.
                if (link->second->connection() == connection) continue;
                links.erase(link);
            }
            if (!probes.count(id)) probe(printer);
        }
        for (auto it = links.begin(); it != links.end();) {
            if (listed.contains(it->first)) ++it;
            else {
                qInfo().noquote() << "Dropping" << it->first << "- no longer in the organization";
                it = links.erase(it);
            }
        }
        for (auto it = entries.begin(); it != entries.end();)
            it = listed.contains(it->first) ? std::next(it) : entries.erase(it);
        report();
    });
}

void LinkService::probe(const QJsonObject &printer)
{
    const auto id = printer.value("id").toString();
    const auto name = printer.value("name").toString();
    const auto connection = printer.value("overrides").toObject().value("mirdain_connection").toObject();
    std::unique_ptr<PrinterProbe> created;
    try {
        created = PrinterSender::create(connection.value("protocol").toString())->createProbe(connection);
    } catch (const std::exception &error) {
        qWarning().noquote() << name << "can’t be probed:" << error.what();
        entries[id].state = LinkStatus::NotConnected;
        entries[id].detail = QString("Its connection settings can’t be checked: %1").arg(error.what());
        return;
    }
    entries[id].state = LinkStatus::Checking;
    entries[id].detail.clear();
    auto *probe = created.get();
    probes[id] = std::move(created);
    connect(probe, &PrinterProbe::finished, this, [this, id, name, printer](const ProbeResult &result) {
        qInfo().noquote() << name << "probe:" << result.outcomeName() << "-" << result.detail;
        // Only a printer the probe confirms gets a connection; one this protocol can't identify
        // might be another device at that address.
        if (result.outcome == ProbeResult::Outcome::Confirmed) {
            auto link = std::make_unique<PrinterLink>(printer, account, socketUrl);
            link->changed = [this] { report(); };
            link->taskEvent = [this](const QJsonObject &event) { if (taskEvent) taskEvent(event); };
            links[id] = std::move(link);
            links[id]->start();
        } else if (entries.count(id)) {
            entries[id].state = LinkStatus::NotConnected;
            entries[id].detail = result.detail;
        }
        // Deleted later: this runs inside the probe's own signal.
        probes[id].release()->deleteLater();
        probes.erase(id);
        report();
    });
    probe->start();
}
