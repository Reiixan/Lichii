// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Storage image accesses translated and emitted as SPIR-V: an image declared with a format has a
// sampled type of that format's numeric type, whatever the bound view's is. The programs are
// written by hand from the instruction encodings.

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
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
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

// STS.B32 [RZ], R<data>
constexpr u64 StsB32(u32 data) {
    return 0xEF58000000000000ULL | (u64{4} << 48) | (u64{255} << 8) | data;
}

// The surface instructions below take a 2D image bound at constant buffer word 2, coordinates
// in R0 and R1, and R4 as their data or destination register.
constexpr u64 Bound2D = (u64{2} << 36) | (u64{3} << 33) | (u64{0} << 8);

// SUATOM.<op>.U32 R4, [R0], R2
constexpr u64 Suatom(u64 op) {
    return 0xEA00000000000000ULL | Bound2D | (op << 29) | (u64{2} << 20) | 4;
}
constexpr u64 SuatomAdd = Suatom(0);
constexpr u64 SuatomExch = Suatom(8);

// SULD.D.<size> R4, [R0] and SUST.D.<size> [R0], R4: sizes U8 0, S8 1, U16 2, S16 3, B32 4
constexpr u64 SuldD(u64 size) {
    return 0xEB00000000000000ULL | (u64{1} << 52) | (u64{1} << 51) | Bound2D | (size << 20) | 4;
}
constexpr u64 SustD(u64 size) {
    return 0xEB20000000000000ULL | (u64{1} << 52) | (u64{1} << 51) | Bound2D | (size << 20) | 4;
}
// The same on a texel buffer bound at constant buffer word 2, its coordinate in R0
constexpr u64 BoundBuffer = (u64{2} << 36) | (u64{1} << 33) | (u64{0} << 8);
constexpr u64 BufferSuatomAdd = 0xEA00000000000000ULL | BoundBuffer | (u64{2} << 20) | 4;
constexpr u64 BufferSuldD(u64 size) {
    return 0xEB00000000000000ULL | (u64{1} << 52) | (u64{1} << 51) | BoundBuffer | (size << 20) | 4;
}
// SULD.P.RGBA R4, [R0] and SUST.P.RGBA [R0], R4: typeless
constexpr u64 SuldP = 0xEB00000000000000ULL | (u64{1} << 51) | Bound2D | (u64{0xF} << 20) | 4;
constexpr u64 SustP = 0xEB20000000000000ULL | (u64{1} << 51) | Bound2D | (u64{0xF} << 20) | 4;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    HandWrittenEnvironment(const std::vector<u64>& instructions, bool integer_view_,
                           std::optional<Shader::TexturePixelFormat> view_format_)
        : integer_view{integer_view_}, view_format{view_format_} {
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
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return view_format.value_or(integer_view ? Shader::TexturePixelFormat::R32_UINT
                                                 : Shader::TexturePixelFormat::R32_FLOAT);
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return integer_view;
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
    bool integer_view;
    std::optional<Shader::TexturePixelFormat> view_format;
};

// EDEN_STORAGE_IMAGE_TEST_OUTPUT=<dir>: write the modules for spirv-val.
void Dump(const std::vector<u32>& code, std::string_view name) {
    const char* const directory{std::getenv("EDEN_STORAGE_IMAGE_TEST_OUTPUT")};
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

// With typeless_read_formats, a host without formatless storage image reads: typeless reads
// declare the bound view's format.
std::vector<u32> Emit(const std::vector<u64>& instructions, bool integer_view,
                      std::optional<Shader::TexturePixelFormat> view_format = std::nullopt,
                      bool typeless_read_formats = false) {
    HandWrittenEnvironment env{instructions, integer_view, view_format};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
    Shader::HostTranslateInfo host{};
    host.needs_typeless_read_formats = typeless_read_formats;
    host.support_storage_image_extended_formats = true;
    Shader::IR::Program program =
        Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host);
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.support_typeless_image_loads = !typeless_read_formats;
    profile.support_int8 = true;
    profile.support_int16 = true;
    Shader::Backend::Bindings bindings;
    return Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings);
}

