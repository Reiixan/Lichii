// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_depth_stencil_download.h"

TEST_CASE("D24S8 downloads place odd-sized mip and layer planes at disjoint aligned offsets",
          "[video_core][d24s8_download]") {
    const VkBufferImageCopy copy{
        .bufferOffset = 24,
        .bufferRowLength = 5,
        .bufferImageHeight = 3,
        .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 2, 1, 2},
        .imageOffset = {7, 9, 0},
        .imageExtent = {3, 1, 1},
    };
    const auto first = Vulkan::SplitD24S8Download(copy, 9, 16);
    const auto [depth, stencil] = first.copies;
    CHECK(first.texels == 6);
    CHECK(depth.bufferOffset == 16);
    CHECK(stencil.bufferOffset == 48);
    CHECK(first.End() == 56);
    CHECK(depth.imageSubresource.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT);
    CHECK(stencil.imageSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT);
    for (const auto& plane : first.copies) {
        CHECK(plane.bufferRowLength == 0);
        CHECK(plane.bufferImageHeight == 0);
        CHECK(plane.imageSubresource.mipLevel == 2);
        CHECK(plane.imageSubresource.baseArrayLayer == 1);
        CHECK(plane.imageSubresource.layerCount == 2);
        CHECK(plane.imageOffset.x == 7);
        CHECK(plane.imageExtent.width == 3);
    }
    const auto next = Vulkan::SplitD24S8Download(copy, first.End(), 16);
    CHECK(next.copies[0].bufferOffset == 64);
}

TEST_CASE("D24S8 scatter skips the row and slice padding", "[video_core][d24s8_download]") {
    VkBufferImageCopy dst{
        .bufferOffset = 24,
        .bufferRowLength = 5,
        .bufferImageHeight = 3,
        .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 2},
        .imageOffset = {},
        .imageExtent = {3, 2, 1},
    };
    std::vector<VkBufferCopy> copies;
    Vulkan::AppendD24S8DownloadScatter(dst, 64, 8, copies);
    REQUIRE(copies.size() == 4);
    CHECK(copies[0].dstOffset == 32);
    CHECK(copies[1].dstOffset == 52);
    CHECK(copies[2].dstOffset == 92);
    CHECK(copies[3].dstOffset == 112);
    for (std::size_t i = 0; i < copies.size(); ++i) {
        CHECK(copies[i].srcOffset == 64 + i * 12);
        CHECK(copies[i].size == 12);
    }

    copies.clear();
    dst.bufferRowLength = 0;
    dst.bufferImageHeight = 0;
    Vulkan::AppendD24S8DownloadScatter(dst, 64, 8, copies);
    REQUIRE(copies.size() == 1);
    CHECK(copies[0].srcOffset == 64);
    CHECK(copies[0].dstOffset == 32);
    CHECK(copies[0].size == 48);
}

TEST_CASE("D24S8 DMA rejects pitches or origins that cut through a texel",
          "[video_core][d24s8_download]") {
    CHECK(Vulkan::IsD24S8DmaLayout(12, 16, 4));
    CHECK_FALSE(Vulkan::IsD24S8DmaLayout(12, 13, 4));
    CHECK_FALSE(Vulkan::IsD24S8DmaLayout(10, 16, 4));
    CHECK_FALSE(Vulkan::IsD24S8DmaLayout(12, 16, 2));
    CHECK_FALSE(Vulkan::IsD24S8DmaLayout(12, 8, 4));
    CHECK_FALSE(Vulkan::IsD24S8DmaLayout(0, 16, 4));
}
