// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <catch2/catch_test_macros.hpp>

#include "dynarmic/backend/block_range_information.h"
#include "dynarmic/tests/A64/testenv.h"
#include "dynarmic/tests/native/testenv.h"
#include "dynarmic/interface/A64/a64.h"

using namespace Dynarmic;

TEST_CASE("ensure fast dispatch entry is cleared even when a block does not have any patching requirements", "[a64]") {
    A64TestEnv env;
    A64::UserConfig conf{};
    conf.callbacks = &env;
    A64::Jit jit{conf};

    REQUIRE(conf.HasOptimization(OptimizationFlag::FastDispatch));

    env.code_mem_start_address = 100;
    env.code_mem.clear();
    env.code_mem.emplace_back(0xd2800d80);  // MOV X0, 108
    env.code_mem.emplace_back(0xd61f0000);  // BR X0
    env.code_mem.emplace_back(0xd2800540);  // MOV X0, 42
    env.code_mem.emplace_back(0x14000000);  // B .

    jit.SetPC(100);
    env.ticks_left = 4;
    CheckedRun([&]() { jit.Run(); });
    REQUIRE(jit.GetRegister(0) == 42);

    jit.SetPC(100);
    env.ticks_left = 4;
    CheckedRun([&]() { jit.Run(); });
    REQUIRE(jit.GetRegister(0) == 42);

    jit.InvalidateCacheRange(108, 4);

    jit.SetPC(100);
    env.ticks_left = 4;
    CheckedRun([&]() { jit.Run(); });
    REQUIRE(jit.GetRegister(0) == 42);

    env.code_mem[2] = 0xd28008a0;  // MOV X0, 69

    jit.SetPC(100);
    env.ticks_left = 4;
    CheckedRun([&]() { jit.Run(); });
    REQUIRE(jit.GetRegister(0) == 42);

    jit.InvalidateCacheRange(108, 4);

    jit.SetPC(100);
    env.ticks_left = 4;
    CheckedRun([&]() { jit.Run(); });
    REQUIRE(jit.GetRegister(0) == 69);

    jit.SetPC(100);
    env.ticks_left = 4;
    CheckedRun([&]() { jit.Run(); });
    REQUIRE(jit.GetRegister(0) == 69);
}

TEST_CASE("ensure fast dispatch entry is cleared even when a block does not have any patching requirements 2", "[a64]") {
    A64TestEnv env;
    A64::UserConfig conf{};
    conf.callbacks = &env;
    A64::Jit jit{conf};

    REQUIRE(conf.HasOptimization(OptimizationFlag::FastDispatch));

    env.code_mem.emplace_back(0xd2800100);  // MOV X0, 8
    env.code_mem.emplace_back(0xd61f0000);  // BR X0
    env.code_mem.emplace_back(0xd2800540);  // MOV X0, 42
    env.code_mem.emplace_back(0x14000000);  // B .

    jit.SetPC(0);
    env.ticks_left = 4;
    CheckedRun([&]() { jit.Run(); });
    REQUIRE(jit.GetRegister(0) == 42);

    jit.SetPC(0);
    env.ticks_left = 4;
    CheckedRun([&]() { jit.Run(); });
    REQUIRE(jit.GetRegister(0) == 42);

    jit.InvalidateCacheRange(8, 4);

    jit.SetPC(0);
    env.ticks_left = 4;
    CheckedRun([&]() { jit.Run(); });
    REQUIRE(jit.GetRegister(0) == 42);

    env.code_mem[2] = 0xd28008a0;  // MOV X0, 69

    jit.SetPC(0);
    env.ticks_left = 4;
    CheckedRun([&]() { jit.Run(); });
    REQUIRE(jit.GetRegister(0) == 42);

    jit.InvalidateCacheRange(8, 4);

    jit.SetPC(0);
    env.ticks_left = 4;
    CheckedRun([&]() { jit.Run(); });
    REQUIRE(jit.GetRegister(0) == 69);

    jit.SetPC(0);
    env.ticks_left = 4;
    CheckedRun([&]() { jit.Run(); });
    REQUIRE(jit.GetRegister(0) == 69);
}

