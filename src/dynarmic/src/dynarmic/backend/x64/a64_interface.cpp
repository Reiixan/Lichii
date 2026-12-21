// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <thread>
#include <vector>

#include <boost/icl/interval_set.hpp>
#include "common/assert.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/llvm_disassemble.h"
#include <bit>

#include "dynarmic/backend/x64/a64_emit_x64.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"
#include "dynarmic/backend/x64/jitstate_info.h"
#include "dynarmic/common/atomic.h"
#include "dynarmic/frontend/A64/static_plan.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opt_passes.h"

namespace Dynarmic::A64 {

using namespace Backend::X64;

static RunCodeCallbacks GenRunCodeCallbacks(A64::UserCallbacks* cb, CodePtr (*LookupBlock)(void* lookup_block_arg), void* arg, const A64::UserConfig& conf) {
    return RunCodeCallbacks{
        ArgCallback(LookupBlock, reinterpret_cast<u64>(arg)).ArgFromJitState(offsetof(A64JitState, jit_impl), reinterpret_cast<u64>(arg)),
        ArgCallback(Devirtualize<&A64::UserCallbacks::AddTicks>(cb)),
        ArgCallback(Devirtualize<&A64::UserCallbacks::GetTicksRemaining>(cb)),
        conf.enable_cycle_counting,
        HostCallReturn(conf) ? std::optional<u32>{u32(offsetof(A64JitState, host_stack_base))} : std::nullopt,
    };
}

static std::function<void(BlockOfCode&)> GenRCP(const A64::UserConfig& conf) {
    return [conf](BlockOfCode& code) {
        if (conf.page_table) {
            code.mov(code.r14, std::bit_cast<u64>(conf.page_table));
        }
        if (conf.fastmem_pointer) {
            code.mov(code.r13, *conf.fastmem_pointer);
        }
        if (HostCallReturn(conf)) {
            // A RET compares its target with the frame's [rsp + ABI_SHADOW_SPACE]; with no guest
            // frame that is the first StackLayout word (the spills live in the JIT state), which
            // holds a value no location descriptor has (bits 57-58 are never set in one).
            code.mov(code.qword[code.rsp + ABI_SHADOW_SPACE], -1);
            code.mov(code.qword[code.ABI_JIT_PTR + offsetof(A64JitState, host_stack_base)], code.rsp);
            code.lea(code.rax, code.ptr[code.rsp - HostCallFrameSize * HostCallMaxDepth]);
            code.mov(code.qword[code.ABI_JIT_PTR + offsetof(A64JitState, host_stack_limit)], code.rax);
        }
    };
}

// Largest power of two <= conf.rsb_size, between 8 and A64JitState::RSB_SIZE, minus one.
static size_t RsbPtrMask(const A64::UserConfig& conf) {
    size_t size = A64JitState::RSB_SIZE;
    while (size > 8 && size > conf.rsb_size) {
        size >>= 1;
    }
    return size - 1;
}

static Optimization::PolyfillOptions GenPolyfillOptions(const BlockOfCode& code) {
    return Optimization::PolyfillOptions{
        .sha256 = !code.HasHostFeature(HostFeature::SHA),
        .vector_multiply_widen = true,
    };
}

struct StaticModule {
    u64 base;
    u64 end;
    StaticStats stats;
    std::vector<std::atomic<u8>> entered;
};

/// The code, block map and links of one or more Jits (UserConfig::shared_code_cache). Code runs
/// while other Jits compile: lookups take `mutex` shared, emitting and invalidating take it
/// exclusively, and links change with one atomic store. A dropped block's code stays until a full
/// clear, which waits until no Jit runs code. Each Jit keeps its fast dispatch table and RSB and
/// empties them when `epoch` moves, and marks in its own `running` flag whether it runs code, so
/// entering and leaving touch no cache line other Jits write.
struct SharedCodeCache final {
    /// Builds the cache for the first Jit; later Jits must emulate the same process.
    void Attach(A64JitState& jit_state, const std::atomic<bool>& running, const UserConfig& jit_conf, CodePtr (*lookup_block)(void*), void* lookup_block_arg) {
        std::unique_lock lock{mutex};
        if (!block_of_code) {
            conf.emplace(jit_conf);
            conf->shared_code_cache.reset();  // the cache must not own itself
            block_of_code.emplace(GenRunCodeCallbacks(conf->callbacks, lookup_block, lookup_block_arg, *conf), JitStateInfo{jit_state, RsbPtrMask(*conf)}, conf->code_cache_size, GenRCP(*conf));
            emitter.emplace(*block_of_code, *conf, nullptr);
            polyfill_options = GenPolyfillOptions(*block_of_code);
            if (jit_conf.fastmem_pointer) {
                emitter->exception_handler.SetFastmemCallback([this](u64 rip, u64 jit_state_ptr) {
                    // Faults come from JIT code, which never runs while its thread holds `mutex`.
                    std::unique_lock fault_lock{mutex};
                    const auto result = emitter->FastmemCallback(rip, jit_state_ptr);
                    if (emitter->last_fastmem_invalidated) {
                        DroppedFastmemBlockLocked(*emitter->last_fastmem_invalidated, jit_state_ptr);
                    }
                    return result;
                });
            }
            shared_lookup = std::make_unique<SharedLookupSlot[]>(SharedLookupSize);
        } else {
            ASSERT(jit_conf.page_table == conf->page_table && jit_conf.fastmem_pointer == conf->fastmem_pointer);
            ASSERT(!jit_conf.enable_cycle_counting && jit_conf.compact_block_exits && HostCallReturn(jit_conf));
            ASSERT(jit_conf.inline_cntpct_mode == conf->inline_cntpct_mode &&
                   jit_conf.inline_cntpct_factor == conf->inline_cntpct_factor &&
                   bool(jit_conf.inline_cntpct_last) == bool(conf->inline_cntpct_last) &&
                   jit_conf.inline_cntpct_spin_ticks == conf->inline_cntpct_spin_ticks);
        }
        jit_states.push_back(&jit_state);
        running_flags.push_back(&running);
    }

