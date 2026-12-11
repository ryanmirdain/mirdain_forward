#include "link/StatusReport.h"

#include <QJsonArray>

// Mirdain's printer statuses for the monitor's states (Bambu's gcode_state names).
static QString printerStatus(const QJsonObject &status, bool preparing)
{
    if (!status.value("connected").toBool()) return "error";
    const auto state = status.value("state").toString();
    if (preparing && state != "RUNNING" && state != "PREPARE" && state != "PAUSE") return "preparing";
    if (state == "RUNNING") return "printing";
    if (state == "PREPARE") return "starting";
    if (state == "PAUSE") return "paused";
    // FAILED is the last job's end (a cancel shows as one too), not the printer's: it's idle, and
    // a printer error shows in status_detail.
    return "idle";
}

QJsonObject statusReport(const QJsonObject &monitorStatus, bool preparing)
{
    const auto connected = monitorStatus.value("connected").toBool();
    const auto job = monitorStatus.value("job").toObject();
    const auto temperatures = monitorStatus.value("temperatures").toObject();
    const auto name = job.value("name").toString(), file = job.value("file").toString();
    const auto error = monitorStatus.value("error").toString();
    QJsonValue reportedJob = QJsonValue::Null;
    if (!name.isEmpty() || !file.isEmpty())
        reportedJob = QJsonObject{{"job_id", file.isEmpty() ? name : file}, {"filename", file.isEmpty() ? name : file},
            {"part_name", name.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(name)}};
    const QJsonObject printerState{
        {"status", printerStatus(monitorStatus, preparing)},
        {"status_detail", error.isEmpty() ? QJsonValue(QJsonValue::Null)
            : QJsonValue(connected ? error : "Mirdain Forward can’t reach the printer: " + error)},
        {"job", reportedJob},
        {"viewing_tier", "none"},
        {"part_count", 0},
        {"parts", QJsonArray{}},
        {"heatbed_temp", temperatures.value("bed")},
        {"nozzle_temp", temperatures.value("nozzle")},
        {"filaments", connected ? monitorStatus.value("filaments") : QJsonValue(QJsonValue::Null)},
        {"percent_completed", job.value("progress")},
    };
    // The commands the printer's state allows, which PrinterLink answers.
    QJsonArray capabilities;
    const auto state = monitorStatus.value("state").toString();
    if (connected && (state == "RUNNING" || state == "PREPARE")) capabilities = {"pause_print", "cancel_print"};
    else if (connected && state == "PAUSE") capabilities = {"resume_print", "cancel_print"};
    return {{"printer_state", printerState}, {"capabilities", capabilities}, {"flags", QJsonArray{}}};
}
