// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "dynarmic/frontend/A64/static_plan.h"

namespace {

using Dynarmic::A64::PlanStaticBlocks;
using Plan = std::vector<std::uint32_t>;
constexpr std::uint32_t Ret = 0xd65f03c0;
constexpr std::uint32_t Nop = 0xd503201f;

TEST_CASE("Static A64 discovery follows calls, loops and both conditional arms", "[static_plan]") {
    constexpr std::array<std::uint32_t, 15> text{
        0x14000004, 0x94000001, Ret,        0,          0x52800020,
        0x94000005, 0x54000060, 0x17fffffd, 0x94000001, Ret,
        0xb4000060, 0xd63f0060, Ret,        0x3607ffa0, 0xd61f0020,
    };
    const Plan expected{0, 4, 10, 6, 13, 11, 9, 7, 14, 12};
    CHECK(PlanStaticBlocks(text, 32) == expected);
    CHECK(PlanStaticBlocks(text, 4) == Plan{0, 4, 10, 6});
    Plan relocated(127, 0x14000000);
    relocated.insert(relocated.end(), text.begin(), text.end());
    CHECK(PlanStaticBlocks(std::span{relocated}.last(text.size()), 32) == expected);
}

TEST_CASE("Static A64 targets are signed word indices within one text span", "[static_plan]") {
    for (auto branch : {0x54000041U, 0x35000042U, 0xb5000042U, 0x37000042U, 0xb7f80042U}) {
        const std::array text{branch, Ret, Ret};
        CHECK(PlanStaticBlocks(text, 10) == Plan{0, 2, 1});
    }
    for (auto branch : {0x54800001U, 0xb5800002U, 0x37040002U, 0x96000000U, 0x95ffffffU}) {
        const std::array text{branch, Ret, Ret};
        CHECK(PlanStaticBlocks(text, 10) == Plan{0, 1});
    }
    for (auto branch : {0x14000000U, 0x14000003U, 0x17ffffffU, 0x5400006eU, 0x5400006fU}) {
        const std::array text{branch, Ret, Ret};
        CHECK(PlanStaticBlocks(text, 10) == Plan{0});
    }
    for (auto branch : {0x97ffffffU, 0x54ffffe1U, 0xb5ffffe2U, 0xb7ffffe2U}) {
        const std::array text{0x14000002U, Ret, branch, Ret};
        CHECK(PlanStaticBlocks(text, 10) == Plan{0, 2, 1, 3});
    }
}

TEST_CASE("Static A64 discovery stops at dynamic exits, traps and incomplete blocks",
          "[static_plan]") {
    for (auto stop : {Ret, 0xd65f0bffU, 0xd61f0100U, 0xd4000001U, 0xd51b4400U, 0xd71f0865U}) {
        const std::array text{Nop, stop, 0x94000001U, Ret};
        CHECK(PlanStaticBlocks(text, 10) == Plan{0});
    }
    for (auto call : {0xd63f0060U, 0xd73f0865U, 0xd63f0c7fU, 0xd5033fdfU}) {
        const std::array text{Nop, call, Ret};
        CHECK(PlanStaticBlocks(text, 10) == Plan{0, 2});
    }
    for (auto invalid :
         {0U, 0xffffU, 0xffffffffU, 0xd4200000U, 0xd4400000U, 0x54000010U, 0xd63f0865U}) {
        const std::array text{Nop, invalid, 0x94000001U, Ret};
        CHECK(PlanStaticBlocks(text, 10).empty());
    }
    CHECK(PlanStaticBlocks({}, 10).empty());
    CHECK(PlanStaticBlocks(std::array{Ret}, 0).empty());
    CHECK(PlanStaticBlocks(std::array{Nop}, 1).empty());
    Plan long_block(4096, Nop);
    long_block.back() = Ret;
    CHECK(PlanStaticBlocks(long_block, 32).empty());
    Plan dense(4096, 0x94000001);
    CHECK(PlanStaticBlocks(dense, 3) == Plan{0, 1, 2});
}

TEST_CASE("Static A64 discovery finds distant frame entries after exhausting entry flow",
          "[static_plan]") {
    Plan text(32768);
    text[0] = 0x14000010;
    text[16] = Ret;
    text[1] = 0x94000001;
    text[2] = Ret;
    text[20] = 0xa9bf7bfd;
    text[21] = Ret;
    text[100] = 0xa9bf7bfd;
    text[101] = 0x910003fd;
    text[102] = Ret;
    text[30723] = 0xd10083ff;
    text[30724] = 0xa9017bfd;
    text[30725] = 0x94000003;
    text[30726] = Ret;
    text[30728] = Ret;
    text.back() = 0xa9bf7bfd;
    CHECK(PlanStaticBlocks(text, 2) == Plan{0, 16});
    CHECK(PlanStaticBlocks(text, 3) == Plan{0, 16, 30723});
    CHECK(PlanStaticBlocks(text, std::numeric_limits<std::size_t>::max()) ==
          Plan{0, 16, 30723, 30728, 30726, 100});

    constexpr std::array<std::uint32_t, 7> signed_frame{
        Ret, 0xd503245f, 0xd503233f, 0xa9bf7bfd, 0x910003fd, 0xa8c17bfd, 0xd65f0bff,
    };
    CHECK(PlanStaticBlocks(signed_frame, 16) == Plan{0, 1});
}

} // namespace
