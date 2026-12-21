// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "dynarmic/frontend/A64/static_plan.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <set>

namespace Dynarmic::A64 {
namespace {

using Text = std::span<const std::uint32_t>;
constexpr std::size_t MaxBlocks = 262144;
constexpr std::size_t MaxBlockWords = 256;
constexpr std::size_t MaxProbeWords = 16 * 1024 * 1024;

struct Successors {
    std::int64_t target = -1;
    std::int64_t continuation = -1;
};

std::int32_t Displacement(std::uint32_t immediate, unsigned bits) {
    return static_cast<std::int32_t>(immediate << (32 - bits)) >> (32 - bits);
}

bool IsReturn(std::uint32_t op) {
    return (op & 0xfffffc1f) == 0xd65f0000 || (op & 0xfffffbff) == 0xd65f0bff;
}

std::optional<Successors> FindExit(Text text, std::size_t start) {
    const auto length = std::min(MaxBlockWords, text.size() - start);
    for (std::size_t i = start; i < start + length; ++i) {
        const auto pc = static_cast<std::int64_t>(i);
        const auto op = text[i];
        if ((op & 0x7c000000) == 0x14000000) {
            const bool link = (op >> 31) != 0;
            return Successors{pc + Displacement(op, 26), link ? pc + 1 : -1};
        }
        if ((op & 0xff000010) == 0x54000000) {
            const bool always = (op & 0xe) == 0xe;
            return Successors{pc + Displacement(op >> 5, 19), always ? -1 : pc + 1};
        }
        if ((op & 0x7c000000) == 0x34000000) {
            const bool test_bit = (op & 0x02000000) != 0;
            return Successors{pc + Displacement(op >> 5, test_bit ? 14 : 19), pc + 1};
        }
        const bool authenticated_branch = (op & 0xfedff800) == 0xd61f0800 &&
                                          ((op & 0x01000000) != 0 || (op & 31) == 31);
        if (authenticated_branch) {
            const bool link = (op & 0x00200000) != 0;
            return Successors{.continuation = link ? pc + 1 : -1};
        }
        const bool blr = (op & 0xfffffc1f) == 0xd63f0000;
        const bool isb = (op & 0xfffff0ff) == 0xd50330df;
        if (blr || isb) {
            return Successors{.continuation = pc + 1};
        }
        const bool writes_fpcr = (op & 0xffffffe0) == 0xd51b4400;
        const bool svc = (op & 0xffe0001f) == 0xd4000001;
        if ((op & 0xfffffc1f) == 0xd61f0000 || IsReturn(op) || writes_fpcr || svc) {
            return Successors{};
        }
        if ((op & 0x1c000000) == 0 || op == 0xffffffff ||
            (op & 0xfe000000) == 0x54000000 || (op & 0xfe000000) == 0xd6000000 ||
            (op & 0xff000000) == 0xd4000000) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> FunctionRoot(Text text, std::size_t i) {
    const auto op = text[i];
    const bool pushes_frame = (op & 0xffe0ffff) == 0xa9a07bfd;
    const bool allocates_stack = (op & 0xffc03fff) == 0xd10003ff && op != 0xd10003ff;
    if ((!pushes_frame && !allocates_stack) || i == 0 || i + 1 == text.size()) {
        return std::nullopt;
    }
    const auto next = text[i + 1];
    if (pushes_frame ? next != 0x910003fd : (next & 0xffe07fff) != 0xa9007bfd) {
        return std::nullopt;
    }
    if (text[i - 1] == 0xd503233f || text[i - 1] == 0xd503237f) {
        --i;
    }
    if (i != 0 && (text[i - 1] == 0xd503245f || text[i - 1] == 0xd50324df)) {
        --i;
    }
    if (i != 0) {
        const auto previous = text[i - 1];
        if (previous == 0 || previous == 0xd503201f || IsReturn(previous) ||
            (previous & 0xffe0001f) == 0xd4200000 || (previous & 0xfffffc1f) == 0xd61f0000) {
            return i;
        }
    }
    return std::nullopt;
}

}  // namespace

std::vector<std::uint32_t> PlanStaticBlocks(Text text, std::size_t max_blocks) {
    const auto limit = std::min({max_blocks, text.size(), MaxBlocks});
    if (limit == 0 || text.size() > std::numeric_limits<std::uint32_t>::max()) {
        return {};
    }

    std::set<std::uint32_t> visited;
    std::vector<std::uint32_t> queue;
    std::vector<std::uint32_t> blocks;
    const auto enqueue = [&](std::int64_t index) {
        if (index >= 0 && index < static_cast<std::int64_t>(text.size())) {
            const auto word = static_cast<std::uint32_t>(index);
            if (visited.insert(word).second) {
                queue.push_back(word);
            }
        }
    };
    const auto explore = [&](std::size_t root) {
        queue.clear();
        enqueue(static_cast<std::int64_t>(root));
        for (std::size_t i = 0; i < queue.size() && blocks.size() < limit; ++i) {
            if (const auto exit = FindExit(text, queue[i])) {
                blocks.push_back(queue[i]);
                enqueue(exit->target);
                enqueue(exit->continuation);
            }
        }
    };

    explore(0);
    constexpr std::size_t Regions = 32;
    const auto stride = (text.size() - 1) / Regions + 1;
    const auto probes = std::min(stride, MaxProbeWords / Regions);
    for (std::size_t offset = 0; offset < probes; ++offset) {
        for (std::size_t i = offset; i < text.size(); i += stride) {
            if (blocks.size() == limit || visited.size() >= 4 * limit + Regions) {
                return blocks;
            }
            if (const auto root = FunctionRoot(text, i)) {
                explore(*root);
            }
        }
    }
    return blocks;
}

}  // namespace Dynarmic::A64
