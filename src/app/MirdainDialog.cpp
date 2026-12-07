#include "app/MirdainDialog.h"

#include <QFontDatabase>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScreen>
#include <QTextEdit>
#include <QVBoxLayout>

QFont MirdainTheme::aileron(bool semiBold, int pixels)
{
    static const auto families = [] {
        QStringList result;
        for (const auto *file : {":/assets/fonts/Aileron-Regular.otf", ":/assets/fonts/Aileron-SemiBold.otf"})
            result.append(QFontDatabase::applicationFontFamilies(QFontDatabase::addApplicationFont(file)).value(0));
        return result;
    }();
    QFont font(families[semiBold]);
    font.setPixelSize(pixels);
    font.setWeight(semiBold ? QFont::DemiBold : QFont::Normal);
    return font;
}

using namespace MirdainTheme;

// Room around the card for the shadow it draws, the card's corner radius, and its padding.
static constexpr int ShadowMargin = 22, Radius = 10, Padding = 22, Width = 440, BadgeSize = 30;

static QString rgb(const QColor &color) { return color.name(QColor::HexRgb); }

static QColor kindColor(MirdainDialog::Kind kind)
{
    switch (kind) {
    case MirdainDialog::Kind::Success: return QColor(0x5f, 0xd0, 0x9c);
    case MirdainDialog::Kind::Warning: return Warning;
    case MirdainDialog::Kind::Info: break;
    }
    return Accent;
}

