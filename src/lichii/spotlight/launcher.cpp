// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QApplication>
#include <QFileInfo>
#include <QAbstractButton>
#include <QFrame>
#include <QFutureWatcher>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QIcon>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmapCache>
#include <QResizeEvent>
#include <QScrollArea>
#include <QStackedLayout>
#include <QVBoxLayout>
#include <QWindow>
#include <QtConcurrent/QtConcurrentRun>
#include <QtMath>

#include "lichii/game/artwork_image.h"
#include "lichii/game/game_grid.h"
#include "lichii/game/game_list.h"
#include "lichii/game/search_field.h"
#include "lichii/spotlight/dither.h"
#include "lichii/spotlight/hero.h"
#include "lichii/spotlight/hero_art.h"
#include "lichii/spotlight/launcher.h"
#include "lichii/spotlight/library_header.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/nextendo_live.h"
#include "lichii/spotlight/reduced_motion.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/top_bar.h"
#include "lichii/spotlight/widgets.h"
#include "qt_common/config/uisettings.h"

namespace Spotlight {

namespace {

class OverlayActionRow final : public QAbstractButton {
public:
    OverlayActionRow(const QString& label, QString icon_name_, bool primary_, QWidget* parent)
        : QAbstractButton(parent), icon_name(std::move(icon_name_)), primary(primary_) {
        setText(label);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setFixedHeight(44);
    }

    QSize sizeHint() const override {
        return {280, 44};
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const QColor base = primary ? Color::AccentSoft() : Color::Fill();
        const QColor hover_color = primary ? Color::Accent() : Color::ControlHover();
        const QColor fill = isDown() ? Color::Control() : Mix(base, hover_color, hover.Value());
        painter.setBrush(fill);
        painter.setPen(HasKeyboardFocus(this) ? QPen(Color::Text(), 2.0)
                                              : QPen(Color::StrokeSubtle(), 1.0));
        painter.drawRoundedRect(QRectF(rect()).adjusted(1.0, 1.0, -1.0, -1.0), Radius::Row,
                                Radius::Row);

        const QColor ink = primary && hover.Value() > 0.5 ? Color::OnAccent() : Color::Text();
        int text_left = 16;
        if (!icon_name.isEmpty()) {
            const QPixmap pm = IconPixmap(icon_name, 18, ink, devicePixelRatioF());
            painter.drawPixmap(QRect(16, (height() - 18) / 2, 18, 18), pm);
            text_left = 44;
        }
        painter.setFont(Font(14, 500));
        painter.setPen(ink);
        painter.drawText(QRect(text_left, 0, width() - text_left - 16, height()),
                         Qt::AlignVCenter | Qt::AlignLeft, text());
    }

    void enterEvent(QEnterEvent*) override {
        hover.SetHovered(true);
    }

    void leaveEvent(QEvent*) override {
        hover.SetHovered(false);
    }

private:
    QString icon_name;
    bool primary = false;
    HoverFade hover{this};
};

class FloatingSearchPill final : public QWidget {
public:
    explicit FloatingSearchPill(QWidget* parent) : QWidget(parent) {
        setObjectName(QStringLiteral("spotlightBigPictureSearch"));
        setFixedHeight(48);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setBrush(Color::MenuPanel());
        painter.setPen(QPen(Color::MenuStroke(), 1.0));
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 24, 24);
    }
};

} // namespace

class BigPictureMenuOverlay final : public QWidget {
public:
    struct Callbacks {
        std::function<void(Lichii::LibraryPlatform)> set_platform;
        std::function<void(Lichii::LibrarySort)> set_sort;
        std::function<void()> open_search;
        std::function<void()> add_folder;
        std::function<void()> rescan;
        std::function<void()> exit_big_picture;
        std::function<void()> dismissed;
    };

