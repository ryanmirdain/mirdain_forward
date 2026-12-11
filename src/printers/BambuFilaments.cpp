#include "printers/BambuFilaments.h"

#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <tuple>
#include <utility>

static QString idString(const QJsonValue &value)
{
    return value.toVariant().toString();
}

// Largest CIE76 delta E between a binding's color and a same-type spool used in its place
// (mirdain_printer_client filament_mapping.MAX_COLOR_DISTANCE).
static constexpr double maxColorDistance = 15;

// CIELAB (D65) of a #RRGGBB color.
static std::array<double, 3> lab(const QString &color)
{
    const auto linear = [](double channel) {
        channel /= 255;
        return channel <= 0.04045 ? channel / 12.92 : std::pow((channel + 0.055) / 1.055, 2.4);
    };
    const double r = linear(color.mid(1, 2).toInt(nullptr, 16));
    const double g = linear(color.mid(3, 2).toInt(nullptr, 16));
    const double b = linear(color.mid(5, 2).toInt(nullptr, 16));
    const auto f = [](double value) {
        return value > 216.0 / 24389 ? std::cbrt(value) : (24389.0 / 27 * value + 16) / 116;
    };
    const double x = f((0.4124 * r + 0.3576 * g + 0.1805 * b) / 0.95047);
    const double y = f(0.2126 * r + 0.7152 * g + 0.0722 * b);
    const double z = f((0.0193 * r + 0.1192 * g + 0.9505 * b) / 1.08883);
    return {116 * y - 16, 500 * (x - y), 200 * (y - z)};
}

static double colorDistance(const QString &first, const QString &second)
{
    const auto a = lab(first), b = lab(second);
    return std::sqrt(std::pow(a[0] - b[0], 2) + std::pow(a[1] - b[1], 2) + std::pow(a[2] - b[2], 2));
}

// Same filament type ignoring case, counting a finish as its base type: PLA matches
// "PLA Matte" but not PLA-CF (mirdain_printer_client filament_mapping.same_type).
static bool sameType(QString first, QString second)
{
    if (first.isEmpty() || second.isEmpty()) return false;
    first = first.toCaseFolded();
    second = second.toCaseFolded();
    return first == second || first.startsWith(second + ' ') || second.startsWith(first + ' ');
}

// Status deltas may contain only one AMS/tray or a subset of its fields
// (mirdain_printer_client BambuBackend._merge_inventory).
QJsonValue BambuFilaments::merge(const QJsonValue &previous, const QJsonValue &update)
{
    if (update.isObject()) {
        const auto object = update.toObject();
        // An ID-only tray explicitly has no material configuration.
        if (object.size() == 1 && object.contains("id")) return object;
        auto merged = previous.toObject();
        for (auto it = object.begin(); it != object.end(); ++it)
            merged.insert(it.key(), merge(merged.value(it.key()), it.value()));
        return merged;
    }
    const auto array = update.toArray();
    if (update.isArray() && !array.isEmpty() && std::all_of(array.begin(), array.end(),
            [](const QJsonValue &item) { return item.isObject() && item.toObject().contains("id"); })) {
        auto merged = previous.toArray();
        for (const auto &item : array) {
            const auto id = idString(item.toObject().value("id"));
            const auto existing = std::find_if(merged.begin(), merged.end(),
                [&id](const QJsonValue &entry) { return idString(entry.toObject().value("id")) == id; });
            if (existing == merged.end()) merged.append(item);
            else *existing = merge(*existing, item);
        }
        return merged;
    }
    return update;
}

