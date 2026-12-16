#include "link/LinkConsole.h"
#include "link/LinkStatus.h"

#include <QThread>
#include <QUrl>

#include <algorithm>
#include <cstdio>

#ifdef Q_OS_WIN
#include <io.h>
// Keeps windows.h from defining min and max macros, which break std::min and std::max.
#define NOMINMAX
#include <windows.h>
#else
#include <sys/ioctl.h>
#include <unistd.h>
#endif

// Redraws this often while something animates (a spinner), else once a second for countdowns.
static constexpr int animateMs = 120;
static constexpr int idleMs = 1000;
// Finished prints stay on the board this long.
static constexpr int finishedTaskSecs = 60;
static constexpr int logLines = 6;
// A scrolling segment waits this many frames at each end of its text.
static constexpr int scrollPauseFrames = 16;
// Narrower than this, a segment that doesn't fit is cut instead: too little shows to read it scroll.
static constexpr int minimumScrollWidth = 12;
static const QStringList spinner = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

// Styles, as SGR parameters.
namespace Style {
const char *const Plain = "";
const char *const Bold = "1";
const char *const Dim = "2";
const char *const Accent = "1;96";
const char *const Green = "92";
const char *const Yellow = "93";
const char *const Red = "91";
const char *const Cyan = "96";
}

namespace {
struct Span {
    QString text;
    const char *style = Style::Plain;
    // Made a terminal hyperlink (OSC 8) where the terminal supports it.
    QString link = {};
    // Too long for the line, it scrolls through its text instead of being cut.
    bool scroll = false;
};
using Line = QList<Span>;

// The line with its styles, cut to width visible characters. A scrolling span that doesn't fit
// shows a window onto its text instead, a character further each frame, pausing at both ends;
// scrolled is set when one does.
QString draw(const Line &line, int width, int frame, bool &scrolled)
{
    QString out;
    int left = width;
    for (const auto &span : line) {
        if (left <= 0) break;
        auto text = span.text;
        if (text.size() > left && span.scroll && left >= minimumScrollWidth) {
            const int overflow = int(text.size()) - left;
            const int at = frame % (overflow + 2 * scrollPauseFrames);
            text = text.mid(std::clamp(at - scrollPauseFrames, 0, overflow), left);
            scrolled = true;
        } else if (text.size() > left) text = text.left(std::max(left - 1, 0)) + "…";
        left -= text.size();
        if (!span.link.isEmpty()) out += "\x1b]8;;" + span.link + "\x1b\\";
        out += *span.style ? QString("\x1b[%1m%2\x1b[0m").arg(span.style, text) : text;
        if (!span.link.isEmpty()) out += "\x1b]8;;\x1b\\";
    }
    return out;
}

QString pad(const QString &text, int width)
{
    return text.size() >= width ? text.left(width) : text + QString(width - text.size(), ' ');
}

QString countdown(qint64 secs)
{
    secs = std::max<qint64>(secs, 0);
    return QString("%1:%2").arg(secs / 60).arg(secs % 60, 2, 10, QChar('0'));
}

QString bar(double progress, int width)
{
    const int filled = int(progress * width + 0.5);
    return QString(filled, QChar(0x2501)) + QString(width - filled, QChar(0x2500));
}

LinkConsole *console = nullptr;
QtMessageHandler previousHandler = nullptr;

void write(const QString &text)
{
    const auto bytes = text.toUtf8();
    std::fwrite(bytes.constData(), 1, size_t(bytes.size()), stdout);
    std::fflush(stdout);
}

void terminalSize(int &width, int &height)
{
    width = 80;
    height = 24;
#ifdef Q_OS_WIN
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) {
        width = info.srWindow.Right - info.srWindow.Left + 1;
        height = info.srWindow.Bottom - info.srWindow.Top + 1;
    }
#else
    winsize size{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0) {
        width = size.ws_col;
        height = size.ws_row;
    }
#endif
}
}

bool LinkConsole::available()
{
    if (qEnvironmentVariableIsSet("NO_COLOR")) return false;
#ifdef Q_OS_WIN
    if (!_isatty(_fileno(stdout))) return false;
    const auto out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (!GetConsoleMode(out, &mode) || !SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) return false;
    SetConsoleOutputCP(CP_UTF8);
    return true;
#else
    return isatty(STDOUT_FILENO) && qgetenv("TERM") != "dumb";
#endif
}

LinkConsole::LinkConsole(const QString &apiUrl)
{
    const QUrl url(apiUrl);
    apiHost = url.port() > 0 ? QString("%1:%2").arg(url.host()).arg(url.port()) : url.host();
    console = this;
    previousHandler = qInstallMessageHandler(handleMessage);
    connect(&tick, &QTimer::timeout, this, [this] {
        ++frame;
        // Finished prints leave the board after a while.
        const auto cutoff = QDateTime::currentDateTime().addSecs(-finishedTaskSecs);
        for (auto it = tasks.begin(); it != tasks.end();) {
            const auto &stage = it->second.stage;
            const bool finished = stage == LinkStatus::Task::Complete || stage == LinkStatus::Task::Failed
                || stage == LinkStatus::Task::Cancelled;
            it = finished && it->second.at < cutoff ? tasks.erase(it) : std::next(it);
        }
        render();
    });
    tick.start(animateMs);
    pending.setSingleShot(true);
    pending.setInterval(30);
    connect(&pending, &QTimer::timeout, this, [this] { render(); });
    write("\n");
    render();
}

