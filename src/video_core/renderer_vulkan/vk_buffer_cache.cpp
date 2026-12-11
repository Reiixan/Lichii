// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <cstdlib>
#include <span>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include "video_core/buffer_cache/buffer_cache_base.h"
#include "video_core/gpu_split.h"
#include "video_core/nx2_async_readback.h"
#include "video_core/nx2_perf.h"
#include "video_core/nx2_profile.h"
#include "video_core/renderer_vulkan/vk_buffer_cache.h"
#include "video_core/renderer_vulkan/vertex_repack.h"

#include "video_core/renderer_vulkan/maxwell_to_vk.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texel_buffer_range.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"
#include "video_core/texture_cache/util.h"

#include <vulkan/utility/vk_format_utils.h>

namespace Vulkan {
namespace {
// Zero-filled space after each buffer on MoltenVK. Shaders declare every constant buffer at its
// full 64 KiB and Metal validates that length from the binding offset.
constexpr VkDeviceSize MOLTENVK_BUFFER_TAIL = 65536;

VkBufferCopy MakeBufferCopy(const VideoCommon::BufferCopy& copy) {
    return VkBufferCopy{
        .srcOffset = copy.src_offset,
        .dstOffset = copy.dst_offset,
        .size = copy.size,
    };
}

VkIndexType IndexTypeFromNumElements(const Device& device, u32 num_elements) {
    if (num_elements <= 0xff && device.IsExtIndexTypeUint8Supported()) {
        return VK_INDEX_TYPE_UINT8_EXT;
    }
    if (num_elements <= 0xffff) {
        return VK_INDEX_TYPE_UINT16;
    }
    return VK_INDEX_TYPE_UINT32;
}

size_t BytesPerIndex(VkIndexType index_type) {
    switch (index_type) {
    case VK_INDEX_TYPE_UINT8_EXT:
        return 1;
    case VK_INDEX_TYPE_UINT16:
        return 2;
    case VK_INDEX_TYPE_UINT32:
        return 4;
    default:
        ASSERT_MSG(false, "Invalid index type={}", index_type);
        return 1;
    }
}

vk::Buffer CreateBuffer(const Device& device, const MemoryAllocator& memory_allocator,
                        StagingBufferPool& staging_pool, u64 size, VkDeviceSize sparse_alignment) {
    VkBufferUsageFlags flags =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    if (device.IsExtTransformFeedbackSupported()) {
        flags |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT;
    }
    if (device.IsExtConditionalRendering()) {
        flags |= VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT;
    }
    if (device.IsBufferDeviceAddressSupported()) {
        flags |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
    const VkBufferCreateInfo buffer_ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = size + (device.IsMoltenVK() ? MOLTENVK_BUFFER_TAIL : 0),
        .usage = flags,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    // The staging pool holds most of the memory that can be freed now (#262: 926 MiB of an Intel
    // UHD's 3.2 GB heap when a 128 KiB buffer had no room after a scene change).
    return CreateAfterRecovery(
        [&] {
            if (sparse_alignment > 1) {
                return memory_allocator.CreateBuffer(buffer_ci, MemoryUsage::DeviceLocal,
                                                     sparse_alignment);
            }
            return memory_allocator.CreateBuffer(
                buffer_ci, device.IsMoltenVK() ? MemoryUsage::Stream : MemoryUsage::DeviceLocal);
        },
        [&] {
            static u32 logged{};
            if (logged++ < 32) {
                LOG_WARNING(Render_Vulkan,
                            "No memory for a {} byte buffer; freeing staging buffers and retrying",
                            size);
            }
            staging_pool.ReleaseMemory();
        });
}
} // Anonymous namespace

Buffer::Buffer(BufferCacheRuntime& runtime_, VideoCommon::NullBufferParams null_params)
    : VideoCommon::BufferBase(null_params), runtime{&runtime_}, arena{&runtime_.arena},
      tracker{4096} {
    if (runtime_.device.HasNullDescriptor()) {
        return;
    }
    device = &runtime_.device;
    buffer = runtime_.CreateNullBuffer();
    is_null = true;
    if (device->IsBufferDeviceAddressSupported()) {
        device_address = device->GetLogical().GetBufferDeviceAddress(*buffer);
    }
}

Buffer::Buffer(BufferCacheRuntime& runtime_, DAddr cpu_addr_, u64 size_bytes_,
               bool sparse_compatible_)
    : VideoCommon::BufferBase(cpu_addr_, size_bytes_), device{&runtime_.device}, runtime{&runtime_},
      arena{&runtime_.arena},
      buffer{CreateBuffer(*device, runtime_.memory_allocator, runtime_.staging_pool, SizeBytes(),
                          runtime_.SparseAlignmentFor(sparse_compatible_))},
      tracker{SizeBytes()} {
    sparse_compatible = sparse_compatible_;
    if (device->IsMoltenVK()) {
        runtime_.arena.OutsideRenderPass();
        runtime_.arena.Fill(*buffer, SizeBytes(), MOLTENVK_BUFFER_TAIL, VK_ACCESS_UNIFORM_READ_BIT);
    }
    if (runtime_.device.NamesObjects()) {
        buffer.SetObjectNameEXT(fmt::format("Buffer {:#x}", CpuAddr()).c_str());
    }
    if (device->IsBufferDeviceAddressSupported()) {
        device_address = device->GetLogical().GetBufferDeviceAddress(*buffer);
    }
}

Buffer::~Buffer() noexcept {
    if (has_usage_tracking && runtime != nullptr) {
        runtime->UnlinkUsageTracked(*this);
    }
}

Buffer::Buffer(Buffer&& other) noexcept
    : VideoCommon::BufferBase(std::move(other)), device{other.device}, runtime{other.runtime},
      arena{other.arena}, buffer{std::move(other.buffer)}, views{std::move(other.views)},
      tracker{std::move(other.tracker)}, prev_tracker{std::move(other.prev_tracker)},
      device_address{other.device_address}, last_usage_tick{other.last_usage_tick},
      prev_usage_tick{other.prev_usage_tick}, prev_not_free_gpu_tick{other.prev_not_free_gpu_tick},
      last_tracked_offset{other.last_tracked_offset}, last_tracked_size{other.last_tracked_size},
      usage_prev{other.usage_prev},
      usage_next{other.usage_next}, last_upload_tick{other.last_upload_tick},
      is_null{other.is_null}, sparse_compatible{other.sparse_compatible},
      has_usage_tracking{other.has_usage_tracking}, curr_whole_used{other.curr_whole_used},
      prev_whole_used{other.prev_whole_used}, tracker_dirty{other.tracker_dirty},
      prev_tracker_dirty{other.prev_tracker_dirty} {
    if (has_usage_tracking && runtime != nullptr) {
        runtime->RelinkUsageTracked(other, *this);
    }
    other.runtime = nullptr;
    other.usage_prev = nullptr;
    other.usage_next = nullptr;
    other.has_usage_tracking = false;
}

Buffer& Buffer::operator=(Buffer&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    if (has_usage_tracking && runtime != nullptr) {
        runtime->UnlinkUsageTracked(*this);
    }
    VideoCommon::BufferBase::operator=(std::move(other));
    device = other.device;
    runtime = other.runtime;
    arena = other.arena;
    buffer = std::move(other.buffer);
    views = std::move(other.views);
    tracker = std::move(other.tracker);
    prev_tracker = std::move(other.prev_tracker);
    device_address = other.device_address;
    last_usage_tick = other.last_usage_tick;
    prev_usage_tick = other.prev_usage_tick;
    prev_not_free_gpu_tick = other.prev_not_free_gpu_tick;
    last_tracked_offset = other.last_tracked_offset;
    last_tracked_size = other.last_tracked_size;
    usage_prev = other.usage_prev;
    usage_next = other.usage_next;
    last_upload_tick = other.last_upload_tick;
    is_null = other.is_null;
    sparse_compatible = other.sparse_compatible;
    has_usage_tracking = other.has_usage_tracking;
    curr_whole_used = other.curr_whole_used;
    prev_whole_used = other.prev_whole_used;
    tracker_dirty = other.tracker_dirty;
    prev_tracker_dirty = other.prev_tracker_dirty;
    if (has_usage_tracking && runtime != nullptr) {
        runtime->RelinkUsageTracked(other, *this);
    }
    other.runtime = nullptr;
    other.usage_prev = nullptr;
    other.usage_next = nullptr;
    other.has_usage_tracking = false;
    return *this;
}

void Buffer::MarkUsageWhole(u64 now) noexcept {
    if (last_usage_tick != 0 && last_usage_tick != now) {
        const u64 mapped = arena->MappedFast(now);
        if (last_usage_tick <= mapped || (prev_usage_tick != 0 && prev_usage_tick <= mapped)) {
            if (arena->IsFreeFast(last_usage_tick, now)) {
                if (tracker_dirty) {
                    tracker.Reset();
                    tracker_dirty = false;
                }
                curr_whole_used = false;
                last_tracked_offset[0] = ~u64{0};
                last_tracked_offset[1] = ~u64{0};
                last_tracked_size[0] = 0;
                last_tracked_size[1] = 0;
                if (prev_usage_tick != 0) {
                    if (prev_tracker_dirty) {
                        prev_tracker.Reset();
                        prev_tracker_dirty = false;
                    }
                    prev_whole_used = false;
                    prev_usage_tick = 0;
                    prev_not_free_gpu_tick = ~u64{0};
                }
            } else {
                if (prev_usage_tick != 0) {
                    if (arena->IsFreeFast(prev_usage_tick, now)) {
                        if (prev_tracker_dirty) {
                            prev_tracker.Reset();
                            prev_tracker_dirty = false;
                        }
                        prev_whole_used = false;
                        prev_usage_tick = 0;
                        prev_not_free_gpu_tick = ~u64{0};
                    } else {
                        prev_not_free_gpu_tick = arena->GpuTickFast();
                    }
                }
                if (prev_usage_tick == 0) {
                    if (tracker_dirty) {
                        prev_tracker.EnsureSize((std::max<size_t>)(SizeBytes(), 4096));
                        std::swap(tracker, prev_tracker);
                        prev_tracker_dirty = true;
                        tracker_dirty = false;
                    }
                    prev_whole_used = curr_whole_used;
                    curr_whole_used = false;
                    last_tracked_offset[0] = ~u64{0};
                    last_tracked_offset[1] = ~u64{0};
                    last_tracked_size[0] = 0;
                    last_tracked_size[1] = 0;
                    prev_usage_tick = last_usage_tick;
                    prev_not_free_gpu_tick = arena->GpuTickFast();
                }
            }
        }
    }
    curr_whole_used = true;
    last_usage_tick = now;
    if (!has_usage_tracking) [[unlikely]] {
        has_usage_tracking = true;
        if (runtime != nullptr) {
            runtime->LinkUsageTracked(*this);
        }
    }
}

void Buffer::MarkUsageSlow(u64 offset, u64 size, u64 now) noexcept {
    if (last_usage_tick != 0 && last_usage_tick != now) {
        const u64 mapped = arena->MappedFast(now);
        if (last_usage_tick <= mapped || (prev_usage_tick != 0 && prev_usage_tick <= mapped)) {
            if (arena->IsFreeFast(last_usage_tick, now)) {
                if (tracker_dirty) {
                    tracker.Reset();
                    tracker_dirty = false;
                }
                curr_whole_used = false;
                last_tracked_offset[0] = ~u64{0};
                last_tracked_offset[1] = ~u64{0};
                last_tracked_size[0] = 0;
                last_tracked_size[1] = 0;
                if (prev_usage_tick != 0) {
                    if (prev_tracker_dirty) {
                        prev_tracker.Reset();
                        prev_tracker_dirty = false;
                    }
                    prev_whole_used = false;
                    prev_usage_tick = 0;
                    prev_not_free_gpu_tick = ~u64{0};
                }
            } else {
                if (prev_usage_tick != 0) {
                    if (arena->IsFreeFast(prev_usage_tick, now)) {
                        if (prev_tracker_dirty) {
                            prev_tracker.Reset();
                            prev_tracker_dirty = false;
                        }
                        prev_whole_used = false;
                        prev_usage_tick = 0;
                        prev_not_free_gpu_tick = ~u64{0};
                    } else {
                        prev_not_free_gpu_tick = arena->GpuTickFast();
                    }
                }
                if (prev_usage_tick == 0) {
                    if (tracker_dirty) {
                        prev_tracker.EnsureSize((std::max<size_t>)(SizeBytes(), 4096));
                        std::swap(tracker, prev_tracker);
                        prev_tracker_dirty = true;
                        tracker_dirty = false;
                    }
                    prev_whole_used = curr_whole_used;
                    curr_whole_used = false;
                    last_tracked_offset[0] = ~u64{0};
                    last_tracked_offset[1] = ~u64{0};
                    last_tracked_size[0] = 0;
                    last_tracked_size[1] = 0;
                    prev_usage_tick = last_usage_tick;
                    prev_not_free_gpu_tick = arena->GpuTickFast();
                }
            }
        }
    }
    tracker.Track(offset, size);
    tracker_dirty = true;
    last_tracked_offset[1] = last_tracked_offset[0];
    last_tracked_size[1] = last_tracked_size[0];
    last_tracked_offset[0] = offset;
    last_tracked_size[0] = size;
    last_usage_tick = now;
    if (!has_usage_tracking) [[unlikely]] {
        has_usage_tracking = true;
        if (runtime != nullptr) {
            runtime->LinkUsageTracked(*this);
        }
    }
}

void Buffer::ResetUsageTracking() noexcept {
    if (tracker_dirty) {
        tracker.Reset();
        tracker_dirty = false;
    }
    if (prev_tracker_dirty) {
        prev_tracker.Reset();
        prev_tracker_dirty = false;
    }
    curr_whole_used = false;
    prev_whole_used = false;
    last_usage_tick = 0;
    prev_usage_tick = 0;
    prev_not_free_gpu_tick = ~u64{0};
    last_tracked_offset[0] = ~u64{0};
    last_tracked_offset[1] = ~u64{0};
    last_tracked_size[0] = 0;
    last_tracked_size[1] = 0;
    if (has_usage_tracking) {
        if (runtime != nullptr) {
            runtime->UnlinkUsageTracked(*this);
        }
        has_usage_tracking = false;
    }
}

Buffer::TexelView Buffer::View(VkDeviceSize offset, VkDeviceSize size, VkFormat format) {
    const u64 stamp = arena->Now();
    const auto is_free = [this](u64 last_use) { return arena->IsFree(last_use); };
    const auto retire = [this](vk::BufferView&& handle) {
        runtime->RetireTexelView(std::move(handle));
    };
    if (TexelView found = views.Find(offset, size, static_cast<u32>(format), stamp)) {
        return found;
    }
    VkResult result = VK_SUCCESS;
    // A failed creation sweeps as well and retries once. Once the driver's view table is full, this
    // is the only place the views the GPU has finished get dropped; without it the failure latches
    // even after every view here is free.
    for (u32 attempt = 0;; ++attempt) {
        try {
            auto view = device->GetLogical().CreateBufferView({
                .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .buffer = *buffer,
                .format = format,
                .offset = offset,
                .range = size,
            });
            return views.Insert(offset, size, static_cast<u32>(format), stamp, std::move(view),
                                is_free, retire);
        } catch (const vk::Exception& exception) {
            result = exception.GetResult();
        }
        if (result == VK_ERROR_DEVICE_LOST || attempt != 0 ||
            views.Sweep(stamp, is_free, retire) == 0) {
            break;
        }
    }
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 32 || result == VK_ERROR_DEVICE_LOST) {
        LOG_ERROR(Render_Vulkan,
                  "vkCreateBufferView failed: VkResult={} buffer={:#x} format={} offset={} "
                  "range={} views on the buffer={}",
                  static_cast<s32>(result), reinterpret_cast<u64>(*buffer), format, offset, size,
                  views.Size());
    }
    if (result == VK_ERROR_DEVICE_LOST) {
        device->ReportLoss();
    }
    return {};
}

class QuadIndexBuffer {
public:
    QuadIndexBuffer(const Device& device_, MemoryAllocator& memory_allocator_,
                    Scheduler& scheduler_, StagingBufferPool& staging_pool_, BufferArena& arena_)
        : device{device_}, memory_allocator{memory_allocator_}, scheduler{scheduler_},
          staging_pool{staging_pool_}, arena{arena_} {}

