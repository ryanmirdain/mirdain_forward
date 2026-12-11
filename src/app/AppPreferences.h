#pragma once

#include "platform/StartupRegistration.h"

#include <QJsonObject>

#include <functional>

class AppConfig;
class AppUpdater;

// Launch at sign-in, notifications (all of them, on by default), automatic update checks, whether Link runs in the
// background, and whether closing the window quits Forward. Onboarding sets them first; later the web slicer's Settings tab
// sets them from Forward's window, through the bridge's preferences and savePreferences methods.
class AppPreferences {
public:
    AppPreferences(AppConfig &config, AppUpdater &updater);
    bool notificationsEnabled() const;
    // Off by default: Forward keeps running in the menu bar or tray so the web slicer in a
    // browser tab can still send to printers.
    bool quitOnWindowClose() const;
    // On by default: Link connects the organization's printers on this network to Mirdain.
    bool linkEnabled() const;
    // Off by default: Link runs only while Forward's window is open, and stops about 30 minutes
    // after it is closed or minimized.
    bool linkPowerSaving() const;
    // Runs after a save turns Link on or off.
    std::function<void()> linkChanged;
    // Runs after a save turns power saving on or off.
    std::function<void()> powerSavingChanged;
    // For the pages: {saved, launchAtSignIn, launchSupported, launchNeedsApproval, notifications,
    // updates, updatesAvailable, quitOnClose, runLink, powerSaving}.
    QJsonObject toJson() const;
    void save(bool launchAtSignIn, bool notifications, bool updates, bool quitOnClose, bool runLink, bool powerSaving);
    void openStartupSettings() const { startup.openSettings(); }

private:
    AppConfig &config;
    AppUpdater &updater;
    StartupRegistration startup;
};
