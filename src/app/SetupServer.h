#pragma once

#include <QJsonObject>
#include <QObject>
#include <QUrl>

#include <functional>

class Account;
class AppConfig;
class AppPreferences;
class OrganizationPrinters;
class QHttpServer;
class QHttpServerRequest;
class QHttpServerResponder;
class QHttpServerResponse;

// Serves Forward's own pages (onboarding, preferences, organization; built from web/) and the
// /api/app/* routes they call. The pages are same-origin with these routes, which answer no
// other origin. Forward calls the Mirdain API for them with its own session.
class SetupServer : public QObject {
public:
    SetupServer(QHttpServer &server, AppConfig &config, AppPreferences &preferences, Account &account,
        OrganizationPrinters &printers, const QUrl &slicerUrl);
    bool onboardingComplete() const;
    // Registers Forward with organization {id, name} and loads its printers into the menu
    // bar. error is empty on success.
    void switchOrganization(const QJsonObject &organization, std::function<void(const QString &error)> done);
    // Loads the account's organizations again and switches to the saved one, with its current
    // name, while the account still belongs to it; otherwise to the one Mirdain has selected, or
    // the first. Saved organizations go stale when the account leaves one, or with a build that
    // talks to another Mirdain API.
    void reloadOrganization(std::function<void(const QString &error)> done);
    // Loads the organization's printers again, after Link hears they changed; printersChanged
    // runs once they're in.
    void reloadPrinters();
    std::function<void()> printersChanged;
    // Runs after the organization or its printers change.
    std::function<void()> organizationChanged;
    // Runs once, when onboarding first completes.
    std::function<void()> onboardingCompleted;
    // The page's Open the slicer and Add a printer, which hand over from Forward's window to the slicer.
    std::function<void(bool addPrinter)> openSlicer;

private:
    using Respond = std::function<void(QHttpServerResponse &&)>;
    AppConfig &config;
    AppPreferences &preferences;
    Account &account;
    OrganizationPrinters &printers;
    QUrl slicerUrl;

    QJsonObject state() const;
    void route(QHttpServer &server, const QString &path, bool post,
        std::function<void(const QJsonObject &body, const Respond &respond)> handle);
};
