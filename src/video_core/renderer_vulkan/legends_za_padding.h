// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <utility>

#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "video_core/legends_za_upscale.h"

namespace Vulkan {

inline bool MaskLegendsZAPadding(Shader::IR::Program& program, u64 title, u64 hash) {
    namespace IR = Shader::IR;
    namespace ZA = VideoCommon::LegendsZA;
    const auto& buffers = program.info.storage_buffers_descriptors;
    if (title != ZA::ProgramId || hash != ZA::EncoderHash ||
        program.workgroup_size != std::array{256U, 1U, 1U} || buffers.size() != 8 ||
        buffers[0].cbuf_index != 0 || buffers[0].cbuf_offset != 0x160 || buffers[0].is_written ||
        buffers[0].indirect_offset != ~0U || buffers[0].count != 1) {
        return false;
    }
    std::array<std::pair<IR::Block*, IR::Inst*>, 6> loads;
    size_t count = 0;
    for (auto* block : program.blocks) {
        for (auto& inst : *block) {
            if (inst.GetOpcode() == IR::Opcode::LoadStorage128 && inst.Arg(0).IsImmediate() &&
                inst.Arg(0).U32() == 0) {
                if (count == loads.size()) {
                    return false;
                }
                loads[count++] = {block, &inst};
            }
        }
    }
    if (count != loads.size()) {
        return false;
    }
    constexpr u32 stride = 0x2800;
    constexpr u32 active_rows = 360;
    constexpr u32 allocated_rows = 384;
    for (auto [block, inst] : loads) {
        const auto pos = IR::Block::InstructionList::s_iterator_to(*inst);
        const IR::Value original{&*block->PrependNewInst(pos, *inst)};
        IR::IREmitter ir{*block, pos};
        const auto zero = ir.Imm32(0U);
        const auto matches = [&](u32 offset, u32 value) {
            return ir.IEqual(ir.GetCbuf(zero, ir.Imm32(offset)), ir.Imm32(value));
        };
        const IR::U32 relative{ir.ISub(IR::U32{inst->Arg(1)}, ir.Imm32(active_rows * stride))};
        auto mask = ir.ILessThan(relative, ir.Imm32((allocated_rows - active_rows) * stride), false);
        mask = ir.LogicalAnd(mask, matches(0x298, 16));
        mask = ir.LogicalAnd(mask, matches(0x29c, allocated_rows));
        mask = ir.LogicalAnd(mask, matches(0x2a0, 640));
        mask = ir.LogicalAnd(mask, matches(0x2a4, stride));
        mask = ir.LogicalAnd(mask, matches(0x1f0, allocated_rows * stride));
        mask = ir.LogicalAnd(mask, matches(0x2bc, 480));
        const auto lane = [&](size_t i) {
            return ir.Select(mask, zero, ir.CompositeExtract(original, i));
        };
        inst->ReplaceUsesWith(ir.CompositeConstruct(lane(0), lane(1), lane(2), lane(3)));
    }
    return true;
}

} // namespace Vulkan
