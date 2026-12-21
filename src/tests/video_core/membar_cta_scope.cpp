// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// MEMBAR.CTA orders memory within a workgroup. Programs of stages without one get a device-wide
// memory barrier instead, which each backend allows in every stage; compute programs keep the
// workgroup barrier. In SPIR-V, BAR in a tessellation control program orders only its outputs
// (the Invocation memory scope and no semantics, as glslang emits barrier()), or memory at the
// device scope when it has coherent memory to order: the Workgroup memory scope there would need
// the Vulkan memory model.
// The programs are written by hand from the instruction encodings.

#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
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
#include "shader_recompiler/backend/glasm/emit_glasm.h"
#include "shader_recompiler/backend/glsl/emit_glsl.h"
#endif

namespace {

using Shader::Stage;

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
// MEMBAR.CTA
constexpr u64 MembarCta = 0xEF98000000070000ULL;
// BAR.SYNC 0x0, 0x0
constexpr u64 Bar = 0xF0A81B8000070000ULL;

constexpr u32 OpConstant = 43;
constexpr u32 OpControlBarrier = 224;
constexpr u32 OpMemoryBarrier = 225;
constexpr u32 ScopeDevice = 1;
constexpr u32 ScopeWorkgroup = 2;
constexpr u32 ScopeInvocation = 4;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    HandWrittenEnvironment(Stage stage_, u64 barrier) {
        stage = stage_;
        start_address = 0;
        code_base = stage == Stage::Compute ? 0 : sizeof(Shader::ProgramHeader);
        if (stage == Stage::Geometry) {
            sph.common3.output_topology.Assign(Shader::OutputTopology::TriangleStrip);
            sph.common4.max_output_vertices.Assign(3);
        }
        const std::array instructions{barrier, Exit};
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
    u32 code_base{};
};

struct Translation {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};

    Shader::IR::Program Translate(HandWrittenEnvironment& env) {
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, env.CfgOffset()};
        return Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                 Shader::HostTranslateInfo{});
    }
};

const char* StageName(Stage stage) {
    switch (stage) {
    case Stage::VertexB:
        return "vertex";
    case Stage::TessellationControl:
        return "tess_control";
    case Stage::TessellationEval:
        return "tess_eval";
    case Stage::Geometry:
        return "geometry";
    case Stage::Fragment:
        return "fragment";
    case Stage::Compute:
        return "compute";
    default:
        return "other";
    }
}

struct BarrierScopes {
    std::vector<u32> memory_barriers;   ///< The memory scope of each OpMemoryBarrier
    std::vector<u32> control_memory;    ///< The memory scope of each OpControlBarrier
    std::vector<u32> control_execution; ///< The execution scope of each OpControlBarrier
    std::vector<u32> control_semantics; ///< The memory semantics of each OpControlBarrier
};

/// The scopes of the module's barriers, in order.
BarrierScopes Scopes(const std::vector<u32>& code) {
    std::unordered_map<u32, u32> constants;
    std::vector<u32> memory_ids;
    std::vector<u32> control_memory_ids;
    std::vector<u32> control_execution_ids;
    std::vector<u32> control_semantics_ids;
    for (std::size_t word = 5; word < code.size();) {
        const u32 opcode{code[word] & 0xffff};
        const u32 count{code[word] >> 16};
        if (count == 0) {
            break;
        }
        if (opcode == OpConstant && count == 4) {
            constants[code[word + 2]] = code[word + 3];
        } else if (opcode == OpMemoryBarrier) {
            memory_ids.push_back(code[word + 1]);
        } else if (opcode == OpControlBarrier) {
            control_execution_ids.push_back(code[word + 1]);
            control_memory_ids.push_back(code[word + 2]);
            control_semantics_ids.push_back(code[word + 3]);
        }
        word += count;
    }
    const auto values{[&](const std::vector<u32>& ids) {
        std::vector<u32> out;
        for (const u32 id : ids) {
            out.push_back(constants.contains(id) ? constants[id] : ~0U);
        }
        return out;
    }};
    return {values(memory_ids), values(control_memory_ids), values(control_execution_ids),
            values(control_semantics_ids)};
}

