#include "gwaith/GwaithConversation.h"

#include "app/Account.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QUuid>
#include <QWebSocket>

static const QString GwaithUrl = FORWARD_GWAITH_URL;
// Gwaith's socket admits the Mirdain sites' origins; Forward hosts the slicer.
static const QString SocketOrigin = "https://slicer.mirdainsystems.com";
static constexpr int MaxReconnects = 20;

static QList<GwaithConversation *> live;

// What Gwaith is doing while it calls this tool.
static QString toolActivity(const QString &tool)
{
    static const std::map<QString, QString> labels{
        {"slicer_part_create", "Creating a slicing session"}, {"slicer_part_load", "Opening the session"},
        {"slicer_part_close", "Closing the session"}, {"slicer_part_edit", "Updating the project"},
        {"slicer_part_hierarchy", "Reading the project"}, {"slicer_part_report_feedback", "Sending feedback"},
        {"slicer_part_export", "Exporting the plate"},
        {"slicer_mesh_import", "Importing models"}, {"slicer_mesh_add_shape", "Adding a shape"},
        {"slicer_mesh_list", "Reviewing the models"}, {"slicer_mesh_delete", "Removing a model"},
        {"slicer_slice_create", "Setting up a slice"}, {"slicer_slice_edit", "Updating the slice"},
        {"slicer_slice_delete", "Removing a slice"}, {"slicer_slice_select_printer", "Selecting the printer"},
        {"slicer_slice_list_presets", "Browsing presets"}, {"slicer_slice_get_preset", "Checking settings"},
        {"slicer_slice_search_settings", "Looking up settings"}, {"slicer_slice_edit_preset", "Adjusting settings"},
        {"slicer_slice_set_filaments", "Choosing filaments"}, {"slicer_slice_set_support_filaments", "Choosing support filament"},
        {"slicer_slice_query_filament_presets", "Finding filament presets"}, {"slicer_slice_auto_layout", "Arranging the plate"},
        {"slicer_slice_run", "Slicing"},
        {"slicer_plate_create", "Adding a plate"}, {"slicer_plate_delete", "Removing a plate"},
        {"slicer_plate_edit", "Adjusting the plate"}, {"slicer_plate_list_volumes", "Checking the parts"},
        {"slicer_plate_image", "Looking at the plate"},
        {"slicer_object_add", "Placing models"}, {"slicer_object_add_shape", "Adding a shape"},
        {"slicer_object_edit", "Positioning parts"}, {"slicer_object_delete", "Removing a part"},
        {"slicer_object_subtract_volume", "Cutting a part"}, {"slicer_object_apply_negative", "Applying a cutout"},
        {"slicer_gcode_create", "Writing a G-code script"}, {"slicer_gcode_run", "Running a G-code script"},
        {"slicer_gcode_commit", "Saving G-code changes"}, {"slicer_gcode_delete", "Removing a G-code script"},
        {"server_list_printers", "Checking printers"}, {"server_get_printer", "Checking the printer"},
        {"server_get_printer_camera_image", "Looking through the printer’s camera"},
        {"server_find_printers_for_filament", "Finding printers for the filament"},
        {"server_query_printer_presets", "Finding printer presets"},
        {"server_get_printer_slicing_settings", "Reading printer settings"},
        {"server_update_printer_slicing_settings", "Updating printer settings"},
        {"server_list_parts", "Browsing parts"}, {"server_import_part", "Importing a part"},
        {"server_overwrite_part", "Saving the part"}, {"server_rename_part", "Renaming the part"},
        {"server_list_tasks", "Checking the print queue"}, {"server_add_task", "Queueing a print"},
        {"server_run_printer_command", "Sending a printer command"}, {"server_send_printer_gcode", "Sending G-code"},
        {"schedule_wake", "Scheduling a check-in"},
    };
    const auto label = labels.find(tool);
    if (label != labels.end()) return label->second;
    // A tool newer than this list: its name, readable ("server_list_members" is "List members").
    auto words = QString(tool).remove(QRegularExpression("^(slicer|server)_")).replace('_', ' ');
    if (!words.isEmpty()) words[0] = words[0].toUpper();
    return words;
}

