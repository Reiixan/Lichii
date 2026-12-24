// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/container/unordered_map.h"
#include "common/container/unordered_set.h"
#include <boost/container/small_vector.hpp>

#include "dynarmic/backend/x64/xbyak.h"
#include "dynarmic/mcl/bit.hpp"
#include "dynarmic/backend/exception_handler.h"
#include "dynarmic/backend/x64/reg_alloc.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/ir/location_descriptor.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::IR {
class Block;
class Inst;
}  // namespace Dynarmic::IR

namespace Dynarmic {
enum class OptimizationFlag : u32;
}  // namespace Dynarmic

namespace Dynarmic::Backend::X64 {

class A64EmitX64;
class BlockOfCode;

using A64FullVectorWidth = std::integral_constant<size_t, 128>;

// Array alias that always sizes itself according to the given type T
// relative to the size of a vector register. e.g. T = u32 would result
// in a std::array<u32, 4>.
template<typename T>
using VectorArray = std::array<T, A64FullVectorWidth::value / mcl::bitsizeof<T>>;

template<typename T>
using HalfVectorArray = std::array<T, A64FullVectorWidth::value / mcl::bitsizeof<T> / 2>;

using SharedLabel = Xbyak::Label*;

/// Chunked pointer-stable pool of Xbyak::Label reused across block compilations to avoid
/// per-label heap allocations during cold JIT bursts.
class LabelPool {
public:
    static constexpr size_t ChunkSize = 64;
    static constexpr size_t MaxRetainedChunks = 8;

    [[nodiscard]] Xbyak::Label* Allocate() {
        const size_t chunk_idx = count / ChunkSize;
        const size_t elem_idx = count % ChunkSize;
        if (chunk_idx == chunks.size()) {
            chunks.push_back(std::make_unique<std::array<Xbyak::Label, ChunkSize>>());
        }
        ++count;
        return &(*chunks[chunk_idx])[elem_idx];
    }

    void Clear() noexcept {
        for (size_t i = 0; i < count; ++i) {
            Xbyak::Label& label = (*chunks[i / ChunkSize])[i % ChunkSize];
            std::destroy_at(&label);
            std::construct_at(&label);
        }
        count = 0;
        if (chunks.size() > MaxRetainedChunks) {
            chunks.resize(MaxRetainedChunks);
        }
    }

private:
    std::vector<std::unique_ptr<std::array<Xbyak::Label, ChunkSize>>> chunks;
    size_t count = 0;
};

/// Move-only type-erased thunk with 128 bytes of inline storage (covering memory fault deferred
/// lambdas without heap allocation) and a transparent heap fallback for larger callables.
class DeferredEmit {
public:
    static constexpr size_t InlineSize = 128;
    static constexpr size_t InlineAlign = 16;

    DeferredEmit() noexcept = default;

    template <typename F, typename Decayed = std::decay_t<F>>
        requires(!std::is_same_v<Decayed, DeferredEmit>)
    DeferredEmit(F&& fn) {
        if constexpr (sizeof(Decayed) <= InlineSize && alignof(Decayed) <= InlineAlign) {
            new (storage) Decayed(std::forward<F>(fn));
            invoke = [](void* s) { (*static_cast<Decayed*>(s))(); };
            move_to = [](void* dst, void* src) noexcept {
                auto* p = static_cast<Decayed*>(src);
                new (dst) Decayed(std::move(*p));
                p->~Decayed();
            };
            destroy = [](void* s) noexcept { static_cast<Decayed*>(s)->~Decayed(); };
        } else {
            auto* heap_ptr = new Decayed(std::forward<F>(fn));
            std::memcpy(storage, &heap_ptr, sizeof(heap_ptr));
            invoke = [](void* s) {
                Decayed* p = nullptr;
                std::memcpy(&p, s, sizeof(p));
                (*p)();
            };
            move_to = [](void* dst, void* src) noexcept {
                std::memcpy(dst, src, sizeof(Decayed*));
                Decayed* null_ptr = nullptr;
                std::memcpy(src, &null_ptr, sizeof(null_ptr));
            };
            destroy = [](void* s) noexcept {
                Decayed* p = nullptr;
                std::memcpy(&p, s, sizeof(p));
                delete p;
            };
        }
    }

    DeferredEmit(DeferredEmit&& other) noexcept
        : invoke(other.invoke), move_to(other.move_to), destroy(other.destroy) {
        if (move_to) {
            move_to(storage, other.storage);
            other.invoke = nullptr;
            other.move_to = nullptr;
            other.destroy = nullptr;
        }
    }

    DeferredEmit& operator=(DeferredEmit&& other) noexcept {
        if (this != &other) {
            Reset();
            invoke = other.invoke;
            move_to = other.move_to;
            destroy = other.destroy;
            if (move_to) {
                move_to(storage, other.storage);
                other.invoke = nullptr;
                other.move_to = nullptr;
                other.destroy = nullptr;
            }
        }
        return *this;
    }

    DeferredEmit(const DeferredEmit&) = delete;
    DeferredEmit& operator=(const DeferredEmit&) = delete;

    ~DeferredEmit() {
        Reset();
    }

    void operator()() {
        invoke(storage);
    }

private:
    void Reset() noexcept {
        if (destroy) {
            destroy(storage);
            invoke = nullptr;
            move_to = nullptr;
            destroy = nullptr;
        }
    }

