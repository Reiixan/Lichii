// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

#include <boost/container/small_vector.hpp>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/common_types.h"

namespace VideoCommon {

/// Commands recorded by value, played in order later (EDEN_NX2_BUFFER_ARENA). Each record is a
/// header, a trivially copyable body and an optional array, 8-byte aligned. Clear keeps the
/// storage, so a steady stream of records allocates nothing.
class CommandArena {
public:
    struct Header {
        u16 kind;
        u16 count; ///< Elements of the trailing array
        u32 bytes; ///< Whole record, header included
    };

    template <typename T>
    void Push(u16 kind, const T& body) {
        Push<T, u8>(kind, body, {});
    }

    template <typename T, typename E>
    void Push(u16 kind, const T& body, std::span<const E> array) {
        static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_copyable_v<E>);
        static_assert(alignof(T) <= Align && alignof(E) <= Align);
        ASSERT(array.size() <= 0xffff);
        const size_t array_offset = ArrayOffset<T, E>();
        const size_t bytes = Common::AlignUp(array_offset + array.size_bytes(), Align);
        const size_t start = data.size();
        data.resize(start + bytes, boost::container::default_init);
        u8* const record = data.data() + start;
        const Header header{kind, static_cast<u16>(array.size()), static_cast<u32>(bytes)};
        std::memcpy(record, &header, sizeof(header));
        std::memcpy(record + sizeof(Header), &body, sizeof(T));
        if (!array.empty()) {
            std::memcpy(record + array_offset, array.data(), array.size_bytes());
        }
        ++records;
    }

    /// Calls visit(kind, record) in recording order; Body and Array read a record.
    template <typename Visit>
    void ForEach(Visit&& visit) const {
        for (size_t offset = 0; offset < data.size();) {
            const u8* const record = data.data() + offset;
            Header header;
            std::memcpy(&header, record, sizeof(header));
            visit(header.kind, record);
            offset += header.bytes;
        }
    }

    template <typename T>
    [[nodiscard]] static T Body(const u8* record) {
        T body;
        std::memcpy(&body, record + sizeof(Header), sizeof(T));
        return body;
    }

    template <typename T, typename E>
    [[nodiscard]] static std::span<const E> Array(const u8* record) {
        Header header;
        std::memcpy(&header, record, sizeof(header));
        return {reinterpret_cast<const E*>(record + ArrayOffset<T, E>()), header.count};
    }

    [[nodiscard]] bool Empty() const noexcept {
        return data.empty();
    }

    [[nodiscard]] size_t Records() const noexcept {
        return records;
    }

    [[nodiscard]] size_t Bytes() const noexcept {
        return data.size();
    }

    void Clear() noexcept {
        data.clear();
        records = 0;
    }

    void Swap(CommandArena& other) noexcept {
        data.swap(other.data);
        std::swap(records, other.records);
    }

private:
    static constexpr size_t Align = 8;

    template <typename T, typename E>
    static constexpr size_t ArrayOffset() {
        return Common::AlignUp(sizeof(Header) + sizeof(T), alignof(E));
    }

    boost::container::small_vector<u8, 256> data; ///< A draw's buffer commands, mostly inline
    size_t records{};
};

/// The buffer side's clock. The recording thread stamps what it records (staging memory, buffer
/// usage) with Now(); whoever plays the commands maps that stamp to the scheduler tick they go
/// in (Map), so the recording thread never reads the tick of a submission it does not make. A
/// stamp is free once it is mapped and its tick is complete. One thread maps, any thread reads.
class ArenaClock {
public:
    static constexpr u64 Window = 4096;
    /// Ticks whose first stamp is kept. A tick can take more than Window stamps (thousands of
    /// draws in one submission), and then every older stamp looked unfinished.
    static constexpr u64 EdgeWindow = 4096;

    /// The stamp of the commands recorded now, played at the next Map.
    [[nodiscard]] u64 Now() const noexcept {
        return next.load(std::memory_order_acquire);
    }

