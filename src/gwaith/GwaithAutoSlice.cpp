#include "gwaith/GwaithAutoSlice.h"

#include <QFileInfo>
#include <QJsonArray>
#include <QUuid>

// Each drop is a new conversation.
GwaithAutoSlice::GwaithAutoSlice(Account &account, QNetworkAccessManager &network, qint64 organization,
    const QStringList &paths, const Printer &printer, const QString &notes, QObject *parent)
    : GwaithConversation(account, network, organization, QUuid::createUuid().toString(QUuid::WithoutBraces), paths, parent),
      printer(printer), notes(notes) {}

QString GwaithAutoSlice::title() const
{
    return files().size() == 1 ? QFileInfo(files().first()).fileName() : QString("%1 files").arg(files().size());
}

QString GwaithAutoSlice::status() const
{
    return phase() == Phase::Uploading ? "Uploading models" : GwaithConversation::status();
}

// The request, as plain text: the user isn't watching, so Gwaith works through it on its own
// and leaves Forward a plate to send.
QString GwaithAutoSlice::content(const QList<Attachment> &) const
{
    QStringList names;
    for (const auto &path : files()) names.append(QFileInfo(path).fileName());
    const auto target = printer.name.isEmpty() ? QString("my printer")
        : QString("my printer \"%1\"%2").arg(printer.name, printer.id.isEmpty() ? QString() : " (custom printer ID " + printer.id + ")");
    auto request = "Slice " + names.join(", ") + " for " + target + ".\n\n"
        "I dropped these models on the printer in Mirdain Forward, my desktop app, which runs this in the background, so "
        "no slicing session is open yet: create one. Keep questions to a minimum and make reasonable choices yourself; "
        "ask only when you can't continue without me. Before you finish, export the sliced plate as a .mirdain with "
        "slicer_part_export, which Forward sends to the printer. Leave the slicing session open so I can review it in the slicer.";
    if (!notes.isEmpty()) request += "\n\nMy notes: " + notes;
    return request;
}

// The session tools' results give the session.
void GwaithAutoSlice::read(const QJsonObject &message)
{
    const auto type = message.value("type").toString();
    const auto content = message.value("content").toObject();
    if (type != "tool_response") return;
    const auto tool = toolName(content.value("call_id").toString());
    // Once Gwaith closes its session, the run no longer refers to it.
    if (tool == "slicer_part_close") {
        if (!session.isEmpty()) {
            session.clear();
            ended = true;
            emit changed();
        }
        return;
    }
    if (tool != "slicer_part_create" && tool != "slicer_part_load" && !session.isEmpty()) return;
    for (const auto &value : content.value("parts").toArray()) {
        const auto id = value.toObject().value("value").toObject().value("session_id").toString();
        if (!id.isEmpty() && id != session) {
            session = id;
            ended = false;
            emit changed();
        }
    }
}
