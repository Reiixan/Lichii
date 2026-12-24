// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/maxwell/translate/impl/common_encoding.h"
#include "shader_recompiler/frontend/maxwell/translate/impl/impl.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace {
namespace IR = Shader::IR;
using Visitor = Shader::Maxwell::TranslatorVisitor;

class HalfEnvironment final : public Shader::Environment {
public:
    explicit HalfEnvironment(bool native_) : native{native_} { stage = Shader::Stage::Compute; }
    bool IsNativeProgram() const override { return native; }
    u64 ReadInstruction(u32) override { return 0; }
    u32 ReadCbufValue(u32, u32) override { return 0; }
    Shader::TextureType ReadTextureType(u32) override { return Shader::TextureType::Color2D; }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override { return false; }
    u32 ReadViewportTransformState() override { return 1; }
    u32 TextureBoundBuffer() const override { return 0; }
    u32 LocalMemorySize() const override { return 0; }
    u32 SharedMemorySize() const override { return 0; }
    std::array<u32, 3> WorkgroupSize() const override { return {1, 1, 1}; }
    bool HasHLEMacroState() const override { return false; }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    bool native;
};

std::vector<u32> EmitHalf(void (Visitor::*translate)(u64), u64 insn, bool native, bool fp16) {
    HalfEnvironment env{native};
    Shader::ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;
    program.stage = Shader::Stage::Compute;
    program.workgroup_size = {1, 1, 1};
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    program.info.storage_buffers_descriptors = {{0, 0, 1, true}};

    Visitor visitor{env, block};
    auto& ir = visitor.ir;
    const auto offset = ir.IMul(ir.WorkgroupIdX(), ir.Imm32(4));
    block.AppendNewInst(IR::Opcode::LoadStorage32, {ir.Imm32(0), offset});
    ir.SetReg(IR::Reg::R2, IR::U32{&block.Instructions().back()});
    ir.SetReg(IR::Reg::R4, ir.Imm32(translate == &Visitor::HADD2_reg ? 0U : 0x3c003c00U));
    ir.SetReg(IR::Reg::R6, ir.Imm32(0));
    (visitor.*translate)(insn);
    block.AppendNewInst(IR::Opcode::WriteStorage32, {ir.Imm32(0), offset, ir.GetReg(IR::Reg::R0)});

    if (!fp16) {
        Shader::Optimization::LowerFp16ToFp32(program);
    }
    Shader::Optimization::SsaRewritePass(program);
    Shader::Optimization::IdentityRemovalPass(program);
    Shader::Optimization::DeadCodeEliminationPass(program);
    Shader::Optimization::CollectShaderInfoPass(env, program);
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    return Shader::Backend::SPIRV::EmitSPIRV(profile, program);
}

u32 Count(const std::vector<u32>& code, spv::Op op) {
    u32 count{};
    for (size_t i = 5; i < code.size();) {
        const u32 words = code[i] >> 16;
        if (words == 0 || i + words > code.size()) {
            FAIL("Invalid SPIR-V instruction length");
        }
        const auto opcode = static_cast<spv::Op>(code[i] & 0xffff);
        if (opcode == spv::Op::OpExecutionMode) {
            CHECK(code[i + 2] != static_cast<u32>(spv::ExecutionMode::RoundingModeRTZ));
        }
        count += opcode == op;
        i += words;
    }
    return count;
}

constexpr u64 HalfPair = (u64{2} << 8) | (u64{4} << 20);
constexpr u64 FloatA = u64{1} << 47;
constexpr u64 F2F = (u64{2} << 20) | (u64{2} << 10) | (u64{1} << 8);
} // namespace

TEST_CASE("Only promoted Maxwell half pairs correct both lanes towards zero", "[shader][spirv]") {
    for (const auto op : {&Visitor::HADD2_reg, &Visitor::HMUL2_reg, &Visitor::HFMA2_reg}) {
        for (const bool native : {false, true}) {
            for (const bool fp16 : {false, true}) {
                for (const bool promoted : {false, true}) {
                    CAPTURE(native, fp16, promoted);
                    const u64 addend = op == &Visitor::HFMA2_reg ? u64{6} << 39 : 0;
                    const u64 insn = HalfPair | addend | (promoted ? FloatA : 0);
                    const auto code = EmitHalf(op, insn, native, fp16);
                    CHECK(Count(code, spv::Op::OpFOrdGreaterThan) ==
                          (!native && fp16 && promoted ? 2 : 0));
                    if (!fp16) {
                        CHECK(Count(code, spv::Op::OpFConvert) == 0);
                    }
                }
            }
        }
    }
}

TEST_CASE("F2F.F16.F32 uses the instruction's rounding mode", "[shader][spirv]") {
    using enum Shader::Maxwell::FpRounding;
    const auto fallback = EmitHalf(&Visitor::F2F_reg, F2F, false, false);
    CHECK(Count(fallback, spv::Op::OpFConvert) == 0);
    for (const auto mode : {RN, RM, RP, RZ}) {
        CAPTURE(mode);
        const u64 insn = F2F | (static_cast<u64>(mode) << 39);
        const auto code = EmitHalf(&Visitor::F2F_reg, insn, false, true);
        CHECK(Count(code, spv::Op::OpFConvert) == (mode == RN ? 2 : 3));
        CHECK(Count(code, spv::Op::OpFOrdGreaterThan) == (mode == RM || mode == RZ ? 1 : 0));
        CHECK(Count(code, spv::Op::OpFOrdLessThan) == (mode == RP ? 2 : mode == RM ? 1 : 0));
        CHECK(EmitHalf(&Visitor::F2F_reg, insn, false, false) == fallback);
    }
}
