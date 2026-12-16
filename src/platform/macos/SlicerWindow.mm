#include "platform/SlicerWindow.h"
#include "app/MirdainDialog.h"

#include <QJsonDocument>

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <WebKit/WebKit.h>

@class SlicerController;

struct SlicerWindow::Impl {
    SlicerWindow *owner;
    QUrl url;
    Handler handler;
    SlicerController *controller = nil;
};

static void openExternally(NSURL *url)
{
    if (url) [[NSWorkspace sharedWorkspace] openURL:url];
}

@interface SlicerController : NSObject <NSWindowDelegate, WKNavigationDelegate, WKUIDelegate,
    WKDownloadDelegate, WKScriptMessageHandlerWithReply>
@end

// The slicer's header is this tall; the traffic lights are centered in it.
static constexpr CGFloat HeaderHeight = 51;

// The slicer's dark page background (--ink), shown before the page paints.
static NSColor *pageBackground() { return [NSColor colorWithSRGBRed:0x01 / 255.0 green:0x03 / 255.0 blue:0x05 / 255.0 alpha:1]; }

@implementation SlicerController {
    SlicerWindow::Impl *_impl;
    NSWindow *_window;
    WKWebView *_webView;
    NSURL *_requestedURL;
    NSMenu *_previousMenu;
    NSMenu *_editMenu;
    NSEvent *_mouseDown;
    id _mouseMonitor;
    NSMutableArray<NSURL *> *_openedFiles;
    // Drops on Forward's drop panel, for the page to send to Gwaith: each has urls and the
    // printer they were dropped on, as the JSON argument of mirdainForwardOpen.
    NSMutableArray<NSDictionary *> *_gwaithDrops;
    // The queue that answers the picker opened by mirdainForwardOpen, while it runs.
    NSMutableArray<NSURL *> *_answering;
    // Which menu bar items the page has enabled, reported with the menuBar bridge method.
    bool _fileMenuEnabled;
    bool _libraryAvailable;
    bool _closeAvailable;
    bool _reportBugAvailable;
    // The window's frame before full screen, which leaving full screen zooms back to.
    NSRect _windowedFrame;
    // The latest main-frame load failed (offline at login, after sleep): it retries with backoff,
    // and showing the window retries at once. _failures counts failures since the last success.
    bool _loadFailed;
    NSUInteger _failures;
    // The page's web view tabs: native web views over the slicer, by the page's id for each.
    NSMutableDictionary<NSString *, WKWebView *> *_embeds;
    // Downloads started in web view tabs, and the temporary file each model among them saves to,
    // which then opens in a new slicer session.
    NSHashTable<WKDownload *> *_embedDownloads;
    NSMapTable<WKDownload *, NSURL *> *_modelDownloads;
}

- (instancetype)initWithImpl:(SlicerWindow::Impl *)impl
{
    self = [super init];
    _impl = impl;
    _openedFiles = [NSMutableArray array];
    _gwaithDrops = [NSMutableArray array];
    _embeds = [NSMutableDictionary dictionary];
    _embedDownloads = [NSHashTable hashTableWithOptions:NSPointerFunctionsStrongMemory];
    _modelDownloads = [NSMapTable strongToStrongObjectsMapTable];
    // Hide Mirdain Slicer (Command-H) hides the window with the app.
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(appHiddenChanged:)
        name:NSApplicationDidHideNotification object:NSApp];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(appHiddenChanged:)
        name:NSApplicationDidUnhideNotification object:NSApp];
    return self;
}

// The key window is the one the user works in; it resigns key when Forward isn't the active app.
- (bool)shown
{
    return _window.isVisible && !_window.isMiniaturized && !NSApp.hidden;
}

- (bool)visible
{
    return _window.isVisible && !_window.isMiniaturized && !NSApp.hidden && _window.isKeyWindow;
}

- (void)visibilityChanged
{
    if (_impl->owner->visibilityChanged) _impl->owner->visibilityChanged();
}

- (void)appHiddenChanged:(NSNotification *)notification { [self visibilityChanged]; }

- (bool)allows:(NSURL *)url
{
    return url && isWindowPage(_impl->url, QUrl::fromNSURL(url));
}

- (bool)showingSlicer
{
    // The latest main-frame navigation; the web view's own URL lags behind one that just started.
    return _requestedURL && isSlicerHost(_impl->url, QString::fromNSString(_requestedURL.host));
}

- (void)show
{
    if (!_window) [self createWindow:_impl->url.toNSURL()];
    else if (_loadFailed) [self load:_requestedURL];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    [self visibilityChanged];
}

