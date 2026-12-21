// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

// Graphics pipeline libraries (VK_EXT_graphics_pipeline_library).
//
// A pipeline is linked from four parts: vertex input, pre-rasterization shaders, fragment shader
// and fragment output. The two shader parts are what the driver spends compile time on; they are
// built once per (SPIR-V, layout, render pass, baked state) and shared across every pipeline that
// uses them, while the cheap vertex input and fragment output libraries are linked in a fraction
// of a millisecond.
//
// Adapted from Lichii PR #1177 (PantACRO4life) onto Lichii's shared PipelineLayoutCache and
// fast-linked library builder.

enum class GplPart : u32 {
    PreRasterization = 0,
    Fragment = 1,
};

/// A cached shader library (its VkPipelineLayout lives in the shared PipelineLayoutCache).
struct GplLibrary {
    vk::Pipeline pipeline;
};

/// Bytes of a library key. Only whole scalar values are added, never structs with padding.
class GplKeyWriter {
public:
    template <typename T>
        requires std::is_arithmetic_v<T> || std::is_enum_v<T> || std::is_pointer_v<T>
    void Add(T value) {
        char bytes[sizeof(T)];
        std::memcpy(bytes, &value, sizeof(T));
        data.append(bytes, sizeof(T));
    }

    void Add(const u128& value) {
        Add(value[0]);
        Add(value[1]);
    }

    [[nodiscard]] const std::string& Data() const noexcept {
        return data;
    }

private:
    std::string data;
};

class GraphicsPipelineLibraryCache {
public:
    using Builder = std::function<GplLibrary()>;

    /// The library for `key`: built with `build` on this thread when nobody has built it yet,
    /// waited for when another thread is building it. Null when its build failed (a failed key
    /// is not retried). `name` (a shader hash) is only for the log.
    std::shared_ptr<const GplLibrary> GetOrCreate(GplPart part, const std::string& key,
                                                  const Builder& build, u64 name);

    void RecordLink(std::chrono::nanoseconds time);
    void RecordFallback();

    /// Logs the counters of the last 10 s, when there were any.
    void Report();

    /// Releases built libraries no pipeline holds any more (their pipelines were evicted), so
    /// their driver memory goes with them. A key that failed stays so it is not retried.
    /// Returns how many were released.
    size_t PruneUnused();

private:
    struct Entry {
        std::mutex mutex;
        std::condition_variable condition;
        bool done{};
        std::shared_ptr<const GplLibrary> library;
    };

    std::mutex mutex;
    std::unordered_map<std::string, std::shared_ptr<Entry>> entries;

    std::array<std::atomic<u32>, 2> built{};
    std::array<std::atomic<u32>, 2> failed{};
    std::array<std::atomic<u32>, 2> hits{};
    std::array<std::atomic<u32>, 2> waited{};
    std::array<std::atomic<u64>, 2> build_ns{};
    std::array<std::atomic<u64>, 2> build_max_ns{};
    std::atomic<u32> link_count{};
    std::atomic<u64> link_ns{};
    std::atomic<u64> link_max_ns{};
    std::atomic<u32> fallbacks{};
    std::atomic<u32> logged_builds{};
    std::atomic<size_t> total_libraries{};
    std::chrono::steady_clock::time_point window = std::chrono::steady_clock::now();
};

} // namespace Vulkan
