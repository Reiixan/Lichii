// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <utility>
#include <vector>
#include <QAbstractButton>
#include <QAbstractItemView>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTimeEdit>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFocusEvent>
#include <QFontMetrics>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScrollBar>
#include <QScroller>
#include <QSet>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QTabWidget>
#include <QTextDocumentFragment>
#include <QTimer>
#include <QVBoxLayout>
#include "common/settings.h"
#include "lichii/configuration/configuration_shared.h"
#include "lichii/configuration/shared_widget.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/dither.h"
#include "lichii/spotlight/settings_metrics.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/top_bar.h"
#include "lichii/spotlight/widgets.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/util/vk.h"

namespace Spotlight {

namespace SettingsColor {
QColor Green() {
    return Color::Success();
}
QColor Gold() {
    return Color::Warning();
}
QColor Blue() {
    return Color::Info();
}
QColor Lavender() {
    return Color::Purple();
}
} // namespace SettingsColor

namespace {

constexpr int GroupRadius = 15;

class Surface final : public QWidget {
public:
    Surface(QColor fill_, int radius_, QColor border_ = Qt::transparent)
        : fill{fill_}, border{border_}, radius{radius_} {
        setProperty("spotlightTransparent", true);
    }
    /// Follows the background brightness, which can change while the surface is shown.
    Surface(Color::Source source_, int radius_) : Surface(source_(), radius_) {
        source = source_;
    }

    /// Draws the accent ring along the surface's radius while `field` has focus. A style sheet
    /// border on the field itself clips at the corners of a radius this large.
    void RingOnFocus(QWidget* field) {
        focus_field = field;
        field->installEventFilter(this);
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (watched == focus_field &&
            (event->type() == QEvent::FocusIn || event->type() == QEvent::FocusOut)) {
            update();
        }
        return QWidget::eventFilter(watched, event);
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        if (radius == 0 && !border.alpha()) {
            painter.fillRect(rect(), source ? source() : fill);
            return;
        }
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setBrush(source ? source() : fill);
        const QColor pen = focus_field && focus_field->hasFocus() ? Color::Accent() : border;
        painter.setPen(pen.alpha() == 0 ? QPen(Qt::NoPen) : QPen(pen));
        const int corner = IsBigPictureActive() && focus_field ? height() / 2
                           : IsBigPictureActive() && radius == GroupRadius
                               ? SettingsMetrics(this).Px(30, 20, 18)
                               : radius;
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), corner, corner);
    }

private:
    QColor fill;
    Color::Source source = nullptr;
    QColor border;
    int radius;
    QWidget* focus_field = nullptr;
};

class SettingsBackdrop final : public QWidget {
public:
    static QLinearGradient Fill(QSize size) {
        QLinearGradient fill(0, 0, size.width() * 0.3, size.height());
        fill.setColorAt(0, Color::SettingsTop());
        fill.setColorAt(1, Color::SettingsBottom());
        return fill;
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        const QColor top = Color::SettingsTop();
        const QColor bottom = Color::SettingsBottom();
        backdrop.Draw(painter, {top, bottom},
                      [&](QPainter& image) { image.fillRect(rect(), Fill(size())); });
    }

private:
    DitheredBackdrop backdrop{this};
};

/// Fades rows and tabs into the backdrop at an end that scrolls on, instead of cutting them off.
class ScrollFade final : public QWidget {
public:
    static int Depth(const SettingsMetrics& m) {
        return m.Px(32, 24, 20);
    }

    ScrollFade(QScrollArea* area, QWidget* backdrop_, Qt::Orientation orientation_)
        : QWidget(area), viewport{area->viewport()}, backdrop{backdrop_},
          bar{orientation_ == Qt::Vertical ? area->verticalScrollBar()
                                           : area->horizontalScrollBar()},
          orientation{orientation_} {
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setProperty("spotlightTransparent", true);
        connect(bar, &QScrollBar::valueChanged, this, qOverload<>(&QWidget::update));
        connect(bar, &QScrollBar::rangeChanged, this, qOverload<>(&QWidget::update));
        viewport->installEventFilter(this);
        setGeometry(viewport->geometry());
    }

protected:
    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::Resize || event->type() == QEvent::Move) {
            setGeometry(viewport->geometry());
            raise();
        }
        return false;
    }

    void paintEvent(QPaintEvent*) override {
        const int depth = Depth(SettingsMetrics(this));
        const bool vertical = orientation == Qt::Vertical;
        QPainter painter(this);
        for (const bool start : {true, false}) {
            const int beyond =
                start ? bar->value() - bar->minimum() : bar->maximum() - bar->value();
            if (beyond <= 0) {
                continue;
            }
            QRect strip = rect();
            if (vertical) {
                strip.setHeight(depth);
                strip.moveTop(start ? 0 : height() - depth);
            } else {
                strip.setWidth(depth);
                strip.moveLeft(start ? 0 : width() - depth);
            }
            const qreal dpr = devicePixelRatioF();
            QPixmap fade(strip.size() * dpr);
            fade.setDevicePixelRatio(dpr);
            fade.fill(Qt::transparent);
            QPainter image(&fade);
            const QRect local(QPoint{}, strip.size());
            const QPoint origin = mapTo(backdrop, strip.topLeft());
            image.setBrushOrigin(-origin);
            image.fillRect(local, SettingsBackdrop::Fill(backdrop->size()));
            QLinearGradient mask(0, 0, vertical ? 0 : depth, vertical ? depth : 0);
            const auto edge = QColor::fromRgbF(0, 0, 0, std::min(1.f, float(beyond) / depth));
            mask.setColorAt(start ? 0 : 1, edge);
            mask.setColorAt(start ? 1 : 0, Qt::transparent);
            image.setCompositionMode(QPainter::CompositionMode_DestinationIn);
            image.setBrushOrigin(0, 0);
            image.fillRect(local, mask);
            image.end();
            painter.drawPixmap(strip.topLeft(), fade);
        }
    }

private:
    QWidget* viewport;
    QWidget* backdrop;
    QScrollBar* bar;
    Qt::Orientation orientation;
};

class IconTile final : public QWidget {
public:
    IconTile(QString icon_, QColor color_) : icon{std::move(icon_)}, color{color_} {
        setFixedSize(40, 40);
        setProperty("spotlightTransparent", true);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(Color::Fill());
        painter.drawRoundedRect(rect(), Radius::Row, Radius::Row);
        painter.drawPixmap(10, 10, IconPixmap(icon, 20, color, devicePixelRatioF()));
    }

private:
    QString icon;
    QColor color;
};

bool KeyboardFocusWithin(const QWidget* widget) {
    const auto* focused = QApplication::focusWidget();
    return focused != nullptr && widget->isAncestorOf(focused) &&
           widget->window()->testAttribute(Qt::WA_KeyboardFocusChange);
}

class SettingsRow final : public QWidget {
public:
    SettingsRow() {
        setAttribute(Qt::WA_Hover);
        connect(qApp, &QApplication::focusChanged, this, [this](QWidget* old, QWidget* current) {
            if ((old && isAncestorOf(old)) || (current && isAncestorOf(current))) {
                update();
            }
        });
    }

    void SetRowAction(QAbstractButton* action) {
        row_action = action;
        setCursor(action != nullptr ? Qt::PointingHandCursor : Qt::ArrowCursor);
    }

    void SetContent(QLabel* title, QLabel* description, QWidget* editor) {
        name = title;
        detail = description;
        control = editor;
    }

    QSize minimumSizeHint() const override {
        auto result = QWidget::minimumSizeHint();
        if (IsBigPictureActive()) {
            result.setWidth(0);
        }
        return result;
    }

protected:
    void showEvent(QShowEvent* event) override {
        QWidget::showEvent(event);
        if (IsBigPictureActive()) {
            FitContent();
        }
    }

    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        if (IsBigPictureActive() && name) {
            FitContent();
        }
    }

    bool event(QEvent* event) override {
        if (event->type() == QEvent::LayoutRequest && name && IsBigPictureActive() && isVisible()) {
            WrapControl();
        }
        return QWidget::event(event);
    }

    void enterEvent(QEnterEvent*) override { update(); }
    void leaveEvent(QEvent*) override { update(); }

    void mousePressEvent(QMouseEvent* event) override {
        if (row_action != nullptr && row_action->isEnabled() &&
            event->button() == Qt::LeftButton) {
            row_pressed = true;
            event->accept();
            return;
        }
        QWidget::mousePressEvent(event);
    }

    void mouseReleaseEvent(QMouseEvent* event) override {
        if (row_pressed && event->button() == Qt::LeftButton) {
            row_pressed = false;
            if (row_action != nullptr && row_action->isEnabled() &&
                rect().contains(event->position().toPoint())) {
                row_action->click();
            }
            event->accept();
            return;
        }
        QWidget::mouseReleaseEvent(event);
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        const bool focused = KeyboardFocusWithin(this);
        if (focused || underMouse()) {
            painter.setRenderHint(QPainter::Antialiasing);
            painter.setPen(focused ? QPen(Color::Accent(), IsBigPictureActive() ? 3 : 2)
                                   : QPen(Qt::NoPen));
            painter.setBrush(focused ? Color::AccentSoft() : Color::FillFaint());
            painter.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), Radius::Panel,
                                    Radius::Panel);
        }
        if (!focused && PreviousRow() != nullptr) {
            const int pad = IsBigPictureActive() ? SettingsMetrics(this).Px(18, 11, 12) : 0;
            painter.fillRect(QRect(pad, 0, width() - 2 * pad, 1), Color::Divider());
        }
    }

private:
    void FitContent();
    void WrapControl();

    QLabel* name = nullptr;
    QLabel* detail = nullptr;
    QWidget* control = nullptr;
    QSize styled_size;

    const QWidget* PreviousRow() const {
        const auto* layout = parentWidget()->layout();
        for (int i = layout->indexOf(this) - 1; i >= 0; --i) {
            auto* previous = layout->itemAt(i)->widget();
            if (previous != nullptr && !previous->isHidden()) {
                return previous;
            }
        }
        return nullptr;
    }

    QPointer<QAbstractButton> row_action;
    bool row_pressed = false;
};

class RowCopy final : public QAbstractButton {
protected:
    void paintEvent(QPaintEvent*) override {}
};

class SettingsScope final : public QAbstractButton {
public:
    explicit SettingsScope(const QString& title) {
        setText(title);
        setFont(Font(14, 500));
        setFixedHeight(40);
        setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setAttribute(Qt::WA_Hover);
    }

    QSize sizeHint() const override {
        if (IsBigPictureActive()) {
            return {std::min(height() * 6, fontMetrics().horizontalAdvance(text()) + 2) +
                        ChromeWidth(),
                    height()};
        }
        return {std::min(200, fontMetrics().horizontalAdvance(text()) + 2) + ChromeWidth(), 40};
    }

    QSize minimumSizeHint() const override {
        return {ChromeWidth(), IsBigPictureActive() ? height() : 40};
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        if (IsBigPictureActive()) {
            const auto dpr = devicePixelRatioF();
            const int h = height();
            const int badge = qRound(h * .72);
            const int inset = (h - badge) / 2;
            const int arrow = h / 3;
            painter.setBrush(underMouse() ? Color::ControlHover() : Color::Fill());
            painter.setPen(HasKeyboardFocus(this) ? QPen(Color::Accent(), 2)
                                                  : QPen(Color::Stroke()));
            painter.drawRoundedRect(rect().adjusted(1, 1, -1, -1), h / 2, h / 2);
            if (icon().isNull()) {
                painter.setPen(Qt::NoPen);
                painter.setBrush(Color::Control());
                painter.drawEllipse(QRect(inset, inset, badge, badge));
                painter.drawPixmap(h / 4, h / 4, IconPixmap(u"globe", h / 2, Color::Text(), dpr));
            } else {
                icon().paint(&painter, inset, inset, badge, badge);
            }
            painter.setPen(Color::Text());
            const QRect label(h + 2, 0, width() - ChromeWidth(), h);
            painter.drawText(label, Qt::AlignLeft | Qt::AlignVCenter,
                             fontMetrics().elidedText(text(), Qt::ElideRight, label.width()));
            painter.drawPixmap(width() - 2 * arrow, (h - arrow) / 2,
                               IconPixmap(u"caret-down", arrow, Color::TextSoft(), dpr));
            return;
        }
        painter.setPen(HasKeyboardFocus(this) ? QPen(Color::Accent()) : QPen(Qt::NoPen));
        painter.setBrush(underMouse() ? Color::ControlHover() : Color::Control());
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 20, 20);
        const qreal dpr = devicePixelRatioF();
        const auto ink = Color::TextSecondary();
        if (icon().isNull()) {
            painter.drawPixmap(12, 11, IconPixmap(u"globe", 18, ink, dpr));
        } else {
            icon().paint(&painter, 12, 4, 32, 32);
        }
        painter.setPen(Color::Text());
        const int available = width() - ChromeWidth();
        painter.drawText(rect().adjusted(ChromeWidth() - 35, 0, -35, 0),
                         Qt::AlignLeft | Qt::AlignVCenter,
                         fontMetrics().elidedText(text(), Qt::ElideRight, available));
        painter.drawPixmap(width() - 26, 13, IconPixmap(u"caret-down", 14, ink, dpr));
    }

private:
    int ChromeWidth() const {
        if (IsBigPictureActive()) {
            return height() * 2;
        }
        return 12 + (icon().isNull() ? 18 : 32) + 9 + 9 + 14 + 12;
    }
};

class HeaderAction final : public QAbstractButton {
public:
    enum class Kind { Library, Reset, Link };

    HeaderAction(const QString& title, Kind kind_) : kind{kind_} {
        setText(title);
        setToolTip(title);
        setFont(kind == Kind::Link ? Font(13, 500) : Font(14, 400));
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setAttribute(Qt::WA_Hover);
        setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    }

    QSize sizeHint() const override {
        if (IsBigPictureActive()) {
            const SettingsMetrics m(this);
            const int h = kind == Kind::Reset  ? m.Px(54, 36, 36)
                          : kind == Kind::Link ? m.Px(28, 22, 24)
                                               : m.Px(34, 24, 40);
            const int extra = kind == Kind::Reset  ? h + h / 2
                              : kind == Kind::Link ? m.Px(29, 23, 23) + RingPad(m) * 4 / 3
                                                   : m.Px(34, 23, 27) + RingPad(m);
            return {fontMetrics().horizontalAdvance(text()) + extra, h};
        }
        const int glyph = kind == Kind::Library ? 41 : kind == Kind::Link ? 21 : 25;
        return {fontMetrics().horizontalAdvance(text()) + glyph + 2, kind == Kind::Link ? 22 : 32};
    }

    QSize minimumSizeHint() const override {
        return {32, sizeHint().height()};
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const bool link = kind == Kind::Link;
        const auto ink = !isEnabled()   ? Color::TextDisabled()
                         : underMouse() ? Color::Text()
                         : link         ? Color::Accent()
                                        : Color::TextSecondary();
        const auto dpr = devicePixelRatioF();
        if (IsBigPictureActive()) {
            const bool reset = kind == Kind::Reset;
            const int glyph =
                SettingsMetrics(this).Px(link ? 16 : 23, link ? 12 : 16, link ? 12 : 18);
            const bool icon_only = reset && width() <= height();
            const int pad = RingPad(SettingsMetrics(this));
            const int x = link ? width() - glyph - pad / 3 : !reset ? 0 : (height() - glyph) / 2;
            painter.setPen(HasKeyboardFocus(this) ? QPen(Color::Accent(), 2)
                           : reset                ? QPen(Color::Stroke())
                                                  : QPen(Qt::NoPen));
            if (reset) {
                painter.setBrush(underMouse() ? Color::ControlHover() : Color::Control());
            }
            painter.drawRoundedRect(rect().adjusted(1, 1, -1, -1), height() / 2, height() / 2);
            const auto tint = !isEnabled() ? Color::TextFaint()
                              : reset      ? Color::Text()
                              : link       ? Color::AccentLight()
                                           : Color::TextSoft();
            const auto icon = link    ? u"caret-right"
                              : reset ? u"arrow-counter-clockwise"
                                      : u"caret-left";
            painter.drawPixmap(x, (height() - glyph) / 2, IconPixmap(icon, glyph, tint, dpr));
            if (!icon_only) {
                painter.setPen(tint);
                const QRect label = rect().adjusted(link ? pad : x + glyph + glyph / 3, 0,
                                                    link ? x - 3 - width() : 0, 0);
                painter.drawText(label, Qt::AlignLeft | Qt::AlignVCenter,
                                 fontMetrics().elidedText(text(), Qt::ElideRight, label.width()));
            }
            return;
        }
        painter.setPen(HasKeyboardFocus(this) ? QPen(Color::Accent()) : QPen(Qt::NoPen));
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 6, 6);
        auto label = rect();
        if (kind == Kind::Library) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(Color::Fill());
            painter.drawEllipse(QRect(0, 0, 32, 32));
            painter.drawPixmap(8, 8, IconPixmap(u"caret-left", 16, ink, dpr));
            label.adjust(41, 0, 0, 0);
        } else if (link) {
            painter.drawPixmap(width() - 15, 3, IconPixmap(u"caret-right", 15, ink, dpr));
            label.adjust(0, 0, -21, 0);
        } else {
            const int x = width() <= 32 ? (width() - 18) / 2 : 0;
            painter.drawPixmap(x, 7, IconPixmap(u"arrow-counter-clockwise", 18, ink, dpr));
            label.adjust(25, 0, 0, 0);
        }
        painter.setPen(ink);
        painter.drawText(label, Qt::AlignLeft | Qt::AlignVCenter,
                         fontMetrics().elidedText(text(), Qt::ElideRight, label.width()));
    }

private:
    /// Keeps the focus ring clear of the text where the button has no fill of its own.
    static int RingPad(const SettingsMetrics& m) {
        return m.Px(15, 10, 10);
    }

    Kind kind;
};

class NavigationButton final : public QAbstractButton {
public:
    NavigationButton(const QString& title, QString icon_, QColor icon_color_)
        : icon{std::move(icon_)}, icon_color{icon_color_} {
        setText(title);
        setCheckable(true);
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setFixedHeight(40);
    }

protected:
    void focusInEvent(QFocusEvent* event) override {
        keyboard_focus = event->reason() != Qt::MouseFocusReason;
        QAbstractButton::focusInEvent(event);
    }

    void mousePressEvent(QMouseEvent* event) override {
        keyboard_focus = false;
        QAbstractButton::mousePressEvent(event);
        update();
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const bool outlined = hasFocus() && keyboard_focus;
        if (IsBigPictureActive()) {
            const SettingsMetrics m(this);
            const int inset = m.Px(14, 9, 9);
            const int tile = m.Px(39, 25, 25);
            const int glyph = m.Px(28, 18, 18);
            const int radius = m.Px(14, 9, 9);
            painter.setPen(outlined ? QPen(Color::Accent(), 2) : QPen(Qt::NoPen));
            painter.setBrush(isChecked()    ? Color::Control()
                             : underMouse() ? Color::Fill()
                                            : QColor(Qt::transparent));
            painter.drawRoundedRect(rect().adjusted(1, 1, -1, -1), radius, radius);
            painter.setPen(Qt::NoPen);
            painter.setBrush(Color::Fill());
            painter.drawRoundedRect(QRect(inset, (height() - tile) / 2, tile, tile), tile / 4,
                                    tile / 4);
            painter.drawPixmap(inset + (tile - glyph) / 2, (height() - glyph) / 2,
                               IconPixmap(icon, glyph, icon_color, devicePixelRatioF()));
            painter.setFont(Font(m.Px(23, 15, 15), isChecked() ? 600 : 500));
            painter.setPen(isChecked() ? Color::Text() : Color::TextSoft());
            const QRect label = rect().adjusted(inset * 2 + tile, 0, -inset, 0);
            painter.drawText(
                label, Qt::AlignLeft | Qt::AlignVCenter,
                painter.fontMetrics().elidedText(text(), Qt::ElideRight, label.width()));
            return;
        }
        painter.setPen(outlined ? QPen(Color::Accent()) : QPen(Qt::NoPen));
        if (isChecked() || underMouse() || outlined) {
            painter.setBrush(isChecked()    ? Color::AccentSoft()
                             : underMouse() ? Color::Fill()
                                            : Qt::transparent);
            painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), Radius::Row,
                                    Radius::Row);
        }
        painter.drawPixmap(14, (height() - 22) / 2,
                           IconPixmap(icon, 22, icon_color, devicePixelRatioF()));
        painter.setFont(Font(14, 500));
        painter.setPen(isChecked() ? Color::Accent() : Color::Text());
        painter.drawText(rect().adjusted(49, 0, -8, 0), Qt::AlignVCenter | Qt::AlignLeft,
                         painter.fontMetrics().elidedText(text(), Qt::ElideRight, width() - 57));
    }

