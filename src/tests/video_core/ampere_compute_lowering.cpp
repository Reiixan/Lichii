// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"

namespace {
using Shader::Ampere::Instruction;
using Shader::Ampere::LowerToMaxwell;

constexpr Instruction Exit{{0x0000794d, 0, 0x03800000, 0}};

TEST_CASE("Ampere Ocarina high effective address negates the register base",
          "[video_core][ampere]") {
    const Instruction capture{{0x01017211, 0x80000000, 0x078ff0ff, 0x000fca00}};
    for (const u32 guard : {1U, 7U, 9U}) {
        auto instruction = capture;
        instruction.words[0] = (instruction.words[0] & ~0xf000U) | (guard << 12);
        const auto lowered = LowerToMaxwell(std::array{instruction, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        REQUIRE(lowered.instructions.size() == 3);
        CHECK(lowered.instructions[0] == (0x38280000002001faULL | (u64{guard} << 16)));
        CHECK(lowered.instructions[1] == (0x5c1100000000fa01ULL | (u64{guard} << 16)));
    }
    for (const u32 bit : {62U, 74U, 81U}) {
        auto invalid = capture;
        invalid.words[bit / 32] ^= 1U << (bit % 32);
        CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    }
}

TEST_CASE("Ampere array reduction reserves three coordinate registers", "[ampere][za_reduction]") {
    const Instruction reduction{{(244U << 24) | 0x759fU, (4U << 29) | 0x8400U, 0x0010e000, 0}};
    CHECK_FALSE(LowerToMaxwell(std::array{reduction, Exit}));
}

TEST_CASE("Ampere surface reductions preserve every U32 atomic operation",
          "[video_core][ampere]") {
    for (u32 op = 0; op < 8; ++op) {
        for (const u32 dimension : {1U, 3U, 4U, 5U}) {
            for (const u32 guard : {1U, 7U, 9U}) {
                const Instruction instruction{{0x0400059fU | (guard << 12),
                    0x00008400U | (dimension << 29), 0x0010e000U | (op << 23), 0}};
                const auto lowered = LowerToMaxwell(std::array{instruction, Exit});
                INFO(lowered.error);
                REQUIRE(lowered);
                REQUIRE(lowered.required_texture_buffer == 0);
                CHECK(lowered.instructions[0] == (0xeb48000000000400ULL | (u64{guard} << 16) |
                    (u64{op} << 24) | (u64{dimension} << 33) | (0x84ULL << 36)));
                auto invalid = instruction;
                invalid.words[2] |= 1U << 9;
                CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
            }
        }
    }
}

TEST_CASE("Ampere LEA.HI with a constant base and no carry lowers", "[video_core][ampere]") {
    // LEA.HI R1, R17, c[0][0x0], RZ, 0x1e from Pokemon Pokopia's compute shaders.
    const std::array<Instruction, 2> code{{{{0x11017a11, 0x00c00000, 0x078ff0ff, 0x000fe400}}, Exit}};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    const auto& out = lowered.instructions;
    // R250 = R17 >> 2 (32 - 0x1e, unsigned), then R1 = R250 + the constant.
    REQUIRE(std::find(out.begin(), out.end(), 0x38280000002711faULL) != out.end());
    REQUIRE(std::find(out.begin(), out.end(), 0x5c1000000fb7fa01ULL) != out.end());
}

TEST_CASE("Ampere LEA.HI with a constant base still rejects a carry out", "[video_core][ampere]") {
    // The same LEA.HI writing a carry out to P0 has no lowering yet.
    Instruction carry{{0x11017a11, 0x00c00000, 0x078ff0ff, 0x000fe400}};
    carry.words[2] &= ~(7U << 17);
    const std::array<Instruction, 2> code{{carry, Exit}};
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(code)));
}

TEST_CASE("Ampere LEA with a constant base and no carry out lowers to ISCADD", "[video_core][ampere]") {
    // LEA R0, R0, c[0][0x2e0]-style constant, 0x8 from Pokemon Pokopia's album compute shaders.
    const std::array<Instruction, 2> code{{{{0x00007a11, 0x01002e00, 0x078e40ff, 0x000fe200}}, Exit}};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    // ISCADD R0, R0, R251, 8 with the constant loaded into R251, and no carry compare.
    const auto& out = lowered.instructions;
    REQUIRE(std::find(out.begin(), out.end(), 0x5c1804000fb70000ULL) != out.end());
    REQUIRE(std::none_of(out.begin(), out.end(), [](u64 i) { return (i >> 48) == 0x5b60; }));
}

TEST_CASE("Ampere SHF.L.U32.HI immediate without .W lowers to a clamping SHL", "[video_core][ampere]") {
    // SHF.L.U32.HI R16, RZ, R14, 0xff from Pokemon Pokopia's photo compute shaders.
    const std::array<Instruction, 2> code{{{{0xff107419, 0x000000ff, 0x0001060e, 0x080fe400}}, Exit}};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    // SHL R16, R250, R14 without .W (bit 39), so a shift of 32 or more gives zero.
    const auto& out = lowered.instructions;
    REQUIRE(std::find(out.begin(), out.end(), 0x5c48000000e7fa10ULL) != out.end());
}

TEST_CASE("Ampere guarded UIADD3 lowers to a guarded IADD32I or IADD", "[video_core][ampere]") {
    // @!UP0 UIADD3 UR6, UR14, 0x1c, URZ from Pokemon Pokopia's photo compute shaders.
    // @UP0 UIADD3 UR6, UR6, UR7, URZ from the same shaders (UR second source).
    struct Case { u32 guarded, plain, guard; };
    // @!UP1 UIADD3 UR6, UR9, UR8, UR6 (a third source: two guarded adds).
    struct Words { u32 b, w2, w3; };
    const auto words = [](u32 guarded) {
        return guarded == 0x0e068890 ? Words{0x1c, 0x0fffe03f, 0x000fcc00}
             : guarded == 0x06060290 ? Words{0x7, 0x0fffe03f, 0x000fc800}
                                     : Words{0x8, 0x0fffe006, 0x000fc800};
    };
    for (const Case c : {Case{0x0e068890, 0x0e067890, 0xe}, Case{0x06060290, 0x06067290, 0x6},
                         Case{0x09069290, 0x09067290, 0xd}}) {
        const Words w = words(c.guarded);
        const std::array<Instruction, 2> guarded{{{{c.guarded, w.b, w.w2, w.w3}}, Exit}};
        const std::array<Instruction, 2> plain{{{{c.plain, w.b, w.w2, w.w3}}, Exit}};
        const auto lowered = LowerToMaxwell(guarded);
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));
        const auto reference = LowerToMaxwell(plain);
        REQUIRE(static_cast<bool>(reference));
        // The same add as the unguarded one, predicated on P6 (negated for @!UP0) where UP0 is swapped in.
        // Every add of the unguarded lowering appears again, predicated on the swapped-in guard.
        const auto& out = lowered.instructions;
        for (const u64 add : reference.instructions) {
            if ((add >> 52) == 0xe30) continue; // EXIT
            const u64 guarded_add = (add & ~(u64{0xf} << 16)) | (u64{c.guard} << 16);
            REQUIRE(std::find(out.begin(), out.end(), guarded_add) != out.end());
        }
    }
}