- (void)showURL:(NSURL *)url
{
    if (_window) [self load:url];
    else [self createWindow:url];
    [self show];
}

- (void)createWindow:(NSURL *)url
{
    auto *configuration = [[WKWebViewConfiguration alloc] init];
    configuration.websiteDataStore = [WKWebsiteDataStore defaultDataStore];
    [configuration.userContentController addScriptMessageHandlerWithReply:self
        contentWorld:[WKContentWorld pageWorld] name:@"mirdainForward"];
    // Marks the page as Forward's slicer window; the slicer checks it before using the bridge
    // and insets its header's left side for the traffic lights. version: Forward's, which older
    // Forwards don't set.
    [configuration.userContentController addUserScript:[[WKUserScript alloc]
        initWithSource:@"window.mirdainForward = { titleBar: 'left', version: '" FORWARD_APP_VERSION "' }"
        injectionTime:WKUserScriptInjectionTimeAtDocumentStart forMainFrameOnly:YES]];

    _webView = [[WKWebView alloc] initWithFrame:NSZeroRect configuration:configuration];
    _webView.navigationDelegate = self;
    _webView.UIDelegate = self;
    _webView.allowsBackForwardNavigationGestures = YES;
    // Without this, the window shows white until the page paints, or for good if its load fails.
    [_webView setValue:@NO forKey:@"drawsBackground"];
#ifdef FORWARD_WEB_INSPECTOR
    // Safari's Develop menu can attach, and right-click offers Inspect Element.
    if (@available(macOS 13.3, *)) _webView.inspectable = YES;
    [_webView.configuration.preferences setValue:@YES forKey:@"developerExtrasEnabled"];
#endif

    const auto screen = NSScreen.mainScreen.visibleFrame;
    const auto size = NSMakeSize(MIN(1440, screen.size.width * 0.9), MIN(900, screen.size.height * 0.9));
    _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, size.width, size.height)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable
            | NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView
        backing:NSBackingStoreBuffered defer:NO];
    _window.title = @"Mirdain Slicer";
    // The page's header is the title bar: the webview fills the window under the traffic lights.
    _window.titlebarAppearsTransparent = YES;
    _window.titleVisibility = NSWindowTitleHidden;
    _window.releasedWhenClosed = NO;
    _window.backgroundColor = pageBackground();
    _window.contentMinSize = NSMakeSize(800, 560);
    _window.contentView = _webView;
    _window.delegate = self;
    [_window center];
    [self positionTrafficLights];
    _requestedURL = url;
    [_webView loadRequest:[NSURLRequest requestWithURL:url]];

    // The page asks to drag from its header after a mouse down, so keep the event to drag with.
    __weak NSWindow *window = _window;
    __weak SlicerController *weakSelf = self;
    _mouseMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDown handler:^NSEvent *(NSEvent *event) {
        SlicerController *controller = weakSelf;
        if (controller && event.window == window) controller->_mouseDown = event;
        return event;
    }];
}

// AppKit lays the title bar out at its standard height, so grow it to the header's height
// and center the buttons in it whenever the window lays out again.
- (void)positionTrafficLights
{
    NSButton *close = [_window standardWindowButton:NSWindowCloseButton];
    NSView *titlebar = close.superview.superview;
    if (!titlebar || _window.styleMask & NSWindowStyleMaskFullScreen) return;
    auto frame = titlebar.frame;
    frame.size.height = HeaderHeight;
    frame.origin.y = _window.frame.size.height - HeaderHeight;
    titlebar.frame = frame;
    CGFloat x = 18;
    for (auto type : {NSWindowCloseButton, NSWindowMiniaturizeButton, NSWindowZoomButton}) {
        NSButton *button = [_window standardWindowButton:type];
        [button setFrameOrigin:NSMakePoint(x, (HeaderHeight - button.frame.size.height) / 2)];
        x += 20;
    }
}

- (void)windowDidResize:(NSNotification *)notification { [self positionTrafficLights]; }

- (void)setFullScreen:(bool)fullScreen
{
    // Full screen hides the traffic lights, so the header no longer needs its inset.
    [_webView evaluateJavaScript:fullScreen ? @"document.documentElement.dataset.forwardFullScreen = ''"
                                            : @"delete document.documentElement.dataset.forwardFullScreen"
        completionHandler:nil];
}

- (void)windowWillEnterFullScreen:(NSNotification *)notification { [self setFullScreen:true]; }

// MARK: Full-screen zoom

