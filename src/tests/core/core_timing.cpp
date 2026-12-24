// SPDX-FileCopyrightText: 2016 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <bitset>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>

#include "core/core.h"
#include "core/core_timing.h"

namespace {
// Numbers are chosen randomly to make sure the correct one is given.
constexpr std::array<u64, 5> calls_order{{2, 0, 1, 4, 3}};
std::array<s64, 5> delays{};
std::bitset<5> callbacks_ran_flags;
u64 expected_callback = 0;

template <unsigned int IDX>
std::optional<std::chrono::nanoseconds> HostCallbackTemplate(s64 time,
                                                             std::chrono::nanoseconds ns_late) {
    static_assert(IDX < callbacks_ran_flags.size(), "IDX out of range");
    callbacks_ran_flags.set(IDX);
    delays[IDX] = ns_late.count();
    ++expected_callback;
    return std::nullopt;
}

struct ScopeInit final {
    ScopeInit() {
        callbacks_ran_flags.reset();
        delays.fill(0);
        expected_callback = 0;
        core_timing.SetMulticore(true);
        core_timing.Initialize([]() {});
    }

    Core::Timing::CoreTiming core_timing;
};

u64 TestTimerSpeed(Core::Timing::CoreTiming& core_timing) {
    const u64 start = core_timing.GetGlobalTimeNs().count();
    volatile u64 placebo = 0;
    for (std::size_t i = 0; i < 1000; i++) {
        placebo = placebo + core_timing.GetGlobalTimeNs().count();
    }
    const u64 end = core_timing.GetGlobalTimeNs().count();
    return end - start;
}

} // Anonymous namespace

TEST_CASE("CoreTiming discards expired event types before dispatching live events",
          "[core][core_timing]") {
    using namespace std::chrono_literals;
    Core::Timing::CoreTiming timing;
    const auto callback = [](s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
        FAIL("An expired event must not run");
        return std::nullopt;
    };
    {
        const auto expired = Core::Timing::CreateEvent("expired", callback);
        timing.ScheduleEvent(0ns, expired);
        timing.ScheduleLoopingEvent(0ns, 1ms, expired);
    }

    int calls = 0;
    const auto live = Core::Timing::CreateEvent(
        "live", [&](s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
            ++calls;
            return std::nullopt;
        });
    timing.ScheduleEvent(0ns, live);

    CHECK_FALSE(timing.Advance().has_value());
    CHECK(calls == 1);
}

TEST_CASE("CoreTiming RescheduleEvent removes every duplicate of the event type",
          "[core][core_timing]") {
    using namespace std::chrono_literals;
    Core::Timing::CoreTiming timing;
    int calls = 0;
    const auto event = Core::Timing::CreateEvent(
        "duplicated", [&](s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
            ++calls;
            return std::nullopt;
        });
    for (int i = 0; i < 8; ++i) {
        timing.ScheduleEvent(0ns, event);
    }

    timing.RescheduleEvent(0ns, event);

    CHECK_FALSE(timing.Advance().has_value());
    CHECK(calls == 1);
}

TEST_CASE("CoreTiming one-shot rearm preserves external wakes and deadline order",
          "[core][core_timing][one_shot_rearm]") {
    using namespace std::chrono_literals;
    using namespace Core::Timing;
    using Clock = std::chrono::steady_clock;

    const bool reschedule = GENERATE(false, true);
    CAPTURE(reschedule);
    Common::Event armed, queued, done;
    int calls = 0;
    int earlier_calls = 0;
    bool self_wake = false;
    bool external_wake = false;
    bool earlier_first = false;
    std::shared_ptr<EventType> repeat;
    CoreTiming timing;
    timing.SetMulticore(true);
    timing.Initialize([] {});

    const auto earlier = CreateEvent(
        "earlier", [&](s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
            ++earlier_calls;
            earlier_first = calls == 1;
            return std::nullopt;
        });
    repeat = CreateEvent(
        "repeat", [&](s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
            if (++calls >= 3) {
                done.Set();
                return std::nullopt;
            }
            // Discard the initial or competing signal while the host timer owns dispatch.
            timing.event.Reset();
            if (reschedule) {
                timing.RescheduleEvent(1ms, repeat);
            } else {
                timing.ScheduleEvent(1ms, repeat);
            }
            self_wake |= timing.event.IsSet();
            if (calls == 1) {
                armed.Set();
                external_wake = queued.WaitUntil(Clock::now() + 5s) && timing.event.IsSet();
            }
            return std::nullopt;
        });

    timing.ScheduleEvent(0ns, repeat);
    timing.Pause(false);
    const bool ready = armed.WaitUntil(Clock::now() + 5s);
    // Absolute zero stays earlier than the rearm even if this test thread is descheduled.
    timing.ScheduleEvent(0ns, earlier, true);
    queued.Set();
    const bool finished = done.WaitUntil(Clock::now() + 5s);
    timing.Reset();

    REQUIRE(ready);
    REQUIRE(finished);
    CHECK(calls == 3);
    CHECK(earlier_calls == 1);
    CHECK(earlier_first);
    CHECK(external_wake);
    CHECK_FALSE(self_wake);
}

