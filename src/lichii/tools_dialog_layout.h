// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QScreen>
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/theme.h"

namespace Spotlight {

struct ToolsDialogLayout {
    explicit ToolsDialogLayout(const QWidget* dialog) {
        if (!IsBigPictureActive()) {
            return;
        }
        const auto* host = dialog->parentWidget();
        const auto size = host && host->window()->isVisible() ? host->window()->size()
                                                               : dialog->screen()->availableSize();
        width = size.width();
        const auto form = FormFactorForSize(size);
        phone = form == BigPictureFormFactor::Phone;
        tv = form == BigPictureFormFactor::TV;
        scale = tv ? BigPictureTvScale(size) : 1.0;
        active = true;
    }

    int Px(int television, int tablet, int portrait) const {
        return tv ? qRound(television * scale) : phone ? portrait : tablet;
    }

    int CardWidth(int desktop, int television = 1000, int tablet = 620) const {
        return active ? qMin(width, Px(television, tablet, width)) : desktop;
    }

    void StyleRow(QWidget* row) const {
        row->setAttribute(Qt::WA_StyledBackground);
        row->setObjectName(QStringLiteral("toolsRow"));
        row->setStyleSheet(QStringLiteral("#toolsRow { background: %1; border-radius: %2px; }")
                               .arg(CssColor(Color::FillFaint()))
                               .arg(Px(15, 10, 12)));
    }

    bool active{};
    bool phone{};
    bool tv{};
    qreal scale{1.0};
    int width{};
};

} // namespace Spotlight
