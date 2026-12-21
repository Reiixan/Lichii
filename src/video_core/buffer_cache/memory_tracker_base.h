// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <deque>
#include <limits>
#include <type_traits>
#include "common/container/unordered_set.h"
#include <utility>

#include "common/alignment.h"
#include "common/common_types.h"
#include "video_core/buffer_cache/word_manager.h"
#include "video_core/page_filter.h"

namespace VideoCommon {

template <typename DeviceTracker>
class MemoryTrackerBase {
    static constexpr size_t MAX_CPU_PAGE_BITS = 36; // device addresses (MaxwellDeviceTraits)
    static constexpr size_t HIGHER_PAGE_BITS = 22;
    static constexpr size_t HIGHER_PAGE_SIZE = 1ULL << HIGHER_PAGE_BITS;
    static constexpr size_t HIGHER_PAGE_MASK = HIGHER_PAGE_SIZE - 1ULL;
    static constexpr size_t NUM_HIGH_PAGES = 1ULL << (MAX_CPU_PAGE_BITS - HIGHER_PAGE_BITS);
    static constexpr size_t MANAGER_POOL_SIZE = 32;
    static constexpr size_t WORDS_STACK_NEEDED = HIGHER_PAGE_SIZE / BYTES_PER_WORD;
    using Manager = WordManager<DeviceTracker, WORDS_STACK_NEEDED, HIGHER_PAGE_SIZE>;

public:
    MemoryTrackerBase(DeviceTracker& device_tracker_) : device_tracker{&device_tracker_} {
        dirty_managers.fill(~u64{0});
    }
    ~MemoryTrackerBase() = default;

    /// Returns the inclusive CPU modified range in a begin end pair
    [[nodiscard]] std::pair<u64, u64> ModifiedCpuRegion(VAddr query_cpu_addr, u64 query_size) noexcept {
        return IteratePairs<true>(query_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            return manager->ModifiedRegion(Type::CPU, offset, size);
        });
    }

