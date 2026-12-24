// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "video_core/buffer_cache/uniform_cache_history.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <utility>
#include <vector>
#if defined(_M_X64) || defined(__SSE2__)
#include <immintrin.h>
#endif
#include <fmt/ranges.h>

#include "common/range_sets.inc"
#include "video_core/buffer_cache/buffer_cache_base.h"
#include "video_core/buffer_cache/compute_write_grid.h"
#include "video_core/buffer_cache/multi_range_refresh.h"
#include "video_core/buffer_cache/uniform_stream_reuse.h"
#include "video_core/gpu_split.h"
#include "video_core/guest_memory.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/nx2_cmdpage_diag.h"
#include "video_core/nx2_perf.h"
#include "video_core/nx2_profile.h"
#include "video_core/texture_cache/util.h"
#include "video_core/textures/workers.h"

namespace VideoCommon {

using Core::DEVICE_PAGESIZE;

template <class P>
BufferCache<P>::BufferCache(Tegra::MaxwellDeviceMemoryManager& device_memory_, Runtime& runtime_)
    : runtime{runtime_}, device_memory{device_memory_}, memory_tracker{device_memory} {
    // A new runtime has a new scheduler (its ticks restart) and a new stream buffer: whatever the
    // stream uniform reuse remembers refers to the old ones. Before the early return below.
    VideoCommon::ResetUniformStreamReuse<Runtime>();
    // Ensure the first slot is used for the null buffer
    void(slot_buffers.insert(runtime, NullBufferParams{}));
    gpu_modified_ranges.Clear();
    inline_buffer_id = NULL_BUFFER_ID;
#ifdef LICHII_LEGACY
    immediately_free = (Settings::values.vram_usage_mode.GetValue() == Settings::VramUsageMode::Aggressive);
#endif
    if (!runtime.CanReportMemoryUsage()) {
        minimum_memory = DEFAULT_EXPECTED_MEMORY;
        critical_memory = DEFAULT_CRITICAL_MEMORY;
        return;
    }

    const s64 device_local_memory = static_cast<s64>(runtime.GetDeviceLocalMemory());
    const s64 min_spacing_expected = device_local_memory - 1_GiB;
    const s64 min_spacing_critical = device_local_memory - 512_MiB;
    const s64 mem_threshold = (std::min)(device_local_memory, TARGET_THRESHOLD);
    const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
    const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
    minimum_memory = static_cast<u64>(
        (std::max)((std::min)(device_local_memory - min_vacancy_expected, min_spacing_expected),
                 DEFAULT_EXPECTED_MEMORY));
    critical_memory = static_cast<u64>(
        (std::max)((std::min)(device_local_memory - min_vacancy_critical, min_spacing_critical),
                 DEFAULT_CRITICAL_MEMORY));
}

template <class P>
BufferCache<P>::~BufferCache() {
    VideoCore::g_read_downloads.fetch_sub(static_cast<u32>(read_downloads.size()),
                                          std::memory_order_relaxed);
}

template <class P>
void BufferCache<P>::RunGarbageCollector(bool aggressive_gc, u64 idle_frames) {
    const StutterTrace::SiteScope site{StutterTrace::Site::BufferCollect};
    const u64 ticks_to_destroy = idle_frames != 0 ? idle_frames : aggressive_gc ? 60 : 120;
    int num_iterations = aggressive_gc ? 64 : 32;
    // Their GPU-written data is downloaded first, all with one wait for the GPU: one wait per
    // buffer stalled the GPU thread every frame on title 1 (an 8 GB GPU near its budget, no
    // per-fence downloads keeping the buffers clean), ~2.5% of its time.
    boost::container::small_vector<BufferId, 64> evicted;
    lru_cache.ForEachItemBelow(frame_tick - ticks_to_destroy, [&](BufferId buffer_id) {
        if (num_iterations == 0) {
            return true;
        }
        --num_iterations;
        // Below the critical threshold, buffers holding GPU-written data stay: evicting one
        // means downloading it first. The thresholds compare the whole device's use (mostly
        // textures) with fixed headroom, so on an 8 GB GPU the collector ran every frame once a
        // title 1 course was loaded, and the downloads were ~2.7% of the GPU thread.
        const Buffer& buffer = slot_buffers[buffer_id];
        if (!aggressive_gc && gpu_modified_ranges.Intersects(buffer.CpuAddr(), buffer.SizeBytes())) {
            return false;
        }
        evicted.push_back(buffer_id);
        return false;
    });
    if constexpr (USE_MEMORY_MAPS) {
        DownloadBuffersMemory(evicted);
    } else {
        for (const BufferId buffer_id : evicted) {
            DownloadBufferMemory(slot_buffers[buffer_id]);
        }
    }
    for (const BufferId buffer_id : evicted) {
        if (create_trace.enabled) {
            ++create_trace.collected;
            create_trace.collected_bytes += slot_buffers[buffer_id].SizeBytes();
        }
        DeleteBuffer(buffer_id);
    }
}

template <class P>
void BufferCache<P>::TickFrame() {
    ApplyDeferredPageWrites();
    // Homebrew console apps don't create or bind any channels, so this will be nullptr.
    if (!channel_state) {
        return;
    }
    runtime.TickFrame(slot_buffers);
    frame_created_buffers.clear();
    ResetNativeUniformUploadHistory();
    static const bool mem_trace = std::getenv("EDEN_NX2_MEM_TRACE") != nullptr;
    if (static std::chrono::steady_clock::time_point last{}; mem_trace) {
        if (const auto now = std::chrono::steady_clock::now(); now - last >= std::chrono::seconds{2}) {
            last = now;
            LOG_INFO(HW_GPU, "Memory trace: buffer cache {} MiB", buffer_bytes >> 20);
        }
    }
    if (CreateTrace& trace = create_trace; trace.enabled) {
        if (const auto now = std::chrono::steady_clock::now(); now - trace.last >= std::chrono::seconds{10}) {
            trace.last = now;
            LOG_INFO(HW_GPU,
                     "Buffer trace: {} MiB in buffers; in 10 s {} created ({} MiB), {} joined into "
                     "them ({} MiB copied), {} stream leaps, {} collected ({} MiB)",
                     buffer_bytes >> 20, trace.creates, trace.created_bytes >> 20, trace.joins,
                     trace.joined_bytes >> 20, trace.leaps, trace.collected,
                     trace.collected_bytes >> 20);
            trace.creates = trace.created_bytes = trace.joins = trace.joined_bytes = trace.leaps =
                trace.collected = trace.collected_bytes = 0;
        }
    }
    if (const GeometryStats& stats = geometry_stats; frame_tick % 600 == 0 && stats.syncs != 0) {
        if (Nx2Profile::Enabled() || Nx2Perf::Verify()) {
            LOG_INFO(HW_GPU,
                     "Geometry upload scans in 600 frames: {} of {} skipped, {} verify mismatches",
                     stats.syncs_skipped, stats.syncs, stats.verify_mismatches);
        }
        geometry_stats = {};
    }
    if (frame_tick % 600 == 0) {
        UniformKeep& keep = uniform_keep;
        if (Nx2Profile::Enabled() || ubo_keep_verify) {
            LOG_INFO(HW_GPU,
                     "Uniform keeps in 600 frames: {} kept, {} streamed, {} verified, {} verify "
                     "mismatches",
                     keep.kept, keep.streamed_binds, keep.verified, keep.mismatches);
        }
        keep.kept = keep.streamed_binds = keep.verified = keep.mismatches = 0;
    }
    if (frame_tick % 600 == 0 && !uploaded_buffer_ranges.empty()) {
        for (const auto& [address, size] : uploaded_buffer_ranges) {
            device_memory.HintCold(address, size);
        }
        uploaded_buffer_ranges.clear();
    }
    if (static u64 frames{}; ++frames % 600 == 0) {
        u64 total{};
        size_t count{};
        std::vector<std::pair<u64, VAddr>> largest;
        for (const auto [buffer_id, buffer] : slot_buffers) {
            total += buffer->SizeBytes();
            ++count;
            largest.emplace_back(buffer->SizeBytes(), buffer->CpuAddr());
        }
        std::partial_sort(largest.begin(), largest.begin() + std::min<size_t>(6, largest.size()),
                          largest.end(), std::greater<>{});
        LOG_INFO(HW_GPU, "Buffer cache: {} buffers {} MiB; largest {}", count, total >> 20,
                 fmt::join(largest.begin(), largest.begin() + std::min<size_t>(6, largest.size()), ", "));
    }

    // Calculate hits and shots and move hit bits to the right
    const u32 hits = std::reduce(channel_state->uniform_cache_hits.begin(),
                                 channel_state->uniform_cache_hits.end());
    const u32 shots = std::reduce(channel_state->uniform_cache_shots.begin(),
                                  channel_state->uniform_cache_shots.end());
    AdvanceUniformCacheHistory(channel_state->uniform_cache_hits);
    AdvanceUniformCacheHistory(channel_state->uniform_cache_shots);

    const bool skip_preferred = shots == 0 || hits * 256 < shots * 251;
    const u32 new_skip_cache_size = skip_preferred ? DEFAULT_SKIP_CACHE_SIZE : 0;
    if (new_skip_cache_size < channel_state->uniform_buffer_skip_cache_size) {
        uniform_keep.clean = {};
    }
    channel_state->uniform_buffer_skip_cache_size = new_skip_cache_size;

    // If we can obtain the memory info, use it instead of the estimate.
    if (runtime.CanReportMemoryUsage()) {
        total_used_memory = runtime.GetDeviceMemoryUsage();
    }
    if (gpu_memory != nullptr && gpu_memory->UsesNativeTiling()) {
        // Switch 2 titles fill the device with textures (their collector watches the budget);
        // title 1's buffers were ~200 MiB of an 8 GB GPU's ~6.8 GB in use, yet this collector
        // ran aggressively every frame on the device-wide figure, evicting up to 64 buffers (and
        // downloading the GPU-written ones, ~5% of the GPU thread) that were recreated later.
        // Collect when the buffers themselves are large. At 1 GiB it held geometry of scenes
        // long gone: title 1's title screen grew to ~0.9 GB of buffers in ten minutes.
        if (buffer_bytes >= 512_MiB) {
            RunGarbageCollector(buffer_bytes >= 1_GiB);
        } else {
            // Below that, buffers unused for a minute or more (3600 frames) go too: Mario Kart
            // World's race kept 21-80 MiB of menu, video and loading buffers nothing used again,
            // as the cache was under 512 MiB. Their contents are in guest memory, as for any
            // collected buffer; GPU-written ones stay.
            RunGarbageCollector(false, 3600);
        }
    } else if (total_used_memory >= minimum_memory) {
        RunGarbageCollector(total_used_memory >= critical_memory);
    }
    ++frame_tick;
    VideoCommon::GpuSplit::Get().CheckBufferFree();
    delayed_destruction_ring.Tick();

    // Pages draws wrote: their early downloads, now that the frame's work is recorded.
    RecordEarlyDownloads();
    early_bytes_this_frame = 0;
    // Read downloads no thread waited for (the other ranges the guest read before, early ones).
    if (!read_downloads.empty() && ResolvePendingReadDownload(read_downloads.front())) {
        (void)runtime.IsFreeNow(read_downloads.front().tick);
    }
    WriteCompletedReadDownloads();
    for (auto& buffer : async_buffers_death_ring) {
        runtime.FreeDeferredStagingBuffer(buffer);
    }
    async_buffers_death_ring.clear();
}

template <class P>
bool BufferCache<P>::NeedsFullFrameTick() const noexcept {
    if (!channel_state) {
        return false;
    }
    return buffer_bytes >= 1_GiB || (frame_tick % 600 == 0);
}

template <class P>
void BufferCache<P>::TickFrameLight() {
    if (!channel_state) {
        return;
    }
    frame_created_buffers.clear();
    ResetNativeUniformUploadHistory();
    const u32 hits = std::reduce(channel_state->uniform_cache_hits.begin(),
                                 channel_state->uniform_cache_hits.end());
    const u32 shots = std::reduce(channel_state->uniform_cache_shots.begin(),
                                  channel_state->uniform_cache_shots.end());
    AdvanceUniformCacheHistory(channel_state->uniform_cache_hits);
    AdvanceUniformCacheHistory(channel_state->uniform_cache_shots);
    const bool skip_preferred = shots == 0 || hits * 256 < shots * 251;
    const u32 new_skip_cache_size = skip_preferred ? DEFAULT_SKIP_CACHE_SIZE : 0;
    if (new_skip_cache_size < channel_state->uniform_buffer_skip_cache_size) {
        uniform_keep.clean = {};
    }
    channel_state->uniform_buffer_skip_cache_size = new_skip_cache_size;
    ++frame_tick;
    WriteCompletedReadDownloads();
    if (!async_buffers_death_ring.empty()) {
        for (auto& buffer : async_buffers_death_ring) {
            runtime.FreeDeferredStagingBuffer(buffer);
        }
        async_buffers_death_ring.clear();
    }
}

template <class P>
void BufferCache<P>::UnmapGPUMemory(size_t as_id, GPUVAddr gpu_addr, size_t size) {
    if constexpr (requires { runtime.BindMultiRangeStorageBuffer(u64{}, bool{}); }) {
        virtual_ranges.Unmap(as_id, gpu_addr, size);
    }
}

template <class P>
void BufferCache<P>::WriteMemory(DAddr device_addr, u64 size, bool keep_page_gpu_data,
                                 bool engine_write, bool already_claimed) {
    Nx2NoteListHostWrite(device_addr, size);
    ApplyDeferredPageWrites();
    NoteUniformWrite(device_addr, size);
    // EDEN_NX2_READ_CHECK: a newer value where an early download landed, as ClearDownload
    // forgets one over GPU-modified bytes: without early downloads the write had taken the bytes
    // out of the GPU-modified ones, and the read's synchronous flush leaves them. Landed bytes
    // are no longer GPU-modified, so the write reaches no ClearDownload: written back to the
    // landed value after an upload of another, they read as GPU bytes the download missed.
    if (!early_landed.empty()) {
        ForgetEarlyLanded(device_addr, size);
    }
    // The written range lies within its pages: when they hold no GPU-written data, both lookups
    // below find nothing, so one lookup answers them.
    if (keep_page_gpu_data) {
        const DAddr page_begin = Common::AlignDown(device_addr, DEVICE_PAGESIZE);
        const DAddr page_end = Common::AlignUp(device_addr + size, DEVICE_PAGESIZE);
        const bool maybe_gpu_written = !Tegra::g_nx2_ampere.load(std::memory_order_relaxed) ||
                                       Tegra::Nx2MayBeGpuWritten(page_begin, page_end - page_begin);
        if (!maybe_gpu_written ||
            !gpu_modified_ranges.Intersects(page_begin, page_end - page_begin)) {
            if (!Nx2Perf::Verify()) {
                if (engine_write) {
                    // Untracking the pages and tracking them again at the upload changed their
                    // host protection twice (two VirtualProtect calls each, ~4% of the GPU
                    // thread at Ocarina of Time's water) for writes no guest CPU access saw.
                    memory_tracker.MarkRegionAsWrittenTracked(device_addr, size);
                } else {
                    memory_tracker.MarkRegionAsCpuModified(device_addr, size);
                }
                MarkVertexBuffersStale(device_addr, size);
                return;
            }
            static std::atomic<u32> logged{};
            if (IsRegionGpuModified(device_addr, size) &&
                logged.fetch_add(1, std::memory_order_relaxed) < 64) {
                LOG_ERROR(HW_GPU, "Nx2Perf texture-writes: GPU-written data in {:#x}+{:#x} outside its pages",
                          device_addr, size);
            }
        }
    }
    if (!already_claimed && IsRegionGpuModified(device_addr, size)) {
        ClearReplacedDownload(device_addr, size);
        gpu_modified_ranges.Subtract(device_addr, size);
    }
    // The tracker marks whole pages CPU-modified, which drops their GPU-modified state: GPU-written
    // bytes elsewhere on these pages would never be downloaded, and the page's next upload would
    // send the stale guest copy over them. Hyrule Warriors: Age of Imprisonment writes small
    // structures next to the draw arguments its compute dispatches fill in; the draws then read
    // leftover bytes as vertex counts. Download those bytes first (the CPU's own were subtracted
    // above, so they aren't overwritten).
    // Only the scheduler's owner may download (it records and submits): unmaps and other writes
    // reach this from CPU and service threads too, and submitting there raced the GPU thread's
    // own submissions (crashes in Scheduler::SubmitExecution). Guest CPU writes come through
    // TryCacheInvalidation, which sends such pages to the GPU thread; the rest wait for the owner
    // (ApplyDeferredPageWrites): marking the pages now would hide the GPU-written bytes from
    // downloads until the next upload, and an upload that doesn't skip them would overwrite them.
    const DAddr page_begin = Common::AlignDown(device_addr, DEVICE_PAGESIZE);
    const DAddr page_end = Common::AlignUp(device_addr + size, DEVICE_PAGESIZE);
    if (keep_page_gpu_data && gpu_modified_ranges.Intersects(page_begin, page_end - page_begin)) {
        const bool owner = VideoCommon::GpuSplit::OwnsScheduler();
        // EDEN_NX2_RENDER_GATHER_E: the back uploads too, its commands collected for GPURender.
        bool collects = false;
        if constexpr (requires { runtime.CollectsCommands(); }) {
            collects = runtime.CollectsCommands();
        }
        if (owner) {
            PreservePageGpuData(device_addr, size);
            return;
        }
        if (collects && InlinesPageWrite(device_addr, size)) {
            InlineMemoryFromGuest(device_addr, size, already_claimed);
            return;
        }
        // Without a GPU thread nothing would apply them, so those writes keep the old behaviour.
        if (VideoCommon::GpuSplit::HasGpuThread()) {
            DeferPageWrite(device_addr, size);
            return;
        }
        if (VideoCommon::GpuSplit::OnBackThread()) {
            VideoCommon::GpuSplit::Get().NoteGpuPageOffOwner();
        }
    }
    if (engine_write) {
        memory_tracker.MarkRegionAsWrittenTracked(device_addr, size);
    } else {
        memory_tracker.MarkRegionAsCpuModified(device_addr, size);
    }
    MarkVertexBuffersStale(device_addr, size);
}

template <class P>
void BufferCache<P>::PreservePageGpuData(DAddr device_addr, u64 size) {
    const DAddr page_begin = Common::AlignDown(device_addr, DEVICE_PAGESIZE);
    const DAddr page_end = Common::AlignUp(device_addr + size, DEVICE_PAGESIZE);
    if (gpu_modified_ranges.Intersects(page_begin, page_end - page_begin)) {
        // Switch 2 titles: upload the CPU's bytes into the buffer instead, as CachedWriteMemory
        // does, so the page stays GPU-owned and nothing waits for the host GPU.
        if (InlinesPageWrite(device_addr, size)) {
            tmp_buffer.resize_destructive(size);
            device_memory.ReadBlockUnsafe(device_addr, tmp_buffer.data(), size);
            InlineMemoryImplementation(device_addr, size, tmp_buffer);
            return;
        }
        DownloadMemory(page_begin, page_end - page_begin);
    }
    memory_tracker.MarkRegionAsCpuModified(device_addr, size);
    MarkVertexBuffersStale(device_addr, size);
}

template <class P>
void BufferCache<P>::DeferPageWrite(DAddr device_addr, u64 size) {
    std::scoped_lock lock{deferred_page_writes_mutex};
    // Only ranges that overlap or touch merge: the inline path uploads the whole range from
    // guest memory, which holds stale bytes wherever the CPU didn't write.
    const DAddr end = device_addr + size;
    const auto merged = std::ranges::find_if(deferred_page_writes, [&](const auto& write) {
        return write.first <= end && device_addr <= write.first + write.second;
    });
    if (merged != deferred_page_writes.end()) {
        const DAddr begin = (std::min)(merged->first, device_addr);
        merged->second = (std::max)(merged->first + merged->second, end) - begin;
        merged->first = begin;
    } else {
        deferred_page_writes.emplace_back(device_addr, size);
    }
    has_deferred_page_writes.store(true, std::memory_order_release);
}

template <class P>
void BufferCache<P>::ApplyDeferredPageWrites() {
    if (!has_deferred_page_writes.load(std::memory_order_acquire) ||
        !VideoCommon::GpuSplit::OwnsScheduler()) {
        return;
    }
    // Taken first: the downloads below come back here.
    std::vector<std::pair<DAddr, u64>> writes;
    {
        std::scoped_lock lock{deferred_page_writes_mutex};
        writes = std::exchange(deferred_page_writes, {});
        has_deferred_page_writes.store(false, std::memory_order_relaxed);
    }
    for (const auto& [device_addr, size] : writes) {
        PreservePageGpuData(device_addr, size);
    }
}

template <class P>
bool BufferCache<P>::InlinesPageWrite(DAddr device_addr, u64 size) {
    static const int forced = [] {
        const char* value = std::getenv("EDEN_NX2_INLINE_PAGE_WRITES");
        return value == nullptr ? -1 : (value[0] == '0' ? 0 : 1);
    }();
    const bool inline_writes =
        forced >= 0 ? forced == 1 : Tegra::g_nx2_ampere.load(std::memory_order_relaxed);
    return inline_writes && IsRegionRegistered(device_addr, size);
}

template <class P>
void BufferCache<P>::CachedWriteMemory(DAddr device_addr, u64 size) {
    ApplyDeferredPageWrites();
    const bool is_dirty = IsRegionRegistered(device_addr, size);
    if (!is_dirty) {
        return;
    }
    DAddr aligned_start = Common::AlignDown(device_addr, DEVICE_PAGESIZE);
    DAddr aligned_end = Common::AlignUp(device_addr + size, DEVICE_PAGESIZE);
    if (!IsRegionGpuModified(aligned_start, aligned_end - aligned_start)) {
        WriteMemory(device_addr, size);
        return;
    }

    Nx2NoteListHostWrite(device_addr, size);
    NoteUniformWrite(device_addr, size);
    tmp_buffer.resize_destructive(size);
    device_memory.ReadBlockUnsafe(device_addr, tmp_buffer.data(), size);

    InlineMemoryImplementation(device_addr, size, tmp_buffer);
}

template <class P>
bool BufferCache<P>::OnCPUWrite(DAddr device_addr, u64 size) {
    const bool is_dirty = IsRegionRegistered(device_addr, size);
    if (!is_dirty) {
        return false;
    }
    if (memory_tracker.IsRegionGpuModified(device_addr, size)) {
        return true;
    }
    WriteMemory(device_addr, size);
    return false;
}

template <class P>
std::optional<VideoCore::RasterizerDownloadArea> BufferCache<P>::GetFlushArea(DAddr device_addr,
                                                                              u64 size) {
    std::optional<VideoCore::RasterizerDownloadArea> area{};
    area.emplace();
    DAddr device_addr_start_aligned = Common::AlignDown(device_addr, Core::DEVICE_PAGESIZE);
    DAddr device_addr_end_aligned = Common::AlignUp(device_addr + size, Core::DEVICE_PAGESIZE);
    area->start_address = device_addr_start_aligned;
    area->end_address = device_addr_end_aligned;
    const u64 aligned_size = device_addr_end_aligned - device_addr_start_aligned;
    const bool speculative =
        read_run_page_allowed &&
        std::ranges::any_of(read_downloads, [&](const ReadDownload& download) {
            return download.speculative_clean_ranges &&
                   download.speculative_clean_ranges->Intersects(device_addr_start_aligned,
                                                                  aligned_size);
        });
    const bool speculative_pending =
        speculative && !WriteFinishedReadDownloads(device_addr_start_aligned, aligned_size);
    // Preflushable data is downloaded at fences, but only where it is marked (QueueFenceDownload):
    // the rest of the range still needs this flush.
    if (!speculative_pending && memory_tracker.IsRegionPreflushable(device_addr, size) &&
        !HasGpuWritesNotDownloadedAtFence(device_addr_start_aligned,
                                          device_addr_end_aligned - device_addr_start_aligned)) {
        // Fence downloads keep it, once the first read's download is in guest memory.
        area->in_flight = std::ranges::any_of(read_downloads, [&](const ReadDownload& download) {
            return download.write_ranges.Intersects(
                device_addr_start_aligned, device_addr_end_aligned - device_addr_start_aligned);
        });
        area->preemtive = !area->in_flight;
        // The core keeps this area: a later GPU write to its unmarked pages must arm them again.
        read_trapped_ranges.Subtract(device_addr_start_aligned,
                                     device_addr_end_aligned - device_addr_start_aligned);
        return area;
    };
    area->preemtive = !IsRegionGpuModified(device_addr_start_aligned,
                                           device_addr_end_aligned - device_addr_start_aligned);
    NoteReadBack(device_addr_start_aligned, device_addr_end_aligned, !area->preemtive);
    // EDEN_NX2_READ_CHECK: a read an early download serves takes a flush, which compares
    // what it finds with the GPU's bytes now.
    const bool check_early =
        ReadChecks() && EarlyDownloadServes(device_addr_start_aligned,
                                            device_addr_end_aligned - device_addr_start_aligned);
    if (!area->preemtive && !check_early && !read_downloads.empty() &&
        ReadDownloadsCover(device_addr_start_aligned,
                           device_addr_end_aligned - device_addr_start_aligned)) {
        // All of it on its way, for an earlier read or right behind its GPU write: no new copies.
        // The core took the trap, as below.
        read_trapped_ranges.Subtract(device_addr_start_aligned,
                                     device_addr_end_aligned - device_addr_start_aligned);
        if (!WriteFinishedReadDownloads(device_addr_start_aligned,
                                        device_addr_end_aligned - device_addr_start_aligned)) {
            area->in_flight = true;
            return area;
        }
        // The host GPU had run them: in guest memory now, nothing is left to wait for.
        area->preemtive = !IsRegionGpuModified(device_addr_start_aligned,
                                               device_addr_end_aligned - device_addr_start_aligned);
        if (area->preemtive) {
            return area;
        }
    }
    if (check_early) {
        area->preemtive = false;
    }
    // A preflushable mark persists and downloads later GPU writes at every fence. Native titles
    // instead keep read traps and flush on demand, unless EDEN_NX2_PREFLUSH=1 opts them into
    // preflushing too (Ocarina of Time: far fewer Finish stalls, but some flicker).
    static const bool nx2_preflush = [] {
        const char* value = std::getenv("EDEN_NX2_PREFLUSH");
        return value != nullptr && value[0] == '1';
    }();
    const bool preflush = nx2_preflush || !Tegra::g_nx2_ampere.load(std::memory_order_relaxed);
    if (!area->preemtive) {
        if (Nx2DownloadTrace::g_enabled) [[unlikely]] {
            Nx2DownloadTrace::Marked(device_addr_start_aligned,
                                     device_addr_end_aligned - device_addr_start_aligned, preflush);
        }
        if (preflush) {
            memory_tracker.MarkRegionAsPreflushable(
                device_addr_start_aligned, device_addr_end_aligned - device_addr_start_aligned);
        } else {
            if constexpr (USE_MEMORY_MAPS) {
                cpu_read_ranges.Add(area->start_address, area->end_address - area->start_address);
                download_cpu_read_ranges.store(true, std::memory_order_release);
            }
        }
        // The core consumed this trap before GetFlushArea. Forget it so the next GPU write
        // really rearms the core instead of being skipped by the deduplication cache.
        read_trapped_ranges.Subtract(
            device_addr_start_aligned, device_addr_end_aligned - device_addr_start_aligned);
    } else {
        // The core keeps this area and has no mark. The next GPU write here must arm the range
        // again, which ends the area and sets the trap.
        read_trapped_ranges.Subtract(device_addr_start_aligned,
                                     device_addr_end_aligned - device_addr_start_aligned);
    }
    return area;
}

template <class P>
void BufferCache<P>::DownloadMemory(DAddr device_addr, u64 size) {
    ApplyDeferredPageWrites();
    if constexpr (USE_MEMORY_MAPS) {
        if (download_cpu_read_ranges.load(std::memory_order_relaxed)) {
            download_cpu_read_ranges.store(false, std::memory_order_release);
            boost::container::small_vector<std::pair<DAddr, u64>, 16> ranges{{device_addr, size}};
            cpu_read_ranges.ForEach([&](DAddr lower, DAddr upper) {
                gpu_modified_ranges.ForEachInRange(lower, upper - lower,
                                                   [&](DAddr start, DAddr end) {
                                                       ranges.emplace_back(start, end - start);
                                                   });
            });
            DownloadRangesMemory(ranges);
            return;
        }
    }
    ForEachBufferInRange(device_addr, size, [&](BufferId, Buffer& buffer) {
        const DAddr start = (std::max)(device_addr, buffer.CpuAddr());
        const DAddr end = (std::min)(device_addr + size, buffer.CpuAddr() + buffer.SizeBytes());
        if (start < end) {
            DownloadBufferMemory(buffer, start, end - start);
        }
    });
}

template <class P>
void BufferCache<P>::DownloadRangesMemory(std::span<const std::pair<DAddr, u64>> ranges) {
    ApplyDeferredPageWrites();
    constexpr bool has_mapped = requires(Buffer& buffer) { buffer.Mapped(); };
    if constexpr (!USE_MEMORY_MAPS) {
        for (const auto& [device_addr, size] : ranges) {
            DownloadMemory(device_addr, size);
        }
    } else {
        struct Download {
            BufferId buffer_id;
            BufferCopy copy;
        };
        boost::container::small_vector<Download, 16> staged;
        boost::container::small_vector<Download, 16> mapped;
        u64 total_size_bytes = 0;
        for (const auto& [device_addr, size] : ranges) {
            ForEachBufferInRange(device_addr, size, [&](BufferId buffer_id, Buffer& buffer) {
                const DAddr buffer_addr = buffer.CpuAddr();
                const DAddr begin = (std::max)(device_addr, buffer_addr);
                const DAddr end = (std::min)(device_addr + size, buffer_addr + buffer.SizeBytes());
                if (begin >= end) {
                    return;
                }
                bool is_mapped = false;
                if constexpr (has_mapped) {
                    is_mapped = !buffer.Mapped().empty();
                }
                memory_tracker.ForEachDownloadRangeAndClear(
                    begin, end - begin, [&](u64 device_addr_out, u64 range_size) {
                        gpu_modified_ranges.ForEachInRange(
                            device_addr_out, range_size, [&](DAddr start, DAddr range_end) {
                                const BufferCopy copy{
                                    .src_offset = start - buffer_addr,
                                    .dst_offset = total_size_bytes,
                                    .size = range_end - start,
                                };
                                if (is_mapped) {
                                    mapped.push_back({buffer_id, copy});
                                    return;
                                }
                                staged.push_back({buffer_id, copy});
                                total_size_bytes += Common::AlignUp(range_end - start, 64);
                            });
                        ClearReplacedDownload(device_addr_out, range_size);
                        gpu_modified_ranges.Subtract(device_addr_out, range_size);
                    });
            });
        }
        if (staged.empty() && mapped.empty()) {
            return;
        }
        // Once the host GPU ran the copies: the CPU writes collected meanwhile keep their bytes
        // too.
        const auto land = [&](const Async_Buffer* staging) {
            DAddr landing_begin = ~DAddr{0};
            DAddr landing_end = 0;
            const auto cover = [&](const Download& download) {
                const DAddr address =
                    slot_buffers[download.buffer_id].CpuAddr() + download.copy.src_offset;
                landing_begin = (std::min)(landing_begin, address);
                landing_end = (std::max)(landing_end, address + download.copy.size);
            };
            std::ranges::for_each(staged, cover);
            std::ranges::for_each(mapped, cover);
            const VideoCore::DownloadLanding landing{landing_begin, landing_end};
            const Common::RangeSet<DAddr> cpu_written = PendingCpuWriteRanges();
            if (staging != nullptr) {
                for (const Download& download : staged) {
                    WriteDownloadedMemory(
                        cpu_written,
                        slot_buffers[download.buffer_id].CpuAddr() + download.copy.src_offset,
                        staging->mapped_span.data() + (download.copy.dst_offset - staging->offset),
                        download.copy.size);
                }
            }
            if constexpr (has_mapped) {
                for (const Download& download : mapped) {
                    Buffer& buffer = slot_buffers[download.buffer_id];
                    WriteDownloadedMemory(cpu_written, buffer.CpuAddr() + download.copy.src_offset,
                                          buffer.Mapped().data() + download.copy.src_offset,
                                          download.copy.size);
                }
            }
        };
        if (staged.empty()) {
            if constexpr (has_mapped) {
                runtime.FinishForHostRead();
            }
            land(nullptr);
        } else {
            auto staging = runtime.DownloadStagingBuffer(total_size_bytes);
            std::ranges::stable_sort(staged, {}, &Download::buffer_id);
            boost::container::small_vector<BufferCopy, 16> buffer_copies;
            for (size_t i = 0; i < staged.size();) {
                const BufferId buffer_id = staged[i].buffer_id;
                Buffer& buffer = slot_buffers[buffer_id];
                buffer_copies.clear();
                while (i < staged.size() && staged[i].buffer_id == buffer_id) {
                    Download& download = staged[i++];
                    download.copy.dst_offset += staging.offset;
                    buffer.MarkUsage(download.copy.src_offset, download.copy.size);
                    buffer_copies.push_back(download.copy);
                }
                runtime.CopyBuffer(staging.buffer, buffer, buffer_copies, true);
            }
            if constexpr (has_mapped) {
                runtime.FinishForHostRead();
            } else {
                runtime.Finish();
            }
            land(&staging);
        }
    }
}

template <class P>
void BufferCache<P>::DownloadMemoryForRead(DAddr device_addr, u64 size) {
    if constexpr (!USE_MEMORY_MAPS) {
        DownloadMemory(device_addr, size);
    } else {
        WriteCompletedReadDownloads();
        // Early downloads still to record are of older writes: they go first.
        RecordEarlyDownloads();
        // The ranges DownloadMemory takes: the guest CPU soon reads those it read before too.
        boost::container::small_vector<std::pair<DAddr, u64>, 16> ranges{{device_addr, size}};
        if (download_cpu_read_ranges.load(std::memory_order_relaxed)) {
            download_cpu_read_ranges.store(false, std::memory_order_release);
            cpu_read_ranges.ForEach([&](DAddr lower, DAddr upper) {
                gpu_modified_ranges.ForEachInRange(
                    lower, upper - lower,
                    [&](DAddr start, DAddr end) { ranges.emplace_back(start, end - start); });
            });
        }
        const std::array own{std::pair<DAddr, u64>{device_addr, size}};
        const auto extra = AdjacentReadRanges(device_addr, size);
        RecordReadDownload(ranges, own, false, extra);
    }
}

template <class P>
auto BufferCache<P>::AdjacentReadRanges(DAddr addr, u64 size)
    -> std::array<std::pair<DAddr, u64>, 2> {
    constexpr u64 MaxRunBytes = 256_KiB;
    if (!read_run_page_allowed || size == 0 || !IsRegionGpuModified(addr, size)) {
        return {};
    }
    const DAddr begin = Common::AlignDown(addr, DEVICE_PAGESIZE);
    const DAddr end = Common::AlignUp(addr + size, DEVICE_PAGESIZE);
    if (end - begin >= MaxRunBytes) {
        return {};
    }
    const BufferId id = page_table[begin >> CACHING_PAGEBITS];
    if (!id) {
        return {};
    }
    const Buffer& buffer = slot_buffers[id];
    const DAddr buffer_begin = buffer.CpuAddr();
    const DAddr buffer_end = buffer_begin + buffer.SizeBytes();
    if (begin < buffer_begin || end > buffer_end) {
        return {};
    }

    const auto pending = PendingCpuWriteRanges();
    const auto eligible = [&](DAddr page) {
        return gpu_modified_ranges.Intersects(page, DEVICE_PAGESIZE) &&
               memory_tracker.IsRegionGpuModified(page, DEVICE_PAGESIZE) &&
               !memory_tracker.IsRegionCpuModified(page, DEVICE_PAGESIZE) &&
               !memory_tracker.IsRegionPreflushable(page, DEVICE_PAGESIZE) &&
               !pending.Intersects(page, DEVICE_PAGESIZE) &&
               read_run_page_allowed(page, DEVICE_PAGESIZE);
    };
    DAddr run_begin = begin;
    DAddr run_end = end;
    while (run_end - run_begin < MaxRunBytes && buffer_end - run_end >= DEVICE_PAGESIZE &&
           eligible(run_end)) {
        run_end += DEVICE_PAGESIZE;
    }
    while (run_end - run_begin < MaxRunBytes && run_begin - buffer_begin >= DEVICE_PAGESIZE &&
           eligible(run_begin - DEVICE_PAGESIZE)) {
        run_begin -= DEVICE_PAGESIZE;
    }
    return {{{end, run_end - end}, {run_begin, begin - run_begin}}};
}

template <class P>
void BufferCache<P>::RecordReadDownload(std::span<const std::pair<DAddr, u64>> ranges,
                                        std::span<const std::pair<DAddr, u64>> own, bool early,
                                        std::span<const std::pair<DAddr, u64>> extra) {
    if constexpr (USE_MEMORY_MAPS) {
        struct Copy {
            BufferId buffer_id;
            BufferCopy copy;
            DAddr begin;
            bool speculative;
        };
        boost::container::small_vector<Copy, 16> copies;
        u64 total_size_bytes = 0;
        const auto add_copy = [&](BufferId buffer_id, DAddr buffer_addr, DAddr begin, DAddr end,
                                  bool speculative) {
            copies.push_back({buffer_id,
                              BufferCopy{
                                  .src_offset = begin - buffer_addr,
                                  .dst_offset = total_size_bytes,
                                  .size = end - begin,
                              },
                              begin, speculative});
            total_size_bytes += Common::AlignUp(end - begin, 64);
            if (!speculative) {
                read_download_ranges.Add(begin, end - begin);
            }
        };
        // EDEN_NX2_READ_CHECK: what a synchronous flush (DownloadRangesMemory) copies for
        // the read itself.
        std::unique_ptr<ReadCheck> check;
        boost::container::small_vector<Copy, 16> check_copies;
        u64 check_size = 0;
        const u64 check_every = read_check.every != 0 ? read_check.every : ReadCheckEvery();
        if (check_every != 0 && read_check.next++ % check_every == 0) {
            check = std::make_unique<ReadCheck>();
            check->read_begin = ~DAddr{0};
            for (const auto& [own_addr, own_size] : own) {
                check->read_begin = (std::min)(check->read_begin, own_addr);
                check->read_end = (std::max)(check->read_end, own_addr + own_size);
            }
            check->early = early;
            for (const auto& [own_addr, own_size] : own) {
                ForEachBufferInRange(own_addr, own_size, [&](BufferId buffer_id, Buffer& buffer) {
                    const DAddr buffer_addr = buffer.CpuAddr();
                    const DAddr begin = (std::max)(own_addr, buffer_addr);
                    const DAddr end =
                        (std::min)(own_addr + own_size, buffer_addr + buffer.SizeBytes());
                    if (begin >= end) {
                        return;
                    }
                    memory_tracker.ForEachDownloadRange(
                        begin, end - begin, false, [&](u64 run_addr, u64 run_size) {
                            gpu_modified_ranges.ForEachInRange(
                                run_addr, run_size, [&](DAddr start, DAddr range_end) {
                                    check_copies.push_back(
                                        {buffer_id, BufferCopy{
                                                        .src_offset = start - buffer_addr,
                                                        .dst_offset = check_size,
                                                        .size = range_end - start,
                                                    }});
                                    check_size += Common::AlignUp(range_end - start, 64);
                                });
                        });
                });
            }
        }
        boost::container::small_vector<std::pair<DAddr, DAddr>, 8> gaps;
        const auto record_range = [&](DAddr range_addr, u64 range_size, bool speculative) {
            ForEachBufferInRange(range_addr, range_size, [&](BufferId buffer_id, Buffer& buffer) {
                const DAddr buffer_addr = buffer.CpuAddr();
                const DAddr begin = (std::max)(range_addr, buffer_addr);
                const DAddr end =
                    (std::min)(range_addr + range_size, buffer_addr + buffer.SizeBytes());
                if (begin >= end) {
                    return;
                }
                // The bytes DownloadRangesMemory takes, but they stay GPU-modified until they
                // are in guest memory (WriteReadDownloads).
                memory_tracker.ForEachDownloadRange(
                    begin, end - begin, false, [&](u64 run_addr, u64 run_size) {
                        gpu_modified_ranges.ForEachInRange(
                            run_addr, run_size, [&](DAddr start, DAddr range_end) {
                                // Skip bytes a required copy already brings. Speculative copies
                                // can be discarded and cannot stand in for a required copy.
                                gaps.clear();
                                DAddr next = start;
                                read_download_ranges.ForEachInRange(
                                    start, range_end - start, [&](DAddr lower, DAddr upper) {
                                        if (lower > next) {
                                            gaps.emplace_back(next, lower);
                                        }
                                        next = (std::max)(next, upper);
                                    });
                                if (next < range_end) {
                                    gaps.emplace_back(next, range_end);
                                }
                                for (const auto& [gap_begin, gap_end] : gaps) {
                                    add_copy(buffer_id, buffer_addr, gap_begin, gap_end,
                                             speculative);
                                }
                            });
                        // The downloads taken at fences are older: they must not land over these.
                        if (!speculative) {
                            ClearFenceDownloads(run_addr, run_size);
                        }
                    });
            });
        };
        for (const auto& [range_addr, range_size] : ranges) {
            record_range(range_addr, range_size, false);
        }
        const size_t first_extra_copy = copies.size();
        if (!copies.empty()) {
            for (const auto& [range_addr, range_size] : extra) {
                if (range_size != 0) {
                    record_range(range_addr, range_size, true);
                }
            }
        }
        if (copies.empty() && (!check || early || (check_copies.empty() && early_landed.empty()))) {
            return;
        }
        ReadDownload download;
        download.early = early;
        download.first_extra_copy = first_extra_copy;
        for (const Copy& entry : copies) {
            download.AddCopyRange(entry.begin, entry.copy.size, entry.speculative);
        }
        if (check) {
            download.min_addr = (std::min)(download.min_addr, check->read_begin);
            download.max_end = (std::max)(download.max_end, check->read_end);
        }
        if (check) {
            // Each byte a synchronous flush copies is in this download or an earlier one (kept).
            for (const Copy& entry : check_copies) {
                const DAddr start = slot_buffers[entry.buffer_id].CpuAddr() + entry.copy.src_offset;
                Common::RangeSet<DAddr> rest;
                rest.Add(start, entry.copy.size);
                const auto take_out = [&](const Common::RangeSet<DAddr>& taken, bool earlier_one) {
                    taken.ForEachInRange(start, entry.copy.size, [&](DAddr lower, DAddr upper) {
                        if (earlier_one) {
                            rest.ForEachInRange(lower, upper - lower, [&](DAddr from, DAddr to) {
                                check->kept.Add(from, to - from);
                            });
                        }
                        rest.Subtract(lower, upper - lower);
                    });
                };
                take_out(download.write_ranges, false);
                for (const ReadDownload& earlier : read_downloads) {
                    take_out(earlier.write_ranges, true);
                }
                rest.ForEach([&](DAddr lower, DAddr upper) {
                    if (read_check.logged++ < 16) {
                        LOG_ERROR(HW_GPU,
                                  "Read download check: {:#x}+{:#x} of the {} [{:#x}, {:#x}) is "
                                  "GPU-modified but no download brings it",
                                  lower, upper - lower, early ? "early download" : "read",
                                  own.front().first, own.back().first + own.back().second);
                    }
                    read_check.uncovered += upper - lower;
                });
            }
        }
        // EDEN_NX2_READ_CHECK: what early downloads brought to the read's pages before it
        // came. No longer GPU-modified, they are compared as they landed.
        struct LandedCopy {
            u64 offset; ///< In the check's staging, past its own offset
            std::vector<u8> as_landed;
        };
        boost::container::small_vector<LandedCopy, 4> landed_copies;
        if (check && !early && !early_landed.empty()) {
            const auto add_landed = [&](DAddr lower, DAddr upper, const u8* as_landed) {
                ForEachBufferInRange(lower, upper - lower, [&](BufferId buffer_id, Buffer& buffer) {
                    const DAddr buffer_addr = buffer.CpuAddr();
                    const DAddr begin = (std::max)(lower, buffer_addr);
                    const DAddr end = (std::min)(upper, buffer_addr + buffer.SizeBytes());
                    if (begin >= end) {
                        return;
                    }
                    const u8* const bytes = as_landed + (begin - lower);
                    landed_copies.push_back(
                        {check_size, std::vector<u8>(bytes, bytes + (end - begin))});
                    check_copies.push_back({buffer_id, BufferCopy{
                                                           .src_offset = begin - buffer_addr,
                                                           .dst_offset = check_size,
                                                           .size = end - begin,
                                                       }});
                    check_size += Common::AlignUp(end - begin, 64);
                    check->kept.Add(begin, end - begin);
                    check->landed.Add(begin, end - begin);
                });
            };
            for (const auto& [own_addr, own_size] : own) {
                TakeEarlyLanded(own_addr, own_size, add_landed);
            }
        }
        // EDEN_NX2_READ_CHECK: a check whose read's bytes other downloads bring is a download of its own.
        const bool check_only = !early && copies.empty() && check && !check_copies.empty();
        if (copies.empty() && !check_only) {
            return;
        }
        if (!copies.empty()) {
            auto staging = runtime.DownloadStagingBuffer(total_size_bytes, true);
            for (Copy& entry : copies) {
                Buffer& buffer = slot_buffers[entry.buffer_id];
                entry.copy.dst_offset += staging.offset;
                buffer.MarkUsage(entry.copy.src_offset, entry.copy.size);
                download.copies.push_back(BufferCopy{
                    .src_offset = buffer.CpuAddr() + entry.copy.src_offset,
                    .dst_offset = entry.copy.dst_offset,
                    .size = entry.copy.size,
                });
            }
            std::ranges::stable_sort(copies, {}, &Copy::buffer_id);
            boost::container::small_vector<BufferCopy, 16> buffer_copies;
            for (size_t i = 0; i < copies.size();) {
                const BufferId buffer_id = copies[i].buffer_id;
                Buffer& buffer = slot_buffers[buffer_id];
                buffer_copies.clear();
                while (i < copies.size() && copies[i].buffer_id == buffer_id) {
                    buffer_copies.push_back(copies[i++].copy);
                }
                // Mapped buffers too: the GPU thread's later work may write them before the copy
                // is read.
                runtime.CopyBuffer(staging.buffer, buffer, buffer_copies, true);
            }
            download.staging = staging;
        }
        if (check && !check_copies.empty()) {
            // The same bytes again, from the same point of the GPU's work: what a synchronous
            // flush would have written.
            check->staging = runtime.DownloadStagingBuffer(check_size, true);
            for (Copy& entry : check_copies) {
                Buffer& buffer = slot_buffers[entry.buffer_id];
                entry.copy.dst_offset += check->staging.offset;
                buffer.MarkUsage(entry.copy.src_offset, entry.copy.size);
                runtime.CopyBuffer(check->staging.buffer, buffer, std::span{&entry.copy, 1}, true);
                check->copies.push_back(BufferCopy{
                    .src_offset = buffer.CpuAddr() + entry.copy.src_offset,
                    .dst_offset = entry.copy.dst_offset,
                    .size = entry.copy.size,
                });
                if (check_only) {
                    check->own.Add(buffer.CpuAddr() + entry.copy.src_offset, entry.copy.size);
                }
            }
            if (!check->kept.Empty()) {
                check->landed_bytes.resize(check_size);
            }
            for (const LandedCopy& landed : landed_copies) {
                std::ranges::copy(landed.as_landed, check->landed_bytes.data() + landed.offset);
            }
            ++(early ? read_check.early_recorded
                     : (check_only ? read_check.alone_recorded : read_check.reads_recorded));
            download.check = std::move(check);
        }
        // A read waits for its copies; an early download's go with the next submission.
        download.tick = early ? runtime.QueueForHostRead() : runtime.SubmitForHostRead();
        if (early) {
            ++pending_early_downloads;
            early_bytes_this_frame += total_size_bytes;
        }
        read_downloads.push_back(std::move(download));
        VideoCore::g_read_downloads.fetch_add(1, std::memory_order_release);
    }
}

template <class P>
bool BufferCache<P>::ResolvePendingReadDownload(ReadDownload& download) {
    if (!download.pending) {
        return true;
    }
    const u64 t = download.pending->tick.load(std::memory_order_acquire);
    if (t == 0) {
        return false;
    }
    if (t == ~u64{0}) {
        // Cancelled at shutdown: no staging buffer was allocated.
        download.copies.clear();
        download.write_ranges.Clear();
        download.clean_ranges.Clear();
        if (download.speculative_clean_ranges) {
            download.speculative_clean_ranges->Clear();
        }
        download.tick = 0;
        download.pending.reset();
        return true;
    }
    download.staging = download.pending->staging;
    const u64 base_offset = download.staging.offset;
    for (BufferCopy& copy : download.copies) {
        copy.dst_offset += base_offset;
    }
    download.tick = t;
    download.pending.reset();
    return true;
}

template <class P>
template <typename Handle>
Nx2UnlentReadDownload<Handle, typename P::Async_Buffer>
BufferCache<P>::PrepareUnlentDownloadRanges(std::span<const std::pair<DAddr, u64>> ranges,
                                            bool early,
                                            std::span<const std::pair<DAddr, u64>> extra) {
    Nx2UnlentReadDownload<Handle, Async_Buffer> out;
    out.early = early;
    if constexpr (USE_MEMORY_MAPS) {
        struct Copy {
            BufferId buffer_id;
            BufferCopy copy;
        };
        boost::container::small_vector<Copy, 16> copies;
        ReadDownload download;
        download.early = early;
        u64 total_size_bytes = 0;
        const auto add_copy = [&](BufferId buffer_id, DAddr buffer_addr, DAddr begin, DAddr end,
                                  bool speculative) {
            copies.push_back({buffer_id, BufferCopy{
                                             .src_offset = begin - buffer_addr,
                                             .dst_offset = total_size_bytes,
                                             .size = end - begin,
                                         }});
            total_size_bytes += Common::AlignUp(end - begin, 64);
            download.AddCopyRange(begin, end - begin, speculative);
            if (!speculative) {
                read_download_ranges.Add(begin, end - begin);
            }
        };
        boost::container::small_vector<std::pair<DAddr, DAddr>, 8> gaps;
        const auto record_range = [&](DAddr range_addr, u64 range_size, bool speculative) {
            ForEachBufferInRange(range_addr, range_size, [&](BufferId buffer_id, Buffer& buffer) {
                const DAddr buffer_addr = buffer.CpuAddr();
                const DAddr begin = (std::max)(range_addr, buffer_addr);
                const DAddr end =
                    (std::min)(range_addr + range_size, buffer_addr + buffer.SizeBytes());
                if (begin >= end) {
                    return;
                }
                memory_tracker.ForEachDownloadRange(
                    begin, end - begin, false, [&](u64 run_addr, u64 run_size) {
                        gpu_modified_ranges.ForEachInRange(
                            run_addr, run_size, [&](DAddr start, DAddr range_end) {
                                gaps.clear();
                                DAddr next = start;
                                read_download_ranges.ForEachInRange(
                                    start, range_end - start, [&](DAddr lower, DAddr upper) {
                                        if (lower > next) {
                                            gaps.emplace_back(next, lower);
                                        }
                                        next = (std::max)(next, upper);
                                    });
                                if (next < range_end) {
                                    gaps.emplace_back(next, range_end);
                                }
                                for (const auto& [gap_begin, gap_end] : gaps) {
                                    add_copy(buffer_id, buffer_addr, gap_begin, gap_end,
                                             speculative);
                                }
                            });
                        if (!speculative) {
                            ClearFenceDownloads(run_addr, run_size);
                        }
                    });
            });
        };
        for (const auto& [range_addr, range_size] : ranges) {
            record_range(range_addr, range_size, false);
        }
        download.first_extra_copy = copies.size();
        if (!copies.empty()) {
            for (const auto& [range_addr, range_size] : extra) {
                if (range_size != 0) {
                    record_range(range_addr, range_size, true);
                }
            }
        }
        if (copies.empty()) {
            return out;
        }
        out.copies.reserve(copies.size());
        for (const Copy& entry : copies) {
            Buffer& buffer = slot_buffers[entry.buffer_id];
            buffer.MarkUsage(entry.copy.src_offset, entry.copy.size);
            download.copies.push_back(BufferCopy{
                .src_offset = buffer.CpuAddr() + entry.copy.src_offset,
                .dst_offset = entry.copy.dst_offset,
                .size = entry.copy.size,
            });
            out.copies.push_back(Nx2UnlentReadCopy<Handle>{
                .src = buffer.Handle(),
                .region = entry.copy,
            });
        }
        out.total_size_bytes = total_size_bytes;
        out.pending = std::make_shared<Nx2PendingReadTick<Async_Buffer>>();
        download.pending = out.pending;
        if (early) {
            ++pending_early_downloads;
            early_bytes_this_frame += total_size_bytes;
        }
        read_downloads.push_back(std::move(download));
        VideoCore::g_read_downloads.fetch_add(1, std::memory_order_release);
    }
    return out;
}

template <class P>
template <typename Handle>
Nx2UnlentReadDownload<Handle, typename P::Async_Buffer>
BufferCache<P>::PrepareUnlentReadDownload(DAddr device_addr, u64 size) {
    Nx2UnlentReadDownload<Handle, Async_Buffer> out;
    if constexpr (USE_MEMORY_MAPS) {
        WriteCompletedReadDownloads();
        boost::container::small_vector<std::pair<DAddr, u64>, 16> ranges{{device_addr, size}};
        if (!early_pages.empty()) {
            for (const DAddr page : early_pages) {
                ranges.emplace_back(page, DEVICE_PAGESIZE);
            }
            early_pages.clear();
        }
        if (download_cpu_read_ranges.load(std::memory_order_relaxed)) {
            download_cpu_read_ranges.store(false, std::memory_order_release);
            cpu_read_ranges.ForEach([&](DAddr lower, DAddr upper) {
                gpu_modified_ranges.ForEachInRange(
                    lower, upper - lower,
                    [&](DAddr start, DAddr end) { ranges.emplace_back(start, end - start); });
            });
        }
        const auto extra = AdjacentReadRanges(device_addr, size);
        out = PrepareUnlentDownloadRanges<Handle>(ranges, false, extra);
    }
    return out;
}

template <class P>
template <typename Handle>
Nx2UnlentReadDownload<Handle, typename P::Async_Buffer>
BufferCache<P>::PrepareUnlentEarlyDownload() {
    Nx2UnlentReadDownload<Handle, Async_Buffer> out;
    if constexpr (USE_MEMORY_MAPS) {
        if (early_pages.empty()) {
            return out;
        }
        boost::container::small_vector<std::pair<DAddr, u64>, 8> pages;
        for (const DAddr page : early_pages) {
            pages.emplace_back(page, DEVICE_PAGESIZE);
        }
        early_pages.clear();
        if (pending_early_downloads >= MaxPendingEarlyDownloads ||
            early_bytes_this_frame >= EarlyBytesPerFrame) {
            return out;
        }
        out = PrepareUnlentDownloadRanges<Handle>(pages, true);
    }
    return out;
}

template <class P>
template <typename Handle>
void BufferCache<P>::PlayUnlentReadDownload(
    const Nx2UnlentReadDownload<Handle, Async_Buffer>& download) {
    if constexpr (USE_MEMORY_MAPS) {
        if (!download.pending || download.copies.empty()) {
            return;
        }
        const Async_Buffer staging =
            runtime.DownloadStagingBuffer(download.total_size_bytes, true);
        boost::container::small_vector<Nx2ListPageCopy<Handle>, 4> batch;
        batch.reserve(download.copies.size());
        for (const auto& copy : download.copies) {
            if (!copy.src || !staging.buffer) {
                continue;
            }
            BufferCopy region = copy.region;
            region.dst_offset += staging.offset;
            batch.push_back(Nx2ListPageCopy<Handle>{
                .src = copy.src,
                .dst = staging.buffer,
                .region = region,
                .stamp = nullptr,
                .replaces = false,
            });
        }
        if (!batch.empty()) {
            if constexpr (requires { runtime.RecordListPageCopiesDirect(batch); }) {
                runtime.RecordListPageCopiesDirect(batch);
            }
        }
        // RecordListPageCopiesDirect already switched outside render pass and emitted the
        // host-read barrier directly on the scheduler without touching BufferArena.
        u64 tick{};
        if constexpr (requires {
                          runtime.SubmitUnlentHostRead();
                          runtime.QueueUnlentHostRead();
                      }) {
            tick = download.early ? runtime.QueueUnlentHostRead() : runtime.SubmitUnlentHostRead();
        } else if constexpr (requires { runtime.SubmitUnlentHostRead(); }) {
            tick = runtime.SubmitUnlentHostRead();
        } else {
            tick = download.early ? runtime.QueueForHostRead() : runtime.SubmitForHostRead();
        }
        download.pending->staging = staging;
        download.pending->tick.store(tick, std::memory_order_release);
        download.pending->tick.notify_all();
    }
}

template <class P>
std::optional<u64> BufferCache<P>::FinishReadDownloads(DAddr device_addr, u64 size) {
    std::unique_lock lock{mutex};
    // The newest one over the range: those before it are written first.
    u64 tick{};
    bool has_tick = false;
    std::shared_ptr<Nx2PendingReadTick<Async_Buffer>> pending;
    const bool finished_only = VideoCore::AsyncReadback::t_finished_reads_only;
    const bool plays_pending = VideoCore::AsyncReadback::t_plays_read_downloads;
    for (ReadDownload& download : read_downloads) {
        // EDEN_NX2_READ_CHECK: a check alone is waited for too, as its read's download.
        if (download.write_ranges.Intersects(device_addr, size) ||
            (download.check && download.check->own.Intersects(device_addr, size))) {
            if (!ResolvePendingReadDownload(download)) {
                if (finished_only || plays_pending) {
                    continue;
                }
                pending = download.pending;
                has_tick = false;
                continue;
            }
            if (finished_only && !runtime.IsFree(download.tick)) {
                continue;
            }
            pending.reset();
            tick = download.tick;
            has_tick = true;
        }
    }
    if (!has_tick && !pending) {
        return std::nullopt;
    }
    u64 waited = 0;
    if (pending) {
        lock.unlock();
        const u64 wait_start = VideoCore::AsyncReadback::Now();
        pending->tick.wait(0, std::memory_order_acquire);
        const u64 resolved = pending->tick.load(std::memory_order_acquire);
        if (resolved != 0 && resolved != ~u64{0} && !runtime.IsFree(resolved)) {
            runtime.WaitForHostRead(resolved);
        }
        waited = (std::max)(VideoCore::AsyncReadback::Now() - wait_start, u64{1});
        VideoCore::AsyncReadback::CountHostWait(waited);
        lock.lock();
        if (resolved == 0 || resolved == ~u64{0}) {
            return waited;
        }
        tick = resolved;
    } else if (!runtime.IsFree(tick)) {
        lock.unlock();
        const u64 wait_start = VideoCore::AsyncReadback::Now();
        runtime.WaitForHostRead(tick);
        waited = (std::max)(VideoCore::AsyncReadback::Now() - wait_start, u64{1});
        VideoCore::AsyncReadback::CountHostWait(waited);
        lock.lock();
    }
    WriteReadDownloads(tick, VideoCore::AsyncReadback::t_reading
                                  ? VideoCore::AsyncReadback::Landing::Reader
                                  : VideoCore::AsyncReadback::Landing::GpuSideWrite);
    return waited;
}

template <class P>
void BufferCache<P>::OutdateReadDownloads(DAddr device_addr, u64 size) {
    // EDEN_NX2_READ_CHECK: the GPU's copy gets newer bytes where an early download landed,
    // which no read compares. A query result copy (SyncValues) is no GPU write the cache records:
    // a synchronous flush doesn't download it, and guest memory gets the result once the query
    // cache writes it there. MarkWrittenBuffer's bytes are GPU-modified from now on, which
    // TakeEarlyLanded leaves out, and every way out of that forgets them too.
    if (!early_landed.empty()) {
        ForgetEarlyLanded(device_addr, size);
    }
    // The bytes stay GPU-modified when the downloads land, so a later read downloads them.
    if (!read_downloads.empty()) {
        const DAddr range_end = device_addr + size;
        for (ReadDownload& download : read_downloads) {
            if (device_addr >= download.max_end || range_end <= download.min_addr) {
                continue;
            }
            download.clean_ranges.Subtract(device_addr, size);
            if (download.speculative_clean_ranges) {
                download.speculative_clean_ranges->ForEachInRange(
                    device_addr, size, [&](DAddr lower, DAddr upper) {
                        download.write_ranges.Subtract(lower, upper - lower);
                    });
                download.speculative_clean_ranges->Subtract(device_addr, size);
            }
        }
        read_download_ranges.Subtract(device_addr, size);
    }
}

template <class P>
bool BufferCache<P>::WriteFinishedReadDownloads(DAddr device_addr, u64 size) {
    std::optional<u64> tick;
    for (ReadDownload& download : read_downloads) {
        if (download.write_ranges.Intersects(device_addr, size)) {
            if (!ResolvePendingReadDownload(download)) {
                return false;
            }
            tick = download.tick;
        }
    }
    if (!tick || !runtime.IsFreeNow(*tick)) {
        return false;
    }
    WriteReadDownloads(*tick);
    return true;
}

template <class P>
void BufferCache<P>::NoteWorkRecorded(bool dispatch) {
    if constexpr (USE_MEMORY_MAPS) {
        if (dispatch) {
            // Outside any render pass: the copies go right behind the dispatch.
            RecordEarlyDownloads();
        }
        // Early downloads the host GPU ran go to guest memory, where their reads then find them.
        // Check the cached timeline first (lock-free); rate-limit vkGetSemaphoreCounterValue calls.
        if (pending_early_downloads != 0 && !read_downloads.empty() &&
            ResolvePendingReadDownload(read_downloads.front())) {
            const u64 front_tick = read_downloads.front().tick;
            if (dispatch) {
                if (runtime.IsFree(front_tick) ||
                    ((++early_dispatch_checks & 7u) == 0 && runtime.IsFreeNow(front_tick))) {
                    WriteCompletedReadDownloads();
                }
            } else if ((++early_landing_checks & 31u) == 0 &&
                       (runtime.IsFree(front_tick) || runtime.IsFreeNow(front_tick))) {
                WriteCompletedReadDownloads();
            }
        }
    }
}

template <class P>
void BufferCache<P>::NoteReadBack(DAddr begin, DAddr end, bool gpu_modified) {
    if constexpr (USE_MEMORY_MAPS) {
        if (!gpu_modified && read_back_pages.empty()) {
            return;
        }
        for (DAddr page = begin; page < end; page += DEVICE_PAGESIZE) {
            auto it = std::ranges::lower_bound(read_back_pages, page, {}, &ReadBackPage::page);
            if (it == read_back_pages.end() || it->page != page) {
                // Learned from reads that find GPU writes.
                if (!gpu_modified) {
                    continue;
                }
                if (read_back_pages.size() >= MaxReadBackPages) {
                    // The page whose writes were read longest ago makes room.
                    read_back_pages.erase(
                        std::ranges::min_element(read_back_pages, {}, &ReadBackPage::last_read));
                    it = std::ranges::lower_bound(read_back_pages, page, {}, &ReadBackPage::page);
                }
                it = read_back_pages.insert(it, ReadBackPage{.page = page, .written = true});
                read_back_first.store(read_back_pages.front().page, std::memory_order_release);
                read_back_last.store(read_back_pages.back().page, std::memory_order_release);
            }
            if (!it->written) {
                // Nothing new since its last read.
                continue;
            }
            it->written = false;
            it->unread_writes = 0;
            it->reads = (std::min)(static_cast<u16>(it->reads + 1), EarlyAfterReads);
            it->last_read = ++read_back_reads;
        }
    }
}

template <class P>
bool BufferCache<P>::NoteReportPending(DAddr device_addr, u64 size) {
    if constexpr (USE_MEMORY_MAPS) {
        const DAddr page = Common::AlignDown(device_addr, DEVICE_PAGESIZE);
        if (std::ranges::binary_search(read_back_pages, page, {}, &ReadBackPage::page)) {
            pending_reports.push_back({device_addr, size, false});
            return true;
        }
    }
    return false;
}

template <class P>
void BufferCache<P>::FinishReport(DAddr device_addr, u64 size) {
    const auto it = std::ranges::find_if(pending_reports, [&](const PendingReport& report) {
        return report.addr == device_addr && report.size == size;
    });
    if (it != pending_reports.end()) {
        pending_reports.erase(it);
    }
}

template <class P>
void BufferCache<P>::NoteReadBackWrite(DAddr device_addr, u64 size) {
    if constexpr (USE_MEMORY_MAPS) {
        for (PendingReport& report : pending_reports) {
            if (report.addr < device_addr + size && device_addr < report.addr + report.size) {
                report.rewritten = true;
            }
        }
        if (read_back_pages.empty()) {
            return;
        }
        const DAddr end = device_addr + size;
        for (auto it = std::ranges::lower_bound(read_back_pages,
                                                Common::AlignDown(device_addr, DEVICE_PAGESIZE), {},
                                                &ReadBackPage::page);
             it != read_back_pages.end() && it->page < end; ++it) {
            it->written = true;
            if (it->unread_writes < MaxUnreadWrites) {
                ++it->unread_writes;
            } else {
                // The guest no longer reads it after its writes.
                it->reads = 0;
            }
            if (it->reads >= EarlyAfterReads &&
                std::ranges::find(early_pages, it->page) == early_pages.end()) {
                early_pages.push_back(it->page);
            }
        }
    }
}

template <class P>
void BufferCache<P>::RecordEarlyDownloads() {
    if constexpr (USE_MEMORY_MAPS) {
        if (early_pages.empty()) {
            return;
        }
        boost::container::small_vector<std::pair<DAddr, u64>, 8> pages;
        for (const DAddr page : early_pages) {
            pages.emplace_back(page, DEVICE_PAGESIZE);
        }
        early_pages.clear();
        // Bounded: past it, the reads of these pages flush on demand.
        if (pending_early_downloads >= MaxPendingEarlyDownloads ||
            early_bytes_this_frame >= EarlyBytesPerFrame) {
            return;
        }
        RecordReadDownload(pages, pages, true);
    }
}

template <class P>
bool BufferCache<P>::EarlyDownloadServes(DAddr device_addr, u64 size) const {
    if (std::ranges::any_of(read_downloads, [&](const ReadDownload& download) {
            return download.early && download.write_ranges.Intersects(device_addr, size);
        })) {
        return true;
    }
    for (DAddr page = Common::AlignDown(device_addr, DEVICE_PAGESIZE); page < device_addr + size;
         page += DEVICE_PAGESIZE) {
        const auto it = early_landed.find(page);
        if (it != early_landed.end() && it->second.bytes.Intersects(device_addr, size)) {
            return true;
        }
    }
    return false;
}

template <class P>
void BufferCache<P>::NoteEarlyLanded(const ReadDownload& download,
                                     const Common::RangeSet<DAddr>& cpu_written) {
    // Pages no read came for since keep theirs until a download lands there. Bounded: past it,
    // their reads are not compared.
    if (early_landed.size() >= 4 * MaxReadBackPages) {
        early_landed.clear();
    }
    download.clean_ranges.ForEach([&](DAddr start, DAddr end) {
        Common::RangeSet<DAddr> landed;
        landed.Add(start, end - start);
        cpu_written.ForEachInRange(start, end - start, [&](DAddr lower, DAddr upper) {
            landed.Subtract(lower, upper - lower);
        });
        landed.ForEach([&](DAddr lower, DAddr upper) {
            for (DAddr page = Common::AlignDown(lower, DEVICE_PAGESIZE); page < upper;
                 page += DEVICE_PAGESIZE) {
                const DAddr from = (std::max)(lower, page);
                const DAddr to = (std::min)(upper, page + DEVICE_PAGESIZE);
                EarlyLanded& entry = early_landed[page];
                entry.as_landed.resize(DEVICE_PAGESIZE);
                device_memory.ReadBlockUnsafe(from, entry.as_landed.data() + (from - page),
                                              to - from);
                entry.bytes.Add(from, to - from);
            }
        });
    });
}

template <class P>
template <typename Func>
void BufferCache<P>::TakeEarlyLanded(DAddr device_addr, u64 size, Func&& func) {
    for (DAddr page = Common::AlignDown(device_addr, DEVICE_PAGESIZE); page < device_addr + size;
         page += DEVICE_PAGESIZE) {
        const auto it = early_landed.find(page);
        if (it == early_landed.end()) {
            continue;
        }
        Common::RangeSet<DAddr> taken;
        it->second.bytes.ForEachInRange(
            device_addr, size, [&](DAddr lower, DAddr upper) { taken.Add(lower, upper - lower); });
        // A newer GPU write's bytes are the read's own again.
        gpu_modified_ranges.ForEachInRange(page, DEVICE_PAGESIZE, [&](DAddr lower, DAddr upper) {
            taken.Subtract(lower, upper - lower);
        });
        taken.ForEach([&](DAddr lower, DAddr upper) {
            func(lower, upper, it->second.as_landed.data() + (lower - page));
            it->second.bytes.Subtract(lower, upper - lower);
        });
        if (it->second.bytes.Empty()) {
            early_landed.erase(it);
        }
    }
}

template <class P>
void BufferCache<P>::ForgetRewrittenEarlyLanded(DAddr device_addr, u64 size) {
    std::array<u8, DEVICE_PAGESIZE> guest;
    for (DAddr page = Common::AlignDown(device_addr, DEVICE_PAGESIZE); page < device_addr + size;
         page += DEVICE_PAGESIZE) {
        const auto it = early_landed.find(page);
        if (it == early_landed.end()) {
            continue;
        }
        EarlyLanded& entry = it->second;
        Common::RangeSet<DAddr> rewritten;
        entry.bytes.ForEachInRange(device_addr, size, [&](DAddr lower, DAddr upper) {
            const u64 length = upper - lower;
            device_memory.ReadBlockUnsafe(lower, guest.data(), length);
            const u8* const landed = entry.as_landed.data() + (lower - page);
            for (u64 i = 0; i < length;) {
                if (guest[i] == landed[i]) {
                    ++i;
                    continue;
                }
                u64 end = i + 1;
                while (end < length && guest[end] != landed[end]) {
                    ++end;
                }
                rewritten.Add(lower + i, end - i);
                i = end;
            }
        });
        rewritten.ForEach(
            [&](DAddr lower, DAddr upper) { entry.bytes.Subtract(lower, upper - lower); });
        if (entry.bytes.Empty()) {
            early_landed.erase(it);
        }
    }
}

template <class P>
void BufferCache<P>::ForgetEarlyLanded(DAddr device_addr, u64 size) {
    for (DAddr page = Common::AlignDown(device_addr, DEVICE_PAGESIZE); page < device_addr + size;
         page += DEVICE_PAGESIZE) {
        const auto it = early_landed.find(page);
        if (it == early_landed.end()) {
            continue;
        }
        it->second.bytes.Subtract(device_addr, size);
        if (it->second.bytes.Empty()) {
            early_landed.erase(it);
        }
    }
}

template <class P>
void BufferCache<P>::WriteReadDownloads(u64 tick, VideoCore::AsyncReadback::Landing landed_by) {
    if (!ReadChecks()) {
        size_t completed = 0;
        while (completed < read_downloads.size() &&
               ResolvePendingReadDownload(read_downloads[completed]) &&
               read_downloads[completed].tick <= tick) {
            ++completed;
        }
        // Drop bytes from earlier completed downloads that a later completed download in the
        // same batch immediately overwrites; clean_ranges stay intact.
        for (size_t i = 0; i + 1 < completed; ++i) {
            ReadDownload& earlier = read_downloads[i];
            if (earlier.write_ranges.Empty()) {
                continue;
            }
            for (size_t j = i + 1; j < completed; ++j) {
                const ReadDownload& later = read_downloads[j];
                if (later.write_ranges.Empty() || later.min_addr >= earlier.max_end ||
                    later.max_end <= earlier.min_addr) {
                    continue;
                }
                later.write_ranges.ForEach([&](DAddr start, DAddr end) {
                    earlier.write_ranges.Subtract(start, end - start);
                });
                if (earlier.write_ranges.Empty()) {
                    break;
                }
            }
        }
    }
    while (!read_downloads.empty() && ResolvePendingReadDownload(read_downloads.front()) &&
           read_downloads.front().tick <= tick) {
        ReadDownload& download = read_downloads.front();
        // Guest memory this writes, and what its read check reads. The guest CPU writes
        // collected from now on store their bytes once this download is in guest memory.
        DAddr landing_begin = ~DAddr{0};
        DAddr landing_end = 0;
        const auto cover = [&](const BufferCopy& copy) {
            landing_begin = (std::min)(landing_begin, static_cast<DAddr>(copy.src_offset));
            landing_end =
                (std::max)(landing_end, static_cast<DAddr>(copy.src_offset + copy.size));
        };
        std::ranges::for_each(download.copies, cover);
        if (download.check) {
            std::ranges::for_each(download.check->copies, cover);
        }
        const VideoCore::DownloadLanding landing{landing_begin, landing_end};
        // CPU writes are collected before they reach guest memory, and stay pending until
        // applied, which takes them out of write_ranges (ClaimCpuWrites): either way they
        // keep their bytes.
        const Common::RangeSet<DAddr> cpu_written = PendingCpuWriteRanges();
        for (size_t i = download.first_extra_copy; i < download.copies.size(); ++i) {
            const BufferCopy& copy = download.copies[i];
            const DAddr end = copy.src_offset + copy.size;
            for (DAddr start = copy.src_offset; start < end;) {
                const DAddr page_end = Common::AlignDown(start, DEVICE_PAGESIZE) +
                                       DEVICE_PAGESIZE;
                const DAddr stop = (std::min)(end, page_end);
                if (!memory_tracker.IsRegionGpuModified(start, stop - start) ||
                    memory_tracker.IsRegionCpuModified(start, stop - start)) {
                    download.speculative_clean_ranges->Subtract(start, stop - start);
                    download.write_ranges.Subtract(start, stop - start);
                }
                start = stop;
            }
        }
        const u8* const base = download.staging.mapped_span.data();
        for (const BufferCopy& copy : download.copies) {
            const DAddr copy_addr = static_cast<DAddr>(copy.src_offset);
            const u8* const data = base + (copy.dst_offset - download.staging.offset);
            download.write_ranges.ForEachInRange(
                copy_addr, copy.size, [&](DAddr start, DAddr end) {
                    WriteDownloadedMemory(cpu_written, start, data + (start - copy_addr),
                                          end - start);
                });
        }
        // EDEN_NX2_READ_CHECK: what early downloads brought, for the reads they serve.
        if (download.early && ReadChecks()) {
            NoteEarlyLanded(download, cpu_written);
        }
        // EDEN_NX2_READ_CHECK: what later reads' checks find of an earlier download where they kept its bytes.
        for (size_t later = 1; later < read_downloads.size(); ++later) {
            if (read_downloads[later].check) {
                NoteLandedBytes(*read_downloads[later].check, download.write_ranges,
                                cpu_written);
            }
        }
        if (download.check) {
            CheckReadDownload(*download.check, cpu_written, landed_by);
            async_buffers_death_ring.push_back(download.check->staging);
        }
        // A query result older than these bytes lands over them later: they stay
        // GPU-modified, for a later read to download again.
        for (const PendingReport& report : pending_reports) {
            if (report.rewritten) {
                download.clean_ranges.Subtract(report.addr, report.size);
                if (download.speculative_clean_ranges) {
                    download.speculative_clean_ranges->Subtract(report.addr, report.size);
                }
                read_download_ranges.Subtract(report.addr, report.size);
            }
        }
        download.clean_ranges.ForEach([&](DAddr start, DAddr end) {
            gpu_modified_ranges.Subtract(start, end - start);
            read_download_ranges.Subtract(start, end - start);
        });
        if (download.speculative_clean_ranges) {
            download.speculative_clean_ranges->ForEach([&](DAddr start, DAddr end) {
                gpu_modified_ranges.Subtract(start, end - start);
            });
        }
        // As a synchronous download leaves them: pages without GPU-modified bytes left are
        // clean in the tracker too.
        const auto clean_tracker = [&](DAddr start, DAddr end) {
            const DAddr last = Common::AlignUp(end, DEVICE_PAGESIZE);
            for (DAddr page = Common::AlignDown(start, DEVICE_PAGESIZE); page < last;
                 page += DEVICE_PAGESIZE) {
                if (!gpu_modified_ranges.Intersects(page, DEVICE_PAGESIZE)) {
                    memory_tracker.UnmarkRegionAsGpuModified(page, DEVICE_PAGESIZE);
                }
            }
        };
        download.clean_ranges.ForEach(clean_tracker);
        if (download.speculative_clean_ranges) {
            download.speculative_clean_ranges->ForEach(clean_tracker);
        }
        // Freed by the GPU thread (TickFrame). A read check alone has none.
        if (!download.copies.empty()) {
            async_buffers_death_ring.push_back(download.staging);
        }
        if (download.early) {
            --pending_early_downloads;
        }
        read_downloads.pop_front();
        VideoCore::g_read_downloads.fetch_sub(1, std::memory_order_release);
    }
}

template <class P>
void BufferCache<P>::WriteCompletedReadDownloads() {
    if (read_downloads.empty() || !ResolvePendingReadDownload(read_downloads.front()) ||
        !runtime.IsFree(read_downloads.front().tick)) {
        return;
    }
    u64 max_free_tick = read_downloads.front().tick;
    for (size_t i = 1; i < read_downloads.size(); ++i) {
        if (!ResolvePendingReadDownload(read_downloads[i]) ||
            !runtime.IsFree(read_downloads[i].tick)) {
            break;
        }
        max_free_tick = read_downloads[i].tick;
    }
    WriteReadDownloads(max_free_tick);
}

template <class P>
bool BufferCache<P>::ReadDownloadsCover(DAddr device_addr, u64 size) const {
    bool covered = true;
    gpu_modified_ranges.ForEachInRange(device_addr, size, [&](DAddr start, DAddr end) {
        DAddr next = start;
        read_download_ranges.ForEachInRange(start, end - start, [&](DAddr lower, DAddr upper) {
            covered = covered && lower <= next;
            next = (std::max)(next, upper);
        });
        covered = covered && next >= end;
    });
    return covered;
}

template <class P>
void BufferCache<P>::CheckReadDownload(const ReadCheck& check,
                                       const Common::RangeSet<DAddr>& cpu_written,
                                       VideoCore::AsyncReadback::Landing landing) {
    // Guest memory now holds this download and the earlier ones: compare it with the synchronous
    // copy, except where a newer value replaced it since (CPU writes, ClearDownload). Writes
    // collected since the download was written count as newer too. Where an earlier download
    // brought the bytes (kept), the synchronous flush of its own read left them, and guest memory
    // keeps what the GPU's side writes there after that, as without these downloads: those bytes
    // are compared as they landed (NoteLandedBytes).
    const Common::RangeSet<DAddr> cpu_written_since = PendingCpuWriteRanges();
    const u8* const base = check.staging.mapped_span.data();
    enum class Source : u8 {
        Own,    ///< This download brings it
        Kept,   ///< An earlier one was to bring it, and hasn't
        Landed, ///< An earlier one brought it
    };
    enum class Result : u8 {
        Same,
        Rewritten, ///< Newer bytes since an earlier download landed it
        Differs,   ///< This download's bytes differ
        Outdated,  ///< An earlier download's bytes differ: the GPU wrote them since
        NotLanded, ///< No earlier download wrote it
    };
    const auto report = [this, &check, landing](Result result, DAddr address, u64 size, u8 found,
                                                u8 wanted) {
        if (result == Result::Rewritten) {
            read_check.rewritten += size;
            if (read_check.logged_rewrites++ < 16) {
                LOG_INFO(HW_GPU,
                         "Read download check: guest memory {:#x}+{:#x} got newer bytes after an "
                         "earlier read's download brought it, as it does after synchronous "
                         "flushes: not compared (written by {})",
                         address, size, VideoCore::ReadCheckWrites::Find(address, size));
            }
            return;
        }
        read_check.mismatched += size;
        read_check.mismatched_by_landing[static_cast<size_t>(landing)] += size;
        if (read_check.logged++ >= 16) {
            return;
        }
        const char* const why =
            result == Result::Outdated
                ? ": an earlier read's download brought it, and the GPU wrote it since without "
                  "taking it out of that download"
                : (result == Result::NotLanded ? ": no earlier read's download wrote it" : "");
        LOG_ERROR(HW_GPU,
                  "Read download check: guest memory {:#x}+{:#x} differs from a synchronous "
                  "flush ({:#04x} for {:#04x} at its start){}; {} download of [{:#x}, {:#x}), "
                  "written to guest memory by {}",
                  address, size, found, wanted, why,
                  check.early ? "early" : (check.own.Empty() ? "read" : "check-only"),
                  check.read_begin, check.read_end,
                  VideoCore::AsyncReadback::landing_names[static_cast<size_t>(landing)]);
    };
    std::vector<u8> guest;
    std::vector<Source> sources;
    for (const BufferCopy& copy : check.copies) {
        const DAddr copy_addr = static_cast<DAddr>(copy.src_offset);
        const u64 copy_offset = copy.dst_offset - check.staging.offset;
        const u8* const expected = base + copy_offset;
        const u8* const landed =
            check.landed_bytes.empty() ? nullptr : check.landed_bytes.data() + copy_offset;
        Common::RangeSet<DAddr> compared;
        compared.Add(copy_addr, copy.size);
        const auto take_out = [&](const Common::RangeSet<DAddr>& taken) {
            taken.ForEachInRange(copy_addr, copy.size, [&](DAddr lower, DAddr upper) {
                compared.Subtract(lower, upper - lower);
            });
        };
        take_out(check.changed);
        take_out(cpu_written);
        take_out(cpu_written_since);
        compared.ForEach([&](DAddr start, DAddr end) {
            const u64 length = end - start;
            guest.resize(length);
            device_memory.ReadBlockUnsafe(start, guest.data(), length);
            read_check.compared += length;
            const u64 offset = start - copy_addr;
            sources.assign(length, Source::Own);
            const auto mark = [&](const Common::RangeSet<DAddr>& ranges, Source source) {
                ranges.ForEachInRange(start, length, [&](DAddr lower, DAddr upper) {
                    std::fill(sources.begin() + static_cast<std::ptrdiff_t>(lower - start),
                              sources.begin() + static_cast<std::ptrdiff_t>(upper - start), source);
                });
            };
            mark(check.kept, Source::Kept);
            mark(check.landed, Source::Landed);
            const auto result_at = [&](u64 i) {
                const u8 wanted = expected[offset + i];
                switch (sources[i]) {
                case Source::Own:
                    return guest[i] == wanted ? Result::Same : Result::Differs;
                case Source::Kept:
                    return guest[i] == wanted ? Result::Same : Result::NotLanded;
                case Source::Landed:
                    if (guest[i] != landed[offset + i]) {
                        return Result::Rewritten;
                    }
                    return guest[i] == wanted ? Result::Same : Result::Outdated;
                }
                return Result::Same;
            };
            for (u64 i = 0; i < length;) {
                const Result result = result_at(i);
                if (result == Result::Same) {
                    ++i;
                    continue;
                }
                u64 run_end = i + 1;
                while (run_end < length && result_at(run_end) == result) {
                    ++run_end;
                }
                report(result, start + i, run_end - i, guest[i], expected[offset + i]);
                i = run_end;
            }
        });
    }
    ++read_check.checked;
    const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::seconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    if (now >= read_check.last_log + 10) {
        read_check.last_log = now;
        LOG_INFO(HW_GPU,
                 "Read download check (EDEN_NX2_READ_CHECK): {} downloads compared "
                 "with a synchronous flush, {} KiB; {} bytes differ (landed by the reading "
                 "thread {}, by a GPU-side write {}, after the host GPU ran them {}), {} "
                 "GPU-modified bytes no download brought (both must stay 0); {} bytes got newer "
                 "values after an earlier read's download brought them (not compared)",
                 read_check.checked, read_check.compared / 1024, read_check.mismatched,
                 read_check.mismatched_by_landing[0], read_check.mismatched_by_landing[1],
                 read_check.mismatched_by_landing[2], read_check.uncovered, read_check.rewritten);
    }
}

template <class P>
void BufferCache<P>::NoteLandedBytes(ReadCheck& check, const Common::RangeSet<DAddr>& written,
                                     const Common::RangeSet<DAddr>& cpu_written) {
    if (check.kept.Empty()) {
        return;
    }
    for (const BufferCopy& copy : check.copies) {
        const DAddr copy_addr = static_cast<DAddr>(copy.src_offset);
        u8* const landed = check.landed_bytes.data() + (copy.dst_offset - check.staging.offset);
        written.ForEachInRange(copy_addr, copy.size, [&](DAddr lower, DAddr upper) {
            check.kept.ForEachInRange(lower, upper - lower, [&](DAddr start, DAddr end) {
                device_memory.ReadBlockUnsafe(start, landed + (start - copy_addr), end - start);
                check.landed.Add(start, end - start);
                // A guest write collected and not yet applied kept its bytes from the download:
                // newer than both copies, as a synchronous flush leaves it. Applied before this
                // check lands, it no longer counts as collected, and would read as landed.
                cpu_written.ForEachInRange(start, end - start, [&](DAddr from, DAddr to) {
                    check.changed.Add(from, to - from);
                });
            });
        });
    }
}

template <class P>
void BufferCache<P>::ClearDownload(DAddr device_addr, u64 size) {
    if (const std::optional<u64> waited = FinishReadDownloads(device_addr, size)) {
        VideoCore::AsyncReadback::CountClearLanding(*waited);
    }
    ClearReplacedDownload(device_addr, size);
}

template <class P>
void BufferCache<P>::ClearReplacedDownload(DAddr device_addr, u64 size) {
    ClearFenceDownloads(device_addr, size);
    // EDEN_NX2_READ_CHECK: a newer value there, as without early downloads.
    if (!early_landed.empty()) {
        ForgetEarlyLanded(device_addr, size);
    }
    if (!read_downloads.empty()) {
        const DAddr range_end = device_addr + size;
        for (ReadDownload& download : read_downloads) {
            if (device_addr >= download.max_end || range_end <= download.min_addr) {
                continue;
            }
            download.write_ranges.Subtract(device_addr, size);
            download.clean_ranges.Subtract(device_addr, size);
            if (download.speculative_clean_ranges) {
                download.speculative_clean_ranges->Subtract(device_addr, size);
            }
            if (download.check) {
                download.check->changed.Add(device_addr, size);
            }
        }
        read_download_ranges.Subtract(device_addr, size);
    }
}

template <class P>
void BufferCache<P>::ClearFenceDownloads(DAddr device_addr, u64 size) {
    for (auto& ranges : pending_download_ranges) {
        if (!ranges.Empty()) {
            ranges.Subtract(device_addr, size);
        }
    }
    if (!uncommitted_gpu_modified_ranges.Empty()) {
        uncommitted_gpu_modified_ranges.Subtract(device_addr, size);
    }
    for (auto& interval_set : committed_gpu_modified_ranges) {
        if (!interval_set.Empty()) {
            interval_set.Subtract(device_addr, size);
        }
    }
}

template <class P>
bool BufferCache<P>::DMACopy(
    GPUVAddr src_address, GPUVAddr dest_address, u64 amount,
    boost::container::small_vector<std::pair<DAddr, size_t>, 4>* gpu_written_dest) {
    ApplyDeferredPageWrites();
    const std::optional<DAddr> cpu_src_address = gpu_memory->GpuToCpuAddress(src_address);
    const std::optional<DAddr> cpu_dest_address = gpu_memory->GpuToCpuAddress(dest_address);
    if (!cpu_src_address || !cpu_dest_address) {
        return false;
    }
    const bool source_dirty = IsRegionRegistered(*cpu_src_address, amount);
    const bool dest_dirty = IsRegionRegistered(*cpu_dest_address, amount);
    if (!source_dirty && !dest_dirty) {
        return false;
    }
    // GPU-written list words owed in either range land first (Nx2ListIndirect): the guest copy
    // below would take the source's placeholders, and a word the copy covers in part keeps its
    // other bytes.
    Nx2LandOwed(*cpu_src_address, amount);
    Nx2LandOwed(*cpu_dest_address, amount);

    ClearDownload(*cpu_dest_address, amount);
    MarkVertexBuffersStale(*cpu_dest_address, amount);
    NoteUniformWrite(*cpu_dest_address, amount);

    BufferId buffer_a;
    BufferId buffer_b;
    do {
        channel_state->has_deleted_buffers = false;
        buffer_a = FindBuffer(*cpu_src_address, static_cast<u32>(amount), false);
        buffer_b = FindBuffer(*cpu_dest_address, static_cast<u32>(amount), false);
    } while (channel_state->has_deleted_buffers);
    auto& src_buffer = slot_buffers[buffer_a];
    auto& dest_buffer = slot_buffers[buffer_b];
    SynchronizeBuffer(src_buffer, *cpu_src_address, static_cast<u32>(amount),
                      Tegra::Nx2ListIndirect::OwedReader::Bind, false);
    SynchronizeBuffer(dest_buffer, *cpu_dest_address, static_cast<u32>(amount),
                      Tegra::Nx2ListIndirect::OwedReader::Bind, false);
    std::array copies{BufferCopy{
        .src_offset = src_buffer.Offset(*cpu_src_address),
        .dst_offset = dest_buffer.Offset(*cpu_dest_address),
        .size = amount,
    }};

    boost::container::small_vector<std::pair<DAddr, size_t>, 4> tmp_intervals;
    auto mirror = [&](DAddr base_address, DAddr base_address_end) {
        const u64 size = base_address_end - base_address;
        const DAddr diff = base_address - *cpu_src_address;
        const DAddr new_base_address = *cpu_dest_address + diff;
        tmp_intervals.push_back({new_base_address, size});
        if (Tegra::g_nx2_ampere.load(std::memory_order_relaxed)) {
            Tegra::Nx2MarkGpuWritten(new_base_address, size);
        }
        QueueFenceDownload(new_base_address, size);
    };
    gpu_modified_ranges.ForEachInRange(*cpu_src_address, amount, mirror);
    // This subtraction in this order is important for overlapping copies.
    gpu_modified_ranges.Subtract(*cpu_dest_address, amount);
    const bool has_new_downloads = tmp_intervals.size() != 0;
    for (const auto& pair : tmp_intervals) {
        gpu_modified_ranges.Add(pair.first, pair.second);
        NoteReadBackWrite(pair.first, pair.second);
    }
    // The copy rewrites all of the destination, not only the bytes that came from GPU-written
    // source data: a command list page's copy taken before it no longer holds the page.
    if (Tegra::g_nx2_ampere.load(std::memory_order_relaxed)) {
        Nx2NoteListWrite(buffer_b, *cpu_dest_address, amount);
    }
    const auto& copy = copies[0];
    src_buffer.MarkUsage(copy.src_offset, copy.size);
    dest_buffer.MarkUsage(copy.dst_offset, copy.size);
    runtime.CopyBuffer(dest_buffer, src_buffer, copies, true);
    if (gpu_written_dest) {
        *gpu_written_dest = tmp_intervals;
    }
    if (has_new_downloads) {
        memory_tracker.MarkRegionAsGpuModified(*cpu_dest_address, amount);
        ArmReadTraps(*cpu_dest_address, amount);
        const DAddr gpu_page_begin = Common::AlignDown(*cpu_dest_address, DEVICE_PAGESIZE);
        const DAddr gpu_page_end = Common::AlignUp(*cpu_dest_address + amount, DEVICE_PAGESIZE);
        NoteUniformWrite(gpu_page_begin, gpu_page_end - gpu_page_begin);
        const bool should_sync = Settings::IsGPUFenceBehaviorBalanced() || (Settings::values.gpu_fence_behavior.GetValue() == Settings::GpuFenceBehavior::Accurate);
        if (should_sync) {
            runtime.Finish();
        }
    }

    {
        Tegra::Memory::DeviceGuestMemoryScoped<u8, Tegra::Memory::GuestMemoryFlags::UnsafeReadWrite>
            tmp(device_memory, *cpu_src_address, amount, &tmp_buffer);
        tmp.SetAddressAndSize(*cpu_dest_address, amount);
    }
    gpu_memory->InvalidateRegion(dest_address, amount, CacheType::ShaderCache);
    return true;
}

template <class P>
bool BufferCache<P>::DMAClear(GPUVAddr dst_address, u64 amount, u32 value) {
    ApplyDeferredPageWrites();
    const std::optional<DAddr> cpu_dst_address = gpu_memory->GpuToCpuAddress(dst_address);
    if (!cpu_dst_address) {
        return false;
    }
    // amount counts words: the range is checked in bytes, as it is cleared.
    const size_t size = amount * sizeof(u32);
    const bool dest_dirty = IsRegionRegistered(*cpu_dst_address, size);
    if (!dest_dirty) {
        return false;
    }

    ClearDownload(*cpu_dst_address, size);
    gpu_modified_ranges.Subtract(*cpu_dst_address, size);
    NoteUniformWrite(*cpu_dst_address, size);

    const BufferId buffer = FindBuffer(*cpu_dst_address, static_cast<u32>(size), false);
    Buffer& dest_buffer = slot_buffers[buffer];
    // As DMACopy: the CPU's bytes on these pages reach the buffer first. A command list page is
    // copied from the buffer whole after the clear (Nx2CopyListPages).
    SynchronizeBuffer(dest_buffer, *cpu_dst_address, static_cast<u32>(size),
                      Tegra::Nx2ListIndirect::OwedReader::Bind, false);
    const u32 offset = dest_buffer.Offset(*cpu_dst_address);
    runtime.ClearBuffer(dest_buffer, offset, size, value);
    dest_buffer.MarkUsage(offset, size);
    if (Tegra::g_nx2_ampere.load(std::memory_order_relaxed)) {
        Nx2NoteListWrite(buffer, *cpu_dst_address, size);
    }
    return true;
}

template <class P>
std::pair<typename P::Buffer*, u32> BufferCache<P>::ObtainBuffer(GPUVAddr gpu_addr, u32 size,
                                                                 ObtainBufferSynchronize sync_info,
                                                                 ObtainBufferOperation post_op) {
    ApplyDeferredPageWrites();
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (!device_addr) {
        return {&slot_buffers[NULL_BUFFER_ID], 0};
    }
    return ObtainCPUBuffer(*device_addr, size, sync_info, post_op);
}

template <class P>
std::pair<typename P::Buffer*, u32> BufferCache<P>::ObtainCPUBuffer(
    DAddr device_addr, u32 size, ObtainBufferSynchronize sync_info, ObtainBufferOperation post_op) {
    ApplyDeferredPageWrites();
    const BufferId buffer_id = FindBuffer(device_addr, size, false);
    Buffer& buffer = slot_buffers[buffer_id];

    // synchronize op
    switch (sync_info) {
    case ObtainBufferSynchronize::FullSynchronize:
        SynchronizeBuffer(buffer, device_addr, size, Tegra::Nx2ListIndirect::OwedReader::Bind,
                          false);
        break;
    default:
        break;
    }

    switch (post_op) {
    case ObtainBufferOperation::MarkAsWritten:
        MarkWrittenBuffer(buffer_id, device_addr, size);
        buffer.MarkUsage(buffer.Offset(device_addr), size);
        break;
    case ObtainBufferOperation::DiscardWrite: {
        ClearDownload(device_addr, size);
        gpu_modified_ranges.Subtract(device_addr, size);
        break;
    }
    default:
        break;
    }

    return {&buffer, buffer.Offset(device_addr)};
}

template <class P>
void BufferCache<P>::BindGraphicsUniformBuffer(size_t stage, u32 index, GPUVAddr gpu_addr,
                                               u32 size) {
    VideoCommon::GpuSplit::BackOwned("BufferCache::BindGraphicsUniformBuffer");
    const u64 map_serial = gpu_memory->MapSerial();
    const GPUVAddr gpu_page = gpu_addr & ~GPUVAddr{0xfff};
    auto& memo = channel_state->gpu_page_tlb[static_cast<size_t>(
        ((gpu_page >> 12) * 0x9E3779B97F4A7C15ULL) >> 55)];
    DAddr device_addr_val{};
    if (memo.memory == gpu_memory && memo.map_serial == map_serial && memo.gpu_page == gpu_page &&
        memo.device_page != 0) [[likely]] {
        device_addr_val = memo.device_page + (gpu_addr & 0xfffULL);
    } else {
        const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
        if (!device_addr) {
            channel_state->uniform_buffers[stage][index] = NULL_BINDING;
            channel_state->unresolved_uniform_buffers[stage] &= ~(1U << index);
            return;
        }
        device_addr_val = *device_addr;
        memo = {gpu_memory, map_serial, gpu_page, device_addr_val & ~DAddr{0xfff}};
    }
    auto& current = channel_state->uniform_buffers[stage][index];
    if (current.buffer_id && current.buffer_id != NULL_BUFFER_ID) {
        if (current.device_addr == device_addr_val && current.size == size) [[likely]] {
            channel_state->unresolved_uniform_buffers[stage] &= ~(1U << index);
            return;
        }
        if (!(Settings::values.gpu_fence_behavior.GetValue() == Settings::GpuFenceBehavior::Accurate) &&
            slot_buffers[current.buffer_id].IsInBounds(device_addr_val, size)) [[likely]] {
            current.device_addr = device_addr_val;
            current.size = size;
            channel_state->unresolved_uniform_buffers[stage] &= ~(1U << index);
            if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
                channel_state->dirty_uniform_buffers[stage] |= 1U << index;
            }
            return;
        }
    }
    current = Binding{
        .device_addr = device_addr_val,
        .size = size,
        .buffer_id = BufferId{},
    };
    channel_state->unresolved_uniform_buffers[stage] |= 1U << index;
}