TEST_CASE("Ampere DEPBAR.LE preserves shared visibility for SB0 wait lists", "[video_core][ampere]") {
    // DEPBAR.LE SB5, 0x1 and DEPBAR.LE SB0, 0x0, {3,2,1} (Pokemon Pokopia's photo compute shaders).
    for (const u32 word : {0x0000d040U, 0x0000800eU, 0x00008000U, 0x00008fffU, 0x0000ffffU}) {
        const std::array<Instruction, 2> code{{{{0x0000791a, word, 0, 0x000fce00}}, Exit}};
        const auto lowered = LowerToMaxwell(code);
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));
        REQUIRE(lowered.instructions.size() == 1);
        REQUIRE(lowered.instructions.back() == 0xe30000000007000fULL);
        const Instruction copy{{0x02067fae, 0, 0x0f901c08, 0}};
        const auto copying = LowerToMaxwell(std::array{copy, code[0], Exit});
        INFO(copying.error);
        REQUIRE(copying);
        const bool shared_wait = (word & 0x7000U) == 0;
        REQUIRE(std::count(copying.instructions.begin(), copying.instructions.end(),
                           0xef98000000070000ULL) == (shared_wait ? 1 : 0));
        REQUIRE(copying.source_instruction_offsets[2] - copying.source_instruction_offsets[1] ==
                (shared_wait ? 1U : 0U));
        if (shared_wait) {
            REQUIRE(copying.instructions[copying.source_instruction_offsets[1]] ==
                    0xef98000000070000ULL);
        }
        REQUIRE(copying.instructions.back() == 0xe30000000007000fULL);
    }
}

