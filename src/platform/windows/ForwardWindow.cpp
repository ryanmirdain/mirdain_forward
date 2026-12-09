#include "platform/ForwardWindow.h"
#include "app/LocalAddress.h"

#include <QCloseEvent>
#include <QDesktopServices>
#include <QDir>
#include <QEvent>
#include <QStandardPaths>
#include <QWidget>

#include <WebView2.h>
#include <wrl.h>

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {

QString takeString(LPWSTR value)
{
    const auto result = QString::fromWCharArray(value);
    CoTaskMemFree(value);
    return result;
}

std::wstring wide(const QString &value) { return value.toStdWString(); }

// A Qt window with the standard caption whose native HWND hosts the WebView2 controller.
class Host : public QWidget {
public:
    ComPtr<ICoreWebView2Controller> controller;

    void fit()
    {
        if (!controller) return;
        RECT bounds;
        GetClientRect(reinterpret_cast<HWND>(winId()), &bounds);
        controller->put_Bounds(bounds);
    }

protected:
    // Closing a top-level Qt window destroys its native window, and the WebView2 controller with
    // it, so closing only hides it.
    void closeEvent(QCloseEvent *event) override
    {
        event->ignore();
        hide();
    }

    bool event(QEvent *event) override
    {
        const auto handled = QWidget::event(event);
        if (event->type() == QEvent::Resize || event->type() == QEvent::Show) fit();
        return handled;
    }
};

}

struct ForwardWindow::Impl {
    Host window;
    ComPtr<ICoreWebView2> webview;
    bool started = false;
    // The page to show once WebView2 is ready, and the latest one shown.
    QUrl current;

    void start();
    void configure();
};

void ForwardWindow::Impl::start()
{
    started = true;
    window.setWindowTitle("Mirdain Forward");
    window.setMinimumSize(460, 560);
    window.resize(560, 800);
    // The slicer window's WebView2 folder, so both share one browser process and its storage.
    const auto folder = wide(QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)).filePath("WebView2"));
    CreateCoreWebView2EnvironmentWithOptions(nullptr, folder.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this](HRESULT result, ICoreWebView2Environment *environment) -> HRESULT {
                if (FAILED(result)) {
                    // The WebView2 Runtime is missing; the browser still reaches Forward over HTTP.
                    window.hide();
                    started = false;
                    QDesktopServices::openUrl(current);
                    return S_OK;
                }
                return environment->CreateCoreWebView2Controller(reinterpret_cast<HWND>(window.winId()),
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [this](HRESULT result, ICoreWebView2Controller *controller) -> HRESULT {
                            if (FAILED(result)) return result;
                            window.controller = controller;
                            controller->get_CoreWebView2(&webview);
                            window.fit();
                            configure();
                            return webview->Navigate(wide(current.toString(QUrl::FullyEncoded)).c_str());
                        }).Get());
            }).Get());
}

void ForwardWindow::Impl::configure()
{
    EventRegistrationToken token;
    // Main-frame navigations away from Forward's pages open in the default browser.
    webview->add_NavigationStarting(Callback<ICoreWebView2NavigationStartingEventHandler>(
        [](ICoreWebView2 *, ICoreWebView2NavigationStartingEventArgs *args) -> HRESULT {
            LPWSTR uri;
            args->get_Uri(&uri);
            const QUrl target(takeString(uri));
            if ((target.scheme() == "http" || target.scheme() == "https") && !isForwardPage(target)) {
                args->put_Cancel(TRUE);
                QDesktopServices::openUrl(target);
            }
            return S_OK;
        }).Get(), &token);

    // target=_blank and window.open open in the default browser.
    webview->add_NewWindowRequested(Callback<ICoreWebView2NewWindowRequestedEventHandler>(
        [](ICoreWebView2 *, ICoreWebView2NewWindowRequestedEventArgs *args) -> HRESULT {
            LPWSTR uri;
            args->get_Uri(&uri);
            args->put_Handled(TRUE);
            QDesktopServices::openUrl(QUrl(takeString(uri)));
            return S_OK;
        }).Get(), &token);

}

ForwardWindow::ForwardWindow() : impl(new Impl) {}
ForwardWindow::~ForwardWindow() = default;

void ForwardWindow::show(const QUrl &page)
{
    // Only the fragment differs for another route of the page showing: the page follows hashchange.
    if (page != impl->current) {
        impl->current = page;
        if (impl->webview) impl->webview->Navigate(wide(page.toString(QUrl::FullyEncoded)).c_str());
    }
    if (!impl->started) impl->start();
    impl->window.show();
    impl->window.raise();
    impl->window.activateWindow();
}

bool ForwardWindow::bringForward()
{
    if (!impl->window.isVisible()) return false;
    if (impl->window.isMinimized()) impl->window.showNormal();
    impl->window.raise();
    impl->window.activateWindow();
    return true;
}

void ForwardWindow::close() { impl->window.hide(); }
