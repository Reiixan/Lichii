// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <limits>
#include <map>
#include <type_traits>
#include <vector>

#include "common/common_types.h"

namespace VideoCommon {

/// Device pages whose guest memory lost the GPU's data (TextureCache::MarkStale), one bit each.
/// Mark and Clear call on_run(addr, size) for every run of pages whose state they changed.
class StalePages {
public:
    /// Device memory pages (Core::Memory::LICHII_PAGEBITS), not the texture cache's lookup pages.
    static constexpr u64 PAGE_BITS = 12;
    static constexpr u64 PAGE_SIZE = u64{1} << PAGE_BITS;

    /// Marks the pages wholly inside [addr, addr + size): a page shared with other data keeps
    /// that data's state.
    template <typename OnRun>
    void Mark(DAddr addr, u64 size, OnRun&& on_run) {
        const u64 first = (addr + PAGE_SIZE - 1) >> PAGE_BITS;
        const u64 end = (addr + size) >> PAGE_BITS;
        if (end <= first || end > MAX_PAGES) {
            return;
        }
        if (bits.size() * 64 < end) {
            bits.resize((end + 63) / 64);
        }
        Run<std::remove_reference_t<OnRun>> run{on_run};
        for (u64 page = first; page < end; ++page) {
            u64& word = bits[page / 64];
            const u64 bit = u64{1} << (page % 64);
            if ((word & bit) != 0) {
                run.Flush();
                continue;
            }
            word |= bit;
            ++count;
            run.Add(page);
        }
        run.Flush();
    }

    /// Clears every page [addr, addr + size) touches.
    template <typename OnRun>
    void Clear(DAddr addr, u64 size, OnRun&& on_run) {
        if (count == 0 || size == 0) {
            return;
        }
        const u64 first = addr >> PAGE_BITS;
        const u64 end = (std::min<u64>)((addr + size + PAGE_SIZE - 1) >> PAGE_BITS, bits.size() * 64);
        Run<std::remove_reference_t<OnRun>> run{on_run};
        for (u64 page = first; page < end;) {
            u64& word = bits[page / 64];
            if (word == 0 && page % 64 == 0) {
                run.Flush();
                page += 64;
                continue;
            }
            const u64 bit = u64{1} << (page % 64);
            if ((word & bit) != 0) {
                word &= ~bit;
                --count;
                run.Add(page);
            } else {
                run.Flush();
            }
            ++page;
        }
        run.Flush();
    }

    /// Whether every page [addr, addr + size) touches is marked.
    [[nodiscard]] bool IsAll(DAddr addr, u64 size) const {
        if (count == 0 || size == 0) {
            return false;
        }
        const u64 first = addr >> PAGE_BITS;
        const u64 end = (addr + size + PAGE_SIZE - 1) >> PAGE_BITS;
        if (end > bits.size() * 64) {
            return false;
        }
        for (u64 page = first; page < end;) {
            const u64 word = bits[page / 64];
            if (page % 64 == 0 && page + 64 <= end) {
                if (word != ~u64{0}) {
                    return false;
                }
                page += 64;
                continue;
            }
            if (((word >> (page % 64)) & 1) == 0) {
                return false;
            }
            ++page;
        }
        return true;
    }

    /// Whether any page [addr, addr + size) touches is marked.
    [[nodiscard]] bool Any(DAddr addr, u64 size) const {
        if (count == 0 || size == 0) {
            return false;
        }
        const u64 first = addr >> PAGE_BITS;
        const u64 end = (std::min<u64>)((addr + size + PAGE_SIZE - 1) >> PAGE_BITS, bits.size() * 64);
        for (u64 page = first; page < end; ++page) {
            if (((bits[page / 64] >> (page % 64)) & 1) != 0) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] u64 Count() const {
        return count;
    }

    /// Bounds the bitmap (1 TiB of device memory); the stand-in addresses of images without CPU
    /// backing lie far past it.
    static constexpr u64 MAX_PAGES = u64{1} << 28;

private:
    template <typename OnRun>
    struct Run {
        OnRun& on_run;
        u64 begin{};
        u64 pages{};

        void Add(u64 page) {
            if (pages == 0) {
                begin = page;
            }
            ++pages;
        }
        void Flush() {
            if (pages != 0) {
                on_run(begin << PAGE_BITS, pages << PAGE_BITS);
                pages = 0;
            }
        }
    };

    std::vector<u64> bits;
    u64 count{};
};

/// Device ranges holding native-order bytes: whole 4 KiB pages in a StalePages bitset, and
/// sub-page fragments in a sorted non-overlapping map so sub-page native writes keep provenance
/// without classifying neighboring bytes on the same page. A page's fastmem trap refcount is held
/// by either `full_pages` or `subpage_traps`, never both, so `on_run` stays balanced (+1 / -1).
class NativeOrderRanges {
public:
    static constexpr u64 PAGE_BITS = StalePages::PAGE_BITS;
    static constexpr u64 PAGE_SIZE = StalePages::PAGE_SIZE;

