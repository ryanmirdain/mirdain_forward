#include "mcp/McpGwaithRun.h"

#include <QDateTime>
#include <QJsonArray>

McpGwaithRun::McpGwaithRun(Account &account, QNetworkAccessManager &network, qint64 organization, const QString &session,
    const QString &conversation, const QString &message, const QStringList &paths, QObject *parent)
    : GwaithConversation(account, network, organization, conversation, paths, parent), session(session), question(message) {}

void McpGwaithRun::start()
{
    startedAt = QDateTime::currentMSecsSinceEpoch();
    GwaithConversation::start();
}

QString McpGwaithRun::title() const
{
    const auto line = question.simplified();
    return line.size() > 48 ? line.left(47) + "…" : line;
}

QJsonObject McpGwaithRun::summary() const
{
    const auto status = phase() == Phase::Done ? "completed" : phase() == Phase::Failed ? "failed" : "running";
    QJsonObject result{{"run_id", id()}, {"session_id", session}, {"status", status},
        {"reply", reply}, {"tools_called", QJsonArray::fromStringList(toolsCalled())}};
    if (cancelling()) result.insert("cancelling", true);
    if (hasArchive()) result.insert("mirdain_file", archiveName());
    if (!error().isEmpty()) result.insert("error", error());
    return result;
}

// The message, with the files attached to it named by attachment ID, which Gwaith's import takes.
QString McpGwaithRun::content(const QList<Attachment> &attachments) const
{
    QStringList named;
    for (const auto &attachment : attachments) named.append(QString("%1 (attachment ID %2)").arg(attachment.name, attachment.id));
    return named.isEmpty() ? question : question + "\n\nAttached files: " + named.join("; ") + ".";
}

// Gwaith's latest text is its reply so far.
void McpGwaithRun::read(const QJsonObject &message)
{
    if (message.value("type").toString() != "gwaith") return;
    QStringList texts;
    for (const auto &value : message.value("content").toObject().value("parts").toArray()) {
        const auto part = value.toObject();
        if (part.value("type").toString() == "text" && !part.value("text").toString().trimmed().isEmpty())
            texts.append(part.value("text").toString());
    }
    if (!texts.isEmpty()) reply = texts.join("\n\n");
}
