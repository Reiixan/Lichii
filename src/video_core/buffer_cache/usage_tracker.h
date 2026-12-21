// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <span>
#include <utility>
#include <vector>

#include "common/alignment.h"
#include "common/common_types.h"
#include "common/logging.h"
#include "video_core/nx2_backx.h"
#include "video_core/nx2_perf.h"

namespace VideoCommon {

class UsageTracker {
    // PAGE_SHIFT is a macro on FreeBSD
    static constexpr size_t BUFFER_BYTES_PER_BITSHIFT = 6;
    static constexpr size_t BUFFER_PAGE_SHIFT = 6 + BUFFER_BYTES_PER_BITSHIFT;
    static constexpr size_t BUFFER_PAGE_BYTES = 1 << BUFFER_PAGE_SHIFT;
    static constexpr size_t BLOCK_WORDS_SHIFT = 6; // 64 u64 words (256 KiB) per dirty_blocks bit
    static constexpr size_t BLOCK_WORDS = size_t{1} << BLOCK_WORDS_SHIFT;
    static constexpr size_t RECENT_SLOTS = 16;
    static constexpr size_t SMALL_DIRTY_PAGES = 32;

    struct RecentEntry {
        u64 offset{~u64{0}};
        u64 size{};
        u32 gen{};
    };

public:
    UsageTracker() = default;

    explicit UsageTracker(size_t size) {
        EnsureSize(size);
    }

    void EnsureSize(size_t size) {
        const size_t num_pages = (size >> BUFFER_PAGE_SHIFT) + 1;
        if (pages.size() < num_pages) {
            pages.resize(num_pages, 0ULL);
            const size_t num_blocks = (num_pages + BLOCK_WORDS - 1) >> BLOCK_WORDS_SHIFT;
            const size_t num_block_words = (num_blocks + 63) >> 6;
            if (dirty_blocks.size() < num_block_words) {
                dirty_blocks.resize(num_block_words, 0ULL);
            }
        }
    }

    [[nodiscard]] bool IsTracked() const noexcept {
        return tracked;
    }

    void Reset() noexcept {
        if (!tracked) {
            return;
        }
        tracked = false;
        if (!dirty_overflow) {
            for (u8 i = 0; i < small_dirty_count; ++i) {
                pages[small_dirty[i]] = 0ULL;
            }
            small_dirty_count = 0;
        } else {
            // Clear only 64-word blocks that were actually written into pages[].
            const size_t num_pages = pages.size();
            for (size_t bw = dirty_word_begin; bw < dirty_word_end; ++bw) {
                u64 bits = dirty_blocks[bw];
                if (bits == 0) {
                    continue;
                }
                dirty_blocks[bw] = 0;
                while (bits != 0) {
                    const size_t bit = static_cast<size_t>(std::countr_zero(bits));
                    bits &= bits - 1;
                    const size_t block = (bw << 6) | bit;
                    const size_t start = block << BLOCK_WORDS_SHIFT;
                    const size_t end = (std::min)(start + BLOCK_WORDS, num_pages);
                    std::fill(pages.begin() + static_cast<std::ptrdiff_t>(start),
                              pages.begin() + static_cast<std::ptrdiff_t>(end), 0ULL);
                }
            }
            dirty_word_begin = 0;
            dirty_word_end = 0;
            small_dirty_count = 0;
            dirty_overflow = false;
        }
        if (BackX::g_verify && std::ranges::any_of(pages, [](u64 word) { return word != 0; })) {
            BackX::Mismatch("usage tracker word set outside the tracked extent", dirty_word_begin,
                            dirty_word_end);
            std::ranges::fill(pages, 0ULL);
            std::ranges::fill(dirty_blocks, 0ULL);
        }
        if (++recent_gen == 0) [[unlikely]] {
            recent_gen = 1;
            for (RecentEntry& entry : recent) {
                entry.gen = 0;
            }
        }
        full_begin = 0;
        full_end = 0;
    }

