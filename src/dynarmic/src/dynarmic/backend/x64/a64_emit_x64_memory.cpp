// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <array>
#include <atomic>
#include <initializer_list>
#include <tuple>
#include <utility>

#include <fmt/format.h>
#include <fmt/ostream.h>
#include "common/atomic_ref.h"
#include "dynarmic/mcl/integer_of_size.hpp"
#include "dynarmic/backend/x64/xbyak.h"

#include "dynarmic/backend/x64/a64_emit_x64.h"
#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64_memory.h"
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/common/spin_lock_x64.h"
#include "dynarmic/interface/exclusive_monitor.h"

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

static void RecordFastmemFault(u64 jit_state, bool recompile) {
    static_assert(ABI_JIT_PTR == HostLoc::R15);
    const auto* state = std::bit_cast<const A64JitState*>(jit_state);
    const auto* config = std::bit_cast<const A64::UserConfig*>(state->user_config);
    if (auto* counters = config->counters) {
        static_assert(::Common::AtomicRef<u64>::is_always_lock_free);
        ::Common::AtomicRef<u64>{counters->fastmem_faults}.fetch_add(1, std::memory_order_relaxed);
        if (recompile) {
            ::Common::AtomicRef<u64>{counters->fastmem_recompiles}.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

static void RecordInvalidatedBlocks(u64 jit_state, size_t count, size_t bytes) {
    static_assert(ABI_JIT_PTR == HostLoc::R15);
    const auto* state = std::bit_cast<const A64JitState*>(jit_state);
    const auto* config = std::bit_cast<const A64::UserConfig*>(state->user_config);
    if (auto* counters = config->counters; counters != nullptr && count != 0) {
        static_assert(::Common::AtomicRef<u64>::is_always_lock_free);
        ::Common::AtomicRef<u64>{counters->blocks_invalidated}.fetch_add(count, std::memory_order_relaxed);
        ::Common::AtomicRef<u64>{counters->invalidated_bytes}.fetch_add(bytes, std::memory_order_relaxed);
    }
}

void A64EmitX64::GenMemory128Accessors() {
    code.align();
    memory_read_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    JitCallback(Devirtualize<&A64::UserCallbacks::MemoryRead128>(conf.callbacks)).EmitCallWithReturnPointer(code, [&](Xbyak::Reg64 return_value_ptr, [[maybe_unused]] RegList args) {
        code.mov(code.ABI_PARAM3, code.ABI_PARAM2);
        code.lea(rsp, ptr[rsp - (8 + 16 + ABI_SHADOW_SPACE)]);
        code.lea(return_value_ptr, ptr[rsp + ABI_SHADOW_SPACE]);
    });
    code.movups(xmm1, xword[code.ABI_RETURN]);
    code.add(rsp, 8 + 16 + ABI_SHADOW_SPACE);
#else
    code.lea(rsp, ptr[rsp - 8]);
    JitCallback(Devirtualize<&A64::UserCallbacks::MemoryRead128>(conf.callbacks)).EmitCall(code);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(xmm1, code.ABI_RETURN);
        code.pinsrq(xmm1, code.ABI_RETURN2, 1);
    } else {
        code.movq(xmm1, code.ABI_RETURN);
        code.movq(xmm2, code.ABI_RETURN2);
        code.punpcklqdq(xmm1, xmm2);
    }
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_read_128, code.getCurr(), "a64_memory_read_128");

    code.align();
    memory_write_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    code.lea(rsp, ptr[rsp - (8 + 16 + ABI_SHADOW_SPACE)]);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
    code.movaps(xword[code.ABI_PARAM3], xmm1);
    JitCallback(Devirtualize<&A64::UserCallbacks::MemoryWrite128>(conf.callbacks)).EmitCall(code);
    code.add(rsp, 8 + 16 + ABI_SHADOW_SPACE);
#else
    code.lea(rsp, ptr[rsp - 8]);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(code.ABI_PARAM3, xmm1);
        code.pextrq(code.ABI_PARAM4, xmm1, 1);
    } else {
        code.movq(code.ABI_PARAM3, xmm1);
        code.punpckhqdq(xmm1, xmm1);
        code.movq(code.ABI_PARAM4, xmm1);
    }
    JitCallback(Devirtualize<&A64::UserCallbacks::MemoryWrite128>(conf.callbacks)).EmitCall(code);
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_write_128, code.getCurr(), "a64_memory_write_128");

    code.align();
    memory_exclusive_write_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    code.lea(rsp, ptr[rsp - (8 + 32 + ABI_SHADOW_SPACE)]);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
    code.lea(code.ABI_PARAM4, ptr[rsp + ABI_SHADOW_SPACE + 16]);
    code.movaps(xword[code.ABI_PARAM3], xmm1);
    code.movaps(xword[code.ABI_PARAM4], xmm2);
    JitCallback(Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive128>(conf.callbacks)).EmitCall(code);
    code.add(rsp, 8 + 32 + ABI_SHADOW_SPACE);
