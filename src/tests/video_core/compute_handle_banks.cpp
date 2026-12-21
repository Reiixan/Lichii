// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Compute has eight constant buffers, against a graphics stage's 18. A compute program's texture
// descriptor can name a bank from 8 up without its handle having been read at translation, where
// the compute environment refuses such a read: a depth-compare sample reads none, and a program
// translated again from the pipeline cache reads the recorded word with no bank check. A bindless
// handle's bank is also missing from the constant buffer mask once its read has been replaced. The
// pipeline then read the handle from that bank of the launch's eight. CheckComputeHandleBanks
// refuses such a descriptor before the pipeline is made. The programs are written by hand from
// the instruction encodings.

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "video_core/shader_environment.h"

namespace {

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
constexpr u64 PT = 0x7ULL << 16;

// TEX.DC R2, R0, c[bound][handle_offset] (2D, x): opcode 1100 0 in bits 63..59, the handle's offset
// in words in 36..48, depth compare in bit 50, sparse predicate PT (7) in 51..53, the mask in
// 31..34, the type (2D = 2) in 28..30, the reference's register R1 in 20..27, the coordinates in
// R0 (8..15) and the destination R2.
constexpr u64 TexDepthCompareBound(u64 handle_offset) {
    return 0xC000000000000000ULL | ((handle_offset / 4) << 36) | (7ULL << 51) | (1ULL << 50) |
           (1ULL << 31) | (2ULL << 28) | (1ULL << 20) | PT | 2;
}
// MOV R0, c[bank][offset]: opcode 0100 1100 1001 1, write mask 0xF in bits 39..42.
constexpr u64 MovCbuf(u64 bank, u64 offset) {
    return 0x4C98000000000000ULL | (0xFULL << 39) | (bank << 34) | ((offset / 4) << 20) | PT;
}
// TXQ.B R2, R0 (dimensions, x): the handle is R0.
constexpr u64 TxqBindless = 0xDF50000000000000ULL | (1ULL << 31) | (1ULL << 22) | PT | 2;
// STG.E [R4], R2: keeps the result.
constexpr u64 StoreR2 = 0xEED8000000000000ULL | (4ULL << 48) | (1ULL << 45) | PT | (4ULL << 8) | 2;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    HandWrittenEnvironment(const std::vector<u64>& instructions, u32 bound_buffer_)
        : bound_buffer{bound_buffer_} {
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
    u32 ReadCbufValue(u32 bank, u32) override {
        highest_bank_read = (std::max)(highest_bank_read.value_or(0), bank);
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
        return bound_buffer;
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
    bool IsNativeProgram() const override {
        return native;
    }

    std::optional<u32> highest_bank_read;
    bool native{};

private:
    std::vector<u64> code;
    u32 bound_buffer;
};

struct Translated {
    std::string refusal;
    Shader::Info info;
    std::optional<u32> highest_bank_read;
};

Translated Translate(const std::vector<u64>& instructions, u32 bound_buffer) {
    HandWrittenEnvironment env{instructions, bound_buffer};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Translated translated;
    try {
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
        translated.info = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                            Shader::HostTranslateInfo{})
                              .info;
    } catch (const Shader::NotImplementedException& e) {
        translated.refusal = e.what();
    }
    translated.highest_bank_read = env.highest_bank_read;
    return translated;
}

bool Refused(const Shader::Info& info) {
    try {
        VideoCommon::CheckComputeHandleBanks(info);
    } catch (const Shader::RuntimeError&) {
        return true;
    }
    return false;
}

} // Anonymous namespace

TEST_CASE("A compute depth-compare sample through bound buffer 9 is refused before the pipeline",
          "[video_core][compute_handle_banks]") {
    const Translated translated{Translate({TexDepthCompareBound(0x40), StoreR2, Exit}, 9)};
    REQUIRE(translated.refusal.empty());
    // Translation reads no handle, so the compute environment's own check is never reached.
    CHECK(!translated.highest_bank_read.has_value());
    REQUIRE(translated.info.texture_descriptors.size() == 1);
    CHECK(translated.info.texture_descriptors[0].cbuf_index == 9);
    CHECK(Refused(translated.info));
}

