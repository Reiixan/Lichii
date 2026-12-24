// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QWidget>

#include "lichii/game/common.h"
#include "lichii/spotlight/big_picture.h"

class QAction;
class QAbstractButton;
class QActionGroup;
class QLabel;
class QMenu;

namespace Spotlight {

class LibraryHeader final : public QWidget {
    Q_OBJECT

public:
    LibraryHeader(QAction* grid, QAction* list, QMenu* artwork_size, QWidget* parent = nullptr);
    void SetCount(int games);
    void SetSortLabel(const QString& column_name);
    void SetFormFactor(BigPictureFormFactor factor, qreal tv_scale = 1.0);
    QWidget* ViewButtonsForPhone() const { return view_buttons; }

signals:
    void SortChanged(Lichii::LibrarySort sort);

private:
    QLabel* heading;
    QLabel* count;
    QAbstractButton* sort;
    QAbstractButton* size_button;
    QWidget* view_buttons;
    QActionGroup* sort_choices;
    BigPictureFormFactor form_factor = BigPictureFormFactor::Desktop;
    qreal tv_scale = 1.0;
};

} // namespace Spotlight