// The slicer window zooms into and out of full screen itself, so it animates even where the
// system's own transition doesn't.
static constexpr NSTimeInterval ZoomDuration = 0.4;

- (NSArray<NSWindow *> *)customWindowsToEnterFullScreenForWindow:(NSWindow *)window { return @[window]; }
- (NSArray<NSWindow *> *)customWindowsToExitFullScreenForWindow:(NSWindow *)window { return @[window]; }

- (void)window:(NSWindow *)window startCustomAnimationToEnterFullScreenWithDuration:(NSTimeInterval)duration
{
    _windowedFrame = window.frame;
    window.styleMask |= NSWindowStyleMaskFullScreen;
    const auto target = window.screen.frame;
    // The full-screen style resizes the window at once; it starts from where it was.
    [window setFrame:_windowedFrame display:YES];
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext *context) {
        context.duration = ZoomDuration;
        context.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
        [window.animator setFrame:target display:YES];
    }];
}

- (void)window:(NSWindow *)window startCustomAnimationToExitFullScreenWithDuration:(NSTimeInterval)duration
{
    window.styleMask &= ~NSWindowStyleMaskFullScreen;
    const auto target = _windowedFrame;
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext *context) {
        context.duration = ZoomDuration;
        context.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
        [window.animator setFrame:target display:YES];
    }];
}

- (void)windowDidExitFullScreen:(NSNotification *)notification
{
    [self setFullScreen:false];
    [self positionTrafficLights];
}

// WebKit can end the page's process while the window is closed (Forward is in the background as
// an accessory app); the kept web view then shows white when it reopens, so load the page again.
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView
{
    if (webView != _webView) {
        [webView reload];
        return;
    }
    [self load:webView.URL ?: _requestedURL];
}

- (void)webView:(WKWebView *)webView didStartProvisionalNavigation:(WKNavigation *)navigation
{
    if (webView != _webView) return;
    [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(retryLoad) object:nil];
}

- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error
{
    [self mainFrameLoad:webView failedWith:error];
}

- (void)webView:(WKWebView *)webView didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error
{
    [self mainFrameLoad:webView failedWith:error];
}

- (void)mainFrameLoad:(WKWebView *)webView failedWith:(NSError *)error
{
    if (webView != _webView) return;
    // A newer navigation replaced this one, or the response became a download
    // (WebKitErrorFrameLoadInterruptedByPolicyChange): neither leaves the window empty.
    if (([error.domain isEqualToString:NSURLErrorDomain] && error.code == NSURLErrorCancelled)
        || ([error.domain isEqualToString:@"WebKitErrorDomain"] && error.code == 102))
        return;
    _loadFailed = true;
    const NSTimeInterval delay = MIN(30, 1 << MIN(_failures + 1, 5));
    ++_failures;
    [self performSelector:@selector(retryLoad) withObject:nil afterDelay:delay];
}

- (void)retryLoad
{
    if (_loadFailed) [self load:_requestedURL];
}

- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation
{
    if (webView != _webView) return;
    _loadFailed = false;
    _failures = 0;
    if (_window.styleMask & NSWindowStyleMaskFullScreen) [self setFullScreen:true];
}

// Queues models as opened files and has the page open a new session tab, which asks for them
// once it loads. A slicer without mirdainForwardNewSession takes them in its current tab.
- (void)openFilesInNewSession:(NSArray<NSURL *> *)urls
{
    [_openedFiles addObjectsFromArray:urls];
    [_webView evaluateJavaScript:@"window.mirdainForwardNewSession?.() || window.dispatchEvent(new Event('mirdainforwardopen'))"
        completionHandler:nil];
}

- (void)openFiles:(NSArray<NSURL *> *)urls gwaithPrinter:(NSString *)printer
{
    if (printer) [_gwaithDrops addObject:@{@"urls": [urls mutableCopy], @"printer": printer}];
    else [_openedFiles addObjectsFromArray:urls];
    _impl->owner->showSlicer();
    [_webView evaluateJavaScript:@"window.dispatchEvent(new Event('mirdainforwardopen'))" completionHandler:nil];
}

