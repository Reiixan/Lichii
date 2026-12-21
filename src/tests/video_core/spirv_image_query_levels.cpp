// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/profile.h"

namespace {
using namespace Shader;

class QueryEnvironment final : public Environment {
public:
    QueryEnvironment() {
        stage = Stage::Compute;
    }
    u64 ReadInstruction(u32) override {
        return 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    TextureType ReadTextureType(u32) override {
        return {};
    }
    TexturePixelFormat ReadTexturePixelFormat(u32) override {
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
    std::optional<ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}
};

constexpr u32 OpImageQuerySize = 104;
constexpr u32 OpImageQueryLevels = 106;

size_t Count(const std::vector<u32>& code, u32 opcode) {
    size_t n = 0;
    for (size_t i = 5; i < code.size();) {
        const u32 count = code[i] >> 16;
        REQUIRE(count > 0);
        n += (code[i] & 0xffff) == opcode;
        i += count;
    }
    return n;
}

// A compute program that writes the mip level count TXQ reads of a 2D texture to global memory.
std::vector<u32> EmitLevelsQuery(bool multisample) {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::IREmitter ir{block};
    const IR::U32 a{ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x110))};
    const IR::U32 b{ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x114))};
    IR::TextureInstInfo info{};
    info.type.Assign(TextureType::Color2D);
    info.descriptor_index.Assign(0);
    const IR::Value query{ir.ImageQueryDimension(ir.Imm32(0), ir.Imm32(0), ir.Imm1(false), info)};
    // As the texture pass leaves it, bound to descriptor 0.
    query.InstRecursive()->ReplaceOpcode(IR::Opcode::ImageQueryDimensions);
    const IR::U64 address{ir.PackUint2x32(ir.CompositeConstruct(a, b))};
    ir.WriteGlobal32(address, IR::U32{ir.CompositeExtract(query, 3)});

    IR::Program program;
    program.stage = Stage::Compute;
    program.workgroup_size = {1, 1, 1};
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    HostTranslateInfo host{};
    host.min_ssbo_alignment = 16;
    QueryEnvironment env;
    Optimization::GlobalMemoryToStorageBufferPass(env, program, host);
    Optimization::CollectShaderInfoPass(env, program);
    program.info.native_global_bounds = true;
    program.info.constant_buffer_descriptors = {{0, 1}};
    program.info.texture_descriptors = {
        {.type = TextureType::Color2D, .is_multisample = multisample, .count = 1}};

    Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.support_int64 = true;
    profile.support_descriptor_aliasing = true;
    profile.unified_descriptor_binding = true;
    profile.min_ssbo_alignment = 16;
    return Backend::SPIRV::EmitSPIRV(profile, program);
}

} // Anonymous namespace

TEST_CASE("TXQ of a multisampled texture's levels emits no OpImageQueryLevels",
          "[spirv_emission]") {
    // OpImageQueryLevels requires MS 0 (SPIR-V 3.37.10); a multisampled image has one level.
    const std::vector<u32> multisampled{EmitLevelsQuery(true)};
    CHECK(Count(multisampled, OpImageQuerySize) == 1);
    CHECK(Count(multisampled, OpImageQueryLevels) == 0);
    CHECK(Count(EmitLevelsQuery(false), OpImageQueryLevels) == 1);
}
