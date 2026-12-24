// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <condition_variable>
#include <chrono>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "shader_recompiler/storage_write_extent.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/compute_write_grid.h"
#include "video_core/buffer_cache/indirect_buffer.h"
#include "video_core/buffer_cache/memory_tracker_base.h"
#include "video_core/control/channel_state.h"
#include "video_core/gpu.h"
#include "video_core/nx2_owed_words.h"
#include "video_core/query_cache/query_cache.h"
#include "video_core/renderer_null/null_rasterizer.h"

namespace {

struct Runtime;

struct Buffer : VideoCommon::BufferBase {
    Buffer(Runtime&, VideoCommon::NullBufferParams params) : BufferBase{params} {}
    Buffer(Runtime&, DAddr address, u32 size, bool mapped)
        : BufferBase{address, size}, bytes(size), host_mapped{mapped} {}

    void MarkUsage(u64 offset, u64 size) {
        REQUIRE(offset + size <= bytes.size());
    }
    std::span<u8> Mapped() {
        return host_mapped ? std::span{bytes} : std::span<u8>{};
    }
    u64 LastUsageTick() const {
        return tick;
    }

    std::vector<u8> bytes;
    bool host_mapped{};
    u64 tick{};
};

struct Staging {
    Buffer* buffer;
    u64 offset;
    std::span<u8> mapped_span;
};

struct Runtime {
    bool CanReportMemoryUsage() const {
        return false;
    }
    u64 GetBufferAllocationTail() const {
        return 0;
    }
    u64 GetDeviceLocalMemory() const {
        return 0;
    }
    u64 GetMaxStorageBufferRange() const {
        return 1ULL << 30;
    }
    u32 GetStorageBufferAlignment() const {
        return alignment;
    }
    u32 GetUniformBufferAlignment() const {
        return 1;
    }
    bool IsFree(u64 tick) const {
        return tick <= completed_tick;
    }
    u64 CurrentTick() const {
        return submitted_tick + 1;
    }
    void WaitSubmittedTick(u64) {}
    void ClearBuffer(Buffer& buffer, u32 offset, size_t size, u32 value) {
        REQUIRE(offset + size <= buffer.bytes.size());
        std::memset(buffer.bytes.data() + offset, static_cast<int>(value), size);
    }
    bool CanReorderUpload(const Buffer&, std::span<VideoCommon::BufferCopy>) const {
        return false;
    }
    Staging DownloadStagingBuffer(u64 size, bool = false) {
        // Kept until the end: read downloads hold theirs past the next request.
        stagings.push_back(std::make_unique<Buffer>(*this, 0, size + 128, false));
        ++allocations;
        Buffer* const staging = stagings.back().get();
        return {staging, 128, std::span{staging->bytes}.subspan(128)};
    }
    Staging UploadStagingBuffer(u64 size) {
        return DownloadStagingBuffer(size);
    }
    void FreeDeferredStagingBuffer(Staging&) {}
    void CopyBuffer(Buffer* dst, Buffer& src, std::span<const VideoCommon::BufferCopy> copies,
                    bool) {
        for (const auto& copy : copies) {
            REQUIRE(copy.src_offset + copy.size <= src.bytes.size());
            REQUIRE(copy.dst_offset + copy.size <= dst->bytes.size());
            pending.push_back([dst, &src, copy] {
                std::memcpy(dst->bytes.data() + copy.dst_offset, src.bytes.data() + copy.src_offset,
                            copy.size);
            });
            ++downloads;
        }
    }
    void CopyBuffer(Buffer& dst, Buffer& src, std::span<const VideoCommon::BufferCopy> copies,
                    bool) {
        CopyBuffer(dst, &src, copies, true, true);
    }
    void CopyBuffer(Buffer& dst, Buffer* src, std::span<const VideoCommon::BufferCopy> copies, bool,
                    bool) {
        for (const auto& copy : copies) {
            REQUIRE(copy.src_offset + copy.size <= src->bytes.size());
            REQUIRE(copy.dst_offset + copy.size <= dst.bytes.size());
            std::memcpy(dst.bytes.data() + copy.dst_offset, src->bytes.data() + copy.src_offset,
                        copy.size);
            ++uploads;
            upload_bytes += copy.size;
        }
    }
    void TickFrame(Common::SlotVector<Buffer>&) {}
    u64 GetDeviceMemoryUsage() const {
        return 0;
    }
    void Finish() {
        if (before_completion) {
            before_completion();
        }
        Complete(submitted_tick);
        for (auto& copy : pending) {
            copy();
        }
        pending.clear();
        ++finishes;
    }
    u64 SubmitForHostRead() {
        ++host_read_barriers;
        submitted.emplace_back(++submitted_tick, std::move(pending));
        pending.clear();
        return submitted_tick;
    }
    u64 QueueForHostRead() {
        ++queued_host_reads;
        submitted.emplace_back(++submitted_tick, std::move(pending));
        pending.clear();
        return submitted_tick;
    }
    bool IsFreeNow(u64 tick) const {
        return IsFree(tick);
    }
    void WaitForHostRead(u64 tick) {
        if (before_completion) {
            before_completion();
        }
        Complete(tick);
        ++host_read_waits;
    }
    /// The host GPU runs what was submitted up to `tick`.
    void Complete(u64 tick) {
        while (!submitted.empty() && submitted.front().first <= tick) {
            for (auto& copy : submitted.front().second) {
                copy();
            }
            submitted.pop_front();
        }
        completed_tick = (std::max)(completed_tick, tick);
    }
    void Wait(u64 tick) {
        if (before_completion) {
            before_completion();
        }
        waited_tick = tick;
        ++waits;
    }
    void FinishForHostRead() {
        ++host_read_barriers;
        Finish();
    }
    void PreCopyBarrier() {}
    void PostCopyBarrier() {}
    void BindUniformBuffer(Buffer&, u32, u32) {}
    std::span<u8> BindMappedUniformBuffer(size_t, u32, u32 size) {
        stream.resize(size);
        return stream;
    }

    u32 alignment{256};
    u32 allocations{}, downloads{}, uploads{}, finishes{}, waits{};
    u32 host_read_barriers{}, host_read_waits{}, queued_host_reads{};
    u64 upload_bytes{}, waited_tick{};
    u64 submitted_tick{}, completed_tick{};
    std::vector<std::unique_ptr<Buffer>> stagings;
    std::vector<u8> stream;
    std::vector<std::function<void()>> pending;
    std::deque<std::pair<u64, std::vector<std::function<void()>>>> submitted;
    std::function<void()> before_completion;
};

struct Tracker : VideoCommon::MemoryTrackerBase<Tegra::MaxwellDeviceMemoryManager> {
    using MemoryTrackerBase::MemoryTrackerBase;
    void MarkRegionAsCpuModified(DAddr address, u64 size) {
        ++cpu_marks;
        MemoryTrackerBase::MarkRegionAsCpuModified(address, size);
    }
    u32 cpu_marks{};
};

struct Policy {
    using Runtime = ::Runtime;
    using Buffer = ::Buffer;
    using Async_Buffer = Staging;
    using MemoryTracker = Tracker;
    static constexpr bool HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS = false;
    static constexpr bool HAS_FULL_INDEX_AND_PRIMITIVE_SUPPORT = false;
    static constexpr bool NEEDS_BIND_UNIFORM_INDEX = false;
    static constexpr bool NEEDS_BIND_STORAGE_INDEX = false;
    static constexpr bool USE_MEMORY_MAPS = true;
    static constexpr bool SEPARATE_IMAGE_BUFFER_BINDINGS = false;
    static constexpr bool USE_MEMORY_MAPS_FOR_UPLOADS = true;
};

using Cache = VideoCommon::BufferCache<Policy>;

/// Splits storage ranges over several device ranges as the Vulkan runtime does
/// (ResolveMultiRangeStorage).
struct MultiRangeRuntime : Runtime {
    bool PrefersSparseSources() const noexcept {
        return false;
    }
    bool BindMultiRangeStorageBuffer(u64, bool) {
        return true;
    }
};

struct MultiRangePolicy : Policy {
    using Runtime = ::MultiRangeRuntime;
};

using MultiRangeCache = VideoCommon::BufferCache<MultiRangePolicy>;

/// Streams small uniform buffers as the Vulkan runtime does (StreamUniformReusable).
struct KeepRuntime : Runtime {
    struct StreamUniformRef {
        size_t allocation;
    };
    std::span<u8> BindMappedUniformBuffer(size_t, u32, u32 size) {
        allocations.emplace_back(size);
        last = bound = StreamUniformRef{allocations.size() - 1};
        return allocations.back();
    }
    StreamUniformRef LastStreamUniformRef() const noexcept {
        return last;
    }
    void RebindStreamUniform(StreamUniformRef ref, u32 size) {
        REQUIRE(allocations.at(ref.allocation).size() == size);
        bound = ref;
    }
    u64 CurrentTick() const noexcept {
        return tick;
    }
    std::vector<std::vector<u8>> allocations;
    StreamUniformRef last{}, bound{};
    u64 tick{1};
};

struct KeepPolicy : Policy {
    using Runtime = ::KeepRuntime;
};

using KeepCache = VideoCommon::BufferCache<KeepPolicy>;

struct OwedBuffer : Buffer {
    using Buffer::Buffer;
    Buffer* Handle() {
        return this;
    }
};

/// Owed GPU-written list words (Nx2ListIndirect) as BufferCacheRuntime keeps them, each with the
/// word its slot holds on the host GPU.
struct OwedRuntime : Runtime {
    using Word = Tegra::Nx2ListIndirect::OwedWords::Word;
    using OwedReader = Tegra::Nx2ListIndirect::OwedReader;

    void Owe(DAddr address, u32 placeholder, u32 real) {
        owed.Note(address, placeholder, 1);
        reals[address] = real;
    }
    bool Nx2Owes(DAddr address, u64 size) const {
        return owed.Overlaps(address, size);
    }
    void Nx2ForgetOwed(DAddr address, u64 size) {
        std::vector<Word> taken;
        owed.Take(address, size, taken);
    }
    std::optional<std::pair<DAddr, DAddr>> Nx2OwedSpan(DAddr address, u64 size) const {
        return owed.Span(address, size);
    }
    template <typename Read>
    bool Nx2PatchOwed(DAddr address, u32 size, Buffer* dst, u64 offset, Read&& read, OwedReader) {
        bool patched = false;
        std::vector<Word> dropped;
        owed.ForEach(
            address, size,
            [&](const Word& word) {
                if (read(word.address) != word.value) {
                    return false;
                }
                const DAddr first = (std::max)(word.address, address);
                const DAddr last = (std::min)(word.address + 4, address + size);
                if (first < last) {
                    const u32 real = reals.at(word.address);
                    std::memcpy(dst->bytes.data() + offset + (first - address),
                                reinterpret_cast<const u8*>(&real) + (first - word.address),
                                last - first);
                    patched = true;
                }
                return true;
            },
            dropped);
        return patched;
    }
    template <typename Land>
    void Nx2LandOwed(DAddr address, u64 size, OwedReader, Land&& land) {
        std::vector<Word> taken;
        owed.Take(address, size, taken);
        for (const Word& word : taken) {
            REQUIRE(land(word.address, word.value, reals.at(word.address)));
        }
    }

    Tegra::Nx2ListIndirect::OwedWords owed;
    std::map<DAddr, u32> reals;
};

struct OwedPolicy : Policy {
    using Runtime = ::OwedRuntime;
    using Buffer = ::OwedBuffer;
};

using OwedCache = VideoCommon::BufferCache<OwedPolicy>;

/// Records the copies of a read download posted to GPURender as RecordListPageCopiesDirect does.
struct UnlentRuntime : Runtime {
    template <typename Batch>
    void RecordListPageCopiesDirect(const Batch& batch) {
        for (const auto& copy : batch) {
            CopyBuffer(copy.dst, *copy.src, std::span{&copy.region, 1}, true);
        }
    }
};

struct UnlentPolicy : Policy {
    using Runtime = ::UnlentRuntime;
    using Buffer = ::OwedBuffer;
};

using UnlentCache = VideoCommon::BufferCache<UnlentPolicy>;

} // namespace

namespace VideoCommon {

struct BufferCacheTestAccess {
    static Binding Bind(Cache& cache, Tegra::MemoryManager& memory, GPUVAddr descriptor,
                        bool written = false, bool native = false, bool table = false,
                        bool compute = false) {
        cache.gpu_memory = &memory;
        return cache.StorageBufferBinding(descriptor, 0, written, native, table, compute);
    }
    static Binding BindGraphics(Cache& cache, size_t stage, u32 offset, bool written = false) {
        cache.UnbindGraphicsStorageBuffers(stage);
        cache.BindGraphicsStorageBuffer(stage, 0, 0, offset, written);
        return cache.channel_state->storage_buffers[stage][0];
    }
    static bool CaptureConstants(Tegra::Engines::KeplerCompute& engine) {
        engine.launch_constants.resize(1);
        return engine.launch_constants.front().Capture(engine.launch_description,
                                                       engine.memory_manager);
    }
    static Binding BindPacked(Cache& cache, bool replay) {
        auto& engine = *cache.kepler_compute;
        engine.replay_constants = replay ? &engine.launch_constants.front() : nullptr;
        cache.BindComputeStorageBuffer(0, 0, 0, true, ~0U, {}, true);
        engine.replay_constants = nullptr;
        return cache.channel_state->compute_storage_buffers[0];
    }
    /// The binding of a native program's written pointer and the bytes marked GPU-written.
    static std::pair<Binding, u32> BindNative(Cache& cache, bool replay,
                                              const Shader::StorageWriteExtent& extent) {
        auto& engine = *cache.kepler_compute;
        engine.native_mode = true;
        engine.replay_constants = replay ? &engine.launch_constants.front() : nullptr;
        cache.BindComputeStorageBuffer(0, 0, 0, true, ~0U, extent);
        engine.replay_constants = nullptr;
        return {cache.channel_state->compute_storage_buffers[0],
                cache.channel_state->compute_storage_write_marks[0]};
    }
    template <class C>
    static BufferId Add(C& cache, DAddr address, u32 size, bool mapped = false) {
        const auto id = cache.slot_buffers.insert(cache.runtime, address, size, mapped);
        cache.Register(id);
        cache.memory_tracker.ForEachUploadRange(address, size, [](auto, auto) {});
        return id;
    }
    template <class C>
    static Buffer& Get(C& cache, BufferId id) {
        return cache.slot_buffers[id];
    }
    /// Add without the upload: guest memory not yet read into the buffer.
    static BufferId Register(Cache& cache, DAddr address, u32 size) {
        const auto id = cache.slot_buffers.insert(cache.runtime, address, size, false);
        cache.Register(id);
        return id;
    }
    static void Dirty(Cache& cache, DAddr address, u64 size) {
        cache.memory_tracker.MarkRegionAsGpuModified(address, size);
        cache.gpu_modified_ranges.Add(address, size);
        cache.uncommitted_gpu_modified_ranges.Add(address, size);
        cache.committed_gpu_modified_ranges.emplace_back().Add(address, size);
        cache.pending_download_ranges.emplace_back().Add(address, size);
    }
    static bool Pending(Cache& cache, DAddr address, u64 size) {
        if (cache.gpu_modified_ranges.Intersects(address, size) ||
            cache.uncommitted_gpu_modified_ranges.Intersects(address, size)) {
            return true;
        }
        for (const auto& ranges : cache.committed_gpu_modified_ranges) {
            if (ranges.Intersects(address, size))
                return true;
        }
        for (const auto& ranges : cache.pending_download_ranges) {
            if (ranges.Intersects(address, size))
                return true;
        }
        return false;
    }
    static void DrawWrite(Cache& cache, DAddr page) {
        std::scoped_lock lock{cache.nx2_list_mutex};
        auto& entry = cache.nx2_list_pages[page];
        entry.draw_written = true;
        ++entry.writes;
    }
    template <class C>
    static void Download(C& cache, std::span<const std::pair<DAddr, u64>> ranges) {
        cache.DownloadRangesMemory(ranges);
    }
    /// A draw or dispatch binds [address, address + size) of buffer `id`: its CPU-modified bytes
    /// are uploaded.
    static void Upload(Cache& cache, BufferId id, DAddr address, u32 size) {
        (void)cache.SynchronizeBuffer(cache.slot_buffers[id], address, size);
    }
    /// GPU addresses resolve through `memory` (ObtainBuffer).
    static void UseGpuMemory(Cache& cache, Tegra::MemoryManager& memory) {
        cache.gpu_memory = &memory;
    }
    /// A guest write the buffer cache doesn't hear of, on a page the tracker counts as written.
    static void MarkCpuModified(Cache& cache, DAddr address, u64 size) {
        cache.memory_tracker.MarkRegionAsCpuModified(address, size);
    }
    static void Uniform(Cache& cache, BufferCacheChannelInfo& channel, BufferId id, DAddr address,
                        u32 size) {
        cache.channel_state = &channel;
        cache.maxwell3d = &channel.maxwell3d;
        cache.gpu_memory = &channel.gpu_memory;
        channel.uniform_buffers[0][0] = {.device_addr = address, .size = size, .buffer_id = id};
        cache.BindHostGraphicsUniformBuffer(0, 0, 0, true);
    }
    /// Engines (DMACopy) run on `channel`.
    template <class C>
    static void UseChannel(C& cache, BufferCacheChannelInfo& channel) {
        cache.channel_state = &channel;
        cache.maxwell3d = &channel.maxwell3d;
        cache.gpu_memory = &channel.gpu_memory;
    }
    /// A dispatch binds `binding` as compute storage buffer `index`; a native one marks only
    /// `write_mark` bytes of it written.
    static void ComputeStorage(Cache& cache, BufferCacheChannelInfo& channel, u32 index,
                               Binding binding, bool written, bool native = false,
                               u32 write_mark = 0) {
        UseChannel(cache, channel);
        channel.enabled_compute_storage_buffers |= u64{1} << index;
        channel.written_compute_storage_buffers |= u64{written ? 1U : 0U} << index;
        channel.native_compute_storage_buffers |= u64{native ? 1U : 0U} << index;
        channel.compute_storage_buffers[index] = binding;
        channel.compute_storage_write_marks[index] = write_mark;
    }
    static void NextFrame(Cache& cache) {
        cache.ResetNativeUniformUploadHistory();
    }
    static u32 CpuMarks(Cache& cache) {
        return cache.memory_tracker.cpu_marks;
    }
    static size_t Deferred(Cache& cache) {
        std::scoped_lock lock{cache.deferred_page_writes_mutex};
        return cache.deferred_page_writes.size();
    }
    static void Defer(Cache& cache, DAddr address, u64 size) {
        cache.DeferPageWrite(address, size);
    }
    static void ApplyDeferred(Cache& cache) {
        cache.ApplyDeferredPageWrites();
    }
    static std::vector<std::pair<DAddr, u64>> DeferredRanges(Cache& cache) {
        std::scoped_lock lock{cache.deferred_page_writes_mutex};
        return cache.deferred_page_writes;
    }
    /// A draw that binds no uniform buffer.
    static void KeepDrawWithout(KeepCache& cache, const Nx2FastDraw::Delta* delta) {
        cache.BeginGraphicsUniforms(delta);
    }
    static void KeepDraw(KeepCache& cache, BufferCacheChannelInfo& channel,
                         const Nx2FastDraw::Delta* delta, BufferId id, DAddr address,
                         u32 size) {
        cache.channel_state = &channel;
        cache.maxwell3d = &channel.maxwell3d;
        cache.gpu_memory = &channel.gpu_memory;
        cache.BeginGraphicsUniforms(delta);
        channel.uniform_buffers[0][0] = {.device_addr = address, .size = size, .buffer_id = id};
        cache.BindHostGraphicsUniformBuffer(0, 0, 0, true);
    }
    struct KeepCounts {
        u64 kept, streamed, verified, mismatches;
    };
    static KeepCounts Counts(const KeepCache& cache) {
        const auto& keep = cache.uniform_keep;
        return {keep.kept, keep.streamed_binds, keep.verified, keep.mismatches};
    }
    static void GpuWrite(KeepCache& cache, BufferId id, DAddr address, u32 size) {
        cache.MarkWrittenBuffer(id, address, size);
    }
    template <class C>
    static void MarkWritten(C& cache, BufferId id, DAddr address, u32 size) {
        cache.MarkWrittenBuffer(id, address, size);
    }
    static size_t ReadDownloads(Cache& cache) {
        return cache.read_downloads.size();
    }
    static bool HasSpeculativeRead(Cache& cache, DAddr addr) {
        return std::ranges::any_of(cache.read_downloads, [addr](const auto& download) {
            return download.speculative_clean_ranges &&
                   download.speculative_clean_ranges->Intersects(addr, 1);
        });
    }
    static u32 MaxUnreadWrites() {
        return Cache::MaxUnreadWrites;
    }
    static u32 MaxPendingEarlyDownloads() {
        return Cache::MaxPendingEarlyDownloads;
    }
    static u64 EarlyBytesPerFrame() {
        return Cache::EarlyBytesPerFrame;
    }
    /// Every read download compared with a synchronous flush (EDEN_NX2_READ_CHECK=1).
    static void CheckEveryRead(Cache& cache) {
        cache.read_check.every = 1;
    }
    static const auto& ReadChecks(Cache& cache) {
        return cache.read_check;
    }
    static BufferCacheChannelInfo& Channel(Cache& cache, s32 bind_id) {
        return cache.channel_storage[cache.channel_map.find(bind_id)->second];
    }
    static void Delete(Cache& cache, BufferId id) {
        cache.DeleteBuffer(id);
    }
    static void UpdateIndex(Cache& cache) {
        cache.UpdateIndexBuffer();
    }
    static BufferId InlineIndexBuffer(Cache& cache) {
        return cache.inline_buffer_id;
    }
    static u64 BufferBytes(Cache& cache) {
        return cache.buffer_bytes;
    }
    static u64 CachingPageSize() {
        return Cache::CACHING_PAGESIZE;
    }
    static void UpdateUniforms(Cache& cache, size_t stage) {
        cache.UpdateUniformBuffers(stage);
    }
    /// A graphics storage binding of [gpu_addr, gpu_addr + size), split into device ranges.
    static Binding ResolveSegments(MultiRangeCache& cache, Tegra::MemoryManager& memory,
                                   GPUVAddr gpu_addr, u32 size) {
        cache.gpu_memory = &memory;
        Binding binding{.gpu_addr = gpu_addr, .size = size};
        cache.ResolveMultiRangeStorage(binding, false, cache.graphics_segments);
        return binding;
    }
};

} // namespace VideoCommon