#else
    code.lea(rsp, ptr[rsp - 8]);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(code.ABI_PARAM3, xmm1);
        code.pextrq(code.ABI_PARAM4, xmm1, 1);
        code.movq(code.ABI_PARAM5, xmm2);
        code.pextrq(code.ABI_PARAM6, xmm2, 1);
    } else {
        code.movq(code.ABI_PARAM3, xmm1);
        code.punpckhqdq(xmm1, xmm1);
        code.movq(code.ABI_PARAM4, xmm1);
        code.movq(code.ABI_PARAM5, xmm2);
        code.punpckhqdq(xmm2, xmm2);
        code.movq(code.ABI_PARAM6, xmm2);
    }
    JitCallback(Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive128>(conf.callbacks)).EmitCall(code);
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_exclusive_write_128, code.getCurr(), "a64_memory_exclusive_write_128");
}

void A64EmitX64::GenFastmemFallbacks() {
    const std::initializer_list<int> idxes{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const std::array<std::pair<size_t, ArgCallback>, 4> read_callbacks{{
        {8, JitCallback(Devirtualize<&A64::UserCallbacks::MemoryRead>(conf.callbacks))},
        {16, JitCallback(Devirtualize<&A64::UserCallbacks::MemoryRead>(conf.callbacks))},
        {32, JitCallback(Devirtualize<&A64::UserCallbacks::MemoryRead>(conf.callbacks))},
        {64, JitCallback(Devirtualize<&A64::UserCallbacks::MemoryRead>(conf.callbacks))},
    }};
    const std::array<std::pair<size_t, ArgCallback>, 4> write_callbacks{{
        {8, JitCallback(Devirtualize<&A64::UserCallbacks::MemoryWrite>(conf.callbacks))},
        {16, JitCallback(Devirtualize<&A64::UserCallbacks::MemoryWrite>(conf.callbacks))},
        {32, JitCallback(Devirtualize<&A64::UserCallbacks::MemoryWrite>(conf.callbacks))},
        {64, JitCallback(Devirtualize<&A64::UserCallbacks::MemoryWrite>(conf.callbacks))},
    }};
    const std::array<std::pair<size_t, ArgCallback>, 4> exclusive_write_callbacks{{
        {8, JitCallback(Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive8>(conf.callbacks))},
        {16, JitCallback(Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive16>(conf.callbacks))},
        {32, JitCallback(Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive32>(conf.callbacks))},
        {64, JitCallback(Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive64>(conf.callbacks))},
    }};

    for (auto const ordered : {false, true}) {
        for (auto const vaddr_idx : idxes) {
            if (vaddr_idx == 4 || vaddr_idx == 15) {
                continue;
            }

            for (int value_idx : idxes) {
                code.align();
                const auto read128 = code.getCurr<void (*)()>();
                read_fallbacks[ordered][FallbackBitsizeIndex(128)][vaddr_idx][value_idx] = read128;
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(value_idx));
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                if (ordered) {
                    code.mfence();
                }
                code.call(memory_read_128);
                if (value_idx != 1) {
                    code.movaps(Xbyak::Xmm{value_idx}, xmm1);
                }
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(value_idx));
                code.ret();
                PerfMapRegister(read128, code.getCurr(), "a64_read_fallback_128");

                code.align();
                const auto write128 = code.getCurr<void (*)()>();
                write_fallbacks[ordered][FallbackBitsizeIndex(128)][vaddr_idx][value_idx] = write128;
                ABI_PushCallerSaveRegistersAndAdjustStack(code);
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                if (value_idx != 1) {
                    code.movaps(xmm1, Xbyak::Xmm{value_idx});
                }
                code.call(memory_write_128);
                if (ordered) {
                    code.mfence();
                }
                ABI_PopCallerSaveRegistersAndAdjustStack(code);
                code.ret();
                PerfMapRegister(write128, code.getCurr(), "a64_write_fallback_128");

                code.align();
                const auto excl128 = code.getCurr<void (*)()>();
                exclusive_write_fallbacks[ordered][FallbackBitsizeIndex(128)][vaddr_idx][value_idx] = excl128;
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                if (value_idx != 1) {
                    code.movaps(xmm1, Xbyak::Xmm{value_idx});
                }
                if (code.HasHostFeature(HostFeature::SSE41)) {
                    code.movq(xmm2, rax);
                    code.pinsrq(xmm2, rdx, 1);
                } else {
                    code.movq(xmm2, rax);
                    code.movq(xmm0, rdx);
                    code.punpcklqdq(xmm2, xmm0);
                }
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                code.call(memory_exclusive_write_128);
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                code.ret();
                PerfMapRegister(excl128, code.getCurr(), "a64_exclusive_write_fallback_128");

                if (value_idx == 4 || value_idx == 15) {
                    continue;
                }

                for (const auto& [bitsize, callback] : read_callbacks) {
                    code.align();
                    const auto read_fn = code.getCurr<void (*)()>();
                    read_fallbacks[ordered][FallbackBitsizeIndex(bitsize)][vaddr_idx][value_idx] = read_fn;
                    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(value_idx));
                    // params = { this, vaddr, size }
                    if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                    }
                    code.mov(code.ABI_PARAM3, bitsize / CHAR_BIT);
                    if (ordered) code.mfence();
                    callback.EmitCall(code);
                    if (value_idx != code.ABI_RETURN.getIdx()) {
                        code.mov(Xbyak::Reg64{value_idx}, code.ABI_RETURN);
                    }
                    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(value_idx));
                    code.ZeroExtendFrom(bitsize, Xbyak::Reg64{value_idx});
                    code.ret();
                    PerfMapRegister(read_fn, code.getCurr(), fmt::format("a64_read_fallback_{}", bitsize));
                }

                for (const auto& [bitsize, callback] : write_callbacks) {
                    code.align();
                    const auto write_fn = code.getCurr<void (*)()>();
                    write_fallbacks[ordered][FallbackBitsizeIndex(bitsize)][vaddr_idx][value_idx] = write_fn;
                    ABI_PushCallerSaveRegistersAndAdjustStack(code);
                    // params = { this, vaddr, value, size }
                    if (vaddr_idx == code.ABI_PARAM3.getIdx() && value_idx == code.ABI_PARAM2.getIdx()) {
                        code.xchg(code.ABI_PARAM2, code.ABI_PARAM3);
                    } else if (vaddr_idx == code.ABI_PARAM3.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                    } else {
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                        if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                            code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        }
                    }
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM3);
                    code.mov(code.ABI_PARAM4, bitsize / CHAR_BIT);
                    callback.EmitCall(code);
                    if (ordered) code.mfence();
                    ABI_PopCallerSaveRegistersAndAdjustStack(code);
                    code.ret();
                    PerfMapRegister(write_fn, code.getCurr(), fmt::format("a64_write_fallback_{}", bitsize));
                }

                for (const auto& [bitsize, callback] : exclusive_write_callbacks) {
                    code.align();
                    const auto excl_fn = code.getCurr<void (*)()>();
                    exclusive_write_fallbacks[ordered][FallbackBitsizeIndex(bitsize)][vaddr_idx][value_idx] = excl_fn;
                    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                    if (vaddr_idx == code.ABI_PARAM3.getIdx() && value_idx == code.ABI_PARAM2.getIdx()) {
                        code.xchg(code.ABI_PARAM2, code.ABI_PARAM3);
                    } else if (vaddr_idx == code.ABI_PARAM3.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                    } else {
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                        if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                            code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        }
                    }
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM3);
                    code.mov(code.ABI_PARAM4, rax);
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM4);
                    callback.EmitCall(code);
                    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                    code.ret();
                    PerfMapRegister(excl_fn, code.getCurr(), fmt::format("a64_exclusive_write_fallback_{}", bitsize));
                }
            }

            if (ordered || !conf.fp_memory_in_xmm) {
                continue;
            }
            // Move the value through a GPR for the fallbacks above. The push also keeps the stack
            // aligned for them.
            const Xbyak::Reg64 tmp = vaddr_idx == rax.getIdx() ? rcx : rax;
            for (const size_t bitsize : {32, 64}) {
                for (int value_idx = 1; value_idx < 16; ++value_idx) {
                    code.align();
                    const auto read_fn = code.getCurr<void (*)()>();
                    read_fallbacks[ordered][FallbackXmmIndex(bitsize)][vaddr_idx][value_idx] = read_fn;
                    code.push(tmp);
                    code.call(read_fallbacks[ordered][FallbackBitsizeIndex(bitsize)][vaddr_idx][tmp.getIdx()]);
                    code.movq(Xbyak::Xmm{value_idx}, tmp);
                    code.pop(tmp);
                    code.ret();
                    PerfMapRegister(read_fn, code.getCurr(), fmt::format("a64_read_fallback_xmm_{}", bitsize));

                    code.align();
                    const auto write_fn = code.getCurr<void (*)()>();
                    write_fallbacks[ordered][FallbackXmmIndex(bitsize)][vaddr_idx][value_idx] = write_fn;
                    code.push(tmp);
                    code.movq(tmp, Xbyak::Xmm{value_idx});
                    code.call(write_fallbacks[ordered][FallbackBitsizeIndex(bitsize)][vaddr_idx][tmp.getIdx()]);
                    code.pop(tmp);
                    code.ret();
                    PerfMapRegister(write_fn, code.getCurr(), fmt::format("a64_write_fallback_xmm_{}", bitsize));
                }
            }
        }
    }
}