template <class P>
void BufferCache<P>::DisableGraphicsUniformBuffer(size_t stage, u32 index) {
    channel_state->unresolved_uniform_buffers[stage] &= ~(1U << index);
    auto& current = channel_state->uniform_buffers[stage][index];
    if (current.device_addr == 0 && current.size == 0 && current.buffer_id == NULL_BUFFER_ID)
        [[likely]] {
        return;
    }
    current = NULL_BINDING;
}

template <class P>
void BufferCache<P>::UpdateGraphicsBuffers(bool is_indexed, bool skip_storage_update) {
    VideoCommon::GpuSplit::BackOwned("BufferCache::UpdateGraphicsBuffers");
    ApplyDeferredPageWrites();
    do {
        channel_state->has_deleted_buffers = false;
        DoUpdateGraphicsBuffers(is_indexed, skip_storage_update);
        skip_storage_update = false;
    } while (channel_state->has_deleted_buffers);
}

template <class P>
void BufferCache<P>::UpdateComputeBuffers() {
    VideoCommon::GpuSplit::BackOwned("BufferCache::UpdateComputeBuffers");
    ApplyDeferredPageWrites();
    ++draw_generation;
    do {
        channel_state->has_deleted_buffers = false;
        DoUpdateComputeBuffers();
    } while (channel_state->has_deleted_buffers);
}

