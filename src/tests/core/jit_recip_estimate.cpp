// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/fp/fpsr.h"
#include "dynarmic/common/fp/op/FPRecipEstimate.h"

TEST_CASE("Reciprocal estimates preserve sign, exponent boundaries and sticky flags",
          "[jit_recip_estimate]") {
    using namespace Dynarmic::FP;
    const auto check = []<typename T>(T input, T expected, u32 fpcr = 0, u32 raised = 0) {
        CAPTURE(input, fpcr);
        FPSR status{0x10};
        CHECK(FPRecipEstimate(input, FPCR{fpcr}, status) == expected);
        CHECK(status.Value() == (0x10U | raised));
    };

    // -1, the smallest normal input, and the last input before a subnormal estimate.
    check(u16{0xbc00}, u16{0xbbfc});
    check(u16{0x0400}, u16{0x73fc});
    check(u16{0x73ff}, u16{0x0400});
    check(0xbf800000U, 0xbf7f8000U);
    check(0x00800000U, 0x7e7f8000U);
    check(0x7e7fffffU, 0x00800000U);
    check(u64{0xbff0000000000000}, u64{0xbfeff00000000000});
    check(u64{0x0010000000000000}, u64{0x7fcff00000000000});
    check(u64{0x7fcfffffffffffff}, u64{0x0010000000000000});

    // At the next exponent, flush-to-zero changes the result and sets UFC.
    check(0x7e800000U, 0x007fc000U);
    check(0x7e800000U, 0U, 1U << 24, 8);
    check(0x80000000U, 0xff800000U, 0, 2);
    check(0x7f800001U, 0x7fc00001U, 0, 1);
}
