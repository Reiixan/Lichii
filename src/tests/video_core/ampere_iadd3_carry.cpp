// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "shader_recompiler/frontend/maxwell/decode.h"
#include "shader_recompiler/frontend/maxwell/structured_control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"

namespace {
using Shader::Ampere::Instruction;
using Shader::Ampere::LowerToMaxwell;

constexpr Instruction EXIT{{0x0000794d, 0, 0x03800000, 0}};

size_t FindIndex(std::span<const u64> instructions, u64 opcode, u32 shift, size_t start = 0) {
    for (size_t i = start; i < instructions.size(); ++i) {
        if ((instructions[i] >> shift) == opcode) {
            return i;
        }
    }
    return instructions.size();
}

class Iadd3Environment final : public Shader::Environment {
public:
    explicit Iadd3Environment(std::span<const u64> code_) : code{code_} {
        stage = Shader::Stage::Compute;
    }

    bool IsNativeProgram() const override { return true; }
    bool HasNativeInstructions() const override { return true; }
    bool IsCbufStorageBufferPointer(u32, u32) override { return false; }

    u64 ReadInstruction(u32 address) override {
        for (u32 i = 0; i < static_cast<u32>(code.size()); ++i) {
            if (0x50U + i * 8U + ((i + 1U) / 3U) * 8U == address) {
                return code[i];
            }
        }
        FAIL("Read outside lowered program at " << address);
        return 0;
    }

