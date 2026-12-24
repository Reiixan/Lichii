// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <fmt/ranges.h>
#include "common/assert.h"
#include "common/bit_util.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "video_core/dirty_flags.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu.h"
#include "video_core/gpu_split.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/nx2_async_readback.h"
#include "video_core/nx2_cmdpage_diag.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/nx2_list_indirect.h"
#include "video_core/nx2_list_indirect_stats.h"
#include "video_core/nx2_list_macro_trace.h"
#include "video_core/nx2_mme_capture.h"
#include "video_core/nx2_perf.h"
#include "video_core/nx2_profile.h"
#include "video_core/nx2_render_view.h"
#include "video_core/query_cache/frame_trace.h"
#include "video_core/query_dma.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/textures/texture.h"
#ifdef ARCHITECTURE_x86_64
#include "video_core/macro_turing_jit.h"
#endif

namespace Tegra::Engines {

/// First register id that is actually a Macro call.
constexpr u32 MacroRegistersStart = 0xE00;

Maxwell3D::Maxwell3D(MemoryManager& memory_manager_)
    : draw_manager()
    , memory_manager{memory_manager_}
#ifdef ARCHITECTURE_x86_64
    , macro_engine(bool(Settings::values.disable_macro_jit))
#else
    , macro_engine(true)
#endif
    , upload_state{memory_manager, regs.upload}
{
    dirty.flags.flip();
    InitializeRegisterDefaults();
    reports_fast_draw_breaks = true;
    execution_mask.reset();
    for (size_t i = 0; i < execution_mask.size(); i++)
        execution_mask[i] = IsMethodExecutable(u32(i));
    fast_maxwell3d = !record_write_history &&
                     !trace_first_method_writes && !VideoCommon::Nx2Profile::Enabled();
}

Maxwell3D::~Maxwell3D() = default;

void Maxwell3D::BindRasterizer(VideoCore::RasterizerInterface* rasterizer_) {
    rasterizer = rasterizer_;
    upload_state.BindRasterizer(rasterizer_);
}

void Maxwell3D::InitializeRegisterDefaults() {
    // Initializes registers to their default values - what games expect them to be at boot. This is
    // for certain registers that may not be explicitly set by games.

    // Reset all registers to zero
    std::memset(&regs, 0, sizeof(regs));

    // Depth range near/far is not always set, but is expected to be the default 0.0f, 1.0f. This is
    // needed for ARMS.
    for (auto& viewport : regs.viewports) {
        viewport.depth_range_near = 0.0f;
        viewport.depth_range_far = 1.0f;
    }
    for (auto& viewport : regs.viewport_transform) {
        viewport.swizzle.x.Assign(Regs::ViewportSwizzle::PositiveX);
        viewport.swizzle.y.Assign(Regs::ViewportSwizzle::PositiveY);
        viewport.swizzle.z.Assign(Regs::ViewportSwizzle::PositiveZ);
        viewport.swizzle.w.Assign(Regs::ViewportSwizzle::PositiveW);
    }

    // Doom and Bomberman seems to use the uninitialized registers and just enable blend
    // so initialize blend registers with sane values
    regs.blend.color_op = Regs::Blend::Equation::Add_D3D;
    regs.blend.color_source = Regs::Blend::Factor::One_D3D;
    regs.blend.color_dest = Regs::Blend::Factor::Zero_D3D;
    regs.blend.alpha_op = Regs::Blend::Equation::Add_D3D;
    regs.blend.alpha_source = Regs::Blend::Factor::One_D3D;
    regs.blend.alpha_dest = Regs::Blend::Factor::Zero_D3D;
    for (auto& blend : regs.blend_per_target) {
        blend.color_op = Regs::Blend::Equation::Add_D3D;
        blend.color_source = Regs::Blend::Factor::One_D3D;
        blend.color_dest = Regs::Blend::Factor::Zero_D3D;
        blend.alpha_op = Regs::Blend::Equation::Add_D3D;
        blend.alpha_source = Regs::Blend::Factor::One_D3D;
        blend.alpha_dest = Regs::Blend::Factor::Zero_D3D;
    }
    regs.stencil_front_op.fail = Regs::StencilOp::Op::Keep_D3D;
    regs.stencil_front_op.zfail = Regs::StencilOp::Op::Keep_D3D;
    regs.stencil_front_op.zpass = Regs::StencilOp::Op::Keep_D3D;
    regs.stencil_front_op.func = Regs::ComparisonOp::Always_GL;
    regs.stencil_front_func_mask = 0xFFFFFFFF;
    regs.stencil_front_mask = 0xFFFFFFFF;
    regs.stencil_two_side_enable = 1;
    regs.stencil_back_op.fail = Regs::StencilOp::Op::Keep_D3D;
    regs.stencil_back_op.zfail = Regs::StencilOp::Op::Keep_D3D;
    regs.stencil_back_op.zpass = Regs::StencilOp::Op::Keep_D3D;
    regs.stencil_back_op.func = Regs::ComparisonOp::Always_GL;
    regs.stencil_back_func_mask = 0xFFFFFFFF;
    regs.stencil_back_mask = 0xFFFFFFFF;

    regs.depth_test_func = Regs::ComparisonOp::Always_GL;
    regs.gl_front_face = Regs::FrontFace::CounterClockWise;
    regs.gl_cull_face = Regs::CullFace::Back;

    // TODO(Rodrigo): Most games do not set a point size. I think this is a case of a
    // register carrying a default value. Assume it's OpenGL's default (1).
    regs.point_size = 1.0f;

    // TODO(bunnei): Some games do not initialize the color masks (e.g. Sonic Mania). Assuming a
    // default of enabled fixes rendering here.
    for (auto& color_mask : regs.color_mask) {
        color_mask.R.Assign(1);
        color_mask.G.Assign(1);
        color_mask.B.Assign(1);
        color_mask.A.Assign(1);
    }

    for (auto& format : regs.vertex_attrib_format) {
        format.constant.Assign(1);
    }

    // NVN games expect these values to be enabled at boot
    regs.rasterize_enable = 1;
    regs.color_target_mrt_enable = 1;
    regs.framebuffer_srgb = 1;
    regs.line_width_aliased = 1.0f;
    regs.line_width_smooth = 1.0f;
    regs.gl_front_face = Maxwell3D::Regs::FrontFace::ClockWise;
    regs.polygon_mode_back = Maxwell3D::Regs::PolygonMode::Fill;
    regs.polygon_mode_front = Maxwell3D::Regs::PolygonMode::Fill;
    regs.rt_layer.control.Assign(
        static_cast<u32>(Maxwell3D::Regs::RtLayer::Control::GeometryShaderSelectsLayer));

    shadow_state = regs;
}

bool Maxwell3D::IsMethodExecutable(u32 method) {
    if (method >= MacroRegistersStart) {
        return true;
    }
    switch (method) {
    case MAXWELL3D_REG_INDEX(draw.end):
    case MAXWELL3D_REG_INDEX(draw.begin):
    case MAXWELL3D_REG_INDEX(vertex_buffer.first):
    case MAXWELL3D_REG_INDEX(vertex_buffer.count):
    case MAXWELL3D_REG_INDEX(index_buffer.first):
    case MAXWELL3D_REG_INDEX(index_buffer.count):
    case MAXWELL3D_REG_INDEX(draw_inline_index):
    case MAXWELL3D_REG_INDEX(index_buffer32_subsequent):
    case MAXWELL3D_REG_INDEX(index_buffer16_subsequent):
    case MAXWELL3D_REG_INDEX(index_buffer8_subsequent):
    case MAXWELL3D_REG_INDEX(index_buffer32_first):
    case MAXWELL3D_REG_INDEX(index_buffer16_first):
    case MAXWELL3D_REG_INDEX(index_buffer8_first):
    case MAXWELL3D_REG_INDEX(inline_index_2x16.even):
    case MAXWELL3D_REG_INDEX(inline_index_4x8.index0):
    case MAXWELL3D_REG_INDEX(vertex_array_instance_first):
    case MAXWELL3D_REG_INDEX(vertex_array_instance_subsequent):
    case MAXWELL3D_REG_INDEX(inline_draw.index_count):
    case MAXWELL3D_REG_INDEX(inline_draw.vertex_count):
    case MAXWELL3D_REG_INDEX(draw_texture.src_y0):
    case RootTables::SelectMethod:
    case RootTables::LoadMethod:
    case MAXWELL3D_REG_INDEX(wait_for_idle):
    case MAXWELL3D_REG_INDEX(shadow_ram_control):
    case MAXWELL3D_REG_INDEX(load_mme.instruction_ptr):
    case MAXWELL3D_REG_INDEX(load_mme.instruction):
    case MAXWELL3D_REG_INDEX(load_mme.start_address):
    case MAXWELL3D_REG_INDEX(falcon[4]):
    case MAXWELL3D_REG_INDEX(const_buffer.buffer):
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 1:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 2:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 3:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 4:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 5:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 6:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 7:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 8:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 9:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 10:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 11:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 12:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 13:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 14:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 15:
    case MAXWELL3D_REG_INDEX(bind_groups[0].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[1].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[2].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[3].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[4].raw_config):
    case MAXWELL3D_REG_INDEX(topology_override):
    case MAXWELL3D_REG_INDEX(clear_surface):
    case MAXWELL3D_REG_INDEX(report_semaphore.query):
    case MAXWELL3D_REG_INDEX(render_enable.mode):
    case MAXWELL3D_REG_INDEX(clear_report_value):
    case MAXWELL3D_REG_INDEX(sync_info):
    case MAXWELL3D_REG_INDEX(launch_dma):
    case MAXWELL3D_REG_INDEX(inline_data):
    case MAXWELL3D_REG_INDEX(fragment_barrier):
    case MAXWELL3D_REG_INDEX(invalidate_texture_data_cache):
    case MAXWELL3D_REG_INDEX(tiled_cache_barrier):
        return true;
    default:
        return false;
    }
}

void Maxwell3D::ProcessMacro(Core::System& system, u32 method, const u32* base_start, u32 amount, bool is_last_call) {
    if (executing_macro == 0) {
        // A macro call must begin by writing the macro method's register, not its argument.
        ASSERT((method % 2) == 0 && "Can't start macro execution by writing to the ARGS register");
        executing_macro = method;
    }

    macro_segments.emplace_back(current_dma_segment, amount);
    current_macro_dirty |= current_dirty;
    current_dirty = false;

    // Nearly every call arrives whole in one method run (title 1 makes ~1,000,000 a second):
    // copy it to the stack instead of growing the parameter vector. Still a copy: the command
    // list is often guest memory read in place, which the guest may reuse while the macro runs
    // (and the macro memo stores the parameters after it ran). Only accurate GPU mode rewrites
    // the parameters in place (RefreshParameters), so it keeps the vector.
    // EDEN_NX2_MACRO_COPY=1: always use the vector (for comparisons).
    static const bool always_copy = std::getenv("EDEN_NX2_MACRO_COPY") != nullptr;
    if (is_last_call && macro_params.empty() && amount <= 64 && !always_copy &&
        !Settings::IsGPULevelHigh()) {
        std::array<u32, 64> parameters;
        std::copy_n(base_start, amount, parameters.begin());
        ConsumeSink(system);
        CallMacroMethod(system, executing_macro, std::span<const u32>{parameters.data(), amount});
        macro_segments.clear();
        current_macro_dirty = false;
        return;
    }
    macro_params.insert(macro_params.end(), base_start, base_start + amount);

    // Call the macro when there are no more parameters in the command buffer
    if (is_last_call) {
        ConsumeSink(system);
        CallMacroMethod(system, executing_macro, macro_params);
        macro_params.clear();
        macro_segments.clear();
        current_macro_dirty = false;
    }
}

void Maxwell3D::RefreshParametersImpl() {
    if (!Settings::IsGPULevelHigh()) {
        return;
    }
    size_t current_index = 0;
    for (auto& segment : macro_segments) {
        if (segment.first == 0) {
            current_index += segment.second;
            continue;
        }
        memory_manager.ReadBlock(segment.first, &macro_params[current_index],
                                 sizeof(u32) * segment.second);
        current_index += segment.second;
    }
}

u32 Maxwell3D::GetMaxCurrentVertices() {
    u32 num_vertices = 0;
    for (size_t index = 0; index < Regs::NumVertexArrays; ++index) {
        const auto& array = regs.vertex_streams[index];
        if (array.enable == 0) {
            continue;
        }
        const auto& attribute = regs.vertex_attrib_format[index];
        if (attribute.constant) {
            num_vertices = (std::max)(num_vertices, 1U);
            continue;
        }
        const auto& limit = regs.vertex_stream_limits[index];
        const GPUVAddr gpu_addr_begin = array.Address();
        const GPUVAddr gpu_addr_end = limit.Address() + 1;
        const u64 stream_size = GetNativeMacroEngine().native_turing
                                    ? regs.NativeVertexStreamSize(index)
                                    : gpu_addr_end - gpu_addr_begin;
        const u32 address_size = static_cast<u32>((std::min<u64>)(stream_size, (std::numeric_limits<u32>::max)()));
        num_vertices = (std::max)(
            num_vertices, address_size / (std::max)(attribute.SizeInBytes(), array.stride.Value()));
        break;
    }
    return num_vertices;
}

size_t Maxwell3D::EstimateIndexBufferSize() {
    GPUVAddr start_address = regs.index_buffer.StartAddress();
    GPUVAddr end_address = regs.index_buffer.EndAddress();
    auto const byte_size = regs.index_buffer.FormatSizeInBytes();
    auto const max_size = 1ull << (byte_size * CHAR_BIT);
    auto const upper_cap = GetMaxCurrentVertices() * 4 * byte_size;
    auto const lower_cap = std::min<size_t>(size_t(end_address - start_address), upper_cap);
    return std::min<size_t>(memory_manager.GetMemoryLayoutSize(start_address, byte_size * max_size) / byte_size, lower_cap);
}

void Maxwell3D::ConsumeSinkImpl(Core::System& system) {
    if (front_macros && !VideoCommon::GpuSplit::OnBackThread()) {
        ReleaseFront();
    }
    const auto control = shadow_state.shadow_ram_control;
    // Sunk methods are state writes only (not in execution_mask): skip unchanged values, as
    // CallMethod does.
    const bool skip_same = SkipSameValueWrites();
    const auto process = [&](u32 method, u32 value) {
        if (!skip_same || regs.reg_array[method] != value) {
            ProcessDirtyRegisters(method, value);
        }
    };
    if (control == Regs::ShadowRamControl::Track || control == Regs::ShadowRamControl::TrackWithFilter) {
        for (auto [method, value] : method_sink) {
            shadow_state.reg_array[method] = value;
            process(method, value);
        }
    } else if (control == Regs::ShadowRamControl::Replay) {
        for (auto [method, value] : method_sink)
            process(method, shadow_state.reg_array[method]);
    } else {
        for (auto [method, value] : method_sink)
            process(method, value);
    }
    method_sink.clear();
}

namespace {

std::array<u8, Maxwell3D::Regs::NUM_REGS> MakeFastDrawParamTable() {
    using Regs = Maxwell3D::Regs;
    using Bit = VideoCommon::Nx2FastDraw::DynamicStateBit;
    std::array<u8, Regs::NUM_REGS> table{};
    const auto mark = [&](u32 begin, u32 count, u8 bit) {
        for (u32 i = 0; i < count; ++i) {
            table[begin + i] |= bit;
        }
    };

    for (u32 m = 0; m < Regs::NUM_REGS; ++m) {
        if (Maxwell3D::DrawManager::IsInstanceLoopMethod(m) ||
            Maxwell3D::IsFastDrawDeltaMethod(m) || Maxwell3D::IsFastDrawQueryMethod(m)) {
            table[m] |= Bit::Always;
        }
    }
    for (const size_t m : {
             MAXWELL3D_REG_INDEX(const_buffer.size),
             MAXWELL3D_REG_INDEX(const_buffer.address_high),
             MAXWELL3D_REG_INDEX(const_buffer.address_low),
             MAXWELL3D_REG_INDEX(const_buffer.offset),
             MAXWELL3D_REG_INDEX(global_base_vertex_index),
             MAXWELL3D_REG_INDEX(global_base_instance_index),
             MAXWELL3D_REG_INDEX(vertex_id_base),
             MAXWELL3D_REG_INDEX(index_buffer.start_addr_high),
             MAXWELL3D_REG_INDEX(index_buffer.start_addr_low),
             MAXWELL3D_REG_INDEX(index_buffer.limit_addr_high),
             MAXWELL3D_REG_INDEX(index_buffer.limit_addr_low),
             MAXWELL3D_REG_INDEX(index_buffer.format),
             MAXWELL3D_REG_INDEX(inline_draw.mode),
             MAXWELL3D_REG_INDEX(inline_draw.instance_count),
             MAXWELL3D_REG_INDEX(inline_draw.index_first),
             MAXWELL3D_REG_INDEX(inline_draw.index_count),
             MAXWELL3D_REG_INDEX(inline_draw.vertex_first),
             MAXWELL3D_REG_INDEX(inline_draw.vertex_count),
             // MME DMA address/RAM/triggers (FrontDma* / macro.cpp only; flushes break on their own).
             size_t{0x154},
             size_t{0x155},
             size_t{0x156},
             size_t{0x157},
             size_t{0x158},
             size_t{0x159},
             size_t{0x15a},
             size_t{0x15b},
             size_t{0x15c},
         }) {
        table[m] |= Bit::Always;
    }
    // Unread registers that never affect pipeline keys or draw state.
    mark(MAXWELL3D_REG_INDEX(const_color_rendering),
         sizeof(Regs::const_color_rendering) / sizeof(u32), Bit::Always);
    constexpr u32 pipeline_words = sizeof(Regs::Pipeline) / sizeof(u32);
    constexpr u32 reserved_a_word = offsetof(Regs::Pipeline, reservedA) / sizeof(u32);
    constexpr u32 register_count_word = offsetof(Regs::Pipeline, register_count) / sizeof(u32);
    constexpr u32 binding_group_word = offsetof(Regs::Pipeline, binding_group) / sizeof(u32);
    constexpr u32 reserved_word = offsetof(Regs::Pipeline, reserved) / sizeof(u32);
    for (u32 i = 0; i < Regs::MaxShaderProgram; ++i) {
        const u32 base = MAXWELL3D_REG_INDEX(pipelines) + i * pipeline_words;
        table[base + reserved_a_word] |= Bit::Always;
        table[base + register_count_word] |= Bit::Always;
        table[base + binding_group_word] |= Bit::Always;
        table[base + reserved_word + 2] |= Bit::Always;
        table[base + reserved_word + 3] |= Bit::Always;
    }

    // Vertex buffers (address/size/limit always; stride/enable/divisor when dynamic).
    constexpr u32 streams = MAXWELL3D_REG_INDEX(vertex_streams);
    constexpr u32 stream_words = sizeof(Regs::VertexStream) / sizeof(u32);
    for (u32 i = 0; i < Regs::NumVertexArrays; ++i) {
        const u32 base = streams + i * stream_words;
        table[base + 1] |= Bit::Always;
        table[base + 2] |= Bit::Always;
        table[base + 0] |= Bit::VertexStreams;
        table[base + 3] |= Bit::VertexStreams;
    }
    mark(0x600 / sizeof(u32), Regs::NumVertexArrays * 2, Bit::Always);
    mark(MAXWELL3D_REG_INDEX(vertex_stream_limits),
         Regs::NumVertexArrays * (sizeof(Regs::VertexStreamLimit) / sizeof(u32)), Bit::Always);
    mark(MAXWELL3D_REG_INDEX(vertex_attrib_format), Regs::NumVertexAttributes, Bit::VertexInput);

    // Core Vulkan dynamic states (never in FixedPipelineState; updated in UpdateDynamicStates).
    mark(MAXWELL3D_REG_INDEX(viewports), sizeof(Regs::viewports) / sizeof(u32), Bit::Core);
    constexpr u32 vp_xform = MAXWELL3D_REG_INDEX(viewport_transform);
    constexpr u32 vp_xform_words = sizeof(Regs::ViewportTransform) / sizeof(u32);
    for (u32 i = 0; i < Regs::NumViewports; ++i) {
        // Words 0..5 are scale/translate; word 6 (swizzle) is in FixedPipelineState.
        mark(vp_xform + i * vp_xform_words, 6, Bit::Core);
    }
    mark(MAXWELL3D_REG_INDEX(scissor_test), sizeof(Regs::scissor_test) / sizeof(u32), Bit::Core);
    mark(MAXWELL3D_REG_INDEX(blend_color), sizeof(Regs::blend_color) / sizeof(u32), Bit::Core);
    for (const size_t m : {
             MAXWELL3D_REG_INDEX(viewport_scale_offset_enabled),
             MAXWELL3D_REG_INDEX(depth_bias),
             MAXWELL3D_REG_INDEX(depth_bias_clamp),
             MAXWELL3D_REG_INDEX(slope_scale_depth_bias),
             MAXWELL3D_REG_INDEX(stencil_front_ref),
             MAXWELL3D_REG_INDEX(stencil_front_mask),
             MAXWELL3D_REG_INDEX(stencil_front_func_mask),
             MAXWELL3D_REG_INDEX(stencil_back_ref),
             MAXWELL3D_REG_INDEX(stencil_back_mask),
             MAXWELL3D_REG_INDEX(stencil_back_func_mask),
             MAXWELL3D_REG_INDEX(line_width_smooth),
             MAXWELL3D_REG_INDEX(line_width_aliased),
         }) {
        table[m] |= Bit::Core;
    }

    // VK_EXT_extended_dynamic_state (DynamicState::Refresh skipped when supported).
    mark(MAXWELL3D_REG_INDEX(stencil_front_op), sizeof(Regs::stencil_front_op) / sizeof(u32),
         Bit::Ext1);
    mark(MAXWELL3D_REG_INDEX(stencil_back_op), sizeof(Regs::stencil_back_op) / sizeof(u32),
         Bit::Ext1);
    for (const size_t m : {
             MAXWELL3D_REG_INDEX(gl_cull_face),
             MAXWELL3D_REG_INDEX(gl_cull_test_enabled),
             MAXWELL3D_REG_INDEX(gl_front_face),
             MAXWELL3D_REG_INDEX(depth_test_enable),
             MAXWELL3D_REG_INDEX(depth_write_enabled),
             MAXWELL3D_REG_INDEX(depth_test_func),
             MAXWELL3D_REG_INDEX(depth_bounds_enable),
             MAXWELL3D_REG_INDEX(stencil_enable),
             MAXWELL3D_REG_INDEX(stencil_two_side_enable),
         }) {
        table[m] |= Bit::Ext1;
    }

    // VK_EXT_extended_dynamic_state2 (Refresh2 skipped when supported).
    for (const size_t m : {
             MAXWELL3D_REG_INDEX(rasterize_enable),
             MAXWELL3D_REG_INDEX(primitive_restart.enabled),
             MAXWELL3D_REG_INDEX(polygon_offset_point_enable),
             MAXWELL3D_REG_INDEX(polygon_offset_line_enable),
             MAXWELL3D_REG_INDEX(polygon_offset_fill_enable),
         }) {
        table[m] |= Bit::Ext2;
    }

    // VK_EXT_extended_dynamic_state3 blending (dual-source blend checked in TakeReusableDraw).
    mark(MAXWELL3D_REG_INDEX(color_mask), sizeof(Regs::color_mask) / sizeof(u32), Bit::Ext3Blend);
    mark(MAXWELL3D_REG_INDEX(blend), sizeof(Regs::blend) / sizeof(u32), Bit::Ext3Blend);
    mark(MAXWELL3D_REG_INDEX(blend_per_target),
         Regs::NumRenderTargets * (sizeof(Regs::BlendPerTarget) / sizeof(u32)), Bit::Ext3Blend);
    table[MAXWELL3D_REG_INDEX(color_mask_common)] |= Bit::Ext3Blend;
    table[MAXWELL3D_REG_INDEX(blend_per_target_enabled)] |= Bit::Ext3Blend;

    return table;
}

} // Anonymous namespace

const std::array<u8, Maxwell3D::Regs::NUM_REGS> Maxwell3D::kFastDrawParamTable =
    MakeFastDrawParamTable();

bool Maxwell3D::IsFastDrawQueryMethod(u32 method) {
    constexpr u32 report_begin = MAXWELL3D_REG_INDEX(report_semaphore.address_high);
    constexpr u32 report_end = MAXWELL3D_REG_INDEX(report_semaphore.query);
    if (method >= report_begin && method <= report_end) {
        return true;
    }
    // Neither is in what a delta draw keeps: the draw manager asks ShouldExecute for every draw,
    // every draw resumes the counters and host conditional rendering (NotifySegment,
    // CounterEnable), and a resolve that leaves the render pass ends the delta chain there.
    // Upstream's set only: Rei's wider one (all of render_enable and report_semaphore) left a
    // Forest Temple wall undrawn from one camera angle once build-366 came in (Ocarina's occlusion
    // culling read a stale result), for no measured frame rate gain.
    return method == MAXWELL3D_REG_INDEX(clear_report_value) ||
           method == MAXWELL3D_REG_INDEX(render_enable.mode);
}

bool Maxwell3D::IsFastDrawVertexFormat(u32 method) {
    // With dynamic vertex input only each attribute's type class is in the pipeline key, which
    // the reusable draw compares (TakeReusableDraw); the rest is recorded for every draw.
    constexpr u32 formats = MAXWELL3D_REG_INDEX(vertex_attrib_format);
    return VideoCommon::Nx2FastDraw::g_dynamic_vertex_input.load(std::memory_order_relaxed) &&
           method >= formats && method < formats + Regs::NumVertexAttributes;
}

// Whether `method` is a vertex stream register the draw binds again on both paths: its address,
// size and limit, and its stride and enable word where strides are dynamic state.

bool Maxwell3D::IsFastDrawVertexBuffer(u32 method) {
    constexpr u32 streams = MAXWELL3D_REG_INDEX(vertex_streams);
    constexpr u32 stream_words = sizeof(Regs::VertexStream) / sizeof(u32);
    if (method >= streams && method < streams + Regs::NumVertexArrays * stream_words) {
        // address_high and address_low; stride, enable and frequency where they are dynamic.
        const u32 word = (method - streams) % stream_words;
        return word == 1 || word == 2 ||
               VideoCommon::Nx2FastDraw::g_dynamic_vertex_streams.load(std::memory_order_relaxed);
    }
    constexpr u32 sizes = 0x600 / sizeof(u32); // SET_VERTEX_STREAM_SIZE_A/B (NativeVertexStreamSize)
    constexpr u32 limits = MAXWELL3D_REG_INDEX(vertex_stream_limits);
    constexpr u32 limit_words = sizeof(Regs::VertexStreamLimit) / sizeof(u32);
    return (method >= sizes && method < sizes + Regs::NumVertexArrays * 2) ||
           (method >= limits && method < limits + Regs::NumVertexArrays * limit_words);
}

// Ocarina of Time rewrites vertex attribute formats between most draws (~21,000 a second in
// Castle Town, attributes 1, 6, 8, 9 and 12-14), each of which sent the next draw to a full
// resolve. Under dynamic vertex input the pipeline keys an attribute by its type class alone, and
// the draw sets the formats again on both paths, so a write that keeps the class is a parameter.
bool Maxwell3D::IsFastDrawAttributeFormat(u32 method, u32 previous, u32 value) {
    constexpr u32 formats = MAXWELL3D_REG_INDEX(vertex_attrib_format);
    namespace FastDraw = VideoCommon::Nx2FastDraw;
    return method - formats < Regs::NumVertexAttributes &&
           FastDraw::g_dynamic_vertex_input.load(std::memory_order_relaxed) &&
           FastDraw::AttributeKeyBits(previous) == FastDraw::AttributeKeyBits(value);
}

bool Maxwell3D::IsFastDrawDeltaMethod(u32 method) {
    constexpr u32 cb_data = MAXWELL3D_REG_INDEX(const_buffer.buffer);
    if (method >= cb_data && method < cb_data + Regs::NumCBData) {
        return true;
    }
    switch (method) {
    case MAXWELL3D_REG_INDEX(bind_groups[0].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[1].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[2].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[3].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[4].raw_config):
        return true;
    default:
        return false;
    }
}

// Runs what a write to `method` does besides storing the register (draws, clears, queries,
// uploads, macros), and ends the fast draw chain unless the method cannot change a draw.
void Maxwell3D::ProcessMethodCall(u32 method, u32 argument, u32 nonshadow_argument, bool is_last_call) {
    if (!DrawManager::IsInstanceLoopMethod(method) && !IsFastDrawDeltaMethod(method) &&
        !IsFastDrawQueryMethod(method)) {
        VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Method, method);
    }
    if (GetNativeMacroEngine().native_turing && method == MAXWELL3D_REG_INDEX(clear_surface)) {
        LOG_DEBUG(HW_GPU, "Native GPU surface clear: value={:#x}", argument);
    }
    switch (method) {
    case RootTables::SelectMethod:
        root_tables.selected = argument & 7;
        root_tables.offset = (argument >> 8) & 0xff;
        return;
    case RootTables::LoadMethod:
        if (root_tables.offset < 256 && root_tables.offset % 4 == 0) {
            u32& dst = root_tables.tables[root_tables.selected][root_tables.offset / 4];
            if (dst != argument) {
                dst = argument;
                ++root_tables.serial;
            }
            root_tables.loaded = true;
        }
        root_tables.offset += 4;
        return;
    case MAXWELL3D_REG_INDEX(wait_for_idle):
        return rasterizer->WaitForIdle();
    case MAXWELL3D_REG_INDEX(shadow_ram_control):
        shadow_state.shadow_ram_control = static_cast<Regs::ShadowRamControl>(nonshadow_argument);
        return;
    // With macros on the split GPU thread's front (FrontWrite), the front loads and binds them.
    case MAXWELL3D_REG_INDEX(load_mme.instruction_ptr):
        if (front_macros) return;
        return GetNativeMacroEngine().ClearCode(regs.load_mme.instruction_ptr);
    case MAXWELL3D_REG_INDEX(load_mme.instruction):
        if (front_macros) return;
        return GetNativeMacroEngine().AddCode(regs.load_mme.instruction_ptr, argument);
    case MAXWELL3D_REG_INDEX(load_mme.start_address):
        if (front_macros) {
            ++regs.load_mme.start_address_ptr;
            return;
        }
        return ProcessMacroBind(argument);
    case MAXWELL3D_REG_INDEX(falcon[4]):
        return ProcessFirmwareCall4();
    case MAXWELL3D_REG_INDEX(const_buffer.buffer):
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 1:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 2:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 3:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 4:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 5:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 6:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 7:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 8:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 9:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 10:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 11:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 12:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 13:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 14:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 15:
        return ProcessCBData(argument);
    case MAXWELL3D_REG_INDEX(bind_groups[0].raw_config):
        return ProcessCBBind(0);
    case MAXWELL3D_REG_INDEX(bind_groups[1].raw_config):
        return ProcessCBBind(1);
    case MAXWELL3D_REG_INDEX(bind_groups[2].raw_config):
        return ProcessCBBind(2);
    case MAXWELL3D_REG_INDEX(bind_groups[3].raw_config):
        return ProcessCBBind(3);
    case MAXWELL3D_REG_INDEX(bind_groups[4].raw_config):
        return ProcessCBBind(4);
    case MAXWELL3D_REG_INDEX(report_semaphore.query):
        return ProcessQueryGet();
    case MAXWELL3D_REG_INDEX(render_enable.mode):
        return ProcessQueryCondition();
    case MAXWELL3D_REG_INDEX(clear_report_value):
        return ProcessCounterReset();
    case MAXWELL3D_REG_INDEX(sync_info):
        return ProcessSyncPoint();
    case MAXWELL3D_REG_INDEX(launch_dma):
        return upload_state.ProcessExec(regs.launch_dma.memory_layout.Value() == Regs::LaunchDMA::Layout::Pitch);
    case MAXWELL3D_REG_INDEX(inline_data):
        upload_state.ProcessData(argument, is_last_call);
        return;
    case MAXWELL3D_REG_INDEX(fragment_barrier):
        return rasterizer->FragmentBarrier();
    case MAXWELL3D_REG_INDEX(invalidate_texture_data_cache):
        rasterizer->InvalidateGPUCache();
        return rasterizer->WaitForIdle();
    case MAXWELL3D_REG_INDEX(tiled_cache_barrier):
        return rasterizer->TiledCacheBarrier();
    default:
        draw_manager.ProcessMethodCall(*this, method, argument);
        break;
    }
}

