#include "link/LinkSignIn.h"
#include "app/Account.h"

#include <QCoreApplication>
#include <QDebug>
#include <QJsonDocument>
#include <QSysInfo>

// Asking for a code again after Mirdain couldn't be reached.
static constexpr int retryMs = 15000;

LinkSignIn::LinkSignIn(Account &account) : account(account)
{
    poll.setSingleShot(true);
    connect(&poll, &QTimer::timeout, this, [this] { collect(); });
}

void LinkSignIn::start(std::function<void(const QJsonObject &grant)> done)
{
    this->done = std::move(done);
    requestCode();
}

void LinkSignIn::requestCode()
{
    // The computer's name, shown to whoever enters the code.
    const QJsonObject body{{"name", QSysInfo::machineHostName()}};
    account.request("POST", "/api/v1/link/device-codes", QJsonDocument(body), [this](int status, const QJsonDocument &reply) {
        if (status != 200) {
            qWarning() << "Couldn’t get a code to link this computer: HTTP" << status << "- trying again";
            QTimer::singleShot(retryMs, this, [this] { requestCode(); });
            return;
        }
        const auto code = reply.object();
        deviceCode = code.value("device_code").toString();
        if (showCode) showCode(code);
        else qInfo().noquote() << QString("To link this computer to a Mirdain organization, open %1 and approve it, "
                                     "or enter the code %2 under Link a computer at %3. The code expires in %4 minutes.")
            .arg(code.value("verification_uri_complete").toString(), code.value("user_code").toString(),
                 code.value("verification_uri").toString()).arg(code.value("expires_in").toInt() / 60);
        poll.setInterval(code.value("interval").toInt() * 1000);
        poll.start();
    }, false);
}

void LinkSignIn::collect()
{
    account.request("POST", "/api/v1/link/token", QJsonDocument(QJsonObject{{"device_code", deviceCode}}),
        [this](int status, const QJsonDocument &reply) {
            if (status == 200) {
                done(reply.object());
                return;
            }
            const auto error = reply.object().value("detail").toString();
            if (status == 400 && error == "access_denied") {
                qCritical() << "Linking this computer was declined.";
                QCoreApplication::exit(1);
                return;
            }
            if (status == 400 && error == "expired_token") {
                qInfo() << "The code expired; here's a new one.";
                requestCode();
                return;
            }
            // authorization_pending, or Mirdain is unreachable for now.
            poll.start();
        }, false);
}
