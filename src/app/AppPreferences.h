#pragma once

#include "platform/StartupRegistration.h"

#include <QJsonObject>

#include <functional>

class AppConfig;
class AppUpdater;
class QMenu;

// Launch at sign-in, notifications (all of them, on by default), automatic update checks, whether Link runs in the
// background, and whether closing the window quits Forward. Forward's preferences page sets them, first during onboarding and later
// from Preferences… in the menu.
class AppPreferences {
public:
    AppPreferences(AppConfig &config, AppUpdater &updater, QMenu &menu,
        std::function<void()> openPage);
    bool notificationsEnabled() const;
    // Off by default: Forward keeps running in the menu bar or tray so the web slicer in a
    // browser tab can still send to printers.
    bool quitOnWindowClose() const;
    // On by default: Link connects the organization's printers on this network to Mirdain.
    bool linkEnabled() const;
    // Runs after a save turns Link on or off.
    std::function<void()> linkChanged;
    // For the page: {saved, launchAtSignIn, launchSupported, launchNeedsApproval, notifications,
    // updates, updatesAvailable, quitOnClose, runLink}.
    QJsonObject toJson() const;
    void save(bool launchAtSignIn, bool notifications, bool updates, bool quitOnClose, bool runLink);
    void openStartupSettings() const { startup.openSettings(); }

private:
    AppConfig &config;
    AppUpdater &updater;
    StartupRegistration startup;
};