    void Track(u64 offset, u64 size) noexcept {
        if (size == 0) [[unlikely]] {
            return;
        }
        // Tracking is idempotent until Reset: skip ranges tracked just before. Draws bind the
        // same (often multi-megabyte) storage buffers again and again, and each Track wrote a
        // word per 4 KiB of the range.
        const size_t rslot = ((offset >> 6) ^ (size >> 6)) & (RECENT_SLOTS - 1);
        RecentEntry& entry = recent[rslot];
        if (entry.gen == recent_gen && entry.offset == offset && entry.size == size) [[likely]] {
            return;
        }
        const size_t page = offset >> BUFFER_PAGE_SHIFT;
        const size_t offset_end = offset + size;
        const size_t last_page = (offset_end - 1) >> BUFFER_PAGE_SHIFT;
        if (full_end != 0 && page >= full_begin && last_page < full_end) [[likely]] {
            return;
        }
        tracked = true;
        entry = {offset, size, recent_gen};
        const size_t page_end = offset_end >> BUFFER_PAGE_SHIFT;
        if (page_end < page || page_end >= pages.size()) {
            return;
        }
        if (page == page_end) {
            TrackPage(page, offset, size);
            return;
        }
        const bool start_aligned = (offset & (BUFFER_PAGE_BYTES - 1)) == 0;
        const size_t fill_start = start_aligned ? page : page + 1;
        if (!start_aligned) {
            TrackPage(page, offset, size);
        }
        FillPages(fill_start, page_end);
        const size_t tail = offset_end & (BUFFER_PAGE_BYTES - 1);
        if (tail != 0) {
            TrackPage(page_end, offset_end - tail, tail);
        }
    }

    [[nodiscard]] bool IsUsed(u64 offset, u64 size) const noexcept {
        if (!tracked || size == 0) {
            return false;
        }
        const size_t page = offset >> BUFFER_PAGE_SHIFT;
        const size_t page_end = (offset + size) >> BUFFER_PAGE_SHIFT;
        if (page_end < page || page_end >= pages.size()) {
            return false;
        }
        const size_t last_page = (offset + size - 1) >> BUFFER_PAGE_SHIFT;
        if (full_begin < full_end && page < full_end && last_page >= full_begin) {
            return true;
        }
        if (IsPageUsed(page, offset, size)) {
            return true;
        }
        for (size_t i = page + 1; i < page_end; i++) {
            if (pages[i] != 0) {
                return true;
            }
        }
        const size_t offset_end = offset + size;
        const size_t offset_end_page_aligned = Common::AlignDown(offset_end, BUFFER_PAGE_BYTES);
        return IsPageUsed(page_end, offset_end_page_aligned, offset_end - offset_end_page_aligned);
    }

    [[nodiscard]] std::span<const u64> Pages() const noexcept {
        if (full_begin < full_end) {
            MaterializeRange(full_begin, full_end);
        }
        return pages;
    }

private:
    void SpillSmallDirty() const noexcept {
        if (dirty_overflow) {
            return;
        }
        dirty_overflow = true;
        for (u8 i = 0; i < small_dirty_count; ++i) {
            MarkBlockDirty(small_dirty[i]);
        }
        small_dirty_count = 0;
    }

#ifdef _MSC_VER
    __forceinline
#endif
    void MarkPageDirty(size_t page) const noexcept {
        if (!dirty_overflow) {
            if (small_dirty_count < SMALL_DIRTY_PAGES) {
                small_dirty[small_dirty_count++] = static_cast<u32>(page);
                return;
            }
            SpillSmallDirty();
        }
        MarkBlockDirty(page);
    }

    void MarkBlockDirty(size_t word_index) const noexcept {
        const size_t block = word_index >> BLOCK_WORDS_SHIFT;
        const size_t bw = block >> 6;
        dirty_blocks[bw] |= u64{1} << (block & 63);
        dirty_word_begin = dirty_word_end == 0 ? bw : (std::min)(dirty_word_begin, bw);
        dirty_word_end = (std::max)(dirty_word_end, bw + 1);
    }

