// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <string_view>

#include "common/common_types.h"

namespace VideoCommon::LegendsZA {

constexpr u64 ProgramId = 0x0400F43008C44001ULL;
constexpr u64 PrepassKey = 0xe5efe04581720f15ULL;
constexpr u64 OutputKey = 0x8022a0df765cbcfbULL;
constexpr u64 EncoderHash = 0x437b35f930b89347ULL;
constexpr std::array<u32, 2> OutputSize{2560, 1440};

constexpr bool Matches(u64 title, u64 key) {
    return title == ProgramId && (key == PrepassKey || key == OutputKey);
}

constexpr bool UseTemporal(bool game_network, const char* override_mode) {
    return !game_network && (!override_mode || std::string_view{override_mode}.empty());
}

constexpr bool ValidRegion(u32 width, u32 height) {
    return width >= 960 && width <= OutputSize[0] && height >= 540 && height <= OutputSize[1] &&
           width * 9 <= height * 16 + 32 && height * 16 <= width * 9 + 32;
}

constexpr bool MatchesOutput(std::array<u32, 2> region, std::array<f32, 2> jitter,
                             std::array<u32, 2> last_pixel, std::array<u32, 2> output,
                             std::array<f32, 2> output_jitter_yx) {
    return region[0] == last_pixel[0] + 1 && region[1] == last_pixel[1] + 1 &&
           output == OutputSize && output_jitter_yx == std::array{jitter[1], jitter[0]};
}

constexpr std::array<f32, 2> MotionScale(u32 width, u32 height) {
    return {1.0f / static_cast<f32>(width), -1.0f / static_cast<f32>(height)};
}

} // namespace VideoCommon::LegendsZA
