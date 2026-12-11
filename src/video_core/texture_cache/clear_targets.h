// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/surface.h"

namespace VideoCommon {

/// The slot of the depth target, after the colour targets' slots.
inline constexpr u32 ClearDepthSlot = Tegra::Engines::Maxwell3D::Regs::NumRenderTargets;
/// A target not known by slot: it is identified by its address alone.
inline constexpr u32 ClearAnySlot = ~0U;

/// Whether the clear set up in `regs`, writing `layer_count` layers, writes the first layer of
/// what is bound: clear_surface.layer 0 and at least one layer.
[[nodiscard]] inline bool ClearWritesFirstLayer(const Tegra::Engines::Maxwell3D::Regs& regs,
                                                u32 layer_count) {
    return regs.clear_surface.layer == 0 && layer_count != 0;
}

/// Whether the clear set up in `regs` writes every channel or aspect of the bound target at
/// `gpu_addr`, of `format`, bound at `slot` (a colour slot, ClearDepthSlot, or ClearAnySlot).
/// - A colour target is written only if it is the one the clear names (clear_surface.RT, mapped
///   to itself) with R, G, B and A all set. A format with fewer channels cleared with only its
///   own channels set is written whole too, but is not counted as written: a known conservative
///   case, which only keeps its upload.
/// - A depth target needs Z, a stencil one S with a full stencil mask, and a combined one both.
///   The mask is full when its 8 bits are set. A mask of 0 is not: OpenGL's clear honours it and
///   writes no stencil bits (Vulkan's clears the whole stencil then, a host quirk this does not
///   rely on; there it costs only an upload the clear overwrites).
/// It says nothing about the area the clear covers.
[[nodiscard]] inline bool ClearWritesTarget(const Tegra::Engines::Maxwell3D::Regs& regs,
                                            VideoCore::Surface::PixelFormat format,
                                            GPUVAddr gpu_addr, u32 slot) {
    using Tegra::Engines::Maxwell3D;
    const auto& surface = regs.clear_surface;
    const bool depth_slot = slot == ClearDepthSlot || slot == ClearAnySlot;
    const bool is_depth_target = depth_slot && regs.zeta_enable && regs.zeta.Address() == gpu_addr;
    const u32 stencil_mask = regs.stencil_front_mask;
    const bool full_stencil = surface.S && (stencil_mask & 0xFF) == 0xFF;
    switch (VideoCore::Surface::GetFormatType(format)) {
    case VideoCore::Surface::SurfaceType::ColorTexture: {
        // OpenGL clears draw buffer RT, which writes target rt_control.Map(RT).
        const u32 index = surface.RT;
        return surface.R && surface.G && surface.B && surface.A &&
               (slot == ClearAnySlot || slot == index) &&
               index < Maxwell3D::Regs::NumRenderTargets && index < regs.rt_control.count &&
               regs.rt_control.Map(index) == index && regs.rt[index].Address() == gpu_addr;
    }
    case VideoCore::Surface::SurfaceType::Depth:
        return is_depth_target && surface.Z;
    case VideoCore::Surface::SurfaceType::Stencil:
        return is_depth_target && full_stencil;
    case VideoCore::Surface::SurfaceType::DepthStencil:
        return is_depth_target && surface.Z && full_stencil;
    default:
        return false;
    }
}

/// Whether the clear set up in `regs` covers all of a `width` x `height` target, judged from the
/// guest's registers (not the host's possibly rescaled rect): the surface clip spans the target
/// (as TextureCache::ClearCovers), a scissor, when the clear uses it, is off or spans it, and no
/// clear rect or viewport clip narrows it. Smaller attachments bound with it are not seen here.
/// A clear rect or viewport clip is never counted as covering: a known conservative case.
[[nodiscard]] inline bool ClearCoversTarget(const Tegra::Engines::Maxwell3D::Regs& regs, u32 width,
                                            u32 height) {
    using Tegra::Engines::Maxwell3D;
    // The render area is the surface clip's size.
    if (regs.surface_clip.width < width || regs.surface_clip.height < height ||
        regs.clear_control.use_clear_rect || regs.clear_control.use_viewport_clip0) {
        return false;
    }
    const auto& scissor = regs.scissor_test[0];
    if (!regs.clear_control.use_scissor || !scissor.enable) {
        return true;
    }
    // A lower left origin flips the scissor's rows within the surface clip (as GetScissorState).
    const bool lower_left =
        regs.window_origin.mode != Maxwell3D::Regs::WindowOrigin::Mode::UpperLeft;
    const s64 clip_height = regs.surface_clip.height;
    const s64 min_y = lower_left ? clip_height - scissor.max_y : s64{scissor.min_y};
    const s64 max_y = lower_left ? clip_height - scissor.min_y : s64{scissor.max_y};
    return scissor.min_x == 0 && scissor.max_x >= width && min_y <= 0 && max_y >= s64{height};
}

/// Whether a host render area (rescaled: `(size * up_scale) >> down_shift`) spans a `width` x
/// `height` target. A smaller attachment bound with the target narrows the render area, and the
/// clear with it, where the guest's registers still cover the target.
[[nodiscard]] constexpr bool RenderAreaCoversTarget(u32 area_width, u32 area_height, u32 width,
                                                    u32 height, u32 up_scale, u32 down_shift) {
    return area_width >= (width * up_scale) >> down_shift &&
           area_height >= (height * up_scale) >> down_shift;
}

} // namespace VideoCommon
