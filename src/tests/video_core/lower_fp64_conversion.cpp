// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The conversions LowerFp64ToFp32 emits for hosts without float64, run on constants: a double
// packed from two words becomes a float, and a float unpacked as a double becomes two words. A
// small evaluator runs the instructions the pass emits.

#include <bit>
#include <cmath>
#include <limits>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/object_pool.h"

namespace {
namespace IR = Shader::IR;

// The value of an instruction the pass emits, as 32 bits (or the two words of a pair)
u64 Evaluate(const IR::Value& value) {
    const IR::Value resolved{value.Resolve()};
    if (resolved.IsImmediate()) {
        switch (resolved.Type()) {
        case IR::Type::U1:
            return resolved.U1() ? 1 : 0;
        case IR::Type::U32:
            return resolved.U32();
        case IR::Type::F32:
            return std::bit_cast<u32>(resolved.F32());
        default:
            FAIL("Unexpected immediate type");
            return 0;
        }
    }
    const IR::Inst& inst{*resolved.InstRecursive()};
    const auto arg = [&](size_t index) { return Evaluate(inst.Arg(index)); };
    const auto word = [&](size_t index) { return static_cast<u32>(arg(index)); };
    const auto signed_word = [&](size_t index) { return static_cast<s32>(word(index)); };
    switch (inst.GetOpcode()) {
    case IR::Opcode::Identity:
    case IR::Opcode::BitCastU32F32:
    case IR::Opcode::BitCastF32U32:
        return arg(0);
    case IR::Opcode::BitFieldUExtract: {
        const u32 count{word(2)};
        return (word(0) >> word(1)) & (count >= 32 ? ~0U : (1U << count) - 1);
    }
    case IR::Opcode::IAdd32:
        return word(0) + word(1);
    case IR::Opcode::ISub32:
        return word(0) - word(1);
    case IR::Opcode::ShiftLeftLogical32:
        return static_cast<u32>(word(0) << word(1));
    case IR::Opcode::ShiftRightLogical32:
        return word(0) >> word(1);
    case IR::Opcode::BitwiseOr32:
        return word(0) | word(1);
    case IR::Opcode::BitwiseAnd32:
        return word(0) & word(1);
    case IR::Opcode::IEqual:
        return word(0) == word(1);
    case IR::Opcode::INotEqual:
        return word(0) != word(1);
    case IR::Opcode::SLessThanEqual:
        return signed_word(0) <= signed_word(1);
    case IR::Opcode::SGreaterThanEqual:
        return signed_word(0) >= signed_word(1);
    case IR::Opcode::ULessThanEqual:
        return word(0) <= word(1);
    case IR::Opcode::UGreaterThanEqual:
        return word(0) >= word(1);
    case IR::Opcode::LogicalOr:
        return arg(0) | arg(1);
    case IR::Opcode::LogicalAnd:
        return arg(0) & arg(1);
    case IR::Opcode::SelectU32:
        return arg(0) != 0 ? arg(1) : arg(2);
    case IR::Opcode::CompositeExtractU32x2: {
        const IR::Inst& pair{*inst.Arg(0).InstRecursive()};
        REQUIRE(pair.GetOpcode() == IR::Opcode::CompositeConstructU32x2);
        return Evaluate(pair.Arg(inst.Arg(1).U32()));
    }
    case IR::Opcode::CompositeConstructU32x2:
        return (u64{word(1)} << 32) | word(0);
    default:
        FAIL("Unexpected opcode " << IR::NameOf(inst.GetOpcode()));
        return 0;
    }
}

IR::Program SingleBlock(IR::Block& block) {
    IR::Program program;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    return program;
}

// The float the pass makes of a double read as two words
u32 Lowered(u64 bits) {
    Shader::ObjectPool<IR::Inst> pool{256};
    IR::Block block{pool};
    IR::IREmitter ir{block};
    const IR::F64 packed{ir.PackDouble2x32(ir.CompositeConstruct(
        ir.Imm32(static_cast<u32>(bits)), ir.Imm32(static_cast<u32>(bits >> 32))))};
    const IR::Value converted{ir.FPConvert(32, packed)};
    IR::Program program{SingleBlock(block)};
    Shader::Optimization::LowerFp64ToFp32(program);
    return static_cast<u32>(Evaluate(converted));
}

// The two words the pass makes of a float read as a double
u64 Lowered(u32 bits) {
    Shader::ObjectPool<IR::Inst> pool{256};
    IR::Block block{pool};
    IR::IREmitter ir{block};
    const IR::F64 converted{ir.FPConvert(64, ir.Imm32(std::bit_cast<f32>(bits)))};
    const IR::Value unpacked{ir.UnpackDouble2x32(converted)};
    IR::Program program{SingleBlock(block)};
    Shader::Optimization::LowerFp64ToFp32(program);
    // The unpack is now an identity of the pair the pass built
    return Evaluate(unpacked);
}

// What a double becomes as a float: the exponent rebiased, the mantissa truncated, too large
// values infinite, values below the smallest normal float zero
u32 ExpectedFloat(u64 bits) {
    const u32 sign{static_cast<u32>(bits >> 63) << 31};
    const s32 exp{static_cast<s32>((bits >> 52) & 0x7ff)};
    const u64 mantissa{bits & ((u64{1} << 52) - 1)};
    if (exp == 0x7ff) {
        return sign |
               (mantissa == 0 ? 0x7f800000U : 0x7fc00000U | static_cast<u32>(mantissa >> 29));
    }
    const s32 rebiased{exp - (1023 - 127)};
    if (exp == 0 || rebiased <= 0) {
        return sign;
    }
    if (rebiased >= 0xff) {
        return sign | 0x7f800000U;
    }
    return sign | (static_cast<u32>(rebiased) << 23) | static_cast<u32>(mantissa >> 29);
}

bool IsNan32(u32 bits) {
    return (bits & 0x7f800000U) == 0x7f800000U && (bits & 0x007fffffU) != 0;
}

bool IsNan64(u64 bits) {
    return ((bits >> 52) & 0x7ff) == 0x7ff && (bits & ((u64{1} << 52) - 1)) != 0;
}

} // Anonymous namespace