ArgCallback A64EmitX64::JitCallback(const ArgCallback& cb) const {
    return cb.ArgFromJitState(offsetof(A64JitState, callbacks), std::bit_cast<u64>(conf.callbacks));
}

void A64EmitX64::EmitUserConfigPointer(Xbyak::Reg64 reg) {
    code.mov(reg, qword[code.ABI_JIT_PTR + offsetof(A64JitState, user_config)]);
}

void A64EmitX64::EmitExclusiveAddressPointer(Xbyak::Reg64 reg) {
    code.mov(reg, qword[code.ABI_JIT_PTR + offsetof(A64JitState, exclusive_address)]);
}

void A64EmitX64::EmitExclusiveValuePointer(Xbyak::Reg64 reg) {
    code.mov(reg, qword[code.ABI_JIT_PTR + offsetof(A64JitState, exclusive_value)]);
}

#define Axx A64
#include "dynarmic/backend/x64/emit_x64_memory.cpp.inc"
#undef Axx

void A64EmitX64::EmitA64ReadMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<8, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<16, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<32, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<64, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<8, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<16, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<32, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<64, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<128, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64ClearExclusive(A64EmitContext&, IR::Inst*) {
    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(A64JitState, exclusive_state)], u8(0));
}

void A64EmitX64::EmitA64ExclusiveReadMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<8, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<8, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<16, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<16, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<32, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<32, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<64, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<64, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<128, &A64::UserCallbacks::MemoryWriteExclusive128>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<128, &A64::UserCallbacks::MemoryWriteExclusive128>(ctx, inst);
    }
}