namespace {

using Access = VideoCommon::BufferCacheTestAccess;

/// EDEN_NX2_READ_CHECK for a test, restored after it.
struct ReadCheckScope {
    explicit ReadCheckScope(u64 every)
        : previous{VideoCore::AsyncReadback::g_read_check_every.exchange(every)} {}
    ~ReadCheckScope() {
        VideoCore::AsyncReadback::g_read_check_every = previous;
    }
    u64 previous;
};

template <class R, class C>
struct BasicFixture {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    std::optional<Tegra::MemoryManager> memory;
    R runtime;
    std::unique_ptr<C> cache;
    std::unique_ptr<Kernel::KProcess> process;
    Core::Asid asid{};
    u8* bytes{};

    BasicFixture() {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(24, 12);
        bytes = physical.GetPointerFromRaw<u8>(0x10000);
        std::memset(bytes, 0, 0x40000);
        for (u64 page = 0; page < 64; ++page) {
            table.entries.GetAndFault(0x10 + page)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(bytes) - 0x10000);
        }
        process->GetMemory().SetCurrentPageTable(*process);
        asid = device.RegisterProcess(&process->GetMemory());
        device.BindInterface(&rasterizer);
        device.Map(0x10000, 0x10000, 0x40000, asid);
        ResetMemory();
        cache = std::make_unique<C>(device, runtime);
    }
    ~BasicFixture() {
        cache.reset();
        memory.reset();
        device.Unmap(0x10000, 0x40000);
        device.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }
    void ResetMemory() {
        memory.reset();
        memory.emplace(system, device, 32, 1ULL << 31, 16);
        memory->BindRasterizer(&rasterizer);
        memory->Map(0x100000, 0x10000, 0x10000, Tegra::PTEKind::PITCH, true);
    }
    void Descriptor(GPUVAddr address, u64 size) {
        std::memcpy(bytes, &address, sizeof(address));
        std::memcpy(bytes + 8, &size, sizeof(size));
    }
    VideoCommon::Binding Bind(bool written = false, bool native = false, bool table = false,
                              bool compute = false) {
        return Access::Bind(*cache, *memory, 0x100000, written, native, table, compute);
    }
};

using Fixture = BasicFixture<Runtime, Cache>;

struct PayloadRuntime {
    using RuntimeType = PayloadRuntime;
    static constexpr DAddr Base = 0x10000;
    std::array<u64, 2> host{};
    VideoCommon::GuestStreamer<PayloadRuntime> streamer{0, *this};

    VideoCommon::StreamerInterface* GetStreamerInterface(VideoCommon::QueryType type) {
        return type == VideoCommon::QueryType::Payload ? &streamer : nullptr;
    }
    void Barriers(bool) {}
    void Bind3DEngine(Tegra::Engines::Maxwell3D*) {}
    template <typename T>
    void SyncValues(std::span<T> values) {
        for (const auto& value : values) {
            host.at((value.address - Base) / sizeof(u64)) = value.value;
        }
    }
};

void SetEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

struct EnvGate {
    explicit EnvGate(const char* name_) : name{name_} {
        if (name != nullptr) {
            SetEnv(name, "1");
        }
    }
    ~EnvGate() {
        if (name != nullptr) {
            SetEnv(name, nullptr);
        }
    }
    const char* name;
};

/// A buffer cache built with the switch `gate` set (none if null), drawing with one 0x100-byte
/// uniform buffer at stage 0 slot 0, device 0x10800 (GPU 0x100800).
struct KeepFixture : EnvGate, BasicFixture<KeepRuntime, KeepCache> {
    static constexpr DAddr Ubo = 0x10800;
    static constexpr GPUVAddr UboGpu = 0x100800;
    static constexpr u32 UboSize = 0x100;

    explicit KeepFixture(const char* gate) : EnvGate{gate} {
        state.memory_manager = &*memory;
        state.payload.emplace(system, *memory, state);
        channel.emplace(state);
        sizes[0][0] = UboSize;
        channel->uniform_buffer_sizes = &sizes;
        id = Access::Add(*cache, 0x10000, 0x10000);
    }
    u8* UboBytes() {
        return bytes + (Ubo - 0x10000);
    }
    /// Draws and checks that the bound uniform data is what guest memory holds.
    void Draw(const VideoCommon::Nx2FastDraw::Delta* delta) {
        Access::KeepDraw(*cache, *channel, delta, id, Ubo, UboSize);
        const auto& data = runtime.allocations.at(runtime.bound.allocation);
        REQUIRE(data.size() == UboSize);
        REQUIRE(std::memcmp(data.data(), UboBytes(), UboSize) == 0);
    }
    Access::KeepCounts Counts() const {
        return Access::Counts(*cache);
    }

    Tegra::Control::ChannelState state{0};
    std::optional<VideoCommon::BufferCacheChannelInfo> channel;
    VideoCommon::UniformBufferSizes sizes{};
    VideoCommon::BufferId id;
};

/// Inline constant data over device [begin, end), through GPU address begin + UboGpu - Ubo.
VideoCommon::Nx2FastDraw::Delta Written(DAddr begin, DAddr end) {
    VideoCommon::Nx2FastDraw::Delta delta{};
    delta.write_begin[0] = begin + (KeepFixture::UboGpu - KeepFixture::Ubo);
    delta.write_end[0] = end + (KeepFixture::UboGpu - KeepFixture::Ubo);
    delta.num_writes = 1;
    delta.device_begin[0] = begin;
    delta.device_end[0] = end;
    delta.num_device_writes = 1;
    return delta;
}

/// Hands FinishRead to a buffer cache, as RasterizerVulkan does.
template <typename C>
class ReadRasterizer final : public VideoCore::RasterizerInterface {
public:
    explicit ReadRasterizer(C& cache_) : cache{cache_} {}

    std::function<void(DAddr, u64)> on_shader_invalidation;

    void FinishRead(DAddr addr, u64 size) override {
        cache.FinishReadDownloads(addr, size);
    }
    void Draw(bool, u32) override {}
    void DrawTexture() override {}
    void Clear(u32) override {}
    void DispatchCompute() override {}
    void ResetCounter(VideoCommon::QueryType) override {}
    void Query(GPUVAddr, VideoCommon::QueryType, VideoCommon::QueryPropertiesFlags, u32,
               u32) override {}
    void BindGraphicsUniformBuffer(size_t, u32, GPUVAddr, u32) override {}
    void DisableGraphicsUniformBuffer(size_t, u32) override {}
    void SignalFence(std::function<void()>&&) override {}
    void SyncOperation(std::function<void()>&&) override {}
    void SignalSyncPoint(u32) override {}
    void SignalReference() override {}
    void ReleaseFences(bool) override {}
    void FlushAll() override {}
    void FlushRegion(DAddr, u64, VideoCommon::CacheType) override {}
    bool MustFlushRegion(DAddr, u64, VideoCommon::CacheType) override {
        return false;
    }
    VideoCore::RasterizerDownloadArea GetFlushArea(DAddr addr, u64 size) override {
        return {addr, addr + size, true};
    }
    void InvalidateRegion(DAddr addr, u64 size, VideoCommon::CacheType which) override {
        if (on_shader_invalidation && which == VideoCommon::CacheType::ShaderCache) {
            on_shader_invalidation(addr, size);
        }
    }
    void OnCacheInvalidation(DAddr, u64) override {}
    bool OnCPUWrite(DAddr, u64) override {
        return false;
    }
    void InvalidateGPUCache() override {}
    void UnmapMemory(DAddr, u64) override {}
    void ModifyGPUMemory(size_t, GPUVAddr, u64) override {}
    void FlushAndInvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void WaitForIdle() override {}
    void FragmentBarrier() override {}
    void TiledCacheBarrier() override {}
    void FlushCommands() override {}
    void TickFrame() override {}
    Tegra::Engines::AccelerateDMAInterface& AccessAccelerateDMA() override {
        std::terminate();
    }
    void AccelerateInlineToMemory(GPUVAddr, size_t, std::span<const u8>) override {}

private:
    C& cache;
};

} // namespace

TEST_CASE("Storage ranges with a gap are not remembered as one segment", "[buffer_ports]") {
    BasicFixture<MultiRangeRuntime, MultiRangeCache> f;
    constexpr GPUVAddr base = 0x200000;
    // Two pages on nonadjacent device pages, then an unmapped one.
    f.memory->Map(base, 0x20000, 0x1000, Tegra::PTEKind::PITCH, false);
    f.memory->Map(base + 0x1000, 0x40000, 0x1000, Tegra::PTEKind::PITCH, false);
    REQUIRE(Access::ResolveSegments(*f.cache, *f.memory, base, 0x3000).segment_count == 0);
    // The shorter range at the same address is split in two.
    for (int i = 0; i < 2; ++i) {
        const auto binding = Access::ResolveSegments(*f.cache, *f.memory, base, 0x2000);
        REQUIRE(binding.segment_count == 2);
    }
    // One segment: its prefixes need no splitting either.
    REQUIRE(Access::ResolveSegments(*f.cache, *f.memory, base, 0x1000).segment_count == 0);
    REQUIRE(Access::ResolveSegments(*f.cache, *f.memory, base, 0x800).segment_count == 0);
}

TEST_CASE("Storage binding cache tracks map changes and descriptor dependencies",
          "[buffer_ports]") {
    Fixture f;
    constexpr GPUVAddr base = 0x200000;
    f.memory->Map(base, 0x20000, 0x10000, Tegra::PTEKind::PITCH, true);
    f.Descriptor(base + 0x123, 0x456);
    for (int i = 0; i < 3; ++i) {
        const auto binding = f.Bind(true);
        REQUIRE(binding.device_addr == 0x20100);
        REQUIRE(binding.gpu_addr == base + 0x100);
        REQUIRE(binding.size == 0x479);
        REQUIRE(binding.buffer_id == VideoCommon::BufferId{});
        REQUIRE(binding.segment_count == 0);
    }
    REQUIRE(f.Bind().size == 0xf00);
    f.Descriptor(base + 0x123, 0x1456);
    REQUIRE(f.Bind(true).size == 0x1479);
    f.runtime.alignment = 4096;
    REQUIRE(f.Bind(true).device_addr == 0x20000);
    REQUIRE(f.Bind(true).size == 0x1579);
    REQUIRE(f.Bind(true, true).size == 0x10000);
    f.memory->Map(base, 0x30000, 0x10000, Tegra::PTEKind::PITCH, true);
    REQUIRE(f.Bind(true).device_addr == 0x30000);
    f.memory->MapSparse(base, 0x10000, true);
    REQUIRE(f.Bind().size == 0);
    f.memory->Unmap(base, 0x10000);
    REQUIRE(f.Bind().size == 0);
    f.memory->Map(base, 0x20000, 0x2000, Tegra::PTEKind::PITCH, false);
    REQUIRE(f.Bind(true, true).size == 0x2000);
    f.memory->Map(base + 0x1000, 0x40000, 0x1000, Tegra::PTEKind::PITCH, false);
    REQUIRE(f.Bind(true, true).size == 0x1000);
    const auto old_owner = f.memory->GetID();
    f.ResetMemory();
    f.memory->Map(base, 0x40000, 0x10000, Tegra::PTEKind::PITCH, true);
    REQUIRE(f.memory->GetID() != old_owner);
    REQUIRE(f.Bind(true).device_addr == 0x40000);
    f.Descriptor(0, 0x123);
    REQUIRE(f.Bind().size == 0);
}

TEST_CASE("Storage binding cache preserves native and table size policies", "[buffer_ports]") {
    Fixture f;
    constexpr GPUVAddr base = 0x4000000;
    f.memory->Map(base, 0x10000000, 80 << 20, Tegra::PTEKind::PITCH, true);
    f.Descriptor(base, 256);
    REQUIRE(f.Bind().size == 4096);
    REQUIRE(f.Bind(false, true).size == 8 << 20);
    REQUIRE(f.Bind(false, true, false, true).size == 8 << 20);
    REQUIRE(f.Bind(true, true, false, true).size == 8 << 20);
    REQUIRE(f.Bind(false, false, true).size == 80 << 20);
    f.Descriptor(base, 40 << 20);
    // A written compute binding takes the size word too: Kirby Air Riders writes a 64 MiB page
    // pool through one (#1693), and writes past an 8 MiB range are dropped.
    REQUIRE(f.Bind(false, true, false, true).size == 40 << 20);
    REQUIRE(f.Bind(true, true, false, true).size == 40 << 20);
    REQUIRE(f.Bind(false, true).size == 8 << 20);
    f.Descriptor(base, 100 << 20);
    REQUIRE(f.Bind(false, true, false, true).size == 8 << 20);
    f.Descriptor(base, 256);
    REQUIRE(f.Bind(true, false, true).size == 256);
    f.Descriptor(base, (1ULL << 32) | 256);
    REQUIRE(f.Bind().size == 8 << 20);
    REQUIRE(f.Bind(false, false, true).size == 80 << 20);
    f.Descriptor(base + (79 << 20), 0);
    REQUIRE(f.Bind(false, false, true).size == 1 << 20);
}

TEST_CASE("Storage binding cache does not reuse a destroyed address space", "[buffer_ports]") {
    Fixture f;
    f.memory->Map(0x200000, 0x20000, 0x10000, Tegra::PTEKind::PITCH, true);
    f.Descriptor(0x200000, 0x1000);
    REQUIRE(f.Bind(true).device_addr == 0x20000);
    const auto serial = f.memory->MapSerial();
    const auto owner = f.memory->GetID();
    const auto* address = &*f.memory;
    f.ResetMemory();
    f.memory->Map(0x200000, 0x30000, 0x10000, Tegra::PTEKind::PITCH, true);
    REQUIRE(&*f.memory == address);
    REQUIRE(f.memory->MapSerial() == serial);
    REQUIRE(f.memory->GetID() != owner);
    REQUIRE(f.Bind(true).device_addr == 0x30000);
}

TEST_CASE("Inline writes supersede pending payload timestamps before or after handoff",
          "[buffer_ports][query_cache]") {
    Fixture f;
    const bool previous = Settings::CurrentProgramIsSwitch2();
    SCOPE_EXIT { Settings::SetCurrentProgramIsSwitch2(previous); };
    Settings::SetCurrentProgramIsSwitch2(true);
    constexpr DAddr base = PayloadRuntime::Base;
    constexpr u64 timestamp = 0x12345678;
    constexpr u64 replacement = 0xfeedfacecafebabeULL;
    for (const bool posted : {false, true}) {
        for (const bool sync_on_back : {false, true}) {
            CAPTURE(posted, sync_on_back);
            PayloadRuntime runtime;
            VideoCommon::QueryCacheBase<PayloadRuntime> queries{f.gpu, f.rasterizer, f.device,
                                                               runtime};
            const auto handoff = [&] {
                if (sync_on_back) {
                    runtime.host[0] = 42;
                } else {
                    queries.AddPayloadSync(base, 42, 8);
                }
            };
            queries.WriteImmediate(0x100000, base, 42, true, false, timestamp);
            handoff();
            queries.NotifyWFI();
            REQUIRE(runtime.host[1] == timestamp);

            queries.WriteImmediate(0x100000, base, 42, true, false, timestamp);
            if (!posted) {
                handoff();
            }
            runtime.host[1] = replacement;
            queries.InvalidateRegion(base + 8, sizeof(replacement));
            if (posted) {
                handoff();
            }
            queries.NotifyWFI();
            CHECK(runtime.host[0] == 42);
            CHECK(runtime.host[1] == replacement);
            CHECK_FALSE(queries.HasPendingSync());
        }
    }
}

TEST_CASE("Deferred compute binds the packed descriptor captured before cbuf reuse",
          "[buffer_ports]") {
    Fixture f;
    Tegra::Control::ChannelState state{0};
    state.memory_manager = &*f.memory;
    state.payload.emplace(f.system, *f.memory, state);
    f.cache->CreateChannel(state);
    f.cache->BindToChannel(state.bind_id);
    auto& engine = state.payload->kepler_compute;
    auto& launch = engine.launch_description;
    launch.const_buffer_enable_mask.Assign(1);
    launch.const_buffer_config[0].address_low = 0x100000;
    launch.const_buffer_config[0].size.Assign(16);
    f.Descriptor((0x102000ULL >> 4) | (0x10ULL << 45), 0);
    REQUIRE(Access::CaptureConstants(engine));
    f.Descriptor((0x104000ULL >> 4) | (0x20ULL << 45), 0);

    const auto replay = Access::BindPacked(*f.cache, true);
    CHECK(replay.device_addr == 0x12000);
    CHECK(replay.size == 0x100);
    const auto live = Access::BindPacked(*f.cache, false);
    CHECK(live.device_addr == 0x14000);
    CHECK(live.size == 0x200);
}

TEST_CASE("Deferred compute marks writes from the pointer captured before cbuf reuse",
          "[buffer_ports]") {
    Fixture f;
    f.runtime.alignment = 0x100;
    Tegra::Control::ChannelState state{0};
    state.memory_manager = &*f.memory;
    state.payload.emplace(f.system, *f.memory, state);
    f.cache->CreateChannel(state);
    f.cache->BindToChannel(state.bind_id);
    auto& engine = state.payload->kepler_compute;
    auto& launch = engine.launch_description;
    launch.block_dim_x.Assign(1);
    launch.block_dim_y.Assign(1);
    launch.block_dim_z.Assign(1);
    launch.grid_dim_x.Assign(1);
    launch.grid_dim_y.Assign(1);
    launch.grid_dim_z.Assign(1);
    launch.const_buffer_enable_mask.Assign(1);
    launch.const_buffer_config[0].address_low = 0x100000;
    launch.const_buffer_config[0].size.Assign(16);
    const Shader::StorageWriteExtent extent{.bounded = true, .const_end = 0x20};
    f.Descriptor(0x102008, 0);
    REQUIRE(Access::CaptureConstants(engine));
    f.Descriptor(0x101010, 0);

    const auto [replay, replay_mark] = Access::BindNative(*f.cache, true, extent);
    CHECK(replay.device_addr == 0x12000);
    CHECK(replay_mark == 0x28);
    const auto [live, live_mark] = Access::BindNative(*f.cache, false, extent);
    CHECK(live.device_addr == 0x11000);
    CHECK(live_mark == 0x30);
}

TEST_CASE("Native NVN descriptor slots extend read-only bindings to their declared size",
          "[buffer_ports]") {
    Fixture f;
    constexpr size_t vertex = 0;
    constexpr size_t fragment = VideoCommon::NUM_STAGES - 1;
    constexpr GPUVAddr base = 0x4000000;
    constexpr DAddr device_base = 0x10000000;
    constexpr u64 size = 56 << 20;
    constexpr u64 mapped_size = 64 << 20;
    constexpr u64 bare_size = 8 << 20;
    constexpr u64 gap_offset = 16 << 20;
    f.memory->Map(base, device_base, mapped_size, Tegra::PTEKind::PITCH, true);

    const auto write_descriptor = [&](u32 offset, u64 declared_size) {
        std::memcpy(f.bytes + offset, &base, sizeof(base));
        std::memcpy(f.bytes + offset + sizeof(base), &declared_size, sizeof(declared_size));
    };
    for (const u32 offset : {0x110U, 0x500U, 0x540U, 0x568U, 0x600U, 0x610U}) {
        write_descriptor(offset, size);
    }

    Tegra::Control::ChannelState state{0};
    state.memory_manager = &*f.memory;
    state.payload.emplace(f.system, *f.memory, state);
    auto& engine = state.payload->maxwell_3d;
    engine.SetNativeTuringMacroMode(true);
    for (const size_t stage : {vertex, fragment}) {
        engine.state.shader_stages[stage].const_buffers[0] = {
            .address = 0x100000, .size = 0x10000, .enabled = true};
    }
    f.cache->CreateChannel(state);
    f.cache->BindToChannel(state.bind_id);

    const auto coefficients = Access::BindGraphics(*f.cache, fragment, 0x540);
    REQUIRE(coefficients.device_addr == device_base);
    REQUIRE(coefficients.size == size);
    REQUIRE(Access::BindGraphics(*f.cache, fragment, 0x600).size == size);
    REQUIRE(Access::BindGraphics(*f.cache, vertex, 0x110).size == size);
    REQUIRE(Access::BindGraphics(*f.cache, fragment, 0x500).size == bare_size);
    REQUIRE(Access::BindGraphics(*f.cache, fragment, 0x568).size == bare_size);
    REQUIRE(Access::BindGraphics(*f.cache, fragment, 0x610).size == bare_size);
    REQUIRE(Access::BindGraphics(*f.cache, vertex, 0x540).size == bare_size);
    REQUIRE(Access::BindGraphics(*f.cache, fragment, 0x540, true).size == bare_size);

    auto& bank = engine.state.shader_stages[fragment].const_buffers[0];
    bank.size = 0x548;
    REQUIRE(Access::BindGraphics(*f.cache, fragment, 0x540).size == bare_size);
    bank.size = 0x10000;

    write_descriptor(0x540, 1 << 20);
    REQUIRE(Access::BindGraphics(*f.cache, fragment, 0x540).size == bare_size);
    write_descriptor(0x540, mapped_size + 0x1000);
    REQUIRE(Access::BindGraphics(*f.cache, fragment, 0x540).size == bare_size);
    write_descriptor(0x540, (1ULL << 32) | size);
    REQUIRE(Access::BindGraphics(*f.cache, fragment, 0x540).size == bare_size);

    write_descriptor(0x540, size);
    f.memory->Map(base + gap_offset, 0x20000000, 0x10000, Tegra::PTEKind::PITCH, true);
    REQUIRE(f.memory->GetMemoryLayoutSize(base) == mapped_size);
    REQUIRE(Access::BindGraphics(*f.cache, fragment, 0x540).size == gap_offset);
}

