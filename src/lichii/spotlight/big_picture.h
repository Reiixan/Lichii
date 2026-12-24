// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QColor>
#include <QList>
#include <QPixmap>
#include <QRectF>
#include <QSize>
#include <QString>
#include <QWidget>

class QPainter;

namespace Spotlight {

enum class BigPictureFormFactor {
    Desktop,
    TV,
    Tablet,
    Phone,
};

enum class ControllerGlyph {
    Dpad,
    A,
    B,
    X,
    Y,
    Plus,
    Minus,
    L,
    R,
    Home,
};

class ControllerHints final : public QObject {
    Q_OBJECT
public:
    enum class Layout { Nintendo, Xbox, PlayStation };

    static ControllerHints& Instance();
    void SetLayout(Layout layout);
    Layout CurrentLayout() const {
        return layout;
    }

signals:
    void Changed();

private:
    Layout layout = Layout::Nintendo;
};

QString ControllerGlyphLabel(ControllerGlyph glyph);

struct ControllerCue {
    ControllerGlyph glyph;
    QString label;
    bool operator==(const ControllerCue&) const = default;
};

/// Whether Big Picture mode is currently active in this session.
bool IsBigPictureActive();
void SetBigPictureActive(bool active);

/// Selects the adaptive layout class for a window size. When Big Picture is off, returns Desktop.
BigPictureFormFactor FormFactorForSize(QSize size, bool big_picture_active = IsBigPictureActive());

/// Proportional TV scale factor relative to the 1920x1080 Paper target (1.0 at 1080p).
qreal BigPictureTvScale(QSize size);

/// Paints a crisp vector controller glyph (D-pad, face button, shoulder, +/-, Home) inside rect.
void PaintControllerGlyph(QPainter& painter, const QRectF& rect, ControllerGlyph glyph,
                          const QColor& badge_fill, const QColor& badge_ink);

QPixmap ControllerGlyphPixmap(ControllerGlyph glyph, int size, const QColor& badge_fill,
                              const QColor& badge_ink, qreal device_pixel_ratio);

/// Paints a ten-foot Big Picture focus outline around a control.
void PaintBigPictureFocusRing(QPainter& painter, const QRectF& rect, qreal radius);

/// Bottom-right controller cue bar showing only the active bindings for the current screen/zone.
class BigPictureCueBar final : public QWidget {
    Q_OBJECT

public:
    explicit BigPictureCueBar(QWidget* parent = nullptr);

    void SetCues(QList<ControllerCue> cues);
    const QList<ControllerCue>& Cues() const {
        return cues;
    }
    void SetFormFactor(BigPictureFormFactor factor);
    void SetScale(qreal scale);
    void SetEmbedded(bool embedded);

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    int GlyphSize() const;
    int FontPixelSize() const;
    int ItemGap() const;
    int InnerGap() const;

    QList<ControllerCue> cues;
    BigPictureFormFactor form_factor = BigPictureFormFactor::Desktop;
    qreal tv_scale = 1.0;
    bool embedded = false;
};

} // namespace Spotlight
