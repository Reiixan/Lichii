// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>

#include "common/alignment.h"
#include "common/common_types.h"

namespace Vulkan {

/// The stream buffer's cursor. The buffer is a ring of NumRegions equal regions, each tagged with
/// the last tick that wrote to it; a range is handed out only when every region it needs that was
/// not already checked in this lap is free (its tick reached by the GPU). Ticks are marked lazily:
/// the regions the cursor has left get the tick of the next request.
template <size_t NumRegions>
class StreamRing {
public:
    static constexpr size_t MaxReuseRegionLag = 4;

    StreamRing(size_t size_, size_t alignment_)
        : size{size_}, region_size{size_ / NumRegions}, alignment{alignment_} {
        region_epochs[0] = 1;
    }

    [[nodiscard]] size_t RegionSize() const noexcept {
        return region_size;
    }

    /// Epoch pair for `[offset, offset + bytes)`, used to verify that neither region was recycled
    /// before reusing an earlier stream allocation across Vulkan submissions.
    [[nodiscard]] std::pair<u64, u64> RegionEpochs(size_t offset, size_t bytes) const noexcept {
        if (bytes == 0 || offset + bytes > size) {
            return {0, 0};
        }
        const size_t r0 = Region(offset);
        const size_t r1 = Region(offset + bytes - 1);
        return {region_epochs[r0], region_epochs[r1]};
    }

    /// True if `[offset, offset + bytes)` has not been recycled since `(epoch0, epoch1)` and sits
    /// close enough behind the cursor that extending its sync tick will not pin a wrapping region.
    [[nodiscard]] bool IsRangeReusable(size_t offset, size_t bytes, u64 epoch0,
                                       u64 epoch1) const noexcept {
        if (bytes == 0 || epoch0 == 0 || offset + bytes > size) {
            return false;
        }
        const size_t r0 = Region(offset);
        const size_t r1 = Region(offset + bytes - 1);
        if (region_epochs[r0] != epoch0 || region_epochs[r1] != epoch1) {
            return false;
        }
        const size_t cur = Region(iterator);
        const size_t lag = (cur + NumRegions - r0) % NumRegions;
        return lag <= MaxReuseRegionLag;
    }

    /// Extends the lifetime of `[offset, offset + bytes)` to at least `tick` when reused by a
    /// later draw or dispatch.
    void TouchRange(size_t offset, size_t bytes, u64 tick) noexcept {
        if (bytes == 0 || offset + bytes > size) {
            return;
        }
        const size_t r0 = Region(offset);
        const size_t r1 = Region(offset + bytes - 1);
        if (sync_ticks[r0] < tick) {
            sync_ticks[r0] = tick;
        }
        if (r1 != r0 && sync_ticks[r1] < tick) {
            sync_ticks[r1] = tick;
        }
    }

    /// Extends any region written at or after `from_tick` (plus the open cursor regions) to
    /// `to_tick` when a scheduler flush occurred between allocation and draw/dispatch recording.
    void ExtendTick(u64 from_tick, u64 to_tick) noexcept {
        if (to_tick <= from_tick) {
            return;
        }
        for (u64& t : sync_ticks) {
            if (t >= from_tick && t < to_tick) {
                t = to_tick;
            }
        }
        const size_t r_begin = Region(used_iterator);
        const size_t r_end = (std::min)(Region(iterator), NumRegions - 1);
        for (size_t r = r_begin; r <= r_end; ++r) {
            if (sync_ticks[r] < to_tick) {
                sync_ticks[r] = to_tick;
            }
        }
    }

    /// The offset of `bytes` for writes in `tick`, or none when a region it needs may still be
    /// read: `is_free(region_tick)` says whether the GPU is past a tick. Then the caller takes a
    /// separate buffer and the cursor stays where it is, so the next request asks again. Requests
    /// larger than a region always get none.
    /// Fast path when `bytes` stays inside the already-cleared current region without crossing
    /// a region boundary (no tick/clock query needed).
    [[nodiscard]] std::optional<size_t> TryAllocateFast(size_t bytes) noexcept {
        const size_t end = iterator + bytes;
        if (bytes <= region_size && end < size && Region(used_iterator) == Region(iterator) &&
            Region(end) <= Region(free_iterator)) [[likely]] {
            const size_t offset = iterator;
            used_iterator = iterator;
            free_iterator = (std::max)(free_iterator, end);
            iterator = Common::AlignUp(end, alignment);
            return offset;
        }
        return std::nullopt;
    }