void Maxwell3D::CallMacroMethod(Core::System& system, u32 method, std::span<const u32> parameters) {
    // Reset the current macro.
    executing_macro = 0;

    // Lookup the macro offset
    const u32 entry =
        ((method - MacroRegistersStart) >> 1) % static_cast<u32>(GetNativeMacroPositions().size());

    // Execute the current macro.
    GetNativeMacroEngine().Execute(system, *this, GetNativeMacroPositions()[entry], parameters);
    draw_manager.DrawDeferred(*this);
}

void Maxwell3D::TraceFirstMethodWrite(u32 method, u32 argument) {
    static std::array<bool, Regs::NUM_REGS> seen{};
    if (method < seen.size() && !seen[method]) {
        seen[method] = true;
        LOG_INFO(HW_GPU, "3D method first write: {:#x} (byte {:#x}) = {:#x}", method, method * 4, argument);
    }
}

void Maxwell3D::CallMethod(Core::System& system, u32 method, u32 method_argument, bool is_last_call) {
    if (front_macros && !VideoCommon::GpuSplit::OnBackThread()) {
        ReleaseFront();
    }
    // About half of the split back's 3D writes (~5 million a second in Ocarina of Time) are state
    // registers: CallMethodFast's state write, here without the calls to it. A register not in
    // execution_mask is not SET_SHADOW_RAM_CONTROL either (CallMethodSlow's). The verify switch
    // takes the longer path below; the profile, the write history and the first-write trace
    // leave fast_maxwell3d off.
    if (fast_maxwell3d && executing_macro == 0 && method < MacroRegistersStart &&
        !execution_mask[method] && !perf_verify) {
        return WriteStateRegister(method, method_argument);
    }
    if (!fast_maxwell3d || executing_macro != 0 || method >= MacroRegistersStart ||
        method == MAXWELL3D_REG_INDEX(shadow_ram_control)) {
        return CallMethodSlow(system, method, method_argument, is_last_call);
    }
    if (perf_verify) {
        return VerifyCallMethod(system, method, method_argument, is_last_call);
    }
    CallMethodFast(method, method_argument, is_last_call);
}

namespace {

// Executable methods the draw manager does nothing for (ProcessDirtyRegisters is all they do).
bool IsStoreOnlyExecutable(u32 method) {
    switch (method) {
    case MAXWELL3D_REG_INDEX(vertex_buffer.first):
    case MAXWELL3D_REG_INDEX(vertex_buffer.count):
    case MAXWELL3D_REG_INDEX(index_buffer.first):
    case MAXWELL3D_REG_INDEX(topology_override):
        return true;
    default:
        return false;
    }
}

} // Anonymous namespace

// CallMethodSlow without the checks that cannot apply (CallMethod): no macro collects parameters,
// no write history, trace or profile, not a macro call or SET_SHADOW_RAM_CONTROL. The hot
// executable methods go straight to their handler.
void Maxwell3D::CallMethodBackExecutable(Core::System& system, u32 method, u32 method_argument,
                                         bool is_last_call) {
    if (executing_macro == 0 && method < MacroRegistersStart && !perf_verify &&
        method != MAXWELL3D_REG_INDEX(shadow_ram_control)) {
        CallMethodFastExecutable(method, method_argument, is_last_call);
        return;
    }
    CallMethod(system, method, method_argument, is_last_call);
}

void Maxwell3D::CallMethodFast(u32 method, u32 method_argument, bool is_last_call) {
    if (!execution_mask[method]) {
        return WriteStateRegister(method, method_argument);
    }
    CallMethodFastExecutable(method, method_argument, is_last_call);
}

void Maxwell3D::CallMethodFastExecutable(u32 method, u32 method_argument, bool is_last_call) {
    const u32 argument = ProcessShadowRam(method, method_argument);
    ProcessDirtyRegisters(method, argument);
    constexpr u32 cb_data = MAXWELL3D_REG_INDEX(const_buffer.buffer);
    if (method - cb_data < 16) {
        return ProcessCBData(argument);
    }
    switch (method) {
    case MAXWELL3D_REG_INDEX(draw.begin):
        return draw_manager.DrawBegin(*this);
    case MAXWELL3D_REG_INDEX(draw.end):
        return draw_manager.DrawEnd(*this);
    case MAXWELL3D_REG_INDEX(vertex_buffer.first):
    case MAXWELL3D_REG_INDEX(vertex_buffer.count):
    case MAXWELL3D_REG_INDEX(index_buffer.first):
    case MAXWELL3D_REG_INDEX(topology_override):
        return;
    case MAXWELL3D_REG_INDEX(bind_groups[0].raw_config):
        return ProcessCBBind(0);
    case MAXWELL3D_REG_INDEX(bind_groups[1].raw_config):
        return ProcessCBBind(1);
    case MAXWELL3D_REG_INDEX(bind_groups[2].raw_config):
        return ProcessCBBind(2);
    case MAXWELL3D_REG_INDEX(bind_groups[3].raw_config):
        return ProcessCBBind(3);
    case MAXWELL3D_REG_INDEX(bind_groups[4].raw_config):
        return ProcessCBBind(4);
    default:
        return ProcessMethodCall(method, argument, method_argument, is_last_call);
    }
}

void Maxwell3D::VerifyCallMethod(Core::System& system, u32 method, u32 method_argument,
                                 bool is_last_call) {
    // Only register writes can run twice: handlers draw, upload and bind, and a deferred draw
    // ProcessDirtyRegisters may issue is a draw too.
    if ((execution_mask[method] && !IsStoreOnlyExecutable(method)) ||
        draw_manager.HasDeferredDraw()) {
        return CallMethodSlow(system, method, method_argument, is_last_call);
    }
    const u32 reg = regs.reg_array[method];
    const u32 shadow = shadow_state.reg_array[method];
    const DirtyState::Flags flags = dirty.flags;
    CallMethodFast(method, method_argument, is_last_call);
    const u32 fast_reg = regs.reg_array[method];
    const u32 fast_shadow = shadow_state.reg_array[method];
    const DirtyState::Flags fast_flags = dirty.flags;
    regs.reg_array[method] = reg;
    shadow_state.reg_array[method] = shadow;
    dirty.flags = flags;
    CallMethodSlow(system, method, method_argument, is_last_call);
    if (fast_reg == regs.reg_array[method] && fast_shadow == shadow_state.reg_array[method] &&
        fast_flags == dirty.flags) {
        return;
    }
    static std::atomic<u32> reports{};
    if (reports.fetch_add(1, std::memory_order_relaxed) >= 64) {
        return;
    }
    std::string flag_differences;
    const DirtyState::Flags differing = fast_flags ^ dirty.flags;
    for (size_t i = 0; i < differing.size(); ++i) {
        if (differing[i]) {
            flag_differences += fmt::format(" {}={}", i, fast_flags[i] ? 1 : 0);
        }
    }
    LOG_ERROR(HW_GPU,
              "Nx2Perf method: {:#x} = {:#x}: register {:#x} (old {:#x}), shadow {:#x} (old {:#x}), "
              "fast dirty flags differ:{}",
              method, method_argument, fast_reg, regs.reg_array[method], fast_shadow,
              shadow_state.reg_array[method], flag_differences);
}

void Maxwell3D::CallConstBufferWords(Core::System& system, const u32* methods,
                                     const u32* arguments, u32 count) {
    const u32 offset = regs.const_buffer.offset;
    const u64 bytes = u64{count} * sizeof(u32);
    const GPUVAddr address = regs.const_buffer.Address();
    // Keep per-word translation across device pages and per-word clipping at buffer limits.
    if (!fast_maxwell3d || executing_macro != 0 || address == 0 ||
        offset > regs.const_buffer.size || bytes > regs.const_buffer.size - offset ||
        bytes > Core::DEVICE_PAGESIZE - ((address + offset) & Core::DEVICE_PAGEMASK)) {
        for (u32 i = 0; i < count; ++i) {
            CallMethod(system, methods[i], arguments[i], true);
        }
        return;
    }
    std::array<u32, 64> replay_values;
    const bool replay = shadow_state.shadow_ram_control == Regs::ShadowRamControl::Replay;
    const u32* src_values = arguments;
    if (replay) {
        for (u32 i = 0; i < count; ++i) {
            replay_values[i] = shadow_state.reg_array[methods[i]];
        }
        src_values = replay_values.data();
    }
    if (perf_verify) {
        for (u32 i = 0; i < count; ++i) {
            CallMethod(system, methods[i], arguments[i], true);
        }
        std::array<u32, 64> written;
        const bool mapped = memory_manager.IsFullyMappedRange(address + offset, bytes);
        if (mapped) {
            memory_manager.ReadBlockUnsafe(address + offset, written.data(), bytes);
        }
        if (regs.const_buffer.offset != offset + bytes ||
            (mapped && std::memcmp(written.data(), src_values, bytes) != 0)) {
            static std::atomic<u32> reports{};
            if (reports.fetch_add(1, std::memory_order_relaxed) < 64) {
                LOG_ERROR(HW_GPU,
                          "Nx2Perf method: {} constant buffer words at {:#x}+{:#x}: offset {:#x}, "
                          "expected {:#x}, memory {}",
                          count, address, offset, regs.const_buffer.offset, offset + bytes,
                          mapped && std::memcmp(written.data(), src_values, bytes) != 0
                              ? "differs"
                              : "matches");
            }
        }
        return;
    }
    // As CallMethodFast for each word: the first may issue a deferred draw, before any upload.
    if (draw_manager.HasDeferredDraw()) {
        draw_manager.DrawDeferred(*this, true);
    }
    const auto control = shadow_state.shadow_ram_control;
    const bool tracked =
        control == Regs::ShadowRamControl::Track || control == Regs::ShadowRamControl::TrackWithFilter;
    if (tracked) {
        for (u32 i = 0; i < count; ++i) {
            const u32 m = methods[i];
            regs.reg_array[m] = src_values[i];
            shadow_state.reg_array[m] = arguments[i];
            dirty.flags[dirty.tables[0][m]] = true;
            dirty.flags[dirty.tables[1][m]] = true;
        }
    } else {
        for (u32 i = 0; i < count; ++i) {
            const u32 m = methods[i];
            regs.reg_array[m] = src_values[i];
            dirty.flags[dirty.tables[0][m]] = true;
            dirty.flags[dirty.tables[1][m]] = true;
        }
    }
    if (!WriteBoundConstantBuffer(offset, src_values, static_cast<u32>(bytes))) {
        if (VideoCommon::Nx2FastDraw::UniformDeltaEnabled()) {
            NoteFastDrawConstantData(address + offset, address + offset + bytes);
        }
        memory_manager.WriteWordsCached(address + offset, src_values, count);
    }
    regs.const_buffer.offset += static_cast<u32>(bytes);
}

