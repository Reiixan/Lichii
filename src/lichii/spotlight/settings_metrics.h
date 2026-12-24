// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QWidget>
#include "lichii/spotlight/big_picture.h"

namespace Spotlight {

struct SettingsMetrics {
    explicit SettingsMetrics(const QWidget* widget) : SettingsMetrics(widget->window()->size()) {}

    explicit SettingsMetrics(QSize size)
        : factor{FormFactorForSize(size)}, scale{BigPictureTvScale(size)} {}

    bool Phone() const {
        return factor == BigPictureFormFactor::Phone;
    }

    int Px(int tv, int tablet, int phone) const {
        return factor == BigPictureFormFactor::TV ? qRound(tv * scale) : Phone() ? phone : tablet;
    }

    BigPictureFormFactor factor;
    qreal scale;
};

} // namespace Spotlight