TEST_CASE("Batch downloads clamp buffers, deduplicate pages and finish before publication",
          "[buffer_ports]") {
    Fixture f;
    const auto first = Access::Add(*f.cache, 0x20000, 0x10000);
    const auto second = Access::Add(*f.cache, 0x30000, 0x10000);
    std::ranges::fill(Access::Get(*f.cache, first).bytes, 0x12);
    std::ranges::fill(Access::Get(*f.cache, second).bytes, 0x34);
    Access::Dirty(*f.cache, 0x2f000, 0x2000);
    Access::Dirty(*f.cache, 0x32000, 0x1000);
    f.runtime.before_completion = [&] {
        REQUIRE(f.bytes[0x1f000] == 0);
        REQUIRE(f.bytes[0x20000] == 0);
    };
    const std::array<std::pair<DAddr, u64>, 3> ranges{{
        {0x2f008, 0x1000},
        {0x2f000, 0x2000},
        {0x20000, 0},
    }};
    Access::Download(*f.cache, ranges);
    REQUIRE(f.runtime.finishes == 1);
    REQUIRE(f.runtime.allocations == 1);
    REQUIRE(f.runtime.downloads == 2);
    REQUIRE(f.bytes[0x1f000] == 0x12);
    REQUIRE(f.bytes[0x1ffff] == 0x12);
    REQUIRE(f.bytes[0x20000] == 0x34);
    REQUIRE(f.bytes[0x20fff] == 0x34);
    REQUIRE(f.bytes[0x22000] == 0);
    REQUIRE_FALSE(Access::Pending(*f.cache, 0x2f000, 0x2000));
    REQUIRE(Access::Pending(*f.cache, 0x32000, 0x1000));
    Access::Download(*f.cache, ranges);
    REQUIRE(f.runtime.finishes == 1);
}

TEST_CASE("Mapped and mixed batches make device writes host visible in one completion",
          "[buffer_ports]") {
    Fixture f;
    const auto first = Access::Add(*f.cache, 0x20000, 0x10000, true);
    const auto second = Access::Add(*f.cache, 0x30000, 0x10000, true);
    const auto clean = Access::Add(*f.cache, 0x40000, 0x10000, true);
    auto& a = Access::Get(*f.cache, first);
    auto& b = Access::Get(*f.cache, second);
    a.tick = 8;
    b.tick = 19;
    Access::Get(*f.cache, clean).tick = 99;
    const std::array<std::pair<DAddr, u64>, 3> ranges{{
        {0x20000, 0x1000},
        {0x30000, 0x1000},
        {0x40000, 0x1000},
    }};
    Access::Dirty(*f.cache, 0x20000, 0x1000);
    Access::Dirty(*f.cache, 0x30000, 0x1000);
    f.runtime.before_completion = [&] {
        REQUIRE(f.runtime.host_read_barriers == 1);
        REQUIRE(f.bytes[0x10000] == 0);
        REQUIRE(f.bytes[0x20000] == 0);
        std::ranges::fill(a.bytes, 0x56);
        std::ranges::fill(b.bytes, 0x78);
    };
    Access::Download(*f.cache, ranges);
    REQUIRE(f.runtime.waits == 0);
    REQUIRE(f.runtime.host_read_barriers == 1);
    REQUIRE(f.runtime.finishes == 1);
    REQUIRE(f.runtime.allocations == 0);
    REQUIRE(f.bytes[0x10000] == 0x56);
    REQUIRE(f.bytes[0x20000] == 0x78);
    b.host_mapped = false;
    Access::Dirty(*f.cache, 0x20000, 0x1000);
    Access::Dirty(*f.cache, 0x30000, 0x1000);
    f.runtime.before_completion = [&] {
        REQUIRE(f.runtime.host_read_barriers == 2);
        REQUIRE(f.bytes[0x10000] == 0x56);
        REQUIRE(f.bytes[0x20000] == 0x78);
        std::ranges::fill(a.bytes, 0x9a);
        std::ranges::fill(b.bytes, 0xbc);
    };
    Access::Download(*f.cache, ranges);
    REQUIRE(f.runtime.waits == 0);
    REQUIRE(f.runtime.finishes == 2);
    REQUIRE(f.runtime.downloads == 1);
    REQUIRE(f.bytes[0x10000] == 0x9a);
    REQUIRE(f.bytes[0x20000] == 0xbc);
    Access::Download(*f.cache, ranges);
    REQUIRE(f.runtime.host_read_barriers == 2);
    REQUIRE(f.runtime.finishes == 2);
}

TEST_CASE("Single mapped download completes host visibility before guest publication",
          "[buffer_ports]") {
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000, true);
    auto& buffer = Access::Get(*f.cache, id);
    buffer.tick = 7;
    Access::Dirty(*f.cache, 0x20000, 0x1000);
    f.runtime.before_completion = [&] {
        REQUIRE(f.runtime.host_read_barriers == 1);
        REQUIRE(f.bytes[0x10000] == 0);
        std::ranges::fill(buffer.bytes, 0xcd);
    };
    f.cache->DownloadMemory(0x20000, 0x1000);
    REQUIRE(f.runtime.finishes == 1);
    REQUIRE(f.runtime.waits == 0);
    REQUIRE(f.runtime.allocations == 0);
    REQUIRE(f.bytes[0x10000] == 0xcd);
    f.cache->DownloadMemory(0x20000, 0x1000);
    REQUIRE(f.runtime.finishes == 1);
}

TEST_CASE("Command page batch publishes only completed matching write generations",
          "[buffer_ports]") {
    Fixture f;
    const bool mapped = GENERATE(false, true);
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000, mapped);
    std::ranges::fill(Access::Get(*f.cache, id).bytes, 0x42);
    Access::Dirty(*f.cache, 0x20000, 0x3000);
    Access::DrawWrite(*f.cache, 0x20000);
    Access::DrawWrite(*f.cache, 0x21000);
    Access::DrawWrite(*f.cache, 0x22000);
    std::array<u8, 4> out{};
    using Read = Cache::Nx2ListRead;
    f.runtime.before_completion = [&] {
        REQUIRE(f.runtime.host_read_barriers == 1);
        REQUIRE(f.bytes[0x10000] == 0);
        REQUIRE(f.cache->Nx2ReadListCopy(0x20000, out, true) == Read::Unknown);
        Access::DrawWrite(*f.cache, 0x22000);
    };
    const std::array<DAddr, 1> requested{0x20000};
    f.cache->Nx2FlushListPages(requested);
    REQUIRE(f.runtime.finishes == 1);
    REQUIRE(f.runtime.downloads == (mapped ? 0U : 3U));
    REQUIRE(f.cache->Nx2ReadListCopy(0x20000, out, true) == Read::Synced);
    REQUIRE(f.cache->Nx2ReadListCopy(0x21000, out, true) == Read::Synced);
    REQUIRE(f.cache->Nx2ReadListCopy(0x22000, out, true) == Read::Unknown);
    REQUIRE(f.bytes[0x12000] == 0x42);
    REQUIRE(f.cache->Nx2ReadListCopy(0x21000, out, false) == Read::NeedsSync);
    Access::DrawWrite(*f.cache, 0x21000);
    REQUIRE(f.cache->Nx2ReadListCopy(0x21000, out, true) == Read::Unknown);
}

TEST_CASE("Command page readers remain ordered during batch completion", "[buffer_ports]") {
    struct {
        Core::DeviceMemory physical;
        Tegra::MaxwellDeviceMemoryManager device{physical};
        Runtime runtime;
        std::unique_ptr<Cache> cache = std::make_unique<Cache>(device, runtime);
    } f;
    Access::Add(*f.cache, 0x20000, 0x10000);
    Access::Dirty(*f.cache, 0x20000, 0x1000);
    Access::DrawWrite(*f.cache, 0x20000);
    std::barrier rendezvous{2};
    Cache::Nx2ListRead before{}, after{};
    std::jthread reader{[&] {
        std::array<u8, 4> out{};
        rendezvous.arrive_and_wait();
        before = f.cache->Nx2ReadListCopy(0x20000, out, true);
        rendezvous.arrive_and_wait();
        rendezvous.arrive_and_wait();
        after = f.cache->Nx2ReadListCopy(0x20000, out, true);
    }};
    f.runtime.before_completion = [&] {
        rendezvous.arrive_and_wait();
        rendezvous.arrive_and_wait();
    };
    const std::array<DAddr, 1> requested{0x20000};
    f.cache->Nx2FlushListPages(requested);
    rendezvous.arrive_and_wait();
    reader.join();
    REQUIRE(before == Cache::Nx2ListRead::Unknown);
    REQUIRE(after == Cache::Nx2ListRead::Synced);
    REQUIRE(f.runtime.finishes == 1);
    REQUIRE(f.runtime.downloads == 1);
}

TEST_CASE("Native uniform banks upload directly without overwriting GPU-owned bytes",
          "[buffer_ports]") {
    Fixture f;
    f.memory->EnableNativeTiling();
    Tegra::Control::ChannelState state{0};
    state.memory_manager = &*f.memory;
    state.payload.emplace(f.system, *f.memory, state);
    VideoCommon::BufferCacheChannelInfo channel{state};
    VideoCommon::UniformBufferSizes sizes{};
    sizes[0][0] = 0x10000;
    channel.uniform_buffer_sizes = &sizes;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    std::memset(f.bytes + 0x10000, 0x5a, 0x10000);
    Access::Uniform(*f.cache, channel, id, 0x20000, 0x10000);
    REQUIRE(f.runtime.upload_bytes == 0x10000);
    REQUIRE(Access::CpuMarks(*f.cache) == 0);
    REQUIRE(Access::Get(*f.cache, id).bytes[0xffff] == 0x5a);
    Access::Uniform(*f.cache, channel, id, 0x20000, 0x10000);
    REQUIRE(f.runtime.uploads == 1);
    Access::NextFrame(*f.cache);
    Access::Dirty(*f.cache, 0x21000, 0x1000);
    std::memset(f.bytes + 0x10000, 0xa5, 0x10000);
    Access::Uniform(*f.cache, channel, id, 0x20000, 0x10000);
    REQUIRE(f.runtime.uploads == 1);
    REQUIRE(Access::Get(*f.cache, id).bytes[0x1000] == 0x5a);
}

TEST_CASE("Native uniform uploads stop at holes and keep unaligned bank boundaries",
          "[buffer_ports]") {
    Fixture f;
    f.memory->EnableNativeTiling();
    Tegra::Control::ChannelState state{0};
    state.memory_manager = &*f.memory;
    state.payload.emplace(f.system, *f.memory, state);
    VideoCommon::BufferCacheChannelInfo channel{state};
    VideoCommon::UniformBufferSizes sizes{};
    sizes[0][0] = 0x10000;
    channel.uniform_buffer_sizes = &sizes;
    const auto id = Access::Add(*f.cache, 0x20000, 0x20000);
    std::memset(f.bytes + 0x10000, 0x6b, 0x20000);
    f.device.Unmap(0x22000, 0x1000);
    Access::Uniform(*f.cache, channel, id, 0x20123, 0x10000);
    REQUIRE(f.runtime.upload_bytes == 0x1edd);
    const auto& data = Access::Get(*f.cache, id).bytes;
    REQUIRE(data[0x122] == 0);
    REQUIRE(data[0x123] == 0x6b);
    REQUIRE(data[0x1fff] == 0x6b);
    REQUIRE(data[0x2000] == 0);
    REQUIRE(data[0x3000] == 0);
    REQUIRE(Access::CpuMarks(*f.cache) == 0);
    f.device.Map(0x22000, 0x22000, 0x1000, f.asid);
    Access::NextFrame(*f.cache);
    Access::Uniform(*f.cache, channel, id, 0x20123, 0x10000);
    REQUIRE(f.runtime.upload_bytes == 0x1edd + 0x10edd);
    REQUIRE(data[0x10122] == 0x6b);
    REQUIRE(data[0x10fff] == 0x6b);
    REQUIRE(data[0x11000] == 0);
}

TEST_CASE("Downloads keep CPU writes collected and not yet applied", "[buffer_ports]") {
    Fixture f;
    const auto staged = Access::Add(*f.cache, 0x20000, 0x10000);
    const auto mapped = Access::Add(*f.cache, 0x30000, 0x10000, true);
    std::ranges::fill(Access::Get(*f.cache, staged).bytes, 0x12);
    std::ranges::fill(Access::Get(*f.cache, mapped).bytes, 0x34);
    f.cache->SetPendingCpuWrites([](const std::function<void(DAddr, size_t)>& callback) {
        callback(0x20100, 0x10);
        callback(0x30ff8, 0x10);
    });
    std::memset(f.bytes + 0x10100, 0xee, 0x10);
    std::memset(f.bytes + 0x20ff8, 0xee, 0x10);
    Access::Dirty(*f.cache, 0x20000, 0x2000);
    Access::Dirty(*f.cache, 0x30000, 0x2000);
    const std::array<std::pair<DAddr, u64>, 1> ranges{{{0x20000, 0x2000}}};
    Access::Download(*f.cache, ranges);
    REQUIRE(f.bytes[0x100ff] == 0x12);
    REQUIRE(std::all_of(f.bytes + 0x10100, f.bytes + 0x10110, [](u8 b) { return b == 0xee; }));
    REQUIRE(f.bytes[0x10110] == 0x12);
    REQUIRE(f.bytes[0x11fff] == 0x12);
    f.cache->DownloadMemory(0x30000, 0x2000);
    REQUIRE(f.bytes[0x20ff7] == 0x34);
    REQUIRE(std::all_of(f.bytes + 0x20ff8, f.bytes + 0x21008, [](u8 b) { return b == 0xee; }));
    REQUIRE(f.bytes[0x21008] == 0x34);
}

namespace {

/// Runs work on a thread marked as the GPU thread (the scheduler's owner), one call at a time.
class OwnerThread {
public:
    OwnerThread() : thread{[this](std::stop_token stop) { Run(stop); }} {
        std::unique_lock lock{mutex};
        ready.wait(lock, [&] { return marked; });
    }
    ~OwnerThread() {
        {
            std::scoped_lock lock{mutex};
            thread.request_stop();
        }
        wake.notify_all();
        thread.join();
    }
    /// Runs `work` on the owner and rethrows what it threw (a failed REQUIRE included).
    void Do(std::function<void()> work) {
        std::unique_lock lock{mutex};
        job = std::move(work);
        wake.notify_all();
        ready.wait(lock, [&] { return !job; });
        if (auto thrown = std::exchange(error, nullptr)) {
            std::rethrow_exception(thrown);
        }
    }

private:
    void Run(std::stop_token stop) {
        VideoCommon::GpuSplit::MarkGpuThread();
        SCOPE_EXIT {
            VideoCommon::GpuSplit::UnmarkGpuThread();
        };
        {
            std::scoped_lock lock{mutex};
            marked = true;
        }
        ready.notify_all();
        std::unique_lock lock{mutex};
        while (!stop.stop_requested()) {
            wake.wait(lock, [&] { return job || stop.stop_requested(); });
            if (job) {
                try {
                    job();
                } catch (...) {
                    error = std::current_exception();
                }
                job = nullptr;
                ready.notify_all();
            }
        }
    }

    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable ready;
    std::function<void()> job;
    std::exception_ptr error;
    bool marked{};
    std::jthread thread;
};

struct DeferredWriteFixture : Fixture {
    DeferredWriteFixture() {
        id = Access::Add(*cache, 0x20000, 0x10000);
        std::ranges::fill(Access::Get(*cache, id).bytes, 0x12);
        Access::Dirty(*cache, 0x20000, 0x1000);
        // The guest CPU writes 16 bytes in the middle of the GPU-written page.
        std::memset(bytes + 0x10100, 0xee, 0x10);
    }
    bool GuestHasGpuBytes() const {
        return bytes[0x10000] == 0x12 && bytes[0x100ff] == 0x12 && bytes[0x10110] == 0x12 &&
               bytes[0x10fff] == 0x12;
    }
    bool GuestKeepsCpuBytes() const {
        return std::all_of(bytes + 0x10100, bytes + 0x10110, [](u8 b) { return b == 0xee; });
    }
    VideoCommon::BufferId id;
};

} // namespace

TEST_CASE("Without a GPU thread a partial page write keeps the old behaviour",
          "[buffer_ports][deferred_page_writes]") {
    DeferredWriteFixture f;
    REQUIRE_FALSE(VideoCommon::GpuSplit::HasGpuThread());
    const u32 marks = Access::CpuMarks(*f.cache);
    f.cache->WriteMemory(0x20100, 0x10);
    CHECK(Access::Deferred(*f.cache) == 0);
    CHECK(Access::CpuMarks(*f.cache) == marks + 1);
    CHECK(f.runtime.downloads == 0);
}

TEST_CASE("A non-owner partial page write waits for the owner, which keeps the GPU bytes",
          "[buffer_ports][deferred_page_writes]") {
    DeferredWriteFixture f;
    OwnerThread owner;
    REQUIRE(VideoCommon::GpuSplit::HasGpuThread());
    REQUIRE_FALSE(VideoCommon::GpuSplit::OwnsScheduler());
    const u32 marks = Access::CpuMarks(*f.cache);

    f.cache->WriteMemory(0x20100, 0x10);
    CHECK(Access::Deferred(*f.cache) == 1);
    CHECK(Access::CpuMarks(*f.cache) == marks);
    CHECK(f.runtime.downloads == 0);
    // The CPU's bytes leave the GPU-written set at once; the rest of the page stays in it.
    CHECK_FALSE(Access::Pending(*f.cache, 0x20100, 0x10));
    CHECK(f.cache->IsRegionGpuModified(0x20000, 0x100));
    CHECK(f.cache->IsRegionGpuModified(0x20110, 0x100));

    // Another non-owner call doesn't apply it either.
    f.cache->DownloadMemory(0x20000, 0x1000);
    CHECK(Access::Deferred(*f.cache) == 1);

    SECTION("a download on the owner applies it first") {
        owner.Do([&] { f.cache->DownloadMemory(0x20000, 0x1000); });
    }
    SECTION("the owner's frame tick applies it") {
        owner.Do([&] { f.cache->TickFrame(); });
    }
    SECTION("an owner write elsewhere on the page applies it first") {
        std::memset(f.bytes + 0x10800, 0xdd, 4);
        owner.Do([&] { f.cache->WriteMemory(0x20800, 4); });
        CHECK(f.bytes[0x10800] == 0xdd);
    }
    SECTION("an owner write on a page without GPU data applies it first") {
        owner.Do([&] { f.cache->WriteMemory(0x40000, 4); });
    }
    CHECK(Access::Deferred(*f.cache) == 0);
    CHECK(f.runtime.downloads >= 1);
    CHECK(Access::CpuMarks(*f.cache) > marks);
    CHECK(f.GuestHasGpuBytes());
    CHECK(f.GuestKeepsCpuBytes());
}

TEST_CASE("An owner partial page write downloads the GPU bytes at once",
          "[buffer_ports][deferred_page_writes]") {
    DeferredWriteFixture f;
    OwnerThread owner;
    const u32 marks = Access::CpuMarks(*f.cache);
    owner.Do([&] { f.cache->WriteMemory(0x20100, 0x10); });
    CHECK(Access::Deferred(*f.cache) == 0);
    CHECK(Access::CpuMarks(*f.cache) == marks + 1);
    CHECK(f.GuestHasGpuBytes());
    CHECK(f.GuestKeepsCpuBytes());
}

TEST_CASE("Deferred page writes keep their order and skip pages already downloaded",
          "[buffer_ports][deferred_page_writes]") {
    DeferredWriteFixture f;
    OwnerThread owner;
    Access::Dirty(*f.cache, 0x23000, 0x1000);
    std::memset(f.bytes + 0x13000, 0x77, 8);
    f.cache->WriteMemory(0x20100, 0x10);
    f.cache->WriteMemory(0x23000, 8);
    // A write on a page without GPU data is applied at once.
    const u32 marks = Access::CpuMarks(*f.cache);
    f.cache->WriteMemory(0x25000, 8);
    CHECK(Access::CpuMarks(*f.cache) == marks + 1);
    CHECK(Access::Deferred(*f.cache) == 2);

    owner.Do([&] { f.cache->DownloadMemory(0x20000, 0x10000); });
    CHECK(Access::Deferred(*f.cache) == 0);
    CHECK(Access::CpuMarks(*f.cache) == marks + 3);
    CHECK(f.GuestHasGpuBytes());
    CHECK(f.GuestKeepsCpuBytes());
    CHECK(f.bytes[0x13000] == 0x77);
    CHECK(f.bytes[0x13007] == 0x77);
    CHECK(f.bytes[0x13008] == 0x12);
    CHECK_FALSE(Access::Pending(*f.cache, 0x20000, 0x10000));
}

