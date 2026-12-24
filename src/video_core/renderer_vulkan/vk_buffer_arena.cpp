// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <bit>
#include <cstdlib>
#include <string>

#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>

#include "common/logging.h"
#include "common/settings.h"
#include "video_core/buffer_cache/buffer_cache_base.h"
#include "video_core/gpu_split.h"
#include "video_core/nx2_perf.h"
#include "video_core/renderer_vulkan/vk_buffer_arena.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {
namespace {
constexpr VkMemoryBarrier COPY_READ_BARRIER{
    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
    .pNext = nullptr,
    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
};
constexpr VkMemoryBarrier COPY_WRITE_BARRIER{
    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
    .pNext = nullptr,
    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
};
constexpr VkMemoryBarrier POST_COPY_BARRIER{
    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
    .pNext = nullptr,
    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
    .dstAccessMask =
        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT,
};
using VertexArray = boost::container::static_vector<VkDeviceSize, VideoCommon::NUM_VERTEX_BUFFERS>;
using HandleArray = boost::container::static_vector<VkBuffer, VideoCommon::NUM_VERTEX_BUFFERS>;

void RecordVerticesRange(Scheduler& scheduler, u32 first, bool extended, bool pass_strides,
                         std::span<const VkBuffer> buffers, std::span<const u64> offsets,
                         std::span<const u64> sizes, std::span<const u64> strides) {
    const size_t count = buffers.size();
    if (count == 0) {
        return;
    }
    if (count == 1) {
        if (extended) {
            scheduler.Record([first, buffer = buffers[0], offset = offsets[0], size = sizes[0],
                              stride = strides[0], pass_strides](vk::CommandBuffer cmdbuf) {
                cmdbuf.BindVertexBuffers2EXT(first, 1, &buffer, &offset, &size,
                                             pass_strides ? &stride : nullptr);
            });
        } else {
            scheduler.Record([first, buffer = buffers[0], offset = offsets[0]](
                                 vk::CommandBuffer cmdbuf) {
                cmdbuf.BindVertexBuffer(first, buffer, offset);
            });
        }
        return;
    }
    if (count <= 4) {
        std::array<VkBuffer, 4> small_buffers{};
        std::array<VkDeviceSize, 4> small_offsets{};
        for (size_t i = 0; i < count; ++i) {
            small_buffers[i] = buffers[i];
            small_offsets[i] = offsets[i];
        }
        if (extended) {
            std::array<VkDeviceSize, 4> small_sizes{};
            std::array<VkDeviceSize, 4> small_strides{};
            for (size_t i = 0; i < count; ++i) {
                small_sizes[i] = sizes[i];
                small_strides[i] = strides[i];
            }
            scheduler.Record([first, count = static_cast<u32>(count), small_buffers, small_offsets,
                              small_sizes, small_strides, pass_strides](vk::CommandBuffer cmdbuf) {
                cmdbuf.BindVertexBuffers2EXT(first, count, small_buffers.data(),
                                             small_offsets.data(), small_sizes.data(),
                                             pass_strides ? small_strides.data() : nullptr);
            });
        } else {
            scheduler.Record([first, count = static_cast<u32>(count), small_buffers,
                              small_offsets](vk::CommandBuffer cmdbuf) {
                cmdbuf.BindVertexBuffers(first, count, small_buffers.data(), small_offsets.data());
            });
        }
        return;
    }
    HandleArray vec_buffers{buffers.begin(), buffers.end()};
    VertexArray vec_offsets{offsets.begin(), offsets.end()};
    if (extended) {
        VertexArray vec_sizes{sizes.begin(), sizes.end()};
        VertexArray vec_strides{strides.begin(), strides.end()};
        scheduler.Record([first, buffers = std::move(vec_buffers), offsets = std::move(vec_offsets),
                          sizes = std::move(vec_sizes), strides = std::move(vec_strides),
                          pass_strides](vk::CommandBuffer cmdbuf) {
            cmdbuf.BindVertexBuffers2EXT(first, static_cast<u32>(buffers.size()), buffers.data(),
                                         offsets.data(), sizes.data(),
                                         pass_strides ? strides.data() : nullptr);
        });
        return;
    }
    scheduler.Record([first, buffers = std::move(vec_buffers), offsets = std::move(vec_offsets)](
                         vk::CommandBuffer cmdbuf) {
        cmdbuf.BindVertexBuffers(first, static_cast<u32>(buffers.size()), buffers.data(),
                                 offsets.data());
    });
}

void RecordFeedback(Scheduler& scheduler, u32 first, HandleArray&& buffers, VertexArray&& offsets,
                    VertexArray&& sizes) {
    scheduler.Record([first, buffers = std::move(buffers), offsets = std::move(offsets),
                      sizes = std::move(sizes)](vk::CommandBuffer cmdbuf) {
        cmdbuf.BindTransformFeedbackBuffersEXT(first, static_cast<u32>(buffers.size()),
                                               buffers.data(), offsets.data(), sizes.data());
    });
}
} // Anonymous namespace

