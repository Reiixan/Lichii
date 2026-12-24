// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/buffer_cache/command_arena.h"

namespace {
struct Small {
    u8 value;
};
struct Wide {
    u64 a;
    u32 b;
};
} // Anonymous namespace

TEST_CASE("Command arena plays mixed records in order", "[buffer_arena]") {
    VideoCommon::CommandArena arena;
    for (int round = 0; round < 2; ++round) {
        for (u32 i = 0; i < 10000; ++i) {
            switch (i % 3) {
            case 0:
                arena.Push(0, Small{static_cast<u8>(i)});
                break;
            case 1:
                arena.Push(1, Wide{i * 3ULL, i});
                break;
            default: {
                const std::vector<u32> words(i % 7, i);
                arena.Push(2, Small{static_cast<u8>(i)}, std::span<const u32>{words});
                break;
            }
            }
        }
        REQUIRE(arena.Records() == 10000);
        REQUIRE(arena.Bytes() % 8 == 0);
        u32 i = 0;
        bool ok = true;
        arena.ForEach([&](u16 kind, const u8* record) {
            ok = ok && kind == i % 3;
            switch (kind) {
            case 0:
                ok = ok && VideoCommon::CommandArena::Body<Small>(record).value == u8(i);
                break;
            case 1: {
                const auto wide = VideoCommon::CommandArena::Body<Wide>(record);
                ok = ok && wide.a == i * 3ULL && wide.b == i;
                break;
            }
            default: {
                const auto words = VideoCommon::CommandArena::Array<Small, u32>(record);
                ok = ok && words.size() == i % 7;
                for (const u32 word : words) {
                    ok = ok && word == i;
                }
                break;
            }
            }
            ++i;
        });
        REQUIRE(ok);
        REQUIRE(i == 10000);
        const size_t bytes = arena.Bytes();
        VideoCommon::CommandArena played;
        played.Swap(arena);
        REQUIRE(arena.Empty());
        REQUIRE(played.Bytes() == bytes);
        played.Clear();
        REQUIRE(played.Empty());
        REQUIRE(played.Records() == 0);
    }
}

TEST_CASE("Arena clock frees a stamp only once its mapped tick is done", "[buffer_arena]") {
    VideoCommon::ArenaClock clock;
    u64 done_through = 0;
    const auto done = [&](u64 tick) { return tick <= done_through; };
    const u64 first = clock.Now();
    REQUIRE_FALSE(clock.IsFree(first, done));
    clock.Map(5);
    REQUIRE(clock.Now() == first + 1);
    REQUIRE_FALSE(clock.IsFree(first, done));
    done_through = 5;
    REQUIRE(clock.IsFree(first, done));
    REQUIRE_FALSE(clock.IsFree(clock.Now(), done));

    // A stamp far behind the window still answers with the tick it went in.
    for (u64 i = 0; i < VideoCommon::ArenaClock::Window * 3; ++i) {
        clock.Map(6 + i / 100);
    }
    done_through = 4;
    REQUIRE_FALSE(clock.IsFree(first, done));
    done_through = 5;
    REQUIRE(clock.IsFree(first, done));
    REQUIRE_FALSE(clock.IsFree(clock.Now() - 1, done));
    done_through = 1000;
    REQUIRE(clock.IsFree(clock.Now() - 1, done));
}

TEST_CASE("Arena clock frees old stamps when a tick takes more than the window",
          "[buffer_arena]") {
    // Tears of the Kingdom's shrine entrance: thousands of draws a submission made every staging
    // buffer look busy, and each upload created another.
    VideoCommon::ArenaClock clock;
    u64 done_through = 0;
    const auto done = [&](u64 tick) { return tick <= done_through; };
    const u64 old = clock.Now();
    clock.Map(10);
    const u64 previous = clock.Now();
    for (u64 i = 0; i < VideoCommon::ArenaClock::Window * 2; ++i) {
        clock.Map(11);
    }
    for (u64 i = 0; i < VideoCommon::ArenaClock::Window * 2; ++i) {
        clock.Map(12);
    }
    done_through = 10;
    REQUIRE(clock.IsFree(old, done));
    REQUIRE_FALSE(clock.IsFree(previous, done));
    REQUIRE(clock.TickAt(previous, clock.Now() - 1) == 11U);
    done_through = 11;
    REQUIRE(clock.IsFree(previous, done));
    REQUIRE_FALSE(clock.IsFree(clock.Now() - 1, done));
}

