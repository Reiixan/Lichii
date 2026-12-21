// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <memory>
#include <optional>
#include <span>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"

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

constexpr u64 Base = 0x1FFC;
constexpr u64 Caller = Base - 4;
constexpr u32 BranchToBase = 0x14000001;
constexpr u32 MovX0One = 0xD2800020;
constexpr u32 Svc = 0xD4000001;

constexpr u32 AddX0(u32 imm) {
    return 0x91000000 | (imm << 10);
}

struct Text {
    std::array<u32, 3> words{MovX0One, AddX0(2), Svc};
    bool mapped = true;
};

struct Cpu final : A64::UserCallbacks {
    Text& text;
    A64::UserConfig::Counters counters;
    std::optional<A64::Exception> fault;
    bool stopped = false;
    A64::Jit jit;

    explicit Cpu(Text& image, const std::shared_ptr<A64::SharedCodeCache>& cache = {}, u8 id = 0)
        : text{image}, jit{Config(cache, id)} {}

    A64::UserConfig Config(const std::shared_ptr<A64::SharedCodeCache>& cache, u8 id) {
        A64::UserConfig config{};
        config.callbacks = this;
        config.counters = &counters;
        config.processor_id = id;
        config.shared_code_cache = cache;
        config.code_cache_size = 16 * 1024 * 1024;
        config.enable_cycle_counting = false;
        config.omit_block_frame = true;
        config.compact_block_exits = true;
        config.host_call_return = true;
        config.fast_dispatch_table_bits = 16;
        return config;
    }

    std::optional<u32> MemoryReadCode(u64 pc) override {
        if (pc == Caller) {
            return BranchToBase;
        }
        if (!text.mapped || pc - Base >= sizeof(text.words)) {
            return std::nullopt;
        }
        return text.words[(pc - Base) / 4];
    }

    u64 MemoryRead(u64, size_t) override { return 0; }
    A64::Vector MemoryRead128(u64) override { return {}; }
    void MemoryWrite(u64, u64, size_t) override {}
    void MemoryWrite128(u64, A64::Vector) override {}
    void CallSVC(u32) override {
        stopped = true;
        jit.HaltExecution();
    }
    void ExceptionRaised(u64, A64::Exception exception) override {
        fault = exception;
        jit.HaltExecution();
    }
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return 0; }
    u64 GetCNTPCT() override { return 0; }

    void Run(u64 pc, u64 expected, std::optional<A64::Exception> exception = std::nullopt) {
        CAPTURE(pc);
        stopped = false;
        fault.reset();
        jit.SetRegister(0, 0);
        jit.SetPC(pc);
        for (int attempt = 0; attempt < 4 && !stopped && !fault; ++attempt) {
            jit.Run();
        }
        REQUIRE(fault == exception);
        REQUIRE(stopped == !exception);
        REQUIRE(jit.GetRegister(0) == expected);
    }
};

void CheckReplacement(Cpu& writer, Cpu& reader) {
    reader.Run(Base, 3);
    reader.Run(Caller, 3);
    reader.Run(Base + 4, 2);
    const auto compiled = reader.counters.blocks_compiled;

    writer.text.words[1] = AddX0(5);
    writer.jit.InvalidateCacheRange(Base + 5, 1);
    reader.Run(Caller, 6);
    reader.Run(Base, 6);
    reader.Run(Base + 4, 5);
    CHECK(reader.counters.blocks_compiled == compiled + 2);

    writer.text.mapped = false;
    writer.jit.InvalidateCacheRange(Base, sizeof(writer.text.words));
    reader.Run(Caller, 0, A64::Exception::NoExecuteFault);

    writer.text.words[1] = AddX0(8);
    writer.text.mapped = true;
    writer.jit.InvalidateCacheRange(Base, sizeof(writer.text.words));
    reader.Run(Caller, 9);
    writer.text.words[1] = AddX0(11);
    writer.jit.ClearCache();
    reader.Run(Caller, 12);
}

} // namespace

TEST_CASE("JIT: patch, unmap and replace overlapping guest blocks", "[static_invalidation]") {
    Text text;
    const auto cache = A64::MakeSharedCodeCache();
    Cpu writer{text, cache};
    Cpu reader{text, cache, 1};
    CheckReplacement(writer, cache ? reader : writer);
}

