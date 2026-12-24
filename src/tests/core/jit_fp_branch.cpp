// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#if defined(ARCHITECTURE_x86_64) && !defined(_M_ARM64EC)

#include <catch2/catch_test_macros.hpp>

#include "jit_codegen_test_env.h"

namespace {

using namespace Dynarmic;
using namespace JitTest;

TEST_CASE("Floating-point branches preserve NZCV on both edges",
          "[jit_codegen_options][fp_branch]") {
    // Adjacent ARM conditions are inverses. Select the even condition, then invert for odd.
    const auto passes = [](u32 nzcv, u32 cond) {
        const bool n = nzcv & 8;
        const bool z = nzcv & 4;
        const bool c = nzcv & 2;
        const bool v = nzcv & 1;
        const bool tests[] = {z, c, n, v, c && !z, n == v, !z && (n == v)};
        return tests[cond / 2] != bool(cond & 1);
    };
    for (const bool reuse : {false, true}) {
        for (const bool omit_frame : {false, true}) {
            BlockEnv env;
            ExclusiveMonitor monitor{1};
            A64::UserConfig cfg{};
            cfg.callbacks = &env;
            cfg.global_monitor = &monitor;
            cfg.enable_cycle_counting = false;
            EnableCodegenOptions(cfg);
            cfg.reuse_host_flags = reuse;
            cfg.omit_block_frame = omit_frame;
            A64::Jit jit{cfg};
            env.jit = &jit;
            for (u32 wide : {0U, 1U}) {
                for (u32 signaling : {0U, 1U}) {
                    for (u32 cond = 0; cond < 14; ++cond) {
                        const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
                        const u64 sign = wide ? 1ULL << 63 : 1ULL << 31;
                        const u64 inf = wide ? 0x7ff0000000000000ULL : 0x7f800000ULL;
                        const u64 qnan = inf | (wide ? 1ULL << 51 : 1ULL << 22);
                        env.code_start += 0x100;
                        // FCMP(E) S0,S1 or D0,D1, B.cond +12, MOV W2,#0, SVC, MOV W2,#1, SVC.
                        env.code = {0x1e212000U | (wide << 22) | (signaling << 4),
                                    0x54000060U | cond,
                                    0x52800002U,
                                    Svc0,
                                    0x52800022U,
                                    Svc0};
                        struct Pair {
                            u64 a, b;
                            u32 flags;
                        };
                        const Pair inputs[] = {
                            {one, one, 6},      {0, sign, 6},         {one, 0, 2},
                            {0, one, 8},        {one | sign, one, 8}, {inf, one, 2},
                            {inf | sign, 0, 8}, {inf, inf, 6},        {one, qnan, 3},
                            {qnan, one, 3},     {inf | 1, one, 3},    {one, inf | 1, 3},
                            {qnan, inf | 1, 3}};
                        for (const auto [a, b, nzcv] : inputs) {
                            CAPTURE(reuse, omit_frame, wide, signaling, cond, a, b, nzcv);
                            jit.SetPC(env.code_start);
                            jit.SetPstate(0xf0000000);
                            jit.SetFpsr(0);
                            jit.SetRegister(2, 3);
                            jit.SetVector(0, Vector{a, ~u64{0}});
                            jit.SetVector(1, Vector{b, ~u64{0}});
                            jit.Run();
                            REQUIRE(jit.GetRegister(2) == u64(passes(nzcv, cond)));
                            REQUIRE((jit.GetPstate() >> 28) == nzcv);
                            REQUIRE(jit.GetVector(0)[0] == a);
                            REQUIRE(jit.GetVector(1)[0] == b);
                            const bool invalid =
                                (signaling && nzcv == 3) || a == (inf | 1) || b == (inf | 1);
                            CHECK((jit.GetFpsr() & 1) == u32(invalid));
                            CHECK(jit.GetVector(0)[1] == ~u64{0});
                            CHECK(jit.GetVector(1)[1] == ~u64{0});
                        }
                    }
                }
            }
        }
    }
}

} // namespace

#endif