    BigPictureMenuOverlay(LauncherActions actions, Callbacks callbacks_, QWidget* parent)
        : QWidget(parent), callbacks(std::move(callbacks_)) {
        setObjectName(QStringLiteral("spotlightBigPictureMenu"));
        setFocusPolicy(Qt::StrongFocus);
        hide();

        panel = new QWidget(this);
        panel->setObjectName(QStringLiteral("spotlightBigPictureMenuPanel"));
        auto* panel_layout = new QVBoxLayout(panel);
        panel_layout->setContentsMargins(20, 18, 20, 14);
        panel_layout->setSpacing(12);

        auto* header = new QHBoxLayout;
        header->setSpacing(10);
        auto* brand_icon = new QLabel(panel);
        brand_icon->setFixedSize(26, 26);
        brand_icon->setPixmap(QIcon(QStringLiteral(":/img/lichii.ico"))
                                  .pixmap({26, 26}, devicePixelRatioF()));
        header->addWidget(brand_icon);

        auto* title_col = new QVBoxLayout;
        title_col->setContentsMargins(0, 0, 0, 0);
        title_col->setSpacing(1);
        auto* title = new QLabel(tr("Lichii"), panel);
        title->setFont(DisplayFont(17));
        SetTextColor(title, Color::Text());
        auto* subtitle = new QLabel(tr("Big Picture Menu"), panel);
        subtitle->setFont(Font(11, 500));
        SetTextColor(subtitle, Color::TextMuted());
        title_col->addWidget(title);
        title_col->addWidget(subtitle);
        header->addLayout(title_col, 1);

        auto* close_hint = new KeyCap(QStringLiteral("Esc"), panel, ControllerGlyph::B);
        header->addWidget(close_hint);
        panel_layout->addLayout(header);

        scroll = new QScrollArea(panel);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        scroll->viewport()->setAutoFillBackground(false);
        scroll->setAutoFillBackground(false);

        auto* body = new QWidget(scroll);
        body->setAutoFillBackground(false);
        auto* body_layout = new QVBoxLayout(body);
        body_layout->setContentsMargins(0, 2, 0, 4);
        body_layout->setSpacing(8);

        const auto add_section_label = [body, body_layout](const QString& text) {
            auto* label = new QLabel(text, body);
            label->setFont(Font(11, 600));
            SetTextColor(label, Color::TextMuted());
            body_layout->addWidget(label);
        };

        add_section_label(tr("Console"));
        platform_control = new SegmentedControl(
            {tr("All"), tr("Switch 2"), tr("Switch 1")}, SegmentedControl::Kind::Accent, 36, body);
        platform_control->setObjectName(QStringLiteral("spotlightBigPicturePlatform"));
        connect(platform_control, &SegmentedControl::CurrentChanged, this, [this](int idx) {
            if (syncing) {
                return;
            }
            if (callbacks.set_platform) {
                callbacks.set_platform(static_cast<Lichii::LibraryPlatform>(idx));
            }
        });
        body_layout->addWidget(platform_control);

        add_section_label(tr("Sort By"));
        sort_control = new SegmentedControl(
            {tr("Recent"), tr("Name"), tr("Play Time"), tr("Size")}, SegmentedControl::Kind::Accent,
            36, body);
        sort_control->setObjectName(QStringLiteral("spotlightBigPictureSort"));
        connect(sort_control, &SegmentedControl::CurrentChanged, this, [this](int idx) {
            if (syncing) {
                return;
            }
            if (callbacks.set_sort) {
                const auto sort = idx == 0   ? Lichii::LibrarySort::Recent
                                  : idx == 1 ? Lichii::LibrarySort::Name
                                  : idx == 2 ? Lichii::LibrarySort::PlayTime
                                             : Lichii::LibrarySort::Size;
                callbacks.set_sort(sort);
            }
        });
        body_layout->addWidget(sort_control);

        add_section_label(tr("Library"));
        const auto add_row = [body, body_layout, this](const QString& label, const QString& icon,
                                                       const QString& obj_name, bool primary,
                                                       std::function<void()> on_click) {
            auto* row = new OverlayActionRow(label, icon, primary, body);
            row->setObjectName(obj_name);
            connect(row, &QAbstractButton::clicked, this, [fn = std::move(on_click)] {
                if (fn) {
                    fn();
                }
            });
            body_layout->addWidget(row);
            return row;
        };

        auto* search_row = add_row(tr("Search Library"), QStringLiteral("magnifying-glass"),
                                   QStringLiteral("spotlightBigPictureSearchAction"), false, [this] {
                                       Close();
                                       if (callbacks.open_search) {
                                           callbacks.open_search();
                                       }
                                   });
        first_focus_widget = search_row;

        add_row(tr("Add Game Folder…"), QStringLiteral("folder-open"),
                QStringLiteral("spotlightBigPictureAddFolder"), false, [this] {
                    Close();
                    if (callbacks.add_folder) {
                        callbacks.add_folder();
                    }
                });

        if (actions.load_file != nullptr) {
            add_row(tr("Load File…"), QStringLiteral("file"),
                    QStringLiteral("spotlightBigPictureLoadFile"), false,
                    [this, act = actions.load_file] {
                        Close();
                        act->trigger();
                    });
        }
        if (actions.load_folder != nullptr) {
            add_row(tr("Load Folder…"), QStringLiteral("folder"),
                    QStringLiteral("spotlightBigPictureLoadFolder"), false,
                    [this, act = actions.load_folder] {
                        Close();
                        act->trigger();
                    });
        }
        if (actions.install != nullptr) {
            add_row(tr("Install Files to NAND…"), QStringLiteral("download-simple"),
                    QStringLiteral("spotlightBigPictureInstall"), false,
                    [this, act = actions.install] {
                        Close();
                        act->trigger();
                    });
        }
        add_row(tr("Rescan Library"), QStringLiteral("arrow-clockwise"),
                QStringLiteral("spotlightBigPictureRescan"), false, [this] {
                    Close();
                    if (callbacks.rescan) {
                        callbacks.rescan();
                    }
                });

        add_section_label(tr("System"));
        const auto add_menu_row = [&](const QString& label, const QString& icon,
                                      const QString& obj_name, QMenu* menu) {
            if (menu == nullptr) {
                return;
            }
            auto* row = add_row(label, icon, obj_name, false, {});
            connect(row, &QAbstractButton::clicked, this, [row, menu] {
                menu->popup(row->mapToGlobal(QPoint(0, row->height() + 4)));
                for (QAction* act : menu->actions()) {
                    if (act != nullptr && act->isVisible() && act->isEnabled() &&
                        !act->isSeparator()) {
                        menu->setActiveAction(act);
                        break;
                    }
                }
            });
        };

        add_menu_row(tr("Multiplayer"), QStringLiteral("users"),
                     QStringLiteral("spotlightBigPictureMultiplayer"), actions.multiplayer);

        if (actions.settings != nullptr) {
            add_row(tr("Settings"), QStringLiteral("gear-six"),
                    QStringLiteral("spotlightBigPictureSettings"), false,
                    [this, act = actions.settings] {
                        Close();
                        act->trigger();
                    });
        }
        add_menu_row(tr("Tools"), QStringLiteral("wrench"),
                     QStringLiteral("spotlightBigPictureTools"), actions.tools);
        add_menu_row(tr("Help"), QStringLiteral("question"),
                     QStringLiteral("spotlightBigPictureHelp"), actions.help);

        body_layout->addSpacing(4);
        add_row(tr("Exit Big Picture Mode"), QStringLiteral("desktop"),
                QStringLiteral("spotlightBigPictureExit"), true, [this] {
                    Close();
                    if (callbacks.exit_big_picture) {
                        callbacks.exit_big_picture();
                    }
                });

        body_layout->addStretch();
        scroll->setWidget(body);
        panel_layout->addWidget(scroll, 1);

        cue_bar = new BigPictureCueBar(panel);
        cue_bar->SetScale(0.72);
        cue_bar->SetCues({
            {ControllerGlyph::Dpad, tr("Navigate")},
            {ControllerGlyph::A, tr("Select")},
            {ControllerGlyph::B, tr("Close")},
        });
        panel_layout->addWidget(cue_bar);
    }

    void Open(Lichii::LibraryPlatform current_platform, Lichii::LibrarySort current_sort,
              BigPictureFormFactor factor) {
        syncing = true;
        if (platform_control != nullptr) {
            platform_control->SetCurrentIndex(static_cast<int>(current_platform));
        }
        if (sort_control != nullptr) {
            const int sort_idx = current_sort == Lichii::LibrarySort::Recent     ? 0
                                 : current_sort == Lichii::LibrarySort::Name     ? 1
                                 : current_sort == Lichii::LibrarySort::PlayTime ? 2
                                                                                 : 3;
            sort_control->SetCurrentIndex(sort_idx);
        }
        syncing = false;
        if (cue_bar != nullptr) {
            cue_bar->SetFormFactor(factor);
        }
        LayoutPanel();
        show();
        raise();
        if (first_focus_widget != nullptr) {
            first_focus_widget->setFocus(Qt::TabFocusReason);
        } else {
            setFocus(Qt::TabFocusReason);
        }
    }