template <class P>
u64 BufferCache<P>::KeptGraphicsBindingsHash(bool vertex, bool storage, bool texture) const {
    u64 hash = 0xcbf29ce484222325ULL;
    const auto mix = [&](u64 value) { hash = (hash ^ value) * 0x100000001b3ULL; };
    const auto mix_binding = [&](const Binding& binding) {
        mix(binding.device_addr);
        mix(binding.size);
    };
    if (vertex) {
        for (const Binding& binding : channel_state->vertex_buffers) {
            mix_binding(binding);
        }
    }
    for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
        if (storage) {
            mix(channel_state->enabled_storage_buffers[stage]);
            mix(channel_state->written_storage_buffers[stage]);
            ForEachEnabledBit(channel_state->enabled_storage_buffers[stage], [&](u32 index) {
                mix_binding(channel_state->storage_buffers[stage][index]);
            });
        }
        if (texture) {
            mix(channel_state->enabled_texture_buffers[stage]);
            ForEachEnabledBit(channel_state->enabled_texture_buffers[stage], [&](u32 index) {
                const TextureBufferBinding& binding = channel_state->texture_buffers[stage][index];
                mix_binding(binding);
                mix(static_cast<u64>(binding.format));
            });
        }
    }
    return hash;
}

template <class P>
void BufferCache<P>::BindHostGeometryBuffers(bool is_indexed) {
    if (is_indexed) {
        BindHostIndexBuffer();
    } else if constexpr (!HAS_FULL_INDEX_AND_PRIMITIVE_SUPPORT) {
        const auto& draw_state = maxwell3d->draw_manager.draw_state;
        if (draw_state.topology == Maxwell::PrimitiveTopology::Quads ||
            draw_state.topology == Maxwell::PrimitiveTopology::QuadStrip) {
            runtime.BindQuadIndexBuffer(draw_state.topology, draw_state.vertex_buffer.first,
                                        draw_state.vertex_buffer.count);
        }
    }
    BindHostVertexBuffers();
    BindHostTransformFeedbackBuffers();
    if (current_draw_indirect) {
        BindHostDrawIndirectBuffers();
    }
}

template <class P>
void BufferCache<P>::BindHostStageBuffers(size_t stage) {
    BindHostGraphicsUniformBuffers(stage);
    if (channel_state->enabled_storage_buffers[stage] != 0) {
        BindHostGraphicsStorageBuffers(stage);
    }
    if (channel_state->enabled_texture_buffers[stage] != 0) {
        BindHostGraphicsTextureBuffers(stage);
    }
}

template <class P>
void BufferCache<P>::BindHostComputeBuffers() {
    BindHostComputeUniformBuffers();
    if (channel_state->enabled_compute_storage_buffers != 0) {
        BindHostComputeStorageBuffers();
    }
    if (channel_state->enabled_compute_texture_buffers != 0) {
        BindHostComputeTextureBuffers();
    }
    if (any_buffer_uploaded) {
        runtime.PostCopyBarrier();
        any_buffer_uploaded = false;
    }
}

template <class P>
void BufferCache<P>::SetUniformBuffersState(const std::array<u32, NUM_STAGES>& mask,
                                            const UniformBufferSizes* sizes) {
    if (channel_state->enabled_uniform_buffer_masks == mask &&
        channel_state->uniform_buffer_sizes == sizes) [[likely]] {
        return;
    }
    if (channel_state->enabled_uniform_buffer_masks != mask) {
        channel_state->fast_bound_uniform_buffers.fill(0);
        if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
            channel_state->dirty_uniform_buffers.fill(~u32{0});
            channel_state->uniform_buffer_binding_sizes.fill({});
        }
        channel_state->enabled_uniform_buffer_masks = mask;
    }
    channel_state->uniform_buffer_sizes = sizes;
}

template <class P>
void BufferCache<P>::BeginGraphicsUniforms(const Nx2FastDraw::Delta* delta) {
    ++draw_generation;
    UniformKeep& keep = uniform_keep;
    const u64 sync_serial = Nx2FastDraw::SyncSerial();
    const u64 host_serial = gpu_memory != nullptr ? gpu_memory->HostPointerSerial() : 0;
    const bool known = delta != nullptr && !delta->no_uniform_keeps &&
                       keep.draw_deletions == buffer_deletions &&
                       keep.sync_serial == sync_serial && keep.host_serial == host_serial &&
                       keep.gpu_memory == gpu_memory && keep.channel_id == current_channel_id;
    keep.draw_deletions = buffer_deletions;
    keep.gpu_memory = gpu_memory;
    keep.channel_id = current_channel_id;
    keep.sync_serial = sync_serial;
    keep.host_serial = host_serial;
    if (!known) {
        keep.clean = {};
    }
    if (known) {
        const bool has_writes = delta->num_device_writes != 0;
        for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
            u32 clean = keep.clean[stage] & ~delta->binds[stage];
            if (clean != 0 && has_writes) {
                for (u32 mask = clean; mask != 0; mask &= mask - 1) {
                    const u32 index = static_cast<u32>(std::countr_zero(mask));
                    const auto [begin, size] = keep.ranges[stage][index];
                    const auto overlaps = [begin, end = begin + size](DAddr write_begin,
                                                                      DAddr write_end) {
                        return write_begin < end && begin < write_end;
                    };
                    bool written = false;
                    // The device memory inline constant data landed on (writes to unmapped
                    // addresses land nowhere).
                    for (u32 write = 0; write < delta->num_device_writes && !written; ++write) {
                        written = overlaps(delta->device_begin[write], delta->device_end[write]);
                    }
                    if (written) {
                        clean &= ~(1u << index);
                    }
                }
            }
            keep.clean[stage] = clean;
        }
    }
}

template <class P>
bool BufferCache<P>::UniformRangeKept(size_t stage, u32 index, DAddr device_addr,
                                      u32 size) const noexcept {
    const UniformKeep& keep = uniform_keep;
    const auto [kept_addr, kept_size] = keep.ranges[stage][index];
    return ((keep.clean[stage] >> index) & 1) != 0 && kept_addr == device_addr &&
           kept_size >= size;
}

template <class P>
bool BufferCache<P>::ConstantDataReachesBuffers(DAddr device_addr, u64 size) const {
    if (memory_tracker.IsRegionEverSynchronized(device_addr, size) ||
        Tegra::Nx2MayBeGpuWritten(device_addr, size)) {
        return true;
    }
    // Guest memory newer than a command list copy of the page (Nx2NoteListHostWrite).
    if (Tegra::g_nx2_has_command_list_pages.load(std::memory_order_relaxed)) {
        for (DAddr page = Common::AlignDown(device_addr, DEVICE_PAGESIZE);
             page < device_addr + size; page += DEVICE_PAGESIZE) {
            if (Tegra::Nx2IsCommandListPage(page)) {
                return true;
            }
        }
    }
    // Repacked vertex buffers read guest memory again only when marked stale.
    if constexpr (requires { runtime.AnyVertexRepacked(); }) {
        if (runtime.AnyVertexRepacked()) {
            return true;
        }
    }
    return false;
}

template <class P>
void BufferCache<P>::SetComputeUniformBufferState(u32 mask,
                                                  const ComputeUniformBufferSizes* sizes) {
    channel_state->enabled_compute_uniform_buffer_mask = mask;
    channel_state->compute_uniform_buffer_sizes = sizes;
}

template <class P>
void BufferCache<P>::UnbindGraphicsStorageBuffers(size_t stage) {
    last_graphics_ssbo_pipeline = nullptr;
    if (channel_state->enabled_storage_buffers[stage] == 0) {
        return;
    }
    if constexpr (requires { runtime.ShouldLimitDynamicStorageBuffers(); }) {
        if (runtime.ShouldLimitDynamicStorageBuffers()) {
            channel_state->total_graphics_storage_buffers -=
                static_cast<u32>(std::popcount(channel_state->enabled_storage_buffers[stage]));
        }
    }
    channel_state->enabled_storage_buffers[stage] = 0;
    channel_state->written_storage_buffers[stage] = 0;
}

