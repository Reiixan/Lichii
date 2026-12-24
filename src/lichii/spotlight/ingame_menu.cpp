// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/ingame_menu.h"

#include <algorithm>
#include <iterator>
#include <QAbstractSlider>
#include <QAction>
#include <QApplication>
#include <QGraphicsOpacityEffect>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLayout>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QScroller>
#include <QSignalBlocker>
#include <QVBoxLayout>
#include <QWidgetAction>

#include "lichii/spotlight/game_overlay_scale.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {
namespace {

constexpr auto PopupFlags = Qt::Popup | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint;

QString ShortcutText(const QKeySequence& shortcut) {
    return IsBigPictureActive() ? QString{} : KeyText(shortcut);
}

void ConfigureScrollArea(QScrollArea* area) {
    auto* bar = area->verticalScrollBar();
    if (!IsBigPictureActive()) {
        bar->setStyleSheet({});
        QScroller::ungrabGesture(area->viewport());
        return;
    }
    bar->setStyleSheet(
        QStringLiteral(
            "QScrollBar:vertical { width: 5px; margin: 24px 0; background: transparent; }"
            "QScrollBar::handle:vertical { background: %1; border-radius: 2px; min-height: 24px; }"
            "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }"
            "QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { background: "
            "transparent; }")
            .arg(CssColor(Color::Stroke())));
    QScroller::grabGesture(area->viewport(), QScroller::TouchGesture);
}

QColor HairlineColor() {
    return Color::Divider();
}

QLabel* Label(const QString& text, const QFont& font, const QColor& color, QWidget* parent) {
    auto* label = new QLabel(text, parent);
    label->setTextFormat(Qt::PlainText);
    label->setFont(font);
    SetTextColor(label, color);
    QObject::connect(static_cast<InGameMenu*>(parent->window()), &InGameMenu::LayoutChanged, label,
                     [label, font](qreal scale) {
                         QFont scaled = font;
                         scaled.setPixelSize(qRound(font.pixelSize() * scale));
                         label->setFont(scaled);
                     });
    return label;
}

void PaintKey(QPainter& painter, const QRect& rect, const QString& key, const QColor& fill,
              const QColor& stroke) {
    painter.setPen(QPen(stroke, 1));
    painter.setBrush(fill);
    painter.drawRoundedRect(QRectF(rect).adjusted(0.5, 0.5, -0.5, -0.5), Radius::KeyCap,
                            Radius::KeyCap);
    painter.setFont(Font(11, 600));
    painter.setPen(Color::Text());
    painter.drawText(rect, Qt::AlignCenter, key);
}

int KeyWidth(const QString& key) {
    return QFontMetrics(Font(11, 600)).horizontalAdvance(key) + 16;
}

void PopupMenu(QMenu* menu, QWidget* anchor) {
    const QSize size = menu->sizeHint();
    const QRect area = anchor->screen()->availableGeometry();
    const QPoint corner = anchor->mapToGlobal(QPoint{anchor->width(), anchor->height() + 4});
    QPoint position{corner.x() - size.width(), corner.y()};
    if (position.y() + size.height() > area.bottom()) {
        position.setY(anchor->mapToGlobal(QPoint{}).y() - size.height() - 4);
    }
    position.setX(std::clamp(position.x(), area.left(),
                             std::max(area.left(), area.right() - size.width() + 1)));
    menu->popup(position);
}

class Hairline final : public QWidget {
public:
    explicit Hairline(QWidget* parent) : QWidget(parent) {
        setFixedHeight(1);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter(this).fillRect(rect(), HairlineColor());
    }
};

class FlowLayout final : public QLayout {
public:
    FlowLayout(QWidget* parent, int gap) : QLayout(parent) {
        setContentsMargins(0, 0, 0, 0);
        setSpacing(gap);
    }
    ~FlowLayout() override {
        while (auto* item = FlowLayout::takeAt(0)) {
            delete item;
        }
    }

    void addItem(QLayoutItem* item) override {
        items.append(item);
    }
    int count() const override {
        return static_cast<int>(items.size());
    }
    QLayoutItem* itemAt(int index) const override {
        return items.value(index);
    }
    QLayoutItem* takeAt(int index) override {
        return index >= 0 && index < items.size() ? items.takeAt(index) : nullptr;
    }
    Qt::Orientations expandingDirections() const override {
        return {};
    }
    bool hasHeightForWidth() const override {
        return true;
    }
    int heightForWidth(int width) const override {
        return Arrange(QRect{0, 0, width, 0}, false);
    }
    QSize sizeHint() const override {
        return minimumSize();
    }
    QSize minimumSize() const override {
        QSize size;
        for (const auto* item : items) {
            size = size.expandedTo(item->minimumSize());
        }
        return size;
    }
    void setGeometry(const QRect& rect) override {
        QLayout::setGeometry(rect);
        Arrange(rect, true);
    }

private:
    int Arrange(const QRect& rect, bool apply) const {
        int x = rect.x();
        int y = rect.y();
        int line = 0;
        for (auto* item : items) {
            if (item->isEmpty()) {
                continue;
            }
            const QSize size = item->sizeHint();
            if (x > rect.x() && x + size.width() > rect.right() + 1) {
                x = rect.x();
                y += line + spacing();
                line = 0;
            }
            if (apply) {
                item->setGeometry(QRect{QPoint{x, y}, size});
            }
            x += size.width() + spacing();
            line = std::max(line, size.height());
        }
        return y + line - rect.y();
    }

    QList<QLayoutItem*> items;
};

class HoverButton : public QAbstractButton {
public:
    explicit HoverButton(QWidget* parent, int design_height = 0, int design_width = 0)
        : QAbstractButton(parent) {
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::TabFocus);
        const auto resize_button = [this, design_height, design_width](qreal factor) {
            scale = factor;
            if (design_height) {
                setFixedHeight(qRound(design_height * scale));
            }
            if (design_width) {
                setFixedWidth(qRound(design_width * scale));
            }
            updateGeometry();
        };
        resize_button(1.0);
        connect(static_cast<InGameMenu*>(window()), &InGameMenu::LayoutChanged, this,
                resize_button);
    }

protected:
    qreal scale = 1.0;

    QRect BeginPaint(QPainter& painter) const {
        painter.setRenderHint(QPainter::Antialiasing);
        painter.scale(scale, scale);
        return QRect{QPoint{}, size() / scale};
    }

    void enterEvent(QEnterEvent*) override {
        update();
    }
    void leaveEvent(QEvent*) override {
        update();
    }
    QColor Fill() const {
        return isDown() ? Color::Stroke() : underMouse() ? Color::ControlHover() : Color::Fill();
    }
};

class CloseHint final : public HoverButton {
public:
    explicit CloseHint(QWidget* parent) : HoverButton(parent) {
        setText(InGameMenu::tr("Close"));
        setAccessibleName(text());
        connect(&ControllerHints::Instance(), &ControllerHints::Changed, this,
                qOverload<>(&QWidget::update));
    }

    void SetKey(QString key) {
        menu_key = std::move(key);
        resize(sizeHint());
        update();
    }

