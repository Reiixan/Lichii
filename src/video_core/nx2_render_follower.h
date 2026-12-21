// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <thread>
#include <type_traits>
#include <utility>

#ifdef _MSC_VER
#include <intrin.h>
#endif

#include "common/assert.h"
#include "common/common_types.h"
#include "common/scope_exit.h"

namespace VideoCommon {

/// Packets from the GPU back (E) to GPURender (R) in order: an SPSC byte ring of a header and a
/// typed payload each, built in place, so a packet allocates nothing (port of Fritchii's follower
/// ring, ead877857). A packet never straddles the ring's end: a pad fills the tail. A lent packet
/// runs a call on R while E waits for it (Lend). Both sides poll for a while before they park: a
/// futex wake-up costs more than a packet. Each side wakes only a parked peer, with a full fence
/// between its store and its look at the peer's flag (Fritchii 3cc04f7e6, the lost wake-up).
class Nx2RenderFollower {
public:
    static constexpr std::chrono::nanoseconds DefaultSpin = std::chrono::microseconds{30};
    static constexpr std::chrono::nanoseconds DefaultRenderSpin = std::chrono::microseconds{40};
    static constexpr size_t DefaultBytes = size_t{8} << 20;
    static constexpr size_t Align = 16;

    enum class Kind : u8 { Pad, Packet, Lent, Stop, Wake };

    struct alignas(Align) Header {
        u32 bytes;
        Kind kind;
        u64 number;
        u64 position;
        void (*play)(void*);
    };

    /// A packet's size with a payload of "payload" bytes: whole headers, so a pad at the ring's
    /// end always has room for its own header.
    static constexpr size_t PacketBytes(size_t payload) {
        return (sizeof(Header) + payload + sizeof(Header) - 1) / sizeof(Header) * sizeof(Header);
    }

    /// With "ahead" E may post while earlier packets are unplayed; without it a post first waits
    /// for the packet before it, as the single slot did.
    explicit Nx2RenderFollower(std::chrono::nanoseconds spin_ = DefaultSpin, bool ahead_ = false,
                               size_t bytes = DefaultBytes,
                               std::chrono::nanoseconds render_spin_ = DefaultRenderSpin)
        : capacity{bytes},
          capacity_mask{std::has_single_bit(bytes) ? bytes - 1 : 0},
          slots{std::bit_ceil(bytes / sizeof(Header) + 1)},
          slot_mask{slots - 1},
          engine_spin{spin_}, render_spin{render_spin_}, ahead{ahead_},
          ring{std::make_unique<Block[]>(bytes / Align)},
          positions{std::make_unique<u64[]>(slots)} {
        ASSERT(bytes % sizeof(Header) == 0 && bytes >= 2 * sizeof(Header));
    }

    // E's side.

    [[nodiscard]] bool Pending() const {
        return pushed != played.load(std::memory_order_acquire);
    }

    /// Waits until R played every packet. Returns whether E parked.
    bool Wait() {
        return EngineWait([&] { return played.load(std::memory_order_acquire) == pushed; }) ==
               Waited::Parked;
    }

    /// Posts a packet for the ring position "position": R calls it once, then destroys it.
    /// Returns whether E had to wait for room or for the packet before it.
    template <typename Packet>
    bool Post(u64 position, Packet&& packet) {
        using T = std::remove_cvref_t<Packet>;
        static_assert(alignof(T) <= Align);
        constexpr u32 bytes = static_cast<u32>(PacketBytes(sizeof(T)));
        std::byte* at;
        const bool waited = Reserve(bytes, at);
        ::new (static_cast<void*>(at + sizeof(Header))) T(std::forward<Packet>(packet));
        Commit(at, bytes, Kind::Packet, &PlayPacket<T>, position);
        return waited;
    }