template <class P>
bool BufferCache<P>::BindGraphicsStorageBuffer(size_t stage, size_t ssbo_index, u32 cbuf_index,
                                               u32 cbuf_offset, bool is_written,
                                               u32 indirect_offset, bool is_bindless_cbuf) {
    if (stage >= NUM_STAGES || ssbo_index >= NUM_STORAGE_BUFFERS) {
        LOG_ERROR(HW_GPU, "Invalid graphics storage buffer binding: stage {}, index {}",
                  stage, ssbo_index);
        return false;
    }
    const bool already_enabled =
        ((channel_state->enabled_storage_buffers[stage] >> ssbo_index) & 1U) != 0;
    if constexpr (requires { runtime.ShouldLimitDynamicStorageBuffers(); }) {
        if (runtime.ShouldLimitDynamicStorageBuffers() && !already_enabled) {
            const u32 max_bindings = runtime.GetMaxDynamicStorageBuffers();
            if (channel_state->total_graphics_storage_buffers >= max_bindings) {
                LOG_WARNING(HW_GPU,
                            "Skipping graphics storage buffer {} due to driver limit {}",
                            ssbo_index, max_bindings);
                return false;
            }
        }
    }
    channel_state->enabled_storage_buffers[stage] |= u64{1} << ssbo_index;
    channel_state->written_storage_buffers[stage] |= u64{is_written ? 1U : 0U} << ssbo_index;
    if constexpr (requires { runtime.ShouldLimitDynamicStorageBuffers(); }) {
        if (runtime.ShouldLimitDynamicStorageBuffers() && !already_enabled) {
            ++channel_state->total_graphics_storage_buffers;
        }
    }

    const auto& cbuf = maxwell3d->state.shader_stages[stage].const_buffers[cbuf_index];
    // A root table (bank 17 unbound) holds the pointer and size words directly. Read them from
    // the same array the buffer cache streams, instead of cbuf.address + offset.
    const u32 min_root_bytes = is_bindless_cbuf ? sizeof(u64) : 2 * sizeof(u64);
    const bool root_table =
        cbuf_index == 17 && !cbuf.enabled && maxwell3d->root_tables.loaded &&
        cbuf_offset % 4 == 0 &&
        cbuf_offset + min_root_bytes <= sizeof(maxwell3d->root_tables.tables);
    if (is_bindless_cbuf) {
        u64 raw_desc{};
        if (root_table) {
            const auto* const words =
                reinterpret_cast<const u8*>(maxwell3d->root_tables.tables.data());
            std::memcpy(&raw_desc, words + cbuf_offset, sizeof(raw_desc));
        } else if (cbuf.enabled) {
            const GPUVAddr desc_addr = cbuf.address + cbuf_offset;
            if ((desc_addr & 0xfffULL) <= 0xff8ULL) [[likely]] {
                const auto [dev_page, ptr] =
                    ssbo_page_memo.Lookup(*gpu_memory, desc_addr & ~GPUVAddr{0xfff});
                if (ptr != nullptr) [[likely]] {
                    std::memcpy(&raw_desc, ptr + (desc_addr & 0xfffULL), sizeof(raw_desc));
                } else {
                    raw_desc = gpu_memory->Read<u64>(desc_addr);
                }
            } else {
                raw_desc = gpu_memory->Read<u64>(desc_addr);
            }
        }
        const GPUVAddr decoded_addr = (raw_desc & 0x00001fffffffffffULL) << 4;
        const u64 decoded_size = ((raw_desc >> 45) & 0x3ffffULL) << 4;
        Binding next = StorageBufferBinding(
            decoded_addr, cbuf_index, is_written, false, false, false, true,
            std::optional<u64>{decoded_addr}, std::optional<u64>{decoded_size});
        const Binding& prev = channel_state->storage_buffers[stage][ssbo_index];
        if (prev.buffer_id && prev.buffer_id != NULL_BUFFER_ID &&
            prev.device_addr == next.device_addr && prev.size == next.size &&
            prev.gpu_addr == next.gpu_addr) {
            next.buffer_id = prev.buffer_id;
        }
        channel_state->storage_buffers[stage][ssbo_index] = next;
        return (channel_state->storage_buffers[stage][ssbo_index].buffer_id != NULL_BUFFER_ID);
    }
    u64 root_addr{};
    u64 root_size{};
    if (root_table) {
        const auto* const words =
            reinterpret_cast<const u8*>(maxwell3d->root_tables.tables.data());
        std::memcpy(&root_addr, words + cbuf_offset, sizeof(root_addr));
        std::memcpy(&root_size, words + cbuf_offset + sizeof(u64), sizeof(root_size));
    }
    GPUVAddr ssbo_addr = root_table ? root_addr : cbuf.address + cbuf_offset;
    GPUVAddr holder{};
    if (indirect_offset != ~0U) {
        // The pointer is an entry of a table the constant buffer points to.
        if (root_table) {
            // The table pointer itself is the root-table word.
            holder = root_addr;
        } else if ((ssbo_addr & 0xfffULL) <= 0xff8ULL) [[likely]] {
            const auto [dev_page, ptr] =
                ssbo_page_memo.Lookup(*gpu_memory, ssbo_addr & ~GPUVAddr{0xfff});
            if (ptr != nullptr) [[likely]] {
                std::memcpy(&holder, ptr + (ssbo_addr & 0xfffULL), sizeof(holder));
            } else {
                holder = gpu_memory->Read<u64>(ssbo_addr);
            }
        } else {
            holder = gpu_memory->Read<u64>(ssbo_addr);
        }
        if (holder == 0) {
            channel_state->storage_buffers[stage][ssbo_index] = NULL_BINDING;
            return false;
        }
        ssbo_addr = holder + indirect_offset;
        if constexpr (requires { runtime.Nx2Owes(DAddr{}, u64{}); }) {
            // An unlent draw's back reads the entry itself: its constant buffers were checked.
            if (VideoCommon::GpuSplit::Unlends()) {
                const auto [dev_page, ptr] =
                    ssbo_page_memo.Lookup(*gpu_memory, ssbo_addr & ~GPUVAddr{0xfff});
                if (dev_page != 0 &&
                    runtime.Nx2Owes(dev_page + (ssbo_addr & 0xfffULL), 2 * sizeof(u64))) {
                    VideoCommon::GpuSplit::Get().NoteOwedTableRead();
                }
            }
        }
    }
    const bool native = maxwell3d->GetNativeMacroEngine().native_turing;
    const bool indirect = indirect_offset != ~0U;
    // NVN puts each stage's storage buffer descriptors in bank 0 from 0x110 + stage * 0x100, 16
    // bytes each: an address and a size (Eglantine #871). Splatoon Raiders' and Mario Kart World's
    // lighting reads run past the 8 MiB bare-pointer cap inside the size those slots declare.
    const u32 nvn_slots = 0x110 + static_cast<u32>(stage) * 0x100;
    const bool sized = root_table && !indirect && !is_written
                           ? true
                           : native && !indirect && !is_written && cbuf_index == 0 &&
                                 cbuf_offset >= nvn_slots && cbuf_offset < nvn_slots + 0x100 &&
                                 (cbuf_offset - nvn_slots) % 0x10 == 0 && cbuf.enabled &&
                                 cbuf.size >= cbuf_offset + 2 * sizeof(u64);
    const bool direct_root = root_table && !indirect;
    Binding next = StorageBufferBinding(
        ssbo_addr, cbuf_index, is_written, native || indirect, indirect, false, sized,
        direct_root ? std::optional<u64>{root_addr} : std::nullopt,
        direct_root ? std::optional<u64>{root_size} : std::nullopt);
    const Binding& prev = channel_state->storage_buffers[stage][ssbo_index];
    if (prev.buffer_id && prev.buffer_id != NULL_BUFFER_ID &&
        prev.device_addr == next.device_addr && prev.size == next.size &&
        prev.gpu_addr == next.gpu_addr) {
        next.buffer_id = prev.buffer_id;
    }
    channel_state->storage_buffers[stage][ssbo_index] = next;
    if (indirect_offset != ~0U) {
        TraceTablePointer(false, stage, ssbo_index, cbuf_index, cbuf_offset, indirect_offset, holder,
                          channel_state->storage_buffers[stage][ssbo_index]);
    }
    return (channel_state->storage_buffers[stage][ssbo_index].buffer_id != NULL_BUFFER_ID);
}

template <class P>
void BufferCache<P>::UnbindGraphicsTextureBuffers(size_t stage) {
    if (channel_state->enabled_texture_buffers[stage] == 0) {
        return;
    }
    channel_state->enabled_texture_buffers[stage] = 0;
    channel_state->written_texture_buffers[stage] = 0;
    channel_state->image_texture_buffers[stage] = 0;
    channel_state->enabled_texture_buffers_stage_mask &= ~(u8{1} << stage);
}

template <class P>
void BufferCache<P>::BindGraphicsTextureBuffer(size_t stage, size_t tbo_index, GPUVAddr gpu_addr,
                                               u32 size, PixelFormat format, bool is_written,
                                               bool is_image) {
    channel_state->enabled_texture_buffers[stage] |= 1U << tbo_index;
    channel_state->enabled_texture_buffers_stage_mask |= u8{1} << stage;
    channel_state->written_texture_buffers[stage] |= (is_written ? 1U : 0U) << tbo_index;
    if constexpr (SEPARATE_IMAGE_BUFFERS_BINDINGS) {
        channel_state->image_texture_buffers[stage] |= (is_image ? 1U : 0U) << tbo_index;
    }
    channel_state->texture_buffers[stage][tbo_index] =
        GetTextureBufferBinding(gpu_addr, size, format);
}

template <class P>
void BufferCache<P>::UnbindComputeStorageBuffers() {
    if constexpr (requires { runtime.ShouldLimitDynamicStorageBuffers(); }) {
        if (runtime.ShouldLimitDynamicStorageBuffers()) {
            channel_state->total_compute_storage_buffers -=
                static_cast<u32>(std::popcount(channel_state->enabled_compute_storage_buffers));
        }
    }
    channel_state->enabled_compute_storage_buffers = 0;
    channel_state->written_compute_storage_buffers = 0;
    channel_state->native_compute_storage_buffers = 0;
    channel_state->exact_compute_storage_write_marks = 0;
    channel_state->image_compute_texture_buffers = 0;
}

template <class P>
void BufferCache<P>::BindComputeStorageBuffer(size_t ssbo_index, u32 cbuf_index, u32 cbuf_offset,
                                              bool is_written, u32 indirect_offset,
                                              const Shader::StorageWriteExtent& write_extent,
                                              bool is_bindless_cbuf) {
    if (ssbo_index >= channel_state->compute_storage_buffers.size()) [[unlikely]] {
        LOG_ERROR(HW_GPU, "Storage buffer index {} exceeds maximum storage buffer count",
                  ssbo_index);
        return;
    }
    const bool already_enabled =
        ((channel_state->enabled_compute_storage_buffers >> ssbo_index) & 1U) != 0;
    if constexpr (requires { runtime.ShouldLimitDynamicStorageBuffers(); }) {
        if (runtime.ShouldLimitDynamicStorageBuffers() && !already_enabled) {
            const u32 max_bindings = runtime.GetMaxDynamicStorageBuffers();
            if (channel_state->total_compute_storage_buffers >= max_bindings) {
                LOG_WARNING(HW_GPU,
                            "Skipping compute storage buffer {} due to driver limit {}",
                            ssbo_index, max_bindings);
                return;
            }
        }
    }
    channel_state->enabled_compute_storage_buffers |= u64{1} << ssbo_index;
    channel_state->written_compute_storage_buffers |= u64{is_written ? 1U : 0U} << ssbo_index;
    if constexpr (requires { runtime.ShouldLimitDynamicStorageBuffers(); }) {
        if (runtime.ShouldLimitDynamicStorageBuffers() && !already_enabled) {
            ++channel_state->total_compute_storage_buffers;
        }
    }

    const auto& launch_desc = kepler_compute->launch_description;
    if (((launch_desc.const_buffer_enable_mask >> cbuf_index) & 1) == 0) {
        LOG_WARNING(HW_GPU, "Skipped binding SSBO: cbuf index {} is not enabled", cbuf_index);
        return;
    }
    ASSERT(((launch_desc.const_buffer_enable_mask >> cbuf_index) & 1) != 0);

    const auto& cbufs = launch_desc.const_buffer_config;
    GPUVAddr ssbo_addr = cbufs[cbuf_index].Address() + cbuf_offset;
    if (is_bindless_cbuf) {
        const auto saved = kepler_compute->ReplayConstant<u64>(ssbo_addr);
        const u64 raw_desc = saved ? *saved : gpu_memory->Read<u64>(ssbo_addr);
        const GPUVAddr decoded_addr = (raw_desc & 0x00001fffffffffffULL) << 4;
        const u64 decoded_size = ((raw_desc >> 45) & 0x3ffffULL) << 4;
        channel_state->native_compute_storage_buffers &= ~(u64{1} << ssbo_index);
        if (is_written) {
            channel_state->exact_compute_storage_write_marks |= u64{1} << ssbo_index;
        }
        Binding binding = StorageBufferBinding(
            decoded_addr, cbuf_index, is_written, false, false, true, true,
            std::optional<u64>{decoded_addr}, std::optional<u64>{decoded_size});
        const Binding& prev = channel_state->compute_storage_buffers[ssbo_index];
        if (prev.buffer_id && prev.buffer_id != NULL_BUFFER_ID &&
            prev.device_addr == binding.device_addr && prev.size == binding.size &&
            prev.gpu_addr == binding.gpu_addr) {
            binding.buffer_id = prev.buffer_id;
        }
        channel_state->compute_storage_buffers[ssbo_index] = binding;
        channel_state->compute_storage_write_marks[ssbo_index] = binding.size;
        return;
    }
    GPUVAddr holder{};
    const bool table_pointer = indirect_offset != ~0U;
    if (table_pointer) {
        const auto saved = kepler_compute->ReplayConstant<u64>(ssbo_addr);
        holder = saved ? *saved : gpu_memory->Read<u64>(ssbo_addr);
        ssbo_addr = holder + indirect_offset;
    }
    const bool native_pointer = kepler_compute->IsNativeMode();
    channel_state->native_compute_storage_buffers =
        (channel_state->native_compute_storage_buffers & ~(u64{1} << ssbo_index)) |
        (u64{native_pointer ? 1U : 0U} << ssbo_index);
    const auto saved_addr = kepler_compute->ReplayConstant<u64>(ssbo_addr);
    const auto saved_size = saved_addr ? kepler_compute->ReplayConstant<u64>(ssbo_addr + 8)
                                      : std::nullopt;
    Binding binding =
        table_pointer && holder == 0
            ? NULL_BINDING
            : StorageBufferBinding(ssbo_addr, cbuf_index, is_written, native_pointer,
                                   table_pointer, true, false, saved_addr, saved_size);
    const Binding& prev = channel_state->compute_storage_buffers[ssbo_index];
    if (prev.buffer_id && prev.buffer_id != NULL_BUFFER_ID &&
        prev.device_addr == binding.device_addr && prev.size == binding.size &&
        prev.gpu_addr == binding.gpu_addr) {
        binding.buffer_id = prev.buffer_id;
    }
    channel_state->compute_storage_buffers[ssbo_index] = binding;
    if (table_pointer && holder != 0) {
        TraceTablePointer(true, 0, ssbo_index, cbuf_index, cbuf_offset, indirect_offset, holder,
                          binding);
    }

    // How much of the binding the dispatch marks GPU-written. A native pointer has no size, so the
    // binding is up to 8 MiB past it, and marking all of it defers the CPU's later writes to those
    // pages until the next fence and has fences copy the over-marked range back.
    u64 mark = binding.size;
    bool exact_mark = !native_pointer;
    if (native_pointer && is_written && binding.size != 0) {
        switch (Settings::values.native_compute_write_mark.GetValue()) {
        case Settings::NativeComputeWriteMark::Auto: {
            const auto& qmd = launch_desc;
            const std::array<u32, 3> block{qmd.block_dim_x.Value(), qmd.block_dim_y.Value(),
                                           qmd.block_dim_z.Value()};
            const auto grid = ComputeWriteGrid(*kepler_compute);
            if (const auto extent = Shader::ResolveStorageWriteExtent(write_extent, block, grid)) {
                // The extent counts from the pointer, the binding from the pointer aligned down.
                const GPUVAddr pointer =
                    saved_addr ? *saved_addr : gpu_memory->Read<u64>(ssbo_addr);
                const u64 pad = pointer >= binding.gpu_addr ? pointer - binding.gpu_addr : 0;
                mark = std::min<u64>(binding.size, pad + *extent);
                exact_mark = true;
            }
            break;
        }
        case Settings::NativeComputeWriteMark::Full:
            break;
        }
    }
    if (is_written && exact_mark) {
        channel_state->exact_compute_storage_write_marks |= u64{1} << ssbo_index;
    } else {
        channel_state->exact_compute_storage_write_marks &= ~(u64{1} << ssbo_index);
    }
    channel_state->compute_storage_write_marks[ssbo_index] = static_cast<u32>(mark);
}

template <class P>
template <typename Func>
void BufferCache<P>::ForEachWrittenComputeStorageBuffer(Func&& func) const {
    const u64 written = channel_state->written_compute_storage_buffers;
    for (u64 bits = written; bits != 0; bits &= bits - 1) {
        const size_t index = static_cast<size_t>(std::countr_zero(bits));
        const Binding& binding = channel_state->compute_storage_buffers[index];
        const u32 mark = channel_state->compute_storage_write_marks[index];
        if (!binding.buffer_id || binding.buffer_id == NULL_BUFFER_ID || binding.size == 0 ||
            mark == 0) {
            continue;
        }
        const bool exact = ((channel_state->exact_compute_storage_write_marks >> index) & 1U) != 0;
        if constexpr (requires { runtime.BindMultiRangeStorageBuffer(u64{}, bool{}); }) {
            if (binding.segment_count >= 2 && binding.segment_first <= compute_segments.size() &&
                binding.segment_count <= compute_segments.size() - binding.segment_first) {
                const auto segments = std::span<const MultiRangeSegment>(compute_segments)
                                          .subspan(binding.segment_first, binding.segment_count);
                if (MultiRangeSegmentsLive(segments, [this](BufferId id) {
                        return slot_buffers.contains(id);
                    })) {
                    u64 remaining = mark;
                    GPUVAddr seg_gpu_addr = binding.gpu_addr;
                    for (const MultiRangeSegment& segment : segments) {
                        if (remaining == 0) {
                            break;
                        }
                        const u32 seg_mark =
                            static_cast<u32>(std::min<u64>(segment.size, remaining));
                        if (seg_mark != 0) {
                            const Buffer& seg_buffer = slot_buffers[segment.buffer_id];
                            func(seg_buffer, seg_buffer.Offset(segment.device_addr),
                                 segment.device_addr, seg_gpu_addr, seg_mark, exact);
                            remaining -= seg_mark;
                        }
                        seg_gpu_addr += segment.size;
                    }
                    continue;
                }
            }
        }
        const Buffer& buffer = slot_buffers[binding.buffer_id];
        func(buffer, buffer.Offset(binding.device_addr), binding.device_addr, binding.gpu_addr,
             mark, exact);
    }
}

template <class P>
void BufferCache<P>::UnbindComputeTextureBuffers() {
    channel_state->enabled_compute_texture_buffers = 0;
    channel_state->written_compute_texture_buffers = 0;
    channel_state->image_compute_texture_buffers = 0;
}

template <class P>
void BufferCache<P>::BindComputeTextureBuffer(size_t tbo_index, GPUVAddr gpu_addr, u32 size,
                                              PixelFormat format, bool is_written, bool is_image) {
    if (tbo_index >= channel_state->compute_texture_buffers.size()) [[unlikely]] {
        LOG_ERROR(HW_GPU, "Texture buffer index {} exceeds maximum texture buffer count",
                  tbo_index);
        return;
    }
    channel_state->enabled_compute_texture_buffers |= 1U << tbo_index;
    channel_state->written_compute_texture_buffers |= (is_written ? 1U : 0U) << tbo_index;
    if constexpr (SEPARATE_IMAGE_BUFFERS_BINDINGS) {
        channel_state->image_compute_texture_buffers |= (is_image ? 1U : 0U) << tbo_index;
    }
    channel_state->compute_texture_buffers[tbo_index] =
        GetTextureBufferBinding(gpu_addr, size, format);
}

template <class P>
void BufferCache<P>::FlushCachedWrites() {
    memory_tracker.FlushCachedWrites();
}

template <class P>
bool BufferCache<P>::HasUncommittedFlushes() const noexcept {
    return !uncommitted_gpu_modified_ranges.Empty() || !committed_gpu_modified_ranges.empty();
}

template <class P>
void BufferCache<P>::AccumulateFlushes() {
    if (uncommitted_gpu_modified_ranges.Empty()) {
        return;
    }
    committed_gpu_modified_ranges.emplace_back(std::move(uncommitted_gpu_modified_ranges));
}

template <class P>
bool BufferCache<P>::ShouldWaitAsyncFlushes() const noexcept {
    return (!async_buffers.empty() && async_buffers.front().has_value());
}

template <class P>
void BufferCache<P>::CommitAsyncFlushesHigh() {
    AccumulateFlushes();

    if (committed_gpu_modified_ranges.empty()) {
        async_buffers.emplace_back(std::optional<Async_Buffer>{});
        return;
    }

    auto it = committed_gpu_modified_ranges.begin();
    while (it != committed_gpu_modified_ranges.end()) {
        auto& current_intervals = *it;
        auto next_it = std::next(it);
        while (next_it != committed_gpu_modified_ranges.end()) {
            next_it->ForEach([&current_intervals](DAddr start, DAddr end) {
                current_intervals.Subtract(start, end - start);
            });
            next_it++;
        }
        it++;
    }

    boost::container::small_vector<std::pair<BufferCopy, BufferId>, 16> downloads;
    u64 total_size_bytes = 0;
    u64 largest_copy = 0;
    for (const Common::RangeSet<DAddr>& range_set : committed_gpu_modified_ranges) {
        range_set.ForEach([&](DAddr interval_lower, DAddr interval_upper) {
            const std::size_t size = interval_upper - interval_lower;
            const DAddr device_addr = interval_lower;
            ForEachBufferInRange(device_addr, size, [&](BufferId buffer_id, Buffer& buffer) {
                const DAddr buffer_start = buffer.CpuAddr();
                const DAddr buffer_end = buffer_start + buffer.SizeBytes();
                const DAddr new_start = (std::max)(buffer_start, device_addr);
                const DAddr new_end = (std::min)(buffer_end, device_addr + size);
                memory_tracker.ForEachDownloadRange(
                    new_start, new_end - new_start, false,
                    [&](u64 device_addr_out, u64 range_size) {
                        const DAddr buffer_addr = buffer.CpuAddr();
                        const auto add_download = [&](DAddr start, DAddr end) {
                            const u64 new_offset = start - buffer_addr;
                            const u64 new_size = end - start;
                            downloads.push_back({
                                BufferCopy{
                                    .src_offset = new_offset,
                                    .dst_offset = total_size_bytes,
                                    .size = new_size,
                                },
                                buffer_id,
                            });
                            // Align up to avoid cache conflicts
                            constexpr u64 align = 64ULL;
                            constexpr u64 mask = ~(align - 1ULL);
                            total_size_bytes += (new_size + align - 1) & mask;
                            largest_copy = (std::max)(largest_copy, new_size);
                        };

                        gpu_modified_ranges.ForEachInRange(device_addr_out, range_size,
                                                           add_download);
                    });
            });
        });
    }
    committed_gpu_modified_ranges.clear();
    if (downloads.empty()) {
        async_buffers.emplace_back(std::optional<Async_Buffer>{});
        return;
    }
    Nx2Profile::Add(Nx2Profile::Counter::DownloadBytes, total_size_bytes);
    Nx2Profile::Add(Nx2Profile::Counter::DownloadCopies, downloads.size());
    auto download_staging = runtime.DownloadStagingBuffer(total_size_bytes, true);
    boost::container::small_vector<BufferCopy, 4> normalized_copies;
    Common::RangeSet<DAddr> download_ranges;
    runtime.PreCopyBarrier();
    for (auto& [copy, buffer_id] : downloads) {
        copy.dst_offset += download_staging.offset;
        const std::array copies{copy};
        BufferCopy second_copy{copy};
        Buffer& buffer = slot_buffers[buffer_id];
        second_copy.src_offset = static_cast<size_t>(buffer.CpuAddr()) + copy.src_offset;
        const DAddr orig_device_addr = static_cast<DAddr>(second_copy.src_offset);
        if (Nx2Profile::Enabled()) {
            u64 on_dma_pages = 0;
            const auto& pages = Nx2Profile::DmaReadPages();
            for (DAddr page = orig_device_addr >> 12; page <= (orig_device_addr + copy.size - 1) >> 12;
                 ++page) {
                if (pages.contains(page)) {
                    const DAddr begin = (std::max)(orig_device_addr, page << 12);
                    const DAddr end = (std::min)(orig_device_addr + copy.size, (page + 1) << 12);
                    on_dma_pages += end - begin;
                }
            }
            Nx2Profile::Add(Nx2Profile::Counter::DownloadBytesOnDmaPages, on_dma_pages);
        }
        if (Nx2DownloadTrace::g_enabled) [[unlikely]] {
            Nx2DownloadTrace::Copied(orig_device_addr, copy.size);
        }
        download_ranges.Add(orig_device_addr, copy.size);
        buffer.MarkUsage(copy.src_offset, copy.size);
        runtime.CopyBuffer(download_staging.buffer, buffer, copies, false);
        normalized_copies.push_back(second_copy);
    }
    runtime.PostCopyBarrier();
    pending_downloads.emplace_back(std::move(normalized_copies));
    pending_download_ranges.emplace_back(std::move(download_ranges));
    async_buffers.emplace_back(download_staging);
}

template <class P>
void BufferCache<P>::CommitAsyncFlushes() {
    CommitAsyncFlushesHigh();
}

template <class P>
void BufferCache<P>::PopAsyncFlushes() {
    PopAsyncBuffers();
}

template <class P>
template <typename Ranges>
void BufferCache<P>::ClaimCpuWrites(const Ranges& ranges) {
    for (const auto& [device_addr, size] : ranges) {
        if (IsRegionGpuModified(device_addr, size)) {
            ClearReplacedDownload(device_addr, size);
            gpu_modified_ranges.Subtract(device_addr, size);
        }
    }
}

template <class P>
Common::RangeSet<DAddr> BufferCache<P>::PendingCpuWriteRanges() {
    Common::RangeSet<DAddr> ranges;
    if (pending_cpu_writes) {
        pending_cpu_writes(
            [&ranges](DAddr device_addr, size_t size) { ranges.Add(device_addr, size); });
    }
    return ranges;
}

template <class P>
void BufferCache<P>::WriteDownloadedMemory(const Common::RangeSet<DAddr>& cpu_written,
                                           DAddr device_addr, const u8* data, u64 size) {
    // EDEN_NX2_READ_CHECK: newer GPU bytes than an early download brought before.
    if (!early_landed.empty()) {
        ForgetEarlyLanded(device_addr, size);
    }
    if (!cpu_written.Intersects(device_addr, size)) {
        device_memory.WriteBlockUnsafe(device_addr, data, size);
        return;
    }
    Common::RangeSet<DAddr> parts;
    parts.Add(device_addr, size);
    cpu_written.ForEachInRange(device_addr, size, [&parts](DAddr start, DAddr end) {
        parts.Subtract(start, end - start);
    });
    parts.ForEach([&](DAddr start, DAddr end) {
        device_memory.WriteBlockUnsafe(start, data + (start - device_addr), end - start);
    });
}

template <class P>
void BufferCache<P>::PopAsyncBuffers() {
    // The host GPU is past this fence: the read downloads taken before its copies are complete,
    // and go to guest memory first. Those taken after took their bytes out of its copies.
    WriteCompletedReadDownloads();
    if (async_buffers.empty()) {
        return;
    }
    if (!async_buffers.front().has_value()) {
        async_buffers.pop_front();
        return;
    }
    auto& downloads = pending_downloads.front();
    auto& ranges = pending_download_ranges.front();
    auto& async_buffer = async_buffers.front();
    u8* base = async_buffer->mapped_span.data();
    const size_t base_offset = async_buffer->offset;
    DAddr landing_begin = ~DAddr{0};
    DAddr landing_end = 0;
    for (const auto& copy : downloads) {
        landing_begin = (std::min)(landing_begin, static_cast<DAddr>(copy.src_offset));
        landing_end = (std::max)(landing_end, static_cast<DAddr>(copy.src_offset + copy.size));
    }
    const VideoCore::DownloadLanding landing{landing_begin, landing_end};
    // This runs on the fencing thread while the CPU keeps writing: CPU writes collected since the
    // copy was taken are newer than it, and the GPU thread hasn't dropped them from `ranges` yet.
    const Common::RangeSet<DAddr> cpu_written = PendingCpuWriteRanges();
    for (const auto& copy : downloads) {
        const DAddr device_addr = static_cast<DAddr>(copy.src_offset);
        const u64 dst_offset = copy.dst_offset - base_offset;
        const u8* read_mapped_memory = base + dst_offset;
        // Only what no write replaced since the copy was taken: the rest is older than guest
        // memory (CPU writes) or than the GPU's copy (GPU writes, still to be downloaded).
        ranges.ForEachInRange(device_addr, copy.size, [&](DAddr start, DAddr end) {
            WriteDownloadedMemory(cpu_written, start, &read_mapped_memory[start - device_addr],
                                  end - start);
            gpu_modified_ranges.Subtract(start, end - start);
        });
    }
    async_buffers_death_ring.emplace_back(*async_buffer);
    async_buffers.pop_front();
    pending_downloads.pop_front();
    pending_download_ranges.pop_front();
}

template <class P>
bool BufferCache<P>::IsRegionGpuModified(DAddr addr, size_t size) {
    // One lookup instead of visiting every range inside (~4% of the GPU thread for title 1's
    // inline uploads once GPU-written ranges are no longer cleared by downloads).
    return gpu_modified_ranges.Intersects(addr, size);
}

template <class P>
bool BufferCache<P>::ComputeWritesHoldGpuData() {
    bool holds = true;
    ForEachEnabledBit(channel_state->enabled_compute_storage_buffers &
                          channel_state->written_compute_storage_buffers,
                      [&](u32 index) {
                          const Binding& binding = channel_state->compute_storage_buffers[index];
                          // As much as BindHostComputeStorageBuffers marks written
                          const bool native =
                              ((channel_state->native_compute_storage_buffers >> index) & 1) != 0;
                          const u32 size =
                              native ? (std::min)(binding.size,
                                                  channel_state->compute_storage_write_marks[index])
                                     : binding.size;
                          holds &= IsRegionFullyGpuModified(binding.device_addr, size);
                      });
    ForEachEnabledBit(channel_state->enabled_compute_texture_buffers &
                          channel_state->written_compute_texture_buffers,
                      [&](u32 index) {
                          const Binding& binding = channel_state->compute_texture_buffers[index];
                          holds &= IsRegionFullyGpuModified(binding.device_addr, binding.size);
                      });
    return holds;
}

template <class P>
bool BufferCache<P>::IsRegionFullyGpuModified(DAddr addr, size_t size) {
    size_t covered = 0;
    gpu_modified_ranges.ForEachInRange(addr, size,
                                       [&](DAddr lower, DAddr upper) { covered += upper - lower; });
    return covered == size;
}

template <class P>
bool BufferCache<P>::IsRegionRegistered(DAddr addr, size_t size) {
    const DAddr end_addr = addr + size;
    const u64 page_end = Common::DivCeil(end_addr, CACHING_PAGESIZE);
    for (u64 page = addr >> CACHING_PAGEBITS; page < page_end;) {
        const BufferId buffer_id = page_table[page];
        if (!buffer_id) {
            ++page;
            continue;
        }
        Buffer& buffer = slot_buffers[buffer_id];
        const DAddr buf_start_addr = buffer.CpuAddr();
        const DAddr buf_end_addr = buf_start_addr + buffer.SizeBytes();
        if (buf_start_addr < end_addr && addr < buf_end_addr) {
            return true;
        }
        page = Common::DivCeil(end_addr, CACHING_PAGESIZE);
    }
    return false;
}

template <class P>
bool BufferCache<P>::IsRegionCpuModified(DAddr addr, size_t size) {
    return memory_tracker.IsRegionCpuModified(addr, size);
}

template <class P>
void BufferCache<P>::BindHostIndexBuffer() {
    const BufferId buffer_id = channel_state->index_buffer.buffer_id;
    Buffer& buffer = slot_buffers[buffer_id];
    TouchBufferOnce(index_touch, buffer, buffer_id);
    const u32 offset = buffer.Offset(channel_state->index_buffer.device_addr);
    const u32 size = channel_state->index_buffer.size;
    const auto& draw_state = maxwell3d->draw_manager.draw_state;
    if constexpr (requires { runtime.BindHostUint8IndexBuffer(std::span<const u8>{}); }) {
        if (draw_state.index_buffer.format == Maxwell::IndexFormat::UnsignedByte &&
            draw_state.topology != Maxwell::PrimitiveTopology::Quads &&
            draw_state.topology != Maxwell::PrimitiveTopology::QuadStrip &&
            runtime.WidensUint8IndicesOnHost()) {
            std::span<const u8> indices;
            const auto& index_buffer = draw_state.index_buffer;
            const u32 guest_size = (std::min)(
                static_cast<u32>(index_buffer.EndAddress() - index_buffer.StartAddress()),
                index_buffer.first + index_buffer.count);
            if (!draw_state.inline_index_draw_indexes.empty()) {
                indices = std::span{draw_state.inline_index_draw_indexes.data(), size};
            } else if (guest_size != 0 &&
                       !IsRegionGpuModified(channel_state->index_buffer.device_addr, guest_size)) {
                guest_uint8_indices.resize(guest_size);
                device_memory.ReadBlockUnsafe(channel_state->index_buffer.device_addr,
                                              guest_uint8_indices.data(), guest_size);
                indices = guest_uint8_indices;
            }
            if (!indices.empty()) {
                runtime.BindHostUint8IndexBuffer(indices);
                return;
            }
        }
    }
    if (draw_state.inline_index_draw_indexes.empty()) {
        SynchronizeGeometryBuffer(NUM_VERTEX_BUFFERS, channel_state->index_buffer.buffer_id,
                                  channel_state->index_buffer.device_addr, size);
    } else {
        if constexpr (USE_MEMORY_MAPS_FOR_UPLOADS) {
            auto upload_staging = runtime.UploadStagingBuffer(size);
            std::array<BufferCopy, 1> copies{{BufferCopy{.src_offset = upload_staging.offset, .dst_offset = 0, .size = size}}};
            std::memcpy(upload_staging.mapped_span.data(), draw_state.inline_index_draw_indexes.data(), size);
            runtime.CopyBuffer(buffer, upload_staging.buffer, copies, true);
        } else {
            buffer.ImmediateUpload(0, draw_state.inline_index_draw_indexes);
        }
    }
    if constexpr (HAS_FULL_INDEX_AND_PRIMITIVE_SUPPORT) {
        const u32 new_offset = offset + draw_state.index_buffer.first * u32(draw_state.index_buffer.FormatSizeInBytes());
        runtime.BindIndexBuffer(buffer, new_offset, size);
    } else {
        const u64 tick = runtime.CurrentTick();
        if (index_usage_memo.buffer_id != buffer_id || index_usage_memo.offset != offset ||
            index_usage_memo.size != size || index_usage_memo.deletions != buffer_deletions ||
            index_usage_memo.tick != tick) {
            buffer.MarkUsage(offset, size);
            index_usage_memo = {buffer_id, offset, size, buffer_deletions, runtime.CurrentTick()};
        }
        runtime.BindIndexBuffer(draw_state.topology, draw_state.index_buffer.format, draw_state.index_buffer.first, draw_state.index_buffer.count, buffer, offset, size);
    }
}

template <class P>
void BufferCache<P>::BindHostVertexBuffer(u32 index, Buffer& buffer, u32 offset, u32 size,
                                          u32 stride) {
    runtime.BindVertexBuffer(index, buffer.Handle(), offset, size, stride);
}

template <class P>
Binding& BufferCache<P>::VertexBufferSlot(u32 index) {
    ASSERT(index < NUM_VERTEX_BUFFERS);
    return v_buffer[index];
}

template <class P>
const Binding& BufferCache<P>::VertexBufferSlot(u32 index) const {
    ASSERT(index < NUM_VERTEX_BUFFERS);
    return v_buffer[index];
}

template <class P>
void BufferCache<P>::UpdateVertexBufferSlot(u32 index, const Binding& binding) {
    Binding& slot = VertexBufferSlot(index);
    if (slot.device_addr != binding.device_addr || slot.size != binding.size) {
        ++vertex_buffers_serial;
    }
    slot = binding;
    if (binding.buffer_id != NULL_BUFFER_ID && binding.size != 0) {
        enabled_vertex_buffers_mask |= (1u << index);
    } else {
        enabled_vertex_buffers_mask &= ~(1u << index);
    }
}

template <class P>
void BufferCache<P>::MarkVertexBuffersStale(DAddr device_addr, u64 size) {
    if constexpr (requires { runtime.IsVertexRepacked(u32{}); }) {
        u32 mask = enabled_vertex_buffers_mask;
        while (mask != 0) {
            const u32 index = std::countr_zero(mask);
            mask &= mask - 1;
            const Binding& binding = v_buffer[index];
            if (device_addr < binding.device_addr + binding.size &&
                binding.device_addr < device_addr + size) {
                stale_vertex_buffers_mask |= 1U << index;
            }
        }
    }
}

template <class P>
void BufferCache<P>::RefreshRepackedVertexBuffers() {
    if constexpr (requires { runtime.IsVertexRepacked(u32{}); }) {
        u32 mask = std::exchange(stale_vertex_buffers_mask, 0) & enabled_vertex_buffers_mask;
        auto& flags = maxwell3d->dirty.flags;
        while (mask != 0) {
            const u32 index = std::countr_zero(mask);
            mask &= mask - 1;
            if (runtime.IsVertexRepacked(index)) {
                flags[Dirty::VertexBuffer0 + index] = true;
            }
        }
    }
}

