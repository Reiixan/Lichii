// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <QListView>
#include <QMetaObject>
#include <QPersistentModelIndex>

#include "lichii/spotlight/big_picture.h"

class GameCard;

class GameGrid : public QListView {
    Q_OBJECT

public:
    enum class Mode { Grid, Carousel };

    explicit GameGrid(QWidget* parent = nullptr, Mode mode = Mode::Grid);

    /// How far the viewport reaches up under the library header, so the selection glow of the
    /// first row is not cut off.
    static constexpr int HeaderOverlap = 36;

    void UpdateIconSize();
    /// Keeps a row under small tiles for the library folder badge. Call UpdateIconSize after.
    void SetFolderRow(bool shown);
    /// Adapts tile sizing and wrapping for Big Picture TV / Tablet / Phone layouts.
    void SetFormFactor(Spotlight::BigPictureFormFactor factor, qreal tv_scale = 1.0);
    [[nodiscard]] int BigPictureCarouselGlowPad() const;
    [[nodiscard]] int BigPictureCarouselTileSize() const;
    [[nodiscard]] int BigPictureCarouselBadgeRow() const;
    void SetConsoleBadges(bool shown);

    /// The game's artwork in the viewport.
    [[nodiscard]] QRect ArtworkRect(const QModelIndex& index) const;

    void setModel(QAbstractItemModel* model) override;
    QModelIndex indexAt(const QPoint& point) const override;
    void scrollTo(const QModelIndex& index, ScrollHint hint = EnsureVisible) override;

signals:
    void PlayRequested(const QModelIndex& game);

protected:
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    bool viewportEvent(QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void updateGeometries() override;
    void scrollContentsBy(int dx, int dy) override;
    void setSelection(const QRect& rect, QItemSelectionModel::SelectionFlags command) override;
    void currentChanged(const QModelIndex& current, const QModelIndex& previous) override;
    void selectionChanged(const QItemSelection& selected,
                          const QItemSelection& deselected) override;
    void dataChanged(const QModelIndex& top_left, const QModelIndex& bottom_right,
                     const QList<int>& roles = QList<int>()) override;

private:
    bool IsBigPictureCarousel() const;
    void SyncActiveCarouselItem(const QModelIndex& index, bool ensure_visible);
    void UpdateEffects(const QModelIndex& index);
    void ClipUnderHeader();

    GameCard* m_gameCard = nullptr;
    std::array<QMetaObject::Connection, 4> model_connections;
    QPersistentModelIndex pending_play;
    QPersistentModelIndex hovered;
    Mode mode;
    Spotlight::BigPictureFormFactor form_factor = Spotlight::BigPictureFormFactor::Desktop;
    qreal tv_scale = 1.0;
    /// Space before the first and after the last tile of the Big Picture shelf.
    int shelf_inset = 0;
};