enum class Sampled { Float, Unsigned, Signed, Other };

struct StorageImageType {
    spv::ImageFormat format;
    Sampled sampled;
};

// Every storage image type the module declares (sampled operand 2)
std::vector<StorageImageType> StorageImageTypes(const std::vector<u32>& words) {
    std::map<u32, Sampled> scalars;
    std::vector<StorageImageType> result;
    for (std::size_t at = 5; at < words.size();) {
        const u32 count = words[at] >> 16;
        REQUIRE(count != 0);
        REQUIRE(at + count <= words.size());
        const auto opcode = static_cast<spv::Op>(words[at] & 0xFFFF);
        if (opcode == spv::Op::OpTypeFloat) {
            scalars[words[at + 1]] = Sampled::Float;
        } else if (opcode == spv::Op::OpTypeInt && words[at + 2] == 32) {
            scalars[words[at + 1]] = words[at + 3] != 0 ? Sampled::Signed : Sampled::Unsigned;
        } else if (opcode == spv::Op::OpTypeImage && words[at + 7] == 2) {
            const auto scalar{scalars.find(words[at + 2])};
            result.push_back({static_cast<spv::ImageFormat>(words[at + 8]),
                              scalar == scalars.end() ? Sampled::Other : scalar->second});
        }
        at += count;
    }
    return result;
}

Sampled FormatSampled(spv::ImageFormat format) {
    switch (format) {
    case spv::ImageFormatR8i:
    case spv::ImageFormatR16i:
        return Sampled::Signed;
    case spv::ImageFormatR8ui:
    case spv::ImageFormatR16ui:
    case spv::ImageFormatR32ui:
    case spv::ImageFormatRg32ui:
    case spv::ImageFormatRgba32ui:
        return Sampled::Unsigned;
    default:
        return Sampled::Other;
    }
}

constexpr std::array<u64, 3> Coordinates{Mov32i(0, 0), Mov32i(1, 0), Mov32i(2, 1)};

std::vector<u64> Program(std::initializer_list<u64> body) {
    std::vector<u64> program{Coordinates.begin(), Coordinates.end()};
    program.insert(program.end(), body);
    program.push_back(Exit);
    return program;
}

} // Anonymous namespace

TEST_CASE("Storage images declared with a format take its numeric type", "[shader][spirv][image]") {
    struct Case {
        const char* name;
        std::vector<u64> program;
        bool integer_view;
        spv::ImageFormat format;
    };
    const Case cases[]{
        // Atomics are R32_UINT, on a view the environment reports as float
        {"suatom_add_float_view", Program({SuatomAdd, StsB32(4)}), false, spv::ImageFormatR32ui},
        {"suatom_exch_float_view", Program({SuatomExch, StsB32(4)}), false, spv::ImageFormatR32ui},
        {"sust_b32_float_view", Program({Mov32i(4, 7), SustD(4)}), false, spv::ImageFormatR32ui},
        // Signed formats, on an integer view
        {"suld_s8_integer_view", Program({SuldD(1), StsB32(4)}), true, spv::ImageFormatR8i},
        {"suld_s16_integer_view", Program({SuldD(3), StsB32(4)}), true, spv::ImageFormatR16i},
        {"sust_s8_integer_view", Program({Mov32i(4, 7), SustD(1)}), true, spv::ImageFormatR8i},
        {"sust_s16_integer_view", Program({Mov32i(4, 7), SustD(3)}), true, spv::ImageFormatR16i},
        // Texel buffers
        {"buffer_suld_s8_integer_view", Program({BufferSuldD(1), StsB32(4)}), true,
         spv::ImageFormatR8i},
        {"buffer_suatom_add_float_view", Program({BufferSuatomAdd, StsB32(4)}), false,
         spv::ImageFormatR32ui},
    };
    for (const Case& test : cases) {
        INFO(test.name);
        const std::vector<u32> words{Emit(test.program, test.integer_view)};
        Dump(words, test.name);
        const std::vector<StorageImageType> images{StorageImageTypes(words)};
        REQUIRE(images.size() == 1);
        CHECK(images[0].format == test.format);
        CHECK(images[0].sampled == FormatSampled(test.format));
    }
}

