// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/nextendo.h"
#include "common/nextendo_game_catalog.h"
#include "common/scope_exit.h"
#include "common/settings.h"

TEST_CASE("Nextendo online play stays disabled even when configured", "[common][nextendo]") {
    auto& config = Settings::values;
    const auto old_nextendo = config.nextendo_enabled.GetValue();
    const auto old_mode = config.current_speed_mode.GetValue();
    const auto old_clock = config.cpu_clock.GetValue();
    const auto old_sync = config.sync_core_speed.GetValue();
    const auto old_host_pacing = config.frame_pacing_mode.GetValue();
    const auto old_limit_global = config.use_speed_limit.UsingGlobal();
    const auto old_percent_global = config.speed_limit.UsingGlobal();
    config.use_speed_limit.SetGlobal(false);
    config.speed_limit.SetGlobal(false);
    const auto old_limit = config.use_speed_limit.GetValue();
    const auto old_percent = config.speed_limit.GetValue();
    SCOPE_EXIT {
        config.nextendo_enabled = old_nextendo;
        config.current_speed_mode = old_mode;
        config.cpu_clock.SetValue(old_clock);
        config.sync_core_speed.SetValue(old_sync);
        config.frame_pacing_mode.SetValue(old_host_pacing);
        config.use_speed_limit.SetValue(old_limit);
        config.speed_limit.SetValue(old_percent);
        config.use_speed_limit.SetGlobal(old_limit_global);
        config.speed_limit.SetGlobal(old_percent_global);
    };

    config.nextendo_enabled = true;
    config.current_speed_mode = Settings::SpeedMode::Standard;
    config.use_speed_limit.SetValue(false);
    config.speed_limit.SetValue(175);
    config.cpu_clock.SetValue(Settings::CpuClock::Overclock);
    config.sync_core_speed.SetValue(true);
    config.frame_pacing_mode.SetValue(Settings::FramePacingMode::Target_30);

    using Connection = Common::Nextendo::GameConnection;
    using Common::Nextendo::GameSpeedLocked;
    const auto start = Connection::Clock::now() - 2 * Connection::Grace;
    CHECK_FALSE(Common::Nextendo::OnlinePlayActive());
    {
        const Common::Nextendo::GameOnlinePlay online;
        Common::Nextendo::SetGameOnlineSupported(true);
        Connection server;
        Connection peer;

        CHECK_FALSE(Common::Nextendo::OnlinePlayActive());
        CHECK_FALSE(Common::Nextendo::GameOnlineEnabled());
        CHECK_FALSE(Common::Nextendo::GameOnlineSupported());
        server.Connect(start);
        peer.Datagram(true, true, start);
        CHECK_FALSE(GameSpeedLocked());
        CHECK_FALSE(GameSpeedLocked(start));
        CHECK_FALSE(Settings::OnlineSpeedLocked());
        CHECK_FALSE(Settings::SpeedLimitEnabled());
        CHECK(Settings::SpeedLimit() == 175);
        CHECK(Settings::GuestCpuClock() == Settings::CpuClock::Overclock);
        CHECK(Settings::SyncCoreSpeedEnabled());
        CHECK(Settings::HostFramePacingMode() == Settings::FramePacingMode::Target_30);
    }
    CHECK_FALSE(Common::Nextendo::OnlinePlayActive());
}

TEST_CASE("Max FPS caps the host presenter for Switch 1 games only", "[common]") {
    auto& config = Settings::values;
    const auto old_pacing = config.frame_pacing_mode.GetValue();
    const auto old_fps = config.fps_limit.GetValue();
    SCOPE_EXIT {
        config.frame_pacing_mode.SetValue(old_pacing);
        config.fps_limit.SetValue(old_fps);
    };

    config.frame_pacing_mode.SetValue(Settings::FramePacingMode::Target_Auto);
    config.fps_limit.SetValue(0);
    CHECK(Settings::HostFrameRateCap(false) == 0);
    CHECK(Settings::HostFrameRateCap(true) == 0);

    config.fps_limit.SetValue(45);
    CHECK(Settings::HostFrameRateCap(false) == 45);
    CHECK(Settings::HostFrameRateCap(true) == 0);

    config.frame_pacing_mode.SetValue(Settings::FramePacingMode::Target_90);
    CHECK(Settings::HostFrameRateCap(false) == 90);
    CHECK(Settings::HostFrameRateCap(true) == 90);
}