void Maxwell3D::WriteStateRegisters(Core::System& system, std::span<const u64, 4> flags,
                                    std::span<const u64> writes, u32 last_break) {
    ConsumeSink(system);
    // The front sends only writes that change its copy of the register, which is the back's but
    // for registers the back changes itself: each normally changes the register here too, and is
    // then all CallMethod would do for it. Otherwise, and where CallMethod takes other paths,
    // the writes go one by one.
    bool changes = fast_maxwell3d && executing_macro == 0 && !perf_verify &&
                   SkipSameValueWrites() &&
                   shadow_state.shadow_ram_control != Regs::ShadowRamControl::Replay &&
                   !draw_manager.HasDeferredDraw();
    u32* const reg_array = regs.reg_array.data();
    const u64* const write_data = writes.data();
    const size_t write_count = writes.size();
    const auto control = shadow_state.shadow_ram_control;
    const bool tracked =
        control == Regs::ShadowRamControl::Track || control == Regs::ShadowRamControl::TrackWithFilter;
    auto* const rv = render_view_writes.get();
    if (!reg_block_verify && changes && tracked && rv != nullptr) [[likely]] {
        u32* const shadow_array = shadow_state.reg_array.data();
        u64 words_mask = rv->DirtyWordsMask();
        u64 key = rv->KeyDirty();
        size_t i = 0;
        for (; i < write_count; ++i) {
            const u64 w = write_data[i];
            const u32 method = static_cast<u32>(w);
            const u32 value = static_cast<u32>(w >> 32);
            if (reg_array[method] == value) [[unlikely]] {
                break;
            }
            reg_array[method] = value;
            shadow_array[method] = value;
            rv->NoteUncheckedInto(method, words_mask, key);
        }
        rv->CommitNoted(words_mask, key);
        if (i < write_count) [[unlikely]] {
            if (i != 0) {
                for (size_t j = 0; j < i; ++j) {
                    const u32 method = static_cast<u32>(write_data[j]);
                    dirty.flags[dirty.tables[0][method]] = true;
                    dirty.flags[dirty.tables[1][method]] = true;
                }
                if (last_break != NoBreak && VideoCommon::Nx2FastDraw::Enabled()) {
                    VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Register,
                                                    last_break);
                }
            }
            for (; i < write_count; ++i) {
                const u64 rem = write_data[i];
                CallMethod(system, static_cast<u32>(rem), static_cast<u32>(rem >> 32), true);
            }
            return;
        }
    } else {
        for (size_t i = 0; changes && i < write_count; ++i) {
            const u64 w = write_data[i];
            changes = reg_array[static_cast<u32>(w)] != static_cast<u32>(w >> 32);
        }
        if (reg_block_verify) [[unlikely]] {
            return VerifyStateRegisters(system, flags, writes, last_break, changes);
        }
        if (!changes) [[unlikely]] {
            for (const u64 write : writes) {
                CallMethod(system, static_cast<u32>(write), static_cast<u32>(write >> 32), true);
            }
            return;
        }
        if (tracked && rv != nullptr) {
            u32* const shadow_array = shadow_state.reg_array.data();
            u64 words_mask = rv->DirtyWordsMask();
            u64 key = rv->KeyDirty();
            for (size_t i = 0; i < write_count; ++i) {
                const u64 w = write_data[i];
                const u32 method = static_cast<u32>(w);
                const u32 value = static_cast<u32>(w >> 32);
                reg_array[method] = value;
                shadow_array[method] = value;
                rv->NoteUncheckedInto(method, words_mask, key);
            }
            rv->CommitNoted(words_mask, key);
        } else if (tracked) {
            u32* const shadow_array = shadow_state.reg_array.data();
            for (size_t i = 0; i < write_count; ++i) {
                const u64 w = write_data[i];
                const u32 method = static_cast<u32>(w);
                const u32 value = static_cast<u32>(w >> 32);
                reg_array[method] = value;
                shadow_array[method] = value;
            }
        } else if (rv != nullptr) {
            u64 words_mask = rv->DirtyWordsMask();
            u64 key = rv->KeyDirty();
            for (size_t i = 0; i < write_count; ++i) {
                const u64 w = write_data[i];
                const u32 method = static_cast<u32>(w);
                reg_array[method] = static_cast<u32>(w >> 32);
                rv->NoteUncheckedInto(method, words_mask, key);
            }
            rv->CommitNoted(words_mask, key);
        } else {
            for (size_t i = 0; i < write_count; ++i) {
                const u64 w = write_data[i];
                reg_array[static_cast<u32>(w)] = static_cast<u32>(w >> 32);
            }
        }
    }
    if constexpr (sizeof(DirtyState::Flags) == 4 * sizeof(u64) &&
                  std::is_trivially_copyable_v<DirtyState::Flags>) {
        std::array<u64, 4> cur;
        std::memcpy(cur.data(), &dirty.flags, sizeof(cur));
        cur[0] |= flags[0];
        cur[1] |= flags[1];
        cur[2] |= flags[2];
        cur[3] |= flags[3];
        std::memcpy(static_cast<void*>(&dirty.flags), cur.data(), sizeof(cur));
    } else {
        for (size_t word = 0; word < flags.size(); ++word) {
            for (u64 bits = flags[word]; bits != 0; bits &= bits - 1) {
                dirty.flags[word * 64 + static_cast<size_t>(std::countr_zero(bits))] = true;
            }
        }
    }
    if (last_break != NoBreak && VideoCommon::Nx2FastDraw::Enabled()) {
        VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Register, last_break);
    }
}

void Maxwell3D::StoreStateRegisters(std::span<const u64, 4> flags, std::span<const u64> writes) {
    const auto control = shadow_state.shadow_ram_control;
    const bool tracked =
        control == Regs::ShadowRamControl::Track || control == Regs::ShadowRamControl::TrackWithFilter;
    auto* const rv = render_view_writes.get();
    u32* const reg_array = regs.reg_array.data();
    if (tracked) [[likely]] {
        u32* const shadow_array = shadow_state.reg_array.data();
        for (const u64 write : writes) {
            const u32 method = static_cast<u32>(write);
            const u32 value = static_cast<u32>(write >> 32);
            reg_array[method] = value;
            shadow_array[method] = value;
        }
    } else {
        for (const u64 write : writes) {
            const u32 method = static_cast<u32>(write);
            reg_array[method] = static_cast<u32>(write >> 32);
        }
    }
    if (rv != nullptr) [[likely]] {
        rv->NoteUncheckedBatch(writes);
    }
    static_assert(sizeof(dirty.flags) == 4 * sizeof(u64));
    static_assert(std::is_trivially_copyable_v<decltype(dirty.flags)>);
    if constexpr (std::endian::native == std::endian::little) {
        auto cur = std::bit_cast<std::array<u64, 4>>(dirty.flags);
        cur[0] |= flags[0];
        cur[1] |= flags[1];
        cur[2] |= flags[2];
        cur[3] |= flags[3];
        dirty.flags = std::bit_cast<DirtyState::Flags>(cur);
    } else {
        for (size_t word = 0; word < flags.size(); ++word) {
            for (u64 bits = flags[word]; bits != 0; bits &= bits - 1) {
                dirty.flags[word * 64 + static_cast<size_t>(std::countr_zero(bits))] = true;
            }
        }
    }
}

void Maxwell3D::WriteConstBufferBlock(Core::System& system, u16 slot_mask,
                                      const std::array<u8, 16>& slot_last, const u32* words,
                                      u32 count) {
    ConsumeSink(system);
    if (draw_manager.HasDeferredDraw()) [[unlikely]] {
        draw_manager.DrawDeferred(*this, true);
    }
    const auto control = shadow_state.shadow_ram_control;
    const bool tracked =
        control == Regs::ShadowRamControl::Track || control == Regs::ShadowRamControl::TrackWithFilter;
    constexpr u32 cb_data = MAXWELL3D_REG_INDEX(const_buffer.buffer);
    if (tracked) [[likely]] {
        for (u32 bits = slot_mask; bits != 0; bits &= bits - 1) {
            const u32 slot = static_cast<u32>(std::countr_zero(bits));
            const u32 method = cb_data + slot;
            const u32 val = words[slot_last[slot]];
            regs.reg_array[method] = val;
            shadow_state.reg_array[method] = val;
            dirty.flags[dirty.tables[0][method]] = true;
            dirty.flags[dirty.tables[1][method]] = true;
        }
    } else {
        for (u32 bits = slot_mask; bits != 0; bits &= bits - 1) {
            const u32 slot = static_cast<u32>(std::countr_zero(bits));
            const u32 method = cb_data + slot;
            regs.reg_array[method] = words[slot_last[slot]];
            dirty.flags[dirty.tables[0][method]] = true;
            dirty.flags[dirty.tables[1][method]] = true;
        }
    }
    ProcessCBMultiData(words, count);
}

void Maxwell3D::BindConstBufferFast(Core::System& system, u32 stage, u32 value) {
    ConsumeSink(system);
    if (draw_manager.HasDeferredDraw()) [[unlikely]] {
        draw_manager.DrawDeferred(*this, true);
    }
    constexpr u32 bind_base = MAXWELL3D_REG_INDEX(bind_groups[0].raw_config);
    constexpr u32 bind_stride = MAXWELL3D_REG_INDEX(bind_groups[1].raw_config) - bind_base;
    static_assert(bind_stride == 8);
    const u32 method = bind_base + stage * bind_stride;
    const auto control = shadow_state.shadow_ram_control;
    if (control == Regs::ShadowRamControl::Track ||
        control == Regs::ShadowRamControl::TrackWithFilter) [[likely]] {
        shadow_state.reg_array[method] = value;
    }
    regs.reg_array[method] = value;
    dirty.flags[dirty.tables[0][method]] = true;
    dirty.flags[dirty.tables[1][method]] = true;
    if (render_view_writes) {
        VideoCommon::Nx2RenderView::NoteWrite(*render_view_writes, method);
    }
    ProcessCBBind(stage);
}

void Maxwell3D::VerifyStateRegisters(Core::System& system, std::span<const u64, 4> flags,
                                     std::span<const u64> writes, u32 last_break, bool changes) {
    namespace FastDraw = VideoCommon::Nx2FastDraw;
    static u64 blocks{};
    static u64 block_writes{};
    static u64 by_write{};
    static u64 differences{};
    static u64 total_differences{};
    static u64 hidden_breaks{};
    static auto last_report = std::chrono::steady_clock::now();
    const auto one_by_one = [&] {
        for (const u64 write : writes) {
            CallMethod(system, static_cast<u32>(write), static_cast<u32>(write >> 32), true);
        }
    };
    const auto method_at = [&writes](size_t i) { return static_cast<u32>(writes[i]); };
    if (!changes) {
        ++by_write;
        one_by_one();
    } else {
        // The block's stores and flags, then (from the same state) each write as CallMethod,
        // which stays.
        ++blocks;
        block_writes += writes.size();
        std::vector<u32> before(writes.size() * 2);
        for (size_t i = 0; i < writes.size(); ++i) {
            before[i * 2] = regs.reg_array[method_at(i)];
            before[i * 2 + 1] = shadow_state.reg_array[method_at(i)];
        }
        const DirtyState::Flags flags_before = dirty.flags;
        StoreStateRegisters(flags, writes);
        std::vector<u32> stored(writes.size() * 2);
        for (size_t i = 0; i < writes.size(); ++i) {
            stored[i * 2] = regs.reg_array[method_at(i)];
            stored[i * 2 + 1] = shadow_state.reg_array[method_at(i)];
        }
        const DirtyState::Flags stored_flags = dirty.flags;
        for (size_t i = writes.size(); i-- > 0;) {
            regs.reg_array[method_at(i)] = before[i * 2];
            shadow_state.reg_array[method_at(i)] = before[i * 2 + 1];
        }
        dirty.flags = flags_before;
        // Other threads break fast draws too (fences, maps), into the same serial and last
        // break: mark the last break, and judge only a register break this thread left there or
        // the mark left alone. Restored when untouched. The mark is a register break of no
        // register, so a draw that reads it meanwhile counts it in range.
        constexpr u32 unset = static_cast<u32>(FastDraw::Reason::Register) | 0xffffff00u;
        const u32 previous = FastDraw::g_last_break.exchange(unset, std::memory_order_relaxed);
        one_by_one();
        u32 last = unset;
        FastDraw::g_last_break.compare_exchange_strong(last, previous, std::memory_order_relaxed);
        const bool expected_break = last_break != NoBreak && FastDraw::Enabled();
        const u32 expected_last =
            static_cast<u32>(FastDraw::Reason::Register) | (expected_break ? last_break << 8 : 0);
        const bool own_break = (last & 0xff) == static_cast<u32>(FastDraw::Reason::Register);
        if (last != unset && !own_break) {
            ++hidden_breaks;
        }
        const bool break_differs = last == unset ? expected_break : own_break && last != expected_last;
        std::string register_differences;
        for (size_t i = 0; i < writes.size(); ++i) {
            const u32 method = method_at(i);
            if (stored[i * 2] != regs.reg_array[method] ||
                stored[i * 2 + 1] != shadow_state.reg_array[method]) {
                register_differences += fmt::format(" {:#x}={:#x}/{:#x} (one by one {:#x}/{:#x})",
                                                    method, stored[i * 2], stored[i * 2 + 1],
                                                    regs.reg_array[method],
                                                    shadow_state.reg_array[method]);
            }
        }
        const DirtyState::Flags flag_differences = stored_flags ^ dirty.flags;
        if (!register_differences.empty() || flag_differences.any() || break_differs) {
            ++differences;
            if (++total_differences <= 16) {
                std::string flag_list;
                for (size_t i = 0; i < flag_differences.size(); ++i) {
                    if (flag_differences[i]) {
                        flag_list += fmt::format(" {}={}", i, stored_flags[i] ? 1 : 0);
                    }
                }
                LOG_ERROR(HW_GPU,
                          "Register block verify: a block of {} writes differs from them one by one: "
                          "registers (block/shadow){}, block dirty flags{}, fast draw break {} "
                          "{:#x} against {} {:#x}",
                          writes.size(), register_differences, flag_list, expected_break ? 1 : 0,
                          expected_last, last != unset ? 1 : 0, last != unset ? last : 0);
            }
        }
    }
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - last_report).count();
    if (seconds < 10.0) {
        return;
    }
    last_report = now;
    LOG_INFO(HW_GPU,
             "Register block verify (EDEN_NX2_REG_BLOCK_VERIFY) in {:.1f} s: {} blocks of {} writes "
             "compared with the writes one by one, {} differ ({} in all), {} breaks not judged as "
             "another thread's break came last; {} blocks written one by one",
             seconds, blocks, block_writes, differences, total_differences, hidden_breaks, by_write);
    blocks = 0;
    block_writes = 0;
    by_write = 0;
    differences = 0;
    hidden_breaks = 0;
}

void Maxwell3D::CallMethodSlow(Core::System& system, u32 method, u32 method_argument, bool is_last_call) {
    // Every word of a macro register run is a parameter of the macro it started, whichever macro
    // register it writes (as on the split front, FrontCallMethod). Only a write to an ordinary
    // register before the macro has all its parameters is an error.
    if (executing_macro != 0 && method < MacroRegistersStart) {
        DumpRecentWrites(method);
    }
    if (executing_macro != 0) {
        ASSERT(method >= MacroRegistersStart);
    }
    RecordWrite(method, method_argument, 1, is_last_call ? 1 : 2);

    // Methods after 0xE00 are special, they're actually triggers for some microcode that was
    // uploaded to the GPU during initialization.
    if (method >= MacroRegistersStart) {
        ProcessMacro(system, method, &method_argument, 1, is_last_call);
        return;
    }
    if (trace_first_method_writes) [[unlikely]] {
        TraceFirstMethodWrite(method, method_argument);
    }

    ASSERT(method < Regs::NUM_REGS && "Invalid Maxwell3D register, increase the size of the Regs structure");
    if (VideoCommon::Nx2Profile::Enabled()) [[unlikely]] {
        VideoCommon::Nx2Profile::Add(VideoCommon::Nx2Profile::Counter::MethodWrites, 1);
        const bool same = regs.reg_array[method] == method_argument;
        if (same) {
            VideoCommon::Nx2Profile::Add(VideoCommon::Nx2Profile::Counter::SameValueWrites, 1);
        }
        VideoCommon::Nx2Profile::CountMethod(method, same);
    }
    if (method == MAXWELL3D_REG_INDEX(shadow_ram_control) && front_macros) [[unlikely]] {
        back_control_writes[back_control_count++ % back_control_writes.size()] = {
            method_argument, static_cast<u32>(shadow_state.shadow_ram_control), is_last_call ? 1U : 0U};
    }
    const u32 argument = ProcessShadowRam(method, method_argument);
    // A state register written with the value it holds changes nothing: no dirty flags (they
    // would make the next draw re-check that state), no method processing. Title 1 makes ~6
    // million 3D register writes a second, ~60% of them same-value, most from macro replays.
    // Methods with side effects (execution_mask: draws, clears, constant buffer data and
    // binds, semaphores, ...) always run. EDEN_NX2_SKIP_SAME=0 turns it off.
    if (!execution_mask[method]) {
        // ProcessMethodCall (and the draw manager behind it) acts only on executable methods.
        if (!SkipSameValueWrites() || regs.reg_array[method] != argument) {
            ProcessDirtyRegisters(method, argument);
        }
        return;
    }
    ProcessDirtyRegisters(method, argument);
    ProcessMethodCall(method, argument, method_argument, is_last_call);
}

void Maxwell3D::DumpRecentWrites(u32 method) {
    static u32 dumps{};
    if (dumps++ >= 4) {
        return;
    }
    LOG_ERROR(HW_GPU, "Write to {:#x} while macro {:#x} collects parameters ({} so far); last writes:",
              method, executing_macro, macro_params.size());
    if (!record_write_history) {
        LOG_ERROR(HW_GPU, "Register write history disabled; EDEN_NX2_3D_HISTORY=1 enables it");
        return;
    }
    for (size_t i = 0; i < recent_writes.size(); ++i) {
        const auto& w = recent_writes[(recent_write_index + i) % recent_writes.size()];
        if (w.amount != 0) {
            LOG_ERROR(HW_GPU, "  method {:#x} arg {:#x} amount {} pending {}", w.method, w.argument,
                      w.amount, w.pending);
        }
    }
}

void Maxwell3D::CallMultiMethod(Core::System& system, u32 method, const u32* base_start, u32 amount, u32 methods_pending) {
    if (front_macros && !VideoCommon::GpuSplit::OnBackThread()) {
        ReleaseFront();
    }
    RecordWrite(method, amount ? base_start[0] : 0, amount, methods_pending);
    // Methods after 0xE00 are special, they're actually triggers for some microcode that was
    // uploaded to the GPU during initialization.
    if (method >= MacroRegistersStart) {
        ProcessMacro(system, method, base_start, amount, amount == methods_pending);
        return;
    }
    // As in ProcessDirtyRegisters: the paths below write without it.
    if (draw_manager.HasDeferredDraw() && !DrawManager::IsInstanceLoopMethod(method)) [[unlikely]] {
        draw_manager.DrawDeferred(*this, true);
    }
    switch (method) {
    case MAXWELL3D_REG_INDEX(const_buffer.buffer):
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 1:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 2:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 3:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 4:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 5:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 6:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 7:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 8:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 9:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 10:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 11:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 12:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 13:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 14:
    case MAXWELL3D_REG_INDEX(const_buffer.buffer) + 15:
        ProcessCBMultiData(base_start, amount);
        break;
    case MAXWELL3D_REG_INDEX(inline_data): {
        ASSERT(methods_pending == amount);
        VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::InlineData);
        upload_state.ProcessData(base_start, amount);
        return;
    }
    case MAXWELL3D_REG_INDEX(draw_inline_index):
    case MAXWELL3D_REG_INDEX(inline_index_2x16.even):
    case MAXWELL3D_REG_INDEX(inline_index_4x8.index0):
        if (shadow_state.shadow_ram_control != Regs::ShadowRamControl::Replay) {
            ProcessInlineIndexMultiData(method, base_start, amount);
            break;
        }
        [[fallthrough]];
    default:
        for (u32 i = 0; i < amount; i++) {
            CallMethod(system, method, base_start[i], methods_pending - i <= 1);
        }
        break;
    }
}

void Maxwell3D::ProcessMacroUpload(u32 data) {
    GetNativeMacroEngine().AddCode(regs.load_mme.instruction_ptr++, data);
}

