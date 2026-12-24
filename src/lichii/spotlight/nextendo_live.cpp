// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <functional>
#include <utility>

#include <QAbstractButton>
#include <QApplication>
#include <QDesktopServices>
#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollArea>
#include <QScroller>
#include <QStandardItemModel>
#include <QUrl>
#include <QVBoxLayout>
#include <QWindow>
#include <QtConcurrentRun>

#include "common/nextendo_switch2.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/common_funcs.h"
#include "core/hle/service/acc/nextendo_id_token.h"
#include "lichii/game/artwork_image.h"
#include "lichii/game/game_list.h"
#include "lichii/spotlight/nextendo_live.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"
#include "qt_common/game_list/game_list_p.h"
#include "qt_common/qt_common.h"

namespace Spotlight {
namespace {

// A window coming back or taking focus asks again only when the last request is this old.
constexpr qint64 StaleMs = 55'000;

// Nextendo surfaces in Paper (03 · Spotlight · All surfaces, "Nextendo ·" artboards).
QColor Live() {
    return Color::Success();
}
QColor Ink() {
    return Color::TextSoft();
}
QColor Separator() {
    return Color::TextMuted();
}

bool AnyWindowShown() {
    return std::ranges::any_of(QGuiApplication::topLevelWindows(), [](const QWindow* window) {
        return window->isVisible() && window->type() != Qt::ToolTip &&
               window->type() != Qt::Popup && !(window->windowStates() & Qt::WindowMinimized);
    });
}

// Counts never show while airplane mode is on.
bool Connected() {
    return Common::Nextendo::OnlinePlayActive() && !Settings::values.airplane_mode.GetValue();
}

QString Count(u32 value) {
    return QLocale().toString(value);
}

QString Lobbies(u32 lobbies) {
    return lobbies == 1 ? NextendoLive::tr("1 lobby")
                        : NextendoLive::tr("%1 lobbies").arg(Count(lobbies));
}

QString Friends(qsizetype friends) {
    return friends == 1 ? NextendoLive::tr("1 friend")
                        : NextendoLive::tr("%1 friends").arg(Count(u32(friends)));
}

void PaintDot(QPainter& painter, QPointF center, qreal diameter, bool playing) {
    painter.setPen(Qt::NoPen);
    painter.setBrush(playing ? Live() : Color::TextDisabled());
    painter.drawEllipse(center, diameter / 2, diameter / 2);
}

// Friends as the design's 20 px pastel discs, one colour per name.
int PaintFriends(QPainter& painter, QPoint origin, const QStringList& names) {
    const int shown = int(std::min<qsizetype>(names.size(), 3));
    for (int i = 0; i < shown; ++i) {
        painter.setPen(QPen(Color::DialogSolid(), 2));
        painter.setBrush(Color::FriendAvatar(qHash(names[i])));
        painter.drawEllipse(QRectF(origin.x() + i * 23 + 1, origin.y() + 1, 18, 18));
    }
    return shown == 0 ? 0 : shown * 23 - 3;
}

const QFont& BadgeFont() {
    static const QFont font = Font(11, 700);
    return font;
}

// The launcher's status pill (Nextendo · Status pill).
class NetworkChip final : public QAbstractButton {
public:
    explicit NetworkChip(QWidget* parent) : QAbstractButton(parent) {
        setFixedHeight(34);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::TabFocus);
        setCheckable(true);
    }

    void SetMetrics(int height_px, int font_px, bool compact_dot) {
        chip_height = height_px;
        font_size = font_px;
        use_dot = compact_dot;
        setFixedHeight(chip_height);
        updateGeometry();
        update();
    }

    void Set(QStringList parts_) {
        parts = std::move(parts_);
        updateGeometry();
        update();
    }

    QSize sizeHint() const override {
        const QFontMetrics bold(Font(font_size, 600));
        const QFontMetrics regular(Font(font_size, 500));
        if (use_dot) {
            const int pad = chip_height >= 44 ? 19 : 13;
            const int gap = chip_height >= 44 ? 11 : 8;
            const int dot = chip_height >= 44 ? 10 : 7;
            int width = pad + dot + gap;
            for (int i = 0; i < parts.size(); ++i) {
                if (i > 0) {
                    width += gap + regular.horizontalAdvance(QStringLiteral("·")) + gap;
                }
                width += (i == 0 ? bold : regular).horizontalAdvance(parts[i]);
            }
            return {width + pad, chip_height};
        }
        int width = 12 + 15 + 8 + bold.horizontalAdvance(Lead());
        for (const QString& part : parts) {
            width += 8 + regular.horizontalAdvance(QStringLiteral("·")) + 8 +
                     regular.horizontalAdvance(part);
        }
        return {width + 8 + 14 + 10, chip_height};
    }

protected:
    void nextCheckState() override {}

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const qreal radius = height() / 2.0;
        painter.setPen(HasKeyboardFocus(this) ? QPen(Color::Accent()) : QPen(Color::Stroke(), 1));
        painter.setBrush(isChecked() || isDown() ? Color::Ink(0x24)
                         : underMouse()          ? Color::ControlHover()
                                                 : Color::Fill());
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
        if (IsBigPictureActive() && HasKeyboardFocus(this)) {
            PaintBigPictureFocusRing(painter, QRectF(rect()).adjusted(1.0, 1.0, -1.0, -1.0),
                                     radius);
        }
        if (use_dot) {
            const int pad = chip_height >= 44 ? 19 : 13;
            const int gap = chip_height >= 44 ? 11 : 8;
            const int dot = chip_height >= 44 ? 10 : 7;
            PaintDot(painter, {pad + dot / 2.0, height() / 2.0}, dot, true);
            int x = pad + dot + gap;
            const auto draw = [&](const QString& text, const QFont& font, const QColor& color) {
                painter.setFont(font);
                painter.setPen(color);
                painter.drawText(QRect{x, 0, width() - x, height()}, Qt::AlignVCenter, text);
                x += painter.fontMetrics().horizontalAdvance(text) + gap;
            };
            for (int i = 0; i < parts.size(); ++i) {
                if (i > 0) {
                    draw(QStringLiteral("·"), Font(font_size, 400), Separator());
                }
                draw(parts[i], Font(font_size, i == 0 ? 600 : 500),
                     i == 0 ? Color::Text() : Color::TextSoft());
            }
            return;
        }
        const qreal ratio = devicePixelRatioF();
        painter.drawPixmap(12, (height() - 15) / 2, IconPixmap(u"globe", 15, Live(), ratio));
        int x = 35;
        const auto draw = [&](const QString& text, const QFont& font, const QColor& color) {
            painter.setFont(font);
            painter.setPen(color);
            painter.drawText(QRect{x, 0, width(), height()}, Qt::AlignVCenter, text);
            x += painter.fontMetrics().horizontalAdvance(text) + 8;
        };
        draw(Lead(), Font(font_size, 600), Color::Text());
        for (const QString& part : parts) {
            draw(QStringLiteral("·"), Font(font_size, 400), Separator());
            draw(part, Font(font_size, 500), Ink());
        }
        painter.drawPixmap(width() - 24, (height() - 14) / 2,
                           IconPixmap(isChecked() ? u"caret-down" : u"caret-up", 14,
                                      Color::TextSecondary(), ratio));
    }

