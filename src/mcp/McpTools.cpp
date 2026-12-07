#include "mcp/McpTools.h"

#include "app/Account.h"
#include "app/AppConfig.h"
#include "mcp/McpGwaithRun.h"

#include <QApplication>
#include <QDateTime>
#include <QFileInfo>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTimer>
#include <QUuid>

// MCP clients give up on a tool call after about a minute (Claude's apps time out at 60 s), so
// waits stay well under that; a longer Gwaith turn is picked up again with gwaith_run.
static constexpr int DefaultWaitSeconds = 25;
static constexpr int MaxWaitSeconds = 45;

static QJsonObject schema(const QJsonObject &properties, const QStringList &required = {})
{
    QJsonObject result{{"type", "object"}, {"properties", properties}, {"additionalProperties", false}};
    if (!required.isEmpty()) result.insert("required", QJsonArray::fromStringList(required));
    return result;
}

static QJsonObject text(const QString &description) { return {{"type", "string"}, {"description", description}}; }

static QJsonObject integer(const QString &description, int minimum, int maximum)
{
    return {{"type", "integer"}, {"description", description}, {"minimum", minimum}, {"maximum", maximum}};
}

McpTools::McpTools(McpHost &host, QObject *parent) : QObject(parent), host(host)
{
    using namespace std::placeholders;
    const QJsonObject readOnly{{"readOnlyHint", true}, {"openWorldHint", false}};
    tools = {
        {"list_printers", "List the organization's Forward printers: the printers Mirdain Forward can send plates to, "
            "with the printer_id send_to_printer takes.", schema({}), readOnly,
            std::bind(&McpTools::listPrinters, this, _1, _2)},
        {"create_session", "Start a blank web slicer session: a new part with one empty slice. Returns the session_id, "
            "which ask_gwaith takes so Gwaith works in this session, and its slice. It does not open the slicer window.",
            schema({}),
            QJsonObject{{"readOnlyHint", false}, {"destructiveHint", false}, {"openWorldHint", false}},
            std::bind(&McpTools::createSession, this, _1, _2)},
        {"open_in_slicer", "Show a slicing session, with its Gwaith chat, in Forward's slicer window. Only use this when "
            "the user asks to see the session or the slicer; never open it on your own.",
            schema({{"session_id", text("Slicing session ID")}}, {"session_id"}),
            QJsonObject{{"readOnlyHint", true}, {"openWorldHint", false}},
            std::bind(&McpTools::openInSlicer, this, _1, _2)},
        {"ask_gwaith", "Send a message to Gwaith, Mirdain's slicing assistant, about a slicing session and wait for its "
            "answer. Gwaith can arrange plates, change settings, slice, and attach the result as a .mirdain. The message goes "
            "to the session's own Gwaith chat, the one its slicer window shows, so the user can follow along; a session "
            "without a chat gets a new one. To get a model into the session, attach it with files and ask Gwaith to "
            "import it. Gwaith's turns often take minutes: if it has not finished within wait_seconds "
            "this returns status \"running\" with a run_id; call gwaith_run with it until the status is completed or failed.",
            schema({{"session_id", text("Slicing session for Gwaith to work in, from create_session")},
                {"message", text("What to ask Gwaith, in plain language")},
                {"files", QJsonObject{{"type", "array"}, {"maxItems", 20}, {"items", QJsonObject{{"type", "string"}}},
                    {"description", "Optional absolute paths of model files on this computer (STL, 3MF or STEP) to attach "
                        "to the message; Gwaith can import them into the session"}}},
                {"wait_seconds", integer("How long to wait for the answer (default 25, at most 45)", 0, MaxWaitSeconds)}},
                {"session_id", "message"}),
            QJsonObject{{"readOnlyHint", false}, {"destructiveHint", false}, {"openWorldHint", true}},
            std::bind(&McpTools::askGwaith, this, _1, _2)},
        {"gwaith_run", "Check on a Gwaith answer that was still running, waiting up to wait_seconds for it to finish. "
            "Give the run_id from ask_gwaith, or a session_id for the latest run about that session (for example when an "
            "ask_gwaith call timed out before returning its run_id).",
            schema({{"run_id", text("run_id from ask_gwaith")},
                {"session_id", text("Instead of run_id: the session whose latest Gwaith run to check")},
                {"wait_seconds", integer("How long to wait (default 25, at most 45)", 0, MaxWaitSeconds)}}),
            readOnly, std::bind(&McpTools::gwaithRun, this, _1, _2)},
        {"send_to_printer", "Send one plate to a Forward printer and start printing it. The plate comes from exactly one of: "
            "a slicing session's sliced output (session_id), or the .mirdain a Gwaith run attached (gwaith_run_id). This starts a physical print: confirm the printer, what to print and the plate with the user first. "
            "Success means the printer accepted the print.",
            schema({{"printer_id", text("printer_id from list_printers")},
                {"session_id", text("Slicing session whose sliced slice to print")},
                {"gwaith_run_id", text("Gwaith run whose attached .mirdain to print")},
                {"slice_id", text("Slice to print; omit for the first sliced slice")},
                {"plate", integer("Zero-based plate (0 is Plate 1)", 0, 999)}}, {"printer_id"}),
            QJsonObject{{"readOnlyHint", false}, {"destructiveHint", true}, {"idempotentHint", false}, {"openWorldHint", true}},
            std::bind(&McpTools::sendToPrinter, this, _1, _2)},
        {"stop_gwaith", "Stop Gwaith's answer that is still running: by run_id, or the latest running Gwaith run about "
            "session_id (including ones Forward started for models dropped on a printer). Gwaith stops at its next step, "
            "so the run may report running (with cancelling true) for a little while; gwaith_run reports when it has "
            "ended, as failed with the error \"Cancelled.\". Only stop Gwaith when the user asks, or to correct your "
            "own message.",
            schema({{"run_id", text("run_id from ask_gwaith")},
                {"session_id", text("Instead of run_id: the session whose running Gwaith run to stop")}}),
            QJsonObject{{"readOnlyHint", false}, {"destructiveHint", true}, {"idempotentHint", true}, {"openWorldHint", true}},
            std::bind(&McpTools::stopGwaith, this, _1, _2)},
        {"printer_status", "A Forward printer's live status, read over the network: whether it is connected, its state "
            "(IDLE, PREPARE, RUNNING, PAUSE, FINISH or FAILED), the current job (name, progress, remaining minutes, layer), "
            "temperatures, fans, errors and loaded filaments. The first call for a printer connects to it and can take "
            "several seconds.",
            schema({{"printer_id", text("printer_id from list_printers")}}, {"printer_id"}),
            readOnly, std::bind(&McpTools::printerStatus, this, _1, _2)},
        {"printer_camera", "The latest frame from a Forward printer's camera, as an image, with when it was captured. "
            "The first call for a printer connects to its camera and can take several seconds.",
            schema({{"printer_id", text("printer_id from list_printers")}}, {"printer_id"}),
            readOnly, std::bind(&McpTools::printerCamera, this, _1, _2)},
    };
}