    /// Ends the batch stamped Now(), for a player that maps it later: what is recorded after it
    /// gets the next stamp. Returns the batch's stamp. Stamps are taken by one thread at a time
    /// (the buffer cache's owner), so a relaxed load + release store avoids a locked RMW.
    u64 Close() noexcept {
        const u64 stamp = next.load(std::memory_order_relaxed);
        next.store(stamp + 1, std::memory_order_release);
        return stamp;
    }

    /// The batch `stamp` goes in tick. Batches are mapped in order, and ticks never decrease.
    void Map(u64 stamp, u64 tick) noexcept {
        // A tick below one mapped before would let a stamp answer earlier than it went in: map
        // it at the highest tick seen instead, which is never earlier.
        if (tick < max_tick) [[unlikely]] {
            tick = max_tick;
        }
        max_tick = tick;
        ticks[stamp % Window].store(tick, std::memory_order_relaxed);
        // stamp != 0: stamps start at 1, and edge_max_stamp + 1 wraps to 0 past the last one.
        if (stamp == edge_max_stamp + 1 && stamp != 0) [[likely]] {
            edge_max_stamp = stamp;
            if (tick != last_edge_tick) {
                AddEdge(stamp, tick);
            }
        } else {
            MapOffOrder(stamp, tick);
        }
        mapped.store(stamp, std::memory_order_release);
    }

    /// The commands stamped Now() go in tick, mapped before the next stamp opens. Stamps are
    /// taken (here and by Close) by one thread at a time: the buffer cache's owner.
    void Map(u64 tick) noexcept {
        const u64 stamp = next.load(std::memory_order_relaxed);
        Map(stamp, tick);
        next.store(stamp + 1, std::memory_order_release);
    }

    /// Whether the host GPU completed a stamp; tick_done(tick) answers for a tick.
    template <typename TickDone>
    [[nodiscard]] bool IsFree(u64 stamp, TickDone&& tick_done) const {
        const std::optional<u64> tick = TickOf(stamp);
        return tick && tick_done(*tick);
    }

    /// Maps of a stamp at or below the highest one mapped before: repeats or late (must be 0).
    [[nodiscard]] u64 OutOfOrderMaps() const noexcept {
        return out_of_order_maps.load(std::memory_order_relaxed);
    }

    [[nodiscard]] u64 Mapped() const noexcept {
        return mapped.load(std::memory_order_acquire);
    }

    /// Reads the tick for a stamp known to be <= `last_mapped` (from a prior Mapped() snapshot).
    [[nodiscard]] u64 TickAt(u64 stamp, u64 last_mapped) const noexcept {
        if (last_mapped - stamp > Window - 2) {
            return OldTick(stamp, last_mapped);
        }
        return ticks[stamp % Window].load(std::memory_order_relaxed);
    }

    /// The tick a stamp went in, or a later one; nullopt while it is not mapped.
    [[nodiscard]] std::optional<u64> TickOf(u64 stamp) const {
        const u64 last = mapped.load(std::memory_order_acquire);
        if (stamp > last) {
            return std::nullopt;
        }
        if (last - stamp > Window - 2) {
            return OldTick(stamp, last);
        }
        return ticks[stamp % Window].load(std::memory_order_relaxed);
    }

private:
    static constexpr u64 NoEdgeTick = ~u64{0};

    void AddEdge(u64 stamp, u64 tick) noexcept {
        // Release: a reader that sees an overwritten edge also sees `edges` past it.
        const u64 edge = edges.load(std::memory_order_relaxed);
        edge_stamps[edge % EdgeWindow].store(stamp, std::memory_order_release);
        edge_ticks[edge % EdgeWindow].store(tick, std::memory_order_release);
        edges.store(edge + 1, std::memory_order_release);
        last_edge_tick = tick;
    }