    void enterEvent(QEnterEvent*) override {
        update();
    }
    void leaveEvent(QEvent*) override {
        update();
    }

private:
    static QString Lead() {
        return QStringLiteral("Nextendo");
    }

    QStringList parts;
    int chip_height = 34;
    int font_size = 13;
    bool use_dot = false;
};

struct PopoverRow {
    QString name;
    u32 players{};
    u32 lobbies{};
    QStringList friends;
    // The library entry that plays it, 0 when the library has none.
    u64 program_id{};
    QPixmap icon;
};

struct OnlineLayout {
    BigPictureFormFactor factor;
    qreal scale;

    int Pixels(int tv, int tablet, int phone) const {
        return factor == BigPictureFormFactor::TV      ? qRound(tv * scale)
               : factor == BigPictureFormFactor::Phone ? phone
                                                       : tablet;
    }
};

class OnlineGameButton final : public QAbstractButton {
public:
    OnlineGameButton(const PopoverRow& game, OnlineLayout layout, QWidget* parent)
        : QAbstractButton(parent), metrics(layout), art(game.icon), players(Count(game.players)) {
        setFixedHeight(metrics.Pixels(76, 52, 56));
        setText(game.name);
        setEnabled(game.program_id != 0);
        setFocusPolicy(isEnabled() ? Qt::StrongFocus : Qt::NoFocus);
        setCursor(isEnabled() ? Qt::PointingHandCursor : Qt::ArrowCursor);
        const auto membership =
            isEnabled() ? NextendoLive::tr("In library") : NextendoLive::tr("Not in your library");
        const auto lobbies = !NextendoLive::Instance().HasDetails()
                                 ? NextendoLive::tr("Lobbies not shown")
                             : game.lobbies ? Lobbies(game.lobbies)
                                            : NextendoLive::tr("No lobbies open");
        detail = membership + QStringLiteral(" · ") + lobbies;
        setAccessibleDescription(detail + QStringLiteral(" · ") + players);
        if (!game.friends.empty()) {
            setToolTip(NextendoLive::tr("Friends playing: %1")
                           .arg(game.friends.join(QStringLiteral(", "))));
        }
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        if (hasFocus() || (isEnabled() && underMouse())) {
            const int radius = metrics.Pixels(19, 13, 14);
            painter.setPen(hasFocus() ? QPen(Color::Accent(), metrics.Pixels(3, 2, 2)) : Qt::NoPen);
            painter.setBrush(hasFocus() ? Color::Pick(0x2a1620, 0xffe4ed) : Color::RowHover());
            painter.drawRoundedRect(QRectF(rect()).adjusted(2, 2, -2, -2), radius, radius);
        }
        const int gap = metrics.Pixels(15, 10, 10);
        const int side = metrics.Pixels(52, 36, 40);
        const QRect icon(gap, (height() - side) / 2, side, side);
        if (art.isNull()) {
            ArtworkImage::PaintMissingArt(painter, icon, side / 6);
        } else {
            ArtworkImage::PaintIcon(painter, icon, art, side / 6);
        }
        painter.setFont(Font(metrics.Pixels(20, 14, 14), 600));
        painter.setPen(Live());
        painter.drawText(rect().adjusted(0, 0, -gap, 0), Qt::AlignRight | Qt::AlignVCenter,
                         players);
        const int left = icon.right() + 1 + gap;
        const int available =
            width() - 2 * gap - left - painter.fontMetrics().horizontalAdvance(players);
        const auto line = [&](const QString& label, int size, int weight, QColor color, int top) {
            painter.setFont(Font(size, weight));
            painter.setPen(color);
            painter.drawText(QRect(left, top, available, height() / 2),
                             Qt::AlignLeft | Qt::AlignVCenter,
                             painter.fontMetrics().elidedText(label, Qt::ElideRight, available));
        };
        line(text(), metrics.Pixels(21, 15, 15), 600, Color::Text(), gap / 2);
        line(detail, metrics.Pixels(17, 11, 11), 400, Color::TextSoft(), (height() - gap) / 2);
    }

private:
    OnlineLayout metrics;
    QPixmap art;
    QString players;
    QString detail;
};