// Opening a file input's picker needs a user gesture, which script run from here carries.
// The page's mirdainForwardOpen clicks its model input and returns true; the picker request
// that click sends arrives before the script's result, and is answered with the queued files.
// Each call delivers one Gwaith drop, oldest first, or else the opened models; the page asks
// again for each mirdainforwardopen.
- (void)deliverOpenedFiles
{
    NSDictionary *drop = _gwaithDrops.firstObject;
    if (!drop && !_openedFiles.count) return;
    _answering = drop ? drop[@"urls"] : _openedFiles;
    NSString *script = drop ? [NSString stringWithFormat:@"window.mirdainForwardOpen?.('gwaith', %@) === true", drop[@"printer"]]
                            : @"window.mirdainForwardOpen?.('model') === true";
    [_webView evaluateJavaScript:script completionHandler:^(id, NSError *) {
        self->_answering = nil;
        if (drop && ![drop[@"urls"] count]) [self->_gwaithDrops removeObject:drop];
    }];
}

- (bool)evaluate:(NSString *)script
{
    if (!_webView) return false;
    [_webView evaluateJavaScript:script completionHandler:nil];
    return true;
}

- (void)dispatchEvent:(NSString *)name
{
    NSString *script = [NSString stringWithFormat:@"window.dispatchEvent(new Event('%@'))", name];
    [_webView evaluateJavaScript:script completionHandler:nil];
}

- (void)clearData:(void (^)())done
{
    [self closeEmbeds];
    if (_window.visible) [_window close];
    _loadFailed = false;
    [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(retryLoad) object:nil];
    // Off the slicer, so showSlicer loads it fresh for the next account.
    if (_webView) [self load:[NSURL URLWithString:@"about:blank"]];
    // Forward's own window shares this store.
    [WKWebsiteDataStore.defaultDataStore removeDataOfTypes:WKWebsiteDataStore.allWebsiteDataTypes
        modifiedSince:NSDate.distantPast completionHandler:done];
}

- (void)load:(NSURL *)url
{
    _requestedURL = url;
    [_webView loadRequest:[NSURLRequest requestWithURL:url]];
}

// MARK: Menu bar