QIcon MirdainTheme::stateIcon(State state)
{
    QIcon icon;
    for (const qreal scale : {1.0, 2.0}) {
        constexpr int Size = 16;
        QPixmap pixmap(QSize(Size, Size) * scale);
        pixmap.setDevicePixelRatio(scale);
        pixmap.fill(Qt::transparent);
        QPainter painter(&pixmap);
        painter.setRenderHint(QPainter::Antialiasing);
        const auto color = state == State::Working ? Accent : state == State::Done ? QColor(0x5f, 0xd0, 0x9c)
            : state == State::Attention ? Warning : QColor(0xf2, 0x6d, 0x7d);
        const QRectF ring(2, 2, Size - 4, Size - 4);
        const qreal c = Size / 2.0;
        QPen pen(color, 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        if (state == State::Working) {
            // Three quarters of a ring, as the card's spinner caught still, around a dot.
            painter.setPen(pen);
            painter.drawArc(ring, 90 * 16, -270 * 16);
            painter.setPen(Qt::NoPen);
            painter.setBrush(color);
            painter.drawEllipse(QPointF(c, c), 2, 2);
        } else {
            auto fill = color;
            fill.setAlphaF(0.18);
            painter.setPen(QPen(color, 1.2));
            painter.setBrush(fill);
            painter.drawEllipse(ring);
            painter.setPen(pen);
            if (state == State::Done) painter.drawPolyline(QPolygonF{{c - 3, c}, {c - 0.8, c + 2.4}, {c + 3.2, c - 2.4}});
            else if (state == State::Failed) {
                painter.drawLine(QPointF(c - 2.4, c - 2.4), QPointF(c + 2.4, c + 2.4));
                painter.drawLine(QPointF(c + 2.4, c - 2.4), QPointF(c - 2.4, c + 2.4));
            } else {
                painter.drawLine(QPointF(c, c - 3.2), QPointF(c, c + 0.6));
                painter.drawPoint(QPointF(c, c + 3));
            }
        }
        icon.addPixmap(pixmap);
    }
    return icon;
}

// A ring in the kind's color around its glyph: a check, an !, or an i.
static QPixmap badge(MirdainDialog::Kind kind, qreal scale)
{
    QPixmap pixmap(QSize(BadgeSize, BadgeSize) * scale);
    pixmap.setDevicePixelRatio(scale);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    auto color = kindColor(kind);
    auto fill = color;
    fill.setAlphaF(0.14);
    painter.setPen(QPen(color, 1.5));
    painter.setBrush(fill);
    painter.drawEllipse(QRectF(1, 1, BadgeSize - 2, BadgeSize - 2));
    QPen stroke(color, 2.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    painter.setPen(stroke);
    const qreal c = BadgeSize / 2.0;
    if (kind == MirdainDialog::Kind::Success) {
        painter.drawPolyline(QPolygonF{{c - 6, c}, {c - 1.5, c + 4.5}, {c + 6.5, c - 4.5}});
    } else {
        // ! for a warning, i for information: a bar and a dot, the dot below or above.
        const bool warning = kind == MirdainDialog::Kind::Warning;
        painter.drawLine(QPointF(c, warning ? c - 6.5 : c - 1.5), QPointF(c, warning ? c + 1.5 : c + 6.5));
        painter.setPen(Qt::NoPen);
        painter.setBrush(color);
        painter.drawEllipse(QPointF(c, warning ? c + 6 : c - 6), 1.5, 1.5);
    }
    return pixmap;
}

MirdainDialog::MirdainDialog(const Content &content) : kind(content.kind)
{
    setWindowTitle(content.title);
    setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_DeleteOnClose);
    setStyleSheet(QString(
        "QLabel { color: %1; background: transparent; }"
        "QLabel#message { color: %2; }"
        "QLabel#details { color: %3; }"
        "QTextEdit { color: %1; background: %4; border: 1px solid %5; border-radius: 6px; padding: 6px 8px;"
        "  selection-background-color: %6; }"
        "QPushButton { color: %1; background: transparent; border: 1px solid %7; border-radius: 6px;"
        "  padding: 7px 16px; min-width: 64px; }"
        "QPushButton:hover { background: #172429; }"
        "QPushButton:pressed { background: rgba(233, 103, 200, 36); }"
        "QPushButton#primary { color: %8; background: %6; border: 1px solid %6; }"
        "QPushButton#primary:hover { background: #f07fd4; border-color: #f07fd4; }"
        "QPushButton#primary:pressed { background: #d054b2; border-color: #d054b2; }")
        .arg(rgb(Text), rgb(Text.darker(108)), rgb(Muted), rgb(Surface), rgb(Line), rgb(Accent), rgb(Border), rgb(Background)));

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(ShadowMargin + Padding, ShadowMargin + Padding, ShadowMargin + Padding, ShadowMargin + Padding - 4);
    layout->setSpacing(10);
    layout->setSizeConstraint(QLayout::SetFixedSize);

    auto *heading = new QHBoxLayout;
    heading->setSpacing(12);
    auto *icon = new QLabel;
    const auto scale = screen() ? screen()->devicePixelRatio() : qApp->devicePixelRatio();
    icon->setPixmap(badge(kind, scale));
    icon->setFixedSize(BadgeSize, BadgeSize);
    heading->addWidget(icon, 0, Qt::AlignTop);
    auto *title = new QLabel(content.title);
    title->setFont(aileron(true, 17));
    title->setWordWrap(true);
    title->setMinimumHeight(BadgeSize);
    heading->addWidget(title, 1);
    layout->addLayout(heading);

    const auto textWidth = Width - 2 * Padding;
    auto addText = [&](const QString &text, const char *name, int pixels) {
        if (text.isEmpty()) return;
        auto *label = new QLabel(text);
        label->setObjectName(name);
        label->setFont(aileron(false, pixels));
        label->setWordWrap(true);
        label->setTextInteractionFlags(Qt::TextSelectableByMouse);
        label->setFixedWidth(textWidth);
        layout->addWidget(label);
    };
    addText(content.message, "message", 14);

    if (!content.code.isEmpty()) {
        auto *code = new QTextEdit;
        code->setPlainText(content.code.trimmed());
        code->setReadOnly(true);
        code->setLineWrapMode(QTextEdit::WidgetWidth);
        code->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        code->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        code->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        auto mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        mono.setPixelSize(12);
        code->setFont(mono);
        code->setFixedWidth(textWidth);
        code->document()->setDocumentMargin(2);
        // As tall as its text, wrapped to the width inside its frame and padding.
        code->document()->setTextWidth(textWidth - 2 * 9);
        code->setFixedHeight(int(code->document()->size().height()) + 2 * 7 + 2);
        layout->addSpacing(2);
        layout->addWidget(code);
    }
    addText(content.details, "details", 12);

    layout->addSpacing(8);
    auto *row = new QHBoxLayout;
    row->setSpacing(8);
    row->addStretch(1);
    // The primary button sits rightmost, as dialogs on both platforms place their default.
    for (int index = 0; index < content.buttons.size(); ++index) {
        const auto &button = content.buttons[index];
        auto *push = new QPushButton(button.text);
        push->setFont(aileron(index == 0, 13));
        push->setCursor(Qt::PointingHandCursor);
        if (index == 0) {
            push->setObjectName("primary");
            push->setDefault(true);
        }
        connect(push, &QPushButton::clicked, this, [this, action = button.action] {
            if (action) action();
            accept();
        });
        row->insertWidget(1, push);
    }
    layout->addLayout(row);
}

MirdainDialog *MirdainDialog::show(const Content &content)
{
    auto *dialog = new MirdainDialog(content);
    dialog->QDialog::show();
    dialog->raise();
    dialog->activateWindow();
    return dialog;
}

void MirdainDialog::exec(const Content &content)
{
    MirdainDialog dialog(content);
    dialog.setAttribute(Qt::WA_DeleteOnClose, false);
    dialog.QDialog::exec();
}

void MirdainDialog::paintEvent(QPaintEvent *)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const QRectF card = QRectF(rect()).adjusted(ShadowMargin, ShadowMargin, -ShadowMargin, -ShadowMargin);
    // A soft shadow, a little below the card: rings of falling opacity.
    painter.setPen(Qt::NoPen);
    for (int step = ShadowMargin; step > 0; step -= 2) {
        QColor shade(0, 0, 0, int(70.0 * (1.0 - double(step) / ShadowMargin) * (1.0 - double(step) / ShadowMargin)));
        painter.setBrush(shade);
        painter.drawRoundedRect(card.adjusted(-step, -step + 6, step, step + 6), Radius + step, Radius + step);
    }
    QPainterPath outline;
    outline.addRoundedRect(card.adjusted(0.5, 0.5, -0.5, -0.5), Radius, Radius);
    painter.setPen(QPen(Border, 1));
    painter.setBrush(Background);
    painter.drawPath(outline);
    // A thin line of the kind's color along the top edge.
    painter.setClipPath(outline);
    auto accent = kindColor(kind);
    QLinearGradient glow(card.topLeft(), card.topRight());
    accent.setAlphaF(0);
    glow.setColorAt(0, accent);
    accent.setAlphaF(0.9);
    glow.setColorAt(0.5, accent);
    accent.setAlphaF(0);
    glow.setColorAt(1, accent);
    painter.fillRect(QRectF(card.left(), card.top(), card.width(), 2), glow);
}

// The card has no title bar: drag it by its background.
void MirdainDialog::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) dragOffset = event->globalPosition().toPoint() - frameGeometry().topLeft();
}

void MirdainDialog::mouseMoveEvent(QMouseEvent *event)
{
    if (event->buttons() & Qt::LeftButton) move(event->globalPosition().toPoint() - dragOffset);
}
