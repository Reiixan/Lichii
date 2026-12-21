// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A Maxwell stage has 18 constant buffers, but LDC's bank field has five bits, and in LDC's
// segmented mode the register adds to the bank. A bank past the last used to reach the arrays of
// 18 that the info pass, the backends and the environment index with it; such a program is now
// refused. An indirect branch's table in such a bank is refused before the table is read. Banks up
// to 17 translate as before. The programs are written by hand from the instruction encodings.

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

enum class LdcMode : u64 { Default = 0, IS = 2 };

// LDC.32 Rdst, c[bank][Rsrc + offset]: opcode 1110 1111 1001 0 in bits 63..51, size B32 (4) in
// bits 48..50, the mode in 44..45, the bank in 36..40, the offset in 20..35, the source register in
// 8..15 and the destination in 0..7.
constexpr u64 Ldc(u64 dst, u64 src, u64 bank, LdcMode mode, u64 offset = 0) {
    return 0xEF90000000000000ULL | (4ULL << 48) | (static_cast<u64>(mode) << 44) | (bank << 36) |
           (offset << 20) | PT | (src << 8) | dst;
}
// MOV32I Rdst, imm: opcode 0000 0001 0000 in bits 63..52, the immediate in 20..51, the write
// mask 0xF in 12..15.
constexpr u64 Mov32i(u64 dst, u64 imm) {
    return 0x0100000000000000ULL | (imm << 20) | PT | (0xFULL << 12) | dst;
}
// SHL Rdst, Rsrc, imm and IMNMX Rdst, Rsrc, imm: the immediate in bits 20..38.
constexpr u64 ShlImm(u64 dst, u64 src, u64 imm) {
    return 0x3848000000000000ULL | (imm << 20) | PT | (src << 8) | dst;
}
constexpr u64 ImnmxImm(u64 dst, u64 src, u64 imm) {
    return 0x3820000000000000ULL | (imm << 20) | PT | (src << 8) | dst;
}
// BRX Rsrc: opcode 1110 0010 0101 in bits 63..52, flow test T (0xF) in bits 0..4.
constexpr u64 Brx(u64 src) {
    return 0xE250000000000000ULL | PT | (src << 8) | 0xF;
}
// STG.E [R2], R0: keeps the load.
constexpr u64 StoreR0 =
    0xEED8000000000000ULL | (4ULL << 48) | (1ULL << 45) | PT | (2ULL << 8) | 0;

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

    std::optional<u32> highest_bank_read;

private:
    std::vector<u64> code;
};

struct Translated {
    std::string refusal;
    Shader::Info info;
    std::optional<u32> highest_bank_read;
};

Translated Translate(const std::vector<u64>& instructions) {
    HandWrittenEnvironment env{instructions};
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
    return translated.refusal.find("Out of bounds constant buffer binding " +
                                   std::to_string(bank)) != std::string::npos;
}

} // Anonymous namespace

TEST_CASE("LDC from bank 18 is refused", "[shader][constant_buffer_binding_bound]") {
    CHECK(Refused(Translate({Ldc(0, 0xFF, 18, LdcMode::Default), StoreR0, Exit}), 18));
}

TEST_CASE("LDC from bank 31 is refused", "[shader][constant_buffer_binding_bound]") {
    CHECK(Refused(Translate({Ldc(0, 0xFF, 31, LdcMode::Default), StoreR0, Exit}), 31));
}

TEST_CASE("LDC from bank 17 reads that bank", "[shader][constant_buffer_binding_bound]") {
    const Translated translated{Translate({Ldc(0, 0xFF, 17, LdcMode::Default), StoreR0, Exit})};
    REQUIRE(translated.refusal.empty());
    CHECK(translated.info.constant_buffer_mask == (1U << 17));
    REQUIRE(translated.info.constant_buffer_descriptors.size() == 1);
    CHECK(translated.info.constant_buffer_descriptors[0].index == 17);
}

TEST_CASE("Segmented LDC whose register makes bank 18 is refused",
          "[shader][constant_buffer_binding_bound]") {
    // R1 = 0x120000: the high half (18) adds to the encoded bank 0.
    CHECK(Refused(
        Translate({Mov32i(1, 0x120000), Ldc(0, 1, 0, LdcMode::IS), StoreR0, Exit}), 18));
}

TEST_CASE("Segmented LDC whose register makes bank 17 reads that bank",
          "[shader][constant_buffer_binding_bound]") {
    const Translated translated{
        Translate({Mov32i(1, 0x110000), Ldc(0, 1, 0, LdcMode::IS), StoreR0, Exit})};
    REQUIRE(translated.refusal.empty());
    CHECK(translated.info.constant_buffer_mask == (1U << 17));
}

TEST_CASE("An indirect branch with its table in bank 18 is refused before the table is read",
          "[shader][constant_buffer_binding_bound]") {
    // IMNMX R3 = min(R4, 1); SHL R2 = R3 << 2; LDC R1 = c[18][R2]; BRX R1.
    const Translated translated{Translate(
        {ImnmxImm(3, 4, 1), ShlImm(2, 3, 2), Ldc(1, 2, 18, LdcMode::Default), Brx(1), Exit})};
    CHECK(Refused(translated, 18));
    CHECK(!translated.highest_bank_read.has_value());
}
