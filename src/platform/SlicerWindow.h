#pragma once

#include "app/LocalAddress.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonObject>
#include <QStandardPaths>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>

#include <functional>
#include <memory>

// The slicer window: the platform webview showing the web slicer and exposing Forward's send/usb
// handlers to it. Forward's own pages show in ForwardWindow. The generic build opens the slicer
// in a browser instead.
class SlicerWindow {
public:
    using Reply = std::function<void(int status, const QJsonObject &body)>;
    using Handler = std::function<void(const QString &method, const QJsonObject &body, const Reply &reply)>;

    SlicerWindow(const QUrl &url, Handler handler);
    ~SlicerWindow();
    // Brings the window forward with whatever page it shows, creating it with the slicer.
    void show();
    // Shows the window with the slicer, loading it when another page is showing.
    void showSlicer();
    // Shows the window with url, a slicer page.
    void showPage(const QUrl &url);
    // Changes the slicer page, such as for another organization, and reloads the slicer if it
    // is showing.
    void setSlicerUrl(const QUrl &url);
    // Opens a slicing session and its Gwaith chat in a new slicer tab: through the page's
    // window.mirdainForwardOpenSession while the slicer shows, else by loading the slicer with
    // them in its URL (?session=, &conversation=).
    void openSession(const QString &sessionId, const QString &conversationId, qint64 organization);
    // Opens the slicer's Add Printer tab: through the page's window.mirdainForwardAddPrinter while
    // the slicer shows, else by loading the slicer with ?add_printer=1.
    void addPrinter();
    // Queues models opened from Finder or Explorer, shows the window, and dispatches
    // mirdainforwardopen in the page. The page calls the requestOpenedFiles bridge method once
    // it can import them and receives disk-backed Files: on macOS through its model file input,
    // whose picker Forward answers with the queued files; on Windows as posted file handles.
    void openFiles(const QStringList &paths);
    // Like openFiles, but the page attaches the models to a new Gwaith conversation that slices
    // them and prints them on printer ({id, name}; both empty when no printer was chosen), and
    // imports them normally when Gwaith is unreachable. On macOS the page receives them through
    // its window.mirdainForwardOpen('gwaith', printer). Windows and the generic build open them
    // normally for now.
    void sendToGwaith(const QStringList &paths, const QJsonObject &printer);

    // Sign-in leaves the window for the default browser, where password managers work.
    // Returns true when url is the Cognito sign-in page, which then opens in the browser.
    bool openSignInExternally(const QUrl &url);
    // Cognito redirects that browser to Forward's /callback; this reloads the slicer with its
    // query so the page finishes the sign-in.
    void completeSignIn(const QUrlQuery &callback);
    // Tells the page that Forward signed in or out (mirdainforwardaccount), so the slicer
    // reloads its session from Forward.
    void accountChanged();
    // After signing out: hides the window, unloads the page and clears its website data (storage,
    // cookies, caches), then calls done. The generic build keeps no data.
    void clearData(std::function<void()> done);
    // Called when the user closes the window (its close button, the page's caption button, or
    // Close Window). Forward keeps running unless this quits it. The generic build has no window.
    std::function<void()> closed;
    // Whether the user is in the window: shown, not minimized (nor, on macOS, hidden with the
    // app), and the active window, so not merely open behind another app. The generic build has
    // no window, so never.
    bool visible() const;
    // Whether the window is open and not minimized (nor, on macOS, hidden with the app), even
    // behind other windows. The generic build has no window, so never.
    bool shown() const;
    // Called after the window is shown, closed, minimized, restored, activated or deactivated,
    // so visible() or shown() may differ.
    std::function<void()> visibilityChanged;

    struct Impl;

private:
    void load(const QUrl &url);
    bool showingSlicer() const;
    // Runs script in the page; false where the platform has no page to run it in.
    bool evaluate(const QString &script);

    QUrl url;
    std::unique_ptr<Impl> impl;
};

// Hosts that stay inside the slicer window; other links, the Mirdain website included, open in the
// default browser. The auth host stays for sign-out, which passes through it back to the slicer.
inline bool isSlicerHost(const QUrl &slicer, const QString &host)
{
    return host == slicer.host() || host == "slicer.mirdainsystems.com" || host == "auth.mirdainsystems.com";
}

// Pages that stay inside the window and may use its bridge: the slicer's hosts and Forward's own.
inline bool isWindowPage(const QUrl &slicer, const QUrl &url)
{
    return isSlicerHost(slicer, url.host()) || isForwardPage(url);
}

// Web view tabs import the models they download into a new slicer session; other downloads save
// to Downloads as usual.
inline bool isModelFile(const QString &name)
{
    const auto suffix = QFileInfo(name).suffix().toLower();
    return suffix == "stl" || suffix == "3mf" || suffix == "step" || suffix == "stp";
}

// A model site's Open in slicer link, such as prusaslicer://open?file=<url>: the file's URL, or
// empty for any other URL. A web view tab downloads it instead.
inline QUrl slicerLinkFile(const QUrl &url)
{
    static const QStringList schemes{"prusaslicer", "bambustudio", "orcaslicer"};
    if (!schemes.contains(url.scheme().toLower())) return {};
    const QUrl file(QUrlQuery(url).queryItemValue("file", QUrl::FullyDecoded));
    return file.scheme() == "https" || file.scheme() == "http" ? file : QUrl();
}

// Where a web view tab saves a model it downloads: a new folder in the temporary folder, so the
// file keeps its own name, which the slicer shows as the part's name.
inline QString modelDownloadPath(const QString &name)
{
    const QDir folder(QStandardPaths::writableLocation(QStandardPaths::TempLocation) + "/Mirdain Forward Downloads/"
        + QUuid::createUuid().toString(QUuid::WithoutBraces));
    folder.mkpath(".");
    return folder.filePath(QFileInfo(name).fileName());
}