class OnlineGamesPanel final : public QWidget {
public:
    OnlineGamesPanel(const std::vector<PopoverRow>& rows, GameList* games, OnlineLayout layout,
                     QWidget* parent)
        : QWidget(parent, Qt::Popup | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint),
          metrics(layout), phone(metrics.factor == BigPictureFormFactor::Phone) {
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_DeleteOnClose);
        setAttribute(Qt::WA_NoMouseReplay);
        const auto* owner = parent->window();
        const int pad = metrics.Pixels(48, 28, 20);
        const int gap = metrics.Pixels(22, 14, 14);
        setFixedWidth(std::min(owner->width(), metrics.Pixels(760, 460, owner->width())));
        auto* column = new QVBoxLayout(this);
        column->setContentsMargins(pad, phone ? 10 : pad, pad, phone ? 34 : pad);
        column->setSpacing(gap);
        if (phone) {
            auto* handle = new QWidget(this);
            handle->setFixedSize(40, 5);
            handle->setStyleSheet(
                QStringLiteral("background: rgba(255,255,255,76); border-radius: 2px;"));
            column->addWidget(handle, 0, Qt::AlignHCenter);
        }
        const auto& live = NextendoLive::Instance();
        const auto totals = live.GetTotals();
        auto* header = new QHBoxLayout;
        auto* heading = new QVBoxLayout;
        heading->setSpacing(4);
        auto* title = new QLabel(NextendoLive::tr("Games online now"), this);
        title->setFont(DisplayFont(metrics.Pixels(40, 26, 24)));
        heading->addWidget(title);
        auto* summary =
            new QLabel(NextendoLive::tr("%1 players · %2 games with servers · sorted by players")
                           .arg(Count(totals.players), Count(totals.games)),
                       this);
        summary->setFont(Font(metrics.Pixels(20, 14, 14)));
        summary->setProperty("spotlightInk", QStringLiteral("secondary"));
        summary->setWordWrap(true);
        heading->addWidget(summary);
        header->addLayout(heading, 1);
        if (!phone) {
            auto* dismiss = new CircleButton(QStringLiteral("x"), metrics.Pixels(48, 32, 32), this);
            dismiss->setAccessibleName(NextendoLive::tr("Close"));
            connect(dismiss, &QAbstractButton::clicked, this, &QWidget::close);
            header->addWidget(dismiss, 0, Qt::AlignTop);
        }
        column->addLayout(header);
        auto* filter =
            new SegmentedControl({NextendoLive::tr("All"), NextendoLive::tr("My library")},
                                 SegmentedControl::Kind::Light, metrics.Pixels(54, 36, 34), this);
        filter->setFont(Font(metrics.Pixels(20, 14, 13), 500));
        filter->setAttribute(Qt::WA_StyledBackground);
        filter->setStyleSheet(QStringLiteral("background: rgba(255,255,255,20); "
                                             "border: 1px solid rgba(255,255,255,46); "
                                             "border-radius: %1px;")
                                  .arg(filter->sizeHint().height() / 2));
        column->addWidget(filter);
        auto* scroll = new QScrollArea(this);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidgetResizable(true);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        scroll->setStyleSheet(QStringLiteral("QScrollArea, QScrollArea > QWidget > QWidget { "
                                             "background: transparent; border: none; }"));
        QScroller::grabGesture(scroll->viewport(), QScroller::TouchGesture);
        auto* content = new QWidget(scroll);
        auto* list = new QVBoxLayout(content);
        list->setContentsMargins(0, 0, 0, 0);
        list->setSpacing(gap);
        list->setSizeConstraint(QLayout::SetMinAndMaxSize);
        OnlineGameButton* initial = nullptr;
        for (const auto& game : rows) {
            auto* row = new OnlineGameButton(game, metrics, content);
            list->addWidget(row);
            if (game.program_id != 0) {
                connect(row, &QAbstractButton::clicked, this, [this, games, id = game.program_id] {
                    close();
                    games->SelectProgram(id);
                });
                if (initial == nullptr) {
                    initial = row;
                }
            }
        }
        scroll->setWidget(content);
        column->addWidget(scroll);
        auto* empty = new QLabel(NextendoLive::tr("None of your games has Nextendo servers"), this);
        empty->setFont(Font(metrics.Pixels(20, 14, 14), 500));
        empty->setProperty("spotlightInk", QStringLiteral("secondary"));
        empty->setWordWrap(true);
        column->addWidget(empty);
        auto* footer = new QWidget(this);
        auto* footer_row = new QHBoxLayout(footer);
        footer_row->setContentsMargins(0, 0, 0, 0);
        const auto seconds = live.SecondsSinceUpdate();
        auto* stamp = new QLabel((seconds < 5 ? NextendoLive::tr("Updated just now")
                                              : NextendoLive::tr("Updated %1 s ago").arg(seconds)) +
                                     QStringLiteral(" · nextendo.network"),
                                 footer);
        stamp->setFont(Font(metrics.Pixels(17, 11, 11)));
        stamp->setProperty("spotlightInk", QStringLiteral("muted"));
        stamp->setWordWrap(true);
        footer_row->addWidget(stamp, 1);
        auto* status =
            new PillButton(NextendoLive::tr("Open status page"), QStringLiteral("arrow-square-out"),
                           PillButton::Kind::Control, metrics.Pixels(48, 32, 34), footer);
        status->setFont(Font(metrics.Pixels(21, 15, 15), 600));
        connect(status, &QAbstractButton::clicked, this, [this] {
            QDesktopServices::openUrl(QUrl(QStringLiteral("https://nextendo.network/status")));
            close();
        });
        footer_row->addWidget(status);
        column->addWidget(footer);
        const auto apply_filter = [this, owner, list, scroll, empty, footer, column,
                                   gap](int index) {
            int visible = 0;
            for (int i = 0; i < list->count(); ++i) {
                auto* row = list->itemAt(i)->widget();
                const bool show = index == 0 || row->isEnabled();
                row->setVisible(show);
                visible += show;
            }
            empty->setVisible(visible == 0);
            footer->setVisible(visible != 0);
            scroll->setVisible(visible != 0);
            scroll->setFixedHeight(0);
            const int room =
                owner->height() - column->totalHeightForWidth(width()) - (phone ? 0 : gap * 2);
            const int rows_height = visible * (metrics.Pixels(76, 52, 56) + gap) - gap;
            scroll->setFixedHeight(std::max(0, std::min(rows_height, room)));
            setFixedHeight(column->totalHeightForWidth(width()));
            const int x = metrics.Pixels(96, 48, 0);
            const int y =
                phone ? owner->height() - height()
                      : std::min(metrics.Pixels(260, 200, 0), owner->height() - height() - gap);
            move(owner->mapToGlobal(QPoint{x, std::max(0, y)}));
        };
        connect(filter, &SegmentedControl::CurrentChanged, this, apply_filter);
        apply_filter(0);
        if (initial) {
            initial->setFocus(Qt::TabFocusReason);
        } else {
            filter->setFocus(Qt::TabFocusReason);
        }
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(phone ? Qt::NoPen : QPen(Color::Stroke(), 1));
        painter.setBrush(Color::DialogSolid());
        const int radius = metrics.Pixels(33, 22, 24);
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, phone ? radius : -0.5),
                                radius, radius);
    }

