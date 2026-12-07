#pragma once

#include "mcp/McpHost.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>

#include <functional>
#include <map>
#include <memory>

class McpGwaithRun;

// The tools McpServer offers: the organization's Forward printers, slicing sessions, Gwaith,
// and sending a plate to a printer. Each tool answers asynchronously with a JSON result, or an
// error message the client sees as a failed tool call. A result's "images" ([{data (base64),
// mime_type}]) go to the client as image content instead of in the JSON.
class McpTools : public QObject {
public:
    using Done = std::function<void(const QJsonObject &result, const QString &error)>;
    struct Tool {
        QString name;
        QString description;
        QJsonObject inputSchema;
        QJsonObject annotations;
        std::function<void(const QJsonObject &arguments, Done done)> run;
    };

    explicit McpTools(McpHost &host, QObject *parent = nullptr);
    ~McpTools() override;
    const QList<Tool> &list() const { return tools; }

private:
    McpHost &host;
    QList<Tool> tools;
    // Slicing grants for sessions this server created or opened, by session ID.
    struct Grant { QString token; qint64 expiresAt = 0; };
    std::map<QString, Grant> grants;
    std::map<QString, std::unique_ptr<McpGwaithRun>> runs;

    qint64 organization() const;
    // Calls url with the JSON body (empty for none); done gets the status (0 when unreachable)
    // and the parsed reply. The slicer wraps replies in message lists; unwrap() takes their data.
    void call(const QByteArray &verb, const QString &url, const QList<std::pair<QByteArray, QByteArray>> &headers,
        const QJsonObject &body, std::function<void(int status, const QJsonValue &reply)> done);
    static QJsonObject unwrap(const QJsonValue &reply);
    static QString failure(int status, const QJsonValue &reply);
    // A current slicing grant for the session, renewed with Forward's account when needed.
    void grant(const QString &session, std::function<void(const QString &token, const QString &error)> use);

    void listPrinters(const QJsonObject &arguments, Done done);
    void createSession(const QJsonObject &arguments, Done done);
    void openInSlicer(const QJsonObject &arguments, Done done);
    void askGwaith(const QJsonObject &arguments, Done done);
    void gwaithRun(const QJsonObject &arguments, Done done);
    void sendToPrinter(const QJsonObject &arguments, Done done);
    void stopGwaith(const QJsonObject &arguments, Done done);
    void printerStatus(const QJsonObject &arguments, Done done);
    void printerCamera(const QJsonObject &arguments, Done done);
    // A Forward printer's saved connection, from the organization's printer, and its name.
    void printerConnection(const QString &printerId,
        std::function<void(const QJsonObject &connection, const QString &name, const QString &error)> use);
    // The printer's status from host.printerStatus, for printer_status and printer_camera.
    void readPrinter(const QJsonObject &arguments, bool camera,
        std::function<void(const QJsonObject &status, const QString &name)> use, Done done);
    // Waits up to seconds for the run to finish, then answers with its state either way.
    void waitForRun(McpGwaithRun *run, int seconds, Done done);
};
