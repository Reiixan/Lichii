// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <bit>
#include <cstring>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_vulkan/vk_depth_stencil_download.h"
#include "video_core/texture_cache/util.h"
#include "video_core/textures/decoders.h"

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

TEST_CASE("MaxwellDMA identity remap extracts element bytes per pixel safely",
          "[video_core][d24s8_download]") {
    using Remap = Tegra::Engines::MaxwellDMA::RemapConst;
    using Swizzle = Remap::Swizzle;

    auto make_remap = [](u32 comp_size, u32 num_src, u32 num_dst, Swizzle x, Swizzle y, Swizzle z,
                         Swizzle w) {
        Remap r{};
        r.component_size_minus_one.Assign(comp_size - 1);
        r.num_src_components_minus_one.Assign(num_src - 1);
        r.num_dst_components_minus_one.Assign(num_dst - 1);
        r.dst_x.Assign(x);
        r.dst_y.Assign(y);
        r.dst_z.Assign(z);
        r.dst_w.Assign(w);
        return r;
    };

    using RemapKind = Tegra::DMA::RemapKind;
    auto check_remap = [&](const Remap& r, u32 expected_bpp, RemapKind expected_kind) {
        const auto res = Tegra::Engines::MaxwellDMA::ClassifyAcceleratedRemap(r);
        REQUIRE(res.has_value());
        CHECK(res->bytes_per_pixel == expected_bpp);
        CHECK(res->kind == expected_kind);
    };

    // 1x4, 2x2, 4x1 all yield 4-byte identity copies (ignoring unused trailing swizzles).
    check_remap(
        make_remap(4, 1, 1, Swizzle::SRC_X, Swizzle::NO_WRITE, Swizzle::NO_WRITE, Swizzle::NO_WRITE),
        4U, RemapKind::Identity);
    check_remap(
        make_remap(2, 2, 2, Swizzle::SRC_X, Swizzle::SRC_Y, Swizzle::CONST_A, Swizzle::CONST_B), 4U,
        RemapKind::Identity);
    check_remap(make_remap(1, 4, 4, Swizzle::SRC_X, Swizzle::SRC_Y, Swizzle::SRC_Z, Swizzle::SRC_W),
                4U, RemapKind::Identity);
    check_remap(make_remap(4, 4, 4, Swizzle::SRC_X, Swizzle::SRC_Y, Swizzle::SRC_Z, Swizzle::SRC_W),
                16U, RemapKind::Identity);

    // 4x1B byte rotations: D24S8 -> S8D24 (0x03302103) and S8D24 -> D24S8.
    check_remap(make_remap(1, 4, 4, Swizzle::SRC_W, Swizzle::SRC_X, Swizzle::SRC_Y, Swizzle::SRC_Z),
                4U, RemapKind::RotateRight1);
    check_remap(make_remap(1, 4, 4, Swizzle::SRC_Y, Swizzle::SRC_Z, Swizzle::SRC_W, Swizzle::SRC_X),
                4U, RemapKind::RotateLeft1);

    // Other swizzles, component count mismatch, constant fill, and 3-byte elements decline.
    CHECK_FALSE(Tegra::Engines::MaxwellDMA::ClassifyAcceleratedRemap(
                    make_remap(1, 4, 4, Swizzle::SRC_Z, Swizzle::SRC_Y, Swizzle::SRC_X,
                               Swizzle::SRC_W))
                    .has_value());
    CHECK_FALSE(Tegra::Engines::MaxwellDMA::ClassifyAcceleratedRemap(
                    make_remap(4, 1, 1, Swizzle::CONST_A, Swizzle::NO_WRITE, Swizzle::NO_WRITE,
                               Swizzle::NO_WRITE))
                    .has_value());
    CHECK_FALSE(Tegra::Engines::MaxwellDMA::ClassifyAcceleratedRemap(
                    make_remap(1, 3, 4, Swizzle::SRC_X, Swizzle::SRC_Y, Swizzle::SRC_Z,
                               Swizzle::CONST_A))
                    .has_value());
    CHECK_FALSE(Tegra::Engines::MaxwellDMA::ClassifyAcceleratedRemap(
                    make_remap(3, 1, 1, Swizzle::SRC_X, Swizzle::NO_WRITE, Swizzle::NO_WRITE,
                               Swizzle::NO_WRITE))
                    .has_value());
}