private:
    OnlineLayout metrics;
    bool phone;
};

// The rows of the status popover: one 52 px row per game, divided by a hairline.
class PopoverRows final : public QWidget {
public:
    static constexpr int RowHeight = 53;

    PopoverRows(std::vector<PopoverRow> all_, bool details_, std::function<void(u64)> pick_,
                QWidget* parent)
        : QWidget(parent), all(std::move(all_)), details(details_), pick(std::move(pick_)) {
        setMouseTracking(true);
        SetLibraryOnly(false);
    }

    void SetLibraryOnly(bool library_only) {
        rows.clear();
        for (const auto& row : all) {
            if (!library_only || row.program_id != 0) {
                rows.push_back(&row);
            }
        }
        hovered = -1;
        setFixedHeight(std::max(1, int(rows.size())) * RowHeight - 1);
        update();
    }

    int Rows() const {
        return int(rows.size());
    }

protected:
    void paintEvent(QPaintEvent* event) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        const qreal ratio = devicePixelRatioF();
        if (rows.empty()) {
            painter.setFont(Font(13));
            painter.setPen(Color::TextSecondary());
            painter.drawText(rect(), Qt::AlignCenter,
                             NextendoLive::tr("None of your games has Nextendo servers"));
            return;
        }
        const QString tag = NextendoLive::tr("In library");
        const int tag_width = QFontMetrics(Font(11, 600)).horizontalAdvance(tag) + 18;
        for (int i = 0; i < int(rows.size()); ++i) {
            const QRect row{0, i * RowHeight, width(), RowHeight - 1};
            if (!row.adjusted(0, 0, 0, 1).intersects(event->rect())) {
                continue;
            }
            const PopoverRow& entry = *rows[i];
            if (i == hovered && entry.program_id != 0) {
                painter.fillRect(row, Color::RowHover());
            }
            if (i + 1 < int(rows.size())) {
                painter.fillRect(QRect{18, row.bottom() + 1, width() - 36, 1}, Color::Divider());
            }

            const QRect icon{12, row.center().y() - 17, 36, 36};
            if (!entry.icon.isNull()) {
                ArtworkImage::PaintIcon(painter, icon, entry.icon, 10);
            } else {
                painter.setPen(Qt::NoPen);
                painter.setBrush(Color::Fill());
                painter.drawRoundedRect(icon, 10, 10);
                painter.drawPixmap(
                    icon.center() - QPoint(8, 8),
                    IconPixmap(u"game-controller", 18, Color::TextSecondary(), ratio));
            }

            int right = row.right() - 12;
            painter.setFont(Font(13, 700));
            painter.setPen(entry.players > 0 ? Color::Text() : Color::TextSecondary());
            const QString players = Count(entry.players);
            const int count_width = std::max(26, painter.fontMetrics().horizontalAdvance(players));
            painter.drawText(QRect{right - count_width, row.y(), count_width, row.height()},
                             Qt::AlignVCenter | Qt::AlignRight, players);
            right -= count_width + 6 + 7;
            PaintDot(painter, {right + 3.5, row.center().y() + 0.5}, 7, entry.players > 0);
            right -= 10;
            if (entry.program_id != 0) {
                const QRect pill{right - tag_width, row.center().y() - 11, tag_width, 22};
                painter.setPen(Qt::NoPen);
                painter.setBrush(Color::WithAlpha(Color::Success(), 0x2e));
                painter.drawRoundedRect(pill, 11, 11);
                painter.setFont(Font(11, 600));
                painter.setPen(Live());
                painter.drawText(pill, Qt::AlignCenter, tag);
                right = pill.left() - 10;
            }
            if (const int shown = std::min<int>(int(entry.friends.size()), 3); shown > 0) {
                right -= shown * 23 - 3;
                PaintFriends(painter, {right, row.center().y() - 10}, entry.friends);
                right -= 10;
            }

            const int left = icon.right() + 13;
            const int text_width = right - left;
            painter.setFont(Font(14, 600));
            painter.setPen(Color::Text());
            painter.drawText(
                QRect{left, row.y() + 7, text_width, 19}, Qt::AlignVCenter | Qt::AlignLeft,
                painter.fontMetrics().elidedText(entry.name, Qt::ElideRight, text_width));
            QStringList sub;
            if (details) {
                sub << (entry.lobbies > 0 ? Lobbies(entry.lobbies)
                                          : NextendoLive::tr("No lobbies open"));
            } else if (entry.program_id != 0) {
                sub << NextendoLive::tr("Lobbies not shown");
            }
            if (entry.program_id == 0) {
                sub << (sub.isEmpty() ? NextendoLive::tr("Not in your library")
                                      : NextendoLive::tr("not in your library"));
            }
            painter.setFont(Font(12, 400));
            painter.setPen(Color::TextSecondary());
            painter.drawText(QRect{left, row.y() + 28, text_width, 16},
                             Qt::AlignVCenter | Qt::AlignLeft,
                             painter.fontMetrics().elidedText(sub.join(QStringLiteral(" · ")),
                                                              Qt::ElideRight, text_width));
        }
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        const int row = RowAt(event->position().toPoint());
        if (row != hovered) {
            hovered = row;
            setCursor(row >= 0 && rows[row]->program_id != 0 ? Qt::PointingHandCursor
                                                             : Qt::ArrowCursor);
            const QString names =
                row >= 0 ? rows[row]->friends.join(QStringLiteral(", ")) : QString{};
            setToolTip(names.isEmpty() ? QString{}
                                       : NextendoLive::tr("Friends playing: %1").arg(names));
            update();
        }
    }

    void leaveEvent(QEvent*) override {
        hovered = -1;
        update();
    }

    void mouseReleaseEvent(QMouseEvent* event) override {
        const int row = RowAt(event->position().toPoint());
        if (event->button() == Qt::LeftButton && row >= 0 && rows[row]->program_id != 0) {
            pick(rows[row]->program_id);
        }
    }

