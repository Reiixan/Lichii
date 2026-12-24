// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/vulkan_common/push_descriptor_policy.h"

TEST_CASE("Push descriptor policy disables Mesa ANV and affected Qualcomm driver",
          "[video_core][vulkan]") {
    using Vulkan::ShouldDisablePushDescriptors;

    // Mesa ANV (issue #3618): disabled regardless of driver version.
    CHECK(ShouldDisablePushDescriptors(VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, 0));
    CHECK(ShouldDisablePushDescriptors(VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA,
                                       VK_MAKE_VERSION(26, 3, 2)));
    CHECK(ShouldDisablePushDescriptors(VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA,
                                       VK_MAKE_VERSION(27, 0, 0)));

    // Intel proprietary Windows driver: remains enabled.
    CHECK_FALSE(ShouldDisablePushDescriptors(VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, 0));
    CHECK_FALSE(ShouldDisablePushDescriptors(VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS,
                                             VK_MAKE_VERSION(32, 0, 101)));

    // Qualcomm proprietary 512.676.53 (issue #3638): disabled.
    CHECK(ShouldDisablePushDescriptors(VK_DRIVER_ID_QUALCOMM_PROPRIETARY,
                                       VK_MAKE_VERSION(512, 676, 53)));

    // Other Qualcomm proprietary driver versions: remain enabled.
    CHECK_FALSE(ShouldDisablePushDescriptors(VK_DRIVER_ID_QUALCOMM_PROPRIETARY,
                                             VK_MAKE_VERSION(512, 676, 52)));
    CHECK_FALSE(ShouldDisablePushDescriptors(VK_DRIVER_ID_QUALCOMM_PROPRIETARY,
                                             VK_MAKE_VERSION(512, 676, 54)));
    CHECK_FALSE(ShouldDisablePushDescriptors(VK_DRIVER_ID_QUALCOMM_PROPRIETARY,
                                             VK_MAKE_VERSION(512, 672, 0)));
    CHECK_FALSE(ShouldDisablePushDescriptors(VK_DRIVER_ID_QUALCOMM_PROPRIETARY, 0));

    // NVIDIA, AMD proprietary, and Mesa RADV: remain enabled.
    CHECK_FALSE(ShouldDisablePushDescriptors(VK_DRIVER_ID_NVIDIA_PROPRIETARY,
                                             VK_MAKE_VERSION(560, 0, 0)));
    CHECK_FALSE(ShouldDisablePushDescriptors(VK_DRIVER_ID_AMD_PROPRIETARY,
                                             VK_MAKE_VERSION(2, 0, 300)));
    CHECK_FALSE(ShouldDisablePushDescriptors(VK_DRIVER_ID_MESA_RADV,
                                             VK_MAKE_VERSION(26, 3, 2)));
}

TEST_CASE("Precache warm variant invalidates when push descriptor or descriptor buffer state changes",
          "[video_core][vulkan]") {
    using Vulkan::ComputePrecacheWarmVariant;
    using Vulkan::PrecacheWarmVariantInput;
    using Vulkan::ShouldDisablePushDescriptors;

    const PrecacheWarmVariantInput base{
        .emission_stamp = 0x123456789ABCDEF0ULL,
        .resolution_active = true,
        .resolution_up_scale = 2,
        .resolution_down_shift = 0,
        .disable_shader_loop_safety_checks = false,
        .fix_bloom_effects = true,
        .renderer_debug = false,
        .persisted = true,
    };

    const auto variant = [&](bool push_descriptor, bool descriptor_buffer) {
        auto input = base;
        input.push_descriptor_supported = push_descriptor;
        input.descriptor_buffer_supported = descriptor_buffer;
        return ComputePrecacheWarmVariant(input);
    };

    const u64 none = variant(false, false);
    const u64 push_only = variant(true, false);
    const u64 desc_buf_only = variant(false, true);
    const u64 both = variant(true, true);

    CHECK(variant(true, false) == push_only);
    CHECK(none != push_only);
    CHECK(none != desc_buf_only);
    CHECK(none != both);
    CHECK(push_only != desc_buf_only);
    CHECK(push_only != both);
    CHECK(desc_buf_only != both);

    // Simulating Mesa ANV upgrading from push_descriptor=true to ShouldDisablePushDescriptors:
    const bool anv_effective_push =
        !ShouldDisablePushDescriptors(VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA,
                                      VK_MAKE_VERSION(26, 3, 2));
    CHECK_FALSE(anv_effective_push);
    CHECK(variant(anv_effective_push, false) != variant(true, false));
}