    virtual ~QuadIndexBuffer() = default;

    [[nodiscard]] bool HasCapacity(u32 required_indices) const noexcept {
        return buffer && required_indices <= num_indices;
    }

    void UpdateBuffer(u32 num_indices_) {
        if (VideoCommon::GpuSplit::OwnsScheduler()) {
            while (!retired_buffers.empty() && scheduler.IsFree(retired_buffers.front().first)) {
                retired_buffers.erase(retired_buffers.begin());
            }
        }
        if (num_indices_ <= num_indices) {
            return;
        }

        // Commands recorded so far may still use the old buffer: it stays until the GPU is past
        // them. Waiting for the GPU here stalled the thread ~150 ms in the middle of a load.
        if (buffer) {
            retired_buffers.emplace_back(scheduler.CurrentTick(), std::move(buffer));
        }

        // Grown by at least half, so that a draw count creeping up doesn't redo this every time.
        num_indices = (std::max)(num_indices_, num_indices + num_indices / 2);
        index_type = IndexTypeFromNumElements(device, num_indices);

        const u32 num_quads = GetQuadsNum(num_indices);
        const u32 num_triangle_indices = num_quads * 6;
        const u32 num_first_offset_copies = 4;
        const size_t bytes_per_index = BytesPerIndex(index_type);
        const size_t size_bytes = num_triangle_indices * bytes_per_index * num_first_offset_copies;
        const VkBufferCreateInfo buffer_ci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .size = size_bytes,
            .usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
        };
        buffer = memory_allocator.CreateBuffer(buffer_ci, MemoryUsage::DeviceLocal);
        if (device.NamesObjects()) {
            buffer.SetObjectNameEXT("Quad LUT");
        }

