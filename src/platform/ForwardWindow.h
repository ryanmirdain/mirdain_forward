#pragma once

#include <QUrl>

#include <memory>

// Forward's own pages (setup, Preferences, Organization; see SetupServer) in a small window of
// their own with a standard title bar, apart from the slicer window. Only Forward's pages stay in
// it: other links open in the default browser. The pages need no bridge: they call Forward over HTTP.
// The generic build opens the pages in a browser instead.
class ForwardWindow {
public:
    ForwardWindow();
    ~ForwardWindow();
    // Shows the window with page, one of Forward's own pages, creating it if needed. A page that
    // differs only in its fragment changes the route of the page already showing.
    void show(const QUrl &page);
    // Brings the window forward with the page it shows, if it is open; false if it isn't.
    bool bringForward();
    // Closes the window, as when setup hands over to the slicer.
    void close();

    struct Impl;

private:
    std::unique_ptr<Impl> impl;
};
