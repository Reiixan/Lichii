// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A bindless texture handle changed around a loop can't be tracked to one constant buffer word:
// the search for it ends, instead of recursing until the stack runs out, and the texture pass
// handles the handle as any other it can't track. The programs are written by hand from the
// instruction encodings.

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/shader_info.h"

namespace {

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
constexpr u64 PredicateTrue = 0x7ULL << 16;

constexpr u64 Mov32i(u32 reg, u32 value) {
    return (0x010ULL << 52) | (u64{value} << 20) | (0xFULL << 12) | PredicateTrue | reg;
}
/// MOV dest, c[binding][word_offset * 4], all components.
constexpr u64 MovCbuf(u32 dest, u32 binding, u32 word_offset) {
    return (0x4C98ULL << 48) | (0xFULL << 39) | (u64{binding} << 34) | (u64{word_offset} << 20) |
           PredicateTrue | dest;
}
/// SHL dest, src, imm.
constexpr u64 ShlImm(u32 dest, u32 src, u32 imm) {
    return (0x3848ULL << 48) | (u64{imm} << 20) | PredicateTrue | (u64{src} << 8) | dest;
}
/// @P0 BRA by `offset` bytes from the next instruction.
constexpr u64 BranchIfP0(s32 offset) {
    return (0xE24ULL << 52) | ((static_cast<u64>(offset) & 0xFFFFFF) << 20) | 0xF;
}
/// TEX.B 2D dest, coord (two registers), handle in `handle`, all components, no residency.
constexpr u64 TexBindless(u32 dest, u32 coord, u32 handle) {
    return (0x37AULL << 54) | (0x7ULL << 51) | (0xFULL << 31) | (2ULL << 28) |
           (u64{handle} << 20) | PredicateTrue | (u64{coord} << 8) | dest;
}
// Words decoded and checked independently.
static_assert(MovCbuf(0, 1, 0x10) == 0x4C98078401070000ULL);
static_assert(BranchIfP0(-16) == 0xE2400FFFFF00000FULL);
static_assert(ShlImm(0, 0, 1) == 0x3848000000170000ULL);
static_assert(TexBindless(4, 2, 0) == 0xDEB80007A0070204ULL);

/// A compute program: the instructions laid out around the scheduling words; `branch_back` maps
/// the index of a @P0 BRA to the index of the instruction it goes back to.
std::vector<u64> Layout(const std::vector<u64>& instructions,
                        const std::vector<std::pair<std::size_t, std::size_t>>& branch_back = {}) {
    std::vector<u32> addresses;
    for (u32 address = 0; addresses.size() < instructions.size(); address += 8) {
        if (address % 32 != 0) {
            addresses.push_back(address);
        }
    }
    std::vector<u64> words(addresses.back() / 8 + 1, Sched);
    for (std::size_t index = 0; index < instructions.size(); ++index) {
        words[addresses[index] / 8] = instructions[index];
    }
    for (const auto& [branch, target] : branch_back) {
        const s32 offset{static_cast<s32>(addresses[target]) -
                         static_cast<s32>(addresses[branch]) - 8};
        words[addresses[branch] / 8] = BranchIfP0(offset);
    }
    return words;
}

class HandWrittenEnvironment final : public Shader::Environment {
public:
    explicit HandWrittenEnvironment(std::vector<u64> code_) : code{std::move(code_)} {
        stage = Shader::Stage::Compute;
        start_address = 0;
    }