private:
    int RowAt(const QPoint& point) const {
        const int row = point.y() / RowHeight;
        return rect().contains(point) && row < int(rows.size()) ? row : -1;
    }

    std::vector<PopoverRow> all;
    std::vector<const PopoverRow*> rows;
    bool details;
    std::function<void(u64)> pick;
    int hovered = -1;
};

class StatusPageButton final : public QAbstractButton {
public:
    explicit StatusPageButton(QWidget* parent) : QAbstractButton(parent) {
        setText(NextendoLive::tr("Open status page"));
        setFixedHeight(28);
        setCursor(Qt::PointingHandCursor);
    }

    QSize sizeHint() const override {
        return {8 + 12 + 8 + QFontMetrics(Font(12, 600)).horizontalAdvance(text()) + 8, 28};
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        if (underMouse() || HasKeyboardFocus(this)) {
            painter.setPen(HasKeyboardFocus(this) ? QPen(Color::Accent()) : Qt::NoPen);
            painter.setBrush(Color::Fill());
            painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 14, 14);
        }
        painter.drawPixmap(8, 8,
                           IconPixmap(u"arrow-square-out", 12, Color::Text(), devicePixelRatioF()));
        painter.setFont(Font(12, 600));
        painter.setPen(Color::Text());
        painter.drawText(rect().adjusted(28, 0, 0, 0), Qt::AlignVCenter, text());
    }

    void enterEvent(QEnterEvent*) override {
        update();
    }
    void leaveEvent(QEvent*) override {
        update();
    }
};

// Nextendo · Status popover (games with servers).
class GamesPopover final : public QWidget {
public:
    GamesPopover(std::vector<PopoverRow> rows, std::function<void(u64)> pick, QWidget* parent)
        : QWidget(parent, Qt::Popup | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint) {
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_DeleteOnClose);
        // A click on the status pill only closes the popover, rather than opening it again.
        setAttribute(Qt::WA_NoMouseReplay);
        const auto& live = NextendoLive::Instance();
        const auto totals = live.GetTotals();
        setFixedWidth(440 + 2 * Shadow);
        auto* column = new QVBoxLayout(this);
        column->setContentsMargins(Shadow + 10, Shadow + 10, Shadow + 10, Shadow + 10);
        column->setSpacing(8);

        auto* header = new QHBoxLayout;
        header->setContentsMargins(4, 2, 0, 0);
        header->setSpacing(10);
        auto* heading = new QVBoxLayout;
        heading->setSpacing(2);
        auto* title = new QLabel(NextendoLive::tr("Games online now"), this);
        title->setFont(Font(15, 600));

        heading->addWidget(title);
        auto* summary =
            new QLabel(NextendoLive::tr("%1 players · %2 games with servers · sorted by players")
                           .arg(Count(totals.players), Count(totals.games)),
                       this);
        summary->setFont(Font(12));
        summary->setWordWrap(true);
        summary->setProperty("spotlightInk", QStringLiteral("secondary"));
        heading->addWidget(summary);
        header->addLayout(heading, 1);
        auto* filter =
            new SegmentedControl({NextendoLive::tr("All"), NextendoLive::tr("My library")},
                                 SegmentedControl::Kind::Light, 38, this);
        filter->setFont(Font(13));
        header->addWidget(filter, 0, Qt::AlignVCenter);
        column->addLayout(header);

        list = new PopoverRows(
            std::move(rows), live.HasDetails(),
            [this, pick = std::move(pick)](u64 program_id) {
                close();
                pick(program_id);
            },
            this);
        scroll = new QScrollArea(this);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        scroll->setWidgetResizable(true);
        scroll->setStyleSheet(QStringLiteral("QScrollArea, QScrollArea > QWidget > QWidget "
                                             "{ background: transparent; border: none; }"));
        scroll->setWidget(list);
        column->addWidget(scroll);
        connect(filter, &SegmentedControl::CurrentChanged, this, [this](int index) {
            list->SetLibraryOnly(index == 1);
            FitList();
        });

