#include "printers/PrinterSender.h"
#include "printers/PrinterSendJob.h"
#include "printers/ElegooSender.h"
#include "printers/PrusaSender.h"
#include "printers/BambuSender.h"
#include "printers/MoonrakerSender.h"
#include "printers/OctoPrintSender.h"
#include "printers/FlashforgeSender.h"
#include "printers/CrealitySender.h"
#include "printers/DuetSender.h"
#include "printers/SnapmakerSender.h"
#include "printers/UltimakerSender.h"
#include "printers/DremelSender.h"
#include "printers/Esp3dSender.h"
#include "printers/MksSender.h"
#include "printers/SimplyPrintSender.h"
#include "printers/FlashforgeLegacySender.h"
#include "printers/QidiLegacySender.h"
#include "printers/RepetierSender.h"
#include "printers/MirdainSender.h"

#include <stdexcept>
#include <utility>

PrinterSender::PrinterSender() = default;
PrinterSender::~PrinterSender() = default;

bool PrinterSender::jobMatches(const QJsonObject &job, const QString &token) const
{
    return !token.isEmpty() && (job.value("file").toString().contains(token, Qt::CaseInsensitive)
        || job.value("name").toString().contains(token, Qt::CaseInsensitive));
}

std::unique_ptr<PrinterProbe> PrinterSender::createProbe(const QJsonObject &connection) const
{
    const auto url = PrinterSendJob::connectionUrl(connection, "tcp", defaultPort());
    if (auto monitor = createMonitor(connection, {}))
        return std::make_unique<MonitorProbe>(url.host(), url.port(), std::move(monitor));
    return std::make_unique<ReachabilityProbe>(url.host(), url.port());
}

std::unique_ptr<PrinterSender> PrinterSender::create(const QString &protocol)
{
    if (protocol == "elegoo_sdcp")
        return std::make_unique<ElegooSender>();
    if (protocol == "prusalink")
        return std::make_unique<PrusaSender>();
    if (protocol == "bambu_lan")
        return std::make_unique<BambuSender>();
    if (protocol == "moonraker")
        return std::make_unique<MoonrakerSender>();
    if (protocol == "octoprint")
        return std::make_unique<OctoPrintSender>();
    if (protocol == "flashforge_lan")
        return std::make_unique<FlashforgeSender>();
    if (protocol == "creality_lan")
        return std::make_unique<CrealitySender>();
    if (protocol == "duet")
        return std::make_unique<DuetSender>();
    if (protocol == "snapmaker_http")
        return std::make_unique<SnapmakerSender>();
    if (protocol == "ultimaker_api")
        return std::make_unique<UltimakerSender>();
    if (protocol == "dremel_lan")
        return std::make_unique<DremelSender>();
    if (protocol == "esp3d")
        return std::make_unique<Esp3dSender>();
    if (protocol == "mks_wifi")
        return std::make_unique<MksSender>();
    if (protocol == "simplyprint")
        return std::make_unique<SimplyPrintSender>();
    if (protocol == "flashforge_legacy")
        return std::make_unique<FlashforgeLegacySender>();
    if (protocol == "qidi_legacy")
        return std::make_unique<QidiLegacySender>();
    if (protocol == "repetier")
        return std::make_unique<RepetierSender>();
    if (protocol == "mirdain")
        return std::make_unique<MirdainSender>();
    throw std::runtime_error(("Unsupported printer protocol: " + protocol).toStdString());
}

QString PrinterSender::connectionKey(const QJsonObject &connection) const
{
    return PrinterSendJob::connectionUrl(connection,
        QString(protocol()).replace('_', '-'), defaultPort()).toString();
}

void PrinterSender::send(PrinterFile file, const QJsonObject &connection)
{
    activeJob = createJob(connection);
    connect(activeJob.get(), &PrinterSendJob::progress, this, &PrinterSender::progress);
    connect(activeJob.get(), &PrinterSendJob::completed, this, [this] {
        activeJob.release()->deleteLater();
        emit completed();
    });
    connect(activeJob.get(), &PrinterSendJob::failed, this, [this](const QString &message, bool retry) {
        activeJob.release()->deleteLater();
        emit failed(message, retry);
    });
    activeJob->send(std::move(file));
}

QUrl PrinterSendJob::connectionUrl(const QJsonObject &connection, const QString &scheme,
    int defaultPort, const QString &portKey)
{
    const auto host = connection.value("host").toString().trimmed();
    const auto port = connection.value(portKey).toDouble(defaultPort);
    QUrl url;
    url.setScheme(scheme);
    url.setHost(host);
    if (host.isEmpty() || !url.isValid() || (connection.contains(portKey) && !connection.value(portKey).isDouble())
        || port < 1 || port > 65535 || port != int(port))
        throw std::runtime_error(("connection requires a hostname/IP and an optional integer "
            + portKey + " (default " + QString::number(defaultPort) + ").").toStdString());
    url.setPort(int(port));
    return url;
}