namespace {

template<std::size_t bitsize>
bool CallMemoryWriteExclusive(const A64::UserConfig& conf, u64 vaddr, mcl::unsigned_integer_of_size<bitsize> value,
                              mcl::unsigned_integer_of_size<bitsize> expected) {
    if constexpr (bitsize == 8) {
        return conf.callbacks->MemoryWriteExclusive8(vaddr, value, expected);
    } else if constexpr (bitsize == 16) {
        return conf.callbacks->MemoryWriteExclusive16(vaddr, value, expected);
    } else if constexpr (bitsize == 32) {
        return conf.callbacks->MemoryWriteExclusive32(vaddr, value, expected);
    } else {
        return conf.callbacks->MemoryWriteExclusive64(vaddr, value, expected);
    }
}

// Returns false when the instruction must not retire: a memory abort is pending after the read,
// or the exclusive store failed while a halt is pending. As with the exclusive load/store loop
// this replaces, Run then returns at the instruction with no register changed. Other failed
// stores retry. On success *value is the old memory value.
template<std::size_t bitsize, typename NewValue>
bool AtomicFallback(const A64::UserConfig* conf, u64 vaddr, u64* value, const u32* halt_reason, NewValue new_value) {
    using T = mcl::unsigned_integer_of_size<bitsize>;
    const bool use_monitor = conf->global_monitor != nullptr &&
                             !conf->HasOptimization(OptimizationFlag::Unsafe_IgnoreGlobalMonitor);
    const auto pending = [halt_reason](u32 mask) {
        return (::Common::AtomicRef<const u32>{*halt_reason}.load(std::memory_order_relaxed) & mask) != 0;
    };
    for (;;) {
        T old_val;
        if (use_monitor) {
            old_val = conf->global_monitor->ReadAndMark<T>(conf->processor_id, vaddr, [&]() -> T {
                return static_cast<T>(conf->callbacks->MemoryRead(vaddr, bitsize / CHAR_BIT));
            });
        } else {
            old_val = static_cast<T>(conf->callbacks->MemoryRead(vaddr, bitsize / CHAR_BIT));
        }
        if (pending(static_cast<u32>(HaltReason::MemoryAbort))) {
            return false;
        }
        const T new_val = new_value(old_val);
        bool ok;
        if (use_monitor) {
            ok = conf->global_monitor->DoExclusiveOperation<T>(conf->processor_id, vaddr, [&](T expected) -> bool {
                return CallMemoryWriteExclusive<bitsize>(*conf, vaddr, new_val, expected);
            });
        } else {
            ok = CallMemoryWriteExclusive<bitsize>(*conf, vaddr, new_val, old_val);
        }
        if (ok) {
            *value = static_cast<u64>(old_val);
            return true;
        }
        if (pending(~u32{0})) {
            return false;
        }
    }
}

// value: the operand in, the old memory value out.
template<std::size_t bitsize, bool is_add>
bool AtomicRmwFallback(const A64::UserConfig* conf, u64 vaddr, u64* value, const u32* halt_reason) {
    using T = mcl::unsigned_integer_of_size<bitsize>;
    const T operand = static_cast<T>(*value);
    return AtomicFallback<bitsize>(conf, vaddr, value, halt_reason, [operand](T old_val) -> T {
        return is_add ? static_cast<T>(old_val + operand) : operand;
    });
}

// pair: expected and desired in, the old memory value out in pair[0].
template<std::size_t bitsize>
bool AtomicCasFallback(const A64::UserConfig* conf, u64 vaddr, u64* pair, const u32* halt_reason) {
    using T = mcl::unsigned_integer_of_size<bitsize>;
    const T expected = static_cast<T>(pair[0]);
    const T desired = static_cast<T>(pair[1]);
    return AtomicFallback<bitsize>(conf, vaddr, pair, halt_reason, [expected, desired](T old_val) -> T {
        return old_val == expected ? desired : old_val;
    });
}

}  // namespace