// The heading of a reasoning summary ("**Arranging the parts**\n\n..."), which says what Gwaith
// is thinking about; empty when it has none.
static QString reasoningHeading(const QJsonObject &part)
{
    static const QRegularExpression heading(R"(^\s*\*\*(.+?)\*\*)");
    QString result;
    for (const auto &entry : part.value("summary").toArray())
        if (const auto match = heading.match(entry.toObject().value("text").toString()); match.hasMatch())
            result = match.captured(1).trimmed();
    return result;
}

static QString contentType(const QFileInfo &file)
{
    const auto suffix = file.suffix().toLower();
    return suffix == "3mf" ? "model/3mf" : suffix == "step" || suffix == "stp" ? "model/step" : "model/stl";
}

GwaithConversation::GwaithConversation(Account &account, QNetworkAccessManager &network, qint64 organization,
    const QString &conversation, const QStringList &paths, QObject *parent)
    : QObject(parent), account(account), network(network), organizationId(organization), conversation(conversation),
      paths(paths), request(QUuid::createUuid().toString(QUuid::WithoutBraces))
{
    ping.setInterval(30000);
    connect(&ping, &QTimer::timeout, this, [this] {
        if (socket) socket->sendTextMessage(R"({"type":"ping"})");
    });
    live.append(this);
}

GwaithConversation::~GwaithConversation() { live.removeOne(this); }

const QList<GwaithConversation *> &GwaithConversation::all() { return live; }

void GwaithConversation::start() { upload(0); }

QString GwaithConversation::status() const
{
    switch (currentPhase) {
    case Phase::Uploading: return "Uploading files";
    case Phase::Running:
        return cancelled ? "Cancelling" : !accepted ? "Starting Gwaith" : activity.isEmpty() ? "Reading the request" : activity;
    case Phase::Done: return "Done";
    case Phase::Failed: return failure.isEmpty() ? "Gwaith could not finish" : failure;
    }
    return {};
}

void GwaithConversation::cancel()
{
    if (finished() || cancelled) return;
    if (!sent) {
        fail("Cancelled.");
        return;
    }
    cancelled = true;
    emit changed();
    account.session([this](const QString &token, qint64) {
        QNetworkRequest stop{QUrl(QString("%1/api/v1/organizations/%2/conversations/%3/stop").arg(GwaithUrl).arg(organizationId).arg(conversation))};
        stop.setRawHeader("Authorization", "Bearer " + token.toUtf8());
        auto *reply = network.post(stop, QByteArray());
        connect(reply, &QNetworkReply::finished, this, [this, reply] {
            reply->deleteLater();
            if (reply->error() == QNetworkReply::NoError || finished()) return;
            cancelled = false;
            emit changed();
        });
    });
}

QString GwaithConversation::toolName(const QString &callId) const
{
    const auto tool = toolCalls.find(callId);
    return tool == toolCalls.end() ? QString() : tool->second;
}

void GwaithConversation::fail(const QString &reason) { finish(Phase::Failed, reason); }

void GwaithConversation::finish(Phase outcome, const QString &reason)
{
    if (finished()) return;
    ping.stop();
    if (socket) {
        socket->disconnect(this);
        socket->close();
        socket->deleteLater();
        socket = nullptr;
    }
    currentPhase = cancelled ? Phase::Failed : outcome;
    failure = cancelled ? QString("Cancelled.") : reason;
    emit changed();
}

