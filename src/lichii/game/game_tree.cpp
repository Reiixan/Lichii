// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QHeaderView>
#include <QHelpEvent>
#include <QPainter>
#include <QStyledItemDelegate>
#include <QToolTip>

#include "lichii/game/artwork_image.h"
#include "lichii/game/console_badge.h"
#include "lichii/game/folder_badge.h"
#include "lichii/game/game_tree.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/nextendo_live.h"
#include "lichii/spotlight/theme.h"
#include "qt_common/game_list/game_list_p.h"
#include "qt_common/game_list/model.h"

namespace {

struct ListLayout {
    Spotlight::BigPictureFormFactor factor = Spotlight::BigPictureFormFactor::Desktop;
    qreal scale = 1.0;
    bool compact = false;

    bool Active() const {
        return factor != Spotlight::BigPictureFormFactor::Desktop &&
               Spotlight::IsBigPictureActive();
    }

    int Pixels(int tv, int tablet, int phone) const {
        return factor == Spotlight::BigPictureFormFactor::TV ? qRound(tv * scale)
               : compact                                     ? phone
                                                             : tablet;
    }
};

QString PlayTimeLabel(const QModelIndex& index, bool phone) {
    const auto seconds = index.siblingAtColumn(GameListModel::COLUMN_PLAY_TIME)
                             .data(GameListItemPlayTime::PlayTimeRole)
                             .toULongLong();
    if (seconds == 0) {
        return phone ? GameTree::tr("Not played yet") : QStringLiteral("—");
    }
    const auto time = seconds >= 3600
                          ? GameTree::tr("%1h %2m").arg(seconds / 3600).arg(seconds / 60 % 60)
                          : GameTree::tr("%1m").arg(std::max<u64>(1, seconds / 60));
    return phone ? GameTree::tr("%1 played").arg(time) : time;
}

class LibraryRowDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    ListLayout layout;

    bool SetIconSize(int size) {
        if (icon_size == size) {
            return false;
        }
        icon_size = size;
        return true;
    }

