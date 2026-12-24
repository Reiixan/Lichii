// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

#include "common/common_types.h"

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

namespace JitTest {

namespace A64 = Dynarmic::A64;
using Vector = A64::Vector;

inline constexpr u32 Svc0 = 0xD4000001;

inline void EnableCodegenOptions(A64::UserConfig& config) {
    config.spill_to_free_gpr = true;
    config.scratch_copy_to_free_reg = true;
    config.elide_redundant_zext = true;
    config.fp_memory_in_xmm = true;
    config.fold_address_offsets = true;
    config.omit_block_frame = true;
    config.fast_dispatch_table_bits = 16;
    config.fast_dispatch_set_associative = true;
    config.rsb_size = 32;
    config.compact_block_exits = true;
    config.far_code = true;
    config.reuse_host_flags = true;
    config.halt_check_on_back_edges = true;
    config.host_call_return = true;
}

/// Memory is a map with a pattern for unwritten bytes; code outside the block is SVC #0, which
/// stops the run (there is no cycle counter to do it).
class BlockEnv : public A64::UserCallbacks {
public:
    A64::Jit* jit = nullptr;
    std::vector<u32> code;
    u64 code_start = 0;
    std::map<u64, u8> memory;

    std::optional<std::uint32_t> MemoryReadCode(u64 vaddr) override {
        return vaddr - code_start < code.size() * 4 ? code[(vaddr - code_start) / 4] : Svc0;
    }
    u64 MemoryRead(u64 vaddr, size_t size) override {
        u64 value = 0;
        for (size_t i = 0; i < size; ++i) {
            const auto it = memory.find(vaddr + i);
            value |= u64(it != memory.end() ? it->second : u8(vaddr + i)) << (8 * i);
        }
        return value;
    }
    Vector MemoryRead128(u64 vaddr) override {
        return {MemoryRead(vaddr, 8), MemoryRead(vaddr + 8, 8)};
    }
    void MemoryWrite(u64 vaddr, u64 value, size_t size) override {
        for (size_t i = 0; i < size; ++i) {
            memory[vaddr + i] = u8(value >> (8 * i));
        }
    }
    void MemoryWrite128(u64 vaddr, Vector value) override {
        MemoryWrite(vaddr, value[0], 8);
        MemoryWrite(vaddr + 8, value[1], 8);
    }
    void CallSVC(std::uint32_t) override { jit->HaltExecution(); }
    void ExceptionRaised(u64, A64::Exception) override {}
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return 0; }
    u64 GetCNTPCT() override { return 0; }
};
} // namespace JitTest