template <class P>
void BufferCache<P>::BindHostVertexBuffers() {
    RefreshRepackedVertexBuffers();

#ifdef __ANDROID__
    const bool use_optimized_vertex_buffers = Settings::values.use_optimized_vertex_buffers.GetValue();
#else
    constexpr bool use_optimized_vertex_buffers = true;
#endif

    if (use_optimized_vertex_buffers) {
        auto& flags = maxwell3d->dirty.flags;
        u32 enabled_mask = enabled_vertex_buffers_mask;
        static_assert(Dirty::VertexBuffer0 < 64 && Dirty::VertexBuffer0 + NUM_VERTEX_BUFFERS <= 128);
        u64 w0{}, w1{};
        std::memcpy(&w0, &flags, sizeof(u64));
        std::memcpy(&w1, reinterpret_cast<const char*>(&flags) + sizeof(u64), sizeof(u64));
        constexpr u32 vb_shift = Dirty::VertexBuffer0;
        u32 dirty_vb_mask = static_cast<u32>(w0 >> vb_shift);
        if constexpr (vb_shift + NUM_VERTEX_BUFFERS > 64) {
            dirty_vb_mask |= static_cast<u32>(w1 << (64 - vb_shift));
        }
        if constexpr (NUM_VERTEX_BUFFERS < 32) {
            dirty_vb_mask &= static_cast<u32>((u64{1} << NUM_VERTEX_BUFFERS) - 1);
        }
        const u64 ext_cpu_serial = memory_tracker.ExternalCpuDirtySerial();
        const u64 tracked_write_serial = memory_tracker.TrackedWriteSerial();
        const u64 gpu_serial = memory_tracker.GpuDirtySerial();
        const u64 cur_tick = runtime.CurrentTick();
        if ((dirty_vb_mask & enabled_mask) == 0 && !Nx2HasOwed() &&
            vertex_bind_fast_check.valid &&
            vertex_bind_fast_check.engine == maxwell3d &&
            vertex_bind_fast_check.channel_id == current_channel_id &&
            vertex_bind_fast_check.enabled_mask == enabled_mask &&
            vertex_bind_fast_check.vertex_serial == vertex_buffers_serial &&
            vertex_bind_fast_check.deletions == buffer_deletions &&
            vertex_bind_fast_check.ext_cpu_serial == ext_cpu_serial &&
            vertex_bind_fast_check.gpu_serial == gpu_serial &&
            vertex_bind_fast_check.frame_tick == frame_tick &&
            vertex_bind_fast_check.tick == cur_tick) {
            if (vertex_bind_fast_check.tracked_write_serial == tracked_write_serial) [[likely]] {
                return;
            }
            bool all_clean = true;
            for (u32 m = enabled_mask; m != 0; m &= m - 1) {
                const Binding& binding = VertexBufferSlot(static_cast<u32>(std::countr_zero(m)));
                if (!memory_tracker.CleanSince(ext_cpu_serial,
                                               vertex_bind_fast_check.tracked_write_serial,
                                               binding.device_addr, binding.size)) {
                    all_clean = false;
                    break;
                }
            }
            if (all_clean) [[likely]] {
                vertex_bind_fast_check.tracked_write_serial = tracked_write_serial;
                return;
            }
        }
        HostBindings<Buffer> bindings{};
        u32 last_index = (std::numeric_limits<u32>::max)();
        const auto flush_bindings = [&]() {
            if (bindings.buffers.empty()) {
                return;
            }
            bindings.max_index = bindings.min_index + static_cast<u32>(bindings.buffers.size());
            runtime.BindVertexBuffers(bindings);
            bindings.buffers.clear();
            bindings.offsets.clear();
            bindings.sizes.clear();
            bindings.strides.clear();
            bindings.min_index = NUM_VERTEX_BUFFERS;
            bindings.max_index = 0;
            last_index = (std::numeric_limits<u32>::max)();
        };
        while (enabled_mask != 0) {
            const u32 index = std::countr_zero(enabled_mask);
            enabled_mask &= (enabled_mask - 1);
            const Binding& binding = VertexBufferSlot(index);
            Buffer& buffer = slot_buffers[binding.buffer_id];
            TouchBufferOnce(vertex_touches[index], buffer, binding.buffer_id);
            SynchronizeGeometryBuffer(index, binding.buffer_id, binding.device_addr, binding.size);
            if (!flags[Dirty::VertexBuffer0 + index]) {
                flush_bindings();
                continue;
            }
            flags[Dirty::VertexBuffer0 + index] = false;
            const u32 stride = maxwell3d->regs.vertex_streams[index].stride;
            const u32 offset = buffer.Offset(binding.device_addr);
            buffer.MarkUsage(offset, binding.size);
            if (!bindings.buffers.empty() && index != last_index + 1) {
                flush_bindings();
            }
            if (bindings.buffers.empty()) {
                bindings.min_index = index;
            }
            bindings.buffers.push_back(&buffer);
            bindings.offsets.push_back(offset);
            bindings.sizes.push_back(binding.size);
            bindings.strides.push_back(stride);
            last_index = index;
        }
        flush_bindings();
        vertex_bind_fast_check = {
            .engine = maxwell3d,
            .channel_id = current_channel_id,
            .enabled_mask = enabled_vertex_buffers_mask,
            .vertex_serial = vertex_buffers_serial,
            .deletions = buffer_deletions,
            .ext_cpu_serial = memory_tracker.ExternalCpuDirtySerial(),
            .tracked_write_serial = memory_tracker.TrackedWriteSerial(),
            .gpu_serial = memory_tracker.GpuDirtySerial(),
            .frame_tick = frame_tick,
            .tick = cur_tick,
            .valid = true,
        };
    } else {
        HostBindings<typename P::Buffer> host_bindings;
        bool any_valid{false};
        auto& flags = maxwell3d->dirty.flags;
        for (u32 index = 0; index < NUM_VERTEX_BUFFERS; ++index) {
            const Binding& binding = channel_state->vertex_buffers[index];
            Buffer& buffer = slot_buffers[binding.buffer_id];
            TouchBuffer(buffer, binding.buffer_id);
            SynchronizeBuffer(buffer, binding.device_addr, binding.size);
            if (!flags[Dirty::VertexBuffer0 + index]) {
                continue;
            }
            flags[Dirty::VertexBuffer0 + index] = false;

            host_bindings.min_index = (std::min)(host_bindings.min_index, index);
            host_bindings.max_index = (std::max)(host_bindings.max_index, index);
            any_valid = true;
        }

        if (any_valid) {
            host_bindings.max_index++;
            for (u32 index = host_bindings.min_index; index < host_bindings.max_index; index++) {
                flags[Dirty::VertexBuffer0 + index] = false;

                const Binding& binding = channel_state->vertex_buffers[index];
                Buffer& buffer = slot_buffers[binding.buffer_id];

                const u32 stride = maxwell3d->regs.vertex_streams[index].stride;
                const u32 offset = buffer.Offset(binding.device_addr);
                buffer.MarkUsage(offset, binding.size);

                host_bindings.buffers.push_back(&buffer);
                host_bindings.offsets.push_back(offset);
                host_bindings.sizes.push_back(binding.size);
                host_bindings.strides.push_back(stride);
            }
            runtime.BindVertexBuffers(host_bindings);
        }
    }
}

template <class P>
void BufferCache<P>::BindHostDrawIndirectBuffers() {
    const auto bind_buffer = [this](const Binding& binding) {
        Buffer& buffer = slot_buffers[binding.buffer_id];
        TouchBuffer(buffer, binding.buffer_id);
        SynchronizeBuffer(buffer, binding.device_addr, binding.size);
    };
    if (current_draw_indirect->include_count) {
        bind_buffer(channel_state->count_buffer_binding);
    }
    bind_buffer(channel_state->indirect_buffer_binding);
}

template <class P>
void BufferCache<P>::BindHostGraphicsUniformBuffers(size_t stage) {
    u32 dirty = ~0U;
    if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
        dirty = std::exchange(channel_state->dirty_uniform_buffers[stage], 0);
    }
    if constexpr (!NEEDS_BIND_UNIFORM_INDEX &&
                  VideoCommon::StreamUniformReusable<Runtime> &&
                  requires { runtime.ReserveDeferredUniformEntry(); }) {
        if (deferred_uniforms_out != nullptr) [[likely]] {
            u32 mask = channel_state->enabled_uniform_buffer_masks[stage];
            if (mask == 0) {
                return;
            }
            const bool has_owed = Nx2HasOwed();
            const bool ampere = Tegra::g_nx2_ampere.load(std::memory_order_relaxed);
            constexpr u32 MaxStream =
                VideoCommon::UniformStreamReuse<typename Runtime::StreamUniformRef>::MaxBytes;
            constexpr u32 MaxDeferredLarge = 16384;
            const u32 skip_limit =
                (std::min)(channel_state->uniform_buffer_skip_cache_size, MaxStream);
            const bool native_tiling = gpu_memory != nullptr && gpu_memory->UsesNativeTiling();
            const auto& stage_ubos = channel_state->uniform_buffers[stage];
            const auto& stage_sizes = (*channel_state->uniform_buffer_sizes)[stage];
            auto& stage_touches = uniform_touches[stage];
            auto& fast_mask = channel_state->fast_bound_uniform_buffers[stage];
            const u32 uniform_alignment = runtime.GetUniformBufferAlignment();
            const bool uniform_align_pow2 =
                uniform_alignment <= 1 || (uniform_alignment & (uniform_alignment - 1)) == 0;
            u32 deferred_mask = 0;
            u32 shots = 0;
            while (mask != 0) {
                const u32 index = static_cast<u32>(std::countr_zero(mask));
                mask &= mask - 1;
                if (index != 17) [[likely]] {
                    const Binding& binding = stage_ubos[index];
                    const u32 shader_size = stage_sizes[index];
                    const u32 size = (std::min)(binding.size, shader_size);
                    const DAddr device_addr = binding.device_addr;
                    if (deferred_uniforms_allow_inline && binding.buffer_id != NULL_BUFFER_ID &&
                        size > 0 && size <= MaxDeferredLarge &&
                        (size <= skip_limit || (shader_size == 0x10000 && native_tiling) ||
                         memory_tracker.IsRegionCpuModified(device_addr, size)) &&
                        (!has_owed || !Nx2Owes(device_addr, size))) [[likely]] {
                        const bool may_be_gpu_mod =
                            !ampere || Tegra::Nx2MayBeGpuWritten(device_addr, size);
                        if (!may_be_gpu_mod ||
                            !memory_tracker.IsRegionGpuModified(device_addr, size) ||
                            !gpu_modified_ranges.Intersects(device_addr, size)) [[likely]] {
                            if constexpr (requires { runtime.AllocRenderInline(size); }) {
                                const auto [dst, ring_off] = runtime.AllocRenderInline(size);
                                if (dst != nullptr) [[likely]] {
                                    const u32 page_off =
                                        static_cast<u32>(device_addr & Core::DEVICE_PAGEMASK);
                                    if (page_off + size <= Core::DEVICE_PAGESIZE) [[likely]] {
                                        if (const u8* const p =
                                                device_memory.template GetPointer<u8>(device_addr))
                                            [[likely]] {
                                            std::memcpy(dst, p, size);
                                        } else {
                                            device_memory.ReadBlockUnsafe(device_addr, dst, size);
                                        }
                                    } else {
                                        device_memory.ReadBlockUnsafe(device_addr, dst, size);
                                    }
                                    shader_read_pages.Mark(device_addr, size);
                                    ++shots;
                                    TouchBufferOnce(stage_touches[index], binding.buffer_id);
                                    deferred_mask |= 1u << index;
                                    if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
                                        channel_state->uniform_buffer_binding_sizes[stage][0] =
                                            size;
                                    }
                                    const u16 entry_idx = runtime.ReserveDeferredUniformEntry();
                                    deferred_uniforms_out->push_back(
                                        VideoCommon::DeferredStreamUniform{
                                            .device_addr =
                                                (u64{1} << 63) | static_cast<u64>(ring_off),
                                            .size = size,
                                            .entry_index = entry_idx,
                                            .stage = static_cast<u8>(stage),
                                            .slot = static_cast<u8>(index),
                                        });
                                    continue;
                                }
                            }
                        }
                    } else if (binding.buffer_id != NULL_BUFFER_ID && size > MaxDeferredLarge &&
                               (!has_owed || !Nx2Owes(device_addr, size))) {
                        const bool is_native_bank = shader_size == 0x10000 && native_tiling;
                        BindMemo& memo = uniform_bind_memo[stage][index];
                        if ((!is_native_bank || memo.native_checked) &&
                            BindMemoSyncHit(memo, binding.buffer_id, device_addr, size))
                            [[likely]] {
                            Buffer& buffer = slot_buffers[binding.buffer_id];
                            const u32 offset = buffer.Offset(device_addr);
                            const bool aligned =
                                uniform_alignment <= 1 ||
                                (uniform_align_pow2 ? (offset & (uniform_alignment - 1)) == 0
                                                    : (offset % uniform_alignment) == 0);
                            if (aligned) [[likely]] {
                                ++shots;
                                ++channel_state->uniform_cache_hits[0];
                                TouchBufferOnce(stage_touches[index], binding.buffer_id);
                                deferred_mask |= 1u << index;
                                buffer.MarkUsage(offset, size);
                                runtime.BindUniformBuffer(buffer, offset, size);
                                continue;
                            }
                        }
                    }
                }
                BindHostGraphicsUniformBuffer(stage, index, 0, true);
            }
            if (deferred_mask != 0) [[likely]] {
                uniform_keep.clean[stage] &= ~deferred_mask;
                fast_mask |= 1u;
            }
            channel_state->uniform_cache_shots[0] += shots;
            return;
        }
    }
    u32 binding_index = 0;
    ForEachEnabledBit(channel_state->enabled_uniform_buffer_masks[stage], [&](u32 index) {
        const bool needs_bind = ((dirty >> index) & 1) != 0;
        BindHostGraphicsUniformBuffer(stage, index, binding_index, needs_bind);
        if constexpr (NEEDS_BIND_UNIFORM_INDEX) {
            ++binding_index;
        }
    });
}

template <class P>
void BufferCache<P>::BindHostGraphicsUniformBuffer(size_t stage, u32 index, u32 binding_index, bool needs_bind) {
    ++channel_state->uniform_cache_shots[0];
    // Banks 24-31 (the root tables; NVN2 keeps push constants in table 0) are read from bank 17,
    // which such games do not bind: stream the tables' current words, one after another, as that
    // buffer.
    if (index == 17 && maxwell3d->root_tables.loaded && channel_state->uniform_buffers[stage][index].size == 0) {
        const auto& words = maxwell3d->root_tables.tables;
        static_assert(sizeof(words) == 8 * 256);
        const u32 size = (*channel_state->uniform_buffer_sizes)[stage][index];
        const u32 copied = (std::min)(size, static_cast<u32>(sizeof(words)));
        if constexpr (VideoCommon::StreamUniformReusable<Runtime>) {
            const u64 serial = maxwell3d->root_tables.serial;
            if (root_tables_stream_cache.engine == maxwell3d &&
                root_tables_stream_cache.size >= size &&
                root_tables_stream_cache.serial == serial &&
                VideoCommon::uniform_reuse_detail::StreamUniformSlotAlive(
                    runtime, root_tables_stream_cache.ref, root_tables_stream_cache.tick)) {
                runtime.RebindStreamUniform(root_tables_stream_cache.ref, size);
            } else {
                const std::span<u8> span = runtime.BindMappedUniformBuffer(stage, binding_index, size);
                std::memcpy(span.data(), words.data(), copied);
                if (span.size() > copied) {
                    std::memset(span.data() + copied, 0, span.size() - copied);
                }
                root_tables_stream_cache.ref = runtime.LastStreamUniformRef();
                root_tables_stream_cache.engine = maxwell3d;
                root_tables_stream_cache.serial = serial;
                root_tables_stream_cache.tick = runtime.CurrentTick();
                root_tables_stream_cache.size = size;
            }
        } else {
            const std::span<u8> span = runtime.BindMappedUniformBuffer(stage, binding_index, size);
            std::memcpy(span.data(), words.data(), copied);
            if (span.size() > copied) {
                std::memset(span.data() + copied, 0, span.size() - copied);
            }
        }
        channel_state->fast_bound_uniform_buffers[stage] |= 1u << binding_index;
        channel_state->uniform_buffer_binding_sizes[stage][binding_index] = size;
        return;
    }
    const Binding& binding = channel_state->uniform_buffers[stage][index];
    const DAddr device_addr = binding.device_addr;
    const u32 shader_size = (*channel_state->uniform_buffer_sizes)[stage][index];
    const u32 size = (std::min)(binding.size, shader_size);
    const bool has_host_buffer = binding.buffer_id != NULL_BUFFER_ID;
    // Native programs keep tables next to their code in a 64 KiB bank read with indirect offsets
    // (Splatoon Raiders: the dialogue box corners in c1). Writes to that memory can go unnoticed by
    // the memory tracker, leaving stale host contents, so upload such a bank again once per frame.
    const bool native_bank = shader_size == 0x10000 && has_host_buffer && size != 0 &&
                             gpu_memory != nullptr && gpu_memory->UsesNativeTiling();
    bool verify_kept = false;
    bool owes_checked = false;
    bool owes_cached = false;
    const auto range_owes = [&]() noexcept -> bool {
        if (!owes_checked) {
            owes_checked = true;
            owes_cached = Nx2Owes(device_addr, size);
        }
        return owes_cached;
    };
    if constexpr (VideoCommon::StreamUniformReusable<Runtime>) {
        // Unnoticed writes would reach a kept bank too: those stream as before.
        // A range with GPU-written list words owed in it streams: they go over the stream
        // (Nx2ListIndirect).
        if (UniformRangeKept(stage, index, device_addr, size) && !native_bank && !range_owes()) {
            auto& reuse = ActiveUniformReuse();
            if (ubo_keep_verify) {
                // Only the ranges RebindKeptUniform would bind again: the others are streamed.
                if (VideoCommon::KeptUniformMatches(reuse, runtime, stage, index, device_addr,
                                                    size)) {
                    ++uniform_keep.verified;
                    verify_kept = true;
                    if (!VideoCommon::KeptUniformHolds<Runtime>(reuse, device_memory, stage, index,
                                                                device_addr, size)) {
                        if (uniform_keep.mismatches++ < 16) {
                            LOG_ERROR(HW_GPU,
                                      "Uniform keep verify: stage {} slot {} at {:#x}+{:#x} "
                                      "changed since the previous draw",
                                      stage, index, device_addr, size);
                        }
                    }
                }
            } else if (VideoCommon::RebindKeptUniform(reuse, runtime, stage, index, device_addr,
                                                      size)) {
                channel_state->fast_bound_uniform_buffers[stage] |= 1u << binding_index;
                channel_state->uniform_buffer_binding_sizes[stage][binding_index] = size;
                ++uniform_keep.kept;
                return;
            }
        }
        uniform_keep.clean[stage] &= ~(1u << index);
    }
    // A kept range binds a stream allocation, not the buffer: the buffer is touched once it is
    // read.
    TouchBufferOnce(uniform_touches[stage][index], binding.buffer_id);
    const bool may_be_gpu_modified =
        !Tegra::g_nx2_ampere.load(std::memory_order_relaxed) ||
        Tegra::Nx2MayBeGpuWritten(device_addr, size);
    bool use_fast_buffer = has_host_buffer && size <= channel_state->uniform_buffer_skip_cache_size &&
                           (!may_be_gpu_modified ||
                            !memory_tracker.IsRegionGpuModified(device_addr, size) ||
                            !gpu_modified_ranges.Intersects(device_addr, size));
    u32 offset = 0;
    if (!use_fast_buffer) {
        offset = has_host_buffer ? slot_buffers[binding.buffer_id].Offset(device_addr) : 0;
        if (has_host_buffer) {
            const u32 alignment = runtime.GetUniformBufferAlignment();
            use_fast_buffer =
                alignment > 1 && ((alignment & (alignment - 1)) == 0 ? (offset & (alignment - 1)) != 0
                                                                     : (offset % alignment) != 0);
        }
    }
    if (use_fast_buffer) {
        channel_state->fast_bound_uniform_buffers[stage] |= 1u << binding_index;
        channel_state->uniform_buffer_binding_sizes[stage][binding_index] = size;
        // Stream buffer path to avoid stalling on non-Nvidia drivers or Vulkan
        bool streamed = false;
        if constexpr (VideoCommon::StreamUniformReusable<Runtime>) {
            // The same bytes as this slot's previous bind, in the same command buffer: bind that
            // stream allocation again instead of allocating and copying (uniform_stream_reuse.h).
            // EDEN_NX2_UBOREUSE=0 turns it off.
            if (VideoCommon::UniformStreamReuseEnabled() && !range_owes()) {
                u32 kept_size = size;
                const u64 host_serial =
                    gpu_memory != nullptr
                        ? ((static_cast<u64>(gpu_memory->GetID() + 1) << 48) |
                           (gpu_memory->HostPointerSerial() & ((u64{1} << 48) - 1)))
                        : 0;
                streamed = VideoCommon::BindSmallUniformReusing(
                    ActiveUniformReuse(), runtime, device_memory, stage, index, binding_index,
                    device_addr, size, ubo_keep_verify, &kept_size, host_serial);
                if (streamed) {
                    uniform_keep.clean[stage] |= 1u << index;
                    uniform_keep.ranges[stage][index] = {device_addr, kept_size};
                    ++uniform_keep.streamed_binds;
                }
            }
        }
        if (!streamed) {
            const std::span<u8> span = runtime.BindMappedUniformBuffer(stage, binding_index, size);
            device_memory.ReadBlockUnsafe(device_addr, span.data(), size);
            if constexpr (requires { runtime.LastStreamUniformRef().buffer; }) {
                const auto stream = runtime.LastStreamUniformRef();
                Nx2PatchOwed(device_addr, size, stream.buffer, stream.offset,
                             Tegra::Nx2ListIndirect::OwedReader::GraphicsUniform);
            }
        }
        return;
    }
    // Classic cached path
    Buffer& buffer = slot_buffers[binding.buffer_id];
    bool native_uploaded_full = false;
    if (native_bank && (Nx2Perf::Verify() || device_addr < last_native_indirect_begin ||
                        device_addr + size > last_native_indirect_end)) {
        const DAddr req_end = device_addr + size;
        DAddr cursor = device_addr;
        boost::container::small_vector<std::pair<DAddr, DAddr>, 4> uncovered;
        native_indirect_uniforms_this_frame.ForEachInRange(
            device_addr, size, [&](DAddr lower, DAddr upper) {
                if (cursor < lower) {
                    uncovered.emplace_back(cursor, lower);
                }
                cursor = (std::max)(cursor, upper);
            });
        if (cursor < req_end) {
            uncovered.emplace_back(cursor, req_end);
        }
        if (uncovered.empty()) {
            last_native_indirect_begin = device_addr;
            last_native_indirect_end = req_end;
        } else if (!may_be_gpu_modified || !memory_tracker.IsRegionGpuModified(device_addr, size)) {
            const auto hash_bytes = [](const u8* data, u64 len) noexcept -> u64 {
                u64 off = 0;
#if defined(__AVX2__)
                __m256i v0 = _mm256_set1_epi64x(static_cast<long long>(0x9E3779B97F4A7C15ULL ^ len));
                __m256i v1 = _mm256_set1_epi64x(static_cast<long long>(0xBF58476D1CE4E5B9ULL));
                __m256i v2 = _mm256_set1_epi64x(static_cast<long long>(0x94D049BB133111EBULL));
                __m256i v3 = _mm256_set1_epi64x(static_cast<long long>(0xD6E8FEB86659FD93ULL));
                for (; off + 128 <= len; off += 128) {
                    const __m256i d0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + off));
                    const __m256i d1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + off + 32));
                    const __m256i d2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + off + 64));
                    const __m256i d3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + off + 96));
                    v0 = _mm256_add_epi64(_mm256_xor_si256(v0, d0), _mm256_slli_epi64(v0, 1));
                    v1 = _mm256_add_epi64(_mm256_xor_si256(v1, d1), _mm256_slli_epi64(v1, 1));
                    v2 = _mm256_add_epi64(_mm256_xor_si256(v2, d2), _mm256_slli_epi64(v2, 1));
                    v3 = _mm256_add_epi64(_mm256_xor_si256(v3, d3), _mm256_slli_epi64(v3, 1));
                }
                const __m256i acc = _mm256_xor_si256(_mm256_add_epi64(v0, v1), _mm256_add_epi64(v2, v3));
                alignas(32) u64 lanes[4];
                _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), acc);
                u64 h0 = lanes[0] ^ (lanes[1] * 0x9E3779B97F4A7C15ULL);
                u64 h1 = lanes[2] ^ (lanes[3] * 0xBF58476D1CE4E5B9ULL);
#elif defined(_M_X64) || defined(__SSE2__)
                __m128i v0 = _mm_set1_epi64x(static_cast<long long>(0x9E3779B97F4A7C15ULL ^ len));
                __m128i v1 = _mm_set1_epi64x(static_cast<long long>(0xBF58476D1CE4E5B9ULL));
                __m128i v2 = _mm_set1_epi64x(static_cast<long long>(0x94D049BB133111EBULL));
                __m128i v3 = _mm_set1_epi64x(static_cast<long long>(0xD6E8FEB86659FD93ULL));
                for (; off + 64 <= len; off += 64) {
                    const __m128i d0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + off));
                    const __m128i d1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + off + 16));
                    const __m128i d2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + off + 32));
                    const __m128i d3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + off + 48));
                    v0 = _mm_add_epi64(_mm_xor_si128(v0, d0), _mm_slli_epi64(v0, 1));
                    v1 = _mm_add_epi64(_mm_xor_si128(v1, d1), _mm_slli_epi64(v1, 1));
                    v2 = _mm_add_epi64(_mm_xor_si128(v2, d2), _mm_slli_epi64(v2, 1));
                    v3 = _mm_add_epi64(_mm_xor_si128(v3, d3), _mm_slli_epi64(v3, 1));
                }
                const __m128i acc = _mm_xor_si128(_mm_add_epi64(v0, v1), _mm_add_epi64(v2, v3));
                alignas(16) u64 lanes[2];
                _mm_store_si128(reinterpret_cast<__m128i*>(lanes), acc);
                u64 h0 = lanes[0];
                u64 h1 = lanes[1];
#else
                u64 h0 = 0x9E3779B97F4A7C15ULL ^ len;
                u64 h1 = 0xBF58476D1CE4E5B9ULL;
#endif
                for (; off + 8 <= len; off += 8) {
                    u64 v;
                    std::memcpy(&v, data + off, 8);
                    h0 = (h0 ^ v) * 0x9E3779B97F4A7C15ULL;
                }
                for (; off < len; ++off) {
                    h1 = (h1 ^ data[off]) * 0xBF58476D1CE4E5B9ULL;
                }
                u64 h = h0 ^ (h1 * 0xBF58476D1CE4E5B9ULL);
                h ^= h >> 30;
                h *= 0xBF58476D1CE4E5B9ULL;
                h ^= h >> 27;
                h *= 0x94D049BB133111EBULL;
                return h ^ (h >> 31);
            };
            const DAddr buf_end = buffer.CpuAddr() + buffer.SizeBytes();
            u64 total_uploaded = 0;
            u64 covered_bytes = 0;
            u64 largest = 0;
            upload_copies.clear();
            boost::container::small_vector<std::pair<DAddr, u64>, 4> uploaded_chunks;
            for (const auto& [sub_begin, sub_end] : uncovered) {
                const DAddr target_end =
                    (std::min)(Common::AlignUp(sub_end, Core::DEVICE_PAGESIZE), buf_end);
                DAddr mapped_end = sub_begin;
                while (mapped_end < target_end &&
                       device_memory.template GetPointer<u8>(mapped_end) != nullptr) {
                    mapped_end += Core::DEVICE_PAGESIZE - (mapped_end & Core::DEVICE_PAGEMASK);
                }
                mapped_end = (std::min)(mapped_end, target_end);
                if (mapped_end <= sub_begin) {
                    native_indirect_uniforms_this_frame.Add(sub_begin, sub_end - sub_begin);
                    continue;
                }
                const u64 chunk = mapped_end - sub_begin;
                if (may_be_gpu_modified && memory_tracker.IsRegionGpuModified(sub_begin, chunk)) {
                    continue;
                }
                bool hash_unchanged = false;
                u64 chunk_hash = 0;
                bool has_chunk_hash = false;
                const u64 buf_creation_id = buffer.getCreationId();
                if (!may_be_gpu_modified && !Nx2Perf::Verify()) {
                    const bool cpu_mod = memory_tracker.IsRegionCpuModified(sub_begin, chunk);
                    auto it = !cpu_mod ? native_indirect_hashes.find(sub_begin)
                                       : native_indirect_hashes.end();
                    const bool entry_matches =
                        it != native_indirect_hashes.end() && it->second.size == chunk &&
                        it->second.creation_id == buf_creation_id;
                    if (const u8* const direct = device_memory.GetSpan(sub_begin, chunk)) {
                        chunk_hash = hash_bytes(direct, chunk);
                        has_chunk_hash = true;
                        if (entry_matches && it->second.hash == chunk_hash) {
                            hash_unchanged = true;
                        }
                    }
                }
                if (!hash_unchanged) {
                    upload_copies.push_back(BufferCopy{
                        .src_offset = total_uploaded,
                        .dst_offset = buffer.Offset(sub_begin),
                        .size = chunk,
                    });
                    uploaded_chunks.emplace_back(sub_begin, chunk);
                    total_uploaded += chunk;
                    largest = (std::max)(largest, chunk);
                    if (has_chunk_hash) {
                        if (native_indirect_hashes.size() >= 2048) {
                            native_indirect_hashes.clear();
                        }
                        native_indirect_hashes[sub_begin] = NativeBankHash{
                            .size = chunk,
                            .hash = chunk_hash,
                            .creation_id = buf_creation_id,
                        };
                    }
                }
                covered_bytes += chunk;
                native_indirect_uniforms_this_frame.Add(sub_begin, chunk);
                if (mapped_end < sub_end) {
                    native_indirect_uniforms_this_frame.Add(mapped_end, sub_end - mapped_end);
                }
            }
            if (total_uploaded != 0) {
                UploadMemory(buffer, total_uploaded, largest,
                             std::span<BufferCopy>(upload_copies.data(), upload_copies.size()));
                if (!may_be_gpu_modified) {
                    for (const auto& [chunk_begin, chunk_size] : uploaded_chunks) {
                        const DAddr clear_begin =
                            Common::AlignUp(chunk_begin, Core::DEVICE_PAGESIZE);
                        const DAddr clear_end =
                            Common::AlignDown(chunk_begin + chunk_size, Core::DEVICE_PAGESIZE);
                        if (clear_end > clear_begin) {
                            memory_tracker.ForEachDirtyUploadRange(clear_begin,
                                                                   clear_end - clear_begin,
                                                                   [](u64, u64) {});
                        }
                    }
                }
            }
            if (!may_be_gpu_modified && total_uploaded != 0 && uncovered.size() == 1 &&
                uncovered[0].first == device_addr && covered_bytes >= size &&
                (device_addr & Core::DEVICE_PAGEMASK) == 0 &&
                (covered_bytes & Core::DEVICE_PAGEMASK) == 0 &&
                device_memory.IsRangeCached(device_addr, size)) {
                native_uploaded_full = true;
            }
            last_native_indirect_begin = device_addr;
            last_native_indirect_end = req_end;
        }
    }
    if (verify_kept && uniform_keep.mismatches++ < 16) {
        LOG_ERROR(HW_GPU,
                  "Uniform keep verify: stage {} slot {} at {:#x}+{:#x} is no longer streamed",
                  stage, index, device_addr, size);
    }
    BindMemo* const bind_memo = has_host_buffer ? &uniform_bind_memo[stage][index] : nullptr;
    const bool bind_memo_hit = !native_uploaded_full && bind_memo != nullptr && !range_owes() &&
                               BindMemoSyncHit(*bind_memo, binding.buffer_id, device_addr, size);
    if (bind_memo_hit) {
        if (native_bank && device_memory.IsRangeCached(device_addr, size)) {
            bind_memo->native_checked = true;
        }
        ++channel_state->uniform_cache_hits[0];
    } else if (native_uploaded_full) {
        const u64 ext_cpu_before = memory_tracker.ExternalCpuDirtySerial();
        const u64 tracked_before = memory_tracker.TrackedWriteSerial();
        shader_read_pages.Mark(device_addr, size);
        if constexpr (requires { buffer.Handle(); }) {
            if (Nx2PatchOwed(device_addr, size, buffer.Handle(), offset,
                             Tegra::Nx2ListIndirect::OwedReader::GraphicsUniform)) {
                buffer.MarkUsage(offset, size);
            }
        }
        if (bind_memo != nullptr) {
            BindMemoNote(*bind_memo, binding.buffer_id, device_addr, size, ext_cpu_before,
                         tracked_before, false, range_owes(), true);
        }
    } else {
        const u64 ext_cpu_before = memory_tracker.ExternalCpuDirtySerial();
        const u64 tracked_before = memory_tracker.TrackedWriteSerial();
        if (SynchronizeBuffer(buffer, device_addr, size,
                              Tegra::Nx2ListIndirect::OwedReader::GraphicsUniform)) {
            ++channel_state->uniform_cache_hits[0];
        }
        if (bind_memo != nullptr) {
            const bool native_cached =
                native_bank && device_memory.IsRangeCached(device_addr, size);
            BindMemoNote(*bind_memo, binding.buffer_id, device_addr, size, ext_cpu_before,
                         tracked_before, false, range_owes(), native_cached);
        }
    }
    // Skip binding if it's not needed and if the bound buffer is not the fast version
    // This exists to avoid instances where the fast buffer is bound and a GPU write happens
    needs_bind |= HasFastUniformBufferBound(stage, binding_index);
    if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
        needs_bind |= channel_state->uniform_buffer_binding_sizes[stage][binding_index] != size;
    }
    if (!needs_bind) {
        return;
    }
    if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
        channel_state->uniform_buffer_binding_sizes[stage][binding_index] = size;
    }
    const u64 cur_tick = runtime.CurrentTick();
    if (!bind_memo_hit || !bind_memo->usage_marked || bind_memo->tick != cur_tick) {
        buffer.MarkUsage(offset, size);
        if (bind_memo != nullptr && bind_memo->valid) {
            bind_memo->tick = cur_tick;
            bind_memo->usage_marked = true;
        }
    }
    if constexpr (NEEDS_BIND_UNIFORM_INDEX) {
        runtime.BindUniformBuffer(stage, binding_index, buffer, offset, size);
    } else {
        runtime.BindUniformBuffer(buffer, offset, size);
    }
    channel_state->fast_bound_uniform_buffers[stage] &= ~(1u << binding_index);
}

template <class P>
void BufferCache<P>::RefreshMultiRangeSegments(std::vector<MultiRangeSegment>& pool) {
    if constexpr (requires { runtime.BindMultiRangeStorageBuffer(u64{}, bool{}); }) {
        VideoCommon::RefreshMultiRangeSegments(
            std::span{pool}, [this](BufferId id) { return slot_buffers.contains(id); },
            [this](DAddr address, u32 size) {
                return FindBuffer(address, size, runtime.PrefersSparseSources());
            });
    }
}

template <class P>
void BufferCache<P>::ResolveMultiRangeStorage(Binding& binding, bool is_written,
                                              std::vector<MultiRangeSegment>& pool) {
    binding.segment_first = 0;
    binding.segment_count = 0;
    if constexpr (requires { runtime.BindMultiRangeStorageBuffer(u64{}, bool{}); }) {
        if (binding.known_single_range && !Nx2Perf::Verify()) [[likely]] {
            return;
        }
        if (binding.gpu_addr == 0 || binding.size == 0) {
            return;
        }
        // A range contained within a single 4 KiB GPU page can never span multiple segments.
        if (binding.size <= Core::DEVICE_PAGESIZE - (binding.gpu_addr & Core::DEVICE_PAGEMASK))
            [[likely]] {
            return;
        }
        if (is_written && !runtime.PrefersSparseSources()) {
            return;
        }
        // Ranges found in one segment, until a map changes: the query is a hash lookup, for
        // every storage binding of every draw.
        const u64 map_serial = gpu_memory->MapSerial();
        const size_t sr_idx = static_cast<size_t>(
            ((binding.gpu_addr >> 8) * 0x9E3779B97F4A7C15ULL) >> 54);
        SingleRangeMemo& memo = single_ranges[sr_idx];
        const bool memo_hit = memo.memory == gpu_memory && memo.map_serial == map_serial &&
                              memo.gpu_addr == binding.gpu_addr && binding.size <= memo.size;
        if (memo_hit && !Nx2Perf::Verify()) {
            return;
        }
        const VirtualSegments* found =
            virtual_ranges.Query(*gpu_memory, binding.gpu_addr, binding.size);
        if (!found || found->size() < 2) {
            // No segments also means a gap: a shorter range at the address may still be split.
            if (found && found->size() == 1) {
                memo = {gpu_memory, map_serial, binding.gpu_addr, binding.size};
            }
            return;
        }
        if (memo_hit) {
            LOG_ERROR(HW_GPU, "Nx2Perf storage range: {:#x}+{:#x} remembered in one segment, has {}",
                      binding.gpu_addr, binding.size, found->size());
        }
        const VirtualSegments& segments = *found;
        const u32 first = static_cast<u32>(pool.size());
        const bool prefer_sparse = runtime.PrefersSparseSources();
        for (const VirtualSegment& segment : segments) {
            const BufferId buffer_id =
                FindBuffer(segment.device_addr, segment.size, prefer_sparse);
            if (!buffer_id) {
                pool.resize(first);
                return;
            }
            pool.push_back(MultiRangeSegment{
                .buffer_id = buffer_id,
                .device_addr = segment.device_addr,
                .size = segment.size,
            });
        }
        if (segments.size() > (std::numeric_limits<u16>::max)()) {
            pool.resize(first);
            return;
        }
        binding.segment_first = first;
        binding.segment_count = static_cast<u16>(segments.size());
    }
}