    void MaterializeRange(size_t begin, size_t end) const noexcept {
        if (begin >= end) {
            return;
        }
        SpillSmallDirty();
        std::fill(pages.begin() + static_cast<std::ptrdiff_t>(begin),
                  pages.begin() + static_cast<std::ptrdiff_t>(end), ~u64{0});
        const size_t first_block = begin >> BLOCK_WORDS_SHIFT;
        const size_t last_block = (end - 1) >> BLOCK_WORDS_SHIFT;
        for (size_t block = first_block; block <= last_block; ++block) {
            const size_t bw = block >> 6;
            dirty_blocks[bw] |= u64{1} << (block & 63);
            dirty_word_begin = dirty_word_end == 0 ? bw : (std::min)(dirty_word_begin, bw);
            dirty_word_end = (std::max)(dirty_word_end, bw + 1);
        }
    }

    void FillPages(size_t begin, size_t end) noexcept {
        if (begin >= end) {
            return;
        }
        // Keep the widest contiguous all-ones run [full_begin, full_end) implicitly without
        // touching pages[] or Reset(). Disjoint smaller runs materialize into pages[].
        if (full_end == 0) {
            full_begin = begin;
            full_end = end;
            return;
        }
        if (end < full_begin || begin > full_end) {
            if (end - begin > full_end - full_begin) {
                MaterializeRange(full_begin, full_end);
                full_begin = begin;
                full_end = end;
            } else {
                MaterializeRange(begin, end);
            }
            return;
        }
        full_begin = (std::min)(begin, full_begin);
        full_end = (std::max)(end, full_end);
    }

#ifdef _MSC_VER
    __forceinline
#endif
    void TrackPage(u64 page, u64 offset, u64 size) noexcept {
        if (size == 0) {
            return;
        }
        if (page >= full_begin && page < full_end) {
            return;
        }
        const size_t offset_in_page = offset & (BUFFER_PAGE_BYTES - 1);
        const size_t first_bit = offset_in_page >> BUFFER_BYTES_PER_BITSHIFT;
        const size_t bytes = (std::min<size_t>)(size, BUFFER_PAGE_BYTES - offset_in_page);
        const size_t last_bit = (offset_in_page + bytes - 1) >> BUFFER_BYTES_PER_BITSHIFT;
        const size_t num_bits = last_bit - first_bit + 1;
        const u64 mask = ~u64{0} >> (64 - num_bits);
        const u64 bits = mask << first_bit;
        const u64 prev = pages[page];
        if ((prev & bits) != bits) {
            pages[page] = prev | bits;
            if (prev == 0) {
                MarkPageDirty(static_cast<size_t>(page));
            }
        }
    }

    bool IsPageUsed(u64 page, u64 offset, u64 size) const noexcept {
        if (size == 0) {
            return false;
        }
        const size_t offset_in_page = offset & (BUFFER_PAGE_BYTES - 1);
        const size_t first_bit = offset_in_page >> BUFFER_BYTES_PER_BITSHIFT;
        const size_t bytes = (std::min<size_t>)(size, BUFFER_PAGE_BYTES - offset_in_page);
        const size_t last_bit = (offset_in_page + bytes - 1) >> BUFFER_BYTES_PER_BITSHIFT;
        const size_t num_bits = last_bit - first_bit + 1;
        const u64 mask = ~u64{0} >> (64 - num_bits);
        const u64 mask2 = mask << first_bit;
        return (pages[page] & mask2) != 0;
    }

private:
    mutable std::vector<u64> pages;
    mutable std::vector<u64> dirty_blocks;
    mutable size_t dirty_word_begin{};
    mutable size_t dirty_word_end{};
    mutable std::array<u32, SMALL_DIRTY_PAGES> small_dirty{};
    mutable u8 small_dirty_count{};
    mutable bool dirty_overflow{};
    /// Direct-mapped recent ranges, generation-stamped so Reset() avoids clearing the array.
    std::array<RecentEntry, RECENT_SLOTS> recent{};
    u32 recent_gen{1};
    /// Implicit all-ones page run [full_begin, full_end); zero writes on Track and Reset.
    size_t full_begin{};
    size_t full_end{};
    bool tracked{};
};

} // namespace VideoCommon