TEST_CASE("DMA image copy layout handles identity remap with byte-unit pitch and bounds checks",
          "[video_core][d24s8_download]") {
    using VideoCore::Surface::PixelFormat;

    // Exact Metroid Prime 4 NS2E Scan Visor D24S8 crop: 288x241 at (606,301) from 1504x843, pitch 1152 B.
    Tegra::DMA::ImageOperand remap_img{};
    remap_img.bytes_per_pixel = 4;
    remap_img.params.width = 1504;
    remap_img.params.height = 843;
    remap_img.params.depth = 1;
    remap_img.params.origin.x.Assign(606);
    remap_img.params.origin.y.Assign(301);

    Tegra::DMA::ImageCopy remap_copy{.length_x = 288, .length_y = 241};
    Tegra::DMA::BufferOperand remap_buf{
        .pitch = 1152, .width = 288, .height = 241, .address = 0x210d769000ULL};

    const VideoCommon::Extent3D level{1504, 843, 1};
    REQUIRE(VideoCommon::IsDmaImageCopyValid(PixelFormat::D24_UNORM_S8_UINT, level, remap_img,
                                             remap_copy, remap_buf));
    const auto copy = VideoCommon::MakeDmaBufferImageCopy(
        PixelFormat::D24_UNORM_S8_UINT, 0, 0, remap_copy, remap_buf, remap_img);
    CHECK(copy.buffer_row_length == 288);
    CHECK(copy.buffer_image_height == 241);
    CHECK(copy.buffer_size == 1152U * 241U);
    CHECK(copy.image_offset.x == 606);
    CHECK(copy.image_offset.y == 301);
    CHECK(copy.image_extent.width == 288);
    CHECK(copy.image_extent.height == 241);
    CHECK(Vulkan::IsD24S8DmaLayout(u64{remap_img.bytes_per_pixel} * remap_copy.length_x,
                                   remap_buf.pitch,
                                   u64{remap_img.bytes_per_pixel} * remap_img.params.origin.x.Value()));

    // Legacy non-remap (bytes_per_pixel = 1) produces identical BufferImageCopy.
    Tegra::DMA::ImageOperand raw_img = remap_img;
    raw_img.bytes_per_pixel = 1;
    raw_img.params.width = 1504 * 4;
    raw_img.params.origin.x.Assign(606 * 4);
    Tegra::DMA::ImageCopy raw_copy{.length_x = 288 * 4, .length_y = 241};
    const auto raw = VideoCommon::MakeDmaBufferImageCopy(
        PixelFormat::D24_UNORM_S8_UINT, 0, 0, raw_copy, remap_buf, raw_img);
    CHECK(raw.buffer_row_length == copy.buffer_row_length);
    CHECK(raw.image_offset.x == copy.image_offset.x);
    CHECK(raw.image_extent.width == copy.image_extent.width);

    // Padded pitch in bytes converts to padded texels without multiplying by operand_bpp.
    auto padded_buf = remap_buf;
    padded_buf.pitch = 1280;
    REQUIRE(VideoCommon::IsDmaImageCopyValid(PixelFormat::D24_UNORM_S8_UINT, level, remap_img,
                                             remap_copy, padded_buf));
    const auto padded = VideoCommon::MakeDmaBufferImageCopy(
        PixelFormat::D24_UNORM_S8_UINT, 0, 0, remap_copy, padded_buf, remap_img);
    CHECK(padded.buffer_row_length == 320);
    CHECK(padded.image_extent.width == 288);

    // Reject out-of-bounds, unaligned pitch, undersized pitch, and compressed remap copies.
    auto oob_copy = remap_copy;
    oob_copy.length_x = 900;
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::D24_UNORM_S8_UINT, level, remap_img,
                                                 oob_copy, remap_buf));
    auto bad_pitch = remap_buf;
    bad_pitch.pitch = 1150;
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::D24_UNORM_S8_UINT, level, remap_img,
                                                 remap_copy, bad_pitch));
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::BC7_UNORM, level, remap_img,
                                                 remap_copy, remap_buf));

    // RotateRight1 only accepts D24_UNORM_S8_UINT; RotateLeft1 only accepts S8_UINT_D24_UNORM.
    auto rot_r = remap_img;
    rot_r.remap = Tegra::DMA::RemapKind::RotateRight1;
    CHECK(VideoCommon::IsDmaImageCopyValid(PixelFormat::D24_UNORM_S8_UINT, level, rot_r,
                                           remap_copy, remap_buf));
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::S8_UINT_D24_UNORM, level, rot_r,
                                                 remap_copy, remap_buf));
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::A8B8G8R8_UNORM, level, rot_r,
                                                 remap_copy, remap_buf));

    auto rot_l = remap_img;
    rot_l.remap = Tegra::DMA::RemapKind::RotateLeft1;
    CHECK(VideoCommon::IsDmaImageCopyValid(PixelFormat::S8_UINT_D24_UNORM, level, rot_l,
                                           remap_copy, remap_buf));
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::D24_UNORM_S8_UINT, level, rot_l,
                                                 remap_copy, remap_buf));
}

