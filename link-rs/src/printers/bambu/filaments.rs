//! A Bambu printer's loaded spools and the start command's filament fields (BambuFilaments.cpp).

use crate::json::{parse, J};
use serde_json::{json, Map, Value};
use std::collections::HashSet;

/// Bambu start-command filament fields for one sliced plate.
#[derive(Clone, Debug, Default)]
pub struct AmsMapping {
    pub use_ams: bool,
    /// One tray ID per slice filament; -1 for unused or external.
    pub ams_mapping: Vec<Value>,
    /// [{"ams_id", "slot_id"}] per slice filament; empty without AMS.
    pub ams_mapping2: Vec<Value>,
}

/// QVariant::toString of a JSON value: the string, a number as Qt writes it, or "".
pub fn id_string(value: &Value) -> String {
    match value {
        Value::String(text) => text.clone(),
        Value::Number(number) => {
            let n = number.as_f64().unwrap_or(0.0);
            if n.fract() == 0.0 && n.abs() < 1e15 { format!("{}", n as i64) } else { format!("{n}") }
        }
        Value::Bool(flag) => flag.to_string(),
        _ => String::new(),
    }
}

/// QString::toInt: the whole string as a decimal int, or 0.
fn to_int(text: &str) -> i64 {
    text.trim().parse::<i32>().map(i64::from).unwrap_or(0)
}

fn is_int(value: &Value) -> bool {
    value.as_f64().is_some_and(|n| n.fract() == 0.0 && n >= i32::MIN as f64 && n <= i32::MAX as f64)
}

// Largest CIE76 delta E between a binding's color and a same-type spool used in its place
// (mirdain_printer_client filament_mapping.MAX_COLOR_DISTANCE).
const MAX_COLOR_DISTANCE: f64 = 15.0;

fn channel(color: &str, at: usize) -> f64 {
    color.get(at..at + 2).and_then(|hex| u8::from_str_radix(hex, 16).ok()).unwrap_or(0) as f64
}

// CIELAB (D65) of a #RRGGBB color.
fn lab(color: &str) -> [f64; 3] {
    let linear = |c: f64| {
        let c = c / 255.0;
        if c <= 0.04045 { c / 12.92 } else { ((c + 0.055) / 1.055).powf(2.4) }
    };
    let (r, g, b) = (linear(channel(color, 1)), linear(channel(color, 3)), linear(channel(color, 5)));
    let f = |v: f64| if v > 216.0 / 24389.0 { v.cbrt() } else { (24389.0 / 27.0 * v + 16.0) / 116.0 };
    let x = f((0.4124 * r + 0.3576 * g + 0.1805 * b) / 0.95047);
    let y = f(0.2126 * r + 0.7152 * g + 0.0722 * b);
    let z = f((0.0193 * r + 0.1192 * g + 0.9505 * b) / 1.08883);
    [116.0 * y - 16.0, 500.0 * (x - y), 200.0 * (y - z)]
}

fn color_distance(first: &str, second: &str) -> f64 {
    let (a, b) = (lab(first), lab(second));
    ((a[0] - b[0]).powi(2) + (a[1] - b[1]).powi(2) + (a[2] - b[2]).powi(2)).sqrt()
}

// Same filament type ignoring case, counting a finish as its base type: PLA matches "PLA Matte"
// but not PLA-CF (mirdain_printer_client filament_mapping.same_type).
fn same_type(first: &str, second: &str) -> bool {
    if first.is_empty() || second.is_empty() {
        return false;
    }
    let (first, second) = (first.to_lowercase(), second.to_lowercase());
    first == second || first.starts_with(&format!("{second} ")) || second.starts_with(&format!("{first} "))
}

