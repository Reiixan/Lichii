// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// An indirect branch's table is tracked by walking back from the branch to the program's start.
// A program whose first location is 8 (one at address 0, or one at 8) starts at the lowest location
// there is: the walk has to stop there instead of stepping back past it, which wraps the offset to
// the top of the address space. The four cases at address 0 and 8 that refuse a table read without
// end on a walk that does not stop; the tracked table and the other starts guard against
// regressions.

#include <array>
#include <cstddef>
#include <map>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/decode.h"
#include "shader_recompiler/frontend/maxwell/indirect_branch_table_track.h"
#include "shader_recompiler/frontend/maxwell/location.h"
#include "shader_recompiler/frontend/maxwell/opcodes.h"
#include "shader_recompiler/object_pool.h"

namespace {

using Shader::Maxwell::Location;
using Shader::Maxwell::Opcode;

// The mask and value of an opcode's pattern as maxwell.inc writes it: the top 16 bits, '-' free.
struct Pattern {
    u64 mask{};
    u64 value{};
};

constexpr Pattern MakePattern(std::string_view text) {
    Pattern pattern;
    u64 bit = u64{1} << 63;
    for (const char c : text) {
        if (c == ' ') {
            continue;
        }
        if (c != '-') {
            pattern.mask |= bit;
        }
        if (c == '1') {
            pattern.value |= bit;
        }
        bit >>= 1;
    }
    return pattern;
}

constexpr bool Matches(u64 word, std::string_view text) {
    const Pattern pattern{MakePattern(text)};
    return (word & pattern.mask) == pattern.value;
}

constexpr std::string_view BrxPattern{"1110 0010 0101 ----"};
constexpr std::string_view LdcPattern{"1110 1111 1001 0---"};
constexpr std::string_view ShlImmPattern{"0011 100- 0100 1---"};
constexpr std::string_view ImnmxImmPattern{"0011 100- 0010 0---"};
constexpr std::string_view NopPattern{"0101 0000 1011 0---"};

constexpr u64 Pt = u64{7} << 16; // Always-true predicate.

constexpr u64 Word(std::string_view pattern) {
    return MakePattern(pattern).value | Pt;
}

// BRX on `reg`, flow test T.
constexpr u64 Brx(u64 reg) {
    return Word(BrxPattern) | (reg << 8) | 0xF;
}

// LDC.32 `dest` = c[`index`][`src` + `offset`].
constexpr u64 Ldc(u64 dest, u64 src, u64 index, u64 offset) {
    constexpr u64 b32 = 4;
    return Word(LdcPattern) | dest | (src << 8) | (offset << 20) | (index << 36) | (b32 << 48);
}

// SHL `dest` = `src` << `shift`.
constexpr u64 ShlImm(u64 dest, u64 src, u64 shift) {
    return Word(ShlImmPattern) | dest | (src << 8) | (shift << 20);
}

// IMNMX `dest` = min(`src`, `limit`).
constexpr u64 ImnmxImm(u64 dest, u64 src, u64 limit) {
    return Word(ImnmxImmPattern) | dest | (src << 8) | (limit << 20);
}

constexpr u64 Nop() {
    return Word(NopPattern);
}

static_assert(Matches(Brx(1), BrxPattern));
static_assert(Matches(Ldc(1, 2, 3, 0x10), LdcPattern));
static_assert(Matches(ShlImm(2, 3, 2), ShlImmPattern));
static_assert(Matches(ImnmxImm(3, 4, 5), ImnmxImmPattern));
static_assert(Matches(Nop(), NopPattern));

struct TooManyReads : std::runtime_error {
    TooManyReads() : std::runtime_error{"read more instructions than the program holds"} {}
};

// A compute program at `start`: its instructions at the locations that follow the start, past the
// scheduling words. Every other read returns zero, like unmapped memory. More reads than
// `max_reads` throw TooManyReads: a walk that does not stop at the program's start reads on
// without end.
class BoundedEnvironment final : public Shader::Environment {
public:
    BoundedEnvironment(u32 start, const std::vector<u64>& instructions, size_t max_reads_)
        : max_reads{max_reads_} {
        stage = Shader::Stage::Compute;
        start_address = start;
        Location pc{start};
        for (const u64 instruction : instructions) {
            words.emplace(pc.Offset(), instruction);
            ++pc;
        }
    }