private:
    QString icon;
    QColor icon_color;
    bool keyboard_focus = false;
};

class ManageButton final : public QAbstractButton {
public:
    explicit ManageButton(const QString& label) {
        setText(label);
        setFont(Font(13, 600));
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::PointingHandCursor);
        setProperty("spotlightTransparent", true);
        setProperty("spotlightManageRow", true);
        setFixedSize(fontMetrics().horizontalAdvance(label) + (label.isEmpty() ? 32 : 46), 36);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        if (hasFocus()) {
            painter.setPen(Color::Accent());
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 10, 10);
        }
        const auto ink = !isEnabled()   ? Color::TextFaint()
                         : underMouse() ? Color::Text()
                                        : Color::TextSecondary();
        painter.setPen(ink);
        painter.drawText(rect().adjusted(8, 0, -30, 0), Qt::AlignRight | Qt::AlignVCenter, text());
        painter.drawPixmap(width() - 24, (height() - 16) / 2,
                           IconPixmap(QStringLiteral("caret-right"), 16, ink, devicePixelRatioF()));
    }
};

class ComboPill final : public QComboBox {
public:
    explicit ComboPill(std::function<QString(const QComboBox&, int)> label_ = {},
                       std::function<void()> before_popup_ = {})
        : label{std::move(label_)}, before_popup{std::move(before_popup_)} {
        setFont(Font(13, 600));
        setFixedHeight(34);
        setCursor(Qt::PointingHandCursor);
        setProperty("spotlightTransparent", true);
        setProperty("spotlightComboPill", true);
        connect(this, &QComboBox::currentIndexChanged, this, [this] { Refresh(); });
    }

    void Refresh() {
        const auto display = ClosedText();
        if (IsBigPictureActive()) {
            const int wanted = sizeHint().width();
            setMinimumWidth(qMin(wanted - 4, SettingsMetrics(this).Px(525, 318, 200)));
            setMaximumWidth(wanted);
            updateGeometry();
        } else {
            const QFontMetrics metrics(Font(13, 600));
            setFixedWidth(qBound(64, metrics.horizontalAdvance(display) + 50, 260));
        }
        setToolTip(currentText().isEmpty() ? display : currentText());
        update();
    }

    QSize sizeHint() const override {
        if (!IsBigPictureActive()) {
            return QComboBox::sizeHint();
        }
        const SettingsMetrics m(this);
        const int w = fontMetrics().horizontalAdvance(ClosedText()) + m.Px(64, 48, 44);
        return {qBound(64, w, m.Px(525, 318, 282)), m.Px(54, 36, 34)};
    }

    void showPopup() override {
        if (before_popup) {
            before_popup();
        }
        const QFontMetrics popup_font(view()->font());
        int popup_width = width();
        for (int i = 0; i < count(); ++i) {
            popup_width = qMax(popup_width, popup_font.horizontalAdvance(itemText(i)) + 48);
        }
        view()->setMinimumWidth(popup_width);
        QComboBox::showPopup();
    }

protected:
    void changeEvent(QEvent* event) override {
        QComboBox::changeEvent(event);
        if (event->type() == QEvent::FontChange && IsBigPictureActive()) {
            Refresh();
        }
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        if (IsBigPictureActive()) {
            const auto ink = isEnabled() ? Color::Text() : Color::TextFaint();
            painter.setPen(hasFocus() ? QPen(Color::Accent(), 2) : QPen(Color::Stroke()));
            painter.setBrush(underMouse() && isEnabled() ? Color::ControlHover()
                                                         : Color::Control());
            painter.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), height() / 2,
                                    height() / 2);
            const int pad = SettingsMetrics(this).Px(20, 15, 13);
            const QRect label_rect = rect().adjusted(pad, 0, -pad * 2, 0);
            painter.setPen(ink);
            painter.drawText(
                label_rect, Qt::AlignVCenter | Qt::AlignLeft,
                fontMetrics().elidedText(ClosedText(), Qt::ElideRight, label_rect.width()));
            painter.drawPixmap(width() - pad * 2, (height() - pad) / 2,
                               IconPixmap(u"caret-down", pad, ink, devicePixelRatioF()));
            return;
        }
        painter.setPen(hasFocus() ? QPen(Color::Accent()) : QPen(Qt::NoPen));
        painter.setBrush(underMouse() && isEnabled() ? Color::Control() : Color::Fill());
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 12, 12);
        const auto ink = isEnabled() ? Color::Text() : Color::TextFaint();
        const QRect label_rect = rect().adjusted(14, 0, -34, 0);
        painter.setFont(Font(13, 600));
        painter.setPen(ink);
        painter.drawText(
            label_rect, Qt::AlignLeft | Qt::AlignVCenter,
            painter.fontMetrics().elidedText(ClosedText(), Qt::ElideRight, label_rect.width()));
        painter.drawPixmap(width() - 26, (height() - 16) / 2,
                           IconPixmap(QStringLiteral("caret-down"), 16,
                                      isEnabled() ? Color::TextSecondary() : Color::TextFaint(),
                                      devicePixelRatioF()));
    }

private:
    QString ClosedText() const {
        if (currentIndex() < 0) {
            return placeholderText();
        }
        const auto short_text = label ? label(*this, currentIndex()) : QString{};
        return short_text.isEmpty() ? currentText() : short_text;
    }

    std::function<QString(const QComboBox&, int)> label;
    std::function<void()> before_popup;
};

class FieldPill final : public QWidget {
public:
    explicit FieldPill(QWidget* focus_target_) : focus_target{focus_target_} {
        setProperty("spotlightTransparent", true);
        setProperty("settingsField", true);
        setFixedHeight(34);
        setAttribute(Qt::WA_Hover);
        focus_target->installEventFilter(this);
    }

protected:
    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::FocusIn || event->type() == QEvent::FocusOut ||
            event->type() == QEvent::EnabledChange) {
            update();
        }
        return false;
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(focus_target->hasFocus() ? QPen(Color::Accent()) : QPen(Qt::NoPen));
        painter.setBrush(underMouse() && isEnabled() ? Color::Control() : Color::Fill());
        const int radius = IsBigPictureActive() ? height() / 2 : 12;
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
    }

private:
    QWidget* focus_target;
};

QString FieldStyle(const QString& type) {
    return QStringLiteral("%1 { background: transparent; border: none; color: %2; "
                          "selection-background-color: %3; selection-color: %4; }"
                          "%1:disabled { color: %5; }")
        .arg(type, CssColor(Color::Text()), CssColor(Color::Accent()),
             CssColor(Color::OnAccent()), CssColor(Color::TextFaint()));
}

void FitNumberField(QWidget* field, QAbstractSpinBox* editor) {
    const int text = editor->fontMetrics().horizontalAdvance(editor->text());
    if (IsBigPictureActive()) {
        const SettingsMetrics m(field);
        const int extra = m.Px(142, 100, 96);
        field->setFixedWidth(qBound(extra + 48, text + extra, m.Px(425, 300, 250)));
        return;
    }
    const int extra = qobject_cast<QDateTimeEdit*>(editor) != nullptr ? 124 : 96;
    field->setFixedWidth(qBound(132, text + extra, 300));
}

QWidget* NumberField(QAbstractSpinBox* editor) {
    auto* field = new FieldPill(editor);
    auto* layout = new QHBoxLayout(field);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->setSpacing(2);
    auto* minus = new CircleButton(QStringLiteral("minus"), 26);
    auto* plus = new CircleButton(QStringLiteral("plus"), 26);
    for (auto* step : {minus, plus}) {
        step->setFocusPolicy(Qt::NoFocus);
        step->setAutoRepeat(true);
    }
    minus->setAccessibleName(SettingsPage::tr("Decrease"));
    plus->setAccessibleName(SettingsPage::tr("Increase"));
    editor->setButtonSymbols(QAbstractSpinBox::NoButtons);
    editor->setAlignment(Qt::AlignCenter);
    editor->setFrame(false);
    editor->setFont(Font(13, 600));
    // With a style sheet and NoButtons, Qt leaves the line edit 1 px wide unless the buttons
    // are given a size, so the value was never drawn.
    const QString type = QString::fromLatin1(editor->metaObject()->className());
    editor->setStyleSheet(FieldStyle(type) +
                          QStringLiteral("%1::up-button, %1::down-button { subcontrol-origin: "
                                         "border; width: 0px; }")
                              .arg(type));
    editor->setMinimumWidth(56);
    QObject::connect(minus, &QAbstractButton::clicked, editor, &QAbstractSpinBox::stepDown);
    QObject::connect(plus, &QAbstractButton::clicked, editor, &QAbstractSpinBox::stepUp);
    layout->addWidget(minus);
    layout->addWidget(editor, 1);
    layout->addWidget(plus);
    const auto sync_width = [field, editor] { FitNumberField(field, editor); };
    sync_width();
    if (auto* spin = qobject_cast<QSpinBox*>(editor)) {
        QObject::connect(spin, &QSpinBox::textChanged, field, sync_width);
    } else if (auto* real = qobject_cast<QDoubleSpinBox*>(editor)) {
        QObject::connect(real, &QDoubleSpinBox::textChanged, field, sync_width);
    }
    return field;
}

class SlimSlider final : public QSlider {
public:
    SlimSlider() : QSlider(Qt::Horizontal) {
        setFixedSize(196, 20);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setProperty("spotlightTransparent", true);
    }

protected:
    void mousePressEvent(QMouseEvent* event) override {
        setSliderDown(true);
        MoveTo(event->position().x());
        event->accept();
    }
    void mouseMoveEvent(QMouseEvent* event) override {
        if (isSliderDown()) {
            MoveTo(event->position().x());
        }
    }
    void mouseReleaseEvent(QMouseEvent*) override {
        setSliderDown(false);
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const qreal span = maximum() - minimum();
        qreal ratio = span > 0 ? (value() - minimum()) / span : 0;
        if (invertedAppearance()) {
            ratio = 1 - ratio;
        }
        const int radius = KnobRadius();
        const QRectF track(radius, height() / 2.0 - 3, width() - radius * 2, 6);
        painter.setPen(Qt::NoPen);
        painter.setBrush(Color::Stroke());
        painter.drawRoundedRect(track, 3, 3);
        if (property("controllerAdjusting").toBool()) {
            painter.setPen(QPen(Color::Accent(), 2));
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), height() / 2.0,
                                    height() / 2.0);
            painter.setPen(Qt::NoPen);
        }
        const QColor fill = isEnabled() ? Color::Accent() : Color::TextFaint();
        painter.setBrush(fill);
        painter.drawRoundedRect(QRectF(track.left(), track.top(), track.width() * ratio, 6), 3, 3);
        const QPointF knob(track.left() + track.width() * ratio, height() / 2.0);
        painter.setBrush(Color::WithAlpha(Color::Shadow(), IsLight() ? 0x32 : 0x4d));
        painter.drawEllipse(knob + QPointF(0, 1), radius + 0.5, radius + 0.5);
        painter.setBrush(Color::Text());
        painter.setPen(hasFocus() ? QPen(Color::Accent(), 2) : QPen(Qt::NoPen));
        painter.drawEllipse(knob, radius, radius);
    }

private:
    int KnobRadius() const {
        return IsBigPictureActive() ? SettingsMetrics(this).Px(15, 10, 11) : 8;
    }

    void MoveTo(qreal x) {
        const int radius = KnobRadius();
        qreal ratio = qBound(0.0, (x - radius) / (width() - 2 * radius), 1.0);
        if (invertedAppearance()) {
            ratio = 1 - ratio;
        }
        setSliderPosition(minimum() + qRound(ratio * (maximum() - minimum())));
    }
};

class WatchWidget final : public QObject {
public:
    WatchWidget(QWidget* source, QWidget* target, QEvent::Type event_, std::function<void()> sync_)
        : QObject(target), event{event_}, sync{std::move(sync_)} {
        source->installEventFilter(this);
        sync();
    }

protected:
    bool eventFilter(QObject*, QEvent* change) override {
        if (change->type() == event) {
            sync();
        }
        return false;
    }

private:
    QEvent::Type event;
    std::function<void()> sync;
};

class OverrideState final : public QObject {
public:
    OverrideState(QObject* parent, std::function<void()> update_)
        : QObject(parent), update{std::move(update_)} {}

    std::function<void()> update;
};

void MirrorEnabled(QWidget* source, QWidget* target) {
    new WatchWidget(source, target, QEvent::EnabledChange,
                    [source, target] { target->setEnabled(source->isEnabled()); });
}

// Follows whether any source control would be shown on its page, through every ancestor up to
// the page, and stores it on the row for SettingsPage to combine with the search.
QLayout* DirectLayout(QLayout* layout, const QWidget* widget) {
    if (layout == nullptr) {
        return nullptr;
    }
    for (int i = 0; i < layout->count(); ++i) {
        QLayoutItem* item = layout->itemAt(i);
        if (item->widget() == widget) {
            return layout;
        }
        if (auto* found = DirectLayout(item->layout(), widget)) {
            return found;
        }
    }
    return nullptr;
}

bool OnSameLine(const QWidget* first, const QWidget* second) {
    if (first->parentWidget() != second->parentWidget() || first->parentWidget() == nullptr) {
        return false;
    }
    QLayout* const layout = DirectLayout(first->parentWidget()->layout(), first);
    if (layout == nullptr || layout != DirectLayout(first->parentWidget()->layout(), second)) {
        return false;
    }
    if (auto* box = qobject_cast<QBoxLayout*>(layout)) {
        return box->direction() == QBoxLayout::LeftToRight ||
               box->direction() == QBoxLayout::RightToLeft;
    }
    if (auto* grid = qobject_cast<QGridLayout*>(layout)) {
        int first_row, second_row, column, span_rows, span_columns;
        grid->getItemPosition(grid->indexOf(first), &first_row, &column, &span_rows, &span_columns);
        grid->getItemPosition(grid->indexOf(second), &second_row, &column, &span_rows,
                              &span_columns);
        return first_row == second_row;
    }
    return false;
}

QString RowIcon(const QString& title, const QString& section, const QString& fallback) {
    struct Rule {
        QRegularExpression pattern;
        QString icon;
    };
    const auto rules = [](std::initializer_list<std::pair<const char*, const char*>> entries) {
        std::vector<Rule> out;
        for (const auto& [words, icon] : entries) {
            const QString pattern = QStringLiteral("\\b(%1)\\b").arg(QLatin1String(words));
            out.push_back({QRegularExpression(pattern, QRegularExpression::CaseInsensitiveOption),
                           QLatin1String(icon)});
        }
        return out;
    };
    static const std::vector<Rule> by_title = rules({
        {"log|logs|logging", "file"},
        {"dump|dumps", "export"},
        {"directory|directories|path|root|location", "folder"},
        {"nand|sd card|save data|storage", "hard-drives"},
        {"shader|shaders|spir-v|macro|pipeline", "cube"},
        {"vulkan|gpu|api|device", "graphics-card"},
        {"cpu|cores?|multicore|ticks", "cpu"},
        {"memory|ram", "memory"},
        {"speed|fps|frame rate|limit", "timer"},
        {"clock|clocks|time|date|rtc|time zone", "clock"},
        {"language|translation", "translate"},
        {"region|web|online|host|hosts|server", "globe"},
        {"keyboard", "keyboard"},
        {"mouse|touch|touchscreen|motion|panning", "hand-pointing"},
        {"amiibo", "tag"},
        {"camera|screenshot|screenshots", "camera"},
        {"mute|muted", "speaker-x"},
        {"audio|sound|volume|output", "speaker-high"},
        {"network|airplane|lan|interface", "wifi-high"},
        {"token|key|keys|certificate", "key"},
        {"user|username|profile|nickname", "user"},
        {"fullscreen", "arrows-out"},
        {"resolution|vsync|hdr|display|monitor|aspect", "monitor"},
        {"filter|anti-aliasing|sharpness|anisotropic", "sliders-horizontal"},
        {"applet|applets", "squares-four"},
        {"debug|debugging|debugger|stub|assert|asserts|gdb", "bug"},
        {"controller|controllers|joycon|pro controller|gamepad", "game-controller"},
        {"vibration|rumble", "vibrate"},
        {"cache|caching|metadata", "stack"},
        {"homebrew|arguments", "cube"},
    });
    static const std::vector<Rule> by_section = rules({
        {"debug|debugger|debugging", "bug"},
        {"logging", "file"},
        {"graphics|gpu|api settings|renderer", "graphics-card"},
        {"cpu|core", "cpu"},
        {"audio|output", "speaker-high"},
        {"network|web|host redirect", "globe"},
        {"storage directories|filesystem|patch manager|gamecard", "hard-drives"},
        {"caching", "stack"},
        {"applet mode preference|applets", "squares-four"},
        {"homebrew", "cube"},
        {"advanced", "wrench"},
        {"emulated devices|input devices", "game-controller"},
        {"console|system", "desktop"},
        {"ui|interface|screenshots", "palette"},
    });
    for (const auto* list : {&by_title, &by_section}) {
        const QString& text = list == &by_title ? title : section;
        for (const auto& rule : *list) {
            if (rule.pattern.match(text).hasMatch()) {
                return rule.icon;
            }
        }
    }
    return fallback;
}

bool IsBound(const QWidget* widget) {
    const auto bound = [](const QWidget* source) {
        return source->property("spotlightBound").toBool();
    };
    if (qobject_cast<const QGroupBox*>(widget) != nullptr) {
        return false;
    }
    if (qobject_cast<const ConfigurationShared::Widget*>(widget) != nullptr) {
        const auto children = widget->findChildren<QWidget*>();
        return std::any_of(children.cbegin(), children.cend(), bound);
    }
    return bound(widget);
}

class VisibilityMirror final : public QObject {
public:
    VisibilityMirror(QList<QWidget*> sources_, QWidget* page_, QWidget* row_,
                     std::function<void()> changed_)
        : QObject(row_), sources{std::move(sources_)}, page{page_}, row{row_},
          changed{std::move(changed_)} {
        QSet<QWidget*> watched;
        for (auto* source : sources) {
            for (auto* widget = source; widget != nullptr && widget != page;
                 widget = widget->parentWidget()) {
                if (!watched.contains(widget)) {
                    watched.insert(widget);
                    widget->installEventFilter(this);
                }
            }
        }
        Sync();
    }

protected:
    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::ShowToParent || event->type() == QEvent::HideToParent) {
            Sync();
        }
        return false;
    }

private:
    void Sync() {
        const bool visible = std::any_of(sources.cbegin(), sources.cend(),
                                         [this](QWidget* source) {
                                             return source->isVisibleTo(page);
                                         });
        if (row->property("sourceVisible").toBool() == visible) {
            return;
        }
        row->setProperty("sourceVisible", visible);
        changed();
    }

    QList<QWidget*> sources;
    QWidget* page;
    QWidget* row;
    std::function<void()> changed;
};

QLabel* DisplayText(const QString& text, int size) {
    auto* label = SettingsPage::Text(text, size);
    label->setFont(DisplayFont(size));
    return label;
}

QString SearchWords(QString text) {
    static const QRegularExpression separators(QStringLiteral("[^\\p{L}\\p{N}]+"));
    return text.toCaseFolded()
        .remove(QLatin1Char('\''))
        .remove(QChar(0x2019))
        .replace(QChar(0x00d7), QLatin1Char('x'))
        .replace(separators, QStringLiteral(" "))
        .trimmed();
}