TEST_CASE("MaxwellDMA WritesOfLaunch accounts for remap element size on block-linear to pitch",
          "[video_core][d24s8_download]") {
    using Launch = Tegra::Engines::MaxwellDMA::LaunchDMA;
    using Remap = Tegra::Engines::MaxwellDMA::RemapConst;

    std::array<u32, Tegra::Engines::MaxwellDMA::RegisterCount> regs{};
    auto write_reg = [&](size_t byte_offset, const auto& value) {
        std::memcpy(&regs[byte_offset / sizeof(u32)], &value, sizeof(value));
    };

    Launch launch{};
    launch.multi_line_enable.Assign(1);
    launch.src_memory_layout.Assign(Launch::MemoryLayout::BLOCKLINEAR);
    launch.dst_memory_layout.Assign(Launch::MemoryLayout::PITCH);
    launch.remap_enable.Assign(1);
    write_reg(0x300, launch);

    Remap remap{};
    remap.component_size_minus_one.Assign(3);
    remap.num_src_components_minus_one.Assign(0);
    remap.num_dst_components_minus_one.Assign(0);
    write_reg(0x700, remap);

    const u32 out_hi = 0x21U;
    const u32 out_lo = 0x0d769000U;
    write_reg(0x408, out_hi);
    write_reg(0x40C, out_lo);
    const s32 pitch = 512;
    write_reg(0x414, pitch);
    const u32 length = 288;
    write_reg(0x418, length);
    const u32 lines = 241;
    write_reg(0x41C, lines);

    const auto writes = Tegra::Engines::MaxwellDMA::WritesOfLaunch(regs);
    CHECK(writes.destination.address == 0x210d769000ULL);
    CHECK(writes.destination.size == u64{288} * 4 * 241);
}