    /// Constructs a packet in-place in the ring buffer (avoiding stack-to-ring move copies of
    /// inline small_vector payloads), populates it via `init(Packet&)`, then commits it.
    template <typename Packet, typename Init>
    bool Emplace(u64 position, Init&& init) {
        static_assert(alignof(Packet) <= Align);
        constexpr u32 bytes = static_cast<u32>(PacketBytes(sizeof(Packet)));
        std::byte* at;
        const bool waited = Reserve(bytes, at);
        // Default-initialize (not value-initialize) so user-defined Packet() leaves inline
        // small_vector storage untouched instead of zeroing >1 KiB per draw.
        Packet* const slot = ::new (static_cast<void*>(at + sizeof(Header))) Packet;
        try {
            init(*slot);
        } catch (...) {
            std::destroy_at(slot);
            throw;
        }
        Commit(at, bytes, Kind::Packet, &PlayPacket<Packet>, position);
        return waited;
    }

    /// Runs call(argument) on R once R played every earlier packet, E waiting meanwhile. An
    /// exception the call throws is rethrown here. Returns whether E parked.
    bool Lend(u64 position, void (*call)(void*), void* argument) {
        constexpr u32 bytes = static_cast<u32>(PacketBytes(sizeof(void*)));
        std::byte* at;
        Reserve(bytes, at);
        std::memcpy(at + sizeof(Header), &argument, sizeof(argument));
        Commit(at, bytes, Kind::Lent, call, position);
        const u64 number = pushed;
        const bool parked = EngineWait([&] {
                                return played.load(std::memory_order_acquire) >= number;
                            }) == Waited::Parked;
        if (lent_error) {
            std::rethrow_exception(std::exchange(lent_error, nullptr));
        }
        return parked;
    }

    /// The last packet: PlayNext returns Kind::Stop for it. It holds no position (Floor).
    void Stop() {
        constexpr u32 bytes = static_cast<u32>(sizeof(Header));
        std::byte* at;
        Reserve(bytes, at);
        Commit(at, bytes, Kind::Stop, nullptr, ~u64{0});
    }

    /// Binds external wake atomics that outlive Stop() so any thread can wake GPURender safely.
    void BindRenderWake(std::atomic<u32>* wake_var, std::atomic<bool>* sleep_var) noexcept {
        r_wake_ptr = wake_var != nullptr ? wake_var : &r_wake;
        r_sleeping_ptr = sleep_var != nullptr ? sleep_var : &r_sleeping;
    }

    // R's side.

    /// Takes the next packet (waiting for one), plays it and retires it. Returns its kind.
    Kind PlayNext(std::atomic<bool>* wake_flag = nullptr, void (*before_sleep)(void*) = nullptr,
                  void* before_sleep_arg = nullptr) {
        for (;;) {
            if (wake_flag != nullptr && wake_flag->load(std::memory_order_acquire)) [[unlikely]] {
                return Kind::Wake;
            }
            if (sent.load(std::memory_order_acquire) == read_at) {
                if (RenderWait(wake_flag, before_sleep, before_sleep_arg)) {
                    return Kind::Wake;
                }
                continue;
            }
            std::byte* const at = Base() + RingOffset(read_at);
            Header header;
            std::memcpy(&header, at, sizeof(header));
            if (header.kind == Kind::Pad) {
                read_at += header.bytes;
                freed.store(read_at, std::memory_order_seq_cst);
                WakeEngine();
                continue;
            }
            out_of_order += header.number != played.load(std::memory_order_relaxed) + 1 ? 1 : 0;
            void* const payload = at + sizeof(Header);
            if (header.kind == Kind::Packet) {
                header.play(payload);
            } else if (header.kind == Kind::Lent) {
                void* argument;
                std::memcpy(&argument, payload, sizeof(argument));
                ++lent;
                try {
                    header.play(argument);
                } catch (...) {
                    lent_error = std::current_exception();
                }
            }
            read_at += header.bytes;
            freed.store(read_at, std::memory_order_release);
            played.store(header.number, std::memory_order_seq_cst);
            WakeEngine();
            return header.kind;
        }
    }

    // Either side.

