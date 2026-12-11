// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <optional>
#include <stdexcept>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/translate/impl/impl.h"
#include "shader_recompiler/ir_opt/passes.h"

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
