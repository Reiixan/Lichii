// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// TXD on 1D textures, translated and emitted as SPIR-V. A 1D image takes one derivative in each
// direction, a scalar. The programs are written by hand from the instruction encodings.

#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp>

#include "shader_recompiler/backend/bindings.h"
#ifdef LICHII_TEST_GLASM
#include "shader_recompiler/backend/glasm/emit_glasm.h"
#endif
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/modifiers.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;

constexpr u64 Mov32i(u32 reg, u32 value) {
    return (0x010ULL << 52) | (u64{value} << 20) | (0xFULL << 12) | (0x7ULL << 16) | reg;
}

// MOV Rd, c[0][offset]
constexpr u64 MovCbuf(u32 reg, u32 offset) {
    return 0x4C98000000000000ULL | (0xFULL << 39) | (u64{offset / 4} << 20) | reg;
}

// STS.B32 [RZ], R<data>
constexpr u64 StsB32(u32 data) {
    return 0xEF58000000000000ULL | (u64{4} << 48) | (u64{255} << 8) | data;
}

// TXD R4, R0, R8, <type>, all components, from the texture at constant buffer offset 8, no
// sparse predicate. Coordinates start at R0 (a 1D array also reads its layer from R1), and the
// derivatives at R8: x then y for each coordinate. With AOFFI the offsets are in the register
// after the coordinates.
constexpr u64 Txd(u64 type, bool aoffi) {
    return 0xDE00000000000000ULL | (u64{7} << 51) | (u64{2} << 36) | (u64{aoffi} << 35) |
           (0xFULL << 31) | (type << 28) | (u64{8} << 20) | (u64{0} << 8) | 4;
}

class HandWrittenEnvironment final : public Shader::Environment {
public:
    HandWrittenEnvironment(const std::vector<u64>& instructions, Shader::TextureType texture_type_)
        : texture_type{texture_type_} {
        stage = Shader::Stage::Compute;
        start_address = 0;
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
        return texture_type;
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
        return 64;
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
    Shader::TextureType texture_type;
};

// EDEN_TEXTURE_GRADIENT_TEST_OUTPUT=<dir>: write the modules for spirv-val.
void Dump(const std::vector<u32>& code, std::string_view name) {
    const char* const directory{std::getenv("EDEN_TEXTURE_GRADIENT_TEST_OUTPUT")};
    if (!directory) {
        return;
    }
    std::filesystem::create_directories(directory);
    std::ofstream file{std::filesystem::path{directory} / (std::string{name} + ".spv"),
                       std::ios::binary};
    file.write(reinterpret_cast<const char*>(code.data()),
               static_cast<std::streamsize>(code.size() * sizeof(u32)));
    REQUIRE(file.good());
}

// The component count of each type id the module declares: 1 for a scalar, the count for a
// vector, 0 for anything else.
std::map<u32, u32> Components(const std::vector<u32>& words) {
    std::map<u32, u32> components;
    for (std::size_t at = 5; at < words.size(); at += words[at] >> 16) {
        const auto opcode = static_cast<spv::Op>(words[at] & 0xFFFF);
        if (opcode == spv::Op::OpTypeFloat || opcode == spv::Op::OpTypeInt) {
            components[words[at + 1]] = 1;
        } else if (opcode == spv::Op::OpTypeVector) {
            components[words[at + 1]] = words[at + 3];
        }
    }
    return components;
}

} // Anonymous namespace

