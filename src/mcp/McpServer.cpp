#include "mcp/McpServer.h"

#include "app/AppConfig.h"
#include "app/MirdainDialog.h"
#include "mcp/McpTools.h"

#include <QApplication>
#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHttpServer>
#include <QHttpServerRequest>
#include <QHttpServerResponder>
#include <QHttpServerResponse>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>

using Status = QHttpServerResponder::StatusCode;

static constexpr auto McpUrl = "http://127.0.0.1:18744/mcp";
static constexpr auto LatestProtocol = "2025-06-18";

static QJsonObject rpcError(const QJsonValue &id, int code, const QString &message)
{
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", QJsonObject{{"code", code}, {"message", message}}}};
}

static QJsonObject rpcResult(const QJsonValue &id, const QJsonObject &result)
{
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};
}

McpServer::McpServer(McpHost host, QObject *parent)
    : QObject(parent), host(std::move(host)), tools(std::make_unique<McpTools>(this->host, this)) {}

McpServer::~McpServer() = default;

QString McpServer::token()
{
    auto section = host.config.section("mcp");
    auto value = section.value("token").toString();
    if (value.isEmpty()) {
        QByteArray bytes(32, Qt::Uninitialized);
        for (auto &byte : bytes) byte = char(QRandomGenerator::system()->bounded(256));
        value = "mcp_" + QString::fromLatin1(bytes.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
        section.insert("token", value);
        host.config.setSection("mcp", section);
    }
    return value;
}

static const QString TokenWarning = "Keep the token private: it lets a program use your Mirdain account and send prints through Forward.";
static constexpr auto ServerName = "mirdain-forward";

// Where Codex keeps its settings: $CODEX_HOME, else ~/.codex.
static QString codexConfigPath()
{
    const auto home = qEnvironmentVariable("CODEX_HOME");
    return QDir(home.isEmpty() ? QDir::home().filePath(".codex") : home).filePath("config.toml");
}

// The settings with this server's table, and any of its subtables, replaced by table, or table
// appended when there is none.
static QString withCodexServer(const QString &settings, const QString &table)
{
    static const QRegularExpression header(R"(^\s*\[\s*mcp_servers\s*\.\s*"?mirdain-forward"?\s*(\]|\.))");
    static const QRegularExpression anyHeader(R"(^\s*\[)");
    QStringList kept;
    bool inServer = false;
    for (const auto &line : settings.split('\n')) {
        if (anyHeader.match(line).hasMatch()) inServer = header.match(line).hasMatch();
        if (!inServer) kept.append(line);
    }
    auto result = kept.join('\n').trimmed();
    return (result.isEmpty() ? QString() : result + "\n\n") + table;
}

void McpServer::connectClaude()
{
    const QStringList arguments{"mcp", "add", "--scope", "user", "--transport", "http", ServerName, McpUrl,
        "--header", "Authorization: Bearer " + token()};
    const auto command = QString("claude mcp add --scope user --transport http %1 %2 --header \"Authorization: Bearer %3\"")
        .arg(ServerName, McpUrl, token());
    const auto copyInstead = [this, command](const QString &why) {
        showCopied("Connect Claude Code", command,
            why + " The command that connects it to Mirdain Forward is on your clipboard: run it in a terminal.");
    };
    // Apps started from the Dock or Explorer don't get the shell's PATH, and Claude Code's Windows
    // installers may not add theirs to it: look where they put it first, then on PATH. On Windows,
    // PATH's claude can be the Claude desktop app's WindowsApps alias, which opens the app instead
    // of running Claude Code.
    QStringList extra{QDir::home().filePath(".local/bin"), QDir::home().filePath(".claude/local"),
        "/opt/homebrew/bin", "/usr/local/bin", QDir::home().filePath(".npm-global/bin")};
#ifdef Q_OS_WIN
    extra.append(QDir(qEnvironmentVariable("APPDATA")).filePath("npm"));
#endif
    auto claude = QStandardPaths::findExecutable("claude", extra);
    if (claude.isEmpty()) claude = QStandardPaths::findExecutable("claude");
    if (claude.contains("WindowsApps", Qt::CaseInsensitive)) claude.clear();
    if (claude.isEmpty()) {
        copyInstead("Forward couldn’t find Claude Code on this computer.");
        return;
    }
    auto *process = new QProcess(this);
    auto environment = QProcessEnvironment::systemEnvironment();
    // npm's claude is a Node script, which needs node on the PATH.
    environment.insert("PATH", (QStringList{QFileInfo(claude).absolutePath()} + extra).join(QDir::listSeparator())
        + QDir::listSeparator() + environment.value("PATH"));
    process->setProcessEnvironment(environment);
    process->setWorkingDirectory(QDir::homePath());
    // Replace any earlier entry, whose token may be stale; removing one that isn't there just fails.
    process->start(claude, {"mcp", "remove", "--scope", "user", ServerName});
    connect(process, &QProcess::finished, this, [this, process, claude, arguments, copyInstead](int, QProcess::ExitStatus) {
        disconnect(process, &QProcess::finished, this, nullptr);
        connect(process, &QProcess::finished, this, [this, process, copyInstead](int code, QProcess::ExitStatus status) {
            process->deleteLater();
            if (status != QProcess::NormalExit || code != 0) {
                const auto output = QString::fromUtf8(process->readAllStandardError()).trimmed();
                copyInstead("Claude Code couldn’t add Mirdain Forward" + (output.isEmpty() ? QString(".") : ": " + output));
                return;
            }
            MirdainDialog::show({"Claude Code is connected",
                "Mirdain Forward is now one of Claude Code’s MCP servers, in every project. Start a new Claude Code "
                "session, or run /mcp in an open one, to use it.",
                MirdainDialog::Kind::Success, {}, TokenWarning});
        });
        process->start(claude, arguments);
    });
}

void McpServer::connectCodex()
{
    const auto table = QString("[mcp_servers.%1]\nurl = \"%2\"\nhttp_headers = { \"Authorization\" = \"Bearer %3\" }\n")
        .arg(ServerName, McpUrl, token());
    const auto path = codexConfigPath();
    QString settings;
    if (QFile existing(path); existing.open(QIODevice::ReadOnly)) settings = QString::fromUtf8(existing.readAll());
    QSaveFile file(path);
    if (!QDir().mkpath(QFileInfo(path).absolutePath()) || !file.open(QIODevice::WriteOnly)
        || file.write(withCodexServer(settings, table).toUtf8()) < 0 || !file.commit()) {
        showCopied("Connect Codex", table, "Forward couldn’t write " + QDir::toNativeSeparators(path) + ": "
            + file.errorString() + ". The settings that connect Codex to Mirdain Forward are on your clipboard: paste them "
            "into that file and restart Codex.");
        return;
    }
    MirdainDialog::show({"Codex is connected",
        "Forward added itself to Codex’s settings in " + QDir::toNativeSeparators(path)
            + ". Restart Codex, its app, CLI, or editor extension, to use it.",
        MirdainDialog::Kind::Success, {}, TokenWarning});
}

void McpServer::connectOther()
{
    const QJsonObject server{{"type", "http"}, {"url", McpUrl},
        {"headers", QJsonObject{{"Authorization", "Bearer " + token()}}}};
    showCopied("Connect an MCP client",
        QJsonDocument(QJsonObject{{"mcpServers", QJsonObject{{ServerName, server}}}}).toJson(),
        "A server entry for Mirdain Forward is on your clipboard, in the mcpServers form most MCP clients’ JSON "
        "settings take. Merge it into your client’s settings.",
        QString("Clients configured another way: connect to %1 over Streamable HTTP with the header "
            "Authorization: Bearer <the token in the entry>. ").arg(McpUrl));
}

void McpServer::showCopied(const QString &title, const QString &text, const QString &message, const QString &details)
{
    QApplication::clipboard()->setText(text);
    MirdainDialog::show({title, message, MirdainDialog::Kind::Info, text, details + TokenWarning,
        {{"Done"}, {"Copy Again", [text] { QApplication::clipboard()->setText(text); }}}});
}

void McpServer::registerRoutes(QHttpServer &server)
{
    server.route("/mcp", QHttpServerRequest::Method::Post | QHttpServerRequest::Method::Get | QHttpServerRequest::Method::Delete,
        this, [this](const QHttpServerRequest &request, QHttpServerResponder &responder) { handle(request, responder); });
}

void McpServer::handle(const QHttpServerRequest &request, QHttpServerResponder &responder)
{
    const auto headers = request.headers();
    const auto hostName = headers.value("Host").toByteArray();
    // Only clients on this machine, addressed by loopback name: a browser page cannot reach these
    // tools, including through DNS rebinding.
    if (!headers.value("Origin").toByteArray().isEmpty() || (hostName != "127.0.0.1:18744" && hostName != "localhost:18744")) {
        responder.sendResponse(QHttpServerResponse(QJsonObject{{"error", "Forbidden."}}, Status::Forbidden));
        return;
    }
    if (headers.value("Authorization").toByteArray() != "Bearer " + token().toUtf8()) {
        QHttpServerResponse denied(QJsonObject{{"error", "Use the pairing token from Forward's MCP menu."}}, Status::Unauthorized);
        auto withHeader = denied.headers();
        withHeader.append("WWW-Authenticate", "Bearer");
        denied.setHeaders(withHeader);
        responder.sendResponse(std::move(denied));
        return;
    }
    // No server-initiated stream and no sessions to end: answer each POST directly.
    if (request.method() != QHttpServerRequest::Method::Post) {
        responder.sendResponse(QHttpServerResponse(Status::MethodNotAllowed));
        return;
    }
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(request.body(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        responder.sendResponse(QHttpServerResponse(rpcError(QJsonValue::Null, -32700, "Send one JSON-RPC message as a JSON object."), Status::BadRequest));
        return;
    }
    auto shared = std::make_shared<QHttpServerResponder>(std::move(responder));
    dispatch(document.object(), [shared](const QJsonObject &response) {
        if (response.isEmpty()) shared->sendResponse(QHttpServerResponse(Status::Accepted));
        else shared->sendResponse(QHttpServerResponse(response));
    });
}

void McpServer::dispatch(const QJsonObject &message, std::function<void(const QJsonObject &response)> reply)
{
    const auto method = message.value("method").toString();
    // Notifications (such as notifications/initialized) and responses carry no ID and get no answer.
    if (!message.contains("id")) {
        reply({});
        return;
    }
    const auto id = message.value("id");
    const auto params = message.value("params").toObject();
    if (method == "initialize") {
        const auto requested = params.value("protocolVersion").toString();
        // Forward's app icon, for clients that show servers' icons (MCP 2025-11-25). A data URI,
        // since a client may fetch an icon from elsewhere than this machine.
        static const auto icon = [] {
            QFile file(":/assets/mcp-icon.png");
            file.open(QIODevice::ReadOnly);
            return QString("data:image/png;base64," + file.readAll().toBase64());
        }();
        reply(rpcResult(id, {{"protocolVersion", requested.isEmpty() ? LatestProtocol : requested},
            {"capabilities", QJsonObject{{"tools", QJsonObject{{"listChanged", false}}}}},
            {"serverInfo", QJsonObject{{"name", "mirdain-forward"}, {"title", "Mirdain Forward"},
                {"version", QApplication::applicationVersion()}, {"websiteUrl", "https://mirdainsystems.com"},
                {"icons", QJsonArray{QJsonObject{{"src", icon}, {"mimeType", "image/png"}, {"sizes", QJsonArray{"128x128"}}}}}}},
            {"instructions", "Mirdain Forward: slicing sessions in Mirdain's web slicer, Gwaith (Mirdain's slicing "
                "assistant), and the user's 3D printers on their network. Typical flow: create_session; ask_gwaith with the "
                "session_id to prepare and slice it; send_to_printer after the user confirms the printer and plate."}}));
        return;
    }
    if (method == "ping") {
        reply(rpcResult(id, {}));
        return;
    }
    if (method == "tools/list") {
        QJsonArray list;
        for (const auto &tool : tools->list())
            list.append(QJsonObject{{"name", tool.name}, {"description", tool.description},
                {"inputSchema", tool.inputSchema}, {"annotations", tool.annotations}});
        reply(rpcResult(id, {{"tools", list}}));
        return;
    }
    if (method == "tools/call") {
        const auto name = params.value("name").toString();
        const auto &list = tools->list();
        const auto tool = std::find_if(list.begin(), list.end(), [&](const McpTools::Tool &entry) { return entry.name == name; });
        if (tool == list.end()) {
            reply(rpcError(id, -32602, "Unknown tool: " + name));
            return;
        }
        tool->run(params.value("arguments").toObject(), [id, reply](const QJsonObject &result, const QString &error) {
            // Tool failures are results the model can read and act on, not protocol errors.
            auto data = result;
            data.remove("images");
            const auto text = error.isEmpty() ? QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)) : error;
            QJsonArray content{QJsonObject{{"type", "text"}, {"text", text}}};
            for (const auto &value : result.value("images").toArray()) {
                const auto image = value.toObject();
                content.append(QJsonObject{{"type", "image"}, {"data", image.value("data")}, {"mimeType", image.value("mime_type")}});
            }
            QJsonObject answer{{"content", content}, {"isError", !error.isEmpty()}};
            if (error.isEmpty()) answer.insert("structuredContent", data);
            reply(rpcResult(id, answer));
        });
        return;
    }
    reply(rpcError(id, -32601, "Method not found: " + method));
}
