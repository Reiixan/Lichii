// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <version>
#include <boost/container/static_vector.hpp>

#include <dynarmic/common/spin_lock.h>

namespace Dynarmic {

namespace Detail {

inline void StoreReservationAddress(std::uint64_t& target, std::uint64_t value,
                                    std::memory_order order) noexcept {
#if defined(__cpp_lib_atomic_ref) && __cpp_lib_atomic_ref >= 201806L
    std::atomic_ref<std::uint64_t>{target}.store(value, order);
#elif defined(__GNUC__) || defined(__clang__)
    int builtin_order = __ATOMIC_SEQ_CST;
    switch (order) {
    case std::memory_order_relaxed:
        builtin_order = __ATOMIC_RELAXED;
        break;
    case std::memory_order_release:
        builtin_order = __ATOMIC_RELEASE;
        break;
    default:
        builtin_order = __ATOMIC_SEQ_CST;
        break;
    }
    __atomic_store_n(&target, value, builtin_order);
#else
    std::atomic_ref<std::uint64_t>{target}.store(value, order);
#endif
}

}  // namespace Detail

using VAddr = std::uint64_t;
using Vector = std::array<std::uint64_t, 2>;

class ExclusiveMonitor {
public:
    /// @param processor_count Maximum number of processors using this global
    ///                        exclusive monitor. Each processor must have a
    ///                        unique id.
    explicit ExclusiveMonitor(size_t processor_count);

    size_t GetProcessorCount() const;

    /// Marks a region containing [address, address+size) to be exclusive to
    /// processor processor_id.
    template<typename T, typename Function>
    T ReadAndMark(size_t processor_id, VAddr address, Function op) {
        static_assert(std::is_trivially_copyable_v<T>);
        const VAddr masked_address = address & RESERVATION_GRANULE_MASK;

#ifdef ARCHITECTURE_arm64
        Detail::StoreReservationAddress(reservations[processor_id].address, masked_address,
                                        std::memory_order_release);
        const T value = op();
        std::memcpy(reservations[processor_id].value.data(), &value, sizeof(T));
#else
        Lock();
        Detail::StoreReservationAddress(reservations[processor_id].address, masked_address,
                                        std::memory_order_relaxed);
        const T value = op();
        std::memcpy(reservations[processor_id].value.data(), &value, sizeof(T));
        Unlock();
#endif
        return value;
    }

    /// Checks to see if processor processor_id has exclusive access to the
    /// specified region. If it does, executes the operation then clears
    /// the exclusive state for processors if their exclusive region(s)
    /// contain [address, address+size).
    template<typename T, typename Function>
        requires std::is_trivially_copyable_v<T>
    bool DoExclusiveOperation(size_t processor_id, VAddr address, Function op) {
        if (!CheckAndClear(processor_id, address)) {
            return false;
        }

        T saved_value;
        std::memcpy(&saved_value, reservations[processor_id].value.data(), sizeof(T));
        const bool result = op(saved_value);

#ifndef ARCHITECTURE_arm64
        Unlock();
#endif
        return result;
    }

    /// Unmark everything.
    void Clear();
    /// Unmark processor id
    void ClearProcessor(size_t processor_id);

private:
    bool CheckAndClear(size_t processor_id, VAddr address);

    void Lock();
    void Unlock();

    friend volatile int* GetExclusiveMonitorLockPointer(ExclusiveMonitor*);
    friend size_t GetExclusiveMonitorProcessorCount(ExclusiveMonitor*);
    friend VAddr* GetExclusiveMonitorAddressPointer(ExclusiveMonitor*, size_t index);
    friend Vector* GetExclusiveMonitorValuePointer(ExclusiveMonitor*, size_t index);

    static constexpr VAddr RESERVATION_GRANULE_MASK = 0xFFFF'FFFF'FFFF'FFFFull;
    static constexpr VAddr INVALID_EXCLUSIVE_ADDRESS = 0xDEAD'DEAD'DEAD'DEADull;
    static constexpr size_t MAX_NUM_CPU_CORES = 6; // Sync with src/core/hardware_properties
    /// A processor's reservation. Every exclusive load and store on that processor writes it, so
    /// each has its own cache line: packed together, all six shared one or two lines, which
    /// guest atomics on any two cores bounced between them.
    struct alignas(64) Reservation {
        VAddr address = INVALID_EXCLUSIVE_ADDRESS;
        Vector value{};
    };
    boost::container::static_vector<Reservation, MAX_NUM_CPU_CORES> reservations;
    SpinLock lock;
};

}  // namespace Dynarmic