/// Merges a status delta into a previous "ams", "vt_tray", or "vir_slot" report: deltas may contain
/// only one AMS/tray or a subset of its fields (mirdain_printer_client BambuBackend._merge_inventory).
pub fn merge(previous: &Value, update: &Value) -> Value {
    if let Some(object) = update.as_object() {
        // An ID-only tray explicitly has no material configuration.
        if object.len() == 1 && object.contains_key("id") {
            return update.clone();
        }
        let mut merged = previous.as_object().cloned().unwrap_or_default();
        for (key, value) in object {
            let next = merge(merged.get(key).unwrap_or(&Value::Null), value);
            merged.insert(key.clone(), next);
        }
        return Value::Object(merged);
    }
    if let Some(array) = update.as_array() {
        if !array.is_empty() && array.iter().all(|item| item.as_object().is_some_and(|o| o.contains_key("id"))) {
            let mut merged = previous.as_array().cloned().unwrap_or_default();
            for item in array {
                let id = id_string(item.at("id"));
                match merged.iter_mut().find(|entry| id_string(entry.at("id")) == id) {
                    Some(existing) => *existing = merge(existing, item),
                    None => merged.push(item.clone()),
                }
            }
            return Value::Array(merged);
        }
    }
    update.clone()
}

fn hex(value: &Value) -> u64 {
    u64::from_str_radix(value.text(), 16).unwrap_or(0)
}

fn bit(bits: u64, at: i64) -> bool {
    at >= 0 && at < 64 && bits & (1u64 << at) != 0
}

/// A Bambu printer's loaded spools (AMS units and external spools) from its LAN MQTT reports, in
/// mirdain_server's PrinterFilamentUnit format, as mirdain_printer_client's telemetry. model is the
/// slicer's printer_model, e.g. "Bambu Lab P1S"; it fills in extruders for firmware that omits AMS
/// info bits. Port of mirdain_printer_client BambuBackend._filament_units.
pub fn units(inventory: &Map<String, Value>, model: &str) -> Value {
    let filament = |tray: &Value, extruder: Value| {
        let color = tray.at("tray_color").text();
        let material = tray.at("tray_info_idx").text();
        let kind = tray.at("tray_type").text();
        let length = color.chars().count();
        json!({
            "slot_id": id_string(tray.at("id")),
            "material_id": if material.is_empty() { Value::Null } else { json!(material) },
            "type": if kind.is_empty() { Value::Null } else { json!(kind) },
            "color": if (length == 6 || length == 8) && color != "00000000" {
                json!(format!("#{}", color.chars().take(6).collect::<String>().to_uppercase()))
            } else { Value::Null },
            "extruder": extruder,
        })
    };
    // Every spool on a single-nozzle printer feeds extruder 0, whatever the AMS info bits say: P1S
    // firmware can report them as unassigned (0xE), which no slice filament would match.
    let single = [
        "Bambu Lab A1",
        "Bambu Lab A1 mini",
        "Bambu Lab H2S",
        "Bambu Lab P1P",
        "Bambu Lab P1S",
        "Bambu Lab P2S",
        "Bambu Lab X1",
        "Bambu Lab X1 Carbon",
        "Bambu Lab X1E",
    ]
    .contains(&model);
    let mut result: Vec<Value> = Vec::new();

    let ams_report = inventory.get("ams").unwrap_or(&Value::Null);
    for ams in ams_report.at("ams").items() {
        let ams_id = to_int(&id_string(ams.at("id")));
        let has_info = ams.get("info").is_some();
        let info = hex(ams.at("info"));
        // Bambu encodes AMS type in bits 0..3 and extruder in bits 8..11.
        let extruder = if single {
            json!(0)
        } else if has_info {
            let bits = (info >> 8) & 0xF;
            // Shared/switchable or disconnected otherwise.
            if bits != 0xE && bits != 0xF { json!(bits) } else { Value::Null }
        } else {
            Value::Null
        };
        let ams_type = if has_info { (info & 0xF) as i64 } else { 1 };
        // AMS HT IDs start at 128; mixed AMS Lite uses separate presence bits.
        let ams_bit = if ams_type == 5 { 12 } else if ams_id >= 128 { 4 + ams_id - 128 } else { ams_id };
        if ams_report.get("ams_exist_bits").is_some() && !bit(hex(ams_report.at("ams_exist_bits")), ams_bit) {
            continue;
        }
        let mut filaments = Vec::new();
        for tray in ams.at("tray").items() {
            let slot = to_int(&id_string(tray.at("id")));
            let tray_bit = if ams_type == 5 { 24 + slot } else if ams_id >= 128 { 16 + ams_id - 128 } else { ams_id * 4 + slot };
            if ams_report.get("tray_exist_bits").is_some() {
                if !bit(hex(ams_report.at("tray_exist_bits")), tray_bit) {
                    continue;
                }
            } else if tray.at("tray_type").text().is_empty() {
                continue;
            }
            filaments.push(filament(tray, extruder.clone()));
        }
        // The unit's extruder too, so an AMS with no spools still shows which extruder it feeds.
        result.push(json!({"id": ams_id.to_string(), "ams_type": ams_type, "extruder": extruder, "filaments": filaments}));
    }

    let mut external = Vec::new();
    if let Some(slots) = inventory.get("vir_slot") {
        for tray in slots.items() {
            if tray.at("tray_type").text().is_empty() {
                continue;
            }
            let id = id_string(tray.at("id"));
            let extruder = if single || id == "255" {
                json!(0)
            } else if id == "254" {
                json!(1)
            } else {
                Value::Null
            };
            external.push(filament(tray, extruder));
        }
    } else {
        let tray = inventory.get("vt_tray").unwrap_or(&Value::Null);
        if !tray.at("tray_type").text().is_empty() {
            external.push(filament(tray, json!(0)));
        }
    }
    if !external.is_empty() {
        result.push(json!({"id": Value::Null, "filaments": external}));
    }

    let unit_key = |unit: &Value| if unit.at("id").is_null() { -1 } else { to_int(unit.at("id").text()) };
    result.sort_by_key(|unit| unit_key(unit));
    for unit in &mut result {
        let mut filaments = unit.at("filaments").items().to_vec();
        filaments.sort_by_key(|f| to_int(f.at("slot_id").text()));
        unit["filaments"] = Value::Array(filaments);
    }
    Value::Array(result)
}