bool Matches(const QString& text, const QStringList& query) {
    const auto words = SearchWords(text);
    return !query.isEmpty() && std::all_of(query.begin(), query.end(), [&](const QString& word) {
        return words.contains(word);
    });
}

bool MatchesWidget(QWidget* widget, const QStringList& query) {
    if (Matches(widget->accessibleName(), query)) {
        return true;
    }
    for (auto* label : widget->findChildren<QLabel*>()) {
        if (Matches(label->text(), query)) {
            return true;
        }
    }
    for (auto* button : widget->findChildren<QAbstractButton*>()) {
        if (Matches(button->text(), query)) {
            return true;
        }
    }
    return false;
}

QString CleanLabel(QString text) {
    text.replace(QStringLiteral("&&"), QStringLiteral("\x01"));
    text.remove(QChar::fromLatin1('&'));
    text.replace(QChar::fromLatin1('\x01'), QChar::fromLatin1('&'));
    text = text.trimmed();
    while (text.endsWith(QChar::fromLatin1(':')) || text.endsWith(QChar::fromLatin1('*')) ||
           text.endsWith(QStringLiteral("..."))) {
        text.chop(text.endsWith(QStringLiteral("...")) ? 3 : 1);
        text = text.trimmed();
    }
    return text;
}

QString PlainText(const QString& text) {
    return Qt::mightBeRichText(text) ? QTextDocumentFragment::fromHtml(text).toPlainText() : text;
}

QString Summary(const QString& tooltip) {
    QString text = PlainText(tooltip).trimmed();
    text = text.section(QChar::fromLatin1('\n'), 0, 0).trimmed();
    static const QRegularExpression old_lead(
        QStringLiteral(R"(^(?:when|if) (?:checked|enabled),\s*(?:it (?:will )?)?)"),
        QRegularExpression::CaseInsensitiveOption);
    const auto lead = old_lead.match(text);
    if (lead.hasMatch() && lead.capturedLength() < text.size()) {
        text.remove(0, lead.capturedLength());
        text[0] = text[0].toUpper();
    }
    constexpr int limit = 150;
    if (text.size() <= limit) {
        return text;
    }
    const int sentence = text.lastIndexOf(QStringLiteral(". "), limit);
    if (sentence > 40) {
        return text.left(sentence + 1);
    }
    return text.left(limit - 1).trimmed() + QChar(0x2026);
}

QString ItemViewStyle() {
    return QStringLiteral(
               "QAbstractItemView { background: transparent; border: none; color: %1; "
               "outline: none; font-size: 13px; }"
               "QAbstractItemView::item { min-height: 34px; padding: 0 8px; border-radius: 10px; }"
               "QAbstractItemView::item:hover { background: %2; }"
               "QAbstractItemView::item:selected { background: %3; color: %1; }"
               "QHeaderView { background: transparent; border: none; }"
               "QHeaderView::section { background: transparent; color: %4; border: none; "
               "border-bottom: 1px solid %5; padding: 8px; font-size: 12px; font-weight: 600; }")
        .arg(CssColor(Color::Text()), CssColor(Color::Fill()), CssColor(Color::AccentSoft()),
             CssColor(Color::TextSecondary()), CssColor(Color::StrokeSubtle()));
}

bool IsControl(QWidget* widget) {
    return qobject_cast<QAbstractButton*>(widget) || qobject_cast<QComboBox*>(widget) ||
           qobject_cast<QAbstractSpinBox*>(widget) || qobject_cast<QLineEdit*>(widget) ||
           qobject_cast<QAbstractSlider*>(widget);
}

class GlyphButton final : public QAbstractButton {
public:
    explicit GlyphButton(const QString& glyph) {
        setText(glyph);
        setFixedSize(16, 24);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::NoFocus);
        setAutoRepeat(true);
        setAttribute(Qt::WA_Hover);
        setProperty("spotlightTransparent", true);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setFont(Font(15, 600));
        painter.setPen(!isEnabled()   ? Color::TextFaint()
                       : underMouse() ? Color::Text()
                                      : Color::TextSecondary());
        painter.drawText(rect(), Qt::AlignCenter, text());
    }
};

class SwatchButton final : public QAbstractButton {
public:
    explicit SwatchButton(QAbstractButton* source_) : source{source_} {
        setFixedSize(34, 34);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setProperty("spotlightTransparent", true);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
        painter.setPen(hasFocus() ? QPen(Color::Accent()) : QPen(Qt::NoPen));
        painter.setBrush(underMouse() ? Color::Control() : Color::Fill());
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 12, 12);
        const QRectF swatch = QRectF(rect()).adjusted(8, 8, -8, -8);
        QPainterPath clip;
        clip.addRoundedRect(swatch, 5, 5);
        painter.setClipPath(clip);
        const qreal ratio = devicePixelRatioF();
        painter.drawPixmap(swatch, source->icon().pixmap(swatch.size().toSize(), ratio),
                           QRectF(QPointF{}, swatch.size() * ratio));
    }

private:
    QAbstractButton* source;
};

QWidget* RadioControl(const QList<QRadioButton*>& radios) {
    for (auto* radio : radios) {
        radio->setProperty("spotlightBound", true);
    }
    QStringList names;
    for (auto* radio : radios) {
        names.append(CleanLabel(radio->text()));
    }
    auto* control = new SegmentedControl(names, SegmentedControl::Kind::Accent, 38);
    const auto sync = [control, radios] {
        const QSignalBlocker blocker(control);
        for (int i = 0; i < radios.size(); ++i) {
            if (radios[i]->isChecked()) {
                control->SetCurrentIndex(i);
            }
        }
    };
    sync();
    for (auto* radio : radios) {
        QObject::connect(radio, &QAbstractButton::toggled, control, sync);
    }
    QObject::connect(control, &SegmentedControl::CurrentChanged, control,
                     [radios, sync](int index) {
                         if (radios[index]->isEnabled()) {
                             radios[index]->click();
                         }
                         sync();
                     });
    MirrorEnabled(radios.front(), control);
    return control;
}

class Chip final : public QAbstractButton {
public:
    explicit Chip(const QString& label) {
        setText(label);
        setCheckable(true);
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setFont(Font(14, 500));
        setFixedSize(fontMetrics().horizontalAdvance(label) + 24, 35);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const bool active = isChecked();
        if (IsBigPictureActive()) {
            const bool phone = SettingsMetrics(this).Phone();
            const auto fill = active         ? (phone ? Color::Accent() : Color::Text())
                              : underMouse() ? Color::ControlHover()
                              : phone        ? Color::Fill()
                                             : QColor(Qt::transparent);
            painter.setBrush(fill);
            painter.setPen(HasKeyboardFocus(this) ? QPen(phone ? Color::Text() : Color::Accent(), 2)
                                                  : QPen(Qt::NoPen));
            painter.drawRoundedRect(rect().adjusted(1, 1, -1, -1), height() / 2, height() / 2);
            painter.setPen(active ? (phone ? Color::OnAccent() : Color::InverseInk())
                                  : Color::Text());
            painter.drawText(rect(), Qt::AlignCenter, text());
            return;
        }
        painter.setPen(HasKeyboardFocus(this) ? QPen(Color::Accent()) : QPen(Qt::NoPen));
        painter.setBrush(active         ? Color::AccentSoft()
                         : underMouse() ? Color::Fill()
                                        : Qt::transparent);
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 9, 9);
        painter.setPen(active ? Color::Accent() : Color::TextSecondary());
        painter.drawText(rect(), Qt::AlignCenter, text());
    }
};

class ChipBar final : public QWidget {
public:
    ChipBar() {
        setProperty("spotlightTransparent", true);
        QSizePolicy policy(QSizePolicy::Preferred, QSizePolicy::Fixed);
        policy.setHeightForWidth(true);
        setSizePolicy(policy);
    }

    Chip* Add(const QString& label) {
        auto* chip = new Chip(label);
        chip->setParent(this);
        chips.append(chip);
        return chip;
    }

    const QList<Chip*>& Chips() const {
        return chips;
    }

    bool hasHeightForWidth() const override {
        return true;
    }

    int heightForWidth(int width) const override {
        return Arrange(width, false);
    }

    QSize sizeHint() const override {
        return {400, heightForWidth(std::max(width(), 400))};
    }

    void Relayout() {
        Arrange(width(), true);
        updateGeometry();
    }

    void FitTabs(QScrollArea* area, const SettingsMetrics& m) {
        const int pad = m.Px(4, 4, 0);
        const int gap = m.Px(2, 2, 6);
        const int height = m.Px(54, 36, 26);
        int x = pad;
        Chip* active = nullptr;
        for (auto* chip : chips) {
            if (chip->isHidden()) {
                continue;
            }
            chip->setFont(Font(m.Px(20, 14, 12), chip->isChecked() ? 600 : 500));
            const int w = chip->fontMetrics().horizontalAdvance(chip->text()) + m.Px(38, 28, 20);
            chip->setFixedSize(w, height - pad * 2);
            chip->move(x, pad);
            x += w + gap;
            if (chip->isChecked()) {
                active = chip;
            }
        }
        setFixedSize(std::max(0, x + pad - gap), height);
        area->setFixedHeight(height);
        if (active) {
            area->ensureWidgetVisible(active, ScrollFade::Depth(m), 0);
        }
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        if (IsBigPictureActive() && !SettingsMetrics(this).Phone()) {
            QPainter painter(this);
            painter.setRenderHint(QPainter::Antialiasing);
            painter.setBrush(Color::Fill());
            painter.setPen(Color::Stroke());
            painter.drawRoundedRect(QRectF(rect()).adjusted(.5, .5, -.5, -.5), height() / 2,
                                    height() / 2);
        }
    }

    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        if (!IsBigPictureActive()) {
            Arrange(width(), true);
        }
    }

private:
    int Arrange(int width, bool apply) const {
        int x = 0;
        int y = 0;
        bool any = false;
        for (auto* chip : chips) {
            if (chip->isHidden()) {
                continue;
            }
            if (x > 0 && x + chip->width() > width) {
                x = 0;
                y += chip->height() + 5;
            }
            if (apply) {
                chip->move(x, y);
            }
            x += chip->width() + 5;
            any = true;
        }
        return any ? y + 35 : 0;
    }

    QList<Chip*> chips;
};

class ElidingLabel final : public QLabel {
public:
    ElidingLabel(const QString& text, int size, int weight, bool secondary_,
                 Qt::TextElideMode mode_)
        : QLabel(text), secondary{secondary_}, mode{mode_} {
        setTextFormat(Qt::PlainText);
        setFont(Font(size, weight));
        setProperty("spotlightTransparent", true);
        setStyleSheet(QStringLiteral("QLabel { background: transparent; border: none; }"));
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    }

    QSize minimumSizeHint() const override {
        const QMargins margins = contentsMargins();
        return {0, fontMetrics().height() + margins.top() + margins.bottom()};
    }

    QSize sizeHint() const override {
        const QFontMetrics metrics(font());
        const QMargins margins = contentsMargins();
        return {metrics.horizontalAdvance(text()) + margins.left() + margins.right() +
                    (IsBigPictureActive() ? 2 : 0),
                metrics.height() + margins.top() + margins.bottom()};
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        const QRect bounds = contentsRect();
        if (bounds.width() <= 0 || bounds.height() <= 0) {
            return;
        }
        const QString drawn = fontMetrics().elidedText(text(), mode, bounds.width());
        painter.setFont(font());
        painter.setPen(isEnabled() ? (secondary ? Color::TextSecondary() : Color::Text())
                                   : Color::TextDisabled());
        painter.drawText(bounds, Qt::AlignLeft | Qt::AlignVCenter | Qt::TextSingleLine, drawn);
    }

    void resizeEvent(QResizeEvent* event) override {
        QLabel::resizeEvent(event);
        UpdateToolTip();
    }

    void showEvent(QShowEvent* event) override {
        QLabel::showEvent(event);
        UpdateToolTip();
    }

    void changeEvent(QEvent* event) override {
        QLabel::changeEvent(event);
        if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange) {
            updateGeometry();
            UpdateToolTip();
        }
    }

private:
    void UpdateToolTip() {
        const int available = contentsRect().width();
        const bool elided = available > 0 && fontMetrics().horizontalAdvance(text()) > available;
        setToolTip(elided ? QStringLiteral("<qt>%1</qt>").arg(text().toHtmlEscaped()) : QString{});
    }

    bool secondary;
    Qt::TextElideMode mode;
};

class ActionFlowLayout final : public QLayout {
public:
    ActionFlowLayout(QWidget* parent, int gap) : QLayout(parent) {
        setContentsMargins(0, 0, 0, 0);
        setSpacing(gap);
    }

    ~ActionFlowLayout() override {
        while (auto* item = ActionFlowLayout::takeAt(0)) {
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
        int width = 0;
        int height = 0;
        int visible = 0;
        for (const auto* item : items) {
            if (item->isEmpty()) {
                continue;
            }
            const QSize item_size = item->sizeHint();
            if (visible > 0) {
                width += spacing();
            }
            width += item_size.width();
            height = std::max(height, item_size.height());
            ++visible;
        }
        const QMargins margins = contentsMargins();
        return {width + margins.left() + margins.right(),
                height + margins.top() + margins.bottom()};
    }

    QSize minimumSize() const override {
        QSize size;
        for (const auto* item : items) {
            if (item->isEmpty()) {
                continue;
            }
            size = size.expandedTo(item->minimumSize());
        }
        const QMargins margins = contentsMargins();
        return {size.width() + margins.left() + margins.right(),
                size.height() + margins.top() + margins.bottom()};
    }

    void setGeometry(const QRect& rect) override {
        QLayout::setGeometry(rect);
        Arrange(rect, true);
    }

private:
    int Arrange(const QRect& rect, bool apply) const {
        const QRect area = rect.marginsRemoved(contentsMargins());
        int x = area.x();
        int y = area.y();
        int line = 0;
        for (auto* item : items) {
            if (item->isEmpty()) {
                continue;
            }
            const QSize item_size = item->sizeHint();
            if (x > area.x() && x + item_size.width() > area.right() + 1) {
                x = area.x();
                y += line + spacing();
                line = 0;
            }
            if (apply) {
                item->setGeometry(QRect{QPoint{x, y}, item_size});
            }
            x += item_size.width() + spacing();
            line = std::max(line, item_size.height());
        }
        const QMargins margins = contentsMargins();
        return y + line - rect.y() + margins.bottom();
    }

    QList<QLayoutItem*> items;
};

void SettingsRow::FitContent() {
    const QSize viewport = window()->size();
    if (styled_size == viewport) {
        WrapControl();
        return;
    }
    styled_size = viewport;
    const SettingsMetrics m(viewport);
    const int pad = m.Px(18, 11, 12);
    const int indent = property("nested").toBool() ? m.Px(36, 24, 14) : 0;
    layout()->setContentsMargins(pad + indent, pad + 1, m.Px(9, 4, 4), pad + 1);
    layout()->setSpacing(m.Px(14, 10, 10));
    setMinimumHeight(m.Px(66, 44, 48));
    name->setFont(Font(m.Px(23, 15, 15), 500));
    detail->setFont(Font(m.Px(17, 12, 12), 400));
    SetTextColor(detail, Color::TextSoft());
    const int h = m.Px(54, 36, 34);
    const auto control_font = Font(m.Px(20, 14, 14), 500);
    if (auto* status = findChild<QLabel*>(QStringLiteral("overrideStatus"))) {
        auto* reset = findChild<QWidget*>(QStringLiteral("overrideReset"));
        if (reset) {
            auto* pair = static_cast<QHBoxLayout*>(reset->parentWidget()->layout());
            pair->setSpacing(m.Px(15, 10, 8));
            if (m.Phone() && pair->indexOf(status) != -1) {
                detail->parentWidget()->layout()->addWidget(status);
            } else if (!m.Phone() && pair->indexOf(status) == -1) {
                pair->insertWidget(0, status);
            }
        }
    }
    for (auto* child : findChildren<QWidget*>()) {
        if (child->window() != window()) {
            continue;
        }
        if (auto* toggle = qobject_cast<ToggleSwitch*>(child)) {
            toggle->setFixedSize(m.Px(63, 49, 52), m.Px(36, 28, 30));
        } else if (child->property("quickChoice").toBool()) {
            child->setFixedHeight(child->sizeHint().height());
            child->updateGeometry();
        } else if (auto* segments = qobject_cast<SegmentedControl*>(child)) {
            segments->SetControlHeight(h);
            segments->setFont(control_font);
            segments->setFixedWidth(segments->sizeHint().width());
        } else if (auto* button = qobject_cast<PillButton*>(child)) {
            button->SetButtonHeight(m.Px(54, 34, 34), m.Px(21, 15, 14));
            if (button->property("spotlightManageRow").toBool()) {
                button->SetKind(PillButton::Kind::Control);
            }
        } else if (auto* circle = qobject_cast<CircleButton*>(child)) {
            circle->SetDiameter(m.Px(43, 28, 26));
        } else if (child->property("settingsBadge").toBool()) {
            child->findChild<QLabel*>()->setFont(Font(m.Px(18, 12, 12), 600));
            child->setFixedHeight(m.Px(36, 24, 24));
        } else if (child->property("bindingButton").toBool()) {
            child->setFont(Font(m.Px(18, 13, 12), 600));
            child->setFixedSize(child->sizeHint());
        } else if (child->property("spotlightComboPill").toBool()) {
            auto* combo = static_cast<ComboPill*>(child);
            combo->setAccessibleName(name->text());
            combo->setStyleSheet(QStringLiteral("QComboBox { font-size: %1px; padding: 0; }")
                                     .arg(control_font.pixelSize()));
            combo->setFixedHeight(h);
            combo->Refresh();
        } else if (child->property("settingsField").toBool()) {
            child->setFixedHeight(m.Px(54, 36, 38));
            const auto style = QStringLiteral("QAbstractSpinBox, QLineEdit { font-size: %1px; "
                                              "font-weight: 500; padding: 0; }")
                                   .arg(control_font.pixelSize());
            if (child->styleSheet() != style) {
                child->setStyleSheet(style);
            }
            if (auto* spin = child->findChild<QAbstractSpinBox*>()) {
                spin->setFont(control_font);
                FitNumberField(child, spin);
            } else if (auto* edit = child->findChild<QLineEdit*>()) {
                edit->setFont(control_font);
                const int widest = m.Px(520, 330, 264);
                const int text = edit->fontMetrics().horizontalAdvance(edit->text());
                child->setMinimumWidth(
                    qBound(m.Px(200, 132, 110), text + m.Px(44, 34, 34), widest));
                child->setMaximumWidth(widest);
            }
        } else if (auto* slider = qobject_cast<QSlider*>(child)) {
            slider->setFixedSize(m.Px(307, 180, 146), m.Px(34, 24, 26));
        } else if (child->property("sliderValue").toBool()) {
            child->setFont(control_font);
            child->setMinimumWidth(m.Px(64, 44, 44));
        } else if (child->objectName() == QStringLiteral("overrideStatus") ||
                   child->objectName() == QStringLiteral("searchPath")) {
            child->setFont(Font(m.Px(18, 13, 12), 500));
        } else if (child->property("spotlightManageRow").toBool()) {
            child->setFont(control_font);
            if (auto* action = qobject_cast<QAbstractButton*>(child)) {
                action->setFixedSize(
                    action->fontMetrics().horizontalAdvance(action->text()) + m.Px(52, 36, 32), h);
            }
        }
    }
    WrapControl();
}

void SettingsRow::WrapControl() {
    if (!control || width() <= 0) {
        return;
    }
    const auto margins = layout()->contentsMargins();
    const int available = width() - margins.left() - margins.right();
    auto* row = static_cast<QHBoxLayout*>(layout());
    const int copy_width = SettingsMetrics(this).Px(350, 200, 152);
    const int wanted = std::max(control->minimumWidth(), control->sizeHint().width());
    const bool stacked = control->property("stackBelowLabel").toBool() ||
                         available < wanted + row->spacing() + copy_width;
    const auto direction = stacked ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight;
    if (row->direction() != direction) {
        row->setDirection(direction);
        row->setAlignment(control, stacked ? Qt::AlignLeft : Qt::Alignment{});
    }
    if (auto* group = qobject_cast<QHBoxLayout*>(control->layout());
        group && !control->property("settingsField").toBool() &&
        !control->property("quickPresets").toBool()) {
        int needed = 0;
        for (int i = 0; i < group->count(); ++i) {
            const auto* item = group->itemAt(i);
            if (!item->isEmpty()) {
                needed += item->minimumSize().width() + (needed ? group->spacing() : 0);
            }
        }
        const auto inner = needed > available ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight;
        if (group->direction() != inner) {
            group->setDirection(inner);
        }
    }
}

class SectionHeader final : public QWidget {
public:
    SectionHeader(const QString& title, const QString& hint, QWidget* action_) : action{action_} {
        setProperty("spotlightTransparent", true);
        setProperty("titleOnly", hint.isEmpty() && !action);
        QSizePolicy policy(QSizePolicy::Preferred, QSizePolicy::Preferred);
        policy.setHeightForWidth(true);
        setSizePolicy(policy);
        if (!title.isEmpty()) {
            title_label = SettingsPage::Text(title, 16, 600);
            title_label->setWordWrap(true);
            title_label->setParent(this);
        }
        if (!hint.isEmpty()) {
            hint_label = SettingsPage::Text(hint, 13, 400, true);
            hint_label->setWordWrap(true);
            hint_label->setParent(this);
        }
        if (action != nullptr) {
            action->setParent(this);
            action->installEventFilter(this);
        }
    }

