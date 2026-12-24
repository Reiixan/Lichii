// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/device_memory.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/host_shaders/vulkan_color_clear_frag_spv.h"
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
#include "video_core/texture_cache/samples_helper.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace VideoCommon {

struct FramebufferTestAccess {
    static void SetDriver(Vulkan::Device& device, VkDriverId driver) {
        device.properties.driver.driverID = driver;
    }

    static void Bind(Vulkan::TextureCache& cache, Vulkan::Image& color, Vulkan::Image& depth) {
        const auto view = [&](Vulkan::Image& image) {
            const ImageViewInfo info{ImageViewType::e2D, image.info.format, {{0, 0}, {1, 1}}};
            const auto id = cache.slot_image_views.insert(cache.runtime, info, ImageId{}, image);
            const auto [x, y] = SamplesLog2(image.info.num_samples);
            auto& size = cache.slot_image_views[id].size;
            size.width >>= x;
            size.height >>= y;
            return id;
        };
        auto& targets = cache.render_targets;
        targets.color_buffer_ids[3] = view(color);
        targets.depth_buffer_id = view(depth);
        const auto& size = cache.GetImageView(targets.color_buffer_ids[3]).size;
        targets.size = {size.width, size.height};
    }
};

} // namespace VideoCommon

namespace {

using VideoCore::Surface::PixelFormat;
using Texel = std::array<u8, 4>;

constexpr u32 TARGET_SIZE = 4;
constexpr VideoCommon::Region2D FULL_REGION{{0, 0}, {s32(TARGET_SIZE), s32(TARGET_SIZE)}};

struct ClearHarness {
    ClearHarness()
        : allocator(*test.device), scheduler(*test.device, tracker),
          staging(*test.device, allocator, scheduler, nullptr, 8),
          descriptors(*test.device, scheduler),
          blit(*test.device, scheduler, tracker, descriptors), render_passes(*test.device),
          queue(*test.device, Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE),
          runtime(*test.device, scheduler, allocator, staging, blit, render_passes, descriptors,
                  queue) {}

    VideoCore::Tests::VulkanTestDevice test;
    Vulkan::MemoryAllocator allocator;
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler;
    Vulkan::StagingBufferPool staging;
    Vulkan::DescriptorPool descriptors;
    Vulkan::BlitImageHelper blit;
    Vulkan::RenderPassCache render_passes;
    Vulkan::UpdateDescriptorQueue queue;
    Vulkan::TextureCacheRuntime runtime;
};

VideoCommon::ImageInfo TargetInfo() {
    VideoCommon::ImageInfo info;
    info.format = PixelFormat::A8B8G8R8_UNORM;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {TARGET_SIZE, TARGET_SIZE, 1};
    info.resources = {1, 1};
    return info;
}

struct Target {
    Target(Vulkan::TextureCacheRuntime& runtime, GPUVAddr gpu_addr)
        : image(runtime, TargetInfo(), gpu_addr, 0),
          view(runtime,
               VideoCommon::ImageViewInfo(VideoCommon::ImageViewType::e2D,
                                          PixelFormat::A8B8G8R8_UNORM, {{0, 0}, {1, 1}}),
               VideoCommon::ImageId{}, image) {
        REQUIRE_FALSE(image.OutOfMemory());
    }

    Vulkan::Image image;
    Vulkan::ImageView view;
};

// Moves the targets to the general layout and zeroes them.
void ZeroTargets(Vulkan::Scheduler& scheduler, std::vector<Target*> targets) {
    std::vector<VkImage> images;
    for (const Target* target : targets) {
        images.push_back(target->image.Handle());
    }
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([images](Vulkan::vk::CommandBuffer cmdbuf) {
        for (const VkImage image : images) {
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            const VkImageMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = image,
                .subresourceRange = range,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, 0, barrier);
            cmdbuf.ClearColorImage(image, VK_IMAGE_LAYOUT_GENERAL, VkClearColorValue{}, range);
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT |
                                                    VK_ACCESS_MEMORY_WRITE_BIT,
                               });
    });
}

