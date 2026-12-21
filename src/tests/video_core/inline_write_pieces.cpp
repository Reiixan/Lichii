// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <exception>
#include <span>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/inline_write_pieces.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"

namespace {

class RecordingRasterizer final : public VideoCore::RasterizerInterface {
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
    void FlushRegion(DAddr, u64, VideoCommon::CacheType) override {}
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
        std::terminate();
    }
    void AccelerateInlineToMemory(GPUVAddr address, size_t size,
                                  std::span<const u8> memory) override {
        writes.push_back({address, std::vector<u8>(memory.begin(), memory.begin() + size)});
    }

    struct Write {
        GPUVAddr address;
        std::vector<u8> bytes;
    };
    std::vector<Write> writes;
};

constexpr GPUVAddr Gpu = 0x1'0000'0000ULL;

std::vector<std::pair<GPUVAddr, std::vector<u8>>> Pieces(const Tegra::MemoryManager& memory,
                                                         GPUVAddr address,
                                                         std::span<const u8> bytes, bool& split) {
    std::vector<std::pair<GPUVAddr, std::vector<u8>>> pieces;
    split = VideoCommon::SplitInlineWrite(memory, address, bytes.size(), bytes.data(),
                                          [&](GPUVAddr piece_address, std::span<const u8> piece) {
                                              pieces.emplace_back(
                                                  piece_address,
                                                  std::vector<u8>(piece.begin(), piece.end()));
                                          });
    return pieces;
}

} // namespace

TEST_CASE("An inline write across device-discontiguous pages splits at the page",
          "[video_core][inline_upload]") {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    RecordingRasterizer rasterizer;
    Tegra::MemoryManager memory{system, device_memory, 40, 1ULL << 34, 16};
    memory.BindRasterizer(&rasterizer);

    // Two GPU pages next to each other, mapped to device pages that are not.
    memory.Map(Gpu, 0x10000, 0x1000, Tegra::PTEKind::PITCH, false);
    memory.Map(Gpu + 0x1000, 0x30000, 0x1000, Tegra::PTEKind::PITCH, false);

    const std::array<u8, 8> bytes{1, 2, 3, 4, 5, 6, 7, 8};
    bool split{};
    const auto pieces = Pieces(memory, Gpu + 0x1000 - 4, bytes, split);
    REQUIRE(split);
    REQUIRE(pieces.size() == 2);
    CHECK(pieces[0].first == Gpu + 0x1000 - 4);
    CHECK(pieces[0].second == std::vector<u8>{1, 2, 3, 4});
    CHECK(pieces[1].first == Gpu + 0x1000);
    CHECK(pieces[1].second == std::vector<u8>{5, 6, 7, 8});
}

TEST_CASE("An inline write over an unmapped gap gives the gap as a piece too",
          "[video_core][inline_upload]") {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    RecordingRasterizer rasterizer;
    Tegra::MemoryManager memory{system, device_memory, 40, 1ULL << 34, 16};
    memory.BindRasterizer(&rasterizer);

    // Mapped, unmapped, mapped.
    memory.Map(Gpu, 0x10000, 0x1000, Tegra::PTEKind::PITCH, false);
    memory.Map(Gpu + 0x2000, 0x30000, 0x1000, Tegra::PTEKind::PITCH, false);

    std::vector<u8> bytes(0x1000 + 8);
    for (size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<u8>(i);
    }
    bool split{};
    const auto pieces = Pieces(memory, Gpu + 0x1000 - 4, bytes, split);
    REQUIRE(split);
    REQUIRE(pieces.size() == 3);
    CHECK(pieces[0].first == Gpu + 0x1000 - 4);
    CHECK(pieces[0].second.size() == 4);
    CHECK(pieces[1].first == Gpu + 0x1000);
    CHECK(pieces[1].second.size() == 0x1000);
    CHECK(pieces[1].second.front() == bytes[4]);
    CHECK(pieces[2].first == Gpu + 0x2000);
    CHECK(pieces[2].second == std::vector<u8>(bytes.end() - 4, bytes.end()));
}

TEST_CASE("An inline write over unmapped pages only is one piece", "[video_core][inline_upload]") {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    RecordingRasterizer rasterizer;
    Tegra::MemoryManager memory{system, device_memory, 40, 1ULL << 34, 16};
    memory.BindRasterizer(&rasterizer);

    const std::array<u8, 8> bytes{1, 2, 3, 4, 5, 6, 7, 8};
    bool split{};
    const auto pieces = Pieces(memory, Gpu + 0x1000 - 4, bytes, split);
    REQUIRE(split);
    REQUIRE(pieces.size() == 1);
    CHECK(pieces[0].first == Gpu + 0x1000 - 4);
    CHECK(pieces[0].second == std::vector<u8>(bytes.begin(), bytes.end()));
}

TEST_CASE("An inline write that wraps the address space is not split",
          "[video_core][inline_upload]") {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    RecordingRasterizer rasterizer;
    Tegra::MemoryManager memory{system, device_memory, 40, 1ULL << 34, 16};
    memory.BindRasterizer(&rasterizer);

    // The caller handles it whole, as before the split: no piece may be lost.
    const std::array<u8, 8> bytes{};
    bool split{true};
    CHECK(Pieces(memory, ~GPUVAddr{0} - 3, bytes, split).empty());
    CHECK_FALSE(split);
}

TEST_CASE("An inline write within device-contiguous pages is not split",
          "[video_core][inline_upload]") {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    RecordingRasterizer rasterizer;
    Tegra::MemoryManager memory{system, device_memory, 40, 1ULL << 34, 16};
    memory.BindRasterizer(&rasterizer);
    memory.Map(Gpu, 0x10000, 0x2000, Tegra::PTEKind::PITCH, false);

    const std::array<u8, 8> bytes{};
    bool split{true};
    // Across the page boundary, but the device pages follow each other.
    CHECK(Pieces(memory, Gpu + 0x1000 - 4, bytes, split).empty());
    CHECK_FALSE(split);
    // Inside one page.
    split = true;
    CHECK(Pieces(memory, Gpu + 0x10, bytes, split).empty());
    CHECK_FALSE(split);
}
