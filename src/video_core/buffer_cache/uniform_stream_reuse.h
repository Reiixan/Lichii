// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <span>
#include <type_traits>
#ifdef ARCHITECTURE_x86_64
#include <emmintrin.h>
#endif

#include "common/common_types.h"

namespace VideoCommon {

/// A clean, non-stream-written small uniform buffer bind deferred from GPUBack to GPURender.
/// Carries only the 16-byte range descriptor (zero payload copy on GPUBack).
struct DeferredStreamUniform {
    u64 device_addr;
    u32 size;
    u16 entry_index;
    u8 stage;
    u8 slot;
};

/// What a buffer cache runtime offers for stream uniform reuse.
///  - StreamUniformRef: a small trivially copyable description of one stream allocation (the
///    host buffer, its offset and whatever else the runtime needs to add it to a descriptor
///    payload again, e.g. the device address of the descriptor buffer path).
///  - LastStreamUniformRef(): the allocation made by the latest BindMappedUniformBuffer call.
///  - RebindStreamUniform(ref, size): adds `ref` to the descriptor payload exactly as
///    BindMappedUniformBuffer added the allocation the first time.
template <class R>
concept StreamUniformReusable = requires(R& runtime, u32 size) {
    typename R::StreamUniformRef;
    requires std::is_trivially_copyable_v<typename R::StreamUniformRef>;
    { runtime.LastStreamUniformRef() } -> std::same_as<typename R::StreamUniformRef>;
    runtime.RebindStreamUniform(runtime.LastStreamUniformRef(), size);
    { runtime.CurrentTick() } -> std::convertible_to<u64>;
};

/// EDEN_NX2_UBOREUSE=0 turns the reuse off (every small uniform buffer is copied, as before).
[[nodiscard]] inline bool UniformStreamReuseEnabled() noexcept {
    static const bool enabled = [] {
        const char* const value = std::getenv("EDEN_NX2_UBOREUSE");
        return value == nullptr || value[0] != '0';
    }();
    return enabled;
}

template <class Ref>
class UniformStreamReuse {
public:
    static constexpr u32 MaxBytes = 4096; // BufferCache's DEFAULT_SKIP_CACHE_SIZE
    static constexpr size_t NumStages = 5;
    static constexpr size_t NumSlots = 18; // Maxwell constant buffers per stage
    /// After this many binds in a row with other bytes than the slot's last, the slot's next
    /// direct burst skips the compare (per-draw matrices change every bind), backing off from
    /// DirectBinds up to DirectBindsMax on consecutive miss streaks until a reuse hit resets it.
    static constexpr u16 MissStreak = 3;
    static constexpr u16 DirectBinds = 128;
    static constexpr u16 DirectBindsMax = 1024;

    struct Slot {
        Ref ref{};
        u64 tick{};
        u64 device_addr{}; ///< Where `bytes` were last read
        u64 cached_host_serial{};
        u64 cached_page{};
        const u8* cached_page_ptr{};
        u32 size{};        // 0: nothing streamed yet
        u16 misses{};      ///< Binds in a row whose bytes differed from the slot's last
        u16 direct{};      ///< Binds left that copy without comparing
        u16 direct_cap{DirectBinds};
        std::array<u8, MaxBytes> bytes{};
    };

    void Reset() noexcept {
        for (auto& stage : slots) {
            for (Slot& slot : stage) {
                slot.size = 0;
                slot.tick = 0;
                slot.cached_host_serial = 0;
                slot.cached_page = 0;
                slot.cached_page_ptr = nullptr;
                slot.misses = 0;
                slot.direct = 0;
                slot.direct_cap = DirectBinds;
            }
        }
    }