std::vector<u32> Emit(Stage stage, u64 barrier, const char* name, bool coherent = false) {
    HandWrittenEnvironment env{stage, barrier};
    Translation translation;
    Shader::IR::Program program{translation.Translate(env)};
    program.info.requires_coherent_global_memory = coherent;
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010600;
    Shader::Backend::Bindings bindings;
    std::vector<u32> code{Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings)};
    if (const char* const output_dir{std::getenv("EDEN_MEMBAR_TEST_OUTPUT")}) {
        std::ofstream file{std::filesystem::path{output_dir} /
                               fmt::format("{}_{}.spv", name, StageName(stage)),
                           std::ios::binary};
        file.write(reinterpret_cast<const char*>(code.data()),
                   static_cast<std::streamsize>(code.size() * sizeof(u32)));
    }
    return code;
}

/// The memory scope of a workgroup barrier in SPIR-V
u32 ExpectedMemoryScope(Stage stage) {
    return stage == Stage::Compute ? ScopeWorkgroup : ScopeDevice;
}

} // Anonymous namespace

TEST_CASE("MEMBAR.CTA keeps the workgroup scope only in compute programs", "[shader][membar]") {
    for (const Stage stage : {Stage::VertexB, Stage::TessellationControl, Stage::TessellationEval,
                              Stage::Geometry, Stage::Fragment, Stage::Compute}) {
        CAPTURE(StageName(stage));
        const std::vector<u32> code{Emit(stage, MembarCta, "membar_cta")};
        REQUIRE_FALSE(code.empty());
        const BarrierScopes scopes{Scopes(code)};
        REQUIRE(scopes.memory_barriers.size() == 1);
        CHECK(scopes.memory_barriers[0] == ExpectedMemoryScope(stage));
    }
}

TEST_CASE("BAR in a tessellation control program orders only its outputs unless memory is coherent",
          "[shader][membar]") {
    {
        // As glslang emits barrier() in a tessellation control shader
        const std::vector<u32> code{Emit(Stage::TessellationControl, Bar, "bar")};
        REQUIRE_FALSE(code.empty());
        const BarrierScopes scopes{Scopes(code)};
        REQUIRE(scopes.control_execution.size() == 1);
        CHECK(scopes.control_execution[0] == ScopeWorkgroup);
        CHECK(scopes.control_memory[0] == ScopeInvocation);
        CHECK(scopes.control_semantics[0] == 0);
    }
    {
        // Coherent global memory has to be ordered too, at the device scope.
        const std::vector<u32> code{Emit(Stage::TessellationControl, Bar, "bar_coherent", true)};
        REQUIRE_FALSE(code.empty());
        const BarrierScopes scopes{Scopes(code)};
        REQUIRE(scopes.control_execution.size() == 1);
        CHECK(scopes.control_execution[0] == ScopeWorkgroup);
        CHECK(scopes.control_memory[0] == ScopeDevice);
        CHECK(scopes.control_semantics[0] != 0);
    }
    {
        const std::vector<u32> code{Emit(Stage::Compute, Bar, "bar")};
        REQUIRE_FALSE(code.empty());
        const BarrierScopes scopes{Scopes(code)};
        REQUIRE(scopes.control_execution.size() == 1);
        CHECK(scopes.control_execution[0] == ScopeWorkgroup);
        CHECK(scopes.control_memory[0] == ScopeWorkgroup);
        CHECK(scopes.control_semantics[0] != 0);
    }
}

#ifdef LICHII_TEST_GL_BACKENDS
TEST_CASE("MEMBAR.CTA is a workgroup barrier in GLSL and GLASM only in compute programs",
          "[shader][membar]") {
    for (const Stage stage : {Stage::VertexB, Stage::TessellationControl, Stage::TessellationEval,
                              Stage::Geometry, Stage::Fragment, Stage::Compute}) {
        CAPTURE(StageName(stage));
        const bool compute{stage == Stage::Compute};
        {
            HandWrittenEnvironment env{stage, MembarCta};
            Translation translation;
            Shader::IR::Program program{translation.Translate(env)};
            const std::string glsl{Shader::Backend::GLSL::EmitGLSL(Shader::Profile{}, program)};
            CHECK((glsl.find("groupMemoryBarrier();") != std::string::npos) == compute);
            CHECK((glsl.find("memoryBarrier();") != std::string::npos) != compute);
        }
        {
            HandWrittenEnvironment env{stage, MembarCta};
            Translation translation;
            Shader::IR::Program program{translation.Translate(env)};
            const std::string glasm{
                Shader::Backend::GLASM::EmitGLASM(Shader::Profile{}, {}, program)};
            CHECK((glasm.find("MEMBAR.CTA;") != std::string::npos) == compute);
            CHECK((glasm.find("MEMBAR;") != std::string::npos) != compute);
        }
    }
}
#endif
