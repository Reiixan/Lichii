// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QApplication>
#include <QFileInfo>
#include <QGridLayout>
#include <QKeyEvent>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QPainter>
#include <QPixmapCache>
#include <QResizeEvent>
#include <QStackedLayout>
#include <QVBoxLayout>
#include <QWindow>
#include <QtMath>

#include "lichii/game/artwork_image.h"
#include "lichii/game/game_grid.h"
#include "lichii/game/game_list.h"
#include "lichii/game/search_field.h"
#include "lichii/spotlight/hero.h"
#include "lichii/spotlight/hero_art.h"
#include "lichii/spotlight/launcher.h"
#include "lichii/spotlight/library_header.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/nextendo_live.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/top_bar.h"
#include "qt_common/config/uisettings.h"

namespace Spotlight {
namespace {

QPixmap DitherBackdrop(const QImage& image) {
    // Spread 16-bit channel rounding across a small tile instead of making bands.
    constexpr int bayer[4][4] = {
        {0, 8, 2, 10},
        {12, 4, 14, 6},
        {3, 11, 1, 9},
        {15, 7, 13, 5},
    };
    QImage result(image.size(), QImage::Format_RGB32);
    result.setDevicePixelRatio(image.devicePixelRatio());
    for (int y = 0; y < result.height(); ++y) {
        const auto* source = reinterpret_cast<const QRgba64*>(image.constScanLine(y));
        auto* target = reinterpret_cast<QRgb*>(result.scanLine(y));
        for (int x = 0; x < result.width(); ++x) {
            const int bias = bayer[y % 4][x % 4] * 16 + 8;
            const QRgba64 pixel = source[x];
            target[x] = qRgb((pixel.red() + bias) / 257, (pixel.green() + bias) / 257,
                             (pixel.blue() + bias) / 257);
        }
    }
    return QPixmap::fromImage(std::move(result));
}

} // namespace

Launcher::Launcher(QMainWindow* window, GameList* games_, GameListPlaceholder* placeholder,
                   RunningTitleBar* running_title_, const PlayTime::PlayTimeManager& playtime_,
                   LauncherActions actions, QWidget* parent)
    : QWidget(parent), owner(window), games(games_), running_title(running_title_),
      playtime(playtime_), hero(new Hero(this)),
      library(new LibraryHeader(actions.grid, actions.list, actions.artwork_size, this)),
      library_stack(new QStackedLayout), pin_menu(new QAction(tr("Show menu bar\tAlt"), this)) {
    setObjectName(QStringLiteral("spotlightLauncher"));
    setAttribute(Qt::WA_OpaquePaintEvent);
    InstallMenuStyle(*qApp);
    QPixmapCache::setCacheLimit(std::max(QPixmapCache::cacheLimit(), 64 * 1024));
    auto* add = new Menu(this);
    add->addAction(Icon(u"folder-open", Color::MenuInk, 16), tr("Add game folder…"), games,
                   &GameList::AddDirectory);
    const auto mirror = [add](QAction* source, QStringView icon, const QString& label) {
        auto* entry = add->addAction(Icon(icon, Color::MenuInk, 16), label);
        const auto sync = [entry, source, label] {
            const QString keys = source->shortcut().toString(QKeySequence::NativeText);
            entry->setText(keys.isEmpty() ? label : label + QLatin1Char('\t') + keys);
            entry->setEnabled(source->isEnabled());
            entry->setVisible(source->isVisible());
        };
        sync();
        connect(source, &QAction::changed, entry, sync);
        connect(entry, &QAction::triggered, source, &QAction::trigger);
    };
    mirror(actions.load_file, u"file", tr("Load file…"));
    mirror(actions.load_folder, u"folder", tr("Load folder…"));
    mirror(actions.install, u"download-simple", tr("Install files to NAND…"));
    add->addSeparator();
    add->addAction(Icon(u"arrow-clockwise", Color::MenuInk, 16), tr("Rescan library"), this,
                   &Launcher::RescanRequested);

    auto* more = new Menu(this);
    more->AddSharedMenu(actions.tools, Icon(u"wrench", Color::MenuInk, 16));
    more->AddSharedMenu(actions.multiplayer, Icon(u"users", Color::MenuInk, 16));
    more->AddSharedMenu(actions.help, Icon(u"question", Color::MenuInk, 16));
    if constexpr (ClientFrame) {
        more->addSeparator();
        pin_menu->setCheckable(true);
        pin_menu->setChecked(UISettings::values.show_menu_bar.GetValue());
        more->addAction(pin_menu);
        connect(pin_menu, &QAction::toggled, this, [this](bool checked) {
            UISettings::values.show_menu_bar = checked;
            temporary_menu = false;
            UpdateChrome();
        });
        connect(owner->menuBar(), &QMenuBar::triggered, this, [this] {
            temporary_menu = false;
            UpdateChrome();
        });
        if constexpr (!NativeMainWindowFrame) {
            edges = new FrameEdges(owner);
        }
        qApp->installEventFilter(this);
    }

    auto* search = games->SearchField();
    connect(actions.search, &QAction::changed, search, [action = actions.search, search] {
        search->SetShortcutLabel(action->shortcut()
                                     .toString(QKeySequence::NativeText)
                                     .replace(QLatin1Char('+'), QLatin1Char(' ')));
    });
    auto* top = new TopBar(search, add, actions.settings, more, this);
    auto* column = new QVBoxLayout(this);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(0);
    column->addWidget(top);
    column->addWidget(hero, 1);
    library_stack->addWidget(placeholder);
    library_stack->addWidget(games);
    placeholder->setContentsMargins(0, GameGrid::HeaderOverlap, 0, 0);
    auto* library_body = new QVBoxLayout;
    library_body->setContentsMargins(0, library->minimumHeight() - GameGrid::HeaderOverlap, 0, 0);
    library_body->addLayout(library_stack);
    auto* library_area = new QGridLayout;
    library_area->addLayout(library_body, 0, 0);
    library_area->addWidget(library, 0, 0, Qt::AlignTop);
    column->addLayout(library_area, 1);
    column->addWidget(new NextendoBar(games, this));

    connect(top, &TopBar::PlatformChanged, games, &GameList::SetPlatform);
    connect(hero, &Hero::PlayRequested, games, &GameList::PlaySelected);
    connect(hero, &Hero::MenuRequested, games, &GameList::ShowSelectedGameMenu);
    connect(hero, &Hero::AddDirectoryRequested, games, &GameList::AddDirectory);
    connect(library, &LibraryHeader::SortChanged, games, &GameList::SetLibrarySort);
    connect(games, &GameList::LibraryChanged, this, &Launcher::UpdateSelection);
    connect(games, &GameList::LibrarySortChanged, library, &LibraryHeader::SetSortLabel);
    connect(games, &GameList::LibraryEnabledChanged, hero, &QWidget::setEnabled);
    connect(games, &GameList::LibraryEnabledChanged, library, &QWidget::setEnabled);
    connect(games, &GameList::LibraryEnabledChanged, search, &QWidget::setEnabled);

    fade.setStartValue(0.0);
    fade.setEndValue(1.0);
    fade.setDuration(150);
    connect(&fade, &QVariantAnimation::valueChanged, this, qOverload<>(&QWidget::update));
    connect(&HeroArt::Instance(), &HeroArt::Ready, this, [this](u64 program_id) {
        if (program_id == art_id) {
            ShowArt(HeroArt::Instance().Image(program_id), tint);
        }
    });
    SetLibraryAvailable(false);
    UpdateChrome();
}

Launcher::~Launcher() {
    if constexpr (ClientFrame) {
        qApp->removeEventFilter(this);
    }
}

void Launcher::SetLibraryAvailable(bool available) {
    library_available = available;
    library_stack->setCurrentIndex(available ? 1 : 0);
    library->raise();
    if (!available) {
        UpdateSelection({}, 0);
    }
}

void Launcher::SetInlineEmulation(bool running) {
    inline_emulation = running;
    temporary_menu = false;
    if (running && isAncestorOf(owner->focusWidget())) {
        owner->focusWidget()->clearFocus();
    }
    setVisible(!running);
    UpdateChrome();
}

void Launcher::SetInlineFullscreen(bool fullscreen) {
    inline_fullscreen = fullscreen;
    temporary_menu = false;
    UpdateChrome();
}

void Launcher::UpdateChrome() {
    if constexpr (ClientFrame) {
        running_title->setVisible(inline_emulation && !inline_fullscreen);
        owner->menuBar()->setVisible(!inline_fullscreen &&
                                     (pin_menu->isChecked() || temporary_menu));
        if constexpr (!NativeMainWindowFrame) {
            edges->setGeometry(owner->rect());
            edges->setVisible(!inline_fullscreen && !owner->isFullScreen() &&
                              !owner->isMaximized());
            edges->raise();
        }
    }
}

bool Launcher::eventFilter(QObject* watched, QEvent* event) {
    if (watched == owner) {
        switch (event->type()) {
        case QEvent::Resize:
        case QEvent::WindowStateChange:
            UpdateChrome();
            break;
        case QEvent::WindowDeactivate:
            alt_pressed = false;
            break;
        default:
            break;
        }
    }

    if (inline_fullscreen ||
        (event->type() != QEvent::KeyPress && event->type() != QEvent::KeyRelease &&
         event->type() != QEvent::ShortcutOverride)) {
        return QWidget::eventFilter(watched, event);
    }
    auto* widget = qobject_cast<QWidget*>(watched);
    auto* context = widget ? widget->window() : nullptr;
    while (qobject_cast<QMenu*>(context)) {
        auto* parent = context->parentWidget();
        context = parent ? parent->window() : nullptr;
    }
    if (context != owner) {
        return QWidget::eventFilter(watched, event);
    }
    auto* key = static_cast<QKeyEvent*>(event);
    const bool close_menu =
        key->key() == Qt::Key_Escape && temporary_menu && !pin_menu->isChecked();
    if (event->type() == QEvent::ShortcutOverride && close_menu) {
        event->accept();
        return true;
    }
    if (event->type() == QEvent::KeyPress) {
        if (!key->isAutoRepeat()) {
            alt_pressed = key->key() == Qt::Key_Alt &&
                          (key->modifiers() & ~Qt::AltModifier) == Qt::NoModifier;
        }
        if (close_menu) {
            const auto* search = games->SearchField();
            if (widget != search || search->text().isEmpty()) {
                if (auto* popup = QApplication::activePopupWidget()) {
                    popup->close();
                }
                temporary_menu = false;
                UpdateChrome();
                return true;
            }
        }
    } else if (event->type() == QEvent::KeyRelease && key->key() == Qt::Key_Alt && alt_pressed &&
               !key->isAutoRepeat()) {
        alt_pressed = false;
        if (!pin_menu->isChecked()) {
            temporary_menu = !temporary_menu;
            UpdateChrome();
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void Launcher::UpdateSelection(const QModelIndex& game, int count) {
    if (!game.isValid() && showing_game && games->IsPopulating()) {
        return;
    }
    showing_game = game.isValid();
    library->SetCount(count);
    QString title = game.data(GameListItemPath::TitleRole).toString();
    if (title.isEmpty()) {
        title = QFileInfo(game.data(GameListItemPath::FullPathRole).toString()).completeBaseName();
    }
    const u64 id = game.data(GameListItemPath::ProgramIdRole).toULongLong();
    if (game.isValid()) {
        hero->SetGame(title, Lichii::PlatformOf(game), playtime.GetPlayTime(id), id);
    } else {
        hero->SetEmpty(library_available, count == 0 && !games->IsPopulating());
    }

    const QPixmap icon = game.data(GameListItemPath::HasIconRole).toBool()
                             ? game.data(Qt::DecorationRole).value<QPixmap>()
                             : QPixmap{};
    if (id != art_id || icon.cacheKey() != art_key) {
        art_id = id;
        art_key = icon.cacheKey();
        fallback_art = icon;
        HeroArt::Instance().Request(id, title);
        ShowArt(HeroArt::Instance().Image(id), HeroArt::Tint(fallback_art));
    }
}

void Launcher::ShowArt(const QImage& image, const QColor& color) {
    art = image;
    tint = color;
    previous_backdrop = backdrop;
    backdrop = {};
    fade.stop();
    fade.start();
}

QPixmap Launcher::RenderBackdrop(const QSize& pixels, qreal ratio, const QImage& image,
                                 const QColor& color, const QPixmap& icon) const {
    QImage composite(pixels, QImage::Format_RGBX64);
    if (composite.isNull()) {
        return {};
    }
    composite.setDevicePixelRatio(ratio);
    composite.fill(Color::Window());
    QPainter painter(&composite);
    const QRectF surface(QPointF{}, composite.deviceIndependentSize());
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    const qreal hero_bottom = hero->isVisible() ? hero->geometry().bottom() + 1 : 0;
    const qreal left = surface.width() * 0.14;
    const qreal art_height = std::min(surface.height(), hero_bottom + surface.height() * 0.32);
    const QRectF bounds(left, 0, surface.width() - left, art_height);
    if (!image.isNull()) {
        painter.setOpacity(IsLight() ? 0.45 : 0.9);
        HeroArt::Paint(painter, bounds, image);
        painter.setOpacity(1.0);
    } else if (color.isValid()) {
        painter.setOpacity(IsLight() ? 0.23 : 1.0);
        painter.fillRect(bounds, color);
        painter.setOpacity(1.0);
    }
    const QRectF edge(bounds.topLeft(), QSizeF(surface.width() * 0.25, bounds.height()));
    QLinearGradient edge_fade(edge.topLeft(), edge.topRight());
    auto clear = Color::Window();
    clear.setAlpha(0);
    edge_fade.setColorAt(0, Color::Window());
    edge_fade.setColorAt(1, clear);
    painter.fillRect(edge, edge_fade);

    const auto scrim = [](int opacity) {
        QColor shade = Color::Scrim();
        shade.setAlpha(opacity);
        return shade;
    };
    QLinearGradient horizontal(0, 0, surface.width(), 0);
    horizontal.setStops(
        {{0.0, scrim(0xf7)}, {0.28, scrim(0xd9)}, {0.60, scrim(0x40)}, {1.0, scrim(0x33)}});
    painter.fillRect(surface, horizontal);
    QLinearGradient vertical(0, 0, 0, art_height);
    vertical.setStops({{0.0, scrim(0x99)},
                       {0.14, scrim(0)},
                       {0.49, scrim(0)},
                       {0.70, scrim(0xed)},
                       {1.0, Color::WindowBottom()}});
    painter.fillRect(surface, vertical);
    if (hero->isVisible() && image.isNull() && !icon.isNull() && surface.width() >= 720) {
        const qreal side = std::min(hero->height() * 0.76, surface.width() * 0.27);
        const QRectF target(surface.width() * 0.94 - side,
                            hero->y() + (hero->height() - side) / 2, side, side);
        painter.setOpacity(IsLight() ? 0.76 : 0.88);
        ArtworkImage::PaintIcon(painter, target, icon, Radius::Tile);
    }
    painter.end();
    return DitherBackdrop(composite);
}

void Launcher::changeEvent(QEvent* event) {
    if (event->type() == QEvent::StyleChange) {
        fade.stop();
        backdrop = {};
        previous_backdrop = {};
        update();
    }
    QWidget::changeEvent(event);
}

void Launcher::resizeEvent(QResizeEvent* event) {
    const auto size = event->size();
    hero->setVisible(size.height() >= 560);
    hero->setMaximumHeight(
        std::clamp(std::min(size.width() / 4, size.height() * 43 / 100), 235, 620));
    QWidget::resizeEvent(event);
}

void Launcher::paintEvent(QPaintEvent*) {
    const qreal ratio = devicePixelRatioF();
    const QSize pixels(qCeil(width() * ratio), qCeil(height() * ratio));
    const auto stale = [&](const QPixmap& pixmap) {
        return pixmap.size() != pixels || pixmap.devicePixelRatio() != ratio;
    };
    if (stale(backdrop)) {
        backdrop = RenderBackdrop(pixels, ratio, art, tint, fallback_art);
    }
    QPainter painter(this);
    if (fade.state() == QAbstractAnimation::Running) {
        if (stale(previous_backdrop)) {
            previous_backdrop = RenderBackdrop(pixels, ratio, {}, {});
        }
        painter.drawPixmap(0, 0, previous_backdrop);
        painter.setOpacity(fade.currentValue().toReal());
    } else {
        previous_backdrop = {};
    }
    painter.drawPixmap(0, 0, backdrop);
}

} // namespace Spotlight
