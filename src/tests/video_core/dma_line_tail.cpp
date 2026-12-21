// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <memory>
#include <optional>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/page_table.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/gpu.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/pte_kind.h"
#include "video_core/renderer_null/null_rasterizer.h"

namespace {
using Tegra::Engines::MaxwellDMA;

/// Guest memory at device 0x10000 (0x40000 bytes), mapped for the GPU twice: pitch at 0x100000
/// and block linear at 0x200000.
struct DmaFixture {
    static constexpr GPUVAddr Pitch = 0x100000;
    static constexpr GPUVAddr BlockLinear = 0x200000;

    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    std::optional<Tegra::MemoryManager> memory;
    std::unique_ptr<Kernel::KProcess> process;
    Core::Asid asid{};
    u8* bytes{};

    DmaFixture() {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(24, 12);
        bytes = physical.GetPointerFromRaw<u8>(0x10000);
        std::memset(bytes, 0, 0x40000);
        for (u64 page = 0; page < 64; ++page) {
            table.entries.GetAndFault(0x10 + page)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(bytes) - 0x10000);
        }
        process->GetMemory().SetCurrentPageTable(*process);
        asid = device.RegisterProcess(&process->GetMemory());
        device.BindInterface(&rasterizer);
        device.Map(0x10000, 0x10000, 0x40000, asid);
        memory.emplace(system, device, 32, 1ULL << 31, 16);
        memory->BindRasterizer(&rasterizer);
        memory->Map(Pitch, 0x10000, 0x10000, Tegra::PTEKind::PITCH, true);
        memory->Map(BlockLinear, 0x20000, 0x10000, Tegra::PTEKind::GENERIC_16BX2, true);
    }
    ~DmaFixture() {
        memory.reset();
        device.Unmap(0x10000, 0x40000);
        device.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }

    /// Host bytes behind a GPU address of either mapping.
    u8* Bytes(GPUVAddr address) {
        return address >= BlockLinear ? bytes + 0x10000 + (address - BlockLinear)
                                      : bytes + (address - Pitch);
    }

    /// A one-line, non-remapped copy, as a 1D DMA launch with no semaphore.
    void Copy(GPUVAddr source, GPUVAddr destination, u32 length) {
        MaxwellDMA dma{*memory};
        dma.BindRasterizer(&rasterizer);
        // The registers, by method: offset_in and offset_out (upper, lower), line_length_in and
        // line_count, at bytes 0x400 to 0x41c.
        const auto set = [&](u32 byte_offset, u32 value) {
            dma.CallMethod(system, byte_offset / 4, value, true);
        };
        set(0x400, static_cast<u32>(source >> 32));
        set(0x404, static_cast<u32>(source));
        set(0x408, static_cast<u32>(destination >> 32));
        set(0x40c, static_cast<u32>(destination));
        set(0x418, length);
        set(0x41c, 1);
        // Non-pipelined, one line, no remap, semaphore or interrupt. The 1D path takes the layouts
        // from the page kinds, not from the launch.
        constexpr u32 launch =
            static_cast<u32>(MaxwellDMA::LaunchDMA::DataTransferType::NON_PIPELINED);
        dma.CallMethod(system, MaxwellDMA::LaunchDmaMethod, launch, true);
    }
};
} // Anonymous namespace

TEST_CASE("A 1D DMA copy between pitch and block linear writes only its length",
          "[video_core][dma]") {
    // The 1D copy between a pitch and a block linear page moves 16 bytes at a time. A length
    // that isn't a multiple of 16 must not write the rest of the last 16 bytes.
    DmaFixture f;
    const bool to_block_linear = GENERATE(true, false);
    const u32 length = GENERATE(16U, 20U, 31U, 33U);
    CAPTURE(to_block_linear, length);
    const GPUVAddr source = to_block_linear ? DmaFixture::Pitch : DmaFixture::BlockLinear;
    const GPUVAddr destination = to_block_linear ? DmaFixture::BlockLinear : DmaFixture::Pitch;
    std::memset(f.Bytes(source), 0xab, 0x200);
    std::memset(f.Bytes(destination), 0xee, 0x200);
    f.Copy(source, destination, length);
    const auto copied = std::ranges::count(f.Bytes(destination), f.Bytes(destination) + 0x200,
                                           u8{0xab});
    CHECK(copied == length);
}
