#pragma once

#include <QJsonObject>
#include <QObject>

// A long-lived connection to one printer that keeps its latest status, and camera frame, in
// memory until it is destroyed. Constructing a monitor does not connect (it may validate the
// connection object and throw std::runtime_error); start() does. After a failed or dropped
// connection the monitor reconnects on its own every 5 seconds until it is destroyed.
//
// status() has the same shape for every printer; a value the printer doesn't report is null:
//   connected      bool: the printer has reported and the connection is up.
//   retrying       bool: reconnecting, or waiting to, after a failed or dropped connection.
//   attempt        int: reconnects since the printer last reported (0 once it reports).
//   error          string | null: the last failure, cleared when the printer reports again.
//   updated_at     ms since the epoch of the printer's last report.
//   state          "IDLE" | "PREPARE" | "RUNNING" | "PAUSE" | "FINISH" | "FAILED": Bambu's
//                  gcode_state names, to which other printers map their own states.
//   job            {name, file, progress (0-100), remaining_minutes, layer, total_layers, stage,
//                  speed_level (1-4, see speed below)}
//   temperatures   {bed, bed_target, nozzle, nozzle_target, chamber} in °C
//   fans           {name: value}, as the printer reports them
//   errors         {print_error, hms}: Bambu's codes; other printers put their error message in
//                  print_error (string or code) and leave hms null
//   filaments      mirdain_server's PrinterFilamentUnit list (see PrinterFilaments.h); [] when
//                  the printer doesn't report loaded spools
//   camera         {connected, image ("data:image/jpeg;base64,…" or null), captured_at, error}
//   capabilities   {move, speed, camera: bool, z: "bed" | "head"}: what control() takes and
//                  the page offers. move covers home and jogging X, Y, Z, and E. z says what
//                  Z moves: "bed" (Z+ lowers the bed, as on Bambu P1/X1/H2) or "head" (Z+
//                  raises the toolhead, as on Klipper, Prusa, and most bed slingers).
//   report         the printer's raw status, for anything not mapped above
class PrinterMonitor : public QObject {
    Q_OBJECT

public:
    virtual void start() = 0;
    virtual QJsonObject status() const = 0;
    // Sends one command:
    //   {"action": "pause" | "resume" | "stop"}             every printer
    //   {"action": "home"}, {"action": "move", "axis": "x" | "y" | "z" | "e", "distance": mm}
    //                                                       capabilities.move; relative moves
    //                                                       up to 100 mm (50 mm for e)
    //   {"action": "speed", "level": 1 | 2 | 3 | 4}         capabilities.speed; Bambu's
    //                                                       profiles: silent, standard, sport,
    //                                                       ludicrous. Printers with a feed-rate
    //                                                       percentage use 50, 100, 124, 166 %.
    // Throws std::runtime_error for a command the printer doesn't support or can't take now
    // (not connected, moving while printing, a speed with no print). Returning means it was sent;
    // a rejection the printer answers with later goes to status().error. Never retried.
    virtual void control(const QJsonObject &command) = 0;
};
