// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A tessellation control program writes the output vertex of its invocation: the SPIR-V backend
// indexes each output store by the InvocationId input. That input has to be declared also when
// the program never reads the ID itself. The programs are written by hand from the instruction
// encodings.

#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/program_header.h"
#include "shader_recompiler/runtime_info.h"

namespace {

using Shader::Stage;

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
// AST.32 a[0x80], RZ (generic output 0, component x)
constexpr u64 AstGeneric0 = 0xEFF07F800807FFFFULL;
// S2R R0, SR_INVOCATION_ID
constexpr u64 S2RInvocationId = 0xF0C8000001170000ULL;
// AST.32 a[0x80], R0
constexpr u64 AstGeneric0FromR0 = 0xEFF07F800807FF00ULL;

constexpr u32 OpVariable = 59;
constexpr u32 OpLoad = 61;
constexpr u32 OpDecorate = 71;
constexpr u32 DecorationBuiltIn = 11;
constexpr u32 BuiltInInvocationId = 8;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    explicit HandWrittenEnvironment(const std::vector<u64>& instructions) {
        stage = Stage::TessellationControl;
        start_address = 0;
        code_base = sizeof(Shader::ProgramHeader);
        sph.common0.sph_type.Assign(1);
        sph.common0.shader_type.Assign(2);
        sph.common2.threads_per_input_primitive.Assign(3);
        u32 address = code_base;
        std::size_t next = 0;
        while (next < instructions.size()) {
            code.push_back(address % 32 == 0 ? Sched : instructions[next++]);
            address += sizeof(u64);
        }
    }

    u32 CfgOffset() const {
        return code_base;
    }

    u64 ReadInstruction(u32 address) override {
        if (address < code_base) {
            return 0;
        }
        const std::size_t index = (address - code_base) / sizeof(u64);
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
        return {1, 1, 1};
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
    u32 code_base{};
};

std::vector<u32> Emit(const std::vector<u64>& instructions, const char* name) {
    HandWrittenEnvironment env{instructions};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, env.CfgOffset()};
    Shader::IR::Program program{Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                                  Shader::HostTranslateInfo{})};
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010600;
    Shader::Backend::Bindings bindings;
    std::vector<u32> code{Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings)};
    if (const char* const output_dir{std::getenv("EDEN_TCS_INVOCATION_TEST_OUTPUT")}) {
        std::ofstream file{std::filesystem::path{output_dir} / fmt::format("{}.spv", name),
                           std::ios::binary};
        file.write(reinterpret_cast<const char*>(code.data()),
                   static_cast<std::streamsize>(code.size() * sizeof(u32)));
    }
    return code;
}

struct InvocationIdUses {
    std::vector<u32> variables; ///< Variables decorated with the InvocationId built-in
    std::size_t loads{};        ///< Loads from one of them
};

InvocationIdUses FindInvocationId(const std::vector<u32>& code) {
    InvocationIdUses uses;
    for (std::size_t word = 5; word < code.size();) {
        const u32 opcode{code[word] & 0xffff};
        const u32 count{code[word] >> 16};
        if (count == 0) {
            break;
        }
        if (opcode == OpDecorate && count == 4 && code[word + 2] == DecorationBuiltIn &&
            code[word + 3] == BuiltInInvocationId) {
            uses.variables.push_back(code[word + 1]);
        }
        if (opcode == OpLoad && count >= 4) {
            for (const u32 variable : uses.variables) {
                uses.loads += code[word + 3] == variable ? 1 : 0;
            }
        }
        word += count;
    }
    return uses;
}

bool HasVariable(const std::vector<u32>& code, u32 id) {
    for (std::size_t word = 5; word < code.size();) {
        const u32 opcode{code[word] & 0xffff};
        const u32 count{code[word] >> 16};
        if (count == 0) {
            break;
        }
        if (opcode == OpVariable && count >= 4 && code[word + 2] == id) {
            return true;
        }
        word += count;
    }
    return false;
}

} // Anonymous namespace

TEST_CASE("A tessellation control program that never reads its invocation ID indexes its outputs "
          "by it",
          "[shader][tessellation]") {
    const std::vector<u32> code{Emit({AstGeneric0, Exit}, "tcs_store_no_invocation_read")};
    REQUIRE_FALSE(code.empty());
    const InvocationIdUses uses{FindInvocationId(code)};
    REQUIRE(uses.variables.size() == 1);
    CHECK(HasVariable(code, uses.variables[0]));
    CHECK(uses.loads == 1);
}

TEST_CASE("A tessellation control program that reads its invocation ID declares it once",
          "[shader][tessellation]") {
    const std::vector<u32> code{
        Emit({S2RInvocationId, AstGeneric0FromR0, Exit}, "tcs_store_invocation_read")};
    REQUIRE_FALSE(code.empty());
    const InvocationIdUses uses{FindInvocationId(code)};
    REQUIRE(uses.variables.size() == 1);
    CHECK(uses.loads == 2);
}