    template <typename IsFree>
    [[nodiscard]] std::optional<size_t> Allocate(size_t bytes, u64 tick, IsFree&& is_free) {
        if (bytes > region_size) {
            return std::nullopt;
        }
        // The regions the cursor has left since the last mark were written in this tick or
        // before; marking them now, as a request handed out would, keeps the check at the wrap
        // from reading an older tick there (TakeAtCursor moves the cursor without marking).
        std::fill(sync_ticks.begin() + Region(used_iterator), sync_ticks.begin() + Region(iterator),
                  tick);
        used_iterator = iterator;
        const bool wraps = iterator + bytes >= size;
        // Asked before the cursor moves: once it is back at the start, the region it is in counts
        // as checked, and a later request would be handed space in it unchecked.
        if (wraps && AreRegionsActive(0, Region(bytes) + 1, is_free)) {
            return std::nullopt;
        }
        const size_t prev_free_region = Region(free_iterator);
        if (AreRegionsActive(prev_free_region + 1,
                             (std::min)(Region(iterator + bytes) + 1, NumRegions), is_free)) {
            return std::nullopt;
        }
        free_iterator = (std::max)(free_iterator, iterator + bytes);
        if (wraps) {
            std::fill(sync_ticks.begin() + Region(used_iterator), sync_ticks.end(), tick);
            used_iterator = 0;
            iterator = 0;
            free_iterator = bytes;
            const size_t wrap_end = Region(bytes);
            for (size_t r = 0; r <= wrap_end; ++r) {
                ++region_epochs[r];
            }
        } else {
            const size_t new_free_region = Region(free_iterator);
            for (size_t r = prev_free_region + 1; r <= new_free_region; ++r) {
                ++region_epochs[r];
            }
        }
        const size_t offset = iterator;
        iterator = Common::AlignUp(iterator + bytes, alignment);
        return offset;
    }

    /// Out of memory for a separate buffer: `bytes` (any size) at the cursor, without wrapping, if
    /// they fit before the end and the regions they cover are free. The submitted ticks are done,
    /// so the ring after its last range is free unless the open tick wrapped into it; the ranges
    /// before it may hold data for commands not recorded yet.
    template <typename IsFree>
    [[nodiscard]] std::optional<size_t> TakeAtCursor(size_t bytes, IsFree&& is_free) {
        if (iterator + bytes >= size ||
            AreRegionsActive(Region(iterator), Region(iterator + bytes) + 1, is_free)) {
            return std::nullopt;
        }
        const size_t prev_free_region = Region(free_iterator);
        const size_t offset = iterator;
        free_iterator = (std::max)(free_iterator, offset + bytes);
        const size_t new_free_region = Region(free_iterator);
        for (size_t r = prev_free_region + 1; r <= new_free_region; ++r) {
            ++region_epochs[r];
        }
        iterator = Common::AlignUp(offset + bytes, alignment);
        return offset;
    }

private:
    [[nodiscard]] size_t Region(size_t iter) const noexcept {
        return iter / region_size;
    }

    template <typename IsFree>
    [[nodiscard]] bool AreRegionsActive(size_t region_begin, size_t region_end,
                                        IsFree& is_free) const {
        return std::any_of(sync_ticks.begin() + region_begin, sync_ticks.begin() + region_end,
                           [&is_free](u64 sync_tick) { return !is_free(sync_tick); });
    }

    size_t size;
    size_t region_size;
    size_t alignment;
    size_t iterator = 0;      ///< Where the next range starts
    size_t used_iterator = 0; ///< Ranges from here to the cursor are not marked yet
    size_t free_iterator = 0; ///< The regions up to the one holding this were checked in this lap
    std::array<u64, NumRegions> sync_ticks{};
    std::array<u64, NumRegions> region_epochs{};
};

} // namespace Vulkan
