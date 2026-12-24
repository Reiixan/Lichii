// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/disabled_color_aliases.h"
#include "video_core/texture_cache/render_targets.h"

namespace {
using Regs = Tegra::Engines::Maxwell3D::Regs;

TEST_CASE("Disabled color aliases preserve the writer's output location", "[video_core]") {
    Regs regs{};
    regs.rt_control.target1.Assign(1);
    regs.rt_control.target2.Assign(2);
    regs.rt_control.target3.Assign(3);
    regs.rt_control.target4.Assign(4);
    regs.rt_control.target5.Assign(5);
    regs.rt_control.count.Assign(6);
    for (size_t i = 0; i < 6; ++i) {
        regs.rt[i].address_low = 0x1000 * (i + 1);
        regs.rt[i].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
        regs.color_mask[i].R.Assign(1);
    }
    regs.rt[2] = regs.rt[1];
    regs.rt[4] = regs.rt[3];
    regs.color_mask[2].raw = regs.color_mask[4].raw = 0;
    REQUIRE(Vulkan::DisabledColorAliases(regs) == 0x14);
    regs.rt_control.target2.Assign(1);
    REQUIRE(Vulkan::DisabledColorAliases(regs) == 0);
    regs.rt_control.target2.Assign(2);
    regs.color_mask[1].raw = 0;
    regs.color_mask[2].A.Assign(1);
    REQUIRE(Vulkan::DisabledColorAliases(regs) == 0x12);
    regs.color_mask[1].G.Assign(1);
    REQUIRE(Vulkan::DisabledColorAliases(regs) == 0x10);
    regs.color_mask_common = 1;
    REQUIRE(Vulkan::DisabledColorAliases(regs) == 0);
    regs.color_mask[0].raw = 0;
    REQUIRE(Vulkan::DisabledColorAliases(regs) == 0x14);
}

TEST_CASE("Only exact bound duplicate surfaces are removed", "[video_core]") {
    Regs regs{};
    regs.rt_control.target1.Assign(1);
    regs.rt_control.target2.Assign(2);
    regs.rt_control.count.Assign(3);
    auto& surface = regs.rt[0];
    surface.address_high = 1;
    surface.width = 128;
    surface.height = 64;
    surface.depth.Assign(3);
    surface.format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
    regs.rt[1] = regs.rt[2] = surface;
    regs.color_mask[2].B.Assign(1);
    REQUIRE(Vulkan::DisabledColorAliases(regs) == 3);
    regs.rt[2].base_layer = 1;
    REQUIRE(Vulkan::DisabledColorAliases(regs) == 2);
    auto& other = regs.rt[1];
    SECTION("different mip origin") { other.address_low = 0x8000; }
    SECTION("different width") { other.width /= 2; }
    SECTION("different height") { other.height /= 2; }
    SECTION("different layer count") { other.depth.Assign(1); }
    SECTION("different layout") { other.tile_mode.block_height.Assign(2); }
    SECTION("different pitch") { other.array_pitch = 128; }
    SECTION("different format") { other.format = Tegra::RenderTargetFormat::A8B8G8R8_SRGB; }
    SECTION("unbound") { other.address_high = 0; }
    SECTION("disabled target") { other.format = Tegra::RenderTargetFormat::NONE; }
    SECTION("beyond count") { regs.rt_control.count.Assign(1); }
    REQUIRE(Vulkan::DisabledColorAliases(regs) == 0);
}

TEST_CASE("Fast-delta pipeline keeps require unchanged effective color formats", "[video_core]") {
    Regs regs{};
    regs.rt_control.count.Assign(2);
    regs.rt_control.target1.Assign(1);
    regs.rt[0].address_low = 0x1000;
    regs.rt[0].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
    regs.rt[1] = regs.rt[0];

    SECTION("only the write mask changes the retained slot") {
        const auto cached = Vulkan::DrawColorFormats(regs);
        REQUIRE(Vulkan::CanKeepDrawColorFormats(regs, cached));
        regs.color_mask[1].R.Assign(1);
        CHECK_FALSE(Vulkan::CanKeepDrawColorFormats(regs, cached));
        const auto refreshed = Vulkan::DrawColorFormats(regs);
        CHECK(refreshed[0] == static_cast<u8>(Tegra::RenderTargetFormat::NONE));
        CHECK(refreshed[1] == static_cast<u8>(regs.rt[1].format));
        CHECK(Vulkan::CanKeepDrawColorFormats(regs, refreshed));
        regs.color_mask[1].G.Assign(1);
        CHECK(Vulkan::CanKeepDrawColorFormats(regs, refreshed));
    }
    SECTION("only the address makes distinct surfaces aliases") {
        regs.rt[1].address_low = 0x2000;
        const auto cached = Vulkan::DrawColorFormats(regs);
        REQUIRE(Vulkan::CanKeepDrawColorFormats(regs, cached));
        regs.rt[1].address_low = 0x3000;
        CHECK(Vulkan::CanKeepDrawColorFormats(regs, cached));
        regs.rt[1].address_low = regs.rt[0].address_low;
        CHECK_FALSE(Vulkan::CanKeepDrawColorFormats(regs, cached));
        const auto refreshed = Vulkan::DrawColorFormats(regs);
        CHECK(refreshed[0] == static_cast<u8>(regs.rt[0].format));
        CHECK(refreshed[1] == static_cast<u8>(Tegra::RenderTargetFormat::NONE));
        CHECK(Vulkan::CanKeepDrawColorFormats(regs, refreshed));
        regs.rt[1].address_low = 0x2000;
        CHECK_FALSE(Vulkan::CanKeepDrawColorFormats(regs, refreshed));
    }
}

TEST_CASE("A color clear keeps its slot and extent without the draw's other attachments",
          "[video_core]") {
    VideoCommon::RenderTargets draw{};
    draw.size = {1664, 936};
    draw.is_rescaled = true;
    draw.color_buffer_ids[0] = VideoCommon::ImageViewId{12};
    draw.color_buffer_ids[3] = VideoCommon::ImageViewId{17};
    draw.depth_buffer_id = VideoCommon::ImageViewId{38};
    const auto original = draw;
    auto expected = draw;
    expected.color_buffer_ids[0] = {};
    expected.depth_buffer_id = {};
    REQUIRE(draw.ForColorClear(3) == expected);
    REQUIRE(draw == original);
}

TEST_CASE("Draw framebuffer selection does not change the clear target", "[video_core]") {
    VideoCommon::RenderTargets guest{};
    guest.color_buffer_ids[1] = guest.color_buffer_ids[2] = VideoCommon::ImageViewId{17};
    guest.color_buffer_ids[5] = VideoCommon::ImageViewId{28};
    guest.depth_buffer_id = VideoCommon::ImageViewId{38};
    const auto draw = guest.WithColorSlots(0xfb);
    auto expected = guest;
    expected.color_buffer_ids[2] = {};
    REQUIRE(draw == expected);
    REQUIRE(guest.WithColorSlots(0xff) == guest);
    REQUIRE(guest.color_buffer_ids[2] == VideoCommon::ImageViewId{17});
    const auto swapped = guest.WithColorSlots(0xfd);
    REQUIRE(swapped != draw);
    REQUIRE(swapped.color_buffer_ids[2] == guest.color_buffer_ids[1]);
    REQUIRE(guest.WithColorSlots(0xfb) == draw);
}
} // namespace
