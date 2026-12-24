// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "shader_recompiler/frontend/ampere/program_capture.h"
#include "shader_recompiler/frontend/maxwell/decode.h"
#include "shader_recompiler/frontend/maxwell/structured_control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"

namespace {
using Shader::Ampere::Instruction;
using Shader::Ampere::LowerToMaxwell;
using Shader::Ampere::ProgramCaptureState;

constexpr Instruction EXIT{{0x0000794d, 0, 0x03800000, 0}};

/// Checks that register SGXT handles out-of-range bit counts before extracting signed or unsigned
/// fields.
TEST_CASE("Ampere register SGXT clamps the full bit count before extraction", "[video_core][ampere]") {
    using Shader::Maxwell::Opcode;
    // SGXT.U32 R16, R21, R16: the destination also holds the bit count.
    for (const u32 predicate : {0U, 7U, 8U}) {
        const Instruction extend{{0x1510021aU | (predicate << 12), 16, 0, 0}};
        const auto lowered = LowerToMaxwell(std::array{extend, EXIT});
        REQUIRE(static_cast<bool>(lowered));
        for (const u32 count : {0U, 1U, 16U, 31U, 32U, 33U, 255U, 256U, 0xffffffffU}) {
            for (const u32 value : {0U, 0x80000001U, 0xffffffffU}) {
                std::array<u32, 256> registers{};
                registers[16] = count;
                registers[21] = value;
                for (const u64 word : lowered.instructions) {
                    const auto opcode = Shader::Maxwell::Decode(word);
                    if (opcode == Opcode::EXIT) break;
                    REQUIRE(((word >> 16) & 15) == predicate);
                    const u32 dest = word & 255;
                    const u32 source = registers[(word >> 8) & 255];
                    switch (opcode) {
                    case Opcode::IMNMX_imm:
                        REQUIRE(((word >> 39) & 15) == 7); // Unsigned minimum, PT.
                        REQUIRE(((word >> 48) & 1) == 0);
                        registers[dest] = std::min(source, static_cast<u32>((word >> 20) & 0x7ffff));
                        break;
                    case Opcode::SHL_imm:
                        registers[dest] = source << ((word >> 20) & 31);
                        break;
                    case Opcode::BFE_reg: {
                        const u32 control = registers[(word >> 20) & 255];
                        const u32 bits = (control >> 8) & 255;
                        REQUIRE((control & 255) == 0);
                        REQUIRE(bits <= 32);
                        REQUIRE(((word >> 48) & 1) == 0);
                        registers[dest] = bits == 32 ? source : source & ((1U << bits) - 1);
                        break;
                    }
                    default:
                        FAIL("Unexpected instruction in register SGXT");
                    }
                }
                const u32 expected = count >= 32 ? value : value & ((1U << count) - 1);
                REQUIRE(registers[16] == expected);
            }
        }
    }
    // The signed form sign-extends through BFE.S32, as the immediate SGXT does.
    const Instruction signed_extend{{0x1510721a, 16, 0x200U, 0}};
    const auto signed_lowered = LowerToMaxwell(std::array{signed_extend, EXIT});
    REQUIRE(static_cast<bool>(signed_lowered));
    REQUIRE(std::ranges::any_of(signed_lowered.instructions, [](u64 word) {
        return Shader::Maxwell::Decode(word) == Shader::Maxwell::Opcode::BFE_reg &&
               ((word >> 48) & 1) == 1;
    }));
    const Instruction wrapping{{0x1510721a, 16, 0x800U, 0}};
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{wrapping, EXIT})));
}

/// Checks emitted F2F fields for conversion to double, including source selection and modifiers.
TEST_CASE("Ampere float-to-double conversion preserves its source and modifiers", "[video_core][ampere]") {
    for (const u32 source : {2U, 44U, 255U}) {
        for (const u32 modifiers : {0U, 0x40000000U, 0x80000000U, 0xc0000000U}) {
            const Instruction convert{{0x002c0310, source | modifiers, 0x00201800, 0}};
            const auto lowered = LowerToMaxwell(std::array{convert, EXIT});
            REQUIRE(static_cast<bool>(lowered));
            const u64 word = lowered.instructions.front();
            REQUIRE(Shader::Maxwell::Decode(word) == Shader::Maxwell::Opcode::F2F_reg);
            REQUIRE((word & 255) == 44);
            REQUIRE(((word >> 16) & 15) == 0); // @P0
            REQUIRE(((word >> 8) & 3) == 3); // F64 destination pair.
            REQUIRE(((word >> 10) & 3) == 2); // F32 source.
            REQUIRE(((word >> 20) & 255) == source);
            REQUIRE(((word >> 49) & 1) == ((modifiers >> 30) & 1));
            REQUIRE(((word >> 45) & 1) == (modifiers >> 31));
        }
    }
    for (const u32 dest : {43U, 254U, 255U}) {
        const Instruction convert{{0x00007310U | (dest << 16), 2, 0x00201800, 0}};
        REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{convert, EXIT})));
    }
    const Instruction unsupported{{0x002c7310, 2, 0x00201801, 0}};
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{unsupported, EXIT})));
}

/// Checks the scalar half conversions read their formats from the destination and source fields.
TEST_CASE("Ampere scalar half conversion reads both formats from the fields", "[video_core][ampere]") {
    // F2F.F32.F16 R23, R23: bits 75-76 hold the destination format (2: F32) and 84-85 the
    // source's (1: F16).
    const Instruction widening{{0x00177304, 0x00000017, 0x00101000, 0}};
    const auto lowered = LowerToMaxwell(std::array{widening, EXIT});
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(!lowered.instructions.empty());
    REQUIRE(Shader::Maxwell::Decode(lowered.instructions.front()) == Shader::Maxwell::Opcode::F2F_reg);
    CHECK(((lowered.instructions.front() >> 8) & 3) == 2);
    CHECK(((lowered.instructions.front() >> 10) & 3) == 1);
    CHECK(((lowered.instructions.front() >> 20) & 255) == 23);
    // F2F.F16.F32 keeps its narrowing direction.
    const Instruction narrowing{{0x00177304, 0x00000017, 0x00200800, 0}};
    const auto narrow = LowerToMaxwell(std::array{narrowing, EXIT});
    REQUIRE(static_cast<bool>(narrow));
    CHECK(((narrow.instructions.front() >> 8) & 3) == 1);
    CHECK(((narrow.instructions.front() >> 10) & 3) == 2);
    // A half source's .H1, a 64-bit format and a half-to-half form stay rejected.
    const Instruction upper_half{{0x00177304, 0x10000017, 0x00101000, 0}};
    CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{upper_half, EXIT})));
    for (const u32 mode : {0x00100800U, 0x00201800U, 0x00300800U}) {
        const Instruction convert{{0x00177304, 0x00000017, mode, 0}};
        CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{convert, EXIT})));
    }
}

/// Checks double-to-float rounding and rejects invalid register pairs or conversion modifiers.
TEST_CASE("Ampere double-to-float conversion keeps rounding and aligned source pairs", "[video_core][ampere]") {
    for (const u32 rounding : {0U, 1U, 2U, 3U}) {
        const Instruction convert{{0x00337310, 60, 0x00301000U | (rounding << 14), 0}};
        const auto lowered = LowerToMaxwell(std::array{convert, EXIT});
        REQUIRE(static_cast<bool>(lowered));
        const u64 word = lowered.instructions.front();
        REQUIRE(Shader::Maxwell::Decode(word) == Shader::Maxwell::Opcode::F2F_reg);
        REQUIRE((word & 255) == 51); // Single-register destinations may be odd.
        REQUIRE(((word >> 20) & 255) == 60);
        REQUIRE(((word >> 8) & 3) == 2);
        REQUIRE(((word >> 10) & 3) == 3);
        REQUIRE(((word >> 39) & 3) == rounding);
    }
    for (const u32 source : {1U, 254U, 255U}) {
        const Instruction convert{{0x00337310, source, 0x00301000, 0}};
        REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{convert, EXIT})));
    }
}

/// Checks double addition operand order and rejects unsupported register or constant-buffer forms.
TEST_CASE("Ampere double arithmetic retains constant-buffer and register operand order", "[video_core][ampere]") {
    for (const u32 rounding : {0U, 1U, 2U, 3U}) {
        const std::array<Instruction, 4> operations{{
            {{0x2a267a2b, 0x00400200, 44U | (rounding << 14), 0}}, // DFMA R38, R42, c[1][8], R44
            {{0x1014762b, 0x00400200, 20U | (rounding << 14), 0}}, // DFMA R20, R16, R20, c[1][8]
            {{0x2c2e7229, 0, 46U | (rounding << 14), 0}}, // DADD R46, R44, R46
            {{0x26347629, 0x00400600, rounding << 14, 0}}, // DADD R52, R38, c[1][24]
        }};
        for (size_t index = 0; index < operations.size(); ++index) {
            const auto lowered = LowerToMaxwell(std::array{operations[index], EXIT});
            REQUIRE(static_cast<bool>(lowered));
            const u64 word = lowered.instructions.front();
            const std::array opcodes{Shader::Maxwell::Opcode::DFMA_cr, Shader::Maxwell::Opcode::DFMA_rc,
                                     Shader::Maxwell::Opcode::DADD_reg, Shader::Maxwell::Opcode::DADD_cbuf};
            REQUIRE(Shader::Maxwell::Decode(word) == opcodes[index]);
            REQUIRE((word & 255) == operations[index].Bits(16, 8));
            REQUIRE(((word >> 8) & 255) == operations[index].Bits(24, 8));
            REQUIRE(((word >> (index < 2 ? 50 : 39)) & 3) == rounding);
            if (index == 2) {
                REQUIRE(((word >> 20) & 255) == 46);
            } else {
                REQUIRE(((word >> 34) & 31) == 1);
                REQUIRE(((word >> 20) & 0x3fff) == (index == 3 ? 6U : 2U));
                if (index < 2) REQUIRE(((word >> 39) & 255) == operations[index].Bits(64, 8));
            }
        }
    }
}

