// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// An attribute load with a register offset (ALD a[Rn + offset]) goes through an indexed load
// function in the SPIR-V and GLSL backends. In tessellation control, tessellation evaluation and
// geometry programs the inputs are arrays of vertices, so that function takes the vertex and
// indexes by it. The GLSL check needs the OpenGL backends. The programs are written by hand from
// the instruction encodings.

#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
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
#ifdef LICHII_TEST_GL_BACKENDS
#include "shader_recompiler/backend/glsl/emit_glsl.h"
#endif

namespace {

using Shader::Stage;

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
// S2R R3, SR_INVOCATION_ID
constexpr u64 S2RInvocationIdR3 = 0xF0C8000001170003ULL;
// ALD.32 R2, a[0x80] (generic input 0, component x), vertex RZ
constexpr u64 AldR2Generic0 = 0xEFD87F800807FF02ULL;
// ALD.32 R0, a[R2 + 0x80], vertex R3
constexpr u64 AldR0IndexedVertexR3 = 0xEFD8018008070200ULL;
// ALD.32 R0, a[R2 + 0x80], vertex RZ
constexpr u64 AldR0IndexedVertexRZ = 0xEFD87F8008070200ULL;
// AST.32 a[0x80], R0 (generic output 0, component x), vertex RZ
constexpr u64 AstGeneric0FromR0 = 0xEFF07F800807FF00ULL;

constexpr u32 OpTypeVector = 23;
constexpr u32 OpTypeArray = 28;
constexpr u32 OpTypeStruct = 30;
constexpr u32 OpTypePointer = 32;
constexpr u32 OpConstant = 43;
constexpr u32 OpFunction = 54;
constexpr u32 OpFunctionParameter = 55;
constexpr u32 OpFunctionCall = 57;
constexpr u32 OpVariable = 59;
constexpr u32 OpAccessChain = 65;
constexpr u32 StorageClassInput = 1;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    HandWrittenEnvironment(Stage stage_, const std::vector<u64>& instructions) {
        stage = stage_;
        start_address = 0;
        code_base = sizeof(Shader::ProgramHeader);
        sph.common0.sph_type.Assign(1);
        switch (stage) {
        case Stage::TessellationControl:
            sph.common0.shader_type.Assign(2);
            sph.common2.threads_per_input_primitive.Assign(3);
            break;
        case Stage::TessellationEval:
            sph.common0.shader_type.Assign(3);
            break;
        case Stage::Geometry:
            sph.common0.shader_type.Assign(4);
            sph.common3.output_topology.Assign(Shader::OutputTopology::PointList);
            sph.common4.max_output_vertices.Assign(1);
            sph.common2.threads_per_input_primitive.Assign(1);
            break;
        default:
            break;
        }
        // The header lists the inputs an indexed load may read: position and generic 0.
        sph.vtg.imap_systemb.raw = 0xf0;
        sph.vtg.imap_generic_vector[0] = 0x0f;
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

const char* StageName(Stage stage) {
    switch (stage) {
    case Stage::TessellationControl:
        return "tess_control";
    case Stage::TessellationEval:
        return "tess_eval";
    case Stage::Geometry:
        return "geometry";
    default:
        return "other";
    }
}

/// A program that loads generic input 0 at a register offset and stores the value to generic
/// output 0. The tessellation control program loads from its own invocation's vertex.
std::vector<u64> IndexedLoadProgram(Stage stage) {
    if (stage == Stage::TessellationControl) {
        return {S2RInvocationIdR3, AldR2Generic0, AldR0IndexedVertexR3, AstGeneric0FromR0, Exit};
    }
    return {AldR2Generic0, AldR0IndexedVertexRZ, AstGeneric0FromR0, Exit};
}

struct Translation {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};

    Shader::IR::Program Translate(Stage stage) {
        HandWrittenEnvironment env{stage, IndexedLoadProgram(stage)};
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, env.CfgOffset()};
        Shader::IR::Program program{Shader::Maxwell::TranslateProgram(
            inst_pool, block_pool, env, cfg, Shader::HostTranslateInfo{})};
        REQUIRE(program.info.loads_indexed_attributes);
        return program;
    }
};

