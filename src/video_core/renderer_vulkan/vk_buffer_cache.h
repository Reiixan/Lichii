// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <deque>
#include <limits>
#include <source_location>
#include <unordered_map>

#include <boost/container/small_vector.hpp>

#include "video_core/buffer_cache/buffer_cache_base.h"
#include "video_core/buffer_cache/memory_tracker_base.h"
#include "video_core/buffer_cache/texel_view_cache.h"
#include "video_core/buffer_cache/uniform_stream_reuse.h"
#include "video_core/buffer_cache/usage_tracker.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu_split.h"
#include "video_core/renderer_vulkan/nx2_list_slots.h"
#include "video_core/renderer_vulkan/vk_buffer_arena.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#include "video_core/renderer_vulkan/vk_multi_range_buffer.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/surface.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class DescriptorPool;
class Scheduler;
struct HostVertexBinding;

class BufferCacheRuntime;

class Buffer : public VideoCommon::BufferBase {
public:
    explicit Buffer(BufferCacheRuntime&, VideoCommon::NullBufferParams null_params);
    explicit Buffer(BufferCacheRuntime& runtime, VAddr cpu_addr_, u64 size_bytes_,
                    bool sparse_compatible_);
    ~Buffer() noexcept;
    Buffer(Buffer&& other) noexcept;
    Buffer& operator=(Buffer&& other) noexcept;
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;

    /// A texel buffer view a binding will use, with the stamp it refreshes where its binding is
    /// recorded, since a tick can complete in between.
    using TexelView = VideoCommon::TexelViewCache<vk::BufferView>::BoundView;

    [[nodiscard]] TexelView View(VkDeviceSize offset, VkDeviceSize size, VkFormat format);

    [[nodiscard]] VkBuffer Handle() const noexcept {
        return *buffer;
    }

    /// True for the buffer cache's null buffer slot, which unmapped bindings share.
    [[nodiscard]] bool IsNull() const noexcept {
        return is_null || !buffer;
    }

    [[nodiscard]] VkDeviceAddress DeviceAddress() const noexcept {
        return device_address;
    }

    [[nodiscard]] bool IsSparseCompatible() const noexcept {
        return sparse_compatible;
    }

    [[nodiscard]] vk::MemoryLocation Location() const noexcept {
        return buffer.Location();
    }

    [[nodiscard]] bool IsRegionUsed(u64 offset, u64 size) const noexcept {
        return curr_whole_used || (tracker_dirty && tracker.IsUsed(offset, size)) ||
               (prev_usage_tick != 0 &&
                (prev_whole_used || (prev_tracker_dirty && prev_tracker.IsUsed(offset, size))));
    }

    [[nodiscard]] bool IsCurrRegionUsed(u64 offset, u64 size) const noexcept {
        return curr_whole_used || (tracker_dirty && tracker.IsUsed(offset, size));
    }

    [[nodiscard]] bool IsPrevRegionUsed(u64 offset, u64 size) const noexcept {
        return prev_usage_tick != 0 &&
               (prev_whole_used || (prev_tracker_dirty && prev_tracker.IsUsed(offset, size)));
    }