TEST_CASE("Unmaps never wait for the owner", "[buffer_ports][deferred_page_writes]") {
    DeferredWriteFixture f;
    OwnerThread owner;
    const u32 marks = Access::CpuMarks(*f.cache);
    f.cache->WriteMemory(0x20000, 0x1000, false);
    CHECK(Access::Deferred(*f.cache) == 0);
    CHECK(Access::CpuMarks(*f.cache) == marks + 1);
    CHECK(f.runtime.downloads == 0);
}

TEST_CASE("The GPU thread mark follows the thread's lifetime",
          "[buffer_ports][deferred_page_writes]") {
    REQUIRE_FALSE(VideoCommon::GpuSplit::HasGpuThread());
    {
        OwnerThread first;
        CHECK(VideoCommon::GpuSplit::HasGpuThread());
        bool owns = false;
        first.Do([&] { owns = VideoCommon::GpuSplit::OwnsScheduler(); });
        CHECK(owns);
        CHECK_FALSE(VideoCommon::GpuSplit::OwnsScheduler());
    }
    CHECK_FALSE(VideoCommon::GpuSplit::HasGpuThread());
}

TEST_CASE("Deferred page writes merge only where they overlap or touch",
          "[buffer_ports][deferred_page_writes]") {
    using Ranges = std::vector<std::pair<DAddr, u64>>;
    DeferredWriteFixture f;
    OwnerThread owner;
    std::memset(f.bytes + 0x10100, 0xee, 0x20);
    std::memset(f.bytes + 0x10400, 0xee, 4);

    for (int i = 0; i < 3; ++i) {
        f.cache->WriteMemory(0x20100, 0x10);
    }
    CHECK(Access::DeferredRanges(*f.cache) == Ranges{{0x20100, 0x10}});
    f.cache->WriteMemory(0x20108, 0x10);
    CHECK(Access::DeferredRanges(*f.cache) == Ranges{{0x20100, 0x18}});
    f.cache->WriteMemory(0x20118, 8);
    CHECK(Access::DeferredRanges(*f.cache) == Ranges{{0x20100, 0x20}});
    f.cache->WriteMemory(0x200f8, 8);
    CHECK(Access::DeferredRanges(*f.cache) == Ranges{{0x200f8, 0x28}});
    // A gap holds GPU-written bytes the guest copy lacks, so a range across it can't merge.
    f.cache->WriteMemory(0x20400, 4);
    CHECK(Access::DeferredRanges(*f.cache) == Ranges{{0x200f8, 0x28}, {0x20400, 4}});

    owner.Do([&] { f.cache->DownloadMemory(0x20000, 0x1000); });
    CHECK(Access::Deferred(*f.cache) == 0);
    CHECK(f.bytes[0x10000] == 0x12);
    CHECK(f.bytes[0x10200] == 0x12);
    CHECK(f.bytes[0x10404] == 0x12);
    CHECK(f.bytes[0x10fff] == 0x12);
    CHECK(std::all_of(f.bytes + 0x10100, f.bytes + 0x10120, [](u8 b) { return b == 0xee; }));
    CHECK(std::all_of(f.bytes + 0x10400, f.bytes + 0x10404, [](u8 b) { return b == 0xee; }));
}

TEST_CASE("Deferred page writes queued from several threads are each applied once",
          "[buffer_ports][deferred_page_writes]") {
    DeferredWriteFixture f;
    OwnerThread owner;
    constexpr int Threads = 4;
    constexpr int WritesPerThread = 64;
    const u32 marks = Access::CpuMarks(*f.cache);
    std::atomic<bool> done{};
    {
        std::vector<std::jthread> writers;
        for (int t = 0; t < Threads; ++t) {
            writers.emplace_back([&, t] {
                for (int i = 0; i < WritesPerThread; ++i) {
                    // 8 bytes every 16: no two writes touch, so none merge.
                    Access::Defer(*f.cache, 0x20000 + (i * Threads + t) * 0x10, 8);
                }
            });
        }
        std::jthread drainer{[&] {
            while (!done.load(std::memory_order_acquire)) {
                owner.Do([&] { Access::ApplyDeferred(*f.cache); });
            }
        }};
        for (auto& writer : writers) {
            writer.join();
        }
        done.store(true, std::memory_order_release);
    }
    owner.Do([&] { Access::ApplyDeferred(*f.cache); });
    CHECK(Access::Deferred(*f.cache) == 0);
    CHECK(Access::CpuMarks(*f.cache) == marks + Threads * WritesPerThread);
}

TEST_CASE("A failure on the owner thread reaches the test and leaves the owner usable",
          "[buffer_ports][deferred_page_writes]") {
    OwnerThread owner;
    CHECK_THROWS_AS(owner.Do([] { throw std::runtime_error{"owner job failed"}; }),
                    std::runtime_error);
    bool ran = false;
    owner.Do([&] { ran = VideoCommon::GpuSplit::OwnsScheduler(); });
    CHECK(ran);
}

TEST_CASE("Uniform keep binds unwritten uniform buffers of delta draws without reading them",
          "[buffer_ports]") {
    KeepFixture f{nullptr};
    using Delta = VideoCommon::Nx2FastDraw::Delta;
    const Delta unchanged{};
    std::memset(f.UboBytes(), 1, KeepFixture::UboSize);
    f.Draw(nullptr);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 1);
    REQUIRE(f.runtime.allocations.size() == 1);

    // Inline constant data over the range, then a rebind of the slot.
    f.UboBytes()[0x10] = 2;
    const Delta written = Written(KeepFixture::Ubo + 0x10, KeepFixture::Ubo + 0x14);
    f.Draw(&written);
    REQUIRE(f.Counts().kept == 1);
    REQUIRE(f.runtime.allocations.size() == 2);
    Delta rebound{};
    rebound.binds[0] = 1;
    f.Draw(&rebound);
    REQUIRE(f.Counts().kept == 1);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 2);

    // Data written next to the range, and GPU writes elsewhere, leave it kept.
    const Delta beside = Written(KeepFixture::Ubo + 0x100, KeepFixture::Ubo + 0x140);
    f.Draw(&beside);
    REQUIRE(f.Counts().kept == 3);
    Access::GpuWrite(*f.cache, f.id, 0x18000, 0x100);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 4);

    // A GPU write over the range: the original path binds it from the buffer from now on.
    Access::GpuWrite(*f.cache, f.id, KeepFixture::Ubo + 0x80, 4);
    const size_t allocations = f.runtime.allocations.size();
    Access::KeepDraw(*f.cache, *f.channel, &unchanged, f.id, KeepFixture::Ubo, KeepFixture::UboSize);
    Access::KeepDraw(*f.cache, *f.channel, &unchanged, f.id, KeepFixture::Ubo, KeepFixture::UboSize);
    REQUIRE(f.Counts().kept == 4);
    REQUIRE(f.runtime.allocations.size() == allocations);
}

TEST_CASE("Uniform keep ends at CPU writes the caches are told about", "[buffer_ports]") {
    KeepFixture f{nullptr};
    const VideoCommon::Nx2FastDraw::Delta unchanged{};
    f.Draw(nullptr);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 1);
    f.UboBytes()[0x20] = 7;
    f.cache->WriteMemory(KeepFixture::Ubo + 0x20, 1);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 1);
    f.cache->WriteMemory(0x18000, 0x10);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 2);
}

TEST_CASE("Uniform keep never keeps across command buffers", "[buffer_ports]") {
    KeepFixture f{nullptr};
    const VideoCommon::Nx2FastDraw::Delta unchanged{};
    f.Draw(nullptr);
    ++f.runtime.tick;
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 0);
    REQUIRE(f.runtime.allocations.size() == 2);
    f.Draw(nullptr);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 1);
}

TEST_CASE("Uniform keep verify counts guest writes the delta did not report",
          "[buffer_ports]") {
    KeepFixture f{"EDEN_NX2_UBO_KEEP_VERIFY"};
    const VideoCommon::Nx2FastDraw::Delta unchanged{};
    f.Draw(nullptr);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().verified == 1);
    REQUIRE(f.Counts().mismatches == 0);
    f.UboBytes()[3] = 9;
    f.Draw(&unchanged);
    REQUIRE(f.Counts().verified == 2);
    REQUIRE(f.Counts().mismatches == 1);
    REQUIRE(f.Counts().kept == 0);
}

TEST_CASE("Uniform keep verify checks only the ranges a keep would bind", "[buffer_ports]") {
    KeepFixture f{"EDEN_NX2_UBO_KEEP_VERIFY"};
    const VideoCommon::Nx2FastDraw::Delta unchanged{};
    f.Draw(nullptr);
    // A new command buffer: the draw streams the range again instead of keeping it.
    ++f.runtime.tick;
    f.UboBytes()[3] = 9;
    f.Draw(&unchanged);
    REQUIRE(f.Counts().verified == 0);
    REQUIRE(f.Counts().mismatches == 0);
}

TEST_CASE("Uniform keep binds unwritten uniform buffers streamed by earlier draws",
          "[buffer_ports]") {
    KeepFixture f{nullptr};
    using Delta = VideoCommon::Nx2FastDraw::Delta;
    const Delta unchanged{};
    std::memset(f.UboBytes(), 3, KeepFixture::UboSize);
    f.Draw(nullptr);
    // Draws without the slot, and inline data elsewhere, leave its allocation to the next bind.
    Access::KeepDrawWithout(*f.cache, &unchanged);
    const Delta elsewhere = Written(KeepFixture::Ubo + 0x200, KeepFixture::Ubo + 0x210);
    Access::KeepDrawWithout(*f.cache, &elsewhere);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 1);
    REQUIRE(f.runtime.allocations.size() == 1);

    // Inline data over it in a draw without the slot: the next bind reads it again.
    f.UboBytes()[0x40] = 4;
    const Delta over = Written(KeepFixture::Ubo + 0x40, KeepFixture::Ubo + 0x44);
    Access::KeepDrawWithout(*f.cache, &over);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 1);
    REQUIRE(f.runtime.allocations.size() == 2);

    // Writes the draws did not all hear of: a full delta, or a draw that never bound its uniforms.
    Delta overflowed{};
    overflowed.no_uniform_keeps = true;
    f.Draw(&overflowed);
    f.Draw(nullptr);
    REQUIRE(f.Counts().kept == 1);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 2);
}

TEST_CASE("Uniform keep ends where the CPU may have synchronised and at memory map changes",
          "[buffer_ports]") {
    KeepFixture f{nullptr};
    const VideoCommon::Nx2FastDraw::Delta unchanged{};
    f.Draw(nullptr);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 1);

    // A fence: the guest may have rewritten the buffer since without the caches seeing it.
    VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Fence);
    f.UboBytes()[0x10] = 5;
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 1);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 2);
    // State changes between draws are no such point.
    VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Register);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 3);

    f.memory->Map(0x200000, 0x20000, 0x10000, Tegra::PTEKind::PITCH, true);
    f.UboBytes()[0x20] = 6;
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 3);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 4);
}

TEST_CASE("Uniform keep ends at DMA copies, DMA clears and inline uploads over the range",
          "[buffer_ports]") {
    KeepFixture f{nullptr};
    const VideoCommon::Nx2FastDraw::Delta unchanged{};
    f.Draw(nullptr);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 1);

    // From memory no GPU wrote: the copy lands in guest memory only.
    std::memset(f.bytes + 0x8000, 8, 0x10);
    REQUIRE(f.cache->DMACopy(0x108000, KeepFixture::UboGpu + 0x20, 0x10));
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 1);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 2);

    // The engine writes guest memory after the cache cleared the buffer.
    REQUIRE(f.cache->DMAClear(KeepFixture::UboGpu + 0x40, 4, 0x09090909));
    std::memset(f.UboBytes() + 0x40, 9, 0x10);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 2);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 3);

    // An inline upload in place, allowed by GPU data on the next page.
    Access::GpuWrite(*f.cache, f.id, 0x11000, 4);
    constexpr DAddr inline_begin = KeepFixture::Ubo + 0xf0;
    std::vector<u8> data(0x11010 - inline_begin, 10);
    REQUIRE(f.cache->InlineMemory(inline_begin, data.size(), data));
    std::memcpy(f.UboBytes() + 0xf0, data.data(), 0x10);
    f.Draw(&unchanged);
    REQUIRE(f.Counts().kept == 3);
}

TEST_CASE("Uniform keep ends when the draw's GPU memory is another one", "[buffer_ports]") {
    KeepFixture f{nullptr};
    const VideoCommon::Nx2FastDraw::Delta unchanged{};
    Tegra::MemoryManager other{f.system, f.device, 32, 1ULL << 31, 16};
    other.BindRasterizer(&f.rasterizer);
    other.Map(0x100000, 0x10000, 0x10000, Tegra::PTEKind::PITCH, true);
    REQUIRE(other.HostPointerSerial() == f.memory->HostPointerSerial());
    Tegra::Control::ChannelState state{1};
    state.memory_manager = &other;
    state.payload.emplace(f.system, other, state);
    VideoCommon::BufferCacheChannelInfo channel{state};
    channel.uniform_buffer_sizes = &f.sizes;

    f.Draw(nullptr);
    // Its serial being the same number says nothing about the device memory behind the range.
    f.UboBytes()[0x30] = 11;
    Access::KeepDraw(*f.cache, channel, &unchanged, f.id, KeepFixture::Ubo, KeepFixture::UboSize);
    REQUIRE(f.Counts().kept == 0);
    const auto& data = f.runtime.allocations.at(f.runtime.bound.allocation);
    REQUIRE(std::memcmp(data.data(), f.UboBytes(), KeepFixture::UboSize) == 0);
}

TEST_CASE("Constant buffer data skips WriteMemory only on pages no other buffer use reached",
          "[buffer_ports]") {
    Fixture f;
    // A buffer that only streamed uniform buffers read: its pages are still CPU-modified.
    const auto id = Access::Register(*f.cache, 0x20000, 0x10000);
    REQUIRE_FALSE(f.cache->ConstantDataReachesBuffers(0x20100, 0x40));
    REQUIRE_FALSE(f.cache->ConstantDataReachesBuffers(0x22000, 0x1000));

    // A vertex, index or storage buffer (or the cached uniform path) uploads a range of it: those
    // pages need the CPU-modified mark again.
    Access::Upload(*f.cache, id, 0x20f00, 0x200);
    REQUIRE(f.cache->ConstantDataReachesBuffers(0x20000, 4));
    REQUIRE(f.cache->ConstantDataReachesBuffers(0x21ffc, 4));
    REQUIRE_FALSE(f.cache->ConstantDataReachesBuffers(0x22000, 0x1000));
    REQUIRE(f.cache->ConstantDataReachesBuffers(0x21f00, 0x200));

    // GPU-written pages keep their downloads and GPU-modified ranges right.
    Access::MarkWritten(*f.cache, id, 0x24010, 0x10);
    REQUIRE(f.cache->ConstantDataReachesBuffers(0x24ff0, 4));
    REQUIRE_FALSE(f.cache->ConstantDataReachesBuffers(0x25000, 4));
}

TEST_CASE("Read downloads stay GPU-modified until the reading thread writes them",
          "[buffer_ports]") {
    Fixture f;
    const bool mapped = GENERATE(false, true);
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000, mapped);
    std::ranges::fill(Access::Get(*f.cache, id).bytes, 0x12);
    Access::Dirty(*f.cache, 0x20000, 0x2000);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    REQUIRE(f.runtime.finishes == 0);
    REQUIRE(f.runtime.downloads == 1);
    REQUIRE(f.runtime.host_read_barriers == 1);
    REQUIRE(VideoCore::g_read_downloads == 1);
    REQUIRE(f.bytes[0x10000] == 0);
    REQUIRE(Access::Pending(*f.cache, 0x20000, 0x1000));
    // Another read of the range waits for the same copy, and its flush copies nothing.
    const auto area = f.cache->GetFlushArea(0x20800, 4);
    REQUIRE(area);
    REQUIRE_FALSE(area->preemtive);
    REQUIRE(area->in_flight);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    REQUIRE(f.runtime.downloads == 1);
    REQUIRE(f.runtime.submitted_tick == 1);
    f.cache->FinishReadDownloads(0x20800, 4);
    REQUIRE(f.runtime.host_read_waits == 1);
    REQUIRE(VideoCore::g_read_downloads == 0);
    REQUIRE(f.bytes[0x10000] == 0x12);
    REQUIRE(f.bytes[0x10fff] == 0x12);
    REQUIRE(f.bytes[0x11000] == 0);
    REQUIRE_FALSE(Access::Pending(*f.cache, 0x20000, 0x1000));
    REQUIRE(Access::Pending(*f.cache, 0x21000, 0x1000));
    REQUIRE(f.cache->GetFlushArea(0x20800, 4)->preemtive);
    f.cache->FinishReadDownloads(0x20000, 0x2000);
    REQUIRE(f.runtime.host_read_waits == 1);
}

TEST_CASE("Read downloads keep CPU writes made while they were on their way", "[buffer_ports]") {
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    std::ranges::fill(Access::Get(*f.cache, id).bytes, 0x12);
    Access::Dirty(*f.cache, 0x20000, 0x1000);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    // After the submission: one write still collected, one already applied.
    std::memset(f.bytes + 0x10100, 0xee, 0x10);
    std::memset(f.bytes + 0x10200, 0xdd, 0x10);
    f.cache->SetPendingCpuWrites(
        [](const std::function<void(DAddr, size_t)>& callback) { callback(0x20100, 0x10); });
    const std::array<std::pair<DAddr, u64>, 1> applied{{{0x20200, 0x10}}};
    f.cache->ClaimCpuWrites(applied);
    f.cache->FinishReadDownloads(0x20000, 0x1000);
    REQUIRE(f.bytes[0x100ff] == 0x12);
    REQUIRE(std::all_of(f.bytes + 0x10100, f.bytes + 0x10110, [](u8 b) { return b == 0xee; }));
    REQUIRE(f.bytes[0x10110] == 0x12);
    REQUIRE(std::all_of(f.bytes + 0x10200, f.bytes + 0x10210, [](u8 b) { return b == 0xdd; }));
    REQUIRE(f.bytes[0x10210] == 0x12);
    REQUIRE(f.bytes[0x10fff] == 0x12);
    REQUIRE_FALSE(Access::Pending(*f.cache, 0x20000, 0x1000));
}

TEST_CASE("Indirect dispatch arguments remain GPU modified across a neighboring CPU upload",
          "[buffer_ports]") {
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x10000, 0x10000);
    auto &original = Access::Get(*f.cache, id);
    std::fill_n(original.bytes.begin() + 0x40, 12, u8{0x73});
    Access::Dirty(*f.cache, 0x10040, 12);
    Access::UseGpuMemory(*f.cache, *f.memory);
    const auto [arguments, offset] = VideoCommon::ObtainIndirectBuffer(*f.cache, 0x100040);
    REQUIRE(Access::Pending(*f.cache, 0x10040, 12));
    REQUIRE(arguments->bytes[offset] == 0x73);
    // A CPU write elsewhere on this tracked page must not re-upload the stale argument bytes.
    f.bytes[0x80] = 0x42;
    Access::MarkCpuModified(*f.cache, 0x10000, 0x1000);
    Access::Upload(*f.cache, id, 0x10000, 0x1000);
    REQUIRE(arguments->bytes[offset] == 0x73);
    REQUIRE(arguments->bytes[arguments->Offset(0x10080)] == 0x42);
    f.cache->DownloadMemory(0x10040, 12);
    REQUIRE(f.bytes[0x40] == 0x73);
}

TEST_CASE("A dispatch's outputs hold GPU data once the GPU wrote every range it writes",
          "[video_core][buffer_ports]") {
    Fixture f;
    Tegra::Control::ChannelState state{0};
    state.memory_manager = &*f.memory;
    state.payload.emplace(f.system, *f.memory, state);
    VideoCommon::BufferCacheChannelInfo channel{state};
    const auto id = Access::Add(*f.cache, 0x10000, 0x10000);
    const auto binding = [id](DAddr address, u32 size) {
        return VideoCommon::Binding{.device_addr = address, .size = size, .buffer_id = id};
    };
    // What it only reads doesn't count.
    Access::ComputeStorage(*f.cache, channel, 0, binding(0x10000, 0x100), false);
    REQUIRE(f.cache->ComputeWritesHoldGpuData());
    Access::ComputeStorage(*f.cache, channel, 1, binding(0x11000, 0x100), true);
    REQUIRE_FALSE(f.cache->ComputeWritesHoldGpuData());
    // Part of the range is not enough: the rest still holds what the guest left there.
    Access::MarkWritten(*f.cache, id, 0x11000, 0x40);
    REQUIRE_FALSE(f.cache->ComputeWritesHoldGpuData());
    Access::MarkWritten(*f.cache, id, 0x11040, 0xc0);
    REQUIRE(f.cache->ComputeWritesHoldGpuData());
    // A native binding counts as far as the dispatch marks it written.
    Access::ComputeStorage(*f.cache, channel, 2, binding(0x12000, 0x1000), true, true, 0x40);
    REQUIRE_FALSE(f.cache->ComputeWritesHoldGpuData());
    Access::MarkWritten(*f.cache, id, 0x12800, 0x100);
    REQUIRE_FALSE(f.cache->ComputeWritesHoldGpuData());
    Access::MarkWritten(*f.cache, id, 0x12000, 0x40);
    REQUIRE(f.cache->ComputeWritesHoldGpuData());
}

namespace {
struct GridDimension {
    u32 value;
    u32 Value() const {
        return value;
    }
};
struct GridEngine {
    struct {
        GridDimension grid_dim_x, grid_dim_y, grid_dim_z;
    } launch_description;
    bool indirect{};
    bool slot{};
    std::optional<GPUVAddr> GetIndirectComputeAddress() const {
        return indirect ? std::optional<GPUVAddr>{0x1000} : std::nullopt;
    }
    std::optional<u32> GetIndirectListSlot() const {
        return slot ? std::optional<u32>{1} : std::nullopt;
    }
};
} // Anonymous namespace