    /// The ring position of the oldest packet R has not finished, ~0 when it finished them all.
    [[nodiscard]] u64 Floor() const {
        const u64 done = played.load(std::memory_order_acquire);
        const u64 count = sent_packets.load(std::memory_order_acquire);
        return done < count ? positions[(done + 1) & slot_mask] : ~u64{0};
    }

    // Counters: E's are read on E or once it stopped, R's on R or once it stopped.

    /// E: the number of the last packet posted.
    [[nodiscard]] u64 Pushed() const {
        return pushed;
    }
    /// Either side: the number of the last packet R finished.
    [[nodiscard]] u64 Played() const {
        return played.load(std::memory_order_acquire);
    }

    [[nodiscard]] u64 MaxDepth() const {
        return max_depth;
    }
    [[nodiscard]] u64 RoomWaits() const {
        return room_waits;
    }
    [[nodiscard]] u64 Wraps() const {
        return wraps;
    }
    [[nodiscard]] u64 Lent() const {
        return lent;
    }
    /// Must be 0: packets R took with another number than the one after the last.
    [[nodiscard]] u64 OutOfOrder() const {
        return out_of_order;
    }

private:
    struct alignas(Align) Block {
        std::byte bytes[Align];
    };

    enum class Waited : u8 { No, Polled, Parked };

    template <typename T>
    static void PlayPacket(void* payload) {
        T* const packet = std::launder(static_cast<T*>(payload));
        SCOPE_EXIT {
            std::destroy_at(packet);
        };
        (*packet)();
    }

    std::byte* Base() const {
        return ring[0].bytes;
    }

    [[nodiscard]] size_t RingOffset(u64 index) const noexcept {
        return capacity_mask != 0 ? static_cast<size_t>(index & capacity_mask)
                                  : static_cast<size_t>(index % capacity);
    }

    /// E: room for a packet of "bytes" at the write position, after a pad when the tail is short.
    bool Reserve(u32 bytes, std::byte*& at) {
        ASSERT(bytes <= capacity);
        bool waited = false;
        const u64 offset = RingOffset(write);
        if (offset + bytes > capacity) {
            const u64 pad = capacity - offset;
            if (write + pad - freed_cache > capacity) {
                waited |= RoomWait([&] {
                    freed_cache = freed.load(std::memory_order_acquire);
                    return write + pad - freed_cache <= capacity;
                });
            }
            const Header header{static_cast<u32>(pad), Kind::Pad, 0, 0, nullptr};
            std::memcpy(Base() + offset, &header, sizeof(header));
            write += pad;
            sent.store(write, std::memory_order_seq_cst);
            WakeRender();
            ++wraps;
        }
        if (!ahead) {
            waited |= EngineWait([&] {
                          return played.load(std::memory_order_acquire) == pushed;
                      }) != Waited::No;
        }
        if (write + bytes - freed_cache > capacity) [[unlikely]] {
            waited |= RoomWait([&] {
                freed_cache = freed.load(std::memory_order_acquire);
                return write + bytes - freed_cache <= capacity;
            });
        }
        at = Base() + RingOffset(write);
        return waited;
    }

    void Commit(std::byte* at, u32 bytes, Kind kind, void (*play)(void*), u64 position) {
        const u64 number = ++pushed;
        const Header header{bytes, kind, number, position, play};
        std::memcpy(at, &header, sizeof(header));
        positions[number & slot_mask] = position;
        write += bytes;
        if ((number & 63) == 0) [[unlikely]] {
            const u64 depth = number - played.load(std::memory_order_relaxed);
            max_depth = depth > max_depth ? depth : max_depth;
        }
        // The position before the count: Floor reads it after an acquire of the count.
        sent_packets.store(number, std::memory_order_release);
        sent.store(write, std::memory_order_seq_cst);
        WakeRender();
    }

    template <typename Ready>
    bool RoomWait(Ready&& ready) {
        const bool waited = EngineWait(ready) != Waited::No;
        room_waits += waited ? 1 : 0;
        return waited;
    }