    u32 ReadCbufValue(u32, u32) override { return 0; }
    Shader::TextureType ReadTextureType(u32) override { return Shader::TextureType::Color2D; }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override { return false; }
    u32 ReadViewportTransformState() override { return 1; }
    u32 TextureBoundBuffer() const override { return 0; }
    u32 LocalMemorySize() const override { return 0; }
    u32 SharedMemorySize() const override { return 4096; }
    std::array<u32, 3> WorkgroupSize() const override { return {32, 1, 1}; }
    bool HasHLEMacroState() const override { return false; }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    std::span<const u64> code;
};

std::pair<u32, u32> EvaluateCarryChain(std::span<const Instruction> body,
                                       std::span<const u32, 4> cbuf_inputs) {
    // Load inputs c[0][0x10..0x1c] into R2..R5, run body, then STS [RZ+0] R12, STS [RZ+4] R13.
    std::vector<Instruction> ampere;
    for (u32 i = 0; i < 4; ++i) {
        const u32 reg = 2U + i;
        const u32 offset = 0x10U + i * 4U;
        ampere.push_back(Instruction{{0xff007b82U | (reg << 16), offset << 6, 4U << 9, 0}});
    }
    ampere.insert(ampere.end(), body.begin(), body.end());
    ampere.push_back(EXIT);

    const auto lowered = LowerToMaxwell(ampere);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));

    auto maxwell = lowered.instructions;
    maxwell.insert(maxwell.end() - 1,
                   0xef58000000070000ULL | 12 | (255ULL << 8) | (0ULL << 20) | (4ULL << 48));
    maxwell.insert(maxwell.end() - 1,
                   0xef58000000070000ULL | 13 | (255ULL << 8) | (4ULL << 20) | (4ULL << 48));

    Iadd3Environment env{maxwell};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool;
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, Shader::Maxwell::Location{0x50}};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool;
    Shader::ObjectPool<Shader::IR::Block> block_pool;
    auto program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                     Shader::HostTranslateInfo{});

    Shader::Profile profile{};
    profile.supported_spirv = 0x00010500;
    const auto spirv = Shader::Backend::SPIRV::EmitSPIRV(profile, program);
    REQUIRE(spirv.size() > 5);
    CHECK(spirv.front() == 0x07230203);

    auto eval = [&](auto& self, Shader::IR::Value v) -> u32 {
        v = v.Resolve();
        if (v.IsImmediate()) {
            return v.Type() == Shader::IR::Type::U1 ? u32{v.U1()} : v.U32();
        }
        const auto& inst = *v.Inst();
        switch (inst.GetOpcode()) {
        case Shader::IR::Opcode::Identity:
            return self(self, inst.Arg(0));
        case Shader::IR::Opcode::GetCbufU32: {
            const auto bank = inst.Arg(0).Resolve();
            const auto offset = inst.Arg(1).Resolve();
            REQUIRE(bank.IsImmediate());
            REQUIRE(offset.IsImmediate());
            CHECK(bank.U32() == 0U);
            const u32 off = offset.U32();
            REQUIRE(off >= 0x10U);
            REQUIRE(off <= 0x1cU);
            REQUIRE((off % 4U) == 0U);
            return cbuf_inputs[(off - 0x10U) / 4U];
        }
        case Shader::IR::Opcode::IAdd32:
            return self(self, inst.Arg(0)) + self(self, inst.Arg(1));
        case Shader::IR::Opcode::GetCarryFromOp: {
            const auto op = inst.Arg(0).Resolve();
            REQUIRE(op.Inst()->GetOpcode() == Shader::IR::Opcode::IAdd32);
            const u64 lhs = self(self, op.Inst()->Arg(0));
            const u64 rhs = self(self, op.Inst()->Arg(1));
            return static_cast<u32>((lhs + rhs) >> 32);
        }
        case Shader::IR::Opcode::BitwiseAnd32:
            return self(self, inst.Arg(0)) & self(self, inst.Arg(1));
        case Shader::IR::Opcode::BitwiseOr32:
            return self(self, inst.Arg(0)) | self(self, inst.Arg(1));
        case Shader::IR::Opcode::BitwiseXor32:
            return self(self, inst.Arg(0)) ^ self(self, inst.Arg(1));
        case Shader::IR::Opcode::BitwiseNot32:
            return ~self(self, inst.Arg(0));
        case Shader::IR::Opcode::ULessThan:
            return u32{self(self, inst.Arg(0)) < self(self, inst.Arg(1))};
        case Shader::IR::Opcode::ULessThanEqual:
            return u32{self(self, inst.Arg(0)) <= self(self, inst.Arg(1))};
        case Shader::IR::Opcode::UGreaterThan:
            return u32{self(self, inst.Arg(0)) > self(self, inst.Arg(1))};
        case Shader::IR::Opcode::UGreaterThanEqual:
            return u32{self(self, inst.Arg(0)) >= self(self, inst.Arg(1))};
        case Shader::IR::Opcode::IEqual:
            return u32{self(self, inst.Arg(0)) == self(self, inst.Arg(1))};
        case Shader::IR::Opcode::INotEqual:
            return u32{self(self, inst.Arg(0)) != self(self, inst.Arg(1))};
        case Shader::IR::Opcode::LogicalAnd:
            return u32{(self(self, inst.Arg(0)) != 0U) && (self(self, inst.Arg(1)) != 0U)};
        case Shader::IR::Opcode::LogicalOr:
            return u32{(self(self, inst.Arg(0)) != 0U) || (self(self, inst.Arg(1)) != 0U)};
        case Shader::IR::Opcode::LogicalXor:
            return u32{(self(self, inst.Arg(0)) != 0U) != (self(self, inst.Arg(1)) != 0U)};
        case Shader::IR::Opcode::LogicalNot:
            return u32{self(self, inst.Arg(0)) == 0U};
        case Shader::IR::Opcode::SelectU32:
        case Shader::IR::Opcode::SelectU1:
            return self(self, inst.Arg(0)) ? self(self, inst.Arg(1)) : self(self, inst.Arg(2));
        default:
            throw std::logic_error(std::string{Shader::IR::NameOf(inst.GetOpcode())});
        }
    };

    std::optional<u32> out0;
    std::optional<u32> out1;
    for (const auto* block : program.blocks) {
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() == Shader::IR::Opcode::WriteSharedU32) {
                const u32 addr = eval(eval, inst.Arg(0));
                const u32 val = eval(eval, inst.Arg(1));
                if (addr == 0U) {
                    out0 = val;
                } else if (addr == 4U) {
                    out1 = val;
                }
            }
        }
    }
    REQUIRE(out0.has_value());
    REQUIRE(out1.has_value());
    return {*out0, *out1};
}

