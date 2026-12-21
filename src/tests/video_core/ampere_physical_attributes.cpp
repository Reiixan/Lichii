// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "shader_recompiler/frontend/maxwell/structured_control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"

namespace {
using Shader::Ampere::Instruction;
using Shader::Ampere::LowerToMaxwell;
namespace IR = Shader::IR;

constexpr Instruction Exit{{0x0000794d, 0, 0x03800000, 0}};
// AL2P R16, R7, 0xbc as Metroid Prime 4: Beyond - Nintendo Switch 2 Edition's vertex shaders
// encode it (seedds/nxnative#3930).
constexpr Instruction Metroid{{0x07107920, 0x0000bc00, 0, 0x000e3000}};

// AL2P Rd, Ra, offset.
constexpr Instruction Al2p(u32 dest, u32 index, u32 offset) {
    return {{0x7920 | (dest << 16) | (index << 24), offset << 8, 0, 0}};
}
// ALD Rd, a[Ra + address], RZ with components and .PHYS.
constexpr Instruction Ald(u32 dest, u32 index, u32 address, u32 components, bool physical) {
    return {{0x7321 | (dest << 16) | (index << 24), 0xff | (address << 8),
             ((components - 1) << 10) | (physical ? 1U << 13 : 0U), 0}};
}
// AST a[Ra + address], Rb, RZ with components and .PHYS.
constexpr Instruction Ast(u32 index, u32 address, u32 value, u32 components, bool physical) {
    return {{0x7322 | (0xffU << 16) | (index << 24), value | (address << 8),
             0xff | ((components - 1) << 10) | (physical ? 1U << 13 : 0U), 0}};
}

class VertexEnvironment final : public Shader::Environment {
public:
    explicit VertexEnvironment(std::span<const u64> code_,
                               Shader::Stage stage_ = Shader::Stage::VertexB)
        : code{code_} {
        stage = stage_;
        is_proprietary_driver = true;
        std::memset(&sph, 0, sizeof(sph));
        sph.common0.sph_type.Assign(1);
        sph.common0.version.Assign(3);
        sph.common0.shader_type.Assign(stage == Shader::Stage::VertexB ? 1 : stage == Shader::Stage::TessellationControl ? 2 : 3);
        sph.vtg.imap_generic_vector[0] = 0x0f;  // generic 0 in
        sph.vtg.omap_systemb.raw = 0xf0;        // position out
        sph.vtg.omap_generic_vector[0] = 0xf0;  // generic 1 out
    }
    u64 ReadInstruction(u32 address) override {
        for (u32 index = 0; index < code.size(); ++index) {
            if (address == 0x50 + index * 8 + ((index + 1) / 3) * 8) {
                return code[index];
            }
        }
        FAIL("Read outside the vertex program at " << address);
        return 0;
    }
    u32 ReadCbufValue(u32 bank, u32 offset) override { return (bank << 16) | offset; }
    Shader::TextureType ReadTextureType(u32) override { return Shader::TextureType::Color2D; }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override { return false; }
    u32 ReadViewportTransformState() override { return 1; }
    u32 TextureBoundBuffer() const override { return 15; }
    u32 LocalMemorySize() const override { return 0; }
    u32 SharedMemorySize() const override { return 0; }
    std::array<u32, 3> WorkgroupSize() const override { return {1, 1, 1}; }
    bool HasHLEMacroState() const override { return false; }
    bool HasNativeInstructions() const override { return true; }
    bool IsNativeProgram() const override { return true; }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    std::span<const u64> code;
};
} // namespace