TEST_CASE("Ampere SHF.R.U32.W.HI wraps the count before shifting the high word in place",
          "[video_core][ampere]") {
    constexpr std::array<Instruction, 2> logged{{
        {{0xff0c7819, 8, 0x00011e0c, 0x008fc800}},
        {{0xff0d7819, 8, 0x00011e0d, 0x008fc800}},
    }};
    for (auto shift : logged) {
        const u32 reg = shift.Bits(16, 8);
        for (const u32 count : {8U, 0U, 31U, 32U, 33U, 0xffffffffU}) {
            shift.words[1] = count;
            const auto lowered = LowerToMaxwell(std::array{shift, Exit});
            INFO(lowered.error);
            REQUIRE(lowered);
            REQUIRE(lowered.instructions.size() == 2);
            CHECK(lowered.instructions[0] ==
                  (0x3828000000070000ULL | (u64{count % 32} << 20) | (u64{reg} << 8) | reg));
        }
    }

    const Instruction guarded{{0xff039819, 33, 0x00011e0d, 0}};
    const auto lowered = LowerToMaxwell(std::array{guarded, Exit});
    REQUIRE(lowered);
    CHECK(lowered.instructions.front() == 0x3828000000190d03ULL);

    const Instruction clamp{{0xff0c7819, 32, 0x0001160c, 0}};
    const auto clamped = LowerToMaxwell(std::array{clamp, Exit});
    REQUIRE(clamped);
    CHECK(clamped.instructions.front() == 0x3828000002070c0cULL);
    for (const u32 bit : {31U, 74U, 76U, 80U, 81U}) {
        auto other = logged[0];
        other.words[bit / 32] ^= 1U << (bit % 32);
        CHECK_FALSE(LowerToMaxwell(std::array{other, Exit}));
    }
}