TEST_CASE("A compute depth-compare sample through bound buffer 7 is kept",
          "[video_core][compute_handle_banks]") {
    const Translated translated{Translate({TexDepthCompareBound(0x40), StoreR2, Exit}, 7)};
    REQUIRE(translated.refusal.empty());
    REQUIRE(translated.info.texture_descriptors.size() == 1);
    CHECK(translated.info.texture_descriptors[0].cbuf_index == 7);
    CHECK(!Refused(translated.info));
}

TEST_CASE("A compute bindless handle from bank 9 is refused though the mask misses the bank",
          "[video_core][compute_handle_banks]") {
    // The query reads its handle at translation. The compute environment refuses that read from
    // bank 9; this environment answers it as the pipeline cache's file environment does, from the
    // recorded words without a bank check.
    const Translated translated{Translate({MovCbuf(9, 0x40), TxqBindless, StoreR2, Exit}, 0)};
    REQUIRE(translated.refusal.empty());
    REQUIRE(translated.info.texture_descriptors.size() == 1);
    CHECK(translated.info.texture_descriptors[0].cbuf_index == 9);
    // The constant buffer mask check the pipeline caches make before this one does not see it.
    CHECK((translated.info.constant_buffer_mask >> 8) == 0);
    CHECK(Refused(translated.info));
}

TEST_CASE("A refusal of the bound-buffer register's bank is retried for a usable register",
          "[video_core][compute_handle_banks]") {
    // The pipeline caches key a compute program without the bound-buffer register and cache the
    // refusal under that key. The refusal names its bank; this one is the register's.
    const std::vector<u64> program{TexDepthCompareBound(0x40), StoreR2, Exit};
    const Translated refused{Translate(program, 9)};
    REQUIRE(refused.refusal.empty());
    std::optional<u32> bank;
    try {
        VideoCommon::CheckComputeHandleBanks(refused.info);
    } catch (const VideoCommon::ComputeHandleBankError& error) {
        bank = error.bank;
    }
    REQUIRE(bank == 9U);
    const HandWrittenEnvironment env{program, 9};
    CHECK(VideoCommon::RetryableComputeHandleBank(env, *bank) == 9U);
    // The same program through bank 7 is kept, so a dispatch with 7 translates it again.
    CHECK(!Refused(Translate(program, 7).info));
    CHECK(VideoCommon::RetryComputeHandleBankRefusal(9, 7, 0));
    // The same register, or one past compute's eight banks, would be refused again: no retry.
    CHECK(!VideoCommon::RetryComputeHandleBankRefusal(9, 9, 0));
    CHECK(!VideoCommon::RetryComputeHandleBankRefusal(9, 8, 0));
    // The limit is a safeguard: a retry for a usable register is accepted or stops itself.
    using VideoCommon::MaxComputeHandleBankRetries;
    CHECK(VideoCommon::RetryComputeHandleBankRefusal(9, 7, MaxComputeHandleBankRetries - 1));
    CHECK(!VideoCommon::RetryComputeHandleBankRefusal(9, 7, MaxComputeHandleBankRetries));
}

TEST_CASE("A refusal no register value changes is not retried",
          "[video_core][compute_handle_banks]") {
    // A bindless handle from bank 9: the register (0) is not the refused bank.
    const Translated bindless{Translate({MovCbuf(9, 0x40), TxqBindless, StoreR2, Exit}, 0)};
    REQUIRE(bindless.refusal.empty());
    REQUIRE(Refused(bindless.info));
    const HandWrittenEnvironment bindless_env{{MovCbuf(9, 0x40), TxqBindless, StoreR2, Exit}, 0};
    CHECK(!VideoCommon::RetryableComputeHandleBank(bindless_env, 9).has_value());

    // A native program: its bound buffer may come from its lowering, not the register, and a
    // recorded environment doesn't say which.
    const std::vector<u64> program{TexDepthCompareBound(0x40), StoreR2, Exit};
    HandWrittenEnvironment native_env{program, 9};
    native_env.native = true;
    CHECK(!VideoCommon::RetryableComputeHandleBank(native_env, 9).has_value());
}