    void Close() {
        if (!isVisible()) {
            return;
        }
        hide();
        if (callbacks.dismissed) {
            callbacks.dismissed();
        }
    }

    void LayoutPanel() {
        if (parentWidget() == nullptr || panel == nullptr) {
            return;
        }
        setGeometry(parentWidget()->rect());
        const int margin = width() < 600 ? 12 : 28;
        const int panel_w =
            width() < 600 ? std::max(260, width() - margin * 2) : std::min(420, width() - margin * 2);
        const int panel_h = std::min(height() - margin * 2, 680);
        const int x = width() < 600 ? (width() - panel_w) / 2 : width() - panel_w - margin;
        const int y = std::max(margin, (height() - panel_h) / 2);
        panel->setGeometry(x, y, panel_w, panel_h);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.fillRect(rect(), Color::DialogScrim());
        if (panel != nullptr) {
            painter.setRenderHint(QPainter::Antialiasing);
            painter.setBrush(Color::MenuPanel());
            painter.setPen(QPen(Color::MenuStroke(), 1.0));
            painter.drawRoundedRect(QRectF(panel->geometry()).adjusted(0.5, 0.5, -0.5, -0.5), 20,
                                    20);
        }
    }

    void mousePressEvent(QMouseEvent* event) override {
        if (panel != nullptr && !panel->geometry().contains(event->pos())) {
            Close();
            event->accept();
            return;
        }
        QWidget::mousePressEvent(event);
    }

    void keyPressEvent(QKeyEvent* event) override {
        if (event->key() == Qt::Key_Escape || event->key() == Qt::Key_Backspace) {
            Close();
            event->accept();
            return;
        }
        QWidget::keyPressEvent(event);
    }

    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        LayoutPanel();
    }

private:
    Callbacks callbacks;
    QWidget* panel = nullptr;
    QScrollArea* scroll = nullptr;
    SegmentedControl* platform_control = nullptr;
    SegmentedControl* sort_control = nullptr;
    QWidget* first_focus_widget = nullptr;
    BigPictureCueBar* cue_bar = nullptr;
    bool syncing = false;
};

// Everything a backdrop shows, captured on the GUI thread so it can be painted on another.
struct Launcher::BackdropScene {
    QSize pixels;
    qreal ratio;
    QImage art;
    QColor tint;
    QImage icon;
    QRectF icon_target;
    QRect hero;
    bool full_bleed = false;
    bool light;
    QColor window;
    QColor window_bottom;
    QColor scrim;
};