void Maxwell3D::ProcessMacroBind(u32 data) {
    const auto positions = GetNativeMacroPositions();
    const u32 index = regs.load_mme.start_address_ptr++;
    if (index < positions.size()) {
        positions[index] = data;
    }
}

void Maxwell3D::ProcessFirmwareCall4() {
    LOG_DEBUG(HW_GPU, "(STUBBED) called");

    // Firmware call 4 is a blob that changes some registers depending on its parameters.
    // These registers don't affect emulation and so are stubbed by setting 0xd00 to 1.
    regs.shadow_scratch[0] = 1;
}

void Maxwell3D::StampQueryResult(Core::System& system, u64 payload, bool long_query) {
    const GPUVAddr sequence_address{regs.report_semaphore.Address()};
    if (long_query) {
        memory_manager.Write<u64>(sequence_address + sizeof(u64), system.GPU().GetTicks());
        memory_manager.Write<u64>(sequence_address, payload);
    } else {
        memory_manager.Write<u32>(sequence_address, static_cast<u32>(payload));
    }
    if (const u64 trace = VideoCommon::QueryTrace::Sample(VideoCommon::QueryTrace::Event::Write)) {
        LOG_INFO(HW_GPU,
                 "DKB_QUERY write n={} path=stamp as={} gpu={:#x} bytes={} value={:#x}",
                 trace, memory_manager.GetID(), sequence_address, long_query ? 8 : 4,
                 long_query ? payload : static_cast<u32>(payload));
    }
}

void Maxwell3D::ProcessQueryGet() {
    VideoCommon::QueryPropertiesFlags flags{};
    if (regs.report_semaphore.query.short_query == 0) {
        flags |= VideoCommon::QueryPropertiesFlags::HasTimeout;
    }
    const GPUVAddr sequence_address{regs.report_semaphore.Address()};
    const VideoCommon::QueryType query_type =
        static_cast<VideoCommon::QueryType>(regs.report_semaphore.query.report.Value());
    const u32 payload = regs.report_semaphore.payload;
    const u32 subreport = regs.report_semaphore.query.sub_report;
    const auto operation = regs.report_semaphore.query.operation.Value();
    if (VideoCommon::Nx2FastDraw::Enabled() &&
        (operation == Regs::ReportSemaphore::Operation::Release ||
         operation == Regs::ReportSemaphore::Operation::ReportOnly)) {
        const u64 bytes = regs.report_semaphore.query.short_query != 0 ? 4 : 16;
        NoteFastDrawConstantData(sequence_address, sequence_address + bytes);
    }
    switch (operation) {
    case Regs::ReportSemaphore::Operation::Release:
        if (regs.report_semaphore.query.short_query != 0) {
            flags |= VideoCommon::QueryPropertiesFlags::IsAFence;
        }
        rasterizer->Query(sequence_address, query_type, flags, payload, subreport);
        break;
    case Regs::ReportSemaphore::Operation::Acquire:
        // TODO(Blinkhawk): Under this operation, the GPU waits for the CPU to write a value that
        // matches the current payload.
        UNIMPLEMENTED_MSG("Unimplemented query operation ACQUIRE");
        break;
    case Regs::ReportSemaphore::Operation::ReportOnly:
        rasterizer->Query(sequence_address, query_type, flags, payload, subreport);
        break;
    case Regs::ReportSemaphore::Operation::Trap:
        UNIMPLEMENTED_MSG("Unimplemented query operation TRAP");
        break;
    default:
        UNIMPLEMENTED_MSG("Unknown query operation");
        break;
    }
}

void Maxwell3D::ProcessQueryCondition() {
    if (rasterizer->AccelerateConditionalRendering()) {
        execute_on = true;
        return;
    }
    const GPUVAddr condition_address{regs.render_enable.Address()};
    Regs::ReportSemaphore::Compare cmp{};
    bool operands_read = false;
    switch (regs.render_enable_override) {
    case Regs::RenderEnable::Override::AlwaysRender:
        execute_on = true;
        break;
    case Regs::RenderEnable::Override::NeverRender:
        execute_on = false;
        break;
    case Regs::RenderEnable::Override::UseRenderEnable: {
        switch (regs.render_enable.mode) {
        case Regs::RenderEnable::Mode::True: {
            execute_on = true;
            break;
        }
        case Regs::RenderEnable::Mode::False: {
            execute_on = false;
            break;
        }
        case Regs::RenderEnable::Mode::Conditional: {
            memory_manager.ReadBlock(condition_address, &cmp, sizeof(cmp));
            operands_read = true;
            execute_on = cmp.initial_sequence != 0U && cmp.initial_mode != 0U;
            break;
        }
        case Regs::RenderEnable::Mode::IfEqual: {
            memory_manager.ReadBlock(condition_address, &cmp, sizeof(cmp));
            operands_read = true;
            execute_on = cmp.initial_sequence == cmp.current_sequence &&
                         cmp.initial_mode == cmp.current_mode;
            break;
        }
        case Regs::RenderEnable::Mode::IfNotEqual: {
            memory_manager.ReadBlock(condition_address, &cmp, sizeof(cmp));
            operands_read = true;
            execute_on = cmp.initial_sequence != cmp.current_sequence ||
                         cmp.initial_mode != cmp.current_mode;
            break;
        }
        default: {
            UNIMPLEMENTED_MSG("Uninplemented Condition Mode!");
            execute_on = true;
            break;
        }
        }
        break;
    }
    }
    if (const u64 trace =
            VideoCommon::QueryTrace::Sample(VideoCommon::QueryTrace::Event::CpuCondition)) {
        LOG_INFO(HW_GPU,
                 "DKB_CONDITION cpu n={} as={} gpu={:#x} mode={} override={} execute={} "
                 "operands_read={} initial={:#x}/{:#x} current={:#x}/{:#x}",
                 trace, memory_manager.GetID(), condition_address,
                 static_cast<u32>(regs.render_enable.mode),
                 static_cast<u32>(regs.render_enable_override), execute_on, operands_read,
                 cmp.initial_sequence, cmp.initial_mode, cmp.current_sequence, cmp.current_mode);
    }
}

void Maxwell3D::ProcessCounterReset() {
    const auto query_type = [clear_report = regs.clear_report_value]() {
        switch (clear_report) {
        case Tegra::Engines::Maxwell3D::Regs::ClearReport::ZPassPixelCount:
            return VideoCommon::QueryType::ZPassPixelCount64;
        case Tegra::Engines::Maxwell3D::Regs::ClearReport::StreamingPrimitivesSucceeded:
            return VideoCommon::QueryType::StreamingPrimitivesSucceeded;
        case Tegra::Engines::Maxwell3D::Regs::ClearReport::PrimitivesGenerated:
            return VideoCommon::QueryType::PrimitivesGenerated;
        case Tegra::Engines::Maxwell3D::Regs::ClearReport::VtgPrimitivesOut:
            return VideoCommon::QueryType::VtgPrimitivesOut;
        default:
            LOG_DEBUG(HW_GPU, "Unimplemented counter reset={}", clear_report);
            return VideoCommon::QueryType::Payload;
        }
    }();
    rasterizer->ResetCounter(query_type);
}

void Maxwell3D::ProcessSyncPoint() {
    if (GetNativeMacroEngine().native_turing) {
        LOG_DEBUG(HW_GPU, "Native 3D syncpoint increment: id={}, raw={:#x}", regs.sync_info.sync_point.Value(), regs.reg_array[MAXWELL3D_REG_INDEX(sync_info)]);
    }
    const u32 sync_point = regs.sync_info.sync_point.Value();
    [[maybe_unused]] const u32 cache_flush = regs.sync_info.clean_l2.Value();
    rasterizer->SignalSyncPoint(sync_point);
}

void Maxwell3D::ProcessCBBind(size_t stage_index) {
    // Bind the buffer currently in CB_ADDRESS to the specified index in the desired shader
    // stage.
    const auto& bind_data = regs.bind_groups[stage_index];
    const u32 slot = bind_data.shader_slot.Value();
    const GPUVAddr gpu_addr = regs.const_buffer.Address();
    const u32 size = regs.const_buffer.size;
    if (!cb_bind_seen[stage_index][slot]) {
        cb_bind_seen[stage_index][slot] = true;
        LOG_INFO(HW_GPU, "Constant buffer bind: stage {} slot {} address {:#x} size {:#x}",
                 stage_index, slot, gpu_addr, size);
    }
    if (slot >= Regs::MaxConstBuffers) {
        return; // slot field is 5 bits; the state array holds 18
    }
    const bool is_enabled = bind_data.valid.Value() != 0;
    auto& stage_state = state.shader_stages[stage_index];
    auto& buffer = stage_state.const_buffers[slot];
    if (VideoCommon::ListMacroTrace::g_enabled && is_enabled) [[unlikely]] {
        VideoCommon::ListMacroTrace::NoteConstBufferBind(static_cast<u32>(stage_index), slot,
                                                         gpu_addr, size);
    }
    const u64 bind_token =
        (memory_manager.MapSerial() << 1) | (render_view_writes != nullptr ? 1ULL : 0ULL);
    if (buffer.enabled == is_enabled &&
        (!is_enabled || (buffer.address == gpu_addr && buffer.size == size)) &&
        stage_state.const_buffer_bind_tokens[slot] == bind_token) [[likely]] {
        return;
    }
    if (VideoCommon::Nx2FastDraw::UniformDeltaEnabled() &&
        (buffer.enabled != is_enabled || buffer.address != gpu_addr || buffer.size != size)) {
        VideoCommon::Nx2FastDraw::NoteBind(stage_index, slot);
    }
    buffer.enabled = is_enabled;
    buffer.address = gpu_addr;
    buffer.size = size;
    stage_state.const_buffer_bind_tokens[slot] = bind_token;
    if (render_view_writes) {
        render_view_writes->NoteBind(stage_index, slot);
    }

    if (!is_enabled) {
        rasterizer->DisableGraphicsUniformBuffer(stage_index, slot);
        return;
    }
    rasterizer->BindGraphicsUniformBuffer(stage_index, slot, gpu_addr, size);
}

namespace {
// Texture and sampler headers are read when image views are resolved, which delta draws skip.
constexpr u64 FastDrawHeaderSize = 0x20;

u64 FastDrawHeadersSize(const Maxwell3D::Regs& regs) {
    return (u64{regs.tex_header.limit} + 1) * FastDrawHeaderSize;
}

// As TextureCache::SynchronizeDescriptors sizes the sampler table.
u64 FastDrawSamplersSize(const Maxwell3D::Regs& regs) {
    return (u64{regs.sampler_binding == Maxwell3D::Regs::SamplerBinding::ViaHeaderBinding
                    ? regs.tex_header.limit
                    : regs.tex_sampler.limit} +
            1) *
           FastDrawHeaderSize;
}
} // Anonymous namespace

bool Maxwell3D::WriteBoundConstantBuffer(u32 offset, const void* data, u32 bytes) {
    namespace FastDraw = VideoCommon::Nx2FastDraw;
    const bool full_fast_draw = FastDraw::Enabled();
    if (!full_fast_draw && !FastDraw::g_uniform_delta.load(std::memory_order_relaxed)) {
        return false;
    }
    const GPUVAddr address = regs.const_buffer.Address();
    const u32 size = regs.const_buffer.size;
    // HostPointerSerial() sums monotonically non-decreasing MapSerial() + TranslationGeneration(),
    // so checking it alone detects both GPU mapping changes and host translation changes.
    const u64 host_serial = memory_manager.HostPointerSerial();
    GPUVAddr tic{};
    u64 tic_size{};
    GPUVAddr tsc{};
    u64 tsc_size{};
    if (full_fast_draw) {
        tic = regs.tex_header.Address();
        tic_size = FastDrawHeadersSize(regs);
        tsc = regs.tex_sampler.Address();
        tsc_size = FastDrawSamplersSize(regs);
    }
    const auto slot_matches = [&](const BoundConstantBuffer& slot) noexcept {
        return slot.address == address && slot.size == size && slot.host_serial == host_serial &&
               (!full_fast_draw ||
                (slot.checked_headers && slot.tic == tic && slot.tic_size == tic_size &&
                 slot.tsc == tsc && slot.tsc_size == tsc_size));
    };
    BoundConstantBuffer* hit = nullptr;
    if (slot_matches(bound_constant_buffers[0])) [[likely]] {
        hit = &bound_constant_buffers[0];
    } else {
        for (size_t i = 1; i < BoundConstBufferSlots; ++i) {
            if (slot_matches(bound_constant_buffers[i])) {
                std::swap(bound_constant_buffers[0], bound_constant_buffers[i]);
                hit = &bound_constant_buffers[0];
                break;
            }
        }
    }
    BoundConstantBuffer& bound =
        hit != nullptr ? *hit : bound_constant_buffers[bound_cb_next++ & (BoundConstBufferSlots - 1)];
    if (hit == nullptr) {
        bound = {address,     size, host_serial, host_serial, tic,
                 tic_size,    tsc,  tsc_size,    0,           ~DAddr{0},
                 nullptr,     full_fast_draw};
        const std::optional<DAddr> device =
            address != 0 && size != 0 && memory_manager.IsContinuousRange(address, size)
                ? memory_manager.GpuToCpuAddress(address)
                : std::nullopt;
        if (device) {
            if (!full_fast_draw) {
                bound.device = *device;
            } else {
                const GPUVAddr end = address + size;
                // Data anywhere in a buffer over the headers, at its GPU addresses or through
                // another mapping of their device memory, takes the general path, which checks
                // each write.
                if (!(address < tic + tic_size && tic < end) &&
                    !(address < tsc + tsc_size && tsc < end)) {
                    fast_draw_header_spans.Update(memory_manager, tic, tic_size);
                    fast_draw_sampler_spans.Update(memory_manager, tsc, tsc_size);
                    if (!fast_draw_header_spans.Intersects(*device, *device + size) &&
                        !fast_draw_sampler_spans.Intersects(*device, *device + size)) {
                        bound.device = *device;
                    }
                }
            }
        }
    }
    const GPUVAddr begin = address + offset;
    // Words on Switch 2 sparse memory go one at a time, as Nx2BackSparseWrite saw them.
    const GPUVAddr sparse_high = Tegra::g_nx2_sparse_high.load(std::memory_order_relaxed);
    if (bound.device == 0 ||
        (sparse_high != 0 && begin < sparse_high &&
         begin + bytes > Tegra::g_nx2_sparse_low.load(std::memory_order_relaxed))) [[unlikely]] {
        return false;
    }
    const DAddr device = bound.device + offset;
    u8* single_page_ptr = nullptr;
    const DAddr page_offset = device & Core::DEVICE_PAGEMASK;
    if (bytes <= Core::DEVICE_PAGESIZE - page_offset) [[likely]] {
        const DAddr page = device >> Core::DEVICE_PAGEBITS;
        if (bound.cached_page != page) {
            bound.cached_page = page;
            bound.cached_page_ptr = memory_manager.GetDevicePointer(page << Core::DEVICE_PAGEBITS);
        }
        if (bound.cached_page_ptr != nullptr) {
            single_page_ptr = bound.cached_page_ptr + page_offset;
        }
    }
    // Data memory already holds changes neither the texture handles nor the uniforms a delta draw
    // keeps from the draw before (Donkey Kong Bananza and Mario Kart World frequently rewrite
    // identical handles and constant words). On cached, non-GPU-written pages, guest CPU writes
    // notify the caches directly, so an identical write is also a no-op for the host caches and
    // skips StampWrite, memcpy, and cache invalidation.
    const auto single_page_matches = [single_page_ptr, data, bytes]() noexcept -> bool {
        if (bytes == 4) {
            u32 va, vb;
            std::memcpy(&va, single_page_ptr, 4);
            std::memcpy(&vb, data, 4);
            return va == vb;
        }
        if (bytes == 16) {
            u64 va0, vb0, va1, vb1;
            std::memcpy(&va0, single_page_ptr, 8);
            std::memcpy(&vb0, data, 8);
            std::memcpy(&va1, single_page_ptr + 8, 8);
            std::memcpy(&vb1, static_cast<const u8*>(data) + 8, 8);
            return ((va0 ^ vb0) | (va1 ^ vb1)) == 0;
        }
        if (bytes <= 64 && (bytes & 3) == 0) [[likely]] {
            const auto* const a = single_page_ptr;
            const auto* const b = static_cast<const u8*>(data);
            u32 off = 0;
            while (off + 8 <= bytes) {
                u64 va, vb;
                std::memcpy(&va, a + off, sizeof(u64));
                std::memcpy(&vb, b + off, sizeof(u64));
                if (va != vb) {
                    return false;
                }
                off += 8;
            }
            if (off < bytes) {
                u32 va, vb;
                std::memcpy(&va, a + off, sizeof(u32));
                std::memcpy(&vb, b + off, sizeof(u32));
                if (va != vb) {
                    return false;
                }
            }
            return true;
        }
        return std::memcmp(single_page_ptr, data, bytes) == 0;
    };
    const bool matches =
        single_page_ptr != nullptr
            ? single_page_matches()
            : memory_manager.ConstantBufferDataMatches(device, data, bytes);
    const bool cached_unchanged =
        matches && !Tegra::Nx2MayBeGpuWritten(device, bytes) &&
        memory_manager.IsDeviceRangeCached(device, bytes);
    const bool skip_delta =
        cached_unchanged && (!full_fast_draw || FastDraw::HandleMemoryUnchanged());
    if (!skip_delta) {
        if (full_fast_draw) {
            FastDraw::NoteConstantData(begin, begin + bytes);
        }
        FastDraw::NoteDeviceDataUnchecked(device, device + bytes);
    }
    const bool no_read_downloads =
        VideoCore::g_read_downloads.load(std::memory_order_relaxed) == 0 ||
        !VideoCore::ReadDownloadsMayCover(device, bytes);
    if (cached_unchanged && no_read_downloads) {
        return true;
    }
    if (single_page_ptr != nullptr && no_read_downloads) [[likely]] {
        VideoCommon::GpuSplit::Get().StampWrite(device, bytes,
                                                VideoCommon::GpuSplit::Writer::ConstantData);
        if (bytes == 4) {
            std::memcpy(single_page_ptr, data, 4);
        } else if (bytes == 16) {
            std::memcpy(single_page_ptr, data, 16);
        } else {
            std::memcpy(single_page_ptr, data, bytes);
        }
        memory_manager.RecordConstantBufferWrite(device, bytes);
        return true;
    }
    memory_manager.WriteConstantBufferData(device, data, bytes, single_page_ptr);
    return true;
}

void Maxwell3D::NoteFastDrawConstantData(GPUVAddr begin, GPUVAddr end) {
    namespace FastDraw = VideoCommon::Nx2FastDraw;
    const GPUVAddr tic = regs.tex_header.Address();
    const u64 tic_size = FastDrawHeadersSize(regs);
    const GPUVAddr tsc = regs.tex_sampler.Address();
    const u64 tsc_size = FastDrawSamplersSize(regs);
    if ((begin < tic + tic_size && tic < end) || (begin < tsc + tsc_size && tsc < end)) {
        FastDraw::Break(FastDraw::Reason::TextureHeaders);
        FastDraw::g_delta.no_uniform_keeps = true;
        return;
    }
    FastDraw::NoteConstantData(begin, end);
    // The same device memory can be mapped at other GPU addresses: compare where it lands.
    fast_draw_header_spans.Update(memory_manager, tic, tic_size);
    fast_draw_sampler_spans.Update(memory_manager, tsc, tsc_size);
    constexpr u64 PageSize = 0x1000; // the smallest GPU page
    for (GPUVAddr page = begin; page < end;) {
        const GPUVAddr page_end = (std::min)(end, (page & ~(PageSize - 1)) + PageSize);
        if (const std::optional<DAddr> device = memory_manager.GpuToCpuAddress(page)) {
            const DAddr device_end = *device + (page_end - page);
            if (fast_draw_header_spans.Intersects(*device, device_end) ||
                fast_draw_sampler_spans.Intersects(*device, device_end)) {
                FastDraw::Break(FastDraw::Reason::TextureHeaders);
                FastDraw::g_delta.no_uniform_keeps = true;
                return;
            }
            FastDraw::NoteDeviceData(*device, device_end);
        }
        page = page_end;
    }
}

void Maxwell3D::ProcessCBMultiData(const u32* start_base, u32 amount) {
    // Write the input value to the current const buffer at the current position.
    const GPUVAddr buffer_address = regs.const_buffer.Address();
    ASSERT(buffer_address != 0);

    // Don't allow writing past the end of the buffer.
    const size_t copy_size = amount * sizeof(u32);
    const size_t room = regs.const_buffer.offset < regs.const_buffer.size
                            ? regs.const_buffer.size - regs.const_buffer.offset
                            : 0;
    const size_t write_size = std::min(copy_size, room / sizeof(u32) * sizeof(u32));
    if (write_size != 0) {
        const GPUVAddr address{buffer_address + regs.const_buffer.offset};
        if (!WriteBoundConstantBuffer(regs.const_buffer.offset, start_base,
                                      static_cast<u32>(write_size))) {
            if (VideoCommon::Nx2FastDraw::UniformDeltaEnabled()) {
                NoteFastDrawConstantData(address, address + write_size);
            }
            memory_manager.WriteBlockCached(address, start_base, write_size);
        }
    }
    if (write_size != copy_size) {
        static std::atomic<bool> warned{};
        if (!warned.exchange(true, std::memory_order_relaxed)) {
            LOG_ERROR(HW_GPU,
                      "Dropping constant buffer words past the end: offset={:#x}, size={:#x}, "
                      "bytes={:#x}, written={:#x}",
                      regs.const_buffer.offset, regs.const_buffer.size, copy_size, write_size);
        }
    }

    // Increment the current buffer position.
    regs.const_buffer.offset += static_cast<u32>(copy_size);
}