    QSize sizeHint() const override {
        int width = 20 + QFontMetrics(Font(12, 600)).horizontalAdvance(text()) + 6 +
                    (IsBigPictureActive() ? 24 : KeyWidth(InGameMenu::tr("Esc")));
        if (!menu_key.isEmpty()) {
            width += 6 + KeyWidth(menu_key);
        }
        return QSize{width, 32} * scale;
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        const QRect bounds = BeginPaint(painter);
        painter.setPen(hasFocus()             ? QPen(Color::Accent())
                       : IsBigPictureActive() ? QPen(Color::Stroke())
                                              : Qt::NoPen);
        painter.setBrush(IsBigPictureActive() ? Color::HudSolid()
                         : underMouse() ? Color::WithAlpha(Color::Hud(), IsLight() ? 0xf5 : 0xcc)
                                        : Color::WithAlpha(Color::Hud(), IsLight() ? 0xe8 : 0x99));
        painter.drawRoundedRect(QRectF(bounds).adjusted(0.5, 0.5, -0.5, -0.5), 16, 16);
        painter.setFont(Font(12, 600));
        painter.setPen(Color::Text());
        const int label = painter.fontMetrics().horizontalAdvance(text());
        painter.drawText(QRect{10, 0, label, 32}, Qt::AlignVCenter, text());
        int x = 10 + label + 6;
        if (IsBigPictureActive()) {
            PaintControllerGlyph(painter, QRect{x, 4, 24, 24}, ControllerGlyph::B, Color::Text(),
                                 Color::InverseInk());
            return;
        }
        const QColor fill = Color::Ink(0x24);
        const QColor stroke = Color::Ink(0x33, 0x40);
        for (const QString& key : {InGameMenu::tr("Esc"), menu_key}) {
            if (key.isEmpty()) {
                continue;
            }
            PaintKey(painter, QRect{x, 4, KeyWidth(key), 24}, key, fill, stroke);
            x += KeyWidth(key) + 6;
        }
    }

private:
    QString menu_key;
};

class ActionTile final : public HoverButton {
public:
    ActionTile(QAction* action_, QString icon, const QString& label, QWidget* parent)
        : HoverButton(parent, 81, 62), action(action_), icon_name(std::move(icon)) {
        setText(label);
        setAccessibleName(label);
    }

    void SetIcon(QString icon) {
        icon_name = std::move(icon);
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        const QRect bounds = BeginPaint(painter);
        const QRectF tile{9, 0, 44, 44};
        painter.setPen(hasFocus() ? QPen(Color::Accent(), IsBigPictureActive() ? 2 : 1)
                                  : Qt::NoPen);
        painter.setBrush(Fill());
        painter.drawRoundedRect(hasFocus() ? tile.adjusted(0.5, 0.5, -0.5, -0.5) : tile, 15, 15);
        const QColor ink = isEnabled() ? Color::Text() : Color::TextFaint();
        painter.drawPixmap(QPointF{21, 12},
                           IconPixmap(icon_name, 20, ink, devicePixelRatioF() * scale));
        painter.setFont(Font(12, 600));
        painter.setPen(ink);
        painter.drawText(QRect{0, 47, bounds.width(), 16}, Qt::AlignCenter,
                         painter.fontMetrics().elidedText(text(), Qt::ElideRight, bounds.width()));
        painter.setFont(Font(11));
        painter.setPen(Color::TextSecondary());
        painter.drawText(QRect{0, 66, bounds.width(), 15}, Qt::AlignCenter,
                         ShortcutText(action->shortcut()));
    }

private:
    QAction* action;
    QString icon_name;
};

class FeatureChip final : public HoverButton {
public:
    FeatureChip(QAction* action_, QString icon, const QString& label, QWidget* parent)
        : HoverButton(parent, 32), action(action_), icon_name(std::move(icon)) {
        setText(label);
        setAccessibleName(label);
        setFont(Font(13, 600));
    }

    QSize sizeHint() const override {
        return QSize{12 + 16 + 6 + fontMetrics().horizontalAdvance(text()) +
                         (action->isChecked() ? 6 + 16 : 0) + 12,
                     32} *
               scale;
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        const QRect bounds = BeginPaint(painter);
        const bool on = action->isChecked();
        QColor fill = on ? (underMouse() ? Color::AccentLight() : Color::Accent()) : Fill();
        const QColor ink = on ? Color::OnAccent() : Color::Text();
        painter.setPen(hasFocus() ? QPen(Color::Text()) : Qt::NoPen);
        painter.setBrush(fill);
        painter.drawRoundedRect(QRectF(bounds).adjusted(0.5, 0.5, -0.5, -0.5), 16, 16);
        const qreal ratio = devicePixelRatioF() * scale;
        painter.drawPixmap(12, 8, IconPixmap(icon_name, 16, ink, ratio));
        painter.setFont(font());
        painter.setPen(ink);
        const int label = fontMetrics().horizontalAdvance(text());
        painter.drawText(QRect{34, 0, label + 1, 32}, Qt::AlignVCenter, text());
        if (on) {
            painter.drawPixmap(34 + label + 6, 8, IconPixmap(u"check", 16, ink, ratio));
        }
    }

private:
    QAction* action;
    QString icon_name;
};

class SettingsRow final : public HoverButton {
public:
    SettingsRow(QAction* action_, QWidget* parent) : HoverButton(parent, 46), action(action_) {
        setText(InGameMenu::tr("All game settings"));
        setAccessibleName(text());
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        const QRect bounds = BeginPaint(painter);
        painter.setPen(hasFocus()             ? QPen(Color::Accent())
                       : IsBigPictureActive() ? QPen(Color::Stroke())
                                              : Qt::NoPen);
        painter.setBrush(IsBigPictureActive() && !underMouse() ? Qt::NoBrush : QBrush(Fill()));
        painter.drawRoundedRect(QRectF(bounds).adjusted(0.5, 0.5, -0.5, -0.5), 15, 15);
        const qreal ratio = devicePixelRatioF() * scale;
        painter.drawPixmap(14, 15, IconPixmap(u"sliders-horizontal", 16, Color::Text(), ratio));
        int right = bounds.width() - 14 - 16;
        painter.drawPixmap(right, 15,
                           IconPixmap(u"caret-right", 16, Color::TextSecondary(), ratio));
        const QString key = ShortcutText(action->shortcut());
        if (!key.isEmpty()) {
            right -= 9 + KeyWidth(key);
            PaintKey(painter, QRect{right, 11, KeyWidth(key), 24}, key, Color::Fill(),
                     Color::Fill());
        }
        painter.setFont(Font(14, 600));
        painter.setPen(Color::Text());
        painter.drawText(QRect{39, 0, bounds.width() - 39, bounds.height()}, Qt::AlignVCenter,
                         IsBigPictureActive()
                             ? painter.fontMetrics().elidedText(text(), Qt::ElideRight, right - 44)
                             : text());
    }

private:
    QAction* action;
};

class PanelFrame final : public QWidget {
public:
    PanelFrame(int radius_, QWidget* parent) : QWidget(parent), radius(radius_) {}

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const bool bp = IsBigPictureActive();
        const int corner = qRound(radius * GameOverlayScale(window()->size()));
        painter.setPen(bp ? Color::Stroke() : Color::StrokeSubtle());
        painter.setBrush(bp ? Color::WithAlpha(Color::Panel(), 0xf7) : Color::Popover());
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), corner, corner);
    }

private:
    int radius;
};

class GlyphButton final : public HoverButton {
public:
    GlyphButton(const QString& glyph, const QString& name, QWidget* parent) : HoverButton(parent) {
        setText(glyph);
        setAccessibleName(name);
        setFont(Font(15, 600));
        setFixedSize(fontMetrics().horizontalAdvance(glyph) + 2, 20);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        if (IsBigPictureActive()) {
            BeginPaint(painter);
            painter.setPen(hasFocus() ? QPen(Color::Accent(), 2) : Qt::NoPen);
            painter.setBrush(Fill());
            painter.drawRoundedRect(QRectF{1, 1, 26, 26}, 9, 9);
            painter.setFont(font());
            painter.setPen(Color::Text());
            painter.drawText(QRect{0, 0, 28, 28}, Qt::AlignCenter, text());
            return;
        }
        painter.setFont(font());
        painter.setPen(underMouse() || hasFocus() ? Color::Text() : Color::TextSecondary());
        painter.drawText(rect(), Qt::AlignCenter, text());
    }
};