Launcher::Launcher(QMainWindow* window, GameList* games_, GameListPlaceholder* placeholder,
                   RunningTitleBar* running_title_, const PlayTime::PlayTimeManager& playtime_,
                   LauncherActions actions, QWidget* parent)
    : QWidget(parent), owner(window), games(games_), running_title(running_title_),
      playtime(playtime_), hero(new Hero(this)),
      library(new LibraryHeader(actions.grid, actions.list, actions.artwork_size, this)),
      library_stack(new QStackedLayout), pin_menu(new QAction(tr("Show menu bar\tAlt"), this)),
      banner([this](const QImage& image, const QPixmap& icon, bool box_art) {
          ShowArt(image, HeroArt::Tint(icon), box_art ? icon : QPixmap{});
      }) {
    setObjectName(QStringLiteral("spotlightLauncher"));
    setAttribute(Qt::WA_OpaquePaintEvent);
    backdrop_pool.setMaxThreadCount(1);
    InstallMenuStyle(*qApp);
    QPixmapCache::setCacheLimit(std::max(QPixmapCache::cacheLimit(), 64 * 1024));
    auto* add = new Menu(this);
    add->setTitle(tr("Add or load games"));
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
    more->setTitle(tr("Tools & help"));
    more->AddSharedMenu(actions.tools, Icon(u"wrench", Color::MenuInk, 16));
    more->AddSharedMenu(actions.help, Icon(u"question", Color::MenuInk, 16));
    if constexpr (HiddenMenuBar) {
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
        if (ClientFrame()) {
            edges = new FrameEdges(owner);
        }
        qApp->installEventFilter(this);
    }
    bp_exit_separator = more->addSeparator();
    bp_exit_action =
        more->addAction(Icon(u"monitor", Color::MenuInk, 16), tr("Exit Big Picture Mode"), this,
                        &Launcher::ExitBigPictureRequested);
    bp_exit_separator->setVisible(false);
    bp_exit_action->setVisible(false);

    auto* search = games->SearchField();
    connect(actions.search, &QAction::changed, search, [action = actions.search, search] {
        search->SetShortcutLabel(action->shortcut()
                                     .toString(QKeySequence::NativeText)
                                     .replace(QLatin1Char('+'), QLatin1Char(' ')));
    });
    top = new TopBar(search, actions.multiplayer, add, actions.settings, more, this);
    top->SetPhoneViews(library->ViewButtonsForPhone(), actions.search);
    root_column = new QVBoxLayout(this);
    root_column->setContentsMargins(0, 0, 0, 0);
    root_column->setSpacing(0);
    root_column->addWidget(top);
    root_column->addWidget(hero, 1);
    root_column->addStretch(0);
    library_container = new QWidget(this);
    library_container->setStyleSheet(QStringLiteral("background: transparent;"));
    library_stack->addWidget(placeholder);
    library_stack->addWidget(games);
    placeholder->setContentsMargins(0, GameGrid::HeaderOverlap, 0, 0);
    library_body = new QVBoxLayout;
    library_body->setContentsMargins(0, library->minimumHeight() - GameGrid::HeaderOverlap, 0, 0);
    library_body->addLayout(library_stack);
    auto* library_area = new QGridLayout(library_container);
    library_area->setContentsMargins(0, 0, 0, 0);
    library_area->setSpacing(0);
    library_area->addLayout(library_body, 0, 0);
    library_area->addWidget(library, 0, 0, Qt::AlignTop);
    root_column->addWidget(library_container, 1);
    nextendo_bar = new NextendoBar(games, this);
    root_column->addWidget(nextendo_bar);
    bp_footer = new QWidget(this);
    bp_footer->setObjectName(QStringLiteral("spotlightBigPictureFooter"));
    bp_footer->setStyleSheet(QStringLiteral("background: transparent;"));
    bp_footer_row = new QHBoxLayout(bp_footer);
    bp_footer_row->setContentsMargins(96, 0, 96, 0);
    bp_footer_row->setSpacing(16);
    bp_footer_row->addStretch(1);
    cue_bar = new BigPictureCueBar(bp_footer);
    cue_bar->SetEmbedded(true);
    cue_bar->setVisible(false);
    bp_footer_row->addWidget(cue_bar, 0, Qt::AlignVCenter);
    bp_footer->setVisible(false);
    root_column->addWidget(bp_footer);

    bp_menu_trigger = new CircleButton(QStringLiteral("list"), 40, this);
    bp_menu_trigger->setObjectName(QStringLiteral("spotlightBigPictureMenuTrigger"));
    bp_menu_trigger->setToolTip(tr("Big Picture Menu"));
    bp_menu_trigger->setAccessibleName(tr("Big Picture Menu"));
    bp_menu_trigger->setFocusPolicy(Qt::NoFocus);
    bp_menu_trigger->hide();
    connect(bp_menu_trigger, &QAbstractButton::clicked, this, &Launcher::ToggleBigPictureMenu);

    bp_search_pill = new FloatingSearchPill(this);
    auto* search_row = new QHBoxLayout(bp_search_pill);
    search_row->setContentsMargins(16, 4, 10, 4);
    search_row->setSpacing(8);
    auto* search_icon = new QLabel(bp_search_pill);
    search_icon->setPixmap(IconPixmap(u"magnifying-glass", 16, Color::TextMuted(), devicePixelRatioF()));
    search_row->addWidget(search_icon);
    bp_search_input = new QLineEdit(bp_search_pill);
    bp_search_input->setObjectName(QStringLiteral("spotlightBigPictureSearchInput"));
    bp_search_input->setPlaceholderText(tr("Search games…"));
    bp_search_input->setFrame(false);
    bp_search_input->setFont(Font(14, 500));
    bp_search_input->setStyleSheet(QStringLiteral("QLineEdit { background: transparent; border: none; }"));
    search_row->addWidget(bp_search_input, 1);
    auto* clear_search = new CircleButton(QStringLiteral("x"), 30, bp_search_pill);
    clear_search->setFocusPolicy(Qt::NoFocus);
    connect(clear_search, &QAbstractButton::clicked, this, [this] { CloseBigPictureSearch(true); });
    search_row->addWidget(clear_search);
    bp_search_pill->hide();
    connect(bp_search_input, &QLineEdit::textChanged, this, [this](const QString& text) {
        if (big_picture) {
            games->SetFilterText(text);
        }
    });
    connect(bp_search_input, &QLineEdit::returnPressed, this, [this] {
        games->PlaySingleResult();
    });
    bp_search_input->installEventFilter(this);

    bp_menu = new BigPictureMenuOverlay(
        actions,
        {.set_platform =
             [this](Lichii::LibraryPlatform platform) {
                 SetPlatform(platform);
             },
         .set_sort =
             [this](Lichii::LibrarySort sort) {
                 games->SetLibrarySort(sort);
             },
         .open_search = [this] { OpenBigPictureSearch(); },
         .add_folder = [this] { games->AddDirectory(); },
         .rescan = [this] { emit RescanRequested(); },
         .exit_big_picture = [this] { emit ExitBigPictureRequested(); },
         .dismissed = [this] { emit BigPictureMenuDismissed(); }},
        this);

    connect(top, &TopBar::PlatformChanged, games, &GameList::SetPlatform);
    connect(hero, &Hero::PlayRequested, games, &GameList::PlaySelected);
    connect(hero, &Hero::MenuRequested, games, &GameList::ShowSelectedGameMenu);
    connect(hero, &Hero::AddDirectoryRequested, games, &GameList::AddDirectory);
    connect(hero, &Hero::HeightDragged, this, &Launcher::SetBannerHeight);
    connect(hero, &Hero::HeightReset, this, [this] { SetBannerHeight(0); });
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
        if (program_id == art_id &&
            (big_picture || UISettings::values.show_library_banner.GetValue())) {
            RefreshArt();
        }
    });
    connect(&NextendoLive::Instance(), &NextendoLive::Changed, this, [this] {
        const bool live_available = NextendoLive::Instance().Available();
        if (nextendo_bar != nullptr) {
            nextendo_bar->setVisible(live_available);
        }
        if (bp_footer != nullptr) {
            bp_footer->setVisible(
                big_picture &&
                (form_factor == BigPictureFormFactor::TV ||
                 form_factor == BigPictureFormFactor::Tablet || live_available));
        }
    });
    SetLibraryAvailable(false);
    UpdateChrome();
}

Launcher::~Launcher() {
    if constexpr (HiddenMenuBar) {
        qApp->removeEventFilter(this);
    }
}

void Launcher::SetLibraryAvailable(bool available) {
    const bool changed = library_available != available;
    library_available = available;
    library_stack->setCurrentIndex(available ? 1 : 0);
    if (changed && big_picture) {
        UpdateFormFactor();
    }
    library->raise();
    if (boot_overlay != nullptr && boot_overlay->isVisible()) {
        boot_overlay->raise();
    }
    if (bp_menu != nullptr && bp_menu->isVisible()) {
        bp_menu->raise();
    }
    if (!available) {
        UpdateSelection({}, 0);
    }
}

void Launcher::SetInlineEmulation(bool running) {
    inline_emulation = running;
    temporary_menu = false;
    if (running) {
        if (bp_menu != nullptr) {
            bp_menu->hide();
        }
        CloseBigPictureSearch(false);
        if (isAncestorOf(owner->focusWidget())) {
            owner->focusWidget()->clearFocus();
        }
    }
    setVisible(!running);
    LayoutBigPictureOverlays();
    UpdateChrome();
}

void Launcher::SetInlineFullscreen(bool fullscreen) {
    inline_fullscreen = fullscreen;
    temporary_menu = false;
    UpdateChrome();
}

void Launcher::UpdateChrome() {
    if constexpr (HiddenMenuBar) {
        running_title->setVisible(inline_emulation && !inline_fullscreen && !big_picture);
        owner->menuBar()->setVisible(!inline_fullscreen && !big_picture &&
                                     (pin_menu->isChecked() || temporary_menu));
        if (edges) {
            edges->setGeometry(owner->rect());
            edges->setVisible(!inline_fullscreen && !big_picture && !owner->isFullScreen() &&
                              !owner->isMaximized());
            edges->raise();
        }
    }
}

