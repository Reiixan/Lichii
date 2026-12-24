// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>
#include "video_core/surface.h"

namespace VideoCommon::DlssContract {

inline constexpr u64 HogwartsProgramId = 0x04009570209F8000ULL;

enum class HogwartsUpscaler { Native, Fsr, Dlss, Standin };

// The guest network leaves a pixelated scene in Hogwarts even with Game DLSS enabled.
constexpr HogwartsUpscaler HogwartsPreference(bool nvidia_dlss, std::string_view mode) {
    if (mode == "standin") {
        return HogwartsUpscaler::Standin;
    }
    if (mode == "fsr") {
        return HogwartsUpscaler::Fsr;
    }
    if (mode.empty() || mode == "dlss") {
        return nvidia_dlss ? HogwartsUpscaler::Dlss : HogwartsUpscaler::Fsr;
    }
    return HogwartsUpscaler::Native;
}

// How much the temporal fallback weighs the current frame of moving pixels. Negative keeps the
// weight still pixels get: a high one follows motion in Hogwarts' output-motion pass, but leaves
// stair-steps on the moving edges of other games.
constexpr float TemporalMotionWeight(bool hogwarts_output_motion, std::optional<float> override) {
    return override.value_or(hogwarts_output_motion ? 0.65f : -1.0f);
}

constexpr bool ValidColorFormats(VideoCore::Surface::PixelFormat input,
                                  VideoCore::Surface::PixelFormat output, bool use_history) {
    using VideoCore::Surface::PixelFormat;
    return (input == PixelFormat::B10G11R11_FLOAT &&
            (output == input || output == PixelFormat::R16G16B16A16_FLOAT)) ||
           (!use_history && input == PixelFormat::A8B8G8R8_SRGB &&
            output == PixelFormat::R16G16B16A16_FLOAT);
}

// The 2x reconstruction pass uses inclusive bounds, a half-texel bias and motion
// in output pixels. The temporal blit samples the vector field in normalized UVs.
struct OutputMotion {
    std::array<float, 2> jitter;
    std::array<float, 2> scale;
};

inline std::optional<OutputMotion> DecodeOutputMotion(
    std::array<u32, 2> grid, std::array<u32, 2> last_input, std::array<u32, 2> last_output,
    std::array<u32, 2> output, std::array<float, 2> offset) {
    OutputMotion result{};
    for (size_t i = 0; i < 2; ++i) {
        if (output[i] < 4 || output[i] > 16384 || (output[i] & 1) ||
            last_output[i] != output[i] - 1 || last_input[i] != output[i] / 2 - 1 ||
            grid[i] != (output[i] + 31) / 32 || !(offset[i] >= -1.0f && offset[i] <= 0.0f)) {
            return std::nullopt;
        }
        result.jitter[i] = offset[i] + 0.5f;
        result.scale[i] = 1.0f / static_cast<float>(output[i]);
    }
    return result;
}

// Only the full-frame 2x pass has motion at display resolution and reversed D24.
constexpr bool CanReduceOutputMotion(std::array<u32, 2> render, std::array<u32, 2> motion,
                                     std::array<u32, 2> output) {
    return render[0] >= 2 && render[1] >= 2 && motion == output &&
           motion[0] == 2 * render[0] && motion[1] == 2 * render[1];
}

// The depth FSR 3.1 and DLSS read through a depth-aspect view: 32-bit float or 24-bit (Fast
// Fusion's race depth is 24-bit).
constexpr bool IsUpscalerDepthFormat(VideoCore::Surface::PixelFormat format) {
    using VideoCore::Surface::PixelFormat;
    return format == PixelFormat::D32_FLOAT || format == PixelFormat::D24_UNORM_S8_UINT ||
           format == PixelFormat::S8_UINT_D24_UNORM || format == PixelFormat::X8_D24_UNORM;
}

constexpr std::uint64_t FastFusionProgramId = 0x040041E0212AE000ULL;
constexpr std::array FastFusionCandidates{0xb8ed9b1cd5c24e6dULL, 0x7f0f03c0529ca569ULL,
                                          0x7a06618494a29bcdULL, 0xd4ae33b8c2daa40dULL};

constexpr bool IsFastFusionCandidate(std::uint64_t title, std::uint64_t shader) {
    if (title != FastFusionProgramId) {
        return false;
    }
    for (const auto candidate : FastFusionCandidates) {
        if (candidate == shader) {
            return true;
        }
    }
    return false;
}

constexpr bool FitsExtent(std::array<std::uint32_t, 2> requested,
                           std::array<std::uint32_t, 2> available) {
    return requested[0] <= available[0] && requested[1] <= available[1];
}

inline bool ValidGeometry(std::array<std::uint32_t, 2> render,
                          std::array<std::uint32_t, 2> output,
                          std::array<float, 2> jitter, std::array<float, 2> motion_scale) {
    return render[0] >= 2 && render[1] >= 2 && FitsExtent(render, output) &&
           std::isfinite(jitter[0]) && std::isfinite(jitter[1]) &&
           std::isfinite(motion_scale[0]) && std::isfinite(motion_scale[1]);
}

} // namespace VideoCommon::DlssContract