    void Fit(const SettingsMetrics& m) {
        if (title_label) {
            auto font = Font(m.Px(19, 13, 12), 600);
            font.setCapitalization(QFont::AllUppercase);
            font.setLetterSpacing(QFont::AbsoluteSpacing, m.Px(2, 1, 1));
            title_label->setFont(font);
            title_label->setContentsMargins(m.Px(18, 11, 12), 0, 0, 0);
            SetTextColor(title_label, Color::TextSecondary());
        }
        if (action) {
            action->setFont(Font(m.Px(18, 13, 13), 600));
        }
        if (hint_label) {
            hint_label->setFont(Font(m.Px(17, 12, 12), 400));
        }
        updateGeometry();
    }

    bool hasHeightForWidth() const override {
        return true;
    }

    int heightForWidth(int width) const override {
        return Arrange(std::max(width, 1), false);
    }

    QSize minimumSizeHint() const override {
        int min_width = 0;
        if (action != nullptr && !action->isHidden()) {
            min_width = std::max(min_width, action->minimumSizeHint().width());
        }
        return {min_width, heightForWidth(std::max(width(), std::max(min_width, 400)))};
    }

    QSize sizeHint() const override {
        const int target_width = std::max(width(), std::max(minimumSizeHint().width(), 400));
        return {minimumSizeHint().width(), heightForWidth(target_width)};
    }

protected:
    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        Arrange(width(), true);
    }

    void showEvent(QShowEvent* event) override {
        QWidget::showEvent(event);
        if (width() > 0) {
            Arrange(width(), true);
        }
    }

    bool eventFilter(QObject* watched, QEvent* event) override {
        if (watched == action && (event->type() == QEvent::LayoutRequest ||
                                  event->type() == QEvent::ShowToParent ||
                                  event->type() == QEvent::HideToParent)) {
            if (width() > 0) {
                Arrange(width(), true);
            }
            updateGeometry();
        }
        return QWidget::eventFilter(watched, event);
    }

private:
    static QSize SingleLineSize(const QLabel* label) {
        const QFontMetricsF metrics(label->font());
        const QMargins margins = label->contentsMargins();
        const int text_width = std::max(
            static_cast<int>(std::ceil(metrics.horizontalAdvance(label->text()))) + 2,
            static_cast<int>(std::ceil(metrics.boundingRect(label->text()).width())) + 2);
        return {text_width + margins.left() + margins.right(),
                label->fontMetrics().height() + margins.top() + margins.bottom()};
    }

    int Arrange(int available_width, bool apply) const {
        constexpr int Gap = 10;
        constexpr int StackGap = 8;
        constexpr int HintGap = 2;

        const bool has_title = title_label != nullptr && !title_label->isHidden();
        const bool has_hint = hint_label != nullptr && !hint_label->isHidden();
        const bool has_action = action != nullptr && !action->isHidden();

        const QSize title_pref = has_title ? SingleLineSize(title_label) : QSize{};
        const QSize hint_pref = has_hint ? SingleLineSize(hint_label) : QSize{};
        const QSize action_pref = has_action ? action->sizeHint() : QSize{};

        const int text_pref_width =
            title_pref.width() + (has_title && has_hint ? Gap : 0) + hint_pref.width();
        const int single_row_width = text_pref_width +
                                     (text_pref_width > 0 && has_action ? Gap : 0) +
                                     action_pref.width();

        if (single_row_width <= available_width) {
            const int row_height =
                std::max({title_pref.height(), hint_pref.height(), action_pref.height()});
            if (apply) {
                int x = 0;
                if (has_title) {
                    title_label->setGeometry(0, 0, title_pref.width(), row_height);
                    x = title_pref.width() + Gap;
                }
                if (has_hint) {
                    const int right_edge =
                        has_action ? (available_width - action_pref.width() - Gap) : available_width;
                    hint_label->setGeometry(x, 0, std::max(0, right_edge - x), row_height);
                }
                if (has_action) {
                    action->setGeometry(available_width - action_pref.width(),
                                        (row_height - action_pref.height()) / 2,
                                        action_pref.width(), action_pref.height());
                }
            }
            return row_height;
        }

        int y = 0;
        if (has_title && has_hint && text_pref_width <= available_width) {
            const int text_height = std::max(title_pref.height(), hint_pref.height());
            if (apply) {
                title_label->setGeometry(0, y, title_pref.width(), text_height);
                hint_label->setGeometry(title_pref.width() + Gap, y,
                                        std::max(0, available_width - title_pref.width() - Gap),
                                        text_height);
            }
            y += text_height;
        } else {
            if (has_title) {
                const int title_height = title_label->hasHeightForWidth()
                                             ? title_label->heightForWidth(available_width)
                                             : title_pref.height();
                if (apply) {
                    title_label->setGeometry(0, y, available_width, title_height);
                }
                y += title_height;
            }
            if (has_hint) {
                if (y > 0) {
                    y += HintGap;
                }
                const int hint_height = hint_label->hasHeightForWidth()
                                            ? hint_label->heightForWidth(available_width)
                                            : hint_pref.height();
                if (apply) {
                    hint_label->setGeometry(0, y, available_width, hint_height);
                }
                y += hint_height;
            }
        }

        if (has_action) {
            if (y > 0) {
                y += StackGap;
            }
            const int action_width =
                action->hasHeightForWidth() ? available_width
                                            : std::min(available_width, action_pref.width());
            const int action_height = action->hasHeightForWidth()
                                          ? action->heightForWidth(action_width)
                                          : action_pref.height();
            if (apply) {
                action->setGeometry(0, y, action_width, action_height);
            }
            y += action_height;
        }
        return y;
    }

    QLabel* title_label = nullptr;
    QLabel* hint_label = nullptr;
    QWidget* action = nullptr;
};

class Elbow final : public QWidget {
public:
    Elbow() {
        setFixedSize(14, 14);
        setProperty("spotlightTransparent", true);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.scale(width() / 256.0, height() / 256.0);
        painter.setPen(QPen(Color::TextMuted(), 16, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.setBrush(Qt::NoBrush);
        painter.drawPolyline(QPolygonF{QPointF(72, 32), QPointF(72, 176), QPointF(214, 176)});
        painter.drawPolyline(QPolygonF{QPointF(168, 128), QPointF(214, 176), QPointF(168, 224)});
    }
};

const Settings::BasicSetting* SettingById(u32 id) {
    static const auto settings = [] {
        QHash<u32, const Settings::BasicSetting*> map;
        for (const auto* linkage : {&Settings::values.linkage, &UISettings::values.linkage}) {
            for (const auto& [key, value] : linkage->by_key) {
                map.insert(value->Id(), value);
            }
        }
        return map;
    }();
    return settings.value(id);
}

QString KeyOf(const QWidget* widget) {
    if (const auto* editor = qobject_cast<const ConfigurationShared::Widget*>(widget)) {
        const auto* setting = SettingById(editor->SettingId());
        return setting ? QString::fromStdString(setting->GetLabel()) : QString{};
    }
    return widget->objectName();
}

QString GlobalValue(const ConfigurationShared::Widget* editor) {
    const auto* setting = SettingById(editor->SettingId());
    if (!setting) {
        return {};
    }
    const auto value = QString::fromStdString(setting->ToStringGlobal());
    if (auto* combo = editor->combobox) {
        bool numeric = false;
        const auto id = value.toUInt(&numeric);
        const int index = numeric ? combo->findData(id) : combo->findData(value);
        return index >= 0 ? SettingsPage::ClosedSettingLabel(combo, setting->Id(), index)
                          : QString{};
    }
    if (auto* spin = editor->spinbox) {
        if (setting == &Settings::values.speed_limit &&
            !Settings::values.use_speed_limit.GetValue(true)) {
            return SettingsPage::tr("Unlimited");
        }
        if (setting == &Settings::values.fps_limit && value.toInt() == 0) {
            return SettingsPage::tr("Auto");
        }
        return spin->prefix() + value + spin->suffix();
    }
    if (value == QStringLiteral("true") || value == QStringLiteral("false")) {
        return value == QStringLiteral("true") ? SettingsPage::tr("On") : SettingsPage::tr("Off");
    }
    return {};
}

} // namespace

int SuggestedPresetTier(const QString& gpu_name, bool fsr4_capable) {
    static const QRegularExpression high(
        QStringLiteral(R"(RTX\s+[345]\d{3}\b|RX\s+[67][789]\d{2}\b)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression mid(
        QStringLiteral(
            R"(RTX\s+\d{4}\b|GTX\s+\d{4}\b|RX\s+\d{3,4}\b|Arc\s+[AB]\d{3}\b|Apple M[1-9])"),
        QRegularExpression::CaseInsensitiveOption);
    if (fsr4_capable || high.match(gpu_name).hasMatch()) {
        return 2;
    }
    return mid.match(gpu_name).hasMatch() ? 1 : 0;
}

int PerformancePresetIndex(const PerformancePreset& values) {
    for (int index = 0; index < static_cast<int>(PerformancePresets.size()); ++index) {
        if (PerformancePresets[index] == values) {
            return index;
        }
    }
    return -1;
}

int SuggestedPresetTier(const VkDeviceInfo::Record* device) {
    return device == nullptr
               ? 0
               : SuggestedPresetTier(QString::fromStdString(device->name), device->fsr4_capable);
}

QString PerformancePresetName(int index) {
    switch (index) {
    case 0:
        return SettingsPage::tr("Low-end");
    case 1:
        return SettingsPage::tr("Mid-range");
    case 2:
        return SettingsPage::tr("High-end");
    default:
        return SettingsPage::tr("Custom");
    }
}

PresetCard::PresetCard(const QString& title, QString description_, QWidget* parent)
    : QAbstractButton(parent), description{std::move(description_)} {
    setText(title);
    setCheckable(true);
    setProperty("spotlightTransparent", true);
    setAttribute(Qt::WA_Hover);
    setCursor(Qt::PointingHandCursor);
    setFocusPolicy(Qt::StrongFocus);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setFixedHeight(98);
}

void PresetCard::SetSuggestion(QString device, QString tier) {
    suggestion = std::move(device);
    suggested_tier = std::move(tier);
    setToolTip(suggestion + suggested_tier);
    update();
}

PresetCard* PresetCard::Mirror(QWidget* parent) {
    auto* copy = new PresetCard(text(), description, parent);
    copy->SetSuggestion(suggestion, suggested_tier);
    copy->setEnabled(isEnabled());
    copy->setChecked(isChecked());
    connect(this, &QAbstractButton::toggled, copy, &QAbstractButton::setChecked);
    connect(copy, &QAbstractButton::clicked, this, [this, copy] {
        click();
        copy->setChecked(isChecked());
    });
    return copy;
}

void PresetCard::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const bool active = isChecked();
    painter.setBrush(active         ? Color::Accent()
                     : underMouse() ? Color::Fill()
                                    : Color::FillFaint());
    painter.setPen(hasFocus() ? Color::Text()
                   : active   ? Color::Accent()
                              : Color::StrokeSubtle());
    painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 18, 18);

    const QColor ink = !isEnabled() ? Color::TextFaint()
                       : active     ? Color::OnAccent()
                                    : Color::Text();
    painter.setPen(ink);
    painter.setFont(Font(15, 600));
    painter.drawText(QRect(14, 13, width() - 28, 21), Qt::AlignVCenter | Qt::AlignLeft,
                     painter.fontMetrics().elidedText(text(), Qt::ElideRight, width() - 28));
    if (active) {
        painter.drawPixmap(width() - 28, 15,
                           IconPixmap(QStringLiteral("check"), 16, ink, devicePixelRatioF()));
    }
    painter.setFont(Font(12));
    painter.setPen(active ? ink : Color::TextSecondary());
    painter.drawText(QRect(14, 36, width() - 28, 34), Qt::TextWordWrap | Qt::AlignLeft,
                     description);
    if (!suggestion.isEmpty()) {
        painter.setPen(active ? ink : Color::AccentLight());
        painter.setFont(Font(12, 600));
        const int remaining =
            width() - 28 - painter.fontMetrics().horizontalAdvance(suggested_tier);
        painter.drawText(QRect(14, 69, width() - 28, 16), Qt::AlignVCenter | Qt::AlignLeft,
                         painter.fontMetrics().elidedText(suggestion, Qt::ElideRight, remaining) +
                             suggested_tier);
    }
}

SettingsPage::SettingsPage(QWidget* parent, bool per_game_) : QWidget(parent), per_game{per_game_} {
    setObjectName(QStringLiteral("spotlightSettingsPage"));
    setStyleSheet(
        QStringLiteral("QWidget[spotlightTransparent=true] { background: transparent; }"));
    setProperty("spotlightTransparent", true);
    auto* shell = new QHBoxLayout(this);
    shell->setContentsMargins(0, 0, 0, 0);
    shell->setSpacing(0);

    navigation = new Surface(Color::SettingsSidebar, 0);
    auto* rail = new QVBoxLayout(navigation);
    rail->setContentsMargins(14, 17, 14, 16);
    rail->setSpacing(12);
    shell->addWidget(navigation);

    auto* header_bar_left = new WindowDragBar(navigation);
    header_bar_left->setProperty("spotlightTransparent", true);
    auto* header = new QVBoxLayout(header_bar_left);
    sidebar_header = header;
    header->setContentsMargins(3, 0, 3, 0);
    header->setSpacing(13);
    auto* back = new HeaderAction(tr("Library"), HeaderAction::Kind::Library);
    back->setToolTip(tr("Apply the changes and return to the library"));
    connect(back, &QAbstractButton::clicked, this, &SettingsPage::BackRequested);
    header->addWidget(back);
    settings_title = DisplayText(tr("Settings"), 23);
    header->addWidget(settings_title);

    search = new QLineEdit;
    search->setObjectName(QStringLiteral("spotlightSettingsSearch"));
    search->setFont(Font(13, 400));
    search->setClearButtonEnabled(true);
    search->setPlaceholderText(tr("Search settings"));
    search->setAccessibleName(search->placeholderText());
    search->setStyleSheet(FieldStyle(QStringLiteral("QLineEdit")) +
                          QStringLiteral("QLineEdit { padding: 0; }"));
    auto* search_pill = new Surface(Color::Fill(), 19, Color::StrokeSubtle());
    search_pill->setFixedHeight(38);
    search_pill->RingOnFocus(search);
    auto* search_layout = new QHBoxLayout(search_pill);
    search_layout->setContentsMargins(8, 0, 10, 0);
    search_layout->setSpacing(6);
    magnifier = new QLabel;
    magnifier->setPixmap(
        IconPixmap(u"magnifying-glass", 20, Color::TextSecondary(), devicePixelRatioF()));
    search_layout->addWidget(magnifier);
    search_layout->addWidget(search, 1);
    search_shortcut = new KeyCap(KeyText(QKeySequence::Find), nullptr, ControllerGlyph::Y);
    search_layout->addWidget(search_shortcut);
    header->addWidget(search_pill);
    rail->addWidget(header_bar_left);

    rail_scroll = new QScrollArea;
    rail_scroll->setWidgetResizable(true);
    rail_scroll->setFrameShape(QFrame::NoFrame);
    rail_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    rail_scroll->setStyleSheet(
        QStringLiteral("QScrollArea { background: transparent; border: none; }"));
    auto* categories_box = new WindowDragBar(navigation);
    categories_box->setProperty("spotlightTransparent", true);
    rail_scroll->setWidget(categories_box);
    rail_scroll->viewport()->setAutoFillBackground(false);
    rail_scroll->viewport()->setProperty("spotlightTransparent", true);
    sidebar = new QVBoxLayout(categories_box);
    sidebar->setContentsMargins(0, 0, 0, 0);
    sidebar->setSpacing(4);
    sidebar->setAlignment(Qt::AlignTop);
    rail->addWidget(rail_scroll, 1);

    auto* background = new SettingsBackdrop;
    shell->addWidget(background, 1);
    main_column = new QVBoxLayout(background);
    main_column->setContentsMargins(0, 0, 0, 0);
    main_column->setSpacing(0);
    scroll = new QScrollArea;
    QApplication::instance()->installEventFilter(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; border: none; }"));
    auto* body = new QWidget;
    body->setProperty("spotlightTransparent", true);
    scroll->setWidget(body);
    scroll->viewport()->setAutoFillBackground(false);
    scroll->viewport()->setProperty("spotlightTransparent", true);
    main_column->addWidget(scroll, 1);
    content = new QVBoxLayout(body);
    content->setSpacing(22);
    parent_link = new QWidget;
    parent_link->setProperty("spotlightTransparent", true);
    auto* parent_row = new QHBoxLayout(parent_link);
    parent_row->setContentsMargins(0, 0, 0, 6);
    parent_row->setSpacing(8);
    auto* up = new CircleButton(QStringLiteral("caret-left"), 28);
    parent_name = Text({}, 13, 500, true);
    parent_row->addWidget(up);
    parent_row->addWidget(parent_name);
    parent_row->addStretch();
    connect(up, &QAbstractButton::clicked, this, &SettingsPage::NavigateBack);
    parent_link->hide();
    content->addWidget(parent_link);
    auto* header_bar = new WindowDragBar(background);
    header_bar->setProperty("spotlightTransparent", true);
    header_bar->setFixedHeight(80);
    header_row = new QHBoxLayout(header_bar);
    heading = IsBigPictureActive() ? ElidingText({}, 29) : DisplayText({}, 29);
    heading->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    header_row->addWidget(heading);
    scope_button = new SettingsScope(per_game ? tr("Game settings") : tr("Global settings"));
    header_row->addWidget(scope_button);
    header_row->addStretch();
    reset_button = new HeaderAction(per_game ? tr("Reset game") : tr("Reset settings"),
                                    HeaderAction::Kind::Reset);
    header_row->addWidget(reset_button);
    if (ClientFrame() && !IsBigPictureActive()) {
        header_bar->AddWindowControls(header_row);
        edges = new FrameEdges(this);
    }
    main_column->insertWidget(0, header_bar);

    phone_strip = new QWidget(background);
    phone_strip->setProperty("spotlightTransparent", true);
    auto* phone_strip_layout = new QVBoxLayout(phone_strip);
    phone_strip_layout->setContentsMargins(16, 12, 16, 14);
    phone_strip_layout->setSpacing(14);
    phone_top = new QHBoxLayout;
    phone_top->setContentsMargins(0, 0, 0, 0);
    phone_back = new HeaderAction(tr("Library"), HeaderAction::Kind::Library);
    connect(phone_back, &QAbstractButton::clicked, this, &SettingsPage::BackRequested);
    phone_top->addWidget(phone_back);
    phone_top->addStretch();
    phone_strip_layout->addLayout(phone_top);
    auto* pill_scroll = new QScrollArea(phone_strip);
    phone_pill_scroll = pill_scroll;
    pill_scroll->setWidgetResizable(true);
    pill_scroll->setFrameShape(QFrame::NoFrame);
    pill_scroll->setFixedHeight(28);
    pill_scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    pill_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    pill_scroll->setStyleSheet(
        QStringLiteral("QScrollArea { background: transparent; border: none; }"));
    auto* pill_host = new QWidget;
    pill_host->setProperty("spotlightTransparent", true);
    phone_pills = new QHBoxLayout(pill_host);
    phone_pills->setContentsMargins(0, 2, 0, 2);
    phone_pills->setSpacing(6);
    phone_pills->addStretch();
    pill_scroll->setWidget(pill_host);
    QScroller::grabGesture(pill_scroll->viewport(), QScroller::LeftMouseButtonGesture);
    pill_scroll->viewport()->setAutoFillBackground(false);
    pill_scroll->viewport()->setProperty("spotlightTransparent", true);
    phone_strip_layout->addWidget(pill_scroll);
    phone_strip->hide();
    main_column->insertWidget(0, phone_strip);

    cue_bar = new BigPictureCueBar(background);
    cue_bar->SetCues({
        {ControllerGlyph::Dpad, tr("Navigate")},
        {ControllerGlyph::A, tr("Select")},
        {ControllerGlyph::L, tr("Prev")},
        {ControllerGlyph::R, tr("Next")},
        {ControllerGlyph::B, tr("Back")},
    });
    main_column->addWidget(cue_bar);
    if (IsBigPictureActive()) {
        new ScrollFade(scroll, background, Qt::Vertical);
        new ScrollFade(phone_pill_scroll, background, Qt::Horizontal);
    }
    UpdateInsets();

    empty = new QWidget;
    empty->setProperty("spotlightTransparent", true);
    auto* no_results = new QVBoxLayout(empty);
    no_results->setContentsMargins(0, 48, 0, 0);
    no_results->setSpacing(16);
    auto* glyph = new QLabel;
    glyph->setPixmap(
        IconPixmap(u"magnifying-glass", 34, Color::TextSecondary(), devicePixelRatioF()));
    no_results->addWidget(glyph, 0, Qt::AlignCenter);
    no_results->addWidget(Text(tr("No matching settings"), 19, 500), 0, Qt::AlignCenter);
    auto* clear = new PillButton(tr("Clear filters"), QStringLiteral("x"));
    connect(clear, &QAbstractButton::clicked, search, &QLineEdit::clear);
    no_results->addWidget(clear, 0, Qt::AlignCenter);
    empty->hide();
    content->addWidget(empty);
    content->addStretch();

    SetSearchAliases(
        QStringLiteral("use_asynchronous_shaders"),
        {QStringLiteral("async asynchronous shader compilation building enable "
                        "don't wait for shaders that are still compiling hacks extras")});
    SetSearchAliases(QStringLiteral("skip_cpu_inner_invalidation"),
                     {QStringLiteral("skip CPU inner validation hacks extras")});
    SetSearchAliases(QStringLiteral("async_presentation"), {QStringLiteral("async presentation")});
    SetSearchAliases(QStringLiteral("resolution_setup"),
                     {QStringLiteral("render scale 1x 2x 720p 1080p 1440p 2160p 4k")});
    SetSearchAliases(
        QStringLiteral("fps_limit"),
        {QStringLiteral("max fps limit cap vblank frame rate 30 60 90 120 144 165 240")});
    SetSearchAliases(
        QStringLiteral("frame_gen"),
        {QStringLiteral("frame generation interpolation optical flow flyhigh generated frames")});

    connect(search, &QLineEdit::textChanged, this, &SettingsPage::UpdateSearch);
    auto* focus_search = new QShortcut(QKeySequence::Find, this);
    connect(focus_search, &QShortcut::activated, search, [this] {
        search->setFocus();
        search->selectAll();
    });
}