class VolumeTrack final : public QAbstractSlider {
public:
    VolumeTrack(int length, int knob_, QWidget* parent) : QAbstractSlider(parent), knob(knob_) {
        setOrientation(Qt::Horizontal);
        setRange(0, 200);
        setPageStep(5);
        setFixedSize(length, knob_);
        setFocusPolicy(Qt::TabFocus);
        setCursor(Qt::PointingHandCursor);
        setAccessibleName(InGameMenu::tr("Volume"));
    }

    void SetSize(int length, int diameter) {
        knob = diameter;
        setFixedSize(length, knob);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const qreal fraction = qreal(value() - minimum()) / std::max(1, maximum() - minimum());
        const qreal length = width();
        const qreal thickness = IsBigPictureActive() ? qRound(knob * 0.25) : 6;
        const qreal top = (knob - thickness) / 2.0;
        painter.setPen(Qt::NoPen);
        painter.setBrush(Color::Stroke());
        painter.drawRoundedRect(QRectF{0, top, length, thickness}, thickness / 2, thickness / 2);
        painter.setBrush(Color::Accent());
        painter.drawRoundedRect(QRectF{0, top, length * fraction, thickness}, thickness / 2,
                                thickness / 2);
        const qreal x = std::clamp(length * fraction - knob / 2.0, 0.0, length - knob);
        painter.setBrush(Color::WithAlpha(Color::Shadow(), IsLight() ? 0x32 : 0x4d));
        painter.drawEllipse(QRectF{x - 0.5, 0.5, knob + 1.0, knob + 1.0});
        painter.setPen(hasFocus() ? QPen(Color::Accent(), 2) : Qt::NoPen);
        painter.setBrush(Color::Text());
        painter.drawEllipse(QRectF(x, 0, knob, knob).adjusted(1, 1, -1, -1));
    }

    void mousePressEvent(QMouseEvent* event) override {
        setSliderDown(true);
        Seek(event->position().x());
    }
    void mouseMoveEvent(QMouseEvent* event) override {
        Seek(event->position().x());
    }
    void mouseReleaseEvent(QMouseEvent*) override {
        setSliderDown(false);
    }

private:
    void Seek(qreal x) {
        setSliderPosition(minimum() +
                          qRound(std::clamp(x / width(), 0.0, 1.0) * (maximum() - minimum())));
    }

    int knob;
};

} // namespace

class ValueButton final : public HoverButton {
public:
    explicit ValueButton(QWidget* parent, bool compact = false)
        : HoverButton(parent, compact ? 28 : 34), inset(compact ? 18 : 14), small(compact) {
        setFont(Font(compact ? 12 : 13, 600));
    }

    void SetValue(const QString& value) {
        if (value != text()) {
            setText(value);
            updateGeometry();
            update();
        }
    }

    QSize sizeHint() const override {
        return {
            qRound((inset + fontMetrics().horizontalAdvance(text()) + 8 + 16 + inset - 4) * scale),
            height()};
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        auto bounds = BeginPaint(painter);
        if (IsBigPictureActive()) {
            const int chip = std::min(qRound(sizeHint().width() / scale), bounds.width() * 3 / 5);
            const int label = bounds.width() - chip - 10;
            painter.setFont(small ? Font(13) : Font(14, 600));
            painter.setPen(Color::Text());
            painter.drawText(
                QRect{0, 0, label, bounds.height()}, Qt::AlignVCenter,
                painter.fontMetrics().elidedText(accessibleName(), Qt::ElideRight, label));
            painter.translate(bounds.width() - chip, 0);
            bounds.setWidth(chip);
        }
        painter.setPen(hasFocus()             ? QPen(Color::Accent(), IsBigPictureActive() ? 2 : 1)
                       : IsBigPictureActive() ? QPen(Color::Stroke())
                                              : Qt::NoPen);
        painter.setBrush(Fill());
        const qreal radius = IsBigPictureActive() ? bounds.height() / 2.0 : 12.0;
        painter.drawRoundedRect(QRectF(bounds).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
        painter.setFont(font());
        painter.setPen(isEnabled() ? Color::Text() : Color::TextFaint());
        const int caret = bounds.width() - inset + 4 - 16;
        painter.drawText(QRect{inset, 0, caret - 6 - inset, bounds.height()}, Qt::AlignVCenter,
                         fontMetrics().elidedText(text(), Qt::ElideRight, caret - 6 - inset));
        painter.drawPixmap(
            caret, (bounds.height() - 16) / 2,
            IconPixmap(u"caret-down", 16, Color::TextSecondary(), devicePixelRatioF() * scale));
    }

private:
    int inset;
    bool small;
};

class VolumeControl final : public QWidget {
public:
    VolumeControl(QAction* decrease, QAction* increase, QWidget* parent)
        : QWidget(parent), track(new VolumeTrack(120, 16, this)) {
        auto* layout = new QHBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(10);
        auto* minus = new GlyphButton(QStringLiteral("−"), InGameMenu::tr("Volume down"), this);
        connect(minus, &QAbstractButton::clicked, decrease, &QAction::trigger);
        layout->addWidget(minus);
        layout->addWidget(track);
        auto* plus = new GlyphButton(QStringLiteral("+"), InGameMenu::tr("Volume up"), this);
        connect(plus, &QAbstractButton::clicked, increase, &QAction::trigger);
        layout->addWidget(plus);
        value = Label({}, Font(13, 600), Color::Text(), this);
        value->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        value->setFixedWidth(44);
        layout->addWidget(value);
        connect(static_cast<InGameMenu*>(window()), &InGameMenu::LayoutChanged, this,
                [this, minus, plus, layout](qreal scale) {
                    const bool bp = IsBigPictureActive();
                    layout->setSpacing(bp ? qRound(8 * scale) : 10);
                    for (auto* button : {minus, plus}) {
                        button->setFixedSize(
                            bp ? QSize{28, 28} * scale
                               : QSize{button->fontMetrics().horizontalAdvance(button->text()) + 2,
                                       20});
                    }
                    const bool phone =
                        FormFactorForSize(window()->size()) == BigPictureFormFactor::Phone;
                    track->SetSize(qRound((phone ? 80 : 120) * scale),
                                   bp ? qRound(24 * scale) : 16);
                    value->setFixedWidth(qRound(44 * scale));
                });
    }

    void Set(int volume, bool muted) {
        const QSignalBlocker blocker(track);
        track->setValue(volume);
        value->setText(muted ? InGameMenu::tr("Muted") : InGameMenu::tr("%1%").arg(volume));
    }

    VolumeTrack* track;

private:
    QLabel* value;
};

namespace {

constexpr int RowInset = 8;

int PageHeight(const QWidget& pages, int width) {
    const int height = pages.heightForWidth(width);
    return height >= 0 ? height : pages.sizeHint().height();
}

void PaintRowHover(QPainter& painter, const QAbstractButton& button, const QRect& bounds) {
    if (!button.isEnabled() || (!button.underMouse() && !button.hasFocus())) {
        return;
    }
    painter.setPen(button.hasFocus() ? QPen(Color::Accent(), IsBigPictureActive() ? 2 : 1)
                                     : Qt::NoPen);
    painter.setBrush(button.underMouse() ? QBrush(Color::FillFaint()) : QBrush());
    painter.drawRoundedRect(QRectF(bounds).adjusted(0.5, 0.5, -0.5, -0.5), 10, 10);
}

/// A row of More controls for one action of the quick controls menus: a switch for a setting
/// that toggles, its hotkey, and a caret when it opens a dialog.
class MoreRow final : public HoverButton {
public:
    enum class Surface { Both, Desktop, Picture, PicturePerformance };

    MoreRow(QAction* action_, bool caret_, Surface surface_, QWidget* parent)
        : HoverButton(parent), action(action_), caret(caret_), surface(surface_) {
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        connect(action, &QAction::changed, this, &MoreRow::Sync);
        Sync();
    }