    void Detach(A64JitState& jit_state, const std::atomic<bool>& running) {
        std::unique_lock lock{mutex};
        std::erase(jit_states, &jit_state);
        std::erase(running_flags, &running);
    }

    /// Marks a Jit as running code; waits out a requested full clear first. The flag is stored
    /// before pending_clear is read and TryClear reads the flags after pending_clear is set (all
    /// sequentially consistent), so either the Jit sees the clear or the clear sees the Jit.
    void Enter(std::atomic<bool>& running, UserConfig::Counters* counters) {
        while (true) {
            running.store(true);
            if (!pending_clear.load()) {
                return;
            }
            running.store(false);
            TryClear(counters);
            if (pending_clear.load()) {
                std::this_thread::yield();
            }
        }
    }

    void Leave(std::atomic<bool>& running, UserConfig::Counters* counters) {
        running.store(false);
        if (pending_clear.load()) {
            TryClear(counters);
        }
    }

    void RequestClearLocked(bool is_full_clear = false) {
        if (is_full_clear) {
            pending_full_clear.store(true);
        }
        pending_clear.store(true);
        HaltAllLocked();
    }

    /// Lock-free shared read cache in front of block_descriptors: lets cores resolve blocks
    /// already compiled by another core without taking `mutex` (avoiding SRWLOCK contention
    /// against Emit's unique_lock during cold-load storms).
    struct SharedLookupSlot {
        std::atomic<u64> seq{0};  // even = stable, odd = writer in progress
        std::atomic<u64> location{UINT64_MAX};
        std::atomic<u64> entrypoint{0};
    };
    static constexpr size_t SharedLookupBits = 16;
    static constexpr size_t SharedLookupSize = size_t{1} << SharedLookupBits;
    static constexpr size_t SharedLookupMask = SharedLookupSize - 1;
    static constexpr size_t DroppedRingSize = 64;

    static size_t SharedLookupIndex(u64 location) noexcept {
        return static_cast<size_t>((location * 0x9E3779B97F4A7C15ULL) >> (64 - SharedLookupBits)) & SharedLookupMask;
    }

    CodePtr TryLookupLockFree(u64 location) const noexcept {
        if (has_pending_ranges.load(std::memory_order_acquire) || pending_clear.load(std::memory_order_acquire)) {
            return nullptr;
        }
        const SharedLookupSlot& slot = shared_lookup[SharedLookupIndex(location)];
        const u64 s1 = slot.seq.load(std::memory_order_acquire);
        if ((s1 & 1) != 0) {
            return nullptr;
        }
        const u64 slot_loc = slot.location.load(std::memory_order_relaxed);
        const u64 slot_ptr = slot.entrypoint.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const u64 s2 = slot.seq.load(std::memory_order_relaxed);
        if (s1 != s2 || slot_loc != location || slot_ptr == 0) {
            return nullptr;
        }
        return reinterpret_cast<CodePtr>(static_cast<uintptr_t>(slot_ptr));
    }

