// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace {
namespace IR = Shader::IR;
using IR::Opcode;

class BitfieldEnvironment final : public Shader::Environment {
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

/// An IR value as SPIR-V defines it: an operation the specification leaves undefined (a bit field
/// past the word, a shift of the bit width or more) gives an undefined value, which only a select
/// that doesn't pick it discards.
struct Value {
    u64 bits{};
    bool undefined{};
};

struct BitfieldProgram {
    Shader::ObjectPool<IR::Inst> pool{256};
    IR::Block block{pool};
    BitfieldEnvironment env;
    Shader::Maxwell::TranslatorVisitor visitor{env, block};
    std::array<u32, IR::NUM_REGS> registers{};
    std::unordered_map<const IR::Inst*, Value> values;

    Value Get(const IR::Value& value) const {
        if (!value.IsImmediate()) {
            return values.at(value.Inst());
        }
        switch (value.Type()) {
        case IR::Type::U1:
            return {value.U1()};
        case IR::Type::U32:
            return {value.U32()};
        default:
            throw std::logic_error("Unsupported immediate");
        }
    }

    Value Evaluate(const IR::Inst& inst) const {
        const auto a = [&](size_t index) { return Get(inst.Arg(index)); };
        const size_t num_args = inst.NumArgs();
        bool undefined = false;
        for (size_t index = 0; index < num_args; ++index) {
            if (inst.Arg(index).Type() != IR::Type::Reg) {
                undefined |= a(index).undefined;
            }
        }
        const auto u32_of = [&](size_t index) { return static_cast<u32>(a(index).bits); };
        const auto result = [&](u64 bits, bool extra_undefined = false) {
            return Value{bits, undefined || extra_undefined};
        };
        const auto field_undefined = [](u32 offset, u32 count) {
            return offset > 32 || count > 32 || offset + count > 32;
        };
        const auto mask = [](u32 count) { return count >= 32 ? ~0U : (1U << count) - 1; };
        switch (inst.GetOpcode()) {
        case Opcode::Identity:
            return a(0);
        case Opcode::GetRegister:
            return {registers.at(static_cast<size_t>(inst.Arg(0).Reg()))};
        case Opcode::SelectU32: {
            const Value cond = a(0);
            const Value picked = cond.bits != 0 ? a(1) : a(2);
            return {picked.bits, cond.undefined || picked.undefined};
        }
        case Opcode::IAdd32:
            return result(static_cast<u32>(u32_of(0) + u32_of(1)));
        case Opcode::ISub32:
            return result(static_cast<u32>(u32_of(0) - u32_of(1)));
        case Opcode::BitwiseAnd32:
            return result(u32_of(0) & u32_of(1));
        case Opcode::UMin32:
            return result(std::min(u32_of(0), u32_of(1)));
        case Opcode::IEqual:
            return result(u32_of(0) == u32_of(1));
        case Opcode::SLessThan:
            return result(static_cast<s32>(u32_of(0)) < static_cast<s32>(u32_of(1)));
        case Opcode::ULessThan:
            return result(u32_of(0) < u32_of(1));
        case Opcode::UGreaterThan:
            return result(u32_of(0) > u32_of(1));
        case Opcode::UGreaterThanEqual:
            return result(u32_of(0) >= u32_of(1));
        case Opcode::BitReverse32: {
            u32 value = u32_of(0), reversed = 0;
            for (u32 bit = 0; bit < 32; ++bit) {
                reversed |= ((value >> bit) & 1) << (31 - bit);
            }
            return result(reversed);
        }
        case Opcode::BitFieldUExtract: {
            const u32 offset = u32_of(1), count = u32_of(2);
            if (field_undefined(offset, count)) {
                return result(0, true);
            }
            return result(count == 0 ? 0 : (u32_of(0) >> offset) & mask(count));
        }
        case Opcode::BitFieldSExtract: {
            const u32 offset = u32_of(1), count = u32_of(2);
            if (field_undefined(offset, count)) {
                return result(0, true);
            }
            if (count == 0) {
                return result(0);
            }
            const u32 field = (u32_of(0) >> offset) & mask(count);
            const u32 sign = count < 32 && ((field >> (count - 1)) & 1) != 0 ? ~mask(count) : 0;
            return result(field | sign);
        }
        case Opcode::BitFieldInsert: {
            const u32 offset = u32_of(2), count = u32_of(3);
            if (field_undefined(offset, count)) {
                return result(0, true);
            }
            const u32 field = count == 0 ? 0 : mask(count) << offset;
            return result((u32_of(0) & ~field) | ((u32_of(1) << offset) & field));
        }
        case Opcode::CompositeConstructU32x2:
            return result(u64{u32_of(0)} | a(1).bits << 32);
        case Opcode::CompositeExtractU32x2:
            return result(static_cast<u32>(a(0).bits >> (inst.Arg(1).U32() * 32)));
        case Opcode::PackUint2x32:
        case Opcode::UnpackUint2x32:
            return a(0);
        case Opcode::ShiftLeftLogical64:
            return result(u32_of(1) >= 64 ? 0 : a(0).bits << u32_of(1), u32_of(1) >= 64);
        case Opcode::ShiftRightLogical64:
            return result(u32_of(1) >= 64 ? 0 : a(0).bits >> u32_of(1), u32_of(1) >= 64);
        case Opcode::ShiftRightArithmetic64:
            return result(
                u32_of(1) >= 64 ? 0 : static_cast<u64>(static_cast<s64>(a(0).bits) >> u32_of(1)),
                u32_of(1) >= 64);
        default:
            throw std::logic_error(std::string{IR::NameOf(inst.GetOpcode())});
        }
    }

