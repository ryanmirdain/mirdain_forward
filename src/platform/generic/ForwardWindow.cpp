#include "platform/ForwardWindow.h"
#include "platform/SupportedBrowser.h"

// Without a webview the pages open in a browser tab, which Forward cannot close.
struct ForwardWindow::Impl {};

ForwardWindow::ForwardWindow() = default;
ForwardWindow::~ForwardWindow() = default;
void ForwardWindow::show(const QUrl &page) { openInSupportedBrowser(page); }
bool ForwardWindow::bringForward() { return false; }
void ForwardWindow::close() {}