        const bool host_visible = buffer.IsHostVisible();
        const StagingBufferRef staging = [&] {
            if (host_visible) {
                return StagingBufferRef{};
            }
            return staging_pool.Request(size_bytes, MemoryUsage::Upload);
        }();

        u8* staging_data = host_visible ? buffer.Mapped().data() : staging.mapped_span.data();
        const size_t quad_size = bytes_per_index * 6;

        for (u32 first = 0; first < num_first_offset_copies; ++first) {
            for (u32 quad = 0; quad < num_quads; ++quad) {
                MakeAndUpdateIndices(staging_data, quad_size, quad, first);
                staging_data += quad_size;
            }
        }

        if (!host_visible) {
            arena.OutsideRenderPass();
            arena.IndexTable(staging.buffer, staging.offset, *buffer, size_bytes);
        } else {
            buffer.Flush();
        }
    }

    void BindBuffer(u32 first) {
        const VkIndexType index_type_ = index_type;
        const size_t sub_first_offset = static_cast<size_t>(first % 4) * GetQuadsNum(num_indices);
        const size_t offset =
            (sub_first_offset + GetQuadsNum(first)) * 6ULL * BytesPerIndex(index_type);
        arena.BindIndex(*buffer, offset, index_type_, false);
    }

protected:
    virtual u32 GetQuadsNum(u32 num_indices) const = 0;

    virtual void MakeAndUpdateIndices(u8* staging_data, size_t quad_size, u32 quad, u32 first) = 0;

    const Device& device;
    MemoryAllocator& memory_allocator;
    Scheduler& scheduler;
    StagingBufferPool& staging_pool;
    BufferArena& arena;

    vk::Buffer buffer{};
    std::vector<std::pair<u64, vk::Buffer>> retired_buffers; ///< GPU tick that frees each one
    MemoryCommit memory_commit{};
    VkIndexType index_type{};
    u32 num_indices = 0;
};

class QuadArrayIndexBuffer : public QuadIndexBuffer {
public:
    QuadArrayIndexBuffer(const Device& device_, MemoryAllocator& memory_allocator_,
                         Scheduler& scheduler_, StagingBufferPool& staging_pool_,
                         BufferArena& arena_)
        : QuadIndexBuffer(device_, memory_allocator_, scheduler_, staging_pool_, arena_) {}

    ~QuadArrayIndexBuffer() = default;

private:
    u32 GetQuadsNum(u32 num_indices_) const override {
        return num_indices_ / 4;
    }

    template <typename T>
    static std::array<T, 6> MakeIndices(u32 quad, u32 first) {
        std::array<T, 6> indices{0, 1, 2, 0, 2, 3};
        for (T& index : indices) {
            index = static_cast<T>(first + index + quad * 4);
        }
        return indices;
    }

    void MakeAndUpdateIndices(u8* staging_data, size_t quad_size, u32 quad, u32 first) override {
        switch (index_type) {
        case VK_INDEX_TYPE_UINT8_EXT:
            std::memcpy(staging_data, MakeIndices<u8>(quad, first).data(), quad_size);
            break;
        case VK_INDEX_TYPE_UINT16:
            std::memcpy(staging_data, MakeIndices<u16>(quad, first).data(), quad_size);
            break;
        case VK_INDEX_TYPE_UINT32:
            std::memcpy(staging_data, MakeIndices<u32>(quad, first).data(), quad_size);
            break;
        default:
            ASSERT(false);
            break;
        }
    }
};

class QuadStripIndexBuffer : public QuadIndexBuffer {
public:
    QuadStripIndexBuffer(const Device& device_, MemoryAllocator& memory_allocator_,
                         Scheduler& scheduler_, StagingBufferPool& staging_pool_,
                         BufferArena& arena_)
        : QuadIndexBuffer(device_, memory_allocator_, scheduler_, staging_pool_, arena_) {}

    ~QuadStripIndexBuffer() = default;

private:
    u32 GetQuadsNum(u32 num_indices_) const override {
        return num_indices_ >= 4 ? (num_indices_ - 2) / 2 : 0;
    }

    template <typename T>
    static std::array<T, 6> MakeIndices(u32 quad, u32 first) {
        std::array<T, 6> indices{0, 3, 1, 0, 2, 3};
        for (T& index : indices) {
            index = static_cast<T>(first + index + quad * 2);
        }
        return indices;
    }

    void MakeAndUpdateIndices(u8* staging_data, size_t quad_size, u32 quad, u32 first) override {
        switch (index_type) {
        case VK_INDEX_TYPE_UINT8_EXT:
            std::memcpy(staging_data, MakeIndices<u8>(quad, first).data(), quad_size);
            break;
        case VK_INDEX_TYPE_UINT16:
            std::memcpy(staging_data, MakeIndices<u16>(quad, first).data(), quad_size);
            break;
        case VK_INDEX_TYPE_UINT32:
            std::memcpy(staging_data, MakeIndices<u32>(quad, first).data(), quad_size);
            break;
        default:
            ASSERT(false);
            break;
        }
    }
};

BufferCacheRuntime::BufferCacheRuntime(const Device& device_, MemoryAllocator& memory_allocator_,
                                       Scheduler& scheduler_, StagingBufferPool& staging_pool_,
                                       GuestDescriptorQueue& guest_descriptor_queue_,
                                       ComputePassDescriptorQueue& compute_pass_descriptor_queue,
                                       DescriptorPool& descriptor_pool)
    : device{device_},
      uniform_buffer_alignment{static_cast<u32>(device_.GetUniformBufferAlignment())},
      storage_buffer_alignment{static_cast<u32>(device_.GetStorageBufferAlignment())},
      memory_allocator{memory_allocator_}, scheduler{scheduler_},
      master_semaphore{scheduler_.GetMasterSemaphore()}, staging_pool{staging_pool_},
      guest_descriptor_queue{&guest_descriptor_queue_}, arena{device_, scheduler_},
      quad_index_pass(device, scheduler, descriptor_pool, staging_pool,
                      compute_pass_descriptor_queue),
      multi_range_buffers(device_) {
    const VkDriverIdKHR driver_id = device.GetDriverID();
    const bool enable_vertex_repack = VertexRepackEnabled();
    LOG_INFO(Render_Vulkan, "69-byte vertex layout repacking {} ({})",
             enable_vertex_repack ? "enabled" : "disabled",
             "portable Vulkan layout fallback");
    static_vertex_repack =
        StaticVertexRepackEnabled(device.GetMinVertexInputBindingStrideAlignment());
    LOG_INFO(Render_Vulkan, "Vertex repacking without dynamic vertex input {}",
             static_vertex_repack ? "enabled" : "disabled");
    if (enable_vertex_repack) {
        vertex_repack_pass = std::make_unique<VertexRepackPass>(
            device, scheduler, descriptor_pool, staging_pool, compute_pass_descriptor_queue);
    }
    limit_dynamic_storage_buffers = driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY ||
                                    driver_id == VK_DRIVER_ID_ARM_PROPRIETARY;
    if (limit_dynamic_storage_buffers) {
        // Guest storage buffers are bound as plain VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, so the
        // per-stage limit applies, not the much lower dynamic one (16 on Adreno 830, which left
        // Ocarina of Time's compute shaders with half their buffers unbound).
        max_dynamic_storage_buffers = device.GetMaxPerStageDescriptorStorageBuffers();
    }
    if (device.SupportsUint8Indices()) {
        uint8_pass = std::make_unique<Uint8Pass>(device, scheduler, descriptor_pool, staging_pool,
                                                 compute_pass_descriptor_queue);
    }
    if (scheduler.BufferArenaEnabled()) {
        upload_pool = std::make_unique<StagingBufferPool>(device, memory_allocator, scheduler,
                                                          arena.Clock(), 2);
        render_uniform_pool = std::make_unique<StagingBufferPool>(device, memory_allocator,
                                                                  scheduler, nullptr, 4, true);
        render_inline_ring = std::make_unique<u8[]>(RenderInlineRingBytes);
    }
    quad_array_index_buffer = std::make_shared<QuadArrayIndexBuffer>(
        device_, memory_allocator_, scheduler_, staging_pool_, arena);
    quad_strip_index_buffer = std::make_shared<QuadStripIndexBuffer>(
        device_, memory_allocator_, scheduler_, staging_pool_, arena);
}