int SettingsPage::AddQuickCategory() {
    quick_category =
        AddCategory(tr("Quick settings"), {}, QStringLiteral("lightning"), Color::Accent());
    return quick_category;
}

void SettingsPage::AddDivider() {
    auto* divider = new Surface(Color::Divider(), 0);
    divider->setFixedHeight(1);
    sidebar->addWidget(divider);
}

int SettingsPage::AddCategory(const QString& title, const QString& subtitle_, const QString& icon,
                              const QColor& color) {
    const int index = static_cast<int>(categories.size());
    auto* button = new NavigationButton(title, icon, color);
    button->setProperty("bigPictureCategoryButton", true);
    button->setToolTip(subtitle_.isEmpty() ? title : subtitle_);
    button->setFixedHeight(per_game ? 37 : 40);
    sidebar->addWidget(button);
    QWidget::setTabOrder(
        categories.isEmpty() ? static_cast<QWidget*>(search) : categories.back().button, button);
    connect(button, &QAbstractButton::clicked, this, [this, index] { SetCategory(index); });

    auto* phone_pill = new PillButton(title, {}, PillButton::Kind::Control, 24, phone_strip);
    phone_pill->setFont(Font(12, 600));
    phone_pill->setProperty("bigPictureCategoryButton", true);
    phone_pill->setCheckable(true);
    phone_pill->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    connect(phone_pill, &QAbstractButton::clicked, this, [this, index] { SetCategory(index); });
    phone_pills->insertWidget(phone_pills->count() - 1, phone_pill);

    auto* panel = new QWidget;
    panel->setProperty("spotlightTransparent", true);
    auto* layout = new QVBoxLayout(panel);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(22);
    content->insertWidget(content->count() - 1, panel);
    panel->hide();
    Category entry;
    entry.title = title;
    entry.icon = icon;
    entry.color = color;
    entry.button = button;
    entry.phone_button = phone_pill;
    entry.panel = panel;
    categories.push_back(std::move(entry));
    return index;
}

int SettingsPage::AddSubPage(int parent, const QString& title, const QString& subtitle_,
                             bool wide) {
    const int index = AddCategory(title, subtitle_, categories[parent].icon,
                                  categories[parent].color);
    categories[index].parent = parent;
    categories[index].wide = wide;
    categories[index].button->hide();
    if (categories[index].phone_button != nullptr) {
        categories[index].phone_button->hide();
    }
    return index;
}

void SettingsPage::SyncFrameEdges() {
    if (edges == nullptr) {
        return;
    }
    edges->setGeometry(rect());
    edges->setVisible(!window()->isMaximized() && !window()->isFullScreen());
    edges->raise();
}

void SettingsPage::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    if (IsBigPictureActive()) {
        if (auto* panel = CurrentPanel()) {
            const auto buttons = panel->findChildren<QAbstractButton*>();
            for (auto* button : buttons) {
                if (button->isVisibleTo(panel) && button->isEnabled() &&
                    (button->focusPolicy() & Qt::TabFocus)) {
                    window()->setAttribute(Qt::WA_KeyboardFocusChange);
                    button->setFocus(Qt::TabFocusReason);
                    break;
                }
            }
        }
    }
    if (edges != nullptr) {
        QWidget* top = window();
        if (top != nullptr && top != watched_window) {
            if (watched_window != nullptr) {
                watched_window->removeEventFilter(this);
            }
            watched_window = top;
            watched_window->installEventFilter(this);
        }
        SyncFrameEdges();
    }
}

QSize SettingsPage::minimumSizeHint() const {
    if (IsBigPictureActive()) {
        return {320, 480};
    }
    return QWidget::minimumSizeHint();
}

void SettingsPage::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    UpdateInsets();
    SyncFrameEdges();
}

void SettingsPage::UpdateInsets() {
    const bool compact = width() < 1000;
    const bool wide_subpage = current_category >= 0 && current_category < categories.size() &&
                              categories[current_category].wide &&
                              (!IsBigPictureActive() || !filtering);
    const auto factor = FormFactorForSize(size());
    navigation->setVisible(!wide_subpage && factor != BigPictureFormFactor::Phone);
    phone_strip->setVisible(!wide_subpage && factor == BigPictureFormFactor::Phone);
    cue_bar->SetFormFactor(factor);
    if (IsBigPictureActive()) {
        UpdateBigPictureLayout();
        return;
    }
    navigation->setFixedWidth(compact ? 216 : 258);
    search_shortcut->setVisible(!compact && search->text().isEmpty());
    reset_button->setMaximumWidth(width() < 920 ? 32 : QWIDGETSIZE_MAX);
    const int inset = navigation->isHidden() ? 24 : compact ? 16 : 40;
    content->setContentsMargins(inset, 8, inset + 4, 28);
    header_row->setContentsMargins(inset, 0, ClientFrame() ? 12 : inset, 0);
    header_row->setSpacing(compact ? 10 : 20);
}

void SettingsPage::UpdateBigPictureLayout() {
    const SettingsMetrics m(size());
    const bool phone = m.Phone();
    const bool narrow = width() < 960;
    auto* field = search->parentWidget();
    auto* strip = static_cast<QVBoxLayout*>(phone_strip->layout());
    if (phone != (settings_title->parentWidget() == phone_strip)) {
        if (phone) {
            strip->insertWidget(1, settings_title);
            strip->insertWidget(2, field);
            phone_top->addWidget(reset_button);
        } else {
            sidebar_header->addWidget(settings_title);
            sidebar_header->addWidget(field);
            header_row->addWidget(reset_button);
        }
    }
    if (profile_button) {
        auto* rail = navigation->layout();
        if (phone && profile_button->parentWidget() != phone_strip) {
            phone_top->addWidget(profile_button);
        } else if (!phone && profile_button->parentWidget() != navigation) {
            rail->addWidget(profile_button);
        }
        profile_button->setFixedHeight(m.Px(61, 40, 36));
        profile_button->setMaximumWidth(phone ? 36 : QWIDGETSIZE_MAX);
        profile_button->setFont(Font(m.Px(21, 14, 14), 600));
    }
    const int rail_inset = m.Px(24, 16, 16);
    navigation->setFixedWidth(m.Px(420, narrow ? 206 : 250, 0));
    navigation->layout()->setContentsMargins(rail_inset, m.Px(36, 23, 0), rail_inset,
                                             m.Px(36, 24, 0));
    navigation->layout()->setSpacing(m.Px(25, 16, 0));
    sidebar_header->setContentsMargins(0, 0, 0, 0);
    sidebar_header->setSpacing(m.Px(20, 13, 14));
    sidebar_header->itemAt(0)->widget()->setFont(Font(m.Px(21, 14, 15), 500));
    settings_title->setFont(DisplayFont(m.Px(30, 20, 27)));
    phone_back->setFont(Font(15, 500));
    sidebar->setSpacing(m.Px(7, 4, 4));
    for (const auto& category : categories) {
        category.button->setFixedHeight(m.Px(53, 34, 34));
        category.panel->layout()->setSpacing(m.Px(24, 16, 14));
        if (category.sections_area) {
            category.sections_area->layout()->setSpacing(m.Px(24, 16, 14));
        }
        if (category.tab_scroll && !category.panel->isHidden()) {
            static_cast<ChipBar*>(category.chips)->FitTabs(category.tab_scroll, m);
        }
        if (!category.panel->isHidden()) {
            for (const auto& block : category.blocks) {
                if (auto* header = block.widget->property("sectionHeader").value<QObject*>()) {
                    static_cast<SectionHeader*>(header)->Fit(m);
                    block.widget->layout()->setSpacing(m.Px(14, 10, 10));
                }
            }
        }
    }
    field->setFixedHeight(m.Px(54, 38, 40));
    const bool with_key =
        m.factor == BigPictureFormFactor::Tablet && !narrow && search->text().isEmpty();
    const int inset_search = m.Px(16, 12, 12);
    const int balance = phone || with_key ? 0 : m.Px(24, 16, 17) + field->layout()->spacing();
    field->layout()->setContentsMargins(inset_search, 0, inset_search + balance, 0);
    search->setStyleSheet(
        FieldStyle(QStringLiteral("QLineEdit")) +
        QStringLiteral("QLineEdit { padding: 0; font-size: %1px; }").arg(m.Px(20, 13, 14)));
    magnifier->setPixmap(
        IconPixmap(u"magnifying-glass", m.Px(24, 16, 17), Color::TextSoft(), devicePixelRatioF()));
    search_shortcut->setVisible(with_key);
    const int inset = m.Px(72, narrow ? 18 : 48, 16);
    const int gap = m.Px(24, 16, 14);
    heading->setFont(DisplayFont(m.Px(46, 29, 24)));
    heading->setSizePolicy(phone ? QSizePolicy::Expanding : QSizePolicy::Maximum,
                           QSizePolicy::Preferred);
    scope_button->setFont(Font(m.Px(20, 13, 13), 600));
    scope_button->setFixedHeight(m.Px(48, 34, 32));
    reset_button->setFont(Font(m.Px(21, 15, 14), 600));
    reset_button->setMaximumWidth(narrow ? 36 : QWIDGETSIZE_MAX);
    header_row->setStretch(0, phone ? 1 : 0);
    header_row->setStretch(2, phone ? 0 : 1);
    header_row->setContentsMargins(inset, m.Px(39, 26, 0), inset, 0);
    header_row->setSpacing(m.Px(24, 16, 8));
    header_row->parentWidget()->setFixedHeight(m.Px(159, 106, 32));
    content->setContentsMargins(inset, gap, inset + 8, m.Px(56, 36, 24));
    content->setSpacing(gap);
    cue_bar->SetScale(m.scale);
}

void SettingsPage::PaintProfile() {
    QPainter painter(profile_button);
    painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
    const QRect rect = profile_button->rect();
    const bool phone = rect.width() == rect.height();
    const int size = phone ? rect.height() : qRound(rect.height() * .6);
    const int inset = (rect.height() - size) / 2;
    painter.setPen(HasKeyboardFocus(profile_button) ? QPen(Color::Accent(), 2) : QPen(Qt::NoPen));
    painter.setBrush(profile_button->underMouse() ? Color::ControlHover() : Color::Fill());
    painter.drawRoundedRect(rect.adjusted(1, 1, -1, -1), rect.height() / 2, rect.height() / 2);
    const QRect avatar(inset, inset, size, size);
    QPainterPath crop;
    crop.addEllipse(avatar);
    painter.setClipPath(crop);
    painter.drawPixmap(avatar, profile_button->icon().pixmap(avatar.size(), devicePixelRatioF()));
    painter.setClipping(false);
    if (!phone) {
        const auto label = rect.adjusted(rect.height(), 0, -rect.height(), 0);
        painter.setPen(Color::Text());
        painter.drawText(label, Qt::AlignVCenter | Qt::AlignLeft,
                         painter.fontMetrics().elidedText(profile_button->text(), Qt::ElideRight,
                                                          label.width()));
        const int arrow = rect.height() / 3;
        painter.drawPixmap(
            rect.width() - 2 * arrow, arrow,
            IconPixmap(u"caret-down", arrow, Color::TextSoft(), devicePixelRatioF()));
    }
}

bool SettingsPage::eventFilter(QObject* watched, QEvent* event) {
    if (watched == profile_button && event->type() == QEvent::Paint && IsBigPictureActive()) {
        PaintProfile();
        return true;
    }
    if (watched == search && event->type() == QEvent::KeyPress &&
        static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape && !search->text().isEmpty()) {
        search->clear();
        return true;
    }
    if (watched == watched_window) {
        if (event->type() == QEvent::WindowStateChange || event->type() == QEvent::Resize) {
            SyncFrameEdges();
        }
        return false;
    }
    if (event->type() != QEvent::Wheel && event->type() != QEvent::Show) {
        return QWidget::eventFilter(watched, event);
    }
    auto* control = qobject_cast<QWidget*>(watched);
    const bool value_control = control != nullptr &&
                               qobject_cast<QScrollBar*>(control) == nullptr &&
                               (qobject_cast<QComboBox*>(control) != nullptr ||
                                qobject_cast<QAbstractSpinBox*>(control) != nullptr ||
                                qobject_cast<QAbstractSlider*>(control) != nullptr);
    if (!value_control || !isAncestorOf(control)) {
        return QWidget::eventFilter(watched, event);
    }
    if (event->type() == QEvent::Show) {
        if (control->focusPolicy() == Qt::WheelFocus) {
            control->setFocusPolicy(Qt::StrongFocus);
        }
        return false;
    }
    if (control->hasFocus()) {
        return false;
    }
    QCoreApplication::sendEvent(scroll->verticalScrollBar(), event);
    return true;
}

void SettingsPage::SetBuilder(int category, std::function<void()> build) {
    categories[category].build = std::move(build);
}

void SettingsPage::SetAdvancedBuilder(int category, std::function<void()> build) {
    categories[category].build_advanced = std::move(build);
}

QVBoxLayout* SettingsPage::AddSection(int category, const QString& title, bool advanced,
                                      QWidget* action) {
    return NewSection(category, title, {}, {}, action, advanced);
}

void SettingsPage::AddBlock(int category, QWidget* widget, QString search_label, bool advanced) {
    auto& entry = categories[category];
    auto* layout = static_cast<QVBoxLayout*>(entry.panel->layout());
    if (advanced && widget->property("advancedSection").toBool()) {
        entry.sections_area->layout()->addWidget(widget);
    } else if (advanced) {
        layout->insertWidget(layout->indexOf(entry.sections_area), widget);
    } else {
        layout->insertWidget(entry.basic_count++, widget);
    }
    widget->setProperty("spotlightTransparent", true);
    entry.blocks.push_back({widget, std::move(search_label)});
    if (!building) {
        RefreshCategory(category);
    }
}

QVBoxLayout* SettingsPage::NewSection(int category, const QString& title, const QString& hint,
                                      const QString& chip, QWidget* action, bool advanced) {
    auto* section = new QWidget;
    auto* layout = new QVBoxLayout(section);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(10);
    if (!title.isEmpty() || action || !hint.isEmpty()) {
        auto* header = new SectionHeader(title, hint, action);
        section->setProperty("sectionHeader", QVariant::fromValue<QObject*>(header));
        layout->addWidget(header);
    }
    auto* surface =
        new Surface(Color::FillFaint(), GroupRadius,
                    IsBigPictureActive() ? Color::StrokeSubtle() : QColor(Qt::transparent));
    surface->setObjectName(QStringLiteral("settingsGroup"));
    auto* rows = new QVBoxLayout(surface);
    const int padding = IsBigPictureActive() ? 4 : 0;
    rows->setContentsMargins(padding, padding, padding, padding);
    rows->setSpacing(0);
    layout->addWidget(surface);
    section->setProperty("sectionTitle", title);
    if (!advanced) {
        if (IsBigPictureActive()) {
            section->setProperty("spotlightBreadcrumb",
                                 SearchContext(categories[category], section));
        }
        AddBlock(category, section, title);
        return rows;
    }
    section->setProperty("advancedSection", true);
    auto& entry = categories[category];
    if (!entry.sections_area) {
        entry.sections_area = new QWidget;
        entry.sections_area->setProperty("spotlightTransparent", true);
        auto* area = new QVBoxLayout(entry.sections_area);
        area->setContentsMargins(0, 0, 0, 0);
        area->setSpacing(17);
        entry.chips = new ChipBar;
        if (IsBigPictureActive()) {
            auto* tabs = new QScrollArea;
            tabs->setWidget(entry.chips);
            tabs->setFrameShape(QFrame::NoFrame);
            tabs->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            tabs->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            tabs->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            tabs->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; }"));
            tabs->viewport()->setAutoFillBackground(false);
            tabs->viewport()->setProperty("spotlightTransparent", true);
            QScroller::grabGesture(tabs->viewport(), QScroller::LeftMouseButtonGesture);
            area->addWidget(tabs);
            new ScrollFade(tabs, cue_bar->parentWidget(), Qt::Horizontal);
            entry.tab_scroll = tabs;
        } else {
            area->addWidget(entry.chips);
        }
        entry.panel->layout()->addWidget(entry.sections_area);
    }
    auto* chips = static_cast<ChipBar*>(entry.chips);
    const QString chip_label = chip.isEmpty() ? title : chip;
    if (!chip_label.isEmpty() && !entry.chip_groups.contains(chip_label)) {
        entry.chip_groups.insert(chip_label, section);
        auto* button = chips->Add(chip_label);
        button->setChecked(entry.chip_groups.size() == 1);
        connect(button, &QAbstractButton::clicked, this, [this, category, chip_label] {
            categories[category].active_chip = chip_label;
            RefreshCategory(category);
            scroll->verticalScrollBar()->setValue(0);
        });
    }
    section->setProperty("chipGroup", chip_label);
    if (IsBigPictureActive()) {
        section->setProperty("spotlightBreadcrumb", SearchContext(entry, section));
    }
    section->setProperty("sectionTitle", title);
    entry.section_widgets.append(section);
    entry.section_rows.append(rows);
    AddBlock(category, section, title, true);
    return rows;
}