        auto* footer = new QHBoxLayout;
        footer->setContentsMargins(4, 0, 0, 0);
        const qint64 seconds = live.SecondsSinceUpdate();
        auto* updated =
            new QLabel((seconds < 5 ? NextendoLive::tr("Updated just now")
                                    : NextendoLive::tr("Updated %1 s ago").arg(seconds)) +
                           QStringLiteral(" · nextendo.network"),
                       this);
        updated->setFont(Font(11, 400));
        updated->setProperty("spotlightInk", QStringLiteral("muted"));
        footer->addWidget(updated, 1);
        auto* status = new StatusPageButton(this);
        connect(status, &QAbstractButton::clicked, this, [this] {
            QDesktopServices::openUrl(QUrl(QStringLiteral("https://nextendo.network/status")));
            close();
        });
        footer->addWidget(status);
        column->addLayout(footer);
        FitList();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const QRectF panel = QRectF(rect()).adjusted(Shadow, Shadow, -Shadow, -Shadow);
        for (int i = Shadow; i > 0; i -= 2) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(
                Color::WithAlpha(Color::Shadow(), std::max(1, 0x8c * (Shadow - i) / Shadow / 8)));
            painter.drawRoundedRect(panel.adjusted(-i, -i + 10, i, i + 10), 18 + i, 18 + i);
        }
        painter.setPen(QPen(Color::MenuStroke(), 1));
        painter.setBrush(Color::MenuPanel());
        painter.drawRoundedRect(panel.adjusted(0.5, 0.5, -0.5, -0.5), 18, 18);
        const QRect area = scroll->geometry();
        painter.setPen(QPen(Color::Fill(), 1));
        painter.setBrush(Color::FillFaint());
        painter.drawRoundedRect(QRectF(area).adjusted(-0.5, -0.5, 0.5, 0.5), 14, 14);
    }

private:
    static constexpr int Shadow = 16;
    static constexpr int VisibleRows = 7;

    void FitList() {
        const int bottom = geometry().bottom();
        const int rows = std::clamp(list->Rows(), 1, VisibleRows);
        scroll->setFixedHeight(rows * PopoverRows::RowHeight - 1);
        adjustSize();
        if (isVisible()) {
            move(x(), bottom - height() + 1);
        }
    }

    PopoverRows* list;
    QScrollArea* scroll;
};

class Scrim final : public QWidget {
public:
    using QWidget::QWidget;

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter(this).fillRect(
            rect(), Color::WithAlpha(Color::DialogScrim(), IsBigPictureActive() ? 0x99 : 0x59));
    }
};

} // namespace

NextendoLive& NextendoLive::Instance() {
    static auto* instance = new NextendoLive;
    return *instance;
}

NextendoLive::NextendoLive() : QObject(qApp) {
    connect(&watcher, &QFutureWatcher<Answer>::finished, this, [this] { Apply(watcher.result()); });
}

void NextendoLive::Poll() {
    if (!Connected()) {
        since_request.invalidate();
        Clear();
        return;
    }
    if (watcher.isRunning() || !AnyWindowShown() ||
        (since_request.isValid() && since_request.elapsed() < StaleMs)) {
        return;
    }
    since_request.start();
    watcher.setFuture(
        QtConcurrent::run([client_id = Settings::values.nextendo_client_id.GetValue(),
                           profile = Service::Account::Nextendo::CurrentProfile(*QtCommon::system),
                           details = !QtCommon::system->IsPoweredOn()] {
            // Counts show while the player is connected to Nextendo, as the design has it.
            if (!Common::Nextendo::LoadAccount(profile)) {
                return Answer{};
            }
            Answer answer{.signed_in = true,
                          .counts = Common::Nextendo::FetchOnlineCounts(client_id)};
            if (answer.counts && details) {
                answer.live = Common::Nextendo::FetchLiveStatus(client_id, profile);
            }
            return answer;
        }));
}

void NextendoLive::Apply(Answer answer) {
    if (!Connected() || !answer.signed_in) {
        Clear();
        return;
    }
    if (!answer.counts) {
        return;
    }
    since_answer.start();
    games.clear();
    by_title.clear();
    games.reserve(answer.counts->size());
    for (auto& game : *answer.counts) {
        games.push_back({.name = QString::fromStdString(game.name),
                         .titles = std::move(game.titles),
                         .players = game.players});
    }
    std::ranges::stable_sort(games, [](const Game& a, const Game& b) {
        return a.players != b.players ? a.players > b.players
                                      : QString::localeAwareCompare(a.name, b.name) < 0;
    });
    for (std::size_t i = 0; i < games.size(); ++i) {
        for (const u64 title : games[i].titles) {
            by_title.emplace(title, i);
        }
    }
    details = answer.live.has_value();
    for (const auto& live : answer.live.value_or(std::vector<Common::Nextendo::LiveGame>{})) {
        const auto it = std::ranges::find_if(
            live.titles, [this](u64 title) { return by_title.contains(title); });
        if (it == live.titles.end()) {
            continue;
        }
        Game& game = games[by_title.at(*it)];
        game.lobbies = live.lobbies;
        game.friends.clear();
        for (const auto& name : live.friends) {
            game.friends << QString::fromStdString(name);
        }
    }
    emit Changed();
}

void NextendoLive::Clear() {
    since_answer.invalidate();
    if (games.empty()) {
        return;
    }
    games.clear();
    by_title.clear();
    details = false;
    emit Changed();
}

bool NextendoLive::Available() const {
    return !games.empty() && Common::Nextendo::OnlinePlayActive();
}

const NextendoLive::Game* NextendoLive::Find(u64 program_id) const {
    if (program_id == 0 || !Available()) {
        return nullptr;
    }
    const u64 base = FileSys::GetBaseTitleID(program_id);
    for (const u64 title : {program_id, base, FileSys::GetSwitch1ApplicationID(base)}) {
        if (const auto it = by_title.find(title); it != by_title.end()) {
            return &games[it->second];
        }
    }
    return nullptr;
}

bool NextendoLive::HasServers(u64 program_id) const {
    return Find(program_id) != nullptr;
}

std::optional<u32> NextendoLive::Players(u64 program_id) const {
    const Game* game = Find(program_id);
    return game ? std::optional{game->players} : std::nullopt;
}

u32 NextendoLive::Lobbies(u64 program_id) const {
    const Game* game = Find(program_id);
    return game ? game->lobbies : 0;
}

QStringList NextendoLive::FriendsIn(u64 program_id) const {
    const Game* game = Find(program_id);
    return game ? game->friends : QStringList{};
}

