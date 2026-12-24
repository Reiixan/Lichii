// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <span>

#include <numeric>
#include "video_core/texture_cache/types.h"

namespace VideoCommon {

/// Framebuffer properties used to lookup a framebuffer
struct RenderTargets {
    constexpr bool operator==(const RenderTargets&) const noexcept = default;

    [[nodiscard]] constexpr RenderTargets WithColorSlots(u8 slots) const noexcept {
        auto result = *this;
        for (size_t i = 0; i < color_buffer_ids.size(); ++i) {
            if (!(slots & (1U << i))) {
                result.color_buffer_ids[i] = {};
            }
        }
        return result;
    }

    [[nodiscard]] constexpr RenderTargets ForColorClear(u32 slot) const noexcept {
        auto result = WithColorSlots(static_cast<u8>(1u << slot));
        result.depth_buffer_id = {};
        return result;
    }

    constexpr bool Contains(std::span<const ImageViewId> elements) const noexcept {
        const auto contains = [elements](ImageViewId item) {
            return std::ranges::find(elements, item) != elements.end();
        };
        return std::ranges::any_of(color_buffer_ids, contains) || contains(depth_buffer_id);
    }

    std::array<ImageViewId, NUM_RT> color_buffer_ids{};
    ImageViewId depth_buffer_id{};
    std::array<u8, NUM_RT> draw_buffers{};
    Extent2D size{};
    bool is_rescaled{};
};

} // namespace VideoCommon

namespace std {

template <>
struct hash<VideoCommon::RenderTargets> {
    size_t operator()(const VideoCommon::RenderTargets& rt) const noexcept {
        using VideoCommon::ImageViewId;
        size_t value = std::hash<ImageViewId>{}(rt.depth_buffer_id);
        for (const ImageViewId color_buffer_id : rt.color_buffer_ids) {
            value ^= std::hash<ImageViewId>{}(color_buffer_id);
        }
        value ^= std::bit_cast<u64>(rt.draw_buffers);
        value ^= std::bit_cast<u64>(rt.size);
        return value;
    }
};

} // namespace std
