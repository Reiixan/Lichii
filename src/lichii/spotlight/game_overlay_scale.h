// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lichii/spotlight/big_picture.h"

namespace Spotlight {

inline qreal GameOverlayScale(QSize size) {
    return FormFactorForSize(size) == BigPictureFormFactor::TV ? 1.5 * BigPictureTvScale(size)
                                                               : 1.0;
}

} // namespace Spotlight
