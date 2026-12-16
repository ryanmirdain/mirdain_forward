#include "app/Account.h"
#include "app/AppConfig.h"
#include "link/LinkConsole.h"
#include "link/LinkService.h"
#include "link/LinkSignIn.h"
#include "link/StatusChannel.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDebug>
#include <QNetworkAccessManager>
#include <QTimer>

#include <memory>

#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

#ifdef Q_OS_LINUX
#include <QFileInfo>
#include <QProcess>
#include <QTemporaryFile>

#include <pwd.h>

// Installs this binary as the systemd service mirdain-forward-link, run as the current user so it
// uses the Link token this user linked with, and starts it. Writing the unit and running
// systemctl go through sudo, which asks for the password in the terminal.
static int installLinkService(const QString &apiUrl)
{
    const auto unitPath = QStringLiteral("/etc/systemd/system/mirdain-forward-link.service");
    const auto binary = QCoreApplication::applicationFilePath();
    QString exec = QString("\"%1\" --plain").arg(binary);
    if (apiUrl != FORWARD_API_URL) exec += QString(" --api-url \"%1\"").arg(apiUrl);
    const QString unit = QString(
        "[Unit]\n"
        "Description=Mirdain Forward Link\n"
        "Wants=network-online.target\n"
        "After=network-online.target\n"
        "\n"
        "[Service]\n"
        "Type=simple\n"
        "User=%1\n"
        "WorkingDirectory=%2\n"
        "ExecStart=%3\n"
        "Restart=on-failure\n"
        "RestartSec=5\n"
        "TimeoutStopSec=20\n"
        "\n"
        "[Install]\n"
        "WantedBy=multi-user.target\n")
        .arg(QString::fromLocal8Bit(getpwuid(getuid())->pw_name), QFileInfo(binary).absolutePath(), exec);

    QTemporaryFile file;
    file.open();
    file.write(unit.toUtf8());
    file.flush();

    const QList<QStringList> steps = {
        {"install", "-m", "644", file.fileName(), unitPath},
        {"systemctl", "daemon-reload"},
        {"systemctl", "enable", "mirdain-forward-link.service"},
        // Restart, not start: an earlier install keeps running the old binary otherwise.
        {"systemctl", "restart", "mirdain-forward-link.service"},
    };
    for (const auto &step : steps) {
        if (QProcess::execute("sudo", step) != 0) {
            qCritical().noquote() << "Failed: sudo" << step.join(' ');
            return 1;
        }
    }
    qInfo().noquote() << "Installed and started mirdain-forward-link.service (" + unitPath + ")."
                      << "Logs: journalctl -u mirdain-forward-link -f";
    return 0;
}
#endif

// Mirdain Forward Link: connects Mirdain for the organization printers this computer can reach,
// without windows, beside Mirdain Forward or on its own. On its own it signs in with a Link token
// of its own (LinkSignIn), kept in link.json. Mirdain Forward starts it with --forward-login, to
// use Forward's sign-in and chosen organization from Forward's settings, which it only reads.
int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    // The same settings location as Mirdain Forward, which sets only its application name.
    QCoreApplication::setApplicationName("Mirdain Forward");

    QCommandLineParser parser;
    parser.setApplicationDescription("Connects Mirdain for the organization's printers on this network.");
    parser.addHelpOption();
    const QCommandLineOption apiOption("api-url", "Mirdain API to connect to.", "url", FORWARD_API_URL);
    const QCommandLineOption forwardLoginOption("forward-login",
        "Use Mirdain Forward's sign-in and organization instead of Link's own Link token.");
    const QCommandLineOption organizationOption("organization",
        "Organization ID, instead of Forward's chosen one. Only with --forward-login.", "id");
    const QCommandLineOption parentOption("parent-pid", "Exit when this process, Mirdain Forward, is gone.", "pid");
    // Without a terminal, as under systemd or with output to a file, Link logs plain lines anyway.
    const QCommandLineOption plainOption("plain",
        "Log plain lines instead of the live display, even in a terminal. Automatic when output isn't a terminal (systemd, a pipe or a file).");
    parser.addOptions({apiOption, forwardLoginOption, organizationOption, parentOption, plainOption});
#ifdef Q_OS_LINUX
    const QCommandLineOption installOption("install-service",
        "Link this computer if it isn't yet, then install and start Link as the systemd service "
        "mirdain-forward-link, run as you. Run it without sudo: it asks for sudo itself.");
    parser.addOption(installOption);
