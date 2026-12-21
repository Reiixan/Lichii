// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"

namespace {
using Shader::Ampere::Instruction;
using Shader::Ampere::LowerToMaxwell;

constexpr Instruction EXIT{{0x0000794d, 0, 0x03800000, 0}};

bool Contains(const Shader::Ampere::LoweredProgram& lowered, u64 instruction) {
    return std::find(lowered.instructions.begin(), lowered.instructions.end(), instruction) !=
           lowered.instructions.end();
}

TEST_CASE("Ampere I2F.F32.S16 lowers to a signed 16-bit Maxwell I2F", "[video_core][ampere]") {
    // I2F.F32.S16 R1, R1 and R3, R3 (Mario Tennis Fever's text pixel shaders).
    const std::array<Instruction, 3> code{{
        {{0x00017306, 0x00000001, 0x00101400, 0x020ea200}},
        {{0x00037306, 0x00000003, 0x00101400, 0x000e2400}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    // Maxwell I2F.F32.S16: source format 1 (bits 10-11), signed (bit 13).
    REQUIRE(Contains(lowered, 0x5cb8000000172601ULL));
    REQUIRE(Contains(lowered, 0x5cb8000000372603ULL));
}

TEST_CASE("Ampere I2F keeps unsigned 16-bit sources unsigned", "[video_core][ampere]") {
    const std::array<Instruction, 2> code{{
        {{0x00017306, 0x00000001, 0x00101000, 0}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(Contains(lowered, 0x5cb8000000170601ULL));
}

TEST_CASE("Ampere I2F converts 16-bit uniform sources", "[video_core][ampere]") {
    // Star Fox's graphics shader: I2F.F32.U16 R2, UR4.
    std::array<Instruction, 2> code{{
        {{0x00027d06, 0x00000004, 0x08101000, 0x000e6200}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    // UR4 is mirrored in R220; preserve unsigned 16-bit conversion.
    REQUIRE(Contains(lowered, 0x5cb800000dc70602ULL));

    code[0] = {{0x00047d06, 0x10000004, 0x08101000, 0x000ef000}};
    const auto upper_half = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(upper_half));
    REQUIRE(Contains(upper_half, 0x5cb804000dc70604ULL));
    code[0].words[1] = 0x20000004;
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(code)));

    code[0] = {{0x00027d06, 0x00000004, 0x08101000, 0x000e6200}};

    code[0].words[2] |= 0x400;
    const auto signed_lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(signed_lowered));
    REQUIRE(Contains(signed_lowered, 0x5cb800000dc72602ULL));

    code[0].words[1] = 64;
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(code)));
}

} // namespace

TEST_CASE("Ampere I2F lowers a half destination from a 16-bit source", "[video_core][ampere]") {
    // Metroid Prime 4: Beyond - Nintendo Switch 2 Edition (#3374), instruction 0x780:
    // I2F.F16.U16 R40, R40.H0.
    const Instruction convert{{0x00287306, 0x00000028, 0x00100800, 0x000fe200}};
    const auto lowered = LowerToMaxwell(std::array{convert, EXIT});
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(lowered.instructions.size() == 2);
    // Maxwell I2F.F16.U16: destination format 1 (bits 8-9), source format 1 (bits 10-11), unsigned.
    CHECK(lowered.instructions[0] == 0x5cb8000002870528ULL);
    // .H1 reads the high half through Maxwell's selector (bits 41-42).
    auto upper = convert;
    upper.words[1] = 0x10000028;
    const auto high = LowerToMaxwell(std::array{upper, EXIT});
    REQUIRE(static_cast<bool>(high));
    CHECK(high.instructions[0] == 0x5cb8040002870528ULL);
}

TEST_CASE("Ampere I2F reads the destination, source, sign, rounding and selector fields",
          "[video_core][ampere]") {
    // Destination format at 75-76 (1: F16, 2: F32), source format at 84-85 (0: 8, 1: 16, 2: 32
    // bits), sign at 74, rounding at 78-79 and the byte or half selector at 60-61.
    struct Fields {
        u32 mode;
        u32 source_word;
        u32 float_format;
        u32 int_format;
        u32 is_signed;
        u32 rounding;
        u32 selector;
    };
    const std::array cases{
        Fields{0x00000800, 0x00000028, 1, 0, 0, 0, 0},  // I2F.F16.U8 R40, R40.B0
        Fields{0x00000c00, 0x30000028, 1, 0, 1, 0, 3},  // I2F.F16.S8 R40, R40.B3
        Fields{0x00001000, 0x00000028, 2, 0, 0, 0, 0},  // I2F.F32.U8
        Fields{0x00100800, 0x10000028, 1, 1, 0, 0, 2},  // I2F.F16.U16 R40, R40.H1
        Fields{0x00101400, 0x00000028, 2, 1, 1, 0, 0},  // I2F.F32.S16
        Fields{0x00200800, 0x00000028, 1, 2, 0, 0, 0},  // I2F.F16.U32
        Fields{0x00201400, 0x00000028, 2, 2, 1, 0, 0},  // I2F.F32.S32
        Fields{0x00209400, 0x00000028, 2, 2, 1, 2, 0},  // I2F.F32.S32, round up
    };
    for (const auto& fields : cases) {
        const Instruction convert{{0x00287306, fields.source_word, fields.mode, 0x000fe200}};
        const auto lowered = LowerToMaxwell(std::array{convert, EXIT});
        INFO(fields.mode);
        REQUIRE(static_cast<bool>(lowered));
        const u64 emitted = lowered.instructions.front();
        CHECK((emitted & 0xff) == 40);
        CHECK(((emitted >> 8) & 3) == fields.float_format);
        CHECK(((emitted >> 10) & 3) == fields.int_format);
        CHECK(((emitted >> 13) & 1) == fields.is_signed);
        CHECK(((emitted >> 20) & 0xff) == 40);
        CHECK(((emitted >> 39) & 3) == fields.rounding);
        CHECK(((emitted >> 41) & 3) == fields.selector);
    }
}

TEST_CASE("Ampere I2F keeps widths it cannot place rejected", "[video_core][ampere]") {
    // A 64-bit destination, a 64-bit source, a rounding other than round-to-nearest on an 8- or
    // 16-bit source, a half selector past .H1, and a mode bit outside the fields.
    const std::array modes{
        Instruction{{0x00287306, 0x00000028, 0x00201800, 0x000fe200}},  // F64 destination
        Instruction{{0x00287306, 0x00000028, 0x00301000, 0x000fe200}},  // 64-bit source
        Instruction{{0x00287306, 0x00000028, 0x0020d000, 0x000fe200}},  // F32.U32, truncate
        Instruction{{0x00287306, 0x00000028, 0x00208800, 0x000fe200}},  // F16.U32, round up
        Instruction{{0x00287306, 0x00000028, 0x00104800, 0x000fe200}},  // F16.U16, round down
        Instruction{{0x00287306, 0x20000028, 0x00100800, 0x000fe200}},  // half selector 2
        Instruction{{0x00287306, 0x00000028, 0x00110800, 0x000fe200}},  // stray mode bit
        Instruction{{0x00287d06, 0x00000028, 0x00100800, 0x000fe200}},  // uniform opcode, no bit 91
    };
    for (const auto& convert : modes)
        CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{convert, EXIT})));
}

TEST_CASE("Ampere I2F immediate keeps the half destination", "[video_core][ampere]") {
    // I2F.F16.S32 immediate: destination at 75-76, round to nearest only.
    const Instruction convert{{0x00287906, 0x3f800000, 0x00200c00, 0x000fe200}};
    const auto lowered = LowerToMaxwell(std::array{convert, EXIT});
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(lowered.instructions.size() == 3);
    CHECK(lowered.instructions[1] == 0x5cb800000fa72928ULL);
    auto rounded = convert;
    rounded.words[2] = 0x00208800;
    CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{rounded, EXIT})));
}
