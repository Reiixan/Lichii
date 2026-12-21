// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <memory>
#include <string>

#include "common/scope_exit.h"
#include "common/thread_worker.h"
#include "video_core/renderer_vulkan/vk_pipeline_library.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

struct FastLinkedGraphicsPipeline {
    /// Vertex-input and fragment-output interface libraries (cheap, per-pipeline).
    std::array<vk::Pipeline, 2> interface_libraries;
    /// Cached pre-rasterization and fragment shader libraries (shared across pipelines).
    std::array<std::shared_ptr<const GplLibrary>, 2> shader_libraries;
    vk::Pipeline pipeline;
};

namespace Detail {

[[nodiscard]] inline bool HasDynamicState(const VkPipelineDynamicStateCreateInfo* dynamic_ci,
                                          VkDynamicState state) noexcept {
    if (!dynamic_ci || !dynamic_ci->pDynamicStates) {
        return false;
    }
    const auto* begin = dynamic_ci->pDynamicStates;
    const auto* end = begin + dynamic_ci->dynamicStateCount;
    return std::find(begin, end, state) != end;
}

inline void HashStageCreateInfo(GplKeyWriter& writer, const VkPipelineShaderStageCreateInfo& stage,
                                const u128& spirv_hash) {
    writer.Add(stage.flags);
    writer.Add(stage.stage);
    writer.Add(spirv_hash);
    u32 required_subgroup_size{};
    for (const auto* next = static_cast<const VkBaseInStructure*>(stage.pNext); next != nullptr;
         next = next->pNext) {
        if (next->sType ==
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT) {
            const auto* sg =
                reinterpret_cast<const VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT*>(
                    next);
            required_subgroup_size = sg->requiredSubgroupSize;
        }
    }
    writer.Add(required_subgroup_size);
}

[[nodiscard]] inline std::string MakePreRasterLibraryKey(const VkGraphicsPipelineCreateInfo& whole,
                                                         const VkPipelineRasterizationStateCreateInfo& raster,
                                                         const u128& vs_spirv_hash) {
    GplKeyWriter writer;
    writer.Add(static_cast<u32>(GplPart::PreRasterization));
    writer.Add(whole.flags);
    writer.Add(whole.layout);
    writer.Add(whole.renderPass);
    writer.Add(whole.subpass);
    HashStageCreateInfo(writer, whole.pStages[0], vs_spirv_hash);
    if (whole.pViewportState) {
        writer.Add(whole.pViewportState->viewportCount);
        writer.Add(whole.pViewportState->scissorCount);
        for (const auto* next = static_cast<const VkBaseInStructure*>(whole.pViewportState->pNext);
             next != nullptr; next = next->pNext) {
            writer.Add(next->sType);
            if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_SWIZZLE_STATE_CREATE_INFO_NV) {
                const auto* sw =
                    reinterpret_cast<const VkPipelineViewportSwizzleStateCreateInfoNV*>(next);
                writer.Add(sw->viewportCount);
                for (u32 i = 0; i < sw->viewportCount; ++i) {
                    writer.Add(sw->pViewportSwizzles[i].x);
                    writer.Add(sw->pViewportSwizzles[i].y);
                    writer.Add(sw->pViewportSwizzles[i].z);
                    writer.Add(sw->pViewportSwizzles[i].w);
                }
            } else if (next->sType ==
                       VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT) {
                const auto* ndc =
                    reinterpret_cast<const VkPipelineViewportDepthClipControlCreateInfoEXT*>(next);
                writer.Add(ndc->negativeOneToOne);
            }
        }
    }
    writer.Add(raster.depthClampEnable);
    writer.Add(raster.rasterizerDiscardEnable);
    writer.Add(raster.polygonMode);
    writer.Add(raster.cullMode);
    writer.Add(raster.frontFace);
    writer.Add(raster.depthBiasEnable);
    writer.Add(raster.depthBiasConstantFactor);
    writer.Add(raster.depthBiasClamp);
    writer.Add(raster.depthBiasSlopeFactor);
    writer.Add(raster.lineWidth);
    bool dynamic_conservative_mode = false;
    bool dynamic_line_rasterization_mode = false;
    bool dynamic_line_stipple_enable = false;
    bool dynamic_line_stipple = false;
    if (whole.pDynamicState) {
        for (u32 i = 0; i < whole.pDynamicState->dynamicStateCount; ++i) {
            switch (whole.pDynamicState->pDynamicStates[i]) {
            case VK_DYNAMIC_STATE_CONSERVATIVE_RASTERIZATION_MODE_EXT:
                dynamic_conservative_mode = true;
                break;
            case VK_DYNAMIC_STATE_LINE_RASTERIZATION_MODE_EXT:
                dynamic_line_rasterization_mode = true;
                break;
            case VK_DYNAMIC_STATE_LINE_STIPPLE_ENABLE_EXT:
                dynamic_line_stipple_enable = true;
                break;
            case VK_DYNAMIC_STATE_LINE_STIPPLE_EXT:
                dynamic_line_stipple = true;
                break;
            default:
                break;
            }
        }
    }
    for (const auto* next = static_cast<const VkBaseInStructure*>(raster.pNext); next != nullptr;
         next = next->pNext) {
        writer.Add(next->sType);
        if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT) {
            const auto* line =
                reinterpret_cast<const VkPipelineRasterizationLineStateCreateInfoEXT*>(next);
            writer.Add(dynamic_line_rasterization_mode ? VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT
                                                       : line->lineRasterizationMode);
            writer.Add(dynamic_line_stipple_enable ? VkBool32{VK_FALSE} : line->stippledLineEnable);
            writer.Add(dynamic_line_stipple ? u32{0} : line->lineStippleFactor);
            writer.Add(dynamic_line_stipple ? u16{0} : line->lineStipplePattern);
        } else if (next->sType ==
                   VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT) {
            const auto* cons =
                reinterpret_cast<const VkPipelineRasterizationConservativeStateCreateInfoEXT*>(
                    next);
            writer.Add(dynamic_conservative_mode ? VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT
                                                 : cons->conservativeRasterizationMode);
            writer.Add(cons->extraPrimitiveOverestimationSize);
        } else if (next->sType ==
                   VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT) {
            const auto* pv =
                reinterpret_cast<const VkPipelineRasterizationProvokingVertexStateCreateInfoEXT*>(
                    next);
            writer.Add(pv->provokingVertexMode);
        }
    }
    if (whole.pDynamicState) {
        writer.Add(whole.pDynamicState->dynamicStateCount);
        for (u32 i = 0; i < whole.pDynamicState->dynamicStateCount; ++i) {
            writer.Add(whole.pDynamicState->pDynamicStates[i]);
        }
    }
    return writer.Data();
}