/// Checks that double multiplication preserves its constant-buffer operand and validates modifiers.
TEST_CASE("Ampere double multiply retains the full constant-buffer operand", "[video_core][ampere]") {
    // DMUL R44, R44, c[1][0], reached after TotK's F2F.F64.F32.
    for (const u32 rounding : {0U, 1U, 2U, 3U}) {
        for (const u32 negate : {0U, 1U, 2U, 3U}) {
            const Instruction multiply{{0x2c2c7a28, 0x00400000U | ((negate & 1) << 31),
                                        (rounding << 14) | ((negate >> 1) << 8), 0}};
            const auto lowered = LowerToMaxwell(std::array{multiply, EXIT});
            REQUIRE(static_cast<bool>(lowered));
            const u64 word = lowered.instructions.front();
            REQUIRE(Shader::Maxwell::Decode(word) == Shader::Maxwell::Opcode::DMUL_cbuf);
            REQUIRE((word & 255) == 44);
            REQUIRE(((word >> 8) & 255) == 44);
            REQUIRE(((word >> 34) & 31) == 1);
            REQUIRE(((word >> 20) & 0x3fff) == 0);
            REQUIRE(((word >> 39) & 3) == rounding);
            REQUIRE(((word >> 48) & 1) == ((negate ^ (negate >> 1)) & 1));
        }
    }
    const Instruction unaligned{{0x2c2c7a28, 0x00400100, 0, 0}}; // c[1][4]
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{unaligned, EXIT})));
    const Instruction absolute{{0x2c2c7a28, 0x40400000, 0, 0}};
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{absolute, EXIT})));
}

/// Checks register-form double multiplication and rejects unsupported modifiers or register pairs.
TEST_CASE("Ampere double multiply lowers register operands", "[video_core][ampere]") {
    // DMUL R12, R36, R0, from a TotK graphics program.
    for (const u32 rounding : {0U, 1U, 2U, 3U}) {
        for (const u32 negate : {0U, 1U, 2U, 3U}) {
            const Instruction multiply{{0x240c7228, (negate & 1) << 31,
                                        (rounding << 14) | ((negate >> 1) << 8), 0}};
            const auto lowered = LowerToMaxwell(std::array{multiply, EXIT});
            REQUIRE(static_cast<bool>(lowered));
            const u64 word = lowered.instructions.front();
            REQUIRE(Shader::Maxwell::Decode(word) == Shader::Maxwell::Opcode::DMUL_reg);
            REQUIRE((word & 255) == 12);
            REQUIRE(((word >> 8) & 255) == 36);
            REQUIRE(((word >> 20) & 255) == 0);
            REQUIRE(((word >> 39) & 3) == rounding);
            REQUIRE(((word >> 48) & 1) == ((negate ^ (negate >> 1)) & 1));
        }
    }
    for (const u32 second : {1U, 254U, 255U}) { // Odd, reserved or RZ second pairs.
        const Instruction multiply{{0x240c7228, second, 0, 0}};
        REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{multiply, EXIT})));
    }
    const Instruction absolute_b{{0x240c7228, 0x40000000, 0, 0}};
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{absolute_b, EXIT})));
    const Instruction absolute_a{{0x240c7228, 0, 0x200, 0}};
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{absolute_a, EXIT})));
}

TEST_CASE("Ampere double fused multiply-add lowers register operands", "[video_core][ampere]") {
    // DFMA R26, R34, R26, R12, from TotK's cutscene video network.
    for (const u32 rounding : {0U, 1U, 2U, 3U}) {
        for (const u32 negate : {0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U}) { // -b, -a, -c
            const Instruction fma{{0x221a722b, 0x1aU | ((negate & 1) << 31),
                                   12U | (rounding << 14) | (((negate >> 1) & 1) << 8) |
                                       ((negate >> 2) << 11),
                                   0}};
            const auto lowered = LowerToMaxwell(std::array{fma, EXIT});
            REQUIRE(static_cast<bool>(lowered));
            const u64 word = lowered.instructions.front();
            REQUIRE(Shader::Maxwell::Decode(word) == Shader::Maxwell::Opcode::DFMA_reg);
            REQUIRE((word & 255) == 26);
            REQUIRE(((word >> 8) & 255) == 34);
            REQUIRE(((word >> 20) & 255) == 26);
            REQUIRE(((word >> 39) & 255) == 12);
            REQUIRE(((word >> 48) & 1) == ((negate ^ (negate >> 1)) & 1));
            REQUIRE(((word >> 49) & 1) == (negate >> 2));
            REQUIRE(((word >> 50) & 3) == rounding);
        }
    }
    // |b|, |a| and |c| have no Maxwell DFMA form; odd or reserved pairs are rejected.
    for (const Instruction rejected : {Instruction{{0x221a722b, 0x4000001a, 12, 0}},
                                       Instruction{{0x221a722b, 0x1a, 12 | 0x200, 0}},
                                       Instruction{{0x221a722b, 0x1a, 12 | 0x400, 0}},
                                       Instruction{{0x221a722b, 0x1b, 12, 0}},
                                       Instruction{{0x221a722b, 0x1a, 13, 0}},
                                       Instruction{{0x221a722b, 0x1a, 254, 0}}}) {
        REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{rejected, EXIT})));
    }
}

/// Checks immediate-addend UIMAD lowering, including its operand fields and rejected forms.
TEST_CASE("Ampere UIMAD with an immediate addend lowers to an integer multiply-add", "[video_core][ampere]") {
    // UIMAD UR4, UR4, UR8, 0x3c00, from TotK's cutscene video network.
    for (const u32 sign : {0U, 0x200U}) {
        const Instruction multiply{{0x040474a4, 0x3c00, 0x0f8e0008U | sign, 0}};
        const auto lowered = LowerToMaxwell(std::array{multiply, EXIT});
        REQUIRE(static_cast<bool>(lowered));
        using Shader::Maxwell::Opcode;
        size_t xmads = 0;
        bool addend = false;
        for (const u64 word : lowered.instructions) {
            const Opcode opcode = Shader::Maxwell::Decode(word);
            xmads += opcode == Opcode::XMAD_reg || opcode == Opcode::XMAD_rc ||
                     opcode == Opcode::XMAD_cr || opcode == Opcode::XMAD_imm;
            addend |= opcode == Opcode::MOV32I && ((word >> 20) & 0xffffffffU) == 0x3c00;
        }
        REQUIRE(xmads == 3);
        REQUIRE(addend);
    }
}

// Lowered Maxwell words whose top bits (above `shift`) are `opcode`.
template <typename Program>
size_t CountMaxwell(const Program& lowered, u64 opcode, u32 shift) {
    return static_cast<size_t>(std::count_if(lowered.instructions.begin(),
                                             lowered.instructions.end(),
                                             [&](u64 word) { return (word >> shift) == opcode; }));
}

template <typename Program>
u64 FindMaxwell(const Program& lowered, u64 opcode, u32 shift) {
    const auto it = std::find_if(lowered.instructions.begin(), lowered.instructions.end(),
                                 [&](u64 word) { return (word >> shift) == opcode; });
    return it != lowered.instructions.end() ? *it : 0;
}

TEST_CASE("Ampere BRA.CONV always branches and BRA.DIV never does", "[video_core][ampere]") {
    // BRA.CONV UR6 / BRA.DIV ~URZ to the second EXIT: the mode is in the offset's low two bits.
    const std::array<Instruction, 3> convergent{{
        {{0x06007947, 0x10 | 3, 0x0b800000, 0}},
        EXIT,
        EXIT,
    }};
    ProgramCaptureState capture;
    REQUIRE(capture.Observe(convergent[0], 0) == ProgramCaptureState::Result::Continue);
    const auto taken = LowerToMaxwell(convergent);
    REQUIRE(static_cast<bool>(taken));
    REQUIRE(CountMaxwell(taken, 0xe24, 52) == 1);

    const std::array<Instruction, 3> divergent{{
        {{0xff007947, 0x10 | 2, 0x0b800000, 0}},
        EXIT,
        EXIT,
    }};
    const auto dropped = LowerToMaxwell(divergent);
    REQUIRE(static_cast<bool>(dropped));
    REQUIRE(CountMaxwell(dropped, 0xe24, 52) == 0);
}

