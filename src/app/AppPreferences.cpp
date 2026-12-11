#include "app/AppPreferences.h"
#include "app/AppConfig.h"
#include "platform/AppUpdater.h"

AppPreferences::AppPreferences(AppConfig &config, AppUpdater &updater)
    : config(config), updater(updater)
{
}

bool AppPreferences::notificationsEnabled() const
{
    return config.section("preferences").value("notifications_enabled").toBool(true);
}

bool AppPreferences::quitOnWindowClose() const
{
    return config.section("preferences").value("quit_on_window_close").toBool();
}

bool AppPreferences::linkEnabled() const
{
    return config.section("preferences").value("run_link").toBool(true);
}

bool AppPreferences::linkPowerSaving() const
{
    return config.section("preferences").value("link_power_saving").toBool();
}

QJsonObject AppPreferences::toJson() const
{
    const auto preferences = config.section("preferences");
    const auto status = startup.status();
    return {{"saved", preferences.contains("launch_at_sign_in")},
        {"launchAtSignIn", status == StartupRegistration::Status::Enabled || status == StartupRegistration::Status::RequiresApproval},
        {"launchSupported", status != StartupRegistration::Status::Unsupported},
        {"launchNeedsApproval", status == StartupRegistration::Status::RequiresApproval},
        {"notifications", notificationsEnabled()},
        // The native updater stores this setting itself.
        {"updates", updater.automaticChecksEnabled()}, {"updatesAvailable", updater.available()},
        {"quitOnClose", quitOnWindowClose()}, {"runLink", linkEnabled()}, {"powerSaving", linkPowerSaving()}};
}

void AppPreferences::save(bool launchAtSignIn, bool notify, bool updates, bool quitOnClose, bool runLink, bool powerSaving)
{
    const auto status = startup.status();
    const bool registered = status == StartupRegistration::Status::Enabled || status == StartupRegistration::Status::RequiresApproval;
    if (status != StartupRegistration::Status::Unsupported && launchAtSignIn != registered) startup.setEnabled(launchAtSignIn);
    auto preferences = config.section("preferences");
    preferences.insert("launch_at_sign_in", launchAtSignIn);
    preferences.insert("notifications_enabled", notify);
    preferences.insert("quit_on_window_close", quitOnClose);
    const auto linkWas = linkEnabled();
    preferences.insert("run_link", runLink);
    const auto savingWas = linkPowerSaving();
    preferences.insert("link_power_saving", powerSaving);
    config.setSection("preferences", preferences);
    if (runLink != linkWas && linkChanged) linkChanged();
    if (powerSaving != savingWas && powerSavingChanged) powerSavingChanged();
    if (updater.available()) updater.setAutomaticChecksEnabled(updates);
}
