// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A bindless handle that no constant buffer word gives directly is built into a handle program by
// recursing through the operations that compute it, one level per operation. A long chain of
// dependent operations nested as deep as the node budget allowed and overflowed a thread's stack;
// a build pass now gives up whole past 256 nested levels and the handle takes the earlier search.
// A build within the bound is unchanged. The programs are written by hand from the instruction
// encodings and translated on a thread with a 1 MiB stack, with and without the host's handle
// table arrays (the second, index-allowed build pass).

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"

namespace {

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
constexpr u64 PT = 0x7ULL << 16;

// IADD Rdst, Ra, Rb: opcode 0101 1100 0001 0 in bits 63..51, Rb in bits 20..27, Ra in 8..15.
constexpr u64 IaddReg(u64 dst, u64 a, u64 b) {
    return 0x5C10000000000000ULL | (b << 20) | PT | (a << 8) | dst;
}
// TXQ.B R2, R0 (dimensions, x): opcode 1101 1111 0101 0, the mode (1) in bits 22..24, the mask in
// 31..34; the handle is R0.
constexpr u64 TxqBindless = 0xDF50000000000000ULL | (1ULL << 31) | (1ULL << 22) | PT | 2;
// STG.E [R4], R2: keeps the query.
constexpr u64 StoreR2 = 0xEED8000000000000ULL | (4ULL << 48) | (1ULL << 45) | PT | (4ULL << 8) | 2;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    explicit HandWrittenEnvironment(const std::vector<u64>& instructions) {
        stage = Shader::Stage::Compute;
        start_address = 0;
        // A scheduling word wherever the decoder expects one.
        u32 address = 0;
        std::size_t next = 0;
        while (next < instructions.size()) {
            code.push_back(address % 32 == 0 ? Sched : instructions[next++]);
            address += sizeof(u64);
        }
    }