    void Sync() {
        setVisible(action->isVisible() && (surface == Surface::Both ||
                                           (surface != Surface::Desktop) == IsBigPictureActive()));
        setEnabled(action->isEnabled());
        setAccessibleName(Name());
        if (surface == Surface::PicturePerformance) {
            setCheckable(true);
            setChecked(action->isChecked());
        }
        setFixedHeight(IsBigPictureActive() ? qRound(44 * scale)
                                            : (action->isCheckable() ? 26
                                               : !Key().isEmpty()    ? 24
                                                                     : 17) +
                                                  9);
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        const QRect bounds = BeginPaint(painter);
        PaintRowHover(painter, *this, bounds);
        int right = bounds.width() - RowInset;
        if (action->isCheckable()) {
            const QRectF track{right - 44.0, (bounds.height() - 26) / 2.0, 44, 26};
            painter.setPen(Qt::NoPen);
            painter.setBrush(action->isChecked() ? Color::Accent() : Color::ControlHover());
            painter.drawRoundedRect(track, 13, 13);
            painter.setBrush(Color::Text());
            painter.drawEllipse(QRectF{action->isChecked() ? track.right() - 23 : track.left() + 3,
                                       track.top() + 3, 20, 20});
            right -= 44 + 12;
        }
        const QString name = Name();
        if (const QString key = Key(); !key.isEmpty()) {
            right -= KeyWidth(key);
            PaintKey(painter, QRect{right, (bounds.height() - 24) / 2, KeyWidth(key), 24}, key,
                     Color::Control(), Color::Stroke());
            right -= 12;
        } else if (name.endsWith(QChar(0x2026)) ||
                   (IsBigPictureActive() && caret && !action->isCheckable())) {
            right -= 16;
            painter.drawPixmap(right, (bounds.height() - 16) / 2,
                               IconPixmap(u"caret-right", 16, Color::TextSecondary(),
                                          devicePixelRatioF() * scale));
            right -= 12;
        }
        const QFont font = surface == Surface::PicturePerformance ? Font(14, 600) : Font(13);
        painter.setFont(font);
        painter.setPen(isEnabled() ? Color::Text() : Color::TextMuted());
        const int width = std::max(0, right - RowInset);
        painter.drawText(QRect{RowInset, 0, width, bounds.height()}, Qt::AlignVCenter,
                         QFontMetrics(font).elidedText(name, Qt::ElideRight, width));
    }

private:
    QString Name() const {
        return action->text().section(QLatin1Char('\t'), 0, 0).remove(QLatin1Char('&'));
    }

    QString Key() const {
        if (surface == Surface::PicturePerformance) {
            return action->isChecked() ? InGameMenu::tr("On") : InGameMenu::tr("Off");
        }
        if (IsBigPictureActive()) {
            return {};
        }
        const QString key = action->property("spotlightKey").toString();
        return key.isEmpty() ? KeyText(action->shortcut()) : key;
    }

    QAction* action;
    bool caret;
    Surface surface;
};

/// Opens More controls from the first page, or leads back to it.
class PageButton final : public HoverButton {
public:
    PageButton(const QString& name, bool back_, QWidget* parent)
        : HoverButton(parent, back_ ? 31 : 42), back(back_) {
        setText(name);
        setAccessibleName(back ? InGameMenu::tr("Back") : name);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        const QRect bounds = BeginPaint(painter);
        if (!back && IsBigPictureActive()) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(Fill());
            painter.drawRoundedRect(bounds, 14, 14);
        }
        PaintRowHover(painter, *this, bounds);
        const qreal ratio = devicePixelRatioF() * scale;
        const int icon_top = (bounds.height() - 16) / 2;
        painter.setPen(Color::Text());
        if (back) {
            const int inset = IsBigPictureActive() ? 19 : RowInset;
            painter.drawPixmap(inset, icon_top,
                               IconPixmap(u"caret-left", 16, Color::Text(), ratio));
            painter.setFont(IsBigPictureActive() ? Font(14, 600) : DisplayFont(18));
            painter.drawText(QRect{inset + 24, 0, bounds.width() - inset - 24, bounds.height()},
                             Qt::AlignVCenter, text());
            return;
        }
        painter.setFont(Font(14, 600));
        const int inset = IsBigPictureActive() ? 14 : RowInset;
        painter.drawText(QRect{inset, 0, bounds.width() - 2 * inset - 16, bounds.height()},
                         Qt::AlignVCenter, text());
        painter.drawPixmap(bounds.width() - inset - 16, icon_top,
                           IconPixmap(u"caret-right", 16, Color::TextSecondary(), ratio));
    }

private:
    bool back;
};

class ChoiceSheet final : public QWidget {
public:
    explicit ChoiceSheet(QWidget* parent) : QWidget(parent) {
        setGeometry(parent->rect());
    }

    QRect sheet;
    bool phone = false;

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.fillRect(rect(), Color::WithAlpha(Color::DialogScrim(), 0x66));
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Color::Stroke());
        painter.setBrush(Color::WithAlpha(Color::MenuSurface(), phone ? 0xff : 0xf7));
        if (phone) {
            painter.drawRoundedRect(sheet.adjusted(-1, 0, 1, 24), 24, 24);
            painter.setPen(Qt::NoPen);
            painter.setBrush(Color::Stroke());
            painter.drawRoundedRect(QRect{width() / 2 - 20, sheet.y() + 10, 40, 5}, 2.5, 2.5);
        } else {
            painter.drawRect(sheet);
        }
    }
};

class ChoiceButton final : public QAbstractButton {
public:
    enum class Kind { Action, Radio, Check, Back, Gear };
    ChoiceButton(const QString& name, Kind kind_, int pixels, QWidget* parent)
        : QAbstractButton(parent), kind(kind_) {
        setText(name);
        setAccessibleName(kind == Kind::Back ? InGameMenu::tr("Back") : name);
        setFont(Font(pixels));
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::PointingHandCursor);
    }

protected:
    void enterEvent(QEnterEvent*) override {
        update();
    }
    void leaveEvent(QEvent*) override {
        update();
    }
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const int unit = font().pixelSize();
        if (!isEnabled()) {
            painter.setOpacity(0.45);
        } else if (hasFocus() || underMouse()) {
            painter.setPen(hasFocus() ? QPen(Color::Accent(), 2) : Qt::NoPen);
            painter.setBrush(hasFocus() ? Color::AccentSoft() : Color::Fill());
            painter.drawRoundedRect(rect().adjusted(1, 1, -1, -1), unit / 2, unit / 2);
        }
        int left = unit * 2 / 3;
        const int diameter = qRound(unit * 1.36);
        const QRect mark{left, (height() - diameter) / 2, diameter, diameter};
        if (kind == Kind::Gear || kind == Kind::Back) {
            const int side = kind == Kind::Gear ? diameter : unit;
            const int x = kind == Kind::Gear ? (width() - side) / 2 : 2;
            painter.drawPixmap(
                x, (height() - side) / 2,
                IconPixmap(kind == Kind::Gear ? u"sliders-horizontal" : u"caret-left", side,
                           Color::TextSoft(), devicePixelRatioF()));
            if (kind == Kind::Gear) {
                return;
            }
            left = x + side + unit / 2;
        } else if (kind == Kind::Radio || kind == Kind::Check) {
            painter.setBrush(Qt::NoBrush);
            painter.setPen(QPen(isChecked() ? Color::Accent() : Color::Stroke(), 2));
            if (kind == Kind::Radio) {
                painter.drawEllipse(mark);
                if (isChecked()) {
                    const int inset = diameter / 4;
                    painter.setPen(Qt::NoPen);
                    painter.setBrush(Color::Accent());
                    painter.drawEllipse(mark.adjusted(inset, inset, -inset, -inset));
                }
            } else if (isChecked()) {
                painter.drawPixmap(mark.topLeft(), IconPixmap(u"check", diameter, Color::Accent(),
                                                              devicePixelRatioF()));
            } else {
                painter.drawRoundedRect(mark.adjusted(3, 3, -3, -3), 4, 4);
            }
            left += diameter + unit / 2;
        }
        painter.setPen(kind == Kind::Back ? Color::TextSoft() : Color::Text());
        const QRect caption = rect().adjusted(left, 0, -unit / 2, 0);
        painter.drawText(caption, Qt::AlignVCenter,
                         fontMetrics().elidedText(text(), Qt::ElideRight, caption.width()));
    }

