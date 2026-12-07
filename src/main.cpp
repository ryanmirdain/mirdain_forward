#include "app/Account.h"
#include "app/AppConfig.h"
#include "app/AppPreferences.h"
#include "app/LocalAddress.h"
#include "app/MirdainDialog.h"
#include "app/SetupServer.h"
#include "platform/DragWatcher.h"
#include "app/Notifications.h"
#include "platform/AppUpdater.h"
#include "platform/ApplicationReopen.h"
#include "platform/RemovableDrives.h"
#include "platform/ShellMenu.h"
#include "platform/SlicerWindow.h"
#include "printers/BambuDiscovery.h"
#include "printers/PrinterSender.h"
#include "printers/PrinterSettings.h"
#include "archive/ZipArchive.h"
#include "gwaith/GwaithConversation.h"
#include "gwaith/GwaithRuns.h"
#include "mcp/McpServer.h"

#include <QApplication>
#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileOpenEvent>
#include <QFileInfo>
#include <QFontMetrics>
#include <QFutureWatcher>
#include <QHttpServer>
#include <QHttpServerRequest>
#include <QHttpServerResponder>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QMenu>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QSystemTrayIcon>
#include <QTcpServer>
#include <QTemporaryFile>
#include <QTimer>
#include <QUrlQuery>
#include <QtConcurrentRun>

#include <map>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

#include <algorithm>
#include <functional>
#include <memory>
#include <stdexcept>

using Status = QHttpServerResponder::StatusCode;
using Reply = std::function<void(Status, const QJsonObject &)>;
static const QUrl SlicerUrl(FORWARD_SLICER_URL);
// Plate notifications close themselves this long after the transfer ends.
constexpr int PlateNotificationTimeout = 8000;
// A printer monitor whose status has not been fetched for this long is stopped, so a closed
// slicer tab does not hold the printer's connections open.
constexpr qint64 MonitorIdleTimeout = 60000;

// The slicer locked to Forward's organization: with organization set, and force_org not false,
// it hides its organization picker. Unlocked until an organization is chosen.
static QUrl slicerUrl(const QJsonObject &organization)
{
    if (organization.isEmpty()) return SlicerUrl;
    auto url = SlicerUrl;
    url.setQuery(QUrlQuery{{"organization", QString::number(organization.value("id").toInteger())}, {"force_org", "true"}});
    return url;
}

static bool allowedOrigin(const QByteArray &origin)
{
    return origin.isEmpty() || origin == "https://slicer.mirdainsystems.com"
        || origin == "https://mirdainsystems.com" || origin == "https://www.mirdainsystems.com"
        || origin == "http://localhost:5173" || origin == "http://127.0.0.1:5173"
        || origin == "http://localhost:3000" || origin == "http://127.0.0.1:3000";
}

