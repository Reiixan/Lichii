// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <QMouseEvent>
#include <QScrollBar>
#include <QToolTip>

#include "lichii/game/game_card.h"
#include "lichii/game/game_grid.h"
#include "lichii/spotlight/nextendo_live.h"

GameGrid::GameGrid(QWidget* parent, Mode mode_)
    : QListView(parent), m_gameCard(new GameCard(this)), mode(mode_) {
    setItemDelegate(m_gameCard);
    setViewMode(QListView::IconMode);
    setMovement(QListView::Static);
    setResizeMode(QListView::Adjust);
    setUniformItemSizes(true);
    setSelectionMode(QAbstractItemView::SingleSelection);
    setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    if (mode == Mode::Grid) {
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    }
    setEditTriggers(QAbstractItemView::NoEditTriggers);
    setContextMenuPolicy(Qt::CustomContextMenu);
    setFlow(QListView::LeftToRight);
    setWrapping(mode == Mode::Grid);
    setViewportMargins(0, 0, 32, 0);
    setObjectName(mode == Mode::Grid ? QStringLiteral("spotlightGrid")
                                     : QStringLiteral("spotlightCarousel"));
    UpdateIconSize();
    connect(&Spotlight::NextendoLive::Instance(), &Spotlight::NextendoLive::Changed, viewport(),
            qOverload<>(&QWidget::update));
}

bool GameGrid::IsBigPictureCarousel() const {
    return mode == Mode::Carousel && form_factor != Spotlight::BigPictureFormFactor::Desktop &&
           form_factor != Spotlight::BigPictureFormFactor::Phone;
}

void GameGrid::SyncActiveCarouselItem(const QModelIndex& index, bool ensure_visible) {
    m_gameCard->SetActiveIndex(index);
    if (!IsBigPictureCarousel()) {
        return;
    }
    doItemsLayout();
    if (ensure_visible && index.isValid()) {
        scrollTo(index, QAbstractItemView::EnsureVisible);
    }
    viewport()->update();
}

void GameGrid::setModel(QAbstractItemModel* next_model) {
    for (auto& conn : model_connections) {
        disconnect(conn);
    }
    QListView::setModel(next_model);
    if (next_model != nullptr) {
        model_connections = {
            connect(next_model, &QAbstractItemModel::modelReset, this,
                    [this] { SyncActiveCarouselItem(currentIndex(), false); }),
            connect(next_model, &QAbstractItemModel::layoutChanged, this,
                    [this] { SyncActiveCarouselItem(currentIndex(), false); }),
            connect(next_model, &QAbstractItemModel::rowsInserted, this,
                    [this] { SyncActiveCarouselItem(currentIndex(), false); }),
            connect(next_model, &QAbstractItemModel::rowsRemoved, this,
                    [this] { SyncActiveCarouselItem(currentIndex(), false); }),
        };
    }
    SyncActiveCarouselItem(currentIndex(), false);
}

void GameGrid::UpdateIconSize() {
    const QSize cell = m_gameCard->UpdateSize(viewport()->size(), mode == Mode::Carousel);
    if (IsBigPictureCarousel()) {
        setUniformItemSizes(false);
        setSpacing(0);
        if (gridSize().isValid()) {
            setGridSize({});
        }
        m_gameCard->SetActiveIndex(currentIndex());
        doItemsLayout();
    } else {
        setUniformItemSizes(true);
        if (gridSize() != cell) {
            setGridSize(cell);
        }
    }
    viewport()->update();
}

void GameGrid::SetFolderRow(bool shown) {
    m_gameCard->SetFolderRow(shown);
}

int GameGrid::BigPictureCarouselGlowPad() const {
    return m_gameCard->BigPictureCarouselGlowPad();
}

int GameGrid::BigPictureCarouselTileSize() const {
    return m_gameCard->BigPictureCarouselTileSize();
}

int GameGrid::BigPictureCarouselBadgeRow() const {
    return m_gameCard->BigPictureCarouselBadgeRow();
}

QRect GameGrid::ArtworkRect(const QModelIndex& index) const {
    return m_gameCard->ArtworkRect(visualRect(index), index);
}

