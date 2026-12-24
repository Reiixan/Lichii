// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/fullscreen_hint.h"

#include <algorithm>
#include <QEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPropertyAnimation>
#include <QTimer>

#include "lichii/spotlight/game_overlay_scale.h"
#include "lichii/spotlight/theme.h"

namespace Spotlight {
namespace {

Qt::WindowFlags Flags(FullscreenHint::Kind kind) {
    const auto type = IsBigPictureActive() ? Qt::ToolTip : Qt::Tool;
    const auto flags = type | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint;
    return kind == FullscreenHint::Kind::Shaders
               ? flags | Qt::WindowTransparentForInput | Qt::WindowDoesNotAcceptFocus
               : flags;
}

int KeyWidth(const QString& key) {
    return QFontMetrics(Font(11, 600)).horizontalAdvance(key) + 16;
}

} // namespace

FullscreenHint::FullscreenHint(Kind kind_, QWidget* parent)
    : QWidget(parent, Flags(kind_)), kind(kind_), timer(new QTimer(this)),
      fade(new QPropertyAnimation(this, "windowOpacity", this)) {
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    if (kind_ == Kind::Controls) {
        connect(&ControllerHints::Instance(), &ControllerHints::Changed, this,
                qOverload<>(&QWidget::update));
        setFixedHeight(77);
        setMouseTracking(true);
    } else {
        setFixedHeight(36);
        setAttribute(Qt::WA_TransparentForMouseEvents);
    }
    timer->setSingleShot(true);
    fade->setDuration(400);
    fade->setStartValue(1.0);
    fade->setEndValue(0.0);
    fade->setEasingCurve(QEasingCurve::OutCubic);
    connect(timer, &QTimer::timeout, this, [this] { fade->start(); });
    connect(fade, &QPropertyAnimation::finished, this, &QWidget::hide);
}

void FullscreenHint::ShowControls(QWidget* widget, const QString& menu, const QString& controller,
                                  const QString& fullscreen) {
    menu_key = menu;
    controller_key = controller;
    exit_key = fullscreen;
    ShowAt(widget);
}

void FullscreenHint::ShowShaders(QWidget* widget, int count) {
    SetShaderCount(count);
    if (count > 0) {
        ShowAt(widget);
    }
}

void FullscreenHint::SetShaderCount(int count) {
    if (count <= 0) {
        hide();
        return;
    }
    const QString label =
        count == 1 ? tr("Building 1 shader") : tr("Building %1 shaders").arg(count);
    if (label == text) {
        return;
    }
    text = label;
    Position();
    update();
}

void FullscreenHint::ShowAt(QWidget* widget) {
    if (anchor) {
        anchor->removeEventFilter(this);
    }
    anchor = widget;
    const auto flags = Flags(kind);
    if (parentWidget() != anchor->window() || windowType() != (flags & Qt::WindowType_Mask)) {
        setParent(anchor->window(), flags);
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_ShowWithoutActivating);
    }
    anchor->installEventFilter(this);
    fade->stop();
    setWindowOpacity(1);
    Position();
    show();
    timer->start(kind == Kind::Controls ? 7600 : 2600);
}

void FullscreenHint::Position() {
    if (!anchor) {
        return;
    }
    scale = GameOverlayScale(anchor->size());
    const bool phone = FormFactorForSize(anchor->size()) == BigPictureFormFactor::Phone;
    const int side = phone ? 10 : qRound(20 * scale);
    if (kind == Kind::Controls) {
        setFixedSize(std::min(qRound(640 * scale), anchor->width() - side * 2), qRound(77 * scale));
        const int bottom = phone ? 81 : qRound(47 * scale);
        move(anchor->mapToGlobal(
            QPoint{(anchor->width() - width()) / 2, anchor->height() - height() - bottom}));
    } else {
        const int length = 14 + 16 + 8 + QFontMetrics(Font(13, 600)).horizontalAdvance(text) + 14;
        setFixedSize(QSize{length, 36} * scale);
        move(anchor->mapToGlobal(QPoint{anchor->width() - width() - side, phone ? 67 : side}));
    }
}

QRect FullscreenHint::DismissRect() const {
    const QRect button = ButtonRect();
    return QRect{button.topLeft() * scale, button.size() * scale};
}

QRect FullscreenHint::ButtonRect() const {
    const int button = QFontMetrics(Font(13, 700)).horizontalAdvance(tr("Got it")) + 28;
    return {qRound(width() / scale) - 16 - button, (77 - 32) / 2, button, 32};
}

