// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <utility>
#include <vector>

#include <boost/icl/interval_set.hpp>
#include "common/container/unordered_map.h"
#include "common/container/unordered_set.h"

#include "dynarmic/ir/location_descriptor.h"

namespace Dynarmic::Backend {

template<typename P>
class BlockRangeInformation {
public:
    void AddRange(boost::icl::discrete_interval<P> range, IR::LocationDescriptor location);
    void ClearCache();
    ::Common::unordered_set<IR::LocationDescriptor> InvalidateRanges(const boost::icl::interval_set<P>& invalidated);

private:
    static constexpr unsigned PageBits = 12;
    static constexpr P MaxPagesPerRange = 64;

    /// The guest code [first, last] a block was translated from, bucketed by 4 KiB page.
    /// Keeps per-block overhead low while making frequent IC IVAU cache-line invalidations O(1).
    struct Range {
        P first;
        P last;
        IR::LocationDescriptor location;

        bool operator==(const Range&) const = default;
    };

    void EraseFromOtherPages(const std::vector<std::pair<Range, P>>& erased);

    ::Common::unordered_map<P, std::vector<Range>> page_buckets;
    /// Fallback for oversized ranges (e.g. a block crossing a canonical PC boundary) so AddRange
    /// never expands across an unbounded number of pages.
    std::vector<Range> large_ranges;
};

}  // namespace Dynarmic::Backend
