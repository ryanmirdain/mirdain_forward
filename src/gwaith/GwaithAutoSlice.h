#pragma once

#include "gwaith/GwaithConversation.h"

// One drop of models on a printer, sliced and printed by Gwaith in the background: attaches the
// models to a new Gwaith conversation, asks Gwaith to slice them for the printer, save the part and
// queue it on that printer, and follows its answer (GwaithConversation). From the answer it
// captures the slicing session Gwaith creates, so the session and its chat can open in the
// slicer, and whether Gwaith queued the print.
class GwaithAutoSlice : public GwaithConversation {
    Q_OBJECT

public:
    struct Printer { QString id; QString name; };

    // notes are the user's instructions for Gwaith from the drop panel; empty when skipped.
    GwaithAutoSlice(Account &account, QNetworkAccessManager &network, qint64 organization,
        const QStringList &paths, const Printer &printer, const QString &notes, QObject *parent = nullptr);

    // The model's name, or the count of models ("3 files").
    QString title() const override;
    // What Gwaith is doing, or the outcome.
    QString status() const override;
    // The slicing session Gwaith created; empty until it has one. It stays open after Gwaith
    // disconnects from it to queue the print, so the user can review it in the slicer.
    QString sessionId() const override { return session; }
    // Gwaith queued a print (server_add_task) in its answer.
    bool queued() const { return toolsCalled().contains("server_add_task"); }

protected:
    QString content(const QList<Attachment> &attachments) const override;
    void read(const QJsonObject &message) override;

private:
    Printer printer;
    QString notes;
    QString session;
};