TEST_CASE("Ampere HSETP2 takes a constant buffer operand", "[video_core][ampere]") {
    // HSETP2.AND P1, PT, RZ, c[0x7][0xfc], !P1 (0x634): the constant is loaded into a scratch
    // register and the register form emitted.
    const std::array<Instruction, 2> code{{
        {{0xff007634, (0xfcU << 6) | (7U << 22), (4U << 12) | (1U << 17) | (7U << 20) | (9U << 23),
          0}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    const u64 load = FindMaxwell(lowered, 0x4c98, 48);
    REQUIRE(load != 0);
    CHECK(((load >> 20) & 0x3fff) == 0xfc / 4);
    CHECK(((load >> 34) & 0x1f) == 7);
    REQUIRE(CountMaxwell(lowered, 0x5d20, 48) == 1);
}

TEST_CASE("Ampere TLD.SCR.LZ takes its handle from a uniform register", "[video_core][ampere]") {
    // TLD.SCR.LZ R5, R8, R4, R5, UR4, 0x0, 2D, 0x7 -> Maxwell TLD.B.
    const std::array<Instruction, 2> code{{
        {{0x04087f66, 0x30000405, 0x089e0705, 0x001f4200}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    const u64 tld = FindMaxwell(lowered, 0xdd, 56);
    REQUIRE(tld != 0);
    REQUIRE(((tld >> 28) & 7) == 2); // 2D
    REQUIRE(((tld >> 31) & 0xf) == 7);
}

TEST_CASE("Ampere TLD.SCR.LZ.MS takes the sample index from Rb and sets the multisample bit",
          "[video_core][ampere]") {
    // Shine Post: Be Your Idol! (#2647), pixel shader 0x1161204a00 at 0x120:
    // TLD.SCR.LZ.MS R7, R2, R7, UR4, 2D, 0x1 (bit 78 set, bits 76-80 = 4).
    const Instruction fetch{{0x02077f66, 0x30000407, 0x0c9e41ff, 0x101f4200}};
    const auto lowered = LowerToMaxwell(std::array{fetch, EXIT});
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    std::array<u32, 256> regs{};
    for (u32 i = 0; i < regs.size(); ++i) regs[i] = 0x1000 + i;
    bool fetched = false;
    for (const u64 word : lowered.instructions) {
        if ((word >> 48) == 0x5c98) {
            regs[word & 255] = regs[(word >> 20) & 255];
        } else if ((word >> 56) == 0xdd) {
            REQUIRE_FALSE(fetched);
            fetched = true;
            CHECK(((word >> 28) & 7) == 2); // 2D
            CHECK(((word >> 31) & 15) == 1);
            CHECK(((word >> 49) & 1) == 1); // NODEP, from bit 90
            CHECK(((word >> 50) & 1) == 1); // multisample
            CHECK(((word >> 55) & 1) == 0); // level zero
            const u32 coord = (word >> 8) & 255, meta = (word >> 20) & 255;
            CHECK(regs[coord] == 0x1000 + 2);
            CHECK(regs[coord + 1] == 0x1000 + 3);
            CHECK(regs[meta] == 0x1000 + 216 + 4); // UR4: the handle
            CHECK(regs[meta + 1] == 0x1000 + 7);   // the sample index
            regs[word & 255] = 0xfeed0000;
        }
    }
    REQUIRE(fetched);
    CHECK(regs[7] == 0xfeed0000);

    Instruction plain = fetch;
    plain.words[2] &= ~(1U << 14);
    const auto plain_lowered = LowerToMaxwell(std::array{plain, EXIT});
    REQUIRE(static_cast<bool>(plain_lowered));
    const u64 plain_tld = FindMaxwell(plain_lowered, 0xdd, 56);
    REQUIRE(plain_tld != 0);
    CHECK(((plain_tld >> 50) & 1) == 0);

    Instruction array = fetch;
    array.words[1] |= 1U << 31; // dimension 5, 2D array: a multisample array fetch stays rejected
    CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{array, EXIT})));
    Instruction other_bits = fetch;
    other_bits.words[2] |= 1U << 15; // bit 79 is not part of this form
    CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{other_bits, EXIT})));
}

TEST_CASE("Ampere TLD.B.LL takes the handle, then the level, after the coordinates",
          "[video_core][ampere]") {
    // Cyberpunk 2077 (#1084): TLD.B.LL 2D, x, y in Ra, Ra+1 and the handle, level in Rb, Rb+1.
    // The graphics form splits its third component to a second destination.
    struct Form { Instruction insn; u32 dest, second_dest, mask, source_a, source_b; };
    const std::array forms{
        Form{{{0x0c047367, 0x38000004, 0x019e03ff, 0x004f4200}}, 4, 255, 3, 12, 4},
        Form{{{0x04007367, 0x38000008, 0x059e0702, 0x104fc200}}, 0, 2, 7, 4, 8},
    };
    for (const Form& form : forms) {
        const auto lowered = LowerToMaxwell(std::array{form.insn, EXIT});
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));
        std::array<u32, 256> regs{};
        for (u32 i = 0; i < regs.size(); ++i) regs[i] = 0x1000 + i;
        bool fetched = false;
        for (const u64 word : lowered.instructions) {
            if ((word >> 48) == 0x5c98) {
                regs[word & 255] = regs[(word >> 20) & 255];
            } else if ((word >> 56) == 0xdd) {
                REQUIRE_FALSE(fetched);
                fetched = true;
                CHECK(((word >> 28) & 7) == 2);
                CHECK(((word >> 31) & 15) == form.mask);
                CHECK(((word >> 55) & 1) == 1);
                const u32 coord = (word >> 8) & 255, meta = (word >> 20) & 255;
                CHECK(regs[coord] == 0x1000 + form.source_a);
                CHECK(regs[coord + 1] == 0x1000 + form.source_a + 1);
                CHECK(regs[meta] == 0x1000 + form.source_b);
                CHECK(regs[meta + 1] == 0x1000 + form.source_b + 1);
                for (u32 i = 0; i < 4; ++i) regs[(word & 255) + i] = 0xfeed0000 + i;
            }
        }
        REQUIRE(fetched);
        CHECK(regs[form.dest] == 0xfeed0000);
        CHECK(regs[form.dest + 1] == 0xfeed0001);
        if (form.second_dest != 255) CHECK(regs[form.second_dest] == 0xfeed0002);
    }
}

TEST_CASE("Ampere TLD.B keeps its value and result spans below the uniform registers",
          "[video_core][ampere]") {
    // UMOV UR0, 0x0 makes R216 and up hold uniform registers. Each TLD.B.LL 2D below has its
    // base registers under R216, but a span reaches R216: Rb = R215 (level in R216), Ra = R215
    // (y in R216), Rd = R215 with two results, and a second destination R215 with two results.
    constexpr Instruction uniform_move{{0x00007c02, 0, 0x08000f00, 0}};
    const std::array crossing{
        Instruction{{0x0c047367, 0x380000d7, 0x019e03ff, 0x004f4200}},
        Instruction{{0xd7047367, 0x38000004, 0x019e03ff, 0x004f4200}},
        Instruction{{0x0cd77367, 0x38000004, 0x019e03ff, 0x004f4200}},
        Instruction{{0x04007367, 0x38000008, 0x059e0fd7, 0x104fc200}},
    };
    for (const Instruction& insn : crossing) {
        CHECK_FALSE(LowerToMaxwell(std::array{uniform_move, insn, EXIT}));
        // Without uniform registers R216 is an ordinary register.
        const auto plain = LowerToMaxwell(std::array{insn, EXIT});
        INFO(plain.error);
        CHECK(static_cast<bool>(plain));
    }
    // Rb = R214 keeps the level in R215.
    const auto kept = LowerToMaxwell(std::array{uniform_move,
        Instruction{{0x0c047367, 0x380000d6, 0x019e03ff, 0x004f4200}}, EXIT});
    INFO(kept.error);
    CHECK(static_cast<bool>(kept));
}

TEST_CASE("Ampere TXQ takes its handle from a uniform register", "[video_core][ampere]") {
    // Cyberpunk 2077 (#1084): a dimension query, mask 0x7, of the handle in UR6 at the level
    // in R3, the third component going to R3 -> Maxwell TXQ.B with the handle, then the level.
    const std::array code{Instruction{{0x03047f6f, 0x00000600, 0x08000703, 0x000f4200}}, EXIT};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    CHECK(lowered.required_texture_buffer == ~0U);
    std::array<u32, 256> regs{};
    for (u32 i = 0; i < regs.size(); ++i) regs[i] = 0x1000 + i;
    bool queried = false;
    for (const u64 word : lowered.instructions) {
        if ((word >> 48) == 0x5c98) {
            regs[word & 255] = regs[(word >> 20) & 255];
        } else if ((word >> 52) == 0xdf5) {
            REQUIRE_FALSE(queried);
            queried = true;
            CHECK(((word >> 22) & 7) == 1);
            CHECK(((word >> 31) & 15) == 7);
            const u32 source = (word >> 8) & 255;
            CHECK(regs[source] == regs[222]); // UR6
            CHECK(regs[source + 1] == 0x1003);
            for (u32 i = 0; i < 3; ++i) regs[(word & 255) + i] = 0xfeed0000 + i;
        }
    }
    REQUIRE(queried);
    CHECK(regs[4] == 0xfeed0000);
    CHECK(regs[5] == 0xfeed0001);
    CHECK(regs[3] == 0xfeed0002);
}