// Port of mirdain_printer_client BambuBackend._filament_units.
QJsonArray BambuFilaments::units(const QJsonObject &inventory, const QString &model)
{
    const auto filament = [](const QJsonObject &tray, const QJsonValue &extruder) {
        const auto color = tray.value("tray_color").toString();
        const auto material = tray.value("tray_info_idx").toString();
        const auto type = tray.value("tray_type").toString();
        return QJsonObject{{"slot_id", idString(tray.value("id"))},
            {"material_id", material.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(material)},
            {"type", type.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(type)},
            {"color", (color.size() == 6 || color.size() == 8) && color != "00000000"
                ? QJsonValue("#" + color.left(6).toUpper()) : QJsonValue(QJsonValue::Null)},
            {"extruder", extruder}};
    };
    const auto hex = [](const QJsonValue &value) { return value.toString().toULongLong(nullptr, 16); };
    // Every spool on a single-nozzle printer feeds extruder 0, whatever the AMS info bits say:
    // P1S firmware can report them as unassigned (0xE), which no slice filament would match.
    static const QSet<QString> singleNozzle{"Bambu Lab A1", "Bambu Lab A1 mini", "Bambu Lab H2S",
        "Bambu Lab P1P", "Bambu Lab P1S", "Bambu Lab P2S", "Bambu Lab X1", "Bambu Lab X1 Carbon", "Bambu Lab X1E"};
    const bool single = singleNozzle.contains(model);
    QList<QJsonObject> result;

    const auto amsReport = inventory.value("ams").toObject();
    for (const auto &entry : amsReport.value("ams").toArray()) {
        const auto ams = entry.toObject();
        const int amsId = idString(ams.value("id")).toInt();
        const bool hasInfo = ams.contains("info");
        const auto info = hex(ams.value("info"));
        // Bambu encodes AMS type in bits 0..3 and extruder in bits 8..11.
        QJsonValue extruder = QJsonValue::Null;
        if (single) {
            extruder = 0;
        } else if (hasInfo) {
            const int bits = (info >> 8) & 0xF;
            if (bits != 0xE && bits != 0xF) extruder = bits; // Shared/switchable or disconnected otherwise.
        }
        const int amsType = hasInfo ? int(info & 0xF) : 1;
        // AMS HT IDs start at 128; mixed AMS Lite uses separate presence bits.
        const int amsBit = amsType == 5 ? 12 : (amsId >= 128 ? 4 + amsId - 128 : amsId);
        if (amsReport.contains("ams_exist_bits") && !(hex(amsReport.value("ams_exist_bits")) & (1ull << amsBit)))
            continue;
        QJsonArray filaments;
        for (const auto &trayEntry : ams.value("tray").toArray()) {
            const auto tray = trayEntry.toObject();
            const int slot = idString(tray.value("id")).toInt();
            const int trayBit = amsType == 5 ? 24 + slot : (amsId >= 128 ? 16 + amsId - 128 : amsId * 4 + slot);
            if (amsReport.contains("tray_exist_bits")) {
                if (!(hex(amsReport.value("tray_exist_bits")) & (1ull << trayBit))) continue;
            } else if (tray.value("tray_type").toString().isEmpty()) {
                continue;
            }
            filaments.append(filament(tray, extruder));
        }
        // The unit's extruder too, so an AMS with no spools still shows which extruder it feeds.
        result.append({{"id", QString::number(amsId)}, {"ams_type", amsType}, {"extruder", extruder}, {"filaments", filaments}});
    }

    QJsonArray external;
    if (inventory.contains("vir_slot")) {
        for (const auto &entry : inventory.value("vir_slot").toArray()) {
            const auto tray = entry.toObject();
            if (tray.value("tray_type").toString().isEmpty()) continue;
            const auto id = idString(tray.value("id"));
            external.append(filament(tray, single ? QJsonValue(0)
                : id == "255" ? QJsonValue(0) : id == "254" ? QJsonValue(1) : QJsonValue(QJsonValue::Null)));
        }
    } else {
        const auto tray = inventory.value("vt_tray").toObject();
        if (!tray.value("tray_type").toString().isEmpty()) external.append(filament(tray, 0));
    }
    if (!external.isEmpty()) result.append({{"id", QJsonValue::Null}, {"filaments", external}});

    const auto unitKey = [](const QJsonObject &unit) {
        const auto id = unit.value("id");
        return id.isNull() ? -1 : id.toString().toInt();
    };
    std::sort(result.begin(), result.end(), [&](const QJsonObject &a, const QJsonObject &b) { return unitKey(a) < unitKey(b); });
    QJsonArray sorted;
    for (auto unit : result) {
        QList<QJsonObject> filaments;
        for (const auto &item : unit.value("filaments").toArray()) filaments.append(item.toObject());
        std::sort(filaments.begin(), filaments.end(), [](const QJsonObject &a, const QJsonObject &b) {
            return a.value("slot_id").toString().toInt() < b.value("slot_id").toString().toInt();
        });
        QJsonArray ordered;
        for (const auto &item : filaments) ordered.append(item);
        unit.insert("filaments", ordered);
        sorted.append(unit);
    }
    return sorted;
}

