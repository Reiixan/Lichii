// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/translate/impl/impl.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace {
namespace IR = Shader::IR;
using IR::Opcode;

class HalfEnvironment final : public Shader::Environment {
public:
    u64 ReadInstruction(u32) override {
        throw std::logic_error("Unexpected instruction read");
    }
    u32 ReadCbufValue(u32, u32) override {
        throw std::logic_error("Unexpected cbuf read");
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 1;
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
};

f32 HalfToFloat(u16 bits) {
    const int exponent = (bits >> 10) & 31;
    const f32 fraction = static_cast<f32>(bits & 1023);
    const f32 magnitude = exponent == 31 ? (fraction == 0 ? std::numeric_limits<f32>::infinity()
                                                          : std::numeric_limits<f32>::quiet_NaN())
                                         : std::ldexp(exponent == 0 ? fraction : fraction + 1024,
                                                      exponent == 0 ? -24 : exponent - 25);
    return (bits & 0x8000) != 0 ? -magnitude : magnitude;
}

u16 FloatToHalf(f32 value) {
    for (u32 bits = 0; bits < 65536; ++bits) {
        const f32 half = HalfToFloat(static_cast<u16>(bits));
        if (half == value && std::signbit(half) == std::signbit(value)) {
            return static_cast<u16>(bits);
        }
    }
    throw std::logic_error("Value is not a half");
}

/// Runs a translated HMUL2/HFMA2 after LowerFp16ToFp32, R2, R4 and R6 holding packed halves, and
/// returns the packed halves written to R0.
u32 RunHalf(IR::Block& block, u32 r2, u32 r4, u32 r6) {
    std::unordered_map<const IR::Inst*, std::array<u32, 2>> values;
    const auto get = [&](const IR::Value& value) -> std::array<u32, 2> {
        if (!value.IsImmediate()) {
            return values.at(value.Inst());
        }
        switch (value.Type()) {
        case IR::Type::U1:
            return {value.U1()};
        case IR::Type::U32:
            return {value.U32()};
        case IR::Type::F32:
            return {std::bit_cast<u32>(value.F32())};
        default:
            throw std::logic_error("Unsupported immediate");
        }
    };
    const auto f = [&](const IR::Value& value, size_t index = 0) {
        return std::bit_cast<f32>(get(value)[index]);
    };
    const auto bits = [](f32 value) { return std::bit_cast<u32>(value); };
    std::optional<u32> r0;
    for (const IR::Inst& inst : block.Instructions()) {
        std::array<u32, 2> result{};
        switch (inst.GetOpcode()) {
        case Opcode::GetRegister: {
            const IR::Reg reg = inst.Arg(0).Reg();
            result[0] = reg == IR::Reg::R2 ? r2 : reg == IR::Reg::R4 ? r4 : r6;
            break;
        }
        case Opcode::SetRegister:
            REQUIRE(inst.Arg(0).Reg() == IR::Reg::R0);
            r0 = get(inst.Arg(1))[0];
            continue;
        case Opcode::Identity:
            result = get(inst.Arg(0));
            break;
        case Opcode::UnpackHalf2x16:
            result = {bits(HalfToFloat(static_cast<u16>(get(inst.Arg(0))[0]))),
                      bits(HalfToFloat(static_cast<u16>(get(inst.Arg(0))[0] >> 16)))};
            break;
        case Opcode::PackHalf2x16:
            result[0] = FloatToHalf(f(inst.Arg(0), 0)) | u32{FloatToHalf(f(inst.Arg(0), 1))} << 16;
            break;
        case Opcode::CompositeExtractF32x2:
            result[0] = get(inst.Arg(0))[inst.Arg(1).U32()];
            break;
        case Opcode::CompositeConstructF32x2:
            result = {get(inst.Arg(0))[0], get(inst.Arg(1))[0]};
            break;
        case Opcode::ConvertF32F16:
        case Opcode::ConvertF16F32:
            result[0] = get(inst.Arg(0))[0];
            break;
        case Opcode::FPMul32:
            result[0] = bits(f(inst.Arg(0)) * f(inst.Arg(1)));
            break;
        case Opcode::FPFma32:
            result[0] = bits(std::fma(f(inst.Arg(0)), f(inst.Arg(1)), f(inst.Arg(2))));
            break;
        case Opcode::FPOrdEqual32:
            result[0] = f(inst.Arg(0)) == f(inst.Arg(1));
            break;
        case Opcode::LogicalOr:
            result[0] = get(inst.Arg(0))[0] | get(inst.Arg(1))[0];
            break;
        case Opcode::SelectF32:
            result = get(inst.Arg(0))[0] != 0 ? get(inst.Arg(1)) : get(inst.Arg(2));
            break;
        default:
            throw std::logic_error(std::string{IR::NameOf(inst.GetOpcode())});
        }
        values.emplace(&inst, result);
    }
    REQUIRE(r0.has_value());
    return *r0;
}

u32 Halves(f32 low, f32 high) {
    return FloatToHalf(low) | u32{FloatToHalf(high)} << 16;
}

constexpr f32 Infinity = std::numeric_limits<f32>::infinity();
constexpr u64 FMZ = 2;
} // Anonymous namespace

TEST_CASE("HMUL2.FMZ of half operands multiplies by zero to zero", "[shader][maxwell][half]") {
    Shader::ObjectPool<IR::Inst> pool{128};
    IR::Block block{pool};
    HalfEnvironment env;
    Shader::Maxwell::TranslatorVisitor visitor{env, block};
    // HMUL2.FMZ R0, R2.H1_H0, R4.H1_H0
    visitor.HMUL2_reg(0x5d08000000000000ULL | (u64{2} << 8) | (u64{4} << 20) | (FMZ << 39));
    IR::Program program;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    Shader::Optimization::LowerFp16ToFp32(program);
    REQUIRE(RunHalf(block, Halves(Infinity, 2.0f), Halves(0.0f, 3.0f), 0) == Halves(0.0f, 6.0f));
}

TEST_CASE("HFMA2.FMZ of half operands adds c to a product with zero", "[shader][maxwell][half]") {
    Shader::ObjectPool<IR::Inst> pool{128};
    IR::Block block{pool};
    HalfEnvironment env;
    Shader::Maxwell::TranslatorVisitor visitor{env, block};
    // HFMA2.FMZ R0, R2.H1_H0, R4.H1_H0, R6.H1_H0
    visitor.HFMA2_reg(0x5d00000000000000ULL | (u64{2} << 8) | (u64{4} << 20) | (u64{6} << 39) |
                      (FMZ << 37));
    IR::Program program;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    Shader::Optimization::LowerFp16ToFp32(program);
    REQUIRE(RunHalf(block, Halves(Infinity, 2.0f), Halves(0.0f, 3.0f), Halves(5.0f, 1.0f)) ==
            Halves(5.0f, 7.0f));
}
