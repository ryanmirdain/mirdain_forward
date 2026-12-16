#include "app/Account.h"
#include "app/AppConfig.h"
#include "app/AppPreferences.h"
#include "app/LocalAddress.h"
#include "link/LinkStatus.h"
#include "app/MirdainDialog.h"
#include "app/SetupServer.h"
#include "platform/DragWatcher.h"
#include "app/Notifications.h"
#include "platform/AppUpdater.h"
#include "platform/ApplicationReopen.h"
#include "platform/ForwardWindow.h"
#include "platform/RemovableDrives.h"
#include "platform/ShellMenu.h"
#include "platform/SlicerWindow.h"
#include "printers/BambuDiscovery.h"
#include "printers/PrinterSender.h"
#include "printers/OrganizationPrinters.h"
#include "gwaith/GwaithConversation.h"
#include "gwaith/GwaithRuns.h"

#include <QApplication>
#include <QDesktopServices>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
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
// Passed to the Forward that a signed-out Forward starts: it waits for that one to exit.
static const QString RelaunchArgument = "--relaunch";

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

// One Save to USB: the plate file downloaded, then copied to the drive and the drive ejected.
struct Job {
    explicit Job(Reply reply) : reply(std::move(reply)) {}
    Reply reply;
    QByteArray downloadAuthorization;
    QTemporaryFile file;
    QString filename;
    QStorageInfo drive;
    QString doneMessage;
    // The notification's title while the transfer runs.
    QString noticeTitle;
    // The transfer's notification, opened with its first status.
    std::unique_ptr<Notification> notice;
    QJsonObject result;
};

