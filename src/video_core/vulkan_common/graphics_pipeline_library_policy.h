// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

/// Whether fast-linked graphics pipeline libraries (`VK_EXT_graphics_pipeline_library` with
/// cached `PRE_RASTERIZATION` and `FRAGMENT_SHADER` libraries) are enabled on this driver.
/// Restricted to drivers with reliable fast linking without link-time-optimization fringes
/// (NVIDIA proprietary, Mesa RADV, Intel ANV).
constexpr bool CanUseFastLinkedGraphicsPipelineLibrary(bool gpl_ext, bool pl_ext, bool feature,
                                                       bool fast_linking,
                                                       bool independent_interpolation,
                                                       VkDriverId driver_id) noexcept {
    if (!gpl_ext || !pl_ext || !feature || !fast_linking || !independent_interpolation) {
        return false;
    }
    return driver_id == VK_DRIVER_ID_NVIDIA_PROPRIETARY ||
           driver_id == VK_DRIVER_ID_MESA_RADV ||
           driver_id == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA;
}

} // namespace Vulkan
