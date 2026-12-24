// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <functional>
#include <utility>

#include <QImage>
#include <QPixmap>
#include <QTimer>

namespace Spotlight {

// What the hero shows when another game is selected. While its banner loads, the backdrop on screen
// stays for a moment and then gives way to the game's colour alone; its box art is only for a game
// that has no banner.
class BannerSwitch final {
public:
    static constexpr std::chrono::milliseconds Hold{300};

    // Gets the banner or null, the icon to take the colour from, and whether to show that icon.
    using Show = std::function<void(const QImage& banner, const QPixmap& icon, bool box_art)>;

    explicit BannerSwitch(Show show_) : show{std::move(show_)} {
        hold.setSingleShot(true);
        hold.setInterval(Hold);
        QObject::connect(&hold, &QTimer::timeout, &hold, [this] { show({}, icon, false); });
    }

    void Update(const QImage& banner, bool loading, const QPixmap& next_icon) {
        icon = next_icon;
        if (banner.isNull() && loading) {
            hold.start();
            return;
        }
        hold.stop();
        show(banner, icon, banner.isNull());
    }

private:
    Show show;
    QPixmap icon;
    QTimer hold;
};

} // namespace Spotlight