void SettingsPage::AddPage(int category, QWidget* page, const QString& name, bool advanced_) {
    page->hide();
    AddPage(category, [page] { return page; }, name, advanced_);
}

void SettingsPage::AddPage(int category, std::function<QWidget*()> make, const QString& name,
                           bool advanced_) {
    auto& entry = categories[category];
    entry.pages.push_back({.make = std::move(make), .name = name, .advanced = advanced_});
    if (advanced_ ? entry.advanced_built : entry.basic_built) {
        BuildPage(category, entry.pages.back());
        RefreshCategory(category);
    }
}

void SettingsPage::SetAdvancedSections(int category, QList<AdvancedSection> sections,
                                       QStringList removed) {
    auto& entry = categories[category];
    entry.sections = std::move(sections);
    entry.removed = QSet<QString>(removed.cbegin(), removed.cend());
    entry.slot_map.clear();
    for (int section = 0; section < entry.sections.size(); ++section) {
        int order = 0;
        for (const QString& item : entry.sections[section].items) {
            const QStringList parts = item.split(QLatin1Char('|'));
            Slot slot;
            slot.section = section;
            slot.order = order++;
            slot.nested = parts[0].startsWith(QLatin1Char('>'));
            slot.title = parts.value(1);
            slot.description = parts.value(2);
            slot.key = slot.nested ? parts[0].mid(1) : parts[0];
            entry.slot_map.insert(slot.key, slot);
        }
    }
}

QLabel* SettingsPage::AddAdvancedRow(int category, const QString& key, const QString& title,
                                     const QString& description, QWidget* control) {
    auto& entry = categories[category];
    if (!entry.slot_map.contains(key)) {
        control->deleteLater();
        return nullptr;
    }
    if (entry.section_rows.isEmpty()) {
        BuildSections(category);
    }
    return PlaceRow(category, entry.slot_map.value(key), title, description, {}, control);
}

bool SettingsPage::AddAdvancedWidget(int category, const QString& key, QWidget* widget,
                                     const QString& search_text) {
    widget->setProperty("spotlightTransparent", true);
    auto& entry = categories[category];
    if (!entry.slot_map.contains(key)) {
        widget->deleteLater();
        return false;
    }
    if (entry.section_rows.isEmpty()) {
        BuildSections(category);
    }
    const Slot slot = entry.slot_map.value(key);
    auto* rows = entry.section_rows[slot.section];
    if (widget->objectName().isEmpty()) {
        widget->setObjectName(QStringLiteral("settingsRow"));
    }
    widget->setProperty("searchText", search_text);
    widget->setProperty("settingKey", key);
    widget->setProperty("slotOrder", slot.order);
    int position = 0;
    while (position < rows->count() &&
           rows->itemAt(position)->widget()->property("slotOrder").toInt() <= slot.order) {
        ++position;
    }
    rows->insertWidget(position, widget);
    if (!building) {
        RefreshCategory(category);
    }
    return true;
}

void SettingsPage::AddAdvancedNote(int category, const QString& key, const QString& text,
                                   const QAbstractButton* toggle) {
    auto* note = Note(text);
    note->setContentsMargins(6, 2, 6, 8);
    note->setProperty("sourceVisible", toggle == nullptr || toggle->isChecked());
    if (AddAdvancedWidget(category, key, note, text) && toggle != nullptr) {
        connect(toggle, &QAbstractButton::toggled, note, [this, category, note](bool checked) {
            note->setProperty("sourceVisible", checked);
            if (search->text().trimmed().isEmpty()) {
                RefreshCategory(category);
            } else {
                UpdateSearch();
            }
        });
    }
}

void SettingsPage::BuildSections(int category) {
    auto& entry = categories[category];
    for (const auto& section : entry.sections) {
        NewSection(category, section.title, section.hint, section.chip, section.action);
    }
}

QLabel* SettingsPage::PlaceRow(int category, const Slot& slot, const QString& title,
                               const QString& description, const QString& tooltip,
                               QWidget* control) {
    auto* rows = categories[category].section_rows[slot.section];
    auto* detail =
        AddRow(rows, slot.title.isEmpty() ? title : slot.title,
               slot.title.isEmpty() ? description : slot.description, {}, {}, control, tooltip);
    auto* row = RowOf(detail);
    row->setProperty("settingKey", slot.key);
    row->setProperty("slotOrder", slot.order);
    rows->removeWidget(row);
    int position = 0;
    while (position < rows->count() &&
           rows->itemAt(position)->widget()->property("slotOrder").toInt() <= slot.order) {
        ++position;
    }
    rows->insertWidget(position, row);
    if (slot.nested) {
        NestRow(detail);
    }
    ++categories[category].advanced_rows;
    return detail;
}

void SettingsPage::Build(int index, bool with_advanced) {
    auto& entry = categories[index];
    const bool basic_pending = !entry.basic_built;
    const bool advanced_pending = with_advanced && !entry.advanced_built;
    if (!basic_pending && !advanced_pending) {
        return;
    }
    building = true;
    if (basic_pending) {
        entry.basic_built = true;
        if (auto build = std::exchange(entry.build, {})) {
            build();
        }
        for (auto& page : categories[index].pages) {
            if (!page.advanced) {
                BuildPage(index, page);
            }
        }
    }
    if (advanced_pending) {
        categories[index].advanced_built = true;
        if (categories[index].section_rows.isEmpty()) {
            BuildSections(index);
        }
        if (auto build = std::exchange(categories[index].build_advanced, {})) {
            build();
        }
        for (auto& page : categories[index].pages) {
            if (page.advanced) {
                BuildPage(index, page);
            }
        }
    }
    building = false;
    RefreshCategory(index);
}

QWidget* SettingsPage::Source(Page& page) {
    if (page.source == nullptr) {
        page.source = std::exchange(page.make, {})();
        page.source->hide();
    }
    return page.source;
}

void SettingsPage::BuildPage(int category, Page& page) {
    QWidget* const source = Source(page);
    const bool in_advanced = page.advanced;
    const QString icon = categories[category].icon;
    const QColor color = categories[category].color;
    const auto changed = [this, category] {
        if (!building) {
            RefreshCategory(category);
    }
    };
    const bool curated = in_advanced && !categories[category].sections.isEmpty();

    QVBoxLayout* rows = nullptr;
    QString section_title = in_advanced ? QString{} : page.name;
    QSet<QWidget*> consumed;
    const auto group = [&]() -> QVBoxLayout* {
        if (rows == nullptr) {
            if (in_advanced) {
                const bool named = !section_title.isEmpty() && section_title != page.name;
                rows = NewSection(category, named ? section_title : QString{}, {}, page.name);
            } else {
                rows = AddSection(category, section_title);
            }
        }
        return rows;
    };
    const auto curated_slot = [&](const QList<QWidget*>& sources) -> std::optional<Slot> {
        auto& entry = categories[category];
        for (auto* widget : sources) {
            const QString key = KeyOf(widget);
            if (entry.removed.contains(key)) {
                return std::nullopt;
            }
            if (entry.slot_map.contains(key)) {
                return entry.slot_map.value(key);
            }
        }
        if (entry.more_section == -1) {
            entry.more_section = static_cast<int>(entry.section_rows.size());
            NewSection(category, {}, {}, tr("More"));
        }
        Slot slot;
        if (!sources.isEmpty()) {
            slot.key = KeyOf(sources.front());
        }
        slot.section = entry.more_section;
        slot.order = entry.advanced_rows;
        return slot;
    };
    QHBoxLayout* toggle_box = nullptr;
    QWidget* toggle_source = nullptr;
    const auto start_section = [&](const QString& title) {
        rows = nullptr;
        section_title = title;
        toggle_box = nullptr;
    };
    const auto add_row = [&](const QString& title, const QString& tooltip,
                             const QList<QWidget*>& sources, QWidget* control) {
        toggle_box = nullptr;
        if (curated) {
            const auto slot = curated_slot(sources);
            if (!slot) {
                control->deleteLater();
                return;
            }
            auto* row = RowOf(PlaceRow(category, *slot, title.isEmpty() ? page.name : title,
                                       Summary(tooltip), PlainText(tooltip), control));
            row->setProperty("sourceVisible", true);
            new VisibilityMirror(sources, source, row, changed);
            return;
        }
        auto* layout = group();
        AddRow(layout, title.isEmpty() ? page.name : title, Summary(tooltip),
               RowIcon(title, section_title.isEmpty() ? page.name : section_title, icon), color,
               control,
               PlainText(tooltip));
        auto* row = layout->itemAt(layout->count() - 1)->widget();
        if (!sources.isEmpty()) {
            row->setProperty("settingKey", KeyOf(sources.front()));
        }
        row->setProperty("sourceVisible", true);
        new VisibilityMirror(sources, source, row, changed);
    };
    const auto add_note = [&](QLabel* label) {
        toggle_box = nullptr;
        if (curated) {
            return;
        }
        auto* note = Text(PlainText(label->text()), 12, 500, true);
        note->setWordWrap(true);
        note->setContentsMargins(18, 10, 18, 10);
        note->setObjectName(QStringLiteral("settingsRow"));
        note->setProperty("searchText", note->text());
        note->setProperty("sourceVisible", true);
        group()->addWidget(note);
        new VisibilityMirror({label}, source, note, changed);
    };
    const auto add_view = [&](QAbstractItemView* view) {
        std::optional<Slot> slot;
        if (curated) {
            slot = curated_slot({view});
            if (!slot) {
                return;
            }
        }
        QWidget* const origin = view->parentWidget();
        auto* block = new QWidget;
        auto* block_layout = new QVBoxLayout(block);
        block_layout->setContentsMargins(0, 0, 0, 0);
        block_layout->setSpacing(2);
        if (!section_title.isEmpty() && rows == nullptr) {
            auto* label = Text(section_title, 13, 600, true);
            label->setContentsMargins(6, 4, 6, 6);
            block_layout->addWidget(label);
        }
        auto* card = new Surface(Color::FillFaint(), GroupRadius, Color::StrokeSubtle());
        auto* card_layout = new QVBoxLayout(card);
        card_layout->setContentsMargins(8, 8, 8, 8);
        card_layout->setSpacing(8);
        view->setStyleSheet(ItemViewStyle());
        view->setFrameShape(QFrame::NoFrame);
        view->setMinimumHeight(260);
        card_layout->addWidget(view);
        auto* tools = new QHBoxLayout;
        tools->setContentsMargins(4, 0, 4, 2);
        tools->setSpacing(8);
        for (auto* button : origin->findChildren<QPushButton*>()) {
            if (consumed.contains(button) || button->isCheckable() ||
                !button->isVisibleTo(source) || button->text().isEmpty()) {
                continue;
            }
            consumed.insert(button);
            tools->addWidget(BindButton(button));
        }
        tools->addStretch();
        card_layout->addLayout(tools);
        block_layout->addWidget(card);
        block->setProperty("sourceVisible", true);
        if (slot) {
            block->setObjectName(QStringLiteral("settingsRow"));
            block->setProperty("searchText", section_title);
            block->setProperty("settingKey", slot->key);
            categories[category].section_rows[slot->section]->addWidget(block);
        } else if (in_advanced) {
            group()->addWidget(block);
        } else {
            AddBlock(category, block, section_title + QChar::fromLatin1('\n') + page.name, false);
        }
        if (origin != source) {
            new VisibilityMirror({origin}, source, block, changed);
        }
        start_section({});
    };

    std::function<void(QLayout*)> walk_layout;
    std::function<void(const QList<QWidget*>&)> process;
    const auto setting_row = [&](ConfigurationShared::Widget* setting) {
        if (!setting->Valid()) {
            return;
        }
        auto* control = BindSetting(setting);
        if (control == nullptr) {
            return;
        }
        const auto buttons = setting->findChildren<QPushButton*>(Qt::FindDirectChildrenOnly);
        if (std::any_of(buttons.cbegin(), buttons.cend(), [setting](QPushButton* button) {
                return button != setting->restore_button;
            })) {
            auto* box = new QWidget;
            box->setProperty("spotlightTransparent", true);
            auto* box_layout = new QHBoxLayout(box);
            box_layout->setContentsMargins(0, 0, 0, 0);
            box_layout->setSpacing(8);
            for (auto* button : buttons) {
                if (button == setting->restore_button) {
                    continue;
                }
                auto* proxy = BindButton(button);
                proxy->setProperty("sourceVisible", true);
                new VisibilityMirror({button}, setting, proxy, [proxy] {
                    proxy->setVisible(proxy->property("sourceVisible").toBool());
                });
                box_layout->addWidget(proxy);
            }
            box_layout->addWidget(control);
            control = box;
        }
        QString title;
        if (auto* label = setting->findChild<QLabel*>()) {
            title = label->text();
        }
        if (title.isEmpty() && setting->checkbox != nullptr) {
            title = setting->checkbox->text();
        }
        add_row(CleanLabel(title), setting->toolTip(), {setting}, control);
    };
    const auto bind = [&](QWidget* widget) -> QWidget* {
        if (auto* combo = qobject_cast<QComboBox*>(widget)) {
            return BindCombo(combo);
        }
        if (auto* line = qobject_cast<QLineEdit*>(widget)) {
            return BindLineEdit(line);
        }
        if (qobject_cast<QAbstractSpinBox*>(widget)) {
            return BindSpin(widget);
        }
        if (auto* slider = qobject_cast<QSlider*>(widget)) {
            return BindSlider(slider);
        }
        if (auto* button = qobject_cast<QAbstractButton*>(widget)) {
            if (button->isCheckable() && !qobject_cast<QRadioButton*>(button)) {
                return BindToggle(button);
            }
            return BindButton(button);
        }
        return nullptr;
    };
    const auto row_title = [](QWidget* widget) {
        if (auto* button = qobject_cast<QAbstractButton*>(widget)) {
            if (!CleanLabel(button->text()).isEmpty()) {
                return CleanLabel(button->text());
            }
        }
        if (!widget->accessibleName().isEmpty()) {
            return widget->accessibleName();
        }
        return CleanLabel(PlainText(widget->toolTip()).section(QChar::fromLatin1('\n'), 0, 0));
    };
    process = [&](const QList<QWidget*>& widgets) {
        QLabel* label = nullptr;
        QList<QWidget*> controls;
        QList<QRadioButton*> radios;
        const auto flush = [&] {
            if (!radios.isEmpty()) {
                auto* control = RadioControl(radios);
                const QString title = label ? CleanLabel(label->text())
                                            : (section_title.isEmpty() ? page.name : section_title);
                add_row(title, label ? label->toolTip() : radios.front()->toolTip(),
                        {radios.cbegin(), radios.cend()}, control);
                radios.clear();
                label = nullptr;
            }
            if (controls.isEmpty()) {
                if (label != nullptr && !CleanLabel(label->text()).isEmpty()) {
                    add_note(label);
                }
                label = nullptr;
                return;
            }
            auto* first = controls.front();
            QWidget* control = nullptr;
            QHBoxLayout* toggle_layout = nullptr;
            QString title;
            QString tooltip;
            if (label == nullptr && controls.size() == 1 && qobject_cast<QPushButton*>(first) &&
                !static_cast<QPushButton*>(first)->isCheckable() &&
                !CleanLabel(static_cast<QPushButton*>(first)->text()).isEmpty()) {
                auto* button = static_cast<QAbstractButton*>(first);
                button->setProperty("spotlightBound", true);
                if (toggle_box != nullptr && OnSameLine(toggle_source, button)) {
                    auto* manage = Manage(CleanLabel(button->text()));
                    MirrorEnabled(button, manage);
                    connect(manage, &QAbstractButton::clicked, button, &QAbstractButton::click);
                    toggle_box->insertWidget(0, manage);
                    toggle_box = nullptr;
                    controls.clear();
                    return;
                }
                auto* manage = Manage();
                MirrorEnabled(button, manage);
                connect(manage, &QAbstractButton::clicked, button, &QAbstractButton::click);
                control = manage;
                title = CleanLabel(button->text());
                tooltip = button->toolTip();
            } else {
                auto* box = new QWidget;
                box->setProperty("spotlightTransparent", true);
                auto* box_layout = new QHBoxLayout(box);
                box_layout->setContentsMargins(0, 0, 0, 0);
                box_layout->setSpacing(8);
                for (auto* widget : controls) {
                    consumed.insert(widget);
                    if (auto* bound = bind(widget)) {
                        box_layout->addWidget(bound);
                    }
                }
                control = box;
                title = label ? CleanLabel(label->text()) : row_title(first);
                tooltip = label && !label->toolTip().isEmpty() ? label->toolTip()
                                                                : first->toolTip();
                if (controls.size() == 1 && qobject_cast<QAbstractButton*>(first) &&
                    static_cast<QAbstractButton*>(first)->isCheckable()) {
                    toggle_layout = box_layout;
                }
            }
            QList<QWidget*> sources = controls;
            add_row(title, tooltip, sources, control);
            if (toggle_layout != nullptr) {
                toggle_box = toggle_layout;
                toggle_source = first;
            }
            controls.clear();
            label = nullptr;
        };
        for (auto* widget : widgets) {
            if (consumed.contains(widget)) {
                continue;
            }
            if (IsBound(widget)) {
                if (controls.isEmpty() && radios.isEmpty()) {
                    label = nullptr;
                }
                continue;
            }
            if (auto* setting = qobject_cast<ConfigurationShared::Widget*>(widget)) {
                flush();
                setting_row(setting);
            } else if (auto* text = qobject_cast<QLabel*>(widget)) {
                if (text->text().isEmpty()) {
                    continue;
                }
                flush();
                label = text;
            } else if (auto* box = qobject_cast<QGroupBox*>(widget)) {
                flush();
                start_section(CleanLabel(box->title()));
                if (box->isCheckable() && !box->property("spotlightBound").toBool()) {
                    add_row(CleanLabel(box->title()), box->toolTip(), {box}, BindToggle(box));
                }
                if (box->layout() != nullptr) {
                    walk_layout(box->layout());
                }
                start_section({});
            } else if (auto* tabs = qobject_cast<QTabWidget*>(widget)) {
                flush();
                for (int i = 0; i < tabs->count(); ++i) {
                    start_section(CleanLabel(tabs->tabText(i)));
                    process({tabs->widget(i)});
                }
                start_section({});
            } else if (auto* area = qobject_cast<QScrollArea*>(widget)) {
                flush();
                if (area->widget() != nullptr && area->widget()->layout() != nullptr) {
                    walk_layout(area->widget()->layout());
                } else if (area->layout() != nullptr) {
                    walk_layout(area->layout());
                }
            } else if (auto* view = qobject_cast<QAbstractItemView*>(widget)) {
                flush();
                add_view(view);
            } else if (auto* radio = qobject_cast<QRadioButton*>(widget)) {
                if (!controls.isEmpty()) {
                    flush();
                }
                radios.append(radio);
            } else if (auto* check = qobject_cast<QCheckBox*>(widget)) {
                if (label == nullptr || !controls.isEmpty()) {
                    flush();
                    auto* check_box = new QWidget;
                    check_box->setProperty("spotlightTransparent", true);
                    auto* box_layout = new QHBoxLayout(check_box);
                    box_layout->setContentsMargins(0, 0, 0, 0);
                    box_layout->setSpacing(8);
                    auto* toggle = BindToggle(check);
                    toggle->setAccessibleName(CleanLabel(check->text()));
                    box_layout->addWidget(toggle);
                    add_row(CleanLabel(check->text()), check->toolTip(), {check}, check_box);
                    toggle_box = box_layout;
                    toggle_source = check;
                } else {
                    controls.append(check);
                }
            } else if (IsControl(widget)) {
                if (!radios.isEmpty()) {
                    flush();
                }
                controls.append(widget);
            } else if (widget->layout() != nullptr) {
                flush();
                walk_layout(widget->layout());
            }
        }
        flush();
    };

    std::function<void(QLayout*, QList<QWidget*>&)> collect = [&](QLayout* layout,
                                                                QList<QWidget*>& out) {
        for (int i = 0; i < layout->count(); ++i) {
            auto* item = layout->itemAt(i);
            if (auto* widget = item->widget()) {
                out.append(widget);
            } else if (auto* nested = item->layout()) {
                collect(nested, out);
            }
        }
    };
    walk_layout = [&](QLayout* layout) {
        if (auto* grid = qobject_cast<QGridLayout*>(layout)) {
            std::map<int, std::vector<std::pair<int, QLayoutItem*>>> grid_rows;
            for (int index = 0; index < grid->count(); ++index) {
                int row = 0;
                int column = 0;
                int row_span = 0;
                int column_span = 0;
                grid->getItemPosition(index, &row, &column, &row_span, &column_span);
                grid_rows[row].emplace_back(column, grid->itemAt(index));
            }
            for (auto& [row, items] : grid_rows) {
                std::stable_sort(items.begin(), items.end(),
                                 [](const auto& a, const auto& b) { return a.first < b.first; });
                QList<QWidget*> unit;
                for (const auto& [column, item] : items) {
                    if (auto* widget = item->widget()) {
                        unit.append(widget);
                    } else if (auto* nested = item->layout()) {
                        collect(nested, unit);
                    }
                }
                process(unit);
            }
            return;
        }
        if (auto* form = qobject_cast<QFormLayout*>(layout)) {
            for (int row = 0; row < form->rowCount(); ++row) {
                QList<QWidget*> unit;
                for (auto role : {QFormLayout::LabelRole, QFormLayout::FieldRole,
                                  QFormLayout::SpanningRole}) {
                    if (auto* item = form->itemAt(row, role)) {
                        if (auto* widget = item->widget()) {
                            unit.append(widget);
                        } else if (auto* nested = item->layout()) {
                            collect(nested, unit);
                        }
                    }
                }
                process(unit);
            }
            return;
        }
        auto* box = qobject_cast<QBoxLayout*>(layout);
        if (box != nullptr && (box->direction() == QBoxLayout::LeftToRight ||
                               box->direction() == QBoxLayout::RightToLeft)) {
            QList<QWidget*> unit;
            collect(box, unit);
            process(unit);
            return;
        }
        for (int i = 0; i < layout->count(); ++i) {
            auto* item = layout->itemAt(i);
            if (auto* widget = item->widget()) {
                process({widget});
            } else if (auto* nested = item->layout()) {
                walk_layout(nested);
            }
        }
    };
    if (source->layout() != nullptr) {
        walk_layout(source->layout());
    }
}