    /// Returns the inclusive GPU modified range in a begin end pair
    [[nodiscard]] std::pair<u64, u64> ModifiedGpuRegion(VAddr query_cpu_addr, u64 query_size) noexcept {
        return IteratePairs<false>(query_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            return manager->ModifiedRegion(Type::GPU, offset, size);
        });
    }

    /// Returns true if a region has been modified from the CPU
    [[nodiscard]] bool IsRegionCpuModified(VAddr query_cpu_addr, u64 query_size) noexcept {
        return IteratePages<true>(query_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            return manager->IsRegionModified(Type::CPU, offset, size);
        });
    }

    /// Returns true if a region has been modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(VAddr query_cpu_addr, u64 query_size) noexcept {
        return IteratePages<false>(query_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            return manager->IsRegionModified(Type::GPU, offset, size);
        });
    }

    /// Returns true if a region has been marked as Preflushable
    [[nodiscard]] bool IsRegionPreflushable(VAddr query_cpu_addr, u64 query_size) noexcept {
        return IteratePages<false>(query_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            return manager->IsRegionModified(Type::Preflushable, offset, size);
        });
    }

    /// Mark region as CPU modified, notifying the device_tracker about this change
    void MarkRegionAsCpuModified(VAddr dirty_cpu_addr, u64 query_size) {
        ForgetSynchronized(dirty_cpu_addr, query_size);
        MarkManagersDirty(dirty_cpu_addr, query_size);
        IteratePages<true>(dirty_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            manager->ChangeRegionState(Type::CPU, true, manager->cpu_addr + offset, size);
        });
    }

    /// As MarkRegionAsCpuModified, for data the GPU's own engines wrote to guest memory (inline
    /// constant buffer data): the pages stay tracked, as no guest CPU write needs to be let
    /// through, and the next upload has nothing to track again.
    void MarkRegionAsWrittenTracked(VAddr dirty_cpu_addr, u64 query_size) {
        ForgetSynchronized(dirty_cpu_addr, query_size);
        MarkManagersDirtyTracked(dirty_cpu_addr, query_size);
        IteratePages<true>(dirty_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            manager->MarkWrittenTracked(manager->cpu_addr + offset, size);
        });
    }

    /// Unmark region as CPU modified, notifying the device_tracker about this change
    void UnmarkRegionAsCpuModified(VAddr dirty_cpu_addr, u64 query_size) {
        ever_synchronized_pages.Mark(dirty_cpu_addr, query_size);
        IteratePages<true>(dirty_cpu_addr, query_size, [this](Manager* manager, u64 offset, size_t size) {
            manager->ChangeRegionState(Type::CPU, false, manager->cpu_addr + offset, size);
            if (manager->AllClean()) {
                ClearManagerDirty(manager->cpu_addr >> HIGHER_PAGE_BITS);
            }
        });
    }

    /// Mark region as modified from the host GPU
    void MarkRegionAsGpuModified(VAddr dirty_cpu_addr, u64 query_size) noexcept {
        ++gpu_dirty_serial;
        ever_synchronized_pages.Mark(dirty_cpu_addr, query_size);
        IteratePages<true>(dirty_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            manager->ChangeRegionState(Type::GPU, true, manager->cpu_addr + offset, size);
        });
    }

    /// Mark region as modified from the host GPU
    void MarkRegionAsPreflushable(VAddr dirty_cpu_addr, u64 query_size) noexcept {
        ever_synchronized_pages.Mark(dirty_cpu_addr, query_size);
        IteratePages<true>(dirty_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            manager->ChangeRegionState(Type::Preflushable, true, manager->cpu_addr + offset, size);
        });
    }

    /// Unmark region as modified from the host GPU
    void UnmarkRegionAsGpuModified(VAddr dirty_cpu_addr, u64 query_size) noexcept {
        ++gpu_dirty_serial;
        IteratePages<true>(dirty_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            manager->ChangeRegionState(Type::GPU, false, manager->cpu_addr + offset, size);
        });
    }

    /// Unmark region as modified from the host GPU
    void UnmarkRegionAsPreflushable(VAddr dirty_cpu_addr, u64 query_size) noexcept {
        IteratePages<true>(dirty_cpu_addr, query_size, [](Manager* manager, u64 offset, size_t size) {
            manager->ChangeRegionState(Type::Preflushable, false, manager->cpu_addr + offset, size);
        });
    }

    /// Mark region as modified from the CPU
    /// but don't mark it as modified until FlusHCachedWrites is called.
    void CachedCpuWrite(VAddr dirty_cpu_addr, u64 query_size) {
        ForgetSynchronized(dirty_cpu_addr, query_size);
        MarkManagersDirty(dirty_cpu_addr, query_size);
        IteratePages<true>(dirty_cpu_addr, query_size, [this](Manager* manager, u64 offset, size_t size) {
            const VAddr cpu_address = manager->cpu_addr + offset;
            manager->ChangeRegionState(Type::CachedCPU, true, cpu_address, size);
            cached_pages.insert(u32(cpu_address >> HIGHER_PAGE_BITS));
        });
    }

    /// Flushes cached CPU writes, and notify the device_tracker about the deltas
    void FlushCachedWrites(VAddr query_cpu_addr, u64 query_size) noexcept {
        // Each manager flushes all of its cached writes.
        const VAddr first = Common::AlignDown(query_cpu_addr, HIGHER_PAGE_SIZE);
        const VAddr last = Common::AlignUp(query_cpu_addr + query_size, HIGHER_PAGE_SIZE);
        ForgetSynchronized(first, last - first);
        MarkManagersDirty(first, last - first);
        IteratePages<false>(query_cpu_addr, query_size, [](Manager* manager, [[maybe_unused]] u64 offset, [[maybe_unused]] size_t size) {
            manager->FlushCachedWrites();
        });
    }

    void FlushCachedWrites() noexcept {
        // Only the watched ranges in pages whose cached writes become CPU writes now.
        for (auto id : cached_pages) {
            ForgetSynchronized(VAddr{id} << HIGHER_PAGE_BITS, HIGHER_PAGE_SIZE);
            MarkManagerDirty(id);
        }
        for (auto id : cached_pages) {
            top_tier[id]->FlushCachedWrites();
        }
        cached_pages.clear();
    }

    /// A range an upload scan just cleared (BufferCache::SynchronizeGeometryBuffer). Only a CPU
    /// mark or a cached-write flush sets CPU or Untracked bits again, so until one reaches its
    /// pages another scan would find and change nothing.
    void WatchSynchronized(u32 slot, VAddr cpu_addr, u64 size) noexcept {
        synchronized_ranges[slot] = {Common::AlignDown(cpu_addr, BYTES_PER_PAGE),
                                     Common::AlignUp(cpu_addr + size, BYTES_PER_PAGE)};
        synchronized_mask |= u64{1} << slot;
    }

    [[nodiscard]] bool IsSynchronized(u32 slot) const noexcept {
        return ((synchronized_mask >> slot) & 1) != 0;
    }

    /// Call 'func' for each CPU modified range and unmark those pages as CPU modified.
    /// Returns whether any untracked page was newly tracked during the call.
    template <typename Func>
    bool ForEachUploadRange(VAddr query_cpu_range, u64 query_size, Func&& func) {
        const auto upload = [this, &func](VAddr address, u64 size) {
            ever_synchronized_pages.Mark(address, size);
            func(address, size);
        };
        typename Manager::CollectedRanges batch_ranges;
        IteratePages<true>(query_cpu_range, query_size,
                           [this, &upload, &batch_ranges](Manager* manager, u64 offset, size_t size) {
                               manager->ForEachModifiedRange(Type::CPU, true,
                                                             manager->cpu_addr + offset, size,
                                                             upload, &batch_ranges);
                               if (manager->AllClean()) {
                                   ClearManagerDirty(manager->cpu_addr >> HIGHER_PAGE_BITS);
                               }
                           });
        if (!batch_ranges.empty()) {
            ApplyBatchTrackRanges(batch_ranges);
            return true;
        }
        return false;
    }

    /// Call 'func' for each range marked as Preflushable
    template <typename Func>
    void ForEachPreflushableRange(VAddr query_cpu_range, u64 query_size, Func&& func) {
        IteratePages<false>(query_cpu_range, query_size, [&func](Manager* manager, u64 offset, size_t size) {
            manager->ForEachModifiedRange(Type::Preflushable, false, manager->cpu_addr + offset, size, func);
        });
    }

    /// Call 'func' for each GPU modified range and unmark those pages as GPU modified
    template <typename Func>
    void ForEachDownloadRange(VAddr query_cpu_range, u64 query_size, bool clear, Func&& func) {
        if (clear) {
            ++gpu_dirty_serial;
        }
        IteratePages<false>(query_cpu_range, query_size, [&func, clear](Manager* manager, u64 offset, size_t size) {
            manager->ForEachModifiedRange(Type::GPU, clear, manager->cpu_addr + offset, size, func);
        });
    }

    template <typename Func>
    void ForEachDownloadRangeAndClear(VAddr query_cpu_range, u64 query_size, Func&& func) {
        ++gpu_dirty_serial;
        IteratePages<false>(query_cpu_range, query_size, [&func](Manager* manager, u64 offset, size_t size) {
            manager->ForEachModifiedRange(Type::GPU, true, manager->cpu_addr + offset, size, func);
        });
    }

    /// ForEachUploadRange without the clean words (word_manager.h) at either end of each manager's
    /// part of the range: they have nothing to find or change. A per-word form of PR #161's skip.
    template <typename Func>
    bool ForEachDirtyUploadRange(VAddr query_cpu_range, u64 query_size, Func&& func) {
        if (query_size == 0) {
            return false;
        }
        const size_t first_page = query_cpu_range >> HIGHER_PAGE_BITS;
        const size_t last_page = (query_cpu_range + query_size - 1) >> HIGHER_PAGE_BITS;
        if (first_page == last_page && first_page < NUM_HIGH_PAGES) [[likely]] {
            if (!IsManagerDirty(first_page)) [[likely]] {
                return false;
            }
            Manager* manager = top_tier[first_page];
            if (manager == nullptr) [[unlikely]] {
                CreateRegion(first_page);
                manager = top_tier[first_page];
            }
            const u64 offset = query_cpu_range & HIGHER_PAGE_MASK;
            const size_t fw = offset / BYTES_PER_WORD;
            const size_t lw = (offset + query_size - 1) / BYTES_PER_WORD;
            u64 dirty = manager->DirtyWords(fw, lw);
            if (dirty == 0) [[likely]] {
                return false;
            }
            if (fw == lw && manager->IsSingleWordClean(offset, query_size)) [[likely]] {
                return false;
            }
            const auto upload = [this, &func](VAddr address, u64 size) {
                ever_synchronized_pages.Mark(address, size);
                func(address, size);
            };
            typename Manager::CollectedRanges batch_ranges;
            const u64 range_end_in_page = offset + query_size;
            while (dirty != 0) {
                const u32 run_first = static_cast<u32>(std::countr_zero(dirty));
                const u32 run_len = static_cast<u32>(std::countr_one(dirty >> run_first));
                dirty ^= run_len == 64 ? ~u64{0} : (((u64{1} << run_len) - 1) << run_first);
                const u64 begin = (std::max<u64>)(offset, u64{run_first} * BYTES_PER_WORD);
                const u64 end =
                    (std::min<u64>)(range_end_in_page, u64{run_first + run_len} * BYTES_PER_WORD);
                manager->ForEachModifiedRange(Type::CPU, true, manager->cpu_addr + begin,
                                              static_cast<s64>(end - begin), upload, &batch_ranges);
            }
            if (manager->AllClean()) {
                ClearManagerDirty(first_page);
            }
            if (!batch_ranges.empty()) {
                ApplyBatchTrackRanges(batch_ranges);
                return true;
            }
            return false;
        }
        const size_t clamped_last = (std::min)(last_page, NUM_HIGH_PAGES - 1);
        const size_t first_word = first_page >> 6;
        const size_t last_word = clamped_last >> 6;
        bool any_dirty = false;
        for (size_t w = first_word; w <= last_word; ++w) {
            u64 mask = ~u64{0};
            if (w == first_word) {
                mask &= (~u64{0}) << (first_page & 63);
            }
            if (w == last_word) {
                mask &= (~u64{0}) >> (63 - (clamped_last & 63));
            }
            if ((dirty_managers[w] & mask) != 0) {
                any_dirty = true;
                break;
            }
        }
        if (!any_dirty) [[likely]] {
            return false;
        }
        const auto upload = [this, &func](VAddr address, u64 size) {
            ever_synchronized_pages.Mark(address, size);
            func(address, size);
        };
        typename Manager::CollectedRanges batch_ranges;
        const VAddr range_end = query_cpu_range + query_size;
        for (size_t w = first_word; w <= last_word; ++w) {
            u64 mask = ~u64{0};
            if (w == first_word) {
                mask &= (~u64{0}) << (first_page & 63);
            }
            if (w == last_word) {
                mask &= (~u64{0}) >> (63 - (clamped_last & 63));
            }
            for (u64 bits = dirty_managers[w] & mask; bits != 0; bits &= bits - 1) {
                const size_t page_index = (w << 6) | static_cast<size_t>(std::countr_zero(bits));
                Manager* manager = top_tier[page_index];
                if (manager == nullptr) [[unlikely]] {
                    CreateRegion(page_index);
                    manager = top_tier[page_index];
                }
                const VAddr page_base = static_cast<VAddr>(page_index) << HIGHER_PAGE_BITS;
                const u64 offset = page_index == first_page ? (query_cpu_range & HIGHER_PAGE_MASK) : 0;
                const u64 end_in_page =
                    (std::min<u64>)(HIGHER_PAGE_SIZE, range_end - page_base);
                const size_t fw = offset / BYTES_PER_WORD;
                const size_t lw = (end_in_page - 1) / BYTES_PER_WORD;
                u64 dirty = manager->DirtyWords(fw, lw);
                if (dirty == 0) {
                    continue;
                }
                if (fw == lw && manager->IsSingleWordClean(offset, end_in_page - offset)) {
                    continue;
                }
                while (dirty != 0) {
                    const u32 run_first = static_cast<u32>(std::countr_zero(dirty));
                    const u32 run_len = static_cast<u32>(std::countr_one(dirty >> run_first));
                    dirty ^= run_len == 64 ? ~u64{0} : (((u64{1} << run_len) - 1) << run_first);
                    const u64 begin = (std::max<u64>)(offset, u64{run_first} * BYTES_PER_WORD);
                    const u64 end =
                        (std::min<u64>)(end_in_page, u64{run_first + run_len} * BYTES_PER_WORD);
                    manager->ForEachModifiedRange(Type::CPU, true, manager->cpu_addr + begin,
                                                  static_cast<s64>(end - begin), upload,
                                                  &batch_ranges);
                }
                if (manager->AllClean()) {
                    ClearManagerDirty(page_index);
                }
            }
        }
        if (!batch_ranges.empty()) {
            ApplyBatchTrackRanges(batch_ranges);
            return true;
        }
        return false;
    }

    void ApplyBatchTrackRanges(typename Manager::CollectedRanges& ranges) const {
        ASSERT_MSG(t_deferred_page_caching == nullptr,
                   "ApplyBatchTrackRanges called while DeferredPageCaching scope is active");
        if (ranges.size() > 1) {
            std::sort(ranges.begin(), ranges.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
            Manager::CoalesceInPlace(ranges);
        }
        device_tracker->UpdatePagesCachedBatch(
            std::span<const std::pair<VAddr, size_t>>(ranges.data(), ranges.size()), 1);
    }
    /// Whether a page of the range ever left the CPU-modified state (an upload or an unmark) or
    /// was marked GPU-modified or preflushable. Pages without any are CPU-modified as their
    /// managers were created. Any thread, without a lock.
    [[nodiscard]] bool IsRegionEverSynchronized(VAddr query_cpu_addr, u64 query_size) const noexcept {
        return ever_synchronized_pages.Any(query_cpu_addr, query_size);
    }

    /// Verify mode: true when the clean words of the managers over a range match a recount.
    [[nodiscard]] bool CleanWordsHold(VAddr query_cpu_addr, u64 query_size) const noexcept {
        const size_t first = query_cpu_addr >> HIGHER_PAGE_BITS;
        const size_t last = (query_cpu_addr + (std::max<u64>)(query_size, 1) - 1) >> HIGHER_PAGE_BITS;
        for (size_t page_index = first; page_index <= last; ++page_index) {
            if (top_tier[page_index] && !top_tier[page_index]->CleanWordsHold()) {
                return false;
            }
            if (page_index < NUM_HIGH_PAGES && !IsManagerDirty(page_index) &&
                (!top_tier[page_index] || !top_tier[page_index]->AllClean())) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] u64 CpuDirtySerial() const noexcept {
        return cpu_dirty_serial;
    }

    [[nodiscard]] u64 ExternalCpuDirtySerial() const noexcept {
        return external_cpu_dirty_serial;
    }

    [[nodiscard]] u64 TrackedWriteSerial() const noexcept {
        return tracked_write_serial;
    }

    void NoteExternalCpuWrite() noexcept {
        ++cpu_dirty_serial;
        ++external_cpu_dirty_serial;
    }

    void NoteTrackedWrite(VAddr addr, u64 size) noexcept {
        if (size == 0) {
            return;
        }
        ForgetSynchronized(addr, size);
        ++cpu_dirty_serial;
        tracked_writes[++tracked_write_serial & (TrackedWriteRingSize - 1)] = {addr, addr + size};
    }

    [[nodiscard]] bool CleanSince(u64 saved_ext_serial, u64 saved_tracked_serial, VAddr addr,
                                  u64 size) const noexcept {
        if (external_cpu_dirty_serial != saved_ext_serial) {
            return false;
        }
        const u64 diff = tracked_write_serial - saved_tracked_serial;
        if (diff == 0 || size == 0) {
            return true;
        }
        if (diff > TrackedWriteRingSize) {
            return false;
        }
        const VAddr end = addr + size;
        for (u64 s = saved_tracked_serial + 1; s <= tracked_write_serial; ++s) {
            const TrackedWrite& w = tracked_writes[s & (TrackedWriteRingSize - 1)];
            if (w.begin < end && addr < w.end) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] u64 GpuDirtySerial() const noexcept {
        return gpu_dirty_serial;
    }

private:
    [[nodiscard]] bool IsManagerDirty(size_t page_index) const noexcept {
        return ((dirty_managers[page_index >> 6] >> (page_index & 63)) & 1) != 0;
    }

    void MarkManagerDirty(size_t page_index) noexcept {
        ++cpu_dirty_serial;
        ++external_cpu_dirty_serial;
        if (page_index < NUM_HIGH_PAGES) {
            dirty_managers[page_index >> 6] |= u64{1} << (page_index & 63);
        }
    }

    void ClearManagerDirty(size_t page_index) noexcept {
        if (page_index < NUM_HIGH_PAGES) {
            dirty_managers[page_index >> 6] &= ~(u64{1} << (page_index & 63));
        }
    }

    void MarkManagersDirty(VAddr addr, u64 size) noexcept {
        if (size == 0) {
            return;
        }
        ++cpu_dirty_serial;
        ++external_cpu_dirty_serial;
        const size_t first = addr >> HIGHER_PAGE_BITS;
        const size_t last = (std::min<size_t>)((addr + size - 1) >> HIGHER_PAGE_BITS, NUM_HIGH_PAGES - 1);
        for (size_t page = first; page <= last; ++page) {
            dirty_managers[page >> 6] |= u64{1} << (page & 63);
        }
    }

    void MarkManagersDirtyTracked(VAddr addr, u64 size) noexcept {
        if (size == 0) {
            return;
        }
        ++cpu_dirty_serial;
        tracked_writes[++tracked_write_serial & (TrackedWriteRingSize - 1)] = {addr, addr + size};
        const size_t first = addr >> HIGHER_PAGE_BITS;
        const size_t last = (std::min<size_t>)((addr + size - 1) >> HIGHER_PAGE_BITS, NUM_HIGH_PAGES - 1);
        for (size_t page = first; page <= last; ++page) {
            dirty_managers[page >> 6] |= u64{1} << (page & 63);
        }
    }
    /// The tracker marks whole pages: a write next to a range on one of its pages reaches it.
    void ForgetSynchronized(VAddr cpu_addr, u64 size) noexcept {
        const VAddr write_begin = Common::AlignDown(cpu_addr, BYTES_PER_PAGE);
        const VAddr write_end = Common::AlignUp(cpu_addr + size, BYTES_PER_PAGE);
        for (u64 mask = synchronized_mask; mask != 0; mask &= mask - 1) {
            const u32 slot = static_cast<u32>(std::countr_zero(mask));
            const auto [begin, end] = synchronized_ranges[slot];
            if (write_begin < end && begin < write_end) {
                synchronized_mask &= ~(u64{1} << slot);
            }
        }
    }

    template <bool create_region_on_fail, typename Func>
    bool IteratePages(VAddr cpu_address, size_t size, Func&& func) {
        using FuncReturn = typename std::invoke_result<Func, Manager*, u64, size_t>::type;
        static constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
        std::size_t remaining_size{size};
        std::size_t page_index{cpu_address >> HIGHER_PAGE_BITS};
        u64 page_offset{cpu_address & HIGHER_PAGE_MASK};
        while (remaining_size > 0) {
            const std::size_t copy_amount{
                std::min<std::size_t>(HIGHER_PAGE_SIZE - page_offset, remaining_size)};
            auto* manager{top_tier[page_index]};
            if (manager) {
                if constexpr (BOOL_BREAK) {
                    if (func(manager, page_offset, copy_amount)) {
                        return true;
                    }
                } else {
                    func(manager, page_offset, copy_amount);
                }
            } else if constexpr (create_region_on_fail) {
                CreateRegion(page_index);
                manager = top_tier[page_index];
                if constexpr (BOOL_BREAK) {
                    if (func(manager, page_offset, copy_amount)) {
                        return true;
                    }
                } else {
                    func(manager, page_offset, copy_amount);
                }
            }
            page_index++;
            page_offset = 0;
            remaining_size -= copy_amount;
        }
        return false;
    }

    template <bool create_region_on_fail, typename Func>
    std::pair<u64, u64> IteratePairs(VAddr cpu_address, size_t size, Func&& func) {
        std::size_t remaining_size{size};
        std::size_t page_index{cpu_address >> HIGHER_PAGE_BITS};
        u64 page_offset{cpu_address & HIGHER_PAGE_MASK};
        u64 begin = (std::numeric_limits<u64>::max)();
        u64 end = 0;
        while (remaining_size > 0) {
            const std::size_t copy_amount{
                std::min<std::size_t>(HIGHER_PAGE_SIZE - page_offset, remaining_size)};
            auto* manager{top_tier[page_index]};
            const auto execute = [&] {
                auto [new_begin, new_end] = func(manager, page_offset, copy_amount);
                if (new_begin != 0 || new_end != 0) {
                    const u64 base_address = page_index << HIGHER_PAGE_BITS;
                    begin = (std::min)(new_begin + base_address, begin);
                    end = (std::max)(new_end + base_address, end);
                }
            };
            if (manager) {
                execute();
            } else if constexpr (create_region_on_fail) {
                CreateRegion(page_index);
                manager = top_tier[page_index];
                execute();
            }
            page_index++;
            page_offset = 0;
            remaining_size -= copy_amount;
        }
        if (begin < end) {
            return std::make_pair(begin, end);
        } else {
            return std::make_pair(0ULL, 0ULL);
        }
    }

    void CreateRegion(std::size_t page_index) {
        const VAddr base_cpu_addr = page_index << HIGHER_PAGE_BITS;
        top_tier[page_index] = GetNewManager(base_cpu_addr);
    }

    Manager* GetNewManager(VAddr base_cpu_address) {
        if (free_managers.empty()) {
            manager_pool.emplace_back();
            auto& last_pool = manager_pool.back();
            for (size_t i = 0; i < MANAGER_POOL_SIZE; i++) {
                new (&last_pool[i]) Manager(0, *device_tracker);
                free_managers.push_back(&last_pool[i]);
            }
        }
        Manager* new_manager = free_managers.front();
        new_manager->cpu_addr = base_cpu_address;
        free_managers.pop_front();
        return new_manager;
    }

    std::array<Manager*, NUM_HIGH_PAGES> top_tier{};
    /// One bit per 4 MiB manager: 1 while uncreated or while any word has CPU/Untracked pages.
    std::array<u64, NUM_HIGH_PAGES / 64> dirty_managers{};
    u64 cpu_dirty_serial{1};
    u64 external_cpu_dirty_serial{1};
    u64 tracked_write_serial{0};
    u64 gpu_dirty_serial{1};
    static constexpr size_t TrackedWriteRingSize = 64;
    struct TrackedWrite {
        VAddr begin{};
        VAddr end{};
    };
    std::array<TrackedWrite, TrackedWriteRingSize> tracked_writes{};
    std::deque<std::array<Manager, MANAGER_POOL_SIZE>> manager_pool;
    std::deque<Manager*> free_managers;
    ::Common::unordered_set<u32> cached_pages;
    std::array<std::pair<VAddr, VAddr>, 64> synchronized_ranges{};
    u64 synchronized_mask{};
    PageFilter ever_synchronized_pages;
    DeviceTracker* device_tracker = nullptr;
};

} // namespace VideoCommon