class Forwarder : public QObject {
public:
    Forwarder() : organizationPrinters(config)
    {
        account.openUrl = [](const QUrl &url) { QDesktopServices::openUrl(url); };
        // Gwaith's background slicing, shown as notifications. Clicking a run, which is possible
        // only while it has a session, opens that session and its chat.
        gwaith = std::make_unique<GwaithRuns>(account, network, notifications, [this](const GwaithAutoSlice &run) {
            slicer->openSession(run.sessionId(), run.conversationId(), run.organization());
        });
        // Every Gwaith conversation Forward is running, its auto-slices, with
        // what Gwaith is doing in each. Hidden while there are none; its title counts the ones
        // working whenever the menu opens; its entries are rebuilt each time it opens.
        activity = new QMenu("Gwaith Activity", &menu);
        menu.addMenu(activity);
        connect(activity, &QMenu::aboutToShow, this, [this] { fillActivity(); });
        connect(&menu, &QMenu::aboutToShow, this, [this] { updateActivityTitle(); });
        // Each organization printer Link handles, and whether it's connected, standing by, or not.
        linkMenu = menu.addMenu("Link");
        linkMenu->setToolTipsVisible(true);
        connect(linkMenu, &QMenu::aboutToShow, this, [this] {
            fillLinkMenu();
            linkMenuTick.start();
        });
        connect(linkMenu, &QMenu::aboutToHide, &linkMenuTick, &QTimer::stop);
        // Counts down each printer's retry while the menu is open.
        linkMenuTick.setInterval(1000);
        connect(&linkMenuTick, &QTimer::timeout, this, [this] { fillLinkMenu(); });
        listenForLink();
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

        server.route("/usb", QHttpServerRequest::Method::Post | QHttpServerRequest::Method::Options,
            this, [this](const QHttpServerRequest &request, QHttpServerResponder &responder) {
                route(request, responder, [this](const QJsonObject &body, Reply reply) { startUsb(body, reply); });
            });

        // The slicer's Add Printer page fills in a Bambu LAN printer's serial number from its
        // address, as Forward's own page does through /api/app/bambu-serial.
        server.route("/bambu-serial", QHttpServerRequest::Method::Post | QHttpServerRequest::Method::Options,
            this, [this](const QHttpServerRequest &request, QHttpServerResponder &responder) {
                route(request, responder, [this](const QJsonObject &body, Reply reply) { startBambuSerial(body, reply); });
            });

        // Checks that a printer answers at a connection, and is the printer it names, without
        // saving or monitoring it: the slicer's Add Printer page checks a connection before saving.
        server.route("/probe", QHttpServerRequest::Method::Post | QHttpServerRequest::Method::Options,
            this, [this](const QHttpServerRequest &request, QHttpServerResponder &responder) {
                route(request, responder, [this](const QJsonObject &body, Reply reply) { startProbe(body, reply); });
            });

        // Cognito's redirect for a sign-in started by Forward's onboarding (see Account) or in the
        // slicer window (see SlicerWindow::completeSignIn).
        server.route("/callback", QHttpServerRequest::Method::Get, this, [this](const QHttpServerRequest &request) {
            const QUrlQuery callback(request.url());
            if (!account.completeSignIn(callback)) slicer->completeSignIn(callback);
            // In the style of Forward's own pages (web/src/styles/base.css).
            return QHttpServerResponse("text/html", "<!doctype html><meta charset=utf-8>"
                "<meta name=viewport content=\"width=device-width,initial-scale=1\"><title>Signed in - Mirdain Forward</title>"
                "<style>"
                ":root{color-scheme:dark}"
                "body{margin:0;min-height:100vh;display:grid;place-items:center;background:#010305;color:#e7eef4;"
                "font:16px/1.6 'Aileron',-apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif;-webkit-font-smoothing:antialiased}"
                "main{width:min(40rem,calc(100% - 3rem));text-align:center}"
                ".mark{width:3rem;height:3rem;margin:0 auto 1.25rem;display:grid;place-items:center;border-radius:50%;"
                "background:#172429;border:1px solid #3b4e57;color:#e967c8}"
                "h1{margin:0 0 .5rem;font-size:1.5rem;font-weight:600;letter-spacing:-.01em}"
                "p{margin:0;color:#a8b7c5}"
                "</style>"
                "<main><div class=mark><svg width=22 height=22 viewBox=\"0 0 24 24\" fill=none stroke=currentColor "
                "stroke-width=2.5 stroke-linecap=round stroke-linejoin=round aria-hidden=true><path d=\"M5 12.5l4.5 4.5L19 7.5\"/></svg></div>"
                "<h1>Signed in</h1><p>Return to Mirdain Forward to continue. You can close this tab.</p></main>");
        });

        // The embedded slicer reaches the same handlers through a native bridge instead of HTTP.
        slicer = std::make_unique<SlicerWindow>(slicerUrl(account.organization()),
            [this](const QString &method, const QJsonObject &body, const SlicerWindow::Reply &bridgeReply) {
                const Reply reply = [bridgeReply](Status status, const QJsonObject &result) {
                    bridgeReply(int(status), result);
                };
                if (method == "usb") startUsb(body, reply);
                else if (method == "bambu-serial") startBambuSerial(body, reply);
                else if (method == "probe") startProbe(body, reply);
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
                    signOut();
                    reply(Status::Ok, {});
                } else if (method == "preferences") reply(Status::Ok, preferences.toJson());
                // The slicer's Settings tab: as onboarding's step, with Link and quitting on close too.
                else if (method == "savePreferences") {
                    preferences.save(body.value("launchAtSignIn").toBool(), body.value("notifications").toBool(),
                        body.value("updates").toBool(), body.value("quitOnClose").toBool(), body.value("runLink").toBool(true),
                        body.value("powerSaving").toBool(preferences.linkPowerSaving()));
                    reply(Status::Ok, preferences.toJson());
                } else if (method == "startupSettings") {
                    preferences.openStartupSettings();
                    reply(Status::Ok, {});
                } else if (method == "addPrinter") {
                    // Printers are added on the slicer's own Add Printer tab.
                    reply(Status::Ok, {});
                    slicer->addPrinter();
                } else reply(Status::NotFound, {{"error", "Unknown Forward method."}});
            });
        const auto first = menu.actions().first();
        auto *openSlicer = new QAction("Open Slicer", &menu);
        connect(openSlicer, &QAction::triggered, this, [this] { slicer->showSlicer(); });
        menu.insertAction(first, openSlicer);
        organizationAction = new QAction(&menu);
        connect(organizationAction, &QAction::triggered, this, [this] { forwardWindow.show(forwardPage("/organization")); });
        menu.insertAction(first, organizationAction);
        signOutAction = new QAction("Sign Out", &menu);
        connect(signOutAction, &QAction::triggered, this, [this] { signOut(); });
        menu.insertAction(first, signOutAction);
        menu.insertSeparator(first);
        updateOrganizationAction();
        // Setup hands over to the slicer, in its window, once Forward is signed in to an organization.
        setup.openSlicer = [this](bool addPrinter) {
            forwardWindow.close();
            if (addPrinter) slicer->addPrinter();
            else slicer->showSlicer();
        };
        preferences.linkChanged = [this] { restartLink(); };
        preferences.powerSavingChanged = [this] { updateLinkPowerSaving(); };
        linkRetry.setSingleShot(true);
        linkRetry.setInterval(5000);
        connect(&linkRetry, &QTimer::timeout, this, [this] { restartLink(); });
        connect(&link, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
            if (linkStopping) return;
            qWarning() << "Link exited unexpectedly" << status << code << "- restarting in 5 seconds";
            refreshLinkMenu();
            linkRetry.start();
        });
        linkIdleTimer.setSingleShot(true);
        linkIdleTimer.setInterval(30 * 60 * 1000);
        connect(&linkIdleTimer, &QTimer::timeout, this, [this] {
            linkIdle = true;
            restartLink();
        });
        // Gwaith's drop targets and Explorer's menu follow the organization's printers.
        setup.printersChanged = [this] { updateShellMenu(); };
        setup.organizationChanged = [this] {
            restartLink();
            updateOrganizationAction();
            slicer->setSlicerUrl(slicerUrl(account.organization()));
            updateShellMenu();
        };
