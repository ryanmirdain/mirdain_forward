#pragma once

#include "platform/NotificationOverlay.h"

#include <QObject>
#include <QPointer>
#include <QString>

#include <functional>
#include <map>
#include <memory>

class QSystemTrayIcon;
class QTimer;
class Notification;

// Forward's notifications, any number at once, one under another. On macOS and Windows they
// appear in Forward's card by the tray icon, with their rich parts: an indicator (spinner,
// progress bar, check, warning), updates in place, clicks, and dismissal. On Linux they are the
// system's tray notifications, title and body only, and only for the reasons worth interrupting
// for there (see showsAsSystemNotification).
//
// A part of Forward that wants to say something opens a notification and keeps the handle open()
// returns: its subscription. It changes the notification through the handle while it works, and
// releases it when done, which takes the notification away, at once or after a while. The user's
// × belongs to this class: it takes the notification away for good, and the handle's later
// updates are ignored. With notifications turned off in Settings, open() returns a handle
// that shows nothing.
class Notifications : public QObject {
public:
    // Why a notification is shown, which decides whether Linux's system notifications show it.
    enum class Reason {
        PlateProgress,      // a plate is downloading or transferring, or a print Link sent is starting
        PlateSent,          // the printer accepted the print request, or started a print Link sent
        PlateSavedToUsb,
        PlateFailed,
        PrintFinished,      // a print Link sent finished or was cancelled
        GwaithProgress,     // Gwaith is slicing in the background
        GwaithDone,
        GwaithNeedsUser,    // Gwaith finished, but the user must act to send the plate
        GwaithFailed,
        TrayHint,           // where Forward keeps running after setup (Windows)
        LinkNotice,         // a notice Link sent (LinkStatus.h)
    };
    using Indicator = NotificationOverlay::Indicator;

    // What a notification shows, set whole by open() and each update().
    struct Content {
        Reason reason;
        QString title;
        QString body;
        Indicator indicator = Indicator::None;
        // 0 to 1, for Indicator::Progress.
        double progress = 0;
        // Clicking it (macOS and Windows); without one, it isn't clickable.
        std::function<void()> activated;
        // Shows while the user is in Forward's slicer window too (see setWindowVisible).
        bool overWindow = false;
    };

    // enabled says whether notifications are on (Settings).
    Notifications(QSystemTrayIcon &tray, std::function<bool()> enabled);
    ~Notifications() override;
    std::unique_ptr<Notification> open(const Content &content);
    // While the user is in Forward's slicer window (it's the active window) the card shows only
    // notifications with overWindow. The rest are kept (their lingering still runs) and show once
    // the user switches to another app or window, or closes, hides or minimizes it.
    void setWindowVisible(bool visible);

private:
    friend class Notification;
    struct Entry {
        Content content;
        // The owner let go: it lingers until its timer, or until the user closes it.
        bool released = false;
        QTimer *linger = nullptr;
        // The user closed it (the owner's onDismissed).
        std::function<void()> dismissed;
    };

    QSystemTrayIcon &tray;
    std::function<bool()> enabled;
    NotificationOverlay overlay;
    // By ID, which counts up, so this is the card's order: first opened on top.
    std::map<quint64, Entry> entries;
    quint64 nextId = 1;
    bool windowVisible = false;

    static bool showsAsSystemNotification(Reason reason);
    void update(quint64 id, const Content &content);
    void release(quint64 id, int lingerMs);
    void dismiss(quint64 id);
    void remove(quint64 id);
    void announce(const Content &content);
    void refresh();
};

// One notification, held by the part of Forward it speaks for (see Notifications). Destroying
// the handle releases it at once.
class Notification {
public:
    ~Notification();
    Notification(const Notification &) = delete;
    Notification &operator=(const Notification &) = delete;
    // Changes the notification in place: ignored after the user closed it or the handle released it.
    void update(const Notifications::Content &content);
    // Ends the subscription: the notification goes away after lingerMs, at once for 0, or stays
    // until the user closes it for -1. The handle shows nothing afterwards.
    void release(int lingerMs = 0);
    // Still showing and still this handle's: neither closed by the user nor released.
    bool active() const;
    // Runs when the user closes the notification with its ×, after it's gone.
    void onDismissed(std::function<void()> handler);

private:
    friend class Notifications;
    Notification(Notifications *owner, quint64 id) : owner(owner), id(id) {}
    QPointer<Notifications> owner;
    // 0 for a handle that shows nothing.
    quint64 id;
};