void GameGrid::SetFormFactor(Spotlight::BigPictureFormFactor factor, qreal next_scale) {
    const qreal clamped = std::clamp(next_scale, 0.72, 2.0);
    if (form_factor == factor && qFuzzyCompare(tv_scale, clamped)) {
        return;
    }
    form_factor = factor;
    tv_scale = clamped;
    m_gameCard->SetFormFactor(factor, tv_scale);
    const bool phone_wrap = mode == Mode::Carousel && factor == Spotlight::BigPictureFormFactor::Phone;
    const bool wrap = mode == Mode::Grid || phone_wrap;
    setWrapping(wrap);
    if (mode == Mode::Grid && Spotlight::IsBigPictureActive() &&
        factor != Spotlight::BigPictureFormFactor::Desktop) {
        const int side = factor == Spotlight::BigPictureFormFactor::TV ? qRound(96.0 * tv_scale)
                         : factor == Spotlight::BigPictureFormFactor::Phone ? 20
                                                                            : 48;
        const int pad = m_gameCard->GridInset();
        setViewportMargins(side - pad, 0, side - m_gameCard->GridGap() + pad, 0);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    } else if (factor == Spotlight::BigPictureFormFactor::Phone) {
        setViewportMargins(8, 0, 8, 0);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    } else if (factor != Spotlight::BigPictureFormFactor::Desktop) {
        const int side = factor == Spotlight::BigPictureFormFactor::TV
                             ? qRound(96.0 * tv_scale)
                             : 48;
        if (mode == Mode::Carousel) {
            shelf_inset = std::max(0, side - m_gameCard->BigPictureCarouselGlowPad());
            setViewportMargins(0, 0, 0, 0);
        } else {
            const int inset = std::max(0, side - GameCard::TileOffset);
            setViewportMargins(inset, 0, inset, 0);
        }
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    } else {
        setViewportMargins(0, 0, 32, 0);
        setHorizontalScrollBarPolicy(mode == Mode::Grid ? Qt::ScrollBarAlwaysOff
                                                        : Qt::ScrollBarAsNeeded);
    }
    UpdateIconSize();
    ClipUnderHeader();
}

void GameGrid::SetConsoleBadges(bool shown) {
    m_gameCard->SetConsoleBadges(shown);
    viewport()->update();
}

QModelIndex GameGrid::indexAt(const QPoint& point) const {
    const QPoint query = form_factor != Spotlight::BigPictureFormFactor::Desktop
                             ? point
                             : point - QPoint(GameCard::HitShift, GameCard::HitShift);
    const QModelIndex index = QListView::indexAt(query);
    return index.isValid() && m_gameCard->HitTest(point, visualRect(index), index) ? index
                                                                                   : QModelIndex{};
}

// A tile reaches HitShift past the bottom of its cell, so the view scrolls to the tile instead of
// the cell, and lines rows up with the top edge so the row above is not cut off.
void GameGrid::scrollTo(const QModelIndex& index, ScrollHint hint) {
    if (IsBigPictureCarousel() && hint == EnsureVisible && index.isValid()) {
        const QRect cell = rectForIndex(index);
        auto* bar = horizontalScrollBar();
        const int last = cell.right() + 1 + shelf_inset - viewport()->width();
        bar->setValue(std::min(std::max(bar->value(), last), cell.left() - shelf_inset));
        return;
    }
    const int row = gridSize().height();
    if (mode != Mode::Grid || form_factor != Spotlight::BigPictureFormFactor::Desktop ||
        hint != EnsureVisible || !index.isValid() || row <= 0) {
        QListView::scrollTo(index, hint);
        return;
    }
    const QRect cell = rectForIndex(index);
    const int first = rectForIndex(model()->index(0, modelColumn(), rootIndex())).top();
    const int bottom = cell.bottom() + 1 + GameCard::HitShift;
    int offset = verticalOffset();
    if (cell.top() < offset) {
        offset = cell.top();
    } else if (bottom > offset + viewport()->height()) {
        const int needed = bottom - viewport()->height() - first;
        offset = std::min(first + (needed + row - 1) / row * row, cell.top());
    }
    verticalScrollBar()->setValue(offset);
}

void GameGrid::updateGeometries() {
    auto* shelf = horizontalScrollBar();
    const bool at_start = shelf->value() <= shelf->minimum();
    const int scrolled = shelf->value();
    QListView::updateGeometries();
    if (IsBigPictureCarousel()) {
        // The shelf runs off both edges of the screen; its ends stop at the page margin.
        const int reach = contentsSize().width() + shelf_inset - viewport()->width();
        shelf->setRange(-shelf_inset, std::max(-shelf_inset, reach));
        shelf->setValue(at_start ? -shelf_inset : scrolled);
        return;
    }
    if (mode == Mode::Grid && form_factor == Spotlight::BigPictureFormFactor::Desktop) {
        const int reach = contentsSize().height() + GameCard::HitShift - viewport()->height();
        verticalScrollBar()->setRange(0, std::max(0, reach));
    }
}

