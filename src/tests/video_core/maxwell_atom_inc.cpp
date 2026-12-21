// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// ATOM and RED with INC or DEC on 32-bit words are what ptxas emits for atom.global.inc.u32,
// atom.global.dec.u32 and their red forms (sm_52 and sm_53), so they must update memory.

#include <array>
#include <cstddef>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {

namespace IR = Shader::IR;

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
// LDC.64 R2, c[0x0][0x110]: a storage buffer address.
constexpr u64 LoadStorageAddress =
    0xEF90000000000000ULL | (5ULL << 48) | (0x110ULL << 20) | (0xFFULL << 8) | 2;
// ptxas -arch=sm_53 output: ATOM.E.INC R0, [R2], R0 and ATOM.E.DEC R0, [R2], R0 (U32).
constexpr u64 AtomInc = 0xED31000000070200ULL;
constexpr u64 AtomDec = 0xED41000000070200ULL;
// RED.E.INC [R2], R0 and RED.E.DEC [R2+0x4], R0 (U32).
constexpr u64 RedInc = 0xEBF9000001870200ULL;
constexpr u64 RedDec = 0xEBF9000042070200ULL;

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

bool TranslatesTo(u64 instruction, IR::Opcode opcode) {
    HandWrittenEnvironment env{{LoadStorageAddress, instruction, Exit}};
    Shader::ObjectPool<IR::Inst> inst_pool{8192};
    Shader::ObjectPool<IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
    IR::Program program{Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, {})};
    bool found = false;
    for (IR::Block* const block : program.blocks) {
        for (const IR::Inst& inst : *block) {
            found |= inst.GetOpcode() == opcode;
        }
    }
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    Shader::Backend::Bindings bindings;
    REQUIRE_FALSE(Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings).empty());
    return found;
}

} // Anonymous namespace

TEST_CASE("Maxwell ATOM and RED increment and decrement 32-bit words",
          "[shader][maxwell][atomic]") {
    CHECK(TranslatesTo(AtomInc, IR::Opcode::StorageAtomicInc32));
    CHECK(TranslatesTo(AtomDec, IR::Opcode::StorageAtomicDec32));
    CHECK(TranslatesTo(RedInc, IR::Opcode::StorageAtomicInc32));
    CHECK(TranslatesTo(RedDec, IR::Opcode::StorageAtomicDec32));
}