void A64EmitX64::EmitAtomicNotRetired(IR::Inst* inst) {
    const A64::LocationDescriptor current_location{IR::LocationDescriptor{inst->GetArg(0).GetU64()}};
    code.mov(rax, current_location.PC());
    code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
    code.ForceReturnFromRunCode();
}

// Calls an atomic fallback from a fastmem stub, leaving the old value in result. When the
// instruction does not retire, the stub leaves the block instead of returning to it.
void A64EmitX64::EmitAtomicStubCall(IR::Inst* inst, Xbyak::Reg64 result, AtomicFallbackFn fallback) {
    code.lea(code.ABI_PARAM3, code.ptr[rsp + ABI_SHADOW_SPACE]);
    code.lea(code.ABI_PARAM4, code.ptr[code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)]);
    code.CallFunction(fallback);
    Xbyak::Label not_retired;
    code.test(al, al);
    code.mov(result, qword[rsp + ABI_SHADOW_SPACE]);
    code.lea(rsp, ptr[rsp + 16 + ABI_SHADOW_SPACE]);
    code.jz(not_retired, code.T_NEAR);
    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(result.getIdx()));
    code.ret();
    code.L(not_retired);
    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(result.getIdx()));
    code.add(rsp, 8);
    EmitAtomicNotRetired(inst);
}

// Calls an atomic fallback after HostCall with the in/out buffer at [rsp + ABI_SHADOW_SPACE],
// leaving the old value in rax.
void A64EmitX64::EmitAtomicHostCall(A64EmitContext& ctx, IR::Inst* inst, AtomicFallbackFn fallback) {
    EmitUserConfigPointer(code.ABI_PARAM1);
    code.lea(code.ABI_PARAM3, code.ptr[rsp + ABI_SHADOW_SPACE]);
    code.lea(code.ABI_PARAM4, code.ptr[code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)]);
    code.CallFunction(fallback);
    code.movzx(code.ABI_PARAM1.cvt32(), al);
    code.mov(rax, qword[rsp + ABI_SHADOW_SPACE]);
    ctx.reg_alloc.ReleaseStackSpace(code, 16 + ABI_SHADOW_SPACE);
    Xbyak::Label retired;
    code.test(code.ABI_PARAM1.cvt32(), code.ABI_PARAM1.cvt32());
    code.jnz(retired);
    EmitAtomicNotRetired(inst);
    code.L(retired);
}