TEST_CASE("IsDmaImageCopyValid rejects packed depth-stencil uploads and operand_bpp=1 bypasses",
          "[video_core][d24s8_download]") {
    using VideoCore::Surface::PixelFormat;

    const VideoCommon::Extent3D level{16, 16, 1};
    Tegra::DMA::ImageOperand img{};
    img.bytes_per_pixel = 4;
    img.params.width = 16;
    img.params.height = 16;
    img.params.depth = 1;
    img.remap = Tegra::DMA::RemapKind::Identity;
    Tegra::DMA::ImageCopy copy{.length_x = 16, .length_y = 16};
    Tegra::DMA::BufferOperand buf{.pitch = 64, .width = 16, .height = 16, .address = 0x10000ULL};

    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::D24_UNORM_S8_UINT, level, img, copy,
                                                 buf, true));
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::S8_UINT_D24_UNORM, level, img, copy,
                                                 buf, true));
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::D32_FLOAT_S8_UINT, level, img, copy,
                                                 buf, true));
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::X8_D24_UNORM, level, img, copy, buf,
                                                 true));
    CHECK(VideoCommon::IsDmaImageCopyValid(PixelFormat::A8B8G8R8_UNORM, level, img, copy, buf,
                                           true));
    CHECK(VideoCommon::IsDmaImageCopyValid(PixelFormat::D24_UNORM_S8_UINT, level, img, copy, buf,
                                           false));

    Tegra::DMA::ImageOperand raw_img{};
    raw_img.bytes_per_pixel = 1;
    raw_img.params.width = 64;
    raw_img.params.height = 16;
    raw_img.params.depth = 1;
    raw_img.params.origin.x.Assign(2);
    Tegra::DMA::ImageCopy mid_texel_oob{.length_x = 63, .length_y = 16};
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::A8B8G8R8_UNORM, level, raw_img,
                                                 mid_texel_oob, buf, false));

    raw_img.params.origin.x.Assign(0);
    Tegra::DMA::ImageCopy full_raw{.length_x = 64, .length_y = 16};
    Tegra::DMA::BufferOperand undersized_pitch = buf;
    undersized_pitch.pitch = 16;
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::A8B8G8R8_UNORM, level, raw_img,
                                                 full_raw, undersized_pitch, false));

    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::BC7_UNORM, level, raw_img, full_raw,
                                                 buf, false));

    Tegra::DMA::BufferOperand overflow_buf = buf;
    overflow_buf.pitch = 0x10000U;
    overflow_buf.height = 0x10001U;
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::A8B8G8R8_UNORM, level, raw_img,
                                                 full_raw, overflow_buf, false));

    Tegra::DMA::ImageCopy zero_copy{.length_x = 0, .length_y = 16};
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::A8B8G8R8_UNORM, level, raw_img,
                                                 zero_copy, buf, false));
    Tegra::DMA::ImageCopy tall_copy{.length_x = 64, .length_y = 17};
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::A8B8G8R8_UNORM, level, raw_img,
                                                 tall_copy, buf, false));
}

namespace {

class DecliningAccelerateDMA final : public Tegra::Engines::AccelerateDMAInterface {
public:
    bool BufferCopy(GPUVAddr, GPUVAddr, u64) override {
        return false;
    }
    bool BufferClear(GPUVAddr, u64, u32) override {
        return false;
    }
    bool ImageToBuffer(const Tegra::DMA::ImageCopy&, const Tegra::DMA::ImageOperand&,
                       const Tegra::DMA::BufferOperand&) override {
        ++image_to_buffer_calls;
        return false;
    }
    bool BufferToImage(const Tegra::DMA::ImageCopy&, const Tegra::DMA::BufferOperand&,
                       const Tegra::DMA::ImageOperand&) override {
        ++buffer_to_image_calls;
        return false;
    }
    u32 image_to_buffer_calls{};
    u32 buffer_to_image_calls{};
};

class TrackingDmaRasterizer final : public VideoCore::RasterizerInterface {
public:
    void Draw(bool, u32) override {}
    void DrawTexture() override {}
    void Clear(u32) override {}
    void DispatchCompute() override {}
    void ResetCounter(VideoCommon::QueryType) override {}
    void Query(GPUVAddr, VideoCommon::QueryType, VideoCommon::QueryPropertiesFlags, u32,
               u32) override {}
    void BindGraphicsUniformBuffer(size_t, u32, GPUVAddr, u32) override {}
    void DisableGraphicsUniformBuffer(size_t, u32) override {}
    void SignalFence(std::function<void()>&&) override {}
    void SyncOperation(std::function<void()>&&) override {}
    void SignalSyncPoint(u32) override {}
    void SignalReference() override {}
    void ReleaseFences(bool) override {}
    void FlushAll() override {}
    void FlushRegion(DAddr addr, u64 size, VideoCommon::CacheType) override {
        flushed_ranges.emplace_back(addr, size);
        if (on_flush) {
            on_flush(addr, size);
        }
    }
    bool MustFlushRegion(DAddr, u64, VideoCommon::CacheType) override {
        return false;
    }
    VideoCore::RasterizerDownloadArea GetFlushArea(DAddr addr, u64 size) override {
        return {addr, addr + size, false};
    }
    void InvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void OnCacheInvalidation(DAddr, u64) override {}
    bool OnCPUWrite(DAddr, u64) override {
        return false;
    }
    void InvalidateGPUCache() override {}
    void UnmapMemory(DAddr, u64) override {}
    void ModifyGPUMemory(size_t, GPUVAddr, u64) override {}
    void FlushAndInvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void WaitForIdle() override {}
    void FragmentBarrier() override {}
    void TiledCacheBarrier() override {}
    void FlushCommands() override {}
    void TickFrame() override {}
    Tegra::Engines::AccelerateDMAInterface& AccessAccelerateDMA() override {
        return accelerate;
    }
    void AccelerateInlineToMemory(GPUVAddr, size_t, std::span<const u8>) override {}