// The first texel of each colour target.
std::vector<Texel> ReadTargets(ClearHarness& h, std::vector<Target*> targets) {
    std::vector<VkImage> images;
    std::vector<Vulkan::StagingBufferRef> downloads;
    for (const Target* target : targets) {
        images.push_back(target->image.Handle());
        downloads.push_back(h.staging.Request(TARGET_SIZE * TARGET_SIZE * 4, Vulkan::MemoryUsage::Download));
    }
    h.scheduler.RequestOutsideRenderPassOperationContext();
    h.scheduler.Record([images, downloads](Vulkan::vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                               });
        for (size_t i = 0; i < images.size(); ++i) {
            const VkBufferImageCopy copy{
                .bufferOffset = downloads[i].offset,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .imageOffset = {0, 0, 0},
                .imageExtent = {TARGET_SIZE, TARGET_SIZE, 1},
            };
            cmdbuf.CopyImageToBuffer(images[i], VK_IMAGE_LAYOUT_GENERAL, downloads[i].buffer,
                                     copy);
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                               });
    });
    h.scheduler.Finish();
    std::vector<Texel> texels(images.size());
    for (size_t i = 0; i < texels.size(); ++i) {
        std::copy_n(downloads[i].mapped_span.begin(), 4, texels[i].begin());
    }
    return texels;
}

VideoCommon::RenderTargets TargetsKey() {
    VideoCommon::RenderTargets key{};
    key.size = {TARGET_SIZE, TARGET_SIZE};
    return key;
}

} // namespace

TEST_CASE("A clipped colour clear preserves the cached draw's resolve through retirement",
          "[video_core][vulkan][texture_cache]") {
    using Access = VideoCommon::FramebufferTestAccess;
    ClearHarness h;
    VkDriverId driver = VK_DRIVER_ID_MESA_TURNIP;
    u32 samples = 4;
    SECTION("tiler MSAA") {}
    SECTION("desktop MSAA") { driver = VK_DRIVER_ID_MESA_RADV; }
    SECTION("single-sample tiler") { samples = 1; }
    Access::SetDriver(*h.test.device, driver);
    auto info = TargetInfo();
    info.num_samples = samples;
    info.size = {32, 32, 1};
    Vulkan::Image color(h.runtime, info, 0x100000, 0);
    info.format = PixelFormat::D32_FLOAT;
    info.size = {8, 8, 1};
    Vulkan::Image depth(h.runtime, info, 0x200000, 0);
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager memory{physical};
    auto cache = std::make_unique<Vulkan::TextureCache>(h.runtime, memory);
    Access::Bind(*cache, color, depth);
    const auto* draw = cache->GetFramebuffer();
    REQUIRE(draw->RenderArea().width < cache->GetRenderTargets().size.width);
    // Framebuffers move when the cache grows, so compare handles instead of addresses.
    const VkFramebuffer draw_handle = draw->Handle();
    if (driver != VK_DRIVER_ID_MESA_TURNIP || samples == 1) {
        const auto* clear = cache->GetColorClearFramebuffer(3);
        CHECK(clear->Handle() != draw_handle);
        CHECK(clear->RenderArea().width == cache->GetRenderTargets().size.width);
        CHECK(clear->RenderArea().height == cache->GetRenderTargets().size.height);
        CHECK(cache->GetFramebuffer()->Handle() == draw_handle);
        CHECK(h.runtime.resolve_shadows.empty());
        return;
    }

    const auto view = *h.runtime.resolve_shadows.at(color.Handle()).view;
    const auto* clear = cache->GetColorClearFramebuffer(3);
    CHECK(h.runtime.pending_resolve_shadows.empty());
    h.runtime.TransitionImageLayout(color);
    h.runtime.TransitionImageLayout(depth);
    REQUIRE(h.scheduler.DeferColorClear(clear, 3, VkClearValue{}));
    const auto* cached = cache->GetFramebuffer();
    CHECK(cached->Handle() == draw_handle);
    h.scheduler.RequestRenderpass(cached);
    const auto tick = h.scheduler.CurrentTick();
    h.scheduler.Finish();
    REQUIRE(h.scheduler.IsFree(tick));
    const auto* current = h.runtime.GetValidResolveShadow(color.Handle());
    REQUIRE(current);
    CHECK(*current->view == view);
    h.runtime.TickFrame();
    const auto* retired = h.runtime.GetValidResolveShadow(color.Handle());
    REQUIRE(retired);
    CHECK(*retired->view == view);
}

