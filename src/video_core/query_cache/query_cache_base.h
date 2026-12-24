// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include "common/container/unordered_map.h"
#include "video_core/page_filter.h"

#include "common/assert.h"
#include "common/bit_field.h"
#include "common/common_types.h"
#include "video_core/control/channel_state_cache.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/query_cache/query_base.h"
#include "video_core/query_cache/types.h"

namespace VideoCore {
class RasterizerInterface;
}

namespace Tegra {
class GPU;
}

namespace VideoCommon {

struct LookupData {
    VAddr address;
    QueryBase* found_query;
};

template <typename Traits>
class QueryCacheBase : public VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo> {
    using RuntimeType = typename Traits::RuntimeType;

public:
    /// Device pages this cache ever registered objects on (InnerInvalidation skips the rest).
    VideoCommon::PageFilter page_filter;

    union QueryLocation {
        BitField<27, 5, u32> stream_id;
        BitField<0, 27, u32> query_id;
        u32 raw;

        std::pair<size_t, size_t> unpack() const {
            return {static_cast<size_t>(stream_id.Value()), static_cast<size_t>(query_id.Value())};
        }
    };

    explicit QueryCacheBase(Tegra::GPU& gpu, VideoCore::RasterizerInterface& rasterizer_,
                            Tegra::MaxwellDeviceMemoryManager& device_memory_,
                            RuntimeType& runtime_);

    ~QueryCacheBase();

    void InvalidateRegion(VAddr addr, std::size_t size) {
        // Compute inline writes come by the thousand a frame, mostly where no report ever was:
        // pages never registered (page_filter) need no look under cache_mutex.
        if (!page_filter.Any(addr, size)) {
            return;
        }
        // A write can overlap only the timestamp, outside the normal four-byte probe.
        if (has_pending_timestamps.load(std::memory_order_acquire)) {
            std::scoped_lock lock(cache_mutex);
            CancelPendingTimestamps(addr, size);
        }
        IterateCache<true>(addr, size,
                           [this](QueryLocation location) { InvalidateQuery(location); });
    }

    void FlushRegion(VAddr addr, std::size_t size) {
        if (SemiFlushRegion(addr, size)) {
            RequestGuestHostSync();
        }
    }

    /// Writes out the finalized reports in the region. True when some still wait for host results.
    bool SemiFlushRegion(VAddr addr, std::size_t size) {
        if (!page_filter.Any(addr, size)) {
            return false;
        }
        bool result = false;
        // Visits every query in the range: each final value not written yet is written here.
        IterateCache<false>(addr, size, [this, &result](QueryLocation location) {
            result |= SemiFlushQueryDirty(location);
        });
        return result;
    }

    static u64 BuildMask(std::span<const QueryType> types) {
        u64 mask = 0;
        for (auto query_type : types) {
            mask |= 1ULL << (static_cast<u64>(query_type));
        }
        return mask;
    }

    /// Any thread: whether the cache holds a report that can still land in [addr, addr + size),
    /// written out by SemiFlushRegion or once its host result comes in: one whose value and
    /// timestamp (16 bytes from its address) reach into the range.
    [[nodiscard]] bool HoldsQueries(VAddr addr, size_t size) {
        if (size == 0) {
            return false;
        }
        constexpr u64 report_size = 16;
        const u64 begin = addr >= report_size - 1 ? addr - (report_size - 1) : 0;
        const u64 end = addr + size;
        if (!page_filter.Any(begin, end - begin)) {
            return false;
        }
        std::scoped_lock lock(cache_mutex);
        for (u64 page = begin >> Core::DEVICE_PAGEBITS; page <= (end - 1) >> Core::DEVICE_PAGEBITS;
             ++page) {
            const auto it = cached_queries.find(page);
            if (it == cached_queries.end()) {
                continue;
            }
            const u64 page_start = page << Core::DEVICE_PAGEBITS;
            for (const auto& entry : it->second) {
                const u64 query = page_start + entry.first;
                if (query >= begin && query < end) {
                    return true;
                }
            }
        }
        return false;
    }

