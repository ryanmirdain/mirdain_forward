#pragma once

#include <QColor>
#include <QDialog>
#include <QFont>
#include <QIcon>
#include <QList>
#include <QString>

#include <functional>

// Mirdain's look for Forward's Qt widgets, as in its cards under the tray icon (macOS's
// MirdainStyle and Windows's NotificationOverlay) and its pages: colors and Aileron.
namespace MirdainTheme {
inline const QColor Background{0x0a, 0x0e, 0x11};
inline const QColor Surface{0x11, 0x15, 0x18};
inline const QColor Line{0x29, 0x38, 0x3f};
inline const QColor Border{0x3b, 0x4e, 0x57};
inline const QColor Text{0xe7, 0xee, 0xf4};
inline const QColor Muted{0x9d, 0xac, 0xbc};
inline const QColor Accent{0xe9, 0x67, 0xc8};
inline const QColor Warning{0xf2, 0xa0, 0x7a};
// Aileron from Forward's resources, in pixels.
QFont aileron(bool semiBold, int pixels);
// Where a piece of work stands, for its icon in menus: a ring, a check, an !, or an ×.
enum class State { Working, Done, Attention, Failed };
QIcon stateIcon(State state);
}

// Forward's popups: a dark rounded card in Mirdain's style, in place of the system's message
// boxes. It has a title, a message, optionally a block of code or settings shown as-is, small print,
// and buttons along the bottom, the first of them primary (Return presses it). Every button closes
// the dialog after running its action; Escape closes it without one. Non-modal: show returns at once.
class MirdainDialog : public QDialog {
public:
    enum class Kind { Info, Success, Warning };
    struct Button {
        QString text;
        std::function<void()> action = {};
    };
    struct Content {
        QString title;
        QString message;
        Kind kind = Kind::Info;
        QString code;
        QString details;
        QList<Button> buttons = {{"OK"}};
    };

    // Shows a dialog that deletes itself once closed.
    static MirdainDialog *show(const Content &content);
    // Shows one and waits for it to close, for errors before or instead of the event loop.
    static void exec(const Content &content);

private:
    explicit MirdainDialog(const Content &content);
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;

    Kind kind;
    QPoint dragOffset;
};
