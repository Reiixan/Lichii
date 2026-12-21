// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// ISBERD's patch and primitive modes name a patch or an attribute by an immediate index. With an
// index from a register, or one skewed by the lane, the translation used to read the index's
// instruction as a patch or attribute number; such a read is now refused. An immediate index is
// read as before. The programs are written by hand from the instruction encodings.

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ir/attribute.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"

namespace {

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
constexpr u64 RZ = 0xFF;

enum class Mode : u64 { Default, Patch, Prim, Attr };

// ISBERD R0, [Rsrc + imm]: opcode 1110 1111 1101 0 in bits 63..51, the destination in bits 0..7,
// the index register in 8..15 (RZ for an immediate index), the immediate in 24..31, the skew in
// bit 31, the mode in 33..34; executed under PT (bits 16..19).
constexpr u64 Isberd(u64 src_reg, u64 imm, Mode mode, bool skew = false) {
    return 0xEFD0000000000000ULL | (static_cast<u64>(mode) << 33) | (u64{skew} << 31) |
           (imm << 24) | (0x7ULL << 16) | (src_reg << 8) | 0;
}
// STG.E [R2], R0: keeps the read.
constexpr u64 StoreResult =
    0xEED8000000000000ULL | (4ULL << 48) | (1ULL << 45) | (0x7ULL << 16) | (2ULL << 8) | 0;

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

struct Translated {
    std::string refusal;
    Shader::Info info;
};

Translated Translate(u64 isberd) {
    HandWrittenEnvironment env{{isberd, StoreResult, Exit}};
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
    return translated;
}

} // Anonymous namespace

TEST_CASE("ISBERD's primitive mode with a register index is refused",
          "[shader][isberd_register_index]") {
    CHECK(Translate(Isberd(1, 0, Mode::Prim)).refusal.find("ISBERD primitive read") !=
          std::string::npos);
}

TEST_CASE("ISBERD's patch mode with a register index is refused",
          "[shader][isberd_register_index]") {
    CHECK(Translate(Isberd(1, 0, Mode::Patch)).refusal.find("ISBERD patch read") !=
          std::string::npos);
}

TEST_CASE("ISBERD's primitive mode with a skewed immediate index is refused",
          "[shader][isberd_register_index]") {
    CHECK(Translate(Isberd(RZ, 0x20, Mode::Prim, true)).refusal.find("ISBERD primitive read") !=
          std::string::npos);
}

TEST_CASE("ISBERD's primitive mode with an immediate index reads that attribute",
          "[shader][isberd_register_index]") {
    // Attribute 32 is the first generic's X.
    const Translated translated{Translate(Isberd(RZ, 32, Mode::Prim))};
    REQUIRE(translated.refusal.empty());
    CHECK(translated.info.loads[Shader::IR::Attribute::Generic0X]);
}