// Port of mirdain_printer_client filament_mapping.resolve_filament_mapping.
BambuAmsMapping BambuFilaments::resolve(const QByteArray &bindingsJson, const QJsonArray &units,
    const QJsonObject &colorOverrides)
{
    static const QRegularExpression hexColor("^#[0-9a-fA-F]{6}$");
    const auto isInt = [](const QJsonValue &value) { return value.isDouble() && value.toDouble() == value.toInt(); };
    const auto invalid = [](const QString &reason) {
        return std::runtime_error(("Cannot read filament requirements: " + reason).toStdString());
    };
    const auto metadata = QJsonDocument::fromJson(bindingsJson).object();
    if (metadata.value("version").toInt() != 3) throw invalid("Unsupported filament binding version");
    const auto bindings = metadata.value("filament_bindings").toArray();
    if (bindings.isEmpty()) throw invalid("No filament requirements in the print file");
    const auto countValue = metadata.value("filament_count");
    const int count = countValue.toInt();
    if (!isInt(countValue) || count <= 0 || count > 256) throw invalid("Invalid filament count or duplicate indices");
    QSet<int> indices;
    for (const auto &entry : bindings) {
        const auto binding = entry.toObject();
        const auto index = binding.value("filament_index");
        if (!isInt(index) || index.toInt() < 0) throw invalid("Invalid filament indices");
        if (index.toInt() >= count || indices.contains(index.toInt())) throw invalid("Invalid filament count or duplicate indices");
        indices.insert(index.toInt());
        if (binding.value("material_id").toString().isEmpty()) throw invalid("Missing filament material ID");
        const auto color = binding.value("color");
        if (!color.isNull() && !hexColor.match(color.toString()).hasMatch()) throw invalid("Invalid filament color");
        if (!isInt(binding.value("extruder")) || binding.value("extruder").toInt() < 0) throw invalid("Invalid filament extruder");
    }
    for (auto it = colorOverrides.begin(); it != colorOverrides.end(); ++it) {
        bool ok = false;
        const int index = it.key().toInt(&ok);
        if (!ok || QString::number(index) != it.key() || !indices.contains(index))
            throw std::runtime_error("Task color override references an unknown slice filament");
        if (!hexColor.match(it.value().toString()).hasMatch())
            throw std::runtime_error("Task color overrides must be #RRGGBB colors");
    }

    // Stable fallback when multiple spools satisfy the same requirements: AMS units by ID, then
    // external spools, each by slot.
    QList<std::pair<QJsonObject, QJsonObject>> spools;
    bool useAms = false;
    for (const auto &unitEntry : units) {
        const auto unit = unitEntry.toObject();
        useAms = useAms || !unit.value("id").isNull();
        for (const auto &filament : unit.value("filaments").toArray()) spools.append({unit, filament.toObject()});
    }
    const auto slotKey = [](const std::pair<QJsonObject, QJsonObject> &slot) {
        const auto id = slot.first.value("id");
        return std::make_tuple(id.isNull(), id.isNull() ? 0 : id.toString().toInt(),
            slot.second.value("slot_id").toString().toInt());
    };
    std::stable_sort(spools.begin(), spools.end(), [&](const auto &a, const auto &b) { return slotKey(a) < slotKey(b); });

    QJsonArray mapping, mapping2;
    for (int i = 0; i < count; ++i) {
        mapping.append(-1);
        mapping2.append(QJsonObject{{"ams_id", 255}, {"slot_id", 255}});
    }
    for (const auto &entry : bindings) {
        const auto binding = entry.toObject();
        const int index = binding.value("filament_index").toInt();
        const auto material = binding.value("material_id").toString();
        const auto color = colorOverrides.value(QString::number(index)).toString(binding.value("color").toString()).toUpper();
        const int extruder = binding.value("extruder").toInt();
        const auto onExtruder = [&](const QJsonObject &filament) {
            return isInt(filament.value("extruder")) && filament.value("extruder").toInt() == extruder;
        };
        auto match = std::find_if(spools.begin(), spools.end(), [&](const auto &slot) {
            const auto &filament = slot.second;
            return filament.value("material_id").toString() == material
                && filament.value("color").toString().toUpper() == color && onExtruder(filament);
        });
        // Else the closest-colored spool of the binding's type, if close enough. Bindings without a
        // type (slices from before they recorded one) or a color need the exact material.
        const auto type = binding.value("type").toString();
        if (match == spools.end() && !type.isEmpty() && !color.isEmpty()) {
            double best = maxColorDistance;
            for (auto it = spools.begin(); it != spools.end(); ++it) {
                const auto &filament = it->second;
                const auto spoolColor = filament.value("color").toString();
                if (!onExtruder(filament) || spoolColor.isEmpty() || !sameType(filament.value("type").toString(), type))
                    continue;
                const double distance = colorDistance(spoolColor, color);
                if (distance <= best && (match == spools.end() || distance < best)) {
                    best = distance;
                    match = it;
                }
            }
        }
        if (match == spools.end()) {
            // No loaded spool matches: trust the plate's own layout, filament N on tray N, but only
            // onto a loaded tray. A P1S sent to an empty tray heats up, then waits for it forever.
            const bool loaded = std::any_of(spools.begin(), spools.end(), [index](const auto &slot) {
                const auto id = slot.first.value("id");
                return !id.isNull() && id.toString().toInt() == index / 4
                    && slot.second.value("slot_id").toString().toInt() == index % 4;
            });
            if (useAms && !loaded)
                throw std::runtime_error(QString("Filament %1 (%2 %3): no loaded spool matches it, and AMS %4 slot %5 "
                    "is empty. Load it, or set the printer's spools in Mirdain to what is loaded.")
                    .arg(index + 1).arg(type.isEmpty() ? material : type, color.isEmpty() ? "any color" : color)
                    .arg(index / 4 + 1).arg(index % 4 + 1).toStdString());
            mapping[index] = index;
            mapping2[index] = QJsonObject{{"ams_id", index / 4}, {"slot_id", index % 4}};
            continue;
        }
        const auto &[unit, filament] = *match;
        const int slot = filament.value("slot_id").toString().toInt();
        if (unit.value("id").isNull()) {
            // New mapping identifies an external spool by its virtual AMS ID.
            mapping2[index] = QJsonObject{{"ams_id", slot}, {"slot_id", 0}};
            continue;
        }
        const int ams = unit.value("id").toString().toInt();
        const int amsType = unit.value("ams_type").toInt();
        int tray;
        if (amsType == 5) tray = 24 + slot;
        else if (amsType == 4) tray = ams + slot;
        else if (amsType >= 1 && amsType <= 3) tray = ams * 4 + slot;
        else throw std::runtime_error(QString("Unsupported AMS type %1 on unit %2").arg(amsType).arg(ams).toStdString());
        mapping[index] = tray;
        mapping2[index] = QJsonObject{{"ams_id", ams}, {"slot_id", slot}};
    }
    if (!useAms) {
        mapping = {};
        for (int i = 0; i < count; ++i) mapping.append(254);
        mapping2 = {};
    }
    return {useAms, mapping, mapping2};
}
