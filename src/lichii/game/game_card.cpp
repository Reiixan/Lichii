// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QPainter>
#include <QPixmapCache>
#include <QTextLayout>

#include "lichii/game/artwork_image.h"
#include "lichii/game/console_badge.h"
#include "lichii/game/folder_badge.h"
#include "lichii/game/game_card.h"
#include "lichii/spotlight/nextendo_live.h"
#include "lichii/spotlight/theme.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/game_list/game_list_p.h"

using namespace Spotlight;

namespace {

QPixmap SoftShadow(QSizeF size, qreal radius, int blur, const QColor& color, qreal ratio) {
    const QString key = QStringLiteral("card-shadow:%1x%2:%3:%4:%5:%6")
                            .arg(size.width())
                            .arg(size.height())
                            .arg(radius)
                            .arg(blur)
                            .arg(color.rgba(), 0, 16)
                            .arg(ratio);
    QPixmap shadow;
    if (QPixmapCache::find(key, &shadow)) {
        return shadow;
    }
    const QSize canvas = ((size + QSizeF(blur * 2, blur * 2)) * ratio).toSize();
    QImage image(canvas, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    {
        QPainter painter(&image);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(color);
        painter.drawRoundedRect(QRectF(QPointF(blur, blur) * ratio, size * ratio), radius * ratio,
                                radius * ratio);
    }
    const int step = std::max(1, qRound(blur * ratio / 2));
    image = image.scaled(canvas / step, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                .scaled(canvas, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    shadow = QPixmap::fromImage(std::move(image));
    shadow.setDevicePixelRatio(ratio);
    QPixmapCache::insert(key, shadow);
    return shadow;
}

void PaintShadow(QPainter& painter, const QRectF& rect, qreal radius, int blur, int offset,
                 const QColor& color) {
    ArtworkImage::DrawPixmap(
        painter, rect.topLeft() + QPointF(-blur, offset - blur),
        SoftShadow(rect.size(), radius, blur, color, painter.device()->devicePixelRatioF()));
}

} // namespace

GameCard::GameCard(QObject* parent) : QStyledItemDelegate(parent) {}

int GameCard::BigPictureCarouselGlowPad() const {
    if (form_factor == BigPictureFormFactor::TV) {
        return std::max(12, qRound(16.0 * tv_scale));
    }
    return 14;
}

bool GameCard::IsBigPictureCarousel() const {
    return carousel_mode && form_factor != BigPictureFormFactor::Desktop &&
           form_factor != BigPictureFormFactor::Phone;
}

void GameCard::SetActiveIndex(const QModelIndex& index) {
    active_index = index;
}

bool GameCard::IsActiveCarouselItem(const QModelIndex& index) const {
    return index.isValid() &&
           (index == active_index || (!active_index.isValid() && index.row() == 0));
}

int GameCard::BigPictureCarouselTileSize() const {
    const auto setting = UISettings::values.game_cover_size.GetValue();
    const bool tv = form_factor == BigPictureFormFactor::TV;
    const int auto_tile = tv ? qRound(264.0 * tv_scale) : 176;
    if (setting == UISettings::AutomaticGameIconSize) {
        return auto_tile;
    }
    const int pad = tv ? qRound(12.0 * tv_scale) : 8;
    return std::clamp(static_cast<int>(setting) + pad, 96, qRound(320.0 * tv_scale));
}

int GameCard::BigPictureCarouselRestingTileSize() const {
    const auto setting = UISettings::values.game_cover_size.GetValue();
    const bool tv = form_factor == BigPictureFormFactor::TV;
    if (setting == UISettings::AutomaticGameIconSize) {
        return tv ? qRound(204.0 * tv_scale) : 136;
    }
    const qreal ratio = tv ? (204.0 / 264.0) : (136.0 / 176.0);
    return std::max(72, qRound(BigPictureCarouselTileSize() * ratio));
}

int GameCard::BigPictureCarouselGap() const {
    return form_factor == BigPictureFormFactor::TV ? qRound(30.0 * tv_scale) : 20;
}

int GameCard::BigPictureCarouselBadgeRow() const {
    return BadgeBelow() ? BadgeRow : 0;
}

bool GameCard::IsBigPictureGrid() const {
    return !carousel_mode && form_factor != BigPictureFormFactor::Desktop && IsBigPictureActive();
}

int GameCard::GridGap() const {
    return form_factor == BigPictureFormFactor::TV      ? qRound(28 * tv_scale)
           : form_factor == BigPictureFormFactor::Phone ? 12
                                                        : 18;
}

int GameCard::GridInset() const {
    return form_factor == BigPictureFormFactor::TV ? qRound(6 * tv_scale) : 4;
}

int GameCard::GridCaptionHeight() const {
    return form_factor == BigPictureFormFactor::TV      ? qRound(60 * tv_scale)
           : form_factor == BigPictureFormFactor::Phone ? 38
                                                        : 40;
}

QSize GameCard::UpdateSize(QSize available, bool carousel) {
    carousel_mode = carousel;
    const auto setting = UISettings::values.game_cover_size.GetValue();
    show_name = UISettings::values.show_game_name.GetValue();
    const bool big_picture = form_factor != BigPictureFormFactor::Desktop;
    if (IsBigPictureGrid()) {
        const bool tv = form_factor == BigPictureFormFactor::TV;
        const bool phone = form_factor == BigPictureFormFactor::Phone;
        const int gap = GridGap();
        const int automatic = tv      ? qRound(214 * tv_scale)
                              : phone ? std::max(1, available.width() / 3 - gap)
                                      : 158;
        const int preferred =
            setting == UISettings::AutomaticGameIconSize ? automatic : static_cast<int>(setting);
        icon_size = std::clamp(preferred, 0, std::max(0, available.width() - gap));
        tile_size = icon_size == 0 ? (phone ? automatic : 132) : icon_size;
        const int row_gap = tv ? qRound(34 * tv_scale) : phone ? 18 : 24;
        const int content = icon_size == 0 ? 48 : tile_size + (show_name ? GridCaptionHeight() : 0);
        cell_size = {tile_size + gap, content + row_gap + (BadgeBelow() ? BadgeRow : 0)};
        return cell_size;
    }
    if (big_picture && form_factor == BigPictureFormFactor::Phone) {
        // Phone portrait adapts into a clean 3-column square grid matching R10.01 Phone.
        const int usable = std::max(240, available.width() - 24);
        const int cell_w = std::max(96, usable / 3);
        icon_size = std::clamp(cell_w - 16, 72, 128);
        tile_size = icon_size + 8;
        cell_size = {cell_w,
                     tile_size + (show_name ? 22 : 0) + (BadgeBelow() ? BadgeRow : 0) + 12};
        return cell_size;
    }
    if (big_picture && carousel) {
        // Paper R10.03 TV (264 focused / 204 resting, 30 gap) & R10.01 Tablet (176 / 136, 20 gap).
        const bool tv = form_factor == BigPictureFormFactor::TV;
        const int glow = BigPictureCarouselGlowPad();
        const int frame_pad = tv ? qRound(12.0 * tv_scale) : 8;
        tile_size = BigPictureCarouselTileSize();
        icon_size = std::max(48, tile_size - frame_pad);
        cell_size = {tile_size + BigPictureCarouselGap(),
                     tile_size + glow * 2 + BigPictureCarouselBadgeRow()};
        return cell_size;
    }
    // Automatic artwork keeps one size, like the chrome around it, so a larger window shows more
    // games instead of larger ones.
    const int auto_preferred = carousel ? 240 : 192;
    const int preferred = setting == UISettings::AutomaticGameIconSize ? auto_preferred
                                                                       : static_cast<int>(setting);
    const int max_width = available.width() - TileOffset - 8;
    const auto fit = [&](int badge_row) {
        const int max_height =
            available.height() - TileOffset - (show_name ? 22 : 0) - badge_row - 16;
        return std::min(preferred, std::max(32, std::min(max_width, max_height)));
    };
    icon_size = fit(0);
    if (folder_row && icon_size < BadgeOnArt) {
        // The badge moves under the tile, so its row has to fit in the height too.
        icon_size = fit(BadgeRow);
    }
    tile_size = icon_size == 0 ? 132 : icon_size + 8;
    const int gap = 20;
    const int width = tile_size + gap;
    cell_size = {BadgeBelow() ? std::max(width, BadgeCell) : width,
                 std::max(carousel ? available.height() : 0, ContentHeight())};
    return cell_size;
}

void GameCard::SetFolderRow(bool shown) {
    folder_row = shown;
}

void GameCard::SetFormFactor(BigPictureFormFactor factor, qreal next_scale) {
    form_factor = factor;
    tv_scale = std::clamp(next_scale, 0.72, 2.0);
}

void GameCard::SetConsoleBadges(bool shown) {
    console_badges = shown;
}

bool GameCard::BadgeBelow() const {
    return folder_row && icon_size < BadgeOnArt;
}

int GameCard::ContentHeight() const {
    const int height = icon_size == 0 ? 48 : tile_size;
    return height + (show_name && icon_size > 0 ? 22 : 0) + (BadgeBelow() ? BadgeRow : 0) + 16;
}

bool GameCard::TitleOnTile(const QModelIndex& index) const {
    return (!show_name || IsBigPictureCarousel()) &&
           !index.data(GameListItemPath::HasIconRole).toBool();
}

QSize GameCard::sizeHint(const QStyleOptionViewItem&, const QModelIndex& index) const {
    if (IsBigPictureCarousel()) {
        const int focused = BigPictureCarouselTileSize();
        const int side = IsActiveCarouselItem(index) ? focused : BigPictureCarouselRestingTileSize();
        const int gap = BigPictureCarouselGap();
        const int glow = BigPictureCarouselGlowPad();
        const bool is_last = index.isValid() && index.model() != nullptr &&
                             index.row() + 1 == index.model()->rowCount(index.parent());
        const int tail_glow = is_last ? std::max(0, glow * 2 - gap) : 0;
        return {side + gap + tail_glow, focused + glow * 2 + BigPictureCarouselBadgeRow()};
    }
    return cell_size;
}

QRect GameCard::CardRect(const QRect& cell, const QModelIndex& index) const {
    const int height = icon_size == 0 ? 48 : tile_size;
    if (IsBigPictureGrid()) {
        return {cell.x() + GridInset(), cell.y() + GridInset(), tile_size, height};
    }
    if (form_factor == BigPictureFormFactor::Phone) {
        return {cell.x() + (cell.width() - tile_size) / 2, cell.y() + 8, tile_size, height};
    }
    if (IsBigPictureCarousel()) {
        const int glow = BigPictureCarouselGlowPad();
        const int focused = BigPictureCarouselTileSize();
        const int resting = BigPictureCarouselRestingTileSize();
        const bool active =
            index.isValid() ? IsActiveCarouselItem(index) : (cell.width() >= focused);
        const int side = active ? focused : resting;
        const int y_offset = (focused - side) / 2;
        return {cell.x() + glow, cell.y() + glow + y_offset, side, side};
    }
    return {cell.x() + TileOffset + (cell_size.width() - tile_size - 20) / 2,
            cell.y() + TileOffset + std::max(0, (cell.height() - ContentHeight() - TileOffset) / 2),
            tile_size, height};
}

QRect GameCard::ArtworkRect(const QRect& cell, const QModelIndex& index) const {
    const QRect tile = CardRect(cell, index);
    const bool selected = IsBigPictureCarousel() && IsActiveCarouselItem(index);
    if (icon_size == 0 || (!selected && (IsBigPictureCarousel() || IsBigPictureGrid()))) {
        return tile;
    }
    const int inset = SelectedInset();
    return tile.adjusted(inset, inset, -inset, -inset);
}

int GameCard::SelectedInset() const {
    return form_factor == BigPictureFormFactor::TV ? std::max(4, qRound(6.0 * tv_scale)) : 4;
}

QRect GameCard::PlayRect(const QRect& cell, const QModelIndex& index) const {
    if (icon_size < 60) {
        return {};
    }
    const QRect tile = CardRect(cell, index);
    const int side = std::min(34, tile.height() - 12);
    return {tile.right() - 7 - side, tile.bottom() - 7 - side, side, side};
}

QRect GameCard::OnlineBadgeRect(const QRect& tile, u64 program_id, bool favorite) const {
    const QSize size = icon_size >= 60 ? Spotlight::OnlineBadgeSize(program_id) : QSize{};
    if (size.isEmpty()) {
        return {};
    }
    return {QPoint(tile.right() - 12 - (favorite ? 22 : 0) - size.width(), tile.top() + 12), size};
}

QRect GameCard::ConsoleBadgeRect(const QRect& cell, const QModelIndex& index) const {
    const auto console = Lichii::PlatformOf(index);
    if (!console_badges || console == Lichii::LibraryPlatform::All) {
        return {};
    }
    const QRect tile = CardRect(cell, index);
    const QSize size = ConsoleBadge::Size(console, icon_size < BadgeOnArt);
    if (icon_size == 0) {
        return {{tile.x() + 8, tile.center().y() + 1 - size.height() / 2}, size};
    }
    // On the smallest artwork the badge hangs over the corner, to cover less of the picture.
    const bool tiny = icon_size < 60;
    const int inset = tiny ? -2 : icon_size < BadgeOnArt ? 2 : 10;
    const bool lifted = !tiny && TitleOnTile(index);
    return {
        {tile.x() + inset, tile.y() + tile.height() - inset - size.height() - (lifted ? 26 : 0)},
        size};
}

QRect GameCard::FolderBadgeRect(const QRect& cell, const QModelIndex& index, bool hover) const {
    const QString name = FolderBadge::Name(index);
    if (name.isEmpty()) {
        return {};
    }
    const QRect tile = CardRect(cell, index);
    if (BadgeBelow()) {
        const int width = FolderBadge::Width(name, cell_size.width() - 8);
        const int caption = IsBigPictureGrid() ? GridCaptionHeight() + 6 : 26;
        const int top = tile.y() + tile.height() + (show_name && icon_size > 0 ? caption : 6);
        return {tile.center().x() + 1 - width / 2, top, width, FolderBadge::Height};
    }
    const QRect play = hover ? PlayRect(cell, index) : QRect{};
    const QRect console = ConsoleBadgeRect(cell, index);
    const int left = console.isEmpty() ? tile.x() + 10 : console.right() + 7;
    const int right = play.isEmpty() ? tile.right() - 10 : play.left() - 6;
    return {left, tile.bottom() - 9 - FolderBadge::Height - (TitleOnTile(index) ? 26 : 0),
            FolderBadge::Width(name, right - left + 1), FolderBadge::Height};
}

QString GameCard::ToolTip(const QPoint& point, const QRect& cell, const QModelIndex& index) const {
    const auto program_id = index.data(GameListItemPath::ProgramIdRole).toULongLong();
    const bool favorite = program_id != 0 && UISettings::values.favorited_ids.contains(program_id);
    if (OnlineBadgeRect(CardRect(cell, index), program_id, favorite).contains(point)) {
        return Spotlight::OnlineBadgeToolTip(program_id);
    }
    if (ConsoleBadgeRect(cell, index).contains(point)) {
        return ConsoleBadge::Name(Lichii::PlatformOf(index));
    }
    if (FolderBadgeRect(cell, index, true).contains(point)) {
        return FolderBadge::ToolTip(index);
    }
    return {};
}

bool GameCard::HitTest(const QPoint& point, const QRect& cell, const QModelIndex& index) const {
    QRect target = CardRect(cell, index);
    if (show_name && icon_size > 0) {
        target.adjust(0, 0, 0, IsBigPictureGrid() ? GridCaptionHeight() : 22);
    }
    if (BadgeBelow()) {
        const int below = target.bottom() + 1;
        target |= QRect(target.center().x() + 1 - (cell_size.width() - 8) / 2, below,
                        cell_size.width() - 8, BadgeRow);
    }
    return target.contains(point);
}

void GameCard::paint(QPainter* painter, const QStyleOptionViewItem& option,
                     const QModelIndex& index) const {
    const bool selected = option.state & QStyle::State_Selected;
    const bool hover = option.state & QStyle::State_MouseOver;
    const bool focused = option.state & QStyle::State_HasFocus;
    const bool big_picture = form_factor != BigPictureFormFactor::Desktop;
    QRect tile = CardRect(option.rect, index);
    if (IsBigPictureCarousel()) {
        const int glow = BigPictureCarouselGlowPad();
        const int focused_side = BigPictureCarouselTileSize();
        const int resting_side = BigPictureCarouselRestingTileSize();
        const int side = selected ? focused_side : resting_side;
        if (!selected && option.rect.width() >= focused_side + BigPictureCarouselGap()) {
            const int dx = (focused_side - resting_side) / 2;
            tile = QRect(option.rect.x() + glow + dx, option.rect.y() + glow + dx, resting_side,
                         resting_side);
        } else {
            tile = QRect(option.rect.x() + glow, option.rect.y() + glow + (focused_side - side) / 2,
                         side, side);
        }
    }
    const qreal radius = IsBigPictureCarousel()
                             ? (form_factor == BigPictureFormFactor::TV
                                    ? (selected ? 27.0 : 21.0) * tv_scale
                                    : (selected ? 18.0 : 14.0))
                         : big_picture ? std::max<qreal>(10.0, tile.height() * 0.102)
                                       : std::min<qreal>(22, tile.height() / 4.0);
    auto light = Color::Text();
    light.setAlpha(0xf2);
    auto shade = Color::Text();
    shade.setAlpha(0x1a);

    painter->save();
    painter->setRenderHint(QPainter::Antialiasing);
    painter->setRenderHint(QPainter::SmoothPixmapTransform);
    if (selected) {
        auto glow = Color::Accent();
        glow.setAlpha(0x8c);
        const qreal ring =
            big_picture && form_factor == BigPictureFormFactor::TV ? 4.5 * tv_scale : 3.0;
        PaintShadow(*painter, tile, radius, GlowBlur, 0, glow);
        painter->setPen(QPen(Color::Accent(), ring));
        painter->setBrush(light);
        painter->drawRoundedRect(QRectF(tile).adjusted(-ring / 2.0, -ring / 2.0, ring / 2.0,
                                                       ring / 2.0),
                                 radius, radius);
    } else if (hover || focused) {
        if (hover) {
            PaintShadow(*painter, tile, radius, 30, 14,
                        Color::WithAlpha(Color::Shadow(), IsLight() ? 0x4d : 0x8c));
        }
        painter->setPen(focused ? Color::Accent() : Qt::transparent);
        painter->setBrush(shade);
        painter->drawRoundedRect(tile, radius, radius);
    }

    const bool show_caption =
        (!big_picture || !carousel_mode || form_factor == BigPictureFormFactor::Phone) &&
        (show_name || icon_size == 0);
    const bool grid = IsBigPictureGrid();
    const QString title =
        grid ? index.data().toString().section(QLatin1Char('\n'), 0, 0) : index.data().toString();
    if (icon_size > 0) {
        const int inset = selected ? SelectedInset() : 4;
        const QRect art = ((IsBigPictureCarousel() || grid) && !selected)
                              ? tile
                              : tile.adjusted(inset, inset, -inset, -inset);
        const int art_radius = IsBigPictureCarousel() || grid
                                   ? std::max(8, qRound(selected ? radius - inset : radius))
                                   : Radius::Tile;
        if (index.data(GameListItemPath::HasIconRole).toBool()) {
            ArtworkImage::PaintIcon(*painter, art, index.data(Qt::DecorationRole).value<QPixmap>(),
                                    art_radius);
        } else {
            ArtworkImage::PaintMissingArt(*painter, art, art_radius);
            if (!show_caption && !hover) {
                painter->setFont(Font(12, 600));
                painter->setPen(Color::TextSecondary());
                const QRect label = art.adjusted(8, art.height() - 30, -8, -8);
                painter->drawText(label, Qt::AlignCenter,
                                  painter->fontMetrics().elidedText(title, Qt::ElideRight,
                                                                    label.width()));
            }
        }
    }

    const auto program_id = index.data(GameListItemPath::ProgramIdRole).toULongLong();
    const bool favorite = program_id != 0 && UISettings::values.favorited_ids.contains(program_id);
    if (favorite && icon_size > 0) {
        const QPoint corner(tile.right() - 21, tile.top() + 8);
        painter->setPen(Qt::NoPen);
        painter->setBrush(Color::Panel());
        painter->drawEllipse(QRect(corner - QPoint(2, 2), QSize(18, 18)));
        painter->drawPixmap(corner, IconPixmap(u"star-fill", 14, Color::Accent(),
                                               painter->device()->devicePixelRatioF()));
    }
    const QRect online = OnlineBadgeRect(tile, program_id, favorite);
    PaintOnlineBadge(*painter, online, program_id);
    const QRect console = ConsoleBadgeRect(option.rect, index);
    ConsoleBadge::Paint(*painter, console, Lichii::PlatformOf(index));
    FolderBadge::Paint(*painter, FolderBadgeRect(option.rect, index, hover),
                       FolderBadge::Name(index));
    painter->setFont(Font(12));
    if (show_caption && grid && icon_size > 0) {
        const bool tv = form_factor == BigPictureFormFactor::TV;
        const int gap = tv ? qRound(10 * tv_scale) : 6;
        const int line_height = (GridCaptionHeight() - gap) / 2;
        painter->setFont(Font(tv                                           ? qRound(19 * tv_scale)
                              : form_factor == BigPictureFormFactor::Phone ? 12
                                                                           : 13,
                              500));
        painter->setPen(selected ? Color::Text() : Color::TextSoft());
        QTextLayout layout(title, painter->font());
        layout.setTextOption(QTextOption(Qt::AlignLeft));
        layout.beginLayout();
        auto first = layout.createLine();
        if (first.isValid()) {
            first.setLineWidth(tile.width());
            QRect line(tile.x(), tile.bottom() + 1 + gap, tile.width(), line_height);
            const auto draw = [&](const QString& text) {
                painter->drawText(
                    line, Qt::AlignLeft | Qt::AlignVCenter,
                    painter->fontMetrics().elidedText(text, Qt::ElideRight, line.width()));
            };
            draw(title.left(first.textLength()).trimmed());
            line.translate(0, line_height);
            draw(title.mid(first.textLength()).trimmed());
        }
        layout.endLayout();
    } else if (show_caption) {
        QRect name = icon_size > 0 ? QRect(tile.x(), tile.bottom() + 4, tile.width(), 20)
                                   : tile.adjusted(4, 0, -4, 0);
        if (icon_size == 0 && !console.isEmpty()) {
            name.setLeft(console.right() + 5);
        }
        painter->setPen(Color::TextSecondary());
        painter->drawText(name, Qt::AlignCenter,
                          painter->fontMetrics().elidedText(title, Qt::ElideRight, name.width()));
    }

    if (hover && icon_size >= 60) {
        painter->setFont(Font(12, 600));
        const int max_width =
            (online.isEmpty() ? tile.right() - 9 : online.left() - 6) - tile.x() - 30;
        const QString label = painter->fontMetrics().elidedText(title, Qt::ElideRight, max_width);
        const QRect title_pill(tile.x() + 10, tile.y() + 10,
                               painter->fontMetrics().horizontalAdvance(label) + 20, 26);
        painter->setPen(Qt::NoPen);
        painter->setBrush(light);
        painter->drawRoundedRect(title_pill, Radius::Row, Radius::Row);
        painter->setPen(Color::InverseInk());
        painter->drawText(title_pill, Qt::AlignCenter, label);

        const QRect play = PlayRect(option.rect, index);
        PaintShadow(*painter, play, play.width() / 2.0, 12, 4,
                    Color::WithAlpha(Color::Shadow(), IsLight() ? 0x40 : 0x59));
        painter->setPen(Qt::NoPen);
        painter->setBrush(Color::Accent());
        painter->drawEllipse(play);
        painter->drawPixmap(play.center() - QPoint(6, 6),
                            IconPixmap(u"play-fill", 14, Color::OnAccent(),
                                       painter->device()->devicePixelRatioF()));
    }
    painter->restore();
}