TEST_CASE("Unsupported games do not engage Nextendo speed or 60 FPS lock", "[common][nextendo]") {
    auto& config = Settings::values;
    const auto old_nextendo = config.nextendo_enabled.GetValue();
    const auto old_mode = config.current_speed_mode.GetValue();
    const auto old_clock = config.cpu_clock.GetValue();
    const auto old_sync = config.sync_core_speed.GetValue();
    const auto old_host_pacing = config.frame_pacing_mode.GetValue();
    const auto old_limit_global = config.use_speed_limit.UsingGlobal();
    const auto old_percent_global = config.speed_limit.UsingGlobal();
    config.use_speed_limit.SetGlobal(false);
    config.speed_limit.SetGlobal(false);
    const auto old_limit = config.use_speed_limit.GetValue();
    const auto old_percent = config.speed_limit.GetValue();
    SCOPE_EXIT {
        config.nextendo_enabled = old_nextendo;
        config.current_speed_mode = old_mode;
        config.cpu_clock.SetValue(old_clock);
        config.sync_core_speed.SetValue(old_sync);
        config.frame_pacing_mode.SetValue(old_host_pacing);
        config.use_speed_limit.SetValue(old_limit);
        config.speed_limit.SetValue(old_percent);
        config.use_speed_limit.SetGlobal(old_limit_global);
        config.speed_limit.SetGlobal(old_percent_global);
    };

    Common::Nextendo::GameCatalog catalog;
    catalog.titles[0x0100152000022000ULL] = {.enabled = true};
    catalog.titles[0x01006F8002326000ULL] = {.enabled = false};
    // Switch 2 titles: Mario Kart World & Ocarina of Time are supported; Kirby Air Riders is not.
    CHECK(Common::Nextendo::IsTitleSupported(catalog, 0x0400C3F00006E000ULL));
    CHECK(Common::Nextendo::IsTitleSupported(catalog, 0x0400486024DEC000ULL));
    CHECK_FALSE(Common::Nextendo::IsTitleSupported(catalog, 0x040077201BE50000ULL));
    // Switch 1 titles come from the signed game catalogue.
    CHECK(Common::Nextendo::IsTitleSupported(catalog, 0x0100152000022000ULL));
    CHECK_FALSE(Common::Nextendo::IsTitleSupported(catalog, 0x01006F8002326000ULL));
    CHECK_FALSE(Common::Nextendo::IsTitleSupported(catalog, 0x01007EF00011E000ULL));
    CHECK_FALSE(Common::Nextendo::IsTitleSupported(catalog, 0));

    config.nextendo_enabled = true;
    config.current_speed_mode = Settings::SpeedMode::Standard;
    config.use_speed_limit.SetValue(false);
    config.speed_limit.SetValue(175);
    config.cpu_clock.SetValue(Settings::CpuClock::Overclock);
    config.sync_core_speed.SetValue(true);
    config.frame_pacing_mode.SetValue(Settings::FramePacingMode::Target_120);

    const Common::Nextendo::GameOnlinePlay online;
    Common::Nextendo::SetGameOnlineSupported(false);
    CHECK_FALSE(Common::Nextendo::OnlinePlayActive());
    CHECK_FALSE(Common::Nextendo::GameOnlineSupported());
    CHECK(Settings::GuestCpuClock() == Settings::CpuClock::Overclock);
    CHECK(Settings::SyncCoreSpeedEnabled());

    Common::Nextendo::GameConnection server;
    server.Connect();
    CHECK_FALSE(Settings::OnlineSpeedLocked());
    CHECK_FALSE(Settings::SpeedLimitEnabled());
    CHECK(Settings::SpeedLimit() == 175);
    CHECK(Settings::HostFramePacingMode() == Settings::FramePacingMode::Target_120);

    Common::Nextendo::SetGameOnlineSupported(true);
    CHECK_FALSE(Common::Nextendo::GameOnlineSupported());
    CHECK_FALSE(Settings::OnlineSpeedLocked());
    CHECK(Settings::SpeedLimit() == 175);
    CHECK(Settings::HostFramePacingMode() == Settings::FramePacingMode::Target_120);
}
