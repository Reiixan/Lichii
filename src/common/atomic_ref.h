// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <version>

#include "common/assert.h"

namespace Common {

namespace Detail {

#if defined(__GNUC__) || defined(__clang__)

constexpr int BuiltinOrder(std::memory_order order) {
    switch (order) {
    case std::memory_order_relaxed:
        return __ATOMIC_RELAXED;
    case std::memory_order_consume:
        return __ATOMIC_CONSUME;
    case std::memory_order_acquire:
        return __ATOMIC_ACQUIRE;
    case std::memory_order_release:
        return __ATOMIC_RELEASE;
    case std::memory_order_acq_rel:
        return __ATOMIC_ACQ_REL;
    case std::memory_order_seq_cst:
    default:
        return __ATOMIC_SEQ_CST;
    }
}

// The failure order std::atomic_ref derives from a single order for compare_exchange_*.
constexpr std::memory_order FailureOrder(std::memory_order order) {
    switch (order) {
    case std::memory_order_acq_rel:
        return std::memory_order_acquire;
    case std::memory_order_release:
        return std::memory_order_relaxed;
    default:
        return order;
    }
}

static_assert(FailureOrder(std::memory_order_acq_rel) == std::memory_order_acquire);
static_assert(FailureOrder(std::memory_order_release) == std::memory_order_relaxed);
static_assert(FailureOrder(std::memory_order_seq_cst) == std::memory_order_seq_cst);

/// The part of std::atomic_ref that this code uses, on the compiler's __atomic builtins, for
/// standard libraries without it (the Android NDK's libc++ up to r28).
template <typename T>
class AtomicRefPolyfill {
    static_assert(std::is_trivially_copyable_v<T>);

public:
    using value_type = T;

    static constexpr bool is_always_lock_free = __atomic_always_lock_free(sizeof(T), 0);
    static constexpr std::size_t required_alignment = alignof(T) > sizeof(T) ? alignof(T)
                                                                             : sizeof(T);

    explicit AtomicRefPolyfill(T& object) noexcept : m_ptr{std::addressof(object)} {
        DEBUG_ASSERT(reinterpret_cast<std::uintptr_t>(m_ptr) % required_alignment == 0);
    }

    T load(std::memory_order order = std::memory_order_seq_cst) const noexcept {
        std::remove_cv_t<T> value;
        __atomic_load(m_ptr, &value, BuiltinOrder(order));
        return value;
    }

    void store(T desired, std::memory_order order = std::memory_order_seq_cst) const noexcept
        requires(!std::is_const_v<T>)
    {
        __atomic_store(m_ptr, &desired, BuiltinOrder(order));
    }

    T exchange(T desired, std::memory_order order = std::memory_order_seq_cst) const noexcept
        requires(!std::is_const_v<T>)
    {
        T previous;
        __atomic_exchange(m_ptr, &desired, &previous, BuiltinOrder(order));
        return previous;
    }

    bool compare_exchange_strong(T& expected, T desired, std::memory_order success,
                                 std::memory_order failure) const noexcept
        requires(!std::is_const_v<T>)
    {
        return __atomic_compare_exchange(m_ptr, &expected, &desired, false, BuiltinOrder(success),
                                         BuiltinOrder(failure));
    }

    bool compare_exchange_strong(T& expected, T desired,
                                 std::memory_order order = std::memory_order_seq_cst) const noexcept
        requires(!std::is_const_v<T>)
    {
        return compare_exchange_strong(expected, desired, order, FailureOrder(order));
    }

    bool compare_exchange_weak(T& expected, T desired, std::memory_order success,
                               std::memory_order failure) const noexcept
        requires(!std::is_const_v<T>)
    {
        return __atomic_compare_exchange(m_ptr, &expected, &desired, true, BuiltinOrder(success),
                                         BuiltinOrder(failure));
    }

    bool compare_exchange_weak(T& expected, T desired,
                               std::memory_order order = std::memory_order_seq_cst) const noexcept
        requires(!std::is_const_v<T>)
    {
        return compare_exchange_weak(expected, desired, order, FailureOrder(order));
    }

    T fetch_add(T arg, std::memory_order order = std::memory_order_seq_cst) const noexcept
        requires(std::is_integral_v<T> && !std::is_same_v<T, bool> && !std::is_const_v<T>)
    {
        return __atomic_fetch_add(m_ptr, arg, BuiltinOrder(order));
    }

    T fetch_sub(T arg, std::memory_order order = std::memory_order_seq_cst) const noexcept
        requires(std::is_integral_v<T> && !std::is_same_v<T, bool> && !std::is_const_v<T>)
    {
        return __atomic_fetch_sub(m_ptr, arg, BuiltinOrder(order));
    }

private:
    T* m_ptr;
};

#endif

} // namespace Detail

/// std::atomic_ref where the standard library has it, else the polyfill above. Name the type
/// (Common::AtomicRef<u64>{x}): an alias template is not deduced from its argument everywhere.
#if defined(__cpp_lib_atomic_ref)
template <typename T>
using AtomicRef = std::atomic_ref<T>;
#elif !defined(__GNUC__) && !defined(__clang__)
#error "Common::AtomicRef needs std::atomic_ref or GCC/Clang's __atomic builtins"
#else
template <typename T>
using AtomicRef = Detail::AtomicRefPolyfill<T>;
#endif

} // namespace Common