    /// EDEN_NX2_RENDER_QUERY_FLUSH_E: a report whose value is still to land, from before it is
    /// recorded until its operation wrote or discarded it.
    void NotePendingReport(DAddr addr) {
        std::scoped_lock lock{pending_reports_mutex};
        if (++pending_reports[addr] == 1) {
            const DAddr p0 = addr >> Core::DEVICE_PAGEBITS;
            const u32 s0 = static_cast<u32>((addr & Core::DEVICE_PAGEMASK) >> 4);
            const DAddr p1 = (addr + 15) >> Core::DEVICE_PAGEBITS;
            const u32 s1 = static_cast<u32>(((addr + 15) & Core::DEVICE_PAGEMASK) >> 4);
            auto add_slot = [&](DAddr page, u32 slot) {
                PendingPage& entry = pending_pages[page];
                if (++entry.slot_counts[slot] == 1) {
                    entry.mask[slot >> 6] |= u64{1} << (slot & 63);
                }
                ++entry.page_count;
            };
            add_slot(p0, s0);
            if (p1 != p0 || s1 != s0) {
                add_slot(p1, s1);
            }
            pending_total.fetch_add(1, std::memory_order_release);
        }
    }
    /// False when no report was pending there (must not happen).
    bool NoteReportLanded(DAddr addr) {
        std::scoped_lock lock{pending_reports_mutex};
        const auto it = pending_reports.find(addr);
        if (it == pending_reports.end()) {
            return false;
        }
        if (--it->second == 0) {
            pending_reports.erase(it);
            const DAddr p0 = addr >> Core::DEVICE_PAGEBITS;
            const u32 s0 = static_cast<u32>((addr & Core::DEVICE_PAGEMASK) >> 4);
            const DAddr p1 = (addr + 15) >> Core::DEVICE_PAGEBITS;
            const u32 s1 = static_cast<u32>(((addr + 15) & Core::DEVICE_PAGEMASK) >> 4);
            auto remove_slot = [&](DAddr page, u32 slot) {
                if (auto pit = pending_pages.find(page); pit != pending_pages.end()) {
                    PendingPage& entry = pit->second;
                    if (--entry.slot_counts[slot] == 0) {
                        entry.mask[slot >> 6] &= ~(u64{1} << (slot & 63));
                    }
                    if (--entry.page_count == 0) {
                        pending_pages.erase(pit);
                    }
                }
            };
            remove_slot(p0, s0);
            if (p1 != p0 || s1 != s0) {
                remove_slot(p1, s1);
            }
            pending_total.fetch_sub(1, std::memory_order_release);
        }
        return true;
    }
    /// Any thread: whether a report whose value (and timestamp, 16 bytes) reaches into the range
    /// is still to land.
    [[nodiscard]] bool HasPendingReports(DAddr addr, u64 size) {
        if (size == 0 || pending_total.load(std::memory_order_acquire) == 0) {
            return false;
        }
        const DAddr end = addr + size;
        const DAddr first_page = addr >> Core::DEVICE_PAGEBITS;
        const DAddr last_page = (end - 1) >> Core::DEVICE_PAGEBITS;
        const auto page_overlaps = [&](DAddr page, const PendingPage& entry) noexcept -> bool {
            const u32 lo = page == first_page ? static_cast<u32>(addr & Core::DEVICE_PAGEMASK) : 0U;
            const u32 hi = page == last_page
                               ? static_cast<u32>((end - 1) & Core::DEVICE_PAGEMASK)
                               : static_cast<u32>(Core::DEVICE_PAGEMASK);
            const u32 first_slot = lo >> 4;
            const u32 last_slot = hi >> 4;
            const u32 fw = first_slot >> 6;
            const u32 lw = last_slot >> 6;
            for (u32 w = fw; w <= lw; ++w) {
                u64 m = ~u64{0};
                if (w == fw) {
                    m &= (~u64{0}) << (first_slot & 63);
                }
                if (w == lw) {
                    m &= (~u64{0}) >> (63 - (last_slot & 63));
                }
                if ((entry.mask[w] & m) != 0) {
                    return true;
                }
            }
            return false;
        };
        std::scoped_lock lock{pending_reports_mutex};
        if (pending_pages.empty()) {
            return false;
        }
        if (last_page - first_page < pending_pages.size()) {
            for (DAddr p = first_page; p <= last_page; ++p) {
                if (const auto pit = pending_pages.find(p);
                    pit != pending_pages.end() && page_overlaps(p, pit->second)) {
                    return true;
                }
            }
            return false;
        }
        for (const auto& [page, entry] : pending_pages) {
            if (page >= first_page && page <= last_page && page_overlaps(page, entry)) {
                return true;
            }
        }
        return false;
    }

