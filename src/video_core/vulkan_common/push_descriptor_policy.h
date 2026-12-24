// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>

#include "common/cityhash.h"
#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

/// Whether `VK_KHR_push_descriptor` should be disabled on this driver.
/// - Qualcomm proprietary 512.676.53 corrupts freed heap storage in
///   `vkCmdPushDescriptorSetWithTemplate` (#3638).
/// - Mesa ANV suffers a large performance loss when push descriptors are used (#3618).
constexpr bool ShouldDisablePushDescriptors(VkDriverId driver_id, u32 driver_version) noexcept {
    if (driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY &&
        driver_version == VK_MAKE_VERSION(512, 676, 53)) {
        return true;
    }
    if (driver_id == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA) {
        return true;
    }
    return false;
}

struct PrecacheWarmVariantInput {
    u64 emission_stamp{};
    bool resolution_active{};
    u32 resolution_up_scale{};
    u32 resolution_down_shift{};
    bool disable_shader_loop_safety_checks{};
    bool fix_bloom_effects{};
    bool renderer_debug{};
    bool persisted{};
    bool push_descriptor_supported{};
    bool descriptor_buffer_supported{};
};

/// Computes the shader precache `.warm` marker variant hash, incorporating effective
/// `VK_KHR_push_descriptor` and `VK_EXT_descriptor_buffer` support so driver policy changes
/// invalidate stale `"already done"` markers when compute pipeline descriptor layouts change.
[[nodiscard]] inline u64 ComputePrecacheWarmVariant(
    const PrecacheWarmVariantInput& input) noexcept {
    const std::array<u64, 10> inputs{
        input.emission_stamp,
        input.resolution_active ? 1ULL : 0ULL,
        input.resolution_up_scale,
        input.resolution_down_shift,
        input.disable_shader_loop_safety_checks ? 1ULL : 0ULL,
        input.fix_bloom_effects ? 1ULL : 0ULL,
        input.renderer_debug ? 1ULL : 0ULL,
        input.persisted ? 1ULL : 0ULL,
        input.push_descriptor_supported ? 1ULL : 0ULL,
        input.descriptor_buffer_supported ? 1ULL : 0ULL,
    };
    return Common::CityHash64(reinterpret_cast<const char*>(inputs.data()), sizeof(inputs));
}

} // namespace Vulkan