TEST_CASE("List-slot group counts cannot narrow GPU write tracking",
          "[video_core][buffer_ports]") {
    GridEngine engine{{{1}, {20}, {1}}, false, false};
    const Shader::StorageWriteExtent extent{
        .bounded = true, .const_end = 4, .group_stride = {0, 4, 0}};
    const std::array<u32, 3> block{1, 1, 1};
    auto grid = VideoCommon::ComputeWriteGrid(engine);
    REQUIRE(grid.has_value());
    REQUIRE((*grid)[1] == 20);
    REQUIRE(Shader::ResolveStorageWriteExtent(extent, block, grid) == u64{80});
    engine.indirect = true;
    REQUIRE_FALSE(VideoCommon::ComputeWriteGrid(engine));
    engine.indirect = false;
    engine.slot = true;
    // Slot 1's placeholders: y is 5 after the QMD's low 16 bits, while the real GPU-written y
    // can be 20. Taking 5 as the grid would mark too little of this 80-byte output.
    engine.launch_description = {{0xf1a90004}, {5}, {6}};
    grid = VideoCommon::ComputeWriteGrid(engine);
    REQUIRE_FALSE(grid);
    REQUIRE_FALSE(Shader::ResolveStorageWriteExtent(extent, block, grid));
    auto local_extent = extent;
    local_extent.group_stride = {};
    REQUIRE(Shader::ResolveStorageWriteExtent(local_extent, block, grid) == u64{4});
}

namespace {
/// One buffer over device 0x10000-0x20000 (GPU 0x100000), on a channel for engines.
struct OwedFixture : BasicFixture<OwedRuntime, OwedCache> {
    OwedFixture() {
        state.memory_manager = &*memory;
        state.payload.emplace(system, *memory, state);
        channel.emplace(state);
        Access::UseChannel(*cache, *channel);
        id = Access::Add(*cache, 0x10000, 0x10000);
    }
    /// An inline upload wrote `placeholder` at `address`, guest memory and buffer alike, and the
    /// slot it names holds `real`.
    void Owe(DAddr address, u32 placeholder, u32 real) {
        std::memcpy(bytes + (address - 0x10000), &placeholder, sizeof(placeholder));
        std::memcpy(Access::Get(*cache, id).bytes.data() + (address - 0x10000), &placeholder,
                    sizeof(placeholder));
        runtime.Owe(address, placeholder, real);
    }
    u32 Guest(DAddr address) const {
        u32 word;
        std::memcpy(&word, bytes + (address - 0x10000), sizeof(word));
        return word;
    }
    u32 Host(DAddr address) {
        u32 word;
        std::memcpy(&word, Access::Get(*cache, id).bytes.data() + (address - 0x10000),
                    sizeof(word));
        return word;
    }

    Tegra::Control::ChannelState state{0};
    std::optional<VideoCommon::BufferCacheChannelInfo> channel;
    VideoCommon::BufferId id;
};
} // Anonymous namespace

TEST_CASE("List words: a DMA copy gets owed words as the host GPU has them",
          "[video_core][buffer_ports]") {
    OwedFixture f;
    constexpr u32 real = 0x12345678;
    f.Owe(0x10100, 0xf1a90004, real);
    REQUIRE(f.cache->DMACopy(0x100100, 0x100200, 4));
    CHECK(f.Guest(0x10200) == real);
    CHECK(f.Host(0x10200) == real);
    // A copy over half of an owed word: the other half is its slot word's.
    f.Owe(0x10300, 0xf1a90005, 0x9abcdef0);
    REQUIRE(f.cache->DMACopy(0x100100, 0x100300, 2));
    CHECK(f.Guest(0x10300) == 0x9abc5678);
    CHECK(f.Host(0x10300) == 0x9abc5678);
    CHECK_FALSE(f.runtime.Nx2Owes(0x10000, 0x10000));
}

TEST_CASE("List words: a host GPU write over part of an owed word downloads all of it",
          "[video_core][buffer_ports]") {
    OwedFixture f;
    f.Owe(0x10100, 0xf1a90004, 0x12345678);
    Access::MarkWritten(*f.cache, f.id, 0x10100, 2);
    // The shader writes the low half.
    Access::Get(*f.cache, f.id).bytes[0x100] = 0xaa;
    Access::Get(*f.cache, f.id).bytes[0x101] = 0xbb;
    const std::array<std::pair<DAddr, u64>, 1> ranges{{{0x10100, 4}}};
    Access::Download(*f.cache, ranges);
    CHECK(f.Guest(0x10100) == 0x1234bbaa);
    CHECK_FALSE(f.runtime.Nx2Owes(0x10100, 4));
}

TEST_CASE("Newer bytes that guest memory doesn't hold yet land the read downloads under them first",
          "[buffer_ports]") {
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    std::ranges::fill(Access::Get(*f.cache, id).bytes, 0x12);
    Access::Dirty(*f.cache, 0x20000, 0x1000);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    auto& counters = VideoCore::AsyncReadback::g_counters;
    const u64 landings = counters.clear_landings.load();
    const u64 waits = counters.clear_waits.load();
    SECTION("an overwritten range discards its old GPU contents") {
        (void)f.cache->ObtainCPUBuffer(0x20040, 12,
                                       VideoCommon::ObtainBufferSynchronize::FullSynchronize,
                                       VideoCommon::ObtainBufferOperation::DiscardWrite);
    }
    SECTION("a DMA copy's destination (ClearDownload)") {
        f.cache->ClearDownload(0x20040, 12);
    }
    // The read that took the download finds the GPU's bytes, as its synchronous flush wrote them.
    f.cache->FinishReadDownloads(0x20000, 0x1000);
    REQUIRE(f.bytes[0x10040] == 0x12);
    REQUIRE(f.bytes[0x1004b] == 0x12);
    REQUIRE(f.bytes[0x10fff] == 0x12);
    REQUIRE(f.runtime.host_read_waits == 1);
    REQUIRE(VideoCore::g_read_downloads == 0);
    // The landing went on the GPU thread and waited for the host GPU (the profile line counts it).
    REQUIRE(counters.clear_landings.load() - landings == 1);
    REQUIRE(counters.clear_waits.load() - waits == 1);
}

TEST_CASE("Read downloads land oldest first and leave newer GPU writes to download",
          "[buffer_ports]") {
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    std::ranges::fill(buffer.bytes, 0x12);
    Access::Dirty(*f.cache, 0x20000, 0x1000);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    // The GPU thread's next work writes part of the range: on the host GPU, after the copy.
    f.runtime.pending.push_back(
        [&buffer] { std::fill_n(buffer.bytes.begin() + 0x800, 0x100, u8{0x34}); });
    Access::MarkWritten(*f.cache, id, 0x20800, 0x100);
    const auto area = f.cache->GetFlushArea(0x20800, 4);
    REQUIRE_FALSE(area->preemtive);
    REQUIRE_FALSE(area->in_flight);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    REQUIRE(f.runtime.downloads == 2);
    REQUIRE(Access::ReadDownloads(*f.cache) == 2);
    REQUIRE(f.cache->GetFlushArea(0x20800, 4)->in_flight);
    // The first copy holds what a synchronous flush would have left for the whole range.
    f.cache->FinishReadDownloads(0x20000, 4);
    REQUIRE(Access::ReadDownloads(*f.cache) == 1);
    REQUIRE(f.bytes[0x10000] == 0x12);
    REQUIRE(f.bytes[0x10800] == 0x12);
    REQUIRE(Access::Pending(*f.cache, 0x20800, 0x100));
    REQUIRE_FALSE(Access::Pending(*f.cache, 0x20000, 0x800));
    f.cache->FinishReadDownloads(0x20800, 4);
    REQUIRE(f.bytes[0x107ff] == 0x12);
    REQUIRE(f.bytes[0x10800] == 0x34);
    REQUIRE(f.bytes[0x108ff] == 0x34);
    REQUIRE(f.bytes[0x10900] == 0x12);
    REQUIRE_FALSE(Access::Pending(*f.cache, 0x20000, 0x1000));
    // Both written in order even when the newer one's reader comes first.
    Access::Dirty(*f.cache, 0x20000, 0x1000);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    f.runtime.pending.push_back(
        [&buffer] { std::fill_n(buffer.bytes.begin() + 0x800, 0x100, u8{0x56}); });
    Access::MarkWritten(*f.cache, id, 0x20800, 0x100);
    f.cache->DownloadMemoryForRead(0x20800, 0x100);
    REQUIRE(Access::ReadDownloads(*f.cache) == 2);
    f.cache->FinishReadDownloads(0x20800, 4);
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    REQUIRE(f.bytes[0x10800] == 0x56);
    REQUIRE(f.bytes[0x10900] == 0x12);
    REQUIRE_FALSE(Access::Pending(*f.cache, 0x20000, 0x1000));
}

TEST_CASE("Read downloads land before a later fence's downloads", "[buffer_ports]") {
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    std::ranges::fill(buffer.bytes, 0x12);
    Access::MarkWritten(*f.cache, id, 0x20000, 0x1000);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    // A later GPU write the next fence downloads, and the host GPU runs all of it before anyone
    // waits for the read's copy.
    f.runtime.pending.push_back([&buffer] { std::fill_n(buffer.bytes.begin(), 0x100, u8{0x34}); });
    Access::MarkWritten(*f.cache, id, 0x20000, 0x100);
    f.cache->CommitAsyncFlushes();
    f.runtime.Finish();
    f.cache->PopAsyncFlushes();
    f.cache->FinishReadDownloads(0x20000, 0x1000);
    REQUIRE(f.bytes[0x10000] == 0x34);
    REQUIRE(f.bytes[0x100ff] == 0x34);
    REQUIRE(f.bytes[0x10100] == 0x12);
    REQUIRE(f.bytes[0x10fff] == 0x12);
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    REQUIRE_FALSE(Access::Pending(*f.cache, 0x20000, 0x1000));
}

TEST_CASE("Preflushed ranges wait for the read download still on its way", "[buffer_ports]") {
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    std::ranges::fill(Access::Get(*f.cache, id).bytes, 0x12);
    Access::Dirty(*f.cache, 0x20000, 0x1000);
    // The first read marks the range for fence downloads, then flushes it.
    const auto first = f.cache->GetFlushArea(0x20000, 4);
    REQUIRE_FALSE(first->preemtive);
    REQUIRE_FALSE(first->in_flight);
    f.cache->DownloadMemoryForRead(first->start_address, first->end_address - first->start_address);
    const auto second = f.cache->GetFlushArea(0x20010, 4);
    REQUIRE_FALSE(second->preemtive);
    REQUIRE(second->in_flight);
    f.cache->FinishReadDownloads(second->start_address,
                                 second->end_address - second->start_address);
    REQUIRE(f.bytes[0x10010] == 0x12);
    REQUIRE(f.cache->GetFlushArea(0x20010, 4)->preemtive);
}

TEST_CASE("GPU writes to guest memory land the read downloads under them first", "[buffer_ports]") {
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    std::ranges::fill(Access::Get(*f.cache, id).bytes, 0x12);
    ReadRasterizer reads{*f.cache};
    Tegra::MemoryManager gpu_memory{f.system, f.device, 32, 1ULL << 31, 16};
    gpu_memory.BindRasterizer(&reads);
    gpu_memory.Map(0x200000, 0x20000, 0x10000, Tegra::PTEKind::PITCH, true);
    Access::Dirty(*f.cache, 0x20000, 0x1000);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    // A semaphore release, then an inline upload, after the copy was taken.
    gpu_memory.Write<u32>(0x200100, 0xdeadbeef);
    REQUIRE(VideoCore::g_read_downloads == 0);
    const u32 words = 0x55555555;
    gpu_memory.WriteBlockUnsafe(0x200200, &words, sizeof(words));
    u32 value{};
    std::memcpy(&value, f.bytes + 0x10100, sizeof(value));
    REQUIRE(value == 0xdeadbeef);
    std::memcpy(&value, f.bytes + 0x10200, sizeof(value));
    REQUIRE(value == 0x55555555);
    REQUIRE(f.bytes[0x10000] == 0x12);
    REQUIRE(f.bytes[0x10104] == 0x12);
    REQUIRE(f.bytes[0x10fff] == 0x12);
}

TEST_CASE("Posted read downloads preserve newer CPU writes across disjoint copies",
          "[buffer_ports]") {
    BasicFixture<UnlentRuntime, UnlentCache> f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    std::ranges::fill(Access::Get(*f.cache, id).bytes, 0x12);
    Access::MarkWritten(*f.cache, id, 0x20000, 0x800);
    Access::MarkWritten(*f.cache, id, 0x20c00, 0x400);
    auto download = f.cache->PrepareUnlentReadDownload<Buffer*>(0x20000, 0x1000);
    REQUIRE(download.copies.size() == 2);
    f.cache->PlayUnlentReadDownload(download);

    std::memset(f.bytes + 0x10000, 0xee, 0x100);
    std::memset(f.bytes + 0x10f00, 0xdd, 0x100);
    const std::array<std::pair<DAddr, u64>, 2> applied{{{0x20000, 0x100}, {0x20f00, 0x100}}};
    f.cache->ClaimCpuWrites(applied);
    f.cache->FinishReadDownloads(0x20000, 0x1000);

    CHECK(std::all_of(f.bytes + 0x10000, f.bytes + 0x10100, [](u8 b) { return b == 0xee; }));
    CHECK(f.bytes[0x10100] == 0x12);
    CHECK(f.bytes[0x10800] == 0);
    CHECK(f.bytes[0x10eff] == 0x12);
    CHECK(std::all_of(f.bytes + 0x10f00, f.bytes + 0x11000, [](u8 b) { return b == 0xdd; }));
    REQUIRE(VideoCore::g_read_downloads == 0);
}

TEST_CASE("Posted read downloads discard a speculative copy superseded by a GPU write",
          "[buffer_ports][read_runs]") {
    BasicFixture<UnlentRuntime, UnlentCache> f;
    f.cache->SetReadRunPageFilter([](DAddr, u64) { return true; });
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    std::ranges::fill(buffer.bytes, 0x12);
    Access::MarkWritten(*f.cache, id, 0x20000, 0x2000);
    auto download = f.cache->PrepareUnlentReadDownload<Buffer*>(0x21000, 0x1000);
    REQUIRE(download.copies.size() == 2);
    f.cache->PlayUnlentReadDownload(download);
    f.runtime.Complete(f.runtime.submitted_tick);

    buffer.bytes[0] = 0x34;
    Access::MarkWritten(*f.cache, id, 0x20000, 1);
    f.cache->FinishReadDownloads(0x21000, 0x1000);
    CHECK(f.bytes[0x11000] == 0x12);
    CHECK(f.bytes[0x10001] == 0x12);
    CHECK(f.bytes[0x10000] == 0);
    CHECK(f.cache->IsRegionGpuModified(0x20000, 1));
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    f.cache->FinishReadDownloads(0x20000, 0x1000);
    CHECK(f.bytes[0x10000] == 0x34);
}

