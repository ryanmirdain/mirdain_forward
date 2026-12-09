#pragma once

#include "printers/PrinterSender.h"

#include <QByteArray>
#include <QString>

// The file to send for one plate, from its native Orca package (a .gcode.3mf): the package itself,
// without its Objects directory, for printers that take it (native), otherwise its plain G-code.
// name is the package's file name; the file's name keeps it, ending in .gcode when not native,
// with characters other than letters, digits, dot, underscore and hyphen replaced. bedType, when
// empty, comes from the package's project settings. Throws std::runtime_error for a package
// without exactly one G-code file, or an empty one.
PrinterFile plateFile(QByteArray package, const QString &name, bool native, const QString &bedType = {});
