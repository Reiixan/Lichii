// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>

#include "video_core/engines/maxwell_3d.h"

namespace Vulkan {

inline u8 DisabledColorAliases(const Tegra::Engines::Maxwell3D::Regs& regs) {
    const size_t count = std::min<size_t>(regs.rt_control.count, regs.rt.size());
    u8 disabled{};
    for (size_t i = 0; i < count; ++i) {
        const auto& mask = regs.color_mask[regs.color_mask_common ? 0 : i];
        if (!mask.R && !mask.G && !mask.B && !mask.A) {
            disabled |= 1U << i;
        }
    }
    if (!disabled || count < 2) {
        return 0;
    }
    // The Vulkan backend binds RTs positionally. Don't infer the writer for a remapped MRT.
    for (size_t i = 0; i < count; ++i) {
        if (regs.rt_control.Map(i) != i) {
            return 0;
        }
    }
    u8 unused{};
    for (size_t i = 0; i < count; ++i) {
        const auto& a = regs.rt[i];
        if (!(disabled & (1U << i)) || !a.Address() || a.format == Tegra::RenderTargetFormat::NONE) {
            continue;
        }
        for (size_t j = 0; j < count; ++j) {
            // Keep all writers, or the first slot if the entire group is disabled.
            if (j >= i && (disabled & (1U << j))) {
                continue;
            }
            const auto& b = regs.rt[j];
            // FindRenderTargetView derives the mip from the address, and the layer range
            // from the address and shape. Overlapping ranges alone are not duplicates.
            if (a.Address() == b.Address() && a.format == b.format && a.width == b.width &&
                a.height == b.height && a.depth == b.depth && a.volume == b.volume &&
                a.base_layer == b.base_layer && a.array_pitch == b.array_pitch &&
                std::bit_cast<u32>(a.tile_mode) == std::bit_cast<u32>(b.tile_mode)) {
                unused |= 1U << i;
                break;
            }
        }
    }
    return unused;
}

inline auto DrawColorFormats(const Tegra::Engines::Maxwell3D::Regs& regs) {
    std::array<u8, Tegra::Engines::Maxwell3D::Regs::NumRenderTargets> formats{};
    const u8 unused = DisabledColorAliases(regs);
    for (size_t i = 0; i < formats.size(); ++i) {
        const auto format = (unused & (1U << i)) ? Tegra::RenderTargetFormat::NONE : regs.rt[i].format;
        formats[i] = static_cast<u8>(format);
    }
    return formats;
}

inline bool CanKeepDrawColorFormats(
    const Tegra::Engines::Maxwell3D::Regs& regs,
    const std::array<u8, Tegra::Engines::Maxwell3D::Regs::NumRenderTargets>& cached) {
    return DrawColorFormats(regs) == cached;
}

} // namespace Vulkan