BufferArena::BufferArena(const Device& device_, Scheduler& scheduler_)
    : device{device_}, scheduler{scheduler_}, enabled{scheduler_.BufferArenaEnabled()},
      // As the pipeline cache's has_dynamic_vertex_input, which pipelines' keys must match.
      pass_strides{!(device_.IsExtVertexInputDynamicStateSupported() &&
                     Settings::values.vertex_input_dynamic_state.GetValue())} {
    checks_records.store(enabled, std::memory_order_relaxed);
    if (enabled) {
        LOG_INFO(Render_Vulkan, "EDEN_NX2_BUFFER_ARENA: buffer commands queued by value");
    }
}

BufferArena::~BufferArena() {
    if (pending == this) {
        pending = nullptr;
    }
    if (ChecksVertexReads()) {
        LOG_INFO(Render_Vulkan,
                 "Vertex bind check: {} draws checked, {} draws read vertex buffers not bound in "
                 "their command buffer, {} of those draws with no vertex buffer bound in it",
                 vertex_checks, vertex_misses, vertex_unbound);
    }
    if (!enabled) {
        return;
    }
    LOG_INFO(Render_Vulkan,
             "Buffer arena: {} records in {} plays, {} run at once off the scheduler's owner, {} "
             "immediate buffer side paths; {} buffer side records outside the arena (must be 0)",
             played_records, plays, direct_records, immediates.load(std::memory_order_relaxed),
             outside_records.load(std::memory_order_relaxed));
    if (unlend_seen || clock.OutOfOrderMaps() != 0) {
        LOG_INFO(Render_Vulkan,
                 "Buffer arena clock: must be 0: {} stamps taken on GPURender outside a lent call, "
                 "{} collected batches whose stamp moved before the post, {} batches mapped out of "
                 "order",
                 unowned_stamps, moved_collects, clock.OutOfOrderMaps());
    }
}

template <typename Body, typename E>
void BufferArena::Submit(Op op, const Body& body, std::span<const E> array) {
    if (enabled) {
        if (collecting != nullptr) {
            if (collecting->Empty()) {
                collect_stamp = clock.Now();
            }
            collecting->Push(static_cast<u16>(op), body, array);
            return;
        }
        if (VideoCommon::GpuSplit::OwnsScheduler()) {
            queued.Push(static_cast<u16>(op), body, array);
            pending = this;
            return;
        }
        ++direct_records;
    }
    Exec(body, array);
}

void BufferArena::OutsideRenderPass(std::source_location location) {
    Submit(Op::OutsideRenderPass, OutsideBody{location});
}

void BufferArena::Copy(VkBuffer src, VkBuffer dst, std::span<const VkBufferCopy> copies,
                       CopyMode mode, bool barrier) {
    Submit(Op::Copy, CopyBody{src, dst, mode, barrier}, copies);
}

void BufferArena::CopyBarrier(Barrier barrier) {
    Submit(Op::CopyBarrier, BarrierBody{barrier});
}

void BufferArena::Clear(VkBuffer buffer, u32 offset, size_t size, u32 value) {
    Submit(Op::Clear, ClearBody{buffer, u64{size}, offset, value});
}

void BufferArena::Fill(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size,
                       VkAccessFlags dst_access) {
    Submit(Op::Fill, FillBody{buffer, offset, size, dst_access});
}

void BufferArena::IndexTable(VkBuffer src, VkDeviceSize src_offset, VkBuffer dst,
                             VkDeviceSize size) {
    Scheduler::CountCopy();
    Submit(Op::IndexTable, IndexTableBody{src, dst, src_offset, size});
}