    void PublishLookupLocked(u64 location, CodePtr entrypoint) noexcept {
        SharedLookupSlot& slot = shared_lookup[SharedLookupIndex(location)];
        const u64 s = slot.seq.load(std::memory_order_relaxed);
        slot.seq.store(s + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        slot.location.store(location, std::memory_order_relaxed);
        slot.entrypoint.store(static_cast<u64>(reinterpret_cast<uintptr_t>(entrypoint)), std::memory_order_relaxed);
        slot.seq.store(s + 2, std::memory_order_release);
    }

    void EvictLookupLocked(u64 location) noexcept {
        if (auto* module = FindModuleLocked(location & LocationDescriptor::pc_mask)) {
            ++module->stats.invalidations;
        }
        SharedLookupSlot& slot = shared_lookup[SharedLookupIndex(location)];
        if (slot.location.load(std::memory_order_relaxed) != location ||
            slot.entrypoint.load(std::memory_order_relaxed) == 0) {
            return;
        }
        const u64 s = slot.seq.load(std::memory_order_relaxed);
        slot.seq.store(s + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        slot.entrypoint.store(0, std::memory_order_relaxed);
        slot.location.store(UINT64_MAX, std::memory_order_relaxed);
        slot.seq.store(s + 2, std::memory_order_release);
    }

    void ClearLookupLocked() noexcept {
        for (size_t i = 0; i < SharedLookupSize; ++i) {
            SharedLookupSlot& slot = shared_lookup[i];
            if (slot.entrypoint.load(std::memory_order_relaxed) != 0) {
                const u64 s = slot.seq.load(std::memory_order_relaxed);
                slot.seq.store(s + 1, std::memory_order_relaxed);
                std::atomic_thread_fence(std::memory_order_release);
                slot.entrypoint.store(0, std::memory_order_relaxed);
                slot.location.store(UINT64_MAX, std::memory_order_relaxed);
                slot.seq.store(s + 2, std::memory_order_release);
            }
        }
    }

    /// A fastmem fault recompiled one block without changing guest instructions: the old block
    /// remains valid until a full clear, so surgically evict only that single location from the
    /// shared directory and per-Jit fast dispatch tables instead of halting all cores or wiping
    /// every 32k-entry fast dispatch table.
    void DroppedFastmemBlockLocked(IR::LocationDescriptor loc, u64 jit_state_ptr) {
        const u64 value = loc.Value();
        EvictLookupLocked(value);
        if (jit_state_ptr != 0) {
            auto* const state = reinterpret_cast<A64JitState*>(static_cast<uintptr_t>(jit_state_ptr));
            if (emitter->fast_dispatch_table_lookup && state->fast_dispatch_table != 0) {
                auto* const table = reinterpret_cast<A64EmitX64::FastDispatchEntry*>(static_cast<uintptr_t>(state->fast_dispatch_table));
                auto* const set = emitter->fast_dispatch_table_lookup(value, table);
                const size_t ways = emitter->fast_dispatch_set_size;
                for (size_t way = 0; way < ways; ++way) {
                    if (set[way].location_descriptor == value) {
                        set[way] = {};
                    }
                }
            }
            if (!HostCallReturn(*conf)) {
                for (u64& desc : state->rsb_location_descriptors) {
                    if (desc == value) {
                        desc = 0xFFFF'FFFF'FFFF'FFFFull;
                    }
                }
            }
        }
        const u64 seq = dropped_seq.load(std::memory_order_relaxed);
        dropped_locations[seq & (DroppedRingSize - 1)] = value;
        dropped_seq.store(seq + 1, std::memory_order_release);
    }

    /// Blocks are gone: Jits must drop their RSB and fast dispatch entries. `entering` is not
    /// halted: it is about to run and drops its entries before it does.
    void DroppedBlocksLocked(const A64JitState* entering = nullptr) {
        epoch.fetch_add(1, std::memory_order_release);
        HaltAllLocked(entering);
    }

    /// Drops the blocks of invalidated guest code. Runs when the asking Jit is out of JIT code:
    /// with one Jit nothing runs the code; with more, links change atomically and the dropped
    /// code stays until a full clear, so a Jit still in it finishes as before the invalidation.
    void ApplyRangesLocked(const A64JitState* entering = nullptr, UserConfig::Counters* counters = nullptr) {
        if (pending_ranges.empty()) {
            has_pending_ranges.store(false, std::memory_order_release);
            return;
        }
        const auto dropped = emitter->InvalidateCacheRanges(pending_ranges, counters);
        pending_ranges.clear();
        for (const auto& loc : dropped) {
            EvictLookupLocked(loc.Value());
        }
        has_pending_ranges.store(false, std::memory_order_release);
        if (!dropped.empty()) {
            DroppedBlocksLocked(entering);
        }
    }

    void HaltAllLocked(const A64JitState* except = nullptr) {
        for (A64JitState* const jit_state : jit_states) {
            if (jit_state == except) {
                continue;
            }
            Atomic::Or(&jit_state->halt_reason, static_cast<u32>(HaltReason::CacheInvalidation));
        }
    }

    StaticModule* FindModuleLocked(u64 pc) {
        for (auto& module : static_modules) {
            if (pc >= module.base && pc < module.end) {
                return &module;
            }
        }
        return nullptr;
    }

    std::deque<StaticModule> static_modules;
    std::shared_mutex mutex;
    std::optional<UserConfig> conf;
    std::optional<BlockOfCode> block_of_code;
    std::optional<A64EmitX64> emitter;
    Optimization::PolyfillOptions polyfill_options;
    std::vector<A64JitState*> jit_states;
    std::vector<const std::atomic<bool>*> running_flags;
    std::unique_ptr<SharedLookupSlot[]> shared_lookup;
    std::array<u64, DroppedRingSize> dropped_locations{};
    std::atomic<u64> dropped_seq{0};
    std::atomic<u64> epoch{0};
    /// Bumped by every range invalidation: a block translated across one is translated again.
    std::atomic<u64> invalidations{0};
    std::atomic<bool> has_pending_ranges{false};
    std::atomic<bool> pending_clear{false};
    std::atomic<bool> pending_full_clear{false};
    boost::icl::interval_set<u64> pending_ranges;

private:
    void TryClear(UserConfig::Counters* counters) {
        std::unique_lock lock{mutex};
        if (pending_clear.load() && std::none_of(running_flags.begin(), running_flags.end(), [](const std::atomic<bool>* running) { return running->load(); })) {
            ClearLocked(counters);
        }
    }

public:
    void ClearLocked(UserConfig::Counters* counters) {
        for (auto& module : static_modules) {
            ++module.stats.cache_clears;
        }
        const bool was_full = pending_full_clear.exchange(false);
        if (counters) {
            ++counters->cache_clears;
            if (was_full) {
                ++counters->full_clears;
            }
            counters->code_bytes = 0;
        }
        block_of_code->ClearCache();
        emitter->ClearCache();
        ClearLookupLocked();
        pending_ranges.clear();
        has_pending_ranges.store(false, std::memory_order_release);
        epoch.fetch_add(1, std::memory_order_release);
        pending_clear.store(false);
    }
};

std::shared_ptr<SharedCodeCache> MakeSharedCodeCache() {
#ifdef DYNARMIC_ENABLE_NO_EXECUTE_SUPPORT
    // Writing any block makes the whole code buffer non-executable.
    return nullptr;
#else
    return std::make_shared<SharedCodeCache>();
#endif
}

struct Jit::Impl final {
public:
    Impl(Jit*, UserConfig conf)
        : conf(conf)
        , cache(conf.shared_code_cache ? conf.shared_code_cache : std::make_shared<SharedCodeCache>())
    {
        ASSERT(conf.page_table_address_space_bits >= 12 && conf.page_table_address_space_bits <= 64);
        cache->Attach(jit_state, running, conf, &GetCurrentBlockThunk, this);
        fast_dispatch_table_entries = cache->emitter->fast_dispatch_table_size;
        if (fast_dispatch_table_entries > 0) {
            const size_t set_count =
                (fast_dispatch_table_entries + A64EmitX64::fast_dispatch_ways - 1) /
                A64EmitX64::fast_dispatch_ways;
            fast_dispatch_table = std::make_unique<A64EmitX64::FastDispatchSet[]>(set_count);
            ClearFastDispatchTable();
        }
        epoch = cache->epoch.load(std::memory_order_acquire);
        applied_dropped_seq = cache->dropped_seq.load(std::memory_order_acquire);
        InitJitStatePointers();
    }

    ~Impl() {
        cache->Detach(jit_state, running);
    }

    StaticStats CompileStatic(u64 base, std::span<const u32> text, size_t max_blocks) {
        constexpr u64 address_limit = 1ULL << 48;
        if (is_executing || base % 4 != 0 || base >= address_limit || text.empty() ||
            text.size_bytes() > address_limit - base || max_blocks == 0) {
            return {};
        }
        const u64 end = base + text.size_bytes();
        const auto plan = PlanStaticBlocks(text, std::min({max_blocks, text.size(), size_t{65536}}));
        std::unique_lock lock{cache->mutex};
        if (cache->pending_clear.load() || std::any_of(cache->running_flags.begin(), cache->running_flags.end(),
                                                      [](const auto* flag) { return flag->load(); })) {
            return {};
        }
        for (const auto& module : cache->static_modules) {
            if (base < module.end && module.base < end) {
                return {};
            }
        }
        cache->ApplyRangesLocked(nullptr, conf.counters);
        auto& module = cache->static_modules.emplace_back(
            StaticModule{base, end, {.planned = plan.size()}, std::vector<std::atomic<u8>>(plan.size())});
        auto& stats = module.stats;
        const u64 generation = cache->invalidations.load();
        auto& code = *cache->block_of_code;
        constexpr size_t reserve = 1024 * 1024;
        const size_t remaining = code.SpaceRemaining();
        const size_t floor = std::max(2 * reserve, remaining / 2);
        for (const auto index : plan) {
            if (index >= text.size() || code.SpaceRemaining() < floor) {
                break;
            }
            const u64 start = base + u64{index} * 4;
            const LocationDescriptor location{start, FP::FPCR{0}};
            if (cache->emitter->GetBasicBlock(location)) {
                continue;
            }
            lock.unlock();
            const auto read = [&](u64 pc) -> std::optional<u32> {
                if (pc >= end || pc - start >= 64 * sizeof(u32)) {
                    return std::nullopt;
                }
                const auto instruction = conf.callbacks->MemoryReadCode(pc);
                return instruction == text[(pc - base) / 4] ? instruction : std::nullopt;
            };
            TranslateBlock(location, read);
            const bool exception = std::any_of(ir_block.instructions.begin(), ir_block.instructions.end(),
                                               [](const IR::Inst& inst) { return inst.GetOpcode() == IR::Opcode::A64ExceptionRaised; });
            if (!exception) {
                Optimization::Optimize(ir_block, conf, cache->polyfill_options);
            }
            lock.lock();
            if (generation != cache->invalidations.load() || cache->pending_clear.load()) {
                break;
            }
            if (exception) {
                continue;
            }
            code.EnsureMemoryCommitted(reserve);
            const auto block = cache->emitter->Emit(ir_block, &module.entered[stats.compiled]);
            cache->PublishLookupLocked(location.UniqueHash(), block.entrypoint);
            ++stats.compiled;
            stats.guest_instructions += ir_block.CycleCount();
            stats.native_bytes += block.size;
        }
        return stats;
    }

    StaticStats GetStaticStats(u64 base) const {
        std::shared_lock lock{cache->mutex};
        const auto* module = cache->FindModuleLocked(base);
        if (!module || module->base != base) {
            return {};
        }
        auto stats = module->stats;
        for (size_t i = 0; i < stats.compiled; ++i) {
            stats.executed += module->entered[i].load(std::memory_order_relaxed);
        }
        return stats;
    }

    HaltReason Run() {
        ASSERT(!is_executing);
        Enter();
        is_executing = true;
        // TODO: Check code alignment
        const CodePtr current_code_ptr = [this] {
            const u64 location = jit_state.GetUniqueHash();
            // RSB optimization (unused when host_call_return keeps return addresses on the host stack)
            if (!HostCallReturn(conf)) {
                const u32 new_rsb_ptr = (jit_state.rsb_ptr - 1) & u32(RsbPtrMask(conf));
                if (location == jit_state.rsb_location_descriptors[new_rsb_ptr]) {
                    jit_state.rsb_ptr = new_rsb_ptr;
                    return CodePtr(jit_state.rsb_codeptrs[new_rsb_ptr]);
                }
            }
            // Entries after an SVC: this Jit's fast dispatch table, filled here as the dispatcher
            // fills it, so most need no lookup (and no lock) in the code cache.
            const auto lookup = cache->emitter->fast_dispatch_table_lookup;
            if (!lookup) {
                return CodePtr((uintptr_t(GetCurrentBlock()) + 15) & ~uintptr_t(15));
            }
            A64EmitX64::FastDispatchEntry* const set = lookup(location, FastDispatchTableData());
            const size_t ways = cache->emitter->fast_dispatch_set_size;
            for (size_t way = 0; way < ways; ++way) {
                if (set[way].location_descriptor == location) {
                    return CodePtr(set[way].code_ptr);
                }
            }
            const CodePtr code_ptr = GetCurrentBlock();
            const CodePtr aligned_ptr = CodePtr((uintptr_t(code_ptr) + 15) & ~uintptr_t(15));
            std::copy_backward(set, set + ways - 1, set + ways);
            set[0] = {location, aligned_ptr};
            return aligned_ptr;
        }();
        const HaltReason hr = cache->block_of_code->RunCode(&jit_state, current_code_ptr);
        is_executing = false;
        cache->Leave(running, conf.counters);
        return hr;
    }

    HaltReason Step() {
        ASSERT(!is_executing);
        Enter();
        is_executing = true;
        const HaltReason hr = cache->block_of_code->StepCode(&jit_state, GetCurrentSingleStep());
        is_executing = false;
        cache->Leave(running, conf.counters);
        return hr;
    }

    void ClearCache() {
        std::unique_lock lock{cache->mutex};
        cache->RequestClearLocked();
    }

    void InvalidateCacheRange(u64 start_address, size_t length) {
        if (length == 0) {
            return;
        }
        std::unique_lock lock{cache->mutex};
        const u64 span = static_cast<u64>(length - 1);
        const u64 end_address = start_address <= ~u64{0} - span ? start_address + span : ~u64{0};
        cache->pending_ranges.add(boost::icl::discrete_interval<u64>::closed(start_address, end_address));
        cache->has_pending_ranges.store(true, std::memory_order_release);
        cache->invalidations.fetch_add(1);
        cache->HaltAllLocked();
    }

    void Reset() {
        ASSERT(!is_executing);
        jit_state = {};
        InitJitStatePointers();
    }

    void HaltExecution(HaltReason hr) {
        Atomic::Or(&jit_state.halt_reason, static_cast<u32>(hr));
    }

    void ClearHalt(HaltReason hr) {
        Atomic::And(&jit_state.halt_reason, ~static_cast<u32>(hr));
    }

    u64 GetSP() const {
        return jit_state.sp;
    }

    void SetSP(u64 value) {
        jit_state.sp = value;
    }

    u64 GetPC() const {
        return jit_state.pc;
    }

    void SetPC(u64 value) {
        jit_state.pc = value;
    }

    u64 GetRegister(size_t index) const {
        if (index == 31)
            return GetSP();
        return jit_state.reg.at(index);
    }

    void SetRegister(size_t index, u64 value) {
        if (index == 31)
            return SetSP(value);
        jit_state.reg.at(index) = value;
    }

    std::array<u64, 31> GetRegisters() const {
        return jit_state.reg;
    }

    void SetRegisters(const std::array<u64, 31>& value) {
        jit_state.reg = value;
    }

    Vector GetVector(size_t index) const {
        return {jit_state.vec.at(index * 2), jit_state.vec.at(index * 2 + 1)};
    }

    void SetVector(size_t index, Vector value) {
        jit_state.vec.at(index * 2) = value[0];
        jit_state.vec.at(index * 2 + 1) = value[1];
    }

    std::array<Vector, 32> GetVectors() const {
        std::array<Vector, 32> ret;
        static_assert(sizeof(ret) == sizeof(jit_state.vec));
        std::memcpy(ret.data(), jit_state.vec.data(), sizeof(jit_state.vec));
        return ret;
    }

    void SetVectors(const std::array<Vector, 32>& value) {
        static_assert(sizeof(value) == sizeof(jit_state.vec));
        std::memcpy(jit_state.vec.data(), value.data(), sizeof(jit_state.vec));
    }

    u32 GetFpcr() const {
        return jit_state.GetFpcr();
    }

    void SetFpcr(u32 value) {
        jit_state.SetFpcr(value);
    }

    u32 GetFpsr() const {
        return jit_state.GetFpsr();
    }

    void SetFpsr(u32 value) {
        jit_state.SetFpsr(value);
    }

    u32 GetPstate() const {
        return jit_state.GetPstate();
    }

    void SetPstate(u32 value) {
        jit_state.SetPstate(value);
    }

    void ClearExclusiveState() {
        jit_state.exclusive_state = 0;
    }

    bool IsExecuting() const {
        return is_executing;
    }

    std::string Disassemble() const {
        std::shared_lock lock{cache->mutex};
        const size_t size = reinterpret_cast<const char*>(cache->block_of_code->getCurr()) - reinterpret_cast<const char*>(cache->block_of_code->GetCodeBegin());
        auto const* p = reinterpret_cast<const char*>(cache->block_of_code->GetCodeBegin());
        return Common::DisassembleX64(p, p + size);
    }

private:
    A64EmitX64::FastDispatchEntry* FastDispatchTableData() {
        return reinterpret_cast<A64EmitX64::FastDispatchEntry*>(fast_dispatch_table.get());
    }

    void ClearFastDispatchTable() {
        if (fast_dispatch_table_entries > 0) {
            auto* const entries = FastDispatchTableData();
            std::fill(entries, entries + fast_dispatch_table_entries, A64EmitX64::FastDispatchEntry{});
        }
    }

    void EvictFastDispatchEntry(u64 location) {
        const auto lookup = cache->emitter->fast_dispatch_table_lookup;
        if (!lookup || fast_dispatch_table_entries == 0) {
            return;
        }
        A64EmitX64::FastDispatchEntry* const set = lookup(location, FastDispatchTableData());
        const size_t ways = cache->emitter->fast_dispatch_set_size;
        for (size_t way = 0; way < ways; ++way) {
            if (set[way].location_descriptor == location) {
                set[way] = {};
            }
        }
        if (!HostCallReturn(conf)) {
            for (u64& desc : jit_state.rsb_location_descriptors) {
                if (desc == location) {
                    desc = 0xFFFF'FFFF'FFFF'FFFFull;
                }
            }
        }
    }

    void ApplyDroppedFastmem() {
        std::array<u64, SharedCodeCache::DroppedRingSize> to_evict{};
        size_t count = 0;
        bool overflow = false;
        u64 cur = 0;
        {
            std::shared_lock lock{cache->mutex};
            cur = cache->dropped_seq.load(std::memory_order_acquire);
            const u64 delta = cur - applied_dropped_seq;
            if (delta > SharedCodeCache::DroppedRingSize) {
                overflow = true;
            } else {
                count = static_cast<size_t>(delta);
                for (size_t i = 0; i < count; ++i) {
                    to_evict[i] = cache->dropped_locations[(applied_dropped_seq + i) & (SharedCodeCache::DroppedRingSize - 1)];
                }
            }
        }
        applied_dropped_seq = cur;
        if (overflow) {
            jit_state.ResetRSB();
            ClearFastDispatchTable();
            return;
        }
        for (size_t i = 0; i < count; ++i) {
            EvictFastDispatchEntry(to_evict[i]);
        }
    }

    /// Waits out a full clear and drops the RSB and fast dispatch entries of dropped blocks.
    void Enter() {
        // Cleared first: a clear or invalidation requested after this halts the Jit again.
        ClearHalt(HaltReason::CacheInvalidation);
        cache->Enter(running, conf.counters);
        if (cache->invalidations.load() != applied_invalidations) {
            std::unique_lock lock{cache->mutex};
            cache->ApplyRangesLocked(&jit_state, conf.counters);
            applied_invalidations = cache->invalidations.load();
        }
        if (const u64 now = cache->epoch.load(std::memory_order_acquire); now != epoch) {
            epoch = now;
            applied_dropped_seq = cache->dropped_seq.load(std::memory_order_acquire);
            jit_state.ResetRSB();
            ClearFastDispatchTable();
        } else if (cache->dropped_seq.load(std::memory_order_acquire) != applied_dropped_seq) {
            ApplyDroppedFastmem();
        }
    }

    void InitJitStatePointers() {
        jit_state.callbacks = std::bit_cast<u64>(conf.callbacks);
        jit_state.jit_impl = std::bit_cast<u64>(this);
        jit_state.user_config = std::bit_cast<u64>(&conf);
        jit_state.tpidr_el0 = std::bit_cast<u64>(conf.tpidr_el0);
        jit_state.tpidrro_el0 = std::bit_cast<u64>(conf.tpidrro_el0);
        if (conf.global_monitor) {
            jit_state.exclusive_address = std::bit_cast<u64>(GetExclusiveMonitorAddressPointer(conf.global_monitor, conf.processor_id));
            jit_state.exclusive_value = std::bit_cast<u64>(GetExclusiveMonitorValuePointer(conf.global_monitor, conf.processor_id));
        }
        jit_state.fast_dispatch_table = std::bit_cast<u64>(FastDispatchTableData());
    }

    static CodePtr GetCurrentBlockThunk(void* thisptr) {
        Jit::Impl* this_ = static_cast<Jit::Impl*>(thisptr);
        return this_->GetCurrentBlock();
    }

    IR::LocationDescriptor GetCurrentLocation() const {
        return IR::LocationDescriptor{jit_state.GetUniqueHash()};
    }

    CodePtr GetCurrentBlock() {
        if (conf.counters) {
            ++conf.counters->block_lookups;
        }
        return GetBlock(GetCurrentLocation());
    }

    CodePtr GetCurrentSingleStep() {
        return GetBlock(A64::LocationDescriptor{GetCurrentLocation()}.SetSingleStepping(true));
    }

    static constexpr size_t MINIMUM_REMAINING_CODESIZE = 1 * 1024 * 1024;

    void TranslateBlock(LocationDescriptor location, MemoryReadCodeFuncType read) {
        ir_block.Reset(location);
        A64::Translate(ir_block, location, std::move(read), {conf.define_unpredictable_behaviour, conf.wall_clock_cntpct});
    }

    CodePtr GetBlock(IR::LocationDescriptor descriptor) {
        if (const CodePtr ptr = cache->TryLookupLockFree(descriptor.Value())) {
            return ptr;
        }
        {
            std::shared_lock lock{cache->mutex};
            if (cache->pending_ranges.empty()) {
                if (auto block = cache->emitter->GetBasicBlock(descriptor))
                    return block->entrypoint;
            }
        }

        const auto compile_start =
            conf.counters ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        while (true) {
            // Translated without the lock; an invalidation meanwhile may have changed the code.
            const u64 invalidations = cache->invalidations.load();
            const auto get_code = [this](u64 vaddr) { return conf.callbacks->MemoryReadCode(vaddr); };
            // LocationDescriptor ctor() does important ops (like tflags) do not skip
            auto const arch_descriptor = A64::LocationDescriptor{descriptor};
            TranslateBlock(arch_descriptor, get_code);
            Optimization::Optimize(ir_block, conf, cache->polyfill_options);

            // Another core may have emitted this exact block while we translated; avoid taking
            // the exclusive emit lock (and blocking other cores) when it is already published.
            if (invalidations == cache->invalidations.load()) {
                if (const CodePtr ptr = cache->TryLookupLockFree(descriptor.Value())) {
                    return ptr;
                }
            }

            std::unique_lock lock{cache->mutex};
            cache->ApplyRangesLocked(nullptr, conf.counters);
            if (auto block = cache->emitter->GetBasicBlock(descriptor))
                return block->entrypoint;
            if (invalidations != cache->invalidations.load())
                continue;

            auto& code = *cache->block_of_code;
            // A full far region alone need not evict every core's blocks. Under the emit
            // lock, fall back to inline stubs if the near region can still fit a whole block.
            const bool space_low = code.SpaceRemaining() < MINIMUM_REMAINING_CODESIZE &&
                                   !(conf.shared_code_cache && conf.compact_block_exits &&
                                     code.TryInlineFarCode(MINIMUM_REMAINING_CODESIZE));
            if (cache->pending_clear.load() || space_low) {
                if (cache->jit_states.size() > 1) {
                    // Other Jits may run the code: halt all, and clear once none runs.
                    cache->RequestClearLocked(space_low);
                    return cache->block_of_code->GetReturnFromRunCodeAddress();
                }
                if (space_low) {
                    cache->pending_full_clear.store(true);
                }
                // Immediately evacuate cache
                cache->ClearLocked(conf.counters);
                epoch = cache->epoch.load(std::memory_order_acquire);
                applied_dropped_seq = cache->dropped_seq.load(std::memory_order_acquire);
                jit_state.ResetRSB();
                ClearFastDispatchTable();
            }
            code.EnsureMemoryCommitted(MINIMUM_REMAINING_CODESIZE);

            const auto bdesc = cache->emitter->Emit(ir_block);
            cache->PublishLookupLocked(descriptor.Value(), bdesc.entrypoint);
            if (auto* module = cache->FindModuleLocked(arch_descriptor.PC())) {
                ++module->stats.jit_compiled;
            }
            if (conf.counters) {
                ++conf.counters->blocks_compiled;
                conf.counters->compile_ns += static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - compile_start)
                        .count());
                conf.counters->code_bytes = static_cast<std::uint64_t>(
                    cache->block_of_code->getCurr<const u8*>() -
                    reinterpret_cast<const u8*>(cache->block_of_code->GetCodeBegin()));
            }
            conf.callbacks->BlockCompiled(descriptor.Value());
            return bdesc.entrypoint;
        }
    }

public:
    PrecompileResult Precompile(std::uint64_t location, std::size_t keep_free) {
        ASSERT(!is_executing);
        const IR::LocationDescriptor descriptor{location};
        if (A64::LocationDescriptor{descriptor}.SingleStepping()) {
            return PrecompileResult::Unreadable;
        }
        if (cache->TryLookupLockFree(location)) {
            return PrecompileResult::Present;
        }
        while (true) {
            // Translated without the lock, like a lookup miss; an invalidation meanwhile retries.
            const u64 invalidations = cache->invalidations.load();
            bool readable = true;
            const auto get_code = [this, &readable](u64 vaddr) {
                const std::optional<u32> instruction = conf.callbacks->MemoryReadCode(vaddr);
                readable = readable && instruction.has_value();
                return instruction;
            };
            auto const arch_descriptor = A64::LocationDescriptor{descriptor};
            ir_block.Reset(arch_descriptor);
            A64::Translate(ir_block, arch_descriptor, get_code, {conf.define_unpredictable_behaviour, conf.wall_clock_cntpct});
            if (!readable) {
                return PrecompileResult::Unreadable;
            }
            Optimization::Optimize(ir_block, conf, cache->polyfill_options);

            std::unique_lock lock{cache->mutex};
            cache->ApplyRangesLocked(nullptr, conf.counters);
            if (cache->emitter->GetBasicBlock(descriptor)) {
                return PrecompileResult::Present;
            }
            if (invalidations != cache->invalidations.load()) {
                continue;
            }
            // Never the cache eviction GetBlock does when it runs out of space (nor one another
            // core asked for). keep_free is for the whole cache: with far code, the far (cold)
            // region keeps a quarter of it (the region is a quarter of the cache).
            BlockOfCode& code = *cache->block_of_code;
            const size_t far_keep_free = code.HasFarCode() ? keep_free / 4 : keep_free;
            if (cache->pending_clear.load() ||
                code.NearSpaceRemaining() < MINIMUM_REMAINING_CODESIZE + keep_free ||
                code.FarSpaceRemaining() < MINIMUM_REMAINING_CODESIZE + far_keep_free) {
                return PrecompileResult::Full;
            }
            code.EnsureMemoryCommitted(MINIMUM_REMAINING_CODESIZE);
            const auto bdesc = cache->emitter->Emit(ir_block);
            cache->PublishLookupLocked(location, bdesc.entrypoint);
            return PrecompileResult::Compiled;
        }
    }

