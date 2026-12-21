// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <limits>

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "core/core_timing.h"

namespace {

/// Restores the clock settings the conversion reads.
struct ClockGuard {
    const Settings::CpuClock clock = Settings::values.cpu_clock.GetValue();
    const bool sync_core_speed = Settings::values.sync_core_speed.GetValue();
    const u16 speed_limit = Settings::values.speed_limit.GetValue();

    ~ClockGuard() {
        Settings::values.cpu_clock.SetValue(clock);
        Settings::values.sync_core_speed.SetValue(sync_core_speed);
        Settings::values.speed_limit.SetValue(speed_limit);
    }
};

} // Anonymous namespace

TEST_CASE("Guest nanoseconds are host nanoseconds at the base clock", "[core][timing]") {
    ClockGuard guard;
    Settings::values.cpu_clock.SetValue(Settings::CpuClock::Normal);
    Settings::values.sync_core_speed.SetValue(false);

    CHECK(Core::Timing::GuestNsToHostNs(1'000'000) == 1'000'000);
    CHECK(Core::Timing::GuestNsToHostNs(2) == 2);
}

TEST_CASE("A negative or zero guest timeout passes through", "[core][timing]") {
    ClockGuard guard;
    Settings::values.cpu_clock.SetValue(Settings::CpuClock::Boost);

    CHECK(Core::Timing::GuestNsToHostNs(0) == 0);
    CHECK(Core::Timing::GuestNsToHostNs(-1) == -1);
}

TEST_CASE("Boost shrinks a guest timeout by the counter scale", "[core][timing]") {
    ClockGuard guard;
    Settings::values.cpu_clock.SetValue(Settings::CpuClock::Boost);
    Settings::values.sync_core_speed.SetValue(false);

    // The guest counter runs 1734/1020 faster than host time, so the same number of guest
    // nanoseconds is that much less host time. Without this, a guest that sleeps to a deadline
    // taken from its own counter slept 1.7x too long and ran at half rate.
    CHECK(Core::Timing::GuestNsToHostNs(1734) == 1020);
    CHECK(Core::Timing::GuestNsToHostNs(1'000'000) == 1'000'000 * 1020 / 1734);
}

TEST_CASE("Overclock uses its own counter scale", "[core][timing]") {
    ClockGuard guard;
    Settings::values.cpu_clock.SetValue(Settings::CpuClock::Overclock);
    Settings::values.sync_core_speed.SetValue(false);

    CHECK(Core::Timing::GuestNsToHostNs(2040) == 1020);
}

TEST_CASE("Core speed sync scales the timeout by the speed limit", "[core][timing]") {
    ClockGuard guard;
    Settings::values.cpu_clock.SetValue(Settings::CpuClock::Normal);
    Settings::values.sync_core_speed.SetValue(true);
    Settings::values.speed_limit.SetValue(50);

    // Half speed means the guest counter advances twice as fast, so its nanoseconds are half the
    // host's.
    CHECK(Core::Timing::GuestNsToHostNs(1'000'000) == 500'000);

    Settings::values.speed_limit.SetValue(100);
    CHECK(Core::Timing::GuestNsToHostNs(1'000'000) == 1'000'000);
}

TEST_CASE("A zero speed limit is skipped, as GetClockTicks skips it", "[core][timing]") {
    // The setting's range starts at 0 and cannot scale; skipping keeps the counter and the
    // timeouts in the same base instead of collapsing every wait to nothing.
    ClockGuard guard;
    Settings::values.cpu_clock.SetValue(Settings::CpuClock::Normal);
    Settings::values.sync_core_speed.SetValue(true);
    Settings::values.speed_limit.SetValue(0);

    CHECK(Core::Timing::GuestNsToHostNs(1'000'000) == 1'000'000);
}

TEST_CASE("A guest timeout near the s64 ceiling does not overflow", "[core][timing]") {
    ClockGuard guard;
    Settings::values.cpu_clock.SetValue(Settings::CpuClock::Boost);
    Settings::values.sync_core_speed.SetValue(false);

    const s64 huge = (std::numeric_limits<s64>::max)();
    const s64 converted = Core::Timing::GuestNsToHostNs(huge);
    CHECK(converted > 0);
    CHECK(converted < huge);
}