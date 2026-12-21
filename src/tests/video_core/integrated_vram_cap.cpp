// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/vulkan_common/integrated_vram_cap.h"

namespace {

constexpr u64 GiB = u64{1} << 30;

} // namespace

TEST_CASE("Switch 1 titles keep the 4/6 GiB integrated GPU VRAM cap",
          "[video_core][integrated_vram_cap]") {
    using Vulkan::SelectIntegratedVramCap;

    CHECK(SelectIntegratedVramCap(false, false, 32 * GiB, true, 12 * GiB) == 4 * GiB);
    CHECK(SelectIntegratedVramCap(false, true, 32 * GiB, true, 12 * GiB) == 6 * GiB);
}

TEST_CASE("Switch 2 titles raise the integrated GPU VRAM cap only with sufficient RAM and budget",
          "[video_core][integrated_vram_cap]") {
    using Vulkan::SelectIntegratedVramCap;

    // 16 GiB hosts keep the conservative 4/6 GiB cap.
    CHECK(SelectIntegratedVramCap(true, false, 16 * GiB, true, 12 * GiB) == 4 * GiB);
    CHECK(SelectIntegratedVramCap(true, true, 16 * GiB, true, 12 * GiB) == 6 * GiB);
    CHECK(SelectIntegratedVramCap(true, false, 19 * GiB, false, 12 * GiB) == 4 * GiB);

    // >= 24 GiB installed (or >= 20 GiB managed) with >= 10 GiB available heap budget raises it.
    CHECK(SelectIntegratedVramCap(true, false, 24 * GiB, true, 10 * GiB) == 6 * GiB);
    CHECK(SelectIntegratedVramCap(true, true, 24 * GiB, true, 10 * GiB) == 8 * GiB);
    CHECK(SelectIntegratedVramCap(true, false, 20 * GiB, false, 12 * GiB) == 6 * GiB);
    CHECK(SelectIntegratedVramCap(true, true, 30 * GiB, false, 12 * GiB) == 8 * GiB);

    // Low available heap budget falls back to 4/6 GiB even on 32 GiB hosts.
    CHECK(SelectIntegratedVramCap(true, false, 32 * GiB, true, 10 * GiB - 1) == 4 * GiB);
    CHECK(SelectIntegratedVramCap(true, true, 32 * GiB, true, 8 * GiB) == 6 * GiB);
    CHECK(SelectIntegratedVramCap(true, false, 32 * GiB, true, -1) == 4 * GiB);
}