    /// Near and far (cold) code together, of the (possibly shared) code cache.
    size_t CodeCacheUsed() const {
        std::shared_lock lock{cache->mutex};
        const BlockOfCode& code = *cache->block_of_code;
        return size_t(reinterpret_cast<const char*>(code.getCurr()) - reinterpret_cast<const char*>(code.GetCodeBegin())) +
               code.FarCodeUsed();
    }

private:

    IR::Block ir_block = {LocationDescriptor(0, FP::FPCR(0), false)};
    const UserConfig conf;
    A64JitState jit_state;
    std::shared_ptr<SharedCodeCache> cache;
    std::unique_ptr<A64EmitX64::FastDispatchSet[]> fast_dispatch_table;
    size_t fast_dispatch_table_entries = 0;
    /// The cache's epoch this Jit's RSB and fast dispatch table are valid for.
    u64 epoch = 0;
    /// Fastmem single-block evictions this Jit has applied to its fast dispatch table.
    u64 applied_dropped_seq = 0;
    /// The cache's invalidations this Jit has seen applied.
    u64 applied_invalidations = 0;
    bool is_executing = false;
    /// Whether this Jit runs code of the cache (SharedCodeCache::Enter).
    std::atomic<bool> running{false};
};

Jit::Jit(UserConfig conf)
        : impl(std::make_unique<Jit::Impl>(this, conf)) {}

Jit::~Jit() = default;

StaticStats Jit::CompileStatic(u64 base, std::span<const u32> text, size_t max_blocks) {
    return impl->CompileStatic(base, text, max_blocks);
}

StaticStats Jit::GetStaticStats(u64 base) const {
    return impl->GetStaticStats(base);
}

HaltReason Jit::Run() {
    return impl->Run();
}

HaltReason Jit::Step() {
    return impl->Step();
}

void Jit::ClearCache() {
    impl->ClearCache();
}

void Jit::InvalidateCacheRange(u64 start_address, size_t length) {
    impl->InvalidateCacheRange(start_address, length);
}

PrecompileResult Jit::Precompile(std::uint64_t location, std::size_t keep_free) {
    return impl->Precompile(location, keep_free);
}

std::size_t Jit::CodeCacheUsed() const {
    return impl->CodeCacheUsed();
}

void Jit::Reset() {
    impl->Reset();
}

void Jit::HaltExecution(HaltReason hr) {
    impl->HaltExecution(hr);
}

void Jit::ClearHalt(HaltReason hr) {
    impl->ClearHalt(hr);
}

u64 Jit::GetSP() const {
    return impl->GetSP();
}

void Jit::SetSP(u64 value) {
    impl->SetSP(value);
}

u64 Jit::GetPC() const {
    return impl->GetPC();
}

void Jit::SetPC(u64 value) {
    impl->SetPC(value);
}

u64 Jit::GetRegister(size_t index) const {
    return impl->GetRegister(index);
}

void Jit::SetRegister(size_t index, u64 value) {
    impl->SetRegister(index, value);
}

std::array<u64, 31> Jit::GetRegisters() const {
    return impl->GetRegisters();
}

void Jit::SetRegisters(const std::array<u64, 31>& value) {
    impl->SetRegisters(value);
}

Vector Jit::GetVector(size_t index) const {
    return impl->GetVector(index);
}

void Jit::SetVector(size_t index, Vector value) {
    impl->SetVector(index, value);
}

std::array<Vector, 32> Jit::GetVectors() const {
    return impl->GetVectors();
}

void Jit::SetVectors(const std::array<Vector, 32>& value) {
    impl->SetVectors(value);
}

u32 Jit::GetFpcr() const {
    return impl->GetFpcr();
}

void Jit::SetFpcr(u32 value) {
    impl->SetFpcr(value);
}

u32 Jit::GetFpsr() const {
    return impl->GetFpsr();
}

void Jit::SetFpsr(u32 value) {
    impl->SetFpsr(value);
}

u32 Jit::GetPstate() const {
    return impl->GetPstate();
}

void Jit::SetPstate(u32 value) {
    impl->SetPstate(value);
}

void Jit::ClearExclusiveState() {
    impl->ClearExclusiveState();
}

bool Jit::IsExecuting() const {
    return impl->IsExecuting();
}

std::string Jit::Disassemble() const {
    return impl->Disassemble();
}

}  // namespace Dynarmic::A64
