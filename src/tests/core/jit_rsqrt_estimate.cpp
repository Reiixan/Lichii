// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/fp/fpsr.h"
#include "dynarmic/common/fp/op/FPRSqrtEstimate.h"

TEST_CASE("Reciprocal square root estimates select the correct table range",
          "[jit_rsqrt_estimate]") {
    using namespace Dynarmic::FP;
    const auto check = []<typename T>(T input, T expected, u32 raised = 0, u32 fpcr = 0) {
        CAPTURE(input, fpcr);
        FPSR status{0x10};
        CHECK(FPRSqrtEstimate(input, FPCR{fpcr}, status) == expected);
        CHECK(status.Value() == (0x10U | raised));
    };

    // Exercise both exponent parities at 1.0 and 2.0, then the normal range limits.
    check(u16{0x3c00}, u16{0x3bfc});
    check(u16{0x4000}, u16{0x39a4});
    check(u16{0x0400}, u16{0x57fc});
    check(u16{0x7bff}, u16{0x1c00});
    check(0x3f800000U, 0x3f7f8000U);
    check(0x40000000U, 0x3f348000U);
    check(0x00800000U, 0x5eff8000U);
    check(0x7f7fffffU, 0x1f800000U);
    check(u64{0x3ff0000000000000}, u64{0x3feff00000000000});
    check(u64{0x4000000000000000}, u64{0x3fe6900000000000});
    check(u64{0x0010000000000000}, u64{0x5fdff00000000000});
    check(u64{0x7fefffffffffffff}, u64{0x1ff0000000000000});

    check(0xbf800000U, 0x7fc00000U, 1);
    check(0x80000000U, 0xff800000U, 2);
    check(0x7f800000U, 0U);
    check(0x7f800001U, 0x7fc00001U, 1);
    check(0x7fc01234U, 0x7fc00000U, 0, 1U << 25);
}
