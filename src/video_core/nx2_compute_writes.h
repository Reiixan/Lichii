// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <span>
#include <utility>

#include "common/common_types.h"
#include "shader_recompiler/shader_info.h"

namespace VideoCommon::Nx2ComputeWrites {

static constexpr size_t MaxWrittenSsbos = 16;
static constexpr size_t MaxNullPointerSlots = 8;
static constexpr size_t TableSets = 2048;
static constexpr size_t TableWays = 2;

struct WrittenSsboSlot {
    u8 cbuf_index{};
    u16 cbuf_offset{};
    u32 indirect_offset{~0U};
    Shader::StorageWriteExtent write_extent{};
};

struct NullPointerSlot {
    u8 cbuf_index{};
    u16 cbuf_offset{};
};

struct Schema {
    u64 address_space{};
    u64 code_addr{};
    u64 generation{};
    bool placeable{};
    u8 count{};
    u8 null_count{};
    std::array<WrittenSsboSlot, MaxWrittenSsbos> slots{};
    std::array<NullPointerSlot, MaxNullPointerSlots> null_slots{};
};

struct Slot {
    std::atomic<u32> seq{0};
    Schema data{};
};

struct Table {
    std::atomic<u64> generation{1};
    std::array<std::array<Slot, TableWays>, TableSets> sets{};
};

[[nodiscard]] inline Table& GetTable() {
    static Table table;
    return table;
}

[[nodiscard]] inline u64 Generation() noexcept {
    return GetTable().generation.load(std::memory_order_acquire);
}

inline void InvalidateAll() noexcept {
    GetTable().generation.fetch_add(1, std::memory_order_release);
}

[[nodiscard]] inline size_t SetIndex(u64 address_space, u64 code_addr) noexcept {
    const u64 h = (code_addr ^ (address_space * 0x9E3779B97F4A7C15ULL)) * 0xBF58476D1CE4E5B9ULL;
    return static_cast<size_t>((h >> 32) & (TableSets - 1));
}

inline void Publish(u64 address_space, u64 code_addr, const Shader::Info& info,
                    std::span<const std::pair<u32, u32>> null_pointer_slots) noexcept {
    Schema schema{};
    schema.address_space = address_space;
    schema.code_addr = code_addr;
    schema.generation = Generation();
    bool ok = null_pointer_slots.size() <= MaxNullPointerSlots && !info.stores_global_memory &&
              std::ranges::none_of(info.image_buffer_descriptors,
                                   &Shader::ImageBufferDescriptor::is_written);
    if (ok) {
        for (const auto& [cbuf_index, cbuf_offset] : null_pointer_slots) {
            if (cbuf_index >= 8 || cbuf_offset > 0xffffU) {
                ok = false;
                break;
            }
            schema.null_slots[schema.null_count++] = NullPointerSlot{
                .cbuf_index = static_cast<u8>(cbuf_index),
                .cbuf_offset = static_cast<u16>(cbuf_offset),
            };
        }
    }
    if (ok) {
        for (const auto& desc : info.storage_buffers_descriptors) {
            if (!desc.is_written) {
                continue;
            }
            if (desc.count != 1 || desc.cbuf_index >= 8 || schema.count >= MaxWrittenSsbos) {
                ok = false;
                break;
            }
            schema.slots[schema.count++] = WrittenSsboSlot{
                .cbuf_index = static_cast<u8>(desc.cbuf_index),
                .cbuf_offset = static_cast<u16>(desc.cbuf_offset),
                .indirect_offset = desc.indirect_offset,
                .write_extent = desc.write_extent,
            };
        }
    }
    schema.placeable = ok;

    auto& set = GetTable().sets[SetIndex(address_space, code_addr)];
    size_t target = 0;
    for (size_t w = 0; w < TableWays; ++w) {
        const Schema& cur = set[w].data;
        if (cur.generation != schema.generation ||
            (cur.address_space == address_space && cur.code_addr == code_addr)) {
            target = w;
            break;
        }
        target = (w + 1) % TableWays;
    }
    Slot& slot = set[target];
    const u32 seq = slot.seq.load(std::memory_order_relaxed);
    slot.seq.store(seq + 1, std::memory_order_release);
    slot.data = schema;
    slot.seq.store(seq + 2, std::memory_order_release);
}

[[nodiscard]] inline bool Lookup(u64 address_space, u64 code_addr, Schema& out) noexcept {
    const u64 gen = Generation();
    const auto& set = GetTable().sets[SetIndex(address_space, code_addr)];
    for (size_t w = 0; w < TableWays; ++w) {
        const Slot& slot = set[w];
        const u32 seq0 = slot.seq.load(std::memory_order_acquire);
        if ((seq0 & 1U) != 0) {
            continue;
        }
        const Schema copy = slot.data;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (slot.seq.load(std::memory_order_relaxed) != seq0) {
            continue;
        }
        if (copy.generation == gen && copy.address_space == address_space &&
            copy.code_addr == code_addr) {
            out = copy;
            return true;
        }
    }
    return false;
}

} // namespace VideoCommon::Nx2ComputeWrites