[[nodiscard]] inline std::string MakeFragmentLibraryKey(
    const VkGraphicsPipelineCreateInfo& whole,
    const VkPipelineMultisampleStateCreateInfo& multisample,
    const VkPipelineDepthStencilStateCreateInfo& depth, const u128& fs_spirv_hash) {
    GplKeyWriter writer;
    writer.Add(static_cast<u32>(GplPart::Fragment));
    writer.Add(whole.flags);
    writer.Add(whole.layout);
    writer.Add(whole.renderPass);
    writer.Add(whole.subpass);
    HashStageCreateInfo(writer, whole.pStages[1], fs_spirv_hash);
    writer.Add(multisample.rasterizationSamples);
    writer.Add(multisample.sampleShadingEnable);
    writer.Add(multisample.minSampleShading);
    writer.Add(multisample.alphaToCoverageEnable);
    writer.Add(multisample.alphaToOneEnable);
    writer.Add(depth.depthTestEnable);
    writer.Add(depth.depthWriteEnable);
    writer.Add(depth.depthCompareOp);
    writer.Add(depth.depthBoundsTestEnable);
    writer.Add(depth.stencilTestEnable);
    for (const VkStencilOpState& face : {depth.front, depth.back}) {
        writer.Add(face.failOp);
        writer.Add(face.passOp);
        writer.Add(face.depthFailOp);
        writer.Add(face.compareOp);
        writer.Add(face.compareMask);
        writer.Add(face.writeMask);
        writer.Add(face.reference);
    }
    writer.Add(depth.minDepthBounds);
    writer.Add(depth.maxDepthBounds);
    if (whole.pDynamicState) {
        writer.Add(whole.pDynamicState->dynamicStateCount);
        for (u32 i = 0; i < whole.pDynamicState->dynamicStateCount; ++i) {
            writer.Add(whole.pDynamicState->pDynamicStates[i]);
        }
    }
    return writer.Data();
}

} // namespace Detail