// Slot 0 unbound and slots 1 and 2 bound: the framebuffer packs slot 2's view as its second
// attachment, but the subpass lists colour attachments by guest slot.
TEST_CASE("An in-pass colour clear names the guest slot of its target",
          "[video_core][vulkan][texture_cache]") {
    ClearHarness h;
    Target slot1(h.runtime, 0x100000);
    Target slot2(h.runtime, 0x200000);
    std::array<Vulkan::ImageView*, VideoCommon::NUM_RT> color_buffers{};
    color_buffers[1] = &slot1.view;
    color_buffers[2] = &slot2.view;
    Vulkan::Framebuffer framebuffer(h.runtime, color_buffers, nullptr, TargetsKey());
    REQUIRE(framebuffer.ColorAttachment(2) == 1u);

    ZeroTargets(h.scheduler, {&slot1, &slot2});
    h.scheduler.RequestRenderpass(&framebuffer);
    h.scheduler.Record([](Vulkan::vk::CommandBuffer cmdbuf) {
        VkClearValue value{};
        value.color.float32[0] = 1.0f;
        const VkClearAttachment attachment{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .colorAttachment = 2,
            .clearValue = value,
        };
        const VkClearRect rect{
            .rect = {{0, 0}, {TARGET_SIZE, TARGET_SIZE}},
            .baseArrayLayer = 0,
            .layerCount = 1,
        };
        cmdbuf.ClearAttachments(attachment, rect);
    });
    const auto texels = ReadTargets(h, {&slot1, &slot2});
    CHECK(texels[0] == Texel{0, 0, 0, 0});
    CHECK(texels[1] == Texel{255, 0, 0, 0});
}

namespace {
// Whether a SPIR-V module declares an output variable of array type: Metal can't place such an
// output at colour attachments, and MoltenVK refuses the shader.
bool HasOutputArray(std::span<const u32> words) {
    constexpr u32 OpTypeArray = 28;
    constexpr u32 OpTypePointer = 32;
    constexpr u32 OpVariable = 59;
    constexpr u32 StorageClassOutput = 3;
    std::vector<u32> arrays;
    std::vector<std::pair<u32, u32>> output_pointers; // pointer type id, pointee type id
    std::vector<u32> output_variable_types;
    for (std::size_t at = 5; at < words.size();) {
        const u32 count = words[at] >> 16;
        const u32 opcode = words[at] & 0xffff;
        REQUIRE(count != 0);
        REQUIRE(at + count <= words.size());
        if (opcode == OpTypeArray) {
            arrays.push_back(words[at + 1]);
        } else if (opcode == OpTypePointer && words[at + 2] == StorageClassOutput) {
            output_pointers.emplace_back(words[at + 1], words[at + 3]);
        } else if (opcode == OpVariable && words[at + 3] == StorageClassOutput) {
            output_variable_types.push_back(words[at + 1]);
        }
        at += count;
    }
    for (const u32 type : output_variable_types) {
        for (const auto& [pointer, pointee] : output_pointers) {
            if (pointer == type && std::ranges::find(arrays, pointee) != arrays.end()) {
                return true;
            }
        }
    }
    return false;
}
} // namespace

TEST_CASE("The colour clear shader declares its outputs one per attachment",
          "[video_core][vulkan][texture_cache]") {
    // The masked clear's fragment shader: MoltenVK refuses an output array ("'color' attribute
    // must be made explicit"), so each output has a location of its own.
    REQUIRE(std::size(VULKAN_COLOR_CLEAR_FRAG_SPV) > 5);
    REQUIRE(VULKAN_COLOR_CLEAR_FRAG_SPV[0] == 0x07230203);
    CHECK_FALSE(HasOutputArray(VULKAN_COLOR_CLEAR_FRAG_SPV));
}