McpTools::~McpTools() = default;

qint64 McpTools::organization() const { return host.account.organization().value("id").toInteger(); }

void McpTools::call(const QByteArray &verb, const QString &url, const QList<std::pair<QByteArray, QByteArray>> &headers,
    const QJsonObject &body, std::function<void(int status, const QJsonValue &reply)> done)
{
    QNetworkRequest request{QUrl(url)};
    for (const auto &[name, value] : headers) request.setRawHeader(name, value);
    QByteArray data;
    if (!body.isEmpty()) {
        request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
        data = QJsonDocument(body).toJson(QJsonDocument::Compact);
    }
    auto *reply = host.network.sendCustomRequest(request, verb, data);
    connect(reply, &QNetworkReply::finished, this, [reply, done] {
        reply->deleteLater();
        const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto parsed = QJsonDocument::fromJson(reply->readAll());
        done(status, parsed.isArray() ? QJsonValue(parsed.array()) : QJsonValue(parsed.object()));
    });
}

QJsonObject McpTools::unwrap(const QJsonValue &reply)
{
    if (reply.isArray()) {
        const auto first = reply.toArray().first().toObject();
        return first.contains("data") ? first.value("data").toObject() : first;
    }
    return reply.toObject();
}

QString McpTools::failure(int status, const QJsonValue &reply)
{
    const auto body = reply.toObject();
    const auto detail = body.value("detail");
    const auto message = detail.isString() ? detail.toString()
        : body.value("error").isString() ? body.value("error").toString()
        : detail.isObject() ? detail.toObject().value("message").toString() : QString();
    if (status == 0) return "Couldn’t reach the service.";
    return message.isEmpty() ? QString("The request failed (HTTP %1).").arg(status) : message;
}

