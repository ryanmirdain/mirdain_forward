#pragma once

#include <QJsonObject>
#include <QObject>
#include <QStringList>
#include <QTimer>

#include <functional>
#include <map>

class Account;
class QNetworkAccessManager;
class QWebSocket;

// One message to Gwaith and Gwaith's answer to it, in a conversation of Forward's account: attaches
// local files to the conversation, sends the message over Gwaith's chat socket, and follows the
// answer to its end. Gwaith runs on its server; this only sends and watches, reconnecting with a
// fresh token and catching up from the conversation's history if the socket drops.
//
// Subclasses give the message (content) and read what Gwaith answers (read); this class keeps the
// tools Gwaith called and the last .mirdain it attached. Uses Forward's Gwaith service
// (FORWARD_GWAITH_URL).
//
// Every live instance is in all(), which Forward's Conversations menu lists.
class GwaithConversation : public QObject {
    Q_OBJECT

public:
    enum class Phase { Uploading, Running, Done, Failed };
    struct Attachment { QString name; QString id; };

    // paths are local files to attach before the message is sent.
    GwaithConversation(Account &account, QNetworkAccessManager &network, qint64 organization,
        const QString &conversation, const QStringList &paths, QObject *parent = nullptr);
    ~GwaithConversation() override;
    void start();
    // Every live conversation run, oldest first.
    static const QList<GwaithConversation *> &all();
    // Asks Gwaith to stop answering. A run that has not sent its message yet ends at once; one that
    // has ends when Gwaith stops, at its next step. Either way it ends as failed, "Cancelled."
    void cancel();
    bool cancelling() const { return cancelled && !finished(); }

    // What the run is about, for menus.
    virtual QString title() const = 0;
    // What Gwaith is doing, or the outcome.
    virtual QString status() const;
    // The slicing session the run is about; empty while there is none.
    virtual QString sessionId() const { return {}; }

    Phase phase() const { return currentPhase; }
    bool finished() const { return currentPhase == Phase::Done || currentPhase == Phase::Failed; }
    // Why the run failed; empty when Gwaith simply could not finish, and while it runs.
    QString error() const { return failure; }
    qint64 organization() const { return organizationId; }
    QString conversationId() const { return conversation; }
    // The message's own ID in the conversation.
    QString requestId() const { return request; }
    const QStringList &files() const { return paths; }
    // The tools Gwaith called in its answer, in order.
    const QStringList &toolsCalled() const { return calledTools; }
    // The last sliced plate archive (.mirdain) Gwaith attached in its answer, if any.
    QString archiveName() const { return archive.name; }
    bool hasArchive() const { return !archive.id.isEmpty(); }
    // A download link for that archive, or an error.
    void archiveDownload(std::function<void(const QString &url, const QString &error)> done);

signals:
    void changed();

protected:
    // The message, once the files are attached; attachments follow the order of paths.
    virtual QString content(const QList<Attachment> &attachments) const = 0;
    // Runs when the files are attached and the socket first opens.
    virtual void connecting() {}
    // Runs once Gwaith has the message.
    virtual void requestAccepted() {}
    // Each message of Gwaith's answer, as it arrives and again when catching up. Tool calls and the
    // .mirdain are already read when this runs.
    virtual void read(const QJsonObject &message) { Q_UNUSED(message) }
    // The tool a tool_call's ID called, or empty.
    QString toolName(const QString &callId) const;
    // Ends the run as failed with this reason.
    void fail(const QString &reason);

    Account &account;
    QNetworkAccessManager &network;

private:
    qint64 organizationId;
    QString conversation;
    QStringList paths;
    QList<Attachment> attachments;
    QString request;
    Phase currentPhase = Phase::Uploading;
    QString failure;
    QStringList calledTools;
    std::map<QString, QString> toolCalls;
    // What Gwaith is doing, from the latest part of its answer.
    QString activity;
    struct { QString id; QString name; } archive;
    QWebSocket *socket = nullptr;
    QTimer ping;
    bool sent = false;
    bool accepted = false;
    bool cancelled = false;
    int reconnects = 0;

    void finish(Phase outcome, const QString &reason = {});
    void upload(int index);
    void connectSocket();
    void received(const QJsonObject &event);
    void send();
    void readMessage(const QJsonObject &message);
    void catchUp();
};