void GameGrid::setSelection(const QRect& rect, QItemSelectionModel::SelectionFlags command) {
    const QModelIndex index = indexAt(rect.center());
    if (index.isValid()) {
        QListView::setSelection(QRect(visualRect(index).center(), QSize(1, 1)), command);
    }
}

void GameGrid::UpdateEffects(const QModelIndex& index) {
    if (index.isValid()) {
        constexpr int margin = GameCard::EffectMargin;
        viewport()->update(visualRect(index).adjusted(-margin, -margin, margin, margin));
    }
}

void GameGrid::dataChanged(const QModelIndex& top_left, const QModelIndex& bottom_right,
                           const QList<int>& roles) {
    QListView::dataChanged(top_left, bottom_right, roles);
    viewport()->update();
}

void GameGrid::currentChanged(const QModelIndex& current, const QModelIndex& previous) {
    QListView::currentChanged(current, previous);
    if (IsBigPictureCarousel()) {
        SyncActiveCarouselItem(current, true);
        return;
    }
    UpdateEffects(previous);
    UpdateEffects(current);
}

void GameGrid::selectionChanged(const QItemSelection& selected, const QItemSelection& deselected) {
    QListView::selectionChanged(selected, deselected);
    if (IsBigPictureCarousel()) {
        const QModelIndex active =
            currentIndex().isValid()
                ? currentIndex()
                : (!selected.indexes().isEmpty() ? selected.indexes().first() : QModelIndex{});
        SyncActiveCarouselItem(active, false);
    }
}

bool GameGrid::viewportEvent(QEvent* event) {
    switch (event->type()) {
    case QEvent::ToolTip: {
        const auto* help = static_cast<QHelpEvent*>(event);
        const QModelIndex index = indexAt(help->pos());
        const QString tip = index.isValid()
                                ? m_gameCard->ToolTip(help->pos(), visualRect(index), index)
                                : QString{};
        if (tip.isEmpty()) {
            QToolTip::hideText();
        } else {
            QToolTip::showText(help->globalPos(), tip, viewport());
        }
        return true;
    }
    case QEvent::HoverEnter:
    case QEvent::HoverMove:
    case QEvent::HoverLeave:
    case QEvent::Leave: {
        const QModelIndex index =
            event->type() == QEvent::HoverEnter || event->type() == QEvent::HoverMove
                ? indexAt(static_cast<QHoverEvent*>(event)->position().toPoint())
                : QModelIndex{};
        if (index != hovered) {
            UpdateEffects(hovered);
            UpdateEffects(index);
            hovered = index;
        }
        break;
    }
    default:
        break;
    }
    return QListView::viewportEvent(event);
}

void GameGrid::paintEvent(QPaintEvent* event) {
    const QRect area =
        IsBigPictureCarousel()
            ? event->rect().adjusted(-GameCard::EffectMargin, -GameCard::EffectMargin,
                                     GameCard::EffectMargin, GameCard::EffectMargin)
            : event->rect().adjusted(-GameCard::HitShift, -GameCard::HitShift, 0, 0);
    QPaintEvent reach(area);
    QListView::paintEvent(&reach);
}

void GameGrid::resizeEvent(QResizeEvent* event) {
    QListView::resizeEvent(event);
    UpdateIconSize();
    ClipUnderHeader();
}

void GameGrid::scrollContentsBy(int dx, int dy) {
    QListView::scrollContentsBy(dx, dy);
    ClipUnderHeader();
}

// Once scrolled, tiles stop at the header's bottom edge instead of sliding under its text; at the
// top the first row's glow still reaches up under the header.
void GameGrid::ClipUnderHeader() {
    if (mode != Mode::Grid || form_factor != Spotlight::BigPictureFormFactor::Desktop) {
        viewport()->clearMask();
        return;
    }
    const int top = std::min(verticalOffset(), HeaderOverlap);
    viewport()->setMask(QRegion(0, top, viewport()->width(), viewport()->height() - top));
}

void GameGrid::mousePressEvent(QMouseEvent* event) {
    const auto index = indexAt(event->pos());
    if (event->button() == Qt::LeftButton && index.isValid() &&
        m_gameCard->PlayRect(visualRect(index), index).contains(event->pos())) {
        pending_play = index;
    }
    QListView::mousePressEvent(event);
}

void GameGrid::mouseReleaseEvent(QMouseEvent* event) {
    const QModelIndex index = pending_play;
    pending_play = QModelIndex{};
    QListView::mouseReleaseEvent(event);
    if (event->button() == Qt::LeftButton && index.isValid() && index == indexAt(event->pos()) &&
        m_gameCard->PlayRect(visualRect(index)).contains(event->pos())) {
        emit PlayRequested(index);
    }
}