    template <typename OnRun>
    void Mark(DAddr addr, u64 size, OnRun&& on_run) {
        constexpr DAddr max_addr = StalePages::MAX_PAGES << PAGE_BITS;
        if (size == 0 || addr >= max_addr) {
            return;
        }
        const DAddr end = addr + (std::min<u64>)(size, max_addr - addr);
        const DAddr full_first = (addr + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        const DAddr full_end = end & ~(PAGE_SIZE - 1);

        if (full_first < full_end) {
            EraseSubpageRange(full_first, full_end);
            MarkFullPages(full_first, full_end, on_run);
        }
        if (addr < full_first) {
            MarkSubpage(addr, (std::min)(end, full_first), on_run);
        }
        if (full_end < end && full_end >= full_first) {
            MarkSubpage(full_end, end, on_run);
        }
    }

    template <typename OnRun>
    void Clear(DAddr addr, u64 size, OnRun&& on_run) {
        constexpr DAddr max_addr = StalePages::MAX_PAGES << PAGE_BITS;
        if (Empty() || size == 0 || addr >= max_addr) {
            return;
        }
        const DAddr end = addr + (std::min<u64>)(size, max_addr - addr);
        const DAddr first_page = addr & ~(PAGE_SIZE - 1);
        const DAddr last_page_end = (end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        const DAddr full_first = (addr + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        const DAddr full_end = end & ~(PAGE_SIZE - 1);

        if (full_first < full_end) {
            EraseSubpageRange(full_first, full_end);
            full_pages.Clear(full_first, full_end - full_first, on_run);
            subpage_traps.Clear(full_first, full_end - full_first, on_run);
        }
        if (addr < full_first || (full_first == full_end && first_page < last_page_end)) {
            const DAddr clear_end = (std::min)(end, first_page + PAGE_SIZE);
            ClearPartialPage(first_page, addr, clear_end, on_run);
        }
        if (full_end < end && full_end >= full_first && full_end != first_page) {
            ClearPartialPage(full_end, full_end, end, on_run);
        }
    }

    [[nodiscard]] bool Any(DAddr addr, u64 size) const {
        if (Empty() || size == 0 || addr > (std::numeric_limits<DAddr>::max)() - size) {
            return false;
        }
        if (full_pages.Any(addr, size)) {
            return true;
        }
        if (subpage_ranges.empty()) {
            return false;
        }
        const DAddr end = addr + size;
        const auto it = subpage_ranges.upper_bound(addr);
        if (it != subpage_ranges.begin() && std::prev(it)->second > addr) {
            return true;
        }
        return it != subpage_ranges.end() && it->first < end;
    }

    [[nodiscard]] bool Covers(DAddr addr, u64 size) const {
        constexpr DAddr max_addr = StalePages::MAX_PAGES << PAGE_BITS;
        if (Empty() || size == 0 || addr >= max_addr || size > max_addr - addr) {
            return false;
        }
        const DAddr end = addr + size;
        const DAddr full_first = (addr + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        const DAddr full_end = end & ~(PAGE_SIZE - 1);
        const auto subpage_covered = [&](DAddr seg_start, DAddr seg_end) {
            const DAddr page_addr = seg_start & ~(PAGE_SIZE - 1);
            if (full_pages.Any(page_addr, PAGE_SIZE)) {
                return true;
            }
            if (subpage_ranges.empty()) {
                return false;
            }
            const auto it = subpage_ranges.upper_bound(seg_start);
            return it != subpage_ranges.begin() && std::prev(it)->first <= seg_start &&
                   std::prev(it)->second >= seg_end;
        };
        if (addr < full_first && !subpage_covered(addr, (std::min)(end, full_first))) {
            return false;
        }
        if (full_first < full_end && !full_pages.IsAll(full_first, full_end - full_first)) {
            return false;
        }
        if (full_end < end && full_end >= full_first && !subpage_covered(full_end, end)) {
            return false;
        }
        return true;
    }

    [[nodiscard]] bool Empty() const {
        return full_pages.Count() == 0 && subpage_ranges.empty();
    }

private:
    template <typename OnRun>
    void MarkFullPages(DAddr full_first, DAddr full_end, OnRun& on_run) {
        if (subpage_traps.Count() == 0) {
            full_pages.Mark(full_first, full_end - full_first, on_run);
            return;
        }
        full_pages.Mark(full_first, full_end - full_first, [&](DAddr run_addr, u64 run_size) {
            DAddr batch_start = 0;
            u64 batch_size = 0;
            const auto flush = [&]() {
                if (batch_size != 0) {
                    on_run(batch_start, batch_size);
                    batch_size = 0;
                }
            };
            for (DAddr page = run_addr; page < run_addr + run_size; page += PAGE_SIZE) {
                bool had_trap = false;
                subpage_traps.Clear(page, PAGE_SIZE, [&](DAddr, u64) { had_trap = true; });
                if (had_trap) {
                    flush();
                } else {
                    if (batch_size == 0) {
                        batch_start = page;
                    }
                    batch_size += PAGE_SIZE;
                }
            }
            flush();
        });
    }

    template <typename OnRun>
    void MarkSubpage(DAddr frag_start, DAddr frag_end, OnRun& on_run) {
        if (frag_start >= frag_end) {
            return;
        }
        const DAddr page_addr = frag_start & ~(PAGE_SIZE - 1);
        if ((page_addr >> PAGE_BITS) >= StalePages::MAX_PAGES) {
            return;
        }
        if (full_pages.Any(page_addr, PAGE_SIZE)) {
            return;
        }
        const DAddr page_end = page_addr + PAGE_SIZE;
        DAddr merged_start = frag_start;
        DAddr merged_end = frag_end;
        auto it = subpage_ranges.lower_bound(frag_start);
        if (it != subpage_ranges.begin()) {
            const auto prev = std::prev(it);
            if (prev->first >= page_addr && prev->second >= merged_start) {
                merged_start = prev->first;
                merged_end = (std::max)(merged_end, prev->second);
                it = subpage_ranges.erase(prev);
            }
        }
        while (it != subpage_ranges.end() && it->first < page_end && it->first <= merged_end) {
            merged_end = (std::max)(merged_end, it->second);
            it = subpage_ranges.erase(it);
        }
        if (merged_start == page_addr && merged_end == page_end) {
            bool had_trap = false;
            subpage_traps.Clear(page_addr, PAGE_SIZE, [&](DAddr, u64) { had_trap = true; });
            full_pages.Mark(page_addr, PAGE_SIZE, [&](DAddr run_addr, u64 run_size) {
                if (!had_trap) {
                    on_run(run_addr, run_size);
                }
            });
            return;
        }
        subpage_ranges.emplace(merged_start, merged_end);
        subpage_traps.Mark(page_addr, PAGE_SIZE, on_run);
    }

    template <typename OnRun>
    void ClearPartialPage(DAddr page_addr, DAddr clear_start, DAddr clear_end, OnRun& on_run) {
        if (clear_start >= clear_end) {
            return;
        }
        const DAddr page_end = page_addr + PAGE_SIZE;
        if (full_pages.Any(page_addr, PAGE_SIZE)) {
            full_pages.Clear(page_addr, PAGE_SIZE, [](DAddr, u64) {});
            subpage_traps.Mark(page_addr, PAGE_SIZE, [](DAddr, u64) {});
            if (page_addr < clear_start) {
                subpage_ranges.emplace(page_addr, clear_start);
            }
            if (clear_end < page_end) {
                subpage_ranges.emplace(clear_end, page_end);
            }
            return;
        }
        if (!subpage_traps.Any(page_addr, PAGE_SIZE)) {
            return;
        }
        EraseSubpageRange(clear_start, clear_end);
        const auto next = subpage_ranges.lower_bound(page_addr);
        if (next == subpage_ranges.end() || next->first >= page_end) {
            subpage_traps.Clear(page_addr, PAGE_SIZE, on_run);
        }
    }

    void EraseSubpageRange(DAddr clear_start, DAddr clear_end) {
        if (subpage_ranges.empty() || clear_start >= clear_end) {
            return;
        }
        auto it = subpage_ranges.lower_bound(clear_start);
        if (it != subpage_ranges.begin()) {
            const auto prev = std::prev(it);
            if (prev->second > clear_start) {
                const DAddr prev_end = prev->second;
                prev->second = clear_start;
                if (prev_end > clear_end) {
                    subpage_ranges.emplace(clear_end, prev_end);
                    return;
                }
            }
        }
        while (it != subpage_ranges.end() && it->first < clear_end) {
            const DAddr seg_end = it->second;
            it = subpage_ranges.erase(it);
            if (seg_end > clear_end) {
                subpage_ranges.emplace(clear_end, seg_end);
                break;
            }
        }
    }

    StalePages full_pages;
    StalePages subpage_traps;
    std::map<DAddr, DAddr> subpage_ranges;
};

} // namespace VideoCommon
