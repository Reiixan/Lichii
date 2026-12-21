// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// An HMMA after a call to a function that never returns can stay in the program, unreached. The
// software matrix functions, and the subgroup input they read, are decided from the reached code,
// as the info pass decides its inputs: the unreached HMMA no longer makes the SPIR-V backend build
// a function around an input it never declared, which stopped the process; the emitter refuses
// the program at the block taken out of it. The programs are written by hand from the
// instruction encodings.

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
// Branch targets are pc + 8 + the offset in bits 20..43.
// CAL to the function at 0x48 from 0x08.
constexpr u64 CallFunction = 0xE260000000000000ULL | (0x38ULL << 20) | 0xF;
// @P0 BRA to 0x28 from 0x10.
constexpr u64 BranchIfP0 = 0xE240000000000000ULL | (0x10ULL << 20) | 0xF;
// HMMA R0, R2, R4, RZ: the 16-deep form (bit 48 set, bit 49 clear), a in bits 8..15, b in 20..27,
// c in 39..46 (RZ: none), the destination in 0..7, under PT.
constexpr u64 MatrixMulAdd = 0x5D30000000000000ULL | (1ULL << 48) | (0xFFULL << 39) |
                             (4ULL << 20) | (0x7ULL << 16) | (2ULL << 8) | 0;
// LDC.64 R6, c[0x0][0x110]: a storage buffer address, in the range the tracking pass looks in.
constexpr u64 LoadStorageAddress =
    0xEF90000000000000ULL | (5ULL << 48) | (0x110ULL << 20) | (0x7ULL << 16) | (0xFFULL << 8) | 6;
// STG.E.64 [R6], R0: keeps the HMMA's result.
constexpr u64 StoreResult =
    0xEED8000000000000ULL | (5ULL << 48) | (1ULL << 45) | (0x7ULL << 16) | (6ULL << 8) | 0;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    explicit HandWrittenEnvironment(const std::vector<u64>& words) : code{words} {
        stage = Shader::Stage::Compute;
        start_address = 0;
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

struct Emitted {
    bool uses_subgroup_invocation_id{};
    std::vector<u32> words;
    std::string refusal;
};

/// The words are laid out as given, scheduling words included.
Emitted Emit(const std::vector<u64>& words) {
    HandWrittenEnvironment env{words};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
    Shader::IR::Program program{Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                                  Shader::HostTranslateInfo{})};
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    Shader::Backend::Bindings bindings;
    Emitted emitted{.uses_subgroup_invocation_id = program.info.uses_subgroup_invocation_id};
    try {
        emitted.words = Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings);
    } catch (const Shader::Exception& e) {
        emitted.refusal = e.what();
    }
    return emitted;
}

std::size_t CountOpcode(const std::vector<u32>& words, spv::Op opcode) {
    std::size_t count = 0;
    for (std::size_t at = 5; at < words.size();) {
        const u32 length = words[at] >> 16;
        if (length == 0) {
            break;
        }
        if ((words[at] & 0xFFFF) == static_cast<u32>(opcode)) {
            ++count;
        }
        at += length;
    }
    return count;
}

} // Anonymous namespace

TEST_CASE("An HMMA after a call that never returns no longer stops the emission",
          "[shader][unreachable_software_hmma]") {
    // The called function only exits, so nothing after the call is reached. The block right
    // after it has no predecessor and leaves the program; the HMMA's block after the branch keeps
    // that block as its predecessor and stays, unreached. Defining the software functions no
    // longer stops the process there; the emitter then refuses the removed block, which has no
    // label, before it reaches it (a Shader exception, which skips the pipeline). Emitting it
    // would label it with id 0, which Sirit asserts against in builds with assertions.
    const Emitted emitted = Emit({Sched, CallFunction, BranchIfP0, MatrixMulAdd, //
                                  Sched, Exit, Exit, Exit,                       //
                                  Sched, Exit});
    CHECK_FALSE(emitted.uses_subgroup_invocation_id);
    CHECK(emitted.refusal.find("Block removed from the program") != std::string::npos);
}

TEST_CASE("A reached HMMA still calls the software matrix function",
          "[shader][unreachable_software_hmma]") {
    const Emitted emitted = Emit({Sched, LoadStorageAddress, MatrixMulAdd, StoreResult, Sched, Exit});
    REQUIRE(emitted.refusal.empty());
    CHECK(emitted.uses_subgroup_invocation_id);
    CHECK(CountOpcode(emitted.words, spv::Op::OpFunctionCall) == 1);
}
