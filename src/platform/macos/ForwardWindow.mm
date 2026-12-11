#include "platform/ForwardWindow.h"
#include "app/LocalAddress.h"

#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>

// Forward's pages are dark; the title bar matches their background.
static NSColor *pageBackground() { return [NSColor colorWithSRGBRed:0x0a / 255.0 green:0x0e / 255.0 blue:0x11 / 255.0 alpha:1]; }

@interface ForwardWindowController : NSObject <NSWindowDelegate, WKNavigationDelegate, WKUIDelegate>
- (void)show:(NSURL *)url;
- (bool)bringForward;
- (void)close;
@end

@implementation ForwardWindowController {
    NSWindow *_window;
    WKWebView *_webView;
}

- (void)createWindow
{
    auto *configuration = [[WKWebViewConfiguration alloc] init];
    configuration.websiteDataStore = [WKWebsiteDataStore defaultDataStore];
    _webView = [[WKWebView alloc] initWithFrame:NSZeroRect configuration:configuration];
    _webView.navigationDelegate = self;
    _webView.UIDelegate = self;
#ifdef FORWARD_WEB_INSPECTOR
    // Safari's Develop menu can attach, and right-click offers Inspect Element.
    if (@available(macOS 13.3, *)) _webView.inspectable = YES;
    [_webView.configuration.preferences setValue:@YES forKey:@"developerExtrasEnabled"];
#endif
    [_webView setValue:@NO forKey:@"drawsBackground"];

    _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 560, 800)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
        backing:NSBackingStoreBuffered defer:NO];
    _window.title = @"Mirdain Forward";
    _window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    _window.titlebarAppearsTransparent = YES;
    _window.backgroundColor = pageBackground();
    _window.releasedWhenClosed = NO;
    _window.contentMinSize = NSMakeSize(460, 560);
    _window.contentView = _webView;
    _window.delegate = self;
    [_window center];
}

- (void)show:(NSURL *)url
{
    if (!_window) [self createWindow];
    // Only the fragment differs for another route of the page showing: the page follows hashchange.
    if (![_webView.URL isEqual:url]) [_webView loadRequest:[NSURLRequest requestWithURL:url]];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

- (bool)bringForward
{
    if (!_window.visible) return false;
    [_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    return true;
}

- (void)close { [_window close]; }

- (void)windowWillClose:(NSNotification *)notification
{
    // Forward keeps running in the menu bar; it leaves the Dock once no window of its own shows.
    for (NSWindow *window in NSApp.windows)
        if (window != _window && window.visible && (window.styleMask & NSWindowStyleMaskTitled)) return;
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
}

- (void)webView:(WKWebView *)webView decidePolicyForNavigationAction:(WKNavigationAction *)action
    decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler
{
    NSURL *url = action.request.URL;
    const bool web = [url.scheme isEqualToString:@"http"] || [url.scheme isEqualToString:@"https"];
    if (!action.targetFrame.isMainFrame || !web || isForwardPage(QUrl::fromNSURL(url))) {
        decisionHandler(WKNavigationActionPolicyAllow);
        return;
    }
    decisionHandler(WKNavigationActionPolicyCancel);
    [[NSWorkspace sharedWorkspace] openURL:url];
}

// WebKit can end the page's process while the Mac sleeps or Forward sits in the background; the
// web view draws no background, so the window then shows black until the page loads again.
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView
{
    [webView reload];
}

// target=_blank and window.open open in the default browser.
- (WKWebView *)webView:(WKWebView *)webView createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
    forNavigationAction:(WKNavigationAction *)action windowFeatures:(WKWindowFeatures *)features
{
    if (action.request.URL) [[NSWorkspace sharedWorkspace] openURL:action.request.URL];
    return nil;
}


@end

struct ForwardWindow::Impl {
    ForwardWindowController *controller = [[ForwardWindowController alloc] init];
};

ForwardWindow::ForwardWindow() : impl(new Impl) {}
ForwardWindow::~ForwardWindow() = default;
void ForwardWindow::show(const QUrl &page) { [impl->controller show:page.toNSURL()]; }
bool ForwardWindow::bringForward() { return [impl->controller bringForward]; }
void ForwardWindow::close() { [impl->controller close]; }
