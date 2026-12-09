#include "printers/OrganizationPrinters.h"
#include "app/AppConfig.h"

#include <QJsonObject>

#include <algorithm>

OrganizationPrinters::OrganizationPrinters(AppConfig &config) : config(config) {}

void OrganizationPrinters::replaceWithOrganization(const QJsonArray &orgPrinters)
{
    QJsonObject printers;
    for (const auto &value : orgPrinters) {
        const auto printer = value.toObject();
        if (printer.value("overrides").toObject().value("mirdain_connection").toObject().isEmpty()) continue;
        printers.insert(printer.value("id").toString(), printer.value("name").toString());
    }
    config.setSection("organization_printers", printers);
}

QList<OrganizationPrinters::Entry> OrganizationPrinters::entries() const
{
    QList<Entry> result;
    const auto printers = config.section("organization_printers");
    for (auto it = printers.constBegin(); it != printers.constEnd(); ++it) result.append({it.key(), it.value().toString()});
    std::sort(result.begin(), result.end(), [](const Entry &a, const Entry &b) { return a.name < b.name; });
    return result;
}
