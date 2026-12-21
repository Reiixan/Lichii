// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A bound texture instruction reads its handle from the texture bound buffer, the constant buffer
// bank a guest register names. A stage has 18 constant buffers, but the register has 32 bits: a
// bank past the last used to be read through the environment and kept in the texture descriptor
// that is read at draw time. Such a program is now refused before any read. Banks up to 17 work
// as before. The programs are written by hand from the instruction encodings.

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

namespace {

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
constexpr u64 PT = 0x7ULL << 16;

// TXQ R2, R0, c[bound][handle_offset] (dimensions, x): opcode 1101 1111 0100 1 in bits 63..51, the
// handle's offset in words in bits 36..48, the mask in 31..34, the mode (1) in 22..24, the level
// register in 8..15 and the destination in 0..7.
constexpr u64 TxqBound(u64 handle_offset) {
    return 0xDF48000000000000ULL | ((handle_offset / 4) << 36) | (1ULL << 31) | (1ULL << 22) | PT |
           2;
}
// STG.E [R4], R2: keeps the query.
constexpr u64 StoreR2 = 0xEED8000000000000ULL | (4ULL << 48) | (1ULL << 45) | PT | (4ULL << 8) | 2;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    HandWrittenEnvironment(const std::vector<u64>& instructions, u32 bound_buffer_)
        : bound_buffer{bound_buffer_} {
        stage = Shader::Stage::Fragment;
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

    std::optional<u32> highest_bank_read;

private:
    std::vector<u64> code;
    u32 bound_buffer;
};

struct Translated {
    std::string refusal;
    Shader::Info info;
    std::optional<u32> highest_bank_read;
};

Translated Translate(u32 bound_buffer) {
    HandWrittenEnvironment env{{TxqBound(0x40), StoreR2, Exit}, bound_buffer};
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

bool Refused(const Translated& translated, u32 bank) {
    return translated.refusal.find("Out of bounds texture bound buffer " + std::to_string(bank)) !=
           std::string::npos;
}

} // Anonymous namespace

TEST_CASE("A bound texture in bank 18 is refused before its handle is read",
          "[shader][texture_bound_buffer_bank]") {
    const Translated translated{Translate(18)};
    CHECK(Refused(translated, 18));
    CHECK(!translated.highest_bank_read.has_value());
}

TEST_CASE("A bound texture in the bank the register's largest value names is refused",
          "[shader][texture_bound_buffer_bank]") {
    const Translated translated{Translate(0xFFFFFFFF)};
    CHECK(Refused(translated, 0xFFFFFFFF));
    CHECK(!translated.highest_bank_read.has_value());
}

TEST_CASE("A bound texture in bank 17 reads its handle there",
          "[shader][texture_bound_buffer_bank]") {
    const Translated translated{Translate(17)};
    REQUIRE(translated.refusal.empty());
    CHECK(translated.highest_bank_read == 17U);
    REQUIRE(translated.info.texture_descriptors.size() == 1);
    CHECK(translated.info.texture_descriptors[0].cbuf_index == 17);
    CHECK(translated.info.texture_descriptors[0].cbuf_offset == 0x40);
}
