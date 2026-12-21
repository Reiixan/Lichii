// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstring>
#include <span>
#include <vector>

#include "common/alignment.h"
#include "common/common_types.h"
#include "common/div_ceil.h"
#include "common/assert.h"
#include "core/memory.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"

namespace VideoCommon {

template <typename T, typename Id = u32>
class DescriptorTable {
public:
    struct Snapshot {
        std::vector<std::pair<u32, u32>> runs;
        std::vector<T> entries;
        bool valid{};
    };

    void CaptureSnapshot(std::span<u32> indices, Snapshot& snapshot) const {
        if (indices.size() > 1 && !std::ranges::is_sorted(indices)) {
            std::ranges::sort(indices);
        }
        const auto duplicates = std::ranges::unique(indices);
        snapshot.runs.clear();
        snapshot.entries.clear();
        snapshot.valid = !invalidated;
        for (const u32 index : std::span{indices.begin(), duplicates.begin()}) {
            if (!ContainsIndex(index)) {
                continue;
            }
            if (!HasRead(index)) {
                snapshot.valid = false;
                return;
            }
            if (!snapshot.runs.empty() &&
                snapshot.runs.back().first + snapshot.runs.back().second == index) {
                ++snapshot.runs.back().second;
            } else {
                snapshot.runs.emplace_back(index, 1);
            }
            snapshot.entries.push_back(descriptors[index]);
        }
    }

    template <class MemoryManager>
    [[nodiscard]] const u8* GetPagePointer(const MemoryManager& gpu_memory,
                                           GPUVAddr gpu_addr) const noexcept {
        if constexpr (requires { gpu_memory.HostPointerSerial(); }) {
            const u64 host_serial = gpu_memory.HostPointerSerial();
            const void* const mem_id = static_cast<const void*>(&gpu_memory);
            if (host_serial != cached_host_serial || mem_id != cached_memory) [[unlikely]] {
                ResetHostPageCache(mem_id, host_serial);
            }
            const size_t page_offset = static_cast<size_t>(gpu_addr & Core::Memory::LICHII_PAGEMASK);
            const size_t page_idx =
                static_cast<size_t>((gpu_addr >> Core::Memory::LICHII_PAGEBITS) - base_page);
            if (page_idx < host_pages.size()) [[likely]] {
                const u8* page = host_pages[page_idx];
                if (page == UnresolvedPage()) [[unlikely]] {
                    page = gpu_memory.GetPointer(gpu_addr &
                                                 ~GPUVAddr{Core::Memory::LICHII_PAGEMASK});
                    host_pages[page_idx] = page;
                }
                return page != nullptr ? page + page_offset : nullptr;
            }
            return gpu_memory.GetPointer(gpu_addr);
        } else {
            return gpu_memory.GetPointer(gpu_addr);
        }
    }

    template <class MemoryManager>
    [[nodiscard]] bool MatchesSnapshot(const MemoryManager& gpu_memory,
                                       const Snapshot& snapshot) const noexcept {
        if (!snapshot.valid) {
            return false;
        }
        const auto* expected = reinterpret_cast<const u8*>(snapshot.entries.data());
        for (const auto& [first, count] : snapshot.runs) {
            GPUVAddr addr = current_gpu_addr + size_t{first} * sizeof(T);
            for (size_t left = size_t{count} * sizeof(T); left != 0;) {
                const size_t bytes =
                    (std::min<size_t>)(left, Core::Memory::LICHII_PAGESIZE -
                                                 (addr & Core::Memory::LICHII_PAGEMASK));
                const u8* host = GetPagePointer(gpu_memory, addr);
                if (!host || std::memcmp(host, expected, bytes) != 0) {
                    return false;
                }
                addr += bytes;
                expected += bytes;
                left -= bytes;
            }
        }
        return true;
    }

    [[nodiscard]] bool Synchronize(GPUVAddr gpu_addr, u32 limit) noexcept {
        bool ret = !(current_gpu_addr == gpu_addr && current_limit == limit);
        if (ret) {
            Refresh(gpu_addr, limit);
        }
        return ret;
    }

    void Invalidate() noexcept {
        // Cleared on the next read: the texture cache invalidates every channel's tables for
        // each image it deletes, dozens of times a frame while its collector runs.
        invalidated = true;
        ++changes;
    }

    std::span<Id> LiveBoundIds() noexcept {
        return std::span{bound_ids}.first(
            (std::min)(bound_ids.size(), size_t{current_limit} + 1));
    }

    [[nodiscard]] bool ContainsIndex(u32 index) const noexcept {
        return index <= current_limit && index < bound_ids.size();
    }

    void Retry(u32 index) noexcept {
        read_descriptors[index / 64] &= ~(1ULL << (index % 64));
    }

    bool EvictIndex(u32 index, Id expected) noexcept {
        if (index > current_limit || index >= bound_ids.size() || bound_ids[index] != expected) {
            return false;
        }
        bound_ids[index] = Id{0};
        read_descriptors[index >> 6] &= ~(u64{1} << (index & 63U));
        return true;
    }

    template <class MemoryManager>
    void PrepareRead(const MemoryManager& gpu_memory) noexcept {
        if (invalidated) [[unlikely]] {
            ClearReadDescriptors();
            invalidated = false;
        }
        if constexpr (requires { gpu_memory.HostPointerSerial(); }) {
            const u64 serial = gpu_memory.HostPointerSerial();
            const void* const mem_id = static_cast<const void*>(&gpu_memory);
            if (serial != cached_host_serial || mem_id != cached_memory) {
                ResetHostPageCache(mem_id, serial);
            }
        }
    }