void Launcher::SetBigPictureMode(bool enabled) {
    if (big_picture == enabled) {
        UpdateFormFactor();
        return;
    }
    big_picture = enabled;
    SetBigPictureActive(enabled);
    if (!big_picture) {
        if (boot_overlay != nullptr) {
            boot_overlay->Stop();
        }
        if (bp_menu != nullptr) {
            bp_menu->hide();
        }
        CloseBigPictureSearch(false);
        if (bp_search_input != nullptr) {
            const QSignalBlocker blocker(bp_search_input);
            bp_search_input->clear();
        }
    }
    if (top != nullptr) {
        top->setVisible(true);
    }
    if constexpr (HiddenMenuBar) {
        pin_menu->setVisible(!big_picture);
    }
    if (bp_exit_separator != nullptr) {
        bp_exit_separator->setVisible(big_picture);
    }
    if (bp_exit_action != nullptr) {
        bp_exit_action->setVisible(big_picture);
    }
    if (nextendo_bar != nullptr && bp_footer_row != nullptr && root_column != nullptr) {
        root_column->removeWidget(nextendo_bar);
        bp_footer_row->removeWidget(nextendo_bar);
        if (big_picture) {
            bp_footer_row->insertWidget(0, nextendo_bar, 0, Qt::AlignVCenter);
        } else {
            const int footer_idx = root_column->indexOf(bp_footer);
            root_column->insertWidget(footer_idx >= 0 ? footer_idx : root_column->count(),
                                      nextendo_bar);
        }
        nextendo_bar->setVisible(NextendoLive::Instance().Available());
    }
    UpdateFormFactor();
    UpdateChrome();
    UpdateBannerVisibility();
}

void Launcher::UpdateLibraryLayout() {
    UpdateFormFactor();
}

void Launcher::UpdateFormFactor() {
    const auto next_factor =
        big_picture ? FormFactorForSize(size()) : BigPictureFormFactor::Desktop;
    const qreal next_scale =
        next_factor == BigPictureFormFactor::TV ? BigPictureTvScale(size()) : 1.0;
    const bool changed = form_factor != next_factor;
    form_factor = next_factor;
    tv_scale = next_scale;

    top->SetFormFactor(next_factor, tv_scale);
    hero->SetFormFactor(next_factor, tv_scale);
    library->SetFormFactor(next_factor, tv_scale);
    games->SetFormFactor(next_factor, tv_scale);
    if (auto* nb = static_cast<NextendoBar*>(nextendo_bar); nb != nullptr) {
        nb->SetFormFactor(next_factor, tv_scale);
    }

    const bool tv = next_factor == BigPictureFormFactor::TV;
    const bool tablet = next_factor == BigPictureFormFactor::Tablet;
    const bool phone = next_factor == BigPictureFormFactor::Phone;
    const bool bp_carousel = big_picture && library_available && !phone && games->IsCarouselMode();

    if (cue_bar != nullptr) {
        cue_bar->SetScale(tv_scale);
        cue_bar->SetFormFactor(next_factor);
    }
    if (bp_footer != nullptr && bp_footer_row != nullptr) {
        const bool show_footer =
            big_picture && (tv || tablet || NextendoLive::Instance().Available());
        bp_footer->setVisible(show_footer);
        if (tv) {
            const int side = qRound(96.0 * tv_scale);
            bp_footer->setFixedHeight(qRound(84.0 * tv_scale));
            bp_footer_row->setContentsMargins(side, 0, side, 0);
        } else if (tablet) {
            bp_footer->setFixedHeight(56);
            bp_footer_row->setContentsMargins(48, 0, 48, 0);
        } else if (phone) {
            bp_footer->setFixedHeight(52);
            bp_footer_row->setContentsMargins(20, 0, 20, 12);
        }
    }

    if (library_container != nullptr && library_body != nullptr && root_column != nullptr) {
        const bool browse = big_picture && library_available && !games->IsCarouselMode();
        root_column->setStretch(root_column->indexOf(hero) + 1, browse ? 1 : 0);
        library_stack->widget(0)->setContentsMargins(0, big_picture ? 0 : GameGrid::HeaderOverlap,
                                                    0, 0);
        if (big_picture && !library_available) {
            const int gap = tv ? qRound(24 * tv_scale) : tablet ? 16 : 12;
            const int body = tv ? qRound(286 * tv_scale) : tablet ? 184 : 200;
            library_body->setContentsMargins(0, library->height() + gap, 0, 0);
            library_container->setFixedHeight(library->height() + gap + body);
            root_column->setStretchFactor(hero, 1);
            root_column->setStretchFactor(library_container, 0);
        } else if (bp_carousel) {
            // One bottom-anchored Paper stack: fixed Library (50 + 24 + 264 + 16 = 354 at 1080p)
            // so extra vertical space always sits above the game info in Hero.
            const int header_h = library->height();
            const int gap = tv ? qRound(24.0 * tv_scale) : 16;
            const int glow = games->BigPictureCarouselGlowPad();
            const int tile = games->BigPictureCarouselTileSize();
            const int bottom_pad = tv ? qRound(16.0 * tv_scale) : 14;
            const int badge_row = games->BigPictureCarouselBadgeRow();
            library_body->setContentsMargins(0, std::max(0, header_h + gap - glow), 0, 0);
            library_container->setFixedHeight(header_h + gap + tile + badge_row + bottom_pad);
            root_column->setStretchFactor(hero, 1);
            root_column->setStretchFactor(library_container, 0);
        } else if (browse) {
            const bool grid = games->EffectiveViewMode() == Settings::GameListMode::GridView;
            const int y = tv ? qRound((grid ? 314 : 161) * tv_scale)
                             : tablet ? (grid ? 292 : 208) : (grid ? 158 : 298);
            const int gap = tv ? qRound((grid ? 18 : 12) * tv_scale)
                               : tablet ? (grid ? 12 : 8) : (grid ? 8 : 6);
            const int footer = bp_footer->isHidden() ? 0 : bp_footer->height();
            library_container->setFixedHeight(std::max(library->height() + gap,
                                                       height() - footer - y));
            library_body->setContentsMargins(0, library->height() + gap, 0, 0);
            root_column->setStretchFactor(hero, 1);
            root_column->setStretchFactor(library_container, 0);
        } else if (big_picture) {
            library_container->setMinimumHeight(0);
            library_container->setMaximumHeight(QWIDGETSIZE_MAX);
            const int gap = phone ? 12 : (tv ? qRound(20.0 * tv_scale) : 14);
            library_body->setContentsMargins(0, library->height() + gap, 0, 0);
            root_column->setStretchFactor(hero, 0);
            root_column->setStretchFactor(library_container, 1);
        } else {
            library_container->setMinimumHeight(0);
            library_container->setMaximumHeight(QWIDGETSIZE_MAX);
            const int top_margin =
                std::max(0, library->minimumHeight() - GameGrid::HeaderOverlap);
            library_body->setContentsMargins(0, top_margin, 0, 0);
            root_column->setStretchFactor(hero, 1);
            root_column->setStretchFactor(library_container, 1);
        }
    }
    LayoutHero();
    LayoutBigPictureOverlays();
    if (changed) {
        emit FormFactorChanged(next_factor);
    }
}