    std::array<std::array<Slot, NumSlots>, NumStages> slots{};
    std::array<u8, MaxBytes> scratch{};
};

template <class Ref>
[[nodiscard]] inline UniformStreamReuse<Ref>& UniformStreamReuseState() noexcept {
    static UniformStreamReuse<Ref> state;
    return state;
}

/// Forgets every slot. Call it when a buffer cache (and so its runtime, scheduler and stream
/// buffer) is created: ticks restart with a new scheduler and the old references are dead.
template <class Runtime>
inline void ResetUniformStreamReuse() noexcept {
    if constexpr (StreamUniformReusable<Runtime>) {
        UniformStreamReuseState<typename Runtime::StreamUniformRef>().Reset();
    }
}

namespace uniform_reuse_detail {

template <class DeviceMemory>
[[nodiscard]] inline const u8* DirectUniformPointer(DeviceMemory& device_memory, u64 device_addr,
                                                    u32 size) {
    if constexpr (requires { device_memory.template GetPointer<u8>(device_addr); }) {
        constexpr u64 PageSize = 0x1000ULL;
        const u64 page_off = device_addr & (PageSize - 1);
        if (page_off + size <= PageSize) [[likely]] {
            return device_memory.template GetPointer<u8>(device_addr);
        }
        if (const u8* const p0 = device_memory.template GetPointer<u8>(device_addr)) {
            const u64 first_chunk = PageSize - page_off;
            if (size - first_chunk <= PageSize &&
                device_memory.template GetPointer<u8>(device_addr + first_chunk) ==
                    p0 + first_chunk) [[likely]] {
                return p0;
            }
        }
    }
    if constexpr (requires { device_memory.GetSpan(device_addr, size); }) {
        return device_memory.GetSpan(device_addr, size);
    }
    return nullptr;
}

[[nodiscard]] inline bool SmallBytesEqual(const u8* a, const u8* b, u32 size) noexcept {
    if (size >= 8) {
        u64 x0, y0;
        std::memcpy(&x0, a, sizeof(u64));
        std::memcpy(&y0, b, sizeof(u64));
        if (x0 != y0) {
            return false;
        }
    }
#ifdef ARCHITECTURE_x86_64
    if (size <= 512) [[likely]] {
        if (size >= 32) [[likely]] {
            u32 off = 0;
            while (off + 32 < size) {
                const __m128i va0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + off));
                const __m128i vb0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + off));
                const __m128i va1 =
                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + off + 16));
                const __m128i vb1 =
                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + off + 16));
                const __m128i eq =
                    _mm_and_si128(_mm_cmpeq_epi8(va0, vb0), _mm_cmpeq_epi8(va1, vb1));
                if (_mm_movemask_epi8(eq) != 0xFFFF) {
                    return false;
                }
                off += 32;
            }
            const __m128i va0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + size - 32));
            const __m128i vb0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + size - 32));
            const __m128i va1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + size - 16));
            const __m128i vb1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + size - 16));
            const __m128i eq = _mm_and_si128(_mm_cmpeq_epi8(va0, vb0), _mm_cmpeq_epi8(va1, vb1));
            return _mm_movemask_epi8(eq) == 0xFFFF;
        }
        if (size >= 16) [[likely]] {
            const __m128i va0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a));
            const __m128i vb0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b));
            const __m128i va1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + size - 16));
            const __m128i vb1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + size - 16));
            const __m128i eq = _mm_and_si128(_mm_cmpeq_epi8(va0, vb0), _mm_cmpeq_epi8(va1, vb1));
            return _mm_movemask_epi8(eq) == 0xFFFF;
        }
        if (size >= 8) {
            u64 x1, y1;
            std::memcpy(&x1, a + size - 8, sizeof(u64));
            std::memcpy(&y1, b + size - 8, sizeof(u64));
            return x1 == y1;
        }
        for (u32 i = 0; i < size; ++i) {
            if (a[i] != b[i]) {
                return false;
            }
        }
        return true;
    }
#endif
    return std::memcmp(a, b, size) == 0;
}

inline void SmallBytesCopy(u8* dst, const u8* src, u32 size) noexcept {
#ifdef ARCHITECTURE_x86_64
    if (size <= 512) [[likely]] {
        if (size >= 32) [[likely]] {
            u32 off = 0;
            while (off + 32 < size) {
                const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + off));
                const __m128i v1 =
                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + off + 16));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + off), v0);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + off + 16), v1);
                off += 32;
            }
            const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + size - 32));
            const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + size - 16));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + size - 32), v0);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + size - 16), v1);
            return;
        }
        if (size >= 16) [[likely]] {
            const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
            const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + size - 16));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), v0);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + size - 16), v1);
            return;
        }
        if (size >= 8) {
            u64 a, b;
            std::memcpy(&a, src, 8);
            std::memcpy(&b, src + size - 8, 8);
            std::memcpy(dst, &a, 8);
            std::memcpy(dst + size - 8, &b, 8);
            return;
        }
        if (size >= 4) {
            u32 a, b;
            std::memcpy(&a, src, 4);
            std::memcpy(&b, src + size - 4, 4);
            std::memcpy(dst, &a, 4);
            std::memcpy(dst + size - 4, &b, 4);
            return;
        }
        for (u32 i = 0; i < size; ++i) {
            dst[i] = src[i];
        }
        return;
    }
