#pragma once

#include "app/MirdainDialog.h"
#include "app/Notifications.h"
#include "gwaith/GwaithAutoSlice.h"

#include <QObject>

#include <functional>
#include <map>
#include <memory>
#include <vector>

// The Gwaith auto-slice runs, any number at once, each a notification that follows its progress
// (on macOS, a row in the card under the menu bar icon). Gwaith itself queues the print on the
// printer the models were dropped on; a run that ends without queueing one asks the user to open
// it in the slicer. Dismissing a finished run removes it; dismissing one still working only hides
// it. showAll, from Forward's Gwaith Activity menu, shows them all again.
class GwaithRuns : public QObject {
public:
    // open shows a run in the slicer.
    GwaithRuns(Account &account, QNetworkAccessManager &network, Notifications &notifications,
        std::function<void(const GwaithAutoSlice &)> open);
    // notes are the user's instructions for Gwaith, if any.
    void start(qint64 organization, const QStringList &paths, const GwaithAutoSlice::Printer &printer, const QString &notes);
    bool empty() const { return runs.empty(); }
    // Shows every run's notification again, dismissed or not.
    void showAll();
    // Where any Gwaith conversation stands, for menus.
    struct Standing { QString status; MirdainTheme::State state; };
    Standing standing(GwaithConversation *run) const;

private:
    Account &account;
    QNetworkAccessManager &network;
    Notifications &notifications;
    std::function<void(const GwaithAutoSlice &)> open;
    std::vector<GwaithAutoSlice *> runs;
    // Each run's notification; inactive once the user closed it.
    std::map<GwaithAutoSlice *, std::unique_ptr<Notification>> notices;

    Notifications::Content content(GwaithAutoSlice *run);
    void show(GwaithAutoSlice *run);
    void post(GwaithAutoSlice *run);
    void dismiss(GwaithAutoSlice *run);
};
