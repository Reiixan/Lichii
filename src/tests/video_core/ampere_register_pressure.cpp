// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <initializer_list>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"

namespace {
using Shader::Ampere::Instruction;
using Shader::Ampere::LowerToMaxwell;
using Shader::Ampere::PrepareRegisterPressure;

constexpr Instruction Exit{{0x0000794d, 0, 0x03800000, 0}};
// FLO R4, UR4 — sets uses_uniform_bank = true (high_uniform_base = 216).
constexpr Instruction UniformTrigger{{0x00047d00, 4, 0x080e0000, 0}};

constexpr Instruction MakeInsn(u32 opcode, u32 rd = 0, u32 ra = 0, u32 w1 = 0, u32 w2 = 0,
                               u32 pred = 7) {
    return Instruction{{opcode | (pred << 12) | (rd << 16) | (ra << 24), w1, w2, 0}};
}

constexpr u32 CbufWord1(u32 offset_bytes = 0x370) {
    // valid_cbuf(): Bits(32, 6) == 0, Bits(38, 16) = offset <= 0xfffc, Bits(54, 5) = bank < 18.
    return (offset_bytes << 6) | (1U << 22);
}

struct PressureCase {
    const char* name;
    Instruction insn;
    std::array<u32, 4> expected_gpr_bits;
    u32 gpr_count;
};

void VerifyPressureAndLower(const PressureCase& tc) {
    INFO(tc.name);
    const auto pressure = PrepareRegisterPressure(tc.insn, 216);
    REQUIRE(pressure.valid);
    REQUIRE_FALSE(pressure.prefix.empty());
    REQUIRE_FALSE(pressure.suffix.empty());

    for (u32 i = 0; i < tc.gpr_count; ++i) {
        const u32 bit = tc.expected_gpr_bits[i];
        REQUIRE(tc.insn.Bits(bit, 8) == 220);
        // R220 in quartet [220..223] borrows [212..215] below reserved=216 -> R212.
        REQUIRE(pressure.instruction.Bits(bit, 8) == 212);
    }

    auto has_bit = [&](u32 bit) {
        for (u32 i = 0; i < tc.gpr_count; ++i) {
            if (tc.expected_gpr_bits[i] == bit) {
                return true;
            }
        }
        return false;
    };
    for (const u32 bit : {16U, 24U, 32U, 64U}) {
        if (!has_bit(bit)) {
            REQUIRE(pressure.instruction.Bits(bit, 8) == tc.insn.Bits(bit, 8));
        }
    }
    // Non-GPR upper bits in words[1] and words[2] (e.g. cbuf offsets / immediates) stay untouched.
    if (!has_bit(32)) {
        REQUIRE(pressure.instruction.words[1] == tc.insn.words[1]);
    }
    if (!has_bit(64)) {
        REQUIRE((pressure.instruction.words[2] & 0xffU) == (tc.insn.words[2] & 0xffU));
    }
    REQUIRE((pressure.instruction.words[1] & ~0xffU) == (tc.insn.words[1] & ~0xffU));
    REQUIRE((pressure.instruction.words[2] & ~0xffU) == (tc.insn.words[2] & ~0xffU));
    REQUIRE(pressure.instruction.words[3] == tc.insn.words[3]);

    const auto lowered = LowerToMaxwell(std::array{UniformTrigger, tc.insn, Exit});
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
}

TEST_CASE("Ampere register pressure handles FP16 packed opcodes with R220", "[video_core][ampere]") {
    const std::array cases{
        PressureCase{"HMUL2 reg 0x232", MakeInsn(0x232, 220, 220, 220, 0), {16, 24, 32}, 3},
        PressureCase{"HMUL2 imm 0x832", MakeInsn(0x832, 220, 220, 0x3c0000dcU, 0), {16, 24}, 2},
        PressureCase{"HMUL2 cbuf 0xa32", MakeInsn(0xa32, 220, 220, CbufWord1(0xfc), 0), {16, 24}, 2},
        PressureCase{"HADD2 imm 0x430", MakeInsn(0x430, 220, 220, 0x3c0000dcU, 0), {16, 24}, 2},
        PressureCase{"HADD2 cbuf 0x630", MakeInsn(0x630, 220, 220, CbufWord1(0xfc), 0), {16, 24}, 2},
        PressureCase{"HFMA2 imm-C 0x431", MakeInsn(0x431, 220, 220, 0x3c0000dcU, 220), {16, 24, 64}, 3},
        PressureCase{"HFMA2 cbuf-C 0x631", MakeInsn(0x631, 220, 220, CbufWord1(0xfc), 220), {16, 24, 64}, 3},
        PressureCase{"HFMA2 cbuf-B 0xa31", MakeInsn(0xa31, 220, 220, CbufWord1(0xfc), 220), {16, 24, 64}, 3},
        PressureCase{"HSETP2 reg 0x234", MakeInsn(0x234, 0, 220, 220, 0x038e0000U), {24, 32}, 2},
        PressureCase{"HSETP2 imm 0x434", MakeInsn(0x434, 0, 220, 0x3c0000dcU, 0x038e0000U), {24}, 1},
        PressureCase{"HSETP2 cbuf 0x634", MakeInsn(0x634, 0, 220, CbufWord1(0xfc), 0x038e0000U), {24}, 1},
        PressureCase{"F2FP reg PACK_AB 0x23e", MakeInsn(0x23e, 220, 220, 220, 255), {16, 24, 32}, 3},
        PressureCase{"F2FP reg MERGE_C 0x23e", MakeInsn(0x23e, 220, 255, 220, (1U << 14) | 220), {16, 32, 64}, 3},
        PressureCase{"F2FP cbuf PACK_AB 0xa3e", MakeInsn(0xa3e, 220, 220, CbufWord1(0xfc), 255), {16, 24}, 2},
        PressureCase{"F2FP cbuf MERGE_C 0xa3e", MakeInsn(0xa3e, 220, 255, CbufWord1(0xfc), (1U << 14) | 220), {16, 64}, 2},
        PressureCase{"HMNMX2 reg 0x240", MakeInsn(0x240, 220, 220, 220, 0), {16, 24, 32}, 3},
        PressureCase{"HMNMX2 imm 0x840", MakeInsn(0x840, 220, 220, 0x3c0000dcU, 0), {16, 24}, 2},
    };
    for (const auto& tc : cases) {
        VerifyPressureAndLower(tc);
    }
}

TEST_CASE("Ampere register pressure handles FP32 opcodes with R220", "[video_core][ampere]") {
    const std::array cases{
        PressureCase{"FADD imm 0x821", MakeInsn(0x821, 220, 220, 0x3f8000dcU, 0), {16, 24}, 2},
        PressureCase{"FADD cbuf 0xa21", MakeInsn(0xa21, 220, 220, CbufWord1(0xfc), 0), {16, 24}, 2},
        PressureCase{"FADD uniform 0xe21", MakeInsn(0xe21, 220, 220, 4, 1U << 27), {16, 24}, 2},
        PressureCase{"FFMA uniform-B 0xc23", MakeInsn(0xc23, 220, 220, 4, (1U << 27) | 220), {16, 24, 64}, 3},
        PressureCase{"FFMA uniform-C 0xe23", MakeInsn(0xe23, 220, 220, 4, (1U << 27) | 220), {16, 24, 64}, 3},
        PressureCase{"FMNMX imm 0x809", MakeInsn(0x809, 220, 220, 0x3f8000dcU, 0), {16, 24}, 2},
        PressureCase{"FMNMX cbuf 0xa09", MakeInsn(0xa09, 220, 220, CbufWord1(0xfc), 0), {16, 24}, 2},
        PressureCase{"FMNMX uniform 0xc09", MakeInsn(0xc09, 220, 220, 4, 1U << 27), {16, 24}, 2},
        PressureCase{"FSWZADD 0x822", MakeInsn(0x822, 220, 220, 0xdcU, 220), {16, 24, 64}, 3},
    };
    for (const auto& tc : cases) {
        VerifyPressureAndLower(tc);
    }
}

TEST_CASE("Ampere register pressure handles predicate, select, int, and unary opcodes with R220",
          "[video_core][ampere]") {
    const std::array cases{
        PressureCase{"FSET.BF reg 0x20a", MakeInsn(0x20a, 220, 220, 220, 7U << 23), {16, 24, 32}, 3},
        PressureCase{"FSET.BF imm 0x80a", MakeInsn(0x80a, 220, 220, 0x3f8000dcU, 7U << 23), {16, 24}, 2},
        PressureCase{"FSET.BF cbuf 0xa0a", MakeInsn(0xa0a, 220, 220, CbufWord1(0xfc), 7U << 23), {16, 24}, 2},
        PressureCase{"FSET.BF uniform 0xc0a", MakeInsn(0xc0a, 220, 220, 4, (1U << 27) | (7U << 23)), {16, 24}, 2},
        PressureCase{"FSETP cbuf 0xa0b", MakeInsn(0xa0b, 0, 220, CbufWord1(0xfc), (7U << 20) | (7U << 23)), {24}, 1},
        PressureCase{"FSETP uniform 0xc0b", MakeInsn(0xc0b, 0, 220, 4, (1U << 27) | (7U << 20) | (7U << 23)), {24}, 1},
        PressureCase{"ISETP uniform 0xc0c", MakeInsn(0xc0c, 0, 220, 4, (1U << 27) | (7U << 20) | (7U << 23)), {24}, 1},
        PressureCase{"PRMT imm 0x816", MakeInsn(0x816, 220, 220, 0x54dcU, 220), {16, 24, 64}, 3},
        PressureCase{"LEA imm 0x811", MakeInsn(0x811, 220, 220, 0x000100dcU, (7U << 17) | 220), {16, 24, 64}, 3},
        PressureCase{"LEA uniform 0xc11", MakeInsn(0xc11, 220, 220, 4, (1U << 27) | (7U << 17) | 220), {16, 24, 64}, 3},
        PressureCase{"IABS reg 0x213", MakeInsn(0x213, 220, 0, 220, 0), {16, 32}, 2},
        PressureCase{"IABS cbuf 0xa13", MakeInsn(0xa13, 220, 0, CbufWord1(0xfc), 0), {16}, 1},
        PressureCase{"IABS uniform 0xc13", MakeInsn(0xc13, 220, 0, 4, 1U << 27), {16}, 1},
        PressureCase{"IMNMX reg 0x217", MakeInsn(0x217, 220, 220, 220, 0x03800000U), {16, 24, 32}, 3},
        PressureCase{"IMNMX cbuf 0xa17", MakeInsn(0xa17, 220, 220, CbufWord1(0xfc), 0x03800000U), {16, 24}, 2},
        PressureCase{"IDP reg 0x226", MakeInsn(0x226, 220, 220, 220, 0x1000U | 220), {16, 24, 32, 64}, 4},
        PressureCase{"FLO reg 0x300", MakeInsn(0x300, 220, 0, 220, 0x000e0000U), {16, 32}, 2},
        PressureCase{"FLO uniform 0xd00", MakeInsn(0xd00, 220, 0, 4, 0x080e0000U), {16}, 1},
        PressureCase{"BREV reg 0x301", MakeInsn(0x301, 220, 0, 220, 0), {16, 32}, 2},
        PressureCase{"F2F reg 0x304", MakeInsn(0x304, 220, 0, 220, 0x00200800U), {16, 32}, 2},
        PressureCase{"POPC reg 0x309", MakeInsn(0x309, 220, 0, 220, 0), {16, 32}, 2},
        PressureCase{"POPC uniform 0xd09", MakeInsn(0xd09, 220, 0, 4, 0x08000000U), {16}, 1},
        PressureCase{"I2F uniform 0xd06", MakeInsn(0xd06, 220, 0, 4, 0x08001000U), {16}, 1},
        PressureCase{"I2FP cbuf 0xa45", MakeInsn(0xa45, 220, 0, CbufWord1(0xfc), 0x00201000U), {16}, 1},
        PressureCase{"I2FP uniform 0xc45", MakeInsn(0xc45, 220, 0, 4, 0x08201000U), {16}, 1},
    };
    for (const auto& tc : cases) {
        VerifyPressureAndLower(tc);
    }

    // ISETP.EX with predicate byte 0xe0 (224) at bits 64..71 triggers requires_shadow on bit 64,
    // and PrepareRegisterPressure must preserve bits 64..71 while shadowing only GPR bit 24.
    const Instruction isetp_ex =
        MakeInsn(0xc0c, 0, 220, 4, (1U << 27) | (7U << 20) | (7U << 23) | (2U << 12) | (1U << 8) | 0xe0U);
    const auto ex_pressure = PrepareRegisterPressure(isetp_ex, 216);
    REQUIRE(ex_pressure.valid);
    REQUIRE(ex_pressure.instruction.Bits(24, 8) == 212);
    REQUIRE(ex_pressure.instruction.Bits(64, 8) == 0xe0);
    const auto ex_lowered = LowerToMaxwell(std::array{UniformTrigger, isetp_ex, Exit});
    INFO(ex_lowered.error);
    REQUIRE(static_cast<bool>(ex_lowered));
}

TEST_CASE("Ampere pure control and barrier opcodes skip register shadowing", "[video_core][ampere]") {
    // Each control/barrier opcode has bytes in [0xdc, 0xfe] at bits 16, 24, 32, and/or 64
    // that are immediate/target/barrier fields, not GPRs.
    const std::array exempt_opcodes{
        MakeInsn(0x918, 0xdc, 0xdd, 0, 0),
        MakeInsn(0x941, 0xdc, 0xdd, 0xde, 0xdf),
        MakeInsn(0x942, 0xdc, 0xdd, 0xde, 0xdf),
        MakeInsn(0x945, 0xdc, 0xdd, 0xde, 0x038000dfU),
        MakeInsn(0x947, 0xdc, 0xdd, 0xde, 0x038000dfU), // BRA.DIV (mode == 2)
        MakeInsn(0x948, 0xdc, 0xdd, 0xde, 0xdf),
        MakeInsn(0xf55, 0xdc, 0xdd, 0xde, 0xdf),
        MakeInsn(0xf56, 0xdc, 0xdd, 0xde, 0xdf),
    };
    for (const Instruction& insn : exempt_opcodes) {
        const auto lowered = LowerToMaxwell(std::array{UniformTrigger, insn, Exit});
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));
    }

    // EXIT (0x94d) with bytes 0xdc/0xdd/0xde/0xdf in non-GPR fields also must not trigger shadowing.
    const Instruction exit_high = MakeInsn(0x94d, 0xdc, 0xdd, 0xde, 0x038000dfU);
    const auto exit_lowered = LowerToMaxwell(std::array{UniformTrigger, exit_high, Exit});
    INFO(exit_lowered.error);
    REQUIRE(static_cast<bool>(exit_lowered));

    // RET (0x950) genuinely reads GPR return_reg at bit 24 and must NOT be exempted.
    const Instruction ret_high = MakeInsn(0x950, 0, 220, 0xffffffe0U, 0x03c3ffffU);
    REQUIRE_FALSE(PrepareRegisterPressure(ret_high, 216).valid);
}
} // namespace
