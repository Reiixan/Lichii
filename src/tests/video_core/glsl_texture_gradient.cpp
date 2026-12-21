// SPDX-License-Identifier: GPL-3.0-or-later

// TXD packs its derivatives as dx.x, dy.x, dx.y, dy.y: the SPIR-V backend takes dPdx from
// components 0 and 2 and dPdy from 1 and 3, and GLASM moves xz to dPdx and yw to dPdy. The GLSL
// backend's two-component textureGrad has to read them the same way. The program is written by
// hand: one 2D texture descriptor and one ImageGradient.

#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/glsl/emit_glsl.h"
#include "shader_recompiler/frontend/ir/abstract_syntax_list.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/modifiers.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {

using Shader::TextureType;

/// The GLSL line that samples with explicit gradients, from a program with one ImageGradient.
std::string GradientLine(TextureType type, u32 num_derivatives) {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool;
    Shader::IR::Block block{inst_pool};
    Shader::IR::IREmitter ir{block};
    // Array textures take the layer as one more coordinate, as the frontend builds them.
    const bool is_array{type == TextureType::ColorArray1D || type == TextureType::ColorArray2D};
    const Shader::IR::Value coords{
        num_derivatives == 1
            ? (is_array ? ir.CompositeConstruct(ir.Imm32(0.5f), ir.Imm32(1.0f))
                        : Shader::IR::Value{ir.Imm32(0.5f)})
            : (is_array ? ir.CompositeConstruct(ir.Imm32(0.25f), ir.Imm32(0.75f), ir.Imm32(1.0f))
                        : ir.CompositeConstruct(ir.Imm32(0.25f), ir.Imm32(0.75f)))};
    const Shader::IR::Value derivatives{
        num_derivatives == 1 ? ir.CompositeConstruct(ir.Imm32(1.0f), ir.Imm32(2.0f))
                             : ir.CompositeConstruct(ir.Imm32(1.0f), ir.Imm32(2.0f), ir.Imm32(3.0f),
                                                     ir.Imm32(4.0f))};
    // The texture pass's form: ImageGradient with the descriptor index in its flags.
    Shader::IR::TextureInstInfo info{};
    info.type.Assign(type);
    info.descriptor_index.Assign(0);
    info.num_derivatives.Assign(num_derivatives);
    block.PrependNewInst(
        block.end(), Shader::IR::Opcode::ImageGradient,
        {Shader::IR::Value{u32{0}}, coords, derivatives, Shader::IR::Value{}, Shader::IR::Value{}},
        info.raw);

    Shader::IR::Program program;
    program.stage = Shader::Stage::Fragment;
    program.blocks.push_back(&block);
    program.post_order_blocks.push_back(&block);
    Shader::IR::AbstractSyntaxNode block_node{};
    block_node.type = Shader::IR::AbstractSyntaxNode::Type::Block;
    block_node.data.block = &block;
    Shader::IR::AbstractSyntaxNode return_node{};
    return_node.type = Shader::IR::AbstractSyntaxNode::Type::Return;
    program.syntax_list = {block_node, return_node};
    program.info.texture_descriptors.push_back({.type = type, .count = 1});

    const std::string glsl{Shader::Backend::GLSL::EmitGLSL(Shader::Profile{}, program)};
    const size_t at{glsl.find("textureGrad(")};
    REQUIRE(at != std::string::npos);
    const size_t line_start{glsl.rfind('\n', at) + 1};
    return glsl.substr(line_start, glsl.find('\n', at) - line_start);
}

bool Contains(std::string_view text, std::string_view part) {
    return text.find(part) != std::string_view::npos;
}

} // Anonymous namespace

TEST_CASE("GLSL 2D textureGrad reads dPdx from xz and dPdy from yw",
          "[shader][glsl][texture_gradient]") {
    for (const TextureType type : {TextureType::Color2D, TextureType::ColorArray2D}) {
        const std::string line{GradientLine(type, 2)};
        INFO(line);
        CHECK(Contains(line, ".xz),vec2("));
        CHECK(Contains(line, ".yw));"));
        CHECK_FALSE(Contains(line, ".yz"));
    }
}

TEST_CASE("GLSL 1D textureGrad reads dPdx from x and dPdy from y",
          "[shader][glsl][texture_gradient]") {
    const std::string line{GradientLine(TextureType::Color1D, 1)};
    INFO(line);
    CHECK(Contains(line, ".x),float("));
    CHECK(Contains(line, ".y));"));
}