TEST_CASE("A masked colour clear writes only its guest slot",
          "[video_core][vulkan][texture_cache]") {
    ClearHarness h;
    Target slot0(h.runtime, 0x100000);
    Target slot2(h.runtime, 0x200000);
    std::array<Vulkan::ImageView*, VideoCommon::NUM_RT> color_buffers{};
    color_buffers[0] = &slot0.view;
    color_buffers[2] = &slot2.view;
    Vulkan::Framebuffer framebuffer(h.runtime, color_buffers, nullptr, TargetsKey());

    ZeroTargets(h.scheduler, {&slot0, &slot2});
    h.blit.ClearColor(&framebuffer, 2, 0x1, {1.0f, 1.0f, 1.0f, 1.0f}, FULL_REGION);
    const auto texels = ReadTargets(h, {&slot0, &slot2});
    CHECK(texels[0] == Texel{0, 0, 0, 0});
    CHECK(texels[1] == Texel{255, 0, 0, 0});
}

// The masked clear's triangle sits at depth 0: with depth and stencil writes on it reset the
// bound depth buffer under the cleared region.
TEST_CASE("A masked colour clear leaves the bound depth buffer alone",
          "[video_core][vulkan][texture_cache]") {
    ClearHarness h;
    Target color(h.runtime, 0x100000);
    VideoCommon::ImageInfo depth_info = TargetInfo();
    depth_info.format = PixelFormat::D32_FLOAT;
    Vulkan::Image depth_image(h.runtime, depth_info, 0x200000, 0);
    REQUIRE_FALSE(depth_image.OutOfMemory());
    Vulkan::ImageView depth_view(h.runtime,
                                 VideoCommon::ImageViewInfo(VideoCommon::ImageViewType::e2D,
                                                            PixelFormat::D32_FLOAT,
                                                            {{0, 0}, {1, 1}}),
                                 VideoCommon::ImageId{}, depth_image);
    std::array<Vulkan::ImageView*, VideoCommon::NUM_RT> color_buffers{};
    color_buffers[0] = &color.view;
    Vulkan::Framebuffer framebuffer(h.runtime, color_buffers, &depth_view, TargetsKey());

    ZeroTargets(h.scheduler, {&color});
    const VkImage depth = depth_image.Handle();
    h.scheduler.RequestOutsideRenderPassOperationContext();
    h.scheduler.Record([depth](Vulkan::vk::CommandBuffer cmdbuf) {
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0,
                               VkImageMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = 0,
                                   .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                   .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = depth,
                                   .subresourceRange = range,
                               });
        cmdbuf.ClearDepthStencilImage(depth, VK_IMAGE_LAYOUT_GENERAL,
                                      VkClearDepthStencilValue{1.0f, 0}, range);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT |
                                                    VK_ACCESS_MEMORY_WRITE_BIT,
                               });
    });
    h.blit.ClearColor(&framebuffer, 0, 0x1, {1.0f, 1.0f, 1.0f, 1.0f}, FULL_REGION);

    const auto download =
        h.staging.Request(TARGET_SIZE * TARGET_SIZE * 4, Vulkan::MemoryUsage::Download);
    h.scheduler.RequestOutsideRenderPassOperationContext();
    h.scheduler.Record([depth, download](Vulkan::vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                               });
        const VkBufferImageCopy copy{
            .bufferOffset = download.offset,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {TARGET_SIZE, TARGET_SIZE, 1},
        };
        cmdbuf.CopyImageToBuffer(depth, VK_IMAGE_LAYOUT_GENERAL, download.buffer, copy);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                               VkMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                               });
    });
    h.scheduler.Finish();
    float depth_value{};
    std::memcpy(&depth_value, download.mapped_span.data(), sizeof(depth_value));
    CHECK(depth_value == 1.0f);
    CHECK(ReadTargets(h, {&color})[0] == Texel{255, 0, 0, 0});
}