TEST_CASE("Lowered doubles keep their value as floats", "[shader][fp64]") {
    for (const f64 value : {1.0, -1.0, 0.5, -0.5, -2.0, 1.5, 3.0e10, -3.0e10, 1.0e-20, 0.1,
                            static_cast<f64>(std::numeric_limits<f32>::max()),
                            static_cast<f64>(std::numeric_limits<f32>::min())}) {
        INFO(value);
        const u64 bits{std::bit_cast<u64>(value)};
        CHECK(Lowered(bits) == ExpectedFloat(bits));
        // Every one of these but 0.1 and 1e-20 is a float already
        if (static_cast<f64>(static_cast<f32>(value)) == value) {
            CHECK(std::bit_cast<f32>(Lowered(bits)) == static_cast<f32>(value));
        }
    }
}

TEST_CASE("Lowered doubles match the host's conversion of their truncated value",
          "[shader][fp64]") {
    // With its low 29 mantissa bits cleared a double has a float's 23, so wherever it lies in the
    // normal float range the host's conversion is exact, whatever its rounding mode. (Just below
    // the smallest normal float the host may round up to it, where the pass gives zero.)
    static constexpr u64 low_bits{(u64{1} << 29) - 1};
    int compared{};
    for (u64 exp = 0; exp < 0x7ff; ++exp) {
        for (const u64 mantissa :
             {u64{0}, u64{1}, low_bits, u64{1} << 29, (u64{1} << 29) | 1, u64{1} << 51,
              u64{0x5555555555555}, u64{0xaaaaaaaaaaaaa}, (u64{1} << 52) - 1}) {
            for (const u64 sign : {u64{0}, u64{1}}) {
                const u64 bits{(sign << 63) | (exp << 52) | mantissa};
                const f64 truncated{std::bit_cast<f64>(bits & ~low_bits)};
                if (std::abs(truncated) < std::numeric_limits<f32>::min() ||
                    std::abs(truncated) > std::numeric_limits<f32>::max()) {
                    continue;
                }
                const f32 host{static_cast<f32>(truncated)};
                INFO(bits);
                CHECK(Lowered(bits) == std::bit_cast<u32>(host));
                ++compared;
            }
        }
    }
    // The 254 normal float exponents, each with 9 mantissas and 2 signs
    CHECK(compared == 254 * 9 * 2);
}

