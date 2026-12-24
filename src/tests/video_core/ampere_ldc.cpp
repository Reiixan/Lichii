// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <algorithm>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"

TEST_CASE("Ampere indexed constant loads retain narrow sizes", "[video_core][ampere]") {
    using Shader::Ampere::Instruction;
    using Shader::Ampere::LowerToMaxwell;
    const Instruction load{{0x02147b82, 0, 0, 0}};
    const Instruction exit{{0x0000794d, 0, 0x03800000, 0}};

    const auto lowered_load = LowerToMaxwell(std::array{load, exit});
    REQUIRE(static_cast<bool>(lowered_load));
    REQUIRE(lowered_load.instructions.size() == 2);
    REQUIRE((lowered_load.instructions[0] & 0xff) == 20);
    REQUIRE(((lowered_load.instructions[0] >> 8) & 0xff) == 2);

    for (const u32 mode : {0U, 2U}) {
        for (u32 width = 0; width <= 5; ++width) {
            auto variant = load;
            variant.words[2] = (width << 9) | (mode << 14);
            const auto lowered = LowerToMaxwell(std::array{variant, exit});
            REQUIRE(static_cast<bool>(lowered));
            REQUIRE(((lowered.instructions[0] >> 48) & 7) == width);
            REQUIRE(((lowered.instructions[0] >> 44) & 3) == mode);
        }
    }

    auto unsupported = load;
    unsupported.words[2] = 6U << 9;
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{unsupported, exit})));
    unsupported.words[0] = 0x02157b82;
    unsupported.words[2] = 5U << 9;
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{unsupported, exit})));
    unsupported.words[2] = 1U << 14;
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{unsupported, exit})));
}

TEST_CASE("Ampere uniform constant loads retain narrow sizes", "[video_core][ampere]") {
    using Shader::Ampere::Instruction;
    using Shader::Ampere::LowerToMaxwell;
    const Instruction exit{{0x0000794d, 0, 0x03800000, 0}};
    // Star Fox: ULDC.U16 UR4, c[6][0x20].
    Instruction load{{0x00047ab9, 0x01800800, 0x00000400, 0x000fe200}};
    auto lowered = LowerToMaxwell(std::array{load, exit});
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(std::find(lowered.instructions.begin(), lowered.instructions.end(),
                      0xef9200600207ffdcULL) != lowered.instructions.end());
    for (u32 width : {0U, 1U, 2U, 3U, 5U}) {
        load.words[2] = width << 9;
        lowered = LowerToMaxwell(std::array{load, exit});
        REQUIRE(static_cast<bool>(lowered));
        REQUIRE(((lowered.instructions[0] >> 48) & 7) == width);
    }
    load.words[2] = 6U << 9;
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{load, exit})));
    load.words[2] = 2U << 9;
    load.words[1] |= 1U << 6;
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{load, exit})));
}

TEST_CASE("Ampere bindless constant buffer operands lower via 49-bit VA decode",
          "[video_core][ampere]") {
    using Shader::Ampere::Instruction;
    using Shader::Ampere::LowerToMaxwell;
    const Instruction exit{{0x0000794d, 0, 0x03800000, 0}};

    // Super Mario Galaxy 2: ULDC.64 UR8, cx[UR4][0x18] and ULDC.32 UR4, cx[UR4][0x18].
    const Instruction uldc64{{0x04087ab9, 0x00000600, 0x08000a00, 0x000fe400}};
    const Instruction uldc32{{0x04047ab9, 0x00000600, 0x08000800, 0x000fe400}};
    auto lowered = LowerToMaxwell(std::array{uldc64, exit});
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(std::ranges::any_of(lowered.instructions, [](u64 word) {
        return (word >> 52) == 0xeed && ((word >> 48) & 7) == 5 && ((word >> 20) & 0xffffff) == 0x18;
    }));
    lowered = LowerToMaxwell(std::array{uldc32, exit});
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(std::ranges::any_of(lowered.instructions, [](u64 word) {
        return (word >> 52) == 0xeed && ((word >> 48) & 7) == 4 && ((word >> 20) & 0xffffff) == 0x18;
    }));

    // ALU bindless cbuf forms observed in Super Mario Galaxy 2:
    // FADD (0x621), FMUL (0xa20), FFMA (0xa23), LOP3 (0xa12), IADD3 (0xa10), MOV (0xa02).
    const std::array<Instruction, 6> alu_cases{{
        {{0x05057621, 0x00000704, 0x08010000, 0x000fe200}},
        {{0x01057a20, 0x00000504, 0x08410000, 0x041fe200}},
        {{0x00057a23, 0x00000404, 0x08010005, 0x040fe200}},
        {{0x0b037a12, 0x00000b04, 0x0f8ec0ff, 0x040fe400}},
        {{0x01017a10, 0x00003b08, 0x0fffe0ff, 0x000fc600}},
        {{0x00037a02, 0x00000404, 0x08000f00, 0x000fe200}},
    }};
    for (const Instruction& insn : alu_cases) {
        lowered = LowerToMaxwell(std::array{insn, exit});
        REQUIRE(static_cast<bool>(lowered));
        REQUIRE(std::ranges::any_of(lowered.instructions, [](u64 word) {
            return (word >> 52) == 0xeed && ((word >> 45) & 1) == 1;
        }));
    }

    // Odd UR pair and non-zero bank bits are rejected.
    Instruction bad_ur{{0x05087ab9, 0x00000600, 0x08000a00, 0x000fe400}};
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{bad_ur, exit})));
    Instruction bad_bank{{0x01057a20, 0x07400504, 0x08410000, 0x041fe200}};
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{bad_bank, exit})));
}

TEST_CASE("Ampere root-table texture instructions and register WARPSYNC lower cleanly",
          "[video_core][ampere]") {
    using Shader::Ampere::Instruction;
    using Shader::Ampere::LowerToMaxwell;
    const Instruction exit{{0x0000794d, 0, 0x03800000, 0}};

    // Root table 5 (bank 29 -> bank 17 + 0x500): TEX (0xb60) and WARPSYNC <reg> (0x348).
    const Instruction tex_rt5{{0x01007b60, 0x37400400, 0x041e0703, 0x100f4200}};
    const Instruction warpsync_reg{{0x00007348, 0x00000000, 0x00000000, 0x000fe200}};
    auto lowered = LowerToMaxwell(std::array{tex_rt5, warpsync_reg, exit});
    REQUIRE(static_cast<bool>(lowered));
    CHECK(lowered.required_texture_buffer == 17U);
}