LinkConsole::~LinkConsole()
{
    qInstallMessageHandler(previousHandler);
    console = nullptr;
    render();
}

void LinkConsole::handleMessage(QtMsgType type, const QMessageLogContext &context, const QString &text)
{
    if (type == QtDebugMsg || !console) return;
    // Qt also logs from its own threads (HTTP, TLS, QtConcurrent work), but the console's logs and
    // timers belong to the main thread: hand those messages to it.
    if (QThread::currentThread() != console->thread()) {
        // A fatal message aborts before the main thread could show it.
        if (type == QtFatalMsg) return previousHandler(type, context, text);
        QMetaObject::invokeMethod(console, [type, text] { console->log(type, text); }, Qt::QueuedConnection);
        return;
    }
    console->log(type, text);
}

void LinkConsole::log(QtMsgType type, const QString &text)
{
    logs.append({QDateTime::currentDateTime(), type, text.simplified()});
    while (logs.size() > logLines) logs.removeFirst();
    // Link may exit right after a critical or fatal message, before a scheduled render.
    if (type == QtCriticalMsg || type == QtFatalMsg) render();
    else schedule();
    if (type == QtFatalMsg) std::abort();
}

void LinkConsole::showCode(const QJsonObject &code)
{
    this->code = code;
    codeExpires = QDateTime::currentDateTime().addSecs(code.value("expires_in").toInt());
    schedule();
}

void LinkConsole::linked(const QString &computer, int organization)
{
    this->computer = computer;
    this->organization = organization;
    code = {};
    schedule();
}

void LinkConsole::setPrinters(const QJsonArray &printers, const QString &error)
{
    this->printers = printers;
    listError = error;
    schedule();
}

void LinkConsole::task(const QJsonObject &event)
{
    tasks[event.value("id").toString()] = {event.value("printer").toString(), event.value("name").toString(),
        event.value("stage").toString(), event.value("message").toString(), event.value("progress").toDouble(-1),
        QDateTime::currentDateTime()};
    schedule();
}

void LinkConsole::schedule()
{
    if (!pending.isActive()) pending.start();
}

void LinkConsole::render()
{
    int width, height;
    terminalSize(width, height);
    bool animating = false;
    auto next = lines(width - 1, animating);
    // The tick slows down while nothing animates.
    const int interval = animating ? animateMs : idleMs;
    if (tick.interval() != interval) tick.setInterval(interval);
    // Taller than the terminal, the block couldn't be redrawn in place.
    if (next.size() > height - 1) next = next.mid(0, std::max(height - 1, 1));
    QString out;
    if (drawn) out += QString("\r\x1b[%1A").arg(drawn);
    out += "\x1b[J";
    for (const auto &line : next) out += line + "\n";
    drawn = int(next.size());
    write(out);
}

