#pragma once

#include "printers/PrinterFilaments.h"

#include <QJsonObject>
#include <QMqttClient>
#include <QSslConfiguration>
#include <QTimer>

// Bambu start-command filament fields for one sliced plate.
struct BambuAmsMapping {
    bool useAms = false;
    QJsonArray amsMapping;  // One tray ID per slice filament; -1 for unused or external.
    QJsonArray amsMapping2; // [{"ams_id", "slot_id"}] per slice filament; empty without AMS.
};

// Reads a Bambu printer's loaded spools (AMS units and external spools) over LAN MQTT.
// The result matches mirdain_printer_client's telemetry.
class BambuFilaments : public PrinterFilaments {
public:
    // printerModel is the slicer's printer_model, e.g. "Bambu Lab P1S"; it fills in
    // extruders for firmware that omits AMS info bits.
    BambuFilaments(const QJsonObject &connection, const QString &printerModel);
    void start() override;
    static QJsonArray units(const QJsonObject &inventory, const QString &printerModel);
    // Merges a status delta into a previous "ams", "vt_tray", or "vir_slot" report.
    static QJsonValue merge(const QJsonValue &previous, const QJsonValue &update);
    // Matches the plate's Metadata/mirdain_filament_bindings.json against units() by material,
    // color, and extruder, falling back to filament N on tray N for a filament with no match.
    // colorOverrides maps a filament index ("0") to a #RRGGBB color.
    static BambuAmsMapping resolve(const QByteArray &bindingsJson, const QJsonArray &units,
        const QJsonObject &colorOverrides);

private:
    QMqttClient mqtt;
    QTimer timeout;
    QString serial;
    QString printerModel;
    QJsonObject inventory; // Merged "ams", "vt_tray", and "vir_slot" reports.
    QSslConfiguration tls;
    int connectAttempts = 0;
    bool connected = false;
    bool done = false;

    void connectMqtt();
    void receive(const QJsonObject &report);
    void finish(const QString &error = {});
};