void Launcher::LayoutBigPictureOverlays() {
    if (bp_menu_trigger != nullptr) {
        const bool show_touch_trigger =
            big_picture && !inline_emulation && (top == nullptr || top->isHidden()) &&
            (form_factor == BigPictureFormFactor::Phone ||
             form_factor == BigPictureFormFactor::Tablet);
        bp_menu_trigger->setVisible(show_touch_trigger);
        if (show_touch_trigger) {
            const int margin = form_factor == BigPictureFormFactor::Phone ? 14 : 20;
            bp_menu_trigger->move(std::max(margin, width() - bp_menu_trigger->width() - margin),
                                  margin);
            bp_menu_trigger->raise();
        }
    }
    if (bp_search_pill != nullptr && bp_search_pill->isVisible()) {
        const int margin = form_factor == BigPictureFormFactor::Phone ? 16 : 32;
        const int pill_w = std::clamp(width() - margin * 2, 240, 460);
        bp_search_pill->setGeometry((width() - pill_w) / 2, 18, pill_w, 48);
        bp_search_pill->raise();
    }
    if (bp_menu != nullptr && bp_menu->isVisible()) {
        bp_menu->LayoutPanel();
        bp_menu->raise();
    }
}

void Launcher::SetPlatform(Lichii::LibraryPlatform platform) {
    if (top != nullptr) {
        top->SetPlatform(platform);
    } else {
        games->SetPlatform(platform);
    }
}

void Launcher::CyclePlatform(int delta) {
    if (top != nullptr) {
        top->CyclePlatform(delta);
    }
}

void Launcher::ToggleBigPictureMenu() {
    ShowBigPictureMenu(!IsBigPictureMenuOpen());
}

void Launcher::ShowBigPictureMenu(bool show) {
    if (!big_picture || bp_menu == nullptr) {
        return;
    }
    if (show) {
        CloseBigPictureSearch(false);
        bp_menu->Open(games->CurrentPlatform(), games->CurrentSort(), form_factor);
    } else {
        bp_menu->Close();
    }
}

bool Launcher::IsBigPictureMenuOpen() const {
    return bp_menu != nullptr && bp_menu->isVisible();
}

void Launcher::OpenBigPictureSearch() {
    if (!big_picture) {
        return;
    }
    if (bp_menu != nullptr && bp_menu->isVisible()) {
        bp_menu->hide();
    }
    if (top != nullptr && !top->isHidden() && form_factor != BigPictureFormFactor::Phone) {
        if (auto* search = games->SearchField(); search != nullptr) {
            search->setFocus(Qt::TabFocusReason);
            search->selectAll();
            return;
        }
    }
    if (bp_search_pill == nullptr || bp_search_input == nullptr) {
        return;
    }
    games->SetFilterText(bp_search_input->text());
    bp_search_pill->show();
    LayoutBigPictureOverlays();
    bp_search_input->setFocus(Qt::TabFocusReason);
    bp_search_input->selectAll();
}

void Launcher::CloseBigPictureSearch(bool clear_filter) {
    if (bp_search_input != nullptr && clear_filter) {
        bp_search_input->clear();
        if (big_picture) {
            games->SetFilterText({});
        }
    }
    if (bp_search_pill != nullptr) {
        bp_search_pill->hide();
    }
}

bool Launcher::IsBigPictureSearchOpen() const {
    return bp_search_pill != nullptr && bp_search_pill->isVisible();
}

void Launcher::SyncBootDock() {
    const QRect mark_rect = top->BrandMarkRectIn(this);
    const QRect word_rect = top->BrandWordmarkRectIn(this);
    if (mark_rect.isValid() && word_rect.isValid()) {
        boot_overlay->SetDockTarget(mark_rect, word_rect, top->BrandWordmarkPixelSize(),
                                    top->IsCompact());
    }
}

BigPictureBootOverlay::Landing Launcher::BootLanding() {
    const auto* shelf = games->CurrentView()->viewport();
    const QPoint origin = shelf->mapTo(this, QPoint());
    BigPictureBootOverlay::Landing landing;
    landing.home = grab();
    landing.shelf_area = shelf->rect().translated(origin);
    landing.shelf.reserve(boot_games.size());
    for (const auto& game : boot_games) {
        landing.shelf.push_back(games->ArtworkRect(game).translated(origin));
    }

    QRegion arriving(top->BrandMarkRectIn(this));
    arriving += top->BrandWordmarkRectIn(this);
    if (library_available) {
        arriving += landing.shelf_area.toRect();
    }
    landing.empty = landing.home;
    QPainter painter(&landing.empty);
    render(&painter, arriving.boundingRect().topLeft(), arriving, RenderFlags{});
    const QRegion header = arriving & QRect(library->mapTo(this, QPoint()), library->size());
    if (library_available && !header.isEmpty()) {
        library->render(&painter, header.boundingRect().topLeft(),
                        header.translated(-library->mapTo(this, QPoint())), DrawChildren);
    }
    return landing;
}

void Launcher::PlayBigPictureBoot() {
    if (!big_picture) {
        return;
    }
    if (boot_overlay == nullptr) {
        boot_overlay = new BigPictureBootOverlay(this);
        boot_overlay->SetLandingSource([this] { return BootLanding(); });
        connect(boot_overlay, &BigPictureBootOverlay::Finished, this,
                &Launcher::BigPictureBootFinished);
    }
    if (layout() != nullptr) {
        layout()->activate();
    }
    boot_games.clear();
    std::vector<QPixmap> artwork;
    for (const auto& game : games->BootGames(BootMotion::MaxTiles)) {
        boot_games.push_back(game.index);
        artwork.push_back(game.artwork);
    }
    const bool has_top_bar = top != nullptr && !top->isHidden();
    boot_overlay->SetReducedMotion(PrefersReducedMotion());
    boot_overlay->SetChromelessLanding(!has_top_bar);
    boot_overlay->setGeometry(rect());
    boot_overlay->SetGames(artwork);
    if (has_top_bar) {
        SyncBootDock();
    }
    boot_overlay->Start();
}

