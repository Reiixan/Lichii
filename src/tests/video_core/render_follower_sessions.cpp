// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <latch>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "tests/core/system_test_context.h"
#include "video_core/gpu_split.h"
#include "video_core/nx2.h"

TEST_CASE("Render follower read-ahead stamps start empty in the next game",
          "[video_core][gpu_split][render_follower]") {
    using VideoCommon::GpuSplit;
    auto& split = GpuSplit::Get();
    REQUIRE_FALSE(split.Active());
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    const bool ampere = Tegra::g_nx2_ampere.exchange(true);
    const auto backend = Settings::values.renderer_backend.GetValue();
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Vulkan);
    SCOPE_EXIT {
        split.Stop();
        split.ConfigureRenderFollower(false, false, false);
        Settings::values.renderer_backend.SetValue(backend);
        Tegra::g_nx2_ampere.store(ampere);
    };
    constexpr DAddr page = 0x40000;

    // First game: the back writes the page while GPURender has eight packets to play.
    split.ConfigureRenderFollower(true, true, true);
    split.MaybeStart(system);
    REQUIRE(split.Active());
    bool unlend = false;
    std::latch release{1};
    split.Run([&] {
        unlend = split.Posts(GpuSplit::PostedOp::IdleHook);
        split.PostOp(GpuSplit::PostedOp::IdleHook, [&] { release.wait(); });
        for (int i = 1; i < 8; ++i) {
            split.PostOp(GpuSplit::PostedOp::IdleHook, [] {});
        }
        split.StampWrite(page, sizeof(u32), GpuSplit::Writer::Word);
        release.count_down();
    });
    REQUIRE(unlend);
    split.Stop();

    // Next game: GPURender reads the page for its first packet. Nothing wrote it in this game.
    split.ConfigureRenderFollower(true, true, true);
    split.MaybeStart(system);
    REQUIRE(split.Active());
    split.CheckRenderRead(page, sizeof(u32));
    CHECK(split.RenderReadsAhead() == 0);
}
