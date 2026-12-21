// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"

namespace Vulkan {

// Integrated GPUs share system RAM. Switch 2 titles (12 GiB guest layout) regularly exceed 3.2 GiB
// of texture + buffer usage even at 1080p, which keeps the texture cache past expected_memory under
// the 4 GiB Switch 1 cap and triggers synchronous GC write-back finishes every frame. Raise the cap
// for Switch 2 titles on hosts with >= 24 GiB RAM (20 GiB managed to allow firmware/iGPU carveout)
// and enough Vulkan heap budget headroom.
[[nodiscard]] constexpr u64 SelectIntegratedVramCap(bool is_switch2, bool aggressive,
                                                    u64 host_ram_bytes, bool host_ram_installed,
                                                    s64 available_memory) {
    constexpr u64 GiB = u64{1} << 30;
    const u64 min_ram = host_ram_installed ? 24 * GiB : 20 * GiB;
    if (is_switch2 && host_ram_bytes >= min_ram && available_memory >= static_cast<s64>(10 * GiB)) {
        return aggressive ? 8 * GiB : 6 * GiB;
    }
    return aggressive ? 6 * GiB : 4 * GiB;
}

} // namespace Vulkan
