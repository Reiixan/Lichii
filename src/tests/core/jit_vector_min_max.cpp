// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef _M_ARM64EC

#include <cstddef>
#include <cstdint>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

namespace {

using namespace Dynarmic;

using Vector = A64::Vector;

constexpr u32 Svc0 = 0xD4000001;

class MinMaxEnv final : public A64::UserCallbacks {
public:
    u64 code_start = 0;
    u32 instruction = 0;
    A64::Jit* jit = nullptr;

    std::optional<std::uint32_t> MemoryReadCode(u64 vaddr) override {
        return vaddr == code_start ? instruction : Svc0;
    }
    u64 MemoryRead(u64, size_t) override { return 0; }
    A64::Vector MemoryRead128(u64) override { return {}; }
    void MemoryWrite(u64, u64, size_t) override {}
    void MemoryWrite128(u64, A64::Vector) override {}
    void CallSVC(std::uint32_t) override { jit->HaltExecution(); }
    void ExceptionRaised(u64, A64::Exception) override {}
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return 0; }
    u64 GetCNTPCT() override { return 0; }
};

} // Anonymous namespace

TEST_CASE("Vector min and max preserve zero signs and NaN priority",
          "[jit_codegen_options][vector_minmax]") {
    MinMaxEnv env;
    ExclusiveMonitor monitor{1};
    A64::UserConfig cfg{};
    cfg.callbacks = &env;
    cfg.global_monitor = &monitor;
    cfg.enable_cycle_counting = false;
    A64::Jit jit{cfg};
    env.jit = &jit;

    // FMAX and FMIN Vd, V1, V2 in 2S, 4S and 2D forms.
    for (const u32 shape : {0U, 0x40000000U, 0x40400000U}) {
        const bool wide = shape == 0x40400000U;
        const u64 sign = wide ? 1ULL << 63 : 1ULL << 31;
        const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
        const u64 default_nan = wide ? 0x7ff8000000000000ULL : 0x7fc00000ULL;
        const u64 quiet = wide ? 1ULL << 51 : 1ULL << 22;
        const u64 snan = sign | (default_nan ^ quiet) | 0x23;
        const u64 qnan = default_nan | 0x45;
        const auto lanes = [=](u64 a, u64 b) -> Vector {
            if (wide) {
                return {a, b};
            }
            return {a | (b << 32), shape == 0 ? 0 : b | (a << 32)};
        };
        for (const bool is_max : {false, true}) {
            for (const u32 dest : {0U, 1U, 2U}) {
                env.code_start += 0x100;
                env.instruction = (is_max ? 0x0e20f400U : 0x0ea0f400U) | shape | 0x20020U | dest;
                for (u32 mode = 0; mode < 16; ++mode) {
                    CAPTURE(shape, is_max, dest, mode);
                    const bool flush = (mode & 4) != 0;
                    const bool dn = (mode & 8) != 0;
                    const auto check = [&](Vector a, Vector b, Vector expected, bool signaling) {
                        jit.SetPC(env.code_start);
                        jit.SetFpcr(mode << 22);
                        jit.SetFpsr(0x10);
                        jit.SetVector(0, Vector{~u64{0}, ~u64{0}});
                        jit.SetVector(1, a);
                        jit.SetVector(2, b);
                        jit.Run();
                        CHECK(jit.GetVector(dest) == expected);
                        CHECK((jit.GetFpsr() & 0x10) != 0);
                        if (signaling) {
                            CHECK((jit.GetFpsr() & 1) != 0);
                        }
                        if (dest != 1) {
                            CHECK(jit.GetVector(1) == a);
                        }
                        if (dest != 2) {
                            CHECK(jit.GetVector(2) == b);
                        }
                    };
                    const u64 zero = is_max ? 0 : sign;
                    check(lanes(0, sign), lanes(sign, 0), lanes(zero, zero), false);
                    const u64 tiny = flush ? 0 : 1;
                    check(lanes(1, sign | 1), lanes(0, sign),
                          is_max ? lanes(tiny, sign) : lanes(0, sign | tiny), false);
                    const u64 payload = dn ? default_nan : snan | quiet;
                    check(lanes(qnan, snan), lanes(snan, qnan), lanes(payload, payload), true);
                    check(lanes(one, snan), lanes(sign | one, one),
                          lanes(is_max ? one : sign | one, payload), true);
                    check(lanes(qnan, one), lanes(one, qnan),
                          lanes(dn ? default_nan : qnan, dn ? default_nan : qnan), false);
                }
            }
        }
    }
}

#endif
