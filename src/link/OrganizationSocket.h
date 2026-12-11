#pragma once

#include <QJsonObject>
#include <QMap>
#include <QTimer>
#include <QUrl>
#include <QWebSocket>

#include <functional>
#include <vector>

class Account;

// Link's one connection to Mirdain for the organization: the client WebSocket at
// /api/v1/client/organizations/{id}/ws, signed in printers-only ("watch": "printers"), so it never
// counts as someone viewing the organization. Parts of Link subscribe to the messages Mirdain
// pushes on it by namespace, such as printers:changed when a printer is added, edited or removed.
// It pings to stay open and reconnects with a fresh token after it closes, or after Mirdain stops
// answering its pings, as a socket left on a network this computer moved off does; since messages sent
// while it was away are lost, subscribers to connected catch up after each sign-in.
class OrganizationSocket : public QObject {
public:
    OrganizationSocket(Account &account, const QString &apiUrl, int organization);
    void start();
    // handler receives the message of every push with this namespace.
    void subscribe(const QString &ns, std::function<void(const QJsonObject &message)> handler);
    // Runs after each sign-in, the first included.
    void onConnected(std::function<void()> handler) { connectedHandlers.push_back(std::move(handler)); }

private:
    Account &account;
    QUrl url;
    QWebSocket socket;
    QTimer ping;
    QTimer reconnect;
    QMap<QString, std::vector<std::function<void(const QJsonObject &)>>> handlers;
    std::vector<std::function<void()>> connectedHandlers;
    // Counts messages from Mirdain, so checkAlive can tell whether any came.
    int heard = 0;

    void open();
    // Pings Mirdain and drops the socket, to reconnect, unless something arrives within withinMs.
    void checkAlive(int withinMs);
    void receive(const QString &text);
    void send(const QString &ns, const QJsonObject &message);
};
