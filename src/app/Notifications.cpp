#include "app/Notifications.h"

#include <QSystemTrayIcon>
#include <QTimer>

Notifications::Notifications(QSystemTrayIcon &tray, std::function<bool()> enabled)
    : tray(tray), enabled(std::move(enabled)), overlay(tray,
          [this](const QString &id) {
              const auto found = entries.find(id.toULongLong());
              if (found != entries.end() && found->second.content.activated) found->second.content.activated();
          },
          [this](const QString &id) { dismiss(id.toULongLong()); })
{
}

Notifications::~Notifications() = default;

// Progress, and Gwaith finishing successfully, would only interrupt on Linux:
// its notifications can't update in place or be clicked through to a run.
bool Notifications::showsAsSystemNotification(Reason reason)
{
    switch (reason) {
    case Reason::PlateSent:
    case Reason::PlateSavedToUsb:
    case Reason::PlateFailed:
    case Reason::PrintFinished:
    case Reason::GwaithNeedsUser:
    case Reason::GwaithFailed:
    case Reason::LinkNotice:
        return true;
    case Reason::PlateProgress:
    case Reason::GwaithProgress:
    case Reason::GwaithDone:
    case Reason::TrayHint:
        return false;
    }
    return false;
}

std::unique_ptr<Notification> Notifications::open(const Content &content)
{
    if (!enabled()) return std::unique_ptr<Notification>(new Notification(this, 0));
    const auto id = nextId++;
    entries[id] = {content};
    announce(content);
    refresh();
    return std::unique_ptr<Notification>(new Notification(this, id));
}

// The system's notification on Linux, once for each reason worth one there.
void Notifications::announce(const Content &content)
{
    if (!NotificationOverlay::available() && showsAsSystemNotification(content.reason) && QSystemTrayIcon::supportsMessages())
        tray.showMessage(content.title, content.body, QSystemTrayIcon::Information);
}

void Notifications::update(quint64 id, const Content &content)
{
    const auto found = entries.find(id);
    if (found == entries.end() || found->second.released) return;
    const auto previous = found->second.content.reason;
    found->second.content = content;
    if (content.reason != previous) announce(content);
    refresh();
}

void Notifications::release(quint64 id, int lingerMs)
{
    const auto found = entries.find(id);
    if (found == entries.end() || found->second.released) return;
    if (lingerMs == 0) {
        remove(id);
        return;
    }
    auto &entry = found->second;
    entry.released = true;
    if (lingerMs > 0) {
        entry.linger = new QTimer(this);
        entry.linger->setSingleShot(true);
        connect(entry.linger, &QTimer::timeout, this, [this, id] { remove(id); });
        entry.linger->start(lingerMs);
    }
}

// The user's ×.
void Notifications::dismiss(quint64 id)
{
    const auto found = entries.find(id);
    if (found == entries.end()) return;
    // The handler may open another, so it runs after this one is gone.
    const auto dismissed = found->second.dismissed;
    remove(id);
    if (dismissed) dismissed();
}

void Notifications::remove(quint64 id)
{
    const auto found = entries.find(id);
    if (found == entries.end()) return;
    if (found->second.linger) found->second.linger->deleteLater();
    entries.erase(found);
    refresh();
}

void Notifications::setWindowVisible(bool visible)
{
    if (visible == windowVisible) return;
    windowVisible = visible;
    refresh();
}

void Notifications::refresh()
{
    if (!NotificationOverlay::available()) return;
    QList<NotificationOverlay::Item> items;
    for (const auto &[id, entry] : entries) {
        const auto &content = entry.content;
        if (!windowVisible || content.overWindow)
            items.append({QString::number(id), content.title, content.body, content.indicator, content.progress,
                bool(content.activated)});
    }
    overlay.show(items);
}

Notification::~Notification()
{
    release();
}

void Notification::update(const Notifications::Content &content)
{
    if (owner && id) owner->update(id, content);
}

void Notification::release(int lingerMs)
{
    if (owner && id) owner->release(id, lingerMs);
    id = 0;
}

bool Notification::active() const
{
    return owner && id && owner->entries.count(id);
}

void Notification::onDismissed(std::function<void()> handler)
{
    if (!owner || !id) return;
    if (const auto found = owner->entries.find(id); found != owner->entries.end()) found->second.dismissed = std::move(handler);
}
