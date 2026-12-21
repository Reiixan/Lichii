// SPDX-License-Identifier: GPL-3.0-or-later

// GLASM's TXD for gradients with three derivative pairs. Constant propagation folds a 3D
// implicit-lod sample whose coordinates come with their derivatives into an ImageGradient with
// num_derivatives = 3: the coordinates, the derivatives of x and y packed as dx.x, dy.x, dx.y,
// dy.y, and the derivatives of z in the operand that otherwise holds the offset. The program is
// written by hand in that form, and a 2D gradient is the control. The emitted GLASM is checked as
// text: its moves are followed to the values each TXD operand register holds.

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/glasm/emit_glasm.h"
#include "shader_recompiler/frontend/ir/abstract_syntax_list.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/modifiers.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"

namespace {

using Shader::TextureType;
using Shader::IR::Value;

struct Gradient {
    TextureType type;
    u32 num_derivatives;
    bool lod_clamp;
};

/// The GLASM a program with one ImageGradient emits. Coordinates (0.25, 0.5[, 0.75]); x and y
/// derivatives dx.x = 1, dy.x = 2, dx.y = 3, dy.y = 4; for three pairs dx.z = 5 and dy.z = 6;
/// lod clamp 7.
std::string EmitGradient(const Gradient& gradient) {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool;
    Shader::IR::Block block{inst_pool};
    Shader::IR::IREmitter ir{block};
    const bool three{gradient.num_derivatives == 3};
    const Value coords{three ? ir.CompositeConstruct(ir.Imm32(0.25f), ir.Imm32(0.5f),
                                                     ir.Imm32(0.75f))
                             : ir.CompositeConstruct(ir.Imm32(0.25f), ir.Imm32(0.5f))};
    const Value derivatives{ir.CompositeConstruct(ir.Imm32(1.0f), ir.Imm32(2.0f), ir.Imm32(3.0f),
                                                  ir.Imm32(4.0f))};
    const Value third{three ? ir.CompositeConstruct(ir.Imm32(5.0f), ir.Imm32(6.0f)) : Value{}};
    const Value lod_clamp{gradient.lod_clamp ? Value{ir.Imm32(7.0f)} : Value{}};
    // The texture pass's form: ImageGradient with the descriptor index in its flags
    Shader::IR::TextureInstInfo info{};
    info.type.Assign(gradient.type);
    info.descriptor_index.Assign(0);
    info.num_derivatives.Assign(gradient.num_derivatives);
    info.has_lod_clamp.Assign(gradient.lod_clamp ? 1 : 0);
    block.PrependNewInst(block.end(), Shader::IR::Opcode::ImageGradient,
                         {Value{u32{0}}, coords, derivatives, third, lod_clamp}, info.raw);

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
    program.info.texture_descriptors.push_back({.type = gradient.type, .count = 1});

    Shader::Backend::Bindings bindings;
    return Shader::Backend::GLASM::EmitGLASM(Shader::Profile{}, Shader::RuntimeInfo{}, program,
                                             bindings);
}

std::vector<std::string> Split(std::string_view text, char separator) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t end = std::min(text.find(separator, start), text.size());
        parts.emplace_back(text.substr(start, end - start));
        start = end + 1;
    }
    return parts;
}

std::string Trim(std::string_view text) {
    const std::size_t first = text.find_first_not_of(" \n\t");
    if (first == std::string_view::npos) {
        return {};
    }
    return std::string{text.substr(first, text.find_last_not_of(" \n\t") - first + 1)};
}

/// What a GLASM statement list leaves in each register's components, following MOVs of
/// immediates, of immediate vectors and of other registers' components.
class Registers {
public:
    explicit Registers(std::string_view glasm) {
        for (const std::string& raw : Split(glasm, ';')) {
            const std::string statement{Trim(raw)};
            if (!statement.starts_with("MOV")) {
                continue;
            }
            const std::size_t space = statement.find(' ');
            const std::string operands{statement.substr(space + 1)};
            const std::size_t comma = operands.find(',');
            const std::string destination{operands.substr(0, comma)};
            const std::string source{operands.substr(comma + 1)};
            if (!destination.starts_with('R')) {
                continue;
            }
            const std::size_t dot = destination.find('.');
            const std::string reg{destination.substr(0, dot)};
            if (dot == std::string::npos) {
                if (source.starts_with('{')) {
                    const std::vector<std::string> values{
                        Split(source.substr(1, source.size() - 2), ',')};
                    for (std::size_t i = 0; i < values.size() && i < 4; ++i) {
                        state[reg][i] = values[i];
                    }
                }
                continue;
            }
            const std::size_t component = Index(destination[dot + 1]);
            state[reg][component] = Read(source);
        }
    }