    u64 ReadInstruction(u32 address) override {
        const std::size_t index = address / sizeof(u64);
        return index < code.size() ? code[index] : 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {32, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    std::vector<u64> code;
};

// R0 = R5 + R5 (R5 is never written), then `adds` times R0 = R0 + R5, then a bindless query with R0
// as the handle. No constant buffer word is read, so the handle can only be built. Each add nests
// one level: the handle program for `adds` adds nests adds + 2 levels deep, R5 included.
std::vector<u64> Chain(std::size_t adds) {
    std::vector<u64> instructions{IaddReg(0, 5, 5)};
    instructions.insert(instructions.end(), adds, IaddReg(0, 0, 5));
    instructions.insert(instructions.end(), {TxqBindless, StoreR2, Exit});
    return instructions;
}

struct Translated {
    std::vector<u64> instructions;
    bool handle_table_arrays{};
    bool finished{};
    std::string refusal;
    std::string other_failure;
    std::size_t handle_programs{};
    u32 handle_program{~0U};
};

void Translate(Translated& translated) {
    HandWrittenEnvironment env{translated.instructions};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    try {
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
        Shader::HostTranslateInfo host_info{};
        host_info.support_handle_table_arrays = translated.handle_table_arrays;
        const Shader::IR::Program program{
            Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host_info)};
        translated.handle_programs = program.info.handle_programs.size();
        if (!program.info.texture_descriptors.empty()) {
            translated.handle_program = program.info.texture_descriptors[0].handle_program;
        }
    } catch (const Shader::NotImplementedException& e) {
        translated.refusal = e.what();
    } catch (const std::exception& e) {
        // Reported as a failure by the test instead of ending the thread.
        translated.other_failure = e.what();
    } catch (...) {
        translated.other_failure = "an exception that is not a std::exception";
    }
    translated.finished = true;
}

// A build that nested as deep as the budget allowed needed about 2 MiB of stack in a release build.
constexpr std::size_t StackSize = std::size_t{1} << 20;

#ifdef _WIN32
unsigned __stdcall TranslateOnThread(void* argument) {
    Translate(*static_cast<Translated*>(argument));
    return 0;
}
#else
void* TranslateOnThread(void* argument) {
    Translate(*static_cast<Translated*>(argument));
    return nullptr;
}
#endif

Translated TranslateWithSmallStack(std::vector<u64> instructions,
                                   bool handle_table_arrays = false) {
    Translated translated{.instructions = std::move(instructions),
                          .handle_table_arrays = handle_table_arrays};
#ifdef _WIN32
    const uintptr_t thread{_beginthreadex(nullptr, static_cast<unsigned>(StackSize),
                                          &TranslateOnThread, &translated,
                                          STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr)};
    REQUIRE(thread != 0);
    const HANDLE handle{reinterpret_cast<HANDLE>(thread)};
    REQUIRE(WaitForSingleObject(handle, INFINITE) == WAIT_OBJECT_0);
    CloseHandle(handle);
#else
    pthread_attr_t attr;
    REQUIRE(pthread_attr_init(&attr) == 0);
    REQUIRE(pthread_attr_setstacksize(&attr, StackSize) == 0);
    pthread_t thread;
    REQUIRE(pthread_create(&thread, &attr, &TranslateOnThread, &translated) == 0);
    pthread_attr_destroy(&attr);
    REQUIRE(pthread_join(thread, nullptr) == 0);
#endif
    REQUIRE(translated.finished);
    REQUIRE(translated.other_failure.empty());
    return translated;
}

// The address of the instruction at `index`, with a scheduling word every 32 bytes.
constexpr u64 AddressOf(std::size_t index) {
    return (index / 3) * 32 + 8 + (index % 3) * 8;
}
// MOV Rdst, Rsrc: opcode 0101 1100 1001 1, write mask 0xF in bits 39..42, Rsrc in bits 20..27.
constexpr u64 MovReg(u64 dst, u64 src) {
    return 0x5C98000000000000ULL | (0xFULL << 39) | (src << 20) | PT | dst;
}
// @P0 BRA to `target` from the instruction at `from`: the offset (bits 20..43) counts from the
// next instruction, the predicate P0 in bits 16..19, flow test T in bits 0..4.
constexpr u64 BranchIfP0(std::size_t from, std::size_t target) {
    return 0xE240000000000000ULL | ((AddressOf(target) - AddressOf(from) - 8) << 20) | 0xF;
}

// BRA to `target` from the instruction at `from`, under PT.
constexpr u64 Branch(std::size_t from, std::size_t target) {
    return BranchIfP0(from, target) | PT;
}

// X = R5 + R5; @P0 BRA else; R0 = X then `adds` times R0 = R0 + R5; BRA end; else: R0 = X; end:
// the handle X + R0, which reads X and a Phi of the chain and X.
std::vector<u64> PhiOfChainAndSlottedValue(std::size_t adds) {
    std::vector<u64> instructions{IaddReg(1, 5, 5)};
    const std::size_t to_else{instructions.size()};
    instructions.push_back(0);
    instructions.push_back(MovReg(0, 1));
    instructions.insert(instructions.end(), adds, IaddReg(0, 0, 5));
    const std::size_t to_end{instructions.size()};
    instructions.push_back(0);
    instructions[to_else] = BranchIfP0(to_else, instructions.size());
    instructions.push_back(MovReg(0, 1));
    instructions[to_end] = Branch(to_end, instructions.size());
    instructions.insert(instructions.end(), {IaddReg(0, 1, 0), TxqBindless, StoreR2, Exit});
    return instructions;
}

bool GaveUpTooDeep(const Translated& translated) {
    return translated.refusal.find("nested too deep") != std::string::npos;
}

} // Anonymous namespace

TEST_CASE("A short chain of adds builds a handle program",
          "[shader][texture_handle_program_depth]") {
    const Translated translated{TranslateWithSmallStack(Chain(8))};
    REQUIRE(translated.refusal.empty());
    CHECK(translated.handle_programs == 1);
    CHECK(translated.handle_program == 0);
}

TEST_CASE("A chain that nests 256 levels builds a handle program",
          "[shader][texture_handle_program_depth]") {
    const Translated translated{TranslateWithSmallStack(Chain(254))};
    REQUIRE(translated.refusal.empty());
    CHECK(translated.handle_programs == 1);
    CHECK(translated.handle_program == 0);
}

// A refusal leaves no program, so the give-up cases check the refusal's reason. Each runs with
// and without handle table arrays, which add MakeInst's second, index-allowed build pass.
TEST_CASE("A chain that nests 257 levels gives up the handle program",
          "[shader][texture_handle_program_depth]") {
    for (const bool handle_table_arrays : {false, true}) {
        CHECK(GaveUpTooDeep(TranslateWithSmallStack(Chain(255), handle_table_arrays)));
    }
}

TEST_CASE("A chain of 4000 adds gives up the handle program without overflowing the stack",
          "[shader][texture_handle_program_depth]") {
    for (const bool handle_table_arrays : {false, true}) {
        CHECK(GaveUpTooDeep(TranslateWithSmallStack(Chain(4000), handle_table_arrays)));
    }
}

TEST_CASE("A Phi whose chosen operand nests too deep gives up instead of taking the other operand",
          "[shader][texture_handle_program_depth]") {
    for (const bool handle_table_arrays : {false, true}) {
        CHECK(GaveUpTooDeep(
            TranslateWithSmallStack(PhiOfChainAndSlottedValue(300), handle_table_arrays)));
    }
}
