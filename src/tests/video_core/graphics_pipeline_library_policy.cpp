// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <latch>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_pipeline_library.h"
#include "video_core/vulkan_common/graphics_pipeline_library_policy.h"

TEST_CASE("Fast-linked graphics pipeline libraries require supported drivers and features",
          "[video_core][gpl]") {
    using Vulkan::CanUseFastLinkedGraphicsPipelineLibrary;

    CHECK(CanUseFastLinkedGraphicsPipelineLibrary(true, true, true, true, true,
                                                  VK_DRIVER_ID_NVIDIA_PROPRIETARY));
    CHECK(CanUseFastLinkedGraphicsPipelineLibrary(true, true, true, true, true,
                                                  VK_DRIVER_ID_MESA_RADV));
    CHECK(CanUseFastLinkedGraphicsPipelineLibrary(true, true, true, true, true,
                                                  VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA));
    CHECK_FALSE(CanUseFastLinkedGraphicsPipelineLibrary(true, true, true, true, true,
                                                        VK_DRIVER_ID_AMD_PROPRIETARY));
    CHECK_FALSE(CanUseFastLinkedGraphicsPipelineLibrary(false, true, true, true, true,
                                                        VK_DRIVER_ID_NVIDIA_PROPRIETARY));
    CHECK_FALSE(CanUseFastLinkedGraphicsPipelineLibrary(true, false, true, true, true,
                                                        VK_DRIVER_ID_NVIDIA_PROPRIETARY));
    CHECK_FALSE(CanUseFastLinkedGraphicsPipelineLibrary(true, true, false, true, true,
                                                        VK_DRIVER_ID_NVIDIA_PROPRIETARY));
    CHECK_FALSE(CanUseFastLinkedGraphicsPipelineLibrary(true, true, true, false, true,
                                                        VK_DRIVER_ID_NVIDIA_PROPRIETARY));
    CHECK_FALSE(CanUseFastLinkedGraphicsPipelineLibrary(true, true, true, true, false,
                                                        VK_DRIVER_ID_NVIDIA_PROPRIETARY));
}

TEST_CASE("GraphicsPipelineLibraryCache deduplicates concurrent builds and caches failures",
          "[video_core][gpl]") {
    Vulkan::GraphicsPipelineLibraryCache cache;
    std::atomic<int> calls{};
    std::latch entered{1};
    std::latch release{1};

    std::shared_ptr<const Vulkan::GplLibrary> first;
    std::shared_ptr<const Vulkan::GplLibrary> second;
    std::jthread t1([&] {
        first = cache.GetOrCreate(
            Vulkan::GplPart::Fragment, "missing-pipeline",
            [&] {
                calls.fetch_add(1, std::memory_order_relaxed);
                entered.count_down();
                release.wait();
                return Vulkan::GplLibrary{};
            },
            0x1234ULL);
    });
    entered.wait();
    std::jthread t2([&] {
        second = cache.GetOrCreate(
            Vulkan::GplPart::Fragment, "missing-pipeline",
            [&] {
                calls.fetch_add(1, std::memory_order_relaxed);
                return Vulkan::GplLibrary{};
            },
            0x1234ULL);
    });
    release.count_down();
    t1.join();
    t2.join();

    // Builder ran once, failed null library is cached and not retried, and PruneUnused keeps failed
    // entries so they are not retried.
    CHECK(calls.load() == 1);
    CHECK(first == nullptr);
    CHECK(second == nullptr);
    CHECK(cache.PruneUnused() == 0);
}