void Maxwell3D::ProcessCBData(u32 value) {
    ProcessCBMultiData(&value, 1);
}

void Maxwell3D::ProcessInlineIndexMultiData(u32 method, const u32* start_base, u32 amount) {
    if (amount == 0) {
        return;
    }
    const u32 argument = ProcessShadowRam(method, start_base[amount - 1]);
    ProcessDirtyRegisters(method, argument);
    draw_manager.SetInlineIndexBuffer(*this, method, start_base, amount);
}

Texture::TICEntry Maxwell3D::GetTICEntry(u32 tic_index) const {
    const GPUVAddr tic_address_gpu{regs.tex_header.Address() +
                                   tic_index * sizeof(Texture::TICEntry)};
    Texture::TICEntry tic_entry;
    memory_manager.ReadBlockUnsafe(tic_address_gpu, &tic_entry, sizeof(Texture::TICEntry));
    return tic_entry;
}

Texture::TSCEntry Maxwell3D::GetTSCEntry(u32 tsc_index) const {
    const GPUVAddr tsc_address_gpu{regs.tex_sampler.Address() +
                                   tsc_index * sizeof(Texture::TSCEntry)};
    Texture::TSCEntry tsc_entry;
    memory_manager.ReadBlockUnsafe(tsc_address_gpu, &tsc_entry, sizeof(Texture::TSCEntry));
    return tsc_entry;
}

u32 Maxwell3D::GetRegisterValue(u32 method) const {
    ASSERT(method < Regs::NUM_REGS && "Invalid Maxwell3D register");
    return regs.reg_array[method];
}

void Maxwell3D::SetHLEReplacementAttributeType(u32 bank, u32 offset,
                                               HLEReplacementAttributeType name) {
    const u64 key = (static_cast<u64>(bank) << 32) | offset;
    replace_table.emplace(key, name);
}

// Split GPU thread with macros on its front half (gpu_split.h, EDEN_NX2_SPLIT=2). The front keeps
// what macros read: the registers as the back thread will hold them when it reaches the same
// point of the method stream. That is every write the front sends, with the shadow RAM applied,
// plus the few changes the back makes on its own (constant buffer offset, shadow_scratch[0] on
// falcon[4], the macro bind pointer); the front loads and binds the macro code itself. Macros
// that read memory run on the back instead (FrontRunOnBack), and the registers they can write
// are the back's until the front writes them or reads them back (FrontRegister).
struct Maxwell3D::FrontState {
    std::array<ControlWrite, 16> control_writes{};
    u32 control_count{};
    std::array<u32, Regs::NUM_REGS> regs{};
    std::array<u32, Regs::NUM_REGS> shadow{};
    Regs::ShadowRamControl control{};
    u32 executing_macro{};
    std::vector<u32> parameters;
    u64 calls{};
    /// A method the draw manager handles was sent since the back last ran DrawDeferred: only
    /// then can it have a deferred instanced draw to issue at the end of a macro.
    bool draw_pending{true};
    /// The back holds state writes in its method sink, which its next executable method consumes
    /// (issuing a deferred draw a changed one ends). Front() consumes it before copying the state.
    bool sink_pending{};
    u32 split_start{}; ///< GpuSplit::Starts() when this copy was made
    bool skip_same{}; ///< SkipSameValueWrites() && FrontSkipSame(), read once
    /// State writes go to the back in blocks (GpuSplit::StateWrite): skip_same, fast_maxwell3d
    /// and not EDEN_NX2_PERF_VERIFY, read once.
    bool state_blocks{};
    bool verify{}; ///< FrontVerifyEnabled(), read once
    /// The back's draw manager is in an instance loop (DrawMode::Instance): draw.end does nothing.
    bool instance_loop{};
    /// True once a draw.begin(Subsequent) has been sent inside the current unbroken instance loop.
    bool instance_coalesce_ready{};
    /// Coalesced draw.begin(Subsequent) increments while inside an active instance loop macro.
    u32 pending_instances{};
    /// Cached value of Nx2FastDraw::DynamicStateMask() used to populate method_flags[].fast_draw_param.
    u8 cached_dynamic_mask{};
    /// Inline TuringMacroJit byte masks (1 = eligible for x64 inline skip / read).
    std::array<u8, Regs::NUM_REGS> fast_skip_mask{};
    std::array<u8, Regs::NUM_REGS> fast_read_mask{};

    struct MethodFlags {
        u8 dirty0{};
        u8 dirty1{};
        bool executable : 1;
        bool back_owned : 1;
        bool fast_draw_param : 1;
        bool loop_method : 1;
        bool fast_state : 1;
        bool fast_cb_data : 1;
        bool fast_cb_bind : 1;
        bool keeps_instance_coalesce : 1;
        u8 pad{};
    };
    static_assert(sizeof(MethodFlags) == 4);
    static constexpr u32 CbDataBase = MAXWELL3D_REG_INDEX(const_buffer.buffer);
    static constexpr u32 BindGroupBase = MAXWELL3D_REG_INDEX(bind_groups[0].raw_config);
    static constexpr u32 BindGroupStride =
        MAXWELL3D_REG_INDEX(bind_groups[1].raw_config) - BindGroupBase;
    static_assert(BindGroupStride == 8);
    static constexpr u32 DmaRead = 0x157;
    static constexpr u32 DmaReadFifoed = 0x158;
    static constexpr u32 DmaWrite = 0x159;
    static constexpr u32 DmaReduction = 0x15a;
    static constexpr u32 DmaSync = 0x15c;
    static constexpr bool IsDmaTrigger(u32 method) noexcept {
        return method == DmaRead || method == DmaReadFifoed || method == DmaWrite ||
               method == DmaReduction || method == DmaSync;
    }
    static constexpr bool IsBindGroupConfig(u32 method) noexcept {
        return method >= BindGroupBase &&
               method < BindGroupBase + Regs::MaxShaderStage * BindGroupStride &&
               ((method - BindGroupBase) % BindGroupStride) == 0;
    }
    void UpdateFastFlags(u32 method) noexcept {
        auto& f = method_flags[method];
        f.fast_state = !f.executable && !f.back_owned && !f.loop_method && !IsDmaTrigger(method);
        f.fast_cb_data = !f.back_owned && method >= CbDataBase && method < CbDataBase + 16;
        f.fast_cb_bind = !f.back_owned && IsBindGroupConfig(method);
        f.keeps_instance_coalesce =
            method == MAXWELL3D_REG_INDEX(draw.end) ||
            method == MAXWELL3D_REG_INDEX(vertex_buffer.first) ||
            method == MAXWELL3D_REG_INDEX(vertex_buffer.count) ||
            method == MAXWELL3D_REG_INDEX(index_buffer.first) ||
            method == MAXWELL3D_REG_INDEX(index_buffer.count);
    }
    std::array<MethodFlags, Regs::NUM_REGS> method_flags{};
    struct BoundCbState {
        GPUVAddr address{};
        u64 map_serial{};
        u32 size{};
        bool enabled{};
        bool known{};
    };
    std::array<std::array<BoundCbState, Regs::MaxConstBuffers>, Regs::MaxShaderStage> bound_cb{};

    /// Registers a macro the back ran may have written (FrontRunOnBack), and their shadow RAM
    /// entries: the ring position after the last such macro, 0 once the front knows the value.
    std::array<u64, Regs::NUM_REGS> back_regs{};
    std::array<u64, Regs::NUM_REGS> back_shadow{};
    struct BackMacro {
        u32 start{};
        bool back{};                           ///< Runs on the back (else on the front)
        std::vector<u32> writes;               ///< The registers its code can write
        std::bitset<Regs::NUM_REGS> write_set; ///< The same, for the back's check
        std::atomic<bool> escaped{};           ///< The back saw it write another register
    };
    /// By start in the macro code of back_generation, once called.
    std::vector<std::unique_ptr<BackMacro>> back_macros;
    /// Flat classification per start PC: 0 = unknown, 1 = front, 2 = back (avoids pointer chase).
    std::vector<u8> back_macro_kind;
    u64 back_generation{~u64{0}};
    std::vector<u32> back_demoted; ///< Starts of macros that wrote outside their write set
    /// The back's macro engine, its code a copy of the front's (when back_code_copied).
    std::unique_ptr<MacroEngine> back_engine;
    bool back_code_copied{};
    u64 back_last{};                 ///< The position after the last macro sent to the back
    std::atomic<u32> back_escapes{}; ///< Back macros that wrote outside their write set
    u32 back_escapes_seen{};
};