    template <typename Ready>
    Waited EngineWait(Ready&& ready) {
        if (ready()) {
            return Waited::No;
        }
        if (Poll(ready, engine_spin)) {
            return Waited::Polled;
        }
        e_waiting.store(true, std::memory_order_seq_cst);
        for (;;) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            const u32 seen = e_wake.load(std::memory_order_seq_cst);
            if (ready()) {
                break;
            }
            e_wake.wait(seen, std::memory_order_seq_cst);
        }
        e_waiting.store(false, std::memory_order_relaxed);
        return Waited::Parked;
    }

    bool RenderWait(std::atomic<bool>* wake_flag, void (*before_sleep)(void*),
                    void* before_sleep_arg) {
        const auto ready = [&] {
            return sent.load(std::memory_order_acquire) != read_at ||
                   (wake_flag != nullptr && wake_flag->load(std::memory_order_acquire));
        };
        if (Poll(ready, render_spin)) {
            return wake_flag != nullptr && wake_flag->load(std::memory_order_acquire) &&
                   sent.load(std::memory_order_acquire) == read_at;
        }
        if (before_sleep != nullptr) {
            before_sleep(before_sleep_arg);
        }
        r_sleeping_ptr->store(true, std::memory_order_seq_cst);
        const u32 seen = r_wake_ptr->load(std::memory_order_seq_cst);
        const bool is_ready = sent.load(std::memory_order_seq_cst) != read_at ||
                              (wake_flag != nullptr && wake_flag->load(std::memory_order_seq_cst));
        if (!is_ready) {
            r_wake_ptr->wait(seen, std::memory_order_seq_cst);
        }
        r_sleeping_ptr->store(false, std::memory_order_relaxed);
        return wake_flag != nullptr && wake_flag->load(std::memory_order_acquire) &&
               sent.load(std::memory_order_acquire) == read_at;
    }

    void WakeRender() {
        if (r_sleeping_ptr->load(std::memory_order_seq_cst)) {
            r_wake_ptr->fetch_add(1, std::memory_order_seq_cst);
            r_wake_ptr->notify_one();
        }
    }

    void WakeEngine() {
        if (e_waiting.load(std::memory_order_seq_cst)) {
            e_wake.fetch_add(1, std::memory_order_seq_cst);
            e_wake.notify_one();
        }
    }

    static void Relax() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
        _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        asm volatile("yield");
#else
        std::this_thread::yield();
#endif
    }

    /// Whether "ready" turned true within the spin.
    template <typename Ready>
    bool Poll(Ready&& ready, std::chrono::nanoseconds duration) const {
        if (duration.count() <= 0) {
            return ready();
        }
        const auto deadline = std::chrono::steady_clock::now() + duration;
        for (;;) {
            for (u32 i = 0; i < 64; ++i) {
                if (ready()) {
                    return true;
                }
                Relax();
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return ready();
            }
        }
    }

    const size_t capacity;
    const size_t capacity_mask;
    const size_t slots;
    const size_t slot_mask;
    const std::chrono::nanoseconds engine_spin;
    const std::chrono::nanoseconds render_spin;
    const bool ahead;
    std::unique_ptr<Block[]> ring;
    /// The ring position of packet n at n % slots: fewer than "slots" packets fit in the ring.
    std::unique_ptr<u64[]> positions;

    // E's side.
    alignas(128) u64 write{};
    u64 freed_cache{};
    u64 pushed{};
    u64 max_depth{};
    u64 room_waits{};
    u64 wraps{};
    std::atomic<u64> sent{};
    std::atomic<u64> sent_packets{};

    // R's side.
    alignas(128) u64 read_at{};
    u64 lent{};
    u64 out_of_order{};
    std::exception_ptr lent_error;
    std::atomic<u64> freed{};
    std::atomic<u64> played{};

    alignas(128) std::atomic<u32> r_wake{};
    std::atomic<bool> r_sleeping{};
    std::atomic<u32>* r_wake_ptr{&r_wake};
    std::atomic<bool>* r_sleeping_ptr{&r_sleeping};
    alignas(128) std::atomic<u32> e_wake{};
    std::atomic<bool> e_waiting{};
};

} // namespace VideoCommon
