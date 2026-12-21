// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <exception>
#include <span>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/engine_upload.h"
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

struct UploadFixture {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    RecordingRasterizer rasterizer;
    Tegra::MemoryManager memory{system, device_memory, 40, 1ULL << 34, 16};
    Tegra::Engines::Upload::Registers regs{};
    Tegra::Engines::Upload::State state{memory, regs};

    explicit UploadFixture(bool native_partial, u32 line_length = 16, u32 line_count = 1) {
        memory.BindRasterizer(&rasterizer);
        regs.line_length_in = line_length;
        regs.line_count = line_count;
        regs.dest.address_high = static_cast<u32>(Gpu >> 32);
        regs.dest.address_low = static_cast<u32>(Gpu);
        regs.dest.pitch = 16;
        state.BindRasterizer(&rasterizer);
        state.SetNativePartialTransfers(native_partial);
        state.ProcessExec(true);
    }

    /// Every byte the rasterizer was asked to write, placed by address.
    std::vector<u8> Written() const {
        std::vector<u8> out(16, 0);
        for (const auto& write : rasterizer.writes) {
            for (size_t i = 0; i < write.bytes.size(); ++i) {
                out.at(write.address - Gpu + i) = write.bytes[i];
            }
        }
        return out;
    }
};

const std::vector<u8> Expected{0x11, 0, 0, 0, 0x22, 0, 0, 0, 0x33, 0, 0, 0, 0x44, 0, 0, 0};

} // namespace

TEST_CASE("A bulk inline upload after single words writes the single words too",
          "[video_core][inline_upload]") {
    UploadFixture upload{true};
    upload.state.ProcessData(0x11U, false);
    upload.state.ProcessData(0x22U, false);
    const std::array<u32, 2> rest{0x33, 0x44};
    upload.state.ProcessData(rest.data(), rest.size());
    CHECK(upload.Written() == Expected);
}

TEST_CASE("A bulk inline upload after single words writes the whole upload from its start",
          "[video_core][inline_upload]") {
    UploadFixture upload{false};
    upload.state.ProcessData(0x11U, false);
    upload.state.ProcessData(0x22U, false);
    const std::array<u32, 2> rest{0x33, 0x44};
    upload.state.ProcessData(rest.data(), rest.size());
    REQUIRE(upload.rasterizer.writes.size() == 1);
    CHECK(upload.rasterizer.writes[0].address == Gpu);
    CHECK(upload.Written() == Expected);
}

TEST_CASE("An inline upload split across two command lists is written once, whole",
          "[video_core][inline_upload]") {
    UploadFixture upload{false};
    const std::array<u32, 2> first{0x11, 0x22};
    upload.state.ProcessData(first.data(), first.size());
    // Half the upload: nothing may be written yet, nor read past these two words.
    CHECK(upload.rasterizer.writes.empty());
    const std::array<u32, 2> second{0x33, 0x44};
    upload.state.ProcessData(second.data(), second.size());
    REQUIRE(upload.rasterizer.writes.size() == 1);
    CHECK(upload.rasterizer.writes[0].address == Gpu);
    CHECK(upload.Written() == Expected);
}

TEST_CASE("An inline upload of a bulk call then single words is written once, whole",
          "[video_core][inline_upload]") {
    UploadFixture upload{false};
    const std::array<u32, 2> first{0x11, 0x22};
    upload.state.ProcessData(first.data(), first.size());
    upload.state.ProcessData(0x33U, false);
    upload.state.ProcessData(0x44U, true);
    REQUIRE(upload.rasterizer.writes.size() == 1);
    CHECK(upload.rasterizer.writes[0].address == Gpu);
    CHECK(upload.Written() == Expected);
}

TEST_CASE("An inline upload in one bulk call is written straight", "[video_core][inline_upload]") {
    UploadFixture upload{false};
    const std::array<u32, 4> all{0x11, 0x22, 0x33, 0x44};
    upload.state.ProcessData(all.data(), all.size());
    REQUIRE(upload.rasterizer.writes.size() == 1);
    CHECK(upload.Written() == Expected);
}