    u64 ReadInstruction(u32 address) override {
        if (++reads > max_reads) {
            throw TooManyReads{};
        }
        const auto it{words.find(address)};
        return it != words.end() ? it->second : 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

    size_t reads = 0;

private:
    std::map<u32, u64> words;
    size_t max_reads{};
};

// The location of the `index`th instruction of a program at `start`, past the scheduling words.
Location InstructionAt(u32 start, int index) {
    return Location{start} + index;
}

} // Anonymous namespace

TEST_CASE("Words decode as the opcodes they are built for", "[shader][brx_track]") {
    REQUIRE(Shader::Maxwell::Decode(Brx(1)) == Opcode::BRX);
    REQUIRE(Shader::Maxwell::Decode(Ldc(1, 2, 3, 0x10)) == Opcode::LDC);
    REQUIRE(Shader::Maxwell::Decode(ShlImm(2, 3, 2)) == Opcode::SHL_imm);
    REQUIRE(Shader::Maxwell::Decode(ImnmxImm(3, 4, 5)) == Opcode::IMNMX_imm);
    REQUIRE(Shader::Maxwell::Decode(Nop()) == Opcode::NOP);
}

TEST_CASE("A program whose first location is 8 and holds a BRX tracks nothing and stops",
          "[shader][brx_track]") {
    // A program at address 0 and one at 8 both start at location 8.
    for (const u32 start : {u32{0}, u32{8}}) {
        INFO("start " << start);
        BoundedEnvironment env{start, {Brx(1)}, 64};
        const Location brx{InstructionAt(start, 0)};
        REQUIRE(brx.Offset() == 8);
        REQUIRE_FALSE(
            Shader::Maxwell::TrackIndirectBranchTable(env, brx, Location{start}).has_value());
        REQUIRE(env.reads == 2);
    }
}

TEST_CASE("A program whose first location is 8 with no table load before its BRX tracks nothing "
          "and stops",
          "[shader][brx_track]") {
    BoundedEnvironment env{0, {Nop(), Nop(), Nop(), Nop(), Brx(1)}, 64};
    REQUIRE_FALSE(Shader::Maxwell::TrackIndirectBranchTable(env, InstructionAt(0, 4), Location{0})
                      .has_value());
    REQUIRE(env.reads == 6);
}

TEST_CASE("A walk that finds its load at location 8 does not go on past it",
          "[shader][brx_track]") {
    // The LDC is the program's first instruction, and nothing before it shifts its source: the
    // shift is looked for from where the load was found, which is the start.
    BoundedEnvironment env{0, {Ldc(1, 2, 0, 0x10), Brx(1)}, 64};
    REQUIRE_FALSE(Shader::Maxwell::TrackIndirectBranchTable(env, InstructionAt(0, 1), Location{0})
                      .has_value());
    REQUIRE(env.reads == 3);
}

TEST_CASE("A table whose bound is at location 8 is tracked", "[shader][brx_track]") {
    BoundedEnvironment env{0, {ImnmxImm(3, 4, 5), ShlImm(2, 3, 2), Ldc(1, 2, 1, 0x20), Brx(1)}, 64};
    const auto table{
        Shader::Maxwell::TrackIndirectBranchTable(env, InstructionAt(0, 3), Location{0})};
    REQUIRE(table.has_value());
    REQUIRE(table->cbuf_index == 1);
    REQUIRE(table->cbuf_offset == 0x20);
    REQUIRE(table->num_entries == 6);
    REQUIRE(env.reads == 5);
}

TEST_CASE("A walk from a first location above 8 stops at the start as before",
          "[shader][brx_track]") {
    for (const u32 start : {u32{0x20}, u32{0x50}, u32{0x100}}) {
        INFO("start " << start);
        BoundedEnvironment env{start, {Nop(), Nop(), Brx(1)}, 64};
        REQUIRE_FALSE(
            Shader::Maxwell::TrackIndirectBranchTable(env, InstructionAt(start, 2), Location{start})
                .has_value());
        REQUIRE(env.reads == 4);
    }
}

TEST_CASE(
    "A compute program whose first location is 8 and opens with an untrackable BRX is refused",
    "[shader][brx_track]") {
    BoundedEnvironment env{0, {Brx(1)}, 4096};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    REQUIRE_THROWS_AS(Shader::Maxwell::Flow::CFG(env, flow_pool, Location{0}),
                      Shader::NotImplementedException);
}