    void SetConsoleBadges(bool shown) {
        console_badges = shown;
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override {
        using namespace Spotlight;
        const auto type =
            index.siblingAtColumn(0).data(GameListItem::TypeRole).value<GameListItemType>();
        const bool name_column = index.column() == GameListModel::COLUMN_NAME;
        const bool is_game = type == GameListItemType::Game;
        auto lines = index.data().toString().split(QLatin1Char('\n'));
        auto rect = option.rect.adjusted(6, 0, -8, 0);
        const bool bp = layout.Active();
        if (bp) {
            rect.setLeft(option.rect.x() + (name_column ? layout.Pixels(20, 20, 20) : 0));
            lines = {lines.value(0)};
            if (name_column && is_game && layout.compact) {
                QStringList detail{
                    index.siblingAtColumn(GameListModel::COLUMN_FILE_TYPE).data().toString(),
                    index.siblingAtColumn(GameListModel::COLUMN_SIZE).data().toString(),
                    PlayTimeLabel(index, true)};
                detail.removeAll(QString{});
                lines << detail.join(QStringLiteral(" · "));
            } else if (is_game && index.column() == GameListModel::COLUMN_PLAY_TIME) {
                lines[0] = PlayTimeLabel(index, false);
            }
        }
        painter->save();
        painter->setClipRect(option.rect);
        painter->setRenderHint(QPainter::Antialiasing);
        painter->setRenderHint(QPainter::SmoothPixmapTransform);

        if (name_column) {
            const QPixmap image = index.data(Qt::DecorationRole).value<QPixmap>();
            const int side = is_game ? icon_size : 16;
            const bool missing = is_game && !index.data(GameListItemPath::HasIconRole).toBool();
            if (side > 0 && (missing || !image.isNull())) {
                const QRect square(rect.x(), rect.center().y() - side / 2, side, side);
                if (missing) {
                    ArtworkImage::PaintMissingArt(*painter, square, 8);
                } else if (is_game || !IsLight()) {
                    ArtworkImage::PaintIcon(*painter, square, image, is_game ? 8 : 0);
                } else {
                    ArtworkImage::PaintIcon(*painter, square, TintPixmap(image, Color::TextMuted()),
                                            0);
                }
                rect.setLeft(square.right() + 1 + (bp ? layout.Pixels(16, 10, 12) : 12));
            }
        }

        const QRect console = ConsoleRect(option, index);
        if (!console.isEmpty()) {
            ConsoleBadge::Paint(*painter, console, Lichii::PlatformOf(index));
            rect.setRight(console.left() - 10);
        }

        const u64 id = index.data(GameListItemPath::ProgramIdRole).toULongLong();
        const bool favorite =
            name_column && is_game && UISettings::values.favorited_ids.contains(id);
        painter->setFont(name_column ? Font(bp ? layout.Pixels(20, 14, 14) : 14, 600)
                         : bp        ? Font(layout.Pixels(19, 13, 11), 500)
                                     : Font(13));
        painter->setPen(name_column ? Color::Text()
                        : bp        ? Color::TextSoft()
                                    : Color::TextSecondary());
        QRect primary = rect;
        if (lines.size() > 1) {
            primary.setBottom(rect.center().y() + 1);
        }
        const QSize online = name_column && is_game ? Spotlight::OnlineBadgeSize(id) : QSize{};
        const int extra = (favorite ? 21 : 0) + (online.isEmpty() ? 0 : online.width() + 10);
        const QString label = painter->fontMetrics().elidedText(
            lines.value(0), Qt::ElideRight, std::max(0, primary.width() - extra));
        QRect label_rect;
        painter->drawText(primary,
                          Qt::AlignLeft | (lines.size() > 1 ? Qt::AlignBottom : Qt::AlignVCenter),
                          label, &label_rect);
        if (favorite) {
            painter->drawPixmap(label_rect.right() + 7, label_rect.center().y() - 7,
                                IconPixmap(u"star-fill", 14, Color::Accent(),
                                           painter->device()->devicePixelRatioF()));
        }
        if (!online.isEmpty()) {
            const QPoint corner(rect.right() - online.width(),
                                rect.center().y() - online.height() / 2);
            PaintOnlineBadge(*painter, QRect(corner, online), id);
        }
        const QRect folder = FolderRect(option, index);
        if (!folder.isEmpty()) {
            FolderBadge::Paint(*painter, folder, FolderBadge::Name(index));
        }
        if (lines.size() > 1) {
            rect.setTop(primary.bottom() + 1);
            const int right = !folder.isEmpty()  ? folder.left() - 10
                              : online.isEmpty() ? rect.right()
                                                 : rect.right() - online.width() - 10;
            painter->setFont(Font(bp ? 11 : 12));
            painter->setPen(bp ? Color::TextSoft() : Color::TextMuted());
            painter->drawText(rect, Qt::AlignLeft | Qt::AlignTop,
                              painter->fontMetrics().elidedText(lines.value(1).trimmed(),
                                                                Qt::ElideRight,
                                                                right - rect.left() + 1));
        }
        painter->restore();
    }

    bool helpEvent(QHelpEvent* event, QAbstractItemView* view, const QStyleOptionViewItem& option,
                   const QModelIndex& index) override {
        if (event->type() == QEvent::ToolTip && FolderRect(option, index).contains(event->pos())) {
            QToolTip::showText(event->globalPos(), FolderBadge::ToolTip(index), view);
            return true;
        }
        if (event->type() == QEvent::ToolTip && ConsoleRect(option, index).contains(event->pos())) {
            QToolTip::showText(event->globalPos(), ConsoleBadge::Name(Lichii::PlatformOf(index)),
                               view);
            return true;
        }
        return QStyledItemDelegate::helpEvent(event, view, option, index);
    }

    QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex& index) const override {
        using namespace Spotlight;
        if (layout.Active()) {
            return {0, std::max(layout.Pixels(88, 60, 68), icon_size + layout.Pixels(28, 20, 20))};
        }
        const auto type =
            index.siblingAtColumn(0).data(GameListItem::TypeRole).value<GameListItemType>();
        const bool name_column = index.column() == GameListModel::COLUMN_NAME;
        const bool game = type == GameListItemType::Game;
        const auto lines = index.data().toString().split(QLatin1Char('\n'));
        const int width = std::max(
            QFontMetrics(name_column ? Font(14, 600) : Font(13)).horizontalAdvance(lines.value(0)),
            QFontMetrics(Font(12)).horizontalAdvance(lines.value(1)));
        const int icon_width = name_column ? (game ? icon_size : 16) + 12 : 0;
        return {width + icon_width + 14, game ? std::max(52, icon_size + 12) : 34};
    }

private:
    /// The console badge at the right end of the name cell. Every badge starts at the same x, so
    /// the symbols line up in a column.
    QRect ConsoleRect(const QStyleOptionViewItem& option, const QModelIndex& index) const {
        if (!console_badges || index.column() != GameListModel::COLUMN_NAME ||
            Lichii::PlatformOf(index) == Lichii::LibraryPlatform::All) {
            return {};
        }
        const QSize widest = ConsoleBadge::Size(Lichii::LibraryPlatform::Switch2, false);
        return {{option.rect.right() - 7 - widest.width(),
                 option.rect.center().y() - widest.height() / 2},
                ConsoleBadge::Size(Lichii::PlatformOf(index), false)};
    }