void McpTools::grant(const QString &session, std::function<void(const QString &token, const QString &error)> use)
{
    const auto current = grants.find(session);
    if (current != grants.end() && current->second.expiresAt > QDateTime::currentSecsSinceEpoch() + 60) {
        use(current->second.token, {});
        return;
    }
    host.account.session([this, session, use](const QString &token, qint64) {
        if (token.isEmpty()) {
            use({}, "Sign in to Mirdain Forward.");
            return;
        }
        const auto url = QUrl(host.slicerUrl).resolved(QUrl("api/slice/sessions/" + session + "/token")).toString();
        call("POST", url, {{"Authorization", "Bearer " + token.toUtf8()}}, {}, [this, session, use](int status, const QJsonValue &reply) {
            if (status != 200) {
                use({}, failure(status, reply));
                return;
            }
            const auto data = unwrap(reply);
            grants[session] = {data.value("slicing_token").toString(), data.value("token_expires_at").toInteger()};
            use(grants[session].token, {});
        });
    });
}

void McpTools::listPrinters(const QJsonObject &, Done done)
{
    QJsonArray printers;
    for (const auto &printer : host.printers()) printers.append(QJsonObject{{"printer_id", printer.id}, {"name", printer.name}});
    done({{"printers", printers}}, {});
}

void McpTools::createSession(const QJsonObject &, Done done)
{
    if (!organization()) {
        done({}, "Sign in to Mirdain Forward and choose an organization first.");
        return;
    }
    const auto sessions = QUrl(host.slicerUrl).resolved(QUrl("api/slice/sessions")).toString();
    host.account.session([this, sessions, done](const QString &user, qint64) {
        if (user.isEmpty()) {
            done({}, "Sign in to Mirdain Forward.");
            return;
        }
        const QList<std::pair<QByteArray, QByteArray>> userAuth{{"Authorization", "Bearer " + user.toUtf8()}};
        call("POST", sessions, userAuth, {{"organization_id", organization()}},
            [this, sessions, done](int status, const QJsonValue &reply) {
                if (status != 200) {
                    done({}, "Couldn’t start a slicing session: " + failure(status, reply));
                    return;
                }
                const auto created = unwrap(reply);
                const auto session = created.value("session_id").toString();
                grants[session] = {created.value("slicing_token").toString(), created.value("token_expires_at").toInteger()};
                grant(session, [this, session, sessions, done](const QString &token, const QString &error) {
                    if (!error.isEmpty()) {
                        done({}, error);
                        return;
                    }
                    call("GET", sessions + "/" + session, {{"Authorization", "Bearer " + token.toUtf8()}}, {},
                        [this, session, done](int status, const QJsonValue &reply) {
                            if (status != 200) {
                                done({}, failure(status, reply));
                                return;
                            }
                            const auto state = unwrap(reply);
                            QJsonArray slices;
                            const auto items = state.value("slices").toObject();
                            for (auto item = items.begin(); item != items.end(); ++item) {
                                const auto slice = item.value().toObject();
                                slices.append(QJsonObject{{"slice_id", item.key()}, {"name", slice.value("name")},
                                    {"plates", slice.value("plate_ids").toArray().size()},
                                    {"objects", slice.value("objects").toArray().size()},
                                    {"printer_selected", !slice.value("profiles").isNull()}});
                            }
                            done({{"session_id", session}, {"part", state.value("part")}, {"slices", slices}}, {});
                        });
                });
            });
    });
}

