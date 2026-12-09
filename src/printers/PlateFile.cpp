#include "printers/PlateFile.h"
#include "archive/ZipArchive.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

#include <stdexcept>

// The bed type a native plate package was sliced for, from Orca's project settings in it.
static QString packageBedType(ZipArchive &package)
{
    if (!package.members().contains("Metadata/project_settings.config")) return {};
    return QJsonDocument::fromJson(package.read("Metadata/project_settings.config")).object().value("curr_bed_type").toString();
}

static QString plateGcodePath(ZipArchive &archive, bool native)
{
    const auto members = archive.members().filter(QRegularExpression(
        native ? "^Metadata/plate_[0-9]+\\.gcode$" : "\\.gcode$"));
    if (members.size() != 1)
        throw std::runtime_error("The selected plate archive must contain one G-code file.");
    return members.first();
}

PrinterFile plateFile(QByteArray package, const QString &name, bool native, const QString &bedType)
{
    QBuffer device(&package);
    device.open(QIODevice::ReadOnly);
    ZipArchive archive(device);
    const auto gcodePath = plateGcodePath(archive, native);
    auto gcode = archive.read(gcodePath);
    if (gcode.isEmpty()) throw std::runtime_error("The sliced plate is empty.");
    auto filename = name;
    if (!native) filename.chop(4); // .gcode.3mf -> .gcode
    filename.replace(QRegularExpression("[^A-Za-z0-9._-]"), "_");
    const auto md5 = QCryptographicHash::hash(gcode, QCryptographicHash::Md5).toHex();
    return {native ? archive.withoutDirectory("Objects") : std::move(gcode), filename,
        bedType.isEmpty() ? packageBedType(archive) : bedType, native ? gcodePath : QString{}, md5};
}
