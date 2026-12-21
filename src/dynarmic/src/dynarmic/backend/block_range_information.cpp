// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/block_range_information.h"

#include <algorithm>
#include <utility>

#include <boost/icl/interval_set.hpp>
#include "common/common_types.h"
#include "common/container/unordered_set.h"

namespace Dynarmic::Backend {

template<typename P>
void BlockRangeInformation<P>::AddRange(boost::icl::discrete_interval<P> range, IR::LocationDescriptor location) {
    if (boost::icl::is_empty(range)) {
        return;
    }
    const P first = boost::icl::first(range);
    const P last = boost::icl::last(range);
    const P first_page = first >> PageBits;
    const P last_page = last >> PageBits;
    const Range entry{first, last, location};
    if (last_page - first_page >= MaxPagesPerRange) {
        large_ranges.push_back(entry);
        return;
    }
    for (P page = first_page;; ++page) {
        page_buckets[page].push_back(entry);
        if (page == last_page) {
            break;
        }
    }
}

template<typename P>
void BlockRangeInformation<P>::ClearCache() {
    page_buckets.clear();
    large_ranges.clear();
}

template<typename P>
void BlockRangeInformation<P>::EraseFromOtherPages(const std::vector<std::pair<Range, P>>& erased) {
    if (erased.empty()) {
        return;
    }
    if (erased.size() == 1) {
        const auto& [range, already_erased_page] = erased[0];
        const P first_page = range.first >> PageBits;
        const P last_page = range.last >> PageBits;
        for (P page = first_page;; ++page) {
            if (page != already_erased_page) {
                if (auto it = page_buckets.find(page); it != page_buckets.end()) {
                    auto& vec = it->second;
                    std::erase_if(vec, [&](const Range& entry) { return entry == range; });
                    if (vec.empty()) {
                        page_buckets.erase(it);
                    }
                }
            }
            if (page == last_page) {
                break;
            }
        }
        return;
    }

    struct RangeHash {
        size_t operator()(const Range& r) const noexcept {
            size_t seed = 0;
            ::Common::HashCombine(seed, r.first);
            ::Common::HashCombine(seed, r.last);
            ::Common::HashCombine(seed, r.location.Value());
            return seed;
        }
    };

    ::Common::unordered_set<Range, RangeHash> removed;
    removed.reserve(erased.size());
    ::Common::unordered_set<P> affected_pages;
    for (const auto& [range, already_erased_page] : erased) {
        removed.insert(range);
        const P first_page = range.first >> PageBits;
        const P last_page = range.last >> PageBits;
        for (P page = first_page;; ++page) {
            if (page != already_erased_page) {
                affected_pages.insert(page);
            }
            if (page == last_page) {
                break;
            }
        }
    }

    for (P page : affected_pages) {
        if (auto it = page_buckets.find(page); it != page_buckets.end()) {
            auto& vec = it->second;
            std::erase_if(vec, [&](const Range& entry) { return removed.contains(entry); });
            if (vec.empty()) {
                page_buckets.erase(it);
            }
        }
    }
}

template<typename P>
::Common::unordered_set<IR::LocationDescriptor> BlockRangeInformation<P>::InvalidateRanges(const boost::icl::interval_set<P>& invalidated) {
    ::Common::unordered_set<IR::LocationDescriptor> erase_locations;
    if ((page_buckets.empty() && large_ranges.empty()) || invalidated.empty()) {
        return erase_locations;
    }

    // Fast path for single-page invalidations (e.g. IC IVAU on a 64-byte cache line):
    // one hash lookup and zero heap allocations on a miss.
    if (invalidated.iterative_size() == 1) {
        const auto& iv = *invalidated.begin();
        if (boost::icl::is_empty(iv)) {
            return erase_locations;
        }
        const P first = boost::icl::first(iv);
        const P last = boost::icl::last(iv);
        const P first_page = first >> PageBits;
        const P last_page = last >> PageBits;
        if (first_page == last_page) {
            if (auto it = page_buckets.find(first_page); it != page_buckets.end()) {
                std::vector<std::pair<Range, P>> cross_page_erased;
                auto& vec = it->second;
                std::erase_if(vec, [&](const Range& range) {
                    if (range.first <= last && first <= range.last) {
                        erase_locations.insert(range.location);
                        if ((range.first >> PageBits) != (range.last >> PageBits)) {
                            cross_page_erased.emplace_back(range, first_page);
                        }
                        return true;
                    }
                    return false;
                });
                if (vec.empty()) {
                    page_buckets.erase(it);
                }
                EraseFromOtherPages(cross_page_erased);
            }
            if (!large_ranges.empty()) {
                std::erase_if(large_ranges, [&](const Range& range) {
                    if (range.first <= last && first <= range.last) {
                        erase_locations.insert(range.location);
                        return true;
                    }
                    return false;
                });
            }
            return erase_locations;
        }
    }

    struct Interval {
        P first;
        P last;
        P first_page;
        P last_page;
    };
    std::vector<Interval> intervals;
    intervals.reserve(invalidated.iterative_size());
    const size_t bucket_count = page_buckets.size();
    size_t total_pages = 0;
    for (const auto& iv : invalidated) {
        if (boost::icl::is_empty(iv)) {
            continue;
        }
        const P first = boost::icl::first(iv);
        const P last = boost::icl::last(iv);
        const P first_page = first >> PageBits;
        const P last_page = last >> PageBits;
        intervals.push_back({first, last, first_page, last_page});
        if (total_pages <= bucket_count) {
            const P span = last_page - first_page;
            if (span >= bucket_count - total_pages) {
                total_pages = bucket_count + 1;
            } else {
                total_pages += static_cast<size_t>(span) + 1;
            }
        }
    }
    if (intervals.empty()) {
        return erase_locations;
    }

    if (!page_buckets.empty()) {
        std::vector<std::pair<Range, P>> cross_page_erased;
        if (total_pages <= bucket_count) {
            for (const Interval& iv : intervals) {
                for (P page = iv.first_page;; ++page) {
                    if (auto it = page_buckets.find(page); it != page_buckets.end()) {
                        auto& vec = it->second;
                        std::erase_if(vec, [&](const Range& range) {
                            if (range.first <= iv.last && iv.first <= range.last) {
                                erase_locations.insert(range.location);
                                if ((range.first >> PageBits) != (range.last >> PageBits)) {
                                    cross_page_erased.emplace_back(range, page);
                                }
                                return true;
                            }
                            return false;
                        });
                        if (vec.empty()) {
                            page_buckets.erase(it);
                        }
                    }
                    if (page == iv.last_page) {
                        break;
                    }
                }
            }
        } else {
            std::vector<P> empty_pages;
            for (auto& [page, vec] : page_buckets) {
                const auto first_iv = std::lower_bound(
                    intervals.begin(), intervals.end(), page,
                    [](const Interval& iv, P p) { return iv.last_page < p; });
                if (first_iv == intervals.end() || first_iv->first_page > page) {
                    continue;
                }
                std::erase_if(vec, [&](const Range& range) {
                    for (auto iv = first_iv; iv != intervals.end() && iv->first_page <= page; ++iv) {
                        if (range.first <= iv->last && iv->first <= range.last) {
                            erase_locations.insert(range.location);
                            if ((range.first >> PageBits) != (range.last >> PageBits)) {
                                cross_page_erased.emplace_back(range, page);
                            }
                            return true;
                        }
                    }
                    return false;
                });
                if (vec.empty()) {
                    empty_pages.push_back(page);
                }
            }
            for (P page : empty_pages) {
                page_buckets.erase(page);
            }
        }

        EraseFromOtherPages(cross_page_erased);
    }

    if (!large_ranges.empty()) {
        std::erase_if(large_ranges, [&](const Range& range) {
            const auto first_iv = std::lower_bound(
                intervals.begin(), intervals.end(), range.first,
                [](const Interval& iv, P addr) { return iv.last < addr; });
            if (first_iv != intervals.end() && first_iv->first <= range.last) {
                erase_locations.insert(range.location);
                return true;
            }
            return false;
        });
    }
    return erase_locations;
}

template class BlockRangeInformation<u32>;
template class BlockRangeInformation<u64>;

}  // namespace Dynarmic::Backend