void BufferArena::BindIndex(VkBuffer buffer, VkDeviceSize offset, VkIndexType type,
                            bool tracked) {
    Submit(Op::BindIndex, BindIndexBody{buffer, offset, type, tracked});
}

void BufferArena::BindVertex(u32 index, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size,
                             VkDeviceSize stride, bool extended) {
    Submit(Op::BindVertex, BindVertexBody{buffer, offset, size, stride, index, extended});
}

void BufferArena::BindVertices(u32 first, std::span<const VkBuffer> buffers,
                               std::span<const u64> offsets, std::span<const u64> sizes,
                               std::span<const u64> strides, bool extended) {
    if (!enabled) {
        const size_t count = buffers.size();
        if (count == 0) {
            return;
        }
        NoteVerticesBound(first, count);
        size_t begin = 0;
        size_t end = count;
        if (!VideoCommon::Nx2Perf::Verify() && first + count <= bound_vertices.size()) {
            const u64 epoch = scheduler.RecordingEpoch();
            const auto matches = [&](size_t i) {
                const auto& cur = bound_vertices[first + i];
                if (!cur.valid || cur.epoch != epoch || cur.extended != extended ||
                    cur.buffer != buffers[i] || cur.offset != offsets[i]) {
                    return false;
                }
                return !extended || (cur.size == sizes[i] && cur.stride == strides[i]);
            };
            while (begin < end && matches(begin)) {
                ++begin;
            }
            while (end > begin && matches(end - 1)) {
                --end;
            }
            if (begin == end) {
                return;
            }
            for (size_t i = begin; i < end; ++i) {
                bound_vertices[first + i] = BoundVertexState{
                    .buffer = buffers[i],
                    .offset = offsets[i],
                    .size = extended ? sizes[i] : 0,
                    .stride = extended ? strides[i] : 0,
                    .epoch = epoch,
                    .extended = extended,
                    .valid = true,
                };
            }
        }
        const size_t len = end - begin;
        RecordVerticesRange(scheduler, first + static_cast<u32>(begin), extended, pass_strides,
                            buffers.subspan(begin, len), offsets.subspan(begin, len),
                            extended ? sizes.subspan(begin, len) : std::span<const u64>{},
                            extended ? strides.subspan(begin, len) : std::span<const u64>{});
        return;
    }
    boost::container::static_vector<VertexBinding, VideoCommon::NUM_VERTEX_BUFFERS> bindings;
    for (size_t i = 0; i < buffers.size(); ++i) {
        bindings.push_back({buffers[i], offsets[i], sizes[i], strides[i]});
    }
    Submit(Op::BindVertices, BindVerticesBody{first, extended},
           std::span<const VertexBinding>{bindings});
}

bool BufferArena::ChecksVertexReads() noexcept {
    static const bool checks = [] {
        const char* const value = std::getenv("EDEN_NX2_VERTEX_BIND_CHECK");
        return value != nullptr && value[0] != '\0' && value[0] != '0';
    }();
    return checks;
}

void BufferArena::CheckVertexReads(const VertexReads& reads) {
    Submit(Op::CheckVertexReads, reads);
}

void BufferArena::BindTransformFeedback(u32 first, std::span<const VkBuffer> buffers,
                                        std::span<const u64> offsets, std::span<const u64> sizes) {
    if (!enabled) {
        offsets = offsets.first(buffers.size());
        sizes = sizes.first(buffers.size());
        RecordFeedback(scheduler, first, HandleArray{buffers.begin(), buffers.end()},
                       VertexArray{offsets.begin(), offsets.end()},
                       VertexArray{sizes.begin(), sizes.end()});
        return;
    }
    boost::container::static_vector<VertexBinding, VideoCommon::NUM_VERTEX_BUFFERS> bindings;
    for (size_t i = 0; i < buffers.size(); ++i) {
        bindings.push_back({buffers[i], offsets[i], sizes[i], 0});
    }
    Submit(Op::BindTransformFeedback, BindFeedbackBody{first}, std::span<const VertexBinding>{bindings});
}

u64 BufferArena::NowSlow() const noexcept {
    return scheduler.CurrentTick();
}

bool BufferArena::IsFree(u64 stamp) const noexcept {
    if (!enabled) {
        return scheduler.IsFree(stamp);
    }
    return clock.IsFree(stamp, [this](u64 tick) { return scheduler.IsFree(tick); });
}