// Forward is an LSUIElement app with no menu bar of its own, so this one is installed while
// the slicer window is key: the page's File menu, the standard editing shortcuts, and Help.
- (NSMenu *)editMenu
{
    if (_editMenu) return _editMenu;
    _editMenu = [[NSMenu alloc] init];
    auto *appItem = [_editMenu addItemWithTitle:@"" action:nil keyEquivalent:@""];
    auto *appMenu = [[NSMenu alloc] init];
    [appMenu addItemWithTitle:@"Hide Mirdain Slicer" action:@selector(hide:) keyEquivalent:@"h"];
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:@"Close Window" action:@selector(performClose:) keyEquivalent:@"w"];
    appItem.submenu = appMenu;

    // Mirrors the page's File menu and Report a bug button; each item runs the page's own action.
    auto *fileItem = [_editMenu addItemWithTitle:@"File" action:nil keyEquivalent:@""];
    auto *file = [[NSMenu alloc] initWithTitle:@"File"];
    [file addItemWithTitle:@"Open .mirdain" action:@selector(openArchive:) keyEquivalent:@"o"].target = self;
    [file addItemWithTitle:@"Open from library" action:@selector(openLibrary:) keyEquivalent:@""].target = self;
    [file addItemWithTitle:@"New" action:@selector(newProject:) keyEquivalent:@"n"].target = self;
    [file addItem:[NSMenuItem separatorItem]];
    [file addItemWithTitle:@"Close" action:@selector(closeTab:) keyEquivalent:@""].target = self;
    fileItem.submenu = file;

    auto *editItem = [_editMenu addItemWithTitle:@"Edit" action:nil keyEquivalent:@""];
    auto *edit = [[NSMenu alloc] initWithTitle:@"Edit"];
    [edit addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
    [[edit addItemWithTitle:@"Redo" action:@selector(redo:) keyEquivalent:@"z"]
        setKeyEquivalentModifierMask:NSEventModifierFlagCommand | NSEventModifierFlagShift];
    [edit addItem:[NSMenuItem separatorItem]];
    [edit addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [edit addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [edit addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [edit addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    editItem.submenu = edit;

    auto *helpItem = [_editMenu addItemWithTitle:@"Help" action:nil keyEquivalent:@""];
    auto *help = [[NSMenu alloc] initWithTitle:@"Help"];
    [help addItemWithTitle:@"Report a bug" action:@selector(reportBug:) keyEquivalent:@""].target = self;
    helpItem.submenu = help;
    // Gives the Help menu its standard search field.
    NSApp.helpMenu = help;
    return _editMenu;
}

- (void)runMenuAction:(NSString *)action
{
    // Script run from here carries a user gesture, so Open .mirdain can open the file picker.
    NSString *script = [NSString stringWithFormat:@"window.mirdainForwardMenu?.('%@')", action];
    [_webView evaluateJavaScript:script completionHandler:nil];
}

- (void)openArchive:(id)sender { [self runMenuAction:@"open"]; }
- (void)openLibrary:(id)sender { [self runMenuAction:@"library"]; }
- (void)newProject:(id)sender { [self runMenuAction:@"new"]; }
- (void)closeTab:(id)sender { [self runMenuAction:@"close"]; }
- (void)reportBug:(id)sender { [self runMenuAction:@"reportBug"]; }

- (BOOL)validateMenuItem:(NSMenuItem *)item
{
    if (item.action == @selector(reportBug:)) return _reportBugAvailable;
    if (item.action == @selector(openLibrary:)) return _libraryAvailable;
    if (item.action == @selector(closeTab:)) return _closeAvailable;
    if (item.action == @selector(openArchive:) || item.action == @selector(newProject:)) return _fileMenuEnabled;
    return YES;
}

- (void)windowDidBecomeKey:(NSNotification *)notification
{
    [self positionTrafficLights];
    if (NSApp.mainMenu != self.editMenu) _previousMenu = NSApp.mainMenu;
    NSApp.mainMenu = self.editMenu;
    [self visibilityChanged];
}

- (void)windowDidResignKey:(NSNotification *)notification
{
    if (NSApp.mainMenu == _editMenu) NSApp.mainMenu = _previousMenu;
    [self visibilityChanged];
}

- (void)windowWillClose:(NSNotification *)notification
{
    [self windowDidResignKey:notification];
    // Forward keeps running in the menu bar; it leaves the Dock once no window of its own shows.
    bool otherWindow = false;
    for (NSWindow *window in NSApp.windows)
        if (window != _window && window.visible && (window.styleMask & NSWindowStyleMaskTitled)) otherWindow = true;
    if (!otherWindow) [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    if (_impl->owner->closed) _impl->owner->closed();
    // The window is still visible until it finishes closing.
    __weak SlicerController *weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{ [weakSelf visibilityChanged]; });
}

- (void)windowDidMiniaturize:(NSNotification *)notification { [self visibilityChanged]; }

- (void)windowDidDeminiaturize:(NSNotification *)notification { [self visibilityChanged]; }

// MARK: Navigation

- (void)webView:(WKWebView *)webView decidePolicyForNavigationAction:(WKNavigationAction *)action
    decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler
{
    if (action.shouldPerformDownload) {
        decisionHandler(WKNavigationActionPolicyDownload);
        return;
    }
    // A web view tab browses its site freely, and downloads the model behind an Open in slicer link.
    if (webView != _webView) {
        const auto file = slicerLinkFile(QUrl::fromNSURL(action.request.URL));
        if (file.isEmpty()) {
            decisionHandler(WKNavigationActionPolicyAllow);
            return;
        }
        decisionHandler(WKNavigationActionPolicyCancel);
        [webView startDownloadUsingRequest:[NSURLRequest requestWithURL:file.toNSURL()] completionHandler:^(WKDownload *download) {
            [self->_embedDownloads addObject:download];
            download.delegate = self;
        }];
        return;
    }
    NSURL *url = action.request.URL;
    if (action.targetFrame.isMainFrame && _impl->owner->openSignInExternally(QUrl::fromNSURL(url))) {
        decisionHandler(WKNavigationActionPolicyCancel);
        return;
    }
    const bool web = [url.scheme isEqualToString:@"http"] || [url.scheme isEqualToString:@"https"];
    if (action.targetFrame.isMainFrame && web && ![self allows:url]) {
        openExternally(url);
        decisionHandler(WKNavigationActionPolicyCancel);
        return;
    }
    if (action.targetFrame.isMainFrame) {
        _requestedURL = url;
        // The page that owned the web view tabs is going away.
        [self closeEmbeds];
    }
    decisionHandler(WKNavigationActionPolicyAllow);
}

- (void)webView:(WKWebView *)webView decidePolicyForNavigationResponse:(WKNavigationResponse *)response
    decisionHandler:(void (^)(WKNavigationResponsePolicy))decisionHandler
{
    auto *http = [response.response isKindOfClass:[NSHTTPURLResponse class]] ? (NSHTTPURLResponse *)response.response : nil;
    NSString *disposition = [http valueForHTTPHeaderField:@"Content-Disposition"];
    const bool attachment = [disposition.lowercaseString hasPrefix:@"attachment"];
    // A web view tab downloads models even when it could show them, such as an STL served as text.
    const bool model = webView != _webView && isModelFile(QString::fromNSString(response.response.suggestedFilename));
    decisionHandler(attachment || model || !response.canShowMIMEType ? WKNavigationResponsePolicyDownload
                                                            : WKNavigationResponsePolicyAllow);
}

- (WKWebView *)webView:(WKWebView *)webView createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
    forNavigationAction:(WKNavigationAction *)action windowFeatures:(WKWindowFeatures *)features
{
    // window.open and target=_blank: slicer pages replace this one, everything else opens in the
    // browser. A web view tab opens them in itself.
    NSURL *url = action.request.URL;
    if (webView != _webView || [self allows:url]) [webView loadRequest:action.request];
    else openExternally(url);
    return nil;
}

// MARK: Web view tabs

// Creates the tab's web view at its url the first time, then moves it to the page's rect, in CSS
// pixels from the page's top left, and shows or hides it.
- (void)updateEmbed:(NSDictionary *)body
{
    NSString *key = [body[@"id"] description];
    WKWebView *embed = _embeds[key];
    if (!embed) {
        NSURL *url = [NSURL URLWithString:[body[@"url"] description]];
        if (![url.scheme isEqualToString:@"https"] && ![url.scheme isEqualToString:@"http"]) return;
        auto *configuration = [[WKWebViewConfiguration alloc] init];
        configuration.websiteDataStore = [WKWebsiteDataStore defaultDataStore];
        embed = [[WKWebView alloc] initWithFrame:NSZeroRect configuration:configuration];
        embed.navigationDelegate = self;
        embed.UIDelegate = self;
        embed.allowsBackForwardNavigationGestures = YES;
#ifdef FORWARD_WEB_INSPECTOR
        if (@available(macOS 13.3, *)) embed.inspectable = YES;
        [embed.configuration.preferences setValue:@YES forKey:@"developerExtrasEnabled"];
#endif
        embed.hidden = YES;
        [_webView addSubview:embed];
        _embeds[key] = embed;
        [embed loadRequest:[NSURLRequest requestWithURL:url]];
    }
    const CGFloat zoom = _webView.pageZoom;
    const CGFloat width = [body[@"width"] doubleValue] * zoom, height = [body[@"height"] doubleValue] * zoom;
    const CGFloat x = [body[@"x"] doubleValue] * zoom, top = [body[@"y"] doubleValue] * zoom;
    embed.frame = NSMakeRect(x, _webView.isFlipped ? top : _webView.bounds.size.height - top - height, width, height);
    embed.hidden = ![body[@"visible"] boolValue];
}

// Answers with a JPEG data URL of what the tab's web view shows, which the page draws in its
// place while its own menus are open; 404 while the view has nothing to show.
- (void)snapshotEmbed:(NSString *)key reply:(void (^)(id, NSString *))replyHandler
{
    WKWebView *embed = _embeds[key];
    if (!embed || embed.hidden) {
        replyHandler(@{@"status": @404, @"body": @{}}, nil);
        return;
    }
    [embed takeSnapshotWithConfiguration:nil completionHandler:^(NSImage *image, NSError *) {
        CGImageRef pixels = [image CGImageForProposedRect:nil context:nil hints:nil];
        if (!pixels) {
            replyHandler(@{@"status": @404, @"body": @{}}, nil);
            return;
        }
        NSData *jpeg = [[[NSBitmapImageRep alloc] initWithCGImage:pixels] representationUsingType:NSBitmapImageFileTypeJPEG
            properties:@{NSImageCompressionFactor: @0.7}];
        NSString *url = [@"data:image/jpeg;base64," stringByAppendingString:[jpeg base64EncodedStringWithOptions:0]];
        replyHandler(@{@"status": @200, @"body": @{@"image": url}}, nil);
    }];
}

- (void)closeEmbed:(NSString *)key
{
    [_embeds[key] removeFromSuperview];
    [_embeds removeObjectForKey:key];
}

- (void)closeEmbeds
{
    for (WKWebView *embed in _embeds.allValues) [embed removeFromSuperview];
    [_embeds removeAllObjects];
}

// MARK: Files

- (void)webView:(WKWebView *)webView runOpenPanelWithParameters:(WKOpenPanelParameters *)parameters
    initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(NSArray<NSURL *> *))completionHandler
{
    if (_answering.count && webView == _webView) {
        NSMutableArray<NSURL *> *queue = _answering;
        _answering = nil;
        NSArray<NSURL *> *files = parameters.allowsMultipleSelection ? [queue copy] : @[queue.firstObject];
        [queue removeObjectsInArray:files];
        completionHandler(files);
        return;
    }
    auto *panel = [NSOpenPanel openPanel];
    panel.allowsMultipleSelection = parameters.allowsMultipleSelection;
    panel.canChooseDirectories = parameters.allowsDirectories;
    panel.canChooseFiles = YES;
    [panel beginSheetModalForWindow:_window completionHandler:^(NSModalResponse result) {
        completionHandler(result == NSModalResponseOK ? panel.URLs : nil);
    }];
}

- (void)webView:(WKWebView *)webView navigationAction:(WKNavigationAction *)action didBecomeDownload:(WKDownload *)download
{
    if (webView != _webView) [_embedDownloads addObject:download];
    download.delegate = self;
}

- (void)webView:(WKWebView *)webView navigationResponse:(WKNavigationResponse *)response didBecomeDownload:(WKDownload *)download
{
    if (webView != _webView) [_embedDownloads addObject:download];
    download.delegate = self;
}

- (void)download:(WKDownload *)download decideDestinationUsingResponse:(NSURLResponse *)response
    suggestedFilename:(NSString *)filename completionHandler:(void (^)(NSURL *))completionHandler
{
    // A model from a web view tab saves to a temporary file, which opens in a new session.
    const bool embed = [_embedDownloads containsObject:download];
    [_embedDownloads removeObject:download];
    if (embed && isModelFile(QString::fromNSString(filename))) {
        NSURL *destination = [NSURL fileURLWithPath:modelDownloadPath(QString::fromNSString(filename)).toNSString()];
        [_modelDownloads setObject:destination forKey:download];
        completionHandler(destination);
        return;
    }
    NSURL *folder = [NSFileManager.defaultManager URLsForDirectory:NSDownloadsDirectory inDomains:NSUserDomainMask].firstObject;
    NSString *name = filename.lastPathComponent.length ? filename.lastPathComponent : @"download";
    NSURL *destination = [folder URLByAppendingPathComponent:name];
    for (int copy = 2; [NSFileManager.defaultManager fileExistsAtPath:destination.path]; ++copy) {
        NSString *extension = name.pathExtension;
        NSString *base = [NSString stringWithFormat:@"%@ %d", name.stringByDeletingPathExtension, copy];
        destination = [folder URLByAppendingPathComponent:extension.length ? [base stringByAppendingPathExtension:extension] : base];
    }
    completionHandler(destination);
}

- (void)downloadDidFinish:(WKDownload *)download
{
    NSURL *model = [_modelDownloads objectForKey:download];
    if (!model) return;
    [_modelDownloads removeObjectForKey:download];
    [self openFilesInNewSession:@[model]];
}

- (void)download:(WKDownload *)download didFailWithError:(NSError *)error resumeData:(NSData *)resumeData
{
    [_embedDownloads removeObject:download];
    [_modelDownloads removeObjectForKey:download];
    MirdainDialog::show({"Download failed", QString::fromNSString(error.localizedDescription), MirdainDialog::Kind::Warning});
}

// MARK: Bridge

- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message
    replyHandler:(void (^)(id, NSString *))replyHandler
{
    WKSecurityOrigin *origin = message.frameInfo.securityOrigin;
    QUrl page;
    page.setScheme(QString::fromNSString(origin.protocol));
    page.setHost(QString::fromNSString(origin.host));
    if (origin.port) page.setPort(int(origin.port));
    if (!isWindowPage(_impl->url, page) || ![message.body isKindOfClass:[NSDictionary class]]) {
        replyHandler(nil, @"Forward is not available to this page.");
        return;
    }
    NSDictionary *payload = message.body;
    NSString *method = [payload[@"method"] description];
    // Window controls for the page's header, which replaces the title bar.
    if ([method isEqualToString:@"startDrag"]) {
        if (_mouseDown && NSEvent.pressedMouseButtons & 1) [_window performWindowDragWithEvent:_mouseDown];
        replyHandler(@{@"status": @200, @"body": @{}}, nil);
        return;
    }
    if ([method isEqualToString:@"menuBar"]) {
        NSDictionary *body = [payload[@"body"] isKindOfClass:[NSDictionary class]] ? payload[@"body"] : @{};
        _fileMenuEnabled = [body[@"file"] boolValue];
        _libraryAvailable = [body[@"library"] boolValue];
        _closeAvailable = [body[@"close"] boolValue];
        _reportBugAvailable = [body[@"reportBug"] boolValue];
        replyHandler(@{@"status": @200, @"body": @{}}, nil);
        return;
    }
    if ([method isEqualToString:@"webView"] || [method isEqualToString:@"closeWebView"]) {
        NSDictionary *body = [payload[@"body"] isKindOfClass:[NSDictionary class]] ? payload[@"body"] : @{};
        if ([method isEqualToString:@"webView"]) [self updateEmbed:body];
        else [self closeEmbed:[body[@"id"] description]];
        replyHandler(@{@"status": @200, @"body": @{}}, nil);
        return;
    }
    if ([method isEqualToString:@"snapshotWebView"]) {
        NSDictionary *body = [payload[@"body"] isKindOfClass:[NSDictionary class]] ? payload[@"body"] : @{};
        [self snapshotEmbed:[body[@"id"] description] reply:replyHandler];
        return;
    }
    if ([method isEqualToString:@"requestOpenedFiles"]) {
        [self deliverOpenedFiles];
        replyHandler(@{@"status": @200, @"body": @{}}, nil);
        return;
    }
    // Closes the window, as from the page's caption button; Forward keeps running in the menu bar.
    if ([method isEqualToString:@"close"]) {
        [_window performClose:nil];
        replyHandler(@{@"status": @200, @"body": @{}}, nil);
        return;
    }
    if ([method isEqualToString:@"titleBarDoubleClick"]) {
        NSString *action = [NSUserDefaults.standardUserDefaults stringForKey:@"AppleActionOnDoubleClick"];
        if ([action isEqualToString:@"Minimize"]) [_window performMiniaturize:nil];
        else if (![action isEqualToString:@"None"]) [_window performZoom:nil];
        replyHandler(@{@"status": @200, @"body": @{}}, nil);
        return;
    }
    id body = payload[@"body"] ?: @{};
    NSData *json = [NSJSONSerialization dataWithJSONObject:body options:0 error:nil];
    const auto document = QJsonDocument::fromJson(QByteArray::fromNSData(json));
    auto reply = [replyHandler](int status, const QJsonObject &result) {
        NSData *data = QJsonDocument(result).toJson(QJsonDocument::Compact).toNSData();
        replyHandler(@{@"status": @(status), @"body": [NSJSONSerialization JSONObjectWithData:data options:0 error:nil]}, nil);
    };
    _impl->handler(QString::fromNSString(method), document.object(), reply);
}

@end

SlicerWindow::SlicerWindow(const QUrl &url, Handler handler) : url(url), impl(new Impl{this, url, std::move(handler)})
{
    impl->controller = [[SlicerController alloc] initWithImpl:impl.get()];
}

SlicerWindow::~SlicerWindow() = default;

void SlicerWindow::show() { [impl->controller show]; }

void SlicerWindow::showPage(const QUrl &page) { [impl->controller showURL:page.toNSURL()]; }

bool SlicerWindow::showingSlicer() const { return [impl->controller showingSlicer]; }

bool SlicerWindow::visible() const { return [impl->controller visible]; }
bool SlicerWindow::shown() const { return [impl->controller shown]; }

void SlicerWindow::setSlicerUrl(const QUrl &slicer)
{
    if (slicer == url) return;
    url = slicer;
    impl->url = slicer;
    if (showingSlicer()) load(url);
}

void SlicerWindow::accountChanged() { [impl->controller dispatchEvent:@"mirdainforwardaccount"]; }

void SlicerWindow::clearData(std::function<void()> done) { [impl->controller clearData:^{ done(); }]; }

bool SlicerWindow::evaluate(const QString &script) { return [impl->controller evaluate:script.toNSString()]; }

void SlicerWindow::load(const QUrl &target) { [impl->controller load:target.toNSURL()]; }

void SlicerWindow::openFiles(const QStringList &paths)
{
    if (paths.isEmpty()) return;
    auto *urls = [NSMutableArray<NSURL *> array];
    for (const auto &path : paths) [urls addObject:[NSURL fileURLWithPath:path.toNSString()]];
    [impl->controller openFiles:urls gwaithPrinter:nil];
}

void SlicerWindow::sendToGwaith(const QStringList &paths, const QJsonObject &printer)
{
    if (paths.isEmpty()) return;
    auto *urls = [NSMutableArray<NSURL *> array];
    for (const auto &path : paths) [urls addObject:[NSURL fileURLWithPath:path.toNSString()]];
    [impl->controller openFiles:urls gwaithPrinter:QString::fromUtf8(QJsonDocument(printer).toJson(QJsonDocument::Compact)).toNSString()];
}