BufferCacheRuntime::~BufferCacheRuntime() noexcept {
    Buffer* current = usage_tracked_head;
    while (current != nullptr) {
        Buffer* const next = current->usage_next;
        current->usage_prev = nullptr;
        current->usage_next = nullptr;
        current->has_usage_tracking = false;
        current = next;
    }
    usage_tracked_head = nullptr;
}

void BufferCacheRuntime::LinkUsageTracked(Buffer& buffer) noexcept {
    buffer.usage_prev = nullptr;
    buffer.usage_next = usage_tracked_head;
    if (usage_tracked_head != nullptr) {
        usage_tracked_head->usage_prev = &buffer;
    }
    usage_tracked_head = &buffer;
}

void BufferCacheRuntime::UnlinkUsageTracked(Buffer& buffer) noexcept {
    if (buffer.usage_prev != nullptr) {
        buffer.usage_prev->usage_next = buffer.usage_next;
    } else if (usage_tracked_head == &buffer) {
        usage_tracked_head = buffer.usage_next;
    }
    if (buffer.usage_next != nullptr) {
        buffer.usage_next->usage_prev = buffer.usage_prev;
    }
    buffer.usage_prev = nullptr;
    buffer.usage_next = nullptr;
}

void BufferCacheRuntime::RelinkUsageTracked(Buffer& old_buffer, Buffer& new_buffer) noexcept {
    if (new_buffer.usage_prev != nullptr) {
        new_buffer.usage_prev->usage_next = &new_buffer;
    } else if (usage_tracked_head == &old_buffer) {
        usage_tracked_head = &new_buffer;
    }
    if (new_buffer.usage_next != nullptr) {
        new_buffer.usage_next->usage_prev = &new_buffer;
    }
}

u32 BufferCacheRuntime::ComputeVertexRepackMask(const Tegra::Engines::Maxwell3D::Regs& regs,
                                                bool dynamic_input) const {
    const bool input_supported = VertexRepackInputSupported(dynamic_input, static_vertex_repack);
    return vertex_repack_pass && input_supported ? VertexRepackMask(regs) : 0;
}

u32 BufferCacheRuntime::SetVertexRepackLayout(const Tegra::Engines::Maxwell3D::Regs& regs,
                                            bool dynamic_input) {
    const u32 old_mask = vertex_repack_mask;
    vertex_repack_mask = ComputeVertexRepackMask(regs, dynamic_input);
    if (vertex_repack_mask != old_mask) {
        LOG_DEBUG(Render_Vulkan, "Vertex repack selection: mask={:#x}, dynamic_input={}",
                  vertex_repack_mask, dynamic_input);
    }
    return old_mask ^ vertex_repack_mask;
}

StagingBufferRef BufferCacheRuntime::UploadStagingBuffer(size_t size) {
    return UploadPool().Request(size, MemoryUsage::Upload);
}

StagingBufferRef BufferCacheRuntime::DownloadStagingBuffer(size_t size, bool deferred) {
    return staging_pool.Request(size, MemoryUsage::Download, deferred);
}

void BufferCacheRuntime::BindTextureBuffer(Buffer& buffer, u32 offset, u32 size,
                                           VideoCore::Surface::PixelFormat format) {
    const bool is_null = buffer.IsNull();
    if (is_null && device.HasNullDescriptor()) {
        guest_descriptor_queue->AddTexelBuffer(VK_NULL_HANDLE, 0, 0, 0, VK_FORMAT_R8_UNORM);
        return;
    }
    if (format == VideoCore::Surface::PixelFormat::Invalid) {
        format = VideoCore::Surface::PixelFormat::R8_UNORM;
    }
    const auto host_format =
        MaxwellToVK::SurfaceFormat(device, FormatType::Buffer, false, format).format;
    constexpr VkFormatFeatureFlags features =
        VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT | VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT;
    const u32 block_size = vkuFormatTexelBlockSize(host_format);
    const u32 texels_per_block = vkuFormatTexelsPerBlock(host_format);
    const auto alignment = device.GetTexelBufferOffsetAlignment(
        block_size % 3 == 0 ? block_size / 3 : block_size);
    const auto buffer_size = is_null ? NullBufferSize() : buffer.SizeBytes();
    const auto view_offset = is_null ? 0u : offset;
    const bool descriptor_buffer = guest_descriptor_queue->UsesDescriptorBuffer();
    const auto address = buffer.DeviceAddress();
    const auto range = ClampTexelBufferRange(view_offset, is_null ? block_size : size, buffer_size,
                                            descriptor_buffer ? 1 : alignment,
                                            block_size, texels_per_block,
                                            device.GetMaxTexelBufferElements());
    const bool invalid_address =
        descriptor_buffer &&
        (address == 0 || alignment == 0 || (address + view_offset) % alignment != 0);
    if (range == 0 || invalid_address ||
        !device.IsFormatSupported(host_format, features, FormatType::Buffer)) {
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
            LOG_ERROR(Render_Vulkan,
                      "Invalid texel buffer binding: format={} offset={} size={} buffer_size={} "
                      "address={:#x} alignment={} max_elements={}",
                      host_format, offset, size, buffer_size, address, alignment,
                      device.GetMaxTexelBufferElements());
        }
        guest_descriptor_queue->RejectTexelBuffer();
        return;
    }
    if (descriptor_buffer) {
        guest_descriptor_queue->AddTexelBuffer(VK_NULL_HANDLE, address, view_offset, range,
                                               host_format);
        return;
    }
    const Buffer::TexelView view = buffer.View(view_offset, range, host_format);
    if (view.handle != VK_NULL_HANDLE) {
        guest_descriptor_queue->AddTexelBuffer(view.handle, view.stamp);
    } else {
        guest_descriptor_queue->RejectTexelBuffer();
    }
}

void BufferCacheRuntime::FreeDeferredStagingBuffer(StagingBufferRef& ref) {
    staging_pool.FreeDeferred(ref);
}

u64 BufferCacheRuntime::GetDeviceLocalMemory() const {
    return device.GetDeviceLocalMemory();
}

u64 BufferCacheRuntime::GetDeviceMemoryUsage() const {
    return device.GetDeviceMemoryUsage();
}

bool BufferCacheRuntime::CanReportMemoryUsage() const {
    return device.CanReportMemoryUsage();
}

u64 BufferCacheRuntime::GetBufferAllocationTail() const {
    return device.IsMoltenVK() ? MOLTENVK_BUFFER_TAIL : 0;
}

u64 BufferCacheRuntime::GetMaxStorageBufferRange() const {
    return device.GetMaxStorageBufferRange();
}

void BufferCacheRuntime::TickFrame([[maybe_unused]] Common::SlotVector<Buffer>& slot_buffers) noexcept {
    const u64 tick = scheduler.CurrentTick();
    const u64 completed_tick = master_semaphore.KnownGpuTick();
    multi_range_buffers.TickFrame(scheduler, tick, completed_tick);
    for (auto it = retired_sparse_sources.rbegin();
         it != retired_sparse_sources.rend() && !it->tick; ++it) {
        it->tick = tick;
    }
    while (!retired_sparse_sources.empty() &&
           *retired_sparse_sources.front().tick <= completed_tick) {
        retired_sparse_sources.pop_front();
    }
    arena.TickFrame();
    retired_texel_views.Tick();
    if (upload_pool) {
        upload_pool->TickFrame();
    }
    for (Buffer* current = usage_tracked_head; current != nullptr;) {
        Buffer* const next = current->usage_next;
        if (current->PrevUsageTick() != 0 && arena.IsFree(current->PrevUsageTick())) {
            current->ResetPrevUsageTracking();
        }
        if (current->LastUsageTick() == 0 || arena.IsFree(current->LastUsageTick())) {
            current->ResetUsageTracking();
        }
        current = next;
    }
}