TEST_CASE("Ampere Pokemon Scarlet SHF.R.32.W.HI shifts the high word by the count modulo 32",
          "[video_core][ampere]") {
    constexpr std::array<Instruction, 7> logged{{
        {{0xff007819, 0x00000008, 0x00011c09, 0x000fc800}},
        {{0xff007819, 0x00000008, 0x00011c06, 0x000fc800}},
        {{0xff067819, 0x0000000c, 0x00011e06, 0x000fe400}},
        {{0xff007819, 0x00000006, 0x00011e08, 0x020fc800}},
        {{0xff067819, 0x00000010, 0x00011e09, 0x000fe400}},
        {{0xff007819, 0x00000006, 0x00011e06, 0x020fc800}},
        {{0xff107819, 0x00000002, 0x00011e00, 0x004fc800}},
    }};
    for (const auto& capture : logged) {
        const u64 is_signed = capture.Bits(73, 1) ^ 1;
        const u32 high = capture.Bits(64, 8);
        const auto lowered = LowerToMaxwell(std::array{capture, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        REQUIRE(lowered.instructions.size() == 2);
        CHECK(lowered.instructions[0] ==
              (0x3828000000070000ULL | (is_signed << 48) | (u64{capture.words[1]} << 20) |
               (u64{high} << 8) | capture.Bits(16, 8)));
        for (const bool in_place : {false, true}) {
            auto shift = capture;
            const u32 dest = in_place ? high : 1U;
            shift.words[0] = (shift.words[0] & ~0xff0000U) | (dest << 16);
            for (const u32 count : {0U, 31U, 32U, 33U}) {
                shift.words[1] = count;
                const auto wrapped = LowerToMaxwell(std::array{shift, Exit});
                INFO(wrapped.error);
                REQUIRE(wrapped);
                REQUIRE(wrapped.instructions.size() == 2);
                CHECK(wrapped.instructions[0] ==
                      (0x3828000000070000ULL | (is_signed << 48) | (u64{count % 32} << 20) |
                       (u64{high} << 8) | dest));
            }
        }
    }
    for (const u32 bit : {24U, 74U, 76U, 80U}) {
        auto other = logged[0];
        other.words[bit / 32] ^= 1U << (bit % 32);
        CHECK_FALSE(LowerToMaxwell(std::array{other, Exit}));
    }
}

TEST_CASE("Ampere Pokemon Scarlet SHF.L.U32.W shifts the low word by the count modulo 32",
          "[video_core][ampere]") {
    constexpr Instruction capture{{0x02007819, 0x00000010, 0x00000eff, 0x001fc800}};
    const auto lowered = LowerToMaxwell(std::array{capture, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    REQUIRE(lowered.instructions.size() == 2);
    CHECK(lowered.instructions[0] == 0x3848000001070200ULL);
    for (const bool in_place : {false, true}) {
        auto shift = capture;
        const u32 dest = in_place ? 2U : 0U;
        shift.words[0] = (shift.words[0] & ~0xff0000U) | (dest << 16);
        for (const u32 count : {0U, 31U, 32U, 33U}) {
            shift.words[1] = count;
            const auto wrapped = LowerToMaxwell(std::array{shift, Exit});
            INFO(wrapped.error);
            REQUIRE(wrapped);
            REQUIRE(wrapped.instructions.size() == 2);
            CHECK(wrapped.instructions[0] ==
                  (0x3848000000070200ULL | (u64{count % 32} << 20) | dest));
        }
    }
    for (const u32 bit : {64U, 73U, 76U, 80U}) {
        auto other = capture;
        other.words[bit / 32] ^= 1U << (bit % 32);
        CHECK_FALSE(LowerToMaxwell(std::array{other, Exit}));
    }
}

TEST_CASE("Ampere Pokemon Scarlet array depth gather reads the reference after y in Rb",
          "[video_core][ampere]") {
    constexpr std::array<Instruction, 2> logged{{
        {{0x24187b63, 0xb0802822, 0x041e4f1a, 0x000f4200}},
        {{0x341c7b63, 0xb0802814, 0x041e4f1e, 0x000f4200}},
    }};
    const auto mov = [](u32 target, u32 source) {
        return 0x5c98078000070000ULL | (u64{source} << 20) | target;
    };
    for (const auto& capture : logged) {
        const u32 a = capture.Bits(24, 8), b = capture.Bits(32, 8);
        const u32 dest = capture.Bits(16, 8), second = capture.Bits(64, 8);
        const auto lowered = LowerToMaxwell(std::array{capture, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        CHECK(lowered.required_texture_buffer == 2);
        const std::vector<u64> expected{
            mov(250, a), mov(251, a + 1), mov(252, b), mov(246, b + 1),
            0xc8000000000700faULL | (u64{250} << 8) | (u64{246} << 20) | (u64{3} << 28) |
                (u64{15} << 31) | (u64{0x28} << 36) | (u64{1} << 49) | (u64{1} << 50) |
                (u64{7} << 51),
            mov(dest, 250), mov(dest + 1, 251), mov(second, 252), mov(second + 1, 253),
        };
        REQUIRE(lowered.instructions.size() == expected.size() + 1);
        CHECK(std::equal(expected.begin(), expected.end(), lowered.instructions.begin()));
    }
    auto past_limit = logged[0];
    past_limit.words[1] = (past_limit.words[1] & ~0xffU) | 245U;
    CHECK_FALSE(LowerToMaxwell(std::array{past_limit, Exit}));
    for (const u32 bit : {76U, 79U, 80U}) {
        auto other = logged[0];
        other.words[bit / 32] ^= 1U << (bit % 32);
        CHECK_FALSE(LowerToMaxwell(std::array{other, Exit}));
    }
}

TEST_CASE("Ampere Pokemon Scarlet SURED.STRONG.SYS lowers as the GPU-scope reduction",
          "[video_core][ampere]") {
    constexpr Instruction capture{{0x0600759f, 0x60804a00, 0x01114000, 0x004fe200}};
    const auto lowered = LowerToMaxwell(std::array{capture, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    REQUIRE(lowered.instructions.size() == 2);
    CHECK(lowered.required_texture_buffer == 2);
    CHECK(lowered.instructions[0] == 0xeb4804a602070600ULL);
    auto gpu_scope = capture;
    gpu_scope.words[2] = 0x0110e000;
    const auto gpu = LowerToMaxwell(std::array{gpu_scope, Exit});
    REQUIRE(gpu);
    CHECK(gpu.instructions[0] == lowered.instructions[0]);
    for (const u32 order : {0U, 4U, 5U, 11U}) {
        auto other = capture;
        other.words[2] = (other.words[2] & ~(15U << 13)) | (order << 13);
        CHECK_FALSE(LowerToMaxwell(std::array{other, Exit}));
    }
}

TEST_CASE("Ampere Pokemon Scarlet I2F.F64.U64 writes a register pair", "[video_core][ampere]") {
    constexpr Instruction capture{{0x000e7312, 0x0000000e, 0x00301800, 0x000fe200}};
    const auto lowered = LowerToMaxwell(std::array{capture, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    REQUIRE(lowered.instructions.size() == 2);
    // Maxwell I2F: destination format 3 (F64) at 8, source format 3 (64-bit) at 10.
    CHECK(lowered.instructions[0] == 0x5cb8000000e70f0eULL);
    auto other = capture;
    other.words[0] = 0x00107312;
    other.words[2] |= 0x400U;
    const auto signed_pair = LowerToMaxwell(std::array{other, Exit});
    REQUIRE(signed_pair);
    CHECK(signed_pair.instructions[0] == 0x5cb8000000e72f10ULL);
    auto f32 = capture;
    f32.words[2] = 0x00301000;
    const auto single = LowerToMaxwell(std::array{f32, Exit});
    REQUIRE(single);
    CHECK(single.instructions[0] == 0x5cb8000000e70e0eULL);
    for (const u32 dest : {15U, 246U, 255U}) {
        auto unaligned = capture;
        unaligned.words[0] = (unaligned.words[0] & ~0xff0000U) | (dest << 16);
        CHECK_FALSE(LowerToMaxwell(std::array{unaligned, Exit}));
    }
    auto f16 = capture;
    f16.words[2] = 0x00300800;
    CHECK_FALSE(LowerToMaxwell(std::array{f16, Exit}));
}

TEST_CASE("Ampere guarded USHF.R.U32.HI lowers to a guarded SHR", "[video_core][ampere]") {
    // @UP0 USHF.R.U32.HI UR7, URZ, 0x2, UR6 from Pokemon Pokopia's photo compute shaders.
    const std::array<Instruction, 2> guarded{{{{0x3f070899, 0x2, 0x08011606, 0x000fcc00}}, Exit}};
    const std::array<Instruction, 2> plain{{{{0x3f077899, 0x2, 0x08011606, 0x000fcc00}}, Exit}};
    const auto lowered = LowerToMaxwell(guarded);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    const auto reference = LowerToMaxwell(plain);
    REQUIRE(static_cast<bool>(reference));
    const u64 shift = reference.instructions.front();
    const u64 guarded_shift = (shift & ~(u64{0xf} << 16)) | (u64{6} << 16);
    const auto& out = lowered.instructions;
    REQUIRE(std::find(out.begin(), out.end(), guarded_shift) != out.end());
}
} // namespace
