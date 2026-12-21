// SPDX-License-Identifier: GPL-2.0-or-later

#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"

namespace Shader::Backend::SPIRV {
namespace {
void MemoryBarrier(EmitContext& ctx, spv::Scope scope) {
    const auto semantics{
        spv::MemorySemanticsMask::AcquireRelease | spv::MemorySemanticsMask::UniformMemory |
        spv::MemorySemanticsMask::WorkgroupMemory | spv::MemorySemanticsMask::AtomicCounterMemory |
        spv::MemorySemanticsMask::ImageMemory};
    ctx.OpMemoryBarrier(ctx.Const(static_cast<u32>(scope)), ctx.BarrierSemantics(semantics));
}

/// The memory scope of a workgroup barrier. Vulkan allows the Workgroup memory scope in compute,
/// task and mesh programs; tessellation control programs would need the Vulkan memory model, and
/// the other stages have no workgroup. Elsewhere the device scope, which every stage allows,
/// orders at least as much.
spv::Scope WorkgroupMemoryScope(const EmitContext& ctx) {
    switch (ctx.stage) {
    case Stage::Compute:
    case Stage::Task:
    case Stage::Mesh:
        return spv::Scope::Workgroup;
    default:
        return spv::Scope::Device;
    }
}
} // Anonymous namespace

void EmitBarrier(EmitContext& ctx) {
    const Id workgroup{ctx.Const(static_cast<u32>(spv::Scope::Workgroup))};
    if (ctx.stage == Stage::TessellationControl && !ctx.requires_coherent_global_memory &&
        !ctx.requires_coherent_image_memory) {
        // A tessellation control program's barrier orders its outputs by itself: writes to Output
        // variables before it are visible to every invocation of the patch after it. With no
        // other memory to order, it needs no memory semantics, as glslang emits for barrier().
        const Id invocation{ctx.Const(static_cast<u32>(spv::Scope::Invocation))};
        ctx.OpControlBarrier(workgroup, invocation, ctx.u32_zero_value);
        return;
    }
    const Id memory{ctx.Const(static_cast<u32>(WorkgroupMemoryScope(ctx)))};
    ctx.OpControlBarrier(workgroup, memory, ctx.GuestBarrierSemantics());
}

void EmitWorkgroupMemoryBarrier(EmitContext& ctx) {
    MemoryBarrier(ctx, WorkgroupMemoryScope(ctx));
}

void EmitDeviceMemoryBarrier(EmitContext& ctx) {
    MemoryBarrier(ctx, spv::Scope::Device);
}

void EmitWarpSharedMemoryBarrier(EmitContext& ctx) {
    ctx.OpMemoryBarrier(ctx.Const(static_cast<u32>(spv::Scope::Subgroup)),
                        ctx.BarrierSemantics(spv::MemorySemanticsMask::AcquireRelease |
                                             spv::MemorySemanticsMask::WorkgroupMemory));
}

void EmitBarrierVoteInit(EmitContext& ctx, u32 offset) {
    const Id workgroup{ctx.Const(static_cast<u32>(spv::Scope::Workgroup))};
    ctx.OpAtomicExchange(ctx.U32[1], ctx.BarrierVoteWord(ctx.Const(offset)), workgroup,
                         ctx.u32_zero_value, ctx.u32_zero_value);
    ctx.OpControlBarrier(workgroup, workgroup,
                         ctx.BarrierSemantics(spv::MemorySemanticsMask::AcquireRelease |
                                              spv::MemorySemanticsMask::WorkgroupMemory));
}

void EmitBarrierVote(EmitContext& ctx, Id cond, u32 offset, u32 size) {
    const Id value{ctx.OpSelect(ctx.U32[1], cond, ctx.Const(1U), ctx.u32_zero_value)};
    ctx.OpFunctionCall(ctx.void_id, ctx.barrier_vote_func, ctx.Const(offset), ctx.Const(size),
                       value);
}

void EmitVotedBarrier(EmitContext& ctx, u32 offset, u32 size) {
    ctx.OpFunctionCall(ctx.void_id, ctx.voted_barrier_func, ctx.Const(offset), ctx.Const(size));
}

} // namespace Shader::Backend::SPIRV
