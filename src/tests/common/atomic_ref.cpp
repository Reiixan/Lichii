// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <thread>
#include <type_traits>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/atomic_ref.h"
#include "common/common_types.h"

#if defined(__GNUC__) || defined(__clang__)

using Common::Detail::AtomicRefPolyfill;

static_assert(AtomicRefPolyfill<u32>::is_always_lock_free);
static_assert(AtomicRefPolyfill<u64>::is_always_lock_free);
static_assert(AtomicRefPolyfill<u64>::required_alignment == 8);

#if defined(__cpp_lib_atomic_ref)
static_assert(std::is_same_v<Common::AtomicRef<u64>, std::atomic_ref<u64>>);
#else
static_assert(std::is_same_v<Common::AtomicRef<u64>, AtomicRefPolyfill<u64>>);
#endif

TEST_CASE("The atomic_ref polyfill loads, stores and exchanges the referenced object", "[common]") {
    u64 value = 5;
    const AtomicRefPolyfill<u64> ref{value};
    CHECK(ref.load(std::memory_order_relaxed) == 5);
    ref.store(7, std::memory_order_release);
    CHECK(value == 7);
    CHECK(ref.exchange(9) == 7);
    CHECK(value == 9);
    CHECK(ref.fetch_add(3, std::memory_order_relaxed) == 9);
    CHECK(ref.fetch_sub(2) == 12);
    CHECK(value == 10);
}

TEST_CASE("The atomic_ref polyfill's compare-exchange updates expected on failure", "[common]") {
    u64 value = 1;
    const AtomicRefPolyfill<u64> ref{value};
    u64 expected = 2;
    CHECK_FALSE(ref.compare_exchange_strong(expected, 3, std::memory_order_acq_rel));
    CHECK(expected == 1);
    CHECK(value == 1);
    CHECK(ref.compare_exchange_strong(expected, 3, std::memory_order_acq_rel));
    CHECK(value == 3);
    expected = 3;
    while (!ref.compare_exchange_weak(expected, 4)) {
    }
    CHECK(value == 4);
}

// A reference to a const object loads; nothing that writes through it is declared for it.
template <typename Ref>
concept Stores = requires(Ref ref) { ref.store(0u); };
template <typename Ref>
concept FetchAdds = requires(Ref ref) { ref.fetch_add(1u); };
template <typename Ref>
concept CompareExchanges =
    requires(Ref ref, u32 expected) { ref.compare_exchange_strong(expected, 1u); };
static_assert(Stores<AtomicRefPolyfill<u32>> && FetchAdds<AtomicRefPolyfill<u32>> &&
              CompareExchanges<AtomicRefPolyfill<u32>>);
static_assert(!Stores<AtomicRefPolyfill<const u32>> && !FetchAdds<AtomicRefPolyfill<const u32>> &&
              !CompareExchanges<AtomicRefPolyfill<const u32>>);

TEST_CASE("The atomic_ref polyfill loads through a reference to a const object", "[common]") {
    const u32 value = 0x1234;
    const AtomicRefPolyfill<const u32> ref{value};
    CHECK(ref.load(std::memory_order_relaxed) == 0x1234);
    CHECK(ref.load() == 0x1234);
}

TEST_CASE("The atomic_ref polyfill's fetch_add is atomic across threads", "[common]") {
    constexpr int Threads = 4;
    constexpr int Adds = 100000;
    u64 counter = 0;
    std::vector<std::thread> threads;
    for (int t = 0; t < Threads; ++t) {
        threads.emplace_back([&counter] {
            for (int i = 0; i < Adds; ++i) {
                AtomicRefPolyfill<u64>{counter}.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    CHECK(counter == u64{Threads} * Adds);
}

#endif