    /// Return true when a CPU region is modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(VAddr addr, size_t size) {
        if (!page_filter.Any(addr, size)) {
            return false;
        }
        bool result = false;
        IterateCache<false>(addr, size, [this, &result](QueryLocation location) {
            result |= IsQueryDirty(location);
            return result;
        });
        return result;
    }

    void CounterEnable(QueryType counter_type, bool is_enabled);

    void CounterReset(QueryType counter_type);

    void CounterClose(QueryType counter_type);

    /// A report the back posted (EDEN_NX2_RENDER_POST_QUERY): the device address it translated
    /// and its NoteReportPending result, both taken at the report's place in the stream.
    /// by_value: the back synced the value to the host (EDEN_NX2_RENDER_POST_FENCE_REPORT).
    struct PostedReport {
        DAddr device;
        bool noted;
        bool by_value{};
    };
    /// Queues a query report (a counter value or the payload, with a timestamp when flagged) to
    /// be written at `addr`.
    void CounterReport(GPUVAddr addr, QueryType counter_type, QueryPropertiesFlags flags,
                       u32 payload, u32 subreport, const PostedReport* posted = nullptr);
    /// Any thread: a payload release with no fence flag below High accuracy, written now (on the
    /// back with EDEN_NX2_RENDER_PAYLOAD_E). The caller syncs its value to the host, and only its
    /// value: a deferred timestamp stays here, where a later write can still cancel it.
    void WriteImmediate(GPUVAddr addr, DAddr cpu_addr, u32 payload, bool has_timestamp,
                        bool mirrored, u64 timestamp);
    /// Whether a release's timestamp is synced to the host at the next NotifyWFI.
    static bool DefersTimestamp(bool has_timestamp, bool mirrored);
    /// GPURender: the host sync of a value WriteImmediate wrote, at the next NotifyWFI.
    void AddPayloadSync(DAddr address, u64 value, u64 size);

    bool NotifyWFI(bool skip_post_barrier = false);

    bool AccelerateHostConditionalRendering();
    /// GPURender: what AccelerateHostConditionalRendering does for a static render enable.
    void EndHostConditionalRendering();

    // Async downloads
    void CommitAsyncFlushes();

    bool HasUncommittedFlushes() const;

    /// Whether a new fence has queries to flush or host writes to sync for this cache.
    bool HasPendingFenceWork() const;
    /// Whether a streamer has values NotifyWFI would sync.
    bool HasPendingSync() const;

    bool ShouldWaitAsyncFlushes();

    void PopAsyncFlushes();

    void NotifySegment(bool resume);