TEST_CASE("GPURender's writes don't wait for the read downloads it plays later",
          "[buffer_ports]") {
    BasicFixture<UnlentRuntime, UnlentCache> f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    std::ranges::fill(Access::Get(*f.cache, id).bytes, 0x12);
    Access::MarkWritten(*f.cache, id, 0x20000, 0x1000);
    ReadRasterizer reads{*f.cache};
    Tegra::MemoryManager gpu_memory{f.system, f.device, 32, 1ULL << 31, 16};
    gpu_memory.BindRasterizer(&reads);
    gpu_memory.Map(0x200000, 0x20000, 0x10000, Tegra::PTEKind::PITCH, true);
    // The back posts a guest read's download behind a semaphore release GPURender hasn't played.
    auto unlent = f.cache->PrepareUnlentReadDownload<Buffer*>(0x20000, 0x1000);
    REQUIRE_FALSE(unlent.copies.empty());
    REQUIRE(VideoCore::g_read_downloads != 0);
    std::atomic<bool> written{};
    std::thread render{[&] {
        VideoCore::AsyncReadback::t_plays_read_downloads = true;
        gpu_memory.Write<u32>(0x200100, 0xdeadbeef);
        written = true;
    }};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (!written && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    const bool released = written;
    if (!released) {
        unlent.pending->tick = ~u64{0};
        unlent.pending->tick.notify_all();
    }
    render.join();
    REQUIRE(released);
    // Then it plays the download, which lands over the release as it would in stream order.
    f.cache->PlayUnlentReadDownload(unlent);
    f.cache->FinishReadDownloads(0x20000, 0x1000);
    u32 value{};
    std::memcpy(&value, f.bytes + 0x10100, sizeof(value));
    REQUIRE(value == 0x12121212);
    REQUIRE(VideoCore::g_read_downloads == 0);
}

TEST_CASE("Read downloads take again what a GPU write outside the cache's records changed",
          "[buffer_ports]") {
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    std::ranges::fill(buffer.bytes, 0x12);
    Access::MarkWritten(*f.cache, id, 0x20000, 0x100);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    // After the read's copy: a query result copy into the buffer (SyncValues), then a GPU write
    // elsewhere on the page, which the next read downloads.
    f.runtime.pending.push_back(
        [&buffer] { std::fill_n(buffer.bytes.begin() + 0x40, 0x10, u8{0x56}); });
    f.cache->OutdateReadDownloads(0x20040, 0x10);
    f.runtime.pending.push_back(
        [&buffer] { std::fill_n(buffer.bytes.begin() + 0x800, 0x10, u8{0x34}); });
    Access::MarkWritten(*f.cache, id, 0x20800, 0x10);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    f.cache->FinishReadDownloads(0x20000, 0x1000);
    REQUIRE(f.bytes[0x1003f] == 0x12);
    REQUIRE(f.bytes[0x10040] == 0x56);
    REQUIRE(f.bytes[0x1004f] == 0x56);
    REQUIRE(f.bytes[0x10050] == 0x12);
    REQUIRE(f.bytes[0x10800] == 0x34);
    REQUIRE_FALSE(Access::Pending(*f.cache, 0x20000, 0x1000));
}

TEST_CASE("Switch 2 writes to guest memory land read downloads only on GPU-written pages",
          "[buffer_ports]") {
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    std::ranges::fill(Access::Get(*f.cache, id).bytes, 0x12);
    ReadRasterizer reads{*f.cache};
    Tegra::MemoryManager gpu_memory{f.system, f.device, 32, 1ULL << 31, 16};
    gpu_memory.BindRasterizer(&reads);
    gpu_memory.Map(0x200000, 0x20000, 0x10000, Tegra::PTEKind::PITCH, true);
    struct Nx2Title {
        Nx2Title() {
            Tegra::g_nx2_ampere = true;
        }
        ~Nx2Title() {
            Tegra::g_nx2_ampere = false;
            Tegra::Nx2ClearGpuWrittenPages();
        }
    } nx2_title;
    Access::MarkWritten(*f.cache, id, 0x20000, 0x1000);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    // A page no GPU write reached: no download can be on its way there.
    gpu_memory.Write<u32>(0x201000, 0xdeadbeef);
    REQUIRE(VideoCore::g_read_downloads == 1);
    REQUIRE(f.runtime.host_read_waits == 0);
    gpu_memory.Write<u32>(0x200100, 0xcafef00d);
    REQUIRE(VideoCore::g_read_downloads == 0);
    REQUIRE(f.runtime.host_read_waits == 1);
    u32 value{};
    std::memcpy(&value, f.bytes + 0x10100, sizeof(value));
    REQUIRE(value == 0xcafef00d);
    std::memcpy(&value, f.bytes + 0x11000, sizeof(value));
    REQUIRE(value == 0xdeadbeef);
    REQUIRE(f.bytes[0x10000] == 0x12);
    REQUIRE(f.bytes[0x10fff] == 0x12);
}

TEST_CASE("Read download check leaves out newer bytes over an earlier read's download",
          "[buffer_ports]") {
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    std::ranges::fill(buffer.bytes, 0x12);
    Access::CheckEveryRead(*f.cache);
    ReadRasterizer reads{*f.cache};
    Tegra::MemoryManager gpu_memory{f.system, f.device, 32, 1ULL << 31, 16};
    gpu_memory.BindRasterizer(&reads);
    gpu_memory.Map(0x200000, 0x20000, 0x10000, Tegra::PTEKind::PITCH, true);
    // The first read takes the page's GPU-written bytes, the second only those written since.
    Access::MarkWritten(*f.cache, id, 0x20000, 0x100);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    f.runtime.pending.push_back(
        [&buffer] { std::fill_n(buffer.bytes.begin() + 0x800, 0x10, u8{0x34}); });
    Access::MarkWritten(*f.cache, id, 0x20800, 0x10);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    REQUIRE(Access::ReadDownloads(*f.cache) == 2);
    // Constant buffer data over bytes the first read brings: that read lands first, and the
    // buffer cache hears of the write at the next FlushCaching. Synchronous flushes leave it too.
    std::array<u8, 0x30> words;
    words.fill(0xb6);
    gpu_memory.WriteBlockCached(0x200060, words.data(), words.size());
    REQUIRE(Access::ReadDownloads(*f.cache) == 1);
    f.cache->FinishReadDownloads(0x20000, 0x1000);
    REQUIRE(f.bytes[0x1005f] == 0x12);
    REQUIRE(f.bytes[0x10060] == 0xb6);
    REQUIRE(f.bytes[0x1008f] == 0xb6);
    REQUIRE(f.bytes[0x10090] == 0x12);
    REQUIRE(f.bytes[0x10800] == 0x34);
    REQUIRE(Access::ReadChecks(*f.cache).checked == 2);
    REQUIRE(Access::ReadChecks(*f.cache).mismatched == 0);
    REQUIRE(Access::ReadChecks(*f.cache).rewritten == 0x30);
    REQUIRE(Access::ReadChecks(*f.cache).uncovered == 0);
}

TEST_CASE("Read download check finds an earlier read's bytes the GPU changed unrecorded",
          "[buffer_ports]") {
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    std::ranges::fill(buffer.bytes, 0x12);
    Access::CheckEveryRead(*f.cache);
    Access::MarkWritten(*f.cache, id, 0x20000, 0x100);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    // A GPU write into the first read's bytes that nothing takes out of its download.
    f.runtime.pending.push_back(
        [&buffer] { std::fill_n(buffer.bytes.begin() + 0x40, 0x10, u8{0x56}); });
    f.runtime.pending.push_back(
        [&buffer] { std::fill_n(buffer.bytes.begin() + 0x800, 0x10, u8{0x34}); });
    Access::MarkWritten(*f.cache, id, 0x20800, 0x10);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    f.cache->FinishReadDownloads(0x20000, 0x1000);
    REQUIRE(f.bytes[0x10040] == 0x12);
    REQUIRE(f.bytes[0x10800] == 0x34);
    REQUIRE(Access::ReadChecks(*f.cache).checked == 2);
    REQUIRE(Access::ReadChecks(*f.cache).mismatched == 0x10);
    REQUIRE(Access::ReadChecks(*f.cache).rewritten == 0);
}

namespace {
struct Nx2TitleScope {
    Nx2TitleScope() {
        Tegra::g_nx2_ampere = true;
    }
    ~Nx2TitleScope() {
        Tegra::g_nx2_ampere = false;
        Tegra::Nx2ClearGpuWrittenPages();
    }
};

/// A dispatch that writes `value` over [address, address + size) of the buffer at 0x20000.
void WriteByDispatch(Fixture& f, VideoCommon::BufferId id, DAddr address, u32 size, u8 value) {
    auto& buffer = Access::Get(*f.cache, id);
    f.runtime.pending.push_back([&buffer, address, size, value] {
        std::fill_n(buffer.bytes.begin() + static_cast<std::ptrdiff_t>(address - 0x20000), size,
                    value);
    });
    Access::MarkWritten(*f.cache, id, address, size);
    f.cache->NoteWorkRecorded(true);
}

/// A guest read of a word at `address`, as GPU::OnCPURead serves it.
VideoCore::RasterizerDownloadArea ReadWord(Fixture& f, DAddr address) {
    const auto area = f.cache->GetFlushArea(address, 4);
    REQUIRE(area);
    const u64 size = area->end_address - area->start_address;
    if (!area->preemtive && !area->in_flight) {
        f.cache->DownloadMemoryForRead(area->start_address, size);
    }
    if (!area->preemtive) {
        f.cache->FinishReadDownloads(area->start_address, size);
    }
    return *area;
}
} // namespace

TEST_CASE("Adjacent read downloads supply the same bytes with fewer host waits",
          "[buffer_ports][read_runs]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const bool read_runs = GENERATE(false, true);
    if (read_runs) {
        f.cache->SetReadRunPageFilter([](DAddr, u64) { return true; });
    }
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    for (u32 i = 0; i < 4; ++i) {
        WriteByDispatch(f, id, 0x20000 + i * 0x1000, 0x80, static_cast<u8>(i + 1));
    }
    const auto first = f.cache->GetFlushArea(0x21010, 4);
    REQUIRE_FALSE(first->preemtive);
    f.cache->DownloadMemoryForRead(first->start_address, first->end_address - first->start_address);
    REQUIRE(Access::HasSpeculativeRead(*f.cache, 0x22010) == read_runs);
    f.cache->FinishReadDownloads(first->start_address, first->end_address - first->start_address);
    for (u32 i = 0; i < 4; ++i) {
        const DAddr page = 0x20000 + i * 0x1000;
        const auto area = ReadWord(f, page + 0x10);
        REQUIRE(area.preemtive == (read_runs || i == 1));
        const auto* guest = f.bytes + (page - 0x10000);
        REQUIRE(std::all_of(guest, guest + 0x80, [i](u8 value) { return value == i + 1; }));
        REQUIRE(std::all_of(guest + 0x80, guest + 0x1000, [](u8 value) { return value == 0; }));
    }
    CAPTURE(read_runs, f.runtime.host_read_waits);
    REQUIRE(f.runtime.host_read_barriers == (read_runs ? 1U : 4U));
    REQUIRE(f.runtime.host_read_waits == (read_runs ? 1U : 4U));
}

TEST_CASE("Adjacent read downloads stop before a page they cannot take",
          "[buffer_ports][read_runs]") {
    Fixture f;
    f.cache->SetReadRunPageFilter([](DAddr, u64) { return true; });
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    std::ranges::fill(buffer.bytes, 0x12);
    Access::Dirty(*f.cache, 0x21000, 0x2080);
    SECTION("a clean page with no GPU writes") {
        f.cache->WriteMemory(0x22000, 0x1000);
        Access::Upload(*f.cache, id, 0x22000, 0x1000);
    }
    SECTION("a CPU-dirty page that still has GPU-modified bytes") {
        f.cache->WriteMemory(0x22080, 4);
        REQUIRE(f.cache->IsRegionGpuModified(0x22000, 0x80));
    }
    SECTION("a page with a pending CPU write") {
        f.cache->SetPendingCpuWrites(
            [](const std::function<void(DAddr, size_t)>& callback) { callback(0x22080, 4); });
    }
    SECTION("a page marked Preflushable") {
        REQUIRE_FALSE(f.cache->GetFlushArea(0x22010, 4)->preemtive);
    }
    SECTION("a page excluded by the renderer") {
        f.cache->SetReadRunPageFilter([](DAddr addr, u64) { return addr != 0x22000; });
    }
    f.cache->DownloadMemoryForRead(0x21000, 0x1000);
    f.cache->FinishReadDownloads(0x21000, 0x1000);
    REQUIRE(f.bytes[0x11000] == 0x12);
    REQUIRE(f.bytes[0x12000] == 0);
    REQUIRE(f.bytes[0x13000] == 0);
    REQUIRE(f.cache->IsRegionGpuModified(0x23000, 0x80));
}

TEST_CASE("Pages read after each GPU write get their downloads right behind the writes",
          "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    // Learned from two writes the guest read; those reads still flush.
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x100, frame);
        REQUIRE(f.runtime.queued_host_reads == 0);
        const auto area = ReadWord(f, 0x20010);
        REQUIRE_FALSE(area.preemtive);
        REQUIRE_FALSE(area.in_flight);
        REQUIRE(f.bytes[0x10010] == frame);
    }
    REQUIRE(f.runtime.host_read_waits == 2);
    // The next write's download goes right behind it, before any read.
    WriteByDispatch(f, id, 0x20000, 0x100, 3);
    REQUIRE(f.runtime.queued_host_reads == 1);
    REQUIRE(Access::ReadDownloads(*f.cache) == 1);
    REQUIRE(f.bytes[0x10010] == 2);
    // A read before the host GPU ran it waits for that copy alone.
    const auto waiting = f.cache->GetFlushArea(0x20010, 4);
    REQUIRE(waiting->in_flight);
    f.cache->FinishReadDownloads(waiting->start_address,
                                 waiting->end_address - waiting->start_address);
    REQUIRE(f.runtime.host_read_waits == 3);
    REQUIRE(f.runtime.host_read_barriers == 2);
    REQUIRE(f.bytes[0x10010] == 3);
    REQUIRE(f.bytes[0x100ff] == 3);
    // Once the host GPU ran it, the read finds the bytes in guest memory and waits for nothing.
    WriteByDispatch(f, id, 0x20000, 0x100, 4);
    REQUIRE(f.runtime.queued_host_reads == 2);
    f.runtime.Complete(f.runtime.submitted_tick);
    REQUIRE(ReadWord(f, 0x20010).preemtive);
    REQUIRE(f.runtime.host_read_waits == 3);
    REQUIRE(f.bytes[0x10010] == 4);
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    REQUIRE(VideoCore::g_read_downloads == 0);
    REQUIRE_FALSE(Access::Pending(*f.cache, 0x20000, 0x1000));
}

TEST_CASE("Early downloads leave what a newer GPU write changed to a download of its own",
          "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x100, frame);
        ReadWord(f, 0x20010);
    }
    // Another dispatch writes part of it again before the read: it gets an early download too.
    WriteByDispatch(f, id, 0x20000, 0x100, 3);
    WriteByDispatch(f, id, 0x20080, 0x40, 4);
    REQUIRE(f.runtime.queued_host_reads == 2);
    f.runtime.Complete(f.runtime.submitted_tick);
    REQUIRE(ReadWord(f, 0x20010).preemtive);
    REQUIRE(f.bytes[0x1007f] == 3);
    REQUIRE(f.bytes[0x10080] == 4);
    REQUIRE(f.bytes[0x100bf] == 4);
    REQUIRE(f.bytes[0x100c0] == 3);
    // A draw writes part of it again: the read downloads that part after the early download.
    WriteByDispatch(f, id, 0x20000, 0x100, 5);
    auto& buffer = Access::Get(*f.cache, id);
    f.runtime.pending.push_back(
        [&buffer] { std::fill_n(buffer.bytes.begin() + 0x40, 0x10, u8{6}); });
    Access::MarkWritten(*f.cache, id, 0x20040, 0x10);
    const auto area = ReadWord(f, 0x20010);
    REQUIRE_FALSE(area.preemtive);
    REQUIRE_FALSE(area.in_flight);
    REQUIRE(f.bytes[0x1003f] == 5);
    REQUIRE(f.bytes[0x10040] == 6);
    REQUIRE(f.bytes[0x1004f] == 6);
    REQUIRE(f.bytes[0x10050] == 5);
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    REQUIRE_FALSE(Access::Pending(*f.cache, 0x20000, 0x1000));
}

TEST_CASE("Early downloads keep CPU writes, and stop for pages no longer read", "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x100, frame);
        ReadWord(f, 0x20010);
    }
    // The guest writes part of the page before the early download lands: its values stay.
    WriteByDispatch(f, id, 0x20000, 0x100, 3);
    std::memset(f.bytes + 0x10020, 0xee, 0x10);
    const std::array<std::pair<DAddr, u64>, 1> applied{{{0x20020, 0x10}}};
    f.cache->ClaimCpuWrites(applied);
    f.runtime.Complete(f.runtime.submitted_tick);
    REQUIRE(ReadWord(f, 0x20010).preemtive);
    REQUIRE(f.bytes[0x1001f] == 3);
    REQUIRE(f.bytes[0x10020] == 0xee);
    REQUIRE(f.bytes[0x1002f] == 0xee);
    REQUIRE(f.bytes[0x10030] == 3);
    // Not read any more: MaxUnreadWrites more writes get early downloads, then none.
    const u32 queued = f.runtime.queued_host_reads;
    const u32 writes = Access::MaxUnreadWrites() + 4;
    for (u32 write = 0; write < writes; ++write) {
        WriteByDispatch(f, id, 0x20000, 0x100, static_cast<u8>(4 + write));
        f.runtime.Complete(f.runtime.submitted_tick);
    }
    REQUIRE(f.runtime.queued_host_reads - queued == Access::MaxUnreadWrites());
    const auto area = ReadWord(f, 0x20010);
    REQUIRE_FALSE(area.preemtive);
    REQUIRE(f.bytes[0x10010] == static_cast<u8>(4 + writes - 1));
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    REQUIRE_FALSE(Access::Pending(*f.cache, 0x20000, 0x1000));
}

TEST_CASE("GPU writes to guest memory land the early downloads under them first",
          "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    ReadRasterizer reads{*f.cache};
    Tegra::MemoryManager gpu_memory{f.system, f.device, 32, 1ULL << 31, 16};
    gpu_memory.BindRasterizer(&reads);
    gpu_memory.Map(0x200000, 0x20000, 0x10000, Tegra::PTEKind::PITCH, true);
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x100, frame);
        ReadWord(f, 0x20010);
    }
    WriteByDispatch(f, id, 0x20000, 0x100, 3);
    REQUIRE(VideoCore::g_read_downloads == 1);
    // A semaphore release into the copied bytes before the host GPU ran the copy.
    gpu_memory.Write<u32>(0x200040, 0xcafef00d);
    REQUIRE(VideoCore::g_read_downloads == 0);
    u32 value{};
    std::memcpy(&value, f.bytes + 0x10040, sizeof(value));
    REQUIRE(value == 0xcafef00d);
    REQUIRE(f.bytes[0x1003f] == 3);
    REQUIRE(f.bytes[0x10044] == 3);
    REQUIRE(ReadWord(f, 0x20040).preemtive);
}

namespace {
/// A page read after each dispatch's write, which gets its next write's early download, and a
/// query result to 0x20040 that the query cache writes at the report's fence.
void ReportOnReadBackPage(Fixture& f, VideoCommon::BufferId id) {
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x100, frame);
        ReadWord(f, 0x20010);
    }
    REQUIRE(f.cache->NoteReportPending(0x20040, 4));
}

/// The report's fence callback (QueryCacheBase::CounterReport) writes its result, and ends it if
/// the buffer cache kept it (`noted`).
void WriteReportResult(Fixture& f, u32 result, bool noted) {
    f.cache->FinishReadDownloads(0x20040, 4);
    std::memcpy(f.bytes + 0x10040, &result, sizeof(result));
    if (noted) {
        f.cache->FinishReport(0x20040, 4);
    }
}
} // namespace

TEST_CASE("A query result older than a GPU write it lands over leaves the write to be read again",
          "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    ReportOnReadBackPage(f, id);
    // A dispatch writes the result's words after the report, before its fence.
    WriteByDispatch(f, id, 0x20000, 0x100, 3);
    REQUIRE(Access::ReadDownloads(*f.cache) == 1);
    SECTION("its early download landed by the result's own wait") {}
    SECTION("its early download landed before, once the host GPU ran it") {
        f.runtime.Complete(f.runtime.submitted_tick);
        f.cache->NoteWorkRecorded(true);
        REQUIRE(Access::ReadDownloads(*f.cache) == 0);
        REQUIRE(f.bytes[0x10040] == 3);
    }
    WriteReportResult(f, 0xcafef00d, true);
    // The dispatch's words are newer: the next read downloads them again.
    REQUIRE_FALSE(ReadWord(f, 0x20040).preemtive);
    REQUIRE(f.bytes[0x10040] == 3);
    REQUIRE(f.bytes[0x10043] == 3);
}

TEST_CASE("A query result newer than the GPU writes under it stays in guest memory",
          "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    // The dispatch writes the words before the report.
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x100, frame);
        ReadWord(f, 0x20010);
    }
    WriteByDispatch(f, id, 0x20000, 0x100, 3);
    const bool noted = f.cache->NoteReportPending(0x20040, 4);
    REQUIRE(noted);
    WriteReportResult(f, 0xcafef00d, noted);
    REQUIRE(ReadWord(f, 0x20040).preemtive);
    u32 value{};
    std::memcpy(&value, f.bytes + 0x10040, sizeof(value));
    REQUIRE(value == 0xcafef00d);
}

TEST_CASE("A result the buffer cache didn't keep ends no other result's tracking",
          "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    // R1 at 0x20040, reported before the page gets early downloads: not kept.
    const bool r1 = f.cache->NoteReportPending(0x20040, 4);
    REQUIRE_FALSE(r1);
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x100, frame);
        ReadWord(f, 0x20010);
    }
    // R2 at the same words, then R1's callback.
    const bool r2 = f.cache->NoteReportPending(0x20040, 4);
    REQUIRE(r2);
    WriteReportResult(f, 0x11111111, r1);
    // A dispatch writes the words after R2's report, then R2's callback.
    WriteByDispatch(f, id, 0x20000, 0x100, 3);
    WriteReportResult(f, 0x22222222, r2);
    REQUIRE_FALSE(ReadWord(f, 0x20040).preemtive);
    REQUIRE(f.bytes[0x10040] == 3);
}

TEST_CASE("Reports skip the lock only outside the read-back pages' bounds", "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    REQUIRE_FALSE(f.cache->MayBeReadBackPage(0x20040));
    ReportOnReadBackPage(f, id);
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x24000, 0x100, frame);
        ReadWord(f, 0x24010);
    }
    REQUIRE(f.cache->MayBeReadBackPage(0x20040));
    REQUIRE(f.cache->MayBeReadBackPage(0x24040));
    // Between the read-back pages: inside the bounds, so the locked check answers.
    REQUIRE(f.cache->MayBeReadBackPage(0x22040));
    REQUIRE_FALSE(f.cache->NoteReportPending(0x22040, 4));
    // Outside them: neither would keep the report.
    for (const DAddr addr : {DAddr{0x1f040}, DAddr{0x25040}}) {
        REQUIRE_FALSE(f.cache->MayBeReadBackPage(addr));
        REQUIRE_FALSE(f.cache->NoteReportPending(addr, 4));
    }
    f.cache->FinishReport(0x20040, 4);
}

TEST_CASE("Finished early downloads land a few draws later, or at the next dispatch",
          "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x100, frame);
        ReadWord(f, 0x20010);
    }
    WriteByDispatch(f, id, 0x20000, 0x100, 3);
    f.runtime.Complete(f.runtime.submitted_tick);
    for (u32 draw = 1; draw < 32; ++draw) {
        f.cache->NoteWorkRecorded(false);
    }
    REQUIRE(Access::ReadDownloads(*f.cache) == 1);
    f.cache->NoteWorkRecorded(false);
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    REQUIRE(f.bytes[0x10010] == 3);
    // A draw writes it: the early download goes behind the next dispatch.
    auto& buffer = Access::Get(*f.cache, id);
    f.runtime.pending.push_back([&buffer] { std::fill_n(buffer.bytes.begin(), 0x100, u8{4}); });
    Access::MarkWritten(*f.cache, id, 0x20000, 0x100);
    f.cache->NoteWorkRecorded(false);
    REQUIRE(f.runtime.queued_host_reads == 1);
    f.cache->NoteWorkRecorded(true);
    REQUIRE(f.runtime.queued_host_reads == 2);
    f.runtime.Complete(f.runtime.submitted_tick);
    f.cache->NoteWorkRecorded(true);
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    REQUIRE(f.bytes[0x10010] == 4);
    REQUIRE(ReadWord(f, 0x20010).preemtive);
}

TEST_CASE("Early downloads stop at MaxPendingEarlyDownloads on their way", "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x30000);
    // 9 pages, each read after two writes.
    for (u8 frame = 1; frame <= 2; ++frame) {
        for (DAddr page = 0x20000; page < 0x29000; page += 0x1000) {
            WriteByDispatch(f, id, page, 0x100, frame);
            ReadWord(f, page);
        }
    }
    // Writes to the first 8 before the host GPU ran any copy, as many as may be on their way.
    const u32 max_pending = Access::MaxPendingEarlyDownloads();
    const u32 rounds = max_pending / 8;
    REQUIRE(rounds * 8 == max_pending);
    REQUIRE(rounds <= Access::MaxUnreadWrites());
    REQUIRE(max_pending * u64{0x1000} < Access::EarlyBytesPerFrame());
    for (u32 round = 0; round < rounds; ++round) {
        for (DAddr page = 0x20000; page < 0x28000; page += 0x1000) {
            WriteByDispatch(f, id, page, 0x100, static_cast<u8>(3 + round));
        }
    }
    // The 9th page's write gets none: its read flushes.
    WriteByDispatch(f, id, 0x28000, 0x100, static_cast<u8>(3 + rounds));
    REQUIRE(f.runtime.queued_host_reads == max_pending);
    REQUIRE(Access::ReadDownloads(*f.cache) == max_pending);
    const auto last = ReadWord(f, 0x28010);
    REQUIRE_FALSE(last.preemtive);
    REQUIRE_FALSE(last.in_flight);
    REQUIRE(f.bytes[0x18010] == static_cast<u8>(3 + rounds));
    REQUIRE(f.bytes[0x10010] == static_cast<u8>(3 + rounds - 1));
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    REQUIRE_FALSE(Access::Pending(*f.cache, 0x20000, 0x21000));
}

TEST_CASE("Early downloads stop at EarlyBytesPerFrame a frame", "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x1000, frame);
        ReadWord(f, 0x20010);
    }
    // A whole page each, read once the host GPU ran it, up to the frame's bytes.
    const u32 writes = static_cast<u32>(Access::EarlyBytesPerFrame() / 0x1000);
    for (u32 write = 0; write < writes; ++write) {
        WriteByDispatch(f, id, 0x20000, 0x1000, static_cast<u8>(write));
        f.runtime.Complete(f.runtime.submitted_tick);
        REQUIRE(ReadWord(f, 0x20010).preemtive);
    }
    REQUIRE(f.runtime.queued_host_reads == writes);
    // The frame's later writes leave their reads to flush.
    WriteByDispatch(f, id, 0x20000, 0x1000, 0xab);
    REQUIRE(f.runtime.queued_host_reads == writes);
    const auto area = ReadWord(f, 0x20010);
    REQUIRE_FALSE(area.preemtive);
    REQUIRE_FALSE(area.in_flight);
    REQUIRE(f.bytes[0x10010] == 0xab);
    REQUIRE(f.bytes[0x10fff] == 0xab);
}

