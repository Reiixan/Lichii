// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>

#include <catch2/catch_test_macros.hpp>

#include "video_core/dirty_flags.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/accelerated_swizzle.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/util.h"

namespace {
using Tegra::Engines::Maxwell3D;
using Tegra::Engines::MaxwellDMA;
using VideoCommon::ImageInfo;
using VideoCommon::ImageType;
using VideoCore::Surface::PixelFormat;

constexpr u32 DstOriginPackedMethod = 0x720 / sizeof(u32);
constexpr u32 SrcOriginPackedMethod = 0x73C / sizeof(u32);
constexpr u32 SrcOriginXMethod = 0x744 / sizeof(u32);
constexpr u32 SrcOriginYMethod = 0x748 / sizeof(u32);
constexpr u32 DstOriginXMethod = 0x74C / sizeof(u32);
constexpr u32 DstOriginYMethod = 0x750 / sizeof(u32);
} // namespace

TEST_CASE("MaxwellDMA WriteRegister mirrors packed 16-bit and Ampere 32-bit origins",
          "[video_core][dma]") {
    std::array<u32, MaxwellDMA::RegisterCount> regs{};

    // Writing packed 0x720 updates dst_origin_x/y (0x74C/0x750).
    MaxwellDMA::WriteRegister(regs, DstOriginPackedMethod, (240U << 16) | 512U);
    CHECK(regs[DstOriginXMethod] == 512U);
    CHECK(regs[DstOriginYMethod] == 240U);

    // Writing Ampere 32-bit 0x74C/0x750 updates both 32-bit fields and packed low 16 bits.
    MaxwellDMA::WriteRegister(regs, DstOriginXMethod, 70000U);
    MaxwellDMA::WriteRegister(regs, DstOriginYMethod, 1280U);
    CHECK(regs[DstOriginXMethod] == 70000U);
    CHECK(regs[DstOriginYMethod] == 1280U);
    CHECK((regs[DstOriginPackedMethod] & 0xFFFFU) == (70000U & 0xFFFFU));
    CHECK((regs[DstOriginPackedMethod] >> 16) == 1280U);

    // Same mirroring for source origins (0x73C <-> 0x744/0x748).
    MaxwellDMA::WriteRegister(regs, SrcOriginPackedMethod, (64U << 16) | 128U);
    CHECK(regs[SrcOriginXMethod] == 128U);
    CHECK(regs[SrcOriginYMethod] == 64U);

    MaxwellDMA::WriteRegister(regs, SrcOriginXMethod, 1024U);
    MaxwellDMA::WriteRegister(regs, SrcOriginYMethod, 768U);
    CHECK(regs[SrcOriginXMethod] == 1024U);
    CHECK(regs[SrcOriginYMethod] == 768U);
    CHECK((regs[SrcOriginPackedMethod] & 0xFFFFU) == 1024U);
    CHECK((regs[SrcOriginPackedMethod] >> 16) == 768U);
}

TEST_CASE("MaxwellDMA SyncLegacyOrigins populates zeroed 32-bit origins without clobbering set ones",
          "[video_core][dma]") {
    std::array<u32, MaxwellDMA::RegisterCount> regs{};
    regs[DstOriginPackedMethod] = (96U << 16) | 320U;
    regs[SrcOriginPackedMethod] = (48U << 16) | 160U;
    MaxwellDMA::SyncLegacyOrigins(regs);
    CHECK(regs[DstOriginXMethod] == 320U);
    CHECK(regs[DstOriginYMethod] == 96U);
    CHECK(regs[SrcOriginXMethod] == 160U);
    CHECK(regs[SrcOriginYMethod] == 48U);

    // Explicit 32-bit origins (>16-bit) must be preserved across SyncLegacyOrigins.
    regs[DstOriginXMethod] = 80000U;
    regs[DstOriginYMethod] = 4096U;
    MaxwellDMA::SyncLegacyOrigins(regs);
    CHECK(regs[DstOriginXMethod] == 80000U);
    CHECK(regs[DstOriginYMethod] == 4096U);
}

TEST_CASE("DMA texture copy helpers use 32-bit ImageOperand origins",
          "[video_core][dma][texture_cache]") {
    Tegra::DMA::ImageOperand operand{};
    operand.bytes_per_pixel = 1;
    operand.params.block_size.height.Assign(4);
    operand.params.width = 2048;
    operand.params.height = 2048;
    operand.params.depth = 1;
    operand.params.layer = 0;
    operand.params.origin.x.Assign(0);
    operand.params.origin.y.Assign(0);
    operand.origin_x = 128;
    operand.origin_y = 64;

    CHECK(operand.OriginX() == 128U);
    CHECK(operand.OriginY() == 64U);

    Tegra::DMA::ImageCopy copy_info{.length_x = 32, .length_y = 16};
    Tegra::DMA::BufferOperand buf_op{.pitch = 32, .width = 32, .height = 16, .address = 0x100000};
    const auto copy = VideoCommon::MakeDmaBufferImageCopy(PixelFormat::R8_UNORM, 0, 0, copy_info,
                                                          buf_op, operand);
    CHECK(copy.image_offset.x == 128);
    CHECK(copy.image_offset.y == 64);
    CHECK(copy.image_extent.width == 32U);
    CHECK(copy.image_extent.height == 16U);

    ImageInfo info{};
    info.format = PixelFormat::R8_UNORM;
    info.type = ImageType::e2D;
    info.size = {2048, 2048, 1};
    info.block = {0, 4, 0};
    info.resources.levels = 1;
    info.resources.layers = 1;
    CHECK(VideoCommon::IsDmaBlockLayoutCompatible(info, 0, operand));
}

TEST_CASE("Maxwell3D rt_layer register dirties RenderTargets and RenderTargetControl",
          "[video_core][texture_cache]") {
    Maxwell3D::DirtyState::Tables tables{};
    VideoCommon::Dirty::SetupDirtyFlags(tables);
    const std::size_t rt_layer_index = MAXWELL3D_REG_INDEX(rt_layer);
    CHECK(tables[0][rt_layer_index] == VideoCommon::Dirty::RenderTargets);
    CHECK(tables[1][rt_layer_index] == VideoCommon::Dirty::RenderTargetControl);
}

TEST_CASE("BlockLinearSwizzle2DParams matches Switch 2 native R16_FLOAT render target layout",
          "[video_core][texture_cache]") {
    ImageInfo info{};
    info.format = PixelFormat::R16_FLOAT;
    info.type = ImageType::e2D;
    info.size = {1920, 1152, 1};
    info.block = {0, 4, 0};
    info.resources.levels = 1;
    info.resources.layers = 1;
    info.native_tiling = true;
    info.layer_stride = 0x438000;

    const auto swizzles = VideoCommon::FullUploadSwizzles(info);
    REQUIRE(swizzles.size() == 1);
    const auto params = VideoCommon::Accelerated::MakeBlockLinearSwizzle2DParams(swizzles[0], info);
    CHECK(params.bytes_per_block_log2 == 1U);
    CHECK(params.block_height == 4U);
    CHECK(params.block_height_mask == 15U);
    CHECK(params.native_tiling == 1U);
    // 1920 * 2 bytes = 3840 bytes = 60 GOBs wide; 60 * 512 * 16 = 491520 bytes per block row.
    CHECK(params.block_size == 60U * 512U * 16U);
    CHECK(params.layer_stride == 0x438000U);
}
