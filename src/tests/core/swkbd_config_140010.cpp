// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstddef>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/am/frontend/applet_software_keyboard_types.h"

using namespace Service::AM::Frontend;

namespace {
constexpr std::size_t Config800Size = sizeof(SwkbdConfigCommon) + sizeof(SwkbdConfigNew);
static_assert(Config800Size == 0x4C8);

static_assert(!SwkbdConfig140010UsesUtf8(Config800Size, false));
static_assert(SwkbdConfig140010UsesUtf8(Config800Size, true));
static_assert(SwkbdConfig140010UsesUtf8(0x530, false));
static_assert(!SwkbdConfig140010ExchangesUtf8(Config800Size));
static_assert(SwkbdConfig140010ExchangesUtf8(0x530));

// Between the two known sizes, and past the larger one.
constexpr std::array<std::size_t, 3> OtherSizes{0x4D0, 0x52F, 0x531};
} // Anonymous namespace

TEST_CASE("Swkbd 0x140010: a 0x4C8-byte config keeps the game's encoding", "[applets][swkbd]") {
    CHECK_FALSE(SwkbdConfig140010UsesUtf8(Config800Size, false));
    CHECK(SwkbdConfig140010UsesUtf8(Config800Size, true));
    // Its text-check request stays UTF-16.
    CHECK_FALSE(SwkbdConfig140010ExchangesUtf8(Config800Size));
}

TEST_CASE("Swkbd 0x140010: a 0x530-byte config forces use_utf8", "[applets][swkbd]") {
    CHECK(SwkbdConfig140010UsesUtf8(0x530, false));
    CHECK(SwkbdConfig140010UsesUtf8(0x530, true));
    // Its text-check request is UTF-8 too.
    CHECK(SwkbdConfig140010ExchangesUtf8(0x530));
}

TEST_CASE("Swkbd 0x140010: other sizes keep the game's encoding", "[applets][swkbd]") {
    for (const std::size_t size : OtherSizes) {
        CHECK_FALSE(SwkbdConfig140010UsesUtf8(size, false));
        CHECK(SwkbdConfig140010UsesUtf8(size, true));
        CHECK_FALSE(SwkbdConfig140010ExchangesUtf8(size));
    }
}