TEST_CASE("A word after an upload written whole from one bulk call writes nothing more",
          "[video_core][inline_upload]") {
    // Two lines of 8 bytes, written straight from one bulk call.
    UploadFixture upload{true, 8, 2};
    upload.regs.dest.pitch = 8;
    const std::array<u32, 4> all{0x11, 0x22, 0x33, 0x44};
    upload.state.ProcessData(all.data(), all.size());
    REQUIRE(upload.rasterizer.writes.size() == 2);
    // The registers now select native partial transfers, and one more word arrives.
    upload.regs.line_count = 1;
    upload.state.ProcessData(0x55U, true);
    CHECK(upload.rasterizer.writes.size() == 2);
    CHECK(upload.Written() == Expected);
}

TEST_CASE("A word after an upload written whole does not write it again",
          "[video_core][inline_upload]") {
    UploadFixture upload{false};
    const std::array<u32, 4> all{0x11, 0x22, 0x33, 0x44};
    upload.state.ProcessData(all.data(), all.size());
    upload.state.ProcessData(0x55U, true);
    REQUIRE(upload.rasterizer.writes.size() == 1);
    CHECK(upload.Written() == Expected);
}

TEST_CASE("An upload begun with native partial writes and completed without them is whole",
          "[video_core][inline_upload]") {
    UploadFixture upload{true};
    // A first upload of other words leaves them in the reused buffer.
    const std::array<u32, 4> dirty{0xAAAA'AAAA, 0xAAAA'AAAA, 0xAAAA'AAAA, 0xAAAA'AAAA};
    upload.state.ProcessData(dirty.data(), dirty.size());
    upload.state.ProcessExec(true);
    upload.rasterizer.writes.clear();

    const std::array<u32, 2> first{0x11, 0x22};
    upload.state.ProcessData(first.data(), first.size());
    upload.state.SetNativePartialTransfers(false);
    const std::array<u32, 2> second{0x33, 0x44};
    upload.state.ProcessData(second.data(), second.size());
    REQUIRE(upload.rasterizer.writes.size() == 2);
    // The last write is the whole upload, the words of the native write included.
    CHECK(upload.rasterizer.writes[1].address == Gpu);
    CHECK(upload.rasterizer.writes[1].bytes == Expected);
}

TEST_CASE("Single words after a partial write are written by the next last call",
          "[video_core][inline_upload]") {
    UploadFixture upload{false};
    upload.state.ProcessData(0x11U, false);
    upload.state.ProcessData(0x22U, true);
    upload.state.ProcessData(0x33U, false);
    upload.state.ProcessData(0x44U, false);
    // The upload is complete; this word adds nothing, but bytes 8..15 are still unwritten.
    upload.state.ProcessData(0x55U, true);
    REQUIRE(upload.rasterizer.writes.size() == 2);
    CHECK(upload.Written() == Expected);
}

TEST_CASE("A last call before an upload is complete writes only what was received",
          "[video_core][inline_upload]") {
    UploadFixture upload{false, 8, 2};
    upload.regs.dest.pitch = 8;
    upload.state.ProcessData(0x11U, true);
    REQUIRE(upload.rasterizer.writes.size() == 1);
    CHECK(upload.rasterizer.writes[0].address == Gpu);
    CHECK(upload.rasterizer.writes[0].bytes == std::vector<u8>{0x11, 0, 0, 0});
}

TEST_CASE("A bulk call before any exec writes nothing", "[video_core][inline_upload]") {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    RecordingRasterizer rasterizer;
    Tegra::MemoryManager memory{system, device_memory, 40, 1ULL << 34, 16};
    memory.BindRasterizer(&rasterizer);
    Tegra::Engines::Upload::Registers regs{};
    Tegra::Engines::Upload::State state{memory, regs};
    state.BindRasterizer(&rasterizer);
    const std::array<u32, 2> words{0x11, 0x22};
    state.ProcessData(words.data(), words.size());
    state.ProcessData(0x33U, true);
    CHECK(rasterizer.writes.empty());
}