bool Launcher::SkipBigPictureBoot() {
    if (boot_overlay != nullptr && boot_overlay->IsRunning()) {
        boot_overlay->Skip();
        return true;
    }
    return false;
}

bool Launcher::IsBigPictureBootRunning() const {
    return boot_overlay != nullptr && boot_overlay->IsRunning();
}

bool Launcher::eventFilter(QObject* watched, QEvent* event) {
    if (watched == bp_search_input && event->type() == QEvent::KeyPress) {
        auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_Escape) {
            if (!bp_search_input->text().isEmpty()) {
                bp_search_input->clear();
            } else {
                CloseBigPictureSearch(false);
                emit BigPictureMenuDismissed();
            }
            return true;
        }
    }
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
    library_count = count;
    library->SetCount(count);
    QString title = game.data(GameListItemPath::TitleRole).toString();
    if (title.isEmpty()) {
        title = QFileInfo(game.data(GameListItemPath::FullPathRole).toString()).completeBaseName();
    }
    const u64 id = game.data(GameListItemPath::ProgramIdRole).toULongLong();
    if (game.isValid()) {
        hero->SetGame(title, Lichii::PlatformOf(game), playtime.GetPlayTime(id), id,
                      game.data(GameListItemPath::VersionRole).toString());
    } else {
        hero->SetEmpty(library_available, count == 0 && !games->IsPopulating());
    }

    if (!big_picture && !UISettings::values.show_library_banner.GetValue()) {
        if (art_id != 0 || art_key != 0 || !art.isNull() || tint.isValid() ||
            !fallback_art.isNull()) {
            art_id = 0;
            art_key = 0;
            selected_icon = {};
            RefreshArt();
        }
        return;
    }

    const QPixmap icon = game.data(GameListItemPath::HasIconRole).toBool()
                             ? game.data(Qt::DecorationRole).value<QPixmap>()
                             : QPixmap{};
    if (id != art_id || icon.cacheKey() != art_key) {
        art_id = id;
        art_key = icon.cacheKey();
        selected_icon = icon;
        HeroArt::Instance().Request(id, title);
        RefreshArt();
    }
}

void Launcher::RefreshArt() {
    const auto& hero_art = HeroArt::Instance();
    banner.Update(hero_art.Image(art_id), hero_art.IsPending(art_id), selected_icon);
}

void Launcher::ShowArt(const QImage& image, const QColor& color, const QPixmap& icon) {
    art = image;
    tint = color;
    fallback_art = icon;
    ++scene;
    // A hidden launcher renders when it paints again, with the hero laid out.
    if (!backdrop.isNull() && isVisible()) {
        RequestBackdrop();
    }
}

QRect Launcher::HeroArea() const {
    return hero->isVisibleTo(this) ? hero->geometry() : QRect{};
}

Launcher::BackdropScene Launcher::Scene(QSize pixels, qreal ratio) const {
    const bool show_banner = big_picture || UISettings::values.show_library_banner.GetValue();
    BackdropScene out{
        .pixels = pixels,
        .ratio = ratio,
        .art = show_banner ? art : QImage{},
        .tint = show_banner ? tint : QColor{},
        .hero = HeroArea(),
        .full_bleed = big_picture,
        .light = IsLight(),
        .window = Color::Window(),
        .window_bottom = Color::WindowBottom(),
        .scrim = Color::Scrim(),
    };
    const qreal width = pixels.width() / ratio;
    if (show_banner && !out.hero.isNull() && art.isNull() && !fallback_art.isNull() &&
        width >= 720) {
        const qreal side = std::min(out.hero.height() * 0.76, width * 0.27);
        out.icon = fallback_art.toImage();
        out.icon_target =
            QRectF(width * 0.94 - side, out.hero.y() + (out.hero.height() - side) / 2, side, side);
    }
    return out;
}

void Launcher::RequestBackdrop() {
    if (rendering) {
        // The render in flight asks for the newest scene and size when it lands.
        return;
    }
    rendering = true;
    const qreal ratio = devicePixelRatioF();
    const QSize pixels(qCeil(width() * ratio), qCeil(height() * ratio));
    BackdropScene next = Scene(pixels, ratio);
    auto* watcher = new QFutureWatcher<QImage>(this);
    connect(watcher, &QFutureWatcherBase::finished, this,
            [this, watcher, rendered = scene, ratio, area = next.hero] {
                watcher->deleteLater();
                rendering = false;
                QImage image = watcher->result();
                if (image.isNull()) {
                    return;
                }
                if (rendered < backdrop_scene) {
                    update();
                    return;
                }
                if (rendered != backdrop_scene) {
                    if (fade.state() == QAbstractAnimation::Running &&
                        previous_backdrop.size() == backdrop.size()) {
                        // Fade on from what is on screen, not from the end of the last fade.
                        QPainter painter(&previous_backdrop);
                        painter.setOpacity(fade.currentValue().toReal());
                        painter.drawImage(0, 0, backdrop);
                    } else {
                        previous_backdrop = backdrop;
                    }
                    fade.stop();
                    fade.start();
                }
                backdrop = std::move(image);
                backdrop_scene = rendered;
                backdrop_ratio = ratio;
                backdrop_hero = area;
                update();
            });
    watcher->setFuture(QtConcurrent::run(
        &backdrop_pool, [scene = std::move(next)] { return RenderBackdrop(scene); }));
}