private:
    Kind kind;
};

} // namespace

class GameArt final : public QWidget {
public:
    explicit GameArt(QWidget* parent) : QWidget(parent) {
        setFixedSize(52, 52);
    }

    void SetImage(const QPixmap& source) {
        const qreal ratio = devicePixelRatioF();
        image = source.isNull()
                    ? QPixmap{}
                    : source.scaled(size() * ratio, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        image.setDevicePixelRatio(ratio);
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        PaintWholeIcon(painter, rect(), image, 6 * GameOverlayScale(window()->size()));
    }

private:
    QPixmap image;
};

VolumeBlock::VolumeBlock(QWidget* parent) : QWidget(parent), track(new VolumeTrack(252, 18, this)) {
    setStyleSheet(QStringLiteral("QWidget { background: transparent; }"));
    track->move(12, 30);
    connect(track, &QAbstractSlider::valueChanged, this, qOverload<>(&QWidget::update));
}

QAbstractSlider* VolumeBlock::Track() const {
    return track;
}

QSize VolumeBlock::sizeHint() const {
    return {12 + 252 + 12 + 44 + 12, 56};
}

void VolumeBlock::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    QFont caption = Font(11, 600);
    caption.setLetterSpacing(QFont::PercentageSpacing, 106);
    painter.setFont(caption);
    painter.setPen(Color::TextMuted());
    painter.drawText(QRect{12, 8, width() - 24, 15}, Qt::AlignVCenter,
                     InGameMenu::tr("Volume").toUpper());
    painter.setFont(Font(13, 600));
    painter.setPen(Color::Text());
    painter.drawText(QRect{12 + 252 + 12, 30, 44, 18}, Qt::AlignRight | Qt::AlignVCenter,
                     InGameMenu::tr("%1%").arg(track->value()));
}

InGameMenu::InGameMenu(const Actions& actions, QWidget* parent)
    : QWidget(parent, PopupFlags),
      popup_actions{actions.pause,   actions.restart,    actions.stop,
                    actions.capture, actions.fullscreen, actions.controls.settings},
      controls(actions.controls) {
    setObjectName(QStringLiteral("spotlightInGameMenu"));
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_NoMouseReplay);
    setStyleSheet(QStringLiteral("QWidget { background: transparent; }"));
    FadeInOnShow(this, Motion::Hover);
    setFocusPolicy(Qt::StrongFocus);

    auto* hint = new CloseHint(this);
    close_hint = hint;
    connect(hint, &QAbstractButton::clicked, this, &QWidget::hide);

    panel = new PanelFrame(26, this);
    auto* frame = new QVBoxLayout(panel);
    frame->setContentsMargins(1, 1, 1, 1);
    frame->setSpacing(0);
    scroll = new QScrollArea(panel);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setWidgetResizable(true);
    scroll->viewport()->setAutoFillBackground(false);
    frame->addWidget(scroll);
    pages = new QWidget(scroll);
    scroll->setWidget(pages);
    auto* page_layout = new QVBoxLayout(pages);
    page_layout->setContentsMargins(0, 0, 0, 0);
    page_layout->setSpacing(0);
    content = new QWidget(pages);
    page_layout->addWidget(content);
    auto* layout = new QVBoxLayout(content);
    layout->setContentsMargins(19, 17, 19, 17);
    layout->setSpacing(12);

    auto* title_row = new QHBoxLayout;
    title_row->setSpacing(12);
    art = new GameArt(content);
    title_row->addWidget(art);
    auto* names = new QVBoxLayout;
    names->setSpacing(2);
    title = Label({}, DisplayFont(19), Color::Text(), content);
    title->setWordWrap(true);
    names->addWidget(title);
    play_time = Label({}, Font(12), Color::TextSecondary(), content);
    names->addWidget(play_time);
    title_row->addLayout(names, 1);
    layout->addLayout(title_row);

    auto* tiles = new QHBoxLayout;
    tiles->setSpacing(0);
    const auto tile = [&](QAction* action, QString icon, const QString& name) {
        auto* button = new ActionTile(action, std::move(icon), name, content);
        connect(qApp, &QApplication::focusChanged, button, [this, button](QWidget*, QWidget* to) {
            if (to == button && IsBigPictureActive()) {
                scroll->verticalScrollBar()->setValue(0);
            }
        });
        const auto sync = [button, action] {
            button->setEnabled(action->isEnabled());
            button->setToolTip(action->toolTip());
            button->update();
        };
        connect(action, &QAction::changed, button, sync);
        connect(button, &QAbstractButton::clicked, this, [this, action] {
            hide();
            action->trigger();
        });
        sync();
        if (tiles->count() > 0) {
            tiles->addStretch();
        }
        tiles->addWidget(button);
        return button;
    };
    pause_tile = tile(actions.pause, QStringLiteral("pause"), tr("Pause"));
    tile(actions.restart, QStringLiteral("arrow-counter-clockwise"), tr("Restart"));
    tile(actions.stop, QStringLiteral("x"), tr("Stop"));
    tile(actions.capture, QStringLiteral("camera"), tr("Capture"));
    tile(actions.fullscreen, QStringLiteral("monitor"), tr("Fullscreen"));
    layout->addLayout(tiles);
    layout->addWidget(new Hairline(content));

    auto* performance = new MoreRow(controls.performance_overlay, false,
                                    MoreRow::Surface::PicturePerformance, content);
    connect(this, &InGameMenu::LayoutChanged, performance, &MoreRow::Sync);
    connect(performance, &QAbstractButton::clicked, controls.performance_overlay, &QAction::trigger);
    layout->addWidget(performance);

    auto* features = new QVBoxLayout;
    features->setSpacing(8);
    auto* features_label = Label(tr("On now"), Font(12, 600), Color::TextSecondary(), content);
    features->addWidget(features_label);
    auto* chips_holder = new QWidget(content);
    auto* chips = new FlowLayout(chips_holder, 6);
    const auto chip = [&](QAction* action, QString icon, const QString& name) {
        if (!action) {
            return;
        }
        auto* button = new FeatureChip(action, std::move(icon), name, chips_holder);
        const auto sync = [button, action] {
            button->setVisible(action->isEnabled());
            button->setToolTip(action->toolTip());
            button->updateGeometry();
            button->update();
        };
        connect(action, &QAction::changed, button, sync);
        connect(button, &QAbstractButton::clicked, action, &QAction::trigger);
        chips->addWidget(button);
        sync();
    };
    chip(actions.frame_gen, QStringLiteral("film-strip"), tr("Frame gen"));
    chip(actions.effects, QStringLiteral("sparkle"), tr("FX"));
    chip(actions.turbo, QStringLiteral("lightning"), tr("Turbo"));
    features->addWidget(chips_holder);
    layout->addLayout(features);
    layout->addWidget(new Hairline(content));

    auto* rows = new QVBoxLayout;
    rows->setSpacing(4);
    const auto row = [&](const QString& name, QWidget* control, QLabel** note = nullptr) {
        auto* holder = new QWidget(content);
        holder->setMinimumHeight(42);
        auto* item = new QHBoxLayout(holder);
        item->setContentsMargins(0, 0, 0, 0);
        item->setSpacing(10);
        auto* names_column = new QVBoxLayout;
        names_column->setSpacing(1);
        names_column->addStretch();
        auto* caption = Label(name, Font(14, 600), Color::Text(), holder);
        names_column->addWidget(caption);
        connect(this, &InGameMenu::LayoutChanged, holder,
                [this, holder, item, caption, control](qreal scale) {
                    holder->setMinimumHeight(qRound(42 * scale));
                    const bool dropdown =
                        IsBigPictureActive() && (control == resolution || control == frame_gen);
                    item->setSpacing(dropdown ? 0 : qRound(10 * scale));
                    item->setStretch(0, dropdown ? 0 : 1);
                    item->setStretch(1, dropdown ? 1 : 0);
                    caption->setVisible(!dropdown);
                    caption->setWordWrap(IsBigPictureActive());
                    const bool stacked = IsBigPictureActive() && width() < 370 &&
                                         (control == preset || control == console_mode);
                    item->setDirection(stacked ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
                });
        if (note) {
            *note = Label({}, Font(12, 400), Color::TextSecondary(), holder);
            names_column->addWidget(*note);
        }
        names_column->addStretch();
        item->addLayout(names_column, 1);
        control->setAccessibleName(name);
        item->addWidget(control);
        rows->addWidget(holder);
    };
    const auto dropdown = [&](const QString& name, QMenu* menu) {
        auto* button = new ValueButton(content);
        row(name, button);
        connect(button, &QAbstractButton::clicked, this,
                [this, button, menu] { OpenChoices(menu, button); });
        return button;
    };

    preset = new SegmentedControl({tr("Auto"), tr("Low"), tr("Mid"), tr("High")},
                                  SegmentedControl::Kind::Accent, 38, content);
    preset->setEnabled(false);
    preset->setToolTip(tr("Presets change resolution, which applies from the next launch. "
                          "Change them in Settings while no game runs."));
    row(tr("Preset"), preset, &preset_note);
    resolution = dropdown(tr("Resolution"), actions.controls.filter);
    frame_gen = dropdown(tr("Frame generation"), actions.controls.frame_gen);
    console_mode = new SegmentedControl({tr("Docked"), tr("Handheld")},
                                        SegmentedControl::Kind::Accent, 38, content);
    row(tr("Console mode"), console_mode);
    connect(console_mode, &SegmentedControl::CurrentChanged, this,
            [this](int index) { emit DockedChanged(index == 0); });
    volume = new VolumeControl(actions.controls.decrease_volume, actions.controls.increase_volume,
                               content);
    row(tr("Volume"), volume);
    connect(volume->track, &QAbstractSlider::valueChanged, this, &InGameMenu::VolumeChanged);
    layout->addLayout(rows);

    auto* more = new PageButton(tr("More controls"), false, content);
    more_entry = more;
    connect(more, &QAbstractButton::clicked, this, [this] { ShowMoreControls(true); });
    layout->addWidget(more);

    auto* settings = new SettingsRow(actions.controls.settings, content);
    const auto sync_settings = [settings, action = actions.controls.settings] {
        settings->setEnabled(action->isEnabled());
        settings->update();
    };
    connect(actions.controls.settings, &QAction::changed, settings, sync_settings);
    sync_settings();
    connect(settings, &QAbstractButton::clicked, this, [this, action = actions.controls.settings] {
        hide();
        action->trigger();
    });
    layout->addWidget(settings);

    auto* exit_bp = new PageButton(tr("Exit Big Picture Mode"), false, content);
    exit_bp->setObjectName(QStringLiteral("spotlightInGameExitBigPicture"));
    connect(exit_bp, &QAbstractButton::clicked, this, [this] {
        hide();
        emit ExitBigPictureRequested();
    });
    exit_bp->hide();
    exit_big_picture_row = exit_bp;
    layout->addWidget(exit_bp);

    connect(this, &InGameMenu::LayoutChanged, this,
            [this, layout, title_row, features, chips, rows](qreal scale) {
                const int side = qRound(19 * scale);
                const int pad = qRound(17 * scale);
                layout->setContentsMargins(side, pad, side, pad);
                layout->setSpacing(qRound(12 * scale));
                title_row->setSpacing(qRound(12 * scale));
                art->setFixedSize(QSize{52, 52} * scale);
                features->setSpacing(qRound(8 * scale));
                chips->setSpacing(qRound(6 * scale));
                rows->setSpacing(qRound(4 * scale));
                for (auto* segments : {preset, console_mode}) {
                    segments->SetControlHeight(qRound(38 * scale));
                }
            });

    cue_bar = new BigPictureCueBar(this);
    UpdateCues();
}