TEST_CASE("Ampere IADD3.X with carry-out lowers register and immediate forms",
          "[video_core][ampere]") {
    // ptxas -arch=sm_86: IADD3.X R12, P0, R10, R5, RZ, P0, !PT
    const Instruction iadd3x_reg_p0{{0x0a0c7210, 0x00000005, 0x0071e4ff, 0x000fe200}};
    // Distinct carry-out P1: IADD3.X R12, P1, R10, R5, RZ, P0, !PT
    const Instruction iadd3x_reg_p1{{0x0a0c7210, 0x00000005, 0x0073e4ff, 0x000fe200}};
    // Overlapping destination dest == Ra: IADD3.X R10, P0, R10, R5, RZ, P0, !PT
    const Instruction iadd3x_reg_alias{{0x0a0a7210, 0x00000005, 0x0071e4ff, 0x000fe200}};

    for (const auto& insn : {iadd3x_reg_p0, iadd3x_reg_p1, iadd3x_reg_alias}) {
        const auto lowered = LowerToMaxwell(std::array{insn, EXIT});
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));
        const u32 expected_dest = insn.Bits(16, 8);
        const u32 expected_out = insn.Bits(81, 3);
        const size_t mov_idx = FindIndex(lowered.instructions, 0x5c98, 48);
        const size_t isetp_idx = FindIndex(lowered.instructions, 0x5b6, 52);
        REQUIRE(mov_idx < lowered.instructions.size());
        REQUIRE(isetp_idx < lowered.instructions.size());
        CHECK(mov_idx < isetp_idx);
        CHECK((lowered.instructions[mov_idx] & 0xff) == expected_dest);
        CHECK(((lowered.instructions[mov_idx] >> 20) & 0xff) == 253);
        CHECK(((lowered.instructions[isetp_idx] >> 3) & 7) == expected_out);
        CHECK(((lowered.instructions[isetp_idx] >> 8) & 0xff) == 254);
        CHECK(((lowered.instructions[isetp_idx] >> 20) & 0xff) == 250);
    }

    // Guarded @P0 IADD3.X writing P0: MOV R12, R253 must remain guarded by P0 before ISETP updates P0.
    const Instruction iadd3x_guarded{{0x0a0c0210, 0x00000005, 0x0071e4ff, 0x000fe200}};
    {
        const auto lowered = LowerToMaxwell(std::array{iadd3x_guarded, EXIT});
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));
        const size_t mov_idx = FindIndex(lowered.instructions, 0x5c98, 48);
        const size_t isetp_idx = FindIndex(lowered.instructions, 0x5b6, 52);
        REQUIRE(mov_idx < lowered.instructions.size());
        REQUIRE(isetp_idx < lowered.instructions.size());
        CHECK(mov_idx < isetp_idx);
        CHECK(((lowered.instructions[mov_idx] >> 16) & 0xf) == 0);
        CHECK(((lowered.instructions[isetp_idx] >> 16) & 0xf) == 0);
        CHECK(((lowered.instructions[isetp_idx] >> 3) & 7) == 0);
    }

    // ptxas -arch=sm_86: IADD3.X R9, P0, R0, 0x12345678, RZ, P0, !PT
    const Instruction iadd3x_imm_p0{{0x00097810, 0x12345678, 0x0071e4ff, 0x000fc600}};
    const Instruction iadd3x_imm_p1{{0x00097810, 0x12345678, 0x0073e4ff, 0x000fc600}};
    for (const auto& insn : {iadd3x_imm_p0, iadd3x_imm_p1}) {
        const auto lowered = LowerToMaxwell(std::array{insn, EXIT});
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));
        const u32 expected_out = insn.Bits(81, 3);
        const size_t mov32i_idx = FindIndex(lowered.instructions, 0x010, 52);
        const size_t mov_idx = FindIndex(lowered.instructions, 0x5c98, 48);
        const size_t isetp_idx = FindIndex(lowered.instructions, 0x5b6, 52);
        REQUIRE(mov32i_idx < lowered.instructions.size());
        REQUIRE(mov_idx < lowered.instructions.size());
        REQUIRE(isetp_idx < lowered.instructions.size());
        CHECK(mov32i_idx < mov_idx);
        CHECK(mov_idx < isetp_idx);
        CHECK((lowered.instructions[mov32i_idx] & 0xff) == 251);
        CHECK(static_cast<u32>((lowered.instructions[mov32i_idx] >> 20) & 0xffffffffU) == 0x12345678U);
        CHECK((lowered.instructions[mov_idx] & 0xff) == 9);
        CHECK(((lowered.instructions[isetp_idx] >> 3) & 7) == expected_out);
    }

    // Uniform UIADD3.X with carry-out remains rejected cleanly.
    const Instruction uiadd3x_reg{{0x02017290, 0x00000003, 0x0071e43f, 0}};
    const Instruction uiadd3x_imm{{0x02017890, 0x12345678, 0x0071e43f, 0}};
    CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{uiadd3x_reg, EXIT})));
    CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{uiadd3x_imm, EXIT})));
}