bool BufferArena::IsFreeFastSlow(u64 stamp, u64 now) const noexcept {
    if (!enabled) {
        return scheduler.IsFree(stamp);
    }
    back_clock_stamp = now >> 6;
    back_mapped_cache = clock.Mapped();
    back_gpu_tick_cache = scheduler.KnownGpuTick();
    if (stamp > back_mapped_cache) [[likely]] {
        return false;
    }
    return clock.TickAt(stamp, back_mapped_cache) <= back_gpu_tick_cache;
}

std::optional<u64> BufferArena::TickOf(u64 stamp) const noexcept {
    if (!enabled) {
        return stamp;
    }
    return clock.TickOf(stamp);
}

void BufferArena::Play() {
    if (pending == this) {
        pending = nullptr;
    }
    if (queued.Empty()) {
        return;
    }
    play.Swap(queued);
    NoteStamp();
    clock.Map(scheduler.CurrentTick());
    PlayRecords(play);
    play.Clear();
}

void BufferArena::PlayCollected(const VideoCommon::CommandArena& commands, u64 stamp,
                                u32 ensure_vertex_mask) {
    clock.Map(stamp, scheduler.CurrentTick());
    std::optional<VertexReads> deferred_reads;
    if (!commands.Empty()) {
        PlayRecords(commands, ensure_vertex_mask != 0 ? &deferred_reads : nullptr);
    }
    if (ensure_vertex_mask != 0) {
        RebindVerticesIfNewCommandBuffer(ensure_vertex_mask);
    }
    if (deferred_reads) {
        Exec(*deferred_reads, {});
    }
}

void BufferArena::RebindVerticesIfNewCommandBuffer(u32 enabled_mask) {
    const u64 epoch = scheduler.RecordingEpoch();
    if (epoch != last_vertex_epoch) {
        last_vertex_epoch = epoch;
        bound_in_epoch_mask = 0;
    }
    u32 missing = enabled_mask & ~bound_in_epoch_mask;
    if (missing == 0) {
        return;
    }
    HandleArray buffers;
    VertexArray offsets, sizes, strides;
    u32 run_first = 0;
    bool run_extended = false;
    const auto flush_run = [&] {
        if (buffers.empty()) {
            return;
        }
        NoteVerticesBound(run_first, buffers.size());
        RecordVerticesRange(scheduler, run_first, run_extended, pass_strides, buffers, offsets,
                            sizes, strides);
        buffers.clear();
        offsets.clear();
        sizes.clear();
        strides.clear();
    };
    while (missing != 0) {
        const u32 slot = static_cast<u32>(std::countr_zero(missing));
        missing &= missing - 1;
        if (slot >= bound_vertices.size() || !bound_vertices[slot].valid) {
            flush_run();
            continue;
        }
        const auto& b = bound_vertices[slot];
        if (!buffers.empty() &&
            (slot != run_first + buffers.size() || b.extended != run_extended)) {
            flush_run();
        }
        if (buffers.empty()) {
            run_first = slot;
            run_extended = b.extended;
        }
        buffers.push_back(b.buffer);
        offsets.push_back(b.offset);
        sizes.push_back(b.size);
        strides.push_back(b.stride);
        bound_in_epoch_mask |= 1u << slot;
    }
    flush_run();
}

void BufferArena::PlayRecords(const VideoCommon::CommandArena& commands,
                              std::optional<VertexReads>* deferred_vertex_reads) {
    ++plays;
    played_records += commands.Records();
    playing = true;
    using Arena = VideoCommon::CommandArena;
    commands.ForEach([this, deferred_vertex_reads](u16 kind, const u8* record) {
        switch (static_cast<Op>(kind)) {
        case Op::OutsideRenderPass:
            Exec(Arena::Body<OutsideBody>(record), {});
            break;
        case Op::Copy:
            Exec(Arena::Body<CopyBody>(record), Arena::Array<CopyBody, VkBufferCopy>(record));
            break;
        case Op::CopyBarrier:
            Exec(Arena::Body<BarrierBody>(record), {});
            break;
        case Op::Clear:
            Exec(Arena::Body<ClearBody>(record), {});
            break;
        case Op::Fill:
            Exec(Arena::Body<FillBody>(record), {});
            break;
        case Op::IndexTable:
            Exec(Arena::Body<IndexTableBody>(record), {});
            break;
        case Op::BindIndex:
            Exec(Arena::Body<BindIndexBody>(record), {});
            break;
        case Op::BindVertex:
            Exec(Arena::Body<BindVertexBody>(record), {});
            break;
        case Op::BindVertices:
            Exec(Arena::Body<BindVerticesBody>(record),
                 Arena::Array<BindVerticesBody, VertexBinding>(record));
            break;
        case Op::BindTransformFeedback:
            Exec(Arena::Body<BindFeedbackBody>(record),
                 Arena::Array<BindFeedbackBody, VertexBinding>(record));
            break;
        case Op::CheckVertexReads:
            if (deferred_vertex_reads != nullptr) {
                *deferred_vertex_reads = Arena::Body<VertexReads>(record);
            } else {
                Exec(Arena::Body<VertexReads>(record), {});
            }
            break;
        }
    });
    playing = false;
}

