// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A bindless handle masked by a constant buffer word that reads zero at translation is tracked to
// its word with a shift of 0, as hosts executed the shift of 32 the mask used to give (a shift of
// a 32-bit word by its width, undefined). A nonzero mask is tracked as before. The ASan+UBSan
// build checks that no undefined shift is left. The programs are written by hand from the
// instruction encodings.

#include <array>
#include <cstddef>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"

namespace {

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
// Bits 16..19 of every instruction: execute under PT, always.
constexpr u64 Always = 0x70000;

// MOV Rd, c[index][words * 4], all four components written.
constexpr u64 MovCbuf(u64 dest, u64 index, u64 words) {
    return 0x4C98000000000000ULL | (0xFULL << 39) | (index << 34) | (words << 20) | Always | dest;
}
// MOV32I Rd, value.
constexpr u64 Mov32i(u64 dest, u32 value) {
    return (0x010ULL << 52) | (u64{value} << 20) | (0xFULL << 12) | Always | dest;
}
// LOP.AND Rd, Ra, Rb, writing no predicate (PT in bits 48..50).
constexpr u64 LopAnd(u64 dest, u64 a, u64 b) {
    return 0x5C40000000000000ULL | (7ULL << 48) | (b << 20) | Always | (a << 8) | dest;
}
// TEX.B 2D R4, R2 (coordinates in R2 and R3), handle in R0, all components.
constexpr u64 SampleBindless = 0xDEB80007A0070204ULL;

constexpr u32 HandleOffset = 0x40;
constexpr u32 MaskOffset = 0x44;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    explicit HandWrittenEnvironment(u32 mask_) : mask{mask_} {
        stage = Shader::Stage::Compute;
        start_address = 0;
        // R0 = c[1][0x40], the handle; R1 = c[1][0x44], the mask; R0 = R1 & R0; sample with R0.
        code = {Sched,
                MovCbuf(0, 1, HandleOffset / 4),
                MovCbuf(1, 1, MaskOffset / 4),
                LopAnd(0, 1, 0),
                Sched,
                Mov32i(2, 0x3F000000),
                Mov32i(3, 0x3F000000),
                SampleBindless,
                Sched,
                Exit};
    }

    u64 ReadInstruction(u32 address) override {
        const std::size_t index = address / sizeof(u64);
        return index < code.size() ? code[index] : 0;
    }
    u32 ReadCbufValue(u32 index, u32 offset) override {
        return index == 1 && offset == MaskOffset ? mask : 0;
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
    u32 mask{};
};

std::vector<Shader::TextureDescriptor> Textures(u32 mask) {
    HandWrittenEnvironment env{mask};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
    const Shader::IR::Program program{Shader::Maxwell::TranslateProgram(
        inst_pool, block_pool, env, cfg, Shader::HostTranslateInfo{})};
    return {program.info.texture_descriptors.begin(), program.info.texture_descriptors.end()};
}

} // Anonymous namespace

TEST_CASE("A handle masked with zero is tracked to its word without a shift",
          "[shader][texture_handle_shift_bound]") {
    const std::vector<Shader::TextureDescriptor> textures{Textures(0)};
    REQUIRE(textures.size() == 1);
    CHECK(textures[0].handle_program == ~0U);
    CHECK(textures[0].cbuf_index == 1);
    CHECK(textures[0].cbuf_offset == HandleOffset);
    CHECK(textures[0].shift_left < 32);
    CHECK(textures[0].shift_left == 0);
}

TEST_CASE("A handle masked to its upper half is tracked with the mask's shift",
          "[shader][texture_handle_shift_bound]") {
    const std::vector<Shader::TextureDescriptor> textures{Textures(0xFFFF0000)};
    REQUIRE(textures.size() == 1);
    CHECK(textures[0].handle_program == ~0U);
    CHECK(textures[0].cbuf_index == 1);
    CHECK(textures[0].cbuf_offset == HandleOffset);
    CHECK(textures[0].shift_left == 16);
}