#ifdef Q_OS_WIN
        // Windows tucks new tray icons behind the overflow arrow, so point out where Forward stays.
        setup.onboardingCompleted = [this] {
            notifications.open({Notifications::Reason::TrayHint, "Forward lives down here",
                "Right-click the Mirdain icon in the system tray to open the slicer, add printers, or quit."})->release(-1);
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
        // With power saving on, Link also follows the window.
        slicer->visibilityChanged = [this] {
            notifications.setWindowVisible(slicer->visible());
            updateLinkPowerSaving();
        };
        account.changed = [this] {
            restartLink();
            slicer->accountChanged();
            // Signing out forgets the organization, which unlocks the slicer's.
            slicer->setSlicerUrl(slicerUrl(account.organization()));
            updateOrganizationAction();
            updateShellMenu();
            // Back from the browser: to setup if its window is open, else to the slicer.
            if (account.signedIn() && !forwardWindow.bringForward()) slicer->show();
        };
        // Models dropped on the panel that appears under the tray icon during a drag go to Gwaith,
        // which slices them in the background (see GwaithRuns).
        dragWatcher = std::make_unique<DragWatcher>(tray, [this] {
            QList<DragWatcher::Target> targets;
            for (const auto &printer : organizationPrinters.entries()) targets.append({printer.id, printer.name});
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
            else if (paths.isEmpty()) showMain();
            else slicer->openFiles(modelPaths(paths));
            return QHttpServerResponse(Status::NoContent);
        });
        qApp->installEventFilter(this);
    }

    void openModels(const QStringList &paths) { slicer->openFiles(paths); }

    // Signing out forgets everything Forward keeps (settings, the organization and its printers,
    // the slicer's website data), then restarts Forward, which opens setup as for a new install.
    void signOut()
    {
        config.clear();
        account.signOut();
        forwardWindow.close();
        slicer->clearData([] {
            QProcess::startDetached(QCoreApplication::applicationFilePath(), {RelaunchArgument});
            qApp->quit();
        });
    }

    // The slicer once setup is done; until then, setup in Forward's own window.
    void showMain()
    {
        if (setup.onboardingComplete()) slicer->show();
        else forwardWindow.show(forwardPage());
    }

    // Models from Explorer's Send to Gwaith menu, for the organization printer with this ID.
    void sendToGwaith(const QStringList &paths, const QString &printerId)
    {
        QString name;
        for (const auto &printer : organizationPrinters.entries())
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
        else forwardWindow.show(forwardPage());
        // Keep the organization and the menu's printers in step with Mirdain: a saved organization
        // the account no longer belongs to gives way to one it does, and Link restarts for it.
        // Without Mirdain, Link still starts for the saved one.
        if (account.signedIn() && setup.onboardingComplete())
            setup.reloadOrganization([this](const QString &error) { if (!error.isEmpty()) restartLink(); });
        updater.start();
        // Forward launched at sign-in starts without its window, so power saving's countdown starts too.
        updateLinkPowerSaving();
        connect(qApp, &QCoreApplication::aboutToQuit, this, [this] { stopLink(); });
        // Installed once the app has finished launching, so AppKit's own handler doesn't replace it.
        onApplicationReopen([this] { showMain(); });
    }

