#include "app/Account.h"
#include "app/AppConfig.h"
#include "link/LinkService.h"
#include "link/StatusChannel.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDebug>
#include <QNetworkAccessManager>
#include <QTimer>

#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

// Mirdain Forward Link: connects Mirdain for the organization printers this computer can reach,
// without windows, beside Mirdain Forward or on its own. It uses Forward's sign-in and chosen
// organization from Forward's settings, which it only reads.
int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    // The same settings location as Mirdain Forward, which sets only its application name.
    QCoreApplication::setApplicationName("Mirdain Forward");

    QCommandLineParser parser;
    parser.setApplicationDescription("Connects Mirdain for the organization's printers on this network.");
    parser.addHelpOption();
    const QCommandLineOption apiOption("api-url", "Mirdain API to connect to.", "url", FORWARD_API_URL);
    const QCommandLineOption organizationOption("organization", "Organization ID, instead of Forward's chosen one.", "id");
    const QCommandLineOption parentOption("parent-pid", "Exit when this process, Mirdain Forward, is gone.", "pid");
    parser.addOptions({apiOption, organizationOption, parentOption});
    parser.process(app);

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

    AppConfig config;
    QNetworkAccessManager network;
    Account account(config, network, parser.value(apiOption), true);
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

    LinkService service(account, parser.value(apiOption), organization);
    // Tells Mirdain Forward, when it's running, each printer's state for its Link menu.
    StatusChannel channel;
    service.changed = [&] { channel.send(service.printers(), service.listError()); };
    service.taskEvent = [&](const QJsonObject &event) { channel.sendTask(event); };
    service.notice = [&](const QJsonObject &notice) { channel.sendNotice(notice); };
    service.organizationPrintersChanged = [&] { channel.sendPrintersChanged(); };
    channel.start();
    service.start();
    qInfo() << "Mirdain Forward Link started for organization" << organization << "on" << parser.value(apiOption);
    return app.exec();
}