void BufferCacheRuntime::TickFrameRender() {
    if (render_uniform_pool) {
        render_uniform_pool->TickFrame();
    }
}

void BufferCacheRuntime::ExtendRenderUniformsTick(u64 from_tick) noexcept {
    if (render_uniform_pool) {
        render_uniform_pool->ExtendTick(from_tick);
    }
}

void BufferCacheRuntime::ResolveDeferredUniforms(
    size_t channel_id, std::span<const VideoCommon::DeferredStreamUniform> uniforms,
    std::span<DescriptorUpdateEntry> entries, bool use_descriptor_buffer,
    Tegra::MaxwellDeviceMemoryManager& device_memory, std::span<const u8> inline_data) {
    struct RenderUniformRuntime {
        using StreamUniformRef = BufferCacheRuntime::StreamUniformRef;
        StagingBufferPool& pool;
        const MasterSemaphore& master_semaphore;
        bool use_descriptor_buffer;
        DescriptorUpdateEntry* target_entry{};
        StreamUniformRef last_ref{};

        [[nodiscard]] u64 CurrentTick() const noexcept {
            return master_semaphore.CurrentTick();
        }
        [[nodiscard]] bool IsStreamUniformAlive(const StreamUniformRef& ref) const noexcept {
            if (ref.stream_epoch0 != 0) [[likely]] {
                return pool.IsStreamRangeReusable(ref.offset, ref.alloc_size, ref.stream_epoch0,
                                                  ref.stream_epoch1);
            }
            return false;
        }
        [[nodiscard]] StreamUniformRef LastStreamUniformRef() const noexcept {
            return last_ref;
        }
        void WriteEntry(const StreamUniformRef& ref, u32 size) noexcept {
            if (!use_descriptor_buffer) {
                *target_entry = VkDescriptorBufferInfo{
                    .buffer = ref.buffer,
                    .offset = ref.offset,
                    .range = size,
                };
            } else {
                *target_entry = DescriptorAddress{
                    .address = ref.device_address == 0 ? 0 : ref.device_address + ref.offset,
                    .range = ref.device_address == 0 ? VK_WHOLE_SIZE : size,
                    .format = VK_FORMAT_UNDEFINED,
                };
            }
        }
        std::span<u8> BindMappedUniformBuffer(size_t, u32, u32 size) {
            const StagingBufferRef ref = pool.Request(size, MemoryUsage::Upload);
            last_ref = StreamUniformRef{
                .buffer = ref.buffer,
                .device_address = ref.device_address,
                .offset = static_cast<u32>(ref.offset),
                .alloc_size = size,
                .stream_epoch0 = ref.stream_epoch0,
                .stream_epoch1 = ref.stream_epoch1,
            };
            WriteEntry(last_ref, size);
            return ref.mapped_span;
        }
        void RebindStreamUniform(const StreamUniformRef& ref, u32 size) {
            if (ref.stream_epoch0 != 0) [[likely]] {
                pool.TouchStreamRange(ref.offset, ref.alloc_size);
            }
            WriteEntry(ref, size);
        }
    };

    StagingBufferPool& pool = *render_uniform_pool;
    RenderUniformRuntime render_runtime{pool, master_semaphore, use_descriptor_buffer};
    if (VideoCommon::UniformStreamReuseEnabled()) [[likely]] {
        RenderUniformReuse* reuse = last_render_reuse;
        if (channel_id != last_render_reuse_channel || reuse == nullptr) [[unlikely]] {
            auto& ptr = render_uniform_reuse[channel_id];
            if (!ptr) {
                ptr = std::make_unique<RenderUniformReuse>();
            }
            reuse = ptr.get();
            last_render_reuse_channel = channel_id;
            last_render_reuse = reuse;
        }
        for (const auto& u : uniforms) {
            render_runtime.target_entry = &entries[u.entry_index];
            if ((u.device_addr >> 63) != 0) {
                const u8* const src =
                    inline_data.data() + static_cast<size_t>(u.device_addr & 0x7FFFFFFFULL);
                if (u.size > RenderUniformReuse::MaxBytes || u.stage >= VideoCommon::NUM_STAGES) {
                    const std::span<u8> span =
                        render_runtime.BindMappedUniformBuffer(0, 0, u.size);
                    std::memcpy(span.data(), src, u.size);
                    continue;
                }
                auto& slot = reuse->slots[u.stage][u.slot];
                if (slot.direct > 0) {
                    --slot.direct;
                    const std::span<u8> span =
                        render_runtime.BindMappedUniformBuffer(u.stage, 0, u.size);
                    std::memcpy(span.data(), src, u.size);
                    if (slot.direct == 0) {
                        std::memcpy(slot.bytes.data(), src, u.size);
                        slot.ref = render_runtime.LastStreamUniformRef();
                        slot.tick = render_runtime.CurrentTick();
                        slot.device_addr = u.device_addr;
                        slot.size = u.size;
                    }
                    continue;
                }
                if (slot.size == u.size &&
                    VideoCommon::uniform_reuse_detail::StreamUniformSlotAlive(
                        render_runtime, slot.ref, slot.tick) &&
                    std::memcmp(slot.bytes.data(), src, u.size) == 0) {
                    slot.misses = 0;
                    slot.direct_cap = RenderUniformReuse::DirectBinds;
                    render_runtime.RebindStreamUniform(slot.ref, u.size);
                    continue;
                }
                const std::span<u8> span =
                    render_runtime.BindMappedUniformBuffer(u.stage, 0, u.size);
                std::memcpy(span.data(), src, u.size);
                if (++slot.misses >= RenderUniformReuse::MissStreak) {
                    slot.direct = slot.direct_cap;
                    slot.direct_cap = (std::min<u16>)(
                        static_cast<u16>(slot.direct_cap * 2), RenderUniformReuse::DirectBindsMax);
                    slot.misses = 0;
                    slot.size = 0;
                } else {
                    std::memcpy(slot.bytes.data(), src, u.size);
                    slot.ref = render_runtime.LastStreamUniformRef();
                    slot.tick = render_runtime.CurrentTick();
                    slot.device_addr = u.device_addr;
                    slot.size = u.size;
                }
                continue;
            }
            if (u.size <= RenderUniformReuse::MaxBytes) [[likely]] {
                (void)VideoCommon::BindSmallUniformReusing(*reuse, render_runtime, device_memory,
                                                           u.stage, u.slot, 0, u.device_addr,
                                                           u.size, false, nullptr, 0);
                continue;
            }
            const u8* src = VideoCommon::uniform_reuse_detail::DirectUniformPointer(
                device_memory, u.device_addr, u.size);
            if (src == nullptr) {
                if (render_large_scratch.size() < u.size) {
                    render_large_scratch.resize(u.size);
                }
                device_memory.ReadBlockUnsafe(u.device_addr, render_large_scratch.data(), u.size);
                src = render_large_scratch.data();
            }
            const size_t lidx = static_cast<size_t>(((u.device_addr >> 10) ^ (u.device_addr >> 16)) &
                                                    (RenderLargeUniformSlots - 1));
            auto& lslot = render_large_uniforms[lidx];
            if (lslot.device_addr == u.device_addr && lslot.size == u.size &&
                VideoCommon::uniform_reuse_detail::StreamUniformSlotAlive(
                    render_runtime, lslot.ref, lslot.tick) &&
                std::memcmp(lslot.bytes.data(), src, u.size) == 0) {
                render_runtime.RebindStreamUniform(lslot.ref, u.size);
                continue;
            }
            const std::span<u8> span = render_runtime.BindMappedUniformBuffer(u.stage, 0, u.size);
            std::memcpy(span.data(), src, u.size);
            lslot.bytes.resize(u.size);
            std::memcpy(lslot.bytes.data(), src, u.size);
            lslot.ref = render_runtime.LastStreamUniformRef();
            lslot.tick = render_runtime.CurrentTick();
            lslot.device_addr = u.device_addr;
            lslot.size = u.size;
        }
    } else {
        for (const auto& u : uniforms) {
            render_runtime.target_entry = &entries[u.entry_index];
            const std::span<u8> span = render_runtime.BindMappedUniformBuffer(u.stage, 0, u.size);
            if ((u.device_addr >> 63) != 0) {
                const u8* const src =
                    inline_data.data() + static_cast<size_t>(u.device_addr & 0x7FFFFFFFULL);
                std::memcpy(span.data(), src, u.size);
            } else {
                device_memory.ReadBlockUnsafe(u.device_addr, span.data(), u.size);
            }
        }
    }
}