void McpTools::openInSlicer(const QJsonObject &arguments, Done done)
{
    // The window's chat shows the session's own conversation.
    host.openSession(arguments.value("session_id").toString(), {}, organization());
    done({{"opened", true}}, {});
}

void McpTools::askGwaith(const QJsonObject &arguments, Done done)
{
    if (!organization()) {
        done({}, "Sign in to Mirdain Forward and choose an organization first.");
        return;
    }
    const auto session = arguments.value("session_id").toString();
    if (session.isEmpty()) {
        done({}, "Give the session_id of the slicing session to ask Gwaith about; create_session makes one.");
        return;
    }
    // Only model files that exist; each is uploaded to Gwaith, so nothing else on disk is sent.
    QStringList paths;
    for (const auto &value : arguments.value("files").toArray()) {
        const QFileInfo file(value.toString());
        if (!file.isAbsolute() || !file.isFile() || !file.isReadable()) {
            done({}, "Not a readable file: " + value.toString() + ". Give absolute paths.");
            return;
        }
        if (!QStringList{"stl", "3mf", "step", "stp"}.contains(file.suffix().toLower())) {
            done({}, "Only STL, 3MF and STEP files can be attached: " + file.fileName());
            return;
        }
        paths.append(file.absoluteFilePath());
    }
    // Gwaith talks in the session's own conversation, the chat its slicer window shows, so the user
    // can follow along. A session without one gets a new conversation, linked to it first.
    grant(session, [this, session, arguments, paths, done](const QString &token, const QString &error) {
        if (!error.isEmpty()) {
            done({}, error);
            return;
        }
        const auto url = QUrl(host.slicerUrl).resolved(QUrl("api/slice/sessions/" + session)).toString();
        const QList<std::pair<QByteArray, QByteArray>> auth{{"Authorization", "Bearer " + token.toUtf8()}};
        const auto start = [this, session, arguments, paths, done](const QString &conversation) {
            // The same context block the web slicer's chat puts before each message, so Gwaith works
            // in this session.
            const auto content = QString("[Mirdain web slicer context]\nCurrent slicing session ID: %1\nThis message was sent "
                "through Mirdain Forward by an AI assistant working with the user.\n[/Mirdain web slicer context]\n\n%2")
                .arg(session, arguments.value("message").toString());
            auto run = std::make_unique<McpGwaithRun>(host.account, host.network, organization(), session, conversation,
                content, paths);
            auto *started = run.get();
            runs[started->id()] = std::move(run);
            started->start();
            waitForRun(started, arguments.value("wait_seconds").toInt(DefaultWaitSeconds), done);
        };
        call("GET", url, auth, {}, [this, url, auth, start, done](int status, const QJsonValue &reply) {
            if (status != 200) {
                done({}, "Couldn’t read the slicing session: " + failure(status, reply));
                return;
            }
            const auto current = unwrap(reply).value("conversation_id").toString();
            if (!current.isEmpty()) {
                start(current);
                return;
            }
            const auto conversation = QUuid::createUuid().toString(QUuid::WithoutBraces);
            call("PUT", url + "/conversation", auth, {{"conversation_id", conversation}},
                [this, start, conversation, done](int status, const QJsonValue &reply) {
                    if (status != 200) {
                        done({}, "Couldn’t give the session a Gwaith chat: " + failure(status, reply));
                        return;
                    }
                    start(conversation);
                });
        });
    });
}

