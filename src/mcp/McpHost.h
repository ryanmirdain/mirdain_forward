#pragma once

#include <QJsonObject>
#include <QList>
#include <QString>

#include <functional>

class Account;
class AppConfig;
class QNetworkAccessManager;

// Everything the MCP module takes from the rest of Forward. The module otherwise calls only
// Mirdain's own HTTP APIs (main API, web slicer, Gwaith) with Forward's account, so it can be
// left out of the app by not constructing McpServer.
struct McpHost {
    Account &account;
    AppConfig &config;
    QNetworkAccessManager &network;
    // The web slicer's base URL, ending in /. Gwaith is Forward's (gwaith/GwaithConversation).
    QString slicerUrl;

    struct Printer { QString id; QString name; };
    // The organization's Forward printers in the menu (each with a custom printer ID).
    std::function<QList<Printer>()> printers;
    // Sends a plate as POST /send does, with the same request body. done receives the HTTP
    // status /send would answer with and its JSON body.
    std::function<void(const QJsonObject &request, std::function<void(int status, const QJsonObject &result)> done)> send;
    // A printer's live status, in PrinterMonitor::status()'s shape, through the monitor Forward keeps
    // for its connection (the one the slicer's printer monitor uses), started if there is none.
    // Waits up to waitSeconds for the printer to report and, with camera, for a camera frame;
    // done gets the status then either way, or an error for a connection it cannot monitor.
    std::function<void(const QJsonObject &connection, bool camera, int waitSeconds,
        std::function<void(const QJsonObject &status, const QString &error)> done)> printerStatus;
    // Opens a slicing session, and optionally its Gwaith chat, in Forward's slicer window.
    std::function<void(const QString &sessionId, const QString &conversationId, qint64 organization)> openSession;
};