    DecliningAccelerateDMA accelerate;
    std::vector<std::pair<DAddr, u64>> flushed_ranges;
    std::function<void(DAddr, u64)> on_flush;
};

} // namespace

TEST_CASE("MaxwellDMA CPU fallback rotates D24S8/S8D24 rows and preserves padding",
          "[video_core][d24s8_download]") {
    std::array<u8, 24> buf{
        0x12, 0x34, 0x56, 0xAB, 0xDE, 0xAD, 0xBE, 0xEF, 0xCC, 0xCC, 0xCC, 0xCC,
        0x01, 0x02, 0x03, 0x04, 0x10, 0x20, 0x30, 0x40, 0xDD, 0xDD, 0xDD, 0xDD,
    };
    const auto original = buf;
    Tegra::Engines::MaxwellDMA::ApplyAcceleratedRemapRows(buf, 2, 2, 12,
                                                          Tegra::DMA::RemapKind::RotateRight1);
    const std::array<u8, 24> expected_right{
        0xAB, 0x12, 0x34, 0x56, 0xEF, 0xDE, 0xAD, 0xBE, 0xCC, 0xCC, 0xCC, 0xCC,
        0x04, 0x01, 0x02, 0x03, 0x40, 0x10, 0x20, 0x30, 0xDD, 0xDD, 0xDD, 0xDD,
    };
    CHECK(buf == expected_right);
    Tegra::Engines::MaxwellDMA::ApplyAcceleratedRemapRows(buf, 2, 2, 12,
                                                          Tegra::DMA::RemapKind::RotateLeft1);
    CHECK(buf == original);

    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory_manager(system, device_memory, 40, 1ULL << 34, 16);
    TrackingDmaRasterizer rasterizer;
    memory_manager.BindRasterizer(&rasterizer);
    Tegra::Engines::MaxwellDMA dma(memory_manager);
    dma.BindRasterizer(&rasterizer);

    constexpr GPUVAddr src_gpu = 0x100000ULL;
    constexpr GPUVAddr dst_gpu = 0x200000ULL;
    constexpr DAddr src_dev = 0x10000000ULL;
    constexpr DAddr dst_dev = 0x10020000ULL;
    device_memory.KeepWrites(src_dev, 0x40000);
    memory_manager.Map(src_gpu, src_dev, 0x20000, Tegra::PTEKind::PITCH, false);
    memory_manager.Map(dst_gpu, dst_dev, 0x20000, Tegra::PTEKind::PITCH, false);

    std::vector<u8> linear_src(16 * 8 * 4);
    for (u32 y = 0; y < 8; ++y) {
        for (u32 x = 0; x < 16; ++x) {
            const size_t off = (y * 16 + x) * 4;
            linear_src[off + 0] = static_cast<u8>(x + 1);
            linear_src[off + 1] = static_cast<u8>(y + 1);
            linear_src[off + 2] = 0x5A;
            linear_src[off + 3] = static_cast<u8>(0xA0 + x + y);
        }
    }
    const size_t bl_size = Tegra::Texture::CalculateSize(true, 4, 16, 8, 1, 0, 0);
    std::vector<u8> bl_src(bl_size, 0);
    Tegra::Texture::SwizzleSubrect(bl_src, linear_src, 4, 16, 8, 1, 0, 0, 16, 8, 0, 0, 16 * 4,
                                   false);
    memory_manager.WriteBlockUnsafe(src_gpu, bl_src.data(), bl_src.size());

    auto call = [&](u32 byte_offset, u32 value) {
        dma.CallMethod(system, byte_offset / 4, value, true);
    };
    call(0x400, static_cast<u32>(src_gpu >> 32));
    call(0x404, static_cast<u32>(src_gpu));
    call(0x408, static_cast<u32>(dst_gpu >> 32));
    call(0x40C, static_cast<u32>(dst_gpu));
    call(0x414, 16 * 4);
    call(0x418, 16);
    call(0x41C, 8);
    call(0x708, 0x03302103U);
    call(0x728, 0);
    call(0x72C, 16);
    call(0x730, 8);
    call(0x734, 1);
    call(0x738, 0);
    call(0x73C, 0);

    Tegra::Engines::MaxwellDMA::LaunchDMA launch{};
    launch.multi_line_enable.Assign(1);
    launch.src_memory_layout.Assign(Tegra::Engines::MaxwellDMA::LaunchDMA::MemoryLayout::BLOCKLINEAR);
    launch.dst_memory_layout.Assign(Tegra::Engines::MaxwellDMA::LaunchDMA::MemoryLayout::PITCH);
    launch.remap_enable.Assign(1);
    call(0x300, std::bit_cast<u32>(launch));

    CHECK(rasterizer.accelerate.image_to_buffer_calls == 1);
    std::vector<u8> got(16 * 8 * 4, 0);
    memory_manager.ReadBlockUnsafe(dst_gpu, got.data(), got.size());
    for (u32 y = 0; y < 8; ++y) {
        for (u32 x = 0; x < 16; ++x) {
            const size_t off = (y * 16 + x) * 4;
            CHECK(got[off + 0] == static_cast<u8>(0xA0 + x + y));
            CHECK(got[off + 1] == static_cast<u8>(x + 1));
            CHECK(got[off + 2] == static_cast<u8>(y + 1));
            CHECK(got[off + 3] == 0x5A);
        }
    }
}