// Each file becomes an attachment in the conversation: reserve, upload, then confirm.
void GwaithConversation::upload(int index)
{
    if (finished()) return;
    if (index == paths.size()) {
        currentPhase = Phase::Running;
        connecting();
        emit changed();
        connectSocket();
        return;
    }
    account.session([this, index](const QString &token, qint64) {
        if (token.isEmpty()) {
            fail("Sign in to Mirdain Forward to use Gwaith.");
            return;
        }
        const QFileInfo file(paths[index]);
        const auto base = QString("%1/api/v1/organizations/%2/conversations/%3/files").arg(GwaithUrl).arg(organizationId).arg(conversation);
        QNetworkRequest reserve{QUrl(base)};
        reserve.setRawHeader("Authorization", "Bearer " + token.toUtf8());
        reserve.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
        auto *reply = network.post(reserve, QJsonDocument(QJsonObject{{"name", file.fileName()},
            {"content_type", contentType(file)}, {"size_bytes", file.size()}}).toJson(QJsonDocument::Compact));
        connect(reply, &QNetworkReply::finished, this, [this, reply, index, token, base, file] {
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError) {
                fail("Gwaith could not take " + file.fileName() + ": " + reply->errorString());
                return;
            }
            const auto reservation = QJsonDocument::fromJson(reply->readAll()).object();
            QNetworkRequest put{QUrl(reservation.value("upload_url").toString())};
            const auto headers = reservation.value("upload_headers").toObject();
            for (auto header = headers.begin(); header != headers.end(); ++header)
                put.setRawHeader(header.key().toUtf8(), header.value().toString().toUtf8());
            auto *source = new QFile(file.absoluteFilePath());
            if (!source->open(QIODevice::ReadOnly)) {
                delete source;
                fail("Could not read " + file.fileName() + ".");
                return;
            }
            auto *uploaded = network.put(put, source);
            source->setParent(uploaded);
            connect(uploaded, &QNetworkReply::finished, this, [this, uploaded, index, token, base, reservation, file] {
                uploaded->deleteLater();
                if (uploaded->error() != QNetworkReply::NoError) {
                    fail("Uploading " + file.fileName() + " failed: " + uploaded->errorString());
                    return;
                }
                const auto part = reservation.value("part_id").toString();
                QNetworkRequest complete{QUrl(base + "/" + part + "/complete")};
                complete.setRawHeader("Authorization", "Bearer " + token.toUtf8());
                auto *confirmed = network.post(complete, QByteArray());
                connect(confirmed, &QNetworkReply::finished, this, [this, confirmed, index, part, file] {
                    confirmed->deleteLater();
                    if (confirmed->error() != QNetworkReply::NoError) {
                        fail("Gwaith could not take " + file.fileName() + ": " + confirmed->errorString());
                        return;
                    }
                    attachments.append({file.fileName(), part});
                    upload(index + 1);
                });
            });
        });
    });
}

void GwaithConversation::connectSocket()
{
    account.session([this](const QString &token, qint64) {
        if (finished()) return;
        if (token.isEmpty()) {
            fail("Sign in to Mirdain Forward to use Gwaith.");
            return;
        }
        socket = new QWebSocket(SocketOrigin, QWebSocketProtocol::VersionLatest, this);
        QUrl url(QString("%1/api/v1/organizations/%2/socket").arg(GwaithUrl).arg(organizationId));
        url.setScheme(url.scheme() == "https" ? "wss" : "ws");
        connect(socket, &QWebSocket::connected, this, [this, token] {
            socket->sendTextMessage(QJsonDocument(QJsonObject{{"type", "authenticate"}, {"access_token", token}}).toJson(QJsonDocument::Compact));
        });
        connect(socket, &QWebSocket::textMessageReceived, this, [this](const QString &text) {
            received(QJsonDocument::fromJson(text.toUtf8()).object());
        });
        // Gwaith keeps working without the socket, which also closes when the token expires:
        // reconnect with a fresh token and catch up from the conversation's history.
        connect(socket, &QWebSocket::disconnected, this, [this] {
            ping.stop();
            socket->deleteLater();
            socket = nullptr;
            if (finished()) return;
            if (++reconnects > MaxReconnects) {
                fail("Lost the connection to Gwaith.");
                return;
            }
            QTimer::singleShot(3000, this, [this] { if (!finished() && !socket) connectSocket(); });
        });
        socket->open(url);
    });
}

void GwaithConversation::received(const QJsonObject &event)
{
    const auto type = event.value("type").toString();
    if (type == "authenticated") {
        ping.start();
        if (sent) {
            catchUp();
            return;
        }
        sent = true;
        send();
        return;
    }
    // The socket carries every conversation of this account in the organization.
    if (event.contains("conversation_id") && event.value("conversation_id").toString() != conversation) return;
    if (type == "error") {
        fail("Gwaith: " + event.value("error").toString());
        return;
    }
    if (type == "accepted" || type == "message") {
        if (event.contains("message")) readMessage(event.value("message").toObject());
        for (const auto &message : event.value("messages").toArray()) readMessage(message.toObject());
    }
    // Only the end of this message's answer, not of an earlier turn in the conversation.
    if (type == "completed" && accepted) {
        if (event.contains("message")) readMessage(event.value("message").toObject());
        if (!event.value("error").isNull() && !event.value("error").isUndefined()) {
            fail("Gwaith stopped: " + event.value("error").toVariant().toString());
            return;
        }
        finish(event.value("message").toObject().value("status").toString() == "failed" ? Phase::Failed : Phase::Done);
    }
}

