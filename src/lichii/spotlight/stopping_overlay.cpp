// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/stopping_overlay.h"

#include <QEvent>
#include <QPainter>
#include <QTimer>
#include <QVariantAnimation>

#include "lichii/spotlight/game_overlay_scale.h"
#include "lichii/spotlight/theme.h"

namespace Spotlight {

namespace {

constexpr int SpinnerSize = 44;
constexpr int Gap = 14;
constexpr int TitleHeight = 26;
constexpr int NextHeight = 17;

} // namespace

StoppingOverlay::StoppingOverlay(QWidget* game_, const QString& next_, QWidget* parent)
    : QWidget(parent, Qt::Tool | Qt::FramelessWindowHint), game(game_), next(next_),
      spin(new QVariantAnimation(this)) {
    setAttribute(Qt::WA_TranslucentBackground);
    setWindowModality(Qt::WindowModal);
    setCursor(Qt::BusyCursor);
    spin->setStartValue(0.0);
    spin->setEndValue(360.0);
    spin->setDuration(900);
    spin->setLoopCount(-1);
    connect(spin, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
        angle = value.toReal();
        update(Spinner());
    });
    game->installEventFilter(this);
    parent->installEventFilter(this);
    QTimer::singleShot(150, this, [this] {
        if (parentWidget()->isVisible()) {
            Follow();
            show();
        }
    });
}

void StoppingOverlay::Follow() {
    const QWidget* area = game->isVisible() ? game : parentWidget();
    setGeometry(QRect{area->mapToGlobal(QPoint{}), area->size()});
}

bool StoppingOverlay::eventFilter(QObject* watched, QEvent* event) {
    if (isVisible() && (event->type() == QEvent::Move || event->type() == QEvent::Resize)) {
        Follow();
    }
    return QWidget::eventFilter(watched, event);
}

void StoppingOverlay::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    spin->start();
}

void StoppingOverlay::hideEvent(QHideEvent* event) {
    QWidget::hideEvent(event);
    spin->stop();
}

QRect StoppingOverlay::Spinner() const {
    const qreal scale = GameOverlayScale(size());
    const int gap = IsBigPictureActive() ? 12 : Gap;
    const int content = SpinnerSize + gap + TitleHeight + (next.isEmpty() ? 0 : gap + NextHeight);
    const int diameter = qRound(SpinnerSize * scale);
    return QRect{(width() - diameter) / 2, (height() - qRound(content * scale)) / 2, diameter,
                 diameter};
}

void StoppingOverlay::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const bool bp = IsBigPictureActive();
    painter.fillRect(rect(), Color::WithAlpha(Color::DialogScrim(), IsLight() ? 0x87
                                                                    : bp      ? 0xcc
                                                                              : 0xc7));

    const QRect spinner = Spinner();
    const qreal scale = GameOverlayScale(size());
    const qreal inset = (bp ? 2 : 4) * scale;
    const QRectF ring = QRectF(spinner).adjusted(inset, inset, -inset, -inset);
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(Color::Stroke(), 4 * scale));
    painter.drawEllipse(ring);
    painter.setPen(QPen(Color::Accent(), 4 * scale, Qt::SolidLine, Qt::RoundCap));
    painter.drawArc(ring, static_cast<int>((90 - angle) * 16), -126 * 16);

    const int gap = qRound((bp ? 12 : Gap) * scale);
    int top = spinner.bottom() + 1 + gap;
    painter.setFont(Font(qRound(20 * scale), 600));
    painter.setPen(Color::Text());
    painter.drawText(QRect{0, top, width(), qRound(TitleHeight * scale)}, Qt::AlignCenter,
                     tr("Closing software…"));
    if (!next.isEmpty()) {
        top += qRound(TitleHeight * scale) + gap;
        painter.setFont(Font(qRound(13 * scale)));
        painter.setPen(bp ? Color::TextSoft() : Color::TextSecondary());
        painter.drawText(QRect{0, top, width(), qRound(NextHeight * scale)}, Qt::AlignCenter, next);
    }
}

} // namespace Spotlight