NextendoLive::Totals NextendoLive::GetTotals() const {
    Totals totals{.games = u32(games.size())};
    for (const Game& game : games) {
        totals.players += game.players;
        totals.games_with_players += game.players > 0 ? 1 : 0;
    }
    return totals;
}

const std::vector<NextendoLive::Game>& NextendoLive::Games() const {
    return games;
}

bool NextendoLive::HasDetails() const {
    return details;
}

qint64 NextendoLive::SecondsSinceUpdate() const {
    return since_answer.isValid() ? since_answer.elapsed() / 1000 : 0;
}

QSize OnlineBadgeSize(u64 program_id) {
    const auto players = NextendoLive::Instance().Players(program_id);
    if (!players) {
        return {};
    }
    return {8 + 7 + 5 + QFontMetrics(BadgeFont()).horizontalAdvance(Count(*players)) + 8, 22};
}

void PaintOnlineBadge(QPainter& painter, const QRect& rect, u64 program_id) {
    const auto players = NextendoLive::Instance().Players(program_id);
    if (!players || rect.isEmpty()) {
        return;
    }
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    if (*players == 0) {
        painter.setOpacity(painter.opacity() * 0.7);
    }
    painter.setPen(QPen(Color::Stroke(), 1));
    painter.setBrush(Color::WithAlpha(Color::Window(), IsLight() ? 0xef : 0xd9));
    painter.drawRoundedRect(QRectF(rect).adjusted(0.5, 0.5, -0.5, -0.5), 11, 11);
    PaintDot(painter, {rect.x() + 11.5, rect.y() + rect.height() / 2.0}, 7, *players > 0);
    painter.setFont(BadgeFont());
    painter.setPen(*players > 0 ? Color::Text() : Color::TextSecondary());
    painter.drawText(rect.adjusted(20, 0, -8, 0), Qt::AlignVCenter | Qt::AlignLeft,
                     Count(*players));
    painter.restore();
}

QString OnlineBadgeToolTip(u64 program_id) {
    const auto* game = NextendoLive::Instance().Find(program_id);
    if (!game) {
        return {};
    }
    QStringList lines{
        game->players == 0 ? NextendoLive::tr("Nobody is playing on Nextendo now")
        : game->players == 1
            ? NextendoLive::tr("1 player online on Nextendo")
            : NextendoLive::tr("%1 players online on Nextendo").arg(Count(game->players))};
    if (game->lobbies > 0) {
        lines << Lobbies(game->lobbies);
    }
    if (!game->friends.isEmpty()) {
        lines << NextendoLive::tr("Friends playing: %1")
                     .arg(game->friends.join(QStringLiteral(", ")));
    }
    return lines.join(QLatin1Char('\n'));
}

NextendoGameLine::NextendoGameLine(QWidget* parent) : QWidget(parent) {
    setFixedHeight(20);
    connect(&NextendoLive::Instance(), &NextendoLive::Changed, this, &NextendoGameLine::Refresh);
    Refresh();
}

void NextendoGameLine::SetProgramId(u64 program_id_) {
    program_id = program_id_;
    Refresh();
}

void NextendoGameLine::Refresh() {
    const auto& live = NextendoLive::Instance();
    const auto* game = live.Find(program_id);
    const auto* switch2 = Connected() ? Common::Nextendo::FindSwitch2Title(program_id) : nullptr;
    parts.clear();
    friend_names.clear();
    if (game) {
        parts << (game->players == 0   ? tr("Nobody playing online")
                  : game->players == 1 ? tr("1 playing online")
                                       : tr("%1 playing online").arg(Count(game->players)));
        if (live.HasDetails()) {
            parts << (game->lobbies > 0 ? Lobbies(game->lobbies) : tr("No lobbies open"));
        }
        friend_names = game->friends;
    }
    if (switch2) {
        const auto account = Common::Nextendo::LoadAccount(
            Service::Account::Nextendo::CurrentProfile(*QtCommon::system));
        if (account && !Common::Nextendo::MissingSwitch2Scope(program_id, *account).empty()) {
            parts << tr("Sign in again to allow NextRupees");
        }
    }
    setVisible(!parts.isEmpty());
    friends = friend_names.isEmpty() ? QString{} : Friends(friend_names.size());
    playing = game != nullptr && game->players > 0;
    setToolTip(OnlineBadgeToolTip(program_id));
    updateGeometry();
    update();
}

QSize NextendoGameLine::sizeHint() const {
    const QFontMetrics metrics(Font(14, 500));
    const int separator = 8 + metrics.horizontalAdvance(QStringLiteral("·")) + 8;
    int width = 8 + 8;
    for (const QString& part : parts) {
        width += metrics.horizontalAdvance(part) + separator;
    }
    if (!friends.isEmpty()) {
        width += std::min<int>(int(friend_names.size()), 3) * 23 - 3 + 8 +
                 metrics.horizontalAdvance(friends);
    } else {
        width -= separator;
    }
    return {width, 20};
}

void NextendoGameLine::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    PaintDot(painter, {4.0, height() / 2.0}, 8, playing);
    int x = 16;
    const auto draw = [&](const QString& text, const QFont& font, const QColor& color) {
        painter.setFont(font);
        painter.setPen(color);
        painter.drawText(QRect{x, 0, width(), height()}, Qt::AlignVCenter, text);
        x += painter.fontMetrics().horizontalAdvance(text) + 8;
    };
    for (int i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            draw(QStringLiteral("·"), Font(14, 400), Separator());
        }
        draw(parts[i], Font(14, 500), Ink());
    }
    if (!friends.isEmpty()) {
        draw(QStringLiteral("·"), Font(14, 400), Separator());
        x += PaintFriends(painter, {x, 0}, friend_names) + 8;
        draw(friends, Font(14, 500), Ink());
    }
}

NextendoGameChip::NextendoGameChip(QWidget* parent) : QWidget(parent) {
    setFont(Font(12, 600));
    setFixedHeight(26);
    parent->installEventFilter(this);
    connect(&NextendoLive::Instance(), &NextendoLive::Changed, this, &NextendoGameChip::Refresh);
    Refresh();
}