bool BufferCacheRuntime::RetireBufferIfSparseSource(Buffer& buffer) {
    // Check the aliases first: a buffer with no active or retired alias returns
    // without allocating retirement storage, exactly as before this path cared
    // about allocation failure.
    if (!multi_range_buffers.DropOwner(scheduler, buffer.Handle())) {
        return false;
    }
    // Allocate the retirement slot before ownership changes hands: if the deque
    // node allocation throws, the buffer is untouched and still owned, instead of
    // the half-constructed RetiredSparseSource destroying it while the GPU may
    // still be reading it. The aliases retired above keep their sparse_sources
    // record, so a later retry of this call still reports a match.
    RetiredSparseSource& slot = retired_sparse_sources.emplace_back();
    slot.buffer.emplace(std::move(buffer));
    return true;
}

bool BufferCacheRuntime::IsFree(u64 tick) {
    return scheduler.IsFree(tick);
}

void BufferCacheRuntime::Wait(u64 tick) {
    const BufferArena::ImmediateScope immediate{arena};
    scheduler.Wait(tick);
}

void BufferCacheRuntime::WaitSubmittedTick(u64 tick) {
    auto& master = scheduler.GetMasterSemaphore();
    if (master.IsFree(tick)) {
        return;
    }
    // The copy's submission may be deferred (Scheduler::DeferFlush): the split's front asks the
    // back for it rather than waiting for the back's next submission. If the back has stopped,
    // nothing else uses the scheduler and Wait submits it.
    if (!scheduler.IsSubmitted(tick) && VideoCommon::GpuSplit::Get().Active() &&
        !VideoCommon::GpuSplit::OwnsScheduler()) {
        VideoCommon::Nx2Profile::Scope scope{VideoCommon::Nx2Profile::Zone::ListSubmitWait};
        if (!scheduler.WaitSubmitted(tick)) {
            scheduler.Wait(tick);
            return;
        }
    }
    VideoCommon::Nx2Profile::Scope scope{VideoCommon::Nx2Profile::Zone::ListGpuWait};
    master.Wait(tick);
}

void BufferCacheRuntime::Finish() {
    const BufferArena::ImmediateScope immediate{arena};
    scheduler.Finish();
}

void BufferCacheRuntime::FinishForHostRead() {
    const BufferArena::ImmediateScope immediate{arena};
    arena.OutsideRenderPass();
    arena.CopyBarrier(BufferArena::Barrier::HostRead);
    scheduler.Finish();
}

u64 BufferCacheRuntime::SubmitForHostRead() {
    const BufferArena::ImmediateScope immediate{arena};
    arena.OutsideRenderPass();
    arena.CopyBarrier(BufferArena::Barrier::HostRead);
    return scheduler.Flush();
}

u64 BufferCacheRuntime::SubmitUnlentHostRead() {
    return scheduler.Flush();
}

u64 BufferCacheRuntime::QueueUnlentHostRead() {
    const u64 tick = scheduler.CurrentTick();
    if (!scheduler.DeferFlush()) {
        scheduler.Flush();
    }
    return tick;
}

u64 BufferCacheRuntime::QueueForHostRead() {
    const BufferArena::ImmediateScope immediate{arena};
    arena.OutsideRenderPass();
    arena.CopyBarrier(BufferArena::Barrier::HostRead);
    const u64 tick = scheduler.CurrentTick();
    if (!scheduler.DeferFlush()) {
        scheduler.Flush();
    }
    return tick;
}

void BufferCacheRuntime::WaitForHostRead(u64 tick) {
    if (scheduler.IsFree(tick)) {
        return;
    }
    auto& master = scheduler.GetMasterSemaphore();
    const auto sample = master.BeginWaitSample(tick);
    // A queued tick may not be submitted yet. Only the split's back submits: other threads ask it
    // to, as for fences (InnerFence::Wait). On the back, and once it has stopped, Wait submits it.
    if (!scheduler.IsSubmitted(tick) && VideoCommon::GpuSplit::Get().Active() &&
        !VideoCommon::GpuSplit::OwnsScheduler() && scheduler.WaitSubmitted(tick)) {
        master.Wait(tick);
    } else {
        scheduler.Wait(tick);
    }
    const auto source = VideoCore::AsyncReadback::t_reading
                            ? MasterSemaphore::WaitSource::GuestRead
                            : MasterSemaphore::WaitSource::GpuSideWrite;
    master.EndWaitSample(sample, tick, source);
}

bool BufferCacheRuntime::IsFreeNow(u64 tick) {
    if (scheduler.IsFree(tick)) {
        return true;
    }
    if (!scheduler.IsSubmitted(tick)) {
        return false;
    }
    scheduler.GetMasterSemaphore().Refresh();
    return scheduler.IsFree(tick);
}

namespace {
// EDEN_NX2_GPU_PROFILE: copies that end a render pass, by the CopyBuffer caller line and the
// SynchronizeBuffer call site (0: not inside one), with their bytes.
struct InPassCopyStats {
    u64 count = 0;
    u64 bytes = 0;
    u64 tiny = 0; // 256 bytes or less
};
std::mutex g_in_pass_mutex;
std::map<std::tuple<u32, u32, bool, bool>, InPassCopyStats> g_in_pass_copies;
u64 g_in_pass_window = 0;

void NoteInPassCopy(u32 caller_line, u32 sync_line, u64 bytes, bool stream, bool reorder) {
    const u64 now = VideoCommon::Nx2Profile::Now();
    std::scoped_lock lock{g_in_pass_mutex};
    auto& stats = g_in_pass_copies[{caller_line, sync_line, stream, reorder}];
    ++stats.count;
    stats.bytes += bytes;
    stats.tiny += bytes <= 256 ? 1 : 0;
    if (g_in_pass_window == 0) {
        g_in_pass_window = now;
        return;
    }
    if (now - g_in_pass_window < 10'000'000'000ULL) {
        return;
    }
    const double seconds = static_cast<double>(now - g_in_pass_window) / 1e9;
    g_in_pass_window = now;
    std::vector<std::pair<u64, std::string>> lines;
    for (const auto& [key, s] : g_in_pass_copies) {
        const auto& [caller, sync, from_stream, could_reorder] = key;
        lines.emplace_back(s.count, fmt::format("{:.0f}/s, {:.0f} bytes each, {:.0f}% of 256 bytes or less: CopyBuffer from buffer_cache.h:{} via SynchronizeBuffer at line {} (stream {}, reorder {})",
                                                static_cast<double>(s.count) / seconds,
                                                static_cast<double>(s.bytes) / static_cast<double>(s.count),
                                                100.0 * static_cast<double>(s.tiny) / static_cast<double>(s.count),
                                                caller, sync, from_stream, could_reorder));
    }
    g_in_pass_copies.clear();
    std::sort(lines.rbegin(), lines.rend());
    for (size_t i = 0; i < lines.size() && i < 10; ++i) {
        LOG_INFO(Render_Vulkan, "Buffer copies inside a render pass: {}", lines[i].second);
    }
}
} // Anonymous namespace

