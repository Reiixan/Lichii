// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/interface/exclusive_monitor.h"

#include <algorithm>

#include "common/assert.h"

namespace Dynarmic {

ExclusiveMonitor::ExclusiveMonitor(std::size_t processor_count)
        : reservations(processor_count) {}

size_t ExclusiveMonitor::GetProcessorCount() const {
    return reservations.size();
}

void ExclusiveMonitor::Lock() {
    lock.Lock();
}

void ExclusiveMonitor::Unlock() {
    lock.Unlock();
}

bool ExclusiveMonitor::CheckAndClear(std::size_t processor_id, VAddr address) {
    const VAddr masked_address = address & RESERVATION_GRANULE_MASK;
    Lock();
    if (std::atomic_ref<VAddr>{reservations[processor_id].address}.load(std::memory_order_acquire) != masked_address) {
        Unlock();
        return false;
    }
    for (Reservation& other : reservations) {
        auto ref = std::atomic_ref<VAddr>{other.address};
        if (ref.load(std::memory_order_relaxed) == masked_address) {
            ref.store(INVALID_EXCLUSIVE_ADDRESS, std::memory_order_relaxed);
        }
    }
    return true;
}

void ExclusiveMonitor::Clear() {
    Lock();
    for (Reservation& other : reservations) {
        std::atomic_ref<VAddr>{other.address}.store(INVALID_EXCLUSIVE_ADDRESS, std::memory_order_relaxed);
    }
    Unlock();
}

void ExclusiveMonitor::ClearProcessor(size_t processor_id) {
    auto ref = std::atomic_ref<VAddr>{reservations[processor_id].address};
    if (ref.load(std::memory_order_relaxed) != INVALID_EXCLUSIVE_ADDRESS) {
        ref.store(INVALID_EXCLUSIVE_ADDRESS, std::memory_order_release);
    }
}

}  // namespace Dynarmic