TEST_CASE("Read download check compares what early downloads brought with a synchronous flush",
          "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    Access::CheckEveryRead(*f.cache);
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x100, frame);
        ReadWord(f, 0x20010);
    }
    const auto& checks = Access::ReadChecks(*f.cache);
    const u64 compared = checks.compared;
    // In guest memory before the read: the read flushes, and compares them as they landed.
    WriteByDispatch(f, id, 0x20000, 0x100, 3);
    f.runtime.Complete(f.runtime.submitted_tick);
    f.cache->NoteWorkRecorded(true);
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    REQUIRE(f.bytes[0x10010] == 3);
    REQUIRE_FALSE(ReadWord(f, 0x20010).preemtive);
    // The early download's own check and the read's.
    REQUIRE(checks.compared - compared == 0x200);
    // On its way at the read: compared as it lands.
    WriteByDispatch(f, id, 0x20000, 0x100, 4);
    REQUIRE_FALSE(ReadWord(f, 0x20010).preemtive);
    REQUIRE(f.bytes[0x10010] == 4);
    REQUIRE(checks.compared - compared == 0x400);
    REQUIRE(checks.mismatched == 0);
    REQUIRE(checks.uncovered == 0);
    REQUIRE(checks.rewritten == 0);
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    REQUIRE_FALSE(Access::Pending(*f.cache, 0x20000, 0x1000));
}

TEST_CASE("Read download check finds early downloaded bytes the GPU changed unrecorded",
          "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    Access::CheckEveryRead(*f.cache);
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x100, frame);
        ReadWord(f, 0x20010);
    }
    WriteByDispatch(f, id, 0x20000, 0x100, 3);
    f.runtime.Complete(f.runtime.submitted_tick);
    f.cache->NoteWorkRecorded(true);
    // A GPU write into the landed bytes that nothing records: a synchronous flush at the read
    // would bring it.
    f.runtime.pending.push_back(
        [&buffer] { std::fill_n(buffer.bytes.begin() + 0x40, 0x10, u8{0x56}); });
    // The guest writes others: newer values, not compared.
    std::memset(f.bytes + 0x10080, 0xee, 0x8);
    ReadWord(f, 0x20010);
    REQUIRE(f.bytes[0x10040] == 3);
    REQUIRE(Access::ReadChecks(*f.cache).mismatched == 0x10);
    REQUIRE(Access::ReadChecks(*f.cache).rewritten == 0x8);
    REQUIRE(Access::ReadChecks(*f.cache).uncovered == 0);
    // Compared once: a later read finds nothing an early download brought since.
    const u64 compared = Access::ReadChecks(*f.cache).compared;
    REQUIRE(ReadWord(f, 0x20010).preemtive);
    REQUIRE(Access::ReadChecks(*f.cache).compared == compared);
}

namespace {
/// Last frame's values of 16 bytes the guest CPU writes each frame (the GPU's copy), and this
/// frame's: three bytes of each word differ, the last word's top two don't.
constexpr std::array<u8, 16> OldGuestValue{0x68, 0x34, 0x12, 0x3f, 0x8d, 0x11, 0x47, 0xbe,
                                           0x20, 0x55, 0x20, 0x41, 0x73, 0x0c, 0x40, 0x3f};
constexpr std::array<u8, 16> NewGuestValue{0xcd, 0x9a, 0x15, 0x3f, 0x95, 0x02, 0x49, 0xbe,
                                           0x4b, 0x13, 0x22, 0x41, 0x54, 0xe6, 0x40, 0x3f};

/// Guest CPU writes into GPU-written memory, as Core::Memory's HandleRasterizerWrite makes them
/// on any core: collected (GPUDirtyMemoryManager::Collect, in 64-byte blocks), then stored once
/// no download landing under them looked at the collected writes before.
class GuestCpuWrites {
public:
    explicit GuestCpuWrites(Cache& cache_) : cache{cache_} {
        cache.SetPendingCpuWrites([this](const std::function<void(DAddr, size_t)>& callback) {
            {
                std::scoped_lock lock{mutex};
                for (const auto& [address, size] : collected) {
                    callback(address, size);
                }
            }
            if (on_look) {
                on_look(++looks);
            }
        });
    }
    ~GuestCpuWrites() {
        cache.SetPendingCpuWrites({});
    }

    void Write(u8* guest, DAddr address, std::span<const u8> value) {
        const DAddr first = Common::AlignDown(address, 64);
        {
            std::scoped_lock lock{mutex};
            collected.emplace_back(first, Common::AlignUp(address + value.size(), 64) - first);
        }
        VideoCore::DownloadLanding::Await(address, value.size());
        std::memcpy(guest, value.data(), value.size());
    }

    /// GPU::InvalidateGPUCache: the collected writes are applied.
    void Apply() {
        std::vector<std::pair<DAddr, u64>> applied;
        {
            std::scoped_lock lock{mutex};
            applied.swap(collected);
        }
        cache.ClaimCpuWrites(applied);
    }

    /// Called after the buffer cache's n-th look at the collected writes.
    std::function<void(int)> on_look;
    int looks{};

private:
    Cache& cache;
    std::mutex mutex;
    std::vector<std::pair<DAddr, u64>> collected;
};

/// Another core writes NewGuestValue at `address` right after the buffer cache's `at`-th look at
/// the collected writes: the look returns once the write is stored or waits for a landing.
class RacingGuestWrite {
public:
    RacingGuestWrite(Fixture& f, GuestCpuWrites& writes_, DAddr address_, int at)
        : writes{writes_}, guest{f.bytes + (address_ - 0x10000)}, address{address_} {
        writes.looks = 0;
        writes.on_look = [this, at](int look) {
            if (look != at) {
                return;
            }
            const u64 waits = VideoCore::DownloadLanding::Waits();
            go.store(true);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
            while (!stored.load() && VideoCore::DownloadLanding::Waits() == waits &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
            }
        };
        thread = std::thread([this] {
            while (!go.load() && !quit.load()) {
                std::this_thread::yield();
            }
            if (go.load()) {
                writes.Write(guest, address, NewGuestValue);
                stored.store(true);
            }
        });
    }
    ~RacingGuestWrite() {
        quit.store(true);
        thread.join();
        writes.on_look = {};
    }

    /// Whether the write was stored, waiting up to 5 s for it.
    bool Stored() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (go.load() && !stored.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        return stored.load();
    }

private:
    GuestCpuWrites& writes;
    u8* guest;
    DAddr address;
    std::atomic<bool> go{};
    std::atomic<bool> stored{};
    std::atomic<bool> quit{};
    std::thread thread;
};

/// The buffer at 0x20000, its first page written by a dispatch (the whole storage binding counts)
/// and read back, with OldGuestValue at 0x20a20 in the GPU's copy and in guest memory.
VideoCommon::BufferId GuestWrittenPage(Fixture& f) {
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    std::ranges::fill(buffer.bytes, 0x12);
    std::ranges::copy(OldGuestValue, buffer.bytes.begin() + 0xa20);
    std::ranges::copy(OldGuestValue, f.bytes + 0x10a20);
    Access::MarkWritten(*f.cache, id, 0x20000, 0x1000);
    return id;
}

bool GuestHolds(const Fixture& f, DAddr address, std::span<const u8> value) {
    return std::equal(value.begin(), value.end(), f.bytes + (address - 0x10000));
}
} // namespace

TEST_CASE("A guest write stored while a read download lands keeps its bytes", "[buffer_ports]") {
    Fixture f;
    GuestWrittenPage(f);
    Access::CheckEveryRead(*f.cache);
    GuestCpuWrites writes{*f.cache};
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    const u64 waits = VideoCore::DownloadLanding::Waits();
    {
        // Collected right after the landing looked at the collected writes.
        RacingGuestWrite race{f, writes, 0x20a20, 1};
        f.cache->FinishReadDownloads(0x20000, 0x1000);
        REQUIRE(race.Stored());
    }
    REQUIRE(GuestHolds(f, 0x20a20, NewGuestValue));
    REQUIRE(f.bytes[0x10a1f] == 0x12);
    REQUIRE(f.bytes[0x10a30] == 0x12);
    // It waited for the landing to end.
    REQUIRE(VideoCore::DownloadLanding::Waits() > waits);
    REQUIRE(Access::ReadChecks(*f.cache).checked == 1);
    REQUIRE(Access::ReadChecks(*f.cache).mismatched == 0);
}

TEST_CASE("A write racing an adjacent download keeps its bytes",
          "[buffer_ports][read_runs]") {
    Fixture f;
    f.cache->SetReadRunPageFilter([](DAddr, u64) { return true; });
    const auto id = GuestWrittenPage(f);
    auto& buffer = Access::Get(*f.cache, id);
    std::ranges::copy(OldGuestValue, buffer.bytes.begin() + 0x1a20);
    std::ranges::copy(OldGuestValue, f.bytes + 0x11a20);
    Access::MarkWritten(*f.cache, id, 0x21000, 0x1000);
    GuestCpuWrites writes{*f.cache};
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    REQUIRE(Access::HasSpeculativeRead(*f.cache, 0x21010));
    SECTION("the write is pending when the landing starts") {
        writes.Write(f.bytes + 0x11a20, 0x21a20, NewGuestValue);
        f.cache->FinishReadDownloads(0x20000, 0x1000);
    }
    SECTION("the write was already applied") {
        writes.Write(f.bytes + 0x11a20, 0x21a20, NewGuestValue);
        writes.Apply();
        f.cache->FinishReadDownloads(0x20000, 0x1000);
    }
    SECTION("the write is collected after the landing checked pending writes") {
        const u64 waits = VideoCore::DownloadLanding::Waits();
        RacingGuestWrite race{f, writes, 0x21a20, 1};
        f.cache->FinishReadDownloads(0x20000, 0x1000);
        REQUIRE(race.Stored());
        REQUIRE(VideoCore::DownloadLanding::Waits() > waits);
    }
    REQUIRE(GuestHolds(f, 0x21a20, NewGuestValue));
    REQUIRE(f.bytes[0x11000] == 0x12);
    REQUIRE(f.bytes[0x11a40] == 0x12);
    REQUIRE(f.runtime.host_read_waits == 1);
}

TEST_CASE("An adjacent staged page that becomes CPU-dirty is not downloaded",
          "[buffer_ports][read_runs]") {
    Fixture f;
    f.cache->SetReadRunPageFilter([](DAddr, u64) { return true; });
    const auto id = GuestWrittenPage(f);
    Access::MarkWritten(*f.cache, id, 0x21000, 0x80);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    REQUIRE(Access::HasSpeculativeRead(*f.cache, 0x21010));
    f.runtime.before_completion = [&] { f.cache->WriteMemory(0x21080, 4); };
    f.cache->FinishReadDownloads(0x20000, 0x1000);
    REQUIRE(f.bytes[0x10000] == 0x12);
    REQUIRE(f.bytes[0x11000] == 0);
    REQUIRE(f.cache->IsRegionGpuModified(0x21000, 0x80));
    REQUIRE_FALSE(f.cache->GetFlushArea(0x21010, 4)->in_flight);
}

TEST_CASE("A second reader queues its own copy over a speculative download",
          "[buffer_ports][read_runs]") {
    Fixture f;
    const bool cpu_write = GENERATE(false, true);
    f.cache->SetReadRunPageFilter([](DAddr, u64) { return true; });
    const auto id = GuestWrittenPage(f);
    Access::MarkWritten(*f.cache, id, 0x21000, 0x80);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    REQUIRE(Access::HasSpeculativeRead(*f.cache, 0x21010));
    if (cpu_write) {
        f.runtime.before_completion = [&] {
            f.cache->WriteMemory(0x21080, 4);
            f.bytes[0x11080] = 0x93;
        };
    }
    const auto area = ReadWord(f, 0x21010);
    REQUIRE_FALSE(area.preemtive);
    REQUIRE_FALSE(area.in_flight);
    REQUIRE(f.runtime.host_read_barriers == 2);
    REQUIRE(f.runtime.host_read_waits == 1);
    REQUIRE(f.bytes[0x10010] == 0x12);
    REQUIRE(f.bytes[0x11010] == 0x12);
    REQUIRE(f.bytes[0x11080] == (cpu_write ? 0x93 : 0));
}

TEST_CASE("A new GPU write supersedes an adjacent staged copy",
          "[buffer_ports][read_runs]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    f.cache->SetReadRunPageFilter([](DAddr, u64) { return true; });
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    WriteByDispatch(f, id, 0x20000, 0x80, 1);
    WriteByDispatch(f, id, 0x21000, 0x80, 2);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    REQUIRE(Access::HasSpeculativeRead(*f.cache, 0x21010));
    WriteByDispatch(f, id, 0x21000, 0x80, 3);
    f.cache->FinishReadDownloads(0x20000, 0x1000);
    REQUIRE(f.bytes[0x10010] == 1);
    REQUIRE(f.cache->IsRegionGpuModified(0x21000, 0x80));
    REQUIRE_FALSE(ReadWord(f, 0x21010).preemtive);
    REQUIRE(f.bytes[0x11010] == 3);
    REQUIRE(f.runtime.host_read_waits == 2);
}

TEST_CASE("Read download check leaves out a guest write stored while it compares",
          "[buffer_ports]") {
    Fixture f;
    GuestWrittenPage(f);
    Access::CheckEveryRead(*f.cache);
    GuestCpuWrites writes{*f.cache};
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    {
        // The download is in guest memory: collected right after the check looked at the
        // collected writes, before it reads guest memory.
        RacingGuestWrite race{f, writes, 0x20a20, 2};
        f.cache->FinishReadDownloads(0x20000, 0x1000);
        REQUIRE(race.Stored());
    }
    REQUIRE(GuestHolds(f, 0x20a20, NewGuestValue));
    REQUIRE(Access::ReadChecks(*f.cache).checked == 1);
    REQUIRE(Access::ReadChecks(*f.cache).mismatched == 0);
}

TEST_CASE("An early download landed at a draw keeps a guest write stored meanwhile",
          "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    Access::CheckEveryRead(*f.cache);
    GuestCpuWrites writes{*f.cache};
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x1000, frame);
        ReadWord(f, 0x20010);
    }
    // The next write gets its early download. The host GPU runs it, and the GPU thread lands it
    // at a draw while another core writes into the page.
    WriteByDispatch(f, id, 0x20000, 0x1000, 3);
    std::ranges::copy(OldGuestValue, buffer.bytes.begin() + 0xa20);
    f.runtime.Complete(f.runtime.submitted_tick);
    REQUIRE(Access::ReadDownloads(*f.cache) == 1);
    {
        RacingGuestWrite race{f, writes, 0x20a20, 1};
        for (u32 draw = 0; draw < 32; ++draw) {
            f.cache->NoteWorkRecorded(false);
        }
        REQUIRE(Access::ReadDownloads(*f.cache) == 0);
        REQUIRE(race.Stored());
    }
    REQUIRE(GuestHolds(f, 0x20a20, NewGuestValue));
    REQUIRE(f.bytes[0x10a1f] == 3);
    REQUIRE(f.bytes[0x10a30] == 3);
    REQUIRE(Access::ReadChecks(*f.cache).mismatched == 0);
}

TEST_CASE("Synchronous downloads keep guest writes collected while they wait for the host GPU",
          "[buffer_ports]") {
    Fixture f;
    const bool mapped = GENERATE(false, true);
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000, mapped);
    std::ranges::fill(Access::Get(*f.cache, id).bytes, 0x12);
    GuestCpuWrites writes{*f.cache};
    // Collected and stored while the GPU thread waits for the host GPU's copies.
    f.runtime.before_completion = [&] {
        f.runtime.before_completion = {};
        writes.Write(f.bytes + 0x10100, 0x20100, NewGuestValue);
    };
    Access::Dirty(*f.cache, 0x20000, 0x2000);
    const std::array<std::pair<DAddr, u64>, 1> ranges{{{0x20000, 0x2000}}};
    Access::Download(*f.cache, ranges);
    REQUIRE(GuestHolds(f, 0x20100, NewGuestValue));
    REQUIRE(f.bytes[0x100ff] == 0x12);
    REQUIRE(f.bytes[0x10140] == 0x12);
    // The same through DownloadMemory, one buffer at a time.
    writes.Apply();
    f.runtime.before_completion = [&] {
        f.runtime.before_completion = {};
        writes.Write(f.bytes + 0x10200, 0x20200, NewGuestValue);
    };
    Access::Dirty(*f.cache, 0x20000, 0x2000);
    f.cache->DownloadMemory(0x20000, 0x2000);
    REQUIRE(GuestHolds(f, 0x20200, NewGuestValue));
    REQUIRE(f.bytes[0x101ff] == 0x12);
    REQUIRE(f.bytes[0x10240] == 0x12);
}

TEST_CASE("Guest writes racing read downloads keep their bytes", "[buffer_ports]") {
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    Access::CheckEveryRead(*f.cache);
    GuestCpuWrites writes{*f.cache};
    u32 seed = 1234;
    const auto next_delay = [&seed] {
        seed = seed * 1103515245 + 12345;
        return (seed >> 8) % 4000;
    };
    const auto spin = [](u32 iterations) {
        for (volatile u32 i = 0; i < iterations; i = i + 1) {
        }
    };
    int lost = 0;
    for (int iteration = 0; iteration < 2000; ++iteration) {
        // The guest's earlier writes are applied, then a dispatch writes the page: 16 of its bytes
        // hold the GPU's value until the guest writes this round's from another core.
        writes.Apply();
        std::array<u8, 16> gpu_value;
        gpu_value.fill(static_cast<u8>(iteration * 2 + 1));
        std::array<u8, 16> cpu_value;
        cpu_value.fill(static_cast<u8>(iteration * 2 + 2));
        std::ranges::copy(gpu_value, buffer.bytes.begin() + 0xa20);
        Access::MarkWritten(*f.cache, id, 0x20000, 0x1000);
        f.cache->DownloadMemoryForRead(0x20000, 0x1000);
        const u32 writer_delay = next_delay();
        const u32 reader_delay = next_delay();
        std::thread writer{[&] {
            spin(writer_delay);
            writes.Write(f.bytes + 0x10a20, 0x20a20, cpu_value);
        }};
        spin(reader_delay);
        f.cache->FinishReadDownloads(0x20000, 0x1000);
        writer.join();
        lost += GuestHolds(f, 0x20a20, cpu_value) ? 0 : 1;
    }
    REQUIRE(lost == 0);
    REQUIRE(Access::ReadChecks(*f.cache).mismatched == 0);
    REQUIRE(Access::ReadChecks(*f.cache).uncovered == 0);
}

TEST_CASE("Read download check leaves out early downloaded bytes the guest wrote since",
          "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    Access::CheckEveryRead(*f.cache);
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x100, frame);
        ReadWord(f, 0x20010);
    }
    WriteByDispatch(f, id, 0x20000, 0x100, 3);
    f.runtime.Complete(f.runtime.submitted_tick);
    f.cache->NoteWorkRecorded(true);
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    // The guest writes 16 of the landed bytes, as GPU::InvalidateGPUCache applies it, and a draw
    // uploads them. Then it writes the landed value back, which no upload has taken yet.
    const std::array<std::pair<DAddr, u64>, 1> written{{{0x20040, 0x10}}};
    const auto guest_write = [&](u8 value) {
        std::memset(f.bytes + 0x10040, value, 0x10);
        f.cache->ClaimCpuWrites(written);
        f.cache->WriteMemory(0x20040, 0x10);
    };
    guest_write(0xee);
    Access::Upload(*f.cache, id, 0x20000, 0x1000);
    REQUIRE(buffer.bytes[0x40] == 0xee);
    guest_write(3);
    // A synchronous flush at the read leaves them to the guest, as the other landed bytes are
    // what it would bring.
    REQUIRE_FALSE(ReadWord(f, 0x20010).preemtive);
    REQUIRE(f.bytes[0x10040] == 3);
    REQUIRE(f.bytes[0x10010] == 3);
    REQUIRE(Access::ReadChecks(*f.cache).compared != 0);
    REQUIRE(Access::ReadChecks(*f.cache).mismatched == 0);
    REQUIRE(Access::ReadChecks(*f.cache).uncovered == 0);
}

TEST_CASE("Read download check leaves out a guest write an earlier read's landing kept",
          "[buffer_ports]") {
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    std::ranges::fill(Access::Get(*f.cache, id).bytes, 0x12);
    Access::CheckEveryRead(*f.cache);
    GuestCpuWrites writes{*f.cache};
    // A read's download, then a read whose bytes it brings: that read's check copy comes alone,
    // in the next submission.
    Access::MarkWritten(*f.cache, id, 0x20000, 0x100);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    REQUIRE(Access::ReadDownloads(*f.cache) == 2);
    REQUIRE(Access::ReadChecks(*f.cache).alone_recorded == 1);
    // The guest writes into those bytes. The first download lands at a fence and keeps the
    // write, collected and not yet applied; then the write is applied, before the second lands.
    writes.Write(f.bytes + 0x10040, 0x20040, NewGuestValue);
    f.runtime.Complete(f.runtime.submitted_tick - 1);
    f.cache->PopAsyncFlushes();
    REQUIRE(Access::ReadDownloads(*f.cache) == 1);
    writes.Apply();
    f.cache->WriteMemory(0x20040, 0x40);
    f.cache->FinishReadDownloads(0x20000, 0x1000);
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    REQUIRE(GuestHolds(f, 0x20040, NewGuestValue));
    REQUIRE(f.bytes[0x1003f] == 0x12);
    REQUIRE(f.bytes[0x10080] == 0x12);
    REQUIRE(Access::ReadChecks(*f.cache).checked == 2);
    REQUIRE(Access::ReadChecks(*f.cache).mismatched == 0);
    REQUIRE(Access::ReadChecks(*f.cache).uncovered == 0);
}