    /// The library folder badge at the right of the name cell, before the Nextendo badge. It takes
    /// only the room the title leaves, so it never shortens the title.
    QRect FolderRect(const QStyleOptionViewItem& option, const QModelIndex& index) const {
        using namespace Spotlight;
        const QString name = FolderBadge::Name(index);
        if (index.column() != GameListModel::COLUMN_NAME || name.isEmpty()) {
            return {};
        }
        const bool bp = layout.Active();
        auto rect = option.rect.adjusted(bp ? layout.Pixels(20, 20, 20) : 6, 0, -8, 0);
        if (const QRect console = ConsoleRect(option, index); !console.isEmpty()) {
            rect.setRight(console.left() - 10);
        }
        if (icon_size > 0) {
            rect.setLeft(rect.x() + icon_size + (bp ? layout.Pixels(16, 10, 12) : 13));
        }
        const u64 id = index.data(GameListItemPath::ProgramIdRole).toULongLong();
        const bool favorite = UISettings::values.favorited_ids.contains(id);
        const QSize online = OnlineBadgeSize(id);
        const int extra = (favorite ? 21 : 0) + (online.isEmpty() ? 0 : online.width() + 10);
        const QFontMetrics metrics(Font(bp ? layout.Pixels(20, 14, 14) : 14, 600));
        const QString title = index.data().toString().section(QLatin1Char('\n'), 0, 0);
        const int title_end = rect.x() +
                              metrics.horizontalAdvance(metrics.elidedText(
                                  title, Qt::ElideRight, std::max(0, rect.width() - extra))) +
                              (favorite ? 21 : 0);
        const int right = rect.right() - (online.isEmpty() ? 0 : online.width() + 10);
        const int width = FolderBadge::Width(name, right - title_end - 10);
        return {right + 1 - width, rect.center().y() - FolderBadge::Height / 2, width,
                FolderBadge::Height};
    }

    int icon_size = 0;
    bool console_badges = false;
};

class LibraryTreeHeader final : public QHeaderView {
public:
    explicit LibraryTreeHeader(QWidget* parent) : QHeaderView(Qt::Horizontal, parent) {}
    ListLayout metrics;

protected:
    QSize sizeHint() const override {
        return {QHeaderView::sizeHint().width(), metrics.Active() ? metrics.Pixels(50, 34, 0) : 36};
    }