TEST_CASE("Words collected without native partial writes are written first after a switch to them",
          "[video_core][inline_upload]") {
    UploadFixture upload{false};
    const std::array<u32, 2> first{0x11, 0x22};
    upload.state.ProcessData(first.data(), first.size());
    CHECK(upload.rasterizer.writes.empty());
    upload.state.SetNativePartialTransfers(true);
    const std::array<u32, 2> second{0x33, 0x44};
    upload.state.ProcessData(second.data(), second.size());
    REQUIRE(upload.rasterizer.writes.size() == 2);
    CHECK(upload.rasterizer.writes[0].address == Gpu);
    CHECK(upload.rasterizer.writes[1].address == Gpu + 8);
    CHECK(upload.Written() == Expected);
}

TEST_CASE("An upload whose size is not a multiple of 4 keeps its last bytes",
          "[video_core][inline_upload]") {
    UploadFixture upload{false, 6, 1};
    upload.state.ProcessData(0x11U, false);
    upload.state.ProcessData(0x0605'0022U, true);
    REQUIRE(upload.rasterizer.writes.size() == 1);
    CHECK(upload.rasterizer.writes[0].bytes == std::vector<u8>{0x11, 0, 0, 0, 0x22, 0});
}

TEST_CASE("An upload whose size does not fit in 32 bits writes nothing",
          "[video_core][inline_upload]") {
    UploadFixture upload{false, 0x1'0000, 0x1'0000};
    CHECK(upload.state.GetUploadSize() == 0);
    const std::array<u32, 4> words{0x11, 0x22, 0x33, 0x44};
    upload.state.ProcessData(words.data(), words.size());
    upload.state.ProcessData(0x55U, true);
    CHECK(upload.rasterizer.writes.empty());
}

TEST_CASE("Words past the end of an upload are ignored", "[video_core][inline_upload]") {
    SECTION("in one bulk call") {
        UploadFixture upload{false};
        const std::array<u32, 6> words{0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
        upload.state.ProcessData(words.data(), words.size());
        REQUIRE(upload.rasterizer.writes.size() == 1);
        CHECK(upload.rasterizer.writes[0].bytes == Expected);
    }
    SECTION("in a bulk call that completes collected words") {
        UploadFixture upload{false};
        upload.state.ProcessData(0x11U, false);
        const std::array<u32, 4> rest{0x22, 0x33, 0x44, 0x55};
        upload.state.ProcessData(rest.data(), rest.size());
        REQUIRE(upload.rasterizer.writes.size() == 1);
        CHECK(upload.rasterizer.writes[0].bytes == Expected);
    }
}

TEST_CASE("An upload that single words completed is written by the next bulk call",
          "[video_core][inline_upload]") {
    // No last call among the single words: the bulk call after them has no room left, and writes
    // the upload they completed.
    UploadFixture upload{false};
    upload.state.ProcessData(0x11U, false);
    upload.state.ProcessData(0x22U, false);
    upload.state.ProcessData(0x33U, false);
    upload.state.ProcessData(0x44U, false);
    CHECK(upload.rasterizer.writes.empty());
    const std::array<u32, 1> extra{0x99};
    upload.state.ProcessData(extra.data(), extra.size());
    REQUIRE(upload.rasterizer.writes.size() == 1);
    CHECK(upload.rasterizer.writes[0].address == Gpu);
    CHECK(upload.Written() == Expected);
    // Written once: another call without a new exec adds nothing.
    upload.state.ProcessData(extra.data(), extra.size());
    CHECK(upload.rasterizer.writes.size() == 1);
}

TEST_CASE("An upload of a size not a multiple of 4 that single words completed is written by the "
          "next bulk call",
          "[video_core][inline_upload]") {
    UploadFixture upload{false, 10};
    upload.state.ProcessData(0x11U, false);
    upload.state.ProcessData(0x22U, false);
    upload.state.ProcessData(0x33U, false);
    CHECK(upload.rasterizer.writes.empty());
    const std::array<u32, 1> extra{0x99};
    upload.state.ProcessData(extra.data(), extra.size());
    REQUIRE(upload.rasterizer.writes.size() == 1);
    CHECK(upload.rasterizer.writes[0].address == Gpu);
    const std::vector<u8> ten{0x11, 0, 0, 0, 0x22, 0, 0, 0, 0x33, 0};
    CHECK(upload.rasterizer.writes[0].bytes == ten);
}

TEST_CASE("An upload partly written by a last call, then completed by single words, is written "
          "whole by the next bulk call",
          "[video_core][inline_upload]") {
    UploadFixture upload{false};
    upload.state.ProcessData(0x11U, true);
    REQUIRE(upload.rasterizer.writes.size() == 1);
    upload.state.ProcessData(0x22U, false);
    upload.state.ProcessData(0x33U, false);
    upload.state.ProcessData(0x44U, false);
    CHECK(upload.rasterizer.writes.size() == 1);
    const std::array<u32, 1> extra{0x99};
    upload.state.ProcessData(extra.data(), extra.size());
    // Without native partial writes an upload is written from its start: the first word, written
    // by the last call, is written again here with the same bytes.
    REQUIRE(upload.rasterizer.writes.size() == 2);
    CHECK(upload.rasterizer.writes[1].address == Gpu);
    CHECK(upload.rasterizer.writes[1].bytes == Expected);
    CHECK(upload.Written() == Expected);
    upload.state.ProcessData(extra.data(), extra.size());
    CHECK(upload.rasterizer.writes.size() == 2);
}

TEST_CASE("With native partial writes, an upload that single words completed is written once by "
          "the next bulk call",
          "[video_core][inline_upload]") {
    UploadFixture upload{true};
    upload.state.ProcessData(0x11U, false);
    upload.state.ProcessData(0x22U, false);
    upload.state.ProcessData(0x33U, false);
    upload.state.ProcessData(0x44U, false);
    const std::array<u32, 1> extra{0x99};
    upload.state.ProcessData(extra.data(), extra.size());
    upload.state.ProcessData(extra.data(), extra.size());
    // Each byte of the upload written exactly once, and nothing past it.
    std::vector<int> times(16, 0);
    for (const auto& write : upload.rasterizer.writes) {
        for (size_t i = 0; i < write.bytes.size(); ++i) {
            ++times.at(write.address - Gpu + i);
        }
    }
    CHECK(std::ranges::all_of(times, [](int count) { return count == 1; }));
    CHECK(upload.Written() == Expected);
}

TEST_CASE("A second bulk call without a new exec is dropped", "[video_core][inline_upload]") {
    UploadFixture upload{false};
    const std::array<u32, 4> words{0x11, 0x22, 0x33, 0x44};
    upload.state.ProcessData(words.data(), words.size());
    const std::array<u32, 4> again{0x99, 0x99, 0x99, 0x99};
    upload.state.ProcessData(again.data(), again.size());
    REQUIRE(upload.rasterizer.writes.size() == 1);
    CHECK(upload.Written() == Expected);
}

TEST_CASE("Data before any exec writes nothing, whatever the registers hold",
          "[video_core][inline_upload]") {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    RecordingRasterizer rasterizer;
    Tegra::MemoryManager memory{system, device_memory, 40, 1ULL << 34, 16};
    memory.BindRasterizer(&rasterizer);
    Tegra::Engines::Upload::Registers regs{};
    regs.line_length_in = 16;
    regs.line_count = 1;
    regs.dest.address_high = static_cast<u32>(Gpu >> 32);
    regs.dest.address_low = static_cast<u32>(Gpu);
    regs.dest.pitch = 16;
    Tegra::Engines::Upload::State state{memory, regs};
    state.BindRasterizer(&rasterizer);
    const std::array<u32, 4> words{0x11, 0x22, 0x33, 0x44};
    state.ProcessData(words.data(), words.size());
    state.ProcessData(0x55U, true);
    CHECK(rasterizer.writes.empty());
}