void BufferArena::TickFrame() {
    if (enabled && queued.Empty()) {
        NoteStamp();
        clock.Map(scheduler.CurrentTick());
    }
}

void BufferArena::CheckRecord(const char* where, std::source_location location) {
    if (side_depth == 0 || playing || immediate_depth != 0 ||
        !checks_records.load(std::memory_order_relaxed)) {
        return;
    }
    if (outside_records.fetch_add(1, std::memory_order_relaxed) < 16) {
        LOG_ERROR(Render_Vulkan, "{} from the buffer side outside the arena at {}:{}", where,
                  location.file_name(), location.line());
    }
}

BufferArena::ImmediateScope::ImmediateScope(BufferArena& arena) noexcept : enabled{arena.enabled} {
    if (enabled) {
        ++immediate_depth;
        arena.immediates.fetch_add(1, std::memory_order_relaxed);
    }
}

void BufferArena::Exec(const OutsideBody& body, std::span<const u8>) {
    scheduler.RequestOutsideRenderPassOperationContext(body.location);
}

void BufferArena::Exec(const CopyBody& body, std::span<const VkBufferCopy> span) {
    if (body.mode == CopyMode::Batched) {
        scheduler.RecordUpload(body.src, body.dst, span);
        return;
    }
    if (body.mode == CopyMode::UploadBuffer) {
        if (!scheduler.IsRenderPassActive()) {
            scheduler.RecordUpload(body.src, body.dst, span);
            return;
        }
        boost::container::small_vector<VkBufferCopy, 8> copies(span.begin(), span.end());
        scheduler.RecordUploadBuffer(
            [src = body.src, dst = body.dst, copies = std::move(copies)](
                vk::CommandBuffer upload_cmdbuf) {
                upload_cmdbuf.CopyBuffer(src, dst, copies);
            });
        return;
    }
    scheduler.RecordWithArray<VkBufferCopy>(
        span, [src = body.src, dst = body.dst, barrier = body.barrier](
                  std::span<const VkBufferCopy> copies) {
            return [src, dst, copies, barrier](vk::CommandBuffer cmdbuf) {
                if (barrier) {
                    cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER,
                                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, COPY_READ_BARRIER);
                }
                cmdbuf.CopyBuffer(src, dst, copies);
                if (barrier) {
                    // Later transfers too: a reordered upload of the same bytes in a later
                    // submission has no barrier of its own before it.
                    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                           vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, 0,
                                           COPY_WRITE_BARRIER);
                }
            };
        });
}

void BufferArena::Exec(const BarrierBody& body, std::span<const u8>) {
    switch (body.barrier) {
    case Barrier::PreCopy:
        scheduler.Record([](vk::CommandBuffer cmdbuf) {
            cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, 0, COPY_READ_BARRIER);
        });
        return;
    case Barrier::PostCopy:
        scheduler.Record([](vk::CommandBuffer cmdbuf) {
            // Copies bracketed explicitly need the same ordering as CopyBuffer(barrier = true),
            // and host reads as well, as the query cache's value syncs had (Barriers).
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER_HOST, 0,
                                   POST_COPY_BARRIER);
        });
        return;
    case Barrier::HostRead:
        scheduler.Record([](vk::CommandBuffer cmdbuf) {
            const VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                   0, barrier);
        });
        return;
    }
}