    template <class MemoryManager>
    [[nodiscard]] const T* ReadIfChangedPrepared(const MemoryManager& gpu_memory,
                                                 u32 index) noexcept {
        DEBUG_ASSERT(ContainsIndex(index));
        const GPUVAddr gpu_addr = current_gpu_addr + index * sizeof(T);
        const u64 page_offset = gpu_addr & Core::Memory::LICHII_PAGEMASK;
        const bool one_page = page_offset + sizeof(T) <= Core::Memory::LICHII_PAGESIZE;
        const u8* host = nullptr;
        if (one_page) {
            if constexpr (requires { gpu_memory.HostPointerSerial(); }) {
                const size_t page_index =
                    static_cast<size_t>((gpu_addr >> Core::Memory::LICHII_PAGEBITS) - base_page);
                if (page_index < host_pages.size()) {
                    const u8* page_ptr = host_pages[page_index];
                    if (page_ptr == UnresolvedPage()) {
                        page_ptr = gpu_memory.GetPointer(gpu_addr & ~Core::Memory::LICHII_PAGEMASK);
                        host_pages[page_index] = page_ptr;
                    }
                    if (page_ptr != nullptr) {
                        host = page_ptr + page_offset;
                    }
                } else {
                    host = gpu_memory.GetPointer(gpu_addr);
                }
            } else {
                host = gpu_memory.GetPointer(gpu_addr);
            }
        }
        const u64 bit = 1ULL << (index & 63U);
        u64& word = read_descriptors[index >> 6];
        if (host != nullptr) {
            if ((word & bit) != 0) {
                if (std::memcmp(host, std::addressof(descriptors[index]), sizeof(T)) == 0) {
                    return nullptr;
                }
            } else {
                word |= bit;
            }
            static_assert(std::is_trivially_copyable_v<T>);
            std::memcpy(static_cast<void*>(std::addressof(descriptors[index])), host, sizeof(T));
            return std::addressof(descriptors[index]);
        }
        T value;
        gpu_memory.ReadBlockUnsafe(gpu_addr, std::addressof(value), sizeof(T));
        if ((word & bit) != 0) {
            if (value == descriptors[index]) {
                return nullptr;
            }
        } else {
            word |= bit;
        }
        descriptors[index] = value;
        return std::addressof(descriptors[index]);
    }

    template <class MemoryManager>
    [[nodiscard]] const T* ReadIfChanged(const MemoryManager& gpu_memory, u32 index) noexcept {
        PrepareRead(gpu_memory);
        return ReadIfChangedPrepared(gpu_memory, index);
    }

    template <class MemoryManager>
    [[nodiscard]] std::pair<T, bool> Read(const MemoryManager& gpu_memory, u32 index) noexcept {
        if (const T* updated = ReadIfChanged(gpu_memory, index); updated != nullptr) {
            return {*updated, true};
        }
        return {descriptors[index], false};
    }

    void Refresh(GPUVAddr gpu_addr, u32 limit) noexcept {
        current_gpu_addr = gpu_addr;
        current_limit = limit;
        ++changes;
        // Mario Brothership reallocates a lot of times, so use aggressive pre-alloc sizes
        // std::vector<T> by default uses quadratic growth, but that isn't even enough to satisfy brothership
        const size_t num_descriptors = ((limit + 0x80000) & (~0x7ffff)) + 1;
        read_descriptors.resize(Common::DivCeil(num_descriptors, 64U));
        ClearReadDescriptors();
        invalidated = false;
        //
        descriptors.resize(num_descriptors);
        bound_ids.resize(num_descriptors, Id{0});
        base_page = gpu_addr >> Core::Memory::LICHII_PAGEBITS;
        const u64 byte_span = static_cast<u64>(limit) * sizeof(T) + sizeof(T) - 1;
        if (gpu_addr <= ~u64{0} - byte_span) {
            const u64 last_page = (gpu_addr + byte_span) >> Core::Memory::LICHII_PAGEBITS;
            const u64 num_pages = last_page - base_page + 1;
            if (num_pages <= 65536) {
                host_pages.assign(static_cast<size_t>(num_pages), UnresolvedPage());
            } else {
                host_pages.clear();
            }
        } else {
            host_pages.clear();
        }
        cached_memory = nullptr;
        cached_host_serial = 0;
    }

    [[nodiscard]] bool HasRead(u32 index) const noexcept {
        return (read_descriptors[index / 64] & (1ULL << (index % 64))) != 0;
    }

    std::vector<u64> read_descriptors;
    std::vector<T> descriptors;
    std::vector<Id> bound_ids;
    GPUVAddr current_gpu_addr{};
    u32 current_limit{};
    bool invalidated{}; ///< read_descriptors is to be cleared before the next read
    /// Bumped by every Invalidate and Refresh: the ids and descriptors read before are only good
    /// while it stays the same.
    u64 changes{};

private:
    static const u8* UnresolvedPage() noexcept {
        return reinterpret_cast<const u8*>(uintptr_t{1});
    }

    void ResetHostPageCache(const void* mem_id, u64 serial) const noexcept {
        std::fill(host_pages.begin(), host_pages.end(), UnresolvedPage());
        cached_memory = mem_id;
        cached_host_serial = serial;
    }

    void ClearReadDescriptors() noexcept {
        // Reserved capacity is not addressable. A later limit increase clears its new range.
        const size_t words = (std::min)(read_descriptors.size(), size_t{current_limit} / 64 + 1);
        std::fill_n(read_descriptors.begin(), words, u64{0});
        const size_t ids = (std::min)(bound_ids.size(), size_t{current_limit} + 1);
        std::fill_n(bound_ids.begin(), ids, Id{0});
    }

    mutable std::vector<const u8*> host_pages;
    u64 base_page{};
    mutable const void* cached_memory{};
    mutable u64 cached_host_serial{};
};

} // namespace VideoCommon