    void NoteUpload() noexcept {
        last_upload_tick = arena->Now();
    }

#ifdef _MSC_VER
    __forceinline
#endif
    void MarkUsage(u64 offset, u64 size) noexcept {
        const u64 now = arena->Now();
        constexpr u64 FineUsageWindow = 64;
        if (last_upload_tick == 0 || now - last_upload_tick > FineUsageWindow) [[likely]] {
            if (has_usage_tracking && curr_whole_used) [[likely]] {
                if (last_usage_tick == now) [[likely]] {
                    return;
                }
                const u64 mapped = arena->MappedFast(now);
                if (last_usage_tick > mapped &&
                    (prev_usage_tick == 0 || prev_usage_tick > mapped ||
                     prev_not_free_gpu_tick == arena->GpuTickFast())) [[likely]] {
                    last_usage_tick = now;
                    return;
                }
            }
            MarkUsageWhole(now);
            return;
        }
        if (has_usage_tracking) [[likely]] {
            if (last_usage_tick == now) [[likely]] {
                if ((offset == last_tracked_offset[0] && size == last_tracked_size[0]) ||
                    (offset == last_tracked_offset[1] && size == last_tracked_size[1])) [[likely]] {
                    return;
                }
                tracker.Track(offset, size);
                tracker_dirty = true;
                last_tracked_offset[1] = last_tracked_offset[0];
                last_tracked_size[1] = last_tracked_size[0];
                last_tracked_offset[0] = offset;
                last_tracked_size[0] = size;
                return;
            }
            const u64 mapped = arena->MappedFast(now);
            if (last_usage_tick > mapped &&
                (prev_usage_tick == 0 || prev_usage_tick > mapped ||
                 prev_not_free_gpu_tick == arena->GpuTickFast())) [[likely]] {
                if ((offset != last_tracked_offset[0] || size != last_tracked_size[0]) &&
                    (offset != last_tracked_offset[1] || size != last_tracked_size[1])) {
                    tracker.Track(offset, size);
                    tracker_dirty = true;
                    last_tracked_offset[1] = last_tracked_offset[0];
                    last_tracked_size[1] = last_tracked_size[0];
                    last_tracked_offset[0] = offset;
                    last_tracked_size[0] = size;
                }
                last_usage_tick = now;
                return;
            }
        }
        MarkUsageSlow(offset, size, now);
    }

    void MarkUsageWhole(u64 now) noexcept;
    void MarkUsageSlow(u64 offset, u64 size, u64 now) noexcept;

    void ResetUsageTracking() noexcept;

    void ResetPrevUsageTracking() noexcept {
        if (prev_tracker_dirty) {
            prev_tracker.Reset();
            prev_tracker_dirty = false;
        }
        prev_whole_used = false;
        prev_usage_tick = 0;
        prev_not_free_gpu_tick = ~u64{0};
    }

    [[nodiscard]] bool HasUsageTracking() const noexcept {
        return has_usage_tracking;
    }

    [[nodiscard]] u64 LastUsageTick() const noexcept {
        return last_usage_tick;
    }

    [[nodiscard]] u64 PrevUsageTick() const noexcept {
        return prev_usage_tick;
    }

    [[nodiscard]] std::span<const u8> Mapped() const noexcept {
        return buffer.IsHostCoherent() ? buffer.Mapped() : std::span<const u8>{};
    }

    operator VkBuffer() const noexcept {
        return *buffer;
    }

private:
    friend BufferCacheRuntime;

    const Device* device{};
    BufferCacheRuntime* runtime{};
    const BufferArena* arena{};
    vk::Buffer buffer;
    VideoCommon::TexelViewCache<vk::BufferView> views;
    VideoCommon::UsageTracker tracker;
    VideoCommon::UsageTracker prev_tracker;
    VkDeviceAddress device_address{};
    u64 last_usage_tick{};
    u64 prev_usage_tick{};
    u64 prev_not_free_gpu_tick{~u64{0}};
    std::array<u64, 2> last_tracked_offset{~u64{0}, ~u64{0}};
    std::array<u64, 2> last_tracked_size{};
    Buffer* usage_prev{};
    Buffer* usage_next{};
    u64 last_upload_tick{};
    bool is_null{};
    bool sparse_compatible{};
    bool has_usage_tracking{};
    bool curr_whole_used{};
    bool prev_whole_used{};
    bool tracker_dirty{};
    bool prev_tracker_dirty{};
};

class QuadArrayIndexBuffer;
class QuadStripIndexBuffer;

class BufferCacheRuntime {
    friend Buffer;

    using PrimitiveTopology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology;
    using IndexFormat = Tegra::Engines::Maxwell3D::Regs::IndexFormat;

public:
    explicit BufferCacheRuntime(const Device& device_, MemoryAllocator& memory_manager_,
                                Scheduler& scheduler_, StagingBufferPool& staging_pool_,
                                GuestDescriptorQueue& guest_descriptor_queue,
                                ComputePassDescriptorQueue& compute_pass_descriptor_queue,
                                DescriptorPool& descriptor_pool);
    ~BufferCacheRuntime() noexcept;

    void TickFrame(Common::SlotVector<Buffer>& slot_buffers) noexcept;