static QHttpServerResponse response(const QByteArray &origin, Status status, const QJsonObject &body)
{
    QHttpServerResponse result(body, status);
    auto headers = result.headers();
    if (!origin.isEmpty() && allowedOrigin(origin)) {
        headers.append("Access-Control-Allow-Origin", origin);
        headers.append("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        headers.append("Access-Control-Allow-Headers", "Content-Type");
        headers.append("Access-Control-Allow-Private-Network", "true");
        headers.append("Vary", "Origin");
    }
    result.setHeaders(headers);
    return result;
}

// Models that Forward accepts from Finder, Explorer, or its command line, as absolute paths.
static QStringList modelPaths(const QStringList &arguments)
{
    QStringList paths;
    for (const auto &argument : arguments) {
        const QFileInfo file(argument);
        const auto suffix = file.suffix().toLower();
        if (file.isFile() && (suffix == "stl" || suffix == "3mf")) paths.append(file.absoluteFilePath());
    }
    return paths;
}

// The printer chosen in Explorer's Send to Gwaith menu, which passes it before the model.
static QString gwaithPrinter(const QStringList &arguments)
{
    const auto index = arguments.indexOf(ShellMenu::Argument);
    return index >= 0 && index + 1 < arguments.size() ? arguments[index + 1] : QString();
}

static QJsonObject parseObject(const QByteArray &bytes)
{
    QJsonParseError error;
    const auto document = QJsonDocument::fromJson(bytes, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject())
        throw std::runtime_error("Expected a JSON object.");
    return document.object();
}

// Where one plate's native output (.gcode.3mf) is in a .mirdain, and the bed type it was sliced for
// when the manifest records it.
struct PlateSource { QString member; QString bedType; };

// Version 6 and earlier: every slice in the manifest is a sliced result, with its plates' paths
// (plate_paths, or path alone for one plate), format and bed type on the slice itself.
static PlateSource legacyPlate(const QJsonArray &slices, const QString &sliceId, int plate)
{
    QJsonObject slice = slices.first().toObject();
    if (!sliceId.isEmpty()) {
        slice = {};
        for (const auto &entry : slices)
            if (entry.toObject().value("id").toString() == sliceId) slice = entry.toObject();
    }
    const auto member = slice.contains("plate_paths")
        ? slice.value("plate_paths").toObject().value(QString::number(plate)).toString()
        : plate == 0 ? slice.value("path").toString() : QString();
    if (slice.value("format").toString() != "gcode.3mf" || !member.endsWith(".gcode.3mf"))
        throw std::runtime_error(QString("The selected slice has no .gcode.3mf output for plate %1.").arg(plate + 1).toStdString());
    return {member, slice.value("bed_type").toString()};
}

// Version 7: every slice is the editable part, sliced or not; a sliced slice's output is under
// complete_slice, with each plate's path keyed by its number. Without a slice ID the first sliced
// slice is used. The bed type is not in the manifest; the plate's own settings give it.
static PlateSource v7Plate(const QJsonArray &slices, const QString &sliceId, int plate)
{
    QJsonObject slice;
    for (const auto &entry : slices) {
        const auto candidate = entry.toObject();
        if (sliceId.isEmpty() ? candidate.value("complete_slice").isObject() : candidate.value("id").toString() == sliceId) {
            slice = candidate;
            break;
        }
    }
    if (slice.isEmpty())
        throw std::runtime_error(sliceId.isEmpty() ? "No slice in the archive has been sliced." : "The archive has no slice with that ID.");
    const auto complete = slice.value("complete_slice").toObject();
    if (complete.isEmpty())
        throw std::runtime_error(("Slice \"" + slice.value("name").toString() + "\" has not been sliced.").toStdString());
    const auto member = complete.value("plates").toObject().value(QString::number(plate)).toObject().value("path").toString();
    if (complete.value("format").toString() != "gcode.3mf" || !member.endsWith(".gcode.3mf"))
        throw std::runtime_error(QString("The selected slice has no .gcode.3mf output for plate %1.").arg(plate + 1).toStdString());
    return {member, {}};
}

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

struct Job {
    explicit Job(Reply reply) : reply(std::move(reply)) {}
    Reply reply;
    QByteArray downloadAuthorization;
    QTemporaryFile archive;
    QString sliceId;
    // The zero-based plate coordinate to send.
    int plate = 0;
    QString filename;
    QJsonObject connection;
    PrinterSender *sender = nullptr;
    QStorageInfo drive;
    QString doneMessage;
    // The plate notification's title while the transfer runs.
    QString noticeTitle;
    // Set when the user closes the plate notification, which then stays closed for this transfer.
    bool noticeDismissed = false;
    // Set for a send that reports its own progress, as a Gwaith run does, instead of a plate
    // notification.
    std::function<void(const QString &)> progress;
    QJsonObject result;
    // The page's ID for this transfer, which it polls /send/status with.
    QString transferId;
};

static QString stageName(SendStage stage)
{
    switch (stage) {
    case SendStage::Preparing: return "preparing";
    case SendStage::Connecting: return "connecting";
    case SendStage::Uploading: return "uploading";
    case SendStage::Starting: return "starting";
    }
    return {};
}

class Forwarder : public QObject {
public:
    Forwarder() : printerSettings(config, menu)
    {
        status = menu.addAction("Idle - 127.0.0.1:18744");
        status->setEnabled(false);
        // Gwaith's background slicing, shown as notifications. Clicking a run, which is possible
        // only while it has a session, opens that session and its chat.
        gwaith = std::make_unique<GwaithRuns>(account, network, notifications, [this](const GwaithAutoSlice &run) {
            slicer->openSession(run.sessionId(), run.conversationId(), run.organization());
        }, [this](GwaithAutoSlice &run, std::function<void(const QString &)> progress, std::function<void(const QString &)> done) {
            sendGwaithPlate(run, std::move(progress), std::move(done));
        });
        // Claude (or any MCP client) on this machine: parts, slicing sessions, Gwaith and printing
        // through Forward, behind a pairing token (see src/mcp/).
        mcp = std::make_unique<McpServer>(McpHost{account, config, network, SlicerUrl.toString(),
            [this] {
                QList<McpHost::Printer> printers;
                for (const auto &printer : printerSettings.entries())
                    if (!printer.id.isEmpty()) printers.append({printer.id, printer.name});
                return printers;
            },
            [this](const QJsonObject &request, std::function<void(int, const QJsonObject &)> done) {
                startSend(request, [done](Status status, const QJsonObject &result) { done(int(status), result); });
            },
            [this](const QJsonObject &connection, bool camera, int waitSeconds,
                std::function<void(const QJsonObject &, const QString &)> done) {
                watchPrinter(connection, camera, waitSeconds, std::move(done));
            },
            [this](const QString &session, const QString &conversation, qint64 organization) {
                if (slicer) slicer->openSession(session, conversation, organization);
            }}, this);
        mcp->registerRoutes(server);
        // Every Gwaith conversation Forward is running, auto-slices and MCP clients' alike, with
        // what Gwaith is doing in each. Its title counts the ones working whenever the menu opens;
        // its entries are rebuilt each time it opens.
        activity = new QMenu("Gwaith Activity", &menu);
        menu.insertMenu(status, activity);
        connect(activity, &QMenu::aboutToShow, this, [this] { fillActivity(); });
        connect(&menu, &QMenu::aboutToShow, this, [this] { updateActivityTitle(); });
        auto *mcpMenu = menu.addMenu("MCP");
        mcpMenu->addAction("Connect Claude…", this, [this] { mcp->connectClaude(); });
        mcpMenu->addAction("Connect Codex…", this, [this] { mcp->connectCodex(); });
        mcpMenu->addAction("Connect Other Client…", this, [this] { mcp->connectOther(); });
        menu.addSeparator();
        menu.addAction("Quit", qApp, &QApplication::quit);
        QIcon icon(":/assets/mirdain-mark.png");
        icon.setIsMask(true);
        tray.setIcon(icon);
        tray.setToolTip("Mirdain Forward");
        tray.setContextMenu(&menu);
        tray.show();

        server.route("/health", QHttpServerRequest::Method::Get | QHttpServerRequest::Method::Options,
            this, [](const QHttpServerRequest &request) {
                const auto origin = request.headers().value("Origin").toByteArray();
                if (!allowedOrigin(origin))
                    return response(origin, Status::Forbidden, {{"error", "Origin not allowed."}});
                if (request.method() == QHttpServerRequest::Method::Options)
                    return response(origin, Status::NoContent, {});
                auto result = response(origin, Status::Ok, {{"ok", true}, {"service", "mirdain_forward"},
                    {"version", QCoreApplication::applicationVersion()}});
                auto headers = result.headers();
                headers.append("Cache-Control", "no-store");
                result.setHeaders(headers);
                return result;
            });

        server.route("/send", QHttpServerRequest::Method::Post | QHttpServerRequest::Method::Options,
            this, [this](const QHttpServerRequest &request, QHttpServerResponder &responder) {
                route(request, responder, [this](const QJsonObject &body, Reply reply) { startSend(body, reply); });
            });

        // Saves one plate file (.gcode or .gcode.3mf) to a connected USB drive or SD card.
        // A send's progress while it runs, and its result afterwards, for the transfer_id the page
        // gave /send. The /send request itself answers only once the printer accepts the print.
        server.route("/send/status", QHttpServerRequest::Method::Post | QHttpServerRequest::Method::Options,
            this, [this](const QHttpServerRequest &request, QHttpServerResponder &responder) {
                route(request, responder, [this](const QJsonObject &body, Reply reply) { sendStatus(body, reply); });
            });

        server.route("/usb", QHttpServerRequest::Method::Post | QHttpServerRequest::Method::Options,
            this, [this](const QHttpServerRequest &request, QHttpServerResponder &responder) {
                route(request, responder, [this](const QJsonObject &body, Reply reply) { startUsb(body, reply); });
            });

        // Reads the printer's loaded spools. Independent of transfers, so it runs during one.
        server.route("/filaments", QHttpServerRequest::Method::Post | QHttpServerRequest::Method::Options,
            this, [this](const QHttpServerRequest &request, QHttpServerResponder &responder) {
                route(request, responder, [this](const QJsonObject &body, Reply reply) { startFilaments(body, reply); });
            });

        // Printer monitoring: start opens the printer's status (and camera) connections, status
        // returns everything it last reported, and stop closes them.
        server.route("/monitor/start", QHttpServerRequest::Method::Post | QHttpServerRequest::Method::Options,
            this, [this](const QHttpServerRequest &request, QHttpServerResponder &responder) {
                route(request, responder, [this](const QJsonObject &body, Reply reply) { startMonitor(body, reply); });
            });
        server.route("/monitor/status", QHttpServerRequest::Method::Post | QHttpServerRequest::Method::Options,
            this, [this](const QHttpServerRequest &request, QHttpServerResponder &responder) {
                route(request, responder, [this](const QJsonObject &body, Reply reply) { monitorStatus(body, reply); });
            });
        server.route("/monitor/stop", QHttpServerRequest::Method::Post | QHttpServerRequest::Method::Options,
            this, [this](const QHttpServerRequest &request, QHttpServerResponder &responder) {
                route(request, responder, [this](const QJsonObject &body, Reply reply) { stopMonitor(body, reply); });
            });
        server.route("/monitor/control", QHttpServerRequest::Method::Post | QHttpServerRequest::Method::Options,
            this, [this](const QHttpServerRequest &request, QHttpServerResponder &responder) {
                route(request, responder, [this](const QJsonObject &body, Reply reply) { controlMonitor(body, reply); });
            });
        connect(&monitorSweep, &QTimer::timeout, this, [this] {
            const auto now = QDateTime::currentMSecsSinceEpoch();
            for (auto it = monitors.begin(); it != monitors.end();)
                it = now - it->second.polledAt > MonitorIdleTimeout ? monitors.erase(it) : std::next(it);
        });
        monitorSweep.start(15000);

        // The slicer's Add Printer page fills in a Bambu LAN printer's serial number from its
        // address, as Forward's own page does through /api/app/bambu-serial.
        server.route("/bambu-serial", QHttpServerRequest::Method::Post | QHttpServerRequest::Method::Options,
            this, [this](const QHttpServerRequest &request, QHttpServerResponder &responder) {
                route(request, responder, [this](const QJsonObject &body, Reply reply) { startBambuSerial(body, reply); });
            });

        // Cognito's redirect for a sign-in started by Forward's onboarding (see Account) or in the
        // slicer window (see SlicerWindow::completeSignIn).
        server.route("/callback", QHttpServerRequest::Method::Get, this, [this](const QHttpServerRequest &request) {
            const QUrlQuery callback(request.url());
            if (!account.completeSignIn(callback)) slicer->completeSignIn(callback);
            return QHttpServerResponse("text/html", "<!doctype html><meta charset=utf-8><title>Mirdain Forward</title>"
                "<body style=\"font:16px system-ui;margin:4rem auto;max-width:32rem;text-align:center\">"
                "<h1>Signed in</h1><p>Return to Mirdain Forward to continue. You can close this tab.</p>");
        });

        // The embedded slicer reaches the same handlers through a native bridge instead of HTTP.
        slicer = std::make_unique<SlicerWindow>(slicerUrl(account.organization()),
            [this](const QString &method, const QJsonObject &body, const SlicerWindow::Reply &bridgeReply) {
                const Reply reply = [bridgeReply](Status status, const QJsonObject &result) {
                    bridgeReply(int(status), result);
                };
                if (method == "send") startSend(body, reply);
                else if (method == "send-status") sendStatus(body, reply);
                else if (method == "usb") startUsb(body, reply);
                else if (method == "filaments") startFilaments(body, reply);
                else if (method == "bambu-serial") startBambuSerial(body, reply);
                else if (method == "monitor-start") startMonitor(body, reply);
                else if (method == "monitor-status") monitorStatus(body, reply);
                else if (method == "monitor-stop") stopMonitor(body, reply);
                else if (method == "monitor-control") controlMonitor(body, reply);
                // The slicer in this window shares Forward's account: it asks for Forward's session
                // instead of signing in itself.
                else if (method == "session") account.session([this, reply](const QString &token, qint64 expiresAt) {
                    if (token.isEmpty() && account.signedIn())
                        reply(Status::BadGateway, {{"error", "Could not reach Mirdain. Check your internet connection."}});
                    else reply(Status::Ok, {{"accessToken", token.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(token)},
                        {"email", token.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(account.email())}, {"expiresAt", expiresAt}});
                });
                else if (method == "signIn") {
                    // Forward finishes it in the browser and then sends mirdainforwardaccount.
                    if (!account.signedIn()) account.beginSignIn();
                    reply(Status::Ok, {});
                } else if (method == "signOut") {
                    account.signOut();
                    reply(Status::Ok, {});
                } else if (method == "addPrinter") {
                    // The slicer's Forward Printers "+ Add" opens the same page as Add Printer… in the menu.
                    reply(Status::Ok, {});
                    slicer->showPage(forwardPage("/add-printer"));
                } else reply(Status::NotFound, {{"error", "Unknown Forward method."}});
            });
        const auto first = menu.actions().first();
        auto *openSlicer = new QAction("Open Slicer", &menu);
        connect(openSlicer, &QAction::triggered, this, [this] { slicer->showSlicer(); });
        menu.insertAction(first, openSlicer);
        auto *addPrinter = new QAction("Add Printer…", &menu);
        connect(addPrinter, &QAction::triggered, this, [this] { slicer->addPrinter(); });
        menu.insertAction(first, addPrinter);
        // Reloads the organization's Forward printers, such as ones added in the slicer since launch.
        refreshPrinters = new QAction("Refresh Printers", &menu);
        connect(refreshPrinters, &QAction::triggered, this, [this] {
            refreshing = true;
            updateOrganizationAction();
            setup.switchOrganization(account.organization(), [this](const QString &error) {
                refreshing = false;
                updateOrganizationAction();
                if (!error.isEmpty()) MirdainDialog::show({"Couldn’t refresh printers", error, MirdainDialog::Kind::Warning});
            });
        });
        menu.insertAction(first, refreshPrinters);
        organizationAction = new QAction(&menu);
        connect(organizationAction, &QAction::triggered, this, [this] { slicer->showPage(forwardPage("/organization")); });
        menu.insertAction(first, organizationAction);
        menu.insertSeparator(first);
        updateOrganizationAction();
        setup.organizationChanged = [this] {
            updateOrganizationAction();
            slicer->setSlicerUrl(slicerUrl(account.organization()));
            updateShellMenu();
        };
#ifdef Q_OS_WIN
        // Windows tucks new tray icons behind the overflow arrow, so point out where Forward stays.
        setup.onboardingCompleted = [this] {
            notifications.post({"tray-hint", Notifications::Reason::TrayHint, "Forward lives down here",
                "Right-click the Mirdain icon in the system tray to open the slicer, add printers, or quit."});
        };
#endif
        updateShellMenu();
        // Signing in happens in the browser; come back to the window after it. The slicer in the
        // window shares the account, so it reloads its session either way.
        // With Quit when the window closes on, closing the window quits Forward, after any plate
        // transfer in progress finishes so the printer isn't left with half a file.
        slicer->closed = [this] {
            if (!preferences.quitOnWindowClose()) return;
            if (active) quitWhenIdle = true;
            else qApp->quit();
        };
        // Notifications show by the tray icon only while the window is out of sight.
        slicer->visibilityChanged = [this] { notifications.setWindowVisible(slicer->visible()); };
        account.changed = [this] {
            slicer->accountChanged();
            // Signing out forgets the organization, which unlocks the slicer's.
            slicer->setSlicerUrl(slicerUrl(account.organization()));
            updateOrganizationAction();
            updateShellMenu();
            if (account.signedIn()) slicer->show();
        };
        // Models dropped on the panel that appears under the tray icon during a drag go to Gwaith,
        // which slices them in the background (see GwaithRuns).
        dragWatcher = std::make_unique<DragWatcher>(tray, [this] {
            QList<DragWatcher::Target> targets;
            for (const auto &printer : printerSettings.entries()) targets.append({printer.id, printer.name});
            return targets;
        }, [this](const QStringList &dropped, const DragWatcher::Target &target, const QString &notes) {
            startGwaith(dropped, {target.printerId, target.name}, notes);
        });

        // Launching Forward again while it runs opens the slicer window: a second instance
        // posts /show, with any model paths it was given, before exiting. With gwaith_printer,
        // from Explorer's Send to Gwaith menu, the models go to Gwaith instead. macOS sends the
        // running app a reopen event, or a file open event for models.
        server.route("/show", QHttpServerRequest::Method::Post, this, [this](const QHttpServerRequest &request) {
            if (request.headers().contains("Origin"))
                return QHttpServerResponse(Status::Forbidden);
            QStringList paths;
            QString printer;
            if (!request.body().isEmpty()) {
                const auto body = parseObject(request.body());
                for (const auto &path : body.value("paths").toArray()) paths.append(path.toString());
                printer = body.value("gwaith_printer").toString();
            }
            if (!printer.isEmpty()) sendToGwaith(paths, printer);
            else if (paths.isEmpty()) slicer->show();
            else slicer->openFiles(modelPaths(paths));
            return QHttpServerResponse(Status::NoContent);
        });
        qApp->installEventFilter(this);
    }

    void openModels(const QStringList &paths) { slicer->openFiles(paths); }

    // Models from Explorer's Send to Gwaith menu, for the Forward printer with this ID.
    void sendToGwaith(const QStringList &paths, const QString &printerId)
    {
        QString name;
        for (const auto &printer : printerSettings.entries())
            if (printer.id == printerId) name = printer.name;
        startGwaith(paths, {printerId, name}, {});
    }

    bool listen()
    {
        auto *listener = new QTcpServer(&server);
        return listener->listen(QHostAddress::LocalHost, ForwardPort) && server.bind(listener);
    }

    // Forward is already listening, so its pages load right away.
    void start()
    {
        if (setup.onboardingComplete()) slicer->showSlicer();
        else slicer->showPage(forwardPage());
        // Keep the menu's printers in step with printers added elsewhere, such as in the slicer.
        const auto organization = account.organization();
        if (account.signedIn() && !organization.isEmpty()) setup.switchOrganization(organization, [](const QString &) {});
        updater.start();
        // Installed once the app has finished launching, so AppKit's own handler doesn't replace it.
        onApplicationReopen([this] { slicer->show(); });
    }

private:
    // Each conversation's latest run, newest first.
    static QList<GwaithConversation *> latestConversations()
    {
        QList<GwaithConversation *> latest;
        for (auto *run : GwaithConversation::all()) {
            const auto same = std::find_if(latest.begin(), latest.end(),
                [run](GwaithConversation *other) { return other->conversationId() == run->conversationId(); });
            if (same == latest.end()) latest.append(run);
            else *same = run;
        }
        std::reverse(latest.begin(), latest.end());
        return latest;
    }

    void updateActivityTitle()
    {
        const auto latest = latestConversations();
        const auto working = std::count_if(latest.begin(), latest.end(),
            [this](GwaithConversation *run) { return gwaith->standing(run).state == MirdainTheme::State::Working; });
        activity->setTitle(working ? QString("Gwaith Activity (%1 working)").arg(working) : "Gwaith Activity");
    }

    // One entry per conversation: its icon and what it is about, with what Gwaith is doing or how it
    // ended, then Open in Slicer (its session and chat) and Cancel (while Gwaith is still answering).
    void fillActivity()
    {
        qDeleteAll(activity->findChildren<QMenu *>(Qt::FindDirectChildrenOnly));
        activity->clear();
        const auto latest = latestConversations();
        if (latest.isEmpty()) activity->addAction("Nothing yet: drop models on the icon, or ask from Claude")->setEnabled(false);
        const QFontMetrics metrics(activity->font());
        for (auto *conversation : latest) {
            QPointer<GwaithConversation> run(conversation);
            const auto [status, state] = gwaith->standing(run);
            auto *entry = activity->addMenu(MirdainTheme::stateIcon(state),
                metrics.elidedText(run->title(), Qt::ElideMiddle, 180) + "  —  " + metrics.elidedText(status, Qt::ElideRight, 260));
            // The whole status, which the entry may cut short, such as an error.
            if (metrics.horizontalAdvance(status) > 260)
                for (const auto &line : wrapped(status, metrics, 360)) entry->addAction(line)->setEnabled(false);
            if (!entry->isEmpty()) entry->addSeparator();
            auto *view = entry->addAction("Open in Slicer", this, [this, run] {
                if (run) slicer->openSession(run->sessionId(), run->conversationId(), run->organization());
            });
            view->setEnabled(!run->sessionId().isEmpty());
            auto *cancel = entry->addAction(run->cancelling() ? "Cancelling…" : "Cancel", this, [run] { if (run) run->cancel(); });
            cancel->setEnabled(!run->finished() && !run->cancelling());
        }
        if (!gwaith->empty()) {
            activity->addSeparator();
            activity->addAction("Show Notifications", this, [this] { gwaith->showAll(); });
        }
    }

    // text in lines of at most width, broken between words.
    static QStringList wrapped(const QString &text, const QFontMetrics &metrics, int width)
    {
        QStringList lines;
        QString line;
        for (const auto &word : text.split(' ', Qt::SkipEmptyParts)) {
            const auto longer = line.isEmpty() ? word : line + ' ' + word;
            if (!line.isEmpty() && metrics.horizontalAdvance(longer) > width) {
                lines.append(line);
                line = word;
            } else line = longer;
        }
        if (!line.isEmpty()) lines.append(line);
        return lines;
    }

    QHttpServer server;
    QNetworkAccessManager network;
    QMenu menu;
    AppConfig config;
    PrinterSettings printerSettings;
    QSystemTrayIcon tray;
    Notifications notifications{tray};
    AppUpdater updater{menu};
    AppPreferences preferences{config, updater, menu, [this] { slicer->showPage(forwardPage("/preferences")); }};
    Account account{config, network};
    SetupServer setup{server, config, preferences, account, printerSettings, SlicerUrl};
    QAction *status;
    QMenu *activity;
    QAction *organizationAction;
    QAction *refreshPrinters;
    bool refreshing = false;
    std::shared_ptr<Job> active;
    struct Monitor {
        std::unique_ptr<PrinterMonitor> monitor;
        qint64 polledAt = 0;
    };
    std::map<QString, Monitor> monitors;
    // The /send/status of the latest send that gave a transfer_id.
    QJsonObject lastTransfer;
    QTimer monitorSweep;
    // The window closed mid-transfer with Quit when the window closes on: quit once it ends.
    bool quitWhenIdle = false;
    std::unique_ptr<SlicerWindow> slicer;
    std::unique_ptr<DragWatcher> dragWatcher;
    std::unique_ptr<GwaithRuns> gwaith;
    std::unique_ptr<McpServer> mcp;

    // Starts a background Gwaith run, which works in the organization Forward is signed in to.
    void startGwaith(const QStringList &files, const GwaithAutoSlice::Printer &printer, const QString &notes)
    {
        const auto paths = modelPaths(files);
        const auto organization = account.organization();
        if (paths.isEmpty()) return;
        if (!account.signedIn() || organization.isEmpty()) {
            slicer->showPage(forwardPage("/organization"));
            return;
        }
        gwaith->start(organization.value("id").toInteger(), paths, printer, notes);
    }

    // Explorer's Send to Gwaith menu lists the organization's Forward printers while signed in.
    void updateShellMenu()
    {
        QList<ShellMenu::Printer> printers;
        if (account.signedIn() && !account.organization().isEmpty())
            for (const auto &printer : printerSettings.entries())
                if (!printer.id.isEmpty()) printers.append({printer.id, printer.name});
        ShellMenu::update(printers);
    }

    void updateOrganizationAction()
    {
        const auto name = account.organization().value("name").toString();
        organizationAction->setText(name.isEmpty() ? "Choose Organization…" : "Organization: " + name + "…");
        refreshPrinters->setEnabled(account.signedIn() && !name.isEmpty() && !refreshing);
    }

    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (watched == qApp && event->type() == QEvent::FileOpen) {
            openModels(modelPaths({static_cast<QFileOpenEvent *>(event)->file()}));
            return true;
        }
        return QObject::eventFilter(watched, event);
    }

    void route(const QHttpServerRequest &request, QHttpServerResponder &responder,
        const std::function<void(const QJsonObject &, Reply)> &start)
    {
        const auto origin = request.headers().value("Origin").toByteArray();
        if (!allowedOrigin(origin)) {
            responder.sendResponse(response(origin, Status::Forbidden, {{"error", "Origin not allowed."}}));
            return;
        }
        if (request.method() == QHttpServerRequest::Method::Options) {
            responder.sendResponse(response(origin, Status::NoContent, {}));
            return;
        }
        if (request.body().size() > 64 * 1024 || !request.headers().value("Content-Type").startsWith("application/json")) {
            responder.sendResponse(response(origin, Status::BadRequest, {{"error", "Send application/json, up to 64 KiB."}}));
            return;
        }
        auto shared = std::make_shared<QHttpServerResponder>(std::move(responder));
        const Reply reply = [shared, origin](Status status, const QJsonObject &body) {
            shared->sendResponse(response(origin, status, body));
        };
        try {
            start(parseObject(request.body()), reply);
        } catch (const std::exception &error) {
            reply(Status::BadRequest, {{"error", error.what()}});
        }
    }

    // progress, when given, receives the transfer's status in place of a plate notification.
    void startSend(const QJsonObject &body, const Reply &reply, std::function<void(const QString &)> progress = {})
    {
        if (active) {
            reply(Status::Conflict, {{"error", "A transfer is already running."}});
            return;
        }
        try {
            const auto connection = body.value("connection").toObject();
            const QUrl url(body.value("url").toString());
            if (!url.isValid() || url.host().isEmpty() || (url.scheme() != "http" && url.scheme() != "https"))
                throw std::runtime_error("url must be an HTTP(S) download link to a .mirdain archive.");
            const auto plate = body.value("plate").toInt(0);
            if (plate < 0) throw std::runtime_error("plate must be a zero-based plate coordinate.");
            auto *sender = printerSettings.remember(body);
            auto job = std::make_shared<Job>(reply);
            job->connection = connection;
            job->plate = plate;
            job->downloadAuthorization = body.value("download_headers").toObject().value("Authorization").toString().toUtf8();
            job->sender = sender;
            job->noticeTitle = "Sending to " + sender->name();
            job->progress = std::move(progress);
            job->transferId = body.value("transfer_id").toString();
            connect(sender, &PrinterSender::progress, this, [this](const SendProgress &progress) {
                transferStatus(progress.message, progress.stage, progress.sent, progress.total);
            });
            connect(sender, &PrinterSender::completed, this, [this, job] {
                job->doneMessage = "Print requested " + job->filename;
                job->result = {{"ok", true}, {"print_requested", true}, {"filename", job->filename}, {"plate", job->plate}};
                finish(job);
            });
            connect(sender, &PrinterSender::failed, this, [this, job](const QString &error) { finish(job, error); });
            job->sliceId = body.value("slice_id").toString();
            if (!updater.beginTransfer()) {
                job->sender->disconnect(this);
                reply(Status::Conflict, {{"error", "Forward is restarting to install an update."}});
                return;
            }
            active = job;
            printerSettings.setBusy(true);
            download(job, url, [this, job] { sendPlate(job); });
        } catch (const std::exception &error) {
            reply(Status::BadRequest, {{"error", error.what()}});
        }
    }

    void startUsb(const QJsonObject &body, const Reply &reply)
    {
        if (active) {
            reply(Status::Conflict, {{"error", "A transfer is already running."}});
            return;
        }
        const QUrl url(body.value("url").toString());
        if (!url.isValid() || url.host().isEmpty() || (url.scheme() != "http" && url.scheme() != "https")) {
            reply(Status::BadRequest, {{"error", "url must be an HTTP(S) download link to a plate file."}});
            return;
        }
        const auto drives = removableDrives();
        if (drives.isEmpty()) {
            reply(Status::NotFound, {{"error", "No USB drive is connected."}, {"code", "no_usb"}});
            return;
        }
        auto job = std::make_shared<Job>(reply);
        job->downloadAuthorization = body.value("download_headers").toObject().value("Authorization").toString().toUtf8();
        job->drive = drives.first();
        job->noticeTitle = "Saving to " + job->drive.displayName();
        if (!updater.beginTransfer()) {
            reply(Status::Conflict, {{"error", "Forward is restarting to install an update."}});
            return;
        }
        active = job;
        printerSettings.setBusy(true);
        download(job, url, [this, job] { saveToDrive(job); });
    }

    void startBambuSerial(const QJsonObject &body, const Reply &reply)
    {
        findBambuSerial(body.value("host").toString().trimmed(), this, [reply](const QString &serial) {
            if (serial.isEmpty()) reply(Status::NotFound, {{"error", "No Bambu Lab printer answered at that address."}});
            else reply(Status::Ok, {{"ok", true}, {"serial", serial}});
        });
    }

    void startFilaments(const QJsonObject &body, const Reply &reply)
    {
        const auto connection = body.value("connection").toObject();
        const auto protocol = connection.value("protocol").toString();
        std::unique_ptr<PrinterFilaments> created;
        try {
            created = PrinterSender::create(protocol)->createFilamentsQuery(connection,
                body.value("printer_model").toString());
        } catch (const std::exception &error) {
            reply(Status::BadRequest, {{"error", error.what()}});
            return;
        }
        if (!created) {
            reply(Status::NotImplemented, {{"error", "Reading loaded filaments is not implemented for "
                + protocol + " printers."}, {"code", "not_implemented"}});
            return;
        }
        auto *query = created.release();
        connect(query, &PrinterFilaments::completed, this, [query, reply](const QJsonArray &units) {
            reply(Status::Ok, {{"ok", true}, {"filaments", units}});
            query->deleteLater();
        });
        connect(query, &PrinterFilaments::failed, this, [query, reply](const QString &error) {
            reply(Status::BadGateway, {{"error", error}});
            query->deleteLater();
        });
        query->start();
    }

    // One monitor per printer, keyed by its connection address. Starting a printer that is
    // already monitored replaces its monitor, so changed credentials take effect.
    void startMonitor(const QJsonObject &body, const Reply &reply)
    {
        const auto connection = body.value("connection").toObject();
        const auto protocol = connection.value("protocol").toString();
        QString id;
        std::unique_ptr<PrinterMonitor> monitor;
        try {
            const auto sender = PrinterSender::create(protocol);
            id = monitorId(*sender, connection);
            monitor = sender->createMonitor(connection, body.value("printer_model").toString());
        } catch (const std::exception &error) {
            reply(Status::BadRequest, {{"error", error.what()}});
            return;
        }
        if (!monitor) {
            reply(Status::NotImplemented, {{"error", "Monitoring is not implemented for " + protocol + " printers."},
                {"code", "not_implemented"}});
            return;
        }
        monitor->start();
        monitors[id] = {std::move(monitor), QDateTime::currentMSecsSinceEpoch()};
        reply(Status::Ok, {{"ok", true}, {"monitor_id", id}});
    }

    // The monitors' key: the printer's connection address. Printers that share an address
    // (SimplyPrint's cloud API, one Repetier-Server's printers) are told apart by their printer field.
    static QString monitorId(PrinterSender &sender, const QJsonObject &connection)
    {
        auto id = sender.connectionKey(connection);
        for (const char *key : {"printer_id", "printer_slug"})
            if (const auto value = connection.value(key).toVariant().toString(); !value.isEmpty()) id += "/" + value;
        return id;
    }

    // McpHost::printerStatus: the printer's monitor, kept as the page's are (it stops after a
    // minute without a read), started if there is none rather than replaced.
    void watchPrinter(const QJsonObject &connection, bool camera, int waitSeconds,
        std::function<void(const QJsonObject &, const QString &)> done)
    {
        QString id;
        try {
            const auto sender = PrinterSender::create(connection.value("protocol").toString());
            id = monitorId(*sender, connection);
            if (!monitors.count(id)) {
                auto monitor = sender->createMonitor(connection, {});
                if (!monitor) {
                    done({}, "Monitoring is not implemented for " + connection.value("protocol").toString() + " printers.");
                    return;
                }
                monitor->start();
                monitors[id] = {std::move(monitor), QDateTime::currentMSecsSinceEpoch()};
            }
        } catch (const std::exception &error) {
            done({}, error.what());
            return;
        }
        const auto deadline = QDateTime::currentMSecsSinceEpoch() + waitSeconds * 1000;
        auto *poll = new QTimer(this);
        const auto check = [this, poll, id, camera, deadline, done] {
            const auto found = monitors.find(id);
            if (found == monitors.end()) {
                poll->deleteLater();
                poll->stop();
                done({}, "Forward stopped monitoring the printer.");
                return;
            }
            found->second.polledAt = QDateTime::currentMSecsSinceEpoch();
            const auto status = found->second.monitor->status();
            const auto frame = status.value("camera").toObject();
            const bool ready = status.value("connected").toBool() && (!camera
                || !status.value("capabilities").toObject().value("camera").toBool()
                || !frame.value("image").isNull() || !frame.value("error").isNull());
            if (ready || QDateTime::currentMSecsSinceEpoch() >= deadline) {
                poll->stop();
                poll->deleteLater();
                done(status, {});
            }
        };
        connect(poll, &QTimer::timeout, this, check);
        poll->start(250);
        check();
    }

    void monitorStatus(const QJsonObject &body, const Reply &reply)
    {
        const auto id = body.value("monitor_id").toString();
        const auto found = monitors.find(id);
        if (found == monitors.end()) {
            reply(Status::NotFound, {{"error", "No monitor with that ID. Start one with /monitor/start."},
                {"code", "not_monitoring"}});
            return;
        }
        found->second.polledAt = QDateTime::currentMSecsSinceEpoch();
        auto result = found->second.monitor->status();
        result.insert("ok", true);
        result.insert("monitor_id", id);
        reply(Status::Ok, result);
    }

    void controlMonitor(const QJsonObject &body, const Reply &reply)
    {
        const auto found = monitors.find(body.value("monitor_id").toString());
        if (found == monitors.end()) {
            reply(Status::NotFound, {{"error", "No monitor with that ID. Start one with /monitor/start."},
                {"code", "not_monitoring"}});
            return;
        }
        try {
            found->second.monitor->control(body);
        } catch (const std::exception &error) {
            reply(Status::Conflict, {{"error", error.what()}});
            return;
        }
        reply(Status::Ok, {{"ok", true}});
    }

    void stopMonitor(const QJsonObject &body, const Reply &reply)
    {
        monitors.erase(body.value("monitor_id").toString());
        reply(Status::Ok, {{"ok", true}});
    }

    void sendStatus(const QJsonObject &body, const Reply &reply)
    {
        const auto id = body.value("transfer_id").toString();
        if (id.isEmpty() || id != lastTransfer.value("transfer_id").toString()) {
            reply(Status::NotFound, {{"error", "No send with that transfer ID."}, {"code", "unknown_transfer"}});
            return;
        }
        reply(Status::Ok, lastTransfer);
    }

    // The transfer's line in the menu, its /send/status and, with plate notifications on, its
    // notification. sent and total are the printer upload's bytes, or -1.
    void transferStatus(const QString &message, SendStage stage = SendStage::Preparing, qint64 sent = -1, qint64 total = -1)
    {
        if (active && !active->transferId.isEmpty()) {
            lastTransfer = {{"transfer_id", active->transferId}, {"stage", stageName(stage)}, {"message", message}};
            if (total > 0) {
                lastTransfer.insert("bytes_sent", sent);
                lastTransfer.insert("bytes_total", total);
            }
        }
        status->setText(message);
        if (active && active->progress) active->progress(message);
        else if (active && !active->noticeDismissed && preferences.notificationsEnabled()) {
            const std::weak_ptr<Job> job = active;
            notifications.post({"plate", Notifications::Reason::PlateProgress, active->noticeTitle, message,
                Notifications::Indicator::Spinner, 0, -1, {}, [job] { if (auto shown = job.lock()) shown->noticeDismissed = true; }});
        }
    }

    // Sends a finished Gwaith run's plate to the printer its models were dropped on: the plate
    // from Gwaith's attachment, and the printer's connection, which Forward keeps only for the
    // send, from the main API.
    void sendGwaithPlate(GwaithAutoSlice &run, std::function<void(const QString &)> progress,
        std::function<void(const QString &)> done)
    {
        const auto printer = run.target();
        const auto organization = run.organization();
        progress("Downloading Gwaith’s plate…");
        run.archiveDownload([this, printer, organization, progress, done](const QString &url, const QString &error) {
            if (!error.isEmpty()) {
                done(error);
                return;
            }
            const auto path = QString("/api/v1/client/organizations/%1/slicer-printers/%2").arg(organization).arg(printer.id);
            account.request("GET", path, {}, [this, url, printer, progress, done](int status, const QJsonDocument &body) {
                if (status != 200) {
                    done(QString("Couldn’t load %1’s connection (HTTP %2).").arg(printer.name).arg(status));
                    return;
                }
                const auto connection = body.object().value("overrides").toObject().value("mirdain_connection").toObject();
                if (connection.isEmpty()) {
                    done(printer.name + " has no connection saved. Add it in the slicer’s Forward Printers.");
                    return;
                }
                startSend({{"url", url}, {"connection", connection}, {"custom_printer_id", printer.id},
                    {"custom_printer_name", printer.name}}, [done](Status status, const QJsonObject &result) {
                    done(status == Status::Ok ? QString() : result.value("error").toString());
                }, progress);
            });
        });
    }

    void finish(std::shared_ptr<Job> job, const QString &error = {})
    {
        if (job->sender) job->sender->disconnect(this);
        const auto message = error.isEmpty() ? job->doneMessage : error;
        // Plate notifications close themselves; the menu keeps the last status.
        if (!job->progress && !job->noticeDismissed && preferences.notificationsEnabled()) {
            using Reason = Notifications::Reason;
            const bool print = job->sender;
            notifications.post({"plate", !error.isEmpty() ? Reason::PlateFailed : print ? Reason::PlateSent : Reason::PlateSavedToUsb,
                !error.isEmpty() ? (print ? "Couldn’t send the plate" : "Couldn’t save to USB") : (print ? "Print requested" : "Saved to USB"),
                message, error.isEmpty() ? Notifications::Indicator::Done : Notifications::Indicator::Failed, 0, PlateNotificationTimeout});
        }
        if (!job->transferId.isEmpty()) {
            lastTransfer = {{"transfer_id", job->transferId}, {"stage", error.isEmpty() ? "done" : "failed"}, {"message", message}};
            if (!error.isEmpty()) lastTransfer.insert("error", error);
        }
        status->setText(QFontMetrics(menu.font()).elidedText(message, Qt::ElideMiddle, 360));
        tray.setToolTip("Mirdain Forward - " + message);
        job->reply(error.isEmpty() ? Status::Ok : Status::BadGateway,
            error.isEmpty() ? job->result : QJsonObject{{"error", error}});
        active.reset();
        printerSettings.setBusy(false);
        updater.endTransfer();
        if (quitWhenIdle) qApp->quit();
    }

    void download(const std::shared_ptr<Job> &job, const QUrl &url, std::function<void()> downloaded)
    {
        if (!job->archive.open()) {
            finish(job, job->archive.errorString());
            return;
        }
        transferStatus("Downloading the plate…");
        QNetworkRequest request(url);
        request.setTransferTimeout(180000);
        if (!job->downloadAuthorization.isEmpty()) {
            request.setRawHeader("Authorization", job->downloadAuthorization);
            request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::SameOriginRedirectPolicy);
        }
        auto *reply = network.get(request);
        connect(reply, &QNetworkReply::readyRead, this, [job, reply] { job->archive.write(reply->readAll()); });
        connect(reply, &QNetworkReply::finished, this, [this, job, reply, downloaded] {
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError) {
                finish(job, "Download failed: " + reply->errorString());
                return;
            }
            job->archive.write(reply->readAll());
            if (!job->archive.flush() || job->archive.error() != QFileDevice::NoError) {
                finish(job, job->archive.errorString());
                return;
            }
            // The slicer names plate downloads with an RFC 5987 Content-Disposition filename.
            const auto disposition = QString::fromUtf8(reply->rawHeader("Content-Disposition"));
            const auto encoded = disposition.section("filename*=utf-8''", 1, 1, QString::SectionCaseInsensitiveSeps).section(';', 0, 0);
            job->filename = QUrl::fromPercentEncoding(encoded.toUtf8());
            downloaded();
        });
    }

    void saveToDrive(const std::shared_ptr<Job> &job)
    {
        job->drive.refresh();
        if (!job->drive.isValid() || !job->drive.isReady()) {
            finish(job, "The USB drive was disconnected.");
            return;
        }
        job->filename.replace(QRegularExpression("[^A-Za-z0-9._-]"), "_");
        if (job->filename.isEmpty()) {
            finish(job, "The plate download had no filename.");
            return;
        }
        transferStatus("Saving to " + job->drive.displayName() + "…");
        // Writing to a USB drive can take many seconds; keep it off the UI thread.
        auto *watcher = new QFutureWatcher<QString>(this);
        connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, job] {
            watcher->deleteLater();
            const auto path = watcher->result();
            if (path.isEmpty()) {
                finish(job, "Could not save to " + job->drive.displayName() + ". Check that the drive is writable and has free space.");
                return;
            }
            ejectSavedDrive(job, path);
        });
        watcher->setFuture(QtConcurrent::run([root = QDir(job->drive.rootPath()), filename = job->filename,
                                                 source = job->archive.fileName()] {
            const QFileInfo name(filename);
            auto path = root.filePath(filename);
            for (int copy = 2; QFileInfo::exists(path); ++copy)
                path = root.filePath(QString("%1-%2.%3").arg(name.baseName()).arg(copy).arg(name.completeSuffix()));
            return QFile::copy(source, path) ? path : QString();
        }));
    }

    void ejectSavedDrive(const std::shared_ptr<Job> &job, const QString &path)
    {
        job->filename = QFileInfo(path).fileName();
        const auto driveName = job->drive.displayName();
        transferStatus("Ejecting " + driveName + "…");
        // The file is saved either way; an eject failure is reported, not treated as a failed save.
        ejectDrive(job->drive, this, [this, job, path, driveName](const QString &ejectError) {
            job->doneMessage = "Saved " + job->filename + " to " + driveName
                + (ejectError.isEmpty() ? ". Safe to remove." : ", but it could not be ejected.");
            job->result = {{"ok", true}, {"filename", job->filename}, {"drive", driveName}, {"path", path},
                {"ejected", ejectError.isEmpty()}};
            if (!ejectError.isEmpty()) job->result.insert("eject_error", ejectError);
            finish(job);
        });
    }

    void sendPlate(const std::shared_ptr<Job> &job)
    {
        try {
            ZipArchive archive(job->archive);
            const auto manifest = parseObject(archive.read("manifest.json"));
            const auto slices = manifest.value("slices").toArray();
            if (manifest.value("format").toString() != "mirdain" || slices.isEmpty())
                throw std::runtime_error("The archive has no Mirdain slices.");
            const auto source = manifest.value("version").toInt() >= 7 ? v7Plate(slices, job->sliceId, job->plate)
                : legacyPlate(slices, job->sliceId, job->plate);
            const auto &member = source.member;
            // Each native per-plate package contains one plain .gcode file.
            auto package = archive.read(member);
            QBuffer plate(&package);
            plate.open(QIODevice::ReadOnly);
            ZipArchive nativePlate(plate);
            const bool native = job->sender->fileFormat() == PrinterFile::Format::Gcode3mf;
            const auto gcodePath = plateGcodePath(nativePlate, native);
            auto gcode = nativePlate.read(gcodePath);
            if (gcode.isEmpty()) throw std::runtime_error("The sliced plate is empty.");
            job->filename = QFileInfo(member).fileName();
            if (!native) job->filename.chop(4); // .gcode.3mf -> .gcode
            job->filename.replace(QRegularExpression("[^A-Za-z0-9._-]"), "_");
            const auto md5 = QCryptographicHash::hash(gcode, QCryptographicHash::Md5).toHex();
            const auto bedType = source.bedType.isEmpty() ? packageBedType(nativePlate) : source.bedType;
            job->sender->send({native ? nativePlate.withoutDirectory("Objects") : std::move(gcode), job->filename,
                bedType, native ? gcodePath : QString{}, md5}, job->connection);
        } catch (const std::exception &error) {
            finish(job, QString::fromUtf8(error.what()));
        }
    }
};

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QApplication::setApplicationName("Mirdain Forward");
    QApplication::setApplicationVersion(FORWARD_APP_VERSION);
    QApplication::setQuitOnLastWindowClosed(false);
    try {
#ifdef Q_OS_WIN
        // Keep this handle until process exit so Inno Setup cannot replace a running app.
        if (!CreateMutexW(nullptr, FALSE, L"MirdainForwardRunning"))
            throw std::runtime_error("Cannot create the installer mutex.");
#endif
        const auto directory = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        if (!QDir().mkpath(directory))
            throw std::runtime_error(("Cannot create app directory: " + directory).toStdString());
        QLockFile lock(QDir(directory).filePath("forward.lock"));
        lock.setStaleLockTime(0);
        if (!lock.tryLock(0)) {
            if (lock.error() == QLockFile::LockFailedError) {
                // Forward is already running: ask it to open the slicer window and any models.
                QNetworkAccessManager network;
                QNetworkRequest request(QUrl(QString("http://127.0.0.1:%1/show").arg(ForwardPort)));
                request.setTransferTimeout(3000);
                request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
                const auto paths = QJsonArray::fromStringList(modelPaths(app.arguments().mid(1)));
                QJsonObject body{{"paths", paths}};
                if (const auto printer = gwaithPrinter(app.arguments()); !printer.isEmpty()) body.insert("gwaith_printer", printer);
                auto *reply = network.post(request, QJsonDocument(body).toJson(QJsonDocument::Compact));
                QObject::connect(reply, &QNetworkReply::finished, &app, &QApplication::quit);
                return app.exec();
            }
            throw std::runtime_error("Cannot lock Mirdain Forward's app directory.");
        }
        Forwarder forwarder;
        if (!forwarder.listen()) {
            MirdainDialog::exec({"Mirdain Forward can’t start", "Another program is using 127.0.0.1:18744, the address "
                "Forward listens on. Is Mirdain Forward already running?", MirdainDialog::Kind::Warning});
            return 1;
        }
        QTimer::singleShot(0, &forwarder, &Forwarder::start);
        // Windows passes a model opened from Explorer on the command line, after the printer when
        // it came from the Send to Gwaith menu.
        const auto models = modelPaths(app.arguments().mid(1));
        const auto printer = gwaithPrinter(app.arguments());
        QTimer::singleShot(0, &forwarder, [&forwarder, models, printer] {
            if (printer.isEmpty()) forwarder.openModels(models);
            else forwarder.sendToGwaith(models, printer);
        });
        return app.exec();
    } catch (const std::exception &error) {
        MirdainDialog::exec({"Mirdain Forward stopped", QString::fromUtf8(error.what()), MirdainDialog::Kind::Warning});
        return 1;
    }
}
