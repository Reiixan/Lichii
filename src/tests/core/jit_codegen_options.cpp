// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The x86-64 code generation options ArmDynarmic64 turns on (register allocation, zero-extends,
// address folding, block layout, host flags, host call/ret) must not change what guest code
// computes: every program runs with the options off and on and must end in the same state.

#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <tuple>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#if defined(__linux__) && defined(ARCHITECTURE_x86_64) && !defined(_M_ARM64EC)
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
extern char** environ;
#endif

#include "common/common_types.h"

// dynarmic's internal headers are written for dynarmic's own warning flags. This test pulls them
// into a target built with the project's -Werror=shadow, which they do not pass on GCC.
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opcodes.h"
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

// Prefer the project's arch macro (covers MSVC _M_X64). Exclude ARM64EC, which also defines _M_X64.
#if defined(ARCHITECTURE_x86_64) && !defined(_M_ARM64EC)
#include "jit_codegen_test_env.h"

namespace {

using namespace Dynarmic;
using Vector = A64::Vector;

using JitTest::EnableCodegenOptions;
using JitTest::Svc0;

struct State {
    std::array<u64, 31> regs;
    std::array<Vector, 32> vecs;
    u64 sp;
    u64 pc;
    u32 nzcv;
    u32 fpsr;
    std::map<u64, u8> memory;
    bool operator==(const State&) const = default;
};

/// FPSR without the cumulative exception bits: host callbacks run under the guest's MXCSR and
/// can leave flags in it (a hash map insert sets IXC) with either setting.
State Capture(A64::Jit& jit, std::map<u64, u8> memory) {
    return State{jit.GetRegisters(), jit.GetVectors(), jit.GetSP(), jit.GetPC(), jit.GetPstate() & 0xF000'0000,
                 jit.GetFpsr() & ~u32{0x9F}, std::move(memory)};
}

class RandomBlockEnv final : public JitTest::BlockEnv {
public:
    bool MemoryWriteExclusive8(u64 vaddr, u8 value, u8) override { return Write(vaddr, value, 1); }
    bool MemoryWriteExclusive16(u64 vaddr, u16 value, u16) override { return Write(vaddr, value, 2); }
    bool MemoryWriteExclusive32(u64 vaddr, u32 value, u32) override { return Write(vaddr, value, 4); }
    bool MemoryWriteExclusive64(u64 vaddr, u64 value, u64) override { return Write(vaddr, value, 8); }
    bool MemoryWriteExclusive128(u64 vaddr, Vector value, Vector) override {
        MemoryWrite128(vaddr, value);
        return true;
    }

private:
    bool Write(u64 vaddr, u64 value, size_t size) {
        MemoryWrite(vaddr, value, size);
        return true;
    }
};

/// One A64 encoding class from the decoder table: fixed bits and the bits that may vary.
struct Encoding {
    u32 bits = 0;
    u32 mask = 0;
};

std::vector<Encoding> TestableEncodings() {
    const std::vector<std::tuple<std::string, const char*>> list{
#define INST(fn, name, bitstring) {#fn, bitstring},
#include "dynarmic/frontend/A64/decoder/a64.inc"
#undef INST
    };
    // System instructions read or write host-side state; the translator asserts on some
    // encodings of the complex FP ops; the SM4 S-box needs the table in the low 2 GiB with
    // either setting.
    const std::vector<std::string> excluded{
        "UnallocatedEncoding", "SVC", "BRK", "MSR_reg", "MSR_imm", "MRS", "SYS",
        "FCADD_vec", "FCMLA_vec", "FCMLA_elt", "SM4E", "SM4EKEY",
    };
    std::vector<Encoding> result;
    for (const auto& [fn, bitstring] : list) {
        if (std::find(excluded.begin(), excluded.end(), fn) != excluded.end()) {
            continue;
        }
        Encoding encoding;
        for (size_t i = 0; i < 32; ++i) {
            const u32 bit = 1u << (31 - i);
            if (bitstring[i] == '0' || bitstring[i] == '1') {
                encoding.mask |= bit;
                encoding.bits |= bitstring[i] == '1' ? bit : 0;
            }
        }
        result.push_back(encoding);
    }
    return result;
}

bool ShouldTest(u32 instruction, u64 pc, bool is_last) {
    const A64::LocationDescriptor location{pc, {}};
    IR::Block block{location};
    if (!A64::TranslateSingleInstruction(block, location, instruction) && !is_last) {
        return false;
    }
    return std::none_of(block.instructions.begin(), block.instructions.end(), [](const IR::Inst& inst) {
        switch (inst.GetOpcode()) {
        case IR::Opcode::A64ExceptionRaised:
        case IR::Opcode::A64CallSupervisor:
        case IR::Opcode::A64DataCacheOperationRaised:
        case IR::Opcode::A64InstructionCacheOperationRaised:
        case IR::Opcode::A64GetCNTPCT:
            return true;
        default:
            return false;
        }
    });
}

TEST_CASE("Integer selects after floating-point compares respect unordered inputs",
          "[jit_codegen_options][fp_integer_select]") {
    // Adjacent ARM conditions are inverses. Select the even condition, then invert for odd.
    const auto passes = [](u32 nzcv, u32 cond) {
        const bool n = nzcv & 8;
        const bool z = nzcv & 4;
        const bool c = nzcv & 2;
        const bool v = nzcv & 1;
        const bool tests[] = {z, c, n, v, c && !z, n == v, !z && (n == v)};
        return tests[cond / 2] != bool(cond & 1);
    };
    for (const bool reuse : {false, true}) {
        for (const bool overwrite : {false, true}) {
            RandomBlockEnv env;
            ExclusiveMonitor monitor{1};
            A64::UserConfig cfg{};
            cfg.callbacks = &env;
            cfg.global_monitor = &monitor;
            cfg.enable_cycle_counting = false;
            EnableCodegenOptions(cfg);
            cfg.reuse_host_flags = reuse;
            cfg.omit_block_frame = false;
            A64::Jit jit{cfg};
            env.jit = &jit;
            for (u32 wide : {0U, 1U}) {
                for (u32 signaling : {0U, 1U}) {
                    for (u32 cond = 0; cond < 14; ++cond) {
                        const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
                        const u64 sign = wide ? 1ULL << 63 : 1ULL << 31;
                        const u64 inf = wide ? 0x7ff0000000000000ULL : 0x7f800000ULL;
                        const u64 qnan = inf | (wide ? 1ULL << 51 : 1ULL << 22);
                        // FCMP(E) followed by CSET or CSEL. A second FCMP
                        // overwrites NZCV, or a CSET reads it again.
                        const u32 select = wide ? 0x9a830042U : 0x1a830042U;
                        const u32 set = wide ? 0x9a9f07e2U : 0x1a9f07e2U;
                        struct Pair {
                            u64 a, b;
                            u32 flags;
                        };
                        const Pair inputs[] = {
                            {one, one, 6},      {0, sign, 6},         {one, 0, 2},
                            {0, one, 8},        {one | sign, one, 8}, {inf, one, 2},
                            {inf | sign, 0, 8}, {inf, inf, 6},        {one, qnan, 3},
                            {qnan, one, 3},     {inf | 1, one, 3},    {one, inf | 1, 3},
                            {qnan, inf | 1, 3}};
                        for (const bool cset : {false, true}) {
                            env.code_start += 0x100;
                            env.code = {0x1e212000U | (wide << 22) | (signaling << 4),
                                        cset ? set | ((cond ^ 1U) << 12) : select | (cond << 12),
                                        overwrite ? 0x1e242080U : 0x9a9f17e5U, Svc0};
                            for (const auto [a, b, nzcv] : inputs) {
                                CAPTURE(reuse, overwrite, wide, signaling, cond, cset, a, b);
                                constexpr u64 yes = 0xdeadbeef01234567ULL;
                                constexpr u64 no = 0xcafebabe89abcdefULL;
                                jit.SetPC(env.code_start);
                                jit.SetPstate(0xf0000000);
                                jit.SetFpsr(0);
                                jit.SetRegister(2, yes);
                                jit.SetRegister(3, no);
                                jit.SetVector(0, Vector{a, ~u64{0}});
                                jit.SetVector(1, Vector{b, ~u64{0}});
                                jit.SetVector(4, Vector{0, 0});
                                jit.Run();
                                const bool pass = passes(nzcv, cond);
                                const u64 expected = cset ? u64(pass) : (pass ? yes : no);
                                REQUIRE(jit.GetRegister(2) == (wide ? expected : u32(expected)));
                                REQUIRE(jit.GetRegister(3) == no);
                                if (!overwrite) {
                                    REQUIRE(jit.GetRegister(5) == u64(nzcv == 6));
                                }
                                REQUIRE((jit.GetPstate() >> 28) == (overwrite ? 6U : nzcv));
                                const bool invalid =
                                    (signaling && nzcv == 3) || a == (inf | 1) || b == (inf | 1);
                                CHECK((jit.GetFpsr() & 1) == u32(invalid));
                                CHECK(jit.GetVector(0)[1] == ~u64{0});
                                CHECK(jit.GetVector(1)[1] == ~u64{0});
                            }
                        }
                    }
                }
            }
        }
    }
}

/// A branch back into the block would loop forever without a cycle counter.
bool BranchesIntoBlock(u32 inst, u64 pc, u64 start, u64 end) {
    const auto target = [&](u32 imm, int bits) {
        return pc + u64(s64(s32(imm << (32 - bits)) >> (32 - bits)) * 4);
    };
    u64 to;
    if ((inst & 0x7C00'0000) == 0x1400'0000) {
        to = target(inst & 0x03FF'FFFF, 26);
    } else if ((inst & 0xFF00'0010) == 0x5400'0000 || (inst & 0x7E00'0000) == 0x3400'0000) {
        to = target((inst >> 5) & 0x7FFFF, 19);
    } else if ((inst & 0x7E00'0000) == 0x3600'0000) {
        to = target((inst >> 5) & 0x3FFF, 14);
    } else {
        return false;
    }
    return to >= start && to <= end;
}

} // namespace

// Codegen options under test are x64-only (see A64::UserConfig). On arm64 the backend also
// UNREACHABLE()s some encodings the random fuzzer hits (e.g. FPHalfToFixedS64), so gate like
// the fastmem case below rather than Apple-only.
TEST_CASE("JIT codegen options: random blocks", "[jit_codegen_options]") {
    const std::vector<Encoding> encodings = TestableEncodings();
    std::mt19937_64 rng{150};
    const auto rand = [&rng](u64 min, u64 max) { return std::uniform_int_distribution<u64>{min, max}(rng); };

    std::array<RandomBlockEnv, 2> envs;
    std::array<std::optional<ExclusiveMonitor>, 2> monitors;
    std::array<std::optional<A64::Jit>, 2> jits;
    for (size_t i = 0; i < 2; ++i) {
        A64::UserConfig config{};
        config.callbacks = &envs[i];
        config.global_monitor = &monitors[i].emplace(1);
        config.enable_cycle_counting = false;
        if (i == 1) {
            EnableCodegenOptions(config);
        }
        jits[i].emplace(config);
        envs[i].jit = &*jits[i];
    }

    for (size_t iteration = 0; iteration < 1000; ++iteration) {
        std::array<u64, 31> regs;
        std::array<Vector, 32> vecs;
        std::generate(regs.begin(), regs.end(), [&] { return rand(0, ~u64{0}); });
        std::generate(vecs.begin(), vecs.end(), [&] { return Vector{rand(0, ~u64{0}), rand(0, ~u64{0})}; });
        const u64 start = rand(0, 0x10'0000'0000) * 4;
        const size_t count = rand(1, 40);
        std::vector<u32> code(count);
        for (size_t j = 0; j < count; ++j) {
            const u64 pc = start + j * 4;
            do {
                const Encoding& encoding = encodings[rand(0, encodings.size() - 1)];
                code[j] = encoding.bits | (u32(rand(0, ~u32{0})) & ~encoding.mask);
            } while (!ShouldTest(code[j], pc, j == count - 1) || BranchesIntoBlock(code[j], pc, start, start + count * 4));
        }
        const u64 sp = rand(0x30'0000'0000, 0x40'0000'0000) * 4;
        const u32 pstate = u32(rand(0, 0xF)) << 28;
        // AHP, DN, FZ, RMode and FZ16.
        const u32 fpcr = u32(rand(0, ~u32{0})) & 0x07C8'0000;

        std::array<State, 2> states;
        for (size_t i = 0; i < 2; ++i) {
            auto& jit = *jits[i];
            envs[i].code = code;
            envs[i].code_start = start;
            envs[i].memory.clear();
            jit.ClearCache();
            jit.SetRegisters(regs);
            jit.SetVectors(vecs);
            jit.SetSP(sp);
            jit.SetPC(start);
            jit.SetPstate(pstate);
            jit.SetFpcr(fpcr);
            jit.SetFpsr(0);
            jit.Run();
            states[i] = Capture(jit, envs[i].memory);
        }
        INFO("iteration " << iteration << ", " << count << " instructions at 0x" << std::hex << start);
        for (const u32 inst : code) {
            INFO("0x" << std::hex << inst);
        }
        REQUIRE(states[0] == states[1]);
    }
}

TEST_CASE("Floating-point selects preserve scalar bits and observable NZCV",
          "[jit_codegen_options][fp_select]") {
    // Adjacent ARM conditions are inverses. Select the even condition, then invert for odd.
    const auto passes = [](u32 nzcv, u32 cond) {
        const bool n = nzcv & 8;
        const bool z = nzcv & 4;
        const bool c = nzcv & 2;
        const bool v = nzcv & 1;
        const bool tests[] = {z, c, n, v, c && !z, n == v, !z && (n == v)};
        return tests[cond / 2] != bool(cond & 1);
    };
    for (const bool reuse : {false, true}) {
        for (const bool overwrite : {false, true}) {
            RandomBlockEnv env;
            ExclusiveMonitor monitor{1};
            A64::UserConfig cfg{};
            cfg.callbacks = &env;
            cfg.global_monitor = &monitor;
            cfg.enable_cycle_counting = false;
            EnableCodegenOptions(cfg);
            cfg.reuse_host_flags = reuse;
            cfg.omit_block_frame = false;
            A64::Jit jit{cfg};
            env.jit = &jit;
            for (u32 wide : {0U, 1U}) {
                for (u32 signaling : {0U, 1U}) {
                    for (u32 cond = 0; cond < 14; ++cond) {
                        const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
                        const u64 sign = wide ? 1ULL << 63 : 1ULL << 31;
                        const u64 inf = wide ? 0x7ff0000000000000ULL : 0x7f800000ULL;
                        const u64 qnan = inf | (wide ? 1ULL << 51 : 1ULL << 22);
                        env.code_start += 0x100;
                        // FCMP(E) V0,V1 and FCSEL V2,V2,V3 (S or D). A second
                        // compare overwrites NZCV, or CSET reads the original flags.
                        env.code = {0x1e212000U | (wide << 22) | (signaling << 4),
                                    0x1e230c42U | (wide << 22) | (cond << 12),
                                    overwrite ? 0x1e242080U : 0x9a9f17e2U, Svc0};
                        struct Pair {
                            u64 a, b;
                            u32 flags;
                        };
                        const Pair inputs[] = {
                            {one, one, 6},      {0, sign, 6},         {one, 0, 2},
                            {0, one, 8},        {one | sign, one, 8}, {inf, one, 2},
                            {inf | sign, 0, 8}, {inf, inf, 6},        {one, qnan, 3},
                            {qnan, one, 3},     {inf | 1, one, 3},    {one, inf | 1, 3},
                            {qnan, inf | 1, 3}};
                        for (const auto [a, b, nzcv] : inputs) {
                            CAPTURE(reuse, overwrite, wide, signaling, cond, a, b, nzcv);
                            jit.SetPC(env.code_start);
                            jit.SetPstate(0xf0000000);
                            jit.SetFpsr(0);
                            jit.SetRegister(2, 3);
                            jit.SetVector(0, Vector{a, ~u64{0}});
                            jit.SetVector(1, Vector{b, ~u64{0}});
                            const u64 payload = qnan | 0x1234;
                            jit.SetVector(2, Vector{payload, ~u64{0}});
                            jit.SetVector(3, Vector{sign, ~u64{0}});
                            jit.SetVector(4, Vector{0, 0});
                            jit.Run();
                            const u64 expected = passes(nzcv, cond) ? payload : sign;
                            REQUIRE(jit.GetVector(2)[0] == expected);
                            REQUIRE(jit.GetVector(2)[1] == 0);
                            REQUIRE(jit.GetVector(3)[0] == sign);
                            if (!overwrite) {
                                REQUIRE(jit.GetRegister(2) == u64(nzcv == 6));
                            }
                            REQUIRE((jit.GetPstate() >> 28) == (overwrite ? 6U : nzcv));
                            REQUIRE(jit.GetVector(0)[0] == a);
                            REQUIRE(jit.GetVector(1)[0] == b);
                            const bool invalid =
                                (signaling && nzcv == 3) || a == (inf | 1) || b == (inf | 1);
                            CHECK((jit.GetFpsr() & 1) == u32(invalid));
                            CHECK(jit.GetVector(0)[1] == ~u64{0});
                            CHECK(jit.GetVector(1)[1] == ~u64{0});
                        }
                    }
                }
            }
        }
    }
}
#endif

#if defined(ARCHITECTURE_x86_64) && !defined(_M_ARM64EC)
TEST_CASE("Vector floating-point comparisons respect flush-to-zero and NaNs",
          "[jit_codegen_options][vector_compare]") {
    RandomBlockEnv env;
    ExclusiveMonitor monitor{1};
    A64::UserConfig cfg{};
    cfg.callbacks = &env;
    cfg.global_monitor = &monitor;
    cfg.enable_cycle_counting = false;
    A64::Jit jit{cfg};
    env.jit = &jit;

    // FCMEQ, FCMGT and FCMGE Vd, V1, V2 in 2S, 4S and 2D forms.
    constexpr u32 ops[] = {0x0e20e400U, 0x2ea0e400U, 0x2e20e400U};
    for (const u32 shape : {0U, 0x40000000U, 0x40400000U}) {
        const bool wide = shape == 0x40400000U;
        const u64 sign = wide ? 1ULL << 63 : 1ULL << 31;
        const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
        const u64 snan = wide ? 0x7ff0000000000001ULL : 0x7f800001ULL;
        const u64 qnan = snan | (wide ? 1ULL << 51 : 1ULL << 22);
        const auto lanes = [=](u64 a, u64 b) -> Vector {
            if (wide) {
                return {a, b};
            }
            return {a | (b << 32), shape == 0 ? 0 : b | (a << 32)};
        };
        for (u32 op = 0; op < 3; ++op) {
            for (const u32 dest : {0U, 1U, 2U}) {
                env.code_start += 0x100;
                env.code = {ops[op] | shape | 0x20020U | dest, Svc0};
                for (const bool flush : {false, true}) {
                    CAPTURE(shape, op, dest, flush);
                    const auto check = [&](Vector a, Vector b, bool first, bool second, bool invalid) {
                        jit.SetPC(env.code_start);
                        jit.SetFpcr(u32(flush) << 24);
                        jit.SetFpsr(0x10);
                        jit.SetVector(0, Vector{~u64{0}, ~u64{0}});
                        jit.SetVector(1, a);
                        jit.SetVector(2, b);
                        jit.Run();
                        const u64 mask = wide ? ~u64{0} : 0xffffffffULL;
                        CHECK(jit.GetVector(dest) == lanes(first ? mask : 0, second ? mask : 0));
                        CHECK((jit.GetFpsr() & 0x11) == (0x10U | u32(invalid)));
                        if (dest != 1) {
                            CHECK(jit.GetVector(1) == a);
                        }
                        if (dest != 2) {
                            CHECK(jit.GetVector(2) == b);
                        }
                    };
                    // Positive and negative subnormals compared with signed zeros.
                    check(lanes(1, sign | 1), lanes(sign, 0), op == 0 ? flush : op == 2 || !flush,
                          op != 1 && flush, false);
                    check(lanes(one, sign), lanes(sign | one, 0), op != 0, op != 1, false);
                    check(lanes(qnan, one), lanes(one, qnan), false, false, op != 0);
                    check(lanes(one, snan), lanes(one, one), op != 1, false, true);
                }
            }
        }
    }
}
#endif

#if defined(__linux__) && defined(ARCHITECTURE_x86_64) && !defined(_M_ARM64EC)

namespace {

constexpr const char* FaultTestName = "JIT codegen options: fastmem faults";
constexpr const char* FaultChildVariable = "LICHII_JIT_FAULT_TEST_CHILD";

constexpr u32 LdrX(u32 rt, u32 rn, u32 imm) { return 0xF9400000 | (imm / 8) << 10 | rn << 5 | rt; }
constexpr u32 LdrW(u32 rt, u32 rn, u32 imm) { return 0xB9400000 | (imm / 4) << 10 | rn << 5 | rt; }
constexpr u32 LdrhW(u32 rt, u32 rn, u32 imm) { return 0x79400000 | (imm / 2) << 10 | rn << 5 | rt; }
constexpr u32 LdrbW(u32 rt, u32 rn, u32 imm) { return 0x39400000 | imm << 10 | rn << 5 | rt; }
constexpr u32 LdurX(u32 rt, u32 rn, s32 imm) { return 0xF8400000 | (u32(imm) & 0x1FF) << 12 | rn << 5 | rt; }
constexpr u32 StrX(u32 rt, u32 rn, u32 imm) { return 0xF9000000 | (imm / 8) << 10 | rn << 5 | rt; }
constexpr u32 StrhW(u32 rt, u32 rn, u32 imm) { return 0x79000000 | (imm / 2) << 10 | rn << 5 | rt; }
constexpr u32 StrbW(u32 rt, u32 rn, u32 imm) { return 0x39000000 | imm << 10 | rn << 5 | rt; }
constexpr u32 AddImm(u32 rd, u32 rn, u32 imm) { return 0x91000000 | imm << 10 | rn << 5 | rd; }
constexpr u32 AddReg(u32 rd, u32 rn, u32 rm) { return 0x8B000000 | rm << 16 | rn << 5 | rd; }

/// Unchecked 64-bit fastmem over a small arena whose page at FaultPage is inaccessible: accesses
/// there fault and take the callbacks, which keep that page's bytes on the side.
class FastmemFaultEnv final : public A64::UserCallbacks {
public:
    static constexpr u64 ArenaSize = 0x10000;
    static constexpr u64 FaultPage = 0x3000;

    A64::Jit* jit = nullptr;
    std::vector<u32> code;
    u8* arena = nullptr;
    std::map<u64, u8> fault_page;

    FastmemFaultEnv() {
        void* const map = mmap(nullptr, ArenaSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        REQUIRE(map != MAP_FAILED);
        arena = static_cast<u8*>(map);
        REQUIRE(mprotect(arena + FaultPage, 0x1000, PROT_NONE) == 0);
        Reset();
    }
    ~FastmemFaultEnv() override {
        munmap(arena, ArenaSize);
    }

    void Reset() {
        for (u64 i = 0; i < ArenaSize; ++i) {
            if (i - FaultPage >= 0x1000) {
                arena[i] = u8(i * 13 + 5);
            }
        }
        fault_page.clear();
    }

    std::optional<std::uint32_t> MemoryReadCode(u64 vaddr) override {
        return vaddr / 4 < code.size() ? code[vaddr / 4] : Svc0;
    }
    u64 MemoryRead(u64 vaddr, size_t size) override {
        u64 value = 0;
        for (size_t i = 0; i < size; ++i) {
            value |= u64(Read8(vaddr + i)) << (8 * i);
        }
        return value;
    }
    Vector MemoryRead128(u64 vaddr) override {
        return {MemoryRead(vaddr, 8), MemoryRead(vaddr + 8, 8)};
    }
    void MemoryWrite(u64 vaddr, u64 value, size_t size) override {
        for (size_t i = 0; i < size; ++i) {
            Write8(vaddr + i, u8(value >> (8 * i)));
        }
    }
    void MemoryWrite128(u64 vaddr, Vector value) override {
        MemoryWrite(vaddr, value[0], 8);
        MemoryWrite(vaddr + 8, value[1], 8);
    }
    void CallSVC(std::uint32_t) override { jit->HaltExecution(); }
    void ExceptionRaised(u64, A64::Exception) override {}
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return 0; }
    u64 GetCNTPCT() override { return 0; }

private:
    u8 Read8(u64 vaddr) {
        if (vaddr - FaultPage < 0x1000) {
            const auto it = fault_page.find(vaddr);
            return it != fault_page.end() ? it->second : u8(vaddr * 7 + 1);
        }
        REQUIRE(vaddr < ArenaSize);
        return arena[vaddr];
    }
    void Write8(u64 vaddr, u8 value) {
        if (vaddr - FaultPage < 0x1000) {
            fault_page[vaddr] = value;
            return;
        }
        REQUIRE(vaddr < ArenaSize);
        arena[vaddr] = value;
    }
};

std::vector<State> RunFastmemProgram(bool options, bool recompile = true) {
    FastmemFaultEnv env;
    // X0 = 0x2800 and X8 = 0x2900, set before the run so the addresses stay base + immediate:
    // accesses at +0x800 and beyond fault, and X0 is used again after accesses whose fault path
    // moves it by the displacement and back.
    env.code = {
        LdrX(1, 0, 0x10),   LdrX(2, 0, 0x800),  AddImm(11, 0, 3),   LdrbW(3, 0, 0x801),
        LdrhW(4, 0, 0x7FE), LdrW(5, 0, 0x900),  LdurX(10, 0, -8),   StrX(6, 0, 0x808),
        StrbW(7, 0, 0xF),   StrX(8, 8, 0x700),  StrhW(8, 8, 0x702), AddReg(12, 8, 11),
        LdrX(0, 0, 0x810),  Svc0,
    };

    A64::UserConfig::Counters counters{};
    A64::UserConfig config{};
    config.callbacks = &env;
    config.counters = &counters;
    config.enable_cycle_counting = false;
    config.fastmem_pointer = reinterpret_cast<uintptr_t>(env.arena);
    config.fastmem_address_space_bits = 64;
    config.silently_mirror_fastmem = false;
    config.recompile_on_fastmem_failure = recompile;
    if (options) {
        EnableCodegenOptions(config);
    }
    A64::Jit jit{config};
    env.jit = &jit;

    std::vector<State> states;
    for (u64 run = 0; run < 2; ++run) {
        env.Reset();
        for (size_t i = 0; i < 31; ++i) {
            jit.SetRegister(i, 0x1111'0000'0000'0000 * (i % 3) + i * 0x101);
        }
        jit.SetRegister(0, 0x2800);
        jit.SetRegister(8, 0x2900);
        jit.SetSP(0x8000);
        jit.SetPC(0);
        jit.Run();
        REQUIRE(counters.fastmem_faults == (recompile ? 7 : 7 * (run + 1)));
        REQUIRE(counters.fastmem_recompiles == (recompile ? 7 : 0));
        std::map<u64, u8> memory = env.fault_page;
        for (u64 i = 0x2000; i < 0x3000; ++i) {
            memory[i] = env.arena[i];
        }
        states.push_back(Capture(jit, std::move(memory)));
    }
    return states;
}

void CheckSharedFastmemCounters() {
    FastmemFaultEnv first;
    FastmemFaultEnv second;
    first.code = second.code = {LdrX(1, 0, 0), Svc0};
    A64::UserConfig::Counters first_counters{};
    A64::UserConfig::Counters second_counters{};
    A64::UserConfig config{};
    EnableCodegenOptions(config);
    config.enable_cycle_counting = false;
    config.fastmem_pointer = reinterpret_cast<uintptr_t>(first.arena);
    config.fastmem_address_space_bits = 64;
    config.silently_mirror_fastmem = false;
    config.recompile_on_fastmem_failure = false;
    config.shared_code_cache = A64::MakeSharedCodeCache();
    config.callbacks = &first;
    config.counters = &first_counters;
    A64::Jit first_jit{config};
    first.jit = &first_jit;
    config.callbacks = &second;
    config.counters = &second_counters;
    A64::Jit second_jit{config};
    second.jit = &second_jit;

    second_jit.SetRegister(0, FastmemFaultEnv::FaultPage);
    second_jit.Step();
    REQUIRE(first_counters.fastmem_faults == 0);
    REQUIRE(second_counters.fastmem_faults == 1);
    second_jit.SetPC(0);
    second_jit.Run();
    REQUIRE(first_counters.fastmem_faults == 0);
    REQUIRE(second_counters.fastmem_faults == 2);
    first_jit.SetRegister(0, FastmemFaultEnv::FaultPage);
    first_jit.Run();
    REQUIRE(first_counters.fastmem_faults == 1);
    REQUIRE(second_counters.fastmem_faults == 2);
    REQUIRE(first_counters.fastmem_recompiles == 0);
    REQUIRE(second_counters.fastmem_recompiles == 0);
}

/// Random scalar FP and vector loads and stores around the inaccessible page, mixed with
/// instructions that move the values between register files.
void CheckFPMemoryFaults() {
    std::mt19937_64 rng{833};
    const auto rand = [&rng](u32 max) { return u32(rng() % max); };
    const auto instruction = [&rand]() -> u32 {
        const u32 rt = rand(8);
        const u32 rt2 = (rt + 1 + rand(7)) % 8;
        const u32 rn = rand(6) << 5;
        const u32 pair = rand(128) << 15 | rt2 << 10 | rn | rt;
        const u32 single = rand(32) << 10 | rn | rt;
        const u32 regs = rand(8) << 16 | rand(8) << 5 | rt;
        switch (rand(16)) {
        case 0: return 0xBD400000 | single; // ldr s
        case 1: return 0xBD000000 | single; // str s
        case 2: return 0xFD400000 | single; // ldr d
        case 3: return 0xFD000000 | single; // str d
        case 4: return 0x2D400000 | pair;   // ldp s
        case 5: return 0x2D000000 | pair;   // stp s
        case 6: return 0x6D400000 | pair;   // ldp d
        case 7: return 0x6D000000 | pair;   // stp d
        case 8: return 0x3DC00000 | single; // ldr q
        case 9: return 0x3D800000 | single; // str q
        case 10: return 0x0EA08400 | regs;  // add v.2s
        case 11: return 0x4EE08400 | regs;  // add v.2d
        case 12: return 0x1E260000 | rand(8) << 5 | (8 + rand(8)); // fmov w, s
        case 13: return 0x9E670000 | (8 + rand(8)) << 5 | rt;      // fmov d, x
        case 14: return 0xF9400000 | rand(32) << 10 | rn | (8 + rand(8)); // ldr x
        default: return 0xF9000000 | rand(32) << 10 | rn | (8 + rand(8)); // str x
        }
    };
    for (size_t iteration = 0; iteration < 200; ++iteration) {
        std::vector<u32> code(1 + rand(40));
        std::generate(code.begin(), code.end(), instruction);
        code.push_back(Svc0);
        std::array<u64, 31> regs;
        std::array<Vector, 32> vecs;
        std::generate(regs.begin(), regs.end(), [&rng] { return rng(); });
        std::generate(vecs.begin(), vecs.end(), [&rng] { return Vector{rng(), rng()}; });
        for (size_t i = 0; i < 6; ++i) {
            regs[i] = 0x2800 + rand(0x1000);
        }
        std::optional<State> expected;
        for (const auto& [options, recompile] : {std::pair{false, true}, {true, true}, {true, false}}) {
            FastmemFaultEnv env;
            env.code = code;
            A64::UserConfig config{};
            config.callbacks = &env;
            config.enable_cycle_counting = false;
            config.fastmem_pointer = reinterpret_cast<uintptr_t>(env.arena);
            config.fastmem_address_space_bits = 64;
            config.silently_mirror_fastmem = false;
            config.recompile_on_fastmem_failure = recompile;
            config.code_cache_size = 16 * 1024 * 1024;
            if (options) {
                EnableCodegenOptions(config);
            }
            A64::Jit jit{config};
            env.jit = &jit;
            jit.SetRegisters(regs);
            jit.SetVectors(vecs);
            jit.SetSP(0x8000);
            jit.SetPC(0);
            jit.Run();
            std::map<u64, u8> memory = env.fault_page;
            for (u64 i = 0x2000; i < 0x5000; ++i) {
                if (i - FastmemFaultEnv::FaultPage >= 0x1000) {
                    memory[i] = env.arena[i];
                }
            }
            State state = Capture(jit, std::move(memory));
            if (!expected) {
                expected = std::move(state);
            } else {
                CAPTURE(iteration, recompile);
                REQUIRE(state == *expected);
            }
        }
    }
}

} // namespace

TEST_CASE(FaultTestName, "[jit_codegen_options]") {
    if (!std::getenv(FaultChildVariable)) {
        // dynarmic installs its fault handler once per process, and Catch replaces the process's
        // SIGSEGV handler around each test case: run this one in a fresh process.
        char* argv[] = {const_cast<char*>("/proc/self/exe"), const_cast<char*>(FaultTestName), nullptr};
        REQUIRE(setenv(FaultChildVariable, "1", 1) == 0);
        pid_t pid{};
        const int spawned = posix_spawn(&pid, "/proc/self/exe", nullptr, nullptr, argv, environ);
        unsetenv(FaultChildVariable);
        REQUIRE(spawned == 0);
        int status = 0;
        REQUIRE(waitpid(pid, &status, 0) == pid);
        REQUIRE(WIFEXITED(status));
        REQUIRE(WEXITSTATUS(status) == 0);
        return;
    }
    const auto off = RunFastmemProgram(false);
    const auto on = RunFastmemProgram(true);
    const auto no_recompile = RunFastmemProgram(true, false);
    REQUIRE(off[0] == off[1]);
    REQUIRE(on[0] == off[0]);
    REQUIRE(on[1] == off[1]);
    REQUIRE(no_recompile == on);
    CheckSharedFastmemCounters();
    CheckFPMemoryFaults();
}

#endif
