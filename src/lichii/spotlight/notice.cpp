// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/notice.h"

#include <QEvent>
#include <QPainter>

#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {

namespace {

constexpr int PaddingX = 14;
constexpr int PaddingY = 12;
constexpr int IconSize = 16;
constexpr int IconGap = 10;

struct Palette {
    QColor tint;
    QColor fill;
    QColor stroke;
    QColor text;
    const char16_t* icon;
};

QColor Tinted(QColor color, int alpha) {
    color.setAlpha(alpha);
    return color;
}

Palette ToneColors(Notice::Tone tone) {
    switch (tone) {
    case Notice::Tone::Success:
        return {Color::Success(), Tinted(Color::Success(), 0x14), Tinted(Color::Success(), 0x33),
                Color::TextSoft(), u"check-circle"};
    case Notice::Tone::Error:
        return {Color::Destructive(), Tinted(Color::Destructive(), 0x1f),
                Tinted(Color::Destructive(), 0x40), Color::DestructiveText(), u"warning-circle"};
    case Notice::Tone::Warning:
        return {Color::Warning(), Tinted(Color::Warning(), 0x14), Tinted(Color::Warning(), 0x33),
                Color::WarningText(), u"warning-circle"};
    case Notice::Tone::Neutral:
        break;
    }
    return {Color::TextSecondary(), Color::Ink(0x0a), Color::StrokeSubtle(), Color::TextSoft(),
            u"info"};
}

} // namespace

Notice::Notice(QWidget* parent) : QLabel(parent) {
    setWordWrap(true);
    setTextFormat(Qt::PlainText);
    setFont(Font(13, 400));
    setContentsMargins(PaddingX + IconSize + IconGap, PaddingY, PaddingX, PaddingY);
    SetTone(Tone::Neutral);
}

void Notice::SetTone(Tone tone_) {
    tone = tone_;
    SetTextColor(this, ToneColors(tone).text);
    update();
}

void Notice::changeEvent(QEvent* event) {
    QLabel::changeEvent(event);
    if (event->type() == QEvent::FontChange) {
        const bool next = IsBigPictureActive() && font().pixelSize() >= 17;
        if (large != next) {
            large = next;
            setContentsMargins(
                large ? QMargins(51, 13, 17, 13)
                      : QMargins(PaddingX + IconSize + IconGap, PaddingY, PaddingX, PaddingY));
        }
    }
}

void Notice::paintEvent(QPaintEvent* event) {
    const auto colors = ToneColors(tone);
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(large ? Qt::NoPen : QPen(colors.stroke, 1));
        painter.setBrush(large ? Tinted(tone == Tone::Neutral ? Color::Info() : colors.tint, 0x1a)
                               : colors.fill);
        const int radius = large ? 15 : 14;
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
        const int line = fontMetrics().height();
        const int icon = large ? 23 : IconSize;
        painter.drawPixmap(
            large ? 17 : PaddingX, contentsMargins().top() + (line - icon) / 2,
            IconPixmap(QStringView{colors.icon}, icon, colors.tint, devicePixelRatioF()));
    }
    QLabel::paintEvent(event);
}

} // namespace Spotlight