QImage Launcher::RenderBackdrop(const BackdropScene& scene) {
    QImage composite(scene.pixels, QImage::Format_RGBX64);
    if (composite.isNull()) {
        return {};
    }
    composite.setDevicePixelRatio(scene.ratio);
    composite.fill(scene.window);
    QPainter painter(&composite);
    const QRectF surface(QPointF{}, composite.deviceIndependentSize());
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    const qreal left = surface.width() * 0.14;
    const qreal art_height =
        scene.full_bleed
            ? surface.height()
            : std::min(surface.height(),
                       (scene.hero.isNull() ? 0.0 : scene.hero.bottom() + 1.0) +
                           surface.height() * 0.32);
    const QRectF bounds(left, 0, surface.width() - left, art_height);
    if (!scene.art.isNull()) {
        painter.setOpacity(scene.light ? 0.45 : 0.9);
        HeroArt::Paint(painter, bounds, scene.art, scene.window);
        painter.setOpacity(1.0);
    } else if (scene.tint.isValid()) {
        painter.setOpacity(scene.light ? 0.23 : 1.0);
        painter.fillRect(bounds, scene.tint);
        painter.setOpacity(1.0);
    }
    const QRectF edge(bounds.topLeft(), QSizeF(surface.width() * 0.25, bounds.height()));
    QLinearGradient edge_fade(edge.topLeft(), edge.topRight());
    auto clear = scene.window;
    clear.setAlpha(0);
    edge_fade.setColorAt(0, scene.window);
    edge_fade.setColorAt(1, clear);
    painter.fillRect(edge, edge_fade);

    const auto scrim = [&scene](int opacity) {
        QColor shade = scene.scrim;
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
                       {1.0, scene.window_bottom}});
    painter.fillRect(surface, vertical);
    if (!scene.icon.isNull()) {
        painter.setOpacity(scene.light ? 0.76 : 0.88);
        ArtworkImage::PaintIcon(painter, scene.icon_target, scene.icon, Radius::Tile);
    }
    painter.end();
    return Dither(composite);
}

void Launcher::changeEvent(QEvent* event) {
    if (event->type() == QEvent::StyleChange) {
        fade.stop();
        backdrop_scene = ++scene;
        backdrop = {};
        previous_backdrop = {};
        setAttribute(Qt::WA_OpaquePaintEvent);
        update();
    }
    QWidget::changeEvent(event);
}

bool Launcher::event(QEvent* event) {
    const bool result = QWidget::event(event);
    if (event->type() == QEvent::Polish) {
        // The style sheet's transparent background clears this, but the backdrop covers every
        // pixel, so nothing behind the launcher needs painting.
        setAttribute(Qt::WA_OpaquePaintEvent);
    }
    return result;
}

void Launcher::resizeEvent(QResizeEvent* event) {
    if (big_picture) {
        UpdateFormFactor();
    } else {
        LayoutHero();
    }
    LayoutBigPictureOverlays();
    if (boot_overlay != nullptr && boot_overlay->isVisible()) {
        boot_overlay->setGeometry(rect());
        if (top != nullptr && top->isVisible()) {
            SyncBootDock();
        }
    }
    QWidget::resizeEvent(event);
}

// A dragged banner keeps its height up to two fifths of the launcher, so the library keeps room.
int Launcher::BannerLimit() const {
    return std::clamp(height() * 2 / 5, Hero::MinimumHeight, Hero::MaximumHeight);
}

void Launcher::SetBannerHeight(int height) {
    UISettings::values.banner_height =
        height == 0 ? u16{0}
                    : static_cast<u16>(std::clamp(height, Hero::MinimumHeight, BannerLimit()));
    LayoutHero();
}

void Launcher::UpdateBannerVisibility() {
    LayoutHero();
    fade.stop();
    backdrop = {};
    previous_backdrop = {};
    UpdateSelection(games->SelectedGame(), library_count);
    backdrop_scene = ++scene;
    update();
}

void Launcher::LayoutHero() {
    if (big_picture) {
        hero->setVisible(!library_available || games->IsCarouselMode());
        hero->setMinimumHeight(0);
        if (!library_available || !games->IsCarouselMode() ||
            form_factor != BigPictureFormFactor::Phone) {
            // Carousel mode lets Hero absorb all spare vertical height above the bottom-anchored info.
            hero->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Ignored);
            hero->setMaximumHeight(QWIDGETSIZE_MAX);
            return;
        }
        int target_h = 232;
        switch (form_factor) {
        case BigPictureFormFactor::Phone:
            target_h = std::clamp(height() * 30 / 100, 196, 232);
            break;
        case BigPictureFormFactor::Tablet:
            target_h = std::clamp(height() * 34 / 100, 190, 280);
            break;
        case BigPictureFormFactor::TV:
        case BigPictureFormFactor::Desktop:
            target_h = std::clamp(height() * 36 / 100, 240, 380);
            break;
        }
        hero->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
        hero->setFixedHeight(target_h);
        return;
    }
    hero->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Ignored);
    hero->setVisible(UISettings::values.show_library_banner.GetValue() && height() >= 560);
    const int chosen = UISettings::values.banner_height.GetValue();
    if (chosen != 0) {
        hero->setFixedHeight(std::clamp(chosen, Hero::MinimumHeight, BannerLimit()));
        return;
    }
    const int height_budget = 186 + (height() - 800) * 45 / 100;
    hero->setMinimumHeight(0);
    hero->setMaximumHeight(std::clamp(std::min(width() / 4, height_budget), 180, 260));
}

void Launcher::paintEvent(QPaintEvent*) {
    const qreal ratio = devicePixelRatioF();
    const QSize pixels(qCeil(width() * ratio), qCeil(height() * ratio));
    if (backdrop.isNull()) {
        backdrop = RenderBackdrop(Scene(pixels, ratio));
        backdrop_scene = scene;
        backdrop_ratio = ratio;
        backdrop_hero = HeroArea();
    } else if (backdrop_scene != scene || backdrop.size() != pixels || backdrop_ratio != ratio ||
               backdrop_hero != HeroArea()) {
        // Until the new one lands, a resize stretches the old backdrop.
        RequestBackdrop();
    }
    QPainter painter(this);
    // Paint in device pixels, so a fractional scale copies the backdrop instead of resampling it.
    painter.setTransform(QTransform::fromScale(1 / ratio, 1 / ratio));
    const auto draw = [&](const QImage& image) {
        if (image.size() == pixels) {
            painter.drawImage(0, 0, image);
        } else {
            painter.drawImage(QRect(QPoint{}, pixels), image);
        }
    };
    if (fade.state() == QAbstractAnimation::Running && !previous_backdrop.isNull()) {
        draw(previous_backdrop);
        painter.setOpacity(fade.currentValue().toReal());
    } else {
        previous_backdrop = {};
    }
    draw(backdrop);
    if (big_picture && library_available && !games->IsCarouselMode()) {
        painter.setOpacity(1);
        painter.fillRect(QRect(QPoint{}, pixels), QColor(11, 12, 16, 209));
    }
}

} // namespace Spotlight
