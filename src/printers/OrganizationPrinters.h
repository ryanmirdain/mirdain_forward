#pragma once

#include <QJsonArray>
#include <QList>
#include <QString>

class AppConfig;

// The organization's printers that have a connection (overrides.mirdain_connection), for Gwaith
// drop targets and Explorer's Send to Gwaith menu. Kept in Forward's settings (section
// "organization_printers", {id: name}) so they are there before the first reload after launch.
class OrganizationPrinters {
public:
    explicit OrganizationPrinters(AppConfig &config);
    // Replaces them with /organizations/{id}/printers.
    void replaceWithOrganization(const QJsonArray &orgPrinters);
    struct Entry { QString id; QString name; };
    // By name.
    QList<Entry> entries() const;

private:
    AppConfig &config;
};