void InGameMenu::Open(QWidget* anchor, const QKeySequence& shortcut, const QPixmap& icon,
                      const QString& name, const QString& played, bool paused) {
    if (parentWidget() != anchor->window()) {
        setParent(anchor->window(), PopupFlags);
        setAttribute(Qt::WA_TranslucentBackground);
    }
    setGeometry(QRect{anchor->mapToGlobal(QPoint{}), anchor->size()});
    const auto factor = FormFactorForSize(size());
    const bool phone = factor == BigPictureFormFactor::Phone;
    menu_scale = phone ? std::clamp((width() - 40) / 350.0, 0.8, 1.0) : GameOverlayScale(size());
    emit LayoutChanged(menu_scale);
    ConfigureScrollArea(scroll);
    if (IsBigPictureActive() && !preset->graphicsEffect()) {
        auto* dim = new QGraphicsOpacityEffect(preset);
        dim->setOpacity(0.45);
        preset->setGraphicsEffect(dim);
    } else if (!IsBigPictureActive()) {
        preset->setGraphicsEffect(nullptr);
    }
    menu_shortcut = shortcut;
    close_hint->setFocusPolicy(IsBigPictureActive() ? Qt::NoFocus : Qt::TabFocus);
    static_cast<CloseHint*>(close_hint)->SetKey(ShortcutText(shortcut));
    art->SetImage(icon);
    title->setText(name);
    play_time->setText(played);
    play_time->setVisible(!played.isEmpty());
    static_cast<ActionTile*>(pause_tile)
        ->SetIcon(paused ? QStringLiteral("play") : QStringLiteral("pause"));
    QString pause_text = popup_actions[0]->text();
    pause_tile->setAccessibleName(pause_text.remove(QLatin1Char('&')));
    static_cast<ActionTile*>(pause_tile)->setText(pause_text);

    const int margin = qRound(20 * menu_scale);
    close_hint->move(margin, phone ? 47 : margin);
    const int panel_width = std::min(qRound(420 * menu_scale), anchor->width() - 2 * margin);
    const int left = anchor->width() - panel_width - margin;
    const int top = left < close_hint->width() + 2 * margin
                        ? close_hint->y() + close_hint->height() + margin
                        : margin;
    exit_big_picture_row->setVisible(IsBigPictureActive());
    panel_limit = std::max(anchor->height() - top - margin, 0);
    UpdateCues();
    if (IsBigPictureActive() && cue_bar->geometry().right() >= left) {
        panel_limit = std::max(0, panel_limit - cue_bar->height() - margin / 2);
    }
    panel->setGeometry(left, top, panel_width,
                       std::min(PageHeight(*pages, panel_width - 2) + 2, panel_limit));
    scroll->verticalScrollBar()->setValue(0);
    show();
    raise();
    activateWindow();
    if (IsBigPictureActive() && pause_tile != nullptr) {
        setAttribute(Qt::WA_KeyboardFocusChange, true);
        pause_tile->setFocus(Qt::TabFocusReason);
    } else {
        setFocus(Qt::PopupFocusReason);
    }
}

void InGameMenu::SetSummary(const InGameSummary& summary_) {
    summary = summary_;
    if (more_page) {
        more_accuracy->SetValue(summary.accuracy);
        more_anti_aliasing->SetValue(summary.anti_aliasing);
    }
    resolution->SetValue(summary.resolution.isEmpty()
                             ? summary.filter
                             : tr("%1 · %2").arg(summary.resolution, summary.filter));
    frame_gen->SetValue(summary.frame_gen);
    const QString scope = summary.preset_global ? tr("Global") : tr("This game");
    preset_note->setText(summary.preset < 0 ? tr("%1 · Custom").arg(scope) : scope);
    const QSignalBlocker blocker(preset);
    preset->SetCurrentIndex(summary.preset);
}

