// SPDX-License-Identifier: GPL-2.0-or-later

#include "shader_recompiler/backend/glasm/emit_glasm_instructions.h"
#include "shader_recompiler/backend/glasm/glasm_emit_context.h"
#include "shader_recompiler/shader_info.h"

namespace Shader::Backend::GLASM {
namespace {
/// MEMBAR.CTA orders memory within a compute program's thread group. Other programs have no thread
/// group, and MEMBAR, which every program type has, orders at least as much.
const char* WorkgroupMemoryBarrier(const EmitContext& ctx) {
    return ctx.stage == Stage::Compute ? "MEMBAR.CTA;" : "MEMBAR;";
}
} // Anonymous namespace

void EmitBarrier(EmitContext& ctx) {
    if (ctx.info.requires_coherent_global_memory || ctx.info.requires_coherent_image_memory) {
        ctx.Add(WorkgroupMemoryBarrier(ctx));
    }
    ctx.Add("BAR;");
}

void EmitWorkgroupMemoryBarrier(EmitContext& ctx) {
    ctx.Add(WorkgroupMemoryBarrier(ctx));
}

void EmitDeviceMemoryBarrier(EmitContext& ctx) {
    ctx.Add("MEMBAR;");
}

void EmitWarpSharedMemoryBarrier(EmitContext& ctx) {
    ctx.Add("MEMBAR.CTA;");
}

} // namespace Shader::Backend::GLASM