void McpTools::gwaithRun(const QJsonObject &arguments, Done done)
{
    McpGwaithRun *found = nullptr;
    if (const auto run = runs.find(arguments.value("run_id").toString()); run != runs.end()) found = run->second.get();
    const auto session = arguments.value("session_id").toString();
    // The latest run about the session: the one started last.
    if (!found && !session.isEmpty())
        for (const auto &[id, run] : runs)
            if (run->sessionId() == session && (!found || run->started() > found->started())) found = run.get();
    if (!found) {
        done({}, "No Gwaith run with that run_id or session_id since Forward started.");
        return;
    }
    waitForRun(found, arguments.value("wait_seconds").toInt(DefaultWaitSeconds), done);
}

void McpTools::waitForRun(McpGwaithRun *run, int seconds, Done done)
{
    if (run->finished() || seconds <= 0) {
        done(run->summary(), {});
        return;
    }
    auto answered = std::make_shared<bool>(false);
    auto connection = std::make_shared<QMetaObject::Connection>();
    const auto answer = [run, answered, connection, done] {
        if (*answered) return;
        *answered = true;
        QObject::disconnect(*connection);
        done(run->summary(), {});
    };
    *connection = connect(run, &McpGwaithRun::changed, this, [run, answer] { if (run->finished()) answer(); });
    QTimer::singleShot(std::min(seconds, MaxWaitSeconds) * 1000, this, answer);
}

void McpTools::sendToPrinter(const QJsonObject &arguments, Done done)
{
    const auto printerId = arguments.value("printer_id").toString();
    const auto printers = host.printers();
    const auto printer = std::find_if(printers.begin(), printers.end(), [&](const McpHost::Printer &entry) { return entry.id == printerId; });
    if (printer == printers.end()) {
        done({}, "No Forward printer with that printer_id; see list_printers.");
        return;
    }
    const auto session = arguments.value("session_id").toString();
    const auto runId = arguments.value("gwaith_run_id").toString();
    if (session.isEmpty() == runId.isEmpty()) {
        done({}, "Give exactly one of session_id or gwaith_run_id.");
        return;
    }
    const auto sliceId = arguments.value("slice_id").toString();
    const auto plate = arguments.value("plate").toInt(0);
    const auto name = printer->name;

    // Sends once the plate's download link (and its authorization, if any) is known.
    const auto deliver = [this, printerId, name, sliceId, plate, done](const QString &url, const QString &authorization) {
        printerConnection(printerId, [this, url, authorization, printerId, name, sliceId, plate, done](
            const QJsonObject &connection, const QString &, const QString &error) {
            if (!error.isEmpty()) {
                done({}, error);
                return;
            }
            QJsonObject request{{"url", url}, {"connection", connection}, {"custom_printer_id", printerId},
                {"custom_printer_name", name}, {"plate", plate}};
            if (!authorization.isEmpty()) request.insert("download_headers", QJsonObject{{"Authorization", authorization}});
            if (!sliceId.isEmpty()) request.insert("slice_id", sliceId);
            host.send(request, [done](int status, const QJsonObject &result) {
                if (status == 200) done(result, {});
                else done({}, result.value("error").toString(QString("The send failed (HTTP %1).").arg(status)));
            });
        });
    };

    if (!session.isEmpty()) {
        grant(session, [this, session, deliver, done](const QString &token, const QString &error) {
            if (!error.isEmpty()) {
                done({}, error);
                return;
            }
            deliver(QUrl(host.slicerUrl).resolved(QUrl("api/slice/sessions/" + session + "/archive")).toString(),
                "Bearer " + token);
        });
        return;
    }
    const auto run = runs.find(runId);
    if (run == runs.end()) {
        done({}, "No Gwaith run with that run_id since Forward started.");
        return;
    }
    run->second->archiveDownload([deliver, done](const QString &url, const QString &error) {
        if (!error.isEmpty()) done({}, error);
        else deliver(url, {});
    });
}

