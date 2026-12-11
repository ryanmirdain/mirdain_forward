#pragma once

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QUrlQuery>

#include <functional>
#include <map>

class AppConfig;
class QNetworkAccessManager;

// Forward's own Mirdain session: Cognito sign-in in the default browser (authorization code
// with PKCE, redirected to Forward's /callback), the refresh token in the app config, and
// authenticated calls to the Mirdain API at apiUrl. Also remembers the organization Forward is
// registered with. A read-only account (Mirdain Forward Link, beside the app) uses the app's
// sign-in without ever writing the config: refreshed tokens stay in memory, and a rejected
// refresh token signs it out without clearing the app's sign-in. Link signed in on its own uses
// a Link token (see useLinkToken) instead.
class Account : public QObject {
public:
    Account(AppConfig &config, QNetworkAccessManager &network, const QString &apiUrl, bool readOnly = false);
    // Opens beginSignIn's page; the app sets it to open the default browser.
    std::function<void(const QUrl &url)> openUrl;

    bool signedIn() const;
    // Mirdain Forward Link's own token (/api/v1/link on the server), used as is in place of an
    // access token: it doesn't expire, and Mirdain answers 401 once it's revoked.
    void useLinkToken(const QString &token) { linkToken = token; }
    bool usesLinkToken() const { return !linkToken.isEmpty(); }
    QString email() const;
    // The last sign-in that failed, until the next one starts.
    QString signInError() const { return lastSignInError; }
    // Opens Cognito's sign-in page in the default browser.
    void beginSignIn();
    // Finishes a sign-in begun by beginSignIn. Returns false when the callback belongs to
    // someone else, such as the slicer window's own sign-in.
    bool completeSignIn(const QUrlQuery &callback);
    void signOut();
    // Runs after Forward signs in or out.
    std::function<void()> changed;
    // A current access token and its expiry (seconds since the epoch), refreshed as needed, for
    // the slicer in Forward's window, which shares Forward's account. The token is empty when
    // signed out or when Mirdain is unreachable.
    void session(std::function<void(const QString &token, qint64 expiresAt)> use);

    // {id, name}, or empty before an organization is chosen.
    QJsonObject organization() const;
    void setOrganization(const QJsonObject &organization);

    // Calls the Mirdain API at path (e.g. /api/v1/client/home). status is 0 when the API is
    // unreachable and 401 when Forward is signed out.
    using Done = std::function<void(int status, const QJsonDocument &body)>;
    using Headers = QList<std::pair<QByteArray, QByteArray>>;
    void request(const QByteArray &verb, const QString &path, const QJsonDocument &body, Done done, bool authenticated = true,
        const Headers &headers = {});

private:
    AppConfig &config;
    QNetworkAccessManager &network;
    QString apiUrl;
    bool readOnly;
    // Code verifiers of this session's sign-ins, by state. Opening the page again starts
    // another sign-in, and either tab may be the one that completes.
    std::map<QString, QByteArray> pendingSignIns;
    QString lastSignInError;
    QString accessToken;
    QDateTime accessExpiry;
    QString linkToken;
    QList<std::function<void(const QString &token)>> waitingForToken;

    void withAccessToken(std::function<void(const QString &token)> use);
    void exchange(const QUrlQuery &form, std::function<void(int status, const QJsonObject &tokens)> done);
    void saveTokens(const QJsonObject &tokens);
};
