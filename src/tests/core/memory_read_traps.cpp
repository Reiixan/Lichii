// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>
#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

void SetupProcessMemory(Core::System& system, Kernel::KProcess& process, u64 vaddr, u64 size,
                        u64 dram_offset, bool enable_fastmem = false) {
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(20, 12);
    auto& memory = process.GetMemory();
    memory.SetCurrentPageTable(process);
    if (enable_fastmem) {
        table.fastmem_arena = system.DeviceMemory().buffer.VirtualBasePointer();
    }
    memory.MapMemoryRegion(table, vaddr, size, Core::DramMemoryMap::Base + dram_offset,
                           Common::MemoryPermission::ReadWrite, false);
}

} // namespace

TEST_CASE("Memory preserves armed software read traps across uncache and recache", "[core]") {
    ScopedSystemTestContext context;
    const bool prev_reactive = Settings::values.use_reactive_flushing.GetValue();
    const bool prev_force = Settings::values.force_reactive_flushing;
    const auto prev_backend = Settings::values.cpu_backend.GetValue();
    SCOPE_EXIT {
        Settings::values.use_reactive_flushing.SetValue(prev_reactive);
        Settings::values.force_reactive_flushing = prev_force;
        Settings::values.cpu_backend.SetValue(prev_backend);
    };
    Settings::values.use_reactive_flushing.SetValue(true);
    Settings::values.force_reactive_flushing = false;
    Settings::values.cpu_backend.SetValue(Settings::CpuBackend::Dynarmic);

    Core::System system;
    system.Initialize();
    Kernel::KProcess process{system.Kernel()};
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };

    constexpr u64 base = 0x4000;
    constexpr u64 page_size = Core::Memory::LICHII_PAGESIZE;
    SetupProcessMemory(system, process, base, page_size * 2, 0x10000);
    auto& memory = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();

    memory.RasterizerMarkRegionCached(base, page_size * 2, true);
    memory.RasterizerArmReadTraps(base + page_size, page_size);
    REQUIRE_FALSE(memory.IsReadTrapArmed(base, page_size));
    REQUIRE(memory.IsReadTrapArmed(base + page_size, page_size));

    // Temporarily uncaching (e.g. when a CPU write untracks the page) must not discard armed read
    // traps for GPU-modified data that has not been downloaded yet.
    memory.RasterizerMarkRegionCached(base, page_size * 2, false);
    memory.RasterizerMarkRegionCached(base, page_size * 2, true);
    REQUIRE_FALSE(memory.IsReadTrapArmed(base, page_size));
    REQUIRE(memory.IsReadTrapArmed(base + page_size, page_size));

    // Unmapping the guest VMA itself still forgets armed read traps.
    memory.UnmapRegion(table, base, page_size * 2, false);
    REQUIRE_FALSE(memory.IsReadTrapArmed(base + page_size, page_size));
}

TEST_CASE("Memory preserves armed hardware read traps and page protection across uncache/recache",
          "[core]") {
    ScopedSystemTestContext context;
    const bool prev_reactive = Settings::values.use_reactive_flushing.GetValue();
    const bool prev_force = Settings::values.force_reactive_flushing;
    const auto prev_backend = Settings::values.cpu_backend.GetValue();
    const bool prev_fastmem = Settings::values.cpuopt_fastmem.GetValue();
    SCOPE_EXIT {
        Settings::values.use_reactive_flushing.SetValue(prev_reactive);
        Settings::values.force_reactive_flushing = prev_force;
        Settings::values.cpu_backend.SetValue(prev_backend);
        Settings::values.cpuopt_fastmem.SetValue(prev_fastmem);
    };
    Settings::values.use_reactive_flushing.SetValue(false);
    Settings::values.force_reactive_flushing = false;
    Settings::values.cpu_backend.SetValue(Settings::CpuBackend::Dynarmic);
    Settings::values.cpuopt_fastmem.SetValue(true);

    Core::System system;
    system.Initialize();
    Kernel::KProcess process{system.Kernel()};
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };

    constexpr u64 base = 0x4000;
    constexpr u64 page_size = Core::Memory::LICHII_PAGESIZE;
    SetupProcessMemory(system, process, base, page_size * 2, 0x20000, true);
    auto& memory = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    REQUIRE(table.fastmem_arena != nullptr);

    memory.RasterizerMarkRegionCached(base, page_size * 2, true);
    memory.RasterizerArmReadTraps(base + page_size, page_size);
    REQUIRE_FALSE(memory.IsReadTrapArmed(base, page_size));
    REQUIRE(memory.IsReadTrapArmed(base + page_size, page_size));
    REQUIRE_FALSE(memory.CanBridgeCachedProtection());

    memory.RasterizerMarkRegionCached(base, page_size * 2, false);
    memory.RasterizerMarkRegionCached(base, page_size * 2, true);
    REQUIRE_FALSE(memory.IsReadTrapArmed(base, page_size));
    REQUIRE(memory.IsReadTrapArmed(base + page_size, page_size));

#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mbi0{};
    MEMORY_BASIC_INFORMATION mbi1{};
    REQUIRE(VirtualQuery(table.fastmem_arena + base, &mbi0, sizeof(mbi0)) == sizeof(mbi0));
    REQUIRE(VirtualQuery(table.fastmem_arena + base + page_size, &mbi1, sizeof(mbi1)) ==
            sizeof(mbi1));
    REQUIRE((mbi0.Protect & 0xFF) == PAGE_READONLY);
    REQUIRE((mbi1.Protect & 0xFF) == PAGE_NOACCESS);
#endif

    memory.UnmapRegion(table, base, page_size * 2, false);
    REQUIRE_FALSE(memory.IsReadTrapArmed(base + page_size, page_size));
    REQUIRE(memory.CanBridgeCachedProtection());
}