bool BufferCacheRuntime::CanReorderUpload(Buffer& buffer,
                                          std::span<const VideoCommon::BufferCopy> copies) {
    if (Settings::values.disable_buffer_reorder) {
        return false;
    }
    buffer.NoteUpload();
    // Reordering to the upload command buffer only avoids ending an active render pass.
    // Outside a render pass, keeping uploads in the in-order batch avoids splitting batches,
    // opening the upload command buffer, and polling timeline semaphores.
    if (!BufferArena::Collecting() && !scheduler.HasActiveRenderPassNoJoin()) {
        for (const VideoCommon::BufferCopy& copy : copies) {
            buffer.MarkUsage(copy.dst_offset, copy.size);
        }
        return false;
    }
    if (buffer.PrevUsageTick() != 0 && arena.IsFree(buffer.PrevUsageTick())) {
        buffer.ResetPrevUsageTracking();
    }
    bool curr_used = false;
    bool prev_used = false;
    for (const VideoCommon::BufferCopy& copy : copies) {
        if (!curr_used && buffer.IsCurrRegionUsed(copy.dst_offset, copy.size)) {
            curr_used = true;
            break;
        }
        if (!prev_used && buffer.IsPrevRegionUsed(copy.dst_offset, copy.size)) {
            prev_used = true;
        }
    }
    bool reorder = !curr_used && !prev_used;
    bool refreshed_semaphore = false;
    if (!reorder && !curr_used && prev_used) {
        const auto prev_tick = arena.TickOf(buffer.PrevUsageTick());
        if (prev_tick) {
            refreshed_semaphore = true;
            if (IsFreeNow(*prev_tick)) {
                buffer.ResetPrevUsageTracking();
                reorder = true;
            }
        }
    }
    if (!reorder && !refreshed_semaphore) {
        // Only work whose submission has finished used the buffer: nothing in flight reads the
        // regions, so the upload may still go to the upload command buffer and leave the render
        // pass open. A use in the open command buffer carries its current tick, which is never
        // finished.
        const auto tick = arena.TickOf(buffer.LastUsageTick());
        if (tick && IsFreeNow(*tick)) {
            buffer.ResetUsageTracking();
            reorder = true;
        }
    }
    // Whichever buffer the upload goes to, stamp its regions: a later upload to them stays in
    // order behind it, since the upload command buffer has no barrier between its copies and the
    // open command buffer runs after it.
    for (const VideoCommon::BufferCopy& copy : copies) {
        buffer.MarkUsage(copy.dst_offset, copy.size);
    }
    return reorder;
}

void BufferCacheRuntime::CopyBuffer(VkBuffer dst_buffer, VkBuffer src_buffer,
                                    std::span<const VideoCommon::BufferCopy> copies, bool barrier,
                                    bool can_reorder_upload, std::source_location location) {
    if (dst_buffer == VK_NULL_HANDLE || src_buffer == VK_NULL_HANDLE) {
        return;
    }
    // Measuring a popular game, this number never exceeds the specified size once data is warmed up
    boost::container::small_vector<VkBufferCopy, 8> vk_copies(copies.size());
    std::ranges::transform(copies, vk_copies.begin(), MakeBufferCopy);
    const std::span<const VkBufferCopy> span{vk_copies.data(), vk_copies.size()};
    const bool stream = src_buffer == UploadPool().StreamBuf();
    if (stream && can_reorder_upload) {
        arena.Copy(src_buffer, dst_buffer, span, BufferArena::CopyMode::UploadBuffer, false);
        return;
    }
    if (VideoCommon::Nx2Profile::Enabled() && scheduler.IsRenderPassActive()) {
        u64 bytes = 0;
        for (const VkBufferCopy& copy : vk_copies) {
            bytes += copy.size;
        }
        NoteInPassCopy(location.line(), VideoCommon::g_profile_sync_line, bytes, stream,
                       can_reorder_upload);
    }
    arena.OutsideRenderPass(location);
    // Only in-order stream uploads share barriers. Dedicated staging buffers retain their normal
    // recording path and tick-based reuse.
    const bool batched = barrier && stream && !vk_copies.empty();
    if (batched) {
        Scheduler::CountBatchedUpload(location);
    } else {
        Scheduler::CountCopy(1, location);
    }
    arena.Copy(src_buffer, dst_buffer, span,
               batched ? BufferArena::CopyMode::Batched : BufferArena::CopyMode::Plain, barrier);
}

void BufferCacheRuntime::PreCopyBarrier() {
    arena.OutsideRenderPass();
    arena.CopyBarrier(BufferArena::Barrier::PreCopy);
}

bool BufferCacheRuntime::CanBatchListPageCopies() const noexcept {
    return VideoCommon::GpuSplit::OnBackThread() && !scheduler.RenderRecordersEnabled() &&
           !scheduler.BufferArenaEnabled();
}

void BufferCacheRuntime::CopyListPageBatch(std::vector<VideoCommon::Nx2ListPageCopy<VkBuffer>> copies,
                                           std::source_location location) {
    if (copies.empty()) {
        return;
    }
    const std::span records{copies};
    scheduler.Record([copies = std::move(copies)](vk::CommandBuffer cmdbuf) {
        for (const auto& copy : copies) {
            if (!copy.superseded) {
                const VkBufferCopy region = MakeBufferCopy(copy.region);
                cmdbuf.CopyBuffer(copy.src, copy.dst, region);
            }
        }
    }, location);
    const u64 chunk = scheduler.RecordingChunk();
    u64 superseded = 0;
    for (auto& record : records) {
        if (!record.stamp) {
            continue;
        }
        auto& stamp = *record.stamp;
        if (record.replaces && stamp.chunk == chunk) {
            *stamp.superseded = true;
            ++superseded;
        }
        stamp = {chunk, &record.superseded};
    }
    Scheduler::CountCopy(records.size() - superseded, location);
    VideoCommon::Nx2Profile::Add(VideoCommon::Nx2Profile::Counter::ListCopiesSuperseded, superseded);
}

void BufferCacheRuntime::RecordListPageCopiesDirect(
    std::span<const VideoCommon::Nx2ListPageCopy<VkBuffer>> copies,
    std::source_location location) {
    if (copies.empty()) {
        return;
    }
    boost::container::small_vector<VideoCommon::Nx2ListPageCopy<VkBuffer>, 4> batch(copies.begin(),
                                                                                    copies.end());
    const size_t count = batch.size();
    scheduler.RequestOutsideRenderPassOperationContext(location);
    scheduler.Record([batch = std::move(batch)](vk::CommandBuffer cmdbuf) {
        constexpr VkMemoryBarrier pre_barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        };
        constexpr VkMemoryBarrier post_barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask =
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT,
        };
        cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, pre_barrier);
        for (const auto& copy : batch) {
            const VkBufferCopy region = MakeBufferCopy(copy.region);
            cmdbuf.CopyBuffer(copy.src, copy.dst, region);
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER_HOST, 0, post_barrier);
    }, location);
    Scheduler::CountCopy(count, location);
}

void BufferCacheRuntime::PostCopyBarrier() {
    arena.OutsideRenderPass();
    arena.CopyBarrier(BufferArena::Barrier::PostCopy);
}

void BufferCacheRuntime::ClearBuffer(VkBuffer dest_buffer, u32 offset, size_t size, u32 value) {
    if (dest_buffer == VK_NULL_HANDLE) {
        return;
    }
    arena.OutsideRenderPass();
    arena.Clear(dest_buffer, offset, size, value);
}

bool BufferCacheRuntime::BindMultiRangeStorageBuffer(u64 key, bool is_written) {
    if (multi_range_sources.empty() || multi_range_total == 0) {
        return false;
    }
    const MultiRangeRef ref = multi_range_buffers.Get(device, scheduler, memory_allocator, key,
                                                     multi_range_sources, multi_range_total);
    if (ref.handle == VK_NULL_HANDLE) {
        return false;
    }
    if (is_written && !ref.sparse) {
        return false;
    }
    if (ref.needs_gather) {
        PreCopyBarrier();
        VkDeviceSize dst_offset = 0;
        for (const MultiRangeSource& source : multi_range_sources) {
            const std::array<VideoCommon::BufferCopy, 1> copy{VideoCommon::BufferCopy{
                .src_offset = u64(source.offset),
                .dst_offset = u64(dst_offset),
                .size = size_t(source.size),
            }};
            CopyBuffer(ref.handle, source.handle, copy, false);
            dst_offset += source.size;
        }
        PostCopyBarrier();
        multi_range_buffers.MarkGathered(key);
    }
    guest_descriptor_queue->AddBuffer(ref.handle, ref.address, 0, ref.size);
    return true;
}

void BufferCacheRuntime::BindIndexBuffer(PrimitiveTopology topology, IndexFormat index_format,
                                         u32 base_vertex, u32 num_indices, VkBuffer buffer,
                                         u32 offset, [[maybe_unused]] u32 size) {
    VkIndexType vk_index_type = MaxwellToVK::IndexFormat(index_format);
    VkDeviceSize vk_offset = offset;
    VkBuffer vk_buffer = buffer;
    if (topology == PrimitiveTopology::Quads || topology == PrimitiveTopology::QuadStrip) {
        vk_index_type = VK_INDEX_TYPE_UINT32;
        const BufferArena::ImmediateScope immediate{arena};
        std::tie(vk_buffer, vk_offset) =
            quad_index_pass.Assemble(index_format, num_indices, base_vertex, buffer, offset,
                                     topology == PrimitiveTopology::QuadStrip);
    } else if (vk_index_type == VK_INDEX_TYPE_UINT8_EXT && !device.IsExtIndexTypeUint8Supported()) {
        vk_index_type = VK_INDEX_TYPE_UINT16;
        if (uint8_pass) {
            const BufferArena::ImmediateScope immediate{arena};
            std::tie(vk_buffer, vk_offset) = uint8_pass->Assemble(num_indices, buffer, offset);
        } else if (device.GetDriverID() == VK_DRIVER_ID_QUALCOMM_PROPRIETARY) {
            ReserveNullBuffer();
            vk_buffer = *null_buffer;
            vk_offset = 0;
        }
    }
    if (vk_buffer == VK_NULL_HANDLE) {
        // Vulkan doesn't support null index buffers. Replace it with our own null buffer.
        ReserveNullBuffer();
        vk_buffer = *null_buffer;
    }
    arena.BindIndex(vk_buffer, vk_offset, vk_index_type, true);
}