TEST_CASE("Arena clock never names an earlier tick past its edge window", "[buffer_arena]") {
    // A stamp whose tick has left the edge ring answers the window's oldest tick: later, never
    // earlier than its own.
    VideoCommon::ArenaClock clock;
    u64 tick = 1;
    for (; tick < 5000; ++tick) {
        clock.Map(tick);
    }
    const u64 old = clock.Now();
    clock.Map(tick);
    const u64 old_tick = tick;
    for (++tick; tick <= old_tick + VideoCommon::ArenaClock::EdgeWindow * 2; ++tick) {
        for (u32 i = 0; i < 4; ++i) {
            clock.Map(tick);
        }
    }
    const std::optional<u64> answer = clock.TickOf(old);
    REQUIRE(answer.has_value());
    REQUIRE(*answer >= old_tick);
    REQUIRE(*answer <= clock.TickOf(clock.Now() - 1).value());
}

TEST_CASE("Arena clock finds old stamps' ticks once the edges wrap", "[buffer_arena]") {
    // Eight stamps a tick: the edge ring has wrapped several times. Stamps 4096 to 32000 back
    // are past the stamp window; their ticks, up to 4000 edges back, are still searched.
    VideoCommon::ArenaClock clock;
    constexpr u64 Maps = 100000;
    for (u64 i = 1; i <= Maps; ++i) {
        clock.Map(i / 8 + 1);
    }
    const u64 last = clock.Now() - 1;
    REQUIRE(last == Maps);
    for (u64 back = VideoCommon::ArenaClock::Window; back <= 32000; back += 97) {
        const u64 stamp = last - back;
        INFO("stamp " << stamp);
        REQUIRE(clock.TickOf(stamp) == stamp / 8 + 1);
        REQUIRE(clock.TickAt(stamp, last) == stamp / 8 + 1);
    }
    REQUIRE(clock.OutOfOrderMaps() == 0);
}

namespace {
/// Every stamp mapped so far, by its last tick; checks each one against TickOf and against
/// TickAt with the current `mapped` and with the snapshots taken after its own map, as a cached
/// Mapped() (IsFreeFast) can be.
struct ClockCheck {
    explicit ClockCheck(VideoCommon::ArenaClock& clock_) : clock{clock_} {}

    VideoCommon::ArenaClock& clock;
    std::vector<u64> real = std::vector<u64>(1, 0);
    std::vector<size_t> mapped_at = std::vector<size_t>(1, 0);
    std::vector<u64> snapshots;
    bool ok = true;

    void Map(u64 stamp, u64 tick) {
        clock.Map(stamp, tick);
        if (real.size() <= stamp) {
            real.resize(stamp + 1, 0);
            mapped_at.resize(stamp + 1, 0);
        }
        real[stamp] = (std::max)(real[stamp], tick);
        mapped_at[stamp] = snapshots.size();
        snapshots.push_back(clock.Mapped());
    }
    void Check(u64 from, u64 to) {
        for (u64 stamp = from; stamp <= to && stamp < real.size(); ++stamp) {
            if (real[stamp] == 0) {
                continue;
            }
            const std::optional<u64> tick = clock.TickOf(stamp);
            ok = ok && (!tick || *tick >= real[stamp]);
            const size_t first = snapshots.size() > 70 ? snapshots.size() - 70 : 0;
            for (size_t k = (std::max)(first, mapped_at[stamp]); k < snapshots.size(); ++k) {
                if (stamp <= snapshots[k]) {
                    ok = ok && clock.TickAt(stamp, snapshots[k]) >= real[stamp];
                }
            }
        }
    }
};
} // Anonymous namespace

TEST_CASE("Arena clock never answers earlier after an out-of-order map", "[buffer_arena]") {
    // Batches are mapped in order by design. If they are not, a stamp mapped late must not
    // answer an earlier tick once its map is done, from the edges or the window's oldest slot.
    VideoCommon::ArenaClock clock;
    ClockCheck check{clock};
    for (u64 tick = 1; tick <= 6; ++tick) {
        for (u32 i = 0; i < 16; ++i) {
            check.Map(clock.Close(), tick);
        }
    }
    const u64 a = clock.Close();
    const u64 b = clock.Close();
    const u64 c = clock.Close();
    check.Map(c, 7);
    check.Map(a, 8);
    check.Map(b, 9);
    REQUIRE(clock.OutOfOrderMaps() == 2);
    // One tick longer than the window, then eight stamps a tick: a, b and c leave the window
    // while the oldest slot it keeps is still in tick 10.
    for (u64 i = 0; i < VideoCommon::ArenaClock::Window + 100; ++i) {
        check.Map(clock.Close(), 10);
        check.Check(a, c);
    }
    for (u64 i = 0; i < VideoCommon::ArenaClock::Window * 3; ++i) {
        check.Map(clock.Close(), 11 + i / 8);
        check.Check(a, c);
    }
    REQUIRE(check.ok);
    // Stamps mapped in order after it get exact answers again.
    const u64 last = clock.Now() - 1;
    const u64 later = last - VideoCommon::ArenaClock::Window * 2;
    REQUIRE(clock.TickOf(later) == 11 + (later - (c + VideoCommon::ArenaClock::Window + 101)) / 8);
    REQUIRE(clock.OutOfOrderMaps() == 2);
}

