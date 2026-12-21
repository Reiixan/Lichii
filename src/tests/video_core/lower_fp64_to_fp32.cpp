// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate/impl/impl.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {
namespace IR = Shader::IR;

class Fp64Environment final : public Shader::Environment {
public:
    u64 ReadInstruction(u32) override {
        throw std::logic_error("Unexpected instruction read");
    }
    u32 ReadCbufValue(u32, u32) override {
        throw std::logic_error("Unexpected cbuf read");
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 1;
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
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}
};

// The 20-bit immediate of a double instruction: the top 19 bits of the value after its sign, and
// the sign in bit 56
constexpr u64 DoubleImm20(f64 value) {
    const u64 bits{std::bit_cast<u64>(value)};
    return (((bits >> 44) & 0x7ffff) << 20) | ((bits >> 63) << 56);
}

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
constexpr u64 ExitIfP0 = 0xE30000000000000FULL;

// MOV Rd, c[0][offset]
constexpr u64 MovCbuf(u32 reg, u32 offset) {
    return 0x4C98000000000000ULL | (0xFULL << 39) | (u64{offset / 4} << 20) | reg;
}
// DADD R0, R2, imm
constexpr u64 DaddImm(f64 value) {
    return 0x3870000000000000ULL | DoubleImm20(value) | (u64{2} << 8);
}
// DSETP.LT.AND P0, PT, R<a>, imm, PT
constexpr u64 DsetpLtImm(u32 a, f64 value) {
    return 0x3680000000000000ULL | DoubleImm20(value) | (u64{1} << 48) | (u64{7} << 39) |
           (u64{a} << 8) | 7;
}
// STS.B32 [RZ], R<data>
constexpr u64 StsB32(u32 data) {
    return 0xEF58000000000000ULL | (u64{4} << 48) | (u64{255} << 8) | data;
}

class HandWrittenEnvironment final : public Shader::Environment {
public:
    explicit HandWrittenEnvironment(const std::vector<u64>& instructions) {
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
};

// EDEN_LOWER_FP64_TEST_OUTPUT=<dir>: write the modules for spirv-val.
void Dump(const std::vector<u32>& code, std::string_view name) {
    const char* const directory{std::getenv("EDEN_LOWER_FP64_TEST_OUTPUT")};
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

void CheckNoDoubles(const IR::Block& block) {
    for (const IR::Inst& inst : block.Instructions()) {
        INFO(IR::NameOf(inst.GetOpcode()));
        CHECK(inst.Type() != IR::Type::F64);
        for (size_t arg = 0; arg < inst.NumArgs(); ++arg) {
            INFO("argument " << arg);
            const IR::Value value{inst.Arg(arg)};
            CHECK_FALSE((value.IsImmediate() && value.Type() == IR::Type::F64));
        }
    }
}
} // Anonymous namespace

TEST_CASE("Hosts without float64 lower DMNMX to 32-bit floats", "[shader][maxwell][fp64]") {
    for (const bool neg_pred : {false, true}) {
        Shader::ObjectPool<IR::Inst> pool{64};
        IR::Block block{pool};
        Fp64Environment env;
        Shader::Maxwell::TranslatorVisitor visitor{env, block};
        // DMNMX R0, R2, R4, P0 (or !P0)
        visitor.DMNMX_reg(0x5c50000000000000ULL | (u64{2} << 8) | (u64{4} << 20) |
                          (u64{neg_pred} << 42));
        IR::Program program;
        program.blocks = {&block};
        program.post_order_blocks = {&block};
        Shader::Optimization::LowerFp64ToFp32(program);
        for (const IR::Inst& inst : block.Instructions()) {
            INFO(IR::NameOf(inst.GetOpcode()));
            CHECK(inst.Type() != IR::Type::F64);
        }
    }
}

TEST_CASE("Hosts without float64 lower the immediates of double instructions",
          "[shader][maxwell][fp64]") {
    struct Form {
        const char* name;
        void (Shader::Maxwell::TranslatorVisitor::*translate)(u64);
        u64 insn;
    };
    const Form forms[]{
        {"DADD R0, R2, 0.5", &Shader::Maxwell::TranslatorVisitor::DADD_imm, DaddImm(0.5)},
        {"DMUL R0, R2, 0.5", &Shader::Maxwell::TranslatorVisitor::DMUL_imm,
         0x3880000000000000ULL | DoubleImm20(0.5) | (u64{2} << 8)},
        {"DFMA R0, R2, 0.5, R4", &Shader::Maxwell::TranslatorVisitor::DFMA_imm,
         0x3670000000000000ULL | DoubleImm20(0.5) | (u64{4} << 39) | (u64{2} << 8)},
        {"DMNMX R0, R2, 0.5, PT", &Shader::Maxwell::TranslatorVisitor::DMNMX_imm,
         0x3850000000000000ULL | DoubleImm20(0.5) | (u64{7} << 39) | (u64{2} << 8)},
        {"DSETP.LT.AND P0, PT, R2, 0.5, PT", &Shader::Maxwell::TranslatorVisitor::DSETP_imm,
         DsetpLtImm(2, 0.5)},
        {"DSET.LT.AND R0, R2, 0.5, PT", &Shader::Maxwell::TranslatorVisitor::DSET_imm,
         0x3200000000000000ULL | DoubleImm20(0.5) | (u64{1} << 48) | (u64{7} << 39) |
             (u64{2} << 8)},
        // F2F.F64.F64 R0, R2: adds a 64-bit zero to keep NaNs as they are
        {"F2F.F64.F64 R0, R2", &Shader::Maxwell::TranslatorVisitor::F2F_reg,
         0x5CA8000000000000ULL | (u64{2} << 20) | (u64{3} << 10) | (u64{3} << 8)},
        // F2I.S32.F64 R0, R2: clamps the rounded double to 64-bit bounds of the integer range
        {"F2I.S32.F64 R0, R2", &Shader::Maxwell::TranslatorVisitor::F2I_reg,
         0x5CB0000000000000ULL | (u64{2} << 20) | (u64{1} << 12) | (u64{3} << 10) | (u64{2} << 8)},
    };
    for (const Form& form : forms) {
        INFO(form.name);
        Shader::ObjectPool<IR::Inst> pool{64};
        IR::Block block{pool};
        Fp64Environment env;
        Shader::Maxwell::TranslatorVisitor visitor{env, block};
        (visitor.*form.translate)(form.insn);
        IR::Program program;
        program.blocks = {&block};
        program.post_order_blocks = {&block};
        Shader::Optimization::LowerFp64ToFp32(program);
        CheckNoDoubles(block);
    }
}

TEST_CASE("A lowered double immediate keeps its value", "[shader][maxwell][fp64]") {
    for (const f64 value : {0.5, -2.0, 1.5}) {
        Shader::ObjectPool<IR::Inst> pool{64};
        IR::Block block{pool};
        Fp64Environment env;
        Shader::Maxwell::TranslatorVisitor visitor{env, block};
        visitor.DADD_imm(DaddImm(value));
        IR::Program program;
        program.blocks = {&block};
        program.post_order_blocks = {&block};
        Shader::Optimization::LowerFp64ToFp32(program);
        int adds = 0;
        for (const IR::Inst& inst : block.Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::FPAdd32) {
                continue;
            }
            ++adds;
            const IR::Value operand{inst.Arg(1)};
            REQUIRE(operand.IsImmediate());
            REQUIRE(operand.Type() == IR::Type::F32);
            CHECK(operand.F32() == static_cast<f32>(value));
        }
        CHECK(adds == 1);
    }
}

