// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cmath>
#include <optional>
#include <string_view>
#include "common/common_types.h"

namespace VideoCommon::ScarletUpscale {

constexpr u64 ProgramId = 0x0400A3D008C5C000ULL;
constexpr u64 OutputKey = 0xdc534c4a6aef2e2cULL;
constexpr u32 JitterOffset = 0x178;
constexpr u32 LastColumnOffset = 0x1d0;
constexpr u32 LastRowOffset = 0x1d4;
constexpr u32 OutputWidthOffset = 0x200;
constexpr u32 OutputHeightOffset = 0x204;
constexpr u32 ColorOffset = 0x22c;
constexpr u32 MotionOffset = 0x238;
constexpr u32 DepthOffset = 0x23c;
constexpr u32 OutputOffset = 0x25c;
constexpr std::array<u32, 2> RenderSize{1920, 1080};
constexpr std::array<u32, 2> OutputSize{2560, 1440};
constexpr std::array MotionScale{1.0f / RenderSize[0], -1.0f / RenderSize[1]};

constexpr bool Matches(u64 title, u64 key) {
    return title == ProgramId && key == OutputKey;
}

constexpr bool Enabled(bool game_network, const char* override_mode) {
    if (game_network) {
        return false;
    }
    if (!override_mode || *override_mode == '\0') {
        return true;
    }
    const std::string_view mode{override_mode};
    return mode == "dlss" || mode == "fsr";
}

inline std::optional<std::array<f32, 2>> DecodeJitter(u32 last_column, u32 last_row,
                                                      u32 width, u32 height, f32 x, f32 y) {
    if (last_column != RenderSize[0] - 1 || last_row != RenderSize[1] - 1 ||
        width != OutputSize[0] || height != OutputSize[1] ||
        !(x >= -1.0f && x <= 0.0f && y >= -1.0f && y <= 0.0f)) {
        return std::nullopt;
    }
    return std::array{x + 0.5f, y + 0.5f};
}

} // namespace VideoCommon::ScarletUpscale
