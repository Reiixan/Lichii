// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>

#include <QCoreApplication>
#include <QImage>
#include <QPainter>
#include <QPixmapCache>

#include "lichii/game/artwork_image.h"
#include "lichii/game/console_badge.h"

namespace ConsoleBadge {

namespace {

using Lichii::LibraryPlatform;

struct Metrics {
    int height;
    int padding;
    int symbol;
};
constexpr Metrics Full{22, 5, 14};
constexpr Metrics Compact{16, 3, 10};

// The two parts of :/img/switch2_logo.png.
constexpr QRect Symbol{0, 2, 262, 262};
constexpr QRect SymbolAndTwo{0, 0, 498, 266};

const QRect& Source(LibraryPlatform console) {
    return console == LibraryPlatform::Switch2 ? SymbolAndTwo : Symbol;
}

QSizeF LogoSize(LibraryPlatform console, const Metrics& metrics) {
    return QSizeF(Source(console).size()) * metrics.symbol / Symbol.height();
}

QPixmap Logo(LibraryPlatform console, const Metrics& metrics, qreal ratio) {
    const QString key = QStringLiteral("console-badge:%1:%2:%3")
                            .arg(static_cast<int>(console))
                            .arg(metrics.symbol)
                            .arg(ratio);
    QPixmap logo;
    if (QPixmapCache::find(key, &logo)) {
        return logo;
    }
    static const QImage image(QStringLiteral(":/img/switch2_logo.png"));
    logo = QPixmap::fromImage(
        image.copy(Source(console))
            .scaled((LogoSize(console, metrics) * ratio).toSize(), Qt::IgnoreAspectRatio,
                    Qt::SmoothTransformation));
    logo.setDevicePixelRatio(ratio);
    QPixmapCache::insert(key, logo);
    return logo;
}

} // namespace

QSize Size(LibraryPlatform console, bool compact) {
    const Metrics& metrics = compact ? Compact : Full;
    const int width = static_cast<int>(std::ceil(LogoSize(console, metrics).width()));
    return {width + 2 * metrics.padding, metrics.height};
}

QString Name(LibraryPlatform console) {
    return console == LibraryPlatform::Switch2
               ? QCoreApplication::translate("ConsoleBadge", "Switch 2")
               : QCoreApplication::translate("ConsoleBadge", "Switch 1");
}

void Paint(QPainter& painter, const QRect& rect, LibraryPlatform console) {
    if (rect.isEmpty()) {
        return;
    }
    const Metrics& metrics = rect.height() == Compact.height ? Compact : Full;
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    // White in both looks: the logo's red needs it to stand out on any artwork.
    painter.setPen(QPen(QColor(0, 0, 0, 0x30), 1));
    painter.setBrush(QColor(0xff, 0xff, 0xff, 0xf5));
    const qreal radius = metrics.height * 0.32;
    painter.drawRoundedRect(QRectF(rect).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
    const QPixmap logo = Logo(console, metrics, painter.device()->devicePixelRatioF());
    const QSizeF size = logo.deviceIndependentSize();
    ArtworkImage::DrawPixmap(painter,
                             QRectF(rect).center() - QPointF(size.width(), size.height()) / 2,
                             logo);
    painter.restore();
}

} // namespace ConsoleBadge