#endif
    std::memcpy(dst, src, size);
}

template <class Runtime>
[[nodiscard]] inline bool StreamUniformSlotAlive(const Runtime& runtime,
                                                 const typename Runtime::StreamUniformRef& ref,
                                                 u64 slot_tick) noexcept {
    if constexpr (requires { runtime.IsStreamUniformAlive(ref); }) {
        return runtime.IsStreamUniformAlive(ref) || slot_tick == runtime.CurrentTick();
    } else {
        return slot_tick == runtime.CurrentTick();
    }
}

template <class Runtime, class DeviceMemory, class Reuse>
[[nodiscard]] bool BindUniformSlotReusing(Reuse& reuse, typename Reuse::Slot& slot,
                                          Runtime& runtime, DeviceMemory& device_memory,
                                          size_t bind_stage, u32 binding_index, u64 device_addr,
                                          u32 size, bool verify_keeps, u32* kept_size,
                                          u64 host_serial = 0) {
    const u8* direct_ptr = nullptr;
    constexpr u64 PageSize = 0x1000ULL;
    const u64 page_off = device_addr & (PageSize - 1);
    const u64 page = device_addr & ~(PageSize - 1);
    if (host_serial != 0 && page_off + size <= PageSize &&
        slot.cached_host_serial == host_serial && slot.cached_page == page &&
        slot.cached_page_ptr != nullptr) [[likely]] {
        direct_ptr = slot.cached_page_ptr + page_off;
    } else {
        direct_ptr = DirectUniformPointer(device_memory, device_addr, size);
        if (host_serial != 0 && page_off + size <= PageSize && direct_ptr != nullptr) {
            slot.cached_host_serial = host_serial;
            slot.cached_page = page;
            slot.cached_page_ptr = direct_ptr - page_off;
        }
    }
    if (slot.direct != 0) {
        // Keeps use the allocation, not its CPU copy. The next comparison and the verifier
        // still need the previous bind's bytes. Never read back from `span` (write-combined BAR).
        const bool snapshot = --slot.direct == 0 || verify_keeps;
        if (snapshot) {
            if (direct_ptr != nullptr) [[likely]] {
                SmallBytesCopy(slot.bytes.data(), direct_ptr, size);
            } else {
                device_memory.ReadBlockUnsafe(device_addr, slot.bytes.data(), size);
            }
        }
        slot.device_addr = device_addr;
        slot.size = size;
        const std::span<u8> span = runtime.BindMappedUniformBuffer(bind_stage, binding_index, size);
        if (direct_ptr != nullptr) [[likely]] {
            SmallBytesCopy(span.data(), direct_ptr, size);
        } else if (snapshot) {
            SmallBytesCopy(span.data(), slot.bytes.data(), size);
        } else {
            device_memory.ReadBlockUnsafe(device_addr, span.data(), size);
        }
        slot.ref = runtime.LastStreamUniformRef();
        slot.tick = runtime.CurrentTick();
        if (kept_size != nullptr) {
            *kept_size = size;
        }
        return true;
    }
    if (direct_ptr != nullptr) [[likely]] {
        const bool same_bytes =
            slot.size >= size && SmallBytesEqual(slot.bytes.data(), direct_ptr, size);
        if (same_bytes && StreamUniformSlotAlive(runtime, slot.ref, slot.tick)) {
            slot.misses = 0;
            slot.direct_cap = Reuse::DirectBinds;
            if (slot.device_addr != device_addr) {
                slot.device_addr = device_addr;
                slot.size = size;
            }
            runtime.RebindStreamUniform(slot.ref, size);
            if (kept_size != nullptr) {
                *kept_size = size;
            }
            return true;
        }
        const bool enter_direct = !same_bytes && !verify_keeps &&
                                  (slot.misses + 1 >= Reuse::MissStreak);
        if (!same_bytes && !enter_direct) {
            SmallBytesCopy(slot.bytes.data(), direct_ptr, size);
        }
        const std::span<u8> span = runtime.BindMappedUniformBuffer(bind_stage, binding_index, size);
        SmallBytesCopy(span.data(), direct_ptr, size);
        slot.ref = runtime.LastStreamUniformRef();
        slot.tick = runtime.CurrentTick();
        slot.device_addr = device_addr;
        slot.size = size;
        if (same_bytes) {
            slot.misses = 0;
            slot.direct_cap = Reuse::DirectBinds;
        } else if (enter_direct || ++slot.misses >= Reuse::MissStreak) {
            slot.misses = 0;
            slot.direct = slot.direct_cap;
            if (slot.direct_cap < Reuse::DirectBindsMax) {
                slot.direct_cap = static_cast<u16>(
                    (std::min<u32>)(u32{slot.direct_cap} * 2, Reuse::DirectBindsMax));
            }
        }
        if (kept_size != nullptr) {
            *kept_size = size;
        }
        return true;
    }

    u8* const scratch = reuse.scratch.data();
    device_memory.ReadBlockUnsafe(device_addr, scratch, size);

    const bool same_bytes =
        slot.size >= size && std::memcmp(slot.bytes.data(), scratch, size) == 0;
    if (same_bytes && StreamUniformSlotAlive(runtime, slot.ref, slot.tick)) {
        slot.misses = 0;
        slot.direct_cap = Reuse::DirectBinds;
        if (slot.device_addr != device_addr) {
            slot.device_addr = device_addr;
            slot.size = size;
        }
        runtime.RebindStreamUniform(slot.ref, size);
        if (kept_size != nullptr) {
            *kept_size = size;
        }
        return true;
    }
    const std::span<u8> span = runtime.BindMappedUniformBuffer(bind_stage, binding_index, size);
    std::memcpy(span.data(), scratch, size);
    slot.ref = runtime.LastStreamUniformRef();
    // After the allocation: the tick the stream region is tagged with is the one current now.
    slot.tick = runtime.CurrentTick();
    slot.device_addr = device_addr;
    slot.size = size;
    if (same_bytes) {
        slot.misses = 0;
        slot.direct_cap = Reuse::DirectBinds;
    } else {
        const bool enter_direct = !verify_keeps && (slot.misses + 1 >= Reuse::MissStreak);
        if (!enter_direct) {
            std::memcpy(slot.bytes.data(), scratch, size);
        }
        if (enter_direct || ++slot.misses >= Reuse::MissStreak) {
            slot.misses = 0;
            slot.direct = slot.direct_cap;
            if (slot.direct_cap < Reuse::DirectBindsMax) {
                slot.direct_cap = static_cast<u16>(
                    (std::min<u32>)(u32{slot.direct_cap} * 2, Reuse::DirectBindsMax));
            }
        }
    }
    if (kept_size != nullptr) {
        *kept_size = size;
    }
    return true;
}

} // namespace uniform_reuse_detail

