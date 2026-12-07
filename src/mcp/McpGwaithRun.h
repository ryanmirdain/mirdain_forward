#pragma once

#include "gwaith/GwaithConversation.h"

// One message from an MCP client to Gwaith about a slicing session, in that session's conversation,
// and Gwaith's answer to it (GwaithConversation). Keeps the answer's text for the MCP tools.
class McpGwaithRun : public GwaithConversation {
    Q_OBJECT

public:
    // paths are local model files to attach to the conversation before the message is sent.
    McpGwaithRun(Account &account, QNetworkAccessManager &network, qint64 organization, const QString &session,
        const QString &conversation, const QString &message, const QStringList &paths = {}, QObject *parent = nullptr);
    void start();

    QString id() const { return requestId(); }
    // The session the message is about.
    QString sessionId() const override { return session; }
    // The message, shortened.
    QString title() const override;
    // When the run started, in milliseconds since the epoch.
    qint64 started() const { return startedAt; }
    // {run_id, session_id, status (running, completed or failed), reply, tools_called, cancelling,
    // mirdain_file, error}, as the tools report it.
    QJsonObject summary() const;

protected:
    QString content(const QList<Attachment> &attachments) const override;
    void read(const QJsonObject &message) override;

private:
    QString session;
    QString question;
    QString reply;
    qint64 startedAt = 0;
};
