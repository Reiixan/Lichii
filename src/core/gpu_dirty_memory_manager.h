// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "core/device_memory_manager.h"

namespace Core {

class GPUDirtyMemoryManager {
public:
    GPUDirtyMemoryManager() : current{default_transform} {
        back_buffer.reserve(256);
        front_buffer.reserve(256);
    }

    ~GPUDirtyMemoryManager() = default;

    /// Off unless EDEN_NX2_BACKX_VERIFY counts the writes that add bits (Collects).
    static inline bool count_collects{};

    void Collect(PAddr address, size_t size) {
        // A transform covers one page: a write past its page goes in a page at a time. Its mask
        // was otherwise built with shifts of 32 or more, which could leave it empty and lose the
        // write (with an older one left in back_buffer and `current` showing nothing).
        while (size != 0) {
            const size_t in_page = (std::min<size_t>)(size, page_size - (address & page_mask));
            CollectInPage(address, in_page);
            address += in_page;
            size -= in_page;
        }
    }

    /// Writes collected that added bits, ever (only while count_collects is set).
    [[nodiscard]] u64 Collects() const {
        return collects.load(std::memory_order_acquire);
    }

    /// Calls `callback` for each write collected and not yet applied, without consuming them: those
    /// still collecting and those a Gather is handing out.
    void ForEachPending(const std::function<void(PAddr, size_t)>& callback) {
        if (!MayHavePending() && !in_gather.load(std::memory_order_acquire)) {
            return;
        }
        boost::container::small_vector<TransformAddress, 16> pending;
        {
            std::scoped_lock gather_lk(gather_guard);
            std::scoped_lock lk(guard);
            pending.assign(back_buffer.begin(), back_buffer.end());
            pending.insert(pending.end(), front_buffer.begin(), front_buffer.end());
            const TransformAddress t = current.load(std::memory_order_seq_cst);
            if (IsValid(t.address)) {
                pending.push_back(t);
            }
        }
        for (const auto& transform : pending) {
            ForEachRun(transform, callback);
        }
    }

    template <typename Func>
    void Gather(Func&& callback) {
        // FlushRegion also gathers off the GPU thread (host1x video decode reads); serialize
        // gatherers so one cannot swap or clear front_buffer while another iterates it.
        std::scoped_lock gather_lk(gather_guard);
        in_gather.store(true, std::memory_order_release);
        {
            std::scoped_lock lk(guard);
            TransformAddress t = current.exchange(default_transform, std::memory_order_acq_rel);
            front_buffer.swap(back_buffer);
            if (IsValid(t.address)) {
                front_buffer.emplace_back(t);
            }
        }
        for (auto& transform : front_buffer) {
            ForEachRun(transform, callback);
        }
        front_buffer.clear();
        in_gather.store(false, std::memory_order_release);
    }

    /// False when Gather would find nothing. Every Collect that adds a write leaves its transform
    /// in `current` (by compare-exchange, or by exchange after pushing the one before to
    /// back_buffer under `guard`), and only Gather, which takes back_buffer too, empties `current`
    /// again. An empty transform has no mask bits. Without the locks: a Collect it misses is one
    /// the caller may order after itself.
    [[nodiscard]] bool MayHavePending() const {
        return current.load(std::memory_order_acquire).mask != 0;
    }

    [[nodiscard]] bool InGather() const {
        return in_gather.load(std::memory_order_acquire);
    }

