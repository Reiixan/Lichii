// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// ISBERD's size and shift fields are wider than the values it has names for. A program that uses
// one of the other values is refused by the translation, as a program the recompiler cannot
// handle, instead of stopping the emulator. The programs are written by hand from the encoding.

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

// ISBERD R0, [Rsrc + imm]: opcode 1110 1111 1101 0 in bits 63..51, the destination in bits 0..7,
// the index register in 8..15 (RZ for an immediate index), .O in bit 32, the size in 36..39 and
// the index shift in 47..48.
constexpr u64 Isberd(u64 src_reg, bool o, bool skew, u64 size, u64 shift) {
    return 0xEFD0000000000000ULL | (src_reg << 8) | (u64{skew} << 31) | (u64{o} << 32) |
           (size << 36) | (shift << 47);
}
constexpr u64 RZ = 0xFF;
constexpr u64 SizeU32 = 2;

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

/// The message of the NotImplementedException translating these instructions throws, or "" if
/// the translation succeeds.
std::string RefusalMessage(const std::vector<u64>& instructions) {
    HandWrittenEnvironment env{instructions};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    try {
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
        (void)Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                Shader::HostTranslateInfo{});
    } catch (const Shader::NotImplementedException& e) {
        return e.what();
    }
    return "";
}

} // Anonymous namespace

TEST_CASE("ISBERD with a named size and shift translates", "[shader][isberd]") {
    CHECK(RefusalMessage({Isberd(RZ, true, false, SizeU32, 0), Exit}).empty());
    CHECK(RefusalMessage({Isberd(RZ, true, true, SizeU32, 0), Exit}).empty());
    CHECK(RefusalMessage({Isberd(1, false, false, SizeU32, 2), Exit}).empty());
}

TEST_CASE("ISBERD .O with a size it has no name for is refused", "[shader][isberd]") {
    for (u64 size = 4; size < 16; ++size) {
        const std::string message = RefusalMessage({Isberd(RZ, true, false, size, 0), Exit});
        CHECK(message.find("ISBERD size") != std::string::npos);
    }
}

TEST_CASE("ISBERD .O with a skew and a size it has no name for is refused", "[shader][isberd]") {
    const std::string message = RefusalMessage({Isberd(RZ, true, true, 7, 0), Exit});
    CHECK(message.find("ISBERD size 7") != std::string::npos);
}

TEST_CASE("ISBERD with an index shift it has no name for is refused", "[shader][isberd]") {
    const std::string message = RefusalMessage({Isberd(1, false, false, SizeU32, 3), Exit});
    CHECK(message.find("ISBERD index shift 3") != std::string::npos);
}
