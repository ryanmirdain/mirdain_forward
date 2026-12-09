#include "gwaith/GwaithRuns.h"

#include <algorithm>

GwaithRuns::GwaithRuns(Account &account, QNetworkAccessManager &network, Notifications &notifications,
    std::function<void(const GwaithAutoSlice &)> open)
    : account(account), network(network), notifications(notifications), open(std::move(open)) {}

void GwaithRuns::showAll()
{
    for (auto *run : runs)
        if (!notices[run]->active()) show(run);
}

GwaithRuns::Standing GwaithRuns::standing(GwaithConversation *conversation) const
{
    using State = MirdainTheme::State;
    if (conversation->phase() == GwaithConversation::Phase::Failed) return {conversation->status(), State::Failed};
    if (conversation->phase() != GwaithConversation::Phase::Done) return {conversation->status(), State::Working};
    const auto own = std::find(runs.begin(), runs.end(), conversation);
    if (own != runs.end() && !(*own)->queued()) return {conversation->status(), State::Attention};
    return {conversation->status(), State::Done};
}

void GwaithRuns::start(qint64 organization, const QStringList &paths, const GwaithAutoSlice::Printer &printer,
    const QString &notes)
{
    auto *run = new GwaithAutoSlice(account, network, organization, paths, printer, notes, this);
    runs.push_back(run);
    connect(run, &GwaithAutoSlice::changed, this, [this, run] { post(run); });
    show(run);
    run->start();
}

// Runs don't time out yet: they stay until dismissed.
Notifications::Content GwaithRuns::content(GwaithAutoSlice *run)
{
    using Reason = Notifications::Reason;
    using Indicator = Notifications::Indicator;
    Reason reason = Reason::GwaithProgress;
    Indicator indicator = Indicator::Spinner;
    if (run->phase() == GwaithAutoSlice::Phase::Failed) {
        reason = Reason::GwaithFailed;
        indicator = Indicator::Failed;
    } else if (run->phase() == GwaithAutoSlice::Phase::Done) {
        reason = run->queued() ? Reason::GwaithDone : Reason::GwaithNeedsUser;
        indicator = run->queued() ? Indicator::Done : Indicator::Attention;
    }
    // Clickable only while there is a session to open: not before Gwaith creates one.
    std::function<void()> activated;
    if (!run->sessionId().isEmpty()) activated = [this, run] { open(*run); };
    return {reason, run->title(), run->status(), indicator, 0, activated};
}

void GwaithRuns::show(GwaithAutoSlice *run)
{
    auto &notice = notices[run] = notifications.open(content(run));
    notice->onDismissed([this, run] { dismiss(run); });
}

// A run the user closed stays closed until showAll.
void GwaithRuns::post(GwaithAutoSlice *run)
{
    notices[run]->update(content(run));
}

// The user closed a run's notification: a finished run is done with; one still working keeps
// going out of sight.
void GwaithRuns::dismiss(GwaithAutoSlice *run)
{
    if (!run->finished()) return;
    runs.erase(std::find(runs.begin(), runs.end(), run));
    notices.erase(run);
    run->deleteLater();
}