namespace {

// EDEN_NX2_SPLIT_VERIFY=1: every 4096 front macro calls, wait for the back and compare the
// front's registers with the back's (logs and resynchronizes differences).
bool FrontVerifyEnabled() {
    static const bool verify = std::getenv("EDEN_NX2_SPLIT_VERIFY") != nullptr;
    return verify;
}

/// A macro DMA read of `words` at `source`: whether the caches held them (`drained`), and else
/// whether it waited for queued writers and what it read before the drain (`undrained`).
void CheckDmaRead(u32 macro, GPUVAddr source, bool drained, bool waited,
                  std::span<const u32> undrained, std::span<const u32> words) {
    static u64 reads{};
    static u64 undrained_reads{};
    static u64 waits{};
    static u64 differences{};
    static u64 total_differences{};
    static std::chrono::steady_clock::time_point last_report{};
    ++reads;
    if (!drained) {
        ++undrained_reads;
        waits += waited ? 1 : 0;
        if (!std::ranges::equal(undrained, words)) {
            ++differences;
            if (++total_differences <= 16) {
                const size_t shown = std::min<size_t>(words.size(), 8);
                LOG_WARNING(HW_GPU,
                            "Macro DMA read check: macro {:#x} read {} words at {:#x} as {:08x} "
                            "without draining the split, as {:08x} after it",
                            macro, words.size(), source, fmt::join(undrained.first(shown), ","),
                            fmt::join(words.first(shown), ","));
            }
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (last_report == std::chrono::steady_clock::time_point{}) {
        last_report = now;
        return;
    }
    const double seconds = std::chrono::duration<double>(now - last_report).count();
    if (seconds < 10.0) {
        return;
    }
    last_report = now;
    LOG_INFO(HW_GPU,
             "Macro DMA read checks (EDEN_NX2_DMA_READ_VERIFY) in {:.1f} s: {} reads, {} "
             "without draining the split ({} waited for queued writers), {} of those with other "
             "words than after a drain ({} in all)",
             seconds, reads, undrained_reads, waits, differences, total_differences);
    reads = 0;
    undrained_reads = 0;
    waits = 0;
    differences = 0;
}

// Executable methods ProcessMethodCall handles itself; the rest go to the draw manager.
bool FrontHandledOutsideDrawManager(u32 method) {
    constexpr u32 cb_data = MAXWELL3D_REG_INDEX(const_buffer.buffer);
    if (method >= cb_data && method < cb_data + 16) {
        return true;
    }
    switch (method) {
    case Maxwell3D::RootTables::SelectMethod:
    case Maxwell3D::RootTables::LoadMethod:
    case MAXWELL3D_REG_INDEX(wait_for_idle):
    case MAXWELL3D_REG_INDEX(shadow_ram_control):
    case MAXWELL3D_REG_INDEX(load_mme.instruction_ptr):
    case MAXWELL3D_REG_INDEX(load_mme.instruction):
    case MAXWELL3D_REG_INDEX(load_mme.start_address):
    case MAXWELL3D_REG_INDEX(falcon[4]):
    case MAXWELL3D_REG_INDEX(bind_groups[0].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[1].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[2].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[3].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[4].raw_config):
    case MAXWELL3D_REG_INDEX(report_semaphore.query):
    case MAXWELL3D_REG_INDEX(render_enable.mode):
    case MAXWELL3D_REG_INDEX(clear_report_value):
    case MAXWELL3D_REG_INDEX(sync_info):
    case MAXWELL3D_REG_INDEX(launch_dma):
    case MAXWELL3D_REG_INDEX(inline_data):
    case MAXWELL3D_REG_INDEX(fragment_barrier):
    case MAXWELL3D_REG_INDEX(invalidate_texture_data_cache):
    case MAXWELL3D_REG_INDEX(tiled_cache_barrier):
        return true;
    default:
        return false;
    }
}

// EDEN_NX2_SPLIT_SKIP=0: send state writes that keep the register's value too.
bool FrontSkipSame() {
    static const bool skip = [] {
        const char* value = std::getenv("EDEN_NX2_SPLIT_SKIP");
        return value == nullptr || value[0] != '0';
    }();
    return skip;
}

// Whether a macro the split's back runs may write `method` (FrontRunOnBack): the front then only
// loses track of the register's value. Not the methods with effects the front tracks (macro code
// and bindings, the shadow RAM mode, draws, constant buffer data, reports, uploads, syncpoints),
// nor the registers it reads to note their memory writes, nor registers the back changes itself,
// nor MME_DMA_READ, whose words land in the front's data RAM.
bool BackWritable(const Maxwell3D& maxwell3d, u32 method) {
    constexpr u32 const_buffer = MAXWELL3D_REG_INDEX(const_buffer);
    constexpr u32 report = MAXWELL3D_REG_INDEX(report_semaphore);
    constexpr u32 upload = MAXWELL3D_REG_INDEX(upload);
    constexpr u32 upload_end = MAXWELL3D_REG_INDEX(launch_dma);
    if (method - const_buffer < 4 || method - report < 4 || method - upload < upload_end - upload) {
        return false;
    }
    switch (method) {
    case MAXWELL3D_REG_INDEX(load_mme.start_address_ptr): // Advanced by load_mme.start_address
    case MAXWELL3D_REG_INDEX(shadow_scratch):             // Set by falcon[4]
    case MAXWELL3D_REG_INDEX(logic_op.enable):            // Cleared by draws on AMD
    case 0x157:
    case 0x159:
    case 0x15a:
    case 0x15c:
        return false;
    case Maxwell3D::RootTables::SelectMethod:
    case Maxwell3D::RootTables::LoadMethod:
    case MAXWELL3D_REG_INDEX(wait_for_idle):
    case MAXWELL3D_REG_INDEX(bind_groups[0].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[1].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[2].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[3].raw_config):
    case MAXWELL3D_REG_INDEX(bind_groups[4].raw_config):
    case MAXWELL3D_REG_INDEX(render_enable.mode):
    case MAXWELL3D_REG_INDEX(clear_report_value):
    case MAXWELL3D_REG_INDEX(fragment_barrier):
    case MAXWELL3D_REG_INDEX(invalidate_texture_data_cache):
    case MAXWELL3D_REG_INDEX(tiled_cache_barrier):
        return true; // Executable, with effects on the back only
    default:
        return method < MacroRegistersStart && !maxwell3d.execution_mask[method];
    }
}

// GPU-written list words the channel's compute macros left in its data RAM (Nx2ListIndirect):
// the front runs 3D macros on the words themselves, so a macro at `start` that may read one
// gets them first, read back from their slots.
void ConcretizeListWords(VideoCommon::GpuSplit& split, VideoCore::RasterizerInterface* rasterizer,
                         Nx2ListIndirect::DataRamWords& channel, std::span<u32> data_ram,
                         const MacroEngine& engine, u32 start) {
    const auto& reads =
        channel.reads_3d.Get(engine.native_code, engine.native_code_generation, start);
    if (!Nx2ListIndirect::MayRead(reads.data_ram_known, reads.data_ram, channel.words)) {
        return;
    }
    const auto release = [&](u32 slot) {
        Nx2ListIndirect::ReleaseSlot(split, rasterizer, slot);
    };
    Nx2ListIndirect::Prune(
        channel.words,
        [data_ram](u32 word) {
            return data_ram[word];
        },
        release);
    if (!Nx2ListIndirect::MayRead(reads.data_ram_known, reads.data_ram, channel.words)) {
        return;
    }
    Nx2ListIndirect::Stats::NoteConcretized(Nx2ListIndirect::Reason::Macro3d);
    Nx2ListIndirect::ConcretizeDataRam(
        channel.words, data_ram,
        [&](std::span<const u32> slots, std::span<u32> words) {
            const u64 read_start = Nx2ListIndirect::Stats::NowNs();
            Nx2ListIndirect::ReadSlots(split, rasterizer, slots, words);
            Nx2ListIndirect::Stats::NoteRead(slots.size(),
                                             Nx2ListIndirect::Stats::NowNs() - read_start);
        },
        release);
}

// split.WaitUntil for a macro the back runs in the front's place (FrontRunOnBack), counted for the
// async read-back line (EDEN_NX2_GPU_PROFILE).
bool WaitForBackMacros(VideoCommon::GpuSplit& split, u64 position, VideoCommon::DrainSite site) {
    if (!VideoCommon::Nx2Profile::Enabled()) {
        return split.WaitUntil(position, site);
    }
    const u64 start = VideoCore::AsyncReadback::Now();
    const bool waited = split.WaitUntil(position, site);
    if (waited) {
        VideoCore::AsyncReadback::CountBackWait(VideoCore::AsyncReadback::Now() - start);
    }
    return waited;
}

} // Anonymous namespace

inline Maxwell3D::FrontState& Maxwell3D::Front(Core::System& system,
                                               VideoCommon::GpuSplit& split) {
    if (front && front_split_start == split.Starts()) [[likely]] {
        return *front;
    }
    return FrontSlow(system, split);
}

Maxwell3D::FrontState& Maxwell3D::FrontSlow(Core::System& system, VideoCommon::GpuSplit& split) {
    // Copied during an earlier start: while the split was stopped, state writes went to the
    // method sink without reaching it (they hand the front back only once consumed).
    if (front && front_split_start != split.Starts()) [[unlikely]] {
        split.Drain(VideoCommon::DrainSite::FrontStart); // The engine's state is the back's.
        ReleaseFront();
    }
    if (!front) [[unlikely]] {
        // Copy the back's state and take the macros over while it is idle (state writes it
        // still holds in its method sink first).
        split.Drain(VideoCommon::DrainSite::FrontStart);
        ConsumeSink(system);
        front = std::make_unique<FrontState>();
        std::memcpy(front->regs.data(), regs.reg_array.data(), sizeof(front->regs));
        std::memcpy(front->shadow.data(), shadow_state.reg_array.data(), sizeof(front->shadow));
        front->control = shadow_state.shadow_ram_control;
        front->draw_pending = draw_manager.HasDeferredDraw();
        front->skip_same = SkipSameValueWrites() && FrontSkipSame();
        front->state_blocks = front->skip_same && fast_maxwell3d && !perf_verify;
        front->verify = FrontVerifyEnabled();
        front->split_start = split.Starts();
        front_split_start = front->split_start;
        const u8 dyn_mask = VideoCommon::Nx2FastDraw::DynamicStateMask();
        front->cached_dynamic_mask = dyn_mask;
        for (u32 method = 0; method < Regs::NUM_REGS; ++method) {
            auto& f = front->method_flags[method];
            f.dirty0 = dirty.tables[0][method];
            f.dirty1 = dirty.tables[1][method];
            f.executable = execution_mask[method];
            f.fast_draw_param = (kFastDrawParamTable[method] & dyn_mask) != 0;
            switch (method) {
            case MAXWELL3D_REG_INDEX(draw.begin):
            case MAXWELL3D_REG_INDEX(draw.end):
            case MAXWELL3D_REG_INDEX(vertex_buffer.first):
            case MAXWELL3D_REG_INDEX(vertex_buffer.count):
            case MAXWELL3D_REG_INDEX(draw_inline_index):
            case MAXWELL3D_REG_INDEX(inline_index_2x16.even):
            case MAXWELL3D_REG_INDEX(inline_index_4x8.index0):
            // They end an instance loop (FrontTrackInstanceLoop), so the front must see them
            case MAXWELL3D_REG_INDEX(vertex_array_instance_first):
            case MAXWELL3D_REG_INDEX(vertex_array_instance_subsequent):
            case MAXWELL3D_REG_INDEX(inline_draw.index_count):
            case MAXWELL3D_REG_INDEX(inline_draw.vertex_count):
                f.loop_method = true;
                break;
            default:
                f.loop_method = false;
                break;
            }
            front->UpdateFastFlags(method);
            front->fast_skip_mask[method] =
                (!f.executable && !FrontState::IsDmaTrigger(method)) ? 1U : 0U;
            front->fast_read_mask[method] = 1U;
        }
        front->executing_macro = executing_macro;
        front->parameters = std::move(macro_params);
        macro_params.clear();
        executing_macro = 0;
        front_macros = true;
    } else {
        const u8 dyn_mask = VideoCommon::Nx2FastDraw::DynamicStateMask();
        if (front->cached_dynamic_mask != dyn_mask) [[unlikely]] {
            front->cached_dynamic_mask = dyn_mask;
            for (u32 method = 0; method < Regs::NUM_REGS; ++method) {
                front->method_flags[method].fast_draw_param =
                    (kFastDrawParamTable[method] & dyn_mask) != 0;
            }
        }
    }
    return *front;
}

// With the split on, engine methods run on its back only: one here on another thread means the
// split stopped (accuracy settings changed mid-game). Hand the macros back: the front's copy
// goes stale from now on, and a restart copies the registers again (Front).
void Maxwell3D::ReleaseFront() {
    // The macros run on the engine from now on: the data RAM gets the GPU-written list words
    // its words hold placeholders of (Nx2ListIndirect).
    if (auto* channel = Nx2ListIndirect::FindChannel(&native_data_ram);
        channel != nullptr && !channel->words.empty()) {
        auto& split = VideoCommon::GpuSplit::Get();
        Nx2ListIndirect::Stats::NoteConcretized(Nx2ListIndirect::Reason::Stop);
        Nx2ListIndirect::ConcretizeDataRam(
            channel->words, std::span<u32>{native_data_ram},
            [&](std::span<const u32> slots, std::span<u32> words) {
                Nx2ListIndirect::ReadSlots(split, rasterizer, slots, words);
            },
            [&](u32 slot) {
                Nx2ListIndirect::ReleaseSlot(split, rasterizer, slot);
            });
    }
    executing_macro = front->executing_macro;
    macro_params = std::move(front->parameters);
    // Entries macros the back ran may have written are the engine's already.
    for (u32 i = 0; i < Regs::NUM_REGS; ++i) {
        if (front->back_shadow[i] == 0) {
            shadow_state.reg_array[i] = front->shadow[i];
        }
    }
    shadow_state.shadow_ram_control = front->control;
    front.reset();
    front_split_start = 0;
    front_macros = false;
    LOG_INFO(HW_GPU, "GPU thread split stopped: 3D macros back on the engine");
}

void Maxwell3D::FrontCaptureMmeWrite(const FrontState& fs, u32 method, u32 value, bool from_macro) {
    if (method - MAXWELL3D_REG_INDEX(load_mme.instruction_ptr) < 4) {
        VideoCommon::MmeCapture::RecordWrite(
            memory_manager.GetID(), this, from_macro ? "3d macro" : "3d dma", "3d", method, value,
            GetNativeMacroEngine().native_write_offset,
            fs.regs[MAXWELL3D_REG_INDEX(load_mme.start_address_ptr)]);
    }
}

void Maxwell3D::FrontCbBind(VideoCommon::GpuSplit& split, FrontState& fs, u32 address,
                            u32 value) {
    const u32 stage = (address - FrontState::BindGroupBase) / FrontState::BindGroupStride;
    const u32 slot = (value >> 4) & 0x1fu;
    const bool enabled = (value & 1u) != 0;
    const bool cb_regs_owned =
        !fs.method_flags[MAXWELL3D_REG_INDEX(const_buffer.size)].back_owned &&
        !fs.method_flags[MAXWELL3D_REG_INDEX(const_buffer.address_high)].back_owned &&
        !fs.method_flags[MAXWELL3D_REG_INDEX(const_buffer.address_low)].back_owned;
    const GPUVAddr gpu_addr =
        (GPUVAddr{fs.regs[MAXWELL3D_REG_INDEX(const_buffer.address_high)]} << 32) |
        fs.regs[MAXWELL3D_REG_INDEX(const_buffer.address_low)];
    const u32 size = fs.regs[MAXWELL3D_REG_INDEX(const_buffer.size)];
    const u64 map_serial = memory_manager.MapSerial();
    const auto flags = fs.method_flags[address];
    if (cb_regs_owned && !fs.draw_pending && !VideoCommon::ListMacroTrace::g_enabled &&
        flags.dirty0 == 0 && flags.dirty1 == 0 && slot < Regs::MaxConstBuffers) [[likely]] {
        const auto& cur = fs.bound_cb[stage][slot];
        if (cur.known && cur.enabled == enabled &&
            (!enabled || (cur.address == gpu_addr && cur.size == size)) &&
            cur.map_serial == map_serial && fs.regs[address] == value &&
            fs.shadow[address] == value) {
            return;
        }
    }
    if (fs.pending_instances != 0) [[unlikely]] {
        FrontFlushInstances(split, fs);
    }
    fs.instance_coalesce_ready = false;
    fs.shadow[address] = value;
    fs.regs[address] = value;
    if (slot < Regs::MaxConstBuffers) [[likely]] {
        if (cb_regs_owned) {
            fs.bound_cb[stage][slot] = {gpu_addr, map_serial, size, enabled, true};
        } else {
            fs.bound_cb[stage][slot].known = false;
        }
    }
    split.CbBind(this, stage, value, fs.draw_pending);
    fs.sink_pending = false;
}

void Maxwell3D::FrontWrite(VideoCommon::GpuSplit& split, FrontState& fs, u32 method,
                           u32 argument, bool is_last_call, bool from_macro) {
    namespace Profile = VideoCommon::Nx2Profile;
    const auto flags = fs.method_flags[method];
    if (fs.state_blocks && fs.skip_same && !fs.verify &&
        (fs.control == Regs::ShadowRamControl::Track ||
         fs.control == Regs::ShadowRamControl::TrackWithFilter) &&
        !Profile::Enabled() && !VideoCommon::MmeCapture::active) [[likely]] {
        if (flags.fast_state) [[likely]] {
            if (fs.regs[method] == argument && fs.shadow[method] == argument) [[likely]] {
                return;
            }
            if (fs.pending_instances != 0) [[unlikely]] {
                FrontFlushInstances(split, fs);
            }
            if (!flags.keeps_instance_coalesce) [[likely]] {
                fs.instance_coalesce_ready = false;
            }
            fs.shadow[method] = argument;
            fs.regs[method] = argument;
            split.StateWrite(this, method, argument, {flags.dirty0, flags.dirty1},
                             !flags.fast_draw_param, fs.draw_pending);
            fs.sink_pending = false;
            return;
        }
        if (flags.fast_cb_bind) {
            FrontCbBind(split, fs, method, argument);
            return;
        }
    }
    if (FrontState::IsBindGroupConfig(method)) {
        fs.bound_cb[(method - FrontState::BindGroupBase) / FrontState::BindGroupStride] = {};
    }
    // As ProcessShadowRam does on the back. A register a macro the back ran may have written is
    // the front's again, and its write is sent even if the front's copies hold the value.
    u32 value = argument;
    bool shadow_kept = !(flags.back_owned && FrontTakeOver(split, fs, method));
    if (fs.control == Regs::ShadowRamControl::Track ||
        fs.control == Regs::ShadowRamControl::TrackWithFilter) {
        shadow_kept = shadow_kept && fs.shadow[method] == argument;
        fs.shadow[method] = argument;
    } else if (fs.control == Regs::ShadowRamControl::Replay) {
        value = fs.shadow[method];
    }
    if (Profile::Enabled()) [[unlikely]] {
        Profile::Add(Profile::Counter::MethodWrites, 1);
    }
    if (method == MAXWELL3D_REG_INDEX(shadow_ram_control) && fs.verify) [[unlikely]] {
        fs.control_writes[fs.control_count++ % fs.control_writes.size()] = {
            argument, static_cast<u32>(fs.control), from_macro ? 2U : 1U};
    }
    if (flags.loop_method &&
        FrontSkipsLoopWrite(fs, method, value, shadow_kept, from_macro)) {
        if (Profile::Enabled()) [[unlikely]] {
            Profile::Add(Profile::Counter::SameValueWrites, 1);
        }
        return;
    }
    if (VideoCommon::MmeCapture::active) [[unlikely]] {
        FrontCaptureMmeWrite(fs, method, value, from_macro);
    }
    if (!flags.executable) {
        // Nothing would change on the back: CallMethod and ConsumeSinkImpl skip same-value state
        // writes, and the shadow RAM (tracked by default) holds the value already.
        if (fs.regs[method] == value && shadow_kept && fs.skip_same) {
            if (Profile::Enabled()) {
                Profile::Add(Profile::Counter::SameValueWrites, 1);
            }
            return;
        }
        if (fs.pending_instances != 0) [[unlikely]] {
            FrontFlushInstances(split, fs);
        }
        if (method != MAXWELL3D_REG_INDEX(draw.end) &&
            method != MAXWELL3D_REG_INDEX(vertex_buffer.first) &&
            method != MAXWELL3D_REG_INDEX(vertex_buffer.count) &&
            method != MAXWELL3D_REG_INDEX(index_buffer.first) &&
            method != MAXWELL3D_REG_INDEX(index_buffer.count)) {
            fs.instance_coalesce_ready = false;
        }
        fs.regs[method] = value;
        // Sent with the state writes around it. A register a macro the back ran may have
        // written, and replays, which store the shadow RAM's entry, keep their own entries.
        if (fs.state_blocks && !flags.back_owned && fs.control != Regs::ShadowRamControl::Replay) {
            split.StateWrite(this, method, value, {flags.dirty0, flags.dirty1},
                             !flags.fast_draw_param, fs.draw_pending);
            fs.sink_pending = false;
            return;
        }
    } else {
        if (fs.pending_instances != 0) [[unlikely]] {
            FrontFlushInstances(split, fs);
        }
        if (method == MAXWELL3D_REG_INDEX(draw.begin)) {
            fs.instance_coalesce_ready = (((value >> 26) & 3) == 1);
        } else if (method != MAXWELL3D_REG_INDEX(draw.end) &&
                   method != MAXWELL3D_REG_INDEX(vertex_buffer.first) &&
                   method != MAXWELL3D_REG_INDEX(vertex_buffer.count) &&
                   method != MAXWELL3D_REG_INDEX(index_buffer.first) &&
                   method != MAXWELL3D_REG_INDEX(index_buffer.count)) {
            fs.instance_coalesce_ready = false;
        }
        fs.regs[method] = value;
        constexpr u32 cb_data = MAXWELL3D_REG_INDEX(const_buffer.buffer);
        switch (method) {
        case MAXWELL3D_REG_INDEX(shadow_ram_control):
            // The back's mode is shadow_state.shadow_ram_control: the shadow copy of this very
            // register, which a later Replay write reads back.
            fs.control = static_cast<Regs::ShadowRamControl>(argument);
            fs.shadow[method] = argument;
            break;
        case MAXWELL3D_REG_INDEX(load_mme.instruction_ptr):
            GetNativeMacroEngine().ClearCode(fs.regs[MAXWELL3D_REG_INDEX(load_mme.instruction_ptr)]);
            break;
        case MAXWELL3D_REG_INDEX(load_mme.instruction):
            GetNativeMacroEngine().AddCode(fs.regs[MAXWELL3D_REG_INDEX(load_mme.instruction_ptr)], value);
            break;
        case MAXWELL3D_REG_INDEX(load_mme.start_address): {
            const auto positions = GetNativeMacroPositions();
            u32& pointer = fs.regs[MAXWELL3D_REG_INDEX(load_mme.start_address_ptr)];
            if (pointer < positions.size()) {
                positions[pointer] = value;
            }
            ++pointer;
            break;
        }
        case MAXWELL3D_REG_INDEX(falcon[4]):
            fs.regs[MAXWELL3D_REG_INDEX(shadow_scratch)] = 1;
            break;
        default:
            if (method >= cb_data && method < cb_data + 16) {
                const u32 offset = fs.regs[MAXWELL3D_REG_INDEX(const_buffer.offset)];
                fs.regs[MAXWELL3D_REG_INDEX(const_buffer.offset)] = offset + sizeof(u32);
                if (fs.state_blocks && !flags.back_owned &&
                    fs.control != Regs::ShadowRamControl::Replay) [[likely]] {
                    const GPUVAddr cb_base =
                        (GPUVAddr{fs.regs[MAXWELL3D_REG_INDEX(const_buffer.address_high)]} << 32) |
                        fs.regs[MAXWELL3D_REG_INDEX(const_buffer.address_low)];
                    split.CbDataWrite(this, memory_manager, method - cb_data, cb_base + offset,
                                      value, fs.draw_pending);
                    fs.sink_pending = false;
                    return;
                }
            } else if (!FrontHandledOutsideDrawManager(method)) {
                fs.draw_pending = true;
            }
            break;
        }
    }
    using Writes = VideoCommon::GpuSplit::Writes;
    if (from_macro) {
        // Direct writes consume the sink first.
        split.MacroWrite(this, method, argument, Writes::Noted);
        fs.sink_pending = false;
    } else {
        split.Method(this, method, argument, is_last_call, nullptr, Writes::Noted);
        fs.sink_pending = !flags.executable;
    }
    // A write the back only keeps for later (its method sink) runs nothing there yet.
    if (from_macro || flags.executable) {
        FrontNoteWrites(split, fs, method, 1);
    }
    if (method == MAXWELL3D_REG_INDEX(report_semaphore.query)) {
        FrontNoteReport(split, fs);
    }
}

void Maxwell3D::FrontNoteReport(VideoCommon::GpuSplit& split, const FrontState& fs) {
    // What ProcessQueryGet will write on the back: a payload report writes the payload, a counter
    // what the GPU counted.
    Regs::ReportSemaphore report;
    std::memcpy(&report, &fs.regs[MAXWELL3D_REG_INDEX(report_semaphore)], sizeof(report));
    const auto operation = report.query.operation.Value();
    if (operation != Regs::ReportSemaphore::Operation::Release &&
        operation != Regs::ReportSemaphore::Operation::ReportOnly) {
        return;
    }
    const auto device = memory_manager.GpuToCpuAddress(report.Address());
    if (!device) {
        return;
    }
    const bool payload = report.query.report == Regs::ReportSemaphore::Report::Payload;
    // A short release is fence-flagged; a counter lands once a fence ran.
    const bool fence_flagged =
        operation == Regs::ReportSemaphore::Operation::Release && report.query.short_query != 0;
    const auto landing = payload ? VideoCommon::GpuSplit::ReportLanding(fence_flagged)
                                 : VideoCommon::GpuSplit::Landing::Fenced;
    split.NoteSemaphoreWrite(*device, report.payload, payload, false, landing);
    if (report.query.short_query == 0) {
        // 64 bits (a timestamp follows).
        split.NoteSemaphoreWrite(*device + 4, 0, payload, false, landing);
        split.NoteUnknownWrites(*device + 8, 8, landing);
    }
}

void Maxwell3D::FrontCallMethod(Core::System& system, VideoCommon::GpuSplit& split, u32 method,
                                u32 argument, bool is_last_call) {
    auto& fs = Front(system, split);
    if (method >= MacroRegistersStart) {
        if (fs.executing_macro == 0) {
            fs.executing_macro = method;
            if (is_last_call && fs.parameters.empty()) [[likely]] {
                FrontRunMacro(system, split, fs, std::span<const u32>{&argument, 1});
                return;
            }
        }
        fs.parameters.push_back(argument);
        if (is_last_call) {
            FrontRunMacro(system, split, fs, fs.parameters);
            fs.parameters.clear();
        }
        return;
    }
    FrontWrite(split, fs, method, argument, is_last_call, false);
}

void Maxwell3D::FrontCallIncreasing(Core::System& system, VideoCommon::GpuSplit& split,
                                    u32 start_method, const u32* arguments, u32 count,
                                    u32 method_count) {
    namespace Profile = VideoCommon::Nx2Profile;
    auto& fs = Front(system, split);
    if (fs.state_blocks && fs.skip_same && !fs.verify &&
        (fs.control == Regs::ShadowRamControl::Track ||
         fs.control == Regs::ShadowRamControl::TrackWithFilter) &&
        !Profile::Enabled() && !VideoCommon::MmeCapture::active) [[likely]] {
        const auto* const mflags = fs.method_flags.data();
        u32* const fregs = fs.regs.data();
        u32* const fshadow = fs.shadow.data();
        for (u32 i = 0; i < count; ++i) {
            const u32 method = start_method + i;
            const u32 argument = arguments[i];
            const auto flags = mflags[method];
            if (flags.fast_state) [[likely]] {
                if (fregs[method] == argument && fshadow[method] == argument) [[likely]] {
                    continue;
                }
                if (fs.pending_instances != 0) [[unlikely]] {
                    FrontFlushInstances(split, fs);
                }
                if (!flags.keeps_instance_coalesce) [[likely]] {
                    fs.instance_coalesce_ready = false;
                }
                fshadow[method] = argument;
                fregs[method] = argument;
                split.StateWrite(this, method, argument, {flags.dirty0, flags.dirty1},
                                 !flags.fast_draw_param, fs.draw_pending);
                fs.sink_pending = false;
                continue;
            }
            if (flags.fast_cb_bind) {
                FrontCbBind(split, fs, method, argument);
                continue;
            }
            FrontWrite(split, fs, method, argument, (method_count - i) <= 1, false);
        }
        return;
    }
    for (u32 i = 0; i < count; ++i) {
        FrontWrite(split, fs, start_method + i, arguments[i], (method_count - i) <= 1, false);
    }
}

void Maxwell3D::FrontCallMacroDirect(Core::System& system, VideoCommon::GpuSplit& split, u32 method,
                                     const u32* arguments, u32 count) {
    auto& fs = Front(system, split);
    if (fs.executing_macro == 0 && fs.parameters.empty()) [[likely]] {
        fs.executing_macro = method;
        FrontRunMacro(system, split, fs, std::span<const u32>{arguments, count});
        return;
    }
    if (fs.executing_macro == 0) {
        fs.executing_macro = method;
    }
    fs.parameters.insert(fs.parameters.end(), arguments, arguments + count);
    FrontRunMacro(system, split, fs, fs.parameters);
    fs.parameters.clear();
}

void Maxwell3D::FrontCallMultiMethod(Core::System& system, VideoCommon::GpuSplit& split,
                                     u32 method, const u32* base_start, u32 amount,
                                     u32 methods_pending) {
    auto& fs = Front(system, split);
    if (method >= MacroRegistersStart) {
        if (fs.executing_macro == 0) {
            fs.executing_macro = method;
            if (amount == methods_pending && fs.parameters.empty()) [[likely]] {
                FrontRunMacro(system, split, fs, std::span<const u32>{base_start, amount});
                return;
            }
        }
        fs.parameters.insert(fs.parameters.end(), base_start, base_start + amount);
        if (amount == methods_pending) {
            FrontRunMacro(system, split, fs, fs.parameters);
            fs.parameters.clear();
        }
        return;
    }
    if (FrontState::IsBindGroupConfig(method)) {
        fs.bound_cb[(method - FrontState::BindGroupBase) / FrontState::BindGroupStride] = {};
    }
    // What CallMultiMethod does to the registers on the back, then one entry for all the words
    // (sent whatever the front's copies hold).
    FrontFlushInstances(split, fs);
    fs.instance_coalesce_ready = false;
    if (fs.method_flags[method].back_owned) {
        FrontTakeOver(split, fs, method);
    }
    constexpr u32 cb_data = MAXWELL3D_REG_INDEX(const_buffer.buffer);
    const auto tracked = [&fs] {
        return fs.control == Regs::ShadowRamControl::Track ||
               fs.control == Regs::ShadowRamControl::TrackWithFilter;
    };
    if (method >= cb_data && method < cb_data + 16) {
        fs.regs[MAXWELL3D_REG_INDEX(const_buffer.offset)] += amount * sizeof(u32);
    } else if (method == MAXWELL3D_REG_INDEX(inline_data)) {
        // Upload data only.
    } else if ((method == MAXWELL3D_REG_INDEX(draw_inline_index) ||
                method == MAXWELL3D_REG_INDEX(inline_index_2x16.even) ||
                method == MAXWELL3D_REG_INDEX(inline_index_4x8.index0)) &&
               fs.control != Regs::ShadowRamControl::Replay) {
        FrontTrackInstanceLoop(fs, method, 0);
        if (amount != 0) {
            const u32 last = base_start[amount - 1];
            if (tracked()) {
                fs.shadow[method] = last;
            }
            fs.regs[method] = last;
        }
        fs.draw_pending = true;
    } else {
        // CallMethod for each word, macro uploads among them (load_mme.instruction). A word may
        // change the shadow RAM mode for the next (a run of SET_SHADOW_RAM_CONTROL writes).
        for (u32 i = 0; i < amount; ++i) {
            const u32 argument = base_start[i];
            u32 value = argument;
            if (method == MAXWELL3D_REG_INDEX(shadow_ram_control) && fs.verify) [[unlikely]] {
                fs.control_writes[fs.control_count++ % fs.control_writes.size()] = {
                    argument, static_cast<u32>(fs.control), 3U};
            }
            if (tracked()) {
                fs.shadow[method] = argument;
            } else if (fs.control == Regs::ShadowRamControl::Replay) {
                value = fs.shadow[method];
            }
            if (VideoCommon::MmeCapture::active) {
                FrontCaptureMmeWrite(fs, method, value, false);
            }
            fs.regs[method] = value;
            FrontTrackInstanceLoop(fs, method, value); // DrawBegin runs for every word
            if (!execution_mask[method]) {
                continue;
            }
            switch (method) {
            case MAXWELL3D_REG_INDEX(shadow_ram_control):
                fs.control = static_cast<Regs::ShadowRamControl>(argument);
                fs.shadow[method] = argument; // The same word on the back (see FrontWrite)
                break;
            case MAXWELL3D_REG_INDEX(load_mme.instruction_ptr):
                GetNativeMacroEngine().ClearCode(value);
                break;
            case MAXWELL3D_REG_INDEX(load_mme.instruction):
                GetNativeMacroEngine().AddCode(fs.regs[MAXWELL3D_REG_INDEX(load_mme.instruction_ptr)], value);
                break;
            case MAXWELL3D_REG_INDEX(load_mme.start_address): {
                const auto positions = GetNativeMacroPositions();
                u32& pointer = fs.regs[MAXWELL3D_REG_INDEX(load_mme.start_address_ptr)];
                if (pointer < positions.size()) {
                    positions[pointer] = value;
                }
                ++pointer;
                break;
            }
            case MAXWELL3D_REG_INDEX(falcon[4]):
                fs.regs[MAXWELL3D_REG_INDEX(shadow_scratch)] = 1;
                break;
            default:
                if (!FrontHandledOutsideDrawManager(method)) {
                    fs.draw_pending = true;
                }
                break;
            }
        }
    }
    split.MultiMethod(this, method, base_start, amount, methods_pending, nullptr,
                      VideoCommon::GpuSplit::Writes::Noted);
    fs.sink_pending = false; // The back consumes the sink before a run.
    FrontNoteWrites(split, fs, method, amount);
    if (method == MAXWELL3D_REG_INDEX(report_semaphore.query) && amount != 0) {
        FrontNoteReport(split, fs);
    }
}

void Maxwell3D::FrontRunMacro(Core::System& system, VideoCommon::GpuSplit& split,
                              FrontState& fs, std::span<const u32> parameters) {
    const u32 method = fs.executing_macro;
    fs.executing_macro = 0;
    auto& engine = GetNativeMacroEngine();
    const auto positions = GetNativeMacroPositions();
    const u32 start = positions[((method - MacroRegistersStart) >> 1) % positions.size()];
    VideoCommon::Nx2Profile::CountMethod(method, false);
    namespace ListTrace = VideoCommon::ListMacroTrace;
    ListTrace::Call* const trace =
        ListTrace::g_enabled
            ? ListTrace::BeginCall(ListTrace::Engine::Maxwell3D, static_cast<EngineInterface*>(this),
                                   method, engine.native_code, engine.native_code_generation, start,
                                   parameters, native_data_ram, fs.regs)
            : nullptr;
    const bool on_back =
        (fs.back_generation == engine.native_code_generation &&
         start < fs.back_macro_kind.size() && fs.back_macro_kind[start] == 1 &&
         fs.back_escapes.load(std::memory_order_relaxed) == fs.back_escapes_seen)
            ? false
            : FrontRunOnBack(system, split, fs, engine, start, parameters);
    if (!on_back) {
        VideoCommon::Nx2Profile::Scope profile_scope{VideoCommon::Nx2Profile::Zone::Macro};
        if (Nx2ListIndirect::HasFrontHolds()) [[unlikely]] {
            if (auto* channel = Nx2ListIndirect::FindChannel(&native_data_ram);
                channel != nullptr && !channel->words.empty()) {
                ConcretizeListWords(split, rasterizer, *channel, native_data_ram, engine, start);
            }
        }
        const auto parameter_count = parameters.size();
        const auto read = [&](u32 address) {
            return address >= Regs::NUM_REGS ? 0U
                   : fs.method_flags[address].back_owned ? FrontRegister(split, fs, address)
                                                         : fs.regs[address];
        };
        const auto traced_read = [&](u32 address) {
            const u32 value = read(address);
            ListTrace::NoteRead(trace, address, value);
            return value;
        };
        constexpr u32 dma_read = 0x157, dma_read_fifoed = 0x158, dma_write = 0x159,
                      dma_reduction = 0x15a, dma_sync = 0x15c;
        const auto write = [&](u32 address, u32 value) {
            FrontWrite(split, fs, address, value, true, true);
            if (address == dma_read || address == dma_read_fifoed) [[unlikely]] {
                if (address == dma_read_fifoed && fs.parameters.data() != parameters.data()) {
                    fs.parameters.assign(parameters.begin(), parameters.end());
                }
                FrontDmaRead(split, fs, method, address, value);
            } else if (address == dma_write) [[unlikely]] {
                FrontDmaWrite(split, fs, value);
            } else if (address == dma_reduction) [[unlikely]] {
                FrontDmaReduction(split, fs, value);
            } else if (address == dma_sync) [[unlikely]] {
                FrontDmaSync(split, fs, value);
            }
        };
        const auto traced_emit = [&](u32 address, u32 value) {
            if (address >= MacroRegistersStart) {
                return false;
            }
            ListTrace::NoteWrite(trace, address, value);
            write(address, value);
            return true;
        };
#ifdef ARCHITECTURE_x86_64
        const auto compute_fast_track = [&fs]() noexcept {
            return !fs.verify && fs.state_blocks && fs.skip_same &&
                   (fs.control == Regs::ShadowRamControl::Track ||
                    fs.control == Regs::ShadowRamControl::TrackWithFilter) &&
                   !VideoCommon::Nx2Profile::Enabled() && !VideoCommon::MmeCapture::active;
        };
        struct FrontJitCtx {
            Maxwell3D* self;
            FrontState* fs;
            VideoCommon::GpuSplit* split;
            std::span<const u32> parameters;
            u32 macro_method;
            bool fast_track;
        };
        const auto front_jit_read = [](TuringMacroJit::State* st, u32 address) -> u32 {
            auto* const ctx = static_cast<FrontJitCtx*>(st->user);
            if (address >= Regs::NUM_REGS) [[unlikely]] {
                return 0U;
            }
            auto& fs_ref = *ctx->fs;
            return fs_ref.method_flags[address].back_owned
                       ? ctx->self->FrontRegister(*ctx->split, fs_ref, address)
                       : fs_ref.regs[address];
        };
        const auto front_jit_emit = [](TuringMacroJit::State* st, u32 address, u32 value) -> bool {
            if (address >= MacroRegistersStart) [[unlikely]] {
                return false;
            }
            auto* const ctx = static_cast<FrontJitCtx*>(st->user);
            auto& fs_ref = *ctx->fs;
            if (ctx->fast_track) [[likely]] {
                const auto flags = fs_ref.method_flags[address];
                if (flags.fast_state) [[likely]] {
                    if (fs_ref.regs[address] == value && fs_ref.shadow[address] == value) [[likely]] {
                        return true;
                    }
                    if (fs_ref.pending_instances != 0) [[unlikely]] {
                        ctx->self->FrontFlushInstances(*ctx->split, fs_ref);
                    }
                    if (!flags.keeps_instance_coalesce) [[likely]] {
                        fs_ref.instance_coalesce_ready = false;
                    }
                    fs_ref.shadow[address] = value;
                    fs_ref.regs[address] = value;
                    ctx->split->StateWrite(ctx->self, address, value, {flags.dirty0, flags.dirty1},
                                           !flags.fast_draw_param, fs_ref.draw_pending);
                    fs_ref.sink_pending = false;
                    return true;
                }
                if (flags.fast_cb_data) {
                    if (fs_ref.pending_instances != 0) [[unlikely]] {
                        ctx->self->FrontFlushInstances(*ctx->split, fs_ref);
                    }
                    fs_ref.instance_coalesce_ready = false;
                    fs_ref.shadow[address] = value;
                    fs_ref.regs[address] = value;
                    const u32 offset = fs_ref.regs[MAXWELL3D_REG_INDEX(const_buffer.offset)];
                    fs_ref.regs[MAXWELL3D_REG_INDEX(const_buffer.offset)] = offset + sizeof(u32);
                    const GPUVAddr cb_base =
                        (GPUVAddr{fs_ref.regs[MAXWELL3D_REG_INDEX(const_buffer.address_high)]}
                         << 32) |
                        fs_ref.regs[MAXWELL3D_REG_INDEX(const_buffer.address_low)];
                    ctx->split->CbDataWrite(ctx->self, ctx->self->memory_manager,
                                            address - FrontState::CbDataBase, cb_base + offset,
                                            value, fs_ref.draw_pending);
                    fs_ref.sink_pending = false;
                    return true;
                }
                if (flags.fast_cb_bind) {
                    ctx->self->FrontCbBind(*ctx->split, fs_ref, address, value);
                    return true;
                }
            }
            ctx->self->FrontWrite(*ctx->split, fs_ref, address, value, true, true);
            if (address == dma_read || address == dma_read_fifoed) [[unlikely]] {
                if (address == dma_read_fifoed && fs_ref.parameters.data() != ctx->parameters.data()) {
                    fs_ref.parameters.assign(ctx->parameters.begin(), ctx->parameters.end());
                }
                ctx->self->FrontDmaRead(*ctx->split, fs_ref, ctx->macro_method, address, value);
                if (address == dma_read_fifoed) {
                    st->params = st->fifo->data();
                    st->params_size = static_cast<u32>(st->fifo->size());
                }
            } else if (address == dma_write) [[unlikely]] {
                ctx->self->FrontDmaWrite(*ctx->split, fs_ref, value);
            } else if (address == dma_reduction) [[unlikely]] {
                ctx->self->FrontDmaReduction(*ctx->split, fs_ref, value);
            } else if (address == dma_sync) [[unlikely]] {
                ctx->self->FrontDmaSync(*ctx->split, fs_ref, value);
            }
            if (address == MAXWELL3D_REG_INDEX(shadow_ram_control)) [[unlikely]] {
                st->fast_skip_mask = nullptr;
                st->fast_shadow = nullptr;
                ctx->fast_track = !fs_ref.verify && fs_ref.state_blocks && fs_ref.skip_same &&
                                  (fs_ref.control == Regs::ShadowRamControl::Track ||
                                   fs_ref.control == Regs::ShadowRamControl::TrackWithFilter) &&
                                  !VideoCommon::Nx2Profile::Enabled() &&
                                  !VideoCommon::MmeCapture::active;
            }
            return true;
        };
        if (!engine.native_jit) [[unlikely]] {
            engine.native_jit = std::make_shared<TuringMacroJit>();
        }
        engine.native_jit->Prepare(engine.native_code, engine.native_code_generation);
        const auto dram = std::span<u32>{native_data_ram};
        TuringMacroJit::FastAccess fast_access{};
        if (trace != nullptr && trace->data_ram) [[unlikely]] {
            engine.native_interpreter.active_dram = &native_data_ram;
        } else if (trace == nullptr) {
            fast_access.regs = fs.regs.data();
            fast_access.read_mask = fs.fast_read_mask.data();
            fast_access.regs_limit = Regs::NUM_REGS;
            fast_access.control_method = MAXWELL3D_REG_INDEX(shadow_ram_control);
            if (!VideoCommon::MmeCapture::active && !VideoCommon::Nx2Profile::Enabled() &&
                fs.skip_same && fs.control != Regs::ShadowRamControl::Replay) {
                fast_access.skip_mask = fs.fast_skip_mask.data();
                if (fs.control == Regs::ShadowRamControl::Track ||
                    fs.control == Regs::ShadowRamControl::TrackWithFilter) {
                    fast_access.shadow = fs.shadow.data();
                }
            }
        }
        if (trace != nullptr && fs.parameters.data() != parameters.data()) [[unlikely]] {
            fs.parameters.assign(parameters.begin(), parameters.end());
        }
        FrontJitCtx jit_ctx{this, &fs, &split, parameters, method, compute_fast_track()};
        const auto result =
            trace == nullptr
                ? engine.native_jit->ExecuteRaw(start, parameters, fs.parameters, dram, &jit_ctx,
                                                +front_jit_emit, +front_jit_read, fast_access)
            : trace->data_ram
                ? engine.native_interpreter.Execute(engine.native_code, start, fs.parameters,
                                                    traced_read, traced_emit)
                : engine.native_jit->Execute(start, fs.parameters, dram, traced_read, traced_emit);
#else
        if (fs.parameters.data() != parameters.data()) {
            fs.parameters.assign(parameters.begin(), parameters.end());
        }
        engine.native_interpreter.active_dram = &native_data_ram;
        const auto result = engine.native_interpreter.Execute(engine.native_code, start,
                                                               fs.parameters, traced_read,
                                                               traced_emit);
#endif
        if (!result.success) {
            engine.native_execution_failed = true;
            LOG_ERROR(HW_GPU, "Native MME (split front) failed: start={:#x}, consumed={}/{}, error={}",
                      start, result.consumed, parameter_count, result.error);
        }
    }
    if (trace != nullptr) {
        ListTrace::EndCall(*trace, on_back, engine.native_interpreter.data_ram_reads,
                           engine.native_interpreter.data_ram_writes);
    }
    if (!fs.parameters.empty()) [[unlikely]] {
        fs.parameters.clear();
    }
    if (fs.pending_instances != 0) [[unlikely]] {
        FrontFlushInstances(split, fs);
    }
    if (fs.draw_pending) {
        fs.instance_coalesce_ready = false;
        fs.draw_pending = false;
        split.Defer([this, system_ptr = &system] { FinishFrontMacro(*system_ptr); },
                    VideoCommon::GpuSplit::FastDrawNeutral, VideoCommon::GpuSplit::Writes::Caches);
    }
    if (fs.verify && (++fs.calls & 4095) == 0) [[unlikely]] {
        FrontVerify(split, fs);
    }
}

// A macro whose code reads memory into its FIFO (MME_DMA_READ_FIFOED) and writes only registers
// BackWritable allows runs on the back, at its point of the method stream: it reads the words as
// a drained front would, and the front goes on without waiting for the work queued before it.
// The registers it can write (and, in a tracked shadow RAM mode, their entries) are the back's
// until the front writes them (FrontTakeOver) or needs them (FrontRegister). Returns whether the
// call went to the back.
bool Maxwell3D::FrontRunOnBack(Core::System& system, VideoCommon::GpuSplit& split, FrontState& fs,
                               const MacroEngine& engine, u32 start,
                               std::span<const u32> parameters) {
    using DrainSite = VideoCommon::DrainSite;
    using BackMacro = FrontState::BackMacro;
    if (parameters.size() > 0x1000) {
        return false;
    }
    // A macro the back ran wrote another register: the front's copies may be stale anywhere. It
    // runs on the front from now on, and the front takes the back's registers (FrontVerify).
    const auto take_escapes = [&] {
        fs.back_escapes_seen = fs.back_escapes.load(std::memory_order_acquire);
        for (const auto& macro : fs.back_macros) {
            if (macro && macro->back && macro->escaped.load(std::memory_order_relaxed)) {
                macro->back = false;
                if (macro->start < fs.back_macro_kind.size()) {
                    fs.back_macro_kind[macro->start] = 1;
                }
                fs.back_demoted.push_back(macro->start);
                LOG_ERROR(HW_GPU,
                          "Split back macro at {:#x} wrote outside the registers its code "
                          "can write; it runs on the front from now on",
                          macro->start);
            }
        }
        FrontVerify(split, fs);
    };
    if (fs.back_generation != engine.native_code_generation) {
        // The macros sent before run the code they were sent with, and check their records.
        WaitForBackMacros(split, fs.back_last, DrainSite::BackCode);
        if (fs.back_escapes.load(std::memory_order_relaxed) != fs.back_escapes_seen) {
            take_escapes();
        }
        fs.back_macros.clear();
        fs.back_macros.resize(engine.native_code.size() / 3);
        fs.back_macro_kind.assign(engine.native_code.size() / 3, 0);
        fs.back_generation = engine.native_code_generation;
        fs.back_code_copied = false;
    } else if (fs.back_escapes.load(std::memory_order_relaxed) != fs.back_escapes_seen) {
        take_escapes();
    }
    if (start >= fs.back_macros.size()) {
        return false;
    }
    auto& known = fs.back_macros[start];
    if (!known) {
        known = std::make_unique<BackMacro>();
        known->start = start;
        const auto effects = TuringMacroInterpreter::AnalyzeEffects(engine.native_code, start);
        const auto& methods = effects.methods;
        const bool fifo_read = std::ranges::binary_search(methods, 0x158U);
        if (fifo_read || std::ranges::binary_search(methods, 0x157U)) {
            std::string reason;
            if (std::ranges::find(fs.back_demoted, start) != fs.back_demoted.end()) {
                reason = "it wrote another register on the back before";
            } else if (!effects.methods_known) {
                reason = "it computes the method of a write";
            } else if (effects.data_ram) {
                reason = "it uses the data RAM";
            } else if (const auto it = std::ranges::find_if(
                           methods, [this](u32 m) { return !BackWritable(*this, m); });
                       it != methods.end()) {
                reason = fmt::format("it writes {:#x}", *it);
            }
            known->back = reason.empty() && fifo_read;
            if (known->back) {
                known->writes = methods;
                for (const u32 written : methods) {
                    known->write_set.set(written);
                }
            }
            static u32 logged{};
            if (logged < 32) {
                ++logged;
                LOG_INFO(HW_GPU, "Split macro at {:#x} reads memory and runs on the {}: {}", start,
                         known->back ? "back" : "front",
                         known->back ? fmt::format("writes {:#x}", fmt::join(methods, ","))
                                     : reason);
            }
        }
        fs.back_macro_kind[start] = known->back ? 2 : 1;
    }
    if (!known->back) {
        return false;
    }
    if (!fs.back_engine) {
        fs.back_engine = std::make_unique<MacroEngine>(true);
        fs.back_engine->native_turing = true;
    }
    MacroEngine& back = *fs.back_engine;
    if (!fs.back_code_copied) {
        // Nothing sent with the old code is left to run (waited for above).
        back.native_code = engine.native_code;
        back.native_code_generation = engine.native_code_generation;
        fs.back_code_copied = true;
    }
    FrontFlushInstances(split, fs);
    fs.instance_coalesce_ready = false;
    split.DeferWords(
        [this, system_ptr = &system, engine_ptr = &back, macro = known.get(),
         escapes = &fs.back_escapes](std::span<const u32> parameters) {
            // As ProcessMacro calls a macro, with the back's engine.
            namespace AsyncReadback = VideoCore::AsyncReadback;
            const bool profiled = VideoCommon::Nx2Profile::Enabled();
            const u64 start = profiled ? AsyncReadback::Now() : 0;
            ConsumeSink(*system_ptr);
            engine_ptr->split_writes = &macro->write_set;
            const u64 unexpected = engine_ptr->split_unexpected_writes;
            engine_ptr->Execute(*system_ptr, *this, macro->start, parameters);
            if (engine_ptr->split_unexpected_writes != unexpected) {
                macro->escaped.store(true, std::memory_order_relaxed);
                escapes->fetch_add(1, std::memory_order_release);
            }
            if (profiled) {
                AsyncReadback::CountBackMacro(AsyncReadback::Now() - start);
                AsyncReadback::MaybeReport();
            }
        },
        // The call itself does not end the fast draw path: the methods the macro calls end it
        // or not, as any method does.
        parameters, VideoCommon::GpuSplit::Writes::Caches,
        VideoCommon::GpuSplit::FastDrawNeutral);
    const u64 position = split.Position();
    fs.back_last = position;
    const bool tracked = fs.control == Regs::ShadowRamControl::Track ||
                         fs.control == Regs::ShadowRamControl::TrackWithFilter;
    for (const u32 written : known->writes) {
        fs.back_regs[written] = position;
        if (tracked) {
            fs.back_shadow[written] = position;
        }
        fs.method_flags[written].back_owned = true;
        if (FrontState::IsBindGroupConfig(written)) {
            fs.bound_cb[(written - FrontState::BindGroupBase) / FrontState::BindGroupStride] = {};
        }
        fs.UpdateFastFlags(written);
        FrontSyncFastMasks(fs, written);
    }
    return true;
}

// A register as the back holds it once it ran what the front sent: the front's copy, or the
// back's once it ran the last macro there that can write it. No entry sent after that macro
// writes the register (a front write takes it over first, a later macro there would be the one
// waited for), so the back's value stays until the front writes the register again.
u32 Maxwell3D::FrontRegister(VideoCommon::GpuSplit& split, FrontState& fs, u32 method) {
    if (fs.back_regs[method] != 0) {
        WaitForBackMacros(split, fs.back_regs[method], VideoCommon::DrainSite::BackRegister);
        fs.regs[method] = regs.reg_array[method];
        fs.back_regs[method] = 0;
        fs.method_flags[method].back_owned = fs.back_shadow[method] != 0;
        fs.UpdateFastFlags(method);
        FrontSyncFastMasks(fs, method);
    }
    return fs.regs[method];
}

// Before the front writes `method`: the register, and its shadow RAM entry unless the mode
// leaves that alone, are the front's again; a replay takes the entry from the back first (as
// FrontRegister). Returns whether the back may hold another value or entry than the front's
// copies, so that the write must be sent even if it seems to change nothing.
bool Maxwell3D::FrontTakeOver(VideoCommon::GpuSplit& split, FrontState& fs, u32 method) {
    using Control = Regs::ShadowRamControl;
    const bool tracked = fs.control == Control::Track || fs.control == Control::TrackWithFilter;
    if (fs.back_shadow[method] != 0 && fs.control == Control::Replay) {
        WaitForBackMacros(split, fs.back_shadow[method], VideoCommon::DrainSite::BackRegister);
        fs.shadow[method] = shadow_state.reg_array[method];
        fs.back_shadow[method] = 0;
    }
    const bool differs = fs.back_regs[method] != 0 || (tracked && fs.back_shadow[method] != 0);
    fs.back_regs[method] = 0;
    if (tracked) {
        fs.back_shadow[method] = 0;
    }
    fs.method_flags[method].back_owned = fs.back_shadow[method] != 0;
    if (FrontState::IsBindGroupConfig(method)) {
        fs.bound_cb[(method - FrontState::BindGroupBase) / FrontState::BindGroupStride] = {};
    }
    fs.UpdateFastFlags(method);
    FrontSyncFastMasks(fs, method);
    return differs;
}

void Maxwell3D::FrontFlushInstances(VideoCommon::GpuSplit& split, FrontState& fs) {
    if (fs.pending_instances != 0) {
        split.AddInstances(this, fs.pending_instances);
        fs.pending_instances = 0;
    }
}

void Maxwell3D::FrontSyncFastMasks(FrontState& fs, u32 method) const {
    if (method < Regs::NUM_REGS) {
        const auto flags = fs.method_flags[method];
        fs.fast_read_mask[method] = flags.back_owned ? 0U : 1U;
        fs.fast_skip_mask[method] =
            (!flags.back_owned && !flags.executable && !FrontState::IsDmaTrigger(method)) ? 1U
                                                                                          : 0U;
    }
}

void Maxwell3D::FrontTrackInstanceLoop(FrontState& fs, u32 method, u32 value) {
    switch (method) {
    case MAXWELL3D_REG_INDEX(draw.begin):
        // Instance id, bits 27:26: First leaves an instance loop, Subsequent enters one.
        if (((value >> 26) & 3) == 0) {
            fs.instance_loop = false;
        } else if (((value >> 26) & 3) == 1) {
            fs.instance_loop = true;
        }
        break;
    case MAXWELL3D_REG_INDEX(draw_inline_index):
    case MAXWELL3D_REG_INDEX(inline_index_2x16.even):
    case MAXWELL3D_REG_INDEX(inline_index_4x8.index0):
        fs.instance_loop = false; // DrawMode::InlineIndex: draw.end draws
        break;
    case MAXWELL3D_REG_INDEX(vertex_array_instance_first):
    case MAXWELL3D_REG_INDEX(vertex_array_instance_subsequent):
    case MAXWELL3D_REG_INDEX(inline_draw.index_count):
    case MAXWELL3D_REG_INDEX(inline_draw.vertex_count):
        fs.instance_loop = false; // They draw at once and leave DrawMode::General
        break;
    default:
        break;
    }
}

bool Maxwell3D::FrontSkipsLoopWrite(FrontState& fs, u32 method, u32 value, bool shadow_kept,
                                    bool from_macro) {
    FrontTrackInstanceLoop(fs, method, value);
    if (!fs.skip_same || fs.sink_pending || !shadow_kept || fs.regs[method] != value) {
        return false;
    }
    switch (method) {
    case MAXWELL3D_REG_INDEX(draw.begin):
        // Inside a macro's unbroken instance loop, repeating draw.begin(Subsequent) with the
        // identical value only increments instance_count; flushed before the next write or exit.
        if (from_macro && fs.instance_coalesce_ready && ((value >> 26) & 3) == 1) {
            ++fs.pending_instances;
            return true;
        }
        return false;
    case MAXWELL3D_REG_INDEX(draw.end):
        return fs.instance_loop && fs.method_flags[method].dirty0 == 0 &&
               fs.method_flags[method].dirty1 == 0;
    case MAXWELL3D_REG_INDEX(vertex_buffer.first):
    case MAXWELL3D_REG_INDEX(vertex_buffer.count):
        return fs.method_flags[method].dirty0 == 0 && fs.method_flags[method].dirty1 == 0;
    default:
        return false;
    }
}

// What the back can write to guest memory running the entry just sent, `amount` words of `method`
// (GpuSplit::Writes::Noted), for the macro DMA reads after it (FrontDmaRead). The executable
// methods (IsMethodExecutable) not named here change registers and host state only: bindings,
// barriers, counter resets, the WFI's host query copies, shadow RAM and macro code.
void Maxwell3D::FrontNoteWrites(VideoCommon::GpuSplit& split, const FrontState& fs, u32 method,
                                u32 amount) {
    constexpr u32 cb_data = MAXWELL3D_REG_INDEX(const_buffer.buffer);
    const auto address = [&fs](u32 high) {
        return (GPUVAddr{fs.regs[high]} << 32) | fs.regs[high + 1];
    };
    if (fs.draw_pending) {
        // A draw, or one an instance loop deferred to this entry (ProcessDirtyRegisters): where
        // its shaders store, and what the caches download for it, only the back knows. Guest
        // memory it writes through the caches only.
        split.NoteCacheWrite();
    }
    if (method >= cb_data && method < cb_data + 16) {
        // FrontWrite and FrontCallMultiMethod advanced the offset past these words already.
        const u32 bytes = amount * static_cast<u32>(sizeof(u32));
        const u32 offset = fs.regs[MAXWELL3D_REG_INDEX(const_buffer.offset)] - bytes;
        split.NoteWrite(memory_manager,
                        address(MAXWELL3D_REG_INDEX(const_buffer.address_high)) + offset, bytes);
        return;
    }
    switch (method) {
    case MAXWELL3D_REG_INDEX(report_semaphore.query):
        // CounterReport: the value and its timestamp, now or once the host result is in.
        split.NoteSemaphoreRelease(memory_manager,
                                   address(MAXWELL3D_REG_INDEX(report_semaphore.address_high)), 16);
        break;
    case MAXWELL3D_REG_INDEX(inline_data): {
        // Upload::State::ProcessData: lines of line_length_in bytes, pitch apart, or swizzled
        // into the destination surface.
        const auto launch =
            std::bit_cast<Regs::LaunchDMA>(fs.regs[MAXWELL3D_REG_INDEX(launch_dma)]);
        Upload::Registers upload;
        std::memcpy(&upload, fs.regs.data() + MAXWELL3D_REG_INDEX(upload), sizeof(upload));
        const auto range =
            Upload::UploadedRange(upload, launch.memory_layout == Regs::LaunchDMA::Layout::Pitch);
        split.NoteWrite(memory_manager, range.address, range.size);
        break;
    }
    case MAXWELL3D_REG_INDEX(render_enable.mode): {
        // A condition read from memory (ProcessQueryCondition) flushes every cache over it (also
        // under an override a macro the back ran may have set).
        constexpr u32 override_method = MAXWELL3D_REG_INDEX(render_enable_override);
        const auto mode =
            static_cast<Regs::RenderEnable::Mode>(fs.regs[MAXWELL3D_REG_INDEX(render_enable.mode)]);
        if ((fs.back_regs[override_method] != 0 ||
             static_cast<Regs::RenderEnable::Override>(fs.regs[override_method]) ==
                 Regs::RenderEnable::Override::UseRenderEnable) &&
            (mode == Regs::RenderEnable::Mode::Conditional ||
             mode == Regs::RenderEnable::Mode::IfEqual ||
             mode == Regs::RenderEnable::Mode::IfNotEqual)) {
            split.NoteCacheWrite();
        }
        break;
    }
    case MAXWELL3D_REG_INDEX(sync_info):
        // A syncpoint increment: macros read syncpoints through memory too (MemoryManager::Read
        // of the syncpoint shim), guest memory holds nothing new.
        split.NoteShimWrite();
        split.NoteSyncpointIncrement(fs.regs[MAXWELL3D_REG_INDEX(sync_info)] & 0xFFFFu,
                                     VideoCommon::GpuSplit::Landing::AtRun);
        break;
    default:
        break;
    }
}

void Maxwell3D::FrontDmaRead(VideoCommon::GpuSplit& split, FrontState& fs, u32 macro,
                             u32 method, u32 count) {
    const GPUVAddr source = (GPUVAddr{FrontRegister(split, fs, 0x154) & 0x1ffffff} << 32) |
                            FrontRegister(split, fs, 0x155);
    const u32 ram = FrontRegister(split, fs, 0x156);
    const u32 words = std::min<u32>(count, 0x1000);
    const size_t read_bytes = size_t{words} * sizeof(u32);
    std::vector<u32> diag_before;
    if (Tegra::Nx2CmdPageDiag::g_enabled) {
        diag_before.resize(words);
        memory_manager.ReadBlockUnsafe(source, diag_before.data(), read_bytes);
    }
    VideoCommon::Nx2Profile::CountDmaRead(macro);
    if (VideoCommon::Nx2Profile::Enabled()) {
        VideoCommon::Nx2Profile::Add(VideoCommon::Nx2Profile::Counter::DmaReadBytes, read_bytes);
    }
    // Drains the split, and has the back write out what its caches hold of the words: data the
    // GPU wrote (indirect draw arguments from a culling dispatch), reports the query cache holds
    // until their fence or host result (else the read returns stale occlusion counts).
    const auto write_out = [&] {
        split.Drain(VideoCommon::DrainSite::MacroDmaRead);
        if (VideoCommon::QueryDma::TraceEnabled()) {
            split.Run(
                [this, macro, method, source, read_bytes] {
                    if (VideoCommon::QueryDma::HasPendingQueries(memory_manager, *rasterizer,
                                                                 source, read_bytes)) {
                        VideoCommon::QueryDma::Trace(memory_manager, *rasterizer, macro, method,
                                                     source, read_bytes);
                    }
                },
                VideoCommon::DrainSite::MacroDmaFlush);
        }
        if (memory_manager.IsMemoryDirty(source, read_bytes, VideoCommon::CacheType::BufferCache)) {
            split.Run(
                [memory = &memory_manager, source, read_bytes] {
                    memory->FlushRegion(source, read_bytes, VideoCommon::CacheType::BufferCache);
                },
                VideoCommon::DrainSite::MacroDmaFlush);
        }
        split.Run(
            [this, source, read_bytes] {
                VideoCommon::QueryDma::FlushPending(memory_manager, *rasterizer, source,
                                                    read_bytes);
            },
            VideoCommon::DrainSite::MacroDmaFlush);
    };
    namespace AsyncReadback = VideoCore::AsyncReadback;
    const u64 wait_start = AsyncReadback::Now();
    // Only the work still queued that can write the words has to run first (FrontNoteWrites,
    // GpuSplit::WaitForWrites). Past it no entry can make them GPU-written or add reports there,
    // so the caches have nothing to write out unless they already hold it now.
    const bool waited = split.WaitForWrites(memory_manager, source, read_bytes);
    const bool drained =
        memory_manager.IsMemoryDirty(source, read_bytes, VideoCommon::CacheType::BufferCache) ||
        VideoCommon::QueryDma::HoldsReports(memory_manager, *rasterizer, source, read_bytes);
    if (drained) {
        write_out();
    }
    AsyncReadback::CountDmaRead(waited || drained, drained, AsyncReadback::Now() - wait_start);
    if (VideoCommon::Nx2Profile::Enabled()) {
        AsyncReadback::MaybeReport();
    }
    // EDEN_NX2_DMA_READ_VERIFY: a read made without draining the split drains it anyway and has
    // the caches write the words out, as a full drain would, and the macro gets those words.
    // CheckDmaRead counts the reads whose words differ from the ones read first.
    const bool verify = AsyncReadback::DmaReadVerify();
    std::vector<u32> undrained;
    std::vector<u32> checked;
    if (verify) {
        if (!drained) {
            for (u32 i = 0; i < words; ++i) {
                undrained.push_back(memory_manager.Read<u32>(source + u64{i} * sizeof(u32)));
            }
            write_out();
        }
        checked.reserve(words);
    }
    u32 changed{};
    for (u32 i = 0; i < words; ++i) {
        const u32 word = memory_manager.Read<u32>(source + u64{i} * sizeof(u32));
        if (method == 0x158) {
            fs.parameters.push_back(word);
        } else if (ram + i < native_data_ram.size()) {
            native_data_ram[ram + i] = word;
        }
        if (!diag_before.empty() && diag_before[i] != word) {
            ++changed;
        }
        if (verify) {
            checked.push_back(word);
        }
    }
    if (verify) {
        CheckDmaRead(macro, source, drained, waited, undrained, checked);
    }
    if (Tegra::Nx2CmdPageDiag::g_enabled) {
        bool gpu_written = false;
        for (GPUVAddr page = source & ~GPUVAddr{0xfff}; page < source + read_bytes; page += 0x1000) {
            const auto device = memory_manager.GpuToCpuAddress(page);
            gpu_written |= device && Tegra::Nx2IsGpuWritten(*device);
        }
        Tegra::Nx2CmdPageDiag::RecordDmaRead(source, words, changed, gpu_written);
    }
}

void Maxwell3D::FrontDmaWrite(VideoCommon::GpuSplit& split, FrontState& fs, u32 count) {
    const GPUVAddr dest = (GPUVAddr{FrontRegister(split, fs, 0x154) & 0x1ffffff} << 32) |
                          FrontRegister(split, fs, 0x155);
    const u32 ram = FrontRegister(split, fs, 0x156);
    const u32 words = std::min<u32>(count, 0x1000);
    if (words == 0) {
        return;
    }
    const size_t write_bytes = size_t{words} * sizeof(u32);
    split.WaitForWrites(memory_manager, dest, write_bytes);
    if (memory_manager.IsMemoryDirty(dest, write_bytes, VideoCommon::CacheType::BufferCache)) {
        split.Run(
            [memory = &memory_manager, dest, write_bytes] {
                memory->FlushRegion(dest, write_bytes, VideoCommon::CacheType::BufferCache);
            },
            VideoCommon::DrainSite::MacroDmaFlush);
    }
    std::array<u32, 0x1000> dma_words;
    for (u32 i = 0; i < words; ++i) {
        dma_words[i] = ram + i < native_data_ram.size() ? native_data_ram[ram + i] : 0U;
    }
    memory_manager.WriteBlockUnsafe(dest, dma_words.data(), write_bytes);
    split.Defer(
        [memory = &memory_manager, dest, write_bytes] {
            memory->InvalidateRegion(dest, write_bytes, VideoCommon::CacheType::BufferCache);
        },
        VideoCommon::GpuSplit::FastDrawNeutral, VideoCommon::GpuSplit::Writes::Noted);
    split.NoteWrite(memory_manager, dest, write_bytes);
}

void Maxwell3D::FrontDmaReduction(VideoCommon::GpuSplit& split, FrontState& fs, u32 control) {
    const GPUVAddr dest = (GPUVAddr{FrontRegister(split, fs, 0x154) & 0x1ffffff} << 32) |
                          FrontRegister(split, fs, 0x155);
    const u32 ram = FrontRegister(split, fs, 0x156);
    const bool is_64 = ((control >> 8) & 1) != 0;
    const size_t bytes = is_64 ? sizeof(u64) : sizeof(u32);
    split.WaitForWrites(memory_manager, dest, bytes);
    if (memory_manager.IsMemoryDirty(dest, bytes, VideoCommon::CacheType::BufferCache) ||
        VideoCommon::QueryDma::HoldsReports(memory_manager, *rasterizer, dest, bytes)) {
        split.Drain(VideoCommon::DrainSite::MacroDmaRead);
        if (memory_manager.IsMemoryDirty(dest, bytes, VideoCommon::CacheType::BufferCache)) {
            split.Run(
                [memory = &memory_manager, dest, bytes] {
                    memory->FlushRegion(dest, bytes, VideoCommon::CacheType::BufferCache);
                },
                VideoCommon::DrainSite::MacroDmaFlush);
        }
        split.Run(
            [this, dest, bytes] {
                VideoCommon::QueryDma::FlushPending(memory_manager, *rasterizer, dest, bytes);
            },
            VideoCommon::DrainSite::MacroDmaFlush);
    }
    if (is_64) {
        const u64 lo = ram < native_data_ram.size() ? native_data_ram[ram] : 0U;
        const u64 hi = ram + 1 < native_data_ram.size() ? native_data_ram[ram + 1] : 0U;
        const u64 operand = lo | (hi << 32);
        const u64 current = memory_manager.Read<u64>(dest);
        const u64 updated =
            TuringMacroInterpreter::ApplyDmaReduction<u64, s64>(control, current, operand);
        memory_manager.WriteBlockUnsafe(dest, &updated, sizeof(updated));
    } else {
        const u32 operand = ram < native_data_ram.size() ? native_data_ram[ram] : 0U;
        const u32 current = memory_manager.Read<u32>(dest);
        const u32 updated =
            TuringMacroInterpreter::ApplyDmaReduction<u32, s32>(control, current, operand);
        memory_manager.WriteBlockUnsafe(dest, &updated, sizeof(updated));
    }
    split.Defer(
        [memory = &memory_manager, dest, bytes] {
            memory->InvalidateRegion(dest, bytes, VideoCommon::CacheType::BufferCache);
        },
        VideoCommon::GpuSplit::FastDrawNeutral, VideoCommon::GpuSplit::Writes::Noted);
    split.NoteWrite(memory_manager, dest, bytes);
}

void Maxwell3D::FrontDmaSync(VideoCommon::GpuSplit& split, FrontState& fs, u32 value) {
    const u32 ram = FrontRegister(split, fs, 0x156);
    if (ram < native_data_ram.size()) {
        native_data_ram[ram] = value;
    }
}

void Maxwell3D::FrontVerify(VideoCommon::GpuSplit& split, FrontState& fs) {
    FrontFlushInstances(split, fs);
    split.Drain(VideoCommon::DrainSite::FrontVerify);
    static u64 checks{};
    static u64 differences{};
    ++checks;
    // State writes the back still holds in its method sink count as done.
    std::array<u32, Regs::NUM_REGS> expected;
    std::memcpy(expected.data(), regs.reg_array.data(), sizeof(expected));
    for (const auto& [method, value] : method_sink) {
        expected[method] = shadow_state.shadow_ram_control == Regs::ShadowRamControl::Replay
                               ? shadow_state.reg_array[method]
                               : value;
    }
    // What macros the back ran may have written, the front takes over (FrontRunOnBack).
    for (u32 i = 0; i < Regs::NUM_REGS; ++i) {
        if (fs.back_regs[i] != 0) {
            fs.regs[i] = expected[i];
        }
        if (fs.back_shadow[i] != 0) {
            fs.shadow[i] = shadow_state.reg_array[i];
        }
    }
    fs.back_regs.fill(0);
    fs.back_shadow.fill(0);
    for (u32 i = 0; i < Regs::NUM_REGS; ++i) {
        fs.method_flags[i].back_owned = false;
        fs.UpdateFastFlags(i);
        fs.fast_skip_mask[i] =
            (!fs.method_flags[i].executable && !FrontState::IsDmaTrigger(i)) ? 1U : 0U;
        fs.fast_read_mask[i] = 1U;
    }
    static u64 control_differences{};
    if ((fs.control != shadow_state.shadow_ram_control ||
         fs.shadow[MAXWELL3D_REG_INDEX(shadow_ram_control)] != shadow_state.reg_array[MAXWELL3D_REG_INDEX(shadow_ram_control)] ||
         fs.regs[MAXWELL3D_REG_INDEX(shadow_ram_control)] != expected[MAXWELL3D_REG_INDEX(shadow_ram_control)]) &&
        control_differences < 4) {
        LOG_WARNING(HW_GPU, "Split shadow RAM control writes, front ({} total) / back ({} total):",
                    fs.control_count, back_control_count);
        for (u32 i = 0; i < 16; ++i) {
            const auto& f = fs.control_writes[(fs.control_count + i) % 16];
            const auto& b = back_control_writes[(back_control_count + i) % 16];
            LOG_WARNING(HW_GPU, "  front {:#x} (mode {}, path {}) | back {:#x} (mode {}, last {})",
                        f.argument, f.before, f.path, b.argument, b.before, b.path);
        }
    }
    for (u32 i = 0; i < Regs::NUM_REGS; ++i) {
        if (fs.regs[i] != expected[i]) {
            if (differences++ < 64) {
                LOG_WARNING(HW_GPU, "Split front register {:#x}: front {:#x}, back {:#x}", i,
                            fs.regs[i], expected[i]);
            }
            fs.regs[i] = expected[i];
        }
    }
    if (fs.control != shadow_state.shadow_ram_control) {
        if (control_differences++ < 16) {
            LOG_WARNING(HW_GPU, "Split front shadow RAM control {} vs back {}",
                        static_cast<u32>(fs.control),
                        static_cast<u32>(shadow_state.shadow_ram_control));
        }
        fs.control = shadow_state.shadow_ram_control;
    }
    for (u32 i = 0; i < Regs::NUM_REGS; ++i) {
        if (fs.shadow[i] != shadow_state.reg_array[i]) {
            if (control_differences++ < 16) {
                LOG_WARNING(HW_GPU, "Split front shadow register {:#x}: front {:#x}, back {:#x}", i,
                            fs.shadow[i], shadow_state.reg_array[i]);
            }
            fs.shadow[i] = shadow_state.reg_array[i];
        }
    }
    if ((checks & 63) == 1) {
        LOG_INFO(HW_GPU, "Split front register checks: {} done, {} differences", checks, differences);
    }
}

void Maxwell3D::FinishFrontMacro(Core::System& system) {
    // What ProcessMacro and CallMacroMethod do around the macro.
    ConsumeSink(system);
    draw_manager.DrawDeferred(*this);
}

} // namespace Tegra::Engines