    /// The value of "Rn.c", or of an immediate as written.
    std::string Read(const std::string& operand) const {
        const std::size_t dot = operand.find('.');
        if (!operand.starts_with('R') || dot == std::string::npos) {
            return operand;
        }
        const auto found{state.find(operand.substr(0, dot))};
        return found == state.end() ? "?" : found->second[Index(operand[dot + 1])];
    }

    std::string Component(const std::string& reg, char component) const {
        return Read(reg + "." + component);
    }

private:
    static std::size_t Index(char component) {
        return std::string_view{"xyzw"}.find(component);
    }

    std::map<std::string, std::array<std::string, 4>> state;
};

/// The TXD statement and its operands: result, coordinates, dPdx, dPdy, texture, target and,
/// when present, an offset.
struct Txd {
    std::string statement;
    std::vector<std::string> operands;
};

Txd FindTxd(std::string_view glasm) {
    for (const std::string& raw : Split(glasm, ';')) {
        const std::string statement{Trim(raw)};
        if (statement.starts_with("TXD")) {
            return {statement, Split(statement.substr(statement.find(' ') + 1), ',')};
        }
    }
    return {};
}

} // Anonymous namespace

TEST_CASE("GLASM TXD with three derivative pairs reads them from the derivative operands",
          "[shader][glasm][texture_gradient]") {
    for (const bool lod_clamp : {false, true}) {
        INFO("lod_clamp " << lod_clamp);
        const std::string glasm{EmitGradient({TextureType::Color3D, 3, lod_clamp})};
        // Every statement is well formed: no format argument emitted as text
        CHECK(glasm.find("MOV.F MOV") == std::string::npos);
        const Txd txd{FindTxd(glasm)};
        INFO(txd.statement);
        REQUIRE(txd.operands.size() >= 6);
        // No offset: the statement ends with the target
        CHECK(txd.operands.size() == 6);
        CHECK(txd.operands[5] == "3D");
        CHECK(txd.statement.starts_with(lod_clamp ? "TXD.F.LODCLAMP " : "TXD.F "));
        const Registers registers{glasm};
        const std::string& coord{txd.operands[1]};
        const std::string& dpdx{txd.operands[2]};
        const std::string& dpdy{txd.operands[3]};
        // The real coordinates
        CHECK(registers.Component(coord, 'x') == "0.25");
        CHECK(registers.Component(coord, 'y') == "0.5");
        CHECK(registers.Component(coord, 'z') == "0.75");
        // dPdx = (dx.x, dx.y, dx.z), dPdy = (dy.x, dy.y, dy.z)
        CHECK(registers.Component(dpdx, 'x') == "1");
        CHECK(registers.Component(dpdx, 'y') == "3");
        CHECK(registers.Component(dpdx, 'z') == "5");
        CHECK(registers.Component(dpdy, 'x') == "2");
        CHECK(registers.Component(dpdy, 'y') == "4");
        CHECK(registers.Component(dpdy, 'z') == "6");
        if (lod_clamp) {
            CHECK(registers.Component(dpdy, 'w') == "7");
        }
    }
}

TEST_CASE("GLASM TXD with two derivative pairs is unchanged", "[shader][glasm][texture_gradient]") {
    const std::string glasm{EmitGradient({TextureType::Color2D, 2, false})};
    const Txd txd{FindTxd(glasm)};
    INFO(txd.statement);
    REQUIRE(txd.operands.size() >= 6);
    CHECK(txd.operands[5] == "2D");
    const Registers registers{glasm};
    CHECK(registers.Component(txd.operands[1], 'x') == "0.25");
    CHECK(registers.Component(txd.operands[1], 'y') == "0.5");
    CHECK(registers.Component(txd.operands[2], 'x') == "1");
    CHECK(registers.Component(txd.operands[2], 'y') == "3");
    CHECK(registers.Component(txd.operands[3], 'x') == "2");
    CHECK(registers.Component(txd.operands[3], 'y') == "4");
}