bool NextendoGameChip::eventFilter(QObject* watched, QEvent* event) {
    if (event->type() == QEvent::Show) {
        Refresh();
    }
    return QWidget::eventFilter(watched, event);
}

void NextendoGameChip::Refresh() {
    const u64 program_id =
        QtCommon::system->IsPoweredOn() ? QtCommon::system->GetApplicationProcessProgramID() : 0;
    const auto* game = NextendoLive::Instance().Find(program_id);
    setVisible(game != nullptr);
    if (!game) {
        return;
    }
    text = game->players == 0 ? tr("Nobody else online in this game")
                              : tr("%1 online in this game").arg(Count(game->players));
    playing = game->players > 0;
    setToolTip(OnlineBadgeToolTip(program_id));
    updateGeometry();
    update();
}

QSize NextendoGameChip::sizeHint() const {
    return {10 + 7 + 6 + fontMetrics().horizontalAdvance(text) + 10, 26};
}

void NextendoGameChip::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(Color::Fill());
    painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 13, 13);
    PaintDot(painter, {13.5, height() / 2.0}, 7, playing);
    painter.setFont(font());
    painter.setPen(playing ? Color::TextSoft() : Color::TextSecondary());
    painter.drawText(rect().adjusted(23, 0, -10, 0), Qt::AlignVCenter | Qt::AlignLeft, text);
}

NextendoBar::NextendoBar(GameList* games_, QWidget* parent)
    : QWidget(parent), games(games_), chip(new NetworkChip(this)), scrim(new Scrim(parent)) {
    setStyleSheet(QStringLiteral("background: transparent;"));
    scrim->setStyleSheet(QStringLiteral("background: transparent;"));
    scrim->hide();
    auto* row = new QHBoxLayout(this);
    row->setContentsMargins(40, 10, 40, 20);
    row->addWidget(chip);
    row->addStretch();
    connect(chip, &QAbstractButton::clicked, this, &NextendoBar::ShowGames);
    connect(&NextendoLive::Instance(), &NextendoLive::Changed, this, &NextendoBar::Refresh);
    Refresh();
}

void NextendoBar::SetFormFactor(BigPictureFormFactor factor, qreal next_scale) {
    const qreal clamped = std::clamp(next_scale, 0.72, 2.0);
    if (form_factor == factor && qFuzzyCompare(tv_scale, clamped)) {
        return;
    }
    form_factor = factor;
    tv_scale = clamped;
    auto* row = static_cast<QHBoxLayout*>(layout());
    auto* network_chip = static_cast<NetworkChip*>(chip);
    if (factor == BigPictureFormFactor::Desktop) {
        row->setContentsMargins(40, 10, 40, 20);
        network_chip->SetMetrics(34, 13, false);
    } else if (factor == BigPictureFormFactor::TV) {
        row->setContentsMargins(0, 0, 0, 0);
        network_chip->SetMetrics(qRound(48.0 * tv_scale), qRound(20.0 * tv_scale), true);
    } else {
        row->setContentsMargins(0, 0, 0, 0);
        network_chip->SetMetrics(32, 13, true);
    }
    updateGeometry();
}

void NextendoBar::Refresh() {
    const auto& live = NextendoLive::Instance();
    setVisible(live.Available());
    const auto totals = live.GetTotals();
    static_cast<NetworkChip*>(chip)->Set(
        {tr("%1 online").arg(Count(totals.players)),
         totals.games == 1 ? tr("1 game with servers")
                           : tr("%1 games with servers").arg(Count(totals.games))});
    chip->setToolTip(tr("Games on Nextendo, %1 of them with players right now")
                         .arg(Count(totals.games_with_players)));
}

void NextendoBar::ShowGames() {
    const auto& live = NextendoLive::Instance();
    if (IsBigPictureActive() && !live.Available()) {
        return;
    }
    std::unordered_map<const NextendoLive::Game*, const QStandardItem*> library;
    const std::function<void(const QStandardItem*)> walk = [&](const QStandardItem* parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            const QStandardItem* item = parent->child(row);
            if (item->data(GameListItem::TypeRole).value<GameListItemType>() ==
                GameListItemType::Game) {
                const u64 program_id = item->data(GameListItemPath::ProgramIdRole).toULongLong();
                if (const auto* game = live.Find(program_id)) {
                    library.emplace(game, item);
                }
            }
            walk(item);
        }
    };
    walk(games->GetModel()->invisibleRootItem());

    std::vector<PopoverRow> rows;
    rows.reserve(live.Games().size());
    for (const auto& game : live.Games()) {
        PopoverRow row{.name = game.name,
                       .players = game.players,
                       .lobbies = game.lobbies,
                       .friends = game.friends};
        if (const auto it = library.find(&game); it != library.end()) {
            row.program_id = it->second->data(GameListItemPath::ProgramIdRole).toULongLong();
            row.icon = it->second->data(Qt::DecorationRole).value<QPixmap>();
        }
        rows.push_back(std::move(row));
    }
    QWidget* popover;
    if (IsBigPictureActive()) {
        popover = new OnlineGamesPanel(rows, games, {form_factor, tv_scale}, this);
    } else {
        popover = new GamesPopover(
            std::move(rows), [games = games](u64 program_id) { games->SelectProgram(program_id); },
            this);
        const QPoint corner = chip->mapToGlobal(QPoint{0, 0});
        popover->move(corner.x() - 16, corner.y() - 8 - popover->height() + 16);
    }
    connect(popover, &QObject::destroyed, this, [this] {
        chip->setChecked(false);
        scrim->hide();
    });
    scrim->setGeometry(scrim->parentWidget()->rect());
    scrim->show();
    scrim->raise();
    raise();
    chip->setChecked(true);
    popover->show();
}

} // namespace Spotlight