template<std::size_t bitsize, bool is_add>
void A64EmitX64::EmitAtomicRmw(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto fastmem_marker =
        (conf.fastmem_exclusive_access && conf.HasOptimization(OptimizationFlag::Unsafe_IgnoreGlobalMonitor))
            ? ShouldFastmem(ctx, inst)
            : std::nullopt;

    if (!fastmem_marker) {
        ctx.reg_alloc.HostCall(code, inst, {}, args[1], args[2]);
        ctx.reg_alloc.AllocStackSpace(code, 16 + ABI_SHADOW_SPACE);
        code.mov(qword[rsp + ABI_SHADOW_SPACE], code.ABI_PARAM3);
        EmitAtomicHostCall(ctx, inst, &AtomicRmwFallback<bitsize, is_add>);
        return;
    }

    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const Xbyak::Reg64 val = ctx.reg_alloc.UseScratchGpr(code, args[2]);
    SharedLabel abort = ctx.GenSharedLabel();
    SharedLabel end = ctx.GenSharedLabel();
    bool require_abort_handling = false;

    const auto dest_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);
    const auto location = code.getCurr();
    if constexpr (is_add) {
        code.lock();
        switch (bitsize) {
        case 8:
            code.xadd(code.byte[dest_ptr], val.cvt8());
            break;
        case 16:
            code.xadd(word[dest_ptr], val.cvt16());
            break;
        case 32:
            code.xadd(dword[dest_ptr], val.cvt32());
            break;
        case 64:
            code.xadd(qword[dest_ptr], val);
            break;
        default:
            UNREACHABLE();
        }
    } else {
        switch (bitsize) {
        case 8:
            code.xchg(code.byte[dest_ptr], val.cvt8());
            break;
        case 16:
            code.xchg(word[dest_ptr], val.cvt16());
            break;
        case 32:
            code.xchg(dword[dest_ptr], val.cvt32());
            break;
        case 64:
            code.xchg(qword[dest_ptr], val);
            break;
        default:
            UNREACHABLE();
        }
    }
    const auto resume = code.getCurr();
    if constexpr (bitsize == 8) {
        code.movzx(val.cvt32(), val.cvt8());
    } else if constexpr (bitsize == 16) {
        code.movzx(val.cvt32(), val.cvt16());
    }
    code.L(*end);

    ColdEmits(code, ctx).emplace_back([=, this] {
        const auto stub = code.getCurr<void (*)()>();
        ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(val.getIdx()));
        code.sub(rsp, 16 + ABI_SHADOW_SPACE);
        code.mov(qword[rsp + ABI_SHADOW_SPACE], val);
        if (vaddr.getIdx() != code.ABI_PARAM2.getIdx()) {
            code.mov(code.ABI_PARAM2, vaddr);
        }
        EmitUserConfigPointer(code.ABI_PARAM1);
        EmitAtomicStubCall(inst, val, &AtomicRmwFallback<bitsize, is_add>);

        AddFastmemPatch(location, resume, stub, *fastmem_marker, conf.recompile_on_exclusive_fastmem_failure);

        if (require_abort_handling) {
            code.L(*abort);
            code.call(stub);
            code.jmp(*end, code.T_NEAR);
        }
    });

    ctx.reg_alloc.DefineValue(code, inst, val);
}