void InGameMenu::SetConsoleMode(bool docked) {
    const QSignalBlocker blocker(console_mode);
    console_mode->SetCurrentIndex(docked ? 0 : 1);
}

void InGameMenu::SetVolume(int value, bool muted) {
    volume->Set(value, muted);
}

void InGameMenu::paintEvent(QPaintEvent*) {
    QPainter(this).fillRect(
        rect(), Color::WithAlpha(Color::DialogScrim(), IsBigPictureActive() ? 0x99 : 0x59));
}

void InGameMenu::UpdateCues() {
    const auto factor = FormFactorForSize(size());
    const int margin = qRound(20 * menu_scale);
    const bool nested = choices || (more_page && !more_page->isHidden());
    cue_bar->SetCues({
        {ControllerGlyph::Dpad, tr("Move")},
        {ControllerGlyph::A, tr("Select")},
        {ControllerGlyph::B, nested ? tr("Back") : tr("Close")},
    });
    cue_bar->SetFormFactor(factor == BigPictureFormFactor::Phone ? BigPictureFormFactor::Tablet
                                                                : factor);
    cue_bar->SetScale(BigPictureTvScale(size()));
    const QSize cue_size = cue_bar->sizeHint();
    cue_bar->setGeometry(margin, height() - margin - cue_size.height(), cue_size.width(),
                         cue_size.height());
    cue_bar->setVisible(factor != BigPictureFormFactor::Desktop);
    cue_bar->raise();
}

void InGameMenu::hideEvent(QHideEvent* event) {
    QWidget::hideEvent(event);
    CloseChoices();
    if (more_page && !more_page->isHidden()) {
        more_back->hide();
        panel->layout()->setContentsMargins(1, 1, 1, 1);
        more_page->hide();
        content->show();
    }
    emit Dismissed();
}

void InGameMenu::ShowMoreControls(bool show) {
    const bool keyboard = IsBigPictureActive() || (show ? more_entry : more_back)->hasFocus();
    if (show && !more_page) {
        BuildMoreControls();
        emit LayoutChanged(menu_scale);
    }
    if (show) {
        for (QMenu* menu : {controls.effects, controls.audio, controls.speed, controls.session}) {
            if (menu) {
                emit menu->aboutToShow();
            }
        }
        for (QWidget* row : more_rows) {
            static_cast<MoreRow*>(row)->Sync();
        }
    }
    content->setVisible(!show);
    more_page->setVisible(show);
    const bool pinned = show && IsBigPictureActive();
    if (show) {
        auto* target = pinned ? panel : more_page;
        static_cast<QVBoxLayout*>(target->layout())->insertWidget(0, more_back);
    }
    more_back->setVisible(show);
    const int pad = pinned ? qRound(16 * menu_scale) : 0;
    panel->layout()->setContentsMargins(1, pad + 1, 1, 1);
    const int header = pinned ? more_back->height() + pad : 0;
    panel->resize(panel->width(),
                  std::min(PageHeight(*pages, panel->width() - 2) + 2 + header, panel_limit));
    UpdateCues();
    scroll->verticalScrollBar()->setValue(0);
    if (keyboard) {
        (show ? more_back : more_entry)->setFocus(Qt::TabFocusReason);
        if (!show && IsBigPictureActive()) {
            scroll->ensureWidgetVisible(more_entry);
        }
    } else {
        setFocus(Qt::OtherFocusReason);
    }
}

void InGameMenu::BuildMoreControls() {
    more_page = new QWidget(pages);
    pages->layout()->addWidget(more_page);
    auto* layout = new QVBoxLayout(more_page);
    layout->setContentsMargins(16 - RowInset, 16, 16 - RowInset, 16);
    layout->setSpacing(0);
    connect(this, &InGameMenu::LayoutChanged, more_page, [layout](qreal scale) {
        const int side = qRound(((IsBigPictureActive() ? 19 : 16) - RowInset) * scale);
        const int pad = qRound(16 * scale);
        layout->setContentsMargins(side, pad, side, pad);
    });
    auto* back = new PageButton(tr("More controls"), true, more_page);
    more_back = back;
    connect(back, &QAbstractButton::clicked, this, [this] { ShowMoreControls(false); });
    layout->addWidget(back);

    const auto dropdown = [&](const QString& name, QMenu* menu) {
        auto* holder = new QWidget(more_page);
        holder->setFixedHeight(28 + 9);
        auto* item = new QHBoxLayout(holder);
        item->setContentsMargins(RowInset, 0, RowInset, 0);
        item->setSpacing(12);
        auto* caption = Label(name, Font(13), Color::Text(), holder);
        item->addWidget(caption, 1);
        auto* button = new ValueButton(holder, true);
        button->setAccessibleName(name);
        item->addWidget(button);
        connect(button, &QAbstractButton::clicked, this,
                [this, button, menu] { OpenChoices(menu, button); });
        connect(this, &InGameMenu::LayoutChanged, holder, [holder, item, caption](qreal scale) {
            caption->setVisible(!IsBigPictureActive());
            item->setStretch(1, IsBigPictureActive() ? 1 : 0);
            holder->setFixedHeight(IsBigPictureActive() ? qRound(48 * scale) : 37);
            const int side = qRound(RowInset * scale);
            item->setContentsMargins(side, 0, side, 0);
        });
        layout->addWidget(holder);
        return button;
    };
    more_accuracy = dropdown(tr("GPU accuracy"), controls.accuracy);
    more_anti_aliasing = dropdown(tr("Anti-aliasing"), controls.anti_aliasing);
    more_accuracy->SetValue(summary.accuracy);
    more_anti_aliasing->SetValue(summary.anti_aliasing);

    using Surface = MoreRow::Surface;
    const auto add_row = [&](QAction* action, bool keep_open, bool caret,
                             Surface surface = Surface::Both) {
        auto* row = new MoreRow(action, caret, surface, more_page);
        more_rows.push_back(row);
        connect(row, &QAbstractButton::clicked, this, [this, action, keep_open] {
            if (!keep_open || action->text().endsWith(QChar(0x2026))) {
                hide();
            }
            action->trigger();
        });
        layout->addWidget(row);
    };
    const auto section = [&](const QString& name, QMenu* menu, bool keep_open) {
        if (!menu) {
            return;
        }
        auto* label = Label(name, Font(12, 600), Color::TextSecondary(), more_page);
        label->setFixedHeight(16 + 9);
        label->setContentsMargins(RowInset, 0, RowInset, 0);
        connect(this, &InGameMenu::LayoutChanged, label, [label](qreal scale) {
            label->setFixedHeight(IsBigPictureActive() ? qRound(32 * scale) : 25);
            const int side = qRound(RowInset * scale);
            label->setContentsMargins(side, 0, side, 0);
        });
        layout->addWidget(label);
        for (QAction* action : menu->actions()) {
            if (!action->isSeparator() && !action->menu() &&
                !qobject_cast<QWidgetAction*>(action)) {
                add_row(action, keep_open || action->isCheckable(),
                        menu == controls.effects ||
                            (menu == controls.session && action->isEnabled()));
            }
        }
    };
    section(tr("Post-processing"), controls.effects, true);
    section(tr("Audio"), controls.audio, true);
    section(tr("Emulation speed"), controls.speed, true);
    add_row(controls.rescan, false, true);
    add_row(controls.performance_overlay, true, false, Surface::Desktop);
    for (auto* action : {controls.amiibo, controls.report_bug, controls.tas_record}) {
        if (action) {
            add_row(action, false, true, Surface::Picture);
        }
    }
    section(tr("Session status"), controls.session, false);
}

