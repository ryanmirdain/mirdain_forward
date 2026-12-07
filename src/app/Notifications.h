#pragma once

#include "platform/NotificationOverlay.h"

#include <QObject>
#include <QString>

#include <functional>
#include <map>
#include <vector>

class QSystemTrayIcon;
class QTimer;

// Forward's notifications. On macOS and Windows they appear in Forward's card by the tray icon,
// with their rich parts: an indicator (spinner, progress bar, check, warning), updates in place,
// clicks, and dismissal. On Linux they are the system's tray notifications, title and body only,
// and only for the reasons worth interrupting for there (see showsAsSystemNotification).
class Notifications : public QObject {
public:
    // Why a notification is shown, which decides whether Linux's system notifications show it.
    enum class Reason {
        PlateProgress,      // a plate is downloading or transferring
        PlateSent,          // the printer accepted the print request
        PlateSavedToUsb,
        PlateFailed,
        GwaithProgress,     // Gwaith is slicing in the background
        GwaithDone,
        GwaithNeedsUser,    // Gwaith finished, but the user must act to send the plate
        GwaithFailed,
        TrayHint,           // where Forward keeps running after setup (Windows)
    };
    using Indicator = NotificationOverlay::Indicator;

    struct Notification {
        // Posting the same ID again updates that notification in place.
        QString id;
        Reason reason;
        QString title;
        QString body;
        Indicator indicator = Indicator::None;
        // 0 to 1, for Indicator::Progress.
        double progress = 0;
        // Milliseconds until it dismisses itself, or -1 to stay until dismissed.
        int timeout = -1;
        // Clicking it (macOS and Windows); without one, it isn't clickable.
        std::function<void()> activated;
        // Its × or its timeout (macOS and Windows); not called by remove.
        std::function<void()> dismissed;
    };

    explicit Notifications(QSystemTrayIcon &tray);
    ~Notifications() override;
    void post(const Notification &notification);
    // Takes a notification away without calling its dismissed handler.
    void remove(const QString &id);
    // While Forward's window is visible the card stays hidden. Its notifications are kept (their
    // timeouts still run) and show once the window is closed, hidden or minimized.
    void setWindowVisible(bool visible);

private:
    QSystemTrayIcon &tray;
    NotificationOverlay overlay;
    // In the order first posted, which is the card's order.
    std::vector<Notification> shown;
    std::map<QString, QTimer *> timers;
    bool windowVisible = false;

    static bool showsAsSystemNotification(Reason reason);
    void dismiss(const QString &id);
    void refresh();
};
