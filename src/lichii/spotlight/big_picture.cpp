// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>

#include <QFontMetrics>
#include <QPainter>
#include <QPainterPath>
#include <QPixmapCache>

#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/theme.h"

namespace Spotlight {

namespace {

std::atomic<bool> big_picture_active{false};

void PaintDpad(QPainter& painter, const QRectF& rect, const QColor& fill, const QColor& cutout) {
    const qreal s = std::min(rect.width(), rect.height());
    const qreal cx = rect.center().x();
    const qreal cy = rect.center().y();
    const qreal arm = s * 0.30;
    const qreal len = s * 0.86;
    const qreal r = s * 0.08;

    QPainterPath cross;
    cross.setFillRule(Qt::WindingFill);
    cross.addRoundedRect(QRectF(cx - arm / 2.0, cy - len / 2.0, arm, len), r, r);
    cross.addRoundedRect(QRectF(cx - len / 2.0, cy - arm / 2.0, len, arm), r, r);

    painter.setPen(Qt::NoPen);
    painter.setBrush(fill);
    painter.drawPath(cross.simplified());

    const qreal dot = s * 0.14;
    painter.setBrush(cutout);
    painter.drawEllipse(QPointF(cx, cy), dot / 2.0, dot / 2.0);
}

void PaintShoulder(QPainter& painter, const QRectF& rect, const QString& label, const QColor& fill,
                   const QColor& ink) {
    const qreal w = rect.width();
    const qreal h = rect.height() * 0.68;
    const QRectF pill(rect.left(), rect.center().y() - h / 2.0, w, h);
    painter.setPen(Qt::NoPen);
    painter.setBrush(fill);
    painter.drawRoundedRect(pill, h * 0.42, h * 0.42);

    painter.setPen(ink);
    painter.setFont(Font(std::max(9, qRound(h * 0.66)), 700));
    painter.drawText(pill, Qt::AlignCenter, label);
}

void PaintCircleBadge(QPainter& painter, const QRectF& rect, ControllerGlyph glyph,
                      const QColor& fill, const QColor& ink) {
    const qreal d = std::min(rect.width(), rect.height()) * 0.88;
    const QRectF circle(rect.center().x() - d / 2.0, rect.center().y() - d / 2.0, d, d);
    painter.setPen(Qt::NoPen);
    painter.setBrush(fill);
    painter.drawEllipse(circle);

    using Layout = ControllerHints::Layout;
    const auto layout = ControllerHints::Instance().CurrentLayout();
    if (glyph == ControllerGlyph::Home && layout == Layout::Nintendo) {
        const int size = std::max(10, qRound(d * 0.56));
        painter.drawPixmap(circle.center() - QPointF(size / 2.0, size / 2.0),
                           IconPixmap(u"house", size, ink, painter.device()->devicePixelRatioF()));
        return;
    }

    painter.translate(circle.center());
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(ink, d * 0.085, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    const qreal r = d * 0.22;
    if (layout == Layout::PlayStation) {
        switch (glyph) {
        case ControllerGlyph::A:
            painter.drawEllipse(QPointF{}, r * 1.15, r * 1.15);
            return;
        case ControllerGlyph::B:
            painter.drawLine(QPointF(-r, -r), QPointF(r, r));
            painter.drawLine(QPointF(-r, r), QPointF(r, -r));
            return;
        case ControllerGlyph::X:
            painter.drawPolygon(QPolygonF{{0, -1.3 * r}, {-1.3 * r, r}, {1.3 * r, r}});
            return;
        case ControllerGlyph::Y:
            painter.drawRect(QRectF(-r, -r, 2 * r, 2 * r));
            return;
        case ControllerGlyph::Minus:
            painter.drawLine(QPointF(-r, -r), QPointF(-r / 2, 0));
            painter.drawLine(QPointF(0, -r), QPointF(0, 0));
            painter.drawLine(QPointF(r, -r), QPointF(r / 2, 0));
            return;
        default:
            break;
        }
    }
    if (layout != Layout::Nintendo && glyph == ControllerGlyph::Plus) {
        for (int i = -1; i <= 1; ++i) {
            painter.drawLine(QPointF(-r, i * r * 0.85), QPointF(r, i * r * 0.85));
        }
        return;
    }
    if (layout == Layout::Xbox && glyph == ControllerGlyph::Minus) {
        painter.drawRect(QRectF(-r, -r, 1.5 * r, 1.5 * r));
        painter.setBrush(fill);
        painter.drawRect(QRectF(-r / 2, -r / 2, 1.5 * r, 1.5 * r));
        return;
    }
    const QString label = ControllerGlyphLabel(glyph);
    const qreal scale = label.size() > 2 ? 0.31 : label.size() == 2 ? 0.44 : 0.58;
    painter.setPen(ink);
    painter.setFont(Font(qRound(d * scale), 700));
    painter.drawText(QRectF(-d / 2, -d / 2, d, d), Qt::AlignCenter, label);
}

} // namespace

ControllerHints& ControllerHints::Instance() {
    static ControllerHints hints;
    return hints;
}

void ControllerHints::SetLayout(Layout next) {
    if (layout == next) {
        return;
    }
    layout = next;
    emit Changed();
}

QString ControllerGlyphLabel(ControllerGlyph glyph) {
    using Layout = ControllerHints::Layout;
    const auto layout = ControllerHints::Instance().CurrentLayout();
    const bool ps = layout == Layout::PlayStation;
    const bool xbox = layout == Layout::Xbox;
    switch (glyph) {
    case ControllerGlyph::Dpad:
        return ControllerHints::tr("D-pad");
    case ControllerGlyph::A:
        return ps ? QStringLiteral("○") : xbox ? QStringLiteral("B") : QStringLiteral("A");
    case ControllerGlyph::B:
        return ps ? QStringLiteral("×") : xbox ? QStringLiteral("A") : QStringLiteral("B");
    case ControllerGlyph::X:
        return ps ? QStringLiteral("△") : xbox ? QStringLiteral("Y") : QStringLiteral("X");
    case ControllerGlyph::Y:
        return ps ? QStringLiteral("□") : xbox ? QStringLiteral("X") : QStringLiteral("Y");
    case ControllerGlyph::Plus:
        return ps ? QStringLiteral("Options") : xbox ? QStringLiteral("Menu") : QStringLiteral("+");
    case ControllerGlyph::Minus:
        return ps ? QStringLiteral("Create") : xbox ? QStringLiteral("View") : QStringLiteral("−");
    case ControllerGlyph::L:
        return ps ? QStringLiteral("L1") : xbox ? QStringLiteral("LB") : QStringLiteral("L");
    case ControllerGlyph::R:
        return ps ? QStringLiteral("R1") : xbox ? QStringLiteral("RB") : QStringLiteral("R");
    case ControllerGlyph::Home:
        return ps ? QStringLiteral("PS") : xbox ? QStringLiteral("Xbox") : QStringLiteral("Home");
    }
    return {};
}

bool IsBigPictureActive() {
    return big_picture_active.load(std::memory_order_relaxed);
}

void SetBigPictureActive(bool active) {
    big_picture_active.store(active, std::memory_order_relaxed);
}

BigPictureFormFactor FormFactorForSize(QSize size, bool active) {
    if (!active) {
        return BigPictureFormFactor::Desktop;
    }
    const int width = size.width();
    const int height = size.height();
    if (width < 600) {
        return BigPictureFormFactor::Phone;
    }
    if (width >= 1280 && width >= height) {
        return BigPictureFormFactor::TV;
    }
    return BigPictureFormFactor::Tablet;
}

qreal BigPictureTvScale(QSize size) {
    if (size.width() <= 0 || size.height() <= 0) {
        return 1.0;
    }
    return std::clamp(std::min(size.width() / 1920.0, size.height() / 1080.0), 0.72, 2.0);
}

void PaintControllerGlyph(QPainter& painter, const QRectF& rect, ControllerGlyph glyph,
                          const QColor& badge_fill, const QColor& badge_ink) {
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    switch (glyph) {
    case ControllerGlyph::Dpad:
        PaintDpad(painter, rect, badge_fill, badge_ink);
        break;
    case ControllerGlyph::L:
    case ControllerGlyph::R:
        PaintShoulder(painter, rect, ControllerGlyphLabel(glyph), badge_fill, badge_ink);
        break;
    default:
        PaintCircleBadge(painter, rect, glyph, badge_fill, badge_ink);
        break;
    }
    painter.restore();
}

QPixmap ControllerGlyphPixmap(ControllerGlyph glyph, int size, const QColor& badge_fill,
                              const QColor& badge_ink, qreal device_pixel_ratio) {
    const QString key = QStringLiteral("bp-glyph:%1:%2:%3:%4:%5:%6")
                            .arg(static_cast<int>(glyph))
                            .arg(size)
                            .arg(badge_fill.rgba(), 0, 16)
                            .arg(badge_ink.rgba(), 0, 16)
                            .arg(device_pixel_ratio)
                            .arg(static_cast<int>(ControllerHints::Instance().CurrentLayout()));
    if (QPixmap cached; QPixmapCache::find(key, &cached)) {
        return cached;
    }
    const int px = std::max(1, qRound(size * device_pixel_ratio));
    QImage image(px, px, QImage::Format_ARGB32_Premultiplied);
    image.setDevicePixelRatio(device_pixel_ratio);
    image.fill(Qt::transparent);
    {
        QPainter painter(&image);
        PaintControllerGlyph(painter, QRectF(0, 0, size, size), glyph, badge_fill, badge_ink);
    }
    QPixmap pixmap = QPixmap::fromImage(std::move(image));
    pixmap.setDevicePixelRatio(device_pixel_ratio);
    QPixmapCache::insert(key, pixmap);
    return pixmap;
}

void PaintBigPictureFocusRing(QPainter& painter, const QRectF& rect, qreal radius) {
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(Color::WithAlpha(Color::Accent(), 0x55), 5.0));
    painter.drawRoundedRect(rect.adjusted(-1.0, -1.0, 1.0, 1.0), radius + 1.0, radius + 1.0);
    painter.setPen(QPen(Color::Accent(), 2.5));
    painter.drawRoundedRect(rect.adjusted(0.75, 0.75, -0.75, -0.75), radius, radius);
    painter.restore();
}

BigPictureCueBar::BigPictureCueBar(QWidget* parent) : QWidget(parent) {
    connect(&ControllerHints::Instance(), &ControllerHints::Changed, this,
            qOverload<>(&QWidget::update));
    setObjectName(QStringLiteral("spotlightBigPictureCueBar"));
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setStyleSheet(QStringLiteral("background: transparent;"));
    setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    hide();
}

void BigPictureCueBar::SetCues(QList<ControllerCue> next_cues) {
    if (cues == next_cues) {
        return;
    }
    cues = std::move(next_cues);
    const bool show_bar = form_factor != BigPictureFormFactor::Desktop &&
                          form_factor != BigPictureFormFactor::Phone && !cues.isEmpty();
    setVisible(show_bar);
    updateGeometry();
    update();
}

void BigPictureCueBar::SetFormFactor(BigPictureFormFactor factor) {
    if (form_factor == factor) {
        return;
    }
    form_factor = factor;
    const bool show_bar = form_factor != BigPictureFormFactor::Desktop &&
                          form_factor != BigPictureFormFactor::Phone && !cues.isEmpty();
    setVisible(show_bar);
    updateGeometry();
    update();
}

void BigPictureCueBar::SetScale(qreal scale) {
    const qreal clamped = std::clamp(scale, 0.72, 2.0);
    if (qFuzzyCompare(tv_scale, clamped)) {
        return;
    }
    tv_scale = clamped;
    updateGeometry();
    update();
}

void BigPictureCueBar::SetEmbedded(bool value) {
    if (embedded == value) {
        return;
    }
    embedded = value;
    updateGeometry();
    update();
}

int BigPictureCueBar::GlyphSize() const {
    return form_factor == BigPictureFormFactor::TV ? std::max(24, qRound(36.0 * tv_scale)) : 24;
}

int BigPictureCueBar::FontPixelSize() const {
    return form_factor == BigPictureFormFactor::TV ? std::max(14, qRound(21.0 * tv_scale)) : 14;
}

int BigPictureCueBar::ItemGap() const {
    return form_factor == BigPictureFormFactor::TV ? std::max(20, qRound(34.0 * tv_scale)) : 22;
}

int BigPictureCueBar::InnerGap() const {
    return form_factor == BigPictureFormFactor::TV ? std::max(7, qRound(9.0 * tv_scale)) : 8;
}

QSize BigPictureCueBar::sizeHint() const {
    if (cues.isEmpty()) {
        return {0, 0};
    }
    const int glyph = GlyphSize();
    const QFontMetrics metrics(Font(FontPixelSize(), 500));
    const int item_gap = ItemGap();
    const int inner_gap = InnerGap();
    int total = 0;
    for (int i = 0; i < cues.size(); ++i) {
        if (i > 0) {
            total += item_gap;
        }
        const int glyph_w = (cues[i].glyph == ControllerGlyph::L || cues[i].glyph == ControllerGlyph::R)
                                ? qRound(glyph * 1.25)
                                : glyph;
        total += glyph_w + inner_gap + metrics.horizontalAdvance(cues[i].label);
    }
    return {total + 4, glyph + (embedded ? 4 : 14)};
}

QSize BigPictureCueBar::minimumSizeHint() const {
    return {0, sizeHint().height()};
}

void BigPictureCueBar::paintEvent(QPaintEvent*) {
    if (cues.isEmpty()) {
        return;
    }
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const int glyph = GlyphSize();
    const QFont font = Font(FontPixelSize(), 500);
    const QFontMetrics metrics(font);
    const int item_gap = ItemGap();
    const int inner_gap = InnerGap();
    const QColor badge_fill = Color::Text();
    const QColor badge_ink = Color::InverseInk();
    const QColor label_ink = Color::TextSoft();

    const int right_pad = embedded ? 0 : (width() >= 1440 ? 96 : width() >= 600 ? 48 : 16);
    const int content_w = sizeHint().width() - 4;
    int x = std::max(0, width() - right_pad - content_w);
    const int cy = height() / 2;

    painter.setFont(font);
    for (int i = 0; i < cues.size(); ++i) {
        if (i > 0) {
            x += item_gap;
        }
        const auto& cue = cues[i];
        const int glyph_w =
            (cue.glyph == ControllerGlyph::L || cue.glyph == ControllerGlyph::R)
                ? qRound(glyph * 1.25)
                : glyph;
        const QRectF glyph_rect(x, cy - glyph / 2.0, glyph_w, glyph);
        PaintControllerGlyph(painter, glyph_rect, cue.glyph, badge_fill, badge_ink);
        x += glyph_w + inner_gap;

        const int text_w = metrics.horizontalAdvance(cue.label);
        painter.setPen(label_ink);
        painter.drawText(QRect(x, 0, text_w + 2, height()), Qt::AlignVCenter | Qt::AlignLeft,
                         cue.label);
        x += text_w;
    }
}

} // namespace Spotlight