Shader::RuntimeInfo MakeRuntimeInfo(const Shader::IR::Program& program) {
    Shader::RuntimeInfo runtime_info{};
    runtime_info.previous_stage_stores = program.info.loads;
    runtime_info.tess_primitive = Shader::TessPrimitive::Triangles;
    return runtime_info;
}

std::vector<u32> Emit(Stage stage) {
    Translation translation;
    Shader::IR::Program program{translation.Translate(stage)};
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010600;
    Shader::Backend::Bindings bindings;
    std::vector<u32> code{
        Shader::Backend::SPIRV::EmitSPIRV(profile, MakeRuntimeInfo(program), program, bindings)};
    if (const char* const output_dir{std::getenv("EDEN_TESS_INDEXED_TEST_OUTPUT")}) {
        std::ofstream file{std::filesystem::path{output_dir} /
                               fmt::format("indexed_load_{}.spv", StageName(stage)),
                           std::ios::binary};
        file.write(reinterpret_cast<const char*>(code.data()),
                   static_cast<std::streamsize>(code.size() * sizeof(u32)));
    }
    return code;
}

struct Module {
    struct Instruction {
        u32 opcode;
        std::vector<u32> operands;
    };
    std::vector<Instruction> instructions;
    std::unordered_map<u32, std::vector<u32>> types; ///< Type id to its instruction operands
    std::unordered_map<u32, u32> type_opcodes;
    std::unordered_map<u32, u32> constants;
    std::unordered_map<u32, u32> variable_types; ///< Input variable id to its pointer type
    std::unordered_map<u32, std::size_t> parameter_counts;
};

Module Parse(const std::vector<u32>& code) {
    Module module;
    u32 function{};
    for (std::size_t word = 5; word < code.size();) {
        const u32 opcode{code[word] & 0xffff};
        const u32 count{code[word] >> 16};
        if (count == 0) {
            break;
        }
        std::vector<u32> operands(code.begin() + static_cast<std::ptrdiff_t>(word + 1),
                                  code.begin() + static_cast<std::ptrdiff_t>(word + count));
        switch (opcode) {
        case OpTypeVector:
        case OpTypeArray:
        case OpTypeStruct:
        case OpTypePointer:
            module.types[operands[0]] = operands;
            module.type_opcodes[operands[0]] = opcode;
            break;
        case OpConstant:
            module.constants[operands[1]] = operands[2];
            break;
        case OpVariable:
            if (operands[2] == StorageClassInput) {
                module.variable_types[operands[1]] = operands[0];
            }
            break;
        case OpFunction:
            function = operands[1];
            module.parameter_counts[function] = 0;
            break;
        case OpFunctionParameter:
            ++module.parameter_counts[function];
            break;
        default:
            break;
        }
        module.instructions.push_back({opcode, std::move(operands)});
        word += count;
    }
    return module;
}

/// The type a pointer type points to
u32 Pointee(const Module& module, u32 pointer_type) {
    return module.types.at(pointer_type)[2];
}

/// Every function call passes as many arguments as its callee has parameters.
bool CallArgumentsMatch(const Module& module) {
    for (const Module::Instruction& inst : module.instructions) {
        if (inst.opcode != OpFunctionCall) {
            continue;
        }
        const std::size_t arguments{inst.operands.size() - 3};
        if (module.parameter_counts.at(inst.operands[2]) != arguments) {
            return false;
        }
    }
    return true;
}