TEST_CASE("Ampere AL2P lowers to Maxwell AL2P", "[video_core][ampere]") {
    const auto lowered = LowerToMaxwell(std::array{Metroid, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    REQUIRE(lowered.instructions[0] == (0xefa0000000070000ULL | 16 | (u64{7} << 8) | (u64{0xbc} << 20)));

    auto vertex = Metroid;
    vertex.words[1] |= 0x01;
    auto wide = Metroid;
    wide.words[2] = 1U << 10;
    for (const auto invalid : {vertex, wide}) {
        REQUIRE_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    }
}

TEST_CASE("Ampere ALD and AST .PHYS read and write attributes at an AL2P address",
          "[video_core][ampere]") {
    const std::array code{
        Al2p(16, 7, 0x80), Ald(0, 16, 0, 4, true),
        Al2p(17, 7, 0x90), Ast(17, 0, 0, 4, true),
        Ast(255, 0x70, 0, 4, false), Exit,
    };
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(lowered);
    REQUIRE(((lowered.instructions[1] >> 8) & 0xff) == 16);
    REQUIRE(((lowered.instructions[3] >> 8) & 0xff) == 17);

    VertexEnvironment env{lowered.instructions};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool;
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, Shader::Maxwell::Location{0x50}};
    Shader::ObjectPool<IR::Inst> inst_pool;
    Shader::ObjectPool<IR::Block> block_pool;
    auto program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                     Shader::HostTranslateInfo{});
    REQUIRE(program.info.loads_indexed_attributes);
    REQUIRE(program.info.stores_indexed_attributes);
    size_t loads = 0, stores = 0;
    for (IR::Block* const block : program.blocks) {
        for (const IR::Inst& inst : block->Instructions()) {
            loads += inst.GetOpcode() == IR::Opcode::GetAttributeIndexed;
            stores += inst.GetOpcode() == IR::Opcode::SetAttributeIndexed;
        }
    }
    REQUIRE(loads == 4);
    REQUIRE(stores == 4);
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    const auto spirv = Shader::Backend::SPIRV::EmitSPIRV(profile, program);
    REQUIRE(spirv.size() > 5);
    REQUIRE(spirv[0] == 0x07230203);
}

TEST_CASE("Ampere attribute indexing stays rejected outside .PHYS", "[video_core][ampere]") {
    for (const auto invalid : {
             Ald(0, 16, 0, 1, false),      // indexed without .PHYS
             Ast(16, 0, 0, 1, false),
             Ald(0, 16, 0x80, 1, true),    // .PHYS with an address as well
             Ast(16, 0x80, 0, 1, true),
             Ald(0, 255, 0, 1, true),      // .PHYS without an address register
         }) {
        REQUIRE_FALSE(LowerToMaxwell(std::array{Al2p(16, 7, 0x80), invalid, Exit}));
    }
    for (const auto stage : {Shader::Ampere::TessellationStage::Control,
                             Shader::Ampere::TessellationStage::Evaluation}) {
        for (const auto access : {Ald(0, 16, 0, 1, true), Ast(16, 0, 0, 1, true)}) {
            REQUIRE_FALSE(LowerToMaxwell(std::array{Al2p(16, 7, 0x80), access, Exit}, false,
                                         false, {}, stage));
        }
    }
}

TEST_CASE("Maxwell indexed attribute stores stay refused in tessellation control shaders",
          "[video_core][ampere]") {
    // Their outputs are per-invocation arrays, which the indexed store does not index.
    const auto lowered = LowerToMaxwell(std::array{Al2p(16, 7, 0x80), Ast(16, 0, 0, 1, true), Exit});
    REQUIRE(lowered);
    const auto translate = [&](Shader::Stage stage) {
        VertexEnvironment env{lowered.instructions, stage};
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool;
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, Shader::Maxwell::Location{0x50}};
        Shader::ObjectPool<IR::Inst> inst_pool;
        Shader::ObjectPool<IR::Block> block_pool;
        return Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                 Shader::HostTranslateInfo{})
            .info.stores_indexed_attributes;
    };
    REQUIRE(translate(Shader::Stage::TessellationEval));
    REQUIRE_THROWS(translate(Shader::Stage::TessellationControl));
}