    void paintSection(QPainter* painter, const QRect& rect, int section) const override {
        using namespace Spotlight;
        painter->save();
        if (metrics.Active()) {
            auto font = Font(metrics.Pixels(18, 12, 12), 600);
            font.setLetterSpacing(QFont::AbsoluteSpacing, font.pixelSize() * 0.06);
            painter->setFont(font);
            painter->setPen(Color::TextMuted());
            const int left = section == GameListModel::COLUMN_NAME ? metrics.Pixels(20, 20, 20) : 0;
            const auto text = rect.adjusted(left, 0, -4, 0);
            painter->drawText(text, Qt::AlignVCenter | Qt::AlignLeft,
                              painter->fontMetrics().elidedText(
                                  model()->headerData(section, orientation()).toString().toUpper(),
                                  Qt::ElideRight, text.width()));
            painter->restore();
            return;
        }
        painter->setPen(Color::Divider());
        painter->drawLine(rect.bottomLeft(), rect.bottomRight());
        const bool sorted = isSortIndicatorShown() && sortIndicatorSection() == section;
        painter->setFont(Font(12, 600));
        painter->setPen(sorted ? Color::Text() : Color::TextMuted());
        const QRect text = rect.adjusted(6, 0, -4, 0);
        const QString label = painter->fontMetrics().elidedText(
            model()->headerData(section, orientation()).toString(), Qt::ElideRight,
            text.width() - (sorted ? 16 : 0));
        painter->drawText(text, Qt::AlignVCenter | Qt::AlignLeft, label);
        if (sorted) {
            painter->drawPixmap(text.left() + painter->fontMetrics().horizontalAdvance(label) + 4,
                                rect.center().y() - 5,
                                IconPixmap(sortIndicatorOrder() == Qt::DescendingOrder
                                               ? u"caret-down"
                                               : u"caret-up",
                                           12, Color::Text(), devicePixelRatioF()));
        }
        painter->restore();
    }
};

} // namespace

GameTree::GameTree(QWidget* parent) : QTreeView(parent) {
    setHeader(new LibraryTreeHeader(this));
    setItemDelegate(new LibraryRowDelegate(this));
    setSelectionMode(QAbstractItemView::SingleSelection);
    setSelectionBehavior(QAbstractItemView::SelectRows);
    setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    setEditTriggers(QAbstractItemView::NoEditTriggers);
    setContextMenuPolicy(Qt::CustomContextMenu);
    header()->setSectionsClickable(true);
    header()->setSortIndicatorShown(true);
    header()->setSectionsMovable(true);
    header()->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(header(), &QHeaderView::customContextMenuRequested, this, [this](const QPoint& point) {
        Spotlight::Menu menu(this);
        menu.setMinimumWidth(220);
        menu.AddHeading(tr("Columns"), Spotlight::Menu::Heading::Caps);
        const auto add = [&](int column, Settings::Setting<bool>& setting) {
            auto* action = menu.addAction(model()->headerData(column, Qt::Horizontal).toString());
            action->setCheckable(true);
            action->setChecked(setting.GetValue());
            connect(action, &QAction::toggled, this, [this, &setting](bool shown) {
                setting.SetValue(shown);
                UpdateColumnVisibility();
            });
        };
        add(GameListModel::COLUMN_ADD_ONS, UISettings::values.show_add_ons);
        add(GameListModel::COLUMN_FILE_TYPE, UISettings::values.show_types);
        add(GameListModel::COLUMN_SIZE, UISettings::values.show_size);
        add(GameListModel::COLUMN_PLAY_TIME, UISettings::values.show_play_time);
        menu.exec(header()->mapToGlobal(point));
    });
    setObjectName(QStringLiteral("spotlightTree"));
    setRootIsDecorated(false);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    connect(&Spotlight::NextendoLive::Instance(), &Spotlight::NextendoLive::Changed, viewport(),
            qOverload<>(&QWidget::update));
}