    void BindToChannel(s32 id) override;

protected:
    template <bool remove_from_cache, typename Func>
    void IterateCache(VAddr addr, std::size_t size, Func&& func) {
        // invoke_result_t: with invoke_result (the trait, never bool) callbacks returning bool
        // never ended the walk early.
        static constexpr bool RETURNS_BOOL =
            std::is_same_v<std::invoke_result_t<Func, QueryLocation>, bool>;
        const u64 addr_begin = addr;
        const u64 addr_end = addr_begin + size;

        // A read of a few words (the macro DMA reads of reports, ~1,700 a frame at Ocarina of
        // Time's water) looks up the offsets a query overlapping it can start at, instead of
        // walking every query of the page (hundreds there). Same queries, from the same pages.
        static constexpr u64 MaxProbes = 32;
        constexpr u64 lookback = remove_from_cache ? 15 : sizeof(u32) - 1;
        const u64 probe_first = addr_begin >= lookback ? addr_begin - lookback : 0;
        const auto overlaps = [&](u64 base, QueryLocation location) {
            if (base >= addr_end) {
                return false;
            }
            if (base + sizeof(u32) > addr_begin) {
                return true;
            }
            if constexpr (remove_from_cache) {
                if (base + 16 > addr_begin) {
                    return IsWideQuery(location);
                }
            }
            return false;
        };
        if (addr_end > probe_first && addr_end - probe_first <= MaxProbes) {
            std::scoped_lock lock(cache_mutex);
            u64 cached_page = ~u64{0};
            ::Common::unordered_map<u32, QueryLocation>* contents = nullptr;
            for (u64 query_addr = probe_first; query_addr < addr_end; ++query_addr) {
                const u64 page = query_addr >> Core::DEVICE_PAGEBITS;
                if (page != cached_page) {
                    cached_page = page;
                    const auto it = cached_queries.find(page);
                    contents = it != cached_queries.end() ? &it->second : nullptr;
                }
                if (contents == nullptr) {
                    continue;
                }
                const auto query =
                    contents->find(static_cast<u32>(query_addr & Core::DEVICE_PAGEMASK));
                if (query == contents->end() || !overlaps(query_addr, query->second)) {
                    continue;
                }
                if constexpr (RETURNS_BOOL) {
                    if (func(query->second)) {
                        return;
                    }
                } else {
                    func(query->second);
                }
                if constexpr (remove_from_cache) {
                    contents->erase(query);
                }
            }
            return;
        }

        const u64 page_end = addr_end >> Core::DEVICE_PAGEBITS;
        std::scoped_lock lock(cache_mutex);
        for (u64 page = probe_first >> Core::DEVICE_PAGEBITS; page <= page_end; ++page) {
            const u64 page_start = page << Core::DEVICE_PAGEBITS;
            const auto& it = cached_queries.find(page);
            if (it == std::end(cached_queries)) {
                continue;
            }
            auto& contents = it->second;
            bool matched = false;
            for (auto& query : contents) {
                if (!overlaps(page_start + query.first, query.second)) {
                    continue;
                }
                matched = true;
                if constexpr (RETURNS_BOOL) {
                    if (func(query.second)) {
                        return;
                    }
                } else {
                    func(query.second);
                }
            }
            // Only pages with a query in the range: the scan above already found none elsewhere.
            if constexpr (remove_from_cache) {
                if (!matched) {
                    continue;
                }
                const auto in_range2 = [&](const std::pair<u32, QueryLocation>& pair) {
                    return overlaps(page_start + pair.first, pair.second);
                };
                erase_if(contents, in_range2);
            }
        }
    }

    using ContentCache = ::Common::unordered_map<u64, ::Common::unordered_map<u32, QueryLocation>>;

    // Caller holds cache_mutex. A wide report occupies [base, base + 16).
    // Payload writes replace only the bytes they touch. Explicit invalidation
    // retires the whole report, including the first eight bytes.
    void CancelPendingTimestamps(DAddr addr, u64 size, u64 field_offset = 0) {
        const auto end = addr + size;
        if (end <= field_offset) {
            return;
        }
        auto it = pending_timestamps.lower_bound(addr >= 15 ? addr - 15 : 0);
        while (it != pending_timestamps.end() && it->first < end - field_offset) {
            it = pending_timestamps.erase(it);
        }
        if (pending_timestamps.empty()) {
            has_pending_timestamps.store(false, std::memory_order_release);
        }
    }

    bool IsWideQuery(QueryLocation location);
    void InvalidateQuery(QueryLocation location);
    bool IsQueryDirty(QueryLocation location);
    bool SemiFlushQueryDirty(QueryLocation location);
    void RequestGuestHostSync();
    void UnregisterPending();
    /// Before a report's bytes go to guest memory: a download for a guest read still on its way
    /// would write the GPU's older copy over them later (as MemoryManager::Write).
    void FinishReads(DAddr address, size_t size);

    ::Common::unordered_map<u64, ::Common::unordered_map<u32, QueryLocation>> cached_queries;
    std::mutex cache_mutex;
    // Report base -> timestamp, protected by cache_mutex. Query slots can be reused
    // before WFI, so keep values independent of streamer-local query IDs.
    std::map<DAddr, u64> pending_timestamps;
    std::atomic_bool has_pending_timestamps{};
    struct PendingPage {
        std::array<u64, 4> mask{};
        std::array<u16, 256> slot_counts{};
        u32 page_count{};
    };
    std::mutex pending_reports_mutex;
    ::Common::unordered_map<DAddr, u32> pending_reports;
    ::Common::unordered_map<DAddr, PendingPage> pending_pages;
    std::atomic<u32> pending_total{0};

    struct QueryCacheBaseImpl;
    friend struct QueryCacheBaseImpl;
    friend RuntimeType;

    std::unique_ptr<QueryCacheBaseImpl> impl;
};

} // namespace VideoCommon