    /// Map's rare cases, out of line to keep the in-order path small.
    LICHII_NO_INLINE void MapOffOrder(u64 stamp, u64 tick) noexcept {
        if (stamp <= edge_max_stamp) {
            // Out of order: a repeat, or a stamp skipped by an earlier map (must not happen:
            // batches are played in the order they were closed). Counted, and kept late for
            // readers that see this map: the slot a stamp past the window answers from depends
            // on the reader's `mapped` snapshot, so every slot below this tick is raised, and
            // every edge kept so far (sorted by stamp, they would name an earlier tick) is
            // dropped.
            out_of_order_maps.store(out_of_order_maps.load(std::memory_order_relaxed) + 1,
                                    std::memory_order_relaxed);
            RaiseSlots(0, Window, tick);
            edge_floor.store(edges.load(std::memory_order_relaxed), std::memory_order_release);
            last_edge_tick = NoEdgeTick;
            return;
        }
        // Stamps skipped here read as mapped from now on, and their slots can answer for older
        // stamps: give them this tick, which is never earlier than theirs. The edge starts at the
        // first of them, so they keep it past the window too.
        const u64 first = edge_max_stamp + 1;
        const u64 skipped = (std::min)(stamp - first, Window - 1);
        RaiseSlots(stamp - skipped, skipped, tick);
        edge_max_stamp = stamp;
        if (tick != last_edge_tick) {
            AddEdge(first, tick);
        }
    }

    /// Raises the slots of `count` stamps from `first` to at least `tick`; never lowers one.
    void RaiseSlots(u64 first, u64 count, u64 tick) noexcept {
        for (u64 stamp = first; stamp < first + count; ++stamp) {
            auto& slot = ticks[stamp % Window];
            if (slot.load(std::memory_order_relaxed) < tick) {
                slot.store(tick, std::memory_order_relaxed);
            }
        }
    }
    /// Edges the mapping thread may add during one search before the search answers `bound`.
    static constexpr u64 EdgeSlack = 64;

    /// The tick of a stamp older than the window, or a later one: the tick of the last edge at
    /// or before it, at most the oldest tick the window keeps. Out of line: only stamps past the
    /// window come here, and IsFreeFast inlines TickAt.
    [[nodiscard]] LICHII_NO_INLINE u64 OldTick(u64 stamp, u64 last) const noexcept {
        const u64 bound = ticks[(last - (Window - 2)) % Window].load(std::memory_order_relaxed);
        const u64 count = edges.load(std::memory_order_acquire);
        const u64 kept_from = edge_floor.load(std::memory_order_acquire);
        // All but the oldest EdgeSlack edges: the mapping thread overwrites the oldest ones
        // first, and the check below sees it if it reached any edge that was searched.
        const u64 depth = EdgeWindow - EdgeSlack;
        const u64 first = (std::max)(count > depth ? count - depth : 0, kept_from);
        u64 lo = first;
        u64 hi = count;
        if (lo >= hi || edge_stamps[lo % EdgeWindow].load(std::memory_order_acquire) > stamp) {
            return bound;
        }
        while (hi - lo > 1) {
            const u64 mid = lo + (hi - lo) / 2;
            if (edge_stamps[mid % EdgeWindow].load(std::memory_order_acquire) <= stamp) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        const u64 tick = edge_ticks[lo % EdgeWindow].load(std::memory_order_acquire);
        // The mapping thread reached the searched edges, or dropped them, meanwhile: what was
        // read may be mixed.
        if (edges.load(std::memory_order_acquire) >= first + EdgeWindow ||
            edge_floor.load(std::memory_order_acquire) != kept_from) {
            return bound;
        }
        return (std::min)(bound, tick);
    }

    // Separate GPUBack's stamp counter from GPURender's mapped cursor and tick ring to prevent
    // cross-core cache-line bouncing on every draw.
    alignas(64) std::atomic<u64> next{1};
    alignas(64) std::atomic<u64> mapped{};
    // Only the mapping thread touches these (out_of_order_maps is read at shutdown): on a line
    // of their own, so a reader polling `mapped` does not take it from the mapper on every Map.
    alignas(64) u64 last_edge_tick{NoEdgeTick};
    u64 edge_max_stamp{};
    u64 max_tick{};
    std::atomic<u64> out_of_order_maps{};
    alignas(64) std::array<std::atomic<u64>, Window> ticks{};
    // The first stamp of each tick, in map order; only the mapping thread writes them. Edges
    // below edge_floor were dropped by an out-of-order map.
    alignas(64) std::atomic<u64> edges{};
    std::atomic<u64> edge_floor{};
    std::array<std::atomic<u64>, EdgeWindow> edge_stamps{};
    std::array<std::atomic<u64>, EdgeWindow> edge_ticks{};
};

} // namespace VideoCommon