bool FullscreenHint::eventFilter(QObject* watched, QEvent* event) {
    if (watched == anchor && (event->type() == QEvent::Resize || event->type() == QEvent::Move)) {
        Position();
    }
    return QWidget::eventFilter(watched, event);
}

void FullscreenHint::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    const qreal ratio = devicePixelRatioF() * scale;
    painter.scale(scale, scale);
    const QRect bounds{QPoint{}, size() / scale};
    const bool bp = IsBigPictureActive();
    if (kind == Kind::Shaders) {
        painter.setBrush(bp ? Color::HudSolid() : Color::Hud());
        painter.drawRoundedRect(bounds, 18, 18);
        painter.drawPixmap(14, 10, IconPixmap(u"circle-notch", 16, Color::Warning(), ratio));
        painter.setFont(Font(13, 600));
        painter.setPen(Color::Text());
        painter.drawText(QRect{38, 0, bounds.width() - 52, bounds.height()}, Qt::AlignVCenter,
                         text);
        return;
    }

    painter.setBrush(bp ? Color::WithAlpha(Color::HudSolid(), 0xf2) : Color::HudSolid());
    painter.drawRoundedRect(bounds, 18, 18);
    const QRect dismiss = ButtonRect();
    const int left = bp && bounds.width() < 360 ? 12 : 52;
    if (left == 52) {
        painter.drawPixmap(
            16, (bounds.height() - 24) / 2,
            IconPixmap(bp ? u"game-controller" : u"keyboard", 24, Color::Text(), ratio));
    }
    painter.setFont(Font(14, 700));
    painter.setPen(Color::Text());
    const int available = dismiss.left() - left - 8;
    const QString title = tr("Open the in-game menu");
    painter.drawText(QRect{left, 14, bp ? available : bounds.width() - left, 19}, Qt::AlignVCenter,
                     bp ? painter.fontMetrics().elidedText(title, Qt::ElideRight, available)
                        : title);

    int x = left;
    const int y = 39;
    const QColor note = Color::TextSoft();
    const auto key = [&](const QString& label) {
        const QRectF cap{qreal(x), qreal(y), qreal(KeyWidth(label)), 24};
        painter.setPen(QPen(Color::Ink(0x33, 0x40), 1));
        painter.setBrush(Color::Ink(0x24));
        painter.drawRoundedRect(cap.adjusted(0.5, 0.5, -0.5, -0.5), Radius::KeyCap, Radius::KeyCap);
        painter.setFont(Font(11, 600));
        painter.setPen(Color::Text());
        painter.drawText(cap, Qt::AlignCenter, label);
        x += KeyWidth(label) + 6;
    };
    const auto words = [&](const QString& label) {
        painter.setFont(Font(12));
        painter.setPen(note);
        const int advance = painter.fontMetrics().horizontalAdvance(label);
        painter.drawText(QRect{x, y, advance + 1, 24}, Qt::AlignVCenter, label);
        x += advance + 6;
    };
    if (bp) {
        key(ControllerGlyphLabel(ControllerGlyph::Home));
    } else {
        if (!menu_key.isEmpty()) {
            key(menu_key);
        }
        if (!controller_key.isEmpty()) {
            if (!menu_key.isEmpty()) {
                words(tr("or"));
            }
            key(controller_key);
        }
        if (!exit_key.isEmpty()) {
            words(menu_key.isEmpty() && controller_key.isEmpty() ? tr("Leave fullscreen")
                                                                 : tr("· leave fullscreen"));
            key(exit_key);
        }
    }

    painter.setPen(Qt::NoPen);
    painter.setBrush(dismiss_hovered ? Color::InverseHover() : Color::Text());
    painter.drawRoundedRect(dismiss, 16, 16);
    painter.setFont(Font(13, 700));
    painter.setPen(Color::InverseInk());
    painter.drawText(dismiss, Qt::AlignCenter, tr("Got it"));
}

void FullscreenHint::mousePressEvent(QMouseEvent* event) {
    if (kind == Kind::Controls && event->button() == Qt::LeftButton &&
        DismissRect().contains(event->position().toPoint())) {
        hide();
        emit Dismissed();
    }
}

void FullscreenHint::mouseMoveEvent(QMouseEvent* event) {
    const bool hovered = DismissRect().contains(event->position().toPoint());
    if (hovered != dismiss_hovered) {
        dismiss_hovered = hovered;
        setCursor(hovered ? Qt::PointingHandCursor : Qt::ArrowCursor);
        update();
    }
}

void FullscreenHint::hideEvent(QHideEvent* event) {
    QWidget::hideEvent(event);
    timer->stop();
    fade->stop();
}

} // namespace Spotlight
