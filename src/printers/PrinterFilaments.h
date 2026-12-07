#pragma once

#include <QJsonArray>
#include <QObject>
#include <QString>

// One read of a printer's loaded spools. Constructing a query does not connect.
// completed receives mirdain_server's PrinterFilamentUnit list: [{"id": "0" | null,
// "ams_type": 1 | null, "filaments": [{"slot_id": "0", "material_id": "GFA00" | null,
// "color": "#RRGGBB" | null, "extruder": 0 | null}]}].
class PrinterFilaments : public QObject {
    Q_OBJECT

public:
    virtual void start() = 0;

signals:
    void completed(const QJsonArray &units);
    void failed(const QString &message);
};
