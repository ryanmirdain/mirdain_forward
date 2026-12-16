#pragma once

#include <QJsonObject>
#include <QString>

class AppConfig {
public:
    // Forward's settings, printers.json; Mirdain Forward Link keeps its own Link token in link.json beside it.
    explicit AppConfig(const QString &fileName = "printers.json");
    QJsonObject section(const QString &name) const;
    void setSection(const QString &name, const QJsonObject &value);
    // Forgets every section, as signing out does.
    void clear();

private:
    void save(const QJsonObject &updated);

    QString path;
    QJsonObject data;
};