void BufferCacheRuntime::BindHostUint8IndexBuffer(std::span<const u8> indices) {
    const auto staging = UploadPool().Request(indices.size() * sizeof(u16), MemoryUsage::Upload);
    u16* const widened = reinterpret_cast<u16*>(staging.mapped_span.data());
    std::ranges::transform(indices, widened, [](u8 index) -> u16 { return index == 0xff ? 0xffff : index; });
    arena.BindIndex(staging.buffer, staging.offset, VK_INDEX_TYPE_UINT16, false);
}

void BufferCacheRuntime::BindQuadIndexBuffer(PrimitiveTopology topology, u32 first, u32 count) {
    if (count == 0) {
        ReserveNullBuffer();
        arena.BindIndex(*null_buffer, 0, VK_INDEX_TYPE_UINT32, false);
        return;
    }

    if (topology == PrimitiveTopology::Quads) {
        quad_array_index_buffer->UpdateBuffer(first + count);
        quad_array_index_buffer->BindBuffer(first);
    } else if (topology == PrimitiveTopology::QuadStrip) {
        quad_strip_index_buffer->UpdateBuffer(first + count);
        quad_strip_index_buffer->BindBuffer(first);
    }
}

bool BufferCacheRuntime::HasQuadIndexCapacity(PrimitiveTopology topology,
                                              u32 required_indices) const noexcept {
    if (topology == PrimitiveTopology::Quads) {
        return quad_array_index_buffer && quad_array_index_buffer->HasCapacity(required_indices);
    }
    if (topology == PrimitiveTopology::QuadStrip) {
        return quad_strip_index_buffer && quad_strip_index_buffer->HasCapacity(required_indices);
    }
    return false;
}

void BufferCacheRuntime::BindVertexBuffer(u32 index, VkBuffer buffer, u32 offset, u32 size, u32 stride) {
    if (index >= device.GetMaxVertexInputBindings()) {
        return;
    }
    if (buffer != VK_NULL_HANDLE && size != 0 && IsVertexRepacked(index)) {
        const BufferArena::ImmediateScope immediate{arena};
        const auto repacked =
            vertex_repack_pass->Assemble(buffer, offset, size, u64{offset} + size);
        if (!repacked) {
            return;
        }
        buffer = repacked->first;
        offset = static_cast<u32>(repacked->second);
        size = static_cast<u32>((u64{size} + 68) / 69 * 72);
        stride = 72;
    }
    if (device.IsExtExtendedDynamicStateSupported()) {
        arena.BindVertex(index, buffer, offset, size, stride, true);
        return;
    }
    if (!device.HasNullDescriptor() && buffer == VK_NULL_HANDLE) {
        ReserveNullBuffer();
        buffer = *null_buffer;
        offset = 0;
    }
    arena.BindVertex(index, buffer, offset, 0, 0, false);
}

void BufferCacheRuntime::BindVertexBuffers(VideoCommon::HostBindings<Buffer>& bindings) {
    boost::container::static_vector<VkBuffer, VideoCommon::NUM_VERTEX_BUFFERS> buffer_handles(
        bindings.buffers.size(), boost::container::default_init);
    for (u32 i = 0; i < bindings.buffers.size(); ++i) {
        auto handle = bindings.buffers[i]->Handle();
        if (handle == VK_NULL_HANDLE) {
            bindings.offsets[i] = 0;
            bindings.sizes[i] = VK_WHOLE_SIZE;
            if (!device.HasNullDescriptor()) {
                ReserveNullBuffer();
                handle = *null_buffer;
            }
        }
        buffer_handles[i] = handle;
        const u32 binding = bindings.min_index + i;
        if (handle != VK_NULL_HANDLE && IsVertexRepacked(binding) && bindings.strides[i] == 69 &&
            bindings.sizes[i] > 0) {
            const BufferArena::ImmediateScope immediate{arena};
            const auto repacked = vertex_repack_pass->Assemble(
                handle, static_cast<u32>(bindings.offsets[i]), static_cast<u32>(bindings.sizes[i]),
                bindings.buffers[i]->SizeBytes());
            if (!repacked) {
                continue;
            }
            buffer_handles[i] = repacked->first;
            bindings.offsets[i] = repacked->second;
            bindings.sizes[i] = (bindings.sizes[i] + 68) / 69 * 72;
            bindings.strides[i] = 72;
            static bool reported = false;
            if (!reported) {
                LOG_INFO(Render_Vulkan, "GPU vertex repacking active: 69 -> 72 bytes");
                reported = true;
            }
        }
    }
    const u32 device_max = device.GetMaxVertexInputBindings();
    const u32 min_binding = (std::min)(bindings.min_index, device_max);
    const u32 max_binding = (std::min)(bindings.max_index, device_max);
    const u32 binding_count = max_binding - min_binding;
    if (binding_count == 0) {
        return;
    }
    arena.BindVertices(bindings.min_index, std::span{buffer_handles}.first(binding_count),
                       bindings.offsets, bindings.sizes, bindings.strides,
                       device.IsExtExtendedDynamicStateSupported());
}

void BufferCacheRuntime::BindTransformFeedbackBuffer(u32 index, VkBuffer buffer, u32 offset,
                                                     u32 size) {
    if (!device.IsExtTransformFeedbackSupported()) {
        // Already logged in the rasterizer
        return;
    }
    if (buffer == VK_NULL_HANDLE) {
        // Vulkan doesn't support null transform feedback buffers.
        // Replace it with our own null buffer.
        ReserveNullBuffer();
        buffer = *null_buffer;
        offset = 0;
        size = 0;
    }
    const u64 vk_offset = offset;
    const u64 vk_size = size;
    arena.BindTransformFeedback(index, {&buffer, 1}, {&vk_offset, 1}, {&vk_size, 1});
}

void BufferCacheRuntime::BindTransformFeedbackBuffers(VideoCommon::HostBindings<Buffer>& bindings) {
    if (!device.IsExtTransformFeedbackSupported()) {
        // Already logged in the rasterizer
        return;
    }
    boost::container::static_vector<VkBuffer, VideoCommon::NUM_VERTEX_BUFFERS> buffer_handles(bindings.buffers.size());
    for (u32 i = 0; i < bindings.buffers.size(); ++i) {
        auto handle = bindings.buffers[i]->Handle();
        if (handle == VK_NULL_HANDLE) {
            ReserveNullBuffer();
            handle = *null_buffer;
            bindings.offsets[i] = 0;
            bindings.sizes[i] = 0;
        }
        buffer_handles[i] = handle;
    }
    arena.BindTransformFeedback(0, buffer_handles, bindings.offsets, bindings.sizes);
}

void BufferCacheRuntime::ReserveNullBuffer() {
    if (!null_buffer) {
        null_buffer = CreateNullBuffer();
    }
}

VkDeviceSize BufferCacheRuntime::NullBufferSize() const {
    return device.IsMoltenVK() ? MOLTENVK_BUFFER_TAIL : 16;
}

vk::Buffer BufferCacheRuntime::CreateNullBuffer() {
    VkBufferCreateInfo create_info{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = NullBufferSize(),
        .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
                 VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    if (device.IsExtTransformFeedbackSupported()) {
        create_info.usage |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT;
    }
    if (device.IsBufferDeviceAddressSupported()) {
        create_info.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
    vk::Buffer ret = memory_allocator.CreateBuffer(create_info, MemoryUsage::DeviceLocal);
    if (device.NamesObjects()) {
        ret.SetObjectNameEXT("Null buffer");
    }

    arena.OutsideRenderPass();
    arena.Fill(*ret, 0, VK_WHOLE_SIZE,
               VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_INDEX_READ_BIT |
                   VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT |
                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);

    return ret;
}

} // namespace Vulkan
