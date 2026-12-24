// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "jit_codegen_test_env.h"

namespace {

using namespace Dynarmic;
using namespace JitTest;

enum class Memory { Callbacks, PageTable, UnmappedPageTable };

TEST_CASE("Scalar floating-point loads and stores move only their own bits", "[jit_codegen_options][fp_memory]") {
    constexpr u64 Load = 0x3000;
    constexpr u64 Store = 0x3100;
    constexpr size_t PageSize = 0x1000;
    constexpr size_t Pages = 16;

    for (const bool options : {false, true}) {
        for (const Memory kind : {Memory::Callbacks, Memory::PageTable, Memory::UnmappedPageTable}) {
            CAPTURE(options, static_cast<int>(kind));
            BlockEnv env;
            ExclusiveMonitor monitor{1};
            std::vector<u8> page(PageSize);
            for (size_t i = 0; i < PageSize; ++i) {
                page[i] = static_cast<u8>(i); // The pattern BlockEnv reads
            }
            std::array<void*, Pages> page_table{};
            A64::UserConfig cfg{};
            cfg.callbacks = &env;
            cfg.global_monitor = &monitor;
            cfg.enable_cycle_counting = false;
            if (options) {
                EnableCodegenOptions(cfg);
            }
            if (kind != Memory::Callbacks) {
                cfg.page_table = page_table.data();
                cfg.page_table_address_space_bits = 16;
                if (kind == Memory::PageTable) {
                    page_table[Load / PageSize] = page.data();
                }
            }
            A64::Jit jit{cfg};
            env.jit = &jit;
            env.code_start = 0x1000;
            env.code = {
                0xBD400400, // ldr s0, [x0, #4]
                0xFD400401, // ldr d1, [x0, #8]
                0x2D420C02, // ldp s2, s3, [x0, #16]
                0x6D421404, // ldp d4, d5, [x0, #32]
                0x3DC0100A, // ldr q10, [x0, #64]
                0x0EA18486, // add v6.2s, v4.2s, v1.2s
                0x4EE58447, // add v7.2d, v2.2d, v5.2d
                0x4EA31C68, // mov v8.16b, v3.16b
                0x0E31B94B, // addv b11, v10.8b
                0xBD000020, // str s0, [x1]
                0xFD000424, // str d4, [x1, #8]
                0x2D020C2A, // stp s10, s3, [x1, #16]
                0x6D02142C, // stp d12, d5, [x1, #32]
                Svc0,
            };
            for (size_t i = 0; i < 32; ++i) {
                jit.SetVector(i, Vector{0xA5A5'A5A5'0000'0000 + i, ~u64{0}});
            }
            jit.SetRegister(0, Load);
            jit.SetRegister(1, Store);
            jit.SetPC(env.code_start);
            jit.Run();

            const auto loaded = [](u64 offset, size_t size) {
                u64 value = 0;
                for (size_t i = 0; i < size; ++i) {
                    value |= u64{static_cast<u8>(offset + i)} << (8 * i);
                }
                return value;
            };
            const auto stored = [&](u64 offset, size_t size) {
                u64 value = 0;
                for (size_t i = 0; i < size; ++i) {
                    const u64 vaddr = Store + offset + i;
                    const u8 byte = kind == Memory::PageTable ? page[vaddr % PageSize] : env.memory.at(vaddr);
                    value |= u64{byte} << (8 * i);
                }
                return value;
            };
            const auto add_2s = [](u64 a, u64 b) {
                return u64{static_cast<u32>(a) + static_cast<u32>(b)} |
                       u64{static_cast<u32>(a >> 32) + static_cast<u32>(b >> 32)} << 32;
            };
            CHECK(jit.GetVector(0) == Vector{loaded(4, 4), 0});
            CHECK(jit.GetVector(1) == Vector{loaded(8, 8), 0});
            CHECK(jit.GetVector(2) == Vector{loaded(16, 4), 0});
            CHECK(jit.GetVector(3) == Vector{loaded(20, 4), 0});
            CHECK(jit.GetVector(4) == Vector{loaded(32, 8), 0});
            CHECK(jit.GetVector(5) == Vector{loaded(40, 8), 0});
            CHECK(jit.GetVector(6) == Vector{add_2s(loaded(32, 8), loaded(8, 8)), 0});
            CHECK(jit.GetVector(7) == Vector{loaded(16, 4) + loaded(40, 8), 0});
            CHECK(jit.GetVector(8) == Vector{loaded(20, 4), 0});
            CHECK(jit.GetVector(10) == Vector{loaded(64, 8), loaded(72, 8)});
            CHECK(jit.GetVector(11) == Vector{static_cast<u8>(8 * 64 + 28), 0}); // Bytes 64 to 71 only
            CHECK(stored(0, 4) == loaded(4, 4));
            CHECK(stored(8, 8) == loaded(32, 8));
            CHECK(stored(16, 4) == loaded(64, 4));
            CHECK(stored(20, 4) == loaded(20, 4));
            CHECK(stored(32, 8) == 0xA5A5'A5A5'0000'000C);
            CHECK(stored(40, 8) == loaded(40, 8));
            if (kind == Memory::PageTable) {
                CHECK(env.memory.empty());
                CHECK(page[(Store + 4) % PageSize] == u8{4});
            } else {
                CHECK(env.memory.size() == 4 + 8 + 8 + 16);
            }
        }
    }
}

} // namespace