QWidget* SettingsPage::CurrentPanel() const {
    return current_category < 0 ? nullptr : categories[current_category].panel;
}

QWidget* SettingsPage::Rows() const {
    return scroll->widget();
}

QWidget* SettingsPage::PaneOf(const QWidget* control) const {
    return navigation->isAncestorOf(control) ? navigation : cue_bar->parentWidget();
}

void SettingsPage::SetCues(const QList<ControllerCue>& cues) {
    cue_bar->SetCues(cues);
}

bool SettingsPage::NavigateBack() {
    if (IsBigPictureActive() && !search->text().isEmpty()) {
        search->clear();
        return true;
    }
    if (current_category == -1 || categories[current_category].parent == -1) {
        return false;
    }
    SetCategory(categories[current_category].parent);
    return true;
}

void SettingsPage::SetCategory(int category) {
    if (category < 0 || category >= categories.size()) {
        return;
    }
    if (filtering) {
        unfiltered_category = category;
        search->clear();
        return;
    }
    Build(category, true);
    if (current_category != -1 && current_category != category) {
        categories[current_category].panel->hide();
        const int previous_parent = categories[current_category].parent;
        const int prev_top = previous_parent == -1 ? current_category : previous_parent;
        categories[prev_top].button->setChecked(false);
        if (auto* pill = qobject_cast<PillButton*>(categories[prev_top].phone_button)) {
            pill->setChecked(false);
            pill->SetKind(PillButton::Kind::Control);
        }
    }
    current_category = category;
    const auto& entry = categories[category];
    entry.panel->show();
    const int active_top = entry.parent == -1 ? category : entry.parent;
    auto* button = categories[active_top].button;
    button->setChecked(true);
    if (auto* pill = qobject_cast<PillButton*>(categories[active_top].phone_button)) {
        pill->setChecked(true);
        pill->SetKind(PillButton::Kind::Accent);
        if (phone_pill_scroll != nullptr) {
            phone_pill_scroll->ensureWidgetVisible(pill, 24, 0);
        }
    }
    parent_link->setVisible(entry.parent != -1);
    UpdateInsets();
    rail_scroll->ensureWidgetVisible(button, 0, 0);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    if (entry.parent != -1) {
        parent_name->setText(categories[entry.parent].title);
    }
    heading->setText(entry.title);
    empty->hide();
    RefreshCategory(category);
    if (IsBigPictureActive() && entry.parent != -1) {
        if (auto* selector = entry.panel->findChild<SegmentedControl*>()) {
            window()->setAttribute(Qt::WA_KeyboardFocusChange);
            selector->setFocus(Qt::TabFocusReason);
        }
    }
    scroll->verticalScrollBar()->setValue(0);
}

void SettingsPage::SetTab(int category, const QString& tab) {
    categories[category].active_chip = tab;
    SetCategory(category);
}

void SettingsPage::SetSearchAliases(const QString& key, const QStringList& aliases) {
    search_aliases[key] = aliases.join(QLatin1Char(' '));
}

void SettingsPage::SetProfileWidget(QWidget* widget) {
    if (IsBigPictureActive()) {
        profile_button = qobject_cast<QAbstractButton*>(widget);
        navigation->layout()->addWidget(widget);
        UpdateInsets();
        return;
    }
    auto* footer = new QWidget;
    footer->setProperty("spotlightTransparent", true);
    auto* layout = new QVBoxLayout(footer);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(9);
    auto* divider = new Surface(Color::Divider(), 0);
    divider->setFixedHeight(1);
    layout->addWidget(divider);
    layout->addWidget(widget);
    navigation->layout()->addWidget(footer);
}

void SettingsPage::SetFooter(QWidget* widget) {
    widget->setProperty("spotlightTransparent", true);
    if (IsBigPictureActive()) {
        for (auto* label : widget->findChildren<QLabel*>()) {
            label->setWordWrap(true);
        }
    }
    main_column->addWidget(widget);
}

void SettingsPage::SetGame(const QString& title, const QPixmap& icon) {
    scope_button->setText(title);
    scope_button->setIcon(QIcon(WholeIcon(icon, 32, devicePixelRatioF())));
}

bool SettingsPage::RefreshCategory(int index) {
    const auto source_visible = [](const QWidget* widget) {
        const auto value = widget->property("sourceVisible");
        return !value.isValid() || value.toBool();
    };
    const auto& entry = categories[index];
    const auto query = SearchWords(search->text()).split(QLatin1Char(' '), Qt::SkipEmptyParts);
    bool any = false;
    for (const auto& block : entry.blocks) {
        if (!source_visible(block.widget)) {
            block.widget->hide();
            continue;
        }
        const QString context = filtering ? SearchContext(entry, block.widget) : QString{};
        const QString prefix = context + QLatin1Char(' ') + block.search_label;
        bool visible = false;
        const auto rows = block.widget->findChildren<QWidget*>(QStringLiteral("settingsRow"));
        if (rows.isEmpty()) {
            visible = !block.widget->property("advancedSection").toBool() &&
                      (!filtering || Matches(prefix, query) || MatchesWidget(block.widget, query));
        }
        for (auto* row : rows) {
            bool shown = source_visible(row);
            if (shown && filtering) {
                const auto key = row->property("settingKey").toString();
                auto terms = QStringList{prefix, key, search_aliases.value(key)};
                for (auto* parent = row; parent != block.widget; parent = parent->parentWidget()) {
                    terms << parent->property("searchText").toString();
                }
                shown = (index != quick_category || !key.isEmpty()) &&
                        Matches(terms.join(QLatin1Char(' ')), query);
            }
            row->setVisible(shown);
            visible |= shown;
            auto* copy = qobject_cast<QAbstractButton*>(row->property("rowCopy").value<QObject*>());
            if (!copy) {
                continue;
            }
            auto* path = copy->findChild<QLabel*>(QStringLiteral("searchPath"));
            if (shown && filtering && !path) {
                path = Text(context, 13, 400, true);
                path->setObjectName(QStringLiteral("searchPath"));
                path->setWordWrap(true);
                static_cast<QVBoxLayout*>(copy->layout())->insertWidget(1, path);
                const auto tab = block.widget->property("chipGroup").toString();
                copy->setAccessibleName(tr("Show %1 in %2").arg(copy->accessibleName(), context));
                connect(copy, &QAbstractButton::clicked, row, [this, index, tab, row] {
                    if (!filtering) {
                        return;
                    }
                    SetTab(index, tab);
                    QTimer::singleShot(0, row, [this, row] { scroll->ensureWidgetVisible(row); });
                });
            }
            if (path) {
                path->setVisible(filtering);
                copy->setAttribute(Qt::WA_TransparentForMouseEvents, !filtering);
                copy->setFocusPolicy(filtering ? Qt::StrongFocus : Qt::NoFocus);
                copy->setCursor(filtering ? Qt::PointingHandCursor : Qt::ArrowCursor);
            }
        }
        block.widget->setVisible(visible);
        if (auto* header =
                qobject_cast<QWidget*>(block.widget->property("sectionHeader").value<QObject*>())) {
            const bool redundant = IsBigPictureActive() &&
                                   block.widget->property("sectionTitle").toString() ==
                                       block.widget->property("chipGroup").toString() &&
                                   header->property("titleOnly").toBool();
            header->setVisible(!filtering && !redundant);
        }
        any |= visible;
    }
    if (entry.sections_area) {
        bool sections = false;
        auto* chips = static_cast<ChipBar*>(entry.chips);
        QSet<QString> shown_groups;
        for (auto* section : entry.section_widgets) {
            if (!section->isHidden()) {
                sections = true;
                shown_groups.insert(section->property("chipGroup").toString());
            }
        }
        auto& active = categories[index].active_chip;
        if (!filtering && !shown_groups.contains(active)) {
            active.clear();
            for (auto* chip : chips->Chips()) {
                if (shown_groups.contains(chip->text())) {
                    active = chip->text();
                    break;
                }
            }
        }
        for (auto* chip : chips->Chips()) {
            chip->setVisible(shown_groups.contains(chip->text()));
            chip->setChecked(chip->text() == active);
        }
        if (!filtering) {
            for (auto* section : entry.section_widgets) {
                if (section->property("chipGroup").toString() != active) {
                    section->hide();
                }
            }
        }
        const bool show_tabs = !filtering && shown_groups.size() > 1;
        if (entry.tab_scroll) {
            entry.tab_scroll->setVisible(show_tabs);
            chips->FitTabs(entry.tab_scroll, SettingsMetrics(size()));
        } else {
            chips->setVisible(show_tabs);
            chips->Relayout();
        }
        entry.sections_area->setVisible(sections);
    }
    return any;
}

QString SettingsPage::SearchContext(const Category& entry, const QWidget* section) const {
    QStringList path;
    if (entry.parent != -1) {
        path << categories[entry.parent].title;
    }
    path << entry.title;
    const QString tab = section->property("chipGroup").toString();
    if (!tab.isEmpty() && tab != path.back()) {
        path << tab;
    }
    return path.join(QStringLiteral(" › "));
}

void SettingsPage::UpdateSearch() {
    const QString text = search->text().trimmed();
    if (text.isEmpty() && !filtering) {
        return;
    }
    const bool active = !text.isEmpty();
    if (active && !filtering) {
        unfiltered_category = current_category;
    }
    filtering = active;
    bool any = false;
    for (int i = 0; i < categories.size(); ++i) {
        if (filtering && i != quick_category) {
            Build(i, true);
        }
        auto& entry = categories[i];
        const bool shown = RefreshCategory(i) && filtering;
        entry.panel->setVisible(shown);
        entry.button->setChecked(false);
        if (IsBigPictureActive()) {
            auto* pill = static_cast<PillButton*>(entry.phone_button);
            pill->setChecked(false);
            pill->SetKind(PillButton::Kind::Control);
        }
        any |= shown;
    }
    if (!filtering) {
        SetCategory(std::exchange(unfiltered_category, -1));
        return;
    }
    parent_link->hide();
    navigation->show();
    UpdateInsets();
    heading->setText(tr("Search results"));
    empty->setVisible(!any);
    scroll->verticalScrollBar()->setValue(0);
}

QLabel* SettingsPage::Text(const QString& text, int size, int weight, bool secondary) {
    auto* label = new QLabel(text);
    label->setTextFormat(Qt::PlainText);
    label->setFont(Font(size, weight));
    label->setStyleSheet(
        QStringLiteral("QLabel { background: transparent; border: none; color: %1; }")
            .arg(CssColor(secondary ? Color::TextSecondary() : Color::Text())));
    return label;
}

QLabel* SettingsPage::ElidingText(const QString& text, int size, int weight, bool secondary,
                                  Qt::TextElideMode mode) {
    return new ElidingLabel(text, size, weight, secondary, mode);
}

QWidget* SettingsPage::ActionBar(const QList<QWidget*>& actions, int spacing) {
    auto* bar = new QWidget;
    bar->setProperty("spotlightTransparent", true);
    auto* layout = new ActionFlowLayout(bar, spacing);
    for (auto* action : actions) {
        if (action != nullptr) {
            layout->addWidget(action);
        }
    }
    return bar;
}

QWidget* SettingsPage::Note(const QString& text) {
    auto* note = new QWidget;
    note->setProperty("spotlightTransparent", true);
    auto* layout = new QHBoxLayout(note);
    layout->setContentsMargins(8, 2, 8, 2);
    layout->setSpacing(8);
    auto* icon = new QLabel;
    icon->setPixmap(
        IconPixmap(QStringLiteral("info"), 14, Color::TextSecondary(), note->devicePixelRatioF()));
    icon->setContentsMargins(0, 1, 0, 0);
    layout->addWidget(icon, 0, Qt::AlignTop);
    auto* label = Text(text, 12, 400, true);
    label->setWordWrap(true);
    layout->addWidget(label, 1, Qt::AlignTop);
    return note;
}

QPixmap SettingsPage::WholeIcon(const QPixmap& icon, int size, qreal dpr) {
    return WholeIcon(icon, QSize(size, size), dpr);
}

QPixmap SettingsPage::WholeIcon(const QPixmap& icon, QSize size, qreal dpr) {
    const qreal radius = size.width() > size.height() ? 10 : 9;
    QPixmap result(size * dpr);
    result.setDevicePixelRatio(dpr);
    result.fill(Qt::transparent);
    QPainter painter(&result);
    painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
    if (icon.isNull()) {
        const int glyph = std::min(size.width(), size.height()) / 2;
        painter.setPen(Qt::NoPen);
        painter.setBrush(Color::Fill());
        painter.drawRoundedRect(QRectF(QPointF(), size), radius, radius);
        painter.drawPixmap(
            (size.width() - glyph) / 2, (size.height() - glyph) / 2,
            IconPixmap(QStringLiteral("game-controller"), glyph, Color::TextMuted(), dpr));
        return result;
    }
    const QSizeF image_size = icon.size().scaled(size * dpr, Qt::KeepAspectRatio) / dpr;
    const QRectF target((size.width() - image_size.width()) / 2,
                        (size.height() - image_size.height()) / 2, image_size.width(),
                        image_size.height());
    QPainterPath path;
    path.addRoundedRect(target, radius, radius);
    painter.setClipPath(path);
    painter.drawPixmap(target, icon, icon.rect());
    return result;
}

QWidget* SettingsPage::Card(const QString& icon, int image_size) {
    if (image_size > 0) {
        auto* tile = new Surface(Color::Fill(), Radius::Card);
        tile->setFixedSize(image_size, image_size);
        auto* layout = new QVBoxLayout(tile);
        auto* label = new QLabel;
        label->setPixmap(
            IconPixmap(icon, image_size / 2, Color::Text(), tile->devicePixelRatioF()));
        layout->addWidget(label, 0, Qt::AlignCenter);
        return tile;
    }
    return new Surface(Color::FillFaint(), Radius::Card, Color::StrokeSubtle());
}

QWidget* SettingsPage::RowOf(QLabel* detail) {
    return qobject_cast<QWidget*>(detail->property("rowWidget").value<QObject*>());
}

void SettingsPage::NestRow(QLabel* detail) {
    if (IsBigPictureActive()) {
        RowOf(detail)->setProperty("nested", true);
        return;
    }
    auto* layout = static_cast<QHBoxLayout*>(RowOf(detail)->layout());
    const auto margins = layout->contentsMargins();
    layout->setContentsMargins(46, margins.top(), margins.right(), margins.bottom());
    layout->insertWidget(0, new Elbow, 0, Qt::AlignVCenter);
}

StatusBanner::StatusBanner() : icon{new QLabel}, text{new QLabel} {
    setProperty("spotlightTransparent", true);
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(14, 12, 14, 12);
    layout->setSpacing(10);
    icon->setFixedSize(16, 16);
    layout->addWidget(icon, 0, Qt::AlignTop);
    text->setWordWrap(true);
    text->setTextFormat(Qt::PlainText);
    text->setTextInteractionFlags(Qt::TextSelectableByMouse);
    text->setFont(Font(13, 500));
    layout->addWidget(text, 1);
}

void StatusBanner::Set(const QString& message, Tone tone_) {
    tone = tone_;
    text->setText(message);
    const QColor ink = Ink();
    SetTextColor(text, tone == Tone::Info ? Color::TextSecondary()
                       : IsLight()        ? ink
                                          : ink.lighter(115));
    icon->setPixmap(IconPixmap(tone == Tone::Success ? u"check-circle"
                               : tone == Tone::Info  ? u"info"
                                                     : u"warning-circle",
                               16, ink, devicePixelRatioF()));
    setVisible(!message.isEmpty());
    update();
}

void StatusBanner::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    QColor fill = Ink();
    QColor stroke = Ink();
    fill.setAlpha(tone == Tone::Info ? 0x0d : 0x1a);
    stroke.setAlpha(tone == Tone::Info ? 0x24 : 0x52);
    painter.setPen(QPen(stroke, 1));
    painter.setBrush(fill);
    painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 12, 12);
}

QColor StatusBanner::Ink() const {
    switch (tone) {
    case Tone::Success:
        return Color::Success();
    case Tone::Warning:
        return Color::Warning();
    case Tone::Error:
        return Color::Destructive();
    case Tone::Info:
        break;
    }
    return Color::TextSecondary();
}

QWidget* SettingsPage::Badge(const QString& text, const QColor& fill, const QColor& ink) {
    auto* badge = new Surface(fill, IsBigPictureActive() ? 18 : 12);
    badge->setProperty("settingsBadge", true);
    auto* layout = new QHBoxLayout(badge);
    layout->setContentsMargins(10, 0, 10, 0);
    auto* label = Text(text, 12, 600);
    label->setStyleSheet(
        QStringLiteral("QLabel { background: transparent; color: %1; }").arg(CssColor(ink)));
    layout->addWidget(label, 0, Qt::AlignVCenter);
    badge->setFixedHeight(24);
    badge->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    return badge;
}

