#pragma once

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QStringList>
#include <QTimer>

#include <map>

// Mirdain Forward Link's live terminal display, when it runs on its own in a terminal: the code
// to approve while it links the computer, then a board of its printers, the prints they run, and
// its latest log lines. It redraws one block in place at the bottom of the terminal; everything
// Link logs (qInfo and up) shows in that block instead of scrolling. Without a terminal, or with
// --plain or NO_COLOR, Link logs plain lines as before and this class isn't used.
class LinkConsole : public QObject {
public:
    // Whether stdout is a terminal that can show it, which also turns on its escape codes on Windows.
    static bool available();
    LinkConsole(const QString &apiUrl);
    ~LinkConsole() override;

    // LinkSignIn's /device-codes answer: the code to approve.
    void showCode(const QJsonObject &code);
    void linked(const QString &computer, int organization);
    // LinkStatus.h's printers list and listing error, as LinkService reports them.
    void setPrinters(const QJsonArray &printers, const QString &error);
    // LinkStatus.h's task line.
    void task(const QJsonObject &event);

private:
    struct Log { QDateTime at; QtMsgType type; QString text; };
    struct Task { QString printer; QString name; QString stage; QString message; double progress; QDateTime at; };

    QString apiHost;
    QString computer;
    int organization = 0;
    QJsonObject code;
    QDateTime codeExpires;
    QJsonArray printers;
    QString listError;
    // By task ID; finished ones linger a while.
    std::map<QString, Task> tasks;
    QList<Log> logs;
    QTimer tick;
    QTimer pending;
    int frame = 0;
    // Lines the last render drew, to move back over.
    int drawn = 0;

    static void handleMessage(QtMsgType type, const QMessageLogContext &context, const QString &text);
    void log(QtMsgType type, const QString &text);
    void schedule();
    void render();
    // The block's lines, cut to width; animating says whether a spinner shows.
    QStringList lines(int width, bool &animating) const;
};