TEST_CASE("Arena clock stays late for stamps mapped a window late or again", "[buffer_arena]") {
    constexpr u64 W = VideoCommon::ArenaClock::Window;
    SECTION("a stamp a window late, with the cursor moved back") {
        VideoCommon::ArenaClock clock;
        ClockCheck check{clock};
        for (u64 stamp = 2; stamp <= W - 1; ++stamp) {
            check.Map(stamp, stamp);
        }
        check.Map(W + 1, W + 1);
        check.Map(1, 5000);
        check.Map(W, 5001);
        check.Check(1, W + 1);
        REQUIRE(check.ok);
        REQUIRE(clock.TickOf(1).value() >= 5000);
        REQUIRE(clock.OutOfOrderMaps() == 2);
    }
    SECTION("a stamp more than a window late, read with a cached snapshot") {
        VideoCommon::ArenaClock clock;
        const u64 top = 3 * W;
        const u64 late = top - W - 5;
        for (u64 stamp = 1; stamp < top; ++stamp) {
            if (stamp != late) {
                clock.Map(stamp, stamp);
            }
        }
        const u64 snapshot = clock.Mapped();
        clock.Map(top, top);
        clock.Map(late, top + 1);
        REQUIRE(clock.TickAt(late, snapshot) >= top + 1);
        REQUIRE(clock.TickOf(late).value() >= top + 1);
        REQUIRE(clock.OutOfOrderMaps() == 1);
    }
    SECTION("the highest stamp and an older one mapped again") {
        VideoCommon::ArenaClock clock;
        ClockCheck check{clock};
        for (u64 stamp = 1; stamp <= 2 * W; ++stamp) {
            check.Map(stamp, 1 + stamp / 8);
        }
        const u64 top = 2 * W;
        check.Map(top, 2000);
        check.Map(top - W - 3, 2001);
        for (u64 stamp = top + 1; stamp <= top + 2 * W; ++stamp) {
            check.Map(stamp, 2001 + (stamp - top) / 8);
            // The stamps mapped again after every map (an early answer can last one map: the
            // slots change under the older cursors too), every stamp between every 64th.
            check.Check(top - W - 3, top - W - 3);
            check.Check(top, top);
            if (stamp % 64 == 0) {
                check.Check(top - W - 3, top);
            }
        }
        check.Check(top - W - 3, top);
        REQUIRE(check.ok);
        REQUIRE(clock.OutOfOrderMaps() == 2);
    }
}

TEST_CASE("Arena clock never answers earlier around a skipped stamp", "[buffer_arena]") {
    // A stamp closed and not yet mapped reads as mapped once a later one is; its slot must not
    // answer for older stamps with the tick of the stamp a window before it.
    constexpr u64 W = VideoCommon::ArenaClock::Window;
    VideoCommon::ArenaClock clock;
    ClockCheck check{clock};
    const u64 hole = 2 * W + 7;
    for (u64 stamp = 1; stamp < hole; ++stamp) {
        check.Map(stamp, stamp);
    }
    for (u64 stamp = hole + 1; stamp <= hole + W; ++stamp) {
        check.Map(stamp, stamp);
        // The stamps before the hole after every map (an early answer can last one map: the
        // slots change under the older cursors too), every stamp mapped every 64th.
        check.Check(hole - 16, hole - 1);
        if (stamp % 64 == 0) {
            check.Check(hole - 16, stamp);
        }
    }
    check.Check(hole - 16, hole + W);
    REQUIRE(check.ok);
    REQUIRE(clock.TickOf(hole - 3).value() >= hole - 3);
    REQUIRE(clock.OutOfOrderMaps() == 0);
    check.Map(hole, hole + W + 1);
    check.Check(hole - 16, hole + W);
    REQUIRE(check.ok);
    REQUIRE(clock.OutOfOrderMaps() == 1);
}

