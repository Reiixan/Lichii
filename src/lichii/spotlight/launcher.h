// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <vector>

#include <QImage>
#include <QPersistentModelIndex>
#include <QPixmap>
#include <QThreadPool>
#include <QVariantAnimation>
#include <QWidget>

#include "lichii/game/common.h"
#include "lichii/spotlight/banner_switch.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/big_picture_boot.h"

class QAction;
class GameList;
class GameListPlaceholder;
class QLineEdit;
class QMainWindow;
class QMenu;
class QModelIndex;
class QHBoxLayout;
class QStackedLayout;
class QVBoxLayout;

namespace PlayTime {
class PlayTimeManager;
}

namespace Spotlight {

class BigPictureCueBar;
class BigPictureMenuOverlay;
class CircleButton;
class Hero;
class LibraryHeader;
class RunningTitleBar;
class TopBar;

struct LauncherActions {
    QAction* load_file;
    QAction* load_folder;
    QAction* install;
    QAction* settings;
    QAction* search;
    QAction* grid;
    QAction* list;
    QMenu* artwork_size;
    QMenu* tools;
    QMenu* multiplayer;
    QMenu* help;
    QAction* big_picture = nullptr;
};

class Launcher final : public QWidget {
    Q_OBJECT

public:
    Launcher(QMainWindow* window, GameList* games, GameListPlaceholder* placeholder,
             RunningTitleBar* running_title, const PlayTime::PlayTimeManager& playtime,
             LauncherActions actions, QWidget* parent);
    ~Launcher() override;

    void SetLibraryAvailable(bool available);
    void SetInlineEmulation(bool running);
    void SetInlineFullscreen(bool fullscreen);
    void UpdateBannerVisibility();

    void SetBigPictureMode(bool enabled);
    void UpdateLibraryLayout();
    [[nodiscard]] bool IsBigPictureMode() const {
        return big_picture;
    }
    [[nodiscard]] BigPictureFormFactor FormFactor() const {
        return form_factor;
    }
    [[nodiscard]] BigPictureCueBar* CueBar() const {
        return cue_bar;
    }
    void SetPlatform(Lichii::LibraryPlatform platform);
    void CyclePlatform(int delta);
    void ToggleBigPictureMenu();
    void ShowBigPictureMenu(bool show);
    [[nodiscard]] bool IsBigPictureMenuOpen() const;
    void OpenBigPictureSearch();
    void CloseBigPictureSearch(bool clear_filter = false);
    [[nodiscard]] bool IsBigPictureSearchOpen() const;
    void PlayBigPictureBoot();
    bool SkipBigPictureBoot();
    [[nodiscard]] bool IsBigPictureBootRunning() const;

signals:
    void RescanRequested();
    void BigPictureBootFinished();
    void BigPictureMenuDismissed();
    void ExitBigPictureRequested();
    void FormFactorChanged(Spotlight::BigPictureFormFactor factor);

protected:
    void changeEvent(QEvent* event) override;
    bool event(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

private:
    void UpdateChrome();
    void UpdateFormFactor();
    void LayoutBigPictureOverlays();
    void SyncBootDock();
    BigPictureBootOverlay::Landing BootLanding();
    void LayoutHero();
    int BannerLimit() const;
    void SetBannerHeight(int height);
    void UpdateSelection(const QModelIndex& game, int count);
    void RefreshArt();
    void ShowArt(const QImage& image, const QColor& color, const QPixmap& icon);
    struct BackdropScene;
    QRect HeroArea() const;
    BackdropScene Scene(QSize pixels, qreal ratio) const;
    static QImage RenderBackdrop(const BackdropScene& scene);
    void RequestBackdrop();

    QMainWindow* owner;
    GameList* games;
    RunningTitleBar* running_title;
    const PlayTime::PlayTimeManager& playtime;
    TopBar* top = nullptr;
    Hero* hero;
    QVBoxLayout* root_column = nullptr;
    LibraryHeader* library;
    QWidget* library_container = nullptr;
    QStackedLayout* library_stack;
    QVBoxLayout* library_body = nullptr;
    QWidget* nextendo_bar = nullptr;
    QWidget* bp_footer = nullptr;
    QHBoxLayout* bp_footer_row = nullptr;
    BigPictureCueBar* cue_bar = nullptr;
    BigPictureBootOverlay* boot_overlay = nullptr;
    std::vector<QPersistentModelIndex> boot_games;
    BigPictureMenuOverlay* bp_menu = nullptr;
    CircleButton* bp_menu_trigger = nullptr;
    QWidget* bp_search_pill = nullptr;
    QLineEdit* bp_search_input = nullptr;
    QWidget* edges = nullptr;
    QAction* pin_menu;
    QAction* bp_exit_separator = nullptr;
    QAction* bp_exit_action = nullptr;
    bool library_available = false;
    int library_count = 0;
    bool showing_game = false;
    bool inline_emulation = false;
    bool inline_fullscreen = false;
    bool big_picture = false;
    BigPictureFormFactor form_factor = BigPictureFormFactor::Desktop;
    qreal tv_scale = 1.0;
    bool alt_pressed = false;
    bool temporary_menu = false;

    QImage art;
    QPixmap fallback_art;
    QPixmap selected_icon;
    QColor tint;
    // Rendered off the GUI thread in device pixels; scene counts art, tint and theme changes.
    QImage backdrop;
    QImage previous_backdrop;
    qreal backdrop_ratio = 0;
    QRect backdrop_hero;
    u64 scene = 0;
    u64 backdrop_scene = 0;
    bool rendering = false;
    QThreadPool backdrop_pool;
    u64 art_id = 0;
    qint64 art_key = 0;
    QVariantAnimation fade;
    BannerSwitch banner;
};

} // namespace Spotlight