void InGameMenu::OpenChoices(QMenu* menu, ValueButton* button) {
    if (!IsBigPictureActive()) {
        PopupMenu(menu, button);
        return;
    }
    emit menu->aboutToShow();
    auto* overlay = new ChoiceSheet(this);
    choices = overlay;
    choice_origin = button;
    UpdateCues();
    panel->setEnabled(false);
    close_hint->setEnabled(false);
    const auto factor = FormFactorForSize(size());
    const bool phone = factor == BigPictureFormFactor::Phone;
    const bool tv = factor == BigPictureFormFactor::TV;
    const qreal scale = tv ? BigPictureTvScale(size()) : 1.0;
    const int sheet_width = phone ? width() : tv ? qRound(680 * scale) : 420;
    const int side = phone ? 12 : tv ? qRound(40 * scale) : 24;
    const int top = phone ? 23 : tv ? qRound(44 * scale) : 28;
    const int bottom = cue_bar->geometry().right() >= width() - sheet_width
                           ? height() - cue_bar->y() + 8
                           : 24;
    const int row_height = tv ? qRound(56 * scale) : 46;
    const int pixels = tv ? qRound(22 * scale) : 16;
    overlay->phone = phone;
    auto* area = new QScrollArea(overlay);
    area->setFrameShape(QFrame::NoFrame);
    area->setWidgetResizable(true);
    area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    area->setFocusPolicy(Qt::NoFocus);
    area->viewport()->setAutoFillBackground(false);
    ConfigureScrollArea(area);
    auto* body = new QWidget(area);
    area->setWidget(body);
    auto* layout = new QVBoxLayout(body);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(4);
    layout->setAlignment(Qt::AlignTop);
    const bool from_more = more_page && more_page->isVisible();
    using Kind = ChoiceButton::Kind;
    auto* back =
        new ChoiceButton(from_more ? tr("In-game menu › More controls") : tr("In-game menu"),
                         Kind::Back, tv ? qRound(18 * scale) : 13, body);
    back->setFixedHeight(tv ? qRound(30 * scale) : 25);
    connect(back, &QAbstractButton::clicked, this, &InGameMenu::CloseChoices);
    layout->addWidget(back);
    const auto heading =
        menu == controls.filter ? tr("Resolution · Scaling filter") : button->accessibleName();
    auto* caption = Label(heading,
                          DisplayFont(tv      ? qRound(32 * scale)
                                      : phone ? 20
                                              : 22),
                          Color::Text(), body);
    caption->setWordWrap(true);
    layout->addWidget(caption);
    layout->addSpacing(tv ? qRound(16 * scale) : 8);
    auto* grid = new QGridLayout;
    grid->setVerticalSpacing(2);
    grid->setHorizontalSpacing(12);
    layout->addLayout(grid);
    QList<QAction*> actions;
    for (auto* action : menu->actions()) {
        if (action->isVisible()) {
            actions.push_back(action);
        }
    }
    const bool split = menu == controls.filter && sheet_width >= 350;
    const int rows =
        split ? (static_cast<int>(actions.size()) + 1) / 2 : static_cast<int>(actions.size());
    QWidget* focus = back;
    for (int index = 0; index < actions.size(); ++index) {
        QAction* action = actions[index];
        if (action->isSeparator()) {
            grid->addWidget(new Hairline(body), index, 0);
            continue;
        }
        const auto name = action->text().section(QLatin1Char('\t'), 0, 0).remove(QLatin1Char('&'));
        const Kind kind = !action->isCheckable()       ? Kind::Action
                          : menu == controls.frame_gen ? Kind::Check
                                                       : Kind::Radio;
        auto* option = new ChoiceButton(name, kind, pixels, body);
        option->setFixedHeight(row_height);
        option->setToolTip(action->toolTip());
        option->setCheckable(action->isCheckable());
        const auto sync = [option, action] {
            option->setChecked(action->isChecked());
            option->setEnabled(action->isEnabled());
            option->setVisible(action->isVisible());
        };
        connect(action, &QAction::changed, option, sync);
        sync();
        connect(option, &QAbstractButton::clicked, this, [this, action] {
            CloseChoices();
            action->trigger();
        });
        grid->addWidget(option, index % rows, index / rows);
        if (action->isEnabled() && (focus == back || action->isChecked())) {
            focus = option;
        }
        if (controls.flyhigh_settings && controls.flyhigh_settings->parent() == action) {
            auto* gear =
                new ChoiceButton(controls.flyhigh_settings->text(), Kind::Gear, pixels, body);
            gear->setFixedSize(row_height, row_height);
            gear->setEnabled(controls.flyhigh_settings->isEnabled());
            connect(gear, &QAbstractButton::clicked, this, [this] {
                hide();
                controls.flyhigh_settings->trigger();
            });
            grid->addWidget(gear, index, 1);
        }
    }
    grid->setColumnStretch(0, 1);
    if (split) {
        grid->setColumnStretch(1, 1);
    }
    const int sheet_height =
        phone ? std::min(height() - 44, body->sizeHint().height() + top + bottom) : height();
    overlay->sheet = {width() - sheet_width, height() - sheet_height, sheet_width, sheet_height};
    area->setGeometry(overlay->sheet.adjusted(side, top, -side, -bottom));
    overlay->show();
    focus->setFocus(Qt::TabFocusReason);
    area->ensureWidgetVisible(focus);
}

void InGameMenu::CloseChoices() {
    if (!choices) {
        return;
    }
    choices->hide();
    choices->deleteLater();
    choices = nullptr;
    UpdateCues();
    panel->setEnabled(true);
    close_hint->setEnabled(true);
    if (isVisible()) {
        choice_origin->setFocus(Qt::TabFocusReason);
        scroll->ensureWidgetVisible(choice_origin);
    }
}

bool InGameMenu::IsCloseKey(const QKeyEvent& event) const {
    return event.key() == Qt::Key_Escape ||
           menu_shortcut.matches(QKeySequence(event.keyCombination())) == QKeySequence::ExactMatch;
}

QAction* InGameMenu::ActionForKey(const QKeyEvent& event) const {
    const auto key = QKeySequence(event.keyCombination());
    for (auto* action : popup_actions) {
        if (action->isEnabled() && action->shortcut().matches(key) == QKeySequence::ExactMatch) {
            return action;
        }
    }
    return nullptr;
}

void InGameMenu::mousePressEvent(QMouseEvent* event) {
    if (choices) {
        if (!static_cast<ChoiceSheet*>(choices)->sheet.contains(event->position().toPoint())) {
            CloseChoices();
        }
    } else if (!panel->geometry().contains(event->position().toPoint())) {
        hide();
    }
    event->accept();
}

void InGameMenu::keyPressEvent(QKeyEvent* event) {
    if (choices && (event->key() == Qt::Key_Backspace || event->key() == Qt::Key_Escape)) {
        event->accept();
        CloseChoices();
        return;
    }
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        if (auto* button = qobject_cast<QAbstractButton*>(focusWidget())) {
            event->accept();
            button->click();
            return;
        }
    }
    if ((event->key() == Qt::Key_Backspace ||
         (IsBigPictureActive() && event->key() == Qt::Key_Escape)) &&
        more_page && more_page->isVisible()) {
        event->accept();
        ShowMoreControls(false);
        return;
    }
    if (IsCloseKey(*event)) {
        event->accept();
        hide();
        return;
    }
    if (auto* action = ActionForKey(*event)) {
        event->accept();
        hide();
        action->trigger();
        return;
    }
    QWidget::keyPressEvent(event);
}

bool InGameMenu::event(QEvent* event) {
    if (event->type() == QEvent::ShortcutOverride) {
        const auto& key = *static_cast<QKeyEvent*>(event);
        if (IsCloseKey(key) || ActionForKey(key)) {
            event->accept();
            return true;
        }
    }
    return QWidget::event(event);
}

} // namespace Spotlight