TEST_CASE("Arena clock keeps a skipped stamp's tick past the window", "[buffer_arena]") {
    // Stamps 2 to 4 are skipped by the map of 5: they answer its tick or a later one, from their
    // slots and then, past the window, from the edges.
    constexpr u64 W = VideoCommon::ArenaClock::Window;
    VideoCommon::ArenaClock clock;
    clock.Map(1, 1);
    clock.Map(5, 2);
    bool ok = true;
    for (u64 stamp = 6; stamp <= 3 * W; ++stamp) {
        clock.Map(stamp, 2 + stamp / W);
        for (u64 skipped = 2; skipped <= 4; ++skipped) {
            ok = ok && clock.TickOf(skipped).value() >= 2 && clock.TickAt(skipped, stamp) >= 2;
        }
    }
    REQUIRE(ok);
    REQUIRE(clock.TickOf(1) == 1U);
    REQUIRE(clock.TickOf(2) == 2U);
    REQUIRE(clock.OutOfOrderMaps() == 0);
}

TEST_CASE("Arena clock never lowers a tick for a map with an earlier one", "[buffer_arena]") {
    // Ticks never decrease (the scheduler's CurrentTick); if one did, no stamp answers earlier.
    VideoCommon::ArenaClock clock;
    for (u64 stamp = 1; stamp <= 10; ++stamp) {
        clock.Map(stamp, 20);
    }
    clock.Map(5, 7);
    clock.Map(11, 20);
    clock.Map(12, 4);
    for (u64 stamp = 1; stamp <= 12; ++stamp) {
        REQUIRE(clock.TickOf(stamp).value() >= 20);
    }
}

TEST_CASE("Arena clock names the tick of a closed stamp once its player maps it",
          "[buffer_arena]") {
    // EDEN_NX2_RENDER_LIST_WORDS_E: an owed word noted with Now() waits for the tick its posted
    // copies were played in.
    VideoCommon::ArenaClock clock;
    const u64 noted = clock.Now();
    const u64 closed = clock.Close();
    REQUIRE(closed == noted);
    REQUIRE_FALSE(clock.TickOf(closed).has_value());
    clock.Map(closed, 7);
    REQUIRE(clock.TickOf(closed) == 7U);
    REQUIRE_FALSE(clock.TickOf(clock.Now()).has_value());
}

TEST_CASE("Arena clock stamps map from another thread", "[buffer_arena]") {
    VideoCommon::ArenaClock clock;
    constexpr u64 Maps = 100000;
    std::jthread mapper{[&] {
        for (u64 i = 1; i <= Maps; ++i) {
            clock.Map(i);
        }
    }};
    bool ok = true;
    while (clock.Now() <= Maps) {
        const u64 stamp = clock.Now() - 1;
        u64 seen = 0;
        ok = ok && clock.IsFree(stamp, [&](u64 tick) {
            seen = tick;
            return true;
        });
        ok = ok && seen >= stamp;
        ok = ok && !clock.IsFree(Maps + 1, [](u64) { return true; });
    }
    mapper.join();
    REQUIRE(ok);
}

TEST_CASE("Arena clock answers old stamps while the edges wrap", "[buffer_arena]") {
    // Eight stamps a tick, read from another thread: old stamps' answers come from a search of
    // a ring the mapping thread keeps overwriting. None may be earlier than the stamp's tick. A
    // search the mapper overtakes answers a later one, so exactness waits until it has stopped.
    using VideoCommon::ArenaClock;
    constexpr u64 Ring = ArenaClock::EdgeWindow * 8;
    constexpr std::array<u64, 3> Backs{ArenaClock::Window, ArenaClock::Window * 2, 12288};
    ArenaClock clock;
    const auto map_next = [&clock] { clock.Map(clock.Now() / 8 + 1); };
    // The ring is full before the first read, and the mapper goes on until the last one.
    while (clock.Now() <= Ring) {
        map_next();
    }
    std::atomic<bool> stop{};
    std::jthread mapper{[&] {
        while (!stop.load(std::memory_order_acquire)) {
            map_next();
        }
    }};
    bool ok = true;
    for (u64 reads = 0; reads < 100000 || clock.Now() <= Ring * 4; ++reads) {
        const u64 last = clock.Now() - 1;
        for (const u64 back : Backs) {
            const u64 stamp = last - back;
            const std::optional<u64> tick = clock.TickOf(stamp);
            ok = ok && tick && *tick >= stamp / 8 + 1;
        }
    }
    stop.store(true, std::memory_order_release);
    mapper.join();
    REQUIRE(ok);
    for (const u64 back : Backs) {
        const u64 stamp = clock.Now() - 1 - back;
        REQUIRE(clock.TickOf(stamp) == stamp / 8 + 1);
    }
}