template <class P>
bool BufferCache<P>::BindMultiRangeStorage(const Binding& binding, bool is_written,
                                           std::span<const MultiRangeSegment> pool,
                                           u64 write_mark_limit) {
    if constexpr (requires { runtime.BindMultiRangeStorageBuffer(u64{}, bool{}); }) {
        if (binding.segment_count < 2) {
            return false;
        }
        if (binding.segment_first > pool.size() ||
            binding.segment_count > pool.size() - binding.segment_first) {
            return false;
        }
        const auto segments = pool.subspan(binding.segment_first, binding.segment_count);
        if (!MultiRangeSegmentsLive(segments,
                                    [this](BufferId id) { return slot_buffers.contains(id); })) {
            return false;
        }
        const u64 key = (static_cast<u64>(gpu_memory->GetID()) << 48) ^ binding.gpu_addr;
        runtime.ResetMultiRange();
        for (u32 index = 0; index < binding.segment_count; ++index) {
            const MultiRangeSegment& segment = pool[binding.segment_first + index];
            Buffer& buffer = slot_buffers[segment.buffer_id];
            TouchBuffer(buffer, segment.buffer_id);
            SynchronizeBuffer(buffer, segment.device_addr, segment.size);
            const u32 offset = buffer.Offset(segment.device_addr);
            buffer.MarkUsage(offset, segment.size);
            if (is_written && write_mark_limit != 0) {
                // write_mark_limit: the native write mark (BindComputeStorageBuffer), spread over
                // the segments in order.
                const u32 mark = static_cast<u32>(std::min<u64>(segment.size, write_mark_limit));
                MarkWrittenBuffer(segment.buffer_id, segment.device_addr, mark);
                if (write_mark_limit != ~u64{0}) {
                    write_mark_limit -= mark;
                }
            }
            runtime.PushMultiRangeSource(buffer, offset, segment.size);
        }
        return BindFreshMultiRangeStorage(runtime, key, is_written);
    } else {
        return false;
    }
}

template <class P>
void BufferCache<P>::BindHostGraphicsStorageBuffers(size_t stage) {
    u32 binding_index = 0;
    ForEachEnabledBit(channel_state->enabled_storage_buffers[stage], [&](u32 index) {
        const Binding& binding = channel_state->storage_buffers[stage][index];
        const bool is_written = ((channel_state->written_storage_buffers[stage] >> index) & 1) != 0;
        if (BindMultiRangeStorage(binding, is_written, graphics_segments)) {
            return;
        }
        Buffer& buffer = slot_buffers[binding.buffer_id];
        const u32 size = binding.size;
        const u32 offset = buffer.Offset(binding.device_addr);
        BindMemo* const bind_memo = !is_written && binding.buffer_id != NULL_BUFFER_ID
                                        ? &storage_bind_memo[stage][index]
                                        : nullptr;
        const bool bind_memo_hit =
            bind_memo != nullptr && !Nx2Owes(binding.device_addr, size) &&
            BindMemoSyncHit(*bind_memo, binding.buffer_id, binding.device_addr, size);
        if (bind_memo_hit) {
            const u64 cur_tick = runtime.CurrentTick();
            if (!bind_memo->usage_marked || bind_memo->tick != cur_tick) {
                buffer.MarkUsage(offset, size);
                bind_memo->tick = cur_tick;
                bind_memo->usage_marked = true;
            }
        } else {
            const u64 ext_cpu_before = memory_tracker.ExternalCpuDirtySerial();
            const u64 tracked_before = memory_tracker.TrackedWriteSerial();
            TouchBuffer(buffer, binding.buffer_id);
            SynchronizeBuffer(buffer, binding.device_addr, size);
            buffer.MarkUsage(offset, size);
            if (is_written) {
                MarkWrittenBuffer(binding.buffer_id, binding.device_addr, size);
            } else if (bind_memo != nullptr) {
                BindMemoNote(*bind_memo, binding.buffer_id, binding.device_addr, size,
                             ext_cpu_before, tracked_before, true,
                             Nx2Owes(binding.device_addr, size));
            }
        }

        if constexpr (NEEDS_BIND_STORAGE_INDEX) {
            runtime.BindStorageBuffer(stage, binding_index, buffer, offset, size, is_written);
            ++binding_index;
        } else {
            runtime.BindStorageBuffer(buffer, offset, size, is_written);
        }
    });
}

template <class P>
void BufferCache<P>::BindHostGraphicsTextureBuffers(size_t stage) {
    ForEachEnabledBit(channel_state->enabled_texture_buffers[stage], [&](u32 index) {
        const TextureBufferBinding& binding = channel_state->texture_buffers[stage][index];
        Buffer& buffer = slot_buffers[binding.buffer_id];
        const u32 size = binding.size;
        SynchronizeBuffer(buffer, binding.device_addr, size);

        const bool is_written = ((channel_state->written_texture_buffers[stage] >> index) & 1) != 0;
        if (is_written) {
            MarkWrittenBuffer(binding.buffer_id, binding.device_addr, size);
        }

        const u32 offset = buffer.Offset(binding.device_addr);
        const PixelFormat format = binding.format;
        buffer.MarkUsage(offset, size);
        if constexpr (SEPARATE_IMAGE_BUFFERS_BINDINGS) {
            if (((channel_state->image_texture_buffers[stage] >> index) & 1) != 0) {
                runtime.BindImageBuffer(buffer, offset, size, format);
            } else {
                runtime.BindTextureBuffer(buffer, offset, size, format);
            }
        } else {
            runtime.BindTextureBuffer(buffer, offset, size, format);
        }
    });
}

template <class P>
void BufferCache<P>::BindHostTransformFeedbackBuffers() {
    if (maxwell3d->regs.transform_feedback_enabled == 0) {
        return;
    }
    HostBindings<typename P::Buffer> host_bindings;
    for (u32 index = 0; index < NUM_TRANSFORM_FEEDBACK_BUFFERS; ++index) {
        const Binding& binding = channel_state->transform_feedback_buffers[index];
        const auto& control = maxwell3d->regs.transform_feedback.controls[index];
        const bool has_layout = control.varying_count != 0 || control.stride != 0;

        Buffer* host_buffer = &slot_buffers[NULL_BUFFER_ID];
        u32 offset = 0;
        u32 size = 0;

        if (has_layout && binding.buffer_id != NULL_BUFFER_ID && binding.size != 0) {
            Buffer& buffer = slot_buffers[binding.buffer_id];
            TouchBuffer(buffer, binding.buffer_id);
            size = binding.size;
            SynchronizeBuffer(buffer, binding.device_addr, size);
            MarkWrittenBuffer(binding.buffer_id, binding.device_addr, size);
            offset = buffer.Offset(binding.device_addr);
            buffer.MarkUsage(offset, size);
            host_buffer = &buffer;
        }

        host_bindings.buffers.push_back(host_buffer);
        host_bindings.offsets.push_back(offset);
        host_bindings.sizes.push_back(size);
    }
    runtime.BindTransformFeedbackBuffers(host_bindings);
}

template <class P>
void BufferCache<P>::BindHostComputeUniformBuffers() {
    if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
        // Mark all uniform buffers as dirty
        channel_state->dirty_uniform_buffers.fill(~u32{0});
        channel_state->fast_bound_uniform_buffers.fill(0);
    }
    u32 binding_index = 0;
    ForEachEnabledBit(channel_state->enabled_compute_uniform_buffer_mask, [&](u32 index) {
        const Binding& binding = channel_state->compute_uniform_buffers[index];
        Buffer& buffer = slot_buffers[binding.buffer_id];
        const u32 size =
            (std::min)(binding.size, (*channel_state->compute_uniform_buffer_sizes)[index]);
        const auto saved = kepler_compute->ReplayUniform(index);
        if (size && saved.size() >= size) [[unlikely]] {
            auto dst = runtime.BindMappedUniformBuffer(0, binding_index, size);
            std::memcpy(dst.data(), saved.data(), size);
            return;
        }
        const bool has_host_buffer = binding.buffer_id != NULL_BUFFER_ID;
        const u32 offset = has_host_buffer ? buffer.Offset(binding.device_addr) : 0;
        const bool needs_alignment_stream = [&]() {
            if (!has_host_buffer) {
                return false;
            }
            const u32 alignment = runtime.GetUniformBufferAlignment();
            return alignment > 1 && (offset % alignment) != 0;
        }();
        // Small buffers the GPU has not written are streamed, as graphics ones are: synchronizing
        // them made every dispatch re-protect pages an inline upload had just unprotected (two
        // VirtualProtect calls per dispatch, ~4,000 dispatches a second in title 1).
        constexpr u32 MaxComputeStream = 16384;
        const bool may_be_gpu_modified =
            !Tegra::g_nx2_ampere.load(std::memory_order_relaxed) ||
            Tegra::Nx2MayBeGpuWritten(binding.device_addr, size);
        const bool gpu_mod =
            may_be_gpu_modified &&
            memory_tracker.IsRegionGpuModified(binding.device_addr, size) &&
            gpu_modified_ranges.Intersects(binding.device_addr, size);
        const bool use_fast_buffer =
            needs_alignment_stream ||
            (has_host_buffer && size <= MaxComputeStream && !gpu_mod &&
             (size <= channel_state->uniform_buffer_skip_cache_size ||
              memory_tracker.IsRegionCpuModified(binding.device_addr, size)));
        if (use_fast_buffer) {
            if constexpr (!NEEDS_BIND_UNIFORM_INDEX &&
                          VideoCommon::StreamUniformReusable<Runtime> &&
                          requires {
                              runtime.ReserveDeferredUniformEntry();
                              runtime.AllocRenderInline(u32{});
                          }) {
                constexpr u32 MaxDeferredLarge = 16384;
                if (deferred_uniforms_out != nullptr && deferred_uniforms_allow_inline &&
                    size > 0 && size <= MaxDeferredLarge &&
                    !Nx2Owes(binding.device_addr, size)) {
                    const auto [dst, ring_off] = runtime.AllocRenderInline(size);
                    if (dst != nullptr) [[likely]] {
                        const u32 page_off =
                            static_cast<u32>(binding.device_addr & Core::DEVICE_PAGEMASK);
                        if (page_off + size <= Core::DEVICE_PAGESIZE) [[likely]] {
                            if (const u8* const p = device_memory.template GetPointer<u8>(
                                    binding.device_addr)) [[likely]] {
                                std::memcpy(dst, p, size);
                            } else {
                                device_memory.ReadBlockUnsafe(binding.device_addr, dst, size);
                            }
                        } else {
                            device_memory.ReadBlockUnsafe(binding.device_addr, dst, size);
                        }
                        shader_read_pages.Mark(binding.device_addr, size);
                        const u16 entry_idx = runtime.ReserveDeferredUniformEntry();
                        deferred_uniforms_out->push_back(VideoCommon::DeferredStreamUniform{
                            .device_addr = (u64{1} << 63) | static_cast<u64>(ring_off),
                            .size = size,
                            .entry_index = entry_idx,
                            .stage = 0,
                            .slot = static_cast<u8>(index),
                        });
                        return;
                    }
                }
            }
            shader_read_pages.Mark(binding.device_addr, size);
            const std::span<u8> span =
                runtime.BindMappedUniformBuffer(0, binding_index, size);
            if (const u8* const direct = VideoCommon::uniform_reuse_detail::DirectUniformPointer(
                    device_memory, binding.device_addr, size)) [[likely]] {
                VideoCommon::uniform_reuse_detail::SmallBytesCopy(span.data(), direct, size);
            } else {
                device_memory.ReadBlockUnsafe(binding.device_addr, span.data(), size);
            }
            // GPU-written list words owed there go over their placeholders (Nx2ListIndirect).
            const auto stream = runtime.LastStreamUniformRef();
            Nx2PatchOwed(binding.device_addr, size, stream.buffer, stream.offset,
                         Tegra::Nx2ListIndirect::OwedReader::ComputeUniform);
            return;
        }

        BindMemo* const bind_memo =
            has_host_buffer ? &compute_uniform_bind_memo[index] : nullptr;
        const bool bind_memo_hit =
            bind_memo != nullptr && !Nx2Owes(binding.device_addr, size) &&
            BindMemoSyncHit(*bind_memo, binding.buffer_id, binding.device_addr, size);
        if (bind_memo_hit) {
            const u64 cur_tick = runtime.CurrentTick();
            if (!bind_memo->usage_marked || bind_memo->tick != cur_tick) {
                buffer.MarkUsage(offset, size);
                bind_memo->tick = cur_tick;
                bind_memo->usage_marked = true;
            }
        } else {
            const u64 ext_cpu_before = memory_tracker.ExternalCpuDirtySerial();
            const u64 tracked_before = memory_tracker.TrackedWriteSerial();
            TouchBuffer(buffer, binding.buffer_id);
            SynchronizeBuffer(buffer, binding.device_addr, size,
                              Tegra::Nx2ListIndirect::OwedReader::ComputeUniform);
            buffer.MarkUsage(offset, size);
            if (bind_memo != nullptr) {
                BindMemoNote(*bind_memo, binding.buffer_id, binding.device_addr, size,
                             ext_cpu_before, tracked_before, true,
                             Nx2Owes(binding.device_addr, size));
            }
        }
        if constexpr (NEEDS_BIND_UNIFORM_INDEX) {
            runtime.BindComputeUniformBuffer(binding_index, buffer, offset, size);
            ++binding_index;
        } else {
            runtime.BindUniformBuffer(buffer, offset, size);
        }
    });
}

template <class P>
void BufferCache<P>::BindHostComputeStorageBuffers() {
    u32 binding_index = 0;
    ForEachEnabledBit(channel_state->enabled_compute_storage_buffers, [&](u32 index) {
        const Binding& binding = channel_state->compute_storage_buffers[index];
        const bool is_written =
            ((channel_state->written_compute_storage_buffers >> index) & 1) != 0;
        // A native program's binding is min(layout, 8 MiB) because its pointer has no size, and
        // marking all of it GPU-written defers the CPU's later writes to those pages. Mark only
        // what BindComputeStorageBuffer worked out the dispatch can write; the binding keeps its
        // size so the shader can still read all of it.
        const bool native =
            ((channel_state->native_compute_storage_buffers >> index) & 1) != 0;
        const u64 write_mark_limit =
            native ? u64{channel_state->compute_storage_write_marks[index]} : ~u64{0};
        if (BindMultiRangeStorage(binding, is_written, compute_segments, write_mark_limit)) {
            return;
        }
        Buffer& buffer = slot_buffers[binding.buffer_id];
        const u32 size = binding.size;
        const u32 offset = buffer.Offset(binding.device_addr);
        BindMemo* const bind_memo = !is_written && binding.buffer_id != NULL_BUFFER_ID
                                        ? &compute_storage_bind_memo[index]
                                        : nullptr;
        const bool bind_memo_hit =
            bind_memo != nullptr && !Nx2Owes(binding.device_addr, size) &&
            BindMemoSyncHit(*bind_memo, binding.buffer_id, binding.device_addr, size);
        if (bind_memo_hit) {
            const u64 cur_tick = runtime.CurrentTick();
            if (!bind_memo->usage_marked || bind_memo->tick != cur_tick) {
                buffer.MarkUsage(offset, size);
                bind_memo->tick = cur_tick;
                bind_memo->usage_marked = true;
            }
        } else {
            const u64 ext_cpu_before = memory_tracker.ExternalCpuDirtySerial();
            const u64 tracked_before = memory_tracker.TrackedWriteSerial();
            TouchBuffer(buffer, binding.buffer_id);
            SynchronizeBuffer(buffer, binding.device_addr, size);
            buffer.MarkUsage(offset, size);

            const u32 mark =
                is_written ? static_cast<u32>(std::min<u64>(size, write_mark_limit)) : 0;
            if (mark != 0) {
                MarkWrittenBuffer(binding.buffer_id, binding.device_addr, mark, true);
            } else if (bind_memo != nullptr) {
                BindMemoNote(*bind_memo, binding.buffer_id, binding.device_addr, size,
                             ext_cpu_before, tracked_before, true,
                             Nx2Owes(binding.device_addr, size));
            }
        }

        if constexpr (NEEDS_BIND_STORAGE_INDEX) {
            runtime.BindComputeStorageBuffer(binding_index, buffer, offset, size, is_written);
            ++binding_index;
        } else {
            runtime.BindStorageBuffer(buffer, offset, size, is_written);
        }
    });
}

template <class P>
void BufferCache<P>::BindHostComputeTextureBuffers() {
    ForEachEnabledBit(channel_state->enabled_compute_texture_buffers, [&](u32 index) {
        const TextureBufferBinding& binding = channel_state->compute_texture_buffers[index];
        Buffer& buffer = slot_buffers[binding.buffer_id];
        const u32 size = binding.size;
        SynchronizeBuffer(buffer, binding.device_addr, size);

        const bool is_written =
            ((channel_state->written_compute_texture_buffers >> index) & 1) != 0;
        if (is_written) {
            MarkWrittenBuffer(binding.buffer_id, binding.device_addr, size);
        }

        const u32 offset = buffer.Offset(binding.device_addr);
        const PixelFormat format = binding.format;
        buffer.MarkUsage(offset, size);
        if constexpr (SEPARATE_IMAGE_BUFFERS_BINDINGS) {
            if (((channel_state->image_compute_texture_buffers >> index) & 1) != 0) {
                runtime.BindImageBuffer(buffer, offset, size, format);
            } else {
                runtime.BindTextureBuffer(buffer, offset, size, format);
            }
        } else {
            runtime.BindTextureBuffer(buffer, offset, size, format);
        }
    });
}

template <class P>
void BufferCache<P>::DoUpdateGraphicsBuffers(bool is_indexed, bool skip_storage_update) {
    if (!skip_storage_update) {
        graphics_segments.clear();
    }
    BufferOperations([&]() {
        if (is_indexed) {
            UpdateIndexBuffer();
        }
        UpdateVertexBuffers();
        UpdateTransformFeedbackBuffers();
        const auto& ubo_en = channel_state->enabled_uniform_buffer_masks;
        const auto& ubo_un = channel_state->unresolved_uniform_buffers;
        const u32 any_ubo_unresolved = (ubo_en[0] & ubo_un[0]) | (ubo_en[1] & ubo_un[1]) |
                                       (ubo_en[2] & ubo_un[2]) | (ubo_en[3] & ubo_un[3]) |
                                       (ubo_en[4] & ubo_un[4]);
        if (any_ubo_unresolved != 0) {
            for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
                if ((ubo_en[stage] & ubo_un[stage]) != 0) {
                    UpdateUniformBuffers(stage);
                }
            }
        }
        if (!skip_storage_update) {
            for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
                if (channel_state->enabled_storage_buffers[stage] != 0) {
                    UpdateStorageBuffers(stage);
                }
            }
        }
        if (HasAnyGraphicsTextureBuffers()) [[unlikely]] {
            for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
                UpdateTextureBuffers(stage);
            }
        }
        if (current_draw_indirect) {
            UpdateDrawIndirect();
        }
        if (!skip_storage_update) {
            RefreshMultiRangeSegments(graphics_segments);
        }
    });
}

template <class P>
void BufferCache<P>::DoUpdateComputeBuffers() {
    compute_segments.clear();
    BufferOperations([&]() {
        UpdateComputeUniformBuffers();
        UpdateComputeStorageBuffers();
        UpdateComputeTextureBuffers();
        RefreshMultiRangeSegments(compute_segments);
    });
}

template <class P>
void BufferCache<P>::UpdateIndexBuffer() {
    // We have to check for the dirty flags and index count
    // The index count is currently changed without updating the dirty flags
    const auto& draw_state = maxwell3d->draw_manager.draw_state;
    const auto& index_buffer_ref = draw_state.index_buffer;
    auto& flags = maxwell3d->dirty.flags;
    if (!flags[Dirty::IndexBuffer]) {
        return;
    }
    flags[Dirty::IndexBuffer] = false;
    if (!draw_state.inline_index_draw_indexes.empty()) [[unlikely]] {
        auto inline_index_size = static_cast<u32>(draw_state.inline_index_draw_indexes.size());
        u32 buffer_size = Common::AlignUp(inline_index_size, CACHING_PAGESIZE);
        if (inline_buffer_id == NULL_BUFFER_ID) [[unlikely]] {
            inline_buffer_id = CreateBuffer(0, buffer_size, false);
        }
        if (slot_buffers[inline_buffer_id].SizeBytes() < buffer_size) [[unlikely]] {
            DeleteBuffer(inline_buffer_id);
            inline_buffer_id = CreateBuffer(0, buffer_size, false);
        }
        channel_state->index_buffer = Binding{
            .device_addr = 0,
            .size = inline_index_size,
            .buffer_id = inline_buffer_id,
        };
        return;
    }

    const GPUVAddr gpu_addr_begin = index_buffer_ref.StartAddress();
    const GPUVAddr gpu_addr_end = index_buffer_ref.EndAddress();
    const u32 address_size = static_cast<u32>(gpu_addr_end - gpu_addr_begin);
    const u32 draw_size = (index_buffer_ref.count + index_buffer_ref.first) * u32(index_buffer_ref.FormatSizeInBytes());
    const u32 size = (std::min)(address_size, draw_size);
    if (size == 0) {
        channel_state->index_buffer = NULL_BINDING;
        return;
    }
    const u64 map_serial = gpu_memory->MapSerial();
    const GPUVAddr gpu_page = gpu_addr_begin & ~GPUVAddr{0xfff};
    auto& memo = channel_state->gpu_page_tlb[static_cast<size_t>(
        ((gpu_page >> 12) * 0x9E3779B97F4A7C15ULL) >> 55)];
    DAddr device_addr_val{};
    if (memo.memory == gpu_memory && memo.map_serial == map_serial && memo.gpu_page == gpu_page &&
        memo.device_page != 0) [[likely]] {
        device_addr_val = memo.device_page + (gpu_addr_begin & 0xfffULL);
    } else {
        const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr_begin);
        if (!device_addr) {
            channel_state->index_buffer = NULL_BINDING;
            return;
        }
        device_addr_val = *device_addr;
        memo = {gpu_memory, map_serial, gpu_page, device_addr_val & ~DAddr{0xfff}};
    }
    auto& current_index = channel_state->index_buffer;
    if (current_index.buffer_id && current_index.buffer_id != NULL_BUFFER_ID) {
        if (current_index.device_addr == device_addr_val && current_index.size == size) {
            return;
        }
        if (!(Settings::values.gpu_fence_behavior.GetValue() == Settings::GpuFenceBehavior::Accurate) &&
            slot_buffers[current_index.buffer_id].IsInBounds(device_addr_val, size)) [[likely]] {
            current_index.device_addr = device_addr_val;
            current_index.size = size;
            return;
        }
    }
    current_index = Binding{
        .device_addr = device_addr_val,
        .size = size,
        .buffer_id = FindBuffer(device_addr_val, size, false),
    };
}

template <class P>
void BufferCache<P>::UpdateVertexBuffers() {
    auto& flags = maxwell3d->dirty.flags;
    if (!flags[Dirty::VertexBuffers]) {
        return;
    }
    flags[Dirty::VertexBuffers] = false;

    static_assert(Dirty::VertexBuffer0 < 64 && Dirty::VertexBuffer0 + NUM_VERTEX_BUFFERS <= 128);
    u64 w0{}, w1{};
    std::memcpy(&w0, &flags, sizeof(u64));
    std::memcpy(&w1, reinterpret_cast<const char*>(&flags) + sizeof(u64), sizeof(u64));
    constexpr u32 shift = Dirty::VertexBuffer0;
    u32 dirty_mask = static_cast<u32>(w0 >> shift);
    if constexpr (shift + NUM_VERTEX_BUFFERS > 64) {
        dirty_mask |= static_cast<u32>(w1 << (64 - shift));
    }
    if constexpr (NUM_VERTEX_BUFFERS < 32) {
        dirty_mask &= static_cast<u32>((u64{1} << NUM_VERTEX_BUFFERS) - 1);
    }
    while (dirty_mask != 0) {
        const u32 index = static_cast<u32>(std::countr_zero(dirty_mask));
        dirty_mask &= dirty_mask - 1;
        UpdateVertexBuffer(index);
    }
}

template <class P>
void BufferCache<P>::UpdateVertexBuffer(u32 index) {
    if (!maxwell3d->dirty.flags[Dirty::VertexBuffer0 + index]) {
        return;
    }
    const auto& array = maxwell3d->regs.vertex_streams[index];
    if (array.enable == 0) {
        // Nothing binds a disabled stream (BindHostVertexBuffers takes the enabled ones), so its
        // flag stayed set and every later change of another stream resolved it again: Donkey
        // Kong Bananza enables 10 of 32 and resolved ~13 streams a draw.
        maxwell3d->dirty.flags[Dirty::VertexBuffer0 + index] = false;
        channel_state->vertex_buffers[index] = NULL_BINDING;
        UpdateVertexBufferSlot(index, NULL_BINDING);
        return;
    }
    const auto& limit = maxwell3d->regs.vertex_stream_limits[index];
    const GPUVAddr gpu_addr_begin = array.Address();
    const bool native = maxwell3d->GetNativeMacroEngine().native_turing;
    const u64 native_size = native ? maxwell3d->regs.NativeVertexStreamSize(index) : 0;
    if (native && array.enable != 0 && native_size > (std::numeric_limits<u32>::max)()) {
        throw std::runtime_error("Native vertex stream exceeds supported 32-bit buffer size");
    }
    const GPUVAddr gpu_addr_end = native ? gpu_addr_begin + native_size : limit.Address() + 1;
    const u32 address_size = static_cast<u32>(gpu_addr_end - gpu_addr_begin);
    u32 size = address_size; // TODO: Analyze stride and number of vertices
    if (array.enable == 0 || size == 0) {
        channel_state->vertex_buffers[index] = NULL_BINDING;
        UpdateVertexBufferSlot(index, NULL_BINDING);
        return;
    }
    const u64 map_serial = gpu_memory->MapSerial();
    const GPUVAddr gpu_page = gpu_addr_begin & ~GPUVAddr{0xfff};
    auto& memo = channel_state->gpu_page_tlb[static_cast<size_t>(
        ((gpu_page >> 12) * 0x9E3779B97F4A7C15ULL) >> 55)];
    DAddr device_addr_val{};
    if (memo.memory == gpu_memory && memo.map_serial == map_serial && memo.gpu_page == gpu_page &&
        memo.device_page != 0) [[likely]] {
        device_addr_val = memo.device_page + (gpu_addr_begin & 0xfffULL);
    } else {
        const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr_begin);
        if (!device_addr) {
            channel_state->vertex_buffers[index] = NULL_BINDING;
            UpdateVertexBufferSlot(index, NULL_BINDING);
            return;
        }
        device_addr_val = *device_addr;
        memo = {gpu_memory, map_serial, gpu_page, device_addr_val & ~DAddr{0xfff}};
    }
    if (!gpu_memory->IsWithinGPUAddressRange(gpu_addr_end) || size >= 64_MiB) {
        size = static_cast<u32>(gpu_memory->MaxContinuousRange(gpu_addr_begin, size));
    }
    auto& current_vb = channel_state->vertex_buffers[index];
    if (current_vb.buffer_id && current_vb.buffer_id != NULL_BUFFER_ID) {
        if (current_vb.device_addr == device_addr_val && current_vb.size == size) [[likely]] {
            UpdateVertexBufferSlot(index, current_vb);
            return;
        }
        if (!(Settings::values.gpu_fence_behavior.GetValue() == Settings::GpuFenceBehavior::Accurate) &&
            slot_buffers[current_vb.buffer_id].IsInBounds(device_addr_val, size)) [[likely]] {
            current_vb.device_addr = device_addr_val;
            current_vb.size = size;
            UpdateVertexBufferSlot(index, current_vb);
            return;
        }
    }
    const BufferId buffer_id = FindBuffer(device_addr_val, size, false);
    const Binding binding{
        .device_addr = device_addr_val,
        .size = size,
        .buffer_id = buffer_id,
    };
    current_vb = binding;
    UpdateVertexBufferSlot(index, binding);
}

template <class P>
void BufferCache<P>::UpdateDrawIndirect() {
    const auto update = [this](GPUVAddr gpu_addr, size_t size, Binding& binding) {
        const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
        if (!device_addr) {
            binding = NULL_BINDING;
            return;
        }
        binding = Binding{
            .device_addr = *device_addr,
            .size = static_cast<u32>(size),
            .buffer_id = FindBuffer(*device_addr, static_cast<u32>(size), false),
        };
    };
    if (current_draw_indirect->include_count) {
        update(current_draw_indirect->count_start_address, sizeof(u32),
               channel_state->count_buffer_binding);
    }
    update(current_draw_indirect->indirect_start_address, current_draw_indirect->buffer_size,
           channel_state->indirect_buffer_binding);
}

template <class P>
void BufferCache<P>::UpdateUniformBuffers(size_t stage) {
    const u32 unresolved =
        channel_state->enabled_uniform_buffer_masks[stage] &
        channel_state->unresolved_uniform_buffers[stage];
    if (unresolved == 0) [[likely]] {
        return;
    }
    ForEachEnabledBit(unresolved, [&](u32 index) {
        Binding& binding = channel_state->uniform_buffers[stage][index];
        channel_state->unresolved_uniform_buffers[stage] &= ~(1U << index);
        if (binding.buffer_id) {
            // Already updated
            return;
        }
        // Mark as dirty
        if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
            channel_state->dirty_uniform_buffers[stage] |= 1U << index;
        }
        // Resolve buffer
        binding.buffer_id = FindBuffer(binding.device_addr, binding.size, false);
    });
}

template <class P>
void BufferCache<P>::UpdateStorageBuffers(size_t stage) {
    if (channel_state->enabled_storage_buffers[stage] == 0) {
        return;
    }
    const bool should_sync = (Settings::values.gpu_fence_behavior.GetValue() == Settings::GpuFenceBehavior::Accurate);
    ForEachEnabledBit(channel_state->enabled_storage_buffers[stage], [&](u32 index) {
        // Resolve buffer
        Binding& binding = channel_state->storage_buffers[stage][index];
        if (!binding.buffer_id || should_sync) {
            binding.buffer_id = FindBuffer(binding.device_addr, binding.size, false);
        }
        const bool is_written = ((channel_state->written_storage_buffers[stage] >> index) & 1) != 0;
        ResolveMultiRangeStorage(binding, is_written, graphics_segments);
    });
}

template <class P>
void BufferCache<P>::UpdateTextureBuffers(size_t stage) {
    if (channel_state->enabled_texture_buffers[stage] == 0) [[likely]] {
        return;
    }
    ForEachEnabledBit(channel_state->enabled_texture_buffers[stage], [&](u32 index) {
        Binding& binding = channel_state->texture_buffers[stage][index];
        binding.buffer_id = FindBuffer(binding.device_addr, binding.size, false);
    });
}

template <class P>
void BufferCache<P>::UpdateTransformFeedbackBuffers() {
    if (maxwell3d->regs.transform_feedback_enabled == 0) {
        return;
    }
    for (u32 index = 0; index < NUM_TRANSFORM_FEEDBACK_BUFFERS; ++index) {
        UpdateTransformFeedbackBuffer(index);
    }
}

template <class P>
void BufferCache<P>::UpdateTransformFeedbackBuffer(u32 index) {
    const auto& binding = maxwell3d->regs.transform_feedback.buffers[index];
    const GPUVAddr gpu_addr = binding.Address() + binding.start_offset;
    const u32 size = binding.size;
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    if (binding.enable == 0 || size == 0 || !device_addr) {
        channel_state->transform_feedback_buffers[index] = NULL_BINDING;
        return;
    }
    const BufferId buffer_id = FindBuffer(*device_addr, size, false);
    channel_state->transform_feedback_buffers[index] = Binding{
        .device_addr = *device_addr,
        .size = size,
        .buffer_id = buffer_id,
    };
}

template <class P>
void BufferCache<P>::UpdateComputeUniformBuffers() {
    const auto& launch_desc = kepler_compute->launch_description;
    const bool should_sync = (Settings::values.gpu_fence_behavior.GetValue() == Settings::GpuFenceBehavior::Accurate);
    ForEachEnabledBit(channel_state->enabled_compute_uniform_buffer_mask, [&](u32 index) {
        Binding& binding = channel_state->compute_uniform_buffers[index];
        DAddr device_addr{};
        u32 size{};
        if (((launch_desc.const_buffer_enable_mask >> index) & 1) != 0) {
            const auto& cbuf = launch_desc.const_buffer_config[index];
            const std::optional<DAddr> addr = gpu_memory->GpuToCpuAddress(cbuf.Address());
            if (addr) {
                device_addr = *addr;
                size = cbuf.size;
            }
        }
        if (binding.buffer_id && !should_sync && binding.device_addr == device_addr &&
            binding.size == size) {
            return;
        }
        binding = NULL_BINDING;
        binding.device_addr = device_addr;
        binding.size = size;
        binding.buffer_id = FindBuffer(binding.device_addr, binding.size, false);
    });
}

template <class P>
void BufferCache<P>::UpdateComputeStorageBuffers() {
    const bool should_sync = (Settings::values.gpu_fence_behavior.GetValue() == Settings::GpuFenceBehavior::Accurate);
    ForEachEnabledBit(channel_state->enabled_compute_storage_buffers, [&](u32 index) {
        // Resolve buffer
        Binding& binding = channel_state->compute_storage_buffers[index];
        if (!binding.buffer_id || should_sync) {
            binding.buffer_id = FindBuffer(binding.device_addr, binding.size, false);
        }
        const bool is_written =
            ((channel_state->written_compute_storage_buffers >> index) & 1) != 0;
        ResolveMultiRangeStorage(binding, is_written, compute_segments);
    });
}

template <class P>
void BufferCache<P>::UpdateComputeTextureBuffers() {
    ForEachEnabledBit(channel_state->enabled_compute_texture_buffers, [&](u32 index) {
        Binding& binding = channel_state->compute_texture_buffers[index];
        binding.buffer_id = FindBuffer(binding.device_addr, binding.size, false);
    });
}

template <class P>
void BufferCache<P>::MarkWrittenBuffer(BufferId buffer_id, DAddr device_addr, u32 size, bool needs_sync) {
    if (needs_sync) {
        Buffer& buffer = slot_buffers[buffer_id];
        buffer.setWriteTick(runtime.CurrentTick());
    }
    Nx2WidenOverOwed(slot_buffers[buffer_id], device_addr, size);
    Nx2ForgetOwed(device_addr, size);
    // The downloads already taken over this range hold older bytes: when their fences pop
    // they must not write them over this write's result in guest memory, nor drop the range
    // from gpu_modified_ranges (the next fence downloads it instead).
    for (auto& ranges : pending_download_ranges) {
        ranges.Subtract(device_addr, size);
    }
    OutdateReadDownloads(device_addr, size);
    NoteReadBackWrite(device_addr, size);
    memory_tracker.MarkRegionAsGpuModified(device_addr, size);
    // IsRegionGpuModified tracks at device-page granularity: invalidate any kept uniforms on the
    // affected pages so UniformKeep stays consistent with the stream-vs-cached path choice.
    const DAddr gpu_page_begin = Common::AlignDown(device_addr, DEVICE_PAGESIZE);
    const DAddr gpu_page_end = Common::AlignUp(device_addr + size, DEVICE_PAGESIZE);
    NoteUniformWrite(gpu_page_begin, gpu_page_end - gpu_page_begin);
    MarkVertexBuffersStale(device_addr, size);
    gpu_modified_ranges.Add(device_addr, size);
    const bool ampere = Tegra::g_nx2_ampere.load(std::memory_order_relaxed);
    if (ampere) {
        // Before QueueFenceDownload arms read traps: guest reads skip the buffer cache's lock on
        // pages without the mark (RasterizerVulkan::GetFlushArea), and the arm is what ends a
        // core's read area.
        Tegra::Nx2MarkGpuWritten(device_addr, size);
    }
    QueueFenceDownload(device_addr, size);
    if (ampere) {
        Nx2NoteListWrite(buffer_id, device_addr, size);
    }
}