TEST_CASE("Ampere IADD3.X carry-out chains translate to bit-exact IR and SPIR-V",
          "[video_core][ampere]") {
    // Chain 1 (0x210): add.cc.u32 (R2+R3 -> P0) -> IADD3.X R12, P0, R4, R5, RZ, P0, !PT -> IADD3.X R13, RZ, RZ, P0
    const std::array<Instruction, 3> reg_chain{{
        {{0x02ff7210, 0x00000003, 0x07f1e0ff, 0}}, // IADD3 RZ, P0, R2, R3, RZ
        {{0x040c7210, 0x00000005, 0x0071e4ff, 0}}, // IADD3.X R12, P0, R4, R5, RZ, P0, !PT
        {{0xff0d7210, 0x000000ff, 0x007fe4ff, 0}}, // IADD3.X R13, RZ, RZ, RZ, P0, !PT
    }};
    // Distinct carry-out P1: IADD3 RZ, P0, R2, R3, RZ -> IADD3.X R12, P1, R4, R5, RZ, P0, !PT -> IADD3.X R13, RZ, RZ, P1
    const std::array<Instruction, 3> reg_chain_p1{{
        {{0x02ff7210, 0x00000003, 0x07f1e0ff, 0}},
        {{0x040c7210, 0x00000005, 0x0073e4ff, 0}},
        {{0xff0d7210, 0x000000ff, 0x00ffe4ff, 0}},
    }};
    // Dest == Ra (R4): IADD3 RZ, P0, R2, R3, RZ -> IADD3.X R4, P0, R4, R5, RZ, P0, !PT -> IADD3.X R13, RZ, RZ, P0; MOV R12, R4
    const std::array<Instruction, 4> reg_chain_alias{{
        {{0x02ff7210, 0x00000003, 0x07f1e0ff, 0}},
        {{0x04047210, 0x00000005, 0x0071e4ff, 0}},
        {{0xff0d7210, 0x000000ff, 0x007fe4ff, 0}},
        {{0x000c7202, 0x00000004, 0x00000f00, 0}}, // MOV R12, R4
    }};

    constexpr std::array<std::array<u32, 4>, 6> RegCases{{
        {{0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U}},
        {{0xffffffffU, 0x00000001U, 0xffffffffU, 0x00000000U}}, // carry_in=1 flips 0xffffffff+0 -> 0, carry_out=1
        {{0xffffffffU, 0x00000000U, 0xffffffffU, 0x00000001U}}, // carry_in=0, 0xffffffff+1 -> 0, carry_out=1
        {{0xffffffffU, 0x00000001U, 0xffffffffU, 0x00000001U}}, // carry_in=1, 0xffffffff+1 -> 1, carry_out=1
        {{0x80000000U, 0x7fffffffU, 0x12345678U, 0x87654321U}}, // carry_in=0, sum=0x99999999, carry_out=0
        {{0x80000000U, 0x80000000U, 0xfffffffeU, 0x00000001U}}, // carry_in=1, 0xfffffffe+1+1 -> 0, carry_out=1
    }};

    for (const auto& vec : RegCases) {
        const u64 lo_sum = u64{vec[0]} + u64{vec[1]};
        const u64 carry_in = lo_sum >> 32;
        const u64 mid_sum = u64{vec[2]} + u64{vec[3]} + carry_in;
        const u32 expected_lo = static_cast<u32>(mid_sum);
        const u32 expected_hi = static_cast<u32>(mid_sum >> 32);

        const auto r0 = EvaluateCarryChain(reg_chain, vec);
        CHECK(r0.first == expected_lo);
        CHECK(r0.second == expected_hi);

        const auto r1 = EvaluateCarryChain(reg_chain_p1, vec);
        CHECK(r1.first == expected_lo);
        CHECK(r1.second == expected_hi);

        const auto r2 = EvaluateCarryChain(reg_chain_alias, vec);
        CHECK(r2.first == expected_lo);
        CHECK(r2.second == expected_hi);
    }

    // Chain 2 (0x810 immediate): IADD3 RZ, P0, R2, R3, RZ -> IADD3.X R12, P0, R4, 0x80000001, RZ, P0, !PT -> IADD3.X R13, RZ, RZ, P0
    constexpr u32 Imm = 0x80000001U;
    const std::array<Instruction, 3> imm_chain{{
        {{0x02ff7210, 0x00000003, 0x07f1e0ff, 0}},
        {{0x040c7810, Imm, 0x0071e4ff, 0}},
        {{0xff0d7210, 0x000000ff, 0x007fe4ff, 0}},
    }};

    constexpr std::array<std::array<u32, 4>, 4> ImmCases{{
        {{0x00000000U, 0x00000000U, 0x7ffffffeU, 0U}}, // carry_in=0, sum=0xffffffff, carry_out=0
        {{0xffffffffU, 0x00000001U, 0x7ffffffeU, 0U}}, // carry_in=1, sum=0x00000000, carry_out=1
        {{0x00000000U, 0x00000000U, 0x7fffffffU, 0U}}, // carry_in=0, sum=0x00000000, carry_out=1
        {{0xffffffffU, 0x00000001U, 0xffffffffU, 0U}}, // carry_in=1, sum=0x80000001, carry_out=1
    }};

    for (const auto& vec : ImmCases) {
        const u64 carry_in = (u64{vec[0]} + u64{vec[1]}) >> 32;
        const u64 mid_sum = u64{vec[2]} + u64{Imm} + carry_in;
        const auto res = EvaluateCarryChain(imm_chain, vec);
        CHECK(res.first == static_cast<u32>(mid_sum));
        CHECK(res.second == static_cast<u32>(mid_sum >> 32));
    }
}
} // namespace