TEST_CASE("BlockRangeInformation page bucketing and cross-page cleanup", "[a64]") {
    using Interval = boost::icl::discrete_interval<u64>;
    using IntervalSet = boost::icl::interval_set<u64>;

    Backend::BlockRangeInformation<u64> info;
    const IR::LocationDescriptor loc_a{0x1000};
    const IR::LocationDescriptor loc_b{0x1ff8};
    const IR::LocationDescriptor loc_c{0x2100};
    const IR::LocationDescriptor loc_d{0x10000};

    info.AddRange(Interval::closed(0x1000, 0x103f), loc_a);
    info.AddRange(Interval::closed(0x1ff8, 0x2017), loc_b);  // spans pages 1 and 2
    info.AddRange(Interval::closed(0x2100, 0x211f), loc_c);
    info.AddRange(Interval::closed(0x10000, 0x1001f), loc_d);

    // Miss on an untouched page returns empty.
    IntervalSet miss;
    miss.add(Interval::closed(0x5000, 0x503f));
    REQUIRE(info.InvalidateRanges(miss).empty());

    // Invalidating only page 1 of cross-page block loc_b must also clean page 2,
    // so re-adding loc_b wholly on page 1 won't be spuriously invalidated by page 2.
    IntervalSet hit_cross;
    hit_cross.add(Interval::closed(0x1fc0, 0x1fff));
    const auto erased_cross = info.InvalidateRanges(hit_cross);
    REQUIRE(erased_cross.size() == 1);
    REQUIRE(erased_cross.contains(loc_b));

    info.AddRange(Interval::closed(0x1ff8, 0x1fff), loc_b);
    IntervalSet page2_old_tail;
    page2_old_tail.add(Interval::closed(0x2000, 0x203f));
    REQUIRE(info.InvalidateRanges(page2_old_tail).empty());

    // Huge invalidation range covering more pages than resident buckets.
    IntervalSet huge;
    huge.add(Interval::closed(0x2000, 0x100000));
    const auto erased_huge = info.InvalidateRanges(huge);
    REQUIRE(erased_huge.size() == 2);
    REQUIRE(erased_huge.contains(loc_c));
    REQUIRE(erased_huge.contains(loc_d));
    REQUIRE_FALSE(erased_huge.contains(loc_a));
    REQUIRE_FALSE(erased_huge.contains(loc_b));
}

TEST_CASE("BlockRangeInformation oversized ranges and batched cross-page cleanup", "[a64]") {
    using Interval = boost::icl::discrete_interval<u64>;
    using IntervalSet = boost::icl::interval_set<u64>;

    // Oversized range crossing the 56-bit canonical PC boundary must use the bounded fallback
    // rather than expanding across quadrillions of pages.
    {
        Backend::BlockRangeInformation<u64> info;
        const IR::LocationDescriptor loc_boundary{0x007ffffffffffffcULL};
        info.AddRange(Interval::closed(0x007ffffffffffffcULL, 0xff7fffffffffffffULL), loc_boundary);

        IntervalSet miss;
        miss.add(Interval::closed(0x1000, 0x103f));
        REQUIRE(info.InvalidateRanges(miss).empty());

        IntervalSet single_hit;
        single_hit.add(Interval::closed(0x007ffffffffffff0ULL, 0x007fffffffffffffULL));
        const auto erased = info.InvalidateRanges(single_hit);
        REQUIRE(erased.size() == 1);
        REQUIRE(erased.contains(loc_boundary));
        REQUIRE(info.InvalidateRanges(single_hit).empty());

        // Also test multi-interval invalidation against large_ranges.
        info.AddRange(Interval::closed(0x007ffffffffffffcULL, 0xff7fffffffffffffULL), loc_boundary);
        IntervalSet multi_hit;
        multi_hit.add(Interval::closed(0x1000, 0x103f));
        multi_hit.add(Interval::closed(0x8000000000000000ULL, 0x800000000000003fULL));
        const auto erased_multi = info.InvalidateRanges(multi_hit);
        REQUIRE(erased_multi.size() == 1);
        REQUIRE(erased_multi.contains(loc_boundary));
    }

    // Many overlapping blocks spanning pages 1 and 2 must be cleaned from page 2 in one batch
    // while leaving unrelated page-2 blocks untouched.
    {
        Backend::BlockRangeInformation<u64> info;
        constexpr u64 count = 1024;
        for (u64 i = 0; i < count; ++i) {
            const u64 start = 0x1000 + i * 4;
            info.AddRange(Interval::closed(start, 0x2003), IR::LocationDescriptor{start});
        }
        const IR::LocationDescriptor loc_page2_only{0x2040};
        info.AddRange(Interval::closed(0x2040, 0x205f), loc_page2_only);

        IntervalSet page1_tail;
        page1_tail.add(Interval::closed(0x1fc0, 0x1fff));
        const auto erased = info.InvalidateRanges(page1_tail);
        REQUIRE(erased.size() == count);
        REQUIRE_FALSE(erased.contains(loc_page2_only));

        // Page 2 copies of the removed cross-page ranges must be gone, while loc_page2_only stays.
        IntervalSet page2_head;
        page2_head.add(Interval::closed(0x2000, 0x203f));
        REQUIRE(info.InvalidateRanges(page2_head).empty());

        IntervalSet page2_other;
        page2_other.add(Interval::closed(0x2040, 0x205f));
        const auto erased_other = info.InvalidateRanges(page2_other);
        REQUIRE(erased_other.size() == 1);
        REQUIRE(erased_other.contains(loc_page2_only));
    }
}
