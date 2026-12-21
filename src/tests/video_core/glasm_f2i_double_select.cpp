// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// F2I from a double to a 64-bit integer replaces an operand at or above the limit, or NaN, with a
// select on the double before the clamp. OpenGL keeps float64, so GLASM emits that select itself:
// it moves the double's bits as the 64-bit integer select does.
// The program is written by hand from the instruction encodings.

#include <array>
#include <cstddef>
#include <iterator>
#include <optional>
#include <regex>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/glasm/emit_glasm.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"

namespace {

using Shader::Stage;

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;

/// F2I.TRUNC.{S64,U64}.F64 R0, c[0x0][0x10]
constexpr u64 ConvertDoubleCbuf(bool is_signed) {
    return 0x4CB0000000000000ULL | (3ULL << 39) | (0x10ULL / 4 << 20) |
           (static_cast<u64>(is_signed) << 12) | (3ULL << 10) | (3ULL << 8);
}
// STS.32 [RZ], R0 and STS.32 [RZ + 0x4], R1: both halves of the result stay used
constexpr u64 StoreLow = 0xEF5C00000007FF00ULL;
constexpr u64 StoreHigh = 0xEF5C00000047FF01ULL;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    explicit HandWrittenEnvironment(const std::vector<u64>& instructions) {
        stage = Stage::Compute;
        start_address = 0;
        u32 address = 0;
        std::size_t next = 0;
        while (next < instructions.size()) {
            code.push_back(address % 32 == 0 ? Sched : instructions[next++]);
            address += sizeof(u64);
        }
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
        return 0x100;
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

/// The number of instructions with this opcode in the program
std::size_t CountOpcode(const Shader::IR::Program& program, Shader::IR::Opcode opcode) {
    std::size_t count{};
    for (const Shader::IR::Block* const block : program.blocks) {
        for (const Shader::IR::Inst& inst : block->Instructions()) {
            count += inst.GetOpcode() == opcode ? 1 : 0;
        }
    }
    return count;
}

/// The number of conditional 64-bit moves in the GLASM
std::size_t CountConditionalMoves(const std::string& glasm) {
    static const std::regex move{R"(MOV\.U64 [^;]*\((NE|EQ)\.x\))"};
    return static_cast<std::size_t>(std::distance(
        std::sregex_iterator(glasm.begin(), glasm.end(), move), std::sregex_iterator()));
}

} // Anonymous namespace

TEST_CASE("GLASM selects a double operand of F2I to a 64-bit integer", "[shader][glasm]") {
    for (const bool is_signed : {true, false}) {
        CAPTURE(is_signed);
        HandWrittenEnvironment env{{ConvertDoubleCbuf(is_signed), StoreLow, StoreHigh, Exit}};
        Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
        Shader::ObjectPool<Shader::IR::Block> block_pool{32};
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
        Shader::HostTranslateInfo host{}; // float64 and int64, as OpenGL has them
        host.support_float64 = true;
        host.support_int64 = true;
        Shader::IR::Program program{
            Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host)};
        const std::size_t double_selects{CountOpcode(program, Shader::IR::Opcode::SelectF64)};
        const std::size_t long_selects{CountOpcode(program, Shader::IR::Opcode::SelectU64)};
        REQUIRE(double_selects == 1);
        std::string glasm;
        REQUIRE_NOTHROW(glasm = Shader::Backend::GLASM::EmitGLASM(Shader::Profile{}, {}, program));
        // One conditional 64-bit move for each select of a double or a 64-bit integer
        CAPTURE(glasm, long_selects);
        CHECK(glasm.find("GLASM instruction") == std::string::npos);
        CHECK(CountConditionalMoves(glasm) == double_selects + long_selects);
    }
}
