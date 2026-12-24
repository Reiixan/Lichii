// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QTreeView>

#include "lichii/spotlight/big_picture.h"

class QPainter;

class GameTree : public QTreeView {
    Q_OBJECT

public:
    explicit GameTree(QWidget* parent = nullptr);

    void SetModel(QAbstractItemModel* model);
    void UpdateIconSize();
    void SetFormFactor(Spotlight::BigPictureFormFactor factor, qreal tv_scale);
    int SideMargin() const;
    void SetConsoleBadges(bool shown);

    void SaveInterfaceLayout();
    void LoadInterfaceLayout();

    void UpdateColumnVisibility();

protected:
    void drawRow(QPainter* painter, const QStyleOptionViewItem& option,
                 const QModelIndex& index) const override;
    void resizeEvent(QResizeEvent* event) override;

private:
    QByteArray desktop_header;
};