QLabel* SettingsPage::AddRow(QVBoxLayout* group, const QString& title, const QString& description,
                             const QString& icon, const QColor& color, QWidget* control,
                             const QString& tooltip, const QPixmap& image) {
    auto* row = new SettingsRow;
    row->setObjectName(QStringLiteral("settingsRow"));
    row->setProperty("spotlightTransparent", true);
    row->setProperty("searchText", QString(title + QChar::fromLatin1('\n') + description +
                                           QChar::fromLatin1('\n') + tooltip));
    if (!tooltip.isEmpty() && tooltip != description) {
        row->setToolTip(tooltip);
    }
    const bool dense = group->parentWidget()->property("denseRows").toBool();
    row->setMinimumHeight(dense ? 44 : 62);
    auto* layout = new QHBoxLayout(row);
    const int inset = dense ? 12 : 22;
    const int padding = dense ? 4 : 8;
    layout->setContentsMargins(inset, padding, inset, padding);
    layout->setSpacing(dense ? 8 : 16);
    if (!image.isNull()) {
        const QSize size = image.width() > image.height() ? QSize(96, 54) : QSize(40, 40);
        auto* picture = new QLabel;
        picture->setFixedSize(size);
        picture->setPixmap(WholeIcon(image, size, row->devicePixelRatioF()));
        layout->addWidget(picture, 0, Qt::AlignVCenter);
    } else if (!IsBigPictureActive() && !icon.isEmpty() && !dense &&
               !group->parentWidget()->property("compactRows").toBool()) {
        layout->addWidget(new IconTile(icon, color), 0, Qt::AlignVCenter);
    }
    auto* copy = new QVBoxLayout;
    copy->setSpacing(3);
    auto* title_line = new QHBoxLayout;
    title_line->setSpacing(8);
    auto* name = Text(title, dense ? 13 : 15, 500);
    name->setWordWrap(true);
    title_line->addWidget(name, 1);
    auto* detail = Text(description, 13, 400, true);
    detail->setWordWrap(true);
    copy->addLayout(title_line);
    // A widget, not an aligned sub-layout: an aligned layout gets the height its labels need at
    // their preferred width, which clipped wrapped titles next to wide controls.
    auto* copy_box = new RowCopy;
    copy_box->setAccessibleName(title);
    copy_box->setFocusPolicy(Qt::NoFocus);
    copy_box->setAttribute(Qt::WA_TransparentForMouseEvents);
    row->setProperty("rowCopy", QVariant::fromValue<QObject*>(copy_box));
    copy_box->setProperty("spotlightTransparent", true);
    copy_box->setLayout(copy);
    copy->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(copy_box, 1, Qt::AlignVCenter);
    detail->setProperty("rowWidget", QVariant::fromValue<QObject*>(row));
    if (control != nullptr) {
        if (control->metaObject() == &QWidget::staticMetaObject) {
            control->setProperty("spotlightTransparent", true);
        }
        if (auto* badge = control->findChild<QWidget*>(QStringLiteral("titleBadge"))) {
            title_line->addWidget(badge, 0, Qt::AlignVCenter);
        }
        if (auto* line = control->findChild<QWidget*>(QStringLiteral("detailLine"))) {
            copy->addWidget(line);
        }
        control->setAccessibleName(title);
        layout->addWidget(control);
        if (auto* manage = qobject_cast<QAbstractButton*>(control);
            manage != nullptr && manage->property("spotlightManageRow").toBool()) {
            row->SetRowAction(manage);
        } else {
            for (auto* child : control->findChildren<QAbstractButton*>()) {
                if (child->property("spotlightManageRow").toBool()) {
                    row->SetRowAction(child);
                    break;
                }
            }
        }
    }
    auto* status =
        control ? control->findChild<QLabel*>(QStringLiteral("overrideStatus")) : nullptr;
    if (status && IsBigPictureActive()) {
        copy->addWidget(detail);
    } else if (status && !description.isEmpty()) {
        auto* line = new QHBoxLayout;
        line->setSpacing(4);
        line->addWidget(status);
        line->addWidget(Text(QStringLiteral("·"), 13, 400, true));
        line->addWidget(detail, 1);
        copy->insertLayout(1, line);
    } else {
        if (status) {
            copy->insertWidget(1, status);
        }
        copy->addWidget(detail);
    }
    row->SetContent(name, detail, control);
    group->addWidget(row);
    detail->setVisible(!description.isEmpty());
    return detail;
}

QAbstractButton* SettingsPage::Manage(const QString& text) {
    if (IsBigPictureActive() && !text.isEmpty()) {
        auto* button = new PillButton(text);
        button->setProperty("spotlightManageRow", true);
        return button;
    }
    return new ManageButton(text);
}

QAbstractButton* SettingsPage::SectionLink(const QString& title) {
    return new HeaderAction(title, HeaderAction::Kind::Link);
}

ConfigurationShared::Widget* SettingsPage::Editor(QWidget* page,
                                                  const Settings::BasicSetting& setting) {
    for (auto* editor : page->findChildren<ConfigurationShared::Widget*>()) {
        if (editor->Valid() && editor->SettingId() == setting.Id()) {
            return editor;
        }
    }
    return nullptr;
}

QString SettingsPage::ClosedSettingLabel(const QComboBox* source, u32 setting_id, int index) {
    const auto value = source->itemData(index).toUInt();
    if (setting_id == Settings::values.resolution_setup.Id()) {
        Settings::ResolutionScalingInfo info{};
        Settings::TranslateResolutionInfo(static_cast<Settings::ResolutionSetup>(value), info);
        return tr("%1×").arg(info.up_factor);
    } else if (setting_id == Settings::values.frame_gen_type.Id()) {
        switch (static_cast<Settings::FrameGenType>(value)) {
        case Settings::FrameGenType::Lsfg:
            return tr("LSFG");
        case Settings::FrameGenType::OpticalFlow:
            return tr("Optical Flow");
        case Settings::FrameGenType::NvidiaDlssG:
            return tr("DLSS FG");
        case Settings::FrameGenType::FlyHigh:
            return tr("FlyHigh");
        }
    } else if (setting_id == Settings::values.scaling_filter.Id()) {
        switch (static_cast<Settings::ScalingFilter>(value)) {
        case Settings::ScalingFilter::Fsr:
            return tr("FSR 1");
        case Settings::ScalingFilter::Fsr3:
            return tr("FSR 1 Soft");
        case Settings::ScalingFilter::Sgsr:
            return tr("SGSR");
        case Settings::ScalingFilter::SgsrEdge:
            return tr("SGSR EdgeDir");
        default:
            break;
        }
    }
    return source->itemText(index);
}

QComboBox* SettingsPage::BindCombo(QComboBox* source, const QString& placeholder,
                                   std::function<QString(const QComboBox&, int)> closed_label,
                                   std::function<void()> before_popup) {
    source->setProperty("spotlightBound", true);
    auto* proxy = new ComboPill(std::move(closed_label), std::move(before_popup));
    proxy->setModel(source->model());
    proxy->setPlaceholderText(placeholder);
    const auto sync = [source, proxy] {
        if (proxy->currentIndex() != source->currentIndex()) {
            const QSignalBlocker blocker(proxy);
            proxy->setCurrentIndex(source->currentIndex());
        }
        proxy->Refresh();
    };
    MirrorEnabled(source, proxy);
    sync();
    connect(source, &QComboBox::currentIndexChanged, proxy, sync);
    connect(source, &QComboBox::currentTextChanged, proxy, sync);
    connect(proxy, &QComboBox::activated, source,
            [source](int index) { SetComboIndex(source, index); });
    return proxy;
}

void SettingsPage::SetComboIndex(QComboBox* source, int index) {
    if (source->isEnabled() && index >= 0 && index < source->count()) {
        source->setCurrentIndex(index);
        emit source->activated(index);
    }
}

QWidget* SettingsPage::BindToggle(QAbstractButton* source) {
    source->setProperty("spotlightBound", true);
    auto* toggle = new ToggleSwitch;
    toggle->setChecked(source->isChecked());
    MirrorEnabled(source, toggle);
    connect(source, &QAbstractButton::toggled, toggle, &QAbstractButton::setChecked);
    connect(toggle, &QAbstractButton::clicked, source, [source](bool checked) {
        if (source->isChecked() != checked) {
            source->click();
        }
    });
    return toggle;
}

QWidget* SettingsPage::BindToggle(QGroupBox* source) {
    source->setProperty("spotlightBound", true);
    auto* toggle = new ToggleSwitch;
    toggle->setChecked(source->isChecked());
    MirrorEnabled(source, toggle);
    connect(source, &QGroupBox::toggled, toggle, &QAbstractButton::setChecked);
    connect(toggle, &QAbstractButton::toggled, source, &QGroupBox::setChecked);
    return toggle;
}

void SettingsPage::WatchOverride(ConfigurationShared::Widget* source, QWidget* context,
                                 std::function<void()> update) {
    new WatchWidget(source, context, QEvent::DynamicPropertyChange, std::move(update));
}

QWidget* SettingsPage::BindSetting(ConfigurationShared::Widget* source) {
    QWidget* editor = nullptr;
    if (source->combobox != nullptr) {
        editor = BindCombo(source->combobox, {}, [source](const QComboBox& combo, int index) {
            return ClosedSettingLabel(&combo, source->SettingId(), index);
        });
    } else if (auto* slider = source->slider) {
        const auto labels = source->findChildren<QLabel*>();
        QLabel* feedback = labels.size() >= 2 ? labels.back() : nullptr;
        auto* value = Text(feedback ? feedback->text() : QString::number(slider->value()), 13, 600);
        value->setProperty("sliderValue", true);
        value->setMinimumWidth(44);
        value->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        connect(slider, &QSlider::valueChanged, value, [slider, value, feedback] {
            value->setText(feedback ? feedback->text() : QString::number(slider->value()));
        });
        editor = new QWidget;
        editor->setProperty("spotlightTransparent", true);
        auto* horizontal = new QHBoxLayout(editor);
        horizontal->setContentsMargins(0, 0, 0, 0);
        horizontal->setSpacing(6);
        horizontal->addWidget(BindSlider(slider));
        horizontal->addWidget(value);
    } else if (source->spinbox != nullptr || source->double_spinbox != nullptr ||
               source->date_time_edit != nullptr) {
        QWidget* spin = source->spinbox;
        if (spin == nullptr) {
            spin = source->double_spinbox;
        }
        if (spin == nullptr) {
            spin = source->date_time_edit;
        }
        editor = BindSpin(spin);
        if (source->SettingId() == Settings::values.fps_limit.Id() &&
            source->spinbox->specialValueText().isEmpty()) {
            editor->findChild<QSpinBox*>()->setSpecialValueText(tr("Auto"));
        }
    } else if (source->line_edit != nullptr) {
        editor = BindLineEdit(source->line_edit);
    } else if (!source->radio_buttons.empty()) {
        QList<QRadioButton*> radios;
        for (const auto& [value, radio] : source->radio_buttons) {
            radios.append(radio);
        }
        editor = RadioControl(radios);
    }
    if (source->checkbox != nullptr) {
        auto* toggle = BindToggle(source->checkbox);
        if (editor == nullptr) {
            editor = toggle;
        } else {
            auto* pair = new QWidget;
            pair->setProperty("spotlightTransparent", true);
            auto* layout = new QHBoxLayout(pair);
            layout->setContentsMargins(0, 0, 0, 0);
            layout->setSpacing(12);
            layout->addWidget(editor);
            layout->addWidget(toggle);
            editor = pair;
        }
    }
    if (editor == nullptr || source->restore_button == nullptr) {
        return editor;
    }
    auto* combined = WithOverride(
        editor, [source] { return source->property("custom").toBool(); },
        [reset = source->restore_button] { reset->click(); }, GlobalValue(source));
    WatchOverride(source, combined, [combined] { RefreshOverride(combined); });
    MirrorEnabled(source, combined->findChild<QWidget*>(QStringLiteral("overrideReset")));
    return combined;
}

QWidget* SettingsPage::WithOverride(QWidget* control, std::function<bool()> is_custom,
                                    std::function<void()> reset_value,
                                    const QString& global_value) {
    auto* combined = new QWidget;
    combined->setProperty("spotlightTransparent", true);
    auto* layout = new QHBoxLayout(combined);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(16);
    auto* status = Text({}, 13, 400);
    status->setObjectName(QStringLiteral("overrideStatus"));
    status->setWordWrap(true);
    auto* reset = new CircleButton(QStringLiteral("arrow-counter-clockwise"), 34);
    reset->SetTint(Color::Accent());
    reset->setObjectName(QStringLiteral("overrideReset"));
    reset->setAccessibleName(tr("Use global setting"));
    reset->setToolTip(reset->accessibleName());
    reset->setFocusPolicy(Qt::StrongFocus);
    connect(reset, &QAbstractButton::clicked, combined, [reset_value] { reset_value(); });
    layout->addWidget(status);
    layout->addWidget(control);
    layout->addWidget(reset);
    auto* state = new OverrideState(combined, [status, reset, is_custom, global_value] {
        const bool custom = is_custom();
        if (global_value.isEmpty()) {
            status->setText(custom ? tr("Changed") : tr("Global"));
        } else {
            status->setText(
                (custom ? tr("Changed · Global: %1") : tr("Global · %1")).arg(global_value));
        }
        SetTextColor(status, custom ? Color::Accent() : Color::TextSecondary());
        reset->setVisible(custom);
    });
    state->setObjectName(QStringLiteral("overrideState"));
    state->update();
    return combined;
}

void SettingsPage::RefreshOverride(QWidget* combined) {
    if (auto* state = combined->findChild<QObject*>(QStringLiteral("overrideState"))) {
        static_cast<OverrideState*>(state)->update();
    }
}

QWidget* SettingsPage::BindSpin(QWidget* source) {
    source->setProperty("spotlightBound", true);
    QAbstractSpinBox* proxy = nullptr;
    if (auto* spin = qobject_cast<QSpinBox*>(source)) {
        auto* copy = new QSpinBox;
        copy->setRange(spin->minimum(), spin->maximum());
        copy->setSingleStep(spin->singleStep());
        copy->setPrefix(spin->prefix());
        copy->setSuffix(spin->suffix().isEmpty() || !spin->suffix().front().isLetter()
                            ? spin->suffix()
                            : QChar::fromLatin1(' ') + spin->suffix());
        copy->setSpecialValueText(spin->specialValueText());
        copy->setDisplayIntegerBase(spin->displayIntegerBase());
        copy->setValue(spin->value());
        connect(spin, &QSpinBox::valueChanged, copy, &QSpinBox::setValue);
        connect(copy, &QSpinBox::valueChanged, spin, &QSpinBox::setValue);
        proxy = copy;
    } else if (auto* real = qobject_cast<QDoubleSpinBox*>(source)) {
        auto* copy = new QDoubleSpinBox;
        copy->setDecimals(real->decimals());
        copy->setRange(real->minimum(), real->maximum());
        copy->setSingleStep(real->singleStep());
        copy->setPrefix(real->prefix());
        copy->setSuffix(real->suffix());
        copy->setSpecialValueText(real->specialValueText());
        copy->setValue(real->value());
        connect(real, &QDoubleSpinBox::valueChanged, copy, &QDoubleSpinBox::setValue);
        connect(copy, &QDoubleSpinBox::valueChanged, real, &QDoubleSpinBox::setValue);
        proxy = copy;
    } else if (auto* date = qobject_cast<QDateTimeEdit*>(source)) {
        auto* copy = new QDateTimeEdit;
        copy->setDisplayFormat(date->displayFormat());
        copy->setDateTimeRange(date->minimumDateTime(), date->maximumDateTime());
        copy->setDateTime(date->dateTime());
        connect(date, &QDateTimeEdit::dateTimeChanged, copy, &QDateTimeEdit::setDateTime);
        connect(copy, &QDateTimeEdit::dateTimeChanged, date, &QDateTimeEdit::setDateTime);
        proxy = copy;
    }
    if (proxy == nullptr) {
        return nullptr;
    }
    auto* field = NumberField(proxy);
    MirrorEnabled(source, field);
    return field;
}

QWidget* SettingsPage::BindSlider(QSlider* source) {
    source->setProperty("spotlightBound", true);
    auto* proxy = new SlimSlider;
    proxy->setRange(source->minimum(), source->maximum());
    proxy->setSingleStep(source->singleStep());
    proxy->setPageStep(source->pageStep());
    proxy->setInvertedAppearance(source->invertedAppearance());
    proxy->setValue(source->value());
    connect(source, &QSlider::valueChanged, proxy, &QSlider::setValue);
    connect(proxy, &QSlider::valueChanged, source, [source](int next) {
        if (source->value() != next) {
            source->setValue(next);
            emit source->actionTriggered(QAbstractSlider::SliderMove);
        }
    });
    if (IsBigPictureActive()) {
        MirrorEnabled(source, proxy);
        return proxy;
    }
    auto* minus = new GlyphButton(QStringLiteral("\u2212"));
    auto* plus = new GlyphButton(QStringLiteral("+"));
    const bool inverted = source->invertedAppearance();
    connect(minus, &QAbstractButton::clicked, proxy, [proxy, inverted] {
        proxy->triggerAction(inverted ? QAbstractSlider::SliderSingleStepAdd
                                      : QAbstractSlider::SliderSingleStepSub);
    });
    connect(plus, &QAbstractButton::clicked, proxy, [proxy, inverted] {
        proxy->triggerAction(inverted ? QAbstractSlider::SliderSingleStepSub
                                      : QAbstractSlider::SliderSingleStepAdd);
    });
    auto* control = new QWidget;
    control->setProperty("spotlightTransparent", true);
    auto* layout = new QHBoxLayout(control);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);
    layout->addWidget(minus);
    layout->addWidget(proxy);
    layout->addWidget(plus);
    MirrorEnabled(source, control);
    return control;
}

QWidget* SettingsPage::BindLineEdit(QLineEdit* source) {
    source->setProperty("spotlightBound", true);
    auto* edit = new QLineEdit;
    edit->setFont(Font(13));
    edit->setFrame(false);
    edit->setStyleSheet(FieldStyle(QStringLiteral("QLineEdit")));
    edit->setPlaceholderText(source->placeholderText());
    edit->setEchoMode(source->echoMode());
    edit->setReadOnly(source->isReadOnly());
    edit->setMaxLength(source->maxLength());
    edit->setInputMask(source->inputMask());
    edit->setValidator(source->validator());
    edit->setText(source->text());
    edit->setCursorPosition(0);
    connect(source, &QLineEdit::textChanged, edit, [edit](const QString& text) {
        if (edit->text() != text) {
            edit->setText(text);
            edit->setCursorPosition(0);
        }
    });
    connect(edit, &QLineEdit::textEdited, source, [source](const QString& text) {
        source->setText(text);
        emit source->textEdited(text);
    });
    connect(edit, &QLineEdit::editingFinished, source, &QLineEdit::editingFinished);
    connect(edit, &QLineEdit::returnPressed, source, &QLineEdit::returnPressed);
    auto* field = new FieldPill(edit);
    auto* layout = new QHBoxLayout(field);
    layout->setContentsMargins(14, 0, 14, 0);
    layout->addWidget(edit);
    field->setMinimumWidth(220);
    field->setMaximumWidth(320);
    field->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    MirrorEnabled(source, field);
    return field;
}

QAbstractButton* SettingsPage::BindButton(QAbstractButton* source, const QString& text) {
    source->setProperty("spotlightBound", true);
    const QString label = text.isEmpty() ? CleanLabel(source->text()) : text;
    QAbstractButton* proxy = nullptr;
    if (!label.isEmpty()) {
        proxy = new PillButton(label);
    } else if (!source->icon().isNull()) {
        proxy = new SwatchButton(source);
    } else {
        proxy = new CircleButton(QStringLiteral("folder-open"), 34);
    }
    proxy->setFocusPolicy(Qt::StrongFocus);
    proxy->setToolTip(source->toolTip());
    proxy->setAccessibleName(label.isEmpty() ? source->toolTip() : label);
    MirrorEnabled(source, proxy);
    connect(proxy, &QAbstractButton::clicked, source, [source, proxy, text] {
        source->click();
        if (text.isEmpty() && !CleanLabel(source->text()).isEmpty() &&
            proxy->text() != CleanLabel(source->text())) {
            proxy->setText(CleanLabel(source->text()));
            proxy->updateGeometry();
        }
        proxy->update();
    });
    return proxy;
}

} // namespace Spotlight