TEST_CASE("MaxwellDMA CopyPitchToBlockLinear partial fallback flushes GPU-modified texels",
          "[video_core][d24s8_download]") {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory_manager(system, device_memory, 40, 1ULL << 34, 16);
    TrackingDmaRasterizer rasterizer;
    memory_manager.BindRasterizer(&rasterizer);
    Tegra::Engines::MaxwellDMA dma(memory_manager);
    dma.BindRasterizer(&rasterizer);

    constexpr GPUVAddr src_gpu = 0x300000ULL;
    constexpr GPUVAddr dst_gpu = 0x400000ULL;
    constexpr DAddr src_dev = 0x10040000ULL;
    constexpr DAddr dst_dev = 0x10060000ULL;
    device_memory.KeepWrites(src_dev, 0x40000);
    memory_manager.Map(src_gpu, src_dev, 0x20000, Tegra::PTEKind::PITCH, false);
    memory_manager.Map(dst_gpu, dst_dev, 0x20000, Tegra::PTEKind::PITCH, false);

    const size_t bl_size = Tegra::Texture::CalculateSize(true, 4, 16, 8, 1, 0, 0);
    std::vector<u8> stale_zeros(bl_size, 0x00);
    memory_manager.WriteBlockUnsafe(dst_gpu, stale_zeros.data(), stale_zeros.size());

    std::vector<u8> gpu_linear(16 * 8 * 4, 0x77);
    std::vector<u8> gpu_bl(bl_size, 0x00);
    Tegra::Texture::SwizzleSubrect(gpu_bl, gpu_linear, 4, 16, 8, 1, 0, 0, 16, 8, 0, 0, 16 * 4,
                                   false);
    rasterizer.on_flush = [&](DAddr addr, u64) {
        if (addr == dst_dev) {
            REQUIRE(device_memory.WriteKept(dst_dev, gpu_bl.data(), gpu_bl.size()));
        }
    };

    std::vector<u8> patch(4 * 4 * 4, 0xEE);
    memory_manager.WriteBlockUnsafe(src_gpu, patch.data(), patch.size());

    auto call = [&](u32 byte_offset, u32 value) {
        dma.CallMethod(system, byte_offset / 4, value, true);
    };
    call(0x400, static_cast<u32>(src_gpu >> 32));
    call(0x404, static_cast<u32>(src_gpu));
    call(0x408, static_cast<u32>(dst_gpu >> 32));
    call(0x40C, static_cast<u32>(dst_gpu));
    call(0x410, 4 * 4);
    call(0x418, 4);
    call(0x41C, 4);
    Tegra::Engines::MaxwellDMA::RemapConst remap{};
    remap.component_size_minus_one.Assign(3);
    std::array<u32, 3> remap_words{};
    std::memcpy(remap_words.data(), &remap, sizeof(remap));
    call(0x708, remap_words[2]);
    call(0x70C, 0);
    call(0x710, 16);
    call(0x714, 8);
    call(0x718, 1);
    call(0x71C, 0);
    call(0x720, (2U << 16) | 4U);

    Tegra::Engines::MaxwellDMA::LaunchDMA launch{};
    launch.multi_line_enable.Assign(1);
    launch.src_memory_layout.Assign(Tegra::Engines::MaxwellDMA::LaunchDMA::MemoryLayout::PITCH);
    launch.dst_memory_layout.Assign(Tegra::Engines::MaxwellDMA::LaunchDMA::MemoryLayout::BLOCKLINEAR);
    launch.remap_enable.Assign(1);
    call(0x300, std::bit_cast<u32>(launch));

    CHECK(rasterizer.accelerate.buffer_to_image_calls == 1);
    bool flushed_dst = false;
    for (const auto& [addr, sz] : rasterizer.flushed_ranges) {
        if (addr == dst_dev) {
            flushed_dst = true;
        }
    }
    REQUIRE(flushed_dst);

    std::vector<u8> final_bl(bl_size, 0);
    memory_manager.ReadBlockUnsafe(dst_gpu, final_bl.data(), final_bl.size());
    std::vector<u8> final_linear(16 * 8 * 4, 0);
    Tegra::Texture::UnswizzleSubrect(final_linear, final_bl, 4, 16, 8, 1, 0, 0, 16, 8, 0, 0,
                                     16 * 4, false);
    for (u32 y = 0; y < 8; ++y) {
        for (u32 x = 0; x < 16; ++x) {
            const bool inside = (x >= 4 && x < 8 && y >= 2 && y < 6);
            const u8 expected = inside ? 0xEE : 0x77;
            const size_t off = (y * 16 + x) * 4;
            CHECK(final_linear[off] == expected);
        }
    }

    // Full-surface upload still uses SafeWrite (no flush on dst_dev).
    rasterizer.flushed_ranges.clear();
    std::vector<u8> full_src(16 * 8 * 4, 0x33);
    memory_manager.WriteBlockUnsafe(src_gpu, full_src.data(), full_src.size());
    call(0x410, 16 * 4);
    call(0x418, 16);
    call(0x41C, 8);
    call(0x720, 0);
    call(0x300, std::bit_cast<u32>(launch));
    bool flushed_dst_full = false;
    for (const auto& [addr, sz] : rasterizer.flushed_ranges) {
        if (addr == dst_dev) {
            flushed_dst_full = true;
        }
    }
    CHECK_FALSE(flushed_dst_full);
}