void GameTree::drawRow(QPainter* painter, const QStyleOptionViewItem& option,
                       const QModelIndex& index) const {
    using namespace Spotlight;
    const bool selected = selectionModel()->isSelected(index);
    const bool focus = hasFocus() && index == currentIndex().siblingAtColumn(0);
    const bool hover = option.state & QStyle::State_MouseOver;
    if (selected || hover || focus) {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        const auto& metrics = static_cast<LibraryRowDelegate*>(itemDelegate())->layout;
        if (metrics.Active()) {
            const int radius = metrics.Pixels(18, 12, 14);
            painter->setPen(focus ? QPen(Color::Accent(), metrics.Pixels(3, 2, 2)) : Qt::NoPen);
            painter->setBrush(selected ? Color::Pick(0x2a1620, 0xffe4ed) : Color::RowHover());
            painter->drawRoundedRect(QRectF(option.rect).adjusted(2, 2, -2, -2), radius, radius);
        } else {
            painter->setPen(focus ? Color::Accent() : Qt::transparent);
            painter->setBrush(selected ? Color::Fill() : Color::FillFaint());
            painter->drawRoundedRect(QRectF(option.rect).adjusted(2, 1, -2, -1), Radius::Row,
                                     Radius::Row);
        }
        painter->restore();
    }
    auto row = option;
    row.state &= ~(QStyle::State_Selected | QStyle::State_MouseOver | QStyle::State_HasFocus);
    QTreeView::drawRow(painter, row, index);
}

void GameTree::SetModel(QAbstractItemModel* model) {
    QTreeView::setModel(model);
    LoadInterfaceLayout();
    UpdateColumnVisibility();
}

void GameTree::SetFormFactor(Spotlight::BigPictureFormFactor factor, qreal tv_scale) {
    const bool compact = factor == Spotlight::BigPictureFormFactor::Phone ||
                         (factor == Spotlight::BigPictureFormFactor::Tablet && width() < 700);
    const ListLayout next{factor, tv_scale, compact};
    auto& current = static_cast<LibraryRowDelegate*>(itemDelegate())->layout;
    if (current.factor == next.factor && qFuzzyCompare(current.scale, tv_scale) &&
        current.compact == next.compact) {
        return;
    }
    current = next;
    static_cast<LibraryTreeHeader*>(header())->metrics = next;
    if (next.Active()) {
        if (desktop_header.isEmpty()) {
            desktop_header = header()->saveState();
            setStyleSheet(QStringLiteral("QTreeView#spotlightTree { background: transparent; "
                                         "border: 0; border-radius: 0; padding: 0; }"));
        }
        header()->setStretchLastSection(false);
        header()->setSectionsMovable(false);
        header()->setContextMenuPolicy(Qt::NoContextMenu);
        header()->setSectionResizeMode(QHeaderView::Fixed);
        header()->setSectionResizeMode(GameListModel::COLUMN_NAME, QHeaderView::Stretch);
        constexpr int columns[]{GameListModel::COLUMN_NAME, GameListModel::COLUMN_ADD_ONS,
                                GameListModel::COLUMN_FILE_TYPE, GameListModel::COLUMN_SIZE,
                                GameListModel::COLUMN_PLAY_TIME};
        for (int i = 0; i < GameListModel::COLUMN_COUNT; ++i) {
            header()->moveSection(header()->visualIndex(columns[i]), i);
        }
    } else if (!desktop_header.isEmpty()) {
        header()->restoreState(desktop_header);
        desktop_header.clear();
        setStyleSheet({});
        header()->setContextMenuPolicy(Qt::CustomContextMenu);
    }
    setHeaderHidden(next.compact);
    setVerticalScrollBarPolicy(next.Active() ? Qt::ScrollBarAlwaysOff : Qt::ScrollBarAsNeeded);
    header()->updateGeometry();
    UpdateColumnVisibility();
    UpdateIconSize();
    doItemsLayout();
}