/// Binds the small uniform buffer at `device_addr` for (stage, cbuf `index`) through the stream
/// buffer, reusing the slot's previous allocation when the bytes and the command buffer are the
/// same. Returns false (nothing bound) when the buffer does not qualify, so the caller binds it
/// the classic way.
template <class Runtime, class DeviceMemory>
[[nodiscard]] bool BindSmallUniformReusing(
    UniformStreamReuse<typename Runtime::StreamUniformRef>& reuse, Runtime& runtime,
    DeviceMemory& device_memory, size_t stage, u32 index, u32 binding_index, u64 device_addr,
    u32 size, bool verify_keeps, u32* kept_size = nullptr, u64 host_serial = 0) {
    using Reuse = UniformStreamReuse<typename Runtime::StreamUniformRef>;
    if (size == 0 || size > Reuse::MaxBytes || stage >= Reuse::NumStages ||
        index >= Reuse::NumSlots) {
        return false;
    }
    return uniform_reuse_detail::BindUniformSlotReusing(
        reuse, reuse.slots[stage][index], runtime, device_memory, stage, binding_index, device_addr,
        size, verify_keeps, kept_size, host_serial);
}

template <class Runtime, class DeviceMemory>
[[nodiscard]] bool BindSmallUniformReusing(Runtime& runtime, DeviceMemory& device_memory,
                                           size_t stage, u32 index, u32 binding_index,
                                           u64 device_addr, u32 size, bool verify_keeps = true) {
    return BindSmallUniformReusing(UniformStreamReuseState<typename Runtime::StreamUniformRef>(),
                                   runtime, device_memory, stage, index, binding_index, device_addr,
                                   size, verify_keeps);
}