    alignas(InlineAlign) std::byte storage[InlineSize];
    void (*invoke)(void*) = nullptr;
    void (*move_to)(void*, void*) noexcept = nullptr;
    void (*destroy)(void*) noexcept = nullptr;
};

constexpr size_t FallbackBitsizeIndex(size_t bitsize) noexcept {
    return static_cast<size_t>(std::countr_zero(bitsize) - 3);
}
/// 32- and 64-bit accesses whose value is in an XMM register (A64 fp_memory_in_xmm).
constexpr size_t FallbackXmmIndex(size_t bitsize) noexcept {
    return FallbackBitsizeIndex(bitsize) + 3;
}
using FallbackTable = std::array<std::array<std::array<std::array<void (*)(), 16>, 16>, 7>, 2>;

struct EmitContext {
    EmitContext(RegAlloc& reg_alloc, IR::Block& block, LabelPool& shared_labels,
                std::vector<DeferredEmit>& deferred_emits,
                std::vector<DeferredEmit>& far_deferred_emits);
    virtual ~EmitContext();
    virtual FP::FPCR FPCR(bool fpcr_controlled = true) const = 0;
    virtual bool HasOptimization(OptimizationFlag flag) const = 0;

    [[nodiscard]] inline Xbyak::Label* GenSharedLabel() noexcept {
        return shared_labels.Allocate();
    }

    std::vector<DeferredEmit>& deferred_emits;
    /// Cold deferred code that may go to the far region (memory fault/abort paths, atomic
    /// fallbacks). Use ColdEmits(); emitted with deferred_emits when there is no far region.
    std::vector<DeferredEmit>& far_deferred_emits;
    RegAlloc& reg_alloc;
    IR::Block& block;
    LabelPool& shared_labels;
};

/// True when the producer of a U32 value always writes it with a 32-bit instruction, so its
/// host register is already zero-extended to 64 bits.
bool IsZeroExtendedU32Producer(IR::Inst* inst) noexcept;

class EmitX64 {
public:
    struct BlockDescriptor {
        CodePtr entrypoint;  // Entrypoint of emitted code
        size_t size;         // Length in bytes of emitted code
    };
    static_assert(sizeof(BlockDescriptor) == 16);

    explicit EmitX64(BlockOfCode& code);
    virtual ~EmitX64();

    /// Looks up an emitted host block in the cache.
    std::optional<BlockDescriptor> GetBasicBlock(IR::LocationDescriptor descriptor) const;

    /// Empties the entire cache.
    virtual void ClearCache();

    /// Invalidates a selection of basic blocks. Returns {blocks_invalidated, invalidated_bytes}.
    std::pair<size_t, size_t> InvalidateBasicBlocks(const ::Common::unordered_set<IR::LocationDescriptor>& locations);

//protected:
    // Microinstruction emitters
#define OPCODE(name, type, ...) void Emit##name(EmitContext& ctx, IR::Inst* inst);
#define A32OPC(...)
#define A64OPC(...)
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
    void EmitInvalid(EmitContext& ctx, IR::Inst* inst);

    // Helpers
    virtual std::string LocationDescriptorToFriendlyName(const IR::LocationDescriptor&) const = 0;
    void EmitAddCycles(size_t cycles);
    Xbyak::Label EmitCond(IR::Cond cond);
    BlockDescriptor RegisterBlock(const IR::LocationDescriptor& location_descriptor, CodePtr entrypoint, size_t size);
    void PushRSBHelper(Xbyak::Reg64 loc_desc_reg, Xbyak::Reg64 index_reg, IR::LocationDescriptor target);

#ifndef NDEBUG
    void EmitVerboseDebuggingOutput(RegAlloc& reg_alloc);
#endif
    virtual bool EmitLeafTerminal(IR::Term::LeafTerminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept = 0;
    virtual bool EmitTerminal(IR::Term::Terminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept = 0;

    // Patching
    enum class PatchKind : u32 { Jg, Jz, Jmp, MovRcx };
    /// Places in emitted code that jump to a block (or load its entrypoint), patched when it is
    /// compiled or invalidated: each the place's offset in the code space times four plus its
    /// PatchKind, 0 when unused. Most blocks are linked from one or two places.
    struct PatchInformation {
        std::array<u32, 2> first{};
        std::unique_ptr<std::vector<u32>> rest;
    };
    /// Records that the code about to be emitted at the current position is a patch of `kind`.
    void AddPatchLocation(const IR::LocationDescriptor& target_desc, PatchKind kind);
    void Patch(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr);
    virtual void Unpatch(const IR::LocationDescriptor& target_desc);
    virtual void EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchMovRcx(CodePtr target_code_ptr = nullptr) = 0;

    // State
    BlockOfCode& code;
    ExceptionHandler exception_handler;
    ::Common::unordered_map<IR::LocationDescriptor, BlockDescriptor> block_descriptors;
    ::Common::unordered_map<IR::LocationDescriptor, PatchInformation> patch_information;
    LabelPool shared_labels;
    std::vector<DeferredEmit> deferred_emits;
    std::vector<DeferredEmit> far_deferred_emits;
    /// Set by FastmemCallback when a faulting fastmem access invalidated its basic block.
    std::optional<IR::LocationDescriptor> last_fastmem_invalidated;

    // We need materialized protected members
    friend class A64EmitX64;
};

}  // namespace Dynarmic::Backend::X64