TEST_CASE("TXD on 1D textures emits scalar derivatives", "[shader][spirv][texture]") {
    struct Case {
        const char* name;
        u64 type;
        Shader::TextureType texture_type;
        u32 derivatives;
    };
    const Case cases[]{
        {"txd_1d", 0, Shader::TextureType::Color1D, 1},
        {"txd_array_1d", 1, Shader::TextureType::ColorArray1D, 1},
        {"txd_2d", 2, Shader::TextureType::Color2D, 2},
    };
    for (const Case& test : cases) {
        for (const bool aoffi : {false, true}) {
            const std::string name{std::string{test.name} + (aoffi ? "_aoffi" : "")};
            INFO(name);
            // The coordinates and derivatives come from a constant buffer. The offsets register (R1
            // for 1D, R2 for 2D) holds x = 1 and y = 2 in bits 16-23; a 1D array's layer, in the
            // low bits of R1, is 0.
            HandWrittenEnvironment env{{MovCbuf(0, 0x10), Mov32i(1, 0x00210000),
                                        Mov32i(2, 0x00210000), MovCbuf(8, 0x20), MovCbuf(9, 0x24),
                                        MovCbuf(10, 0x28), MovCbuf(11, 0x2c), Txd(test.type, aoffi),
                                        StsB32(4), Exit},
                                       test.texture_type};
            Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
            Shader::ObjectPool<Shader::IR::Block> block_pool{32};
            Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
            Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
            Shader::IR::Program program = Shader::Maxwell::TranslateProgram(
                inst_pool, block_pool, env, cfg, Shader::HostTranslateInfo{});

            // The translator's gradient: one per program, for the texture's type and its number of
            // derivative pairs
            int gradients = 0;
            for (const Shader::IR::Block* block : program.blocks) {
                for (const Shader::IR::Inst& inst : block->Instructions()) {
                    if (inst.GetOpcode() != Shader::IR::Opcode::ImageGradient) {
                        continue;
                    }
                    ++gradients;
                    const auto info{inst.Flags<Shader::IR::TextureInstInfo>()};
                    CHECK(info.type == test.texture_type);
                    CHECK(info.num_derivatives == test.derivatives);
                }
            }
            REQUIRE(gradients == 1);

            Shader::Profile profile{};
            profile.supported_spirv = 0x00010300;
            Shader::Backend::Bindings bindings;
            const std::vector<u32> words =
                Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings);
            Dump(words, name);
            REQUIRE(words.size() > 5);

            const std::map<u32, u32> components{Components(words)};
            std::map<u32, u32> value_types;
            std::map<u32, u32> constants;
            std::map<u32, std::vector<u32>> constant_composites;
            int samples = 0;
            for (std::size_t at = 5; at < words.size();) {
                const u32 count = words[at] >> 16;
                REQUIRE(count != 0);
                REQUIRE(at + count <= words.size());
                const auto opcode = static_cast<spv::Op>(words[at] & 0xFFFF);
                if (count >= 3 &&
                    (opcode == spv::Op::OpCompositeExtract ||
                     opcode == spv::Op::OpCompositeConstruct || opcode == spv::Op::OpConstant ||
                     opcode == spv::Op::OpConstantComposite)) {
                    value_types[words[at + 2]] = words[at + 1];
                }
                if (opcode == spv::Op::OpConstant && count == 4) {
                    constants[words[at + 2]] = words[at + 3];
                }
                if (opcode == spv::Op::OpConstantComposite) {
                    constant_composites[words[at + 2]] = {words.begin() + at + 3,
                                                          words.begin() + at + count};
                }
                if (opcode == spv::Op::OpCompositeConstruct) {
                    // A composite's result type is a vector, never a scalar
                    const auto found{components.find(words[at + 1])};
                    CHECK((found == components.end() || found->second != 1));
                }
                if (opcode == spv::Op::OpImageSampleExplicitLod) {
                    // result type, result, sampled image, coordinates, mask, then the operands:
                    // Grad's two, then ConstOffset's one, each as wide as the coordinates
                    REQUIRE(count >= (aoffi ? 9U : 8U));
                    const u32 mask = words[at + 5];
                    REQUIRE((mask & static_cast<u32>(spv::ImageOperandsGradMask)) != 0);
                    CHECK(((mask & static_cast<u32>(spv::ImageOperandsConstOffsetMask)) != 0) ==
                          aoffi);
                    ++samples;
                    for (u32 operand = 6; operand < (aoffi ? 9U : 8U); ++operand) {
                        const auto type{value_types.find(words[at + operand])};
                        REQUIRE(type != value_types.end());
                        const auto width{components.find(type->second)};
                        REQUIRE(width != components.end());
                        CHECK(width->second == test.derivatives);
                    }
                    if (aoffi) {
                        // x = 1 and, for 2D, y = 2
                        const u32 offset{words[at + 8]};
                        if (test.derivatives == 1) {
                            REQUIRE(constants.contains(offset));
                            CHECK(constants.at(offset) == 1);
                        } else {
                            REQUIRE(constant_composites.contains(offset));
                            const std::vector<u32>& parts{constant_composites.at(offset)};
                            REQUIRE(parts.size() == 2);
                            CHECK(constants.at(parts[0]) == 1);
                            CHECK(constants.at(parts[1]) == 2);
                        }
                    }
                }
                at += count;
            }
            CHECK(samples == 1);

#ifdef LICHII_TEST_GLASM
            // GLASM, from a translation of its own: the TXD statement ends with the offsets
            Shader::ObjectPool<Shader::IR::Inst> glasm_inst_pool{8192};
            Shader::ObjectPool<Shader::IR::Block> glasm_block_pool{32};
            Shader::ObjectPool<Shader::Maxwell::Flow::Block> glasm_flow_pool{32};
            Shader::Maxwell::Flow::CFG glasm_cfg{env, glasm_flow_pool, 0};
            Shader::IR::Program glasm_program = Shader::Maxwell::TranslateProgram(
                glasm_inst_pool, glasm_block_pool, env, glasm_cfg, Shader::HostTranslateInfo{});
            const std::string glasm{Shader::Backend::GLASM::EmitGLASM(profile, {}, glasm_program)};
            const std::size_t txd{glasm.find("TXD")};
            REQUIRE(txd != std::string::npos);
            const std::string statement{glasm.substr(txd, glasm.find(';', txd) - txd + 1)};
            INFO(statement);
            const std::string offsets{test.derivatives == 1 ? ",(1);" : ",(1,2);"};
            CHECK((statement.find(offsets) != std::string::npos) == aoffi);
            CHECK((statement.find(",(") != std::string::npos) == aoffi);
#endif
        }
    }
}