private:
    // Mirdain Forward Link, beside this app's executable, connects Mirdain for the organization's
    // printers on this network. It reads Forward's sign-in and organization once, at launch, so it
    // starts again whenever they change, and only runs while both are set. Its log goes to
    // Forward's own output.
    QProcess link;
    // Link exiting on its own, as in a crash, starts it again after linkRetry's 5 seconds, like its
    // systemd service on Linux. The exits stopLink causes don't count.
    QTimer linkRetry;
    bool linkStopping = false;
    void stopLink()
    {
        linkRetry.stop();
        if (link.state() == QProcess::NotRunning) return;
        linkStopping = true;
        link.kill();
        link.waitForFinished(3000);
        linkStopping = false;
    }
    void restartLink()
    {
        stopLink();
        linkPrinters = {};
        linkReported = false;
        refreshLinkMenu();
        const auto organization = account.organization().value("id").toInt();
        if (!account.signedIn() || organization <= 0 || !preferences.linkEnabled()) return;
        if (preferences.linkPowerSaving() && linkIdle) return;
        link.setProgram(QCoreApplication::applicationDirPath() + "/mirdain_link");
        link.setArguments({"--api-url", FORWARD_API_URL, "--forward-login", "--organization", QString::number(organization),
            "--parent-pid", QString::number(QCoreApplication::applicationPid())});
        link.setProcessChannelMode(QProcess::ForwardedChannels);
        link.start();
    }

    // Power saving: once the window has been closed or minimized for linkIdleTimer's 30 minutes,
    // Link is idle and stays stopped until the window is open again.
    QTimer linkIdleTimer;
    bool linkIdle = false;
    void updateLinkPowerSaving()
    {
        if (preferences.linkPowerSaving() && !slicer->shown()) {
            if (!linkIdle && !linkIdleTimer.isActive()) linkIdleTimer.start();
            return;
        }
        linkIdleTimer.stop();
        if (!linkIdle) return;
        linkIdle = false;
        restartLink();
    }

    // Link reports its printers on LinkStatus.h's local socket. Only the latest connection counts:
    // a restarted Link replaces the one before it.
    QLocalServer linkServer;
    QLocalSocket *linkSocket = nullptr;
    QJsonArray linkPrinters;
    // Why Link couldn't list the organization's printers, or empty.
    QString linkError;
    // Link has sent its printers since it last started.
    bool linkReported = false;
    QMenu *linkMenu = nullptr;
    QTimer linkMenuTick;

    void listenForLink()
    {
        // A socket file left by a Forward that quit unexpectedly would block listening.
        QLocalServer::removeServer(LinkStatus::SocketName);
        linkServer.setSocketOptions(QLocalServer::UserAccessOption);
        if (!linkServer.listen(LinkStatus::SocketName)) qWarning() << "Link status socket:" << linkServer.errorString();
        connect(&linkServer, &QLocalServer::newConnection, this, [this] {
            while (auto *socket = linkServer.nextPendingConnection()) {
                if (linkSocket) linkSocket->disconnectFromServer();
                linkSocket = socket;
                connect(socket, &QLocalSocket::readyRead, this, [this, socket] {
                    while (socket->canReadLine()) {
                        const auto line = socket->readLine();
                        if (socket != linkSocket) continue;
                        const auto message = QJsonDocument::fromJson(line).object();
                        if (message.contains("task")) {
                            linkTask(message.value("task").toObject());
                            continue;
                        }
                        if (message.contains("notice")) {
                            linkNotice(message.value("notice").toObject());
                            continue;
                        }
                        if (message.value("printers_changed").toBool()) {
                            setup.reloadPrinters();
                            continue;
                        }
                        linkPrinters = message.value("printers").toArray();
                        linkError = message.value("error").toString();
                        linkReported = true;
                        refreshLinkMenu();
                    }
                });
                connect(socket, &QLocalSocket::disconnected, this, [this, socket] {
                    if (socket == linkSocket) {
                        linkSocket = nullptr;
                        linkNotices.clear();
                        linkPrinters = {};
                        linkReported = false;
                        refreshLinkMenu();
                    }
                    socket->deleteLater();
                });
            }
        });
    }

    // Each Link task's notification while it downloads and sends, by task ID.
    std::map<QString, std::unique_ptr<Notification>> taskNotices;

    // A step of a Mirdain task a printer Link leads prints (LinkStatus.h), as a print
    // notification: one, updated in place, from receiving the task until the print starts, then
    // none while it prints, and a new one when it ends. Like Link's notices, they show over the
    // slicer window too, since nothing in the window shows Link's prints.
    void linkTask(const QJsonObject &task)
    {
        namespace Stage = LinkStatus::Task;
        using Reason = Notifications::Reason;
        using Indicator = Notifications::Indicator;
        const auto id = task.value("id").toString();
        const auto stage = task.value("stage").toString();
        const auto printer = task.value("printer").toString();
        const auto name = task.value("name").toString();
        const auto message = task.value("message").toString();
        const auto progress = task.value("progress").toDouble(-1);
        const auto plate = name.isEmpty() ? QString("a print") : name;
        if (stage == Stage::Received || stage == Stage::Downloading || stage == Stage::Sending) {
            Notifications::Content content{Reason::PlateProgress, printer, "Received " + plate, Indicator::Spinner};
            content.overWindow = true;
            if (stage != Stage::Received) {
                content.body = stage == Stage::Downloading ? "Downloading " + plate
                    : message.isEmpty() ? "Sending " + plate + " to the printer" : message;
                if (progress >= 0) {
                    content.indicator = Indicator::Progress;
                    content.progress = progress;
                }
            }
            auto &notice = taskNotices[id];
            if (!notice) notice = notifications.open(content);
            else notice->update(content);
            return;
        }
        // Once the printer starts, the progress notification goes away and nothing shows while it
        // prints; its end, or a failure before it started, is a new notification.
        taskNotices.erase(id);
        if (stage == Stage::Printing) return;
        const auto settle = [&](Notifications::Content content, int lingerMs) {
            content.overWindow = true;
            notifications.open(content)->release(lingerMs);
        };
        if (stage == Stage::Complete)
            settle({Reason::PrintFinished, printer, "Finished " + plate, Indicator::Done}, PlateNotificationTimeout);
        else if (stage == Stage::Cancelled)
            settle({Reason::PrintFinished, printer, "Cancelled " + plate, Indicator::None}, PlateNotificationTimeout);
        else if (stage == Stage::Failed)
            settle({Reason::PlateFailed, printer, message.isEmpty() ? plate + " failed" : plate + " failed: " + message,
                Indicator::Failed}, -1);
    }

    // Link's open notices, by Link's ID.
    std::map<QString, std::unique_ptr<Notification>> linkNotices;

    // A notice Link sent (LinkStatus.h): opened, or updated in place while open, and shown over the
    // slicer window too.
    void linkNotice(const QJsonObject &notice)
    {
        namespace Name = LinkStatus::Indicator;
        using Indicator = Notifications::Indicator;
        static const QMap<QString, Indicator> indicators{
            {Name::Spinner, Indicator::Spinner},
            {Name::Progress, Indicator::Progress},
            {Name::Done, Indicator::Done},
            {Name::Failed, Indicator::Failed},
            {Name::Attention, Indicator::Attention},
        };
        Notifications::Content content{Notifications::Reason::LinkNotice, notice.value("title").toString(),
            notice.value("body").toString(), indicators.value(notice.value("indicator").toString(), Indicator::None),
            notice.value("progress").toDouble()};
        content.overWindow = true;
        const auto id = notice.value("id").toString();
        auto &handle = linkNotices[id];
        if (handle && handle->active()) handle->update(content);
        else handle = notifications.open(content);
        if (notice.contains("linger")) {
            handle->release(notice.value("linger").toInt());
            linkNotices.erase(id);
        }
    }

    // Rebuilt each time the menu opens, and while it's open when Link reports.
    void refreshLinkMenu()
    {
        if (linkMenu && linkMenu->isVisible()) fillLinkMenu();
    }

    void fillLinkMenu()
    {
        // Lines of (text, tooltip). The menu's items are updated in place when the lines match
        // them in number, so the countdown doesn't make the open menu flicker.
        QList<std::pair<QString, QString>> lines;
        const auto show = [this, &lines] {
            auto actions = linkMenu->actions();
            if (actions.size() != lines.size()) {
                linkMenu->clear();
                actions.clear();
                for (qsizetype i = 0; i < lines.size(); ++i) {
                    actions.append(linkMenu->addAction(QString()));
                    actions.last()->setEnabled(false);
                }
            }
            for (qsizetype i = 0; i < lines.size(); ++i) {
                actions[i]->setText(lines[i].first);
                actions[i]->setToolTip(lines[i].second);
            }
        };
        const auto note = [&](const QString &text) {
            lines.append({text, {}});
            show();
        };
        if (!account.signedIn()) return note("Sign in to connect printers");
        if (account.organization().isEmpty()) return note("Choose an organization to connect printers");
        if (!preferences.linkEnabled()) return note("Turned off in Settings");
        if (preferences.linkPowerSaving() && linkIdle) return note("Paused to save power until you open Forward");
        if (link.state() == QProcess::NotRunning) return note("Link isn’t running");
        if (!linkReported) return note("Looking for printers…");
        if (!linkError.isEmpty()) lines.append({"Couldn’t list printers: " + linkError, {}});
        if (linkPrinters.isEmpty()) return linkError.isEmpty() ? note("No printers to connect") : show();
        static const QMap<QString, QString> labels{
            {LinkStatus::Connected, "Connected"},
            {LinkStatus::Standby, "Standby"},
            {LinkStatus::NotConnected, "Not connected"},
            {LinkStatus::Checking, "Checking…"},
            {LinkStatus::Connecting, "Connecting…"},
        };
        for (const auto &value : std::as_const(linkPrinters)) {
            const auto printer = value.toObject();
            const auto state = printer.value("state").toString();
            auto label = labels.value(state, state);
            if (printer.contains("retry_at")) {
                const auto seconds = std::max<qint64>(0,
                    (printer.value("retry_at").toInteger() - QDateTime::currentMSecsSinceEpoch() + 999) / 1000);
                label += seconds == 0 ? QString(", retrying…")
                    : seconds < 60 ? QString(", retry in %1s").arg(seconds)
                    : QString(", retry in %1m").arg((seconds + 59) / 60);
            }
            auto detail = printer.value("detail").toString();
            if (state == LinkStatus::Standby) detail = "Another Mirdain Forward is this printer’s connection; this one takes over if it stops.";
            lines.append({QString("%1 — %2").arg(printer.value("name").toString(), label), detail});
        }
        show();
    }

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
        activity->menuAction()->setVisible(!latest.isEmpty());
    }

    // One entry per conversation: its icon and what it is about, with what Gwaith is doing or how it
    // ended, then Open in Slicer (its session and chat) and Cancel (while Gwaith is still answering).
    void fillActivity()
    {
        qDeleteAll(activity->findChildren<QMenu *>(Qt::FindDirectChildrenOnly));
        activity->clear();
        const auto latest = latestConversations();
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
    // Forward's own pages: setup and Organization.
    ForwardWindow forwardWindow;
    AppConfig config;
    OrganizationPrinters organizationPrinters;
    QSystemTrayIcon tray;
    Notifications notifications{tray, [this] { return preferences.notificationsEnabled(); }};
    AppUpdater updater{menu};
    AppPreferences preferences{config, updater};
    Account account{config, network, FORWARD_API_URL};
    SetupServer setup{server, config, preferences, account, organizationPrinters, SlicerUrl};
    QMenu *activity;
    QAction *organizationAction;
    QAction *signOutAction;
    std::shared_ptr<Job> active;
    // The window closed mid-transfer with Quit when the window closes on: quit once it ends.
    bool quitWhenIdle = false;
    std::unique_ptr<SlicerWindow> slicer;
    std::unique_ptr<DragWatcher> dragWatcher;
    std::unique_ptr<GwaithRuns> gwaith;

    // Starts a background Gwaith run, which works in the organization Forward is signed in to.
    void startGwaith(const QStringList &files, const GwaithAutoSlice::Printer &printer, const QString &notes)
    {
        const auto paths = modelPaths(files);
        const auto organization = account.organization();
        if (paths.isEmpty()) return;
        if (!account.signedIn() || organization.isEmpty()) {
            forwardWindow.show(forwardPage("/organization"));
            return;
        }
        gwaith->start(organization.value("id").toInteger(), paths, printer, notes);
    }

    // Explorer's Send to Gwaith menu lists the organization's printers while signed in.
    void updateShellMenu()
    {
        QList<ShellMenu::Printer> printers;
        if (account.signedIn() && !account.organization().isEmpty())
            for (const auto &printer : organizationPrinters.entries())
                if (!printer.id.isEmpty()) printers.append({printer.id, printer.name});
        ShellMenu::update(printers);
    }

    void updateOrganizationAction()
    {
        const auto name = account.organization().value("name").toString();
        organizationAction->setText(name.isEmpty() ? "Choose Organization…" : "Organization: " + name + "…");
        signOutAction->setVisible(account.signedIn());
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
        download(job, url, [this, job] { saveToDrive(job); });
    }

    void startBambuSerial(const QJsonObject &body, const Reply &reply)
    {
        findBambuSerial(body.value("host").toString().trimmed(), this, [reply](const QString &serial) {
            if (serial.isEmpty()) reply(Status::NotFound, {{"error", "No Bambu Lab printer answered at that address."}});
            else reply(Status::Ok, {{"ok", true}, {"serial", serial}});
        });
    }

    // Replies {"ok": true, "outcome": "confirmed" | "reachable" | "wrong_printer" | "unreachable",
    // "detail"} once the probe finishes; 400 for a connection that can't be probed.
    void startProbe(const QJsonObject &body, const Reply &reply)
    {
        const auto connection = body.value("connection").toObject();
        std::unique_ptr<PrinterProbe> created;
        try {
            created = PrinterSender::create(connection.value("protocol").toString())->createProbe(connection);
        } catch (const std::exception &error) {
            reply(Status::BadRequest, {{"error", error.what()}});
            return;
        }
        auto *probe = created.release();
        connect(probe, &PrinterProbe::finished, this, [probe, reply](const ProbeResult &result) {
            reply(Status::Ok, {{"ok", true}, {"outcome", result.outcomeName()}, {"detail", result.detail}});
            probe->deleteLater();
        });
        probe->start();
    }

    // The transfer's notification.
    void transferStatus(const QString &message)
    {
        if (!active) return;
        const Notifications::Content content{Notifications::Reason::PlateProgress, active->noticeTitle, message,
            Notifications::Indicator::Spinner};
        if (!active->notice) active->notice = notifications.open(content);
        else active->notice->update(content);
    }

    void finish(std::shared_ptr<Job> job, const QString &error = {})
    {
        const auto message = error.isEmpty() ? job->doneMessage : error;
        // The notification closes itself; the tray icon's tooltip keeps the last status.
        const Notifications::Content content{error.isEmpty() ? Notifications::Reason::PlateSavedToUsb : Notifications::Reason::PlateFailed,
            error.isEmpty() ? "Saved to USB" : "Couldn’t save to USB", message,
            error.isEmpty() ? Notifications::Indicator::Done : Notifications::Indicator::Failed};
        if (!job->notice) job->notice = notifications.open(content);
        else job->notice->update(content);
        job->notice->release(PlateNotificationTimeout);
        tray.setToolTip("Mirdain Forward - " + message);
        job->reply(error.isEmpty() ? Status::Ok : Status::BadGateway,
            error.isEmpty() ? job->result : QJsonObject{{"error", error}});
        active.reset();
        updater.endTransfer();
        if (quitWhenIdle) qApp->quit();
    }

    void download(const std::shared_ptr<Job> &job, const QUrl &url, std::function<void()> downloaded)
    {
        if (!job->file.open()) {
            finish(job, job->file.errorString());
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
        connect(reply, &QNetworkReply::readyRead, this, [job, reply] { job->file.write(reply->readAll()); });
        connect(reply, &QNetworkReply::finished, this, [this, job, reply, downloaded] {
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError) {
                finish(job, "Download failed: " + reply->errorString());
                return;
            }
            job->file.write(reply->readAll());
            if (!job->file.flush() || job->file.error() != QFileDevice::NoError) {
                finish(job, job->file.errorString());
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
                                                 source = job->file.fileName()] {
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

};

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QApplication::setApplicationName("Mirdain Forward");
    QApplication::setApplicationVersion(FORWARD_APP_VERSION);
    QApplication::setQuitOnLastWindowClosed(false);
    try {
        const auto directory = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        if (!QDir().mkpath(directory))
            throw std::runtime_error(("Cannot create app directory: " + directory).toStdString());
        QLockFile lock(QDir(directory).filePath("forward.lock"));
        lock.setStaleLockTime(0);
        if (!lock.tryLock(app.arguments().contains(RelaunchArgument) ? 30000 : 0)) {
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
