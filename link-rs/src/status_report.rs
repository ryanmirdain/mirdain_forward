//! A monitor's status() as the mirdain:status_update message a paired printer sends
//! (StatusReport.cpp): {printer_state, capabilities, flags}, with printer_state in
//! mirdain_printer_client's shape. preparing: a task is downloading or being sent to the printer,
//! reported as the status "preparing" until the printer starts it.

use crate::json::J;
use serde_json::{json, Value};

// Mirdain's printer statuses for the monitor's states (Bambu's gcode_state names).
fn printer_status(status: &Value, preparing: bool) -> &'static str {
    if !status.at("connected").flag() {
        return "error";
    }
    let state = status.at("state").text();
    if preparing && state != "RUNNING" && state != "PREPARE" && state != "PAUSE" {
        return "preparing";
    }
    match state {
        "RUNNING" => "printing",
        "PREPARE" => "starting",
        "PAUSE" => "paused",
        // FAILED is the last job's end (a cancel shows as one too), not the printer's: it's idle,
        // and a printer error shows in status_detail.
        _ => "idle",
    }
}

pub fn status_report(monitor_status: &Value, preparing: bool) -> Value {
    let connected = monitor_status.at("connected").flag();
    let job = monitor_status.at("job");
    let temperatures = monitor_status.at("temperatures");
    let name = job.at("name").text();
    let file = job.at("file").text();
    let error = monitor_status.at("error").text();
    let reported_job = if !name.is_empty() || !file.is_empty() {
        let id = if file.is_empty() { name } else { file };
        json!({"job_id": id, "filename": id, "part_name": if name.is_empty() { Value::Null } else { json!(name) }})
    } else {
        Value::Null
    };
    let detail = if error.is_empty() {
        Value::Null
    } else if connected {
        json!(error)
    } else {
        json!(format!("Mirdain Forward can’t reach the printer: {error}"))
    };
    let printer_state = json!({
        "status": printer_status(monitor_status, preparing),
        "status_detail": detail,
        "job": reported_job,
        "viewing_tier": "none",
        "part_count": 0,
        "parts": [],
        "heatbed_temp": temperatures.at("bed"),
        "nozzle_temp": temperatures.at("nozzle"),
        "filaments": if connected { monitor_status.at("filaments").clone() } else { Value::Null },
        "percent_completed": job.at("progress"),
    });
    // The commands the printer's state allows, which the printer link answers.
    let state = monitor_status.at("state").text();
    let capabilities = if connected && (state == "RUNNING" || state == "PREPARE") {
        json!(["pause_print", "cancel_print"])
    } else if connected && state == "PAUSE" {
        json!(["resume_print", "cancel_print"])
    } else {
        json!([])
    };
    json!({"printer_state": printer_state, "capabilities": capabilities, "flags": []})
}
