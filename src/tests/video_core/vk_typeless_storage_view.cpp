// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/texture_cache/image_view_info.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

TEST_CASE("A typeless storage view is made for each texture type it is bound as",
          "[video_core][vulkan][texture_cache]") {
    VideoCore::Tests::VulkanTestDevice test;
    auto& device = *test.device;
    Vulkan::MemoryAllocator allocator(device);
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler(device, tracker);
    Vulkan::StagingBufferPool staging(device, allocator, scheduler, nullptr, 8);
    Vulkan::DescriptorPool descriptors(device, scheduler);
    Vulkan::BlitImageHelper blit(device, scheduler, tracker, descriptors);
    Vulkan::RenderPassCache render_passes(device);
    Vulkan::UpdateDescriptorQueue queue(device,
                                       Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE);
    Vulkan::TextureCacheRuntime runtime(device, scheduler, allocator, staging, blit, render_passes,
                                        descriptors, queue);

    VideoCommon::ImageInfo info;
    info.format = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {64, 64, 1};
    info.resources = {1, 4};
    info.layer_stride = 64 * 64 * 4;
    Vulkan::Image image(runtime, info, 0x100000, 0);
    REQUIRE_FALSE(image.OutOfMemory());

    const VideoCommon::ImageViewInfo view_info(VideoCommon::ImageViewType::e2DArray, info.format,
                                               {{0, 0}, {1, 4}});
    Vulkan::ImageView view(runtime, view_info, VideoCommon::ImageId{}, image);

    // Shaders declare the dimension of a surface access themselves: one may store to layer 0 of
    // an array as a 2D image while another reads the whole array.
    const VkImageView as_2d =
        view.StorageView(Shader::TextureType::Color2D, Shader::ImageFormat::Typeless, false);
    const VkImageView as_array =
        view.StorageView(Shader::TextureType::ColorArray2D, Shader::ImageFormat::Typeless, false);
    REQUIRE(as_2d != VK_NULL_HANDLE);
    REQUIRE(as_array != VK_NULL_HANDLE);
    CHECK(as_2d != as_array);
    CHECK(view.StorageView(Shader::TextureType::Color2D, Shader::ImageFormat::Typeless, false) == as_2d);
}
