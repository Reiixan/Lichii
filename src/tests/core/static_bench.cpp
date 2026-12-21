// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <optional>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/memory_detect.h"

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include "dynarmic/interface/A64/a64.h"
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

namespace {

using namespace Dynarmic;
using Clock = std::chrono::steady_clock;

constexpr u32 MixBlocks = 256;
constexpr u32 ModuleBlocks = MixBlocks + 2;
constexpr u64 Rounds = 1024;
constexpr u64 Seed = 0x1234'5678'9abc'def0;
constexpr u64 ExitPC = 0x4000'0000;
constexpr u32 Svc = 0xD4000001;

constexpr auto Text = [] {
    constexpr u32 AddX0Immediate = 0x91000000;
    constexpr u32 EorX0ShiftRight13 = 0xCA403400;
    constexpr u32 AddX0ShiftLeft3 = 0x8B000C00;
    constexpr u32 BranchNext = 0x14000001;
    constexpr u32 SubsX1One = 0xF1000421;
    constexpr u32 BranchNotEqual = 0x54000001;
    constexpr u32 BranchX2 = 0xD61F0040;
    std::array<u32, MixBlocks * 4 + 3> words{};
    u32 pc = 0;
    for (u32 i = 1; i <= MixBlocks; ++i) {
        words[pc++] = AddX0Immediate | (i << 10);
        words[pc++] = EorX0ShiftRight13;
        words[pc++] = AddX0ShiftLeft3;
        words[pc++] = BranchNext;
    }
    words[pc++] = SubsX1One;
    words[pc] = BranchNotEqual | ((0x80000 - pc) << 5);
    words[pc + 1] = BranchX2;
    return words;
}();

u64 Reference() {
    u64 value = Seed;
    for (u64 round = 0; round < Rounds; ++round) {
        for (u32 i = 1; i <= MixBlocks; ++i) {
            value += i;
            value ^= value >> 13;
            value *= 9;
        }
    }
    return value;
}

class Guest final : public A64::UserCallbacks {
public:
    explicit Guest(u64 address) : base{address} {}

    const u64 base;
    A64::Jit* jit{};
    bool finished{};

    std::optional<u32> MemoryReadCode(u64 address) override {
        if (address == ExitPC) {
            return Svc;
        }
        if (address - base < sizeof(Text)) {
            return Text[(address - base) / 4];
        }
        return std::nullopt;
    }
    u64 MemoryRead(u64, size_t) override { return 0; }
    A64::Vector MemoryRead128(u64) override { return {}; }
    void MemoryWrite(u64, u64, size_t) override {}
    void MemoryWrite128(u64, A64::Vector) override {}
    void CallSVC(u32 imm) override {
        finished = imm == 0;
        jit->HaltExecution();
    }
    void ExceptionRaised(u64, A64::Exception) override { jit->HaltExecution(); }
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return 0; }
    u64 GetCNTPCT() override { return 0; }
};

s64 ElapsedNs(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

void RunTrial(u32 trial, u64 expected, bool prepare) {
    Guest guest{0x800'0000 + trial * 0x1'0000};
    A64::UserConfig::Counters counters{};
    A64::UserConfig config{};
    config.callbacks = &guest;
    config.counters = &counters;
    config.code_cache_size = 16 * 1024 * 1024;
    config.enable_cycle_counting = false;
    config.fast_dispatch_table_bits = 16;
    config.compact_block_exits = true;
    config.omit_block_frame = true;
    config.halt_check_on_back_edges = true;
    config.host_call_return = true;

    const auto setup = Clock::now();
    A64::Jit jit{config};
    const auto setup_ns = ElapsedNs(setup);
    guest.jit = &jit;
    const auto rss_start = Common::GetProcessMemoryUsage().working_set;
    s64 prepare_ns{};
    A64::StaticStats prepared{};
    if (prepare) {
        const auto start = Clock::now();
        prepared = jit.CompileStatic(guest.base, Text, ModuleBlocks);
        prepare_ns = ElapsedNs(start);
    }
    const auto rss_prepared = Common::GetProcessMemoryUsage().working_set;
    REQUIRE(counters.blocks_compiled == 0);
    REQUIRE(prepared.executed == 0);
    const auto compile_ns_before = counters.compile_ns;

    const auto run = [&] {
        guest.finished = false;
        jit.SetPC(guest.base);
        jit.SetPstate(0);
        jit.SetRegister(0, Seed);
        jit.SetRegister(1, Rounds);
        jit.SetRegister(2, ExitPC);
        const auto start = Clock::now();
        jit.Run();
        const auto ns = ElapsedNs(start);
        REQUIRE(guest.finished);
        REQUIRE(jit.GetPC() == ExitPC + 4);
        REQUIRE(jit.GetRegister(0) == expected);
        REQUIRE(jit.GetRegister(1) == 0);
        return ns;
    };
    const auto first_ns = run();
    const auto first = counters;
    const auto rss_first = Common::GetProcessMemoryUsage().working_set;
    const auto warm_ns = run();
    const auto rss_warm = Common::GetProcessMemoryUsage().working_set;
    const auto executed = prepare ? jit.GetStaticStats(guest.base).executed : 0;
    if (prepare) {
        REQUIRE(prepared.native_bytes > 0);
        REQUIRE(executed > 0);
        REQUIRE(executed <= prepared.compiled);
    }
    REQUIRE(first.blocks_compiled > 0);
    REQUIRE(first.blocks_compiled + executed == ModuleBlocks + 1);
    REQUIRE(first.code_bytes > 0);
    REQUIRE(counters.cache_clears == 0);
    REQUIRE(counters.blocks_compiled == first.blocks_compiled);
    REQUIRE(counters.code_bytes == first.code_bytes);
    fmt::print("static_bench mode={} trial={} base={:#x} rounds={} checksum={:#x} setup_ns={} "
               "prepare_ns={} planned={} compiled={} native_bytes={} executed={} "
               "first_ns={} first_jit={} first_compile_ns={} warm_ns={} warm_jit={} "
               "cache_bytes={} rss_start={} rss_prepared={} rss_first={} rss_warm={}\n",
               prepare ? "aot" : "jit", trial, guest.base, Rounds, expected, setup_ns, prepare_ns,
               prepared.planned, prepared.compiled, prepared.native_bytes, executed, first_ns,
               first.blocks_compiled, first.compile_ns - compile_ns_before, warm_ns,
               counters.blocks_compiled - first.blocks_compiled, counters.code_bytes, rss_start,
               rss_prepared, rss_first, rss_warm);
}

void Measure(bool prepare) {
    const auto expected = Reference();
    for (u32 trial = 0; trial < 6; ++trial) {
        RunTrial(trial, expected, prepare);
    }
}

} // namespace

TEST_CASE("A64 runtime compilation microbenchmark", "[.benchmark][static_bench_jit]") {
    Measure(false);
}

TEST_CASE("A64 static compilation microbenchmark", "[.benchmark][static_bench_aot]") {
    Measure(true);
}
