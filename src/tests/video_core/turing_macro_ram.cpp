// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/macro.h"
#include "video_core/macro_turing.h"

TEST_CASE("Turing macro uploads reach entry points past instruction 0x1000",
          "[video_core][macro]") {
    Tegra::MacroEngine engine{false};
    engine.native_turing = true;
    // Ocarina of Time calls macros starting at instructions 0x1010 and 0x1018.
    for (const u32 start : {0x1010U, 0x1018U}) {
        CAPTURE(start);
        engine.ClearCode(start);
        for (u32 word = 0; word < 3; ++word) {
            engine.AddCode(0, 0xabc0 + word);
        }
        for (u32 word = 0; word < 3; ++word) {
            REQUIRE(engine.native_code[start * 3 + word] == 0xabc0 + word);
        }
    }
    // An instruction pointer past the RAM leaves every word alone, even when * 3 wraps a u32.
    for (const u32 start : {0x2aabU, 0x55555556U}) {
        CAPTURE(start);
        const auto before = engine.native_code;
        engine.ClearCode(start);
        engine.AddCode(0, 0xdead);
        REQUIRE(engine.native_code == before);
    }
}

TEST_CASE("Turing MME DMA reductions support 32-bit and 64-bit operations",
          "[video_core][macro]") {
    using Tegra::TuringMacroInterpreter;
    // Control bits 0..3: op (0=ADD, 1=MIN, 2=MAX, 3=INC, 4=DEC, 5=AND, 6=OR, 7=XOR),
    // bit 4: signed, bit 8: 64-bit.
    CHECK(TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(0x00, 10, 5) == 15);
    CHECK(TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(0x01, 10, 5) == 5);
    CHECK(TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(0x11, 0xffffffffU, 1) == 0xffffffffU);
    CHECK(TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(0x02, 10, 25) == 25);
    CHECK(TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(0x12, 0xffffffffU, 1) == 1);
    CHECK(TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(0x03, 5, 5) == 0);
    CHECK(TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(0x03, 4, 5) == 5);
    CHECK(TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(0x04, 0, 5) == 5);
    CHECK(TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(0x04, 4, 5) == 3);
    CHECK(TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(0x05, 0xf0, 0x3c) == 0x30);
    CHECK(TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(0x06, 0xf0, 0x0f) == 0xff);
    CHECK(TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(0x07, 0xff, 0x0f) == 0xf0);
    CHECK(TuringMacroInterpreter::ApplyDmaReduction<u64, s64>(0x100, 0x100000000ULL, 7) ==
          0x100000007ULL);
}
