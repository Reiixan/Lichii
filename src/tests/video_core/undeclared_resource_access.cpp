// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Programs that read or write a resource the SPIR-V backend would not declare. In a program that
// loads attributes by index, the header no longer clears a system input an instruction reads
// directly; a patch access outside the tessellation stages that declare patches is refused. The
// programs are written by hand from the instruction encodings.

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ir/attribute.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/program_header.h"

namespace {

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
constexpr u64 RZ = 0xFF;
// Bits 16..19 of every instruction: execute under PT, always.
constexpr u64 Always = 0x70000;

// ALD Rd, a[Rindex + offset] and AST a[RZ + offset], Rs, 32 bits: the register in bits 0..7, the
// index register in 8..15 (RZ for a direct access), the byte offset in 20..29, .P (patch) in bit
// 31 and the vertex register in 39..46.
constexpr u64 Ald(u64 dest, u64 index, u64 offset, bool patch = false) {
    return 0xEFD8000000000000ULL | (RZ << 39) | (u64{patch} << 31) | (offset << 20) | Always |
           (index << 8) | dest;
}
constexpr u64 Ast(u64 src, u64 offset, bool patch = false) {
    return 0xEFF0000000000000ULL | (RZ << 39) | (u64{patch} << 31) | (offset << 20) | Always |
           (RZ << 8) | src;
}
// LDC.64 R2, c[0x0][0x110]: a storage buffer address, in the range the tracking pass looks in.
constexpr u64 LoadStorageAddress =
    0xEF90000000000000ULL | (5ULL << 48) | (0x110ULL << 20) | Always | (RZ << 8) | 2;
// VOTE.ANY R4, PT, PT: the ballot of the warp in R4.
constexpr u64 VoteAnyBallot =
    0x50D8000000000000ULL | (1ULL << 48) | (7ULL << 45) | (7ULL << 39) | Always | 4;
// POPC R5, R4.
constexpr u64 PopcountBallot = 0x5C08000000000000ULL | (4ULL << 20) | Always | 5;
// ATOM.E.ADD R0, [R2], R5: op ADD (0), size U32 (0), .E in bit 48.
constexpr u64 AtomicAddPopcount =
    0xED00000000000000ULL | (1ULL << 48) | (5ULL << 20) | Always | (2ULL << 8) | 0;

constexpr u64 Generic0X = 0x80;
constexpr u64 Generic1X = 0x90;
constexpr u64 PositionX = 0x70;
constexpr u64 Patch0 = 0x18; // The first generic patch component.

class HandWrittenEnvironment final : public Shader::Environment {
public:
    HandWrittenEnvironment(Shader::Stage stage_, const std::vector<u64>& instructions) {
        stage = stage_;
        start_address = 0;
        // An all-zero program header: it lists no attribute.
        code_base = sizeof(Shader::ProgramHeader);
        // A scheduling word wherever the decoder expects one.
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

struct Emitted {
    Shader::Info info;
    std::size_t words{};
    std::string refusal;
};

/// Translates and emits the program; the refusal is the message of the NotImplementedException
/// either throws, or "".
Emitted Emit(Shader::Stage stage, const std::vector<u64>& instructions,
             const Shader::HostTranslateInfo& host = {}) {
    HandWrittenEnvironment env{stage, instructions};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Emitted emitted;
    try {
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, env.CfgOffset()};
        Shader::IR::Program program{
            Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host)};
        emitted.info = program.info;
        Shader::Profile profile{};
        profile.supported_spirv = 0x00010300;
        Shader::Backend::Bindings bindings;
        emitted.words = Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings).size();
    } catch (const Shader::NotImplementedException& e) {
        emitted.refusal = e.what();
    }
    return emitted;
}

} // Anonymous namespace

TEST_CASE("A direct position read survives an indexed load whose header leaves it out",
          "[shader][undeclared_resource_access]") {
    // The header lists nothing; the program loads a generic by index and reads its position and
    // another generic directly, storing them to outputs. The generic read checks only the info
    // the header leaves alone.
    const Emitted emitted =
        Emit(Shader::Stage::TessellationEval,
             {Ald(0, 1, Generic0X), Ald(2, RZ, PositionX), Ald(3, RZ, Generic1X), Ast(0, Generic0X),
              Ast(2, Generic0X + 4), Ast(3, Generic0X + 8), Exit});
    REQUIRE(emitted.refusal.empty());
    CHECK(emitted.info.loads_indexed_attributes);
    CHECK(emitted.info.loads[Shader::IR::Attribute::PositionX]);
    CHECK_FALSE(emitted.info.loads[Shader::IR::Attribute::Generic1X]);
    CHECK(emitted.words > 0);
}

TEST_CASE("The primitive id a geometry atomic is compacted by survives an indexed load",
          "[shader][undeclared_resource_access]") {
    // A warp-aggregated append to a storage buffer, which GeometryCompactionPass rewrites to a
    // slot of the primitive id, in a program that also loads an attribute by index under a header
    // without the primitive id.
    Shader::HostTranslateInfo host{};
    host.single_lane_geometry_subgroups = true;
    const Emitted emitted =
        Emit(Shader::Stage::Geometry,
             {LoadStorageAddress, VoteAnyBallot, PopcountBallot, AtomicAddPopcount,
              Ald(6, 1, Generic0X), Ast(6, Generic0X), Exit},
             host);
    REQUIRE(emitted.refusal.empty());
    CHECK(emitted.info.loads_indexed_attributes);
    CHECK(emitted.info.loads[Shader::IR::Attribute::PrimitiveId]);
    CHECK(emitted.words > 0);
}

TEST_CASE("A patch load outside the tessellation stages is refused",
          "[shader][undeclared_resource_access]") {
    const Emitted emitted =
        Emit(Shader::Stage::VertexB, {Ald(0, RZ, Patch0, true), Ast(0, Generic0X), Exit});
    CHECK(emitted.refusal.find("Patch load") != std::string::npos);
}

TEST_CASE("A patch store outside tessellation control is refused",
          "[shader][undeclared_resource_access]") {
    const Emitted emitted = Emit(Shader::Stage::VertexB, {Ast(RZ, Patch0, true), Exit});
    CHECK(emitted.refusal.find("Patch store") != std::string::npos);
}

TEST_CASE("Tessellation programs still access their patches",
          "[shader][undeclared_resource_access]") {
    const Emitted load = Emit(Shader::Stage::TessellationEval,
                              {Ald(0, RZ, Patch0, true), Ast(0, Generic0X), Exit});
    CHECK(load.refusal.empty());
    CHECK(load.words > 0);
    const Emitted store = Emit(Shader::Stage::TessellationControl, {Ast(RZ, Patch0, true), Exit});
    CHECK(store.refusal.empty());
    CHECK(store.words > 0);
}