#endif
    parser.process(app);
    const auto apiUrl = parser.value(apiOption);
    bool installService = false;
#ifdef Q_OS_LINUX
    installService = parser.isSet(installOption);
    if (installService && (getuid() == 0 || parser.isSet(forwardLoginOption))) {
        qCritical() << "Run --install-service as the user the service should run as, without sudo or --forward-login.";
        return 1;
    }
#endif

    // Started by Mirdain Forward: stop with it, even when it quits without stopping Link (it
    // crashed or was killed). Its children then belong to another process.
    QTimer parentCheck;
#ifdef Q_OS_UNIX
    if (parser.isSet(parentOption)) {
        const auto parent = parser.value(parentOption).toLongLong();
        QObject::connect(&parentCheck, &QTimer::timeout, &app, [parent] {
            if (getppid() != parent) QCoreApplication::quit();
        });
        parentCheck.start(2000);
    }
#endif

    const bool forwardLogin = parser.isSet(forwardLoginOption);
    AppConfig config(forwardLogin ? "printers.json" : "link.json");
    QNetworkAccessManager network;
    Account account(config, network, apiUrl, true);

    // On its own in a terminal, Link shows a live display instead of log lines. Beside Forward,
    // its output is Forward's.
    std::unique_ptr<LinkConsole> console;
    // Installing prints the linking code as plain lines, so sudo's prompt doesn't land in the display.
    if (!forwardLogin && !installService && !parser.isSet(plainOption) && LinkConsole::available()) console = std::make_unique<LinkConsole>(apiUrl);

    std::unique_ptr<LinkService> service;
    // Tells Mirdain Forward, when it's running, each printer's state for its Link menu.
    StatusChannel channel;
    const auto run = [&](int organization) {
        service = std::make_unique<LinkService>(account, apiUrl, organization);
        service->changed = [&] {
            channel.send(service->printers(), service->listError());
            if (console) console->setPrinters(service->printers(), service->listError());
        };
        service->taskEvent = [&](const QJsonObject &event) {
            channel.sendTask(event);
            if (console) console->task(event);
        };
        service->notice = [&](const QJsonObject &notice) { channel.sendNotice(notice); };
        service->organizationPrintersChanged = [&] { channel.sendPrintersChanged(); };
        channel.start();
        service->start();
        qInfo() << "Mirdain Forward Link started for organization" << organization << "on" << apiUrl;
    };

    if (forwardLogin) {
        if (!account.signedIn()) {
            qCritical() << "Mirdain Forward isn't signed in. Sign in from Forward, then start Link again.";
            return 1;
        }
        const auto organization = parser.isSet(organizationOption) ? parser.value(organizationOption).toInt()
            : account.organization().value("id").toInt();
        if (organization <= 0) {
            qCritical() << "Choose an organization in Mirdain Forward, or pass --organization.";
            return 1;
        }
        // Signed out (the refresh token was rejected): nothing left to connect with.
        account.changed = [] { QCoreApplication::exit(1); };
        run(organization);
        return app.exec();
    }

    // Link's own Link token, for the API it was made on.
    LinkSignIn signIn(account);
    if (console) signIn.showCode = [&](const QJsonObject &code) { console->showCode(code); };
    const auto saved = config.section("link");
    const auto useToken = [&](const QJsonObject &link) {
        account.useLinkToken(link.value("token").toString());
        if (console) console->linked(link.value("name").toString(), link.value("org_id").toInt());
        // Revoked: forget it, so Link asks for a new code when it starts again.
        account.changed = [&] {
            qCritical() << "Mirdain no longer accepts this computer's Link token. Start Link again to link it.";
            config.setSection("link", {});
            QCoreApplication::exit(1);
        };
        run(link.value("org_id").toInt());
    };
    const bool linked = !saved.value("token").toString().isEmpty() && saved.value("api_url").toString() == apiUrl;
#ifdef Q_OS_LINUX
    if (installService && linked) return installLinkService(apiUrl);
#endif
    if (linked) useToken(saved);
    else signIn.start([&](const QJsonObject &grant) {
        auto link = grant;
        link.insert("api_url", apiUrl);
        config.setSection("link", link);
        qInfo().noquote() << "Linked as" << grant.value("name").toString();
#ifdef Q_OS_LINUX
        if (installService) {
            QCoreApplication::exit(installLinkService(apiUrl));
            return;
        }
#endif
        useToken(link);
    });
    return app.exec();
}