TEST_CASE("Ampere I2F converts signed 16-bit sources", "[video_core][ampere]") {
    // I2F.S16 R8, R8
    const std::array<Instruction, 2> code{{
        {{0x00087306, 0x00000008, 0x00101400, 0x000fe200}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    const u64 i2f = FindMaxwell(lowered, 0x5cb, 52);
    REQUIRE(((i2f >> 10) & 3) == 1); // 16-bit source
    REQUIRE(((i2f >> 13) & 1) == 1); // signed
}

TEST_CASE("Ampere integer-to-float conversions take immediates", "[video_core][ampere]") {
    const std::array<Instruction, 3> code{{
        {{0x00077906, 0x00000020, 0x00209000, 0x000e2200}},
        {{0x00047845, 0x00000100, 0x0020d000, 0x000fe200}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(lowered);
    REQUIRE(lowered.instructions.size() == 3);
    CHECK(lowered.instructions[0] == 0x010420000007f007ULL);
    CHECK(lowered.instructions[1] == 0x010438000007f004ULL);
    const Instruction warp_sync{{0x00007348, 0x00000007, 0x03800000, 0x000fe800}};
    const auto synced = LowerToMaxwell(std::array{code[0], code[1], warp_sync, EXIT});
    REQUIRE(synced);
    CHECK(synced.instructions.size() == 3);
    const Instruction unsupported_op{{0x00007fff, 0x00000007, 0x03800000, 0x000fe800}};
    const auto rejected = LowerToMaxwell(std::array{code[0], code[1], unsupported_op, EXIT});
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error == "unsupported native opcode");
    CHECK(rejected.error_offset == 0x20);
}

TEST_CASE("Ampere SUST.P keeps its channel mask", "[video_core][ampere]") {
    // SUST.P.2D.STRONG.SM.R.IGN [R6], R4, 0x0, 0x59
    const std::array<Instruction, 2> code{{
        {{0x06007b9b, 0x60005904, 0x0010a100, 0x000fe200}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(((FindMaxwell(lowered, 0xeb2, 52) >> 20) & 0xf) == 1);
}

TEST_CASE("Ampere LDG.E.STRONG.GPU with a uniform base loads coherently", "[video_core][ampere]") {
    // Cyberpunk 2077: LDG.E.STRONG.GPU R7, [R7.U32+UR4]: R250:R251 = UR4:UR5 + R7, then LDG.CG.
    const std::array<Instruction, 2> code{{
        {{0x07077981, 0x00000004, 0x081ee900, 0x002f2800}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    const u64 load = FindMaxwell(lowered, 0xeed, 52);
    REQUIRE(load != 0);
    CHECK((load & 0xff) == 7);
    CHECK(((load >> 8) & 0xff) == 250);
    CHECK(((load >> 46) & 3) == 1);
    CHECK(((load >> 48) & 7) == 4);
}

TEST_CASE("Ampere SHF.R.U64 immediate shifts keep their amount", "[video_core][ampere]") {
    // SHF.R.U64 R14, R14, n, R17 (Ocarina vertex shader 1a55fa57a335b963). The Maxwell
    // translator reads the immediate from bits 20-38, so no max-shift bits may be set there.
    for (const u32 shift : {0U, 1U, 21U, 31U, 32U}) {
        const std::array<Instruction, 2> code{{
            {{0x0e0e7819, shift, 0x00001211, 0x020fe200}},
            EXIT,
        }};
        const auto lowered = LowerToMaxwell(code);
        REQUIRE(static_cast<bool>(lowered));
        const u64 shf = FindMaxwell(lowered, 0x38f8, 48);
        REQUIRE(shf != 0);
        CHECK(((shf >> 20) & 0x7ffff) == shift);
        CHECK(((shf >> 39) & 0xff) == 17);
    }
}

TEST_CASE("Ampere USHF.L.U64.HI funnels two uniform words", "[video_core][ampere]") {
    // Cyberpunk 2077: USHF.L.U64.HI UR5, UR4, 0x8, UR5 -> SHF.L R221, R220, 0x8, R221.
    const std::array<Instruction, 2> code{{
        {{0x04057899, 0x00000008, 0x08010205, 0x000fc800}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    CHECK(lowered.instructions.front() == 0x36f86e800087dcddULL);
}

TEST_CASE("Ampere REDUX.AND starts from and fills inactive lanes with all ones",
          "[video_core][ampere]") {
    // Cyberpunk 2077: REDUX UR7, R0 (mode 0, AND).
    const std::array<Instruction, 2> code{{
        {{0x000773c4, 0, 0, 0x000ee200}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    CHECK(std::any_of(lowered.instructions.begin(), lowered.instructions.end(), [](u64 word) {
        return (word >> 52) == 0x010 && (word & 0xff) == 223 && ((word >> 20) & 0xffffffffULL) == ~0U;
    }));
    // Inactive lanes OR in the inverted lane mask, then R223 &= R251 once per lane.
    CHECK(CountMaxwell(lowered, 0x5c4703000fc7fbfbULL, 0) == 32);
    CHECK(CountMaxwell(lowered, 0x5c4700000fb7dfdfULL, 0) == 32);
}

TEST_CASE("Ampere SHFL with a register lane keeps its mode", "[video_core][ampere]") {
    // SHFL.DOWN PT, R7, R0, R5, 0x1f
    const std::array<Instruction, 2> code{{
        {{0x00077589, 0x08001f05, 0x000e0000, 0x000fe200}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(((FindMaxwell(lowered, 0xef1, 52) >> 30) & 3) == 2);
}

TEST_CASE("Ampere calls find a return address set ahead of them", "[video_core][ampere]") {
    // MOV R9, 0x30; MOV R4, 0x5; CALL.REL.NOINC; EXIT; RET.REL.NODEC R9
    std::array<Instruction, 5> code{{
        {{0x00097802, 0x30, 0x00000f00, 0}},
        {{0x00047802, 0x5, 0x00000f00, 0}},
        {{0x00007944, 0x10, 0x03c00000, 0}},
        EXIT,
        {{0x09007950, 0xffffffb0, 0x03c3ffff, 0}},
    }};
    REQUIRE(static_cast<bool>(LowerToMaxwell(code)));

    // The link register is written again between its MOV and the call.
    code[1] = {{0x00097802, 0x5, 0x00000f00, 0}};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(!static_cast<bool>(lowered));
    REQUIRE(lowered.error == "native call linkage mode");
}

TEST_CASE("Ampere programs go on past an EXIT that a branch jumps over", "[video_core][ampere]") {
    // A call, then a branch over an EXIT to more of the program, with another call there.
    const std::array<Instruction, 8> code{{
        {{0x00047802, 0x20, 0x00000f00, 0}},
        {{0x00007944, 0x50, 0x03c00000, 0}},
        {{0x00007947, 0x10, 0x03800000, 0}},
        EXIT,
        {{0x00047802, 0x60, 0x00000f00, 0}},
        {{0x00007944, 0x10, 0x03c00000, 0}},
        EXIT,
        {{0x04007950, 0xffffff80, 0x03c3ffff, 0}},
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(lowered.source_size == sizeof(code));
}

TEST_CASE("Ampere capture ends at the return of a helper called past the EXIT",
          "[video_core][ampere]") {
    // Ocarina 69a40579971fb867: MOV R0, 0x20; CALL.REL.NOINC; EXIT; RET.REL.NODEC R0, then the
    // next program in memory.
    const std::array<Instruction, 4> code{{
        {{0x00007802, 0x20, 0x00000f00, 0}},
        {{0x00007944, 0x10, 0x03c00000, 0}},
        EXIT,
        {{0x00007950, 0xffffffc0, 0x03c3ffff, 0}},
    }};
    ProgramCaptureState capture;
    for (u32 index = 0; index + 1 < code.size(); ++index)
        CHECK(capture.Observe(code[index], index) == ProgramCaptureState::Result::Continue);
    CHECK(capture.Observe(code.back(), 3) == ProgramCaptureState::Result::Complete);
    REQUIRE(static_cast<bool>(LowerToMaxwell(code)));

    ProgramCaptureState jump;
    CHECK(jump.Observe({{0x00007944, 0x10, 0x03c00000, 0}}, 0) == ProgramCaptureState::Result::Continue);
    CHECK(jump.Observe(EXIT, 1) == ProgramCaptureState::Result::Continue);
    CHECK(jump.Observe(EXIT, 2) == ProgramCaptureState::Result::Complete);
}

TEST_CASE("Ampere uniform select and bit operations reach every uniform register",
          "[video_core][ampere]") {
    // Ocarina e8decc3e5c0c184e: @UP0 USEL UR4, UR4, 0x20, UP1. UP0 and UP1 come from R239 into
    // P6 and P5; the SEL runs under P6 and the guest predicates are restored.
    const std::array<Instruction, 2> select{{
        {{0x04040887, 0x20, 0x08800000, 0x000fe200}},
        EXIT,
    }};
    const auto selected = LowerToMaxwell(select);
    INFO(selected.error);
    REQUIRE(static_cast<bool>(selected));
    const std::array<u64, 5> expected_select{
        0x010000000207f0fcULL, 0x38e800000607fffdULL, 0x38f000000607ef00ULL,
        0x5ca002800fc6dcdcULL, 0x38f000000607fd00ULL};
    CHECK(std::search(selected.instructions.begin(), selected.instructions.end(),
                      expected_select.begin(), expected_select.end()) != selected.instructions.end());

    // Ocarina 2079791ecb288b83: UBREV UR4, UR17.
    const std::array<Instruction, 2> reverse{{
        {{0x000472be, 0x11, 0x08000000, 0x000fc800}},
        EXIT,
    }};
    const auto reversed = LowerToMaxwell(reverse);
    INFO(reversed.error);
    REQUIRE(static_cast<bool>(reversed));
    CHECK(reversed.instructions.front() == 0x382801800007e9dcULL);

    // Ocarina 2079791ecb288b83: UFLO.U32.SH UR21, UR21.
    const std::array<Instruction, 2> leading{{
        {{0x001572bd, 0x15, 0x080e0400, 0x000fe400}},
        EXIT,
    }};
    const auto found = LowerToMaxwell(leading);
    INFO(found.error);
    REQUIRE(static_cast<bool>(found));
    CHECK(found.instructions.front() == 0x5c3002000ed700edULL);

    // Ocarina 2079791ecb288b83: UPOPC UR10, UR17.
    const std::array<Instruction, 2> count{{
        {{0x000a72bf, 0x11, 0x08000000, 0x000fe200}},
        EXIT,
    }};
    const auto counted = LowerToMaxwell(count);
    INFO(counted.error);
    REQUIRE(static_cast<bool>(counted));
    CHECK(counted.instructions.front() == 0x5c0800000e9700e2ULL);
}

TEST_CASE("Ampere guarded uniform comparisons keep the output when the guard is false",
          "[video_core][ampere]") {
    // Ocarina 2079791ecb288b83: @UP4 UISETP.GT.U32.AND UP0, UPT, UR21, 0x1f, UPT. UP4 and the old
    // UP0 load into P2 and P6, so a false guard merges UP0 back unchanged.
    const std::array<Instruction, 2> code{{
        {{0x1500488c, 0x1f, 0x0bf04070, 0x000fe200}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    const std::array<u64, 6> expected{
        0x0100000001f7f0fcULL, 0x38e800000447fffdULL, 0x38f000000447ef00ULL,
        0x5b6803800fc2ed37ULL, 0x38e800000407efefULL, 0x38f000000447fd00ULL};
    CHECK(std::equal(expected.begin(), expected.end(), lowered.instructions.begin()));

    // SEL R3, R4, UR7, P0
    const std::array<Instruction, 2> select{{
        {{0x04037c07, 0x7, 0x08000000, 0x000fe400}},
        EXIT,
    }};
    const auto selected = LowerToMaxwell(select);
    INFO(selected.error);
    REQUIRE(static_cast<bool>(selected));
    CHECK(selected.instructions.front() == 0x5ca000000df70403ULL);
}

TEST_CASE("Ampere unsigned clamps fold to IMNMX on UP0 to UP2", "[video_core][ampere]") {
    // UISETP.LT.U32.AND UPc, UPT, UR4, 0x2, UPT + USEL UR4, UR4, 0x2, UPc:
    // Matching UP0/UP1/UP2 clamps fold USEL to IMNMX.U32 while preserving UISETP R239 write.
    for (const u32 cond : {0U, 1U, 2U}) {
        const auto clamped = LowerToMaxwell(std::array<Instruction, 3>{{
            {{0x0400788c, 0x00000002, 0x0bf01070U | (cond << 17), 0x000fc800}},
            {{0x04047887, 0x00000002, 0x08000000U | (cond << 23), 0x000fc800}},
            EXIT,
        }});
        REQUIRE(static_cast<bool>(clamped));
        CHECK(CountMaxwell(clamped, 0x382003800027dcdcULL, 0) == 1);
        CHECK(CountMaxwell(
            clamped, 0x38e800000007efefULL | (u64{1U << (6U - cond)} << 20), 0) == 1);
    }
    // Mismatched predicate (UP1 vs UP2), negated USEL (!UP1), or guarded UISETP/USEL must not fold.
    for (const auto& non_clamp : {
             std::array<Instruction, 3>{{
                 {{0x0400788c, 0x00000002, 0x0bf21070, 0x000fc800}},
                 {{0x04047887, 0x00000002, 0x09000000, 0x000fc800}}, EXIT}},
             std::array<Instruction, 3>{{
                 {{0x0400788c, 0x00000002, 0x0bf21070, 0x000fc800}},
                 {{0x04047887, 0x00000002, 0x0c800000, 0x000fc800}}, EXIT}},
             std::array<Instruction, 3>{{
                 {{0x0400088c, 0x00000002, 0x0bf21070, 0x000fc800}},
                 {{0x04047887, 0x00000002, 0x08800000, 0x000fc800}}, EXIT}},
             std::array<Instruction, 3>{{
                 {{0x0400788c, 0x00000002, 0x0bf21070, 0x000fc800}},
                 {{0x04040887, 0x00000002, 0x08800000, 0x000fc800}}, EXIT}},
         }) {
        const auto res = LowerToMaxwell(non_clamp);
        REQUIRE(static_cast<bool>(res));
        CHECK(CountMaxwell(res, 0x382003800027dcdcULL, 0) == 0);
    }
}

TEST_CASE("Ampere gathers take arrays, per-pixel offsets and depth references",
          "[video_core][ampere]") {
    const auto lower = [](const Instruction& instruction) {
        const std::array<Instruction, 2> code{{instruction, EXIT}};
        return LowerToMaxwell(code);
    };
    const auto field = [](u64 word, u32 offset, u32 count) {
        return (word >> offset) & ((u64{1} << count) - 1);
    };
    // Ocarina: TLD4.R.2D.ARRAY R44, R42, R8, R4. Layer and x in R8, R9, y in R4.
    const auto array = lower({{0x082c7b63, 0xb0801004, 0x001e0f2a, 0x00014200}});
    INFO(array.error);
    REQUIRE(static_cast<bool>(array));
    REQUIRE(array.instructions.size() >= 4);
    CHECK(array.instructions[0] == 0x5c980780008700faULL);
    CHECK(array.instructions[1] == 0x5c980780009700fbULL);
    CHECK(array.instructions[2] == 0x5c980780004700fcULL);
    CHECK(field(array.instructions[3], 20, 8) == 255);
    CHECK(field(array.instructions[3], 28, 3) == 3);
    CHECK(field(array.instructions[3], 50, 1) == 0);
    CHECK(field(array.instructions[3], 54, 2) == 0);

    // Ocarina: TLD4.R.DC R12, R14, R24, R28: x, y in R24, R25, the reference in R28.
    const auto depth = lower({{0x180c7b63, 0x30800e1c, 0x001e4f0e, 0x000f4200}});
    INFO(depth.error);
    REQUIRE(static_cast<bool>(depth));
    REQUIRE(depth.instructions.size() >= 4);
    CHECK(field(depth.instructions[2], 20, 8) == 28);
    CHECK(field(depth.instructions[3], 50, 1) == 1);
    CHECK(field(depth.instructions[3], 54, 2) == 0);

    // Offset mode 3 is not an offset form.
    CHECK_FALSE(lower({{0x082c7b63, 0xb0801004, 0x001e3f2a, 0x00014200}}));
}

TEST_CASE("Ampere Ocarina sign extends, uniform shifts and carries, LEA.HI and SURED forms",
          "[video_core][ampere]") {
    const auto lower = [](const Instruction& instruction) {
        const std::array<Instruction, 2> code{{instruction, EXIT}};
        return LowerToMaxwell(code);
    };
    const auto field = [](u64 word, u32 offset, u32 count) {
        return (word >> offset) & ((u64{1} << count) - 1);
    };
    // SGXT R32, R32, 0x1: signed, so BFE.S32 (bit 48).
    const auto extend = lower({{0x2020781a, 1, 0x00000200, 0x000fe400}});
    INFO(extend.error);
    REQUIRE(static_cast<bool>(extend));
    CHECK(extend.instructions.front() == 0x3801000010072020ULL);

    // USHF.L.U32.HI UR5, URZ, UR4, 0x1: 1 << UR4 into UR5 (R221).
    const auto shift = lower({{0x3f057499, 1, 0x08010e04, 0x000fe400}});
    INFO(shift.error);
    REQUIRE(static_cast<bool>(shift));
    REQUIRE(shift.instructions.size() >= 2);
    CHECK(shift.instructions[1] == 0x5c4800800dc7faddULL);

    // LEA.HI R1, R1, -R0, RZ, 0x1e: the final add negates R0.
    const auto lea = lower({{0x01017211, 0x80000000, 0x078ff0ff, 0x000fca00}});
    INFO(lea.error);
    REQUIRE(static_cast<bool>(lea));
    REQUIRE(lea.instructions.size() >= 2);
    CHECK(lea.instructions[1] == 0x5c1100000007fa01ULL);

    // SURED.OR: op 6 at Maxwell bits 24-26.
    const auto reduce = lower({{0x0400159f, 0x60008400, 0x0310e000, 0x0001e200}});
    INFO(reduce.error);
    REQUIRE(static_cast<bool>(reduce));
    CHECK(field(reduce.instructions.front(), 24, 3) == 6);

    // LDG.E.128 R216, [R216.64] in a program using uniform registers: R216-R219 are reserved,
    // so the load goes through a borrowed low quartet.
    const std::array<Instruction, 3> load{{
        {{0x00007c02, 0, 0x08000f00, 0}},
        {{0xd8d87381, 0, 0x001ead00, 0x000f2800}},
        EXIT,
    }};
    const auto loaded = LowerToMaxwell(load);
    INFO(loaded.error);
    REQUIRE(static_cast<bool>(loaded));
    CHECK(std::any_of(loaded.instructions.begin(), loaded.instructions.end(), [&](u64 word) {
        return (word >> 52) == 0xeed && field(word, 0, 8) < 216 && field(word, 8, 8) < 216;
    }));
    // A reserved operand spanning two quartets (R218-R221) cannot be borrowed for.
    const std::array<Instruction, 3> straddle{{
        {{0x00007c02, 0, 0x08000f00, 0}},
        {{0xd8da7381, 0, 0x001ead00, 0x000f2800}},
        EXIT,
    }};
    CHECK_FALSE(LowerToMaxwell(straddle));
}

TEST_CASE("Ampere constant banks 24-31 read the root tables from bank 17", "[video_core][ampere]") {
    const auto lower = [](const Instruction& instruction) {
        const std::array<Instruction, 2> code{{instruction, EXIT}};
        return LowerToMaxwell(code);
    };
    const auto field = [](u64 word, u32 offset, u32 count) {
        return (word >> offset) & ((u64{1} << count) - 1);
    };
    // Cyberpunk 2077's ULDC.64 UR4, c[0x1f][0x0] and ULDC.64 UR4, c[0x19][0x8]: LDC.64 from
    // bank 17, root table n at byte n * 256.
    const auto check_load = [&](const Instruction& instruction, u32 offset) {
        const auto loaded = lower(instruction);
        INFO(loaded.error);
        REQUIRE(static_cast<bool>(loaded));
        const u64 ldc = FindMaxwell(loaded, 0xef9, 52);
        REQUIRE(ldc != 0);
        CHECK(field(ldc, 36, 5) == 17);
        CHECK(field(ldc, 20, 16) == offset);
        CHECK(field(ldc, 48, 3) == 5);
    };
    check_load({{0x00047ab9, 0x07c00000, 0x00000a00, 0x000fe200}}, 0x700);
    check_load({{0x00047ab9, 0x06400200, 0x00000a00, 0x000fe400}}, 0x108);

    // MOV R0, c[0x19][0x18] and IMAD.MOV.U32 R0, RZ, RZ, c[0x19][0x18]: a constant buffer MOV
    // from bank 17 at 0x118. Bank 24 keeps its offset.
    const auto check_move = [&](const Instruction& instruction, u32 offset) {
        const auto moved = lower(instruction);
        INFO(moved.error);
        REQUIRE(static_cast<bool>(moved));
        const u64 mov = FindMaxwell(moved, 0x4c98, 48);
        REQUIRE(mov != 0);
        CHECK(field(mov, 34, 5) == 17);
        CHECK(field(mov, 20, 14) * 4 == offset);
    };
    check_move({{0x00007a02, 0x06400600, 0x00000f00, 0x040fc400}}, 0x118);
    check_move({{0xff007624, 0x06400600, 0x078e00ff, 0x040fc400}}, 0x118);
    check_move({{0x00007a02, 0x06000600, 0x00000f00, 0x040fc400}}, 0x18);

    // MOV R0, c[0x19][0x100] is past its 256-byte table.
    CHECK_FALSE(lower({{0x00007a02, 0x06404000, 0x00000f00, 0x040fc400}}));

    // ULDC.U8 UR8, c[0x19][UR6-0x1] and c[0x18][UR6-0x1]: an indexed displacement is signed, so
    // table 1's base wraps it to 0xff and bank 24 keeps 0xffff.
    for (const auto& [bank, offset] : {std::pair{25U, 0xffU}, std::pair{24U, 0xffffU}}) {
        const u32 address = (bank << 22) | (0xffffU << 6);
        const auto indexed = lower({{0x06087abb, address, 0x08000000, 0x000fe400}});
        INFO(indexed.error);
        REQUIRE(static_cast<bool>(indexed));
        const u64 ldc = FindMaxwell(indexed, 0xef9, 52);
        CHECK(field(ldc, 36, 5) == 17);
        CHECK(field(ldc, 20, 16) == offset);
    }
}

TEST_CASE("Ampere indexed root-table displacements stay in the signed LDC field",
          "[video_core][ampere]") {
    const auto lower = [](const Instruction& instruction) {
        return LowerToMaxwell(std::array{instruction, EXIT});
    };
    // ULDC.U8 UR8, c[bank][UR6+displacement] and LDC R20, c[bank][R2+displacement]. Table 1's base
    // (256) takes 0x7f00 to 0x8000, which Maxwell would read as -0x8000: rejected, as is 0x7ffc.
    // 0x7efc still fits, and bank 24 has no base. LDC.IS wraps its sum at 16 bits, so it is kept.
    const auto uniform = [](u32 bank, u32 displacement) {
        return Instruction{{0x06087abb, (bank << 22) | (displacement << 6), 0x08000000, 0x000fe400}};
    };
    const auto load = [](u32 bank, u32 displacement, u32 mode) {
        return Instruction{{0x02147b82, (bank << 22) | (displacement << 6), mode << 14, 0}};
    };
    for (const u32 displacement : {0x7f00U, 0x7ffcU}) {
        CHECK_FALSE(lower(uniform(25, displacement)));
        CHECK_FALSE(lower(load(25, displacement, 0)));
        CHECK(static_cast<bool>(lower(load(25, displacement, 2))));
        CHECK(static_cast<bool>(lower(uniform(24, displacement))));
        CHECK(static_cast<bool>(lower(load(24, displacement, 0))));
    }
    CHECK_FALSE(lower(load(31, 0x7900, 0)));
    CHECK(static_cast<bool>(lower(load(31, 0x78fc, 0))));
    const auto kept = lower(uniform(25, 0x7efc));
    INFO(kept.error);
    REQUIRE(static_cast<bool>(kept));
    CHECK(((FindMaxwell(kept, 0xef9, 52) >> 20) & 0xffff) == 0x7ffc);
}

TEST_CASE("Ampere Ocarina byte constant loads, ULEA carries to UP3 and two-source F2IP",
          "[video_core][ampere]") {
    const auto lower = [](const Instruction& instruction) {
        const std::array<Instruction, 2> code{{instruction, EXIT}};
        return LowerToMaxwell(code);
    };
    const auto field = [](u64 word, u32 offset, u32 count) {
        return (word >> offset) & ((u64{1} << count) - 1);
    };
    // ULDC.U8 UR8, c[0x4][UR6+0x82]: LDC.U8 (size 0) indexed by UR6's register, odd offset kept.
    const auto byte_load = lower({{0x06087abb, 0x01002080, 0x08000000, 0x000fe400}});
    INFO(byte_load.error);
    REQUIRE(static_cast<bool>(byte_load));
    const u64 ldc = FindMaxwell(byte_load, 0xef9, 52);
    REQUIRE(ldc != 0);
    CHECK(field(ldc, 48, 3) == 0);
    CHECK(field(ldc, 20, 16) == 0x82);
    CHECK(field(ldc, 36, 5) == 4);

    // ULEA UR10, UP3, UR7, UR10, 0x2: the carry is computed in P3 (6 - 3) and merged into R239.
    const auto lea = lower({{0x070a7291, 0x0000000a, 0x0f86103f, 0x000fe200}});
    INFO(lea.error);
    REQUIRE(static_cast<bool>(lea));
    const u64 compare = FindMaxwell(lea, 0x5b6, 52);
    REQUIRE(compare != 0);
    CHECK(field(compare, 3, 3) == 3);
    CHECK(std::any_of(lea.instructions.begin(), lea.instructions.end(), [&](u64 word) {
        return (word >> 52) == 0x38e && field(word, 0, 8) == 239 && field(word, 20, 8) == 8;
    }));

    // F2IP.U8.F32.NTZ R45, R44, R21, RZ: two byte conversions, R44's shifted into byte 1.
    const auto pack = lower({{0x2c2d7243, 0x00000015, 0x000004ff, 0x000fc400}});
    INFO(pack.error);
    REQUIRE(static_cast<bool>(pack));
    CHECK(CountMaxwell(pack, 0x5cb, 52) == 2);

    // ULDC UR7, c[0x4][UR15+0x29]: only the indexed sum has to be aligned.
    const auto indexed = lower({{0x0f077abb, 0x01000a40, 0x08000800, 0x000fc600}});
    INFO(indexed.error);
    REQUIRE(static_cast<bool>(indexed));
    CHECK(field(FindMaxwell(indexed, 0xef9, 52), 20, 16) == 0x29);

    // I2F.U8 R0, UR17.B3: Maxwell I2F with byte selector 3 (bits 41-42).
    const auto convert = lower({{0x00097d06, 0x30000011, 0x08001000, 0x000fe200}});
    INFO(convert.error);
    REQUIRE(static_cast<bool>(convert));
    CHECK(field(FindMaxwell(convert, 0x5cb, 52), 41, 2) == 3);
}
// Words from Hyrule Warriors: Age of Imprisonment's gloom decal pixel shader (fed969f5c41bb131).
TEST_CASE("Ampere convergence-state markers lower to nothing", "[video_core][ampere]") {
    const std::array<Instruction, 4> code{{
        {{0x1a0f7f55, 0x00000000, 0x00000000, 0x000fe200}},
        {{0x1a0f7f56, 0x00000000, 0x00100000, 0x000fe400}},
        {{0x1a0f7f56, 0x00000000, 0x00000000, 0x000fe400}},
        EXIT,
    }};
    const std::array<Instruction, 1> exit_only{{EXIT}};
    const auto lowered = LowerToMaxwell(code);
    const auto reference = LowerToMaxwell(exit_only);
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(static_cast<bool>(reference));
    CHECK(lowered.instructions.size() == reference.instructions.size());
}

TEST_CASE("Ampere FSWZADD.NDV keeps its swizzle", "[video_core][ampere]") {
    // FSWZADD.NDV R12, R12, R73, swizzle 0xcc
    const std::array<Instruction, 2> code{{
        {{0x0c0c7822, 0x000000cc, 0x00002049, 0x001fc600}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    const u64 swizzled = FindMaxwell(lowered, 0x50f8, 48);
    REQUIRE(swizzled != 0);
    CHECK(((swizzled >> 20) & 0xff) == 0x49);
    CHECK(((swizzled >> 28) & 0xff) == 0xcc);
}

TEST_CASE("Ampere TEX.NDV becomes Maxwell TEX.NDV", "[video_core][ampere]") {
    // TEX.NDV R12, R74, R12, binding 2, 3D, R
    const std::array<Instruction, 2> code{{
        {{0x4a0c7b60, 0x5080120c, 0x001e21ff, 0x00014200}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    const u64 tex = FindMaxwell(lowered, 0x30, 58);
    REQUIRE(tex != 0);
    CHECK(((tex >> 28) & 7) == 4); // 3D
    CHECK(((tex >> 35) & 1) == 1); // NDV
}

TEST_CASE("Ampere MOV with a one-lane quad mask writes only that lane", "[video_core][ampere]") {
    // MOV R16, R12 with quad-lane mask 2
    const std::array<Instruction, 2> code{{
        {{0x00107202, 0x0000000c, 0x00000200, 0x000fc800}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    CHECK(CountMaxwell(lowered, 0xf0c8, 48) == 1); // S2R SR_LANEID
    const u64 lane = FindMaxwell(lowered, 0x010, 52);
    CHECK(static_cast<u32>(lane >> 20) == 1);
    const u64 compare = FindMaxwell(lowered, 0x5b6, 52);
    REQUIRE(compare != 0);
    CHECK(((compare >> 3) & 7) == 6);  // P6
    CHECK(((compare >> 49) & 7) == 2); // EQ
    const u64 move = FindMaxwell(lowered, 0x5c98, 48);
    REQUIRE(move != 0);
    CHECK(((move >> 16) & 15) == 6); // @P6
    CHECK((move & 0xff) == 16);
    CHECK(((move >> 20) & 0xff) == 12);

    const std::array<Instruction, 2> two_lanes{{
        {{0x00107202, 0x0000000c, 0x00000300, 0x000fc800}},
        EXIT,
    }};
    REQUIRE(!static_cast<bool>(LowerToMaxwell(two_lanes)));
}

TEST_CASE("Ampere ATOMS.CAST.SPIN stores through Maxwell ATOMS.CAS and returns whether it stored",
          "[video_core][ampere]") {
    // Fire Emblem Fortune's Weave (#2636): ATOMS.CAST.SPIN R1, [RZ+0x4], R0, R1. The compare
    // (R0) and new value (R1) go to R250/R251, the old word to R252, and R1 = (R252 == R250).
    const std::array<Instruction, 2> code{{
        {{0xff01738d, 0x00000400, 0x01800001, 0x000e6400}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    const u64 cas = FindMaxwell(lowered, 0xee4, 52);
    REQUIRE(cas != 0);
    CHECK((cas & 0xff) == 252);
    CHECK(((cas >> 8) & 0xff) == 255);
    CHECK(((cas >> 20) & 0xff) == 250);
    CHECK(((cas >> 30) & 0x3fffff) == 1);
    CHECK(CountMaxwell(lowered, 0x5c98, 48) == 2);
    const u64 compare_xor = FindMaxwell(lowered, 0x5c47, 48);
    REQUIRE(compare_xor != 0);
    CHECK(((compare_xor >> 41) & 3) == 2);
    CHECK(((compare_xor >> 20) & 0xff) == 250);
    const u64 clamp = FindMaxwell(lowered, 0x382, 52);
    REQUIRE(clamp != 0);
    CHECK(((clamp >> 20) & 0x7ffff) == 1);
    CHECK(((clamp >> 48) & 1) == 0);
    const u64 flag = FindMaxwell(lowered, 0x044, 52);
    REQUIRE(flag != 0);
    CHECK((flag & 0xff) == 1);
    CHECK(((flag >> 8) & 0xff) == 252);
}

TEST_CASE("Ampere ATOMS.CAS returns the old word and scales its address", "[video_core][ampere]") {
    // ATOMS.CAS R7, [R55], R54, R55: the old word goes straight to R7.
    const std::array<Instruction, 2> plain{{
        {{0x3707738d, 0x00000036, 0x00000037, 0}},
        EXIT,
    }};
    const auto cas = LowerToMaxwell(plain);
    INFO(cas.error);
    REQUIRE(static_cast<bool>(cas));
    const u64 word = FindMaxwell(cas, 0xee4, 52);
    REQUIRE(word != 0);
    CHECK((word & 0xff) == 7);
    CHECK(((word >> 8) & 0xff) == 55);
    CHECK(CountMaxwell(cas, 0x5c47, 48) == 0);

    // ATOMS.CAST.SPIN R7, [R4.X4+0x3000], R6, R7: R252 = R4 << 2 is the address.
    const std::array<Instruction, 2> scaled{{
        {{0x0407738d, 0x00300006, 0x01804007, 0}},
        EXIT,
    }};
    const auto spin = LowerToMaxwell(scaled);
    INFO(spin.error);
    REQUIRE(static_cast<bool>(spin));
    const u64 shift = FindMaxwell(spin, 0x3848, 48);
    REQUIRE(shift != 0);
    CHECK((shift & 0xff) == 252);
    CHECK(((shift >> 8) & 0xff) == 4);
    CHECK(((shift >> 20) & 0x7ffff) == 2);
    const u64 store = FindMaxwell(spin, 0xee4, 52);
    REQUIRE(store != 0);
    CHECK(((store >> 8) & 0xff) == 252);
    CHECK(((store >> 30) & 0x3fffff) == 0xc00);

    // ATOMS.CAST.SPIN.64 R6, [R13], R8, R10 stays rejected.
    const std::array<Instruction, 2> wide{{
        {{0x0d06738d, 0x00000008, 0x0180040a, 0}},
        EXIT,
    }};
    CHECK(!static_cast<bool>(LowerToMaxwell(wide)));
}
} // namespace

TEST_CASE("Ampere TEX with five values keeps its coordinates in Ra",
          "[video_core][ampere]") {
    // Native TEX (0xb60, PT): Rd R0, Ra, Rb, descriptor word 0x10 of buffer 2, mask R.
    const auto tex = [](u32 a, u32 b, u32 dimension, bool offsets, bool dc, u32 lod) {
        return Instruction{{0xb60U | (7U << 12) | (a << 24), b | (0x10U << 8) | (2U << 22) | (dimension << 29),
                            0xffU | (1U << 8) | (u32{offsets} << 12) | (u32{dc} << 14) | (7U << 17) |
                                (lod << 23),
                            0x001fc200}};
    };
    // The lowering's copies: coordinates to R250.., LOD, offsets and reference to R246...
    const auto mov = [](u32 d, u32 s) {
        return 0x5c98000000000000ULL | (u64{7} << 16) | d | (u64{15} << 39) | (u64{s} << 20);
    };
    const auto has = [](const auto& lowered, u64 word) {
        return std::ranges::find(lowered.instructions, word) != lowered.instructions.end();
    };
    // TEX.LL.DC.ARRAY_2D R4 (layer, x, y), R8 (LOD, reference): TotK's sun shadow compares.
    const auto shadow = LowerToMaxwell(std::array{tex(4, 8, 5, false, true, 3), EXIT});
    REQUIRE(static_cast<bool>(shadow));
    CHECK((has(shadow, mov(250, 4)) && has(shadow, mov(251, 5)) && has(shadow, mov(252, 6))));
    CHECK(has(shadow, mov(246, 8)));
    CHECK(has(shadow, mov(247, 9)));
    CHECK_FALSE(has(shadow, mov(246, 7)));
    // TEX.LL.DC 2D: four values, x, y | LOD, reference.
    const auto flat = LowerToMaxwell(std::array{tex(4, 8, 1, false, true, 3), EXIT});
    REQUIRE(static_cast<bool>(flat));
    CHECK((has(flat, mov(250, 4)) && has(flat, mov(251, 5)) && has(flat, mov(246, 8)) &&
           has(flat, mov(247, 9))));
    // TEX.LL.ARRAY_2D with offsets and no compare: (layer, x, y | LOD, offsets) as well.
    const auto offset = LowerToMaxwell(std::array{tex(4, 8, 5, true, false, 3), EXIT});
    REQUIRE(static_cast<bool>(offset));
    CHECK((has(offset, mov(250, 4)) && has(offset, mov(251, 5)) && has(offset, mov(252, 6))));
    CHECK((has(offset, mov(246, 8)) && has(offset, mov(247, 9))));
    CHECK_FALSE(has(offset, mov(246, 7)));
}

TEST_CASE("Ampere USHF.R.S32.HI lowers signed uniform right shifts", "[video_core][ampere]") {
    // Metroid Prime 4 NS2: USHF.R.S32.W.HI UR5, URZ, UR5, UR6.
    const Instruction wrap_shift{{0x3f057299, 0x00000005, 0x08011c06, 0x000fe200}};
    const auto wrapped = LowerToMaxwell(std::array{wrap_shift, EXIT});
    INFO(wrapped.error);
    REQUIRE(static_cast<bool>(wrapped));
    const u64 shr = FindMaxwell(wrapped, 0x5c29, 48);
    REQUIRE(shr != 0);
    CHECK((shr & 0xff) == 216 + 5);          // UR5
    CHECK(((shr >> 8) & 0xff) == 216 + 6);   // UR6
    CHECK(((shr >> 20) & 0xff) == 216 + 5);  // UR5
    CHECK(((shr >> 39) & 1) == 1);           // wrap
    CHECK(((shr >> 48) & 1) == 1);           // signed (S32)
    CHECK(FindMaxwell(wrapped, 0x3820, 48) == 0);

    // Non-wrap USHF.R.S32.HI UR5, URZ, UR5, UR6 clamps shift to 31 via IMNMX before SHR.S32.W.
    Instruction clamped_shift = wrap_shift;
    clamped_shift.words[2] &= ~0x800U;
    const auto clamped = LowerToMaxwell(std::array{clamped_shift, EXIT});
    INFO(clamped.error);
    REQUIRE(static_cast<bool>(clamped));
    const u64 clamp = FindMaxwell(clamped, 0x3820, 48);
    REQUIRE(clamp != 0);
    CHECK((clamp & 0xff) == 250);
    CHECK(((clamp >> 8) & 0xff) == 216 + 5);
    CHECK(((clamp >> 20) & 0xff) == 31);
    const u64 clamped_shr = FindMaxwell(clamped, 0x5c29, 48);
    REQUIRE(clamped_shr != 0);
    CHECK(((clamped_shr >> 20) & 0xff) == 250);
    CHECK(((clamped_shr >> 48) & 1) == 1);

    // Non-zero low word stays rejected.
    Instruction non_zero_low = wrap_shift;
    non_zero_low.words[0] = (non_zero_low.words[0] & 0x00ffffffU) | (4U << 24);
    CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{non_zero_low, EXIT})));
}

TEST_CASE("Ampere FRND.F16 lowers floor and ceil rounding modes", "[video_core][ampere]") {
    // Metroid Prime 4 NS2: FRND.F16.RM R14, R6 (words[2] = 0x00104800).
    const Instruction floor_f16{{0x000e7307, 0x00000006, 0x00104800, 0x001e3000}};
    const auto lowered_rm = LowerToMaxwell(std::array{floor_f16, EXIT});
    INFO(lowered_rm.error);
    REQUIRE(static_cast<bool>(lowered_rm));
    const u64 f2f_rm = FindMaxwell(lowered_rm, 0x5ca8, 48);
    REQUIRE(f2f_rm != 0);
    CHECK((f2f_rm & 0xff) == 14);
    CHECK(((f2f_rm >> 8) & 3) == 1);        // dst F16
    CHECK(((f2f_rm >> 10) & 3) == 1);       // src F16
    CHECK(((f2f_rm >> 20) & 0xff) == 6);    // src R6
    CHECK(((f2f_rm >> 39) & 0x0b) == 9);    // Floor
    CHECK(((f2f_rm >> 41) & 1) == 0);       // H0

    // FRND.F16.RP R14, R6.H1 (words[2] = 0x00108800, bit 60 set).
    Instruction ceil_f16 = floor_f16;
    ceil_f16.words[1] |= 1U << 28;
    ceil_f16.words[2] = 0x00108800;
    const auto lowered_rp = LowerToMaxwell(std::array{ceil_f16, EXIT});
    INFO(lowered_rp.error);
    REQUIRE(static_cast<bool>(lowered_rp));
    const u64 f2f_rp = FindMaxwell(lowered_rp, 0x5ca8, 48);
    REQUIRE(f2f_rp != 0);
    CHECK(((f2f_rp >> 39) & 0x0b) == 10);   // Ceil
    CHECK(((f2f_rp >> 41) & 1) == 1);       // H1
}

TEST_CASE("Ampere LEA constant-buffer carry-out uses R250 even when Rd is RZ",
          "[video_core][ampere]") {
    // LEA RZ, P1, R6, c[0][0x174], 0x4: sum goes to R250, no MOV to RZ, and ISETP compares R250.
    const Instruction lea_rz{{0x06ff7a11, 0x00005d00, 0x078220ff, 0x040fe400}};
    const auto lowered_rz = LowerToMaxwell(std::array{lea_rz, EXIT});
    INFO(lowered_rz.error);
    REQUIRE(static_cast<bool>(lowered_rz));
    CHECK(CountMaxwell(lowered_rz, 0x5c98, 48) == 0);
    const u64 iscadd_rz = FindMaxwell(lowered_rz, 0x5c18, 48);
    REQUIRE(iscadd_rz != 0);
    CHECK((iscadd_rz & 0xff) == 250);
    CHECK(((iscadd_rz >> 8) & 0xff) == 6);
    CHECK(((iscadd_rz >> 20) & 0xff) == 251);
    CHECK(((iscadd_rz >> 39) & 0x1f) == 4);
    const u64 isetp_rz = FindMaxwell(lowered_rz, 0x5b6, 52);
    REQUIRE(isetp_rz != 0);
    CHECK(((isetp_rz >> 3) & 7) == 1);
    CHECK(((isetp_rz >> 8) & 0xff) == 250);
    CHECK(((isetp_rz >> 20) & 0xff) == 251);

    // Non-RZ LEA and guarded @P1 LEA writing P1 must emit MOV R6, R250 before ISETP mutates P1.
    for (const u32 guard : {7U, 1U}) {
        const Instruction lea_r6{{0x06060a11U | (guard << 12), 0x00005d00, 0x078220ff, 0x040fe400}};
        const auto lowered = LowerToMaxwell(std::array{lea_r6, EXIT});
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));
        const auto find_index = [&](u64 opcode, u32 shift) -> size_t {
            for (size_t i = 0; i < lowered.instructions.size(); ++i) {
                if ((lowered.instructions[i] >> shift) == opcode)
                    return i;
            }
            return lowered.instructions.size();
        };
        const size_t iscadd_idx = find_index(0x5c18, 48);
        const size_t mov_idx = find_index(0x5c98, 48);
        const size_t isetp_idx = find_index(0x5b6, 52);
        REQUIRE(iscadd_idx < lowered.instructions.size());
        REQUIRE(mov_idx < lowered.instructions.size());
        REQUIRE(isetp_idx < lowered.instructions.size());
        CHECK(iscadd_idx < mov_idx);
        CHECK(mov_idx < isetp_idx);
        const u64 mov = lowered.instructions[mov_idx];
        CHECK((mov & 0xff) == 6);
        CHECK(((mov >> 20) & 0xff) == 250);
        CHECK(((mov >> 16) & 0xf) == guard);
        const u64 isetp = lowered.instructions[isetp_idx];
        CHECK(((isetp >> 3) & 7) == 1);
        CHECK(((isetp >> 8) & 0xff) == 250);
        CHECK(((isetp >> 20) & 0xff) == 251);
        CHECK(((isetp >> 16) & 0xf) == guard);
    }

    // End-to-end LEA RZ carry-out -> LEA.HI.X -> IR evaluation & SPIR-V emission.
    const Instruction lea_hi_x{{0x06067211, 0x000000ff, 0x008f24ff, 0x000fe400}};
    const auto pair_lowered = LowerToMaxwell(std::array{lea_rz, lea_hi_x, EXIT});
    INFO(pair_lowered.error);
    REQUIRE(static_cast<bool>(pair_lowered));

    class LeaEnvironment final : public Shader::Environment {
    public:
        explicit LeaEnvironment(std::span<const u64> code_) : code{code_} {
            stage = Shader::Stage::Compute;
        }
        bool IsNativeProgram() const override { return true; }
        bool HasNativeInstructions() const override { return true; }
        bool IsCbufStorageBufferPointer(u32, u32) override { return false; }
        u64 ReadInstruction(u32 address) override {
            for (u32 i = 0; i < static_cast<u32>(code.size()); ++i) {
                if (0x50U + i * 8U + ((i + 1U) / 3U) * 8U == address)
                    return code[i];
            }
            FAIL("Read outside lowered program at " << address);
            return 0;
        }
        u32 ReadCbufValue(u32, u32) override { return 0; }
        Shader::TextureType ReadTextureType(u32) override { return Shader::TextureType::Color2D; }
        Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
            return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
        }
        bool IsTexturePixelFormatInteger(u32) override { return false; }
        u32 ReadViewportTransformState() override { return 1; }
        u32 TextureBoundBuffer() const override { return 0; }
        u32 LocalMemorySize() const override { return 0; }
        u32 SharedMemorySize() const override { return 4096; }
        std::array<u32, 3> WorkgroupSize() const override { return {32, 1, 1}; }
        bool HasHLEMacroState() const override { return false; }
        std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
            return std::nullopt;
        }
        void Dump(u64, u64) override {}

    private:
        std::span<const u64> code;
    };

    const auto evaluate = [&](u32 r6_init, u32 cbuf_val) -> u32 {
        auto maxwell = pair_lowered.instructions;
        // MOV R6, r6_init at start; STS [RZ+4], R6 before EXIT.
        maxwell.insert(maxwell.begin(), 0x0100000000070000ULL | 6 | (15ULL << 12) | (u64{r6_init} << 20));
        maxwell.insert(maxwell.end() - 1, 0xef58000000070000ULL | 6 | (255ULL << 8) | (4ULL << 48));

        LeaEnvironment env{maxwell};
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool;
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, Shader::Maxwell::Location{0x50}};
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        auto program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                        Shader::HostTranslateInfo{});

        Shader::Profile profile{};
        profile.supported_spirv = 0x00010500;
        const auto spirv = Shader::Backend::SPIRV::EmitSPIRV(profile, program);
        REQUIRE(spirv.size() > 5);
        CHECK(spirv.front() == 0x07230203);

        auto eval = [&](auto& self, Shader::IR::Value v) -> u32 {
            v = v.Resolve();
            if (v.IsImmediate())
                return v.Type() == Shader::IR::Type::U1 ? u32{v.U1()} : v.U32();
            const auto& inst = *v.Inst();
            switch (inst.GetOpcode()) {
            case Shader::IR::Opcode::Identity:
                return self(self, inst.Arg(0));
            case Shader::IR::Opcode::GetCbufU32: {
                const auto bank = inst.Arg(0).Resolve();
                const auto offset = inst.Arg(1).Resolve();
                REQUIRE(bank.IsImmediate());
                REQUIRE(offset.IsImmediate());
                CHECK(bank.U32() == 0U);
                CHECK(offset.U32() == 0x174U);
                return cbuf_val;
            }
            case Shader::IR::Opcode::IAdd32:
                return self(self, inst.Arg(0)) + self(self, inst.Arg(1));
            case Shader::IR::Opcode::ShiftLeftLogical32:
                return self(self, inst.Arg(0)) << self(self, inst.Arg(1));
            case Shader::IR::Opcode::ShiftRightLogical32:
                return self(self, inst.Arg(0)) >> self(self, inst.Arg(1));
            case Shader::IR::Opcode::ULessThan:
                return self(self, inst.Arg(0)) < self(self, inst.Arg(1));
            case Shader::IR::Opcode::SelectU32:
                return self(self, inst.Arg(0)) ? self(self, inst.Arg(1)) : self(self, inst.Arg(2));
            default:
                throw std::logic_error(std::string{Shader::IR::NameOf(inst.GetOpcode())});
            }
        };

        std::optional<u32> stored;
        for (const auto* block : program.blocks) {
            for (const auto& inst : block->Instructions()) {
                if (inst.GetOpcode() == Shader::IR::Opcode::WriteSharedU32)
                    stored = eval(eval, inst.Arg(1));
            }
        }
        REQUIRE(stored.has_value());
        return *stored;
    };

    // r6 = 0, cbuf = 1 -> carry = ((0 << 4) + 1 < 1) = 0 -> LEA.HI.X = 0 (previously 1!)
    CHECK(evaluate(0U, 1U) == 0U);
    // r6 = 0x08000000, cbuf = 1 -> (0x80000000 + 1 < 1) = 0 -> LEA.HI.X = 0 + 0 = 0
    CHECK(evaluate(0x08000000U, 1U) == 0U);
    // r6 = 0x08000000, cbuf = 0x80000000 -> (0 + carry=1) -> LEA.HI.X = 1
    CHECK(evaluate(0x08000000U, 0x80000000U) == 1U);
}