void GwaithConversation::send()
{
    socket->sendTextMessage(QJsonDocument(QJsonObject{{"type", "send"}, {"conversation_id", conversation},
        {"request_id", request}, {"content", content(attachments)}}).toJson(QJsonDocument::Compact));
}

// Messages from this request on are its answer; earlier turns of the conversation, and the
// attachments' own messages, are skipped.
void GwaithConversation::readMessage(const QJsonObject &message)
{
    if (message.value("id").toString() == request) {
        if (!accepted) {
            accepted = true;
            requestAccepted();
        }
        return;
    }
    if (!accepted) return;
    if (message.value("type").toString() == "gwaith") {
        // The answer's latest part says what Gwaith is doing: a tool it calls, what it is thinking
        // about, or its reply.
        QString latest;
        for (const auto &value : message.value("content").toObject().value("parts").toArray()) {
            const auto part = value.toObject();
            const auto kind = part.value("type").toString();
            if (kind == "tool_call") latest = toolActivity(part.value("name").toString());
            else if (kind == "reasoning") {
                if (const auto heading = reasoningHeading(part); !heading.isEmpty()) latest = heading;
            } else if (kind == "text" && !part.value("text").toString().trimmed().isEmpty()) latest = "Writing a reply";
            // Gwaith attaches what it exports, such as a sliced plate archive, once uploaded.
            if (kind == "file" && part.value("state").toString() == "ready"
                && part.value("name").toString().endsWith(".mirdain", Qt::CaseInsensitive))
                archive = {part.value("file_id").toString(), part.value("name").toString()};
            // Gwaith sends a message again as it grows; count each call once.
            if (kind == "tool_call" && toolCalls.emplace(part.value("call_id").toString(), part.value("name").toString()).second)
                calledTools.append(part.value("name").toString());
        }
        if (!latest.isEmpty() && latest != activity && !finished()) {
            activity = latest;
            emit changed();
        }
    }
    read(message);
}

// After a reconnect: replay the conversation's history, which also shows whether Gwaith finished
// while the socket was down, or never got the message.
void GwaithConversation::catchUp()
{
    account.session([this](const QString &token, qint64) {
        if (token.isEmpty() || finished()) return;
        QNetworkRequest replay{QUrl(QString("%1/api/v1/organizations/%2/conversations/%3/messages?after=0&limit=200")
            .arg(GwaithUrl).arg(organizationId).arg(conversation))};
        replay.setRawHeader("Authorization", "Bearer " + token.toUtf8());
        auto *reply = network.get(replay);
        connect(reply, &QNetworkReply::finished, this, [this, reply] {
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError || finished()) return;
            const bool wasAccepted = accepted;
            accepted = false;
            QJsonObject last;
            for (const auto &value : QJsonDocument::fromJson(reply->readAll()).array()) {
                const auto message = value.toObject();
                readMessage(message);
                if (accepted && message.value("type").toString() == "gwaith") last = message;
            }
            // The message never reached Gwaith before the socket dropped.
            if (!accepted && !wasAccepted && socket) {
                send();
                return;
            }
            accepted = accepted || wasAccepted;
            emit changed();
            const auto status = last.value("status").toString();
            if (last.isEmpty() || status == "running") return;
            finish(status == "completed" ? Phase::Done : Phase::Failed);
        });
    });
}

void GwaithConversation::archiveDownload(std::function<void(const QString &url, const QString &error)> done)
{
    if (archive.id.isEmpty()) {
        done({}, "Gwaith attached no .mirdain.");
        return;
    }
    account.session([this, done](const QString &token, qint64) {
        if (token.isEmpty()) {
            done({}, "Sign in to Mirdain Forward to download Gwaith’s plate.");
            return;
        }
        QNetworkRequest request{QUrl(QString("%1/api/v1/organizations/%2/conversations/%3/files/%4/download")
            .arg(GwaithUrl).arg(organizationId).arg(conversation, archive.id))};
        request.setRawHeader("Authorization", "Bearer " + token.toUtf8());
        auto *reply = network.get(request);
        connect(reply, &QNetworkReply::finished, this, [reply, done] {
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError) {
                done({}, "Couldn’t download Gwaith’s plate: " + reply->errorString());
                return;
            }
            done(QJsonDocument::fromJson(reply->readAll()).object().value("download_url").toString(), {});
        });
    });
}