TEST_CASE("Typeless and matching storage images keep the view's numeric type",
          "[shader][spirv][image]") {
    struct Case {
        const char* name;
        std::vector<u64> program;
        bool integer_view;
        spv::ImageFormat format;
        Sampled sampled;
        // With a host that declares typeless reads with the view's format: the view's format
        std::optional<Shader::TexturePixelFormat> read_view{};
    };
    const Case cases[]{
        {"suld_p_float_view", Program({SuldP, StsB32(4)}), false, spv::ImageFormatUnknown,
         Sampled::Float},
        {"suld_p_integer_view", Program({SuldP, StsB32(4)}), true, spv::ImageFormatUnknown,
         Sampled::Unsigned},
        {"sust_p_float_view", Program({Mov32i(4, 7), SustP}), false, spv::ImageFormatUnknown,
         Sampled::Float},
        {"suatom_add_integer_view", Program({SuatomAdd, StsB32(4)}), true, spv::ImageFormatR32ui,
         Sampled::Unsigned},
        {"suld_u8_integer_view", Program({SuldD(0), StsB32(4)}), true, spv::ImageFormatR8ui,
         Sampled::Unsigned},
        {"sust_b32_integer_view", Program({Mov32i(4, 7), SustD(4)}), true, spv::ImageFormatR32ui,
         Sampled::Unsigned},
        // Typeless reads declared with an unsigned or float view format
        {"suld_p_r32_uint", Program({SuldP, StsB32(4)}), true, spv::ImageFormatR32ui,
         Sampled::Unsigned, Shader::TexturePixelFormat::R32_UINT},
        {"suld_p_r32_float", Program({SuldP, StsB32(4)}), false, spv::ImageFormatR32f,
         Sampled::Float, Shader::TexturePixelFormat::R32_FLOAT},
        {"suld_p_rgba8_unorm", Program({SuldP, StsB32(4)}), false, spv::ImageFormatRgba8,
         Sampled::Float, Shader::TexturePixelFormat::A8B8G8R8_UNORM},
    };
    for (const Case& test : cases) {
        INFO(test.name);
        const std::vector<u32> words{
            Emit(test.program, test.integer_view, test.read_view, test.read_view.has_value())};
        Dump(words, test.name);
        const std::vector<StorageImageType> images{StorageImageTypes(words)};
        REQUIRE(images.size() == 1);
        CHECK(images[0].format == test.format);
        CHECK(images[0].sampled == test.sampled);
    }
}

TEST_CASE("Typeless reads declared with a signed view format take a signed type",
          "[shader][spirv][image]") {
    // On hosts without formatless storage image reads, a typeless read declares the bound view's
    // format, and a signed one takes a signed sampled type.
    struct Case {
        const char* name;
        Shader::TexturePixelFormat view;
        spv::ImageFormat format;
    };
    const Case cases[]{
        {"suld_p_r32_sint", Shader::TexturePixelFormat::R32_SINT, spv::ImageFormatR32i},
        {"suld_p_rgba8_sint", Shader::TexturePixelFormat::A8B8G8R8_SINT, spv::ImageFormatRgba8i},
        {"suld_p_rg16_sint", Shader::TexturePixelFormat::R16G16_SINT, spv::ImageFormatRg16i},
    };
    for (const Case& test : cases) {
        INFO(test.name);
        const std::vector<u32> words{Emit(Program({SuldP, StsB32(4)}), true, test.view, true)};
        Dump(words, test.name);
        const std::vector<StorageImageType> images{StorageImageTypes(words)};
        REQUIRE(images.size() == 1);
        CHECK(images[0].format == test.format);
        CHECK(images[0].sampled == Sampled::Signed);
    }
}