void McpTools::printerConnection(const QString &printerId,
    std::function<void(const QJsonObject &connection, const QString &name, const QString &error)> use)
{
    const auto printers = host.printers();
    const auto printer = std::find_if(printers.begin(), printers.end(), [&](const McpHost::Printer &entry) { return entry.id == printerId; });
    if (printer == printers.end()) {
        use({}, {}, "No Forward printer with that printer_id; see list_printers.");
        return;
    }
    const auto name = printer->name;
    const auto path = QString("/api/v1/client/organizations/%1/slicer-printers/%2").arg(organization()).arg(printerId);
    host.account.request("GET", path, {}, [name, use](int status, const QJsonDocument &body) {
        if (status != 200) {
            use({}, name, QString("Couldn’t load %1’s connection (HTTP %2).").arg(name).arg(status));
            return;
        }
        const auto connection = body.object().value("overrides").toObject().value("mirdain_connection").toObject();
        if (connection.isEmpty()) use({}, name, name + " has no connection saved. Add it in the slicer’s Forward Printers.");
        else use(connection, name, {});
    });
}

void McpTools::stopGwaith(const QJsonObject &arguments, Done done)
{
    const auto runId = arguments.value("run_id").toString();
    const auto session = arguments.value("session_id").toString();
    GwaithConversation *found = nullptr;
    // Every Gwaith run Forward follows, not only this server's: the latest still running wins.
    for (auto *run : GwaithConversation::all())
        if (!run->finished() && (runId.isEmpty() ? !session.isEmpty() && run->sessionId() == session : run->requestId() == runId))
            found = run;
    if (!found) {
        done({}, "No running Gwaith run with that run_id or session_id.");
        return;
    }
    found->cancel();
    done({{"run_id", found->requestId()}, {"session_id", found->sessionId()},
        {"status", found->finished() ? "failed" : "running"}, {"cancelling", found->cancelling()}}, {});
}

void McpTools::readPrinter(const QJsonObject &arguments, bool camera,
    std::function<void(const QJsonObject &status, const QString &name)> use, Done done)
{
    printerConnection(arguments.value("printer_id").toString(), [this, camera, use, done](
        const QJsonObject &connection, const QString &name, const QString &error) {
        if (!error.isEmpty()) {
            done({}, error);
            return;
        }
        host.printerStatus(connection, camera, camera ? 20 : 12, [name, use, done](const QJsonObject &status, const QString &error) {
            if (!error.isEmpty()) done({}, error);
            else use(status, name);
        });
    });
}

void McpTools::printerStatus(const QJsonObject &arguments, Done done)
{
    const auto printerId = arguments.value("printer_id").toString();
    readPrinter(arguments, false, [printerId, done](QJsonObject status, const QString &name) {
        // The frame belongs to printer_camera, and the raw report is the printer's own, large, format.
        auto camera = status.value("camera").toObject();
        camera.insert("has_image", !camera.value("image").isNull());
        camera.remove("image");
        status.insert("camera", camera);
        status.remove("report");
        status.insert("printer_id", printerId);
        status.insert("name", name);
        done(status, {});
    }, done);
}

void McpTools::printerCamera(const QJsonObject &arguments, Done done)
{
    const auto printerId = arguments.value("printer_id").toString();
    readPrinter(arguments, true, [printerId, done](const QJsonObject &status, const QString &name) {
        const auto camera = status.value("camera").toObject();
        const auto image = camera.value("image").toString();
        static const QString Prefix = "data:image/jpeg;base64,";
        if (!image.startsWith(Prefix)) {
            const auto reason = !status.value("capabilities").toObject().value("camera").toBool()
                ? name + " has no camera Forward can read."
                : !camera.value("error").isNull() ? name + "’s camera: " + camera.value("error").toString()
                : !status.value("connected").toBool() ? "Couldn’t reach " + name + "."
                : name + "’s camera has not sent a frame yet. Try again in a few seconds.";
            done({}, reason);
            return;
        }
        done({{"printer_id", printerId}, {"name", name}, {"captured_at", camera.value("captured_at")},
            {"images", QJsonArray{QJsonObject{{"data", image.mid(Prefix.size())}, {"mime_type", "image/jpeg"}}}}}, {});
    }, done);
}