/// Whether RebindKeptUniform binds the slot's last allocation again for this range: the slot's
/// last bind read the same range (or a larger prefix of it) in the command buffer that is current.
template <class Runtime>
[[nodiscard]] bool KeptUniformMatches(
    const UniformStreamReuse<typename Runtime::StreamUniformRef>& reuse, Runtime& runtime,
    size_t stage, u32 index, u64 device_addr, u32 size) {
    using Reuse = UniformStreamReuse<typename Runtime::StreamUniformRef>;
    if (size == 0 || size > Reuse::MaxBytes || stage >= Reuse::NumStages ||
        index >= Reuse::NumSlots) {
        return false;
    }
    const typename Reuse::Slot& slot = reuse.slots[stage][index];
    return slot.size >= size && slot.device_addr == device_addr &&
           uniform_reuse_detail::StreamUniformSlotAlive(runtime, slot.ref, slot.tick);
}

template <class Runtime>
[[nodiscard]] bool KeptUniformMatches(Runtime& runtime, size_t stage, u32 index, u64 device_addr,
                                      u32 size) {
    return KeptUniformMatches(UniformStreamReuseState<typename Runtime::StreamUniformRef>(),
                              runtime, stage, index, device_addr, size);
}

/// Uniform keeps: binds the slot's last allocation again without reading guest memory,
/// when that bind read the same range (or a larger prefix) in this command buffer.
template <class Runtime>
[[nodiscard]] bool RebindKeptUniform(
    const UniformStreamReuse<typename Runtime::StreamUniformRef>& reuse, Runtime& runtime,
    size_t stage, u32 index, u64 device_addr, u32 size) {
    if (!KeptUniformMatches(reuse, runtime, stage, index, device_addr, size)) {
        return false;
    }
    const auto& slot = reuse.slots[stage][index];
    runtime.RebindStreamUniform(slot.ref, size);
    return true;
}

template <class Runtime>
[[nodiscard]] bool RebindKeptUniform(Runtime& runtime, size_t stage, u32 index, u64 device_addr,
                                     u32 size) {
    return RebindKeptUniform(UniformStreamReuseState<typename Runtime::StreamUniformRef>(), runtime,
                             stage, index, device_addr, size);
}

/// EDEN_NX2_UBO_KEEP_VERIFY: whether guest memory still holds the bytes the slot's last
/// bind read from the range RebindKeptUniform would reuse, with `verify_keeps` enabled.
template <class Runtime, class DeviceMemory>
[[nodiscard]] bool KeptUniformHolds(
    UniformStreamReuse<typename Runtime::StreamUniformRef>& reuse, DeviceMemory& device_memory,
    size_t stage, u32 index, u64 device_addr, u32 size) {
    using Reuse = UniformStreamReuse<typename Runtime::StreamUniformRef>;
    if (size == 0 || size > Reuse::MaxBytes || stage >= Reuse::NumStages ||
        index >= Reuse::NumSlots) {
        return false;
    }
    const typename Reuse::Slot& slot = reuse.slots[stage][index];
    if (slot.size < size || slot.device_addr != device_addr) {
        return false;
    }
    if (const u8* const direct_ptr =
            uniform_reuse_detail::DirectUniformPointer(device_memory, device_addr, size)) {
        return std::memcmp(slot.bytes.data(), direct_ptr, size) == 0;
    }
    device_memory.ReadBlockUnsafe(device_addr, reuse.scratch.data(), size);
    return std::memcmp(slot.bytes.data(), reuse.scratch.data(), size) == 0;
}

template <class Runtime, class DeviceMemory>
[[nodiscard]] bool KeptUniformHolds(DeviceMemory& device_memory, size_t stage, u32 index,
                                    u64 device_addr, u32 size) {
    return KeptUniformHolds<Runtime>(UniformStreamReuseState<typename Runtime::StreamUniformRef>(),
                                     device_memory, stage, index, device_addr, size);
}

} // namespace VideoCommon
