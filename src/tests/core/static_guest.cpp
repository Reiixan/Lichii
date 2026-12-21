// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <optional>
#include <span>

#include <catch2/catch_test_macros.hpp>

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

namespace {

using namespace Dynarmic;

constexpr std::array<u64, 2> Bases{0x0800'0000, 0x1'0800'0000};
constexpr u64 Data = 0x8000;
constexpr std::array<u64, 4> InitialMemory{0x7FFF'FFFF'FFFF'FFFF};
constexpr u64 StackTop = Data + sizeof(InitialMemory);
constexpr u64 TailOffset = 0x1000;
constexpr std::array<u32, 3> IndirectTail{0xF84107E4, 0x9A847485, 0xD4000041};

struct Expected {
    std::array<u64, 31> regs{};
    std::array<A64::Vector, 32> vectors{};
    std::array<u64, 4> memory = InitialMemory;
    u64 pc{};
    u32 nzcv{};
    u32 fpcr{};
    u32 svc{};
    bool visits_every_block{};
};

struct Guest final : A64::UserCallbacks {
    explicit Guest(std::span<const u32> program) : text{program} {}

    std::span<const u32> text;
    A64::Jit* jit{};
    std::array<u64, 4> memory = InitialMemory;
    std::optional<u32> svc;
    bool fault{};

    std::optional<u32> MemoryReadCode(u64 address) override {
        for (const u64 base : Bases) {
            if (address - base < text.size_bytes()) {
                return text[(address - base) / 4];
            }
            if (address - base - TailOffset < sizeof(IndirectTail)) {
                return IndirectTail[(address - base - TailOffset) / 4];
            }
        }
        return std::nullopt;
    }

    u64 MemoryRead(u64 address, size_t size) override {
        if (size == 8 && address % 8 == 0 && address - Data < sizeof(memory)) {
            return memory[(address - Data) / 8];
        }
        fault = true;
        return 0;
    }

    void MemoryWrite(u64 address, u64 value, size_t size) override {
        if (size == 8 && address % 8 == 0 && address - Data < sizeof(memory)) {
            memory[(address - Data) / 8] = value;
        } else {
            fault = true;
        }
    }

    A64::Vector MemoryRead128(u64) override {
        fault = true;
        return {};
    }
    void MemoryWrite128(u64, A64::Vector) override { fault = true; }
    void CallSVC(u32 imm) override {
        svc = imm;
        jit->HaltExecution();
    }
    void ExceptionRaised(u64, A64::Exception) override {
        fault = true;
        jit->HaltExecution();
    }
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return 0; }
    u64 GetCNTPCT() override { return 0; }
};

void CheckGuest(std::span<const u32> text, void (*oracle)(Expected&, u64)) {
    for (const bool prepare : {false, true}) {
        CAPTURE(prepare);
        Guest guest{text};
        ExclusiveMonitor monitor{1};
        A64::UserConfig::Counters counters{};
        A64::UserConfig config{};
        config.callbacks = &guest;
        config.global_monitor = &monitor;
        config.counters = &counters;
        config.code_cache_size = 16 * 1024 * 1024;
        config.enable_cycle_counting = false;
        config.compact_block_exits = true;
        config.host_call_return = true;
        config.reuse_host_flags = true;
        config.halt_check_on_back_edges = true;
        config.shared_code_cache = A64::MakeSharedCodeCache();
        A64::Jit jit{config};
        guest.jit = &jit;

        if (prepare) {
            for (const u64 base : Bases) {
                const auto stats = jit.CompileStatic(base, text, text.size());
                REQUIRE(stats.compiled > 0);
                CHECK(stats.compiled <= stats.planned);
                CHECK(stats.guest_instructions >= stats.compiled);
                CHECK(stats.native_bytes > 0);
                CHECK(stats.executed == 0);
            }
            CHECK(counters.blocks_compiled == 0);
            CHECK(guest.memory == InitialMemory);
            CHECK_FALSE(guest.svc);
        }

        for (const u64 base : Bases) {
            CAPTURE(base);
            CHECK(jit.GetStaticStats(base).executed == 0);
            jit.Reset();
            guest.svc.reset();
            guest.memory = InitialMemory;
            jit.SetPC(base);
            jit.SetSP(StackTop);
            jit.SetRegister(10, Data);
            jit.SetRegister(11, base + TailOffset);
            const auto before = counters.blocks_compiled;
            jit.Run();

            Expected expected;
            expected.regs[10] = Data;
            expected.regs[11] = base + TailOffset;
            oracle(expected, base);
            REQUIRE_FALSE(guest.fault);
            REQUIRE(guest.svc == expected.svc);
            CHECK(jit.GetPC() == expected.pc);
            CHECK(jit.GetSP() == StackTop);
            CHECK(jit.GetRegisters() == expected.regs);
            CHECK(jit.GetVectors() == expected.vectors);
            CHECK(jit.GetPstate() == expected.nzcv);
            CHECK(jit.GetFpcr() == expected.fpcr);
            CHECK(jit.GetFpsr() == 0);
            CHECK(guest.memory == expected.memory);

            const auto stats = jit.GetStaticStats(base);
            CHECK((stats.executed > 0) == prepare);
            CHECK(stats.executed <= stats.compiled);
            if (!prepare || !expected.visits_every_block) {
                CHECK(counters.blocks_compiled > before);
            } else {
                CHECK(stats.executed > 1);
                CHECK(stats.executed == stats.compiled);
                if (stats.compiled == stats.planned) {
                    CHECK(counters.blocks_compiled == before);
                }
            }
        }
    }
}

} // namespace

TEST_CASE("A64 static calls sum odd numbers and square even numbers in a loop", "[static_guest]") {
    constexpr std::array<u32, 11> text{
        0xD28000A1, 0x94000005, 0xF1000421, 0x54FFFFC1, 0xF9000140, 0xD4000021,
        0x36000061, 0x8B010000, 0xD65F03C0, 0x9B010020, 0xD65F03C0,
    };
    CheckGuest(text, [](Expected& expected, u64 base) {
        expected.regs[0] = 5 + 4 * 4 + 3 + 2 * 2 + 1;
        expected.regs[30] = base + 8;
        expected.memory[0] = expected.regs[0];
        expected.pc = base + 24;
        expected.nzcv = 0x6000'0000;
        expected.svc = 1;
        expected.visits_every_block = true;
    });
}

TEST_CASE("A64 indirect exit carries overflow and a stack write into JIT code", "[static_guest]") {
    constexpr std::array<u32, 8> text{
        0xF9400140, 0xB1000401, 0x540000A7, 0xD53B4202, 0x10000063, 0xF81F0FE1, 0xD61F0160, 0xD4001FE1,
    };
    CheckGuest(text, [](Expected& expected, u64 base) {
        expected.regs[0] = InitialMemory[0];
        expected.regs[1] = InitialMemory[0] + 1;
        expected.regs[2] = 0x9000'0000;
        expected.regs[3] = base + 28;
        expected.regs[4] = expected.regs[1];
        expected.regs[5] = expected.regs[4] + 1;
        expected.memory[2] = expected.regs[1];
        expected.pc = base + TailOffset + sizeof(IndirectTail);
        expected.nzcv = 0x9000'0000;
        expected.svc = 2;
    });
}

TEST_CASE("A64 FRINTI at one PC rounds 1.5 twice under different FPCRs", "[static_guest]") {
    constexpr std::array<u32, 11> text{
        0x94000007, 0xAA0103E3, 0x52A01000, 0xD51B4400, 0x94000003, 0xF9000541,
        0xD4000061, 0x1E6F1000, 0x1E67C001, 0x9E780021, 0xD65F03C0,
    };
    CheckGuest(text, [](Expected& expected, u64 base) {
        expected.fpcr = 0x0080'0000;
        expected.regs[0] = expected.fpcr;
        expected.regs[1] = 1;
        expected.regs[3] = 2;
        expected.regs[30] = base + 20;
        expected.vectors[0][0] = 0x3FF8'0000'0000'0000;
        expected.vectors[1][0] = 0x3FF0'0000'0000'0000;
        expected.memory[1] = 1;
        expected.pc = base + 28;
        expected.svc = 3;
    });
}