void BufferArena::Exec(const ClearBody& body, std::span<const u8>) {
    scheduler.Record([buffer = body.buffer, offset = body.offset, size = body.size,
                      value = body.value](vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, COPY_READ_BARRIER);
        cmdbuf.FillBuffer(buffer, offset, size, value);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, vk::PIPELINE_STAGE_GRAPHICS_COMPUTE,
                               0, COPY_WRITE_BARRIER);
    });
}

void BufferArena::Exec(const FillBody& body, std::span<const u8>) {
    scheduler.Record([buffer = body.buffer, offset = body.offset, size = body.size,
                      dst_access = body.dst_access](vk::CommandBuffer cmdbuf) {
        cmdbuf.FillBuffer(buffer, offset, size, 0);
        const VkMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = dst_access,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               0, barrier);
    });
}

void BufferArena::Exec(const IndexTableBody& body, std::span<const u8>) {
    scheduler.Record([src = body.src, src_offset = body.src_offset, dst = body.dst,
                      size = body.size](vk::CommandBuffer cmdbuf) {
        const VkBufferCopy copy{
            .srcOffset = src_offset,
            .dstOffset = 0,
            .size = size,
        };
        const VkBufferMemoryBarrier write_barrier{
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_INDEX_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = dst,
            .offset = 0,
            .size = size,
        };
        cmdbuf.CopyBuffer(src, dst, copy);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                               0, write_barrier);
    });
}

void BufferArena::Exec(const BindIndexBody& body, std::span<const u8>) {
    if (!body.tracked) {
        bound_index_valid = false;
    } else if (!VideoCommon::Nx2Perf::Verify()) {
        // The same index buffer is still bound in this command buffer (PR #161): skip the rebind.
        const u64 epoch = scheduler.RecordingEpoch();
        if (bound_index_valid && body.buffer == bound_index_buffer &&
            body.offset == bound_index_offset && body.type == bound_index_type &&
            epoch == bound_index_epoch) {
            return;
        }
        bound_index_valid = true;
        bound_index_buffer = body.buffer;
        bound_index_offset = body.offset;
        bound_index_type = body.type;
        bound_index_epoch = epoch;
    }
    scheduler.Record([buffer = body.buffer, offset = body.offset,
                      type = body.type](vk::CommandBuffer cmdbuf) {
        cmdbuf.BindIndexBuffer(buffer, offset, type);
    });
}

void BufferArena::Exec(const BindVertexBody& body, std::span<const u8>) {
    NoteVerticesBound(body.index, 1);
    const u64 epoch = scheduler.RecordingEpoch();
    if (epoch != last_vertex_epoch) {
        last_vertex_epoch = epoch;
        bound_in_epoch_mask = 0;
    }
    const VkDeviceSize vk_offset = body.buffer != VK_NULL_HANDLE ? body.offset : 0;
    const VkDeviceSize vk_size = body.buffer != VK_NULL_HANDLE ? body.size : VK_WHOLE_SIZE;
    if (body.index < bound_vertices.size()) {
        auto& cur = bound_vertices[body.index];
        if (!VideoCommon::Nx2Perf::Verify() && cur.valid && cur.epoch == epoch &&
            cur.extended == body.extended && cur.buffer == body.buffer &&
            cur.offset == vk_offset &&
            (!body.extended || (cur.size == vk_size && cur.stride == body.stride))) {
            bound_in_epoch_mask |= 1u << body.index;
            return;
        }
        cur = BoundVertexState{
            .buffer = body.buffer,
            .offset = vk_offset,
            .size = body.extended ? vk_size : 0,
            .stride = body.extended ? body.stride : 0,
            .epoch = epoch,
            .extended = body.extended,
            .valid = true,
        };
        bound_in_epoch_mask |= 1u << body.index;
    }
    if (body.extended) {
        scheduler.Record([index = body.index, buffer = body.buffer, vk_offset, vk_size,
                          stride = body.stride, pass = pass_strides](vk::CommandBuffer cmdbuf) {
            cmdbuf.BindVertexBuffers2EXT(index, 1, &buffer, &vk_offset, &vk_size,
                                         pass ? &stride : nullptr);
        });
        return;
    }
    scheduler.Record([index = body.index, buffer = body.buffer,
                      vk_offset](vk::CommandBuffer cmdbuf) {
        cmdbuf.BindVertexBuffer(index, buffer, vk_offset);
    });
}