int GameTree::SideMargin() const {
    const auto& metrics = static_cast<LibraryRowDelegate*>(itemDelegate())->layout;
    if (!metrics.Active()) {
        return 36;
    }
    return metrics.factor == Spotlight::BigPictureFormFactor::TV      ? qRound(96 * metrics.scale)
           : metrics.factor == Spotlight::BigPictureFormFactor::Phone ? 20
                                                                      : 48;
}

void GameTree::UpdateIconSize() {
    const auto setting = UISettings::values.game_icon_size.GetValue();
    const int width = viewport()->width();
    const auto& metrics = static_cast<LibraryRowDelegate*>(itemDelegate())->layout;
    const int automatic = metrics.Active() ? metrics.Pixels(60, 40, 48) : 64;
    const int preferred =
        setting == UISettings::AutomaticGameIconSize ? automatic : static_cast<int>(setting);
    const int size = std::min(preferred, std::max(32, width / 6));
    if (static_cast<LibraryRowDelegate*>(itemDelegate())->SetIconSize(size)) {
        doItemsLayout();
        viewport()->update();
    }
}

void GameTree::SetConsoleBadges(bool shown) {
    static_cast<LibraryRowDelegate*>(itemDelegate())->SetConsoleBadges(shown);
    viewport()->update();
}

void GameTree::resizeEvent(QResizeEvent* event) {
    QTreeView::resizeEvent(event);
    const auto& metrics = static_cast<LibraryRowDelegate*>(itemDelegate())->layout;
    if (metrics.Active() && metrics.factor == Spotlight::BigPictureFormFactor::Tablet) {
        SetFormFactor(metrics.factor, metrics.scale);
    }
    UpdateIconSize();
}

void GameTree::SaveInterfaceLayout() {
    UISettings::values.gamelist_header_state =
        desktop_header.isEmpty() ? header()->saveState() : desktop_header;
}

void GameTree::LoadInterfaceLayout() {
    if (!desktop_header.isEmpty()) {
        return;
    }
    if (!header()->restoreState(UISettings::values.gamelist_header_state)) {
        header()->resizeSection(GameListModel::COLUMN_NAME, 540);
        header()->setSortIndicator(-1, Qt::AscendingOrder);
    }
    header()->setSectionResizeMode(GameListModel::COLUMN_NAME, QHeaderView::Stretch);
}

void GameTree::UpdateColumnVisibility() {
    const auto& metrics = static_cast<LibraryRowDelegate*>(itemDelegate())->layout;
    if (metrics.Active()) {
        for (int i = 1; i < GameListModel::COLUMN_COUNT; ++i) {
            setColumnHidden(i, metrics.compact);
        }
        if (!metrics.compact) {
            header()->resizeSection(GameListModel::COLUMN_ADD_ONS, metrics.Pixels(260, 150, 0));
            header()->resizeSection(GameListModel::COLUMN_FILE_TYPE, metrics.Pixels(150, 90, 0));
            header()->resizeSection(GameListModel::COLUMN_SIZE, metrics.Pixels(150, 90, 0));
            header()->resizeSection(GameListModel::COLUMN_PLAY_TIME, metrics.Pixels(210, 140, 0));
        }
        return;
    }
    setColumnHidden(GameListModel::COLUMN_ADD_ONS, !UISettings::values.show_add_ons);
    setColumnHidden(GameListModel::COLUMN_FILE_TYPE, !UISettings::values.show_types);
    setColumnHidden(GameListModel::COLUMN_SIZE, !UISettings::values.show_size);
    setColumnHidden(GameListModel::COLUMN_PLAY_TIME, !UISettings::values.show_play_time);
}