/// Every access chain into an input variable reaches the type its result points to.
std::size_t InputAccessChains(const Module& module, bool& all_match) {
    std::size_t chains{};
    all_match = true;
    for (const Module::Instruction& inst : module.instructions) {
        if (inst.opcode != OpAccessChain) {
            continue;
        }
        const auto variable{module.variable_types.find(inst.operands[2])};
        if (variable == module.variable_types.end()) {
            continue;
        }
        ++chains;
        u32 type{Pointee(module, variable->second)};
        for (std::size_t i = 3; i < inst.operands.size(); ++i) {
            const auto opcode{module.type_opcodes.find(type)};
            if (opcode == module.type_opcodes.end()) {
                all_match = false;
                break;
            }
            const std::vector<u32>& operands{module.types.at(type)};
            if (opcode->second == OpTypeStruct) {
                type = operands.at(1 + module.constants.at(inst.operands[i]));
            } else {
                type = operands[1];
            }
        }
        all_match = all_match && type == Pointee(module, inst.operands[0]);
    }
    return chains;
}

#ifdef LICHII_TEST_GL_BACKENDS
const char* GlslStageExtension(Stage stage) {
    switch (stage) {
    case Stage::TessellationControl:
        return "tesc";
    case Stage::TessellationEval:
        return "tese";
    default:
        return "geom";
    }
}

std::string EmitGlsl(Stage stage) {
    Translation translation;
    Shader::IR::Program program{translation.Translate(stage)};
    Shader::Backend::Bindings bindings;
    std::string glsl{Shader::Backend::GLSL::EmitGLSL(Shader::Profile{}, MakeRuntimeInfo(program),
                                                     program, bindings)};
    if (const char* const output_dir{std::getenv("EDEN_TESS_INDEXED_TEST_OUTPUT")}) {
        std::ofstream file{std::filesystem::path{output_dir} /
                           fmt::format("indexed_load.{}", GlslStageExtension(stage))};
        file << glsl;
    }
    return glsl;
}

/// Whether every call to IndexedAttrLoad passes a second argument after the offset
bool CallsPassVertex(const std::string& glsl) {
    static constexpr std::string_view call{"=IndexedAttrLoad(int("};
    std::size_t calls{};
    for (std::size_t at = glsl.find(call); at != std::string::npos; at = glsl.find(call, at + 1)) {
        ++calls;
        int depth{1};
        std::size_t end{at + call.size()};
        for (; end < glsl.size() && depth > 0; ++end) {
            depth += glsl[end] == '(' ? 1 : glsl[end] == ')' ? -1 : 0;
        }
        if (end >= glsl.size() || glsl[end] != ',') {
            return false;
        }
    }
    return calls > 0;
}
#endif

} // Anonymous namespace

TEST_CASE("An indexed attribute load in tessellation and geometry programs indexes by the vertex",
          "[shader][tessellation]") {
    for (const Stage stage :
         {Stage::TessellationControl, Stage::TessellationEval, Stage::Geometry}) {
        CAPTURE(StageName(stage));
        const std::vector<u32> code{Emit(stage)};
        REQUIRE_FALSE(code.empty());
        const Module module{Parse(code)};
        CHECK(CallArgumentsMatch(module));
        bool all_match{};
        // The direct load, and the indexed load function's position and generic cases
        CHECK(InputAccessChains(module, all_match) >= 3);
        CHECK(all_match);
    }
}

#ifdef LICHII_TEST_GL_BACKENDS
TEST_CASE("An indexed attribute load in tessellation and geometry programs indexes by the vertex "
          "in GLSL",
          "[shader][tessellation]") {
    for (const Stage stage :
         {Stage::TessellationControl, Stage::TessellationEval, Stage::Geometry}) {
        CAPTURE(StageName(stage));
        const std::string glsl{EmitGlsl(stage)};
        CHECK(glsl.find("float IndexedAttrLoad(int offset,uint vertex)") != std::string::npos);
        CHECK(glsl.find("return gl_in[vertex].gl_Position[masked_index];") != std::string::npos);
        CHECK(glsl.find("return in_attr0[vertex][masked_index];") != std::string::npos);
        CHECK(CallsPassVertex(glsl));
    }
}
#endif