void BufferArena::Exec(const BindVerticesBody& body, std::span<const VertexBinding> bindings) {
    const size_t count = bindings.size();
    if (count == 0) {
        return;
    }
    NoteVerticesBound(body.first, count);
    const u64 epoch = scheduler.RecordingEpoch();
    if (epoch != last_vertex_epoch) {
        last_vertex_epoch = epoch;
        bound_in_epoch_mask = 0;
    }
    size_t begin = 0;
    size_t end = count;
    if (body.first + count <= bound_vertices.size()) {
        if (!VideoCommon::Nx2Perf::Verify()) {
            const auto matches = [&](size_t i) {
                const auto& b = bindings[i];
                const auto& cur = bound_vertices[body.first + i];
                if (!cur.valid || cur.epoch != epoch || cur.extended != body.extended ||
                    cur.buffer != b.buffer || cur.offset != b.offset) {
                    return false;
                }
                return !body.extended || (cur.size == b.size && cur.stride == b.stride);
            };
            while (begin < end && matches(begin)) {
                bound_in_epoch_mask |= 1u << (body.first + begin);
                ++begin;
            }
            while (end > begin && matches(end - 1)) {
                bound_in_epoch_mask |= 1u << (body.first + end - 1);
                --end;
            }
            if (begin == end) {
                return;
            }
        }
        for (size_t i = begin; i < end; ++i) {
            const auto& b = bindings[i];
            bound_vertices[body.first + i] = BoundVertexState{
                .buffer = b.buffer,
                .offset = b.offset,
                .size = body.extended ? b.size : 0,
                .stride = body.extended ? b.stride : 0,
                .epoch = epoch,
                .extended = body.extended,
                .valid = true,
            };
            bound_in_epoch_mask |= 1u << (body.first + i);
        }
    }
    HandleArray buffers;
    VertexArray offsets, sizes, strides;
    for (size_t i = begin; i < end; ++i) {
        const VertexBinding& binding = bindings[i];
        buffers.push_back(binding.buffer);
        offsets.push_back(binding.offset);
        if (body.extended) {
            sizes.push_back(binding.size);
            strides.push_back(binding.stride);
        }
    }
    RecordVerticesRange(scheduler, body.first + static_cast<u32>(begin), body.extended,
                        pass_strides, buffers, offsets, sizes, strides);
}

void BufferArena::Exec(const BindFeedbackBody& body, std::span<const VertexBinding> bindings) {
    HandleArray buffers;
    VertexArray offsets, sizes;
    for (const VertexBinding& binding : bindings) {
        buffers.push_back(binding.buffer);
        offsets.push_back(binding.offset);
        sizes.push_back(binding.size);
    }
    RecordFeedback(scheduler, body.first, std::move(buffers), std::move(offsets), std::move(sizes));
}

void BufferArena::NoteVerticesBound(u32 first, size_t count) {
    if (ChecksVertexReads()) {
        vertex_binds.Note(scheduler.CurrentTick(), first, count);
    }
}

void BufferArena::Exec(const VertexReads& body, std::span<const u8>) {
    ++vertex_checks;
    const u64 tick = scheduler.CurrentTick();
    const u32 bound = vertex_binds.Bound(tick);
    const u32 missing = vertex_binds.Missing(tick, body.reads);
    if (missing == 0) {
        return;
    }
    ++vertex_misses;
    vertex_unbound += bound == 0 ? 1 : 0;
    if (vertex_misses > 32 && !std::has_single_bit(vertex_misses)) {
        return;
    }
    // AMD PAL reads a command buffer's unset vertex buffer table through its unbound descriptor
    // SRD, which faults at 0xbeefdeadb000.
    LOG_WARNING(Render_Vulkan,
                "Vertex bind check: pipeline {:016x} (vs {:016x}, fs {:016x}) reads vertex "
                "buffers {:#x}, {:#x} not bound in the command buffer of tick {} ({}): {:#x} "
                "disabled streams, {:#x} enabled streams without memory, {:#x} enabled streams "
                "not rebound; {} of {} checked draws so far",
                body.pipeline, body.vertex, body.fragment, body.reads, missing, tick,
                bound == 0 ? "none bound in it" : fmt::format("bound {:#x}", bound),
                missing & body.disabled, missing & ~body.disabled & ~body.enabled,
                missing & body.enabled, vertex_misses, vertex_checks);
}

} // namespace Vulkan