    /// Returns true when collected writes not yet gathered overlap [address, address + size).
    bool Overlaps(PAddr address, size_t size) {
        const PAddr end = address + size;
        const auto overlaps = [&](TransformAddress t) {
            if (!IsValid(t.address)) {
                return false;
            }
            const PAddr begin = static_cast<PAddr>(t.address) << page_bits;
            if (address >= begin + page_size || end <= begin) {
                return false;
            }
            const size_t minor_bit = address > begin ? (address - begin) >> align_bits : 0;
            const size_t top_bit = ((std::min)(end - begin, PAddr{page_size}) + align_mask) >> align_bits;
            return (t.mask & CreateMask<u32>(top_bit, minor_bit)) != 0;
        };
        std::scoped_lock lk(guard);
        if (overlaps(current.load(std::memory_order_acquire))) {
            return true;
        }
        for (const TransformAddress& t : back_buffer) {
            if (overlaps(t)) {
                return true;
            }
        }
        return false;
    }

private:
    struct alignas(8) TransformAddress {
        u32 address;
        u32 mask;
    };

    /// [address, address + size) lies in one page and size is not 0, so the mask has bits.
    void CollectInPage(PAddr address, size_t size) {
        TransformAddress t = BuildTransform(address, size);
        TransformAddress tmp, original;
        do {
            tmp = current.load(std::memory_order_acquire);
            original = tmp;
            if (tmp.address != t.address) {
                if (IsValid(tmp.address)) {
                    std::scoped_lock lk(guard);
                    back_buffer.emplace_back(tmp);
                    current.exchange(t, std::memory_order_seq_cst);
                    CountCollect();
                    return;
                }
                tmp.address = t.address;
                tmp.mask = 0;
            }
            if ((tmp.mask | t.mask) == tmp.mask) {
                return;
            }
            tmp.mask |= t.mask;
        } while (!current.compare_exchange_weak(original, tmp, std::memory_order_seq_cst,
                                                std::memory_order_relaxed));
        CountCollect();
    }

    /// After the write is in `current`: a reader that sees the count sees the write.
    void CountCollect() {
        if (count_collects) {
            collects.fetch_add(1, std::memory_order_release);
        }
    }

    template <typename Func>
    static void ForEachRun(const TransformAddress& transform, Func&& callback) {
        size_t offset = 0;
        u64 mask = transform.mask;
        while (mask != 0) {
            const size_t empty_bits = std::countr_zero(mask);
            offset += empty_bits << align_bits;
            mask = mask >> empty_bits;
            const size_t continuous_bits = std::countr_one(mask);
            callback((static_cast<PAddr>(transform.address) << page_bits) + offset,
                     continuous_bits << align_bits);
            mask = continuous_bits < align_size ? (mask >> continuous_bits) : 0;
            offset += continuous_bits << align_bits;
        }
    }

    constexpr static size_t page_bits = DEVICE_PAGEBITS - 1;
    constexpr static size_t page_size = 1ULL << page_bits;
    constexpr static size_t page_mask = page_size - 1;

    constexpr static size_t align_bits = 6U;
    constexpr static size_t align_size = 1U << align_bits;
    constexpr static size_t align_mask = align_size - 1;
    constexpr static TransformAddress default_transform = {.address = ~0U, .mask = 0U};

    bool IsValid(PAddr address) {
        return address < (1ULL << 39);
    }

    template <typename T>
    T CreateMask(size_t top_bit, size_t minor_bit) {
        T mask = ~T(0);
        mask <<= (sizeof(T) * 8 - top_bit);
        mask >>= (sizeof(T) * 8 - top_bit);
        mask >>= minor_bit;
        mask <<= minor_bit;
        return mask;
    }

    TransformAddress BuildTransform(PAddr address, size_t size) {
        const size_t minor_address = address & page_mask;
        const size_t minor_bit = minor_address >> align_bits;
        const size_t top_bit = (minor_address + size + align_mask) >> align_bits;
        TransformAddress result{};
        result.address = static_cast<u32>(address >> page_bits);
        result.mask = CreateMask<u32>(top_bit, minor_bit);
        return result;
    }

    std::atomic<TransformAddress> current{};
    std::atomic<u64> collects{};
    std::atomic<bool> in_gather{false};
    std::mutex guard;
    std::mutex gather_guard;
    std::vector<TransformAddress> back_buffer;
    std::vector<TransformAddress> front_buffer;
};

} // namespace Core
