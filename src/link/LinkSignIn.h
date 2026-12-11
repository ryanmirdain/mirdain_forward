#pragma once

#include <QJsonObject>
#include <QObject>
#include <QTimer>

#include <functional>

class Account;

// Mirdain Forward Link's own sign-in, for computers without Forward or a browser: the device code
// flow at /api/v1/link (routers/link.py on the server). Link asks for a code and prints it; a
// member enters it in the web slicer and approves the computer for one of their organizations;
// Link, polling meanwhile, then collects a Link token. A code that expires is replaced by a new
// one, so a headless Link waits as long as it takes.
class LinkSignIn : public QObject {
public:
    explicit LinkSignIn(Account &account);
    // done gets /token's answer: {"token", "id", "org_id", "name"}. Exits Link when the code is
    // declined.
    void start(std::function<void(const QJsonObject &grant)> done);
    // Shows /device-codes' answer, the code to approve; unset, Link logs it as a line.
    std::function<void(const QJsonObject &code)> showCode;

private:
    Account &account;
    QTimer poll;
    QString deviceCode;
    std::function<void(const QJsonObject &grant)> done;

    void requestCode();
    void collect();
};
