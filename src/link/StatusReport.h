#pragma once

#include <QJsonObject>

// A printer monitor's status() (PrinterMonitor.h) as the mirdain:status_update message a paired
// printer sends: {printer_state, capabilities, flags}, with printer_state in mirdain_printer_client's
// shape (status, status_detail, job, heatbed_temp, nozzle_temp, percent_completed, filaments).
// capabilities lists the commands the printer's state allows: pause_print and cancel_print while
// printing, resume_print and cancel_print while paused. preparing: a task is downloading or being
// sent to the printer, reported as the status "preparing" until the printer starts it.
QJsonObject statusReport(const QJsonObject &monitorStatus, bool preparing = false);