/// Matches the plate's Metadata/mirdain_filament_bindings.json against units() by material, color
/// and extruder, falling back to filament N on tray N for a filament with no match. color_overrides
/// maps a filament index ("0") to a #RRGGBB color. Port of mirdain_printer_client
/// filament_mapping.resolve_filament_mapping.
pub fn resolve(bindings_json: &[u8], units: &Value, color_overrides: &Value) -> Result<AmsMapping, String> {
    let hex_color = |text: &str| text.len() == 7 && text.starts_with('#') && text[1..].chars().all(|c| c.is_ascii_hexdigit());
    let invalid = |reason: &str| format!("Cannot read filament requirements: {reason}");
    let metadata = parse(bindings_json);
    if metadata.at("version").int() != 3 {
        return Err(invalid("Unsupported filament binding version"));
    }
    let bindings = metadata.at("filament_bindings").items();
    if bindings.is_empty() {
        return Err(invalid("No filament requirements in the print file"));
    }
    let count_value = metadata.at("filament_count");
    let count = count_value.int();
    if !is_int(count_value) || count <= 0 || count > 256 {
        return Err(invalid("Invalid filament count or duplicate indices"));
    }
    let mut indices = HashSet::new();
    for binding in bindings {
        let index = binding.at("filament_index");
        if !is_int(index) || index.int() < 0 {
            return Err(invalid("Invalid filament indices"));
        }
        if index.int() >= count || indices.contains(&index.int()) {
            return Err(invalid("Invalid filament count or duplicate indices"));
        }
        indices.insert(index.int());
        if binding.at("material_id").text().is_empty() {
            return Err(invalid("Missing filament material ID"));
        }
        let color = binding.at("color");
        if !color.is_null() && !hex_color(color.text()) {
            return Err(invalid("Invalid filament color"));
        }
        if !is_int(binding.at("extruder")) || binding.at("extruder").int() < 0 {
            return Err(invalid("Invalid filament extruder"));
        }
    }
    for (key, value) in color_overrides.members() {
        let index = key.parse::<i64>().ok();
        if index.is_none_or(|index| index.to_string() != *key || !indices.contains(&index)) {
            return Err("Task color override references an unknown slice filament".into());
        }
        if !hex_color(value.text()) {
            return Err("Task color overrides must be #RRGGBB colors".into());
        }
    }

    // Stable fallback when multiple spools satisfy the same requirements: AMS units by ID, then
    // external spools, each by slot.
    let mut spools: Vec<(&Value, &Value)> = Vec::new();
    let mut use_ams = false;
    for unit in units.items() {
        use_ams = use_ams || !unit.at("id").is_null();
        for filament in unit.at("filaments").items() {
            spools.push((unit, filament));
        }
    }
    let slot_key = |slot: &(&Value, &Value)| {
        let id = slot.0.at("id");
        (id.is_null(), if id.is_null() { 0 } else { to_int(id.text()) }, to_int(slot.1.at("slot_id").text()))
    };
    spools.sort_by_key(|slot| slot_key(slot));

    let count = count as usize;
    let mut mapping = vec![json!(-1); count];
    let mut mapping2 = vec![json!({"ams_id": 255, "slot_id": 255}); count];
    for binding in bindings {
        let index = binding.at("filament_index").int();
        let material = binding.at("material_id").text();
        let override_color = color_overrides.at(&index.to_string());
        let color =
            if override_color.is_string() { override_color.text() } else { binding.at("color").text() }.to_uppercase();
        let extruder = binding.at("extruder").int();
        let on_extruder = |filament: &Value| is_int(filament.at("extruder")) && filament.at("extruder").int() == extruder;
        let mut found = spools.iter().position(|(_, filament)| {
            filament.at("material_id").text() == material
                && filament.at("color").text().to_uppercase() == color
                && on_extruder(filament)
        });
        // Else the closest-colored spool of the binding's type, if close enough. Bindings without a
        // type (slices from before they recorded one) or a color need the exact material.
        let kind = binding.at("type").text();
        if found.is_none() && !kind.is_empty() && !color.is_empty() {
            let mut best = MAX_COLOR_DISTANCE;
            for (at, (_, filament)) in spools.iter().enumerate() {
                let spool_color = filament.at("color").text();
                if !on_extruder(filament) || spool_color.is_empty() || !same_type(filament.at("type").text(), kind) {
                    continue;
                }
                let distance = color_distance(spool_color, &color);
                if distance <= best && (found.is_none() || distance < best) {
                    best = distance;
                    found = Some(at);
                }
            }
        }
        let slot = index as usize;
        let Some(found) = found else {
            // No loaded spool matches: trust the plate's own layout, filament N on tray N, but only
            // onto a loaded tray. A P1S sent to an empty tray heats up, then waits for it forever.
            let loaded = spools.iter().any(|(unit, filament)| {
                !unit.at("id").is_null()
                    && to_int(unit.at("id").text()) == index / 4
                    && to_int(filament.at("slot_id").text()) == index % 4
            });
            if use_ams && !loaded {
                return Err(format!(
                    "Filament {} ({} {}): no loaded spool matches it, and AMS {} slot {} is empty. Load it, or set the printer's spools in Mirdain to what is loaded.",
                    index + 1,
                    if kind.is_empty() { material } else { kind },
                    if color.is_empty() { "any color" } else { &color },
                    index / 4 + 1,
                    index % 4 + 1
                ));
            }
            mapping[slot] = json!(index);
            mapping2[slot] = json!({"ams_id": index / 4, "slot_id": index % 4});
            continue;
        };
        let (unit, filament) = spools[found];
        let spool_slot = to_int(filament.at("slot_id").text());
        if unit.at("id").is_null() {
            // New mapping identifies an external spool by its virtual AMS ID.
            mapping2[slot] = json!({"ams_id": spool_slot, "slot_id": 0});
            continue;
        }
        let ams = to_int(unit.at("id").text());
        let ams_type = unit.at("ams_type").int();
        let tray = match ams_type {
            5 => 24 + spool_slot,
            4 => ams + spool_slot,
            1..=3 => ams * 4 + spool_slot,
            _ => return Err(format!("Unsupported AMS type {ams_type} on unit {ams}")),
        };
        mapping[slot] = json!(tray);
        mapping2[slot] = json!({"ams_id": ams, "slot_id": spool_slot});
    }
    if !use_ams {
        mapping = vec![json!(254); count];
        mapping2 = Vec::new();
    }
    Ok(AmsMapping { use_ams, ams_mapping: mapping, ams_mapping2: mapping2 })
}