[[nodiscard]] inline FastLinkedGraphicsPipeline BuildFastLinkedGraphicsPipeline(
    const vk::Device& device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo& whole,
    Common::ThreadWorker& fragment_workers, GraphicsPipelineLibraryCache* library_cache = nullptr,
    const std::array<u128, 2>& stage_spirv_hashes = {},
    const std::array<u64, 2>& stage_shader_names = {}) {
    FastLinkedGraphicsPipeline result;
    const auto create = [&](const VkGraphicsPipelineCreateInfo& ci) {
        auto pipeline = device.CreateGraphicsPipeline(ci, cache);
        if (!pipeline) {
            throw vk::Exception{VK_ERROR_INITIALIZATION_FAILED};
        }
        return pipeline;
    };

    // Normalize static values of dynamic states so pipelines differing only in dynamic state
    // share the same cached shader libraries.
    auto rasterization = *whole.pRasterizationState;
    rasterization.rasterizerDiscardEnable = VK_FALSE;
    if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_CULL_MODE_EXT)) {
        rasterization.cullMode = VK_CULL_MODE_NONE;
    }
    if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_FRONT_FACE_EXT)) {
        rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    }
    if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE_EXT)) {
        rasterization.depthBiasEnable = VK_FALSE;
    }
    if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT)) {
        rasterization.depthClampEnable = VK_FALSE;
    }
    auto multisample = *whole.pMultisampleState;
    if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT)) {
        multisample.alphaToCoverageEnable = VK_FALSE;
    }
    if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_ALPHA_TO_ONE_ENABLE_EXT)) {
        multisample.alphaToOneEnable = VK_FALSE;
    }
    auto depth_stencil = *whole.pDepthStencilState;
    if (Detail::HasDynamicState(whole.pDynamicState, VK_DYNAMIC_STATE_DEPTH_BOUNDS)) {
        depth_stencil.minDepthBounds = 0.0f;
        depth_stencil.maxDepthBounds = 0.0f;
    }

    const auto build_library = [&](VkGraphicsPipelineLibraryFlagBitsEXT subset) {
        const bool vertex_input =
            subset == VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
        const bool pre_raster =
            subset == VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
        const bool fragment = subset == VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
        const bool output =
            subset == VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
        const VkGraphicsPipelineLibraryCreateInfoEXT library_ci{
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
            .flags = static_cast<VkGraphicsPipelineLibraryFlagsEXT>(subset),
        };
        return create({
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .pNext = &library_ci,
            .flags = whole.flags | VK_PIPELINE_CREATE_LIBRARY_BIT_KHR,
            .stageCount = pre_raster || fragment ? 1U : 0U,
            .pStages = pre_raster ? &whole.pStages[0] : fragment ? &whole.pStages[1] : nullptr,
            .pVertexInputState = vertex_input ? whole.pVertexInputState : nullptr,
            .pInputAssemblyState = vertex_input ? whole.pInputAssemblyState : nullptr,
            .pViewportState = pre_raster ? whole.pViewportState : nullptr,
            .pRasterizationState = pre_raster ? &rasterization : nullptr,
            .pMultisampleState = fragment || output ? &multisample : nullptr,
            .pDepthStencilState = fragment ? &depth_stencil : nullptr,
            .pColorBlendState = output ? whole.pColorBlendState : nullptr,
            .pDynamicState = whole.pDynamicState,
            .layout = pre_raster || fragment ? whole.layout : VK_NULL_HANDLE,
            .renderPass = vertex_input ? VK_NULL_HANDLE : whole.renderPass,
            .subpass = vertex_input ? 0U : whole.subpass,
        });
    };

    const auto get_pre_raster = [&]() -> std::shared_ptr<const GplLibrary> {
        if (!library_cache) {
            return std::make_shared<const GplLibrary>(
                GplLibrary{build_library(VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT)});
        }
        const std::string key =
            Detail::MakePreRasterLibraryKey(whole, rasterization, stage_spirv_hashes[0]);
        return library_cache->GetOrCreate(
            GplPart::PreRasterization, key,
            [&] {
                return GplLibrary{
                    build_library(VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT)};
            },
            stage_shader_names[0]);
    };

    const auto get_fragment = [&]() -> std::shared_ptr<const GplLibrary> {
        if (!library_cache) {
            return std::make_shared<const GplLibrary>(
                GplLibrary{build_library(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT)});
        }
        const std::string key =
            Detail::MakeFragmentLibraryKey(whole, multisample, depth_stencil, stage_spirv_hashes[1]);
        return library_cache->GetOrCreate(
            GplPart::Fragment, key,
            [&] {
                return GplLibrary{
                    build_library(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT)};
            },
            stage_shader_names[1]);
    };

    result.interface_libraries[0] =
        build_library(VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
    auto task = std::make_shared<std::packaged_task<std::shared_ptr<const GplLibrary>()>>(
        get_fragment);
    auto fragment = task->get_future();
    if (!fragment_workers.TryQueueWork([task] { (*task)(); })) {
        fragment = {};
    }
    SCOPE_EXIT {
        if (fragment.valid()) {
            fragment.wait();
        }
    };
    result.shader_libraries[0] = get_pre_raster();
    result.shader_libraries[1] = fragment.valid() ? fragment.get() : get_fragment();
    if (!result.shader_libraries[0] || !result.shader_libraries[1]) {
        throw vk::Exception{VK_ERROR_INITIALIZATION_FAILED};
    }
    result.interface_libraries[1] =
        build_library(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);

    const std::array handles{
        *result.interface_libraries[0],
        *result.shader_libraries[0]->pipeline,
        *result.shader_libraries[1]->pipeline,
        *result.interface_libraries[1],
    };
    const VkPipelineLibraryCreateInfoKHR link_ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR,
        .libraryCount = static_cast<u32>(handles.size()),
        .pLibraries = handles.data(),
    };
    const auto link_begin = std::chrono::steady_clock::now();
    result.pipeline = create({
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &link_ci,
        .flags = whole.flags,
        .layout = whole.layout,
        .renderPass = whole.renderPass,
        .subpass = whole.subpass,
    });
    if (library_cache) {
        library_cache->RecordLink(std::chrono::steady_clock::now() - link_begin);
    }
    return result;
}

} // namespace Vulkan