    /// Computes the mask of bindings that require vertex repacking without mutating state.
    [[nodiscard]] u32 ComputeVertexRepackMask(const Tegra::Engines::Maxwell3D::Regs& regs,
                                              bool dynamic_input) const;

    /// Returns the mask of bindings whose repacked state changed.
    u32 SetVertexRepackLayout(const Tegra::Engines::Maxwell3D::Regs& regs, bool dynamic_input);

    [[nodiscard]] bool HasVertexRepackPass() const noexcept {
        return vertex_repack_pass != nullptr;
    }

    [[nodiscard]] u32 VertexRepackBindingsMask() const noexcept {
        return vertex_repack_mask;
    }

    bool IsVertexRepacked(u32 binding) const {
        return (vertex_repack_mask & (1U << binding)) != 0;
    }

    bool AnyVertexRepacked() const {
        return vertex_repack_mask != 0;
    }

    /// EDEN_NX2_RENDER_UNLEND: where buffer bindings go, the back's capture queue while it runs an
    /// unlent draw's buffer half.
    GuestDescriptorQueue* SwapDescriptorQueue(GuestDescriptorQueue* queue) noexcept {
        return std::exchange(guest_descriptor_queue, queue);
    }

    [[nodiscard]] BufferArena& Arena() noexcept {
        return arena;
    }

    /// Retires a swept texel buffer view for delayed destruction.
    void RetireTexelView(vk::BufferView&& view) {
        retired_texel_views.Push(std::move(view));
    }

    /// The back collects buffer commands for GPURender to play (EDEN_NX2_RENDER_UNLEND).
    [[nodiscard]] static bool CollectsCommands() noexcept {
        return BufferArena::Collecting();
    }

    /// Scheduler::CurrentTick, inline: the stream uniform reuse asks for it on every small
    /// uniform buffer bind.
    u64 CurrentTick() const noexcept {
        return master_semaphore.CurrentTick();
    }

    bool IsFree(u64 tick);

    void Wait(u64 tick);

    /// Waits for a submitted tick without flushing: safe on threads other than the GPU thread.
    void WaitSubmittedTick(u64 tick);

    void Finish();

    void FinishForHostRead();

    /// FinishForHostRead without the wait: submits, and returns the tick to wait for.
    u64 SubmitForHostRead();
    /// SubmitForHostRead for GPURender unlent read downloads: RecordListPageCopiesDirect already
    /// switched outside render pass and emitted the host-read barrier without touching BufferArena.
    u64 SubmitUnlentHostRead();
    /// Deferred variant of SubmitUnlentHostRead for speculative early downloads (Scheduler::DeferFlush).
    u64 QueueUnlentHostRead();

    /// SubmitForHostRead without the submission: the copies go with the GPU thread's next one, as
    /// a fence's do (Scheduler::DeferFlush). Returns the tick they go in.
    u64 QueueForHostRead();

    /// Waits for a SubmitForHostRead or QueueForHostRead tick, on any thread.
    void WaitForHostRead(u64 tick);

    /// Whether the host GPU completed `tick`, asking it when the tick is submitted but not known
    /// to be done.
    [[nodiscard]] bool IsFreeNow(u64 tick);

    u64 GetDeviceLocalMemory() const;

    u64 GetDeviceMemoryUsage() const;

    bool CanReportMemoryUsage() const;

    /// Bytes each cached buffer allocates past its size.
    u64 GetBufferAllocationTail() const;

    u32 GetUniformBufferAlignment() const noexcept {
        return uniform_buffer_alignment;
    }

    u32 GetStorageBufferAlignment() const noexcept {
        return storage_buffer_alignment;
    }

    /// Largest range a storage buffer binding may have
    u64 GetMaxStorageBufferRange() const;

    [[nodiscard]] StagingBufferRef UploadStagingBuffer(size_t size);

    [[nodiscard]] StagingBufferRef DownloadStagingBuffer(size_t size, bool deferred = false);

    bool CanReorderUpload(Buffer& buffer, std::span<const VideoCommon::BufferCopy> copies);

    void FreeDeferredStagingBuffer(StagingBufferRef& ref);

