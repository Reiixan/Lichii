// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"

TEST_CASE("Ampere F2I round up preserves conversion mode", "[video_core][ampere]") {
    using Shader::Ampere::Instruction;
    using Shader::Ampere::LowerToMaxwell;
    const Instruction exit{{0x0000794d, 0, 0x03800000, 0}};

    for (const bool is_signed : {false, true}) {
        const Instruction convert{{0x00067305, 0x00000009,
                                   is_signed ? 0x0021b100U : 0x0020b000U, 0}};
        const auto lowered = LowerToMaxwell(std::array{convert, exit});
        REQUIRE(static_cast<bool>(lowered));
        const auto instruction = std::ranges::find_if(lowered.instructions, [](u64 word) {
            return (word & 0xfff0000000000000ULL) == 0x5cb0000000000000ULL;
        });
        REQUIRE(instruction != lowered.instructions.end());
        REQUIRE((*instruction & 0xff) == 6);
        REQUIRE(((*instruction >> 8) & 3) == 2);
        REQUIRE(((*instruction >> 10) & 3) == 2);
        REQUIRE(((*instruction >> 12) & 1) == static_cast<u64>(is_signed));
        REQUIRE(((*instruction >> 39) & 3) == 2);
        REQUIRE(((*instruction >> 44) & 1) == static_cast<u64>(is_signed));
    }

    const Instruction unsupported{{0x00067305, 0x00000009, 0x0020b001, 0}};
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{unsupported, exit})));
}

TEST_CASE("Ampere F2I signed byte retains signed truncation and FTZ", "[video_core][ampere]") {
    using Shader::Ampere::Instruction;
    using Shader::Ampere::LowerToMaxwell;
    const Instruction convert{{0x00097305, 0x00000005, 0x0021e100, 0}};
    const Instruction exit{{0x0000794d, 0, 0x03800000, 0}};
    const auto lowered = LowerToMaxwell(std::array{convert, exit});
    REQUIRE(static_cast<bool>(lowered));
    const auto conversion = std::ranges::find_if(lowered.instructions, [](u64 word) {
        return (word >> 48) == 0x5cb0;
    });
    REQUIRE(conversion != lowered.instructions.end());
    const u64 f2i = *conversion;
    REQUIRE((f2i & 0xff) == 9);
    REQUIRE(((f2i >> 8) & 3) == 2);
    REQUIRE(((f2i >> 10) & 3) == 2);
    REQUIRE(((f2i >> 12) & 1) == 1);
    REQUIRE(((f2i >> 39) & 3) == 3);
    REQUIRE(((f2i >> 44) & 1) == 1);

}

TEST_CASE("Ampere F2I applies abs and neg to constant-buffer sources", "[video_core][ampere]") {
    using Shader::Ampere::Instruction;
    using Shader::Ampere::LowerToMaxwell;
    const Instruction exit{{0x0000794d, 0, 0x03800000, 0}};
    // nvdisasm prints bit 62 as |c[..]| and bit 63 as -c[..] (U16 and truncating word forms).
    for (const u32 mode : {0x00212800U, 0x0021f100U}) {
        for (const u32 modifiers : {0U, 1U, 2U, 3U}) {
            const Instruction f2i{{0x00157b05, 0x00400400 | (modifiers << 30), mode, 0x0001e400}};
            const auto lowered = LowerToMaxwell(std::array{f2i, exit});
            INFO(lowered.error);
            REQUIRE(static_cast<bool>(lowered));
            const auto has = [&](u64 instruction) {
                return std::ranges::find(lowered.instructions, instruction) !=
                       lowered.instructions.end();
            };
            CHECK(has(0x0400000000070000ULL | 252 | (252ULL << 8) | (0x7fffffffULL << 20)) ==
                  ((modifiers & 1) != 0));
            CHECK(has(0x0400000000070000ULL | 252 | (252ULL << 8) | (0x80000000ULL << 20) |
                      (2ULL << 53)) == ((modifiers & 2) != 0));
        }
    }
}

TEST_CASE("Ampere F2I lowers half-float truncating unsigned 16-bit conversion",
          "[video_core][ampere]") {
    using Shader::Ampere::Instruction;
    using Shader::Ampere::LowerToMaxwell;
    const Instruction exit{{0x0000794d, 0, 0x03800000, 0}};
    // Metroid Prime 4 NS2: F2I.U16.F16.TRUNC.NTZ R31, R23.H0
    for (const bool high : {false, true}) {
        const Instruction convert{{0x001f7305, 0x00000017U | (u32{high} << 28), 0x0010e800,
                                   0x000fe200}};
        const auto lowered = LowerToMaxwell(std::array{convert, exit});
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));
        const auto extract = std::ranges::find_if(lowered.instructions, [](u64 word) {
            return (word >> 48) == 0x5ca8;
        });
        REQUIRE(extract != lowered.instructions.end());
        CHECK((*extract & 0xff) == 252);
        CHECK(((*extract >> 20) & 0xff) == 23);
        CHECK(((*extract >> 41) & 1) == static_cast<u64>(high));
        const auto conversion = std::ranges::find_if(lowered.instructions, [](u64 word) {
            return (word >> 48) == 0x5cb0;
        });
        REQUIRE(conversion != lowered.instructions.end());
        CHECK((*conversion & 0xff) == 31);
        CHECK(((*conversion >> 8) & 3) == 1);   // U16
        CHECK(((*conversion >> 10) & 3) == 2);  // F32 (widened from F16)
        CHECK(((*conversion >> 12) & 1) == 0);  // unsigned
        CHECK(((*conversion >> 20) & 0xff) == 250);
        CHECK(((*conversion >> 39) & 3) == 3);  // Trunc
    }
    // Nearby unsupported bits stay rejected.
    const Instruction unsupported_ftz{{0x001f7305, 0x00000017, 0x0011e800, 0x000fe200}};
    CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{unsupported_ftz, exit})));
    const Instruction unsupported_signed{{0x001f7305, 0x00000017, 0x0010e900, 0x000fe200}};
    CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{unsupported_signed, exit})));
}