    /// Runs the translation with R1..R3 holding the inputs and returns R0, which must be defined.
    u32 Run(u32 r1, u32 r2, u32 r3) {
        registers.fill(0);
        registers[1] = r1;
        registers[2] = r2;
        registers[3] = r3;
        values.clear();
        std::optional<Value> written;
        for (const auto& inst : block.Instructions()) {
            if (inst.GetOpcode() == Opcode::SetRegister) {
                REQUIRE(inst.Arg(0).Reg() == IR::Reg::R0);
                written = Get(inst.Arg(1));
            } else {
                values.emplace(&inst, Evaluate(inst));
            }
        }
        REQUIRE(written.has_value());
        REQUIRE_FALSE(written->undefined);
        return static_cast<u32>(written->bits);
    }
};

// PTX ISA, bfe: bits of the field past bit 31 read as the sign bit (zero when unsigned), the
// sign bit of a field past the word is bit 31, and an empty field is zero.
u32 ReferenceBfe(u32 base, u32 position, u32 length, bool is_signed) {
    const u32 pos = position & 0xff, len = length & 0xff;
    const u32 sbit = !is_signed || len == 0 ? 0 : (base >> std::min(pos + len - 1, 31U)) & 1;
    u32 result = 0;
    for (u32 i = 0; i <= 31; ++i) {
        const u32 bit = i < len && pos + i <= 31 ? (base >> (pos + i)) & 1 : sbit;
        result |= bit << i;
    }
    return result;
}

// PTX ISA, bfi: the bits of the field that fit in the word are inserted.
u32 ReferenceBfi(u32 insert, u32 base, u32 position, u32 length) {
    const u32 pos = position & 0xff, len = length & 0xff;
    u32 result = base;
    for (u32 i = 0; i < len && pos + i <= 31; ++i) {
        result = (result & ~(1U << (pos + i))) | (((insert >> i) & 1) << (pos + i));
    }
    return result;
}

constexpr std::array<u32, 13> FieldValues{0, 1, 7, 8, 15, 16, 24, 31, 32, 33, 40, 64, 255};
constexpr std::array<u32, 3> Bases{0x8badf00dU, 0x7654321fU, 0xffffffffU};

} // Anonymous namespace

TEST_CASE("Maxwell BFE extracts the bits of the field that fit in the word",
          "[shader][maxwell][bitfield]") {
    for (const bool is_signed : {false, true}) {
        BitfieldProgram program;
        // BFE R0, R1, R2 (R2: position in bits 0-7, length in bits 8-15)
        program.visitor.BFE_reg(0x5c00000000000000ULL | (u64{is_signed} << 48) | (u64{1} << 8) |
                                (u64{2} << 20));
        for (const u32 base : Bases) {
            for (const u32 position : FieldValues) {
                for (const u32 length : FieldValues) {
                    INFO("signed " << is_signed << " base " << base << " position " << position
                                   << " length " << length);
                    REQUIRE(program.Run(base, position | length << 8, 0) ==
                            ReferenceBfe(base, position, length, is_signed));
                }
            }
        }
    }
}

TEST_CASE("Maxwell BFI inserts the bits of the field that fit in the word",
          "[shader][maxwell][bitfield]") {
    BitfieldProgram program;
    // BFI R0, R1, R2, R3: insert R1 into R3 at R2's position and length
    program.visitor.BFI_reg(0x5bf0000000000000ULL | (u64{1} << 8) | (u64{2} << 20) |
                            (u64{3} << 39));
    for (const u32 base : Bases) {
        for (const u32 position : FieldValues) {
            for (const u32 length : FieldValues) {
                INFO("base " << base << " position " << position << " length " << length);
                REQUIRE(program.Run(0x13579bdfU, position | length << 8, base) ==
                        ReferenceBfi(0x13579bdfU, base, position, length));
            }
        }
    }
}

TEST_CASE("Maxwell SHF.W of 64-bit values wraps the shift at 64", "[shader][maxwell][bitfield]") {
    constexpr u32 low = 0x89abcdefU, high = 0x81234567U;
    constexpr u64 value = u64{high} << 32 | low;
    // SHF.R.W.{U64,S64} R0, R1, R2, R3 and SHF.L.W.U64 R0, R1, R2, R3 (R1 low, R3 high, R2 shift)
    constexpr u64 operands = (u64{1} << 8) | (u64{2} << 20) | (u64{3} << 39) | (u64{1} << 50);
    BitfieldProgram right_u64, right_s64, left_u64;
    right_u64.visitor.SHF_r_reg(0x5cf8000000000000ULL | operands | (u64{2} << 37));
    right_s64.visitor.SHF_r_reg(0x5cf8000000000000ULL | operands | (u64{3} << 37));
    left_u64.visitor.SHF_l_reg(0x5bf8000000000000ULL | operands | (u64{2} << 37));
    for (u32 shift = 0; shift < 128; ++shift) {
        INFO("shift " << shift);
        const u32 wrapped = shift & 63;
        REQUIRE(right_u64.Run(low, shift, high) == static_cast<u32>(value >> wrapped));
        REQUIRE(right_s64.Run(low, shift, high) ==
                static_cast<u32>(static_cast<s64>(value) >> wrapped));
        REQUIRE(left_u64.Run(low, shift, high) == static_cast<u32>((value << wrapped) >> 32));
    }
}