    void PreCopyBarrier();

    void CopyBuffer(VkBuffer dst_buffer, VkBuffer src_buffer,
                    std::span<const VideoCommon::BufferCopy> copies, bool barrier,
                    bool can_reorder_upload = false,
                    std::source_location location = std::source_location::current());

    [[nodiscard]] bool CanBatchListPageCopies() const noexcept;
    /// Keeps the batch at its original position. A fully covered staging copy from the same tick
    /// can be superseded while both records still belong to the recording thread's chunk.
    void CopyListPageBatch(std::vector<VideoCommon::Nx2ListPageCopy<VkBuffer>> copies,
                           std::source_location location = std::source_location::current());
    /// GPURender: records list-page copies with pre/post copy barriers directly on the scheduler
    /// behind an unlent compute dispatch without touching BufferArena::queued or its clock.
    void RecordListPageCopiesDirect(
        std::span<const VideoCommon::Nx2ListPageCopy<VkBuffer>> copies,
        std::source_location location = std::source_location::current());

    void PostCopyBarrier();

    void ClearBuffer(VkBuffer dest_buffer, u32 offset, size_t size, u32 value);

    void BindIndexBuffer(PrimitiveTopology topology, IndexFormat index_format, u32 num_indices,
                         u32 base_vertex, VkBuffer buffer, u32 offset, u32 size);

    void BindQuadIndexBuffer(PrimitiveTopology topology, u32 first, u32 count);

    [[nodiscard]] bool HasQuadIndexCapacity(PrimitiveTopology topology,
                                            u32 required_indices) const noexcept;

    bool WidensUint8IndicesOnHost() const {
        return device.IsMoltenVK() && !device.IsExtIndexTypeUint8Supported();
    }

    void BindHostUint8IndexBuffer(std::span<const u8> indices);

    void BindVertexBuffer(u32 index, VkBuffer buffer, u32 offset, u32 size, u32 stride);

    void BindVertexBuffers(VideoCommon::HostBindings<Buffer>& bindings);

    void BindTransformFeedbackBuffer(u32 index, VkBuffer buffer, u32 offset, u32 size);

    void BindTransformFeedbackBuffers(VideoCommon::HostBindings<Buffer>& bindings);

    /// This and the two members below are the hooks of VideoCommon::StreamUniformReusable
    /// (buffer_cache/uniform_stream_reuse.h).
    struct StreamUniformRef {
        VkBuffer buffer;
        VkDeviceAddress device_address; // base of `buffer`, 0 without buffer device address
        u32 offset;
        u32 alloc_size;
        u64 stream_epoch0;
        u64 stream_epoch1;
    };

    std::span<u8> BindMappedUniformBuffer([[maybe_unused]] size_t stage,
                                          [[maybe_unused]] u32 binding_index,
                                          u32 size) {
        const StagingBufferRef ref = UploadPool().Request(size, MemoryUsage::Upload);
        last_stream_uniform = StreamUniformRef{
            .buffer = ref.buffer,
            .device_address = ref.device_address,
            .offset = static_cast<u32>(ref.offset),
            .alloc_size = size,
            .stream_epoch0 = ref.stream_epoch0,
            .stream_epoch1 = ref.stream_epoch1,
        };
        guest_descriptor_queue->AddBuffer(ref.buffer, ref.device_address, ref.offset, size);
        return ref.mapped_span;
    }

    /// True if `ref` still lives in an unrecycled region of the stream ring buffer.
    [[nodiscard]] bool IsStreamUniformAlive(const StreamUniformRef& ref) const noexcept {
        if (ref.stream_epoch0 != 0) [[likely]] {
            return UploadPool().IsStreamRangeReusable(ref.offset, ref.alloc_size, ref.stream_epoch0,
                                                      ref.stream_epoch1);
        }
        return false;
    }

    /// The allocation of the latest BindMappedUniformBuffer call.
    [[nodiscard]] StreamUniformRef LastStreamUniformRef() const noexcept {
        return last_stream_uniform;
    }

    [[nodiscard]] bool HasRenderUniformPool() const noexcept {
        return render_uniform_pool != nullptr;
    }