template <class P>
void BufferCache<P>::Nx2NoteListWrite(BufferId buffer_id, DAddr device_addr, u64 size) {
    if (size == 0 || !Tegra::g_nx2_has_command_list_pages.load(std::memory_order_relaxed)) {
        return;
    }
    constexpr u64 page_bits = Tegra::Nx2WrittenPageBits;
    const u64 last = (std::min<u64>)((device_addr + size - 1) >> page_bits,
                                     Tegra::g_nx2_command_list_pages.size() * 64 - 1);
    for (u64 page = device_addr >> page_bits; page <= last;) {
        // Storage buffers can be large: skip 64 pages at a time where none is a list page.
        const u64 word =
            Tegra::g_nx2_command_list_pages[page / 64].load(std::memory_order_relaxed) >>
            (page % 64);
        if (word == 0) {
            page = (page / 64 + 1) * 64;
            continue;
        }
        if (word & 1) {
            const DAddr page_addr = page << page_bits;
            {
                std::scoped_lock lock{nx2_list_mutex};
                Nx2ListPage& entry = nx2_list_pages[page_addr];
                ++entry.writes;
                if (!nx2_collect_list_copies && !entry.draw_written) {
                    entry.draw_written = true;
                    LOG_INFO(HW_GPU, "Command list page {:#x} is written by draws too: its "
                                     "lists wait for the work before the last host sync",
                             page_addr);
                }
            }
            if (nx2_collect_list_copies) {
                nx2_list_copy_requests.emplace_back(buffer_id, page_addr);
            }
            if (Tegra::Nx2CmdPageDiag::g_enabled) {
                Tegra::Nx2CmdPageDiag::NoteWrite(page_addr, device_addr, size,
                                                 !nx2_collect_list_copies);
            }
        }
        ++page;
    }
}

template <class P>
bool BufferCache<P>::Nx2CopyListPages(u64 tick, bool batch_compute) {
    if (nx2_list_copy_requests.empty()) {
        return false;
    }
    std::ranges::sort(nx2_list_copy_requests, {}, &std::pair<BufferId, DAddr>::second);
    constexpr DAddr page_size = DAddr{1} << Tegra::Nx2WrittenPageBits;
    using ListCopy = Nx2ListPageCopy<decltype(std::declval<Nx2Staging>().buffer)>;
    constexpr bool has_batch = requires { runtime.CanBatchListPageCopies(); };
    bool batch = false;
    std::vector<ListCopy> copies;
    if constexpr (has_batch) {
        batch = batch_compute && runtime.CanBatchListPageCopies();
        if (batch) {
            copies.reserve(nx2_list_copy_requests.size());
        }
    }
    bool recorded = false;
    for (size_t i = 0; i < nx2_list_copy_requests.size(); ++i) {
        const auto [buffer_id, page] = nx2_list_copy_requests[i];
        if (i + 1 < nx2_list_copy_requests.size() &&
            nx2_list_copy_requests[i + 1].second == page) {
            continue;
        }
        Buffer& buffer = slot_buffers[buffer_id];
        const DAddr begin = (std::max<DAddr>)(page, buffer.CpuAddr());
        const DAddr end =
            (std::min<DAddr>)(page + page_size, buffer.CpuAddr() + buffer.SizeBytes());
        if (begin >= end) {
            continue;
        }
        // A copy recorded earlier in the open tick is read only once the tick is done, after
        // this one: copy into its buffer again.
        std::optional<Nx2Staging> open_copy;
        Nx2ListPage* page_state = nullptr;
        bool replaces = false;
        {
            std::scoped_lock lock{nx2_list_mutex};
            const auto it = nx2_list_pages.find(page);
            if (it != nx2_list_pages.end()) {
                page_state = &it->second;
                if (page_state->copy && page_state->copy_tick == runtime.CurrentTick()) {
                    open_copy = page_state->copy;
                    replaces = begin - page <= page_state->copy_begin &&
                               end - page >= page_state->copy_end;
                }
            }
        }
        Nx2Profile::Add(Nx2Profile::Counter::ListCopies, 1);
        Nx2Profile::Add(Nx2Profile::Counter::ListCopiesReused, open_copy ? 1 : 0);
        const Nx2Staging staging =
            open_copy ? *open_copy : runtime.DownloadStagingBuffer(page_size, true);
        const BufferCopy copy{
            .src_offset = buffer.Offset(begin),
            .dst_offset = staging.offset + (begin - page),
            .size = end - begin,
        };
        buffer.MarkUsage(copy.src_offset, copy.size);
        // One barrier pair for the batch: its pages and their staging copies don't overlap.
        if (!recorded) {
            runtime.PreCopyBarrier();
        }
        if constexpr (has_batch) {
            if (batch) {
                if (const auto src = buffer.Handle(); src && staging.buffer) {
                    copies.push_back({src, staging.buffer, copy,
                                      page_state ? &page_state->record : nullptr,
                                      replaces});
                }
            }
        }
        if (!batch) {
            runtime.CopyBuffer(staging.buffer, buffer, std::span{&copy, 1}, false);
        }
        recorded = true;
        std::scoped_lock lock{nx2_list_mutex};
        Nx2ListPage& entry = page_state ? *page_state : nx2_list_pages[page];
        if (entry.copy && !open_copy) {
            nx2_retired_list_copies.emplace_back(entry.copy_tick, std::move(*entry.copy));
        }
        entry.copy = staging;
        entry.copy_writes = entry.writes;
        entry.copy_tick = tick;
        entry.copy_begin = static_cast<u32>(begin - page);
        entry.copy_end = static_cast<u32>(end - page);
        if constexpr (has_batch) {
            if (!batch) {
                entry.record = {};
            }
        }
    }
    if (recorded) {
        if constexpr (has_batch) {
            if (batch) {
                runtime.CopyListPageBatch(std::move(copies));
            }
        }
        runtime.PostCopyBarrier();
    }
    nx2_list_copy_requests.clear();
    std::erase_if(nx2_retired_list_copies, [this](auto& retired) {
        if (!runtime.IsFree(retired.first)) {
            return false;
        }
        runtime.FreeDeferredStagingBuffer(retired.second);
        return true;
    });
    return recorded;
}

template <class P>
template <typename Handle>
boost::container::small_vector<Nx2UnlentListCopy<Handle>, 4>
BufferCache<P>::Nx2TakeUnlentListCopies() {
    boost::container::small_vector<Nx2UnlentListCopy<Handle>, 4> out;
    if (nx2_list_copy_requests.empty()) {
        nx2_collect_list_copies = false;
        return out;
    }
    std::ranges::sort(nx2_list_copy_requests, {}, &std::pair<BufferId, DAddr>::second);
    constexpr DAddr page_size = DAddr{1} << Tegra::Nx2WrittenPageBits;
    for (size_t i = 0; i < nx2_list_copy_requests.size(); ++i) {
        const auto [buffer_id, page] = nx2_list_copy_requests[i];
        if (i + 1 < nx2_list_copy_requests.size() &&
            nx2_list_copy_requests[i + 1].second == page) {
            continue;
        }
        Buffer& buffer = slot_buffers[buffer_id];
        const DAddr begin = (std::max<DAddr>)(page, buffer.CpuAddr());
        const DAddr end =
            (std::min<DAddr>)(page + page_size, buffer.CpuAddr() + buffer.SizeBytes());
        if (begin >= end) {
            continue;
        }
        const Handle src = buffer.Handle();
        if (!src) {
            continue;
        }
        const u64 src_offset = buffer.Offset(begin);
        const u32 size = static_cast<u32>(end - begin);
        buffer.MarkUsage(src_offset, size);
        u64 writes = 0;
        {
            std::scoped_lock lock{nx2_list_mutex};
            const auto it = nx2_list_pages.find(page);
            if (it != nx2_list_pages.end()) {
                writes = it->second.writes;
            }
        }
        out.push_back(Nx2UnlentListCopy<Handle>{
            .src = src,
            .page = page,
            .src_offset = src_offset,
            .page_offset = static_cast<u32>(begin - page),
            .size = size,
            .writes = writes,
        });
    }
    nx2_list_copy_requests.clear();
    nx2_collect_list_copies = false;
    return out;
}

template <class P>
template <typename Handle>
bool BufferCache<P>::Nx2PlayUnlentListCopies(std::span<const Nx2UnlentListCopy<Handle>> requests,
                                             u64 tick) {
    if (requests.empty()) {
        return false;
    }
    constexpr DAddr page_size = DAddr{1} << Tegra::Nx2WrittenPageBits;
    boost::container::small_vector<Nx2ListPageCopy<Handle>, 4> batch;
    batch.reserve(requests.size());
    for (const auto& req : requests) {
        std::optional<Nx2Staging> open_copy;
        Nx2ListPage* page_state = nullptr;
        {
            std::scoped_lock lock{nx2_list_mutex};
            const auto it = nx2_list_pages.find(req.page);
            if (it != nx2_list_pages.end()) {
                page_state = &it->second;
                if (page_state->copy && page_state->copy_tick == runtime.CurrentTick()) {
                    open_copy = page_state->copy;
                }
            }
        }
        Nx2Profile::Add(Nx2Profile::Counter::ListCopies, 1);
        Nx2Profile::Add(Nx2Profile::Counter::ListCopiesReused, open_copy ? 1 : 0);
        const Nx2Staging staging =
            open_copy ? *open_copy : runtime.DownloadStagingBuffer(page_size, true);
        const BufferCopy region{
            .src_offset = req.src_offset,
            .dst_offset = staging.offset + req.page_offset,
            .size = req.size,
        };
        if (staging.buffer) {
            batch.push_back(Nx2ListPageCopy<Handle>{
                .src = req.src,
                .dst = staging.buffer,
                .region = region,
                .stamp = nullptr,
                .replaces = false,
            });
        }
        std::scoped_lock lock{nx2_list_mutex};
        Nx2ListPage& entry = page_state ? *page_state : nx2_list_pages[req.page];
        if (entry.copy && !open_copy) {
            nx2_retired_list_copies.emplace_back(entry.copy_tick, std::move(*entry.copy));
        }
        entry.copy = staging;
        entry.copy_writes = req.writes;
        entry.copy_tick = tick;
        entry.copy_begin = req.page_offset;
        entry.copy_end = req.page_offset + req.size;
        entry.record = {};
    }
    bool recorded = false;
    if (!batch.empty()) {
        if constexpr (requires { runtime.RecordListPageCopiesDirect(batch); }) {
            runtime.RecordListPageCopiesDirect(batch);
            recorded = true;
        }
    }
    std::erase_if(nx2_retired_list_copies, [this](auto& retired) {
        if (!runtime.IsFree(retired.first)) {
            return false;
        }
        runtime.FreeDeferredStagingBuffer(retired.second);
        return true;
    });
    return recorded;
}

template <class P>
auto BufferCache<P>::Nx2ReadListCopy(DAddr device_addr, std::span<u8> out, bool past_sync,
                                     u64* pending_tick) -> Nx2ListRead {
    constexpr DAddr page_size = DAddr{1} << Tegra::Nx2WrittenPageBits;
    const DAddr page = device_addr & ~(page_size - 1);
    const u64 offset = device_addr - page;
    if (offset + out.size() > page_size) {
        return Nx2ListRead::Unknown;
    }
    const auto current = [&](const Nx2ListPage& entry) {
        return entry.copy && entry.copy_writes == entry.writes &&
               offset >= entry.copy_begin && offset + out.size() <= entry.copy_end;
    };
    u64 tick{};
    u64 writes{};
    {
        std::scoped_lock lock{nx2_list_mutex};
        const auto it = nx2_list_pages.find(page);
        if (it == nx2_list_pages.end()) {
            return Nx2ListRead::Unknown;
        }
        const Nx2ListPage& entry = it->second;
        if (entry.draw_written) {
            // EDEN_NX2_CMDPAGE_DRAIN=1: drain and flush for every list on such pages.
            static const bool always_drain = std::getenv("EDEN_NX2_CMDPAGE_DRAIN") != nullptr;
            if (always_drain) {
                return Nx2ListRead::Unknown;
            }
            if (!past_sync) {
                return Nx2ListRead::NeedsSync;
            }
            // Past the sync the back noted every write the list can see: a copy made after
            // the last of them holds the page, without a flush and Scheduler::Finish.
        }
        // Pages the CPU writes the lists of (GPU-written once, long before) stay synced.
        if (entry.synced_writes == entry.writes) {
            return Nx2ListRead::Synced;
        }
        if (!current(entry)) {
            return Nx2ListRead::Unknown;
        }
        // The lists after the first of a batch find the copy done: read it at once.
        if (runtime.IsFree(entry.copy_tick)) {
            std::memcpy(out.data(), entry.copy->mapped_span.data() + offset, out.size());
            return Nx2ListRead::Copied;
        }
        tick = entry.copy_tick;
        writes = entry.copy_writes;
        if (pending_tick != nullptr) {
            *pending_tick = tick;
            return Nx2ListRead::Pending;
        }
    }
    // Submitted with the work that wrote the page (Nx2CopyListPages's caller flushes).
    runtime.WaitSubmittedTick(tick);
    std::scoped_lock lock{nx2_list_mutex};
    const auto it = nx2_list_pages.find(page);
    if (it == nx2_list_pages.end() || !current(it->second) || it->second.copy_tick != tick ||
        it->second.copy_writes != writes) {
        return Nx2ListRead::Unknown;
    }
    std::memcpy(out.data(), it->second.copy->mapped_span.data() + offset, out.size());
    return Nx2ListRead::Copied;
}

template <class P>
void BufferCache<P>::Nx2NoteListSynced(DAddr page) {
    std::scoped_lock lock{nx2_list_mutex};
    Nx2ListPage& entry = nx2_list_pages[page];
    entry.synced_writes = entry.writes;
}

template <class P>
void BufferCache<P>::Nx2FlushListPages(std::span<const DAddr> pages) {
    constexpr u64 page_size = u64{1} << Tegra::Nx2WrittenPageBits;
    boost::container::small_vector<std::pair<DAddr, u64>, 16> ranges;
    for (const DAddr page : pages) {
        ranges.emplace_back(page, page_size);
    }
    boost::container::small_vector<std::pair<DAddr, u64>, 16> drawn;
    {
        std::scoped_lock lock{nx2_list_mutex};
        for (const auto& [page, entry] : nx2_list_pages) {
            if (entry.draw_written && entry.synced_writes != entry.writes) {
                ranges.emplace_back(page, page_size);
                drawn.emplace_back(page, entry.writes);
            }
        }
    }
    DownloadRangesMemory(ranges);
    {
        std::scoped_lock lock{nx2_list_mutex};
        for (const auto& [page, writes] : drawn) {
            const auto it = nx2_list_pages.find(page);
            if (it != nx2_list_pages.end() && it->second.writes == writes) {
                it->second.synced_writes = writes;
            }
        }
    }
}

template <class P>
void BufferCache<P>::Nx2NoteListHostWrite(DAddr device_addr, u64 size) {
    if (size == 0 || !Tegra::g_nx2_has_command_list_pages.load(std::memory_order_relaxed)) {
        return;
    }
    constexpr u64 page_bits = Tegra::Nx2WrittenPageBits;
    const u64 last = (std::min<u64>)((device_addr + size - 1) >> page_bits,
                                     Tegra::g_nx2_command_list_pages.size() * 64 - 1);
    for (u64 page = device_addr >> page_bits; page <= last; ++page) {
        if (!((Tegra::g_nx2_command_list_pages[page / 64].load(std::memory_order_relaxed) >>
               (page % 64)) &
              1)) {
            continue;
        }
        std::scoped_lock lock{nx2_list_mutex};
        const auto it = nx2_list_pages.find(page << page_bits);
        if (it == nx2_list_pages.end()) {
            continue;
        }
        Nx2ListPage& entry = it->second;
        const bool synced = entry.synced_writes == entry.writes;
        ++entry.writes;
        if (synced) {
            entry.synced_writes = entry.writes;
        }
    }
}

template <class P>
BufferId BufferCache<P>::FindBuffer(DAddr device_addr, u32 size, bool sparse_compatible,
                                    std::source_location caller) {
    const u64 page = device_addr >> CACHING_PAGEBITS;
    if (device_addr == 0 || page >= page_table.size()) {
        return NULL_BUFFER_ID;
    }
    // A recent result for the page, found without touching the buffer (draws look up ~20 ranges
    // each). Only a deletion takes a buffer off the page table: a bigger one joining it deletes it.
    const bool should_sync = (Settings::values.gpu_fence_behavior.GetValue() == Settings::GpuFenceBehavior::Accurate);
    const size_t fm_idx = static_cast<size_t>((page * 0x9E3779B97F4A7C15ULL) >> 55);
    FindMemo& memo = find_memos[fm_idx];
    const bool memo_hit = !should_sync && memo.page == page &&
                          memo.deletions == buffer_deletions && device_addr >= memo.begin &&
                          device_addr + size <= memo.end &&
                          (memo.sparse_compatible || !sparse_compatible);
    if (memo_hit && !Nx2Perf::Verify()) {
        return memo.buffer_id;
    }
    const BufferId buffer_id = page_table[page];
    if (buffer_id) {
        Buffer& buffer = slot_buffers[buffer_id];
        if (buffer.IsInBounds(device_addr, size)) {
            if (should_sync) {
                SynchronizeBufferWrites(buffer);
            }
            bool sparse = true;
            if constexpr (requires { buffer.IsSparseCompatible(); }) {
                sparse = buffer.IsSparseCompatible();
            }
            if (!sparse_compatible || sparse) {
                if (memo_hit && memo.buffer_id != buffer_id) {
                    LOG_ERROR(HW_GPU, "Nx2Perf find buffer: {:#x}+{:#x} remembered in {}, found in {}",
                              device_addr, size, memo.buffer_id.index, buffer_id.index);
                }
                memo = {page, buffer_deletions, buffer.CpuAddr(),
                        buffer.CpuAddr() + buffer.SizeBytes(), buffer_id, sparse};
                return buffer_id;
            }
        }
    }
    if (memo_hit) {
        LOG_ERROR(HW_GPU, "Nx2Perf find buffer: {:#x}+{:#x} remembered in {}, not in the page table",
                  device_addr, size, memo.buffer_id.index);
    }
    return CreateBuffer(device_addr, size, sparse_compatible, caller);
}

template <class P>
void BufferCache<P>::SynchronizeBufferWrites(Buffer& buffer) {
    const u64 buffer_tick = buffer.getWriteTick();
    if (!runtime.IsFree(buffer_tick)) {
        runtime.Wait(buffer_tick);
    }
}

template <class P>
typename BufferCache<P>::OverlapResult BufferCache<P>::ResolveOverlaps(DAddr device_addr,
                                                                       u32 wanted_size) {
    static constexpr int STREAM_LEAP_THRESHOLD = 16;
    boost::container::small_vector<BufferId, 16> overlap_ids;
    boost::container::small_vector<BufferId, 2> cut_ids;
    DAddr begin = device_addr;
    DAddr end = device_addr + wanted_size;
    const DAddr wanted_begin = begin;
    const DAddr wanted_end = end;
    // A buffer this large that shares no more than a page with the wanted range is not joined.
    // Yoshi and the Mysterious Book reads 4 MiB texel buffers from blocks laid end to end in its
    // heap, a few new ones a second at rising addresses: each shared a page with the buffer
    // before it, so one buffer took them all over and was copied whole for every block, past
    // 2 GiB (and past what a u32 size holds). Such a buffer is deleted instead, after what the
    // GPU wrote of it is downloaded, as when the collector evicts one; what the game still reads
    // of it is uploaded again from its memory.
    // A buffer made this frame is always joined. The callers resolve their ranges again after a
    // buffer is deleted, and two large ranges of one draw or copy that share a page would
    // otherwise delete each other's buffer in turn without end. This way a frame cuts only buffers
    // older than itself, and once those are gone it joins as before.
    static constexpr u64 CHAIN_LIMIT = 128_MiB;
    int stream_score = 0;
    bool has_stream_leap = false;
    auto expand_begin = [&](DAddr add_value) {
        static constexpr DAddr min_page = CACHING_PAGESIZE + Core::DEVICE_PAGESIZE;
        if (add_value > begin - min_page) {
            begin = min_page;
            device_addr = Core::DEVICE_PAGESIZE;
            return;
        }
        begin -= add_value;
        device_addr = begin - CACHING_PAGESIZE;
    };
    auto expand_end = [&](DAddr add_value) {
        static constexpr DAddr max_page = 1ULL << Tegra::MaxwellDeviceMemoryManager::AS_BITS;
        if (add_value > max_page - end) {
            end = max_page;
            return;
        }
        end += add_value;
    };
    if (begin == 0) {
        return OverlapResult{
            .ids = std::move(overlap_ids),
            .cut = std::move(cut_ids),
            .begin = begin,
            .end = end,
            .has_stream_leap = has_stream_leap,
        };
    }
    for (; device_addr >> CACHING_PAGEBITS < Common::DivCeil(end, CACHING_PAGESIZE);
         device_addr += CACHING_PAGESIZE) {
        const BufferId overlap_id = page_table[device_addr >> CACHING_PAGEBITS];
        if (!overlap_id) {
            continue;
        }
        Buffer& overlap = slot_buffers[overlap_id];
        if (overlap.IsPicked()) {
            continue;
        }
        const DAddr overlap_device_addr = overlap.CpuAddr();
        if (overlap.SizeBytes() >= CHAIN_LIMIT &&
            std::ranges::find(frame_created_buffers, overlap_id) == frame_created_buffers.end()) {
            const DAddr shared_begin = (std::max)(overlap_device_addr, wanted_begin);
            const DAddr shared_end =
                (std::min)(overlap_device_addr + overlap.SizeBytes(), wanted_end);
            if (shared_end <= shared_begin + CACHING_PAGESIZE) {
                overlap.Pick();
                cut_ids.push_back(overlap_id);
                continue;
            }
        }
        overlap_ids.push_back(overlap_id);
        overlap.Pick();
        const bool expands_left = overlap_device_addr < begin;
        if (expands_left) {
            begin = overlap_device_addr;
        }
        const DAddr overlap_end = overlap_device_addr + overlap.SizeBytes();
        const bool expands_right = overlap_end > end;
        if (overlap_end > end) {
            end = overlap_end;
        }
        stream_score += overlap.StreamScore();
        if (stream_score > STREAM_LEAP_THRESHOLD && !has_stream_leap) {
            // When this memory region has been joined a bunch of times, we assume it's being used
            // as a stream buffer. Increase the size to skip constantly recreating buffers.
            has_stream_leap = true;
            if (expands_right) {
                expand_begin(CACHING_PAGESIZE * 128);
            }
            if (expands_left) {
                expand_end(CACHING_PAGESIZE * 128);
            }
        }
    }
    return OverlapResult{
        .ids = std::move(overlap_ids),
        .cut = std::move(cut_ids),
        .begin = begin,
        .end = end,
        .has_stream_leap = has_stream_leap,
    };
}

template <class P>
void BufferCache<P>::JoinOverlap(BufferId new_buffer_id, BufferId overlap_id,
                                 bool accumulate_stream_score) {
    Buffer& new_buffer = slot_buffers[new_buffer_id];
    Buffer& overlap = slot_buffers[overlap_id];
    if (accumulate_stream_score) {
        new_buffer.IncreaseStreamScore(overlap.StreamScore() + 1);
    }
    boost::container::small_vector<BufferCopy, 10> copies;
    const size_t dst_base_offset = overlap.CpuAddr() - new_buffer.CpuAddr();
    copies.push_back(BufferCopy{
        .src_offset = 0,
        .dst_offset = dst_base_offset,
        .size = overlap.SizeBytes(),
    });
    new_buffer.MarkUsage(copies[0].dst_offset, copies[0].size);
    runtime.CopyBuffer(new_buffer, overlap, copies, true);
#ifdef LICHII_LEGACY
    if (immediately_free)
        runtime.Finish();
#endif
    DeleteBuffer(overlap_id, true);
}

template <class P>
BufferId BufferCache<P>::CreateBuffer(DAddr device_addr, u32 wanted_size, bool sparse_compatible,
                                      std::source_location caller) {
    const StutterTrace::SiteScope site{StutterTrace::Site::BufferCreate};
    const DAddr asked_addr = device_addr;
    const u32 asked_size = wanted_size;
    DAddr device_addr_end = Common::AlignUp(device_addr + wanted_size, CACHING_PAGESIZE);
    device_addr = Common::AlignDown(device_addr, CACHING_PAGESIZE);
    wanted_size = static_cast<u32>(device_addr_end - device_addr);
    const OverlapResult overlap = ResolveOverlaps(device_addr, wanted_size);
    for (const BufferId cut_id : overlap.cut) {
        DownloadBufferMemory(slot_buffers[cut_id]);
        DeleteBuffer(cut_id);
    }
    const u32 size = static_cast<u32>(overlap.end - overlap.begin);
    if (CreateTrace& trace = create_trace; trace.enabled) {
        u64 joined{};
        for (const BufferId overlap_id : overlap.ids) {
            joined += slot_buffers[overlap_id].SizeBytes();
        }
        ++trace.creates;
        trace.created_bytes += size;
        trace.joins += overlap.ids.size();
        trace.joined_bytes += joined;
        trace.leaps += overlap.has_stream_leap ? 1 : 0;
        if (size >= 64_MiB && trace.large_logged < 256) {
            ++trace.large_logged;
            LOG_INFO(HW_GPU,
                     "Buffer trace: created {:#x}+{:#x} ({} MiB) for {:#x}+{:#x} at line {}, joining "
                     "{} buffers ({} MiB){}",
                     overlap.begin, size, size >> 20, asked_addr, asked_size, caller.line(),
                     overlap.ids.size(), joined >> 20, overlap.has_stream_leap ? ", stream leap" : "");
        }
    }
    const BufferId new_buffer_id =
        slot_buffers.insert(runtime, overlap.begin, size, sparse_compatible);
    frame_created_buffers.push_back(new_buffer_id);
    auto& new_buffer = slot_buffers[new_buffer_id];
    new_buffer.setCreationId(++next_buffer_creation_id);
    const size_t size_bytes = new_buffer.SizeBytes();
    runtime.ClearBuffer(new_buffer, 0, size_bytes, 0);
    new_buffer.MarkUsage(0, size_bytes);
    for (const BufferId overlap_id : overlap.ids) {
        JoinOverlap(new_buffer_id, overlap_id, !overlap.has_stream_leap);
    }
    Register(new_buffer_id);
    TouchBuffer(new_buffer, new_buffer_id);
    return new_buffer_id;
}

template <class P>
void BufferCache<P>::Register(BufferId buffer_id) {
    ChangeRegister<true>(buffer_id);
}

template <class P>
void BufferCache<P>::Unregister(BufferId buffer_id) {
    ChangeRegister<false>(buffer_id);
}

template <class P>
template <bool insert>
void BufferCache<P>::ChangeRegister(BufferId buffer_id) {
    Buffer& buffer = slot_buffers[buffer_id];
    const auto size = buffer.SizeBytes();
    const u64 allocated = Common::AlignUp(size + runtime.GetBufferAllocationTail(), 1024);
    if (insert) {
        buffer_bytes += allocated;
        total_used_memory += allocated;
        buffer.setLRUID(lru_cache.Insert(buffer_id, frame_tick));
        buffer.setLruTick(frame_tick);
    } else {
        buffer_bytes -= allocated;
        total_used_memory -= allocated;
        lru_cache.Free(buffer.getLRUID());
    }
    const DAddr device_addr_begin = buffer.CpuAddr();
    const DAddr device_addr_end = device_addr_begin + size;
    const u64 page_begin = device_addr_begin / CACHING_PAGESIZE;
    const u64 page_end = Common::DivCeil(device_addr_end, CACHING_PAGESIZE);
    for (u64 page = page_begin; page != page_end; ++page) {
        if constexpr (insert) {
            page_table[page] = buffer_id;
        } else {
            page_table[page] = BufferId{};
        }
    }
}

template <class P>
void BufferCache<P>::TouchBuffer(Buffer& buffer, BufferId buffer_id) noexcept {
    if (buffer_id != NULL_BUFFER_ID && buffer.getLruTick() != frame_tick) [[unlikely]] {
        buffer.setLruTick(frame_tick);
        lru_cache.Touch(buffer.getLRUID(), frame_tick);
    }
}

template <class P>
void BufferCache<P>::TouchBufferOnce(TouchMemo& memo, Buffer& buffer, BufferId buffer_id) noexcept {
    // The collector goes by the frame of a buffer's last touch: one a frame is enough.
    if (buffer_id != NULL_BUFFER_ID && buffer.getLruTick() != frame_tick) [[unlikely]] {
        buffer.setLruTick(frame_tick);
        memo = {frame_tick, buffer_id, buffer_deletions};
        lru_cache.Touch(buffer.getLRUID(), frame_tick);
    }
}

template <class P>
void BufferCache<P>::TouchBufferOnce(TouchMemo& memo, BufferId buffer_id) noexcept {
    if (memo.frame != frame_tick || memo.buffer_id != buffer_id ||
        memo.deletions != buffer_deletions) {
        memo = {frame_tick, buffer_id, buffer_deletions};
        TouchBuffer(slot_buffers[buffer_id], buffer_id);
    }
}

template <class P>
bool BufferCache<P>::SynchronizeBuffer(Buffer& buffer, DAddr device_addr, u32 size,
                                       Tegra::Nx2ListIndirect::OwedReader reader,
                                       bool track_shader_read, std::source_location location) {
    const u32 previous_sync_line = g_profile_sync_line;
    g_profile_sync_line = location.line();
    SCOPE_EXIT {
        g_profile_sync_line = previous_sync_line;
    };
    const bool uploaded_nothing =
        UploadModifiedMemory(buffer, device_addr, size, track_shader_read);
    if constexpr (requires { buffer.Handle(); }) {
        const u32 offset = buffer.Offset(device_addr);
        if (Nx2PatchOwed(device_addr, size, buffer.Handle(), offset, reader)) {
            // As ObtainIndirectBuffer: a later upload must not be reordered ahead of the copies.
            buffer.MarkUsage(offset, size);
        }
    }
    return uploaded_nothing;
}

template <class P>
bool BufferCache<P>::UploadModifiedMemory(Buffer& buffer, DAddr device_addr, u32 size,
                                          bool track_shader_read) {
    // An upload over a clean word of the tracker (word_manager.h) finds and changes nothing:
    // walk only the dirty ones. Verify walks every word and checks the clean words.
    if (track_shader_read) {
        shader_read_pages.Mark(device_addr, size);
    }
    const bool skip_clean = !Nx2Perf::Verify();
    const u64 ext_cpu_serial = memory_tracker.ExternalCpuDirtySerial();
    const u64 tracked_serial = memory_tracker.TrackedWriteSerial();
    const size_t cu_idx = static_cast<size_t>(
        ((device_addr >> 8) * 0x9E3779B97F4A7C15ULL) >> 54);
    const u64 creation_id = buffer.getCreationId();
    CleanUploadMemo& cu_memo = clean_upload_memos[cu_idx];
    if (skip_clean && cu_memo.size != 0 && cu_memo.creation_id == creation_id &&
        device_addr >= cu_memo.device_addr &&
        device_addr + size <= cu_memo.device_addr + cu_memo.size &&
        memory_tracker.CleanSince(cu_memo.ext_cpu_serial, cu_memo.tracked_write_serial,
                                  device_addr, size)) [[likely]] {
        cu_memo.tracked_write_serial = tracked_serial;
        return true;
    }
    if (Nx2Perf::Verify()) {
        static std::atomic<u32> logged{};
        if (!memory_tracker.CleanWordsHold(device_addr, size) &&
            logged.fetch_add(1, std::memory_order_relaxed) < 64) {
            LOG_ERROR(HW_GPU, "Nx2Perf draw-binds: clean tracker words wrong near {:#x}+{:#x}",
                      device_addr, size);
        }
    }
    const auto for_each_upload_range = [&](auto&& func) -> bool {
        if (skip_clean) {
            return memory_tracker.ForEachDirtyUploadRange(device_addr, size, func);
        } else {
            return memory_tracker.ForEachUploadRange(device_addr, size, func);
        }
    };
#ifdef __ANDROID__
    const bool use_optimized_vertex_buffers = Settings::values.use_optimized_vertex_buffers.GetValue();
#else
    constexpr bool use_optimized_vertex_buffers = true;
#endif

    if (use_optimized_vertex_buffers) {
        upload_copies.clear();
        u64 total_size_bytes = 0;
        u64 largest_copy = 0;
        const DAddr buffer_start = buffer.cpu_addr_cached;
        const auto add_upload = [&](DAddr start, DAddr end) {
            if (start == end) return;
            const u64 range_size = end - start;
            ForgetUploadedEarlyLanded(start, range_size);  // EDEN_NX2_READ_CHECK
            upload_copies.push_back(BufferCopy{
                .src_offset = total_size_bytes,
                .dst_offset = start - buffer_start,
                .size = range_size,
            });
            total_size_bytes += range_size;
            largest_copy = (std::max)(largest_copy, range_size);
        };
        const bool ampere = Tegra::g_nx2_ampere.load(std::memory_order_relaxed);
        const bool cleared_untracked = for_each_upload_range([&](u64 device_addr_out, u64 range_size) {
            if (ampere && !Tegra::Nx2MayBeGpuWritten(device_addr_out, range_size)) {
                add_upload(device_addr_out, device_addr_out + range_size);
                return;
            }
            DAddr upload_start = device_addr_out;
            gpu_modified_ranges.ForEachInRange(device_addr_out, range_size, [&](DAddr gpu_start, DAddr gpu_end) {
                add_upload(upload_start, gpu_start);
                upload_start = gpu_end;
            });
            add_upload(upload_start, device_addr_out + range_size);
        });
        // ForEachUploadRange clears Untracked bits even when CPU bits are 0, which can unmask an
        // existing Type::GPU bit on the same 4 KiB page and switch a kept uniform off the stream.
        if (cleared_untracked) {
            const DAddr page_begin = Common::AlignDown(device_addr, DEVICE_PAGESIZE);
            const DAddr page_end = Common::AlignUp(device_addr + size, DEVICE_PAGESIZE);
            for (size_t stage = 0; stage < NUM_STAGES; ++stage) {
                u32 clean = uniform_keep.clean[stage];
                for (u32 mask = clean; mask != 0; mask &= mask - 1) {
                    const u32 index = static_cast<u32>(std::countr_zero(mask));
                    const auto [begin, kept_size] = uniform_keep.ranges[stage][index];
                    if (page_begin < begin + kept_size && begin < page_end &&
                        memory_tracker.IsRegionGpuModified(begin, kept_size)) {
                        clean &= ~(1u << index);
                    }
                }
                uniform_keep.clean[stage] = clean;
            }
        }
        if (total_size_bytes == 0) {
            if (skip_clean && memory_tracker.ExternalCpuDirtySerial() == ext_cpu_serial &&
                memory_tracker.TrackedWriteSerial() == tracked_serial) {
                cu_memo = {ext_cpu_serial, tracked_serial, creation_id, device_addr, size};
            }
            return true;
        }
        if (track_shader_read) {
            shader_read_pages.Mark(device_addr, size);
        }
        const std::span<BufferCopy> copies_span(upload_copies.data(), upload_copies.size());
        UploadMemory(buffer, total_size_bytes, largest_copy, copies_span);
        if (skip_clean && memory_tracker.ExternalCpuDirtySerial() == ext_cpu_serial &&
            memory_tracker.TrackedWriteSerial() == tracked_serial) {
            cu_memo = {ext_cpu_serial, tracked_serial, creation_id, device_addr, size};
        }
        // Mapped uploads carry their own barriers (or run in the upload command buffer, which
        // ends with one); another barrier here only ended the render pass (~50 times a frame in
        // Pokopia).
        if constexpr (!USE_MEMORY_MAPS_FOR_UPLOADS) {
            any_buffer_uploaded = true;
        }
        return false;
    } else {
        boost::container::small_vector<BufferCopy, 4> copies;
        u64 total_size_bytes = 0;
        u64 largest_copy = 0;
        DAddr buffer_start = buffer.CpuAddr();
        for_each_upload_range([&](u64 device_addr_out, u64 range_size) {
            ForgetUploadedEarlyLanded(device_addr_out, range_size);  // EDEN_NX2_READ_CHECK
            copies.push_back(BufferCopy{
                .src_offset = total_size_bytes,
                .dst_offset = device_addr_out - buffer_start,
                .size = range_size,
            });
            total_size_bytes += range_size;
            largest_copy = (std::max)(largest_copy, range_size);
        });
        if (total_size_bytes == 0) {
            return true;
        }
        const std::span<BufferCopy> copies_span(copies.data(), copies.size());
        UploadMemory(buffer, total_size_bytes, largest_copy, copies_span);
        return false;
    }
}