TEST_CASE("CoreTiming[BasicOrder]", "[core]") {
    ScopeInit guard;
    auto& core_timing = guard.core_timing;
    std::vector<std::shared_ptr<Core::Timing::EventType>> events{
        Core::Timing::CreateEvent("callbackA", HostCallbackTemplate<0>),
        Core::Timing::CreateEvent("callbackB", HostCallbackTemplate<1>),
        Core::Timing::CreateEvent("callbackC", HostCallbackTemplate<2>),
        Core::Timing::CreateEvent("callbackD", HostCallbackTemplate<3>),
        Core::Timing::CreateEvent("callbackE", HostCallbackTemplate<4>),
    };

    expected_callback = 0;
    callbacks_ran_flags.reset();

    core_timing.SyncPause(true);

    const u64 one_micro = 1000U;
    for (std::size_t i = 0; i < events.size(); i++) {
        const u64 order = calls_order[i];
        const auto future_ns = std::chrono::nanoseconds{static_cast<s64>(i * one_micro + 100)};

        core_timing.ScheduleEvent(future_ns, events[order]);
    }
    /// test pause
    REQUIRE(callbacks_ran_flags.none());

    core_timing.Pause(false); // No need to sync

    while (core_timing.HasPendingEvents())
        ;

    REQUIRE(callbacks_ran_flags.all());

    for (std::size_t i = 0; i < delays.size(); i++) {
        const double delay = static_cast<double>(delays[i]);
        const double micro = delay / 1000.0f;
        const double mili = micro / 1000.0f;
        printf("HostTimer Pausing Delay[%zu]: %.3f %.6f\n", i, micro, mili);
    }
}

TEST_CASE("CoreTiming[BasicOrderNoPausing]", "[core]") {
    ScopeInit guard;
    auto& core_timing = guard.core_timing;
    std::vector<std::shared_ptr<Core::Timing::EventType>> events{
        Core::Timing::CreateEvent("callbackA", HostCallbackTemplate<0>),
        Core::Timing::CreateEvent("callbackB", HostCallbackTemplate<1>),
        Core::Timing::CreateEvent("callbackC", HostCallbackTemplate<2>),
        Core::Timing::CreateEvent("callbackD", HostCallbackTemplate<3>),
        Core::Timing::CreateEvent("callbackE", HostCallbackTemplate<4>),
    };

    core_timing.SyncPause(true);
    core_timing.SyncPause(false);

    expected_callback = 0;
    callbacks_ran_flags.reset();

    const u64 start = core_timing.GetGlobalTimeNs().count();
    const u64 one_micro = 1000U;

    for (std::size_t i = 0; i < events.size(); i++) {
        const u64 order = calls_order[i];
        const auto future_ns = std::chrono::nanoseconds{static_cast<s64>(i * one_micro + 100)};
        core_timing.ScheduleEvent(future_ns, events[order]);
    }

    const u64 end = core_timing.GetGlobalTimeNs().count();
    const double scheduling_time = static_cast<double>(end - start);
    const double timer_time = static_cast<double>(TestTimerSpeed(core_timing));

    while (core_timing.HasPendingEvents())
        ;

    REQUIRE(callbacks_ran_flags.all());

    for (std::size_t i = 0; i < delays.size(); i++) {
        const double delay = static_cast<double>(delays[i]);
        const double micro = delay / 1000.0f;
        const double mili = micro / 1000.0f;
        printf("HostTimer No Pausing Delay[%zu]: %.3f %.6f\n", i, micro, mili);
    }

    const double micro = scheduling_time / 1000.0f;
    const double mili = micro / 1000.0f;
    printf("HostTimer No Pausing Scheduling Time: %.3f %.6f\n", micro, mili);
    printf("HostTimer No Pausing Timer Time: %.3f %.6f\n", timer_time / 1000.f,
           timer_time / 1000000.f);
}