    [[nodiscard]] u16 ReserveDeferredUniformEntry() noexcept {
        return guest_descriptor_queue->ReserveDeferredEntry();
    }

    /// GPURender: ticks the dedicated lock-free render-side uniform stream pool.
    void TickFrameRender();

    /// GPURender: extends render_uniform_pool lifetimes allocated at or after `from_tick` when a
    /// scheduler flush occurred between uniform resolution and draw/dispatch recording.
    void ExtendRenderUniformsTick(u64 from_tick) noexcept;

    static constexpr size_t RenderInlineRingBytes = 16 * 1024 * 1024;
    static_assert((RenderInlineRingBytes & (RenderInlineRingBytes - 1)) == 0);

    /// GPUBack: bump-allocates `bytes` from the zero-malloc SPSC inline snapshot ring.
    /// Returns {nullptr, 0} if the ring is unavailable or full.
    [[nodiscard]] std::pair<u8*, u32> AllocRenderInline(u32 bytes) noexcept {
        if (!render_inline_ring || bytes == 0 || bytes > 65536) [[unlikely]] {
            return {nullptr, 0};
        }
        const u32 alloc = (bytes + 7u) & ~7u;
        const u32 off = static_cast<u32>(inline_ring_write & (RenderInlineRingBytes - 1));
        const u64 pad = (u64{off} + alloc > RenderInlineRingBytes) ? (RenderInlineRingBytes - off) : 0;
        const u64 needed = pad + alloc;
        if (inline_ring_write + needed - inline_ring_freed_cache > RenderInlineRingBytes)
            [[unlikely]] {
            inline_ring_freed_cache = inline_ring_freed.load(std::memory_order_acquire);
            if (inline_ring_write + needed - inline_ring_freed_cache > RenderInlineRingBytes) {
                return {nullptr, 0};
            }
        }
        const u32 res_off = pad != 0 ? 0u : off;
        inline_ring_write += needed;
        return {render_inline_ring.get() + res_off, res_off};
    }

    [[nodiscard]] u64 InlineRingWritePos() const noexcept {
        return inline_ring_write;
    }

    /// GPURender: advances the SPSC inline snapshot ring consumer watermark.
    void ReleaseRenderInline(u64 end_pos) noexcept {
        if (end_pos != 0) {
            inline_ring_freed.store(end_pos, std::memory_order_release);
        }
    }

    [[nodiscard]] const u8* RenderInlineBase() const noexcept {
        return render_inline_ring.get();
    }

    [[nodiscard]] std::span<const u8> RenderInlineSpan() const noexcept {
        return render_inline_ring ? std::span<const u8>{render_inline_ring.get(), RenderInlineRingBytes}
                                  : std::span<const u8>{};
    }

    /// GPURender: resolves zero-copy deferred small uniform binds directly into `entries`.
    void ResolveDeferredUniforms(size_t channel_id,
                                 std::span<const VideoCommon::DeferredStreamUniform> uniforms,
                                 std::span<DescriptorUpdateEntry> entries,
                                 bool use_descriptor_buffer,
                                 Tegra::MaxwellDeviceMemoryManager& device_memory,
                                 std::span<const u8> inline_data = {});

    /// GPURender: 8-slot lock-free GPU page -> host pointer cache for deferred handle reads.
    [[nodiscard]] const u8* LookupRenderGpuPageHost(const Tegra::MemoryManager& mem,
                                                    GPUVAddr gpu_page) noexcept {
        const u64 serial = mem.HostPointerSerial();
        if (render_page_memo.memory != &mem || render_page_memo.host_serial != serial)
            [[unlikely]] {
            render_page_memo.memory = &mem;
            render_page_memo.host_serial = serial;
            render_page_memo.gpu_pages.fill(~GPUVAddr{0});
            render_page_memo.cursor = 0;
        }
        for (size_t i = 0; i < RenderPageMemo::Slots; ++i) {
            if (render_page_memo.gpu_pages[i] == gpu_page) [[likely]] {
                return render_page_memo.host_ptrs[i];
            }
        }
        const auto dev = mem.GpuToCpuAddress(gpu_page);
        const u8* const ptr = dev ? mem.GetDevicePointer(*dev) : nullptr;
        const size_t slot = render_page_memo.cursor++ & (RenderPageMemo::Slots - 1);
        render_page_memo.gpu_pages[slot] = gpu_page;
        render_page_memo.host_ptrs[slot] = ptr;
        return ptr;
    }