// A program translated for a host without float64, as on MoltenVK: every constant in the module
// has a result id and a type declared before it, and the module declares no 64-bit float.
TEST_CASE("Double immediates on hosts without float64 emit constants of declared types",
          "[shader][spirv][fp64]") {
    struct Program {
        const char* name;
        std::vector<u64> instructions;
    };
    const Program programs[]{
        {"dadd_imm",
         {MovCbuf(2, 0x10), MovCbuf(3, 0x14), DaddImm(0.5), StsB32(0), StsB32(1), Exit}},
        {"dsetp_imm", {MovCbuf(2, 0x10), MovCbuf(3, 0x14), DsetpLtImm(2, 0.5), ExitIfP0, Exit}},
    };
    for (const Program& source : programs) {
        INFO(source.name);
        HandWrittenEnvironment env{source.instructions};
        Shader::ObjectPool<IR::Inst> inst_pool{8192};
        Shader::ObjectPool<IR::Block> block_pool{32};
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
        Shader::HostTranslateInfo host{};
        host.support_float64 = false;
        IR::Program program =
            Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host);
        CHECK_FALSE(program.info.uses_fp64);

        Shader::Profile profile{};
        profile.supported_spirv = 0x00010300;
        Shader::Backend::Bindings bindings;
        const std::vector<u32> words =
            Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings);
        Dump(words, source.name);
        REQUIRE(words.size() > 5);

        std::set<u32> types;
        int constants = 0;
        for (std::size_t at = 5; at < words.size();) {
            const u32 count = words[at] >> 16;
            REQUIRE(count != 0);
            REQUIRE(at + count <= words.size());
            const auto opcode = static_cast<spv::Op>(words[at] & 0xFFFF);
            if (opcode >= spv::Op::OpTypeVoid && opcode <= spv::Op::OpTypeForwardPointer) {
                types.insert(words[at + 1]);
                if (opcode == spv::Op::OpTypeFloat) {
                    CHECK(words[at + 2] != 64);
                }
            }
            if (opcode == spv::Op::OpConstant) {
                ++constants;
                CHECK(words[at + 2] != 0);
                CHECK(types.contains(words[at + 1]));
            }
            at += count;
        }
        CHECK(constants > 0);
    }
}
