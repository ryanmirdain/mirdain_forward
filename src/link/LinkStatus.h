#pragma once

#include <QString>

// How Mirdain Forward Link tells the app about its printers. The app listens on a local socket
// with this name (per user); Link connects to it and sends one line of compact JSON whenever a
// printer's state changes, with every printer it handles:
//   {"printers": [{"id", "name", "state", "detail", "retry_at"}], "error": "…"}
// state is one of the names below; detail says why, for not_connected, or is empty. retry_at,
// only for not_connected, is when Link tries the printer again, in ms since the epoch; a network
// change or a new listing may try it sooner. error is set while Link can't list the
// organization's printers, and empty otherwise.
//
// As the printer's connection, Link also sends a line for each step of a Mirdain task it prints,
// which the app shows as print notifications. Only sent while the app is listening:
//   {"task": {"id", "printer_id", "printer", "name", "stage", "message", "progress"}}
// name is the plate's file name without its extension, empty until Link knows it. stage is one of
// the Task names below; message is the printer's status while sending, or why a task failed.
// progress is 0 to 1 while downloading or sending, and -1 otherwise.
//
// Link can also show a notice of its own, which shows even while the user is in Forward's slicer
// window, unlike the print notifications. Only sent while the app is listening:
//   {"notice": {"id", "title", "body", "indicator", "progress", "linger"}}
// id is Link's own: a line with the id of a notice still open updates it in place. indicator is
// one of the Indicator names below, or empty for none; progress is 0 to 1 for progress. Without
// linger the notice stays open for later lines; with it, it closes that many milliseconds later,
// at once for 0, or when the user closes it for -1, and a later line with its id opens a new one.
// Open notices close when Link disconnects.
//
// When Mirdain says the organization's printers changed (printers:changed), and after Link's
// organization socket reconnects, Link also sends {"printers_changed": true}, so the app loads
// the organization's printers again.
namespace LinkStatus {
inline const QString SocketName = "mirdain-forward-link";

// Reaching the printer on this network, before connecting it to Mirdain.
inline const QString Checking = "checking";
// Opening Mirdain's connection for the printer, or signing it in.
inline const QString Connecting = "connecting";
// This computer is the printer's connection to Mirdain.
inline const QString Connected = "connected";
// Another Mirdain Forward is the printer's connection; this one takes over if it stops.
inline const QString Standby = "standby";
// The printer didn't answer here, this computer lost the printer, or Mirdain refused or dropped
// the connection.
inline const QString NotConnected = "not_connected";

namespace Indicator {
inline const QString Spinner = "spinner";
inline const QString Progress = "progress";
inline const QString Done = "done";
inline const QString Failed = "failed";
inline const QString Attention = "attention";
}

namespace Task {
// Link claimed the task and is getting its file.
inline const QString Received = "received";
inline const QString Downloading = "downloading";
// Sending the file to the printer and asking it to print.
inline const QString Sending = "sending";
// The printer started the task's print.
inline const QString Printing = "printing";
inline const QString Complete = "complete";
inline const QString Failed = "failed";
inline const QString Cancelled = "cancelled";
}
}