    /// GPU-written list words the host GPU took over (Nx2ListIndirect), owed in [device_addr,
    /// +size), which `reader` reads from `buffer` at `offset`, filled already: the slot words go
    /// over the placeholders. `read(device)`: guest memory's word. Whether any went over them.
    template <typename Read>
    bool Nx2PatchOwed(DAddr device_addr, u32 size, VkBuffer buffer, u64 offset, Read&& read,
                      Tegra::Nx2ListIndirect::OwedReader reader) {
        if (!nx2_list_slots.HasOwed()) {
            return false;
        }
        if (BufferArena::Collecting()) {
            // An unlent draw's buffer half: the copies go in its packet, after its uploads. The
            // slot stays pinned until a landing, which runs with the back parked, after GPURender
            // played the packet.
            const bool patched = nx2_list_slots.Patch(
                device_addr, size, buffer, offset, read, reader,
                [this](VkBuffer src, VkBuffer dst, std::span<const VkBufferCopy> copies) {
                    arena.OutsideRenderPass();
                    arena.Copy(src, dst, copies, BufferArena::CopyMode::Plain, true);
                });
            if (patched) {
                VideoCommon::GpuSplit::Get().NoteUnlentPatch();
            }
            return patched;
        }
        const BufferArena::ImmediateScope immediate{arena};
        return nx2_list_slots.Patch(
            device_addr, size, buffer, offset, read, reader,
            [this](VkBuffer src, VkBuffer dst, std::span<const VkBufferCopy> copies) {
                nx2_list_slots.RecordCopies(src, dst, copies);
            });
    }

    /// Whether [device_addr, +size) holds owed list words (Nx2ListIndirect).
    [[nodiscard]] bool Nx2Owes(DAddr device_addr, u64 size) const {
        return nx2_list_slots.Owes(device_addr, size);
    }

    /// The host GPU wrote [device_addr, +size): the owed list words there are owed no more.
    void Nx2ForgetOwed(DAddr device_addr, u64 size) {
        if (nx2_list_slots.HasOwed()) {
            nx2_list_slots.Forget(device_addr, size);
        }
    }

    /// Lands the owed list words in [device_addr, +size) at once for `reader` (Nx2ListIndirect,
    /// Nx2ListSlots::LandRange): submits and waits for the host GPU if it has to.
    template <typename Land>
    void Nx2LandOwed(DAddr device_addr, u64 size, Tegra::Nx2ListIndirect::OwedReader reader,
                     Land&& land) {
        if (nx2_list_slots.HasOwed()) {
            const BufferArena::ImmediateScope immediate{arena};
            nx2_list_slots.LandRange(device_addr, size, reader, land);
        }
    }

    /// [first word, end of the last) of the owed list words in [device_addr, +size).
    [[nodiscard]] std::optional<std::pair<DAddr, DAddr>> Nx2OwedSpan(DAddr device_addr,
                                                                     u64 size) const {
        return nx2_list_slots.OwedSpan(device_addr, size);
    }

    /// The slots of GPU-written list words (Nx2ListIndirect).
    [[nodiscard]] Nx2ListSlots& Nx2Slots() noexcept {
        return nx2_list_slots;
    }

    /// Adds `ref` to the descriptor payload exactly as BindMappedUniformBuffer did when it made
    /// the allocation (it is the very same call). The caller guarantees the allocation is still
    /// live: made on the scheduler tick that is current now, so the staging pool has not recycled
    /// it and the GPU has not even started on it.
    void RebindStreamUniform(const StreamUniformRef& ref, u32 size) {
        if (ref.stream_epoch0 != 0) [[likely]] {
            UploadPool().TouchStreamRange(ref.offset, ref.alloc_size);
        }
        guest_descriptor_queue->AddBuffer(ref.buffer, ref.device_address, ref.offset, size);
    }