template <class P>
void BufferCache<P>::SynchronizeGeometryBuffer(u32 slot, BufferId buffer_id, DAddr device_addr,
                                               u32 size) {
    Buffer& buffer = slot_buffers[buffer_id];
    // The deletion count keeps a freed and reused buffer id from passing for the scanned one.
    GeometrySync& sync = geometry_syncs[slot];
    ++geometry_stats.syncs;
    if (memory_tracker.IsSynchronized(slot) && sync.buffer_id == buffer_id &&
        sync.device_addr == device_addr && sync.size == size &&
        sync.deletions == buffer_deletions) {
        ++geometry_stats.syncs_skipped;
        if (Nx2Perf::Verify() && !SynchronizeBuffer(buffer, device_addr, size)) {
            ++geometry_stats.verify_mismatches;
        }
        return;
    }
    SynchronizeBuffer(buffer, device_addr, size);
    sync = GeometrySync{
        .buffer_id = buffer_id,
        .device_addr = device_addr,
        .size = size,
        .deletions = buffer_deletions,
    };
    memory_tracker.WatchSynchronized(slot, device_addr, size);
}

template <class P>
void BufferCache<P>::UploadMemory(Buffer& buffer, u64 total_size_bytes, u64 largest_copy,
                                  std::span<BufferCopy> copies) {
    if constexpr (USE_MEMORY_MAPS_FOR_UPLOADS) {
        MappedUploadMemory(buffer, total_size_bytes, copies);
    } else {
        ImmediateUploadMemory(buffer, largest_copy, copies);
    }
}

template <class P>
void BufferCache<P>::ImmediateUploadMemory([[maybe_unused]] Buffer& buffer,
                                           [[maybe_unused]] u64 largest_copy,
                                           [[maybe_unused]] std::span<const BufferCopy> copies) {
    if constexpr (!USE_MEMORY_MAPS_FOR_UPLOADS) {
        std::span<u8> immediate_buffer;
        for (const BufferCopy& copy : copies) {
            std::span<const u8> upload_span;
            const DAddr device_addr = buffer.CpuAddr() + copy.dst_offset;
            if (IsRangeGranular(device_addr, copy.size)) {
                auto* const ptr = device_memory.GetPointer<u8>(device_addr);
                if (ptr != nullptr) {
                    upload_span = std::span(ptr, copy.size);
                }
            } else {
                if (immediate_buffer.empty()) {
                    immediate_buffer = ImmediateBuffer(largest_copy);
                }
                device_memory.ReadBlockUnsafe(device_addr, immediate_buffer.data(), copy.size);
                upload_span = immediate_buffer.subspan(0, copy.size);
            }
            buffer.ImmediateUpload(copy.dst_offset, upload_span);
        }
    }
}

template <class P>
void BufferCache<P>::MappedUploadMemory([[maybe_unused]] Buffer& buffer,
                                        [[maybe_unused]] u64 total_size_bytes,
                                        [[maybe_unused]] std::span<BufferCopy> copies) {
    if constexpr (USE_MEMORY_MAPS) {
        if constexpr (requires { runtime.ClearBuffer(buffer.Handle(), u32{}, size_t{}, u32{}); }) {
            if (total_size_bytes >= 64_KiB) {
                bool all_unbacked_zero = true;
                for (const BufferCopy& copy : copies) {
                    if ((copy.dst_offset & 3) != 0 || (copy.size & 3) != 0 ||
                        copy.dst_offset > (std::numeric_limits<u32>::max)() ||
                        !device_memory.IsRangeUnbackedZero(buffer.CpuAddr() + copy.dst_offset,
                                                           copy.size)) {
                        all_unbacked_zero = false;
                        break;
                    }
                }
                if (all_unbacked_zero) {
                    for (const BufferCopy& copy : copies) {
                        runtime.ClearBuffer(buffer.Handle(), static_cast<u32>(copy.dst_offset),
                                            copy.size, 0);
                        buffer.MarkUsage(copy.dst_offset, copy.size);
                    }
                    return;
                }
            }
        }
        auto upload_staging = runtime.UploadStagingBuffer(total_size_bytes);
        const std::span<u8> staging_pointer = upload_staging.mapped_span;
        constexpr u64 ParallelMinBytes = 512_KiB;
        constexpr u64 ParallelChunkBytes = 256_KiB;
        constexpr size_t MaxHelpers = 7;
        for (BufferCopy& copy : copies) {
            u8* const src_pointer = staging_pointer.data() + copy.src_offset;
            const DAddr device_addr = buffer.CpuAddr() + copy.dst_offset;
            const u8* direct = nullptr;
            if ((device_addr & (DEVICE_PAGESIZE - 1)) + copy.size <= DEVICE_PAGESIZE) {
                direct = device_memory.template GetPointer<u8>(device_addr);
            } else {
                direct = device_memory.GetSpan(device_addr, copy.size);
            }
            if (copy.size >= ParallelMinBytes) {
                const size_t num_chunks =
                    static_cast<size_t>((copy.size + ParallelChunkBytes - 1) / ParallelChunkBytes);
                std::atomic<size_t> next_chunk{0};
                const auto run = [&] {
                    for (;;) {
                        const size_t chunk = next_chunk.fetch_add(1, std::memory_order_relaxed);
                        if (chunk >= num_chunks) {
                            return;
                        }
                        const u64 offset = static_cast<u64>(chunk) * ParallelChunkBytes;
                        const size_t len =
                            static_cast<size_t>((std::min)(ParallelChunkBytes, copy.size - offset));
                        if (direct != nullptr) {
                            std::memcpy(src_pointer + offset, direct + offset, len);
                        } else {
                            device_memory.ReadBlockUnsafe(device_addr + offset,
                                                          src_pointer + offset, len);
                        }
                    }
                };
                std::latch helpers{static_cast<std::ptrdiff_t>(MaxHelpers)};
                size_t queued = 0;
                auto& workers = Tegra::Texture::GetThreadWorkers();
                while (queued < MaxHelpers && queued + 1 < num_chunks &&
                       workers.TryQueueWork([&] {
                           run();
                           helpers.count_down();
                       })) {
                    ++queued;
                }
                helpers.count_down(static_cast<std::ptrdiff_t>(MaxHelpers - queued));
                run();
                helpers.wait();
            } else if (direct != nullptr) {
                std::memcpy(src_pointer, direct, copy.size);
            } else {
                device_memory.ReadBlockUnsafe(device_addr, src_pointer, copy.size);
            }
            // Large uploads are mostly geometry the host GPU now has its own copy of: TickFrame
            // marks their guest memory cold (see TextureCache::RefreshContents).
            if (copy.size >= 256_KiB) {
                uploaded_buffer_ranges.emplace_back(device_addr, copy.size);
            }
            // Apply the staging offset
            copy.src_offset += upload_staging.offset;
        }
        const bool can_reorder = runtime.CanReorderUpload(buffer, copies);
        runtime.CopyBuffer(buffer, upload_staging.buffer, copies, true, can_reorder);
    }
}

template <class P>
bool BufferCache<P>::InlineMemory(DAddr dest_address, size_t copy_size,
                                  std::span<const u8> inlined_buffer) {
    const bool is_dirty = IsRegionRegistered(dest_address, copy_size);
    if (!is_dirty) {
        return false;
    }
    DAddr aligned_start = Common::AlignDown(dest_address, DEVICE_PAGESIZE);
    DAddr aligned_end = Common::AlignUp(dest_address + copy_size, DEVICE_PAGESIZE);
    if (!IsRegionGpuModified(aligned_start, aligned_end - aligned_start)) {
        return false;
    }

    NoteUniformWrite(dest_address, copy_size);
    InlineMemoryImplementation(dest_address, copy_size, inlined_buffer);

    return true;
}

template <class P>
void BufferCache<P>::InlineMemoryFromGuest(DAddr dest_address, size_t copy_size,
                                           bool already_claimed) {
    memory_tracker.NoteTrackedWrite(dest_address, copy_size);
    if (!already_claimed || ReadChecks()) {
        ClearDownload(dest_address, copy_size);
    }
    if (!already_claimed) {
        gpu_modified_ranges.Subtract(dest_address, copy_size);
    }
    MarkVertexBuffersStale(dest_address, copy_size);

    BufferId buffer_id = FindBuffer(dest_address, static_cast<u32>(copy_size), false);
    auto& buffer = slot_buffers[buffer_id];
    const bool uploaded_nothing = SynchronizeBuffer(buffer, dest_address, static_cast<u32>(copy_size),
                                                    Tegra::Nx2ListIndirect::OwedReader::Bind, false);
    if (!uploaded_nothing &&
        (dest_address & Core::DEVICE_PAGEMASK) + copy_size <= DEVICE_PAGESIZE &&
        !gpu_modified_ranges.Intersects(dest_address, copy_size)) {
        return;
    }

    if constexpr (USE_MEMORY_MAPS_FOR_UPLOADS) {
        auto upload_staging = runtime.UploadStagingBuffer(copy_size);
        std::array copies{BufferCopy{
            .src_offset = upload_staging.offset,
            .dst_offset = buffer.Offset(dest_address),
            .size = copy_size,
        }};
        device_memory.ReadBlockUnsafe(dest_address, upload_staging.mapped_span.data(), copy_size);
        const bool can_reorder = runtime.CanReorderUpload(buffer, copies);
        runtime.CopyBuffer(buffer, upload_staging.buffer, copies, true, can_reorder);
    } else {
        tmp_buffer.resize_destructive(copy_size);
        device_memory.ReadBlockUnsafe(dest_address, tmp_buffer.data(), copy_size);
        buffer.ImmediateUpload(buffer.Offset(dest_address),
                               std::span<const u8>(tmp_buffer.data(), copy_size));
    }
}

template <class P>
void BufferCache<P>::InlineMemoryImplementation(DAddr dest_address, size_t copy_size,
                                                std::span<const u8> inlined_buffer) {
    memory_tracker.NoteTrackedWrite(dest_address, copy_size);
    ClearDownload(dest_address, copy_size);
    gpu_modified_ranges.Subtract(dest_address, copy_size);
    MarkVertexBuffersStale(dest_address, copy_size);

    BufferId buffer_id = FindBuffer(dest_address, static_cast<u32>(copy_size), false);
    auto& buffer = slot_buffers[buffer_id];
    SynchronizeBuffer(buffer, dest_address, static_cast<u32>(copy_size),
                      Tegra::Nx2ListIndirect::OwedReader::Bind, false);

    if constexpr (USE_MEMORY_MAPS_FOR_UPLOADS) {
        auto upload_staging = runtime.UploadStagingBuffer(copy_size);
        std::array copies{BufferCopy{
            .src_offset = upload_staging.offset,
            .dst_offset = buffer.Offset(dest_address),
            .size = copy_size,
        }};
        u8* const src_pointer = upload_staging.mapped_span.data();
        std::memcpy(src_pointer, inlined_buffer.data(), copy_size);
        const bool can_reorder = runtime.CanReorderUpload(buffer, copies);
        runtime.CopyBuffer(buffer, upload_staging.buffer, copies, true, can_reorder);
    } else {
        buffer.ImmediateUpload(buffer.Offset(dest_address), inlined_buffer.first(copy_size));
    }
}

template <class P>
void BufferCache<P>::DownloadBufferMemory(Buffer& buffer) {
    DownloadBufferMemory(buffer, buffer.CpuAddr(), buffer.SizeBytes());
}

template <class P>
void BufferCache<P>::DownloadBuffersMemory(std::span<const BufferId> buffer_ids) {
    struct Download {
        BufferId buffer_id;
        BufferCopy copy;
    };
    std::vector<Download> downloads;
    u64 total_size_bytes = 0;
    for (const BufferId buffer_id : buffer_ids) {
        Buffer& buffer = slot_buffers[buffer_id];
        const DAddr buffer_addr = buffer.CpuAddr();
        memory_tracker.ForEachDownloadRangeAndClear(
            buffer_addr, buffer.SizeBytes(), [&](u64 device_addr_out, u64 range_size) {
                gpu_modified_ranges.ForEachInRange(device_addr_out, range_size,
                                                   [&](DAddr start, DAddr end) {
                    downloads.push_back({buffer_id, BufferCopy{
                                                        .src_offset = start - buffer_addr,
                                                        .dst_offset = total_size_bytes,
                                                        .size = end - start,
                                                    }});
                    total_size_bytes += Common::AlignUp(end - start, 64);
                });
                ClearReplacedDownload(device_addr_out, range_size);
                gpu_modified_ranges.Subtract(device_addr_out, range_size);
            });
    }
    if (total_size_bytes == 0) {
        return;
    }
    const StutterTrace::SiteScope site{StutterTrace::Site::BufferDownload};
    auto download_staging = runtime.DownloadStagingBuffer(total_size_bytes);
    for (Download& download : downloads) {
        download.copy.dst_offset += download_staging.offset;
        Buffer& buffer = slot_buffers[download.buffer_id];
        buffer.MarkUsage(download.copy.src_offset, download.copy.size);
        runtime.CopyBuffer(download_staging.buffer, buffer, std::span{&download.copy, 1}, true);
    }
    runtime.Finish();
    const u8* const mapped_memory = download_staging.mapped_span.data();
    DAddr landing_begin = ~DAddr{0};
    DAddr landing_end = 0;
    for (const Download& download : downloads) {
        const DAddr address = slot_buffers[download.buffer_id].CpuAddr() + download.copy.src_offset;
        landing_begin = (std::min)(landing_begin, address);
        landing_end = (std::max)(landing_end, address + download.copy.size);
    }
    const VideoCore::DownloadLanding landing{landing_begin, landing_end};
    const Common::RangeSet<DAddr> cpu_written = PendingCpuWriteRanges();
    for (const Download& download : downloads) {
        const DAddr device_addr = slot_buffers[download.buffer_id].CpuAddr() + download.copy.src_offset;
        WriteDownloadedMemory(
            cpu_written, device_addr,
            mapped_memory + (download.copy.dst_offset - download_staging.offset),
            download.copy.size);
    }
}

template <class P>
void BufferCache<P>::DownloadBufferMemory(Buffer& buffer, DAddr device_addr, u64 size) {
    boost::container::small_vector<BufferCopy, 1> copies;
    u64 total_size_bytes = 0;
    u64 largest_copy = 0;
    memory_tracker.ForEachDownloadRangeAndClear(
        device_addr, size, [&](u64 device_addr_out, u64 range_size) {
            const DAddr buffer_addr = buffer.CpuAddr();
            const auto add_download = [&](DAddr start, DAddr end) {
                const u64 new_offset = start - buffer_addr;
                const u64 new_size = end - start;
                copies.push_back(BufferCopy{
                    .src_offset = new_offset,
                    .dst_offset = total_size_bytes,
                    .size = new_size,
                });
                // Align up to avoid cache conflicts
                constexpr u64 align = 64ULL;
                constexpr u64 mask = ~(align - 1ULL);
                total_size_bytes += (new_size + align - 1) & mask;
                largest_copy = (std::max)(largest_copy, new_size);
            };

            gpu_modified_ranges.ForEachInRange(device_addr_out, range_size, add_download);
            ClearReplacedDownload(device_addr_out, range_size);
            gpu_modified_ranges.Subtract(device_addr_out, range_size);
        });
    if (total_size_bytes == 0) {
        return;
    }
    const StutterTrace::SiteScope site{StutterTrace::Site::BufferDownload};
    // Guest memory is written once the host GPU ran the copies: the CPU writes collected meanwhile
    // keep their bytes too.
    DAddr landing_begin = ~DAddr{0};
    DAddr landing_end = 0;
    for (const BufferCopy& copy : copies) {
        landing_begin = (std::min)(landing_begin, buffer.CpuAddr() + copy.src_offset);
        landing_end = (std::max)(landing_end, buffer.CpuAddr() + copy.src_offset + copy.size);
    }

    if constexpr (requires { buffer.Mapped(); }) {
        if (const auto mapped = buffer.Mapped(); !mapped.empty()) {
            runtime.FinishForHostRead();
            const VideoCore::DownloadLanding landing{landing_begin, landing_end};
            const Common::RangeSet<DAddr> cpu_written = PendingCpuWriteRanges();
            for (const BufferCopy& copy : copies) {
                WriteDownloadedMemory(cpu_written, buffer.CpuAddr() + copy.src_offset,
                                      mapped.data() + copy.src_offset, copy.size);
            }
            return;
        }
    }
    if constexpr (USE_MEMORY_MAPS) {
        auto download_staging = runtime.DownloadStagingBuffer(total_size_bytes);
        const u8* const mapped_memory = download_staging.mapped_span.data();
        const std::span<BufferCopy> copies_span(copies.data(), copies.data() + copies.size());
        for (BufferCopy& copy : copies) {
            // Modify copies to have the staging offset in mind
            copy.dst_offset += download_staging.offset;
            buffer.MarkUsage(copy.src_offset, copy.size);
        }
        runtime.CopyBuffer(download_staging.buffer, buffer, copies_span, true);
        runtime.Finish();
        const VideoCore::DownloadLanding landing{landing_begin, landing_end};
        const Common::RangeSet<DAddr> cpu_written = PendingCpuWriteRanges();
        for (const BufferCopy& copy : copies) {
            const DAddr copy_device_addr = buffer.CpuAddr() + copy.src_offset;
            // Undo the modified offset
            const u64 dst_offset = copy.dst_offset - download_staging.offset;
            const u8* copy_mapped_memory = mapped_memory + dst_offset;
            WriteDownloadedMemory(cpu_written, copy_device_addr, copy_mapped_memory, copy.size);
        }
    } else {
        const std::span<u8> immediate_buffer = ImmediateBuffer(largest_copy);
        for (const BufferCopy& copy : copies) {
            buffer.ImmediateDownload(copy.src_offset, immediate_buffer.subspan(0, copy.size));
            const DAddr copy_device_addr = buffer.CpuAddr() + copy.src_offset;
            const VideoCore::DownloadLanding landing{copy_device_addr,
                                                     copy_device_addr + copy.size};
            const Common::RangeSet<DAddr> cpu_written = PendingCpuWriteRanges();
            WriteDownloadedMemory(cpu_written, copy_device_addr, immediate_buffer.data(), copy.size);
        }
    }
}

template <class P>
void BufferCache<P>::DeleteBuffer(BufferId buffer_id, bool do_not_mark) {
    const StutterTrace::SiteScope site{StutterTrace::Site::BufferDelete};
    ++buffer_deletions;
    last_graphics_ssbo_pipeline = nullptr;
    read_trapped_ranges.Subtract(slot_buffers[buffer_id].CpuAddr(),
                                 slot_buffers[buffer_id].SizeBytes());
    cpu_read_ranges.Subtract(slot_buffers[buffer_id].CpuAddr(), slot_buffers[buffer_id].SizeBytes());
    const auto scalar_replace = [buffer_id](Binding& binding) {
        if (binding.buffer_id == buffer_id) {
            binding.buffer_id = BufferId{};
        }
    };
    const auto replace = [scalar_replace](auto& bindings) {
        std::ranges::for_each(bindings, scalar_replace);
    };
    // Every channel keeps its own bindings, and a resolved uniform buffer id survives across its
    // draws. A channel left out would address whatever buffer reuses the slot next at the old
    // offset (Ocarina of Time draws from several channels: a frame of garbage constants).
    const auto scrub = [&](BufferCacheChannelInfo& channel) {
        auto& flags = channel.maxwell3d.dirty.flags;
        if (channel.index_buffer.buffer_id == buffer_id) {
            channel.index_buffer.buffer_id = BufferId{};
            flags[Dirty::IndexBuffer] = true;
        }
        for (u32 index = 0; index < channel.vertex_buffers.size(); index++) {
            auto& binding = channel.vertex_buffers[index];
            if (binding.buffer_id != buffer_id) {
                continue;
            }
            binding.buffer_id = BufferId{};
            if (&channel == channel_state) {
                UpdateVertexBufferSlot(index, binding);
            }
            flags[Dirty::VertexBuffers] = true;
            flags[Dirty::VertexBuffer0 + index] = true;
        }
        std::ranges::for_each(channel.uniform_buffers, replace);
        channel.unresolved_uniform_buffers.fill(~u32{0});
        std::ranges::for_each(channel.storage_buffers, replace);
        std::ranges::for_each(channel.texture_buffers, replace);
        replace(channel.transform_feedback_buffers);
        scalar_replace(channel.count_buffer_binding);
        scalar_replace(channel.indirect_buffer_binding);
        replace(channel.compute_uniform_buffers);
        replace(channel.compute_storage_buffers);
        replace(channel.compute_texture_buffers);
        if constexpr (HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS) {
            channel.dirty_uniform_buffers.fill(~u32{0});
            channel.uniform_buffer_binding_sizes.fill({});
        }
        channel.has_deleted_buffers = true;
    };
    scrub(*channel_state);
    for (const size_t channel_id : active_channel_ids) {
        if (&channel_storage[channel_id] != channel_state) {
            scrub(channel_storage[channel_id]);
        }
    }

    // Adapted from the pre-refresh branch: merged buffers invalidate segment references too.
    InvalidateMultiRangeSegments(std::span{graphics_segments}, buffer_id);
    InvalidateMultiRangeSegments(std::span{compute_segments}, buffer_id);

    // Mark the whole buffer as CPU written to stop tracking CPU writes
    if (!do_not_mark) {
        Buffer& buffer = slot_buffers[buffer_id];
        memory_tracker.MarkRegionAsCpuModified(buffer.CpuAddr(), buffer.SizeBytes());
    }

    Unregister(buffer_id);
    if (buffer_id == inline_buffer_id) {
        inline_buffer_id = NULL_BUFFER_ID;
    }

    if constexpr (requires { runtime.RetireBufferIfSparseSource(slot_buffers[buffer_id]); }) {
        if (runtime.RetireBufferIfSparseSource(slot_buffers[buffer_id])) {
            slot_buffers.erase(buffer_id);
            return;
        }
    }
#ifdef LICHII_LEGACY
    if (!do_not_mark || !immediately_free)
#endif
        delayed_destruction_ring.Push(std::move(slot_buffers[buffer_id]));

    slot_buffers.erase(buffer_id);
}

template <class P>
void BufferCache<P>::TraceTablePointer(bool compute, size_t stage, size_t ssbo_index,
                                       u32 cbuf_index, u32 cbuf_offset, u32 indirect_offset,
                                       GPUVAddr holder, const Binding& binding) {
    // A table entry is read here from guest memory, and again by the shader from the holder's
    // host buffer. Logs each change of a slot's entry or size, and whether the two copies of the
    // entry can differ: GPU-written (host newer) or CPU-written and not yet uploaded (guest newer).
    static const bool enabled = std::getenv("EDEN_NX2_TABLE_POINTER_TRACE") != nullptr;
    if (!enabled) {
        return;
    }
    const GPUVAddr entry_addr = holder + indirect_offset;
    const GPUVAddr entry = gpu_memory->Read<u64>(entry_addr);
    const u64 key = (u64{compute} << 63) | (u64{stage & 7} << 60) | (u64{ssbo_index & 63} << 54) |
                    (u64{cbuf_index & 31} << 49) | (u64{cbuf_offset & 0x7ffff} << 30) |
                    (indirect_offset & 0x3fffffff);
    const std::pair<GPUVAddr, u32> state{entry, binding.size};
    const auto [it, inserted] = traced_table_pointers.try_emplace(key, state);
    if (!inserted && it->second == state) {
        return;
    }
    it->second = state;
    static constexpr u64 max_lines = 100000;
    static u64 lines{};
    if (++lines > max_lines) {
        if (lines == max_lines + 1) {
            LOG_INFO(HW_GPU, "Table pointer trace stopped after {} lines", max_lines);
        }
        return;
    }
    const std::optional<DAddr> entry_device = gpu_memory->GpuToCpuAddress(entry_addr);
    const bool gpu_modified =
        entry_device && memory_tracker.IsRegionGpuModified(*entry_device, sizeof(u64));
    const bool cpu_modified =
        entry_device && memory_tracker.IsRegionCpuModified(*entry_device, sizeof(u64));
    LOG_INFO(HW_GPU,
             "Table pointer frame={} {} stage={} ssbo={} c{}[{:#x}]+{:#x}: holder={:#x} "
             "entry={:#x} bound={:#x} size={:#x} entry_gpu_modified={} entry_cpu_modified={}",
             frame_tick, compute ? "compute" : "graphics", stage, ssbo_index, cbuf_index,
             cbuf_offset, indirect_offset, holder, entry, binding.device_addr, binding.size,
             gpu_modified, cpu_modified);
}

template <class P>
Binding BufferCache<P>::StorageBufferBinding(GPUVAddr ssbo_addr, u32 cbuf_index, bool is_written,
                                             bool native_pointer, bool table_pointer,
                                             bool compute, bool sized,
                                             std::optional<u64> resolved_addr,
                                             std::optional<u64> resolved_size) const {
    const bool reads_size_word =
        !(table_pointer && !is_written) && (!native_pointer || sized || compute);
    GPUVAddr gpu_addr{};
    u64 next_qword{};
    if (resolved_addr) {
        // The caller already read the pointer (and size) word from a root table.
        gpu_addr = *resolved_addr;
        if (gpu_addr == 0) {
            return NULL_BINDING;
        }
        if (reads_size_word) {
            next_qword = resolved_size.value_or(0);
        }
    } else if ((ssbo_addr & 0xfffULL) <= 0xff0ULL) [[likely]] {
        const auto [dev_page, ptr] =
            ssbo_page_memo.Lookup(*gpu_memory, ssbo_addr & ~GPUVAddr{0xfff});
        if (dev_page != 0) [[likely]] {
            if (ptr != nullptr) [[likely]] {
                const u8* const p = ptr + (ssbo_addr & 0xfffULL);
                std::memcpy(&gpu_addr, p, sizeof(gpu_addr));
                if (gpu_addr == 0) {
                    return NULL_BINDING;
                }
                if (reads_size_word) {
                    std::memcpy(&next_qword, p + 8, sizeof(next_qword));
                }
            } else {
                gpu_addr = gpu_memory->Read<u64>(ssbo_addr);
                if (gpu_addr == 0) {
                    return NULL_BINDING;
                }
                next_qword = reads_size_word ? gpu_memory->Read<u64>(ssbo_addr + 8) : 0;
            }
        } else {
            return NULL_BINDING;
        }
    } else {
        gpu_addr = gpu_memory->Read<u64>(ssbo_addr);
        if (gpu_addr == 0) {
            return NULL_BINDING;
        }
        next_qword = reads_size_word ? gpu_memory->Read<u64>(ssbo_addr + 8) : 0;
    }
    const u32 alignment = runtime.GetStorageBufferAlignment();
    struct CachedBinding {
        size_t owner;
        GPUVAddr gpu_addr;
        u64 next_qword;
        u64 serial;
        u32 alignment;
        u32 flags;
        Binding binding;
    };
    constexpr size_t ways = 4;
    thread_local std::array<std::array<CachedBinding, ways>, 512> binding_cache{};
    const u32 flags =
        (is_written ? 1U : 0U) | (native_pointer ? 2U : 0U) | (table_pointer ? 4U : 0U) |
        (compute ? 8U : 0U) | (sized ? 16U : 0U);
    const size_t owner = gpu_memory->GetID() + 1;
    const u64 serial = gpu_memory->MapSerial();
    auto& set = binding_cache[((gpu_addr ^ next_qword ^ flags) * 0x9E3779B97F4A7C15ULL) >> 55];
    for (size_t way = 0; way < ways; ++way) {
        const CachedBinding& cached = set[way];
        if (cached.owner == owner && cached.gpu_addr == gpu_addr &&
            cached.next_qword == next_qword && cached.serial == serial &&
            cached.alignment == alignment && cached.flags == flags && !Nx2Perf::Verify()) {
            const Binding hit = cached.binding;
            if (way != 0) {
                std::swap(set[0], set[way]);
            }
            return hit;
        }
    }
    const Binding binding = [&]() -> Binding {
        u32 size = [&]() {
            const u32 memory_layout_size = static_cast<u32>((std::min)(
                u64{gpu_memory->GetMemoryLayoutSize(gpu_addr)}, u64{(std::numeric_limits<u32>::max)()}));
            const u32 packed_size = static_cast<u32>(next_qword);
            const bool next_qword_is_size = static_cast<u32>(next_qword >> 32) == 0 &&
                                            packed_size != 0 && packed_size <= memory_layout_size;
            const u64 reach = (std::min)(runtime.GetMaxStorageBufferRange(), u64{1_GiB});
            const u32 limit = static_cast<u32>(reach - (std::min)(reach, u64{64_KiB}));
            // A pointer read from a table in memory is the base of an object pool, read anywhere in
            // it: bound to the end of its mapping, as far as a storage buffer may reach (at most
            // 1 GiB). Ocarina of Time's grass instances lie 12-18 MiB past theirs (an 8 MiB cap
            // culled every blade), and its light probe records reach about 130 MiB past theirs: a
            // 64 MiB cap left the far probes outside the binding, and the fog took one overbright
            // constant from them. Written pools keep a cap: a write marks the whole binding
            // GPU-modified.
            if (table_pointer && !is_written) {
                return (std::min)(memory_layout_size, limit);
            }
            // A native compute program's pointer is bare: the word after it is another parameter
            // (a dimension, stride or texture handle), not an NVN buffer size. Taking it as one
            // bound Fortune's Weave's DLSS input features to 266 bytes and dropped the rest.
            if (native_pointer) {
                const u32 bare = (std::min)(memory_layout_size, static_cast<u32>(8_MiB));
                // A declared size only extends the binding: a smaller one keeps the bare range, as
                // the word after a bare pointer is not always a size.
                if (sized && next_qword_is_size && packed_size > bare) {
                    return (std::min)(packed_size, limit);
                }
                // Mario Kart World's lighting passes read past 8 MiB from theirs, inside the size
                // word after the pointer (Eglantine #609 reads it): capped at 8 MiB those reads
                // came back zero and lit land and characters too dark. Kirby Air Riders writes a
                // 64 MiB page pool through one (#1693). A compute binding takes a larger size word.
                // Binding to the end of the mapping instead spanned Ocarina of Time's ~1 GiB heap
                // and backed it with a 1 GiB buffer.
                if (compute && next_qword_is_size && packed_size > bare) {
                    return (std::min)(packed_size, limit);
                }
                return bare;
            }
            if (next_qword_is_size) {
                return packed_size;
            }
            return (std::min)(memory_layout_size, static_cast<u32>(8_MiB));
        }();
        if ((native_pointer || table_pointer) && size != 0) {
            // Stop where the mapping or its device range does: the binding is one device range, and
            // a written one isn't split into separate ranges without sparse sources.
            const u32 wanted = size;
            size = static_cast<u32>(gpu_memory->MaxContinuousRange(gpu_addr, size));
            if (native_pointer && (compute || sized)) {
                struct Counts {
                    std::atomic<u64> computed, past_cap, at_gap, logged;
                    std::atomic<u32> largest;
                    std::atomic<s64> next_log;
                };
                static std::array<Counts, 2> counts{};
                Counts& c = counts[compute ? 0 : 1];
                const u64 total = c.computed.fetch_add(1, std::memory_order_relaxed) + 1;
                if (size > 8_MiB) {
                    c.past_cap.fetch_add(1, std::memory_order_relaxed);
                    u32 seen = c.largest.load(std::memory_order_relaxed);
                    while (size > seen &&
                           !c.largest.compare_exchange_weak(seen, size, std::memory_order_relaxed)) {
                    }
                }
                if (size < wanted) {
                    c.at_gap.fetch_add(1, std::memory_order_relaxed);
                }
                const s64 now = std::chrono::duration_cast<std::chrono::seconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count();
                const u64 long_bindings = c.past_cap.load(std::memory_order_relaxed);
                const u64 gap_bindings = c.at_gap.load(std::memory_order_relaxed);
                s64 due = c.next_log.load(std::memory_order_relaxed);
                if (now >= due &&
                    c.logged.load(std::memory_order_relaxed) != long_bindings + gap_bindings &&
                    c.next_log.compare_exchange_strong(due, now + 10)) {
                    c.logged.store(long_bindings + gap_bindings, std::memory_order_relaxed);
                    LOG_INFO(HW_GPU,
                             "Native {} storage bindings: {} reach past 8 MiB through their "
                             "size word (largest {:#x} bytes), {} stop at a mapping gap, of {} "
                             "bound",
                             compute ? "compute" : "graphics NVN slot", long_bindings,
                             c.largest.load(std::memory_order_relaxed), gap_bindings, total);
                }
            }
        }

        // Alignment only applies to the offset of the buffer
        const GPUVAddr aligned_gpu_addr = Common::AlignDown(gpu_addr, alignment);
        const u32 aligned_size = static_cast<u32>(gpu_addr - aligned_gpu_addr) + size;

        const std::optional<DAddr> aligned_device_addr =
            gpu_memory->GpuToCpuAddress(aligned_gpu_addr);
        if (!aligned_device_addr || size == 0) {
            LOG_DEBUG(HW_GPU, "Failed to find storage buffer for cbuf index {}", cbuf_index);
            return NULL_BINDING;
        }
        const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
        ASSERT_MSG(device_addr, "Unaligned storage buffer address not found for cbuf index {}",
                   cbuf_index);
        // The end address used for size calculation does not need to be aligned
        const DAddr cpu_end = Common::AlignUp(*device_addr + size, Core::DEVICE_PAGESIZE);

        u32 binding_size = static_cast<u32>(cpu_end - *aligned_device_addr);
        if (is_written) {
            binding_size = aligned_size;
        }
        // native_pointer/table_pointer already clamped `size` via MaxContinuousRange; when
        // alignment keeps the start in the same 4 KiB page, the page-rounded binding is
        // guaranteed to stay within that single contiguous device range.
        const bool known_single =
            (native_pointer || table_pointer) &&
            (gpu_addr >> Core::DEVICE_PAGEBITS) == (aligned_gpu_addr >> Core::DEVICE_PAGEBITS);
        return Binding{
            .device_addr = *aligned_device_addr,
            .gpu_addr = aligned_gpu_addr,
            .size = binding_size,
            .buffer_id = BufferId{},
            .known_single_range = known_single,
        };
    }();
    std::rotate(set.begin(), set.end() - 1, set.end());
    set[0] = {owner, gpu_addr, next_qword, serial, alignment, flags, binding};
    return binding;
}

template <class P>
TextureBufferBinding BufferCache<P>::GetTextureBufferBinding(GPUVAddr gpu_addr, u32 size,
                                                             PixelFormat format) {
    const std::optional<DAddr> device_addr = gpu_memory->GpuToCpuAddress(gpu_addr);
    TextureBufferBinding binding;
    if (!device_addr || size == 0) {
        binding.device_addr = 0;
        binding.size = 0;
        binding.buffer_id = NULL_BUFFER_ID;
        binding.format = PixelFormat::Invalid;
    } else {
        binding.device_addr = *device_addr;
        binding.size = size;
        binding.buffer_id = BufferId{};
        binding.format = format;
    }
    return binding;
}

template <class P>
std::span<const u8> BufferCache<P>::ImmediateBufferWithData(DAddr device_addr, size_t size) {
    u8* const base_pointer = device_memory.GetPointer<u8>(device_addr);
    if (IsRangeGranular(device_addr, size) ||
        base_pointer + size == device_memory.GetPointer<u8>(device_addr + size)) {
        return std::span(base_pointer, size);
    } else {
        const std::span<u8> span = ImmediateBuffer(size);
        device_memory.ReadBlockUnsafe(device_addr, span.data(), size);
        return span;
    }
}

template <class P>
std::span<u8> BufferCache<P>::ImmediateBuffer(size_t wanted_capacity) {
    immediate_buffer_alloc.resize_destructive(wanted_capacity);
    return std::span<u8>(immediate_buffer_alloc.data(), wanted_capacity);
}

template <class P>
bool BufferCache<P>::HasFastUniformBufferBound(size_t stage, u32 binding_index) const noexcept {
    return ((channel_state->fast_bound_uniform_buffers[stage] >> binding_index) & 1u) != 0;
}

template <class P>
std::pair<typename BufferCache<P>::Buffer*, u32> BufferCache<P>::GetDrawIndirectCount() {
    auto& buffer = slot_buffers[channel_state->count_buffer_binding.buffer_id];
    return std::make_pair(&buffer, buffer.Offset(channel_state->count_buffer_binding.device_addr));
}

template <class P>
std::pair<typename BufferCache<P>::Buffer*, u32> BufferCache<P>::GetDrawIndirectBuffer() {
    auto& buffer = slot_buffers[channel_state->indirect_buffer_binding.buffer_id];
    return std::make_pair(&buffer,
                          buffer.Offset(channel_state->indirect_buffer_binding.device_addr));
}

} // namespace VideoCommon