    u64 ReadInstruction(u32 address) override {
        const std::size_t index = address / sizeof(u64);
        return index < code.size() ? code[index] : 0;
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
        return {32, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    std::vector<u64> code;
};

/// Translates the program: for each texture, in order, the handle program (per-draw code) it is
/// bound through, or no words when it is bound to a constant buffer word directly.
std::vector<std::vector<u32>> HandlePrograms(std::vector<u64> words) {
    HandWrittenEnvironment env{std::move(words)};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
    const Shader::IR::Program program = Shader::Maxwell::TranslateProgram(
        inst_pool, block_pool, env, cfg, Shader::HostTranslateInfo{});
    std::vector<std::vector<u32>> programs;
    for (const auto& descriptor : program.info.texture_descriptors) {
        programs.push_back(descriptor.handle_program < program.info.handle_programs.size()
                               ? program.info.handle_programs[descriptor.handle_program]
                               : std::vector<u32>{});
    }
    return programs;
}

// Handle program words: an immediate, a constant buffer word, a shift, a slot.
constexpr u32 OpImmediate{static_cast<u32>(Shader::HandleOp::Immediate)};
constexpr u32 OpCbuf{static_cast<u32>(Shader::HandleOp::Cbuf)};
constexpr u32 OpShl{static_cast<u32>(Shader::HandleOp::Shl)};
constexpr u32 OpTee{static_cast<u32>(Shader::HandleOp::Tee)};
// As the programs measured on macOS encode them.
static_assert(OpImmediate == 0 && OpCbuf == 1 && OpShl == 10 && OpTee == 34);

constexpr u64 CoordX = Mov32i(2, 0x3F000000);
constexpr u64 CoordY = Mov32i(3, 0x3F000000);

} // Anonymous namespace

TEST_CASE("A handle shifted around a loop gets the phi rule's binding, without overflowing",
          "[shader][texture_pass]") {
    // R0 = c[1][0x40]; do { R0 <<= 1; } while (P0); sample with R0.
    const std::vector<u64> words{Layout(
        {MovCbuf(0, 1, 0x10), CoordX, CoordY, ShlImm(0, 0, 1), 0, TexBindless(4, 2, 0), Exit},
        {{4, 3}})};
    // The handle search is cut and answers that it can't track the handle. The texture pass then
    // builds a per-draw handle program, which resolves the loop's phi as it does any phi, through
    // one operand: the entry word, shifted once. That is the guess the phi rule already makes,
    // recorded here to keep it stable, not a claim that it is right: a handle changed around a
    // loop has no single right binding.
    const u64 calls_before{Shader::Optimization::TrackCalls()};
    const std::vector<std::vector<u32>> programs{HandlePrograms(words)};
    CHECK(Shader::Optimization::TrackCalls() - calls_before <= 4);
    REQUIRE(programs.size() == 1);
    // c[1][0x40], kept in slot 0, << 1. The word is kept in a slot because it has more than one
    // use when the texture pass runs (dead code elimination runs later): a change in what the
    // earlier passes leave would change that part of the program, not the binding.
    CHECK(programs[0] == std::vector<u32>{OpCbuf, 1, 0x40, OpTee, 0, OpImmediate, 1, OpShl});
}

TEST_CASE("Two handles of the same loop are bound the same in either order",
          "[shader][texture_pass]") {
    // R0 = c[1][0x40]; loop: R1 = R0 << 1; sample with R0 and with R1; R0 = R1 << 2.
    const auto program = [](bool phi_first) {
        const u64 sample_phi{TexBindless(4, 2, 0)};
        const u64 sample_shifted{TexBindless(8, 2, 1)};
        return Layout({MovCbuf(0, 1, 0x10), CoordX, CoordY, ShlImm(1, 0, 1),
                       phi_first ? sample_phi : sample_shifted,
                       phi_first ? sample_shifted : sample_phi, ShlImm(0, 1, 2), 0, Exit},
                      {{7, 3}});
    };
    // The program each texture is bound through, by content: the descriptors come in the order
    // of the textures, so compare them as sets.
    std::vector<std::vector<u32>> phi_first{HandlePrograms(program(true))};
    std::vector<std::vector<u32>> shifted_first{HandlePrograms(program(false))};
    REQUIRE(phi_first.size() == 2);
    std::ranges::sort(phi_first);
    std::ranges::sort(shifted_first);
    CHECK(phi_first == shifted_first);
    // The phi's handle is the entry word; the shifted one is it << 1 (the phi rule's guess).
    CHECK(phi_first == std::vector<std::vector<u32>>{
                           {OpCbuf, 1, 0x40},
                           {OpCbuf, 1, 0x40, OpTee, 0, OpImmediate, 1, OpShl},
                       });
}

TEST_CASE("A long chain around a loop is searched in linear time", "[shader][texture_pass]") {
    // R0 = an immediate; do { R0 <<= 1, twelve times; } while (P0); sample with R0.
    constexpr std::size_t Chain{12};
    std::vector<u64> instructions{Mov32i(0, 0x1234), CoordX, CoordY};
    const std::size_t loop_head{instructions.size()};
    instructions.insert(instructions.end(), Chain, ShlImm(0, 0, 1));
    const std::size_t branch{instructions.size()};
    instructions.push_back(0);
    instructions.push_back(TexBindless(4, 2, 0));
    instructions.push_back(Exit);
    const std::vector<u64> words{Layout(instructions, {{branch, loop_head}})};

    // Without the cut the search recursed around the loop until the stack ran out. Cut at the
    // first value it comes back to, it makes about one search per link, and none after the cut.
    const u64 calls_before{Shader::Optimization::TrackCalls()};
    const std::vector<std::vector<u32>> programs{HandlePrograms(words)};
    CHECK(Shader::Optimization::TrackCalls() - calls_before <= 2 * (Chain + 2));
    // The handle program then takes the loop's entry: 0x1234 << 1, twelve times (the phi rule).
    REQUIRE(programs.size() == 1);
    std::vector<u32> expected{OpImmediate, 0x1234};
    for (std::size_t link = 0; link < Chain; ++link) {
        expected.insert(expected.end(), {OpImmediate, 1, OpShl});
    }
    CHECK(programs[0] == expected);
}