TEST_CASE("Static: shared code follows invalidation on another core", "[static_invalidation]") {
    const auto cache = A64::MakeSharedCodeCache();
    if (!cache) {
        SKIP("This build does not share executable memory");
    }
    Text text;
    Cpu writer{text, cache};
    Cpu reader{text, cache, 1};
    writer.jit.InvalidateCacheRange(Base, sizeof(text.words));
    REQUIRE(writer.jit.CompileStatic(Base, text.words, 1).compiled == 1);
    CHECK(writer.counters.blocks_compiled == 0);
    writer.jit.InvalidateCacheRange(Base, 0);
    writer.jit.InvalidateCacheRange(Base + sizeof(text.words), 1);
    reader.Run(Base, 3);
    REQUIRE(reader.counters.blocks_compiled == 0);
    REQUIRE(writer.jit.GetStaticStats(Base).executed == 1);
    CheckReplacement(writer, reader);
    const auto stats = writer.jit.GetStaticStats(Base);
    CHECK(stats.compiled == 1);
    CHECK(stats.executed == 1);
    CHECK(stats.jit_compiled == 6);
    CHECK(stats.invalidations == 5);
    CHECK(stats.cache_clears == 1);
}

TEST_CASE("Static: a runtime replacement cannot earn credit for unentered code",
          "[static_invalidation]") {
    Text text;
    {
        Cpu cpu{text};
        REQUIRE(cpu.jit.CompileStatic(Base, text.words, 1).compiled == 1);
        text.words[1] = AddX0(7);
        bool cleared = false;
        SECTION("Partial invalidation") {
            cpu.jit.InvalidateCacheRange(Base + 5, 1);
        }
        SECTION("Full clear") {
            cleared = true;
            cpu.jit.ClearCache();
        }
        cpu.Run(Base, 8);
        CHECK(cpu.counters.blocks_compiled == 1);
        const auto stats = cpu.jit.GetStaticStats(Base);
        CHECK(stats.compiled == 1);
        CHECK(stats.executed == 0);
        CHECK(stats.jit_compiled == 1);
        CHECK(stats.invalidations == (cleared ? 0 : 1));
        CHECK(stats.cache_clears == (cleared ? 1 : 0));
    }
    Cpu fresh{text};
    CHECK(fresh.jit.GetStaticStats(Base).compiled == 0);
    fresh.Run(Base, 8);
    CHECK(fresh.counters.blocks_compiled == 1);
}

TEST_CASE("Static: emitted code must match the mapping and fit inside its module",
          "[static_invalidation]") {
    Text text;
    Cpu cpu{text};
    SECTION("Unmapped") {
        text.mapped = false;
        CHECK(cpu.jit.CompileStatic(Base, text.words, 1).compiled == 0);
        cpu.Run(Base, 0, A64::Exception::NoExecuteFault);
    }
    SECTION("Terminator belongs to the next module") {
        const auto truncated = std::span{text.words}.first(2);
        CHECK(cpu.jit.CompileStatic(Base, truncated, 1).compiled == 0);
        cpu.Run(Base, 3);
        CHECK(cpu.counters.blocks_compiled == 1);
    }
    SECTION("The supplied text is stale") {
        const auto original = text.words;
        text.words[1] = AddX0(7);
        const auto prepared = cpu.jit.CompileStatic(Base, original, 1);
        CHECK(prepared.compiled == 0);
        cpu.Run(Base, 8);
        CHECK(cpu.jit.GetStaticStats(Base).executed == prepared.compiled);
    }
    SECTION("Duplicate and overlapping mappings") {
        REQUIRE(cpu.jit.CompileStatic(Base, text.words, 1).compiled == 1);
        CHECK(cpu.jit.CompileStatic(Base, text.words, 1).planned == 0);
        CHECK(cpu.jit.CompileStatic(Base + 4, std::span{text.words}.subspan(1), 1).planned == 0);
        cpu.Run(Base, 3);
        CHECK(cpu.jit.GetStaticStats(Base).executed == 1);
    }
    SECTION("Invalid extents") {
        CHECK(cpu.jit.CompileStatic(Base + 1, text.words, 1).planned == 0);
        CHECK(cpu.jit.CompileStatic((1ULL << 48) - 4, text.words, 1).planned == 0);
        CHECK(cpu.jit.CompileStatic(Base, {}, 1).planned == 0);
        CHECK(cpu.jit.CompileStatic(Base, text.words, 0).planned == 0);
        CHECK(cpu.jit.CompileStatic(Base, text.words, 1).compiled == 1);
    }
}