    [[nodiscard]] VkDeviceSize SparseAlignmentFor(bool sparse_compatible) const noexcept {
        if (!sparse_compatible || !multi_range_buffers.use_sparse) {
            return 0;
        }
        return multi_range_buffers.block_size;
    }

    [[nodiscard]] bool PrefersSparseSources() const noexcept {
        return multi_range_buffers.use_sparse;
    }

    void ResetMultiRange() noexcept {
        multi_range_sources.clear();
        multi_range_total = 0;
    }

    void PushMultiRangeSource(const Buffer& buffer, u32 offset, u32 size) {
        const vk::MemoryLocation location = buffer.Location();
        multi_range_sources.push_back(MultiRangeSource{
            .handle = buffer.Handle(),
            .memory = location.memory,
            .memory_offset = location.offset,
            .offset = offset,
            .size = size,
            .write_tick = buffer.getWriteTick(),
            .memory_type = location.memory_type,
        });
        multi_range_total += size;
    }

    bool BindMultiRangeStorageBuffer(u64 key, bool is_written);

    void InvalidateMultiRange(u64 key) {
        multi_range_buffers.Invalidate(key);
    }

    [[nodiscard]] bool RetireBufferIfSparseSource(Buffer& buffer);

    /// Call after GPU work finishes, before the live buffer cache destroys its sources.
    void ClearMultiRangeBuffers() {
        multi_range_buffers.Clear();
    }

    void BindUniformBuffer(const Buffer& buffer, u32 offset, u32 size) {
        BindBuffer(buffer, offset, size);
    }

    void BindStorageBuffer(const Buffer& buffer, u32 offset, u32 size,
                           [[maybe_unused]] bool is_written) {
        BindBuffer(buffer, offset, size);
    }

    void BindTextureBuffer(Buffer& buffer, u32 offset, u32 size,
                           VideoCore::Surface::PixelFormat format);

    bool ShouldLimitDynamicStorageBuffers() const {
        return limit_dynamic_storage_buffers;
    }

    u32 GetMaxDynamicStorageBuffers() const {
        return max_dynamic_storage_buffers;
    }

private:
    void BindBuffer(const Buffer& buffer, u32 offset, u32 size) {
        const VkBuffer handle = buffer.Handle();
        if (handle == VK_NULL_HANDLE) {
            guest_descriptor_queue->AddBuffer(handle, 0, 0, VK_WHOLE_SIZE);
        } else {
            // A descriptor range of 0 is invalid; an unmapped binding covers the null buffer.
            const VkDeviceSize range = buffer.IsNull() && size == 0 ? NullBufferSize() : size;
            guest_descriptor_queue->AddBuffer(handle, buffer.DeviceAddress(), offset, range);
        }
    }

    /// Buffer uploads and the uniform stream: the buffer side's own pool with the arena on.
    [[nodiscard]] StagingBufferPool& UploadPool() noexcept {
        return upload_pool ? *upload_pool : staging_pool;
    }
    [[nodiscard]] const StagingBufferPool& UploadPool() const noexcept {
        return upload_pool ? *upload_pool : staging_pool;
    }

    void ReserveNullBuffer();
    vk::Buffer CreateNullBuffer();
    VkDeviceSize NullBufferSize() const;

