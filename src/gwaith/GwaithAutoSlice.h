#pragma once

#include "gwaith/GwaithConversation.h"

// One drop of models on a printer, sliced by Gwaith in the background: attaches the models to a
// new Gwaith conversation, asks Gwaith to slice them for the printer, and follows its answer
// (GwaithConversation). From the answer it captures the slicing session Gwaith
// creates, so the session and its chat can open in the slicer.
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
    // The slicing session Gwaith is working in; empty until it has created one, and again once
    // Gwaith disconnects from it.
    QString sessionId() const override { return session; }
    // Gwaith ended its session (disconnected from it), so there is none to open.
    bool sessionEnded() const { return ended; }
    // The printer the models were dropped on; id is empty when none was chosen.
    const Printer &target() const { return printer; }

protected:
    QString content(const QList<Attachment> &attachments) const override;
    void read(const QJsonObject &message) override;

private:
    Printer printer;
    QString notes;
    QString session;
    bool ended = false;
};