QStringList LinkConsole::lines(int width, bool &animating) const
{
    const auto now = QDateTime::currentDateTime();
    const auto spin = spinner.at(frame % spinner.size());
    QList<Line> out;

    Line header{{"  ◆ ", Style::Accent}, {"Mirdain Forward Link", Style::Bold}};
    QStringList context;
    if (!computer.isEmpty()) context << computer;
    if (organization > 0) context << QString("organization %1").arg(organization);
    context << apiHost;
    header.append({"   " + context.join(" · "), Style::Dim});
    out << header << Line{};

    if (!code.isEmpty()) {
        // Linking: the code to approve, boxed, and where to approve it.
        const auto userCode = code.value("user_code").toString();
        const auto complete = code.value("verification_uri_complete").toString();
        const auto box = QString(userCode.size() + 6, QChar(0x2500));
        out << Line{{"  Link this computer to a Mirdain organization", Style::Bold}} << Line{};
        out << Line{{"    ╭" + box + "╮", Style::Cyan}};
        out << Line{{"    │   ", Style::Cyan}, {userCode, Style::Accent}, {"   │", Style::Cyan}};
        out << Line{{"    ╰" + box + "╯", Style::Cyan}} << Line{};
        out << Line{{"  Open  ", Style::Dim}, {complete, "4;96", complete}};
        out << Line{{"  or enter the code in Settings › Linked computers › Link a computer at ", Style::Dim},
                    {code.value("verification_uri").toString(), Style::Dim}};
        out << Line{};
        out << Line{{"  " + spin + " ", Style::Cyan}, {"Waiting for approval", Style::Plain},
                    {" · code expires in " + countdown(now.secsTo(codeExpires)), Style::Dim}};
        animating = true;
    } else if (organization > 0) {
        // Running: each printer and its state.
        int connected = 0, nameWidth = 8;
        for (const auto &value : printers) {
            const auto printer = value.toObject();
            if (printer.value("state").toString() == LinkStatus::Connected) ++connected;
            nameWidth = std::max(nameWidth, int(printer.value("name").toString().size()));
        }
        nameWidth = std::min(nameWidth, 28);
        out << Line{{"  PRINTERS", Style::Bold},
                    {printers.isEmpty() ? QString() : QString("  %1 of %2 connected").arg(connected).arg(printers.size()), Style::Dim}};
        if (!listError.isEmpty()) out << Line{{"  ! ", Style::Red}, {"Couldn’t list the printers: " + listError, Style::Red, {}, true}};
        if (printers.isEmpty() && listError.isEmpty())
            out << Line{{"  " + spin + " ", Style::Cyan}, {"Looking for the organization’s printers", Style::Dim}};
        for (const auto &value : printers) {
            const auto printer = value.toObject();
            const auto state = printer.value("state").toString();
            const auto name = pad(printer.value("name").toString(), nameWidth);
            Span mark{"●", Style::Green}, label{"Connected", Style::Green};
            Line after;
            if (state == LinkStatus::Standby) {
                mark = {"◐", Style::Cyan};
                label = {"Standby", Style::Cyan};
                after << Span{"  another Forward leads it", Style::Dim};
            } else if (state == LinkStatus::Checking || state == LinkStatus::Connecting) {
                mark = {spin, Style::Yellow};
                label = {state == LinkStatus::Checking ? "Reaching the printer" : "Connecting to Mirdain", Style::Yellow};
                animating = true;
            } else if (state == LinkStatus::NotConnected) {
                mark = {"○", Style::Red};
                label = {"Not connected", Style::Red};
                if (printer.contains("retry_at"))
                    after << Span{"  retry in " + countdown(now.secsTo(QDateTime::fromMSecsSinceEpoch(
                        printer.value("retry_at").toInteger()))), Style::Dim};
            }
            out << (Line{{"  "}, mark, {"  " + name + "  ", Style::Bold}, label} + after);
            const auto detail = printer.value("detail").toString();
            if (!detail.isEmpty()) out << Line{{"     " + QString(nameWidth + 2, ' ')}, {detail, Style::Dim, {}, true}};
        }

        if (!tasks.empty()) {
            out << Line{} << Line{{"  PRINTS", Style::Bold}};
            for (const auto &[id, task] : tasks) {
                const auto title = pad(task.name.isEmpty() ? QString("Task %1").arg(id.left(8)) : task.name, 24);
                Line line{{"  " + pad(task.printer, nameWidth + 3), Style::Plain}, {title + "  ", Style::Bold}};
                if (task.stage == LinkStatus::Task::Complete) line << Span{"✓ Complete", Style::Green};
                else if (task.stage == LinkStatus::Task::Failed) line << Span{"✗ Failed", Style::Red};
                else if (task.stage == LinkStatus::Task::Cancelled) line << Span{"✗ Cancelled", Style::Yellow};
                else if (task.stage == LinkStatus::Task::Printing) line << Span{"▶ Printing", Style::Cyan};
                else {
                    const QString step = task.stage == LinkStatus::Task::Received ? "Received"
                        : task.stage == LinkStatus::Task::Downloading ? "Downloading" : "Sending";
                    if (task.progress >= 0)
                        line << Span{bar(task.progress, 16), Style::Cyan}
                             << Span{QString(" %1%  ").arg(int(task.progress * 100), 3), Style::Plain};
                    else line << Span{spin + " ", Style::Cyan};
                    line << Span{step, Style::Dim};
                    animating = true;
                }
                if (!task.message.isEmpty()) line << Span{"  "} << Span{task.message, Style::Dim, {}, true};
                out << line;
            }
        }
    } else {
        out << Line{{"  " + spin + " ", Style::Cyan}, {"Starting", Style::Dim}};
        animating = true;
    }

    if (!logs.isEmpty()) {
        out << Line{} << Line{{"  LOG", Style::Bold}};
        for (const auto &entry : logs) {
            const char *style = entry.type == QtWarningMsg ? Style::Yellow
                : entry.type == QtCriticalMsg || entry.type == QtFatalMsg ? Style::Red : Style::Dim;
            out << Line{{"  " + entry.at.toString("HH:mm:ss") + "  ", Style::Dim}, {entry.text, style, {}, true}};
        }
    }
    out << Line{} << Line{{"  Ctrl+C to stop", Style::Dim}};

    QStringList drawnLines;
    bool scrolled = false;
    for (const auto &line : out) drawnLines << draw(line, width, frame, scrolled);
    // Scrolling text moves each frame.
    if (scrolled) animating = true;
    return drawnLines;
}