    const Device& device;
    u32 uniform_buffer_alignment{};
    u32 storage_buffer_alignment{};
    MemoryAllocator& memory_allocator;
    Scheduler& scheduler;
    const MasterSemaphore& master_semaphore; ///< The scheduler's, for CurrentTick
    StagingBufferPool& staging_pool;
    GuestDescriptorQueue* guest_descriptor_queue;
    BufferArena arena;
    std::unique_ptr<StagingBufferPool> upload_pool;
    std::unique_ptr<StagingBufferPool> render_uniform_pool;
    std::unique_ptr<u8[]> render_inline_ring;
    u64 inline_ring_write{};
    u64 inline_ring_freed_cache{};
    alignas(64) std::atomic<u64> inline_ring_freed{};
    using RenderUniformReuse = VideoCommon::UniformStreamReuse<StreamUniformRef>;
    std::unordered_map<size_t, std::unique_ptr<RenderUniformReuse>> render_uniform_reuse;
    size_t last_render_reuse_channel{~size_t{0}};
    RenderUniformReuse* last_render_reuse{};
    struct RenderLargeUniformSlot {
        StreamUniformRef ref{};
        u64 tick{};
        DAddr device_addr{};
        u32 size{};
        std::vector<u8> bytes;
    };
    static constexpr size_t RenderLargeUniformSlots = 16;
    std::array<RenderLargeUniformSlot, RenderLargeUniformSlots> render_large_uniforms{};
    std::vector<u8> render_large_scratch;
    struct RenderPageMemo {
        static constexpr size_t Slots = 8;
        const Tegra::MemoryManager* memory{};
        u64 host_serial{};
        std::array<GPUVAddr, Slots> gpu_pages{~GPUVAddr{0}, ~GPUVAddr{0}, ~GPUVAddr{0},
                                              ~GPUVAddr{0}, ~GPUVAddr{0}, ~GPUVAddr{0},
                                              ~GPUVAddr{0}, ~GPUVAddr{0}};
        std::array<const u8*, Slots> host_ptrs{};
        u32 cursor{};
    };
    RenderPageMemo render_page_memo{};

    std::shared_ptr<QuadArrayIndexBuffer> quad_array_index_buffer;
    std::shared_ptr<QuadStripIndexBuffer> quad_strip_index_buffer;

    vk::Buffer null_buffer;

    std::unique_ptr<Uint8Pass> uint8_pass;
    std::unique_ptr<VertexRepackPass> vertex_repack_pass;
    u32 vertex_repack_mask{};
    bool static_vertex_repack{};
    QuadIndexedPass quad_index_pass;

    struct RetiredSparseSource {
        // Optional so a retirement slot can be allocated before the buffer moves
        // into it; Buffer has no default constructor.
        std::optional<Buffer> buffer;
        std::optional<u64> tick{};
    };
    std::deque<RetiredSparseSource> retired_sparse_sources;

    /// Swept texel buffer views keep their driver objects this many frame ticks before they are
    /// destroyed, so a view a draw still reads cannot be freed by a sweep that ran a tick early.
    static constexpr size_t TEXEL_VIEW_TICKS_TO_DESTROY = 8;
    VideoCommon::DelayedDestructionRing<vk::BufferView, TEXEL_VIEW_TICKS_TO_DESTROY>
        retired_texel_views;

    MultiRangeBufferCache multi_range_buffers;
    boost::container::small_vector<MultiRangeSource, 16> multi_range_sources;
    VkDeviceSize multi_range_total{};

    StreamUniformRef last_stream_uniform{};

    bool limit_dynamic_storage_buffers = false;
    u32 max_dynamic_storage_buffers = (std::numeric_limits<u32>::max)();

    void LinkUsageTracked(Buffer& buffer) noexcept;
    void UnlinkUsageTracked(Buffer& buffer) noexcept;
    void RelinkUsageTracked(Buffer& old_buffer, Buffer& new_buffer) noexcept;

    Buffer* usage_tracked_head{};

    Nx2ListSlots nx2_list_slots{memory_allocator, scheduler, arena};
};

struct BufferCacheParams {
    using Runtime = Vulkan::BufferCacheRuntime;
    using Buffer = Vulkan::Buffer;
    using Async_Buffer = Vulkan::StagingBufferRef;
    using MemoryTracker = VideoCommon::MemoryTrackerBase<Tegra::MaxwellDeviceMemoryManager>;

    static constexpr bool IS_OPENGL = false;
    static constexpr bool HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS = false;
    static constexpr bool HAS_FULL_INDEX_AND_PRIMITIVE_SUPPORT = false;
    static constexpr bool NEEDS_BIND_UNIFORM_INDEX = false;
    static constexpr bool NEEDS_BIND_STORAGE_INDEX = false;
    static constexpr bool USE_MEMORY_MAPS = true;
    static constexpr bool SEPARATE_IMAGE_BUFFER_BINDINGS = false;
    static constexpr bool USE_MEMORY_MAPS_FOR_UPLOADS = true;
};

using BufferCache = VideoCommon::BufferCache<BufferCacheParams>;

} // namespace Vulkan