template<std::size_t bitsize>
void A64EmitX64::EmitAtomicCas(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto fastmem_marker =
        (conf.fastmem_exclusive_access && conf.HasOptimization(OptimizationFlag::Unsafe_IgnoreGlobalMonitor))
            ? ShouldFastmem(ctx, inst)
            : std::nullopt;

    if (!fastmem_marker) {
        ctx.reg_alloc.HostCall(code, inst, {}, args[1], args[2], args[3]);
        ctx.reg_alloc.AllocStackSpace(code, 16 + ABI_SHADOW_SPACE);
        code.mov(qword[rsp + ABI_SHADOW_SPACE], code.ABI_PARAM3);
        code.mov(qword[rsp + ABI_SHADOW_SPACE + 8], code.ABI_PARAM4);
        EmitAtomicHostCall(ctx, inst, &AtomicCasFallback<bitsize>);
        return;
    }

    ctx.reg_alloc.UseScratch(code, args[2], HostLoc::RAX);
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const Xbyak::Reg64 desired = ctx.reg_alloc.UseGpr(code, args[3]);
    SharedLabel abort = ctx.GenSharedLabel();
    SharedLabel end = ctx.GenSharedLabel();
    bool require_abort_handling = false;

    const auto dest_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);
    const auto location = code.getCurr();
    code.lock();
    switch (bitsize) {
    case 8:
        code.cmpxchg(code.byte[dest_ptr], desired.cvt8());
        break;
    case 16:
        code.cmpxchg(word[dest_ptr], desired.cvt16());
        break;
    case 32:
        code.cmpxchg(dword[dest_ptr], desired.cvt32());
        break;
    case 64:
        code.cmpxchg(qword[dest_ptr], desired);
        break;
    default:
        UNREACHABLE();
    }
    const auto resume = code.getCurr();
    if constexpr (bitsize == 8) {
        code.movzx(eax, al);
    } else if constexpr (bitsize == 16) {
        code.movzx(eax, ax);
    }
    code.L(*end);

    ColdEmits(code, ctx).emplace_back([=, this] {
        const auto stub = code.getCurr<void (*)()>();
        ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
        code.sub(rsp, 16 + ABI_SHADOW_SPACE);
        code.mov(qword[rsp + ABI_SHADOW_SPACE], rax);
        code.mov(qword[rsp + ABI_SHADOW_SPACE + 8], desired);
        if (vaddr.getIdx() != code.ABI_PARAM2.getIdx()) {
            code.mov(code.ABI_PARAM2, vaddr);
        }
        EmitUserConfigPointer(code.ABI_PARAM1);
        EmitAtomicStubCall(inst, rax, &AtomicCasFallback<bitsize>);

        AddFastmemPatch(location, resume, stub, *fastmem_marker, conf.recompile_on_exclusive_fastmem_failure);

        if (require_abort_handling) {
            code.L(*abort);
            code.call(stub);
            code.jmp(*end, code.T_NEAR);
        }
    });

    ctx.reg_alloc.DefineValue(code, inst, rax);
}

void A64EmitX64::EmitA64AtomicAdd8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicRmw<8, true>(ctx, inst);
}
void A64EmitX64::EmitA64AtomicAdd16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicRmw<16, true>(ctx, inst);
}
void A64EmitX64::EmitA64AtomicAdd32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicRmw<32, true>(ctx, inst);
}
void A64EmitX64::EmitA64AtomicAdd64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicRmw<64, true>(ctx, inst);
}
void A64EmitX64::EmitA64AtomicSwap8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicRmw<8, false>(ctx, inst);
}
void A64EmitX64::EmitA64AtomicSwap16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicRmw<16, false>(ctx, inst);
}
void A64EmitX64::EmitA64AtomicSwap32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicRmw<32, false>(ctx, inst);
}
void A64EmitX64::EmitA64AtomicSwap64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicRmw<64, false>(ctx, inst);
}
void A64EmitX64::EmitA64AtomicCas8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicCas<8>(ctx, inst);
}
void A64EmitX64::EmitA64AtomicCas16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicCas<16>(ctx, inst);
}
void A64EmitX64::EmitA64AtomicCas32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicCas<32>(ctx, inst);
}
void A64EmitX64::EmitA64AtomicCas64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicCas<64>(ctx, inst);
}

void A64EmitX64::EmitCheckMemoryAbort(A64EmitContext&, IR::Inst* inst, Xbyak::Label* end) {
    if (!conf.check_halt_on_memory_access) {
        return;
    }

    Xbyak::Label skip;

    const A64::LocationDescriptor current_location{IR::LocationDescriptor{inst->GetArg(0).GetU64()}};

    code.test(dword[code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], static_cast<u32>(HaltReason::MemoryAbort));
    if (end) {
        code.jz(*end, code.T_NEAR);
    } else {
        code.jz(skip, code.T_NEAR);
    }
    code.mov(rax, current_location.PC());
    code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
    code.ForceReturnFromRunCode();
    code.L(skip);
}

}  // namespace Dynarmic::Backend::X64