TEST_CASE("Read download check leaves out early downloaded bytes a query result copy replaced",
          "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    Access::CheckEveryRead(*f.cache);
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x100, frame);
        ReadWord(f, 0x20010);
    }
    WriteByDispatch(f, id, 0x20000, 0x100, 3);
    f.runtime.Complete(f.runtime.submitted_tick);
    f.cache->NoteWorkRecorded(true);
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    // A query result copied into landed bytes on the GPU (SyncValues), which the buffer cache
    // hears of only as outdating downloads. The query cache writes guest memory after this read,
    // and a synchronous flush at the read leaves guest memory as it is.
    f.runtime.pending.push_back(
        [&buffer] { std::fill_n(buffer.bytes.begin() + 0x40, 8, u8{0x56}); });
    f.cache->OutdateReadDownloads(0x20040, 8);
    REQUIRE_FALSE(ReadWord(f, 0x20010).preemtive);
    REQUIRE(buffer.bytes[0x40] == 0x56);
    REQUIRE(f.bytes[0x10040] == 3);
    REQUIRE(f.bytes[0x10048] == 3);
    REQUIRE(Access::ReadChecks(*f.cache).compared != 0);
    REQUIRE(Access::ReadChecks(*f.cache).mismatched == 0);
    REQUIRE(Access::ReadChecks(*f.cache).uncovered == 0);
}

TEST_CASE("Read download check leaves out early downloaded bytes an upload replaced",
          "[buffer_ports]") {
    Fixture f;
    const Nx2TitleScope nx2_title;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    Access::CheckEveryRead(*f.cache);
    for (u8 frame = 1; frame <= 2; ++frame) {
        WriteByDispatch(f, id, 0x20000, 0x100, frame);
        ReadWord(f, 0x20010);
    }
    WriteByDispatch(f, id, 0x20000, 0x100, 3);
    f.runtime.Complete(f.runtime.submitted_tick);
    f.cache->NoteWorkRecorded(true);
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    // The guest writes 16 of the landed bytes where the buffer cache doesn't hear of it, and a
    // draw uploads them. Then it writes the landed value back, which no upload has taken yet.
    std::memset(f.bytes + 0x10040, 0xee, 0x10);
    Access::MarkCpuModified(*f.cache, 0x20040, 0x10);
    Access::Upload(*f.cache, id, 0x20000, 0x1000);
    REQUIRE(buffer.bytes[0x40] == 0xee);
    std::memset(f.bytes + 0x10040, 3, 0x10);
    // A synchronous flush at the read leaves them to the guest: they are not GPU-modified.
    REQUIRE_FALSE(ReadWord(f, 0x20010).preemtive);
    REQUIRE(f.bytes[0x10040] == 3);
    REQUIRE(f.bytes[0x10010] == 3);
    REQUIRE(Access::ReadChecks(*f.cache).compared != 0);
    REQUIRE(Access::ReadChecks(*f.cache).mismatched == 0);
    REQUIRE(Access::ReadChecks(*f.cache).uncovered == 0);
}

TEST_CASE("EDEN_NX2_READ_CHECK values select how many read downloads are checked",
          "[buffer_ports]") {
    using VideoCore::AsyncReadback::ParseReadCheck;
    REQUIRE(ParseReadCheck(nullptr) == 0);
    REQUIRE(ParseReadCheck("") == 0);
    REQUIRE(ParseReadCheck("0") == 0);
    REQUIRE(ParseReadCheck("1") == 1);
    REQUIRE(ParseReadCheck("16") == 16);
}

TEST_CASE("EDEN_NX2_READ_CHECK=1 compares every read download", "[buffer_ports]") {
    Fixture f;
    const ReadCheckScope check{1};
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    std::ranges::fill(Access::Get(*f.cache, id).bytes, 0x12);
    for (u32 read = 1; read <= 3; ++read) {
        Access::MarkWritten(*f.cache, id, 0x20000, 0x100);
        f.cache->DownloadMemoryForRead(0x20000, 0x1000);
        f.cache->FinishReadDownloads(0x20000, 0x1000);
        REQUIRE(Access::ReadChecks(*f.cache).checked == read);
    }
    REQUIRE(Access::ReadChecks(*f.cache).compared == 0x300);
    REQUIRE(Access::ReadChecks(*f.cache).mismatched == 0);
    REQUIRE(Access::ReadChecks(*f.cache).uncovered == 0);
}

namespace {
/// Two read downloads, and a GPU write nothing records into the first one's bytes: the second
/// download's check finds 0x10 bytes outdated once both land.
VideoCommon::BufferId OutdatedReadDownloads(Fixture& f) {
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    auto& buffer = Access::Get(*f.cache, id);
    std::ranges::fill(buffer.bytes, 0x12);
    Access::MarkWritten(*f.cache, id, 0x20000, 0x100);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    f.runtime.pending.push_back(
        [&buffer] { std::fill_n(buffer.bytes.begin() + 0x40, 0x10, u8{0x56}); });
    Access::MarkWritten(*f.cache, id, 0x20800, 0x10);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    return id;
}

/// The guest thread whose read waits for its downloads (GPU::OnCPURead).
struct ReadingThreadScope {
    ReadingThreadScope() {
        VideoCore::AsyncReadback::t_reading = true;
    }
    ~ReadingThreadScope() {
        VideoCore::AsyncReadback::t_reading = false;
    }
};

u64 MismatchedBy(Fixture& f, VideoCore::AsyncReadback::Landing landing) {
    return Access::ReadChecks(*f.cache).mismatched_by_landing[static_cast<size_t>(landing)];
}
} // namespace

TEST_CASE("The read check names who wrote a differing download to guest memory",
          "[buffer_ports]") {
    using VideoCore::AsyncReadback::Landing;
    Fixture f;
    const ReadCheckScope check{1};
    OutdatedReadDownloads(f);
    SECTION("the reading thread") {
        const ReadingThreadScope reading;
        f.cache->FinishReadDownloads(0x20000, 0x1000);
        REQUIRE(MismatchedBy(f, Landing::Reader) == 0x10);
    }
    SECTION("a write to guest memory from the GPU's side") {
        f.cache->FinishReadDownloads(0x20800, 4);
        REQUIRE(MismatchedBy(f, Landing::GpuSideWrite) == 0x10);
    }
    SECTION("the next read download, once the host GPU ran them") {
        f.runtime.Complete(f.runtime.submitted_tick);
        f.cache->DownloadMemoryForRead(0x30000, 0x1000);
        REQUIRE(MismatchedBy(f, Landing::Completed) == 0x10);
    }
    REQUIRE(Access::ReadDownloads(*f.cache) == 0);
    REQUIRE(Access::ReadChecks(*f.cache).checked == 2);
    REQUIRE(Access::ReadChecks(*f.cache).mismatched == 0x10);
}

TEST_CASE("Async read-back counts the reading thread's and the GPU side's waits apart",
          "[buffer_ports]") {
    auto& counters = VideoCore::AsyncReadback::g_counters;
    Fixture f;
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    const u64 reader_waits = counters.reader_waits.load();
    const u64 gpu_side_waits = counters.gpu_side_waits.load();
    // The reading thread waits for a download the host GPU hasn't run.
    Access::MarkWritten(*f.cache, id, 0x20000, 0x100);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    {
        const ReadingThreadScope reading;
        f.cache->FinishReadDownloads(0x20000, 0x1000);
    }
    REQUIRE(counters.reader_waits.load() - reader_waits == 1);
    REQUIRE(counters.gpu_side_waits.load() == gpu_side_waits);
    // A semaphore release over one falls back to a host GPU wait on the GPU's side.
    Access::MarkWritten(*f.cache, id, 0x20000, 0x100);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    f.cache->FinishReadDownloads(0x20040, 4);
    REQUIRE(counters.gpu_side_waits.load() - gpu_side_waits == 1);
    // Run by the host GPU before the read: nothing waits.
    Access::MarkWritten(*f.cache, id, 0x20000, 0x100);
    f.cache->DownloadMemoryForRead(0x20000, 0x1000);
    f.runtime.Complete(f.runtime.submitted_tick);
    {
        const ReadingThreadScope reading;
        f.cache->FinishReadDownloads(0x20000, 0x1000);
    }
    REQUIRE(counters.reader_waits.load() - reader_waits == 1);
    REQUIRE(counters.gpu_side_waits.load() - gpu_side_waits == 1);
    REQUIRE(f.runtime.host_read_waits == 2);
}

TEST_CASE("Deleting a buffer clears its id from every channel's bindings", "[buffer_ports]") {
    struct ChannelsFixture : Fixture {
        ChannelsFixture() {
            for (auto* state : {&first, &second}) {
                state->memory_manager = &*memory;
                state->payload.emplace(system, *memory, *state);
                cache->CreateChannel(*state);
            }
        }
        ~ChannelsFixture() {
            cache.reset();
        }
        Tegra::Control::ChannelState first{0};
        Tegra::Control::ChannelState second{1};
    } f;
    namespace Dirty = VideoCommon::Dirty;
    const auto id = Access::Add(*f.cache, 0x10000, 0x10000);
    const VideoCommon::Binding bound{.device_addr = 0x10800, .size = 0x100, .buffer_id = id};
    auto& current = Access::Channel(*f.cache, 0);
    auto& other = Access::Channel(*f.cache, 1);
    current.uniform_buffers[0][0] = bound;
    other.index_buffer = bound;
    other.vertex_buffers[2] = bound;
    other.uniform_buffers[0][0] = bound;
    other.storage_buffers[4][1] = bound;
    other.transform_feedback_buffers[3] = bound;
    other.indirect_buffer_binding = bound;
    other.compute_uniform_buffers[5] = bound;
    other.enabled_uniform_buffer_masks[0] = 1;
    auto& flags = other.maxwell3d.dirty.flags;
    flags.reset();

    // Deleted while channel 0 is current; the next buffer takes its slot.
    f.cache->BindToChannel(0);
    Access::Delete(*f.cache, id);
    REQUIRE(Access::Add(*f.cache, 0x30000, 0x10000) == id);

    REQUIRE(!current.uniform_buffers[0][0].buffer_id);
    for (const auto* binding :
         {&other.index_buffer, &other.vertex_buffers[2], &other.uniform_buffers[0][0],
          &other.storage_buffers[4][1], &other.transform_feedback_buffers[3],
          &other.indirect_buffer_binding, &other.compute_uniform_buffers[5]}) {
        REQUIRE(!binding->buffer_id);
        REQUIRE(binding->device_addr == 0x10800);
    }
    REQUIRE(flags[Dirty::IndexBuffer]);
    REQUIRE(flags[Dirty::VertexBuffers]);
    REQUIRE(flags[Dirty::VertexBuffer0 + 2]);
    REQUIRE(!flags[Dirty::VertexBuffer0 + 1]);

    // Channel 1's next draw resolves its uniform buffer again, to a buffer that holds the range.
    f.cache->BindToChannel(1);
    Access::UpdateUniforms(*f.cache, 0);
    const auto resolved = other.uniform_buffers[0][0].buffer_id;
    REQUIRE(resolved);
    REQUIRE(resolved != VideoCommon::NULL_BUFFER_ID);
    REQUIRE(resolved != id);
    REQUIRE(Access::Get(*f.cache, resolved).IsInBounds(0x10800, 0x100));
}

TEST_CASE("The inline index buffer is unregistered when it is deleted or outgrown",
          "[buffer_ports]") {
    struct ChannelFixture : Fixture {
        ChannelFixture() {
            state.memory_manager = &*memory;
            state.payload.emplace(system, *memory, state);
            cache->CreateChannel(state);
            cache->BindToChannel(0);
        }
        ~ChannelFixture() {
            cache.reset();
        }
        Tegra::Control::ChannelState state{0};
    } f;
    auto& channel = Access::Channel(*f.cache, 0);
    auto& indexes = channel.maxwell3d.draw_manager.draw_state.inline_index_draw_indexes;
    const auto draw = [&](size_t size) {
        indexes.assign(size, 0);
        channel.maxwell3d.dirty.flags[VideoCommon::Dirty::IndexBuffer] = true;
        Access::UpdateIndex(*f.cache);
        REQUIRE(channel.index_buffer.buffer_id == Access::InlineIndexBuffer(*f.cache));
        return channel.index_buffer.buffer_id;
    };
    const u64 bytes{Access::BufferBytes(*f.cache)};

    // The collector deletes it once it goes unused; the next inline index draw makes a new one.
    Access::Delete(*f.cache, draw(0x10));
    REQUIRE(Access::InlineIndexBuffer(*f.cache) == VideoCommon::NULL_BUFFER_ID);
    REQUIRE(Access::BufferBytes(*f.cache) == bytes);

    // A larger draw replaces it, and the old one leaves the cache's accounting with it.
    draw(0x10);
    const auto large = draw(Access::CachingPageSize() + 1);
    REQUIRE(Access::Get(*f.cache, large).SizeBytes() > Access::CachingPageSize());
    Access::Delete(*f.cache, large);
    REQUIRE(Access::InlineIndexBuffer(*f.cache) == VideoCommon::NULL_BUFFER_ID);
    REQUIRE(Access::BufferBytes(*f.cache) == bytes);
}

TEST_CASE("Claimed CPU writes keep their bytes when an earlier one downloads their page",
          "[buffer_ports]") {
    Fixture f;
    // The download branch of WriteMemory: only the scheduler's owner downloads, and Switch 2
    // titles upload inline instead.
    const bool ampere = Tegra::g_nx2_ampere.exchange(false);
    const auto id = Access::Add(*f.cache, 0x20000, 0x10000);
    std::ranges::fill(Access::Get(*f.cache, id).bytes, 0x12);
    Access::Dirty(*f.cache, 0x20000, 0x1000);
    std::memset(f.bytes + 0x10100, 0xaa, 0x10);
    std::memset(f.bytes + 0x10800, 0xbb, 0x10);
    const std::array<std::pair<DAddr, u64>, 2> ranges{{{0x20100, 0x10}, {0x20800, 0x10}}};
    // A thread of its own, so marking it the GPU thread doesn't carry over to other tests.
    std::thread{[&] {
        VideoCommon::GpuSplit::MarkGpuThread();
        f.cache->ClaimCpuWrites(ranges);
        for (const auto& [address, size] : ranges) {
            f.cache->WriteMemory(address, size);
        }
        // The count of GPU threads is global: left at 1, later tests saw a GPU thread run.
        VideoCommon::GpuSplit::UnmarkGpuThread();
    }}.join();
    Tegra::g_nx2_ampere.store(ampere);
    REQUIRE(f.bytes[0x10000] == 0x12);
    REQUIRE(f.bytes[0x10100] == 0xaa);
    REQUIRE(f.bytes[0x10800] == 0xbb);
    REQUIRE(f.bytes[0x1080f] == 0xbb);
    REQUIRE(f.bytes[0x10810] == 0x12);
}

namespace {
/// Command list page 0x18000 (GPU 0x108000) of KeepFixture's buffer, read from its copies as the
/// split's front reads them (DmaPusher::ReadGpuWrittenCommands).
struct ListPageFixture : KeepFixture {
    static constexpr DAddr Page = 0x18000;
    static constexpr GPUVAddr PageGpu = 0x108000;

    ListPageFixture() : KeepFixture{nullptr} {
        Draw(nullptr); // Binds the channel DMACopy and DMAClear use.
        Tegra::Nx2MarkCommandListPage(Page);
    }
    /// Collects the page writes of a dispatch or DMA operation and has the host GPU make the
    /// copies taken after it, as the rasterizer does.
    template <typename Func>
    void Work(Func&& func) {
        cache->Nx2CollectListCopies(true);
        func();
        if (cache->Nx2CopyListPages(runtime.CurrentTick())) {
            runtime.Complete(runtime.SubmitForHostRead());
        }
        cache->Nx2CollectListCopies(false);
    }
    /// A dispatch that writes `value` over [address, address + size).
    void Dispatch(DAddr address, u32 size, u8 value) {
        Work([&] {
            auto& buffer = Access::Get(*cache, id);
            runtime.pending.push_back([&buffer, address, size, value] {
                std::fill_n(buffer.bytes.begin() + static_cast<std::ptrdiff_t>(address - 0x10000),
                            size, value);
            });
            Access::GpuWrite(*cache, id, address, size);
        });
    }
    /// Whether the front reads [address, address + 0x20) from a copy that holds `value`.
    bool CopyHolds(DAddr address, u8 value) {
        std::array<u8, 0x20> out{};
        if (cache->Nx2ReadListCopy(address, out, true) != KeepCache::Nx2ListRead::Copied) {
            return false;
        }
        return std::ranges::all_of(out, [value](u8 byte) { return byte == value; });
    }

    const Nx2TitleScope nx2_title;
};
} // namespace

TEST_CASE("A command list page is copied again after a DMA copy of data no GPU work wrote",
          "[buffer_ports]") {
    ListPageFixture f;
    f.Dispatch(ListPageFixture::Page, 0x20, 3);
    REQUIRE(f.CopyHolds(ListPageFixture::Page, 3));

    // The source holds only what the CPU wrote, so none of the copied bytes are GPU-modified.
    std::memset(f.bytes + 0x4000, 7, 0x20);
    f.cache->WriteMemory(0x14000, 0x20);
    f.Work([&] { REQUIRE(f.cache->DMACopy(0x104000, ListPageFixture::PageGpu, 0x20)); });
    REQUIRE(f.bytes[0x8000] == 7);
    REQUIRE(f.CopyHolds(ListPageFixture::Page, 7));
}

TEST_CASE("A command list page is copied again after a DMA clear", "[buffer_ports]") {
    ListPageFixture f;
    f.Dispatch(ListPageFixture::Page, 0x20, 3);
    REQUIRE(f.CopyHolds(ListPageFixture::Page, 3));

    // MaxwellDMA writes guest memory once the cache cleared the buffer.
    f.Work([&] { REQUIRE(f.cache->DMAClear(ListPageFixture::PageGpu, 8, 0x09090909)); });
    std::memset(f.bytes + 0x8000, 9, 0x20);
    REQUIRE(f.CopyHolds(ListPageFixture::Page, 9));
}

TEST_CASE("A command list page's copy holds the CPU's bytes the buffer had not taken yet",
          "[buffer_ports]") {
    ListPageFixture f;
    f.Dispatch(ListPageFixture::Page, 0x20, 3);
    f.cache->DownloadMemory(ListPageFixture::Page, 0x1000);
    REQUIRE(f.bytes[0x8000] == 3);

    // Later CPU writes to the page reach no cache: only the first is reported.
    std::memset(f.bytes + 0x8100, 5, 0x20);
    f.cache->WriteMemory(ListPageFixture::Page + 0x100, 0x20);
    REQUIRE_FALSE(f.CopyHolds(ListPageFixture::Page, 3));

    f.Work([&] { REQUIRE(f.cache->DMAClear(ListPageFixture::PageGpu, 8, 0x09090909)); });
    std::memset(f.bytes + 0x8000, 9, 0x20);
    REQUIRE(f.CopyHolds(ListPageFixture::Page, 9));
    REQUIRE(f.CopyHolds(ListPageFixture::Page + 0x100, 5));
}

TEST_CASE("A DMA clear finds buffers past the first quarter of its range", "[buffer_ports]") {
    KeepFixture f{nullptr};
    f.Draw(nullptr); // Binds the channel DMAClear uses.
    f.memory->Map(0x200000, 0x20000, 0x10000, Tegra::PTEKind::PITCH, true);
    (void)Access::Add(*f.cache, 0x20800, 0x100);

    // DMAClear counts words: 0x200 of them end where the buffer starts, 0x201 reach into it.
    REQUIRE_FALSE(f.cache->DMAClear(0x200000, 0x200, 0x09090909));
    REQUIRE(f.cache->DMAClear(0x200000, 0x201, 0x09090909));
}

TEST_CASE("A DMA copy names the destination ranges whose GPU-written bytes guest memory lacks",
          "[buffer_ports]") {
    KeepFixture f{nullptr};
    f.Draw(nullptr); // Binds the channel DMACopy uses.
    auto& buffer = Access::Get(*f.cache, f.id);
    // The GPU wrote the first half of the source; guest memory holds older bytes there.
    std::memset(f.bytes + 0x4000, 1, 0x40);
    std::fill_n(buffer.bytes.begin() + 0x4000, 0x20, u8{9});
    Access::MarkWritten(*f.cache, f.id, 0x14000, 0x20);
    boost::container::small_vector<std::pair<DAddr, size_t>, 4> gpu_written;
    REQUIRE(f.cache->DMACopy(0x104000, 0x106000, 0x40, &gpu_written));
    REQUIRE(gpu_written.size() == 1);
    REQUIRE(gpu_written[0] == std::pair<DAddr, size_t>{0x16000, 0x20});
    // An image over the first half uploading now would take the older bytes.
    REQUIRE(std::all_of(f.bytes + 0x6000, f.bytes + 0x6040, [](u8 b) { return b == 1; }));
    f.cache->DownloadMemory(0x16000, 0x40);
    REQUIRE(std::all_of(f.bytes + 0x6000, f.bytes + 0x6020, [](u8 b) { return b == 9; }));
    REQUIRE(std::all_of(f.bytes + 0x6020, f.bytes + 0x6040, [](u8 b) { return b == 1; }));

    // A source only the CPU wrote: the destination's guest memory has its bytes at once.
    std::memset(f.bytes + 0x5000, 7, 0x20);
    f.cache->WriteMemory(0x15000, 0x20);
    ReadRasterizer reads{*f.cache};
    bool invalidated{};
    reads.on_shader_invalidation = [&](DAddr address, u64 size) {
        CHECK(address == 0x17000);
        CHECK(size == 0x20);
        CHECK(std::all_of(f.bytes + 0x7000, f.bytes + 0x7020, [](u8 b) { return b == 7; }));
        invalidated = true;
    };
    f.memory->BindRasterizer(&reads);
    SCOPE_EXIT { f.memory->BindRasterizer(&f.rasterizer); };
    REQUIRE(f.cache->DMACopy(0x105000, 0x107000, 0x20, &gpu_written));
    REQUIRE(invalidated);
    REQUIRE(gpu_written.empty());
    REQUIRE(std::all_of(f.bytes + 0x7000, f.bytes + 0x7020, [](u8 b) { return b == 7; }));
}