TEST_CASE("Lowered doubles truncate their mantissa", "[shader][fp64]") {
    // 1 + 0.75 * 2^-23: the nearest float is 1 + 2^-23, truncation gives 1
    const u64 bits{std::bit_cast<u64>(1.0) | (u64{3} << 27)};
    CHECK(Lowered(bits) == std::bit_cast<u32>(1.0f));
    // -(1 + 2^-23 + 0.75 * 2^-23) truncates to -(1 + 2^-23)
    const u64 negative{std::bit_cast<u64>(-1.0) | (u64{1} << 29) | (u64{3} << 27)};
    CHECK(Lowered(negative) == (std::bit_cast<u32>(-1.0f) | 1U));
}

TEST_CASE("Lowered doubles out of the float range saturate", "[shader][fp64]") {
    struct Case {
        const char* name;
        u64 bits;
        u32 expected;
    };
    const Case cases[]{
        {"largest double", std::bit_cast<u64>(std::numeric_limits<f64>::max()), 0x7f800000U},
        {"-1e39", std::bit_cast<u64>(-1.0e39), 0xff800000U},
        {"twice the largest float", std::bit_cast<u64>(2.0 * std::numeric_limits<f32>::max()),
         0x7f800000U},
        // Below the smallest normal float: zero, keeping the sign (no float denormals)
        {"half the smallest normal float",
         std::bit_cast<u64>(0.5 * static_cast<f64>(std::numeric_limits<f32>::min())), 0},
        {"-1e-50", std::bit_cast<u64>(-1.0e-50), 0x80000000U},
        {"smallest double denormal", 1, 0},
        {"negative double denormal", (u64{1} << 63) | 0xfffff, 0x80000000U},
        {"double denormal with high mantissa bits", u64{1} << 51, 0},
        {"zero", 0, 0},
        {"negative zero", u64{1} << 63, 0x80000000U},
        {"infinity", std::bit_cast<u64>(std::numeric_limits<f64>::infinity()), 0x7f800000U},
        {"negative infinity", std::bit_cast<u64>(-std::numeric_limits<f64>::infinity()),
         0xff800000U},
    };
    for (const Case& test : cases) {
        INFO(test.name);
        CHECK(Lowered(test.bits) == test.expected);
        CHECK(ExpectedFloat(test.bits) == test.expected);
    }
}

TEST_CASE("Lowered double NaNs stay NaNs", "[shader][fp64]") {
    // A payload in the top mantissa bits, and one only in the bits a float drops
    for (const u64 bits : {std::bit_cast<u64>(std::numeric_limits<f64>::quiet_NaN()),
                           u64{0x7ff0000000000001}, u64{0xfff0000000000001}}) {
        INFO(bits);
        CHECK(IsNan32(Lowered(bits)));
    }
}

TEST_CASE("Lowered floats keep their value as doubles", "[shader][fp64]") {
    for (const f32 value : {1.0f, -1.0f, 0.5f, -0.5f, -2.0f, 1.5f, 3.0e10f, -3.0e10f, 0.1f,
                            std::numeric_limits<f32>::max(), -std::numeric_limits<f32>::max(),
                            std::numeric_limits<f32>::min()}) {
        INFO(value);
        const u32 bits{std::bit_cast<u32>(value)};
        CHECK(std::bit_cast<f64>(Lowered(bits)) == static_cast<f64>(value));
        // And back: every normal float makes the round trip
        CHECK(Lowered(Lowered(bits)) == bits);
    }
}

TEST_CASE("Lowered float zeros, denormals, infinities and NaNs", "[shader][fp64]") {
    CHECK(Lowered(u32{0}) == 0);
    CHECK(Lowered(u32{0x80000000}) == u64{1} << 63);
    // A float denormal becomes zero, keeping its sign
    CHECK(Lowered(u32{1}) == 0);
    CHECK(Lowered(u32{0x80400000}) == u64{1} << 63);
    CHECK(Lowered(std::bit_cast<u32>(std::numeric_limits<f32>::infinity())) ==
          std::bit_cast<u64>(std::numeric_limits<f64>::infinity()));
    CHECK(Lowered(std::bit_cast<u32>(-std::numeric_limits<f32>::infinity())) ==
          std::bit_cast<u64>(-std::numeric_limits<f64>::infinity()));
    CHECK(IsNan64(Lowered(std::bit_cast<u32>(std::numeric_limits<f32>::quiet_NaN()))));
    CHECK(IsNan64(Lowered(u32{0x7f800001})));
}
