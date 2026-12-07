#pragma once

#include "mcp/McpHost.h"

#include <QJsonObject>
#include <QObject>

#include <functional>
#include <memory>

class McpTools;
class QHttpServer;
class QHttpServerRequest;
class QHttpServerResponder;

// A Model Context Protocol server for Claude (or any MCP client) at http://127.0.0.1:18744/mcp,
// over MCP's Streamable HTTP transport with plain JSON responses (no server-sent events).
//
// Every request must carry Authorization: Bearer <pairing token>. The token is created on first
// use and kept in Forward's config (section "mcp"); the connect methods add this server,
// with it, to Claude Code, Codex, or another MCP client. Browser requests (any Origin header) and other Host names are
// refused, so web pages cannot reach the tools through DNS rebinding.
class McpServer : public QObject {
public:
    explicit McpServer(McpHost host, QObject *parent = nullptr);
    ~McpServer() override;
    void registerRoutes(QHttpServer &server);
    // Each connects that client to this server, with the pairing token. Claude Code: runs claude mcp
    // add, for every project. Codex: writes this server's table into its config.toml. Either falls
    // back to copying what connects it when it can't. Any other client: copies a JSON server entry
    // in the common mcpServers form. A dialog says what happened.
    void connectClaude();
    void connectCodex();
    void connectOther();

private:
    McpHost host;
    std::unique_ptr<McpTools> tools;

    QString token();
    // Copies text and shows it in a dialog with message and details.
    void showCopied(const QString &title, const QString &text, const QString &message, const QString &details = {});
    void handle(const QHttpServerRequest &request, QHttpServerResponder &responder);
    // Answers one JSON-RPC message; reply receives the response, or an empty object for a notification.
    void dispatch(const QJsonObject &message, std::function<void(const QJsonObject &response)> reply);
};