TEST_CASE("CopyBlockLinearToPitch clamps CPU remap height to surface extent and preserves row "
          "padding",
          "[video_core][d24s8_download]") {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory_manager(system, device_memory, 40, 1ULL << 34, 16);
    TrackingDmaRasterizer rasterizer;
    memory_manager.BindRasterizer(&rasterizer);
    Tegra::Engines::MaxwellDMA dma(memory_manager);
    dma.BindRasterizer(&rasterizer);

    constexpr GPUVAddr src_gpu = 0x500000ULL;
    constexpr GPUVAddr dst_gpu = 0x600000ULL;
    constexpr DAddr src_dev = 0x10080000ULL;
    constexpr DAddr dst_dev = 0x100A0000ULL;
    device_memory.KeepWrites(src_dev, 0x40000);
    memory_manager.Map(src_gpu, src_dev, 0x20000, Tegra::PTEKind::PITCH, false);
    memory_manager.Map(dst_gpu, dst_dev, 0x20000, Tegra::PTEKind::PITCH, false);

    // 4x4 RGBA/D24S8 block-linear source (origin_y = 2 -> only 2 rows exist in source),
    // but regs.line_count = 4 and dst pitch = 8 * 4 (4 texels of row padding).
    constexpr u32 src_w = 4;
    constexpr u32 src_h = 4;
    constexpr u32 origin_y = 2;
    constexpr u32 line_count = 4;
    constexpr u32 copy_w = 4;
    constexpr u32 dst_pitch = 8 * 4;
    constexpr u32 src_word = 0x11223344U;
    constexpr u32 sentinel_word = 0xAABBCCDDU;

    std::vector<u8> src_linear(src_w * src_h * 4);
    for (u32 i = 0; i < src_w * src_h; ++i) {
        std::memcpy(src_linear.data() + i * 4, &src_word, 4);
    }
    const size_t bl_size = Tegra::Texture::CalculateSize(true, 4, src_w, src_h, 1, 0, 0);
    std::vector<u8> src_bl(bl_size, 0);
    Tegra::Texture::SwizzleSubrect(src_bl, src_linear, 4, src_w, src_h, 1, 0, 0, src_w, src_h, 0, 0,
                                   src_w * 4, false);
    memory_manager.WriteBlockUnsafe(src_gpu, src_bl.data(), src_bl.size());

    std::vector<u8> dst_init(dst_pitch * line_count);
    for (size_t off = 0; off < dst_init.size(); off += 4) {
        std::memcpy(dst_init.data() + off, &sentinel_word, 4);
    }
    memory_manager.WriteBlockUnsafe(dst_gpu, dst_init.data(), dst_init.size());

    auto call = [&](u32 byte_offset, u32 value) {
        dma.CallMethod(system, byte_offset / 4, value, true);
    };
    call(0x400, static_cast<u32>(src_gpu >> 32));
    call(0x404, static_cast<u32>(src_gpu));
    call(0x408, static_cast<u32>(dst_gpu >> 32));
    call(0x40C, static_cast<u32>(dst_gpu));
    call(0x414, dst_pitch);
    call(0x418, copy_w);
    call(0x41C, line_count);

    // 4x1B RotateRight1 remap (D24S8 -> S8D24): 0x11223344 -> 0x22334411.
    using Swizzle = Tegra::Engines::MaxwellDMA::RemapConst::Swizzle;
    Tegra::Engines::MaxwellDMA::RemapConst remap{};
    remap.component_size_minus_one.Assign(0);
    remap.num_src_components_minus_one.Assign(3);
    remap.num_dst_components_minus_one.Assign(3);
    remap.dst_x.Assign(Swizzle::SRC_W);
    remap.dst_y.Assign(Swizzle::SRC_X);
    remap.dst_z.Assign(Swizzle::SRC_Y);
    remap.dst_w.Assign(Swizzle::SRC_Z);
    std::array<u32, 3> remap_words{};
    std::memcpy(remap_words.data(), &remap, sizeof(remap));
    call(0x708, remap_words[2]);

    // Source block-linear params: 0x728=block_size, 0x72C=width, 0x730=height, 0x734=depth,
    // 0x738=layer, 0x73C=origin (y<<16 | x).
    call(0x728, 0);
    call(0x72C, src_w);
    call(0x730, src_h);
    call(0x734, 1);
    call(0x738, 0);
    call(0x73C, origin_y << 16);

    Tegra::Engines::MaxwellDMA::LaunchDMA launch{};
    launch.multi_line_enable.Assign(1);
    launch.src_memory_layout.Assign(Tegra::Engines::MaxwellDMA::LaunchDMA::MemoryLayout::BLOCKLINEAR);
    launch.dst_memory_layout.Assign(Tegra::Engines::MaxwellDMA::LaunchDMA::MemoryLayout::PITCH);
    launch.remap_enable.Assign(1);
    call(0x300, std::bit_cast<u32>(launch));

    std::vector<u8> dst_after(dst_pitch * line_count);
    memory_manager.ReadBlockUnsafe(dst_gpu, dst_after.data(), dst_after.size());
    const u32 rotated_src = std::rotl(src_word, 8);
    for (u32 y = 0; y < line_count; ++y) {
        for (u32 x = 0; x < dst_pitch / 4; ++x) {
            u32 got{};
            std::memcpy(&got, dst_after.data() + y * dst_pitch + x * 4, 4);
            if (y < src_h - origin_y && x < copy_w) {
                CHECK(got == rotated_src);
            } else {
                // Both row padding (x >= copy_w, including final copied row) AND rows past the
                // clamped source extent (y >= src_h - origin_y) must keep sentinel_word untouched.
                CHECK(got == sentinel_word);
            }
        }
    }

}
