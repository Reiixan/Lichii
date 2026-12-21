// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <latch>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/page_table.h"
#include "common/scope_exit.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/null_rasterizer.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/sw_blitter/blitter.h"
#include "video_core/gpu.h"
#include "video_core/renderer_null/null_rasterizer.h"
#include "video_core/texture_cache/descriptor_table.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/textures/decoders.h"

namespace {

TEST_CASE("Kept descriptor bytes detect in-place edits across page boundaries",
          "[video_core][texture_cache][descriptor_snapshot]") {
    constexpr size_t page_size = Core::Memory::LICHII_PAGESIZE;
    constexpr GPUVAddr base = page_size - 2;
    struct Memory {
        std::array<u8, page_size * 2> bytes{};

        const u8* GetPointer(GPUVAddr addr) const { return bytes.data() + addr; }
        void ReadBlockUnsafe(GPUVAddr addr, void* target, size_t size) const {
            std::memcpy(target, GetPointer(addr), size);
        }
    } memory;
    VideoCommon::DescriptorTable<u32> table;
    table.Refresh(base, 4);
    REQUIRE(table.Read(memory, 0).second);
    REQUIRE(table.Read(memory, 1).second);
    REQUIRE(table.Read(memory, 3).second);
    VideoCommon::DescriptorTable<u32>::Snapshot snapshot;
    const auto capture = [&] {
        std::array indices{3U, 0U, 1U, 0U};
        table.CaptureSnapshot(indices, snapshot);
    };
    capture();
    REQUIRE(table.MatchesSnapshot(memory, snapshot));

    memory.bytes[base + 2 * sizeof(u32)] = 1;
    CHECK(table.MatchesSnapshot(memory, snapshot));
    memory.bytes[page_size] = 1;
    CHECK_FALSE(table.MatchesSnapshot(memory, snapshot));
    REQUIRE(table.Read(memory, 0).second);
    CHECK_FALSE(table.MatchesSnapshot(memory, snapshot));
    capture();
    CHECK(table.MatchesSnapshot(memory, snapshot));
    table.Retry(1);
    capture();
    CHECK_FALSE(table.MatchesSnapshot(memory, snapshot));
}

struct TestBufferType {};

struct TestAsyncBuffer {
    std::span<u8> mapped_span;
    size_t offset{};
    TestBufferType buffer{};
};

struct TestImage;

struct TestRuntime {
    std::function<void(std::span<const u8>, std::span<const VideoCommon::BufferImageCopy>)>
        inspect_upload;

    TestAsyncBuffer DownloadStagingBuffer(size_t size, bool deferred = false) {
        REQUIRE((deferred || immediate_downloads));
        ++downloads;
        download_bytes += size;
        if (separate_downloads) {
            // Several held at once (the collector's write-back batch): one buffer each, as many
            // as max_reserved allows, as a staging pool out of memory would.
            if (reserved_downloads >= max_reserved) {
                throw std::runtime_error("no memory for a staging buffer");
            }
            ++reserved_downloads;
            return {download_buffers.emplace_back(size)};
        }
        staging.assign(download_staging_offset + size, download_staging_fill);
        return {staging, download_staging_offset};
    }
    void FreeDeferredStagingBuffer(TestAsyncBuffer&) {
        if (separate_downloads) {
            REQUIRE(reserved_downloads > 0);
            --reserved_downloads;
        }
        staging.clear();
        freed_staging_tick = CurrentTick();
    }
    TestAsyncBuffer UploadStagingBuffer(size_t size, bool deferred = false) {
        // Only the uploads' own tests stage at once, and the ones that allow CPU uploads.
        REQUIRE((deferred || immediate_staging || allow_cpu_uploads));
        if (staging_throws) {
            // As staging that could not be had.
            throw std::bad_alloc{};
        }
        staging.resize(size);
        return {staging};
    }
    void AccelerateImageUpload(auto& image, const TestAsyncBuffer&,
                               std::span<const VideoCommon::SwizzleParameters>, u32, u32) {
        ++unswizzle_uploads;
        uploaded.push_back(image.gpu_addr);
    }
    void InsertUploadMemoryBarrier() {}
    // UploadLayers uploads only with this (the CompactLayers path).
    void AccelerateImageUploadLayers(TestImage&, const TestAsyncBuffer&,
                                     std::span<const VideoCommon::SwizzleParameters>,
                                     std::span<const u32>) {}
    // A pooled image whose first use defines none of it (LeaveWithoutContents).
    template <class I>
    void TransitionImageLayout(I&) {
        ++transitions;
    }
    template <class I>
    VideoCommon::RecycledFill DefineRecycledContents(I&, bool may_allocate) {
        ++defined_calls;
        defined_may_allocate = may_allocate;
        if (define_throws) {
            throw std::bad_alloc{};
        }
        return defines ? VideoCommon::RecycledFill::Zeroed : VideoCommon::RecycledFill::Left;
    }
    bool immediate_staging{};
    bool immediate_downloads{};
    bool staging_throws{};
    u32 transitions{};
    u32 defined_calls{};
    bool defined_may_allocate{};
    bool defines = true;
    bool define_throws{};
    bool CanUploadMSAA() const {
        return true;
    }
    bool CanReportMemoryUsage() const { return true; }
    u64 GetDeviceMemoryUsage() const { return 0; }
    void TickFrame() {}
    u64 CurrentTick() const { return current_tick; }
    bool IsFree(u64 tick) const { return completed_tick >= tick; }
    void FlushDeferredClear() {}
    void Finish() {
        if (!allow_finish) {
            FAIL("A texture lookup must not wait for the GPU");
        }
        ++finishes;
        if (immediate_downloads) {
            completed_tick = current_tick;
        }
    }

    bool HasBrokenTextureViewFormats() const {
        return false;
    }
    bool HasNativeBgr() const {
        return false;
    }
    // Reached by UpdateRenderTargets' paths; none of these tests copies or converts images.
    bool CutsAttachmentlessRenderArea() const noexcept {
        return false;
    }
    // TransitionImageLayout and CanUploadMSAA are the pool's, above.
    void CopyImage(auto&, auto&, auto) {
        FAIL("Unexpected image copy");
    }
    void CopyImageMSAA(auto&, auto&, auto) {
        FAIL("Unexpected multisampled image copy");
    }
    bool ShouldReinterpret(auto&, auto&) {
        return false;
    }
    void ReinterpretImage(auto&, auto&, auto) {
        FAIL("Unexpected image reinterpretation");
    }
    void ConvertImage(auto*, auto&, auto&) {
        FAIL("Unexpected image conversion");
    }
    std::vector<u8> staging;
    u8 download_staging_fill{};
    size_t download_staging_offset{};
    u64 current_tick{1};
    u64 completed_tick{};
    u64 freed_staging_tick{};
    u32 downloads{};
    size_t download_bytes{};
    u32 unswizzle_uploads{};
    /// Every image uploaded, by address. A CPU decode upload fails the test unless
    /// allow_cpu_uploads is set.
    std::vector<GPUVAddr> uploaded;
    bool allow_cpu_uploads{};
    /// The collector's tests: it may wait for the GPU (counted), and its downloads get their own
    /// buffers.
    bool allow_finish{};
    u32 finishes{};
    bool separate_downloads{};
    std::deque<std::vector<u8>> download_buffers;
    size_t reserved_downloads{};
    size_t max_reserved{std::numeric_limits<size_t>::max()};
};

// Makes TestImage::UploadMemory throw bad_alloc (the upload's out-of-memory catches).
bool g_upload_throws = false;

struct TestImage : VideoCommon::ImageBase {
    TestImage(TestRuntime& runtime_, const VideoCommon::ImageInfo& image_info, GPUVAddr gpu_address,
              DAddr cpu_address)
        : ImageBase{image_info, gpu_address, cpu_address}, runtime{&runtime_} {}
    explicit TestImage(const VideoCommon::NullImageParams& params) : ImageBase{params} {}
    TestImage(TestImage&&) = default;
    TestImage& operator=(TestImage&&) = default;
    void DownloadMemory(const TestAsyncBuffer& map,
                        std::span<const VideoCommon::BufferImageCopy>) {
        auto dest = map.mapped_span.subspan(map.offset);
        REQUIRE(dest.size() >= gpu_bytes.size());
        std::ranges::copy(gpu_bytes, dest.begin());
    }
    void DownloadMemory(std::span<TestBufferType> buffers, std::span<size_t> offsets,
                        std::span<const VideoCommon::BufferImageCopy> copies) {
        REQUIRE(buffers.size() == 2);
        REQUIRE(offsets.size() == 2);
        const size_t bpp = VideoCore::Surface::BytesPerBlock(info.format);
        REQUIRE(bpp != 0);
        for (const auto& copy : copies) {
            const size_t row_bytes = size_t{copy.image_extent.width} * bpp;
            const size_t row_pitch =
                (copy.buffer_row_length != 0 ? size_t{copy.buffer_row_length}
                                             : size_t{copy.image_extent.width}) *
                bpp;
            for (u32 y = 0; y < copy.image_extent.height; ++y) {
                const size_t src_off = static_cast<size_t>(y) * row_bytes;
                const size_t dst_off =
                    offsets[1] + copy.buffer_offset + static_cast<size_t>(y) * row_pitch;
                REQUIRE(src_off + row_bytes <= gpu_bytes.size());
                REQUIRE(dst_off + row_bytes <= runtime->staging.size());
                std::memcpy(runtime->staging.data() + dst_off, gpu_bytes.data() + src_off,
                            row_bytes);
            }
        }
    }
    void UploadMemory(const TestAsyncBuffer& map,
                      std::span<const VideoCommon::BufferImageCopy> copies) {
        if (g_upload_throws) {
            // As an upload whose conversion or staging could not allocate.
            throw std::bad_alloc{};
        }
        if (runtime == nullptr || !runtime->allow_cpu_uploads) {
            FAIL("Unexpected CPU decode upload");
        }
        if (runtime->inspect_upload) {
            runtime->inspect_upload(map.mapped_span, copies);
        }
        if (True(flags & VideoCommon::ImageFlagBits::SparseTiles)) {
            constexpr u32 bytes_per_texel = 4;
            gpu_bytes.resize(info.size.width * info.size.height * bytes_per_texel);
            for (const auto& copy : copies) {
                for (u32 y = 0; y < copy.image_extent.height; ++y) {
                    const auto src =
                        copy.buffer_offset + y * copy.buffer_row_length * bytes_per_texel;
                    const auto dst =
                        ((copy.image_offset.y + y) * info.size.width + copy.image_offset.x) *
                        bytes_per_texel;
                    std::ranges::copy(
                        map.mapped_span.subspan(src, copy.image_extent.width * bytes_per_texel),
                        gpu_bytes.begin() + dst);
                }
            }
        }
        runtime->uploaded.push_back(gpu_addr);
    }
    bool BindTiles(std::span<const VideoCommon::LevelRect>) {
        ++tile_bind_attempts;
        return !std::exchange(refuse_next_tile_bind, false);
    }
    bool BackTilesWhole() {
        if (!BindTiles({})) {
            return false;
        }
        shares_zero_tile = false;
        std::ranges::fill(gpu_bytes, 0);
        return true;
    }
    bool SparseTilesShareZeroBlock() const {
        return shares_zero_tile;
    }
    u32 SparseTileWidth() const {
        return 16;
    }
    u32 SparseTileHeight() const {
        return 8;
    }
    s32 SparseTailLevel() const {
        return info.resources.levels;
    }
    bool ScaleUp(bool = false) {
        return false;
    }
    bool ScaleDown(bool = false) {
        return false;
    }
    bool CanPackDepthStencil() const noexcept {
        if (!can_pack_depth_stencil || info.num_samples > 1) {
            return false;
        }
        return info.format == VideoCore::Surface::PixelFormat::D24_UNORM_S8_UINT ||
               info.format == VideoCore::Surface::PixelFormat::S8_UINT_D24_UNORM;
    }
    TestRuntime* runtime{};
    u64 allocation_tick{};
    std::vector<u8> gpu_bytes;
    std::shared_ptr<int> lifetime;
    u32 tile_bind_attempts{};
    bool refuse_next_tile_bind{};
    bool shares_zero_tile{};
    bool can_pack_depth_stencil = true;
};

struct TestImageView : VideoCommon::ImageViewBase {
    TestImageView(TestRuntime&, const VideoCommon::ImageViewInfo& info, VideoCommon::ImageId id,
                  TestImage& image, const Common::SlotVector<TestImage>&)
        : ImageViewBase{info, image.info, id, image.gpu_addr} {}
    TestImageView(TestRuntime&, const VideoCommon::ImageInfo& info,
                  const VideoCommon::ImageViewInfo& view_info, GPUVAddr addr)
        : ImageViewBase{info, view_info, addr} {}
    TestImageView(TestRuntime&, const VideoCommon::ImageInfo& info,
                  const VideoCommon::ImageViewInfo& view_info)
        : ImageViewBase{info, view_info, 0} {}
    TestImageView(TestRuntime&, const VideoCommon::NullImageViewParams& params)
        : ImageViewBase{params} {}
    TestImageView(TestImageView&&) = default;
    TestImageView& operator=(TestImageView&&) = default;
};

struct TestSampler {
    TestSampler(TestRuntime&, const Tegra::Texture::TSCEntry&) {}
};

struct TestImageAlloc {
    std::vector<VideoCommon::ImageId> images;
};

struct TestFramebuffer {
    TestFramebuffer() = default;
    TestFramebuffer(TestRuntime&, auto, auto, auto) {
        FAIL("Unexpected framebuffer");
    }
};

struct Policy {
    using Runtime = TestRuntime;
    using Image = TestImage;
    using ImageAlloc = TestImageAlloc;
    using ImageView = TestImageView;
    using Sampler = TestSampler;
    using Framebuffer = TestFramebuffer;
    using AsyncBuffer = TestAsyncBuffer;
    using BufferType = TestBufferType;
    static constexpr bool ENABLE_VALIDATION = false;
    static constexpr bool FRAMEBUFFER_BLITS = false;
    static constexpr bool HAS_EMULATED_COPIES = false;
    static constexpr bool HAS_DEVICE_MEMORY_INFO = false;
    static constexpr bool IMPLEMENTS_ASYNC_DOWNLOADS = true;
    static constexpr bool HAS_MSAA_DOWNLOADS = false;
};

template <bool Enabled>
struct LayerUploadPolicy : Policy {
    struct Runtime : TestRuntime {
        void AccelerateImageUploadLayers();
    };
};

// TestRuntime has the layer path (lichii#1955's CompactLayers tests); this one hides it, like a
// runtime without it.
struct NoLayerUploadPolicy : Policy {
    struct Runtime : TestRuntime {
    private:
        using TestRuntime::AccelerateImageUploadLayers;
    };
};

using Cache = VideoCommon::TextureCache<Policy>;

VideoCommon::ImageInfo MakeInfo() {
    VideoCommon::ImageInfo info{};
    info.type = VideoCommon::ImageType::e2D;
    info.format = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM;
    info.size = {64, 64, 1};
    info.resources = {1, 1};
    info.block = {0, 0, 0};
    info.num_samples = 1;
    return info;
}

} // namespace

namespace VideoCommon {

struct TextureCacheTestAccess {
    template <class C>
    static u64 GuestSizeKey(GPUVAddr gpu_addr, const ImageInfo& info) {
        return C::GuestSizeKey(gpu_addr, info);
    }
    template <class C>
    static bool TryUnmap(C& cache, size_t as_id, GPUVAddr addr, u64 size, bool can_download) {
        return cache.TryUnmapGPUMemory(as_id, addr, size, can_download);
    }
    template <class C, class I>
    static void UploadLayer(C& cache, I& image, u32 layer) {
        cache.UploadLayers(image, std::array{layer});
    }

    template <class C>
    static constexpr auto FirstRecycledCase() {
        return C::RecycledCase::StaleSkip;
    }
    template <class C>
    static void LeaveWithoutContents(C& cache, ImageId id, bool recycled, bool may_allocate) {
        cache.LeaveWithoutContents(cache.slot_images[id], recycled, C::RecycledCase::StaleSkip,
                                   may_allocate);
    }
    template <class C>
    static u64 RecycledDefined(const C& cache) {
        return cache.tc_recycled_defined[static_cast<size_t>(C::RecycledCase::StaleSkip)];
    }
    template <class C>
    static u64 RecycledLeft(const C& cache) {
        return cache.tc_recycled_left;
    }
    template <class C>
    static u64 RecycledDefinedIn(const C& cache, typename C::RecycledCase what) {
        return cache.tc_recycled_defined[static_cast<size_t>(what)];
    }
    template <class C>
    static void RefreshContents(C& cache, ImageId id) {
        cache.RefreshContents(cache.slot_images[id], id);
    }
    template <class C>
    static void MarkStale(C& cache, DAddr addr, u64 size) {
        cache.stale_pages.Mark(addr, size, [](DAddr, u64) {});
    }
    template <class C>
    static bool IsStale(const C& cache, DAddr addr, u64 size) {
        return cache.stale_pages.IsAll(addr, size);
    }
    template <class C>
    static void BackOffUploads(C& cache) {
        cache.host_oom_retry_frame = cache.frame_tick + 100;
    }
    template <class P>
    static bool UploadsByLayer(const ImageBase& image) {
        return TextureCache<P>::UploadsByLayer(image);
    }
    template <class C, class F>
    static void ForEachSparseSegment(C& cache, ImageBase& image, F&& func) {
        cache.ForEachSparseSegment(image, std::forward<F>(func));
    }
    template <class C>
    static ImageId Insert(C& cache, const ImageInfo& info, GPUVAddr gpu_addr, DAddr cpu_addr) {
        const auto id = cache.slot_images.insert(cache.runtime, info, gpu_addr, cpu_addr);
        cache.RegisterImage(id);
        return id;
    }
    template <class C>
    static ImageId Find(C& cache, const ImageInfo& info, GPUVAddr gpu_addr) {
        bool retry = false;
        return cache.FindImage(info, gpu_addr, RelaxedOptions{}, &retry);
    }
    template <class C>
    static ImageId ImageForView(C& cache, const TICEntry& tic) {
        bool retry = false;
        const auto view = cache.CreateImageView(tic, retry);
        return view ? cache.slot_image_views[view].image_id : ImageId{};
    }
    template <class C>
    static ImageId FindOrInsert(C& cache, const ImageInfo& info, GPUVAddr gpu_addr, bool& retry) {
        return cache.FindOrInsertImage(info, gpu_addr, RelaxedOptions{}, &retry);
    }
    template <class C>
    static void WriteGpu(C& cache, ImageId id, std::vector<u8> bytes) {
        auto& image = cache.slot_images[id];
        image.gpu_bytes = std::move(bytes);
        image.flags &= ~ImageFlagBits::CpuModified;
        cache.MarkModification(image);
    }
    /// The images registered over [addr, addr + size).
    template <class C>
    static size_t ImagesIn(C& cache, DAddr addr, size_t size) {
        size_t count = 0;
        cache.ForEachImageInRegion(addr, size, [&count](ImageId, ImageBase&) {
            ++count;
            return false;
        });
        return count;
    }
    /// One collector run as if device memory had run out, past the eviction age of every image.
    template <class C>
    static void CollectOutOfMemory(C& cache) {
        cache.frame_tick += 1000;
        cache.RunGarbageCollector(true, false);
    }
    template <class C>
    static void PollWritebacks(C& cache) {
        cache.FinishAsyncOverlapDownloads(false);
    }
    template <class C>
    static ImageId CallDmaImageId(C& cache, const Tegra::DMA::ImageOperand& operand,
                                  const Tegra::DMA::ImageCopy& copy_info,
                                  const Tegra::DMA::BufferOperand& buffer_operand,
                                  bool is_upload) {
        return cache.DmaImageId(operand, copy_info, buffer_operand, is_upload);
    }
    template <class C>
    static bool IsDmaDownloaded(const C& cache, ImageId id) {
        return cache.slot_images[id].info.dma_downloaded;
    }
    template <class C>
    static const ImageInfo& Info(C& cache, ImageId id) {
        return cache.slot_images[id].info;
    }
    template <class C>
    static void CacheLutView(C& cache, ImageId id, const Tegra::Texture::TICEntry& tic) {
        auto& channel = *cache.channel_state;
        auto& image = cache.slot_images[id];
        const auto view = cache.FindOrEmplaceImageView(id, ImageViewInfo{tic, 0});
        image.xenoblade_gob_view = true;
        channel.image_views.emplace(tic, view);
        cache.image_view_descriptors[view].emplace_back(cache.current_channel_id, tic);
    }
    template <class C>
    static bool HasCachedView(C& cache, const Tegra::Texture::TICEntry& tic) {
        return cache.channel_state->image_views.contains(tic);
    }
    template <class C>
    static auto& ImageTable(C& cache) {
        return cache.channel_state->graphics_image_table;
    }
    template <class C>
    static auto& SamplerTable(C& cache) {
        return cache.channel_state->graphics_sampler_table;
    }
    template <class C>
    static u64 DescriptorRevision(C& cache) {
        return cache.channel_state->graphics_image_table.changes;
    }
    template <class C>
    static void LinkOverlap(C& cache, ImageId left, ImageId right) {
        cache.slot_images[left].overlapping_images.push_back(right);
        cache.slot_images[right].overlapping_images.push_back(left);
    }
    template <class C>
    static void Delete(C& cache, ImageId id) {
        const auto alloc = cache.slot_image_allocs.insert();
        cache.image_allocs_table.emplace(cache.slot_images[id].gpu_addr, alloc);
        cache.slot_image_allocs[alloc].images.push_back(id);
        cache.UnregisterImage(id);
        cache.DeleteImage(id);
    }
    template <class C>
    static auto& Image(C& cache, ImageId id) {
        return cache.slot_images[id];
    }
    template <class C>
    static void PrepareRead(C& cache, ImageId id) {
        cache.PrepareImage(id, false, false);
    }
    template <class C>
    static void PrepareWrite(C& cache, ImageId id) {
        cache.PrepareImage(id, true, false);
    }
    template <class C>
    static void ScheduleDecode(C& cache, ImageId id, size_t bytes) {
        cache.slot_images[id].flags |= ImageFlagBits::IsDecoding;
        cache.slot_images[id].flags &= ~ImageFlagBits::CpuModified;
        auto decode = std::make_unique<AsyncDecodeContext>();
        decode->image_id = id;
        auto* context = decode.get();
        cache.async_decodes.push_back(std::move(decode));
        cache.ScheduleAsyncDecode(context, bytes, {}, cache.slot_images[id].info, {});
    }
    template <class C>
    static void QueueDecode(C& cache, ImageId id) {
        auto& image = cache.slot_images[id];
        image.flags &= ~ImageFlagBits::CpuModified;
        image.flags |= ImageFlagBits::Converted | ImageFlagBits::ZeroFilled;
        cache.QueueAsyncDecode(image, id);
    }
    template <class C>
    static void BlockDecoder(C& cache, std::latch& release) {
        cache.texture_decode_worker.QueueWork([&release] { release.wait(); });
    }
    template <class C>
    static void WaitForDecodes(C& cache) {
        cache.texture_decode_worker.WaitForRequests();
    }
    template <class C>
    static void ApplyDecodes(C& cache) {
        cache.TickAsyncDecode();
        CHECK(cache.async_decodes.empty());
    }
    template <class C>
    static ImageViewId View(C& cache, ImageId id, ImageViewType type = ImageViewType::e2D) {
        const auto& info = cache.slot_images[id].info;
        return cache.FindOrEmplaceImageView(id, ImageViewInfo{type, info.format});
    }
    template <class C>
    static auto& Regs(C& cache) {
        return cache.maxwell3d->regs;
    }
    /// Binds these targets as they are (no lookup from the registers), then runs a clear's
    /// UpdateRenderTargets.
    template <class C>
    static void ClearBound(C& cache, const std::array<ImageViewId, NUM_RT>& colors,
                           ImageViewId depth) {
        cache.render_targets.color_buffer_ids = colors;
        cache.render_targets.depth_buffer_id = depth;
        cache.maxwell3d->dirty.flags[Dirty::RenderTargets] = false;
        cache.UpdateRenderTargets(true, 1);
    }
    template <class C>
    static void QueueDownload(C& cache, ImageId id) {
        cache.uncommitted_downloads.push_back({.is_swizzle = true, .object_id = id});
    }
    template <class C>
    static void QueueUnswizzle(C& cache, ImageId id) {
        cache.QueueAsyncUnswizzle(cache.slot_images[id], id);
    }
    template <class C>
    static void ProcessOneUnswizzleSlice(C& cache) {
        cache.swizzle_chunk_size = 512;
        cache.swizzle_slices_per_batch = 1;
        cache.TickAsyncUnswizzle();
    }
    template <class C>
    static std::vector<ImageId> QueuedUnswizzles(const C& cache) {
        std::vector<ImageId> ids;
        for (const auto& task : cache.unswizzle_queue) {
            ids.push_back(task.image_id);
        }
        return ids;
    }
};

} // namespace VideoCommon

namespace {

using Access = VideoCommon::TextureCacheTestAccess;

struct Fixture {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    TestRuntime runtime;
    std::unique_ptr<Cache> cache;
    std::unique_ptr<Kernel::KProcess> process;
    Core::Asid asid{};
    std::shared_ptr<Tegra::MemoryManager> memory;
    Tegra::Control::ChannelState state{0};
    u8* bytes{};
    u32 mapped_size;

    explicit Fixture(u32 size = 0x40000) : mapped_size{size} {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(size > 0x40000 ? 27 : 24, 12);
        bytes = physical.GetPointerFromRaw<u8>(0x10000);
        std::memset(bytes, 0, size);
        for (u64 page = 0; page < size / 0x1000; ++page) {
            table.entries.GetAndFault(0x10 + page)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(bytes) - 0x10000);
        }
        process->GetMemory().SetCurrentPageTable(*process);
        asid = device.RegisterProcess(&process->GetMemory());
        device.BindInterface(&rasterizer);
        device.Map(0x10000, 0x10000, size, asid);
        memory = std::make_shared<Tegra::MemoryManager>(system, device, 32, 1ULL << 31, 16);
        memory->BindRasterizer(&rasterizer);
        memory->EnableNativeTiling();
        memory->Map(0x100000, 0x10000, 0x10000, Tegra::PTEKind::PITCH, true);
        state.memory_manager = memory.get();
        state.payload.emplace(system, *memory, state);
        cache = std::make_unique<Cache>(runtime, device);
        cache->CreateChannel(state);
        cache->BindToChannel(0);
    }
    ~Fixture() {
        cache.reset();
        memory.reset();
        device.Unmap(0x10000, mapped_size);
        device.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }
};

struct RemapRasterizer final : NullRasterizer {
    explicit RemapRasterizer(Cache& cache_) : cache{cache_} {}
    void ModifyGPUMemory(size_t as_id, GPUVAddr addr, u64 size) override {
        if (!Access::TryUnmap(cache, as_id, addr, size, false)) {
            ++handoffs;
            REQUIRE(Access::TryUnmap(cache, as_id, addr, size, true));
        }
    }
    void UnmapMemory(DAddr addr, u64 size) override {
        cache.UnmapMemory(addr, size);
    }
    Cache& cache;
    u32 handoffs{};
};

} // namespace

TEST_CASE("Partial GMMU remaps preserve GPU-written texture tiles",
          "[video_core][texture_cache][memory_manager][tile_remap]") {
    using namespace VideoCommon;
    const bool big = GENERATE(false, true);
    CAPTURE(big);
    constexpr u32 tile = 0x10000;
    constexpr GPUVAddr base = 0x200000;
    constexpr DAddr old = 0x10000;
    DAddr replacement = old + 3 * tile;
    Fixture f{5 * tile};
    RemapRasterizer rasterizer{*f.cache};
    f.memory->BindRasterizer(&rasterizer);
    f.runtime.immediate_downloads = true;
    f.runtime.allow_finish = true;
    f.runtime.allow_cpu_uploads = true;
    f.memory->Map(base, old, 3 * tile, Tegra::PTEKind::PITCH, big);
    auto info = MakeInfo();
    info.size = {128, 384, 1};
    info.native_tiling = true;
    REQUIRE(CalculateGuestSizeInBytes(info) == 3 * tile);
    bool unmap = false;
    bool written = true;
    bool pending = false;
    bool committed = false;
    bool guest_write = false;
    bool whole = false;
    u32 last = 2 * tile;
    SECTION("Replace a mapped tile") {}
    SECTION("Only the middle tile changes in a contiguous mapping request") {
        f.memory->Map(base + tile, replacement, tile, Tegra::PTEKind::PITCH, big);
        replacement = old + tile;
    }
    SECTION("Fill a reserved tile") {
        f.memory->MapSparse(base + tile, tile, big);
        info.is_sparse = true;
    }
    SECTION("Remove a tile") {
        unmap = true;
    }
    SECTION("A disjoint last tile is not adjacent in device memory") {
        last = 4 * tile;
        f.memory->Map(base + 2 * tile, old + last, tile, Tegra::PTEKind::PITCH, big);
    }
    SECTION("Read-only textures need no download") {
        written = false;
    }
    SECTION("Replacing the whole texture needs no download") {
        whole = true;
    }
    SECTION("An in-flight overlap write-back lands before the remap") {
        pending = true;
    }
    SECTION("A committed fence snapshot cannot write through a new mapping") {
        committed = true;
        f.runtime.separate_downloads = true;
    }
    SECTION("A collected guest write in an unchanged tile is newer than the download") {
        guest_write = true;
    }
    SECTION("A collected guest write survives landing an in-flight overlap") {
        pending = true;
        guest_write = true;
    }
    std::fill_n(f.bytes + (replacement - old), tile, 0xa7);
    auto& cache = *f.cache;
    bool retry = false;
    const auto id = Access::FindOrInsert(cache, info, base, retry);
    REQUIRE(id);
    Access::PrepareRead(cache, id);
    if (written) {
        Access::WriteGpu(cache, id, std::vector<u8>(3 * tile, 0x5a));
    }
    f.memory->Map(base, old, tile, Tegra::PTEKind::PITCH, big);
    CHECK(f.runtime.downloads == 0);
    CHECK(rasterizer.handoffs == 0);
    if (committed) {
        Access::QueueDownload(cache, id);
        cache.CommitAsyncFlushes();
        REQUIRE(f.runtime.downloads == 1);
    }
    if (whole) {
        f.memory->MapSparse(base, 3 * tile, big);
        CHECK(f.runtime.downloads == 0);
        CHECK(f.runtime.download_bytes == 0);
        CHECK(f.runtime.finishes == 0);
        CHECK(rasterizer.handoffs == 0);
        CHECK_FALSE(Access::Find(cache, info, base));
        return;
    }
    if (pending) {
        auto gob = info;
        gob.format = PixelFormat::BC7_UNORM;
        gob.native_tiling = false;
        gob.maxwell_gob_layout = true;
        Access::Insert(cache, gob, base, old);
        REQUIRE_FALSE(Access::Find(cache, gob, base));
        REQUIRE(f.runtime.downloads == 1);
    }
    if (guest_write) {
        f.bytes[42] = 0xb1;
        cache.SetPendingCpuWrites([](const auto& visit) { visit(old + 42, 1); });
    }
    if (unmap) {
        f.memory->Unmap(base + tile, tile);
        CHECK_FALSE(f.memory->GpuToCpuAddress(base + tile));
    }
    if (replacement == old + tile) {
        f.memory->Map(base, old, 3 * tile, Tegra::PTEKind::PITCH, big);
    } else {
        f.memory->Map(base + tile, replacement, tile, Tegra::PTEKind::PITCH, big);
    }
    if (committed) {
        cache.PopAsyncFlushes();
    }
    const auto filled = [&](u32 offset, u8 value) {
        return std::all_of(f.bytes + offset, f.bytes + offset + tile,
                           [value](u8 byte) { return byte == value; });
    };
    if (guest_write) {
        CHECK(f.bytes[42] == 0xb1);
        CHECK(std::count(f.bytes, f.bytes + tile, 0x5a) == tile - 1);
    } else {
        CHECK(filled(0, written ? 0x5a : 0));
    }
    CHECK(filled(last, written ? 0x5a : 0));
    CHECK(filled(replacement - old, 0xa7));
    if (last != 2 * tile) {
        CHECK(filled(2 * tile, 0));
    }
    CHECK(f.runtime.downloads == (written ? 1u : 0u) + (committed ? 1u : 0u));
    CHECK(f.runtime.download_bytes == 3 * tile * f.runtime.downloads);
    CHECK(f.runtime.finishes == (written ? 1 : 0));
    CHECK(rasterizer.handoffs == (written ? 1 : 0));
    REQUIRE_FALSE(Access::Find(cache, info, base));
    bool inspected = false;
    f.runtime.inspect_upload = [&](std::span<const u8> data, auto) {
        inspected = true;
        REQUIRE(data.size() == 3 * tile);
        CHECK(std::ranges::count(data, 0xa7) == tile);
        CHECK(std::ranges::count(data, written ? 0x5a : 0) == 2 * tile - guest_write);
    };
    const auto uploads = f.runtime.uploaded.size();
    const auto reloaded = Access::FindOrInsert(cache, info, base, retry);
    REQUIRE(reloaded);
    Access::PrepareRead(cache, reloaded);
    CHECK(inspected);
    CHECK(f.runtime.uploaded.size() == uploads + 1);
    const auto bytes = f.runtime.download_bytes;
    f.memory->MapSparse(base + tile, tile, big);
    f.memory->Map(base + tile, replacement, tile, Tegra::PTEKind::PITCH, big);
    CHECK(f.runtime.download_bytes == bytes);
    CHECK(f.runtime.finishes == (written ? 1 : 0));
}

TEST_CASE("A large bound BC6H layer uploads in bounded rows without changing its mip chain",
          "[video_core][texture_cache][sparse_layer_rows]") {
    using VideoCommon::ImageFlagBits;
    auto info = MakeInfo();
    info.size = {8192, 8192, 1};
    info.block = {0, 3, 0};
    info.tile_width_spacing = 4;
    info.is_sparse = true;
    info.format = VideoCore::Surface::PixelFormat::BC6H_UFLOAT;
    info.native_tiling = true;
    info.resources = {12, 68};
    info.layer_stride = VideoCommon::CalculateLayerStride(info);
    constexpr GPUVAddr base = 0x200000;
    constexpr u32 layer = 2;
    constexpr u32 page_size = 0x10000;
    REQUIRE(info.layer_stride == 0x5560000);
    Fixture f{info.layer_stride};
    f.runtime.allow_cpu_uploads = true;
    const GPUVAddr layer_base = base + u64{layer} * info.layer_stride;
    for (u32 i = 0; i < info.layer_stride; i += sizeof(u32)) {
        const u32 word = (i / sizeof(u32)) * 0x9e3779b9U;
        std::memcpy(f.bytes + i, &word, sizeof(word));
    }
    for (u64 off = 0; off < info.layer_stride; off += page_size) {
        f.memory->Map(layer_base + off, 0x10000 + (off ^ page_size), page_size,
                      Tegra::PTEKind::PITCH, true);
    }
    TestImage image{f.runtime, info, base, 0x10000};
    image.flags = ImageFlagBits::StreamedLayers;
    std::vector<u8> reference;
    f.runtime.inspect_upload = [&](std::span<const u8> bytes, auto copies) {
        REQUIRE(copies.size() == 12);
        reference.assign(bytes.begin(), bytes.end());
    };
    Access::UploadLayer(*f.cache, image, layer);
    REQUIRE(reference.size() == 89478480);

    image.flags |= ImageFlagBits::SparseLayers | ImageFlagBits::Unbacked;
    f.memory->Unmap(layer_base, page_size);
    f.memory->Map(layer_base, 0x10000, page_size, Tegra::PTEKind::PITCH, true);
    bool caught_wrong_page = false;
    f.runtime.inspect_upload = [&](std::span<const u8> bytes, auto copies) {
        if (copies.front().image_offset.y == 0 && copies.front().image_subresource.base_level == 0) {
            caught_wrong_page = std::memcmp(bytes.data(), reference.data(), 16) != 0;
        }
    };
    Access::UploadLayer(*f.cache, image, layer);
    REQUIRE(caught_wrong_page);
    f.memory->Unmap(layer_base, page_size);
    f.memory->Map(layer_base, 0x20000, page_size, Tegra::PTEKind::PITCH, true);
    size_t consumed = 0;
    s32 level = 0;
    u32 y = 0;
    f.runtime.inspect_upload = [&](std::span<const u8> bytes, auto copies) {
        REQUIRE(bytes.size() <= 32 * 1024 * 1024);
        for (const auto& copy : copies) {
            REQUIRE(copy.image_subresource.base_layer == static_cast<s32>(layer));
            REQUIRE(copy.image_subresource.num_layers == 1);
            REQUIRE(copy.image_subresource.base_level == level);
            REQUIRE(level < info.resources.levels);
            const u32 width = info.size.width >> level;
            REQUIRE(copy.image_offset.x == 0);
            REQUIRE(copy.image_offset.y == static_cast<s32>(y));
            REQUIRE(copy.image_extent.width == width);
            const size_t row_bytes = (width / 4) * 16;
            for (u32 row = 0; row < copy.image_extent.height / 4; ++row) {
                const size_t offset = copy.buffer_offset + row * (copy.buffer_row_length / 4) * 16;
                REQUIRE(offset + row_bytes <= bytes.size());
                REQUIRE(consumed + row_bytes <= reference.size());
                REQUIRE(std::memcmp(bytes.data() + offset, reference.data() + consumed,
                                    row_bytes) == 0);
                consumed += row_bytes;
            }
            y += copy.image_extent.height;
            if (y == width) {
                y = 0;
                ++level;
            }
        }
    };
    Access::UploadLayer(*f.cache, image, layer);
    CHECK(level == info.resources.levels);
    CHECK(consumed == reference.size());
}

TEST_CASE("A refused sparse tile bind leaves the upload pending for read-only preparation",
          "[video_core][texture_cache][sparse_tile_retry]") {
    using VideoCommon::ImageFlagBits;
    constexpr GPUVAddr gpu_addr = 0x100000;
    constexpr DAddr cpu_addr = 0x10000;
    constexpr size_t gob_bytes = 512;
    Fixture f;
    auto& cache = *f.cache;
    auto info = MakeInfo();
    info.size = {32, 8, 1};
    f.runtime.allow_cpu_uploads = true;
    const auto id = Access::Insert(cache, info, gpu_addr, cpu_addr);
    auto& image = Access::Image(cache, id);
    image.flags |= ImageFlagBits::SparseTiles | ImageFlagBits::Unbacked;
    cache.MarkStorageWrite(Access::View(cache, id));
    REQUIRE(image.storage_written_levels == 1);
    bool write_second_tile = false;
    bool discover_all = false;
    SECTION("The next prepare retries without a guest write") {}
    SECTION("A disjoint guest write does not replace the pending range") {
        write_second_tile = true;
    }
    SECTION("Full discovery reruns instead of saving the first discovery's ranges") {
        discover_all = true;
        write_second_tile = true;
    }
    if (discover_all) {
        Tegra::Nx2SparseRegionCreated(gpu_addr, image.guest_size_bytes, gob_bytes);
    } else {
        image.flags &= ~ImageFlagBits::CpuModified;
    }
    SCOPE_EXIT {
        if (discover_all) {
            Tegra::Nx2SparseRegionDestroyed(gpu_addr);
        }
    };
    const auto write = [&](size_t tile, u8 value) {
        const size_t offset = tile * gob_bytes;
        f.bytes[offset] = value;
        if (discover_all) {
            Tegra::Nx2SparseBlockWritten(gpu_addr, tile);
        }
        cache.WriteMemory(cpu_addr + offset, 1);
    };
    write(0, 0x11);
    image.refuse_next_tile_bind = true;
    Access::PrepareRead(cache, id);
    REQUIRE(image.tile_bind_attempts == 1);
    CHECK(f.runtime.uploaded.empty());
    CHECK(True(image.flags & ImageFlagBits::CpuModified));
    CHECK(image.load_tick == 0);
    CHECK(image.storage_written_levels == 1);
    if (discover_all) {
        CHECK(image.dirty_ranges.empty());
    } else {
        CHECK(image.dirty_ranges == std::vector<std::pair<u64, u64>>{{0, 1}});
    }

    if (write_second_tile) {
        write(1, 0x22);
    }
    Access::PrepareRead(cache, id);
    CHECK(image.tile_bind_attempts == 2);
    CHECK_FALSE(True(image.flags & ImageFlagBits::CpuModified));
    CHECK(image.dirty_ranges.empty());
    CHECK(image.load_tick == 1);
    CHECK(image.storage_written_levels == 0);
    REQUIRE(f.runtime.uploaded == std::vector<GPUVAddr>{gpu_addr});
    CHECK(image.gpu_bytes.at(0) == 0x11);
    CHECK(image.gpu_bytes.at(16 * 4) == (write_second_tile ? 0x22 : 0));
}

TEST_CASE("A successful sparse reload while preparing a GPU write consumes the pending upload",
          "[video_core][texture_cache][sparse_tile_retry]") {
    using VideoCommon::ImageFlagBits;
    constexpr GPUVAddr gpu_addr = 0x100000;
    constexpr DAddr cpu_addr = 0x10000;
    constexpr size_t gob_bytes = 512;
    Fixture f;
    auto& cache = *f.cache;
    auto info = MakeInfo();
    info.size = {32, 8, 1};
    f.runtime.allow_cpu_uploads = true;
    const auto id = Access::Insert(cache, info, gpu_addr, cpu_addr);
    auto& image = Access::Image(cache, id);
    image.flags |= ImageFlagBits::SparseTiles | ImageFlagBits::Unbacked;
    image.flags &= ~ImageFlagBits::CpuModified;
    image.shares_zero_tile = true;
    cache.MarkStorageWrite(Access::View(cache, id));
    REQUIRE(image.storage_written_levels == 1);
    Tegra::Nx2SparseRegionCreated(gpu_addr, image.guest_size_bytes, gob_bytes);
    SCOPE_EXIT { Tegra::Nx2SparseRegionDestroyed(gpu_addr); };
    Tegra::Nx2SparseBlockWritten(gpu_addr, 0);
    f.bytes[0] = 0x11;
    cache.WriteMemory(cpu_addr, 1);

    image.refuse_next_tile_bind = true;
    Access::PrepareWrite(cache, id);
    REQUIRE_FALSE(image.shares_zero_tile);
    REQUIRE(image.tile_bind_attempts == 3);
    REQUIRE(f.runtime.uploaded == std::vector<GPUVAddr>{gpu_addr});
    REQUIRE(image.gpu_bytes.at(0) == 0x11);
    CHECK_FALSE(True(image.flags & ImageFlagBits::CpuModified));
    CHECK(True(image.flags & ImageFlagBits::GpuModified));
    CHECK(image.dirty_ranges.empty());
    CHECK(image.load_tick == 1);
    CHECK(image.storage_written_levels == 0);

    image.gpu_bytes.at(0) = 0x33;
    Access::PrepareRead(cache, id);
    CHECK(image.tile_bind_attempts == 3);
    CHECK(f.runtime.uploaded == std::vector<GPUVAddr>{gpu_addr});
    CHECK(image.gpu_bytes.at(0) == 0x33);
}

TEST_CASE("Async texture allocation failure retires without uploading",
          "[video_core][texture_cache][async_decode_oom]") {
    using VideoCommon::ImageFlagBits;
    std::latch release{1};
    Fixture f;
    auto& cache = *f.cache;
    auto info = MakeInfo();
    info.format = VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM;
    info.size = {4, 4, 1};
    f.bytes[0] = 0xFC;
    f.bytes[1] = 0xFD;
    f.runtime.allow_cpu_uploads = true;
    const auto id = Access::Insert(cache, info, 0x100000, 0x10000);
    auto target = id;

    {
        Access::BlockDecoder(cache, release);
        SCOPE_EXIT { release.count_down(); };
        Access::ScheduleDecode(cache, id, std::numeric_limits<size_t>::max());
        SECTION("A later decode for another image still uploads") {
            target = Access::Insert(cache, info, 0x104000, 0x14000);
        }
        SECTION("A newer decode for the same image supersedes the failure") {}
        SECTION("Deletion cancels the failed job before slot reuse") {
            Access::Delete(cache, id);
            REQUIRE(Access::Insert(cache, info, 0x108000, 0x18000) == id);
            target = Access::Insert(cache, info, 0x104000, 0x14000);
            Access::Image(cache, id).flags &= ~ImageFlagBits::CpuModified;
        }
        Access::QueueDecode(cache, target);
    }
    Access::WaitForDecodes(cache);
    Access::ApplyDecodes(cache);
    CHECK(f.runtime.uploaded == std::vector<GPUVAddr>{Access::Image(cache, target).gpu_addr});
    CHECK_FALSE(True(Access::Image(cache, target).flags & ImageFlagBits::IsDecoding));
    CHECK_FALSE(True(Access::Image(cache, target).flags & ImageFlagBits::CpuModified));
    CHECK_FALSE(True(Access::Image(cache, id).flags & ImageFlagBits::IsDecoding));
    const bool retry = target != id && Access::Image(cache, id).gpu_addr == 0x100000;
    CHECK(True(Access::Image(cache, id).flags & ImageFlagBits::CpuModified) == retry);
}

TEST_CASE("A plain texture array uploads only the layers that are dirty",
          "[video_core][texture_cache][layer_upload]") {
    using namespace VideoCommon;
    using Flags = ImageFlagBits;
    auto info = MakeInfo();
    info.format = VideoCore::Surface::PixelFormat::BC7_UNORM;
    info.size = {512, 512, 1};
    info.resources = {1, 128};
    info.layer_stride = CalculateLayerStride(info);
    ImageBase image{NullImageParams{}};
    image.info = info;
    // 512x512 BC7 is 256 KiB a layer, so 128 layers is 32 MiB: the smallest array that takes it.
    image.guest_size_bytes = CalculateGuestSizeInBytes(info);
    REQUIRE(image.guest_size_bytes == 32 * 1024 * 1024);
    const auto uploads_by_layer = Access::UploadsByLayer<LayerUploadPolicy<true>>;
    CHECK(uploads_by_layer(image));
    // A runtime without the layer path never takes it.
    CHECK_FALSE(Access::UploadsByLayer<NoLayerUploadPolicy>(image));

    image.guest_size_bytes = 32 * 1024 * 1024 - 1;
    CHECK_FALSE(uploads_by_layer(image));
    image.guest_size_bytes = CalculateGuestSizeInBytes(info);

    for (Flags excluded : {Flags::Converted, Flags::TrimmedLevels, Flags::NonContiguous,
                           Flags::Rescaled, Flags::Remapped, Flags::Sparse, Flags::Unbacked}) {
        image.flags = excluded;
        INFO(static_cast<u32>(excluded));
        CHECK_FALSE(uploads_by_layer(image));
    }
    image.flags = {};

    auto shape = info;
    shape.num_samples = 2;
    image.info = shape;
    CHECK_FALSE(uploads_by_layer(image));
    shape = info;
    shape.size.depth = 2;
    image.info = shape;
    CHECK_FALSE(uploads_by_layer(image));
    shape = info;
    shape.type = ImageType::e1D;
    image.info = shape;
    CHECK_FALSE(uploads_by_layer(image));
    shape = info;
    shape.resources.layers = 1;
    image.info = shape;
    CHECK_FALSE(uploads_by_layer(image));
    shape = info;
    shape.layer_stride += 256;
    image.info = shape;
    CHECK_FALSE(uploads_by_layer(image));
    image.info = info;

    // The accelerated path keeps its own 64 MiB floor.
    image.flags = Flags::AcceleratedUpload;
    image.guest_size_bytes = 64 * 1024 * 1024 - 1;
    CHECK_FALSE(uploads_by_layer(image));
    image.guest_size_bytes = 64 * 1024 * 1024;
    CHECK(uploads_by_layer(image));
}

TEST_CASE("Async image downloads and the delete tick both hold the image alive",
          "[video_core][texture_cache][image_lifetime]") {
    Fixture f;
    auto& cache = *f.cache;
    const auto id = Access::Insert(cache, MakeInfo(), 0x100000, 0x10000);
    auto& image = Access::Image(cache, id);
    image.lifetime = std::make_shared<int>();
    const std::weak_ptr<int> lifetime = image.lifetime;
    Access::WriteGpu(cache, id, std::vector<u8>(image.unswizzled_size_bytes, 0xA5));
    Access::QueueDownload(cache, id);

    SECTION("An older download can finish before later GPU work") {
        cache.CommitAsyncFlushes();
        f.runtime.current_tick = 2;
        Access::Delete(cache, id);
        REQUIRE(Access::Insert(cache, MakeInfo(), 0x102000, 0x12000) == id);

        f.runtime.completed_tick = 1;
        cache.PopAsyncFlushes();
        cache.TickFrame();
        CHECK(f.bytes[0] == 0xA5);
        CHECK_FALSE(lifetime.expired());

        f.runtime.completed_tick = 2;
        cache.TickFrame();
        CHECK(lifetime.expired());
    }
    SECTION("A newer download can still be uncommitted when the delete tick completes") {
        Access::Delete(cache, id);
        REQUIRE(Access::Insert(cache, MakeInfo(), 0x102000, 0x12000) == id);

        f.runtime.completed_tick = 1;
        f.runtime.current_tick = 2;
        cache.TickFrame();
        REQUIRE_FALSE(lifetime.expired());
        cache.CommitAsyncFlushes();
        f.runtime.completed_tick = 2;
        cache.PopAsyncFlushes();
        CHECK(f.bytes[0] == 0xA5);
        CHECK(lifetime.expired());
    }
}

TEST_CASE("Deleting an image cancels only its queued unswizzle",
          "[video_core][texture_cache][image_lifetime]") {
    Fixture f;
    auto& cache = *f.cache;
    auto info = MakeInfo();
    info.type = VideoCommon::ImageType::e3D;
    info.format = VideoCore::Surface::PixelFormat::BC1_RGBA_UNORM;
    info.size = {32, 32, 8};
    const auto id = Access::Insert(cache, info, 0x100000, 0x10000);
    const auto other = Access::Insert(cache, info, 0x104000, 0x14000);
    Access::QueueUnswizzle(cache, id);
    Access::QueueUnswizzle(cache, other);

    bool initialized = false;
    SECTION("Before processing starts") {}
    SECTION("With deferred staging already in use") {
        f.runtime.current_tick = 4;
        Access::ProcessOneUnswizzleSlice(cache);
        REQUIRE(f.runtime.unswizzle_uploads == 1);
        initialized = true;
    }
    f.runtime.current_tick = 5;
    Access::Delete(cache, id);

    REQUIRE(Access::Insert(cache, MakeInfo(), 0x108000, 0x18000) == id);
    CHECK(Access::QueuedUnswizzles(cache) == std::vector{other});
    CHECK(f.runtime.freed_staging_tick == (initialized ? 5u : 0u));
}

TEST_CASE("Sparse texture iteration skips segments that cannot be translated",
          "[video_core][texture_cache][sparse_segments]") {
    Fixture f;
    constexpr GPUVAddr gpu_addr = 0x200000;
    constexpr size_t page_size = 0x1000;
    constexpr DAddr invalid_addr = DAddr{1} << Tegra::MaxwellDeviceMemoryManager::AS_BITS;
    constexpr DAddr valid_addr = 0x20000;
    f.memory->Map(gpu_addr, invalid_addr, page_size, Tegra::PTEKind::PITCH, false);
    f.memory->Map(gpu_addr + page_size, valid_addr, page_size, Tegra::PTEKind::PITCH, false);

    VideoCommon::ImageBase image{MakeInfo(), gpu_addr, valid_addr};
    REQUIRE(f.memory->GetSubmappedRange(gpu_addr, image.guest_size_bytes).size() == 2);
    REQUIRE_FALSE(f.memory->GpuToCpuAddress(gpu_addr));

    size_t visited{};
    Access::ForEachSparseSegment(*f.cache, image, [&](GPUVAddr address, DAddr device, size_t size) {
        ++visited;
        CHECK(address == gpu_addr + page_size);
        CHECK(device == valid_addr);
        CHECK(size == page_size);
    });
    CHECK(visited == 1);
}

TEST_CASE("FindImage keeps GOB and native tiling images apart at one address",
          "[video_core][texture_cache][gob_layout]") {
    Fixture f;
    constexpr GPUVAddr gpu_addr = 0x100000;
    constexpr DAddr cpu_addr = 0x10000;

    auto gob = MakeInfo();
    gob.format = VideoCore::Surface::PixelFormat::BC7_UNORM;
    gob.maxwell_gob_layout = true;

    auto native = gob;
    native.maxwell_gob_layout = false;
    native.native_tiling = true;

    const auto gob_id = Access::Insert(*f.cache, gob, gpu_addr, cpu_addr);
    REQUIRE(gob_id != VideoCommon::ImageId{});
    CHECK(Access::Info(*f.cache, gob_id).maxwell_gob_layout);
    CHECK_FALSE(Access::Info(*f.cache, gob_id).native_tiling);

    // Same address and dimensions, but the other GOB order: a different image, not a subresource.
    CHECK(Access::Find(*f.cache, native, gpu_addr) == VideoCommon::ImageId{});
    // The matching layout still resolves to the cached image.
    CHECK(Access::Find(*f.cache, gob, gpu_addr) == gob_id);

    const auto native_id = Access::Insert(*f.cache, native, gpu_addr, cpu_addr);
    REQUIRE(native_id != VideoCommon::ImageId{});
    REQUIRE(native_id != gob_id);
    CHECK_FALSE(Access::Info(*f.cache, native_id).maxwell_gob_layout);
    CHECK(Access::Info(*f.cache, native_id).native_tiling);

    // With both cached, each descriptor resolves only to its own layout.
    CHECK(Access::Find(*f.cache, native, gpu_addr) == native_id);
    CHECK(Access::Find(*f.cache, gob, gpu_addr) == gob_id);
}

TEST_CASE("Partial texture transfers and writeback use the image GOB order",
          "[video_core][texture_cache][gob_layout]") {
    using namespace VideoCommon;
    using Tegra::Texture::SwizzleTexture;

    Fixture f;
    constexpr GPUVAddr gpu_addr = 0x100000;
    auto info = MakeInfo();
    Common::ScratchBuffer<u8> scratch;
    for (const bool compressed : {false, true}) {
        info.format = compressed ? PixelFormat::BC7_UNORM : PixelFormat::A8B8G8R8_UNORM;
        const u32 tiles = compressed ? 16 : 64;
        const u32 bytes_per_tile = compressed ? 16 : 4;
        const auto guest_size = CalculateGuestSizeInBytes(info);
        std::vector<u8> linear(CalculateUnswizzledSizeBytes(info));
        for (size_t i = 0; i < linear.size(); ++i) {
            linear[i] = static_cast<u8>(i ^ (i >> 8U));
        }
        const auto downloads = FullDownloadCopies(info);
        for (const bool native : {false, true}) {
            CAPTURE(compressed, native);
            info.native_tiling = native;
            std::vector<u8> expected(guest_size);
            SwizzleTexture(expected, linear, bytes_per_tile, tiles, tiles, 1, 0, 0, 0, native);
            f.memory->WriteBlockUnsafe(gpu_addr, expected.data(), expected.size());

            const std::array dirty{std::pair<u64, u64>{0, 512}};
            const auto rows = PlanUnswizzleImageRows(gpu_addr, info, dirty);
            REQUIRE(rows.layout_valid);
            REQUIRE(rows.runs.size() == 1);
            REQUIRE(rows.total_host_bytes == 512);
            std::vector<u8> row_output(rows.total_host_bytes);
            ExecuteUnswizzlePlan(*f.memory, rows, row_output);
            for (size_t y = 0; y < 8; ++y) {
                CHECK(std::equal(row_output.begin() + y * 64, row_output.begin() + (y + 1) * 64,
                                 linear.begin() + y * 256));
            }
            if (!compressed) {
                const std::array rects{LevelRect{.level = 0, .x = 0, .y = 0, .width = 16, .height = 8}};
                std::vector<u8> rect_output(UnswizzledRectsBytes(info, rects));
                REQUIRE(UnswizzleImageRects(*f.memory, gpu_addr, info, rects, rect_output).size() == 1);
                CHECK(rect_output == row_output);
            }

            std::vector<u8> actual(guest_size);
            f.memory->WriteBlockUnsafe(gpu_addr, actual.data(), actual.size());
            SwizzleImage(*f.memory, gpu_addr, info, downloads, linear, scratch);
            f.memory->ReadBlockUnsafe(gpu_addr, actual.data(), actual.size());
            CHECK(actual == expected);
            CHECK(actual[native ? 0x40 : 0x20] == linear[16]);
        }
    }
}

TEST_CASE("Hinted BC7 lookup waits for GPU-written native overlap bytes",
          "[video_core][texture_cache][gob_layout]") {
    using namespace VideoCommon;

    Fixture f;
    constexpr GPUVAddr gpu_addr = 0x100000;
    constexpr DAddr cpu_addr = 0x10000;
    auto native = MakeInfo();
    native.native_tiling = true;
    auto gob = native;
    gob.format = PixelFormat::BC7_UNORM;
    gob.native_tiling = false;
    gob.maxwell_gob_layout = true;
    const auto target = Access::Insert(*f.cache, native, gpu_addr, cpu_addr);
    const auto hinted = Access::Insert(*f.cache, gob, gpu_addr, cpu_addr);
    std::vector<u8> written(CalculateUnswizzledSizeBytes(native));
    written[16] = 0x5a;
    Access::WriteGpu(*f.cache, target, std::move(written));

    SECTION("An in-flight writeback preserves intervening guest writes") {
        REQUIRE_FALSE(Access::Find(*f.cache, gob, gpu_addr));
        CHECK(f.runtime.downloads == 1);
        CHECK(f.bytes[0x40] == 0);
        CHECK_FALSE(Access::Find(*f.cache, gob, gpu_addr));
        CHECK(f.runtime.downloads == 1);

        f.bytes[0x41] = 0x73;
        f.cache->WriteMemory(cpu_addr + 0x41, 1);
        f.runtime.completed_tick = 1;
        Access::PollWritebacks(*f.cache);
        CHECK(f.bytes[0x40] == 0x5a);
        CHECK(f.bytes[0x41] == 0x73);
        CHECK(f.bytes[0x20] == 0);
        CHECK(Access::Find(*f.cache, gob, gpu_addr) == hinted);
        CHECK(f.runtime.downloads == 1);
    }

    SECTION("A view lookup that must wait asks to retry instead of finding the null image") {
        // CreateImageView takes any truthy id as found: the null image (slot 0, at address 0) has
        // no subresource at the view's address, and the dropped view stays cached for the
        // descriptor. XC3 lost one of its two AO history targets that way (titan flicker).
        bool retry = false;
        const ImageId id = Access::FindOrInsert(*f.cache, gob, gpu_addr, retry);
        CHECK_FALSE(static_cast<bool>(id));
        CHECK(retry);
    }

    SECTION("Only a full guest overwrite releases the view before staging") {
        f.bytes[0x41] = 0x73;
        f.cache->WriteMemory(cpu_addr + 0x41, 1);
        CHECK_FALSE(Access::Find(*f.cache, gob, gpu_addr));
        CHECK(f.runtime.downloads == 0);
        CHECK(f.bytes[0x40] == 0);
        CHECK(f.bytes[0x41] == 0x73);

        const auto guest_size = CalculateGuestSizeInBytes(native);
        const std::vector<u8> replacement(guest_size, 0x73);
        f.memory->WriteBlockUnsafe(gpu_addr, replacement.data(), replacement.size());
        f.cache->WriteMemory(cpu_addr, guest_size);

        CHECK(Access::Find(*f.cache, gob, gpu_addr) == hinted);
        CHECK(f.runtime.downloads == 0);
        CHECK(f.bytes[0x40] == 0x73);
    }
}

TEST_CASE("Guest-size requests tell apart shapes that differ only in mip levels",
          "[video_core][texture_cache][texel_size]") {
    // A 1365x1365x90 ASTC array with 11 levels and one with 8 at the same address: a texel-unit
    // read of the first must not make the second keep its guest size.
    constexpr GPUVAddr gpu_addr = 0x1365000000;
    VideoCommon::ImageInfo full = MakeInfo();
    full.format = VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM;
    full.size.width = 1365;
    full.size.height = 1365;
    full.resources.layers = 90;
    full.resources.levels = 11;
    VideoCommon::ImageInfo fewer = full;
    fewer.resources.levels = 8;

    CHECK(Access::GuestSizeKey<Cache>(gpu_addr, full) !=
          Access::GuestSizeKey<Cache>(gpu_addr, fewer));
    CHECK(Access::GuestSizeKey<Cache>(gpu_addr, full) ==
          Access::GuestSizeKey<Cache>(gpu_addr, VideoCommon::ImageInfo{full}));
    // Another address with the same shape is another key.
    CHECK(Access::GuestSizeKey<Cache>(gpu_addr, full) !=
          Access::GuestSizeKey<Cache>(gpu_addr + 0x10000, full));
}

TEST_CASE("Cached Xenoblade LUT layout is invalidated by a conflicting write",
          "[video_core][texture_cache][gob_layout]") {
    using namespace VideoCommon;
    using namespace Tegra::Texture;

    Fixture f;
    const u64 saved_program_id = Settings::GetCurrentProgramID();
    SCOPE_EXIT { Settings::SetCurrentProgramID(saved_program_id); };
    const auto program_id =
        GENERATE(0x0400E95004038001ULL, 0x0400FF500E34A001ULL, 0x0400453019AA8001ULL,
                 0x0100453019AA8000ULL);
    CAPTURE(program_id);
    Settings::SetCurrentProgramID(program_id);
    constexpr GPUVAddr gpu_addr = 0x100000;
    constexpr DAddr cpu_addr = 0x10000;
    TICEntry tic{};
    tic.address_low = gpu_addr;
    tic.format.Assign(TextureFormat::A8B8G8R8);
    tic.r_type.Assign(ComponentType::UNORM);
    tic.g_type.Assign(ComponentType::UNORM);
    tic.b_type.Assign(ComponentType::UNORM);
    tic.a_type.Assign(ComponentType::UNORM);
    tic.texture_type.Assign(TextureType::Texture3D);
    tic.header_version.Assign(TICHeaderVersion::BlockLinear);
    tic.load_store_hint.Assign(1);
    tic.width_minus_one.Assign(15);
    tic.height_minus_1.Assign(15);
    tic.depth_minus_1.Assign(15);
    auto native = ImageInfo{tic};
    native.native_tiling = true;
    auto maxwell = native;
    maxwell.native_tiling = false;
    maxwell.maxwell_gob_layout = true;
    auto& cache = *f.cache;
    const auto target = Access::Insert(cache, native, gpu_addr, cpu_addr);
    const auto lookup = Access::Insert(cache, maxwell, gpu_addr, cpu_addr);
    Access::LinkOverlap(cache, target, lookup);
    cache.MarkModification(target);
    Access::CacheLutView(cache, target, tic);
    const auto revision = Access::DescriptorRevision(cache);
    REQUIRE(Access::HasCachedView(cache, tic));

    SECTION("A render to the same native target keeps the selected view") {
        cache.MarkModification(target);
        CHECK(Access::HasCachedView(cache, tic));
        CHECK(Access::DescriptorRevision(cache) == revision);
    }
    SECTION("A guest write forces unchanged descriptors to resolve the layout again") {
        cache.WriteMemory(cpu_addr, CalculateGuestSizeInBytes(native));
        CHECK_FALSE(Access::HasCachedView(cache, tic));
        CHECK(Access::DescriptorRevision(cache) > revision);
    }
    SECTION("A GPU write to the Maxwell overlap invalidates the native view") {
        cache.MarkModification(lookup);
        CHECK_FALSE(Access::HasCachedView(cache, tic));
        CHECK(Access::DescriptorRevision(cache) > revision);
    }
    SECTION("A GPU write to another non-native overlap also invalidates the native view") {
        maxwell.maxwell_gob_layout = false;
        const auto other = Access::Insert(cache, maxwell, gpu_addr, cpu_addr);
        Access::LinkOverlap(cache, target, other);
        cache.MarkModification(other);
        CHECK_FALSE(Access::HasCachedView(cache, tic));
        CHECK(Access::DescriptorRevision(cache) > revision);
    }
    SECTION("A GPU write to the native overlap invalidates the Maxwell view") {
        cache.MarkModification(lookup);
        REQUIRE_FALSE(Access::HasCachedView(cache, tic));
        Access::CacheLutView(cache, lookup, tic);
        const auto maxwell_revision = Access::DescriptorRevision(cache);

        cache.MarkModification(lookup);
        CHECK(Access::HasCachedView(cache, tic));
        CHECK(Access::DescriptorRevision(cache) == maxwell_revision);

        cache.MarkModification(target);
        CHECK_FALSE(Access::HasCachedView(cache, tic));
        CHECK(Access::DescriptorRevision(cache) > maxwell_revision);
    }
}

TEST_CASE("A pooled image whose first use defines none of it is given zeros, any other only its "
          "layout",
          "[video_core][texture_cache][image_pool]") {
    Fixture f;
    Cache& cache = *f.cache;
    TestRuntime& runtime = f.runtime;
    const auto id = Access::Insert(cache, MakeInfo(), 0x100000, 0x10000);

    // Not from the pool: only the layout, as before.
    Access::LeaveWithoutContents(cache, id, false, true);
    CHECK(runtime.transitions == 1);
    CHECK(runtime.defined_calls == 0);

    // From the pool: the runtime gives it zeros (and may allocate staging for them if asked).
    Access::LeaveWithoutContents(cache, id, true, true);
    CHECK(runtime.defined_calls == 1);
    CHECK(runtime.defined_may_allocate);
    CHECK(runtime.transitions == 1);
    CHECK(Access::RecycledDefined(cache) == 1);

    // Where the runtime cannot (a compressed image with no memory for zeros), it is counted as
    // left; the runtime gives it its layout itself.
    runtime.defines = false;
    Access::LeaveWithoutContents(cache, id, true, false);
    CHECK(runtime.defined_calls == 2);
    CHECK_FALSE(runtime.defined_may_allocate);
    CHECK(Access::RecycledLeft(cache) == 1);
    CHECK(Access::RecycledDefined(cache) == 1);
}

namespace {
using RecycledCase = decltype(Access::FirstRecycledCase<Cache>());

// A pooled image refreshed for the first time through one of the exits that define none of it:
// the runtime is asked for zeros exactly once, and the image is no longer marked as pooled.
void CheckPooledExit(Fixture& f, VideoCommon::ImageId id, RecycledCase what, bool may_allocate) {
    auto& image = Access::Image(*f.cache, id);
    CHECK_FALSE(image.recycled);
    CHECK(f.runtime.defined_calls == 1);
    CHECK(f.runtime.defined_may_allocate == may_allocate);
    CHECK(Access::RecycledDefinedIn(*f.cache, what) == 1);
}
} // namespace

TEST_CASE("A pooled image's first refresh gives it zeros where nothing is uploaded",
          "[video_core][texture_cache][image_pool]") {
    Fixture f;
    Cache& cache = *f.cache;
    const auto id = Access::Insert(cache, MakeInfo(), 0x100000, 0x10000);
    auto& image = Access::Image(cache, id);

    SECTION("The stale-page skip") {
        // Relies on no page of this range being marked as written by a buffer (process-wide
        // state): Nx2MayBeGpuWritten would then upload instead of skipping.
        Tegra::g_nx2_ampere.store(true);
        SCOPE_EXIT {
            Tegra::g_nx2_ampere.store(false);
        };
        Access::MarkStale(cache, image.cpu_addr, image.guest_size_bytes);
        image.recycled = true;
        Access::RefreshContents(cache, id);
        CheckPooledExit(f, id, RecycledCase::StaleSkip, true);
    }
    SECTION("The host-memory backoff for a large image") {
        Access::BackOffUploads(cache);
        image.guest_size_bytes = 64ULL << 20;
        image.recycled = true;
        Access::RefreshContents(cache, id);
        CheckPooledExit(f, id, RecycledCase::MemoryBackoff, false);
    }
    SECTION("A layered upload that cannot allocate") {
        // Its staging fails, before any guest memory is read.
        f.runtime.immediate_staging = true;
        f.runtime.staging_throws = true;
        image.flags |= VideoCommon::ImageFlagBits::CompactLayers;
        image.recycled = true;
        Access::RefreshContents(cache, id);
        CheckPooledExit(f, id, RecycledCase::LayersNoMemory, false);
    }
    SECTION("An upload that cannot allocate") {
        f.runtime.immediate_staging = true;
        g_upload_throws = true;
        SCOPE_EXIT {
            g_upload_throws = false;
        };
        image.recycled = true;
        Access::RefreshContents(cache, id);
        CheckPooledExit(f, id, RecycledCase::UploadNoMemory, false);
    }
    SECTION("A refresh that is not its first leaves it to the upload") {
        image.recycled = false;
        Access::BackOffUploads(cache);
        image.guest_size_bytes = 64ULL << 20;
        Access::RefreshContents(cache, id);
        CHECK(f.runtime.defined_calls == 0);
        CHECK(f.runtime.transitions == 1);
    }
}

TEST_CASE("A pooled image whose zeros failed to record keeps its mark if the throw is caught",
          "[video_core][texture_cache][image_pool]") {
    Fixture f;
    Cache& cache = *f.cache;
    const auto id = Access::Insert(cache, MakeInfo(), 0x100000, 0x10000);
    auto& image = Access::Image(cache, id);
    f.runtime.define_throws = true;

    SECTION("The host-memory backoff") {
        Access::BackOffUploads(cache);
        image.guest_size_bytes = 64ULL << 20;
        image.recycled = true;
        CHECK_THROWS_AS(Access::RefreshContents(cache, id), std::bad_alloc);
    }
    SECTION("The recovery from an upload that cannot allocate") {
        f.runtime.immediate_staging = true;
        g_upload_throws = true;
        SCOPE_EXIT {
            g_upload_throws = false;
        };
        image.recycled = true;
        CHECK_THROWS_AS(Access::RefreshContents(cache, id), std::bad_alloc);
    }
    CHECK(image.recycled);
    CHECK(f.runtime.defined_calls == 1);
    CHECK(f.runtime.transitions == 0);
    // Both paths leave the image modified, so were the exception caught, the next refresh that
    // leaves it without contents would ask for zeros again and consume the mark.
    REQUIRE(True(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    f.runtime.define_throws = false;
    Access::BackOffUploads(cache);
    image.guest_size_bytes = 64ULL << 20;
    Access::RefreshContents(cache, id);
    CHECK(f.runtime.defined_calls == 2);
    CHECK_FALSE(image.recycled);
}

TEST_CASE("A clear drops only the uploads of the bound targets it writes whole",
          "[video_core][texture_cache]") {
    Fixture f;
    auto& cache = *f.cache;
    f.runtime.allow_cpu_uploads = true;
    using VideoCore::Surface::PixelFormat;
    constexpr GPUVAddr color0_addr = 0x100000;
    constexpr GPUVAddr color1_addr = 0x104000;
    constexpr GPUVAddr depth_addr = 0x108000;
    auto color_info = MakeInfo();
    auto depth_info = MakeInfo();
    depth_info.format = PixelFormat::D32_FLOAT;
    const auto color0 = Access::Insert(cache, color_info, color0_addr, 0x10000);
    const auto color1 = Access::Insert(cache, color_info, color1_addr, 0x14000);
    const auto depth = Access::Insert(cache, depth_info, depth_addr, 0x18000);
    std::array<VideoCommon::ImageViewId, VideoCommon::NUM_RT> colors{};
    colors[0] = Access::View(cache, color0);
    colors[1] = Access::View(cache, color1);
    const auto depth_view = Access::View(cache, depth);

    auto& regs = Access::Regs(cache);
    regs.rt_control.count.Assign(2);
    regs.rt_control.target0.Assign(0);
    regs.rt_control.target1.Assign(1);
    regs.rt[0].address_low = static_cast<u32>(color0_addr);
    regs.rt[1].address_low = static_cast<u32>(color1_addr);
    regs.zeta_enable = 1;
    regs.zeta.address_low = static_cast<u32>(depth_addr);
    regs.surface_clip.width.Assign(64);
    regs.surface_clip.height.Assign(64);
    regs.clear_control.use_scissor.Assign(0);

    // Every target holds guest data the game wrote; which uploads does a clear keep?
    const auto clear = [&](auto&& set_clear) {
        for (const auto id : {color0, color1, depth}) {
            Access::Image(cache, id).flags |= VideoCommon::ImageFlagBits::CpuModified;
        }
        regs.clear_surface.raw = 0;
        set_clear();
        f.runtime.uploaded.clear();
        Access::ClearBound(cache, colors, depth_view);
        auto uploaded = f.runtime.uploaded;
        std::ranges::sort(uploaded);
        return uploaded;
    };
    const auto all_channels = [&](u32 target) {
        regs.clear_surface.R.Assign(1);
        regs.clear_surface.G.Assign(1);
        regs.clear_surface.B.Assign(1);
        regs.clear_surface.A.Assign(1);
        regs.clear_surface.RT.Assign(target);
    };
    // A clear of colour target 0 writes it alone: the others keep their guest data.
    CHECK(clear([&] { all_channels(0); }) == std::vector<GPUVAddr>{color1_addr, depth_addr});
    CHECK(clear([&] { all_channels(1); }) == std::vector<GPUVAddr>{color0_addr, depth_addr});
    // With a channel masked, nothing is written whole.
    CHECK(clear([&] {
              all_channels(0);
              regs.clear_surface.A.Assign(0);
          }) == std::vector<GPUVAddr>{color0_addr, color1_addr, depth_addr});
    // A depth clear writes the depth target alone.
    CHECK(clear([&] { regs.clear_surface.Z.Assign(1); }) ==
          std::vector<GPUVAddr>{color0_addr, color1_addr});
    // From another layer, it writes nothing of a single-layer target.
    CHECK(clear([&] {
              all_channels(0);
              regs.clear_surface.layer.Assign(1);
          }) == std::vector<GPUVAddr>{color0_addr, color1_addr, depth_addr});
}

TEST_CASE("A clear refreshes a target bound at a slot it does not name and a 3D target",
          "[video_core][texture_cache]") {
    Fixture f;
    auto& cache = *f.cache;
    f.runtime.allow_cpu_uploads = true;
    constexpr GPUVAddr color_addr = 0x100000;
    constexpr GPUVAddr volume_addr = 0x10c000;
    const auto color = Access::Insert(cache, MakeInfo(), color_addr, 0x10000);
    auto volume_info = MakeInfo();
    volume_info.type = VideoCommon::ImageType::e3D;
    volume_info.size = {16, 16, 2};
    const auto volume = Access::Insert(cache, volume_info, volume_addr, 0x1c000);

    auto& regs = Access::Regs(cache);
    regs.surface_clip.width.Assign(64);
    regs.surface_clip.height.Assign(64);
    regs.clear_control.use_scissor.Assign(0);
    regs.rt_control.target0.Assign(0);
    regs.rt_control.target1.Assign(1);
    const auto clear = [&](const std::array<VideoCommon::ImageViewId, VideoCommon::NUM_RT>& colors,
                           u32 named) {
        for (const auto id : {color, volume}) {
            Access::Image(cache, id).flags |= VideoCommon::ImageFlagBits::CpuModified;
        }
        regs.clear_surface.raw = 0;
        regs.clear_surface.R.Assign(1);
        regs.clear_surface.G.Assign(1);
        regs.clear_surface.B.Assign(1);
        regs.clear_surface.A.Assign(1);
        regs.clear_surface.RT.Assign(named);
        f.runtime.uploaded.clear();
        Access::ClearBound(cache, colors, {});
        return f.runtime.uploaded;
    };

    // One target bound at slots 0 and 1, the clear naming slot 1: slot 0 is not the one the
    // clear writes, so the target is refreshed there first (wasted here, but by the rule), and
    // only then invalidated at slot 1.
    std::array<VideoCommon::ImageViewId, VideoCommon::NUM_RT> twice{};
    twice[0] = Access::View(cache, color);
    twice[1] = twice[0];
    regs.rt_control.count.Assign(2);
    regs.rt[0].address_low = static_cast<u32>(color_addr);
    regs.rt[1].address_low = static_cast<u32>(color_addr);
    CHECK(clear(twice, 1) == std::vector<GPUVAddr>{color_addr});

    // A 3D target: the clear writes only the slices bound, so its guest data is kept.
    std::array<VideoCommon::ImageViewId, VideoCommon::NUM_RT> volume_bound{};
    volume_bound[0] = Access::View(cache, volume, VideoCommon::ImageViewType::e3D);
    regs.rt_control.count.Assign(1);
    regs.rt[0].address_low = static_cast<u32>(volume_addr);
    regs.rt[1].address_low = 0;
    CHECK(clear(volume_bound, 0) == std::vector<GPUVAddr>{volume_addr});
}

TEST_CASE("The Xenoblade GOB selector covers XC2, DE, X and XC3",
          "[video_core][texture_cache][gob_layout]") {
    CHECK(VideoCommon::UsesXenobladeLutLayout(0x0400E95004038001ULL));
    CHECK(VideoCommon::UsesXenobladeLutLayout(0x0400FF500E34A001ULL));
    CHECK(VideoCommon::UsesXenobladeLutLayout(0x0400453019AA8001ULL));
    CHECK(VideoCommon::UsesXenobladeLutLayout(0x0100453019AA8000ULL));
    CHECK(VideoCommon::UsesXenobladeLutLayout(0x040074F013262001ULL));
    CHECK_FALSE(VideoCommon::UsesXenobladeLutLayout(0x0400F2C0115B6001ULL));
    CHECK_FALSE(VideoCommon::UsesXenobladeLutLayout(0x04007EF00011E001ULL));
    CHECK_FALSE(VideoCommon::UsesXenobladeLutLayout(0x0400C3F00006E000ULL));
    CHECK(VideoCommon::IsZeldaSwitch2Title(0x0400F2C0115B6001ULL));
    CHECK(VideoCommon::IsZeldaSwitch2Title(0x04007EF00011E001ULL));
    CHECK_FALSE(VideoCommon::IsZeldaSwitch2Title(0x0100F2C0115B6000ULL));
    CHECK_FALSE(VideoCommon::IsZeldaSwitch2Title(0x01007EF00011E000ULL));
    CHECK(VideoCommon::UsesHintedMaxwellGob(0x0400F2C0115B6001ULL));
    CHECK(VideoCommon::UsesHintedMaxwellGob(0x04007EF00011E001ULL));
    CHECK(VideoCommon::UsesAllFormatHintedMaxwellGob(VideoCommon::Mp4Ns2eProgramId));
    CHECK(VideoCommon::UsesHintedMaxwellGob(VideoCommon::Mp4Ns2eProgramId));
    CHECK_FALSE(VideoCommon::UsesAllFormatHintedMaxwellGob(0x010019A01E2F2000ULL));
    CHECK_FALSE(VideoCommon::UsesHintedMaxwellGob(0x010019A01E2F2000ULL));
    CHECK(VideoCommon::UsesAllFormatHintedMaxwellGob(VideoCommon::PokemonScarletNs2ProgramId));
    CHECK(VideoCommon::UsesHintedMaxwellGob(VideoCommon::PokemonScarletNs2ProgramId));
    CHECK_FALSE(VideoCommon::UsesAllFormatHintedMaxwellGob(0x0100A3D008C5C000ULL));
    CHECK(VideoCommon::UsesAllFormatHintedMaxwellGob(0x0400152000022000ULL));
    CHECK(VideoCommon::UsesHintedMaxwellGob(0x0400152000022000ULL));
    CHECK_FALSE(VideoCommon::UsesHintedMaxwellGob(0x0100152000022000ULL));
    CHECK(VideoCommon::UsesAllFormatHintedMaxwellGob(VideoCommon::SuperMarioOdysseyNs2ProgramId));
    CHECK(VideoCommon::UsesHintedMaxwellGob(VideoCommon::SuperMarioOdysseyNs2ProgramId));
    CHECK_FALSE(VideoCommon::UsesAllFormatHintedMaxwellGob(0x0100000000010000ULL));
    CHECK_FALSE(VideoCommon::UsesHintedMaxwellGob(0x0100000000010000ULL));
    CHECK_FALSE(VideoCommon::UsesHintedMaxwellGob(0x0400C3F00006E000ULL));
}

TEST_CASE("The collector writes its victims back after one GPU wait",
          "[video_core][texture_cache][collector_writeback]") {
    Fixture f;
    auto& cache = *f.cache;
    f.runtime.allow_finish = true;
    f.runtime.separate_downloads = true;
    const auto info = MakeInfo();
    // Three GPU-written 64x64 RGBA8 images, 16 KiB of guest memory each, side by side.
    constexpr size_t GuestSize = 0x4000;
    constexpr std::array<u8, 3> fills{0xA1, 0xB2, 0xC3};
    std::array<VideoCommon::ImageId, 3> ids{};
    for (size_t i = 0; i < ids.size(); ++i) {
        ids[i] = Access::Insert(cache, info, 0x100000 + i * GuestSize, 0x10000 + i * GuestSize);
        const auto size = Access::Image(cache, ids[i]).unswizzled_size_bytes;
        Access::WriteGpu(cache, ids[i], std::vector<u8>(size, fills[i]));
    }
    const auto guest_filled = [&](size_t i, u8 value) {
        const u8* guest = f.bytes + i * GuestSize;
        return std::all_of(guest, guest + GuestSize, [value](u8 byte) { return byte == value; });
    };

    SECTION("Every victim lands") {
        Access::CollectOutOfMemory(cache);
        // One wait for the batch (it was one per image).
        CHECK(f.runtime.downloads == 3);
        CHECK(f.runtime.finishes == 1);
        for (size_t i = 0; i < ids.size(); ++i) {
            CAPTURE(i);
            CHECK(guest_filled(i, fills[i]));
            CHECK(Access::ImagesIn(cache, 0x10000 + i * GuestSize, GuestSize) == 0);
        }
    }
    SECTION("A victim under a collected guest write stays cached") {
        // A guest write into the second image's memory, collected but not applied yet.
        cache.SetPendingCpuWrites([](const std::function<void(DAddr, size_t)>& callback) {
            callback(0x10000 + GuestSize + 0x100, 0x10);
        });
        Access::CollectOutOfMemory(cache);
        CHECK(f.runtime.finishes == 1);
        CHECK(guest_filled(0, fills[0]));
        CHECK(guest_filled(1, 0));
        CHECK(guest_filled(2, fills[2]));
        CHECK(Access::ImagesIn(cache, 0x10000, GuestSize) == 0);
        CHECK(Access::ImagesIn(cache, 0x10000 + GuestSize, GuestSize) == 1);
        CHECK(Access::ImagesIn(cache, 0x10000 + 2 * GuestSize, GuestSize) == 0);
    }
    SECTION("Out of staging memory, the batch is written back to make room") {
        f.runtime.max_reserved = 1;
        Access::CollectOutOfMemory(cache);
        // The second and third requests failed while the batch held a buffer: each wrote the
        // batch back and was tried again alone.
        CHECK(f.runtime.downloads == 5);
        CHECK(f.runtime.finishes == 3);
        CHECK(f.runtime.reserved_downloads == 0);
        for (size_t i = 0; i < ids.size(); ++i) {
            CAPTURE(i);
            CHECK(guest_filled(i, fills[i]));
            CHECK(Access::ImagesIn(cache, 0x10000 + i * GuestSize, GuestSize) == 0);
        }
    }
    SECTION("A staging failure with an empty batch leaves nothing reserved") {
        f.runtime.max_reserved = 0;
        CHECK_THROWS(Access::CollectOutOfMemory(cache));
        CHECK(f.runtime.reserved_downloads == 0);
        CHECK(f.runtime.finishes == 0);
        for (size_t i = 0; i < ids.size(); ++i) {
            CHECK(Access::ImagesIn(cache, 0x10000 + i * GuestSize, GuestSize) == 1);
        }
    }
}

TEST_CASE("A hinted cube array takes the Maxwell GOB order",
          "[video_core][texture_cache][gob_layout]") {
    using namespace Tegra::Texture;
    using VideoCore::Surface::PixelFormat;

    const auto make_tic = [](TextureFormat format, ComponentType type, TextureType texture_type,
                             u32 hint) {
        TICEntry tic{};
        tic.address_low = 0x100000;
        tic.format.Assign(format);
        tic.r_type.Assign(type);
        tic.g_type.Assign(type);
        tic.b_type.Assign(type);
        tic.a_type.Assign(type);
        tic.texture_type.Assign(texture_type);
        tic.header_version.Assign(TICHeaderVersion::BlockLinear);
        tic.load_store_hint.Assign(hint);
        tic.width_minus_one.Assign(63);
        tic.height_minus_1.Assign(63);
        tic.depth_minus_1.Assign(0);
        return tic;
    };

    SECTION("A hinted BC6H cube array keeps the Maxwell order") {
        const auto tic = make_tic(TextureFormat::BC6H_U16, ComponentType::FLOAT,
                                  TextureType::TextureCubeArray, 1);
        const VideoCommon::ImageInfo info{tic};
        CHECK(info.format == PixelFormat::BC6H_UFLOAT);
        CHECK(info.type == VideoCommon::ImageType::e2D);
        CHECK(info.resources.layers == 6);
        CHECK(info.maxwell_gob_layout);
    }

    SECTION("A hinted RGBA8 cube array keeps the Maxwell order") {
        const auto tic = make_tic(TextureFormat::A8B8G8R8, ComponentType::UNORM,
                                  TextureType::TextureCubeArray, 1);
        const VideoCommon::ImageInfo info{tic};
        CHECK(info.format == PixelFormat::A8B8G8R8_UNORM);
        CHECK(info.maxwell_gob_layout);
    }

    SECTION("The cache keeps the cube array's Maxwell order") {
        Fixture f;
        const auto tic = make_tic(TextureFormat::BC6H_U16, ComponentType::FLOAT,
                                  TextureType::TextureCubeArray, 1);
        const auto id = Access::Insert(*f.cache, VideoCommon::ImageInfo{tic}, 0x100000, 0x10000);
        CHECK(Access::Info(*f.cache, id).maxwell_gob_layout);
    }

    SECTION("An unhinted cube array and a hinted 2D or 3D image keep the native order") {
        CHECK_FALSE(VideoCommon::ImageInfo{make_tic(TextureFormat::BC6H_U16, ComponentType::FLOAT,
                                                    TextureType::TextureCubeArray, 0)}
                        .maxwell_gob_layout);
        CHECK_FALSE(VideoCommon::ImageInfo{make_tic(TextureFormat::BC6H_U16, ComponentType::FLOAT,
                                                    TextureType::Texture2D, 1)}
                        .maxwell_gob_layout);
        CHECK_FALSE(VideoCommon::ImageInfo{make_tic(TextureFormat::A8B8G8R8, ComponentType::UNORM,
                                                    TextureType::Texture3D, 1)}
                        .maxwell_gob_layout);
    }
}

TEST_CASE("A hinted Xenoblade R8 cube array prefers the authoritative GPU image",
          "[video_core][texture_cache][gob_layout]") {
    using namespace Tegra::Texture;
    Fixture f;
    const u64 program_id = Settings::GetCurrentProgramID();
    SCOPE_EXIT { Settings::SetCurrentProgramID(program_id); };
    Settings::SetCurrentProgramID(0x0400E95004038001ULL);

    TICEntry tic{};
    tic.address_low = 0x100000;
    tic.format.Assign(TextureFormat::R8);
    tic.r_type.Assign(ComponentType::UNORM);
    tic.g_type.Assign(ComponentType::UNORM);
    tic.b_type.Assign(ComponentType::UNORM);
    tic.a_type.Assign(ComponentType::UNORM);
    tic.texture_type.Assign(TextureType::TextureCubeArray);
    tic.header_version.Assign(TICHeaderVersion::BlockLinear);
    tic.width_minus_one.Assign(63);
    tic.height_minus_1.Assign(63);

    SECTION("A GPU-written native array is reused without readback") {
        VideoCommon::ImageInfo native{tic};
        native.native_tiling = true;
        const auto id = Access::Insert(*f.cache, native, tic.Address(), 0x10000);
        Access::WriteGpu(*f.cache, id, {});

        tic.load_store_hint.Assign(1);
        CHECK(Access::ImageForView(*f.cache, tic) == id);
        CHECK(f.runtime.downloads == 0);
    }

    SECTION("Guest bytes are uploaded in Maxwell order") {
        f.runtime.allow_cpu_uploads = true;
        tic.load_store_hint.Assign(1);
        const auto id = Access::ImageForView(*f.cache, tic);
        REQUIRE(id);
        CHECK(Access::Info(*f.cache, id).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, id).native_tiling);
    }
}

TEST_CASE("A hinted Xenoblade colour cube array prefers the authoritative GPU image",
          "[video_core][texture_cache][gob_layout]") {
    using namespace Tegra::Texture;
    Fixture f;
    const u64 program_id = Settings::GetCurrentProgramID();
    SCOPE_EXIT { Settings::SetCurrentProgramID(program_id); };
    Settings::SetCurrentProgramID(0x0400E95004038001ULL);

    TICEntry tic{};
    tic.address_low = 0x100000;
    tic.format.Assign(TextureFormat::A8B8G8R8);
    tic.r_type.Assign(ComponentType::UNORM);
    tic.g_type.Assign(ComponentType::UNORM);
    tic.b_type.Assign(ComponentType::UNORM);
    tic.a_type.Assign(ComponentType::UNORM);
    tic.texture_type.Assign(TextureType::TextureCubeArray);
    tic.header_version.Assign(TICHeaderVersion::BlockLinear);
    tic.width_minus_one.Assign(63);
    tic.height_minus_1.Assign(63);

    SECTION("A GPU-written native array is reused without readback") {
        VideoCommon::ImageInfo native{tic};
        native.native_tiling = true;
        const auto id = Access::Insert(*f.cache, native, tic.Address(), 0x10000);
        Access::WriteGpu(*f.cache, id, {});

        tic.load_store_hint.Assign(1);
        CHECK(Access::ImageForView(*f.cache, tic) == id);
        CHECK(f.runtime.downloads == 0);
    }

    SECTION("Guest bytes are uploaded in Maxwell order") {
        f.runtime.allow_cpu_uploads = true;
        tic.load_store_hint.Assign(1);
        const auto id = Access::ImageForView(*f.cache, tic);
        REQUIRE(id);
        CHECK(Access::Info(*f.cache, id).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, id).native_tiling);
    }
}

TEST_CASE("Zelda NS2E retires native layout override after guest CPU writes",
          "[video_core][texture_cache][gob_layout]") {
    using namespace Tegra::Texture;
    Fixture f;
    const u64 program_id = Settings::GetCurrentProgramID();
    SCOPE_EXIT { Settings::SetCurrentProgramID(program_id); };
    Settings::SetCurrentProgramID(VideoCommon::TotkNs2eProgramId);

    TICEntry tic{};
    tic.address_low = 0x100000;
    tic.format.Assign(TextureFormat::A8B8G8R8);
    tic.r_type.Assign(ComponentType::UNORM);
    tic.g_type.Assign(ComponentType::UNORM);
    tic.b_type.Assign(ComponentType::UNORM);
    tic.a_type.Assign(ComponentType::UNORM);
    tic.texture_type.Assign(TextureType::Texture2D);
    tic.header_version.Assign(TICHeaderVersion::BlockLinear);
    tic.width_minus_one.Assign(63);
    tic.height_minus_1.Assign(63);

    VideoCommon::ImageInfo native{tic};
    native.native_tiling = true;
    const size_t guest_size = VideoCommon::CalculateGuestSizeInBytes(native);
    const DAddr cpu_addr = *f.memory->GpuToCpuAddress(tic.Address());
    const auto id = Access::Insert(*f.cache, native, tic.Address(), cpu_addr);
    Access::WriteGpu(*f.cache, id, {});

    tic.load_store_hint.Assign(1);
    REQUIRE_FALSE(f.cache->UsesMaxwellGobLayoutAt(tic.Address(), guest_size));
    REQUIRE(Access::ImageForView(*f.cache, tic) == id);

    SECTION("Guest replacement clears native override while old image is still cached") {
        f.runtime.allow_cpu_uploads = true;
        f.cache->WriteMemory(cpu_addr, guest_size);

        CHECK(f.cache->UsesMaxwellGobLayoutAt(tic.Address(), guest_size));
        const auto hinted_id = Access::ImageForView(*f.cache, tic);
        REQUIRE(hinted_id);
        CHECK(hinted_id != id);
        CHECK(Access::Info(*f.cache, hinted_id).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, hinted_id).native_tiling);
    }

    SECTION("Guest replacement clears native override for views, DMA, and deletion") {
        f.runtime.allow_cpu_uploads = true;
        f.cache->WriteMemory(cpu_addr, guest_size);

        CHECK(f.cache->UsesMaxwellGobLayoutAt(tic.Address(), guest_size));
        Access::Delete(*f.cache, id);
        CHECK(f.cache->UsesMaxwellGobLayoutAt(tic.Address(), guest_size));

        const auto hinted_id = Access::ImageForView(*f.cache, tic);
        REQUIRE(hinted_id);
        CHECK(Access::Info(*f.cache, hinted_id).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, hinted_id).native_tiling);
    }

    SECTION("Flushed GPU-written target keeps native order across deletion until overwritten") {
        f.runtime.allow_cpu_uploads = true;
        Access::Image(*f.cache, id).flags &= ~VideoCommon::ImageFlagBits::GpuModified;
        CHECK_FALSE(f.cache->UsesMaxwellGobLayoutAt(tic.Address(), guest_size));

        Access::Delete(*f.cache, id);
        CHECK_FALSE(f.cache->UsesMaxwellGobLayoutAt(tic.Address(), guest_size));

        const auto native_again = Access::ImageForView(*f.cache, tic);
        REQUIRE(native_again);
        CHECK_FALSE(Access::Info(*f.cache, native_again).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, native_again).native_tiling);

        f.cache->WriteMemory(cpu_addr, guest_size);
        CHECK(f.cache->UsesMaxwellGobLayoutAt(tic.Address(), guest_size));

        // Software DMA writing native bytes restores native provenance after WriteMemory.
        f.cache->MarkNativeOrderAt(tic.Address(), guest_size);
        CHECK_FALSE(f.cache->UsesMaxwellGobLayoutAt(tic.Address(), guest_size));
    }

    SECTION("Software blit marking native order overrides a previously hinted Maxwell-GOB view") {
        f.runtime.allow_cpu_uploads = true;
        Settings::SetCurrentProgramID(VideoCommon::Mp4Ns2eProgramId);
        // Replace with guest bytes so a hinted lookup builds a Maxwell-GOB image first.
        f.cache->WriteMemory(cpu_addr, guest_size);
        const auto gob_id = Access::ImageForView(*f.cache, tic);
        REQUIRE(gob_id);
        REQUIRE(Access::Info(*f.cache, gob_id).maxwell_gob_layout);

        // Software 2D blit overwrites guest memory with native-tiled bytes and marks native order.
        f.cache->WriteMemory(cpu_addr, guest_size);
        f.cache->MarkNativeOrderAt(tic.Address(), guest_size);
        CHECK_FALSE(f.cache->UsesMaxwellGobLayoutAt(tic.Address(), guest_size));

        const auto native_after_blit = Access::ImageForView(*f.cache, tic);
        REQUIRE(native_after_blit);
        CHECK(native_after_blit != gob_id);
        CHECK_FALSE(Access::Info(*f.cache, native_after_blit).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, native_after_blit).native_tiling);
    }

    SECTION("Sub-page native writes keep provenance without classifying neighboring bytes") {
        f.runtime.allow_cpu_uploads = true;
        Settings::SetCurrentProgramID(VideoCommon::Mp4Ns2eProgramId);
        Access::Delete(*f.cache, id);
        f.cache->WriteMemory(cpu_addr, guest_size);

        TICEntry small_tic{};
        small_tic.address_low = 0x100000;
        small_tic.format.Assign(TextureFormat::A8B8G8R8);
        small_tic.r_type.Assign(ComponentType::UNORM);
        small_tic.g_type.Assign(ComponentType::UNORM);
        small_tic.b_type.Assign(ComponentType::UNORM);
        small_tic.a_type.Assign(ComponentType::UNORM);
        small_tic.texture_type.Assign(TextureType::Texture2D);
        small_tic.header_version.Assign(TICHeaderVersion::BlockLinear);
        small_tic.load_store_hint.Assign(1);
        small_tic.width_minus_one.Assign(63);
        small_tic.height_minus_1.Assign(7);
        const size_t small_size = VideoCommon::CalculateGuestSizeInBytes(VideoCommon::ImageInfo{small_tic});
        REQUIRE(small_size == 2048);

        // Mark only the first 2048 bytes of the 4 KiB page native.
        f.cache->MarkNativeOrderAt(0x100000, small_size);
        CHECK_FALSE(f.cache->UsesMaxwellGobLayoutAt(0x100000, small_size));
        CHECK(f.cache->UsesMaxwellGobLayoutAt(0x100800, small_size));

        const auto native_small = Access::ImageForView(*f.cache, small_tic);
        REQUIRE(native_small);
        CHECK_FALSE(Access::Info(*f.cache, native_small).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, native_small).native_tiling);

        // An unrelated hinted texture in the second half of the same 4 KiB page stays Maxwell.
        TICEntry neighbor_tic = small_tic;
        neighbor_tic.address_low = 0x100800;
        const auto maxwell_neighbor = Access::ImageForView(*f.cache, neighbor_tic);
        REQUIRE(maxwell_neighbor);
        CHECK(Access::Info(*f.cache, maxwell_neighbor).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, maxwell_neighbor).native_tiling);

        // Overwriting the first half clears only that sub-page range.
        f.cache->WriteMemory(cpu_addr, small_size);
        CHECK(f.cache->UsesMaxwellGobLayoutAt(0x100000, small_size));
    }

    SECTION("Partial CPU write to a sparse-tiles target keeps native order until fully replaced") {
        Access::Image(*f.cache, id).flags |= VideoCommon::ImageFlagBits::SparseTiles;
        f.cache->WriteMemory(cpu_addr, 64);

        CHECK_FALSE(f.cache->UsesMaxwellGobLayoutAt(tic.Address(), guest_size));
        CHECK(Access::Image(*f.cache, id).gpu_written);

        f.cache->WriteMemory(cpu_addr, guest_size);
        CHECK(f.cache->UsesMaxwellGobLayoutAt(tic.Address(), guest_size));
        CHECK_FALSE(Access::Image(*f.cache, id).gpu_written);
    }
}

TEST_CASE("Xenoblade hints the rest of its colour formats in the Maxwell GOB order",
          "[video_core][texture_cache][gob_layout]") {
    using namespace VideoCommon;
    using Format = VideoCore::Surface::PixelFormat;

    // DE's skin, terrain and shading-ramp textures are A8B8G8R8. The R8 and BCn upload rule
    // misses them, so the cache takes the Maxwell order for any other 2D colour format.
    CHECK(IsXenobladeColourGobFormat(Format::A8B8G8R8_UNORM));
    CHECK(IsXenobladeColourGobFormat(Format::A2B10G10R10_UNORM));
    CHECK(IsXenobladeColourGobFormat(Format::B8G8R8A8_UNORM));
    CHECK_FALSE(IsXenobladeColourGobFormat(Format::R8_UNORM));
    CHECK_FALSE(IsXenobladeColourGobFormat(Format::BC7_UNORM));
    CHECK_FALSE(IsXenobladeColourGobFormat(Format::BC1_RGBA_UNORM));
    CHECK_FALSE(IsXenobladeColourGobFormat(Format::D32_FLOAT));
    CHECK_FALSE(IsXenobladeColourGobFormat(Format::S8_UINT));

    CHECK(IsXenobladeSwitch2Title(0x0400FF500E34A001ULL));
    CHECK(IsXenobladeSwitch2Title(0x0400E95004038001ULL));
    CHECK(IsXenobladeSwitch2Title(0x0400453019AA8001ULL));
    CHECK(IsXenobladeSwitch2Title(0x040074F013262001ULL));
    CHECK_FALSE(IsXenobladeSwitch2Title(0x0400C3F00006E000ULL));

    // A render target the GPU drew stays native only for the whole range the descriptor asks for,
    // so a partly covered range still takes the Maxwell order and a smaller target cannot force
    // an uploaded atlas native.
    CHECK(CoversGuestRange(0x1000, 0x2000, 0x1000, 0x1000));
    CHECK(CoversGuestRange(0x1000, 0x2000, 0x1800, 0x800));
    CHECK_FALSE(CoversGuestRange(0x1000, 0x2000, 0x1800, 0x900));
    CHECK_FALSE(CoversGuestRange(0x1100, 0x2000, 0x1000, 0x100));
}

TEST_CASE("Xenoblade Switch 2 preserves native-order provenance across DMA, blits, flushes, and CPU writes",
          "[video_core][texture_cache][gob_layout]") {
    using namespace Tegra::Texture;
    Fixture f;
    f.runtime.allow_cpu_uploads = true;
    const u64 saved_program_id = Settings::GetCurrentProgramID();
    SCOPE_EXIT { Settings::SetCurrentProgramID(saved_program_id); };
    Settings::SetCurrentProgramID(0x040074F013262001ULL);

    const auto make_colour_tic = [](GPUVAddr addr, u32 width, u32 height, u32 block_height = 0) {
        TICEntry tic{};
        tic.address_low = static_cast<u32>(addr);
        tic.address_high.Assign(static_cast<u32>(addr >> 32));
        tic.format.Assign(TextureFormat::A8B8G8R8);
        tic.r_type.Assign(ComponentType::UNORM);
        tic.g_type.Assign(ComponentType::UNORM);
        tic.b_type.Assign(ComponentType::UNORM);
        tic.a_type.Assign(ComponentType::UNORM);
        tic.texture_type.Assign(TextureType::Texture2D);
        tic.header_version.Assign(TICHeaderVersion::BlockLinear);
        tic.block_height.Assign(block_height);
        tic.load_store_hint.Assign(1);
        tic.width_minus_one.Assign(width - 1);
        tic.height_minus_1.Assign(height - 1);
        return tic;
    };

    SECTION("Software DMA upload to uncovered 320x180 colour texture round-trips cleanly") {
        constexpr GPUVAddr gpu_addr = 0x200000;
        constexpr u32 width = 320;
        constexpr u32 height = 180;
        constexpr u32 bpp = 4;
        constexpr u32 block_height = 3;
        f.memory->Map(gpu_addr, 0x10000, 0x40000, Tegra::PTEKind::PITCH, true);

        const TICEntry tic = make_colour_tic(gpu_addr, width, height, block_height);
        const size_t guest_size = VideoCommon::CalculateGuestSizeInBytes(VideoCommon::ImageInfo{tic});
        REQUIRE(guest_size == 245760);

        std::vector<u8> src_linear(size_t{width} * height * bpp);
        for (u32 y = 0; y < height; ++y) {
            for (u32 x = 0; x < width; ++x) {
                const size_t off = (size_t{y} * width + x) * bpp;
                const bool stripe = (x % 8) >= 4 && (x % 8) < 6;
                src_linear[off + 0] = stripe ? 230 : static_cast<u8>((x * 3) & 0xFF);
                src_linear[off + 1] = stripe ? 235 : static_cast<u8>((y * 5) & 0xFF);
                src_linear[off + 2] = stripe ? 240 : static_cast<u8>((x + y) & 0xFF);
                src_linear[off + 3] = 255;
            }
        }

        // Exact MaxwellDMA::CopyPitchToBlockLinear selection and write path on uncovered memory.
        const bool dst_native = f.memory->UsesNativeTiling() &&
                                !f.cache->UsesMaxwellGobLayoutAt(gpu_addr, guest_size);
        std::span<u8> guest_span{f.bytes, guest_size};
        SwizzleSubrect(guest_span, src_linear, bpp, width, height, 1, 0, 0, width, height,
                       block_height, 0, width * bpp, dst_native);
        if (dst_native) {
            f.cache->MarkNativeOrderAt(gpu_addr, guest_size);
        }

        const auto id = Access::ImageForView(*f.cache, tic);
        REQUIRE(id);
        CHECK(Access::Info(*f.cache, id).native_tiling == dst_native);
        CHECK(Access::Info(*f.cache, id).maxwell_gob_layout == !dst_native);

        std::vector<u8> out_linear(src_linear.size(), 0);
        UnswizzleTexture(out_linear, guest_span, bpp, width, height, 1, block_height, 0, 1,
                         Access::Info(*f.cache, id).native_tiling);
        CHECK(std::ranges::equal(out_linear, src_linear));
    }

    SECTION("Software 2D blit into a previously hinted Maxwell-GOB texture switches to native order") {
        constexpr GPUVAddr src_gpu = 0x100000;
        constexpr GPUVAddr dst_gpu = 0x108000;
        constexpr u32 width = 64;
        constexpr u32 height = 8;
        const TICEntry dst_tic = make_colour_tic(dst_gpu, width, height, 0);
        const size_t guest_size = VideoCommon::CalculateGuestSizeInBytes(VideoCommon::ImageInfo{dst_tic});
        REQUIRE(guest_size == 2048);

        // First lookup builds and caches a Maxwell-GOB view.
        const auto gob_id = Access::ImageForView(*f.cache, dst_tic);
        REQUIRE(gob_id);
        REQUIRE(Access::Info(*f.cache, gob_id).maxwell_gob_layout);
        Access::CacheLutView(*f.cache, gob_id, dst_tic);
        REQUIRE(Access::HasCachedView(*f.cache, dst_tic));

        // Populate pitch-linear source bytes and execute SoftwareBlitEngine::Blit to block-linear.
        std::vector<u8> src_linear(size_t{width} * height * 4);
        for (size_t i = 0; i < src_linear.size(); ++i) {
            src_linear[i] = static_cast<u8>((i * 17 + 9) & 0xFF);
        }
        std::memcpy(f.bytes, src_linear.data(), src_linear.size());

        Tegra::Engines::Fermi2D::Surface src{};
        src.format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
        src.linear = Tegra::Engines::Fermi2D::MemoryLayout::Pitch;
        src.pitch = width * 4;
        src.width = width;
        src.height = height;
        src.depth = 1;
        src.addr_lower = static_cast<u32>(src_gpu);

        Tegra::Engines::Fermi2D::Surface dst{};
        dst.format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
        dst.linear = Tegra::Engines::Fermi2D::MemoryLayout::BlockLinear;
        dst.width = width;
        dst.height = height;
        dst.depth = 1;
        dst.addr_lower = static_cast<u32>(dst_gpu);

        Tegra::Engines::Fermi2D::Config cfg{};
        cfg.operation = Tegra::Engines::Fermi2D::Operation::SrcCopy;
        cfg.src_x1 = width;
        cfg.src_y1 = height;
        cfg.dst_x1 = width;
        cfg.dst_y1 = height;

        Tegra::Engines::Blitter::SoftwareBlitEngine blitter{*f.memory};
        std::pair<GPUVAddr, size_t> written_native{};
        REQUIRE(blitter.Blit(src, dst, cfg, &written_native));
        REQUIRE(written_native.first == dst_gpu);
        REQUIRE(written_native.second == guest_size);

        const DAddr dst_cpu = *f.memory->GpuToCpuAddress(dst_gpu);
        f.cache->WriteMemory(dst_cpu, written_native.second);
        f.cache->MarkNativeOrderAt(written_native.first, written_native.second);

        CHECK_FALSE(Access::HasCachedView(*f.cache, dst_tic));
        CHECK_FALSE(f.cache->UsesMaxwellGobLayoutAt(dst_gpu, guest_size));

        const auto native_id = Access::ImageForView(*f.cache, dst_tic);
        REQUIRE(native_id);
        CHECK(native_id != gob_id);
        CHECK_FALSE(Access::Info(*f.cache, native_id).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, native_id).native_tiling);

        std::vector<u8> out_linear(src_linear.size(), 0);
        UnswizzleTexture(out_linear, std::span<const u8>{f.bytes + 0x8000, guest_size}, 4, width,
                         height, 1, 0, 0, 1, Access::Info(*f.cache, native_id).native_tiling);
        CHECK(std::ranges::equal(out_linear, src_linear));
    }

    SECTION("Flushed and deleted GPU-written native colour target keeps native order until guest CPU overwrite") {
        constexpr GPUVAddr gpu_addr = 0x100000;
        const TICEntry tic = make_colour_tic(gpu_addr, 64, 64, 0);
        VideoCommon::ImageInfo native_info{tic};
        native_info.maxwell_gob_layout = false;
        native_info.native_tiling = true;
        const size_t guest_size = VideoCommon::CalculateGuestSizeInBytes(native_info);
        const DAddr cpu_addr = *f.memory->GpuToCpuAddress(gpu_addr);
        const auto id = Access::Insert(*f.cache, native_info, gpu_addr, cpu_addr);
        Access::WriteGpu(*f.cache, id, {});

        // Flush clears GpuModified while guest memory still holds native-order bytes.
        Access::Image(*f.cache, id).flags &= ~VideoCommon::ImageFlagBits::GpuModified;
        CHECK_FALSE(f.cache->UsesMaxwellGobLayoutAt(gpu_addr, guest_size));
        const auto after_flush = Access::ImageForView(*f.cache, tic);
        REQUIRE(after_flush == id);
        CHECK_FALSE(Access::Info(*f.cache, after_flush).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, after_flush).native_tiling);

        // Collector deletion preserves native-order provenance in native_order_pages.
        Access::Delete(*f.cache, id);
        CHECK_FALSE(f.cache->UsesMaxwellGobLayoutAt(gpu_addr, guest_size));
        const auto after_delete = Access::ImageForView(*f.cache, tic);
        REQUIRE(after_delete);
        CHECK_FALSE(Access::Info(*f.cache, after_delete).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, after_delete).native_tiling);

        // Guest CPU write retires native-order provenance so Switch 1 Maxwell-GOB uploads work.
        f.cache->WriteMemory(cpu_addr, guest_size);
        const auto after_cpu_write = Access::ImageForView(*f.cache, tic);
        REQUIRE(after_cpu_write);
        CHECK(after_cpu_write != after_delete);
        CHECK(Access::Info(*f.cache, after_cpu_write).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, after_cpu_write).native_tiling);
    }

    SECTION("Partial native-order coverage does not force a larger hinted Maxwell-GOB atlas native") {
        constexpr GPUVAddr atlas_gpu = 0x100000;
        const TICEntry atlas_tic = make_colour_tic(atlas_gpu, 64, 64, 0);
        const TICEntry small_tic = make_colour_tic(atlas_gpu, 64, 8, 0);
        const size_t atlas_size = VideoCommon::CalculateGuestSizeInBytes(VideoCommon::ImageInfo{atlas_tic});
        const size_t small_size = VideoCommon::CalculateGuestSizeInBytes(VideoCommon::ImageInfo{small_tic});
        REQUIRE(atlas_size == 16384);
        REQUIRE(small_size == 2048);

        const auto atlas_gob_id = Access::ImageForView(*f.cache, atlas_tic);
        REQUIRE(atlas_gob_id);
        REQUIRE(Access::Info(*f.cache, atlas_gob_id).maxwell_gob_layout);
        Access::CacheLutView(*f.cache, atlas_gob_id, atlas_tic);

        // Marking only the first 2 KiB native must keep the 16 KiB atlas in Maxwell-GOB order.
        f.cache->MarkNativeOrderAt(atlas_gpu, small_size);
        CHECK(Access::HasCachedView(*f.cache, atlas_tic));
        CHECK(f.cache->UsesMaxwellGobLayoutAt(atlas_gpu, atlas_size));
        CHECK_FALSE(f.cache->UsesMaxwellGobLayoutAt(atlas_gpu, small_size));

        const auto small_id = Access::ImageForView(*f.cache, small_tic);
        REQUIRE(small_id);
        CHECK_FALSE(Access::Info(*f.cache, small_id).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, small_id).native_tiling);

        const auto atlas_still_gob = Access::ImageForView(*f.cache, atlas_tic);
        REQUIRE(atlas_still_gob == atlas_gob_id);
        CHECK(Access::Info(*f.cache, atlas_still_gob).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, atlas_still_gob).native_tiling);

        // Completing native coverage across the remaining 14 KiB invalidates and flips the atlas.
        f.cache->MarkNativeOrderAt(atlas_gpu + small_size, atlas_size - small_size);
        CHECK_FALSE(Access::HasCachedView(*f.cache, atlas_tic));
        CHECK_FALSE(f.cache->UsesMaxwellGobLayoutAt(atlas_gpu, atlas_size));
        const auto atlas_now_native = Access::ImageForView(*f.cache, atlas_tic);
        REQUIRE(atlas_now_native);
        CHECK(atlas_now_native != atlas_gob_id);
        CHECK_FALSE(Access::Info(*f.cache, atlas_now_native).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, atlas_now_native).native_tiling);
    }

    SECTION("Hinted R8 upload respects full-range native-order provenance and retires on CPU write") {
        constexpr GPUVAddr gpu_addr = 0x104000;
        TICEntry r8_tic{};
        r8_tic.address_low = static_cast<u32>(gpu_addr);
        r8_tic.format.Assign(TextureFormat::R8);
        r8_tic.r_type.Assign(ComponentType::UNORM);
        r8_tic.g_type.Assign(ComponentType::UNORM);
        r8_tic.b_type.Assign(ComponentType::UNORM);
        r8_tic.a_type.Assign(ComponentType::UNORM);
        r8_tic.texture_type.Assign(TextureType::Texture2D);
        r8_tic.header_version.Assign(TICHeaderVersion::BlockLinear);
        r8_tic.load_store_hint.Assign(1);
        r8_tic.width_minus_one.Assign(63);
        r8_tic.height_minus_1.Assign(63);
        const size_t guest_size = VideoCommon::CalculateGuestSizeInBytes(VideoCommon::ImageInfo{r8_tic});
        REQUIRE(guest_size == 4096);
        const DAddr cpu_addr = *f.memory->GpuToCpuAddress(gpu_addr);

        // Partial native mark leaves the 4 KiB R8 upload in Maxwell-GOB order.
        f.cache->MarkNativeOrderAt(gpu_addr, 2048);
        const auto partial_id = Access::ImageForView(*f.cache, r8_tic);
        REQUIRE(partial_id);
        CHECK(Access::Info(*f.cache, partial_id).maxwell_gob_layout);

        // Full native coverage switches the lookup to native order.
        f.cache->MarkNativeOrderAt(gpu_addr + 2048, 2048);
        const auto native_id = Access::ImageForView(*f.cache, r8_tic);
        REQUIRE(native_id);
        CHECK(native_id != partial_id);
        CHECK_FALSE(Access::Info(*f.cache, native_id).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, native_id).native_tiling);

        // Guest CPU write retires native order back to Maxwell-GOB.
        f.cache->WriteMemory(cpu_addr, guest_size);
        const auto retired_id = Access::ImageForView(*f.cache, r8_tic);
        REQUIRE(retired_id);
        CHECK(retired_id != native_id);
        CHECK(Access::Info(*f.cache, retired_id).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, retired_id).native_tiling);
    }

    SECTION("Provenance retirement invalidates cached native views through the descriptor table") {
        constexpr GPUVAddr tex_gpu = 0x108000;
        constexpr GPUVAddr tic_table_gpu = 0x10C000;
        const TICEntry tic = make_colour_tic(tex_gpu, 64, 8, 0);
        const size_t guest_size = VideoCommon::CalculateGuestSizeInBytes(VideoCommon::ImageInfo{tic});
        REQUIRE(guest_size == 2048);
        const DAddr tex_cpu = *f.memory->GpuToCpuAddress(tex_gpu);

        std::memcpy(f.bytes + 0xC000, &tic, sizeof(tic));
        Access::ImageTable(*f.cache).Refresh(tic_table_gpu, 4);

        f.cache->MarkNativeOrderAt(tex_gpu, guest_size);
        std::array views{
            VideoCommon::ImageViewInOut{.index = 0, .id = VideoCommon::NULL_IMAGE_VIEW_ID}};
        f.cache->FillImageViews(views, false, false);
        REQUIRE(views[0].id != VideoCommon::NULL_IMAGE_VIEW_ID);
        const auto native_id = f.cache->GetImageView(views[0].id).image_id;
        REQUIRE(native_id);
        CHECK_FALSE(Access::Info(*f.cache, native_id).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, native_id).native_tiling);
        CHECK(Access::HasCachedView(*f.cache, tic));

        // Guest CPU replaces texture bytes without changing the TIC descriptor.
        f.cache->WriteMemory(tex_cpu, guest_size);
        CHECK_FALSE(Access::HasCachedView(*f.cache, tic));

        views[0].id = VideoCommon::NULL_IMAGE_VIEW_ID;
        f.cache->FillImageViews(views, false, false);
        REQUIRE(views[0].id != VideoCommon::NULL_IMAGE_VIEW_ID);
        const auto retired_id = f.cache->GetImageView(views[0].id).image_id;
        REQUIRE(retired_id);
        CHECK(retired_id != native_id);
        CHECK(Access::Info(*f.cache, retired_id).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, retired_id).native_tiling);

        // Same retirement through the descriptor table for the xenoblade_gob (R8) branch.
        constexpr GPUVAddr r8_gpu = 0x109000;
        TICEntry r8_tic = make_colour_tic(r8_gpu, 64, 8, 0);
        r8_tic.format.Assign(TextureFormat::R8);
        const size_t r8_size = VideoCommon::CalculateGuestSizeInBytes(VideoCommon::ImageInfo{r8_tic});
        REQUIRE(r8_size == 512);
        const DAddr r8_cpu = *f.memory->GpuToCpuAddress(r8_gpu);

        std::memcpy(f.bytes + 0xC000 + sizeof(TICEntry), &r8_tic, sizeof(r8_tic));
        Access::ImageTable(*f.cache).Refresh(tic_table_gpu, 4);

        f.cache->MarkNativeOrderAt(r8_gpu, r8_size);
        std::array r8_views{
            VideoCommon::ImageViewInOut{.index = 1, .id = VideoCommon::NULL_IMAGE_VIEW_ID}};
        f.cache->FillImageViews(r8_views, false, false);
        REQUIRE(r8_views[0].id != VideoCommon::NULL_IMAGE_VIEW_ID);
        const auto r8_native_id = f.cache->GetImageView(r8_views[0].id).image_id;
        REQUIRE(r8_native_id);
        CHECK_FALSE(Access::Info(*f.cache, r8_native_id).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, r8_native_id).native_tiling);
        CHECK(Access::HasCachedView(*f.cache, r8_tic));

        f.cache->WriteMemory(r8_cpu, r8_size);
        CHECK_FALSE(Access::HasCachedView(*f.cache, r8_tic));

        r8_views[0].id = VideoCommon::NULL_IMAGE_VIEW_ID;
        f.cache->FillImageViews(r8_views, false, false);
        REQUIRE(r8_views[0].id != VideoCommon::NULL_IMAGE_VIEW_ID);
        const auto r8_retired_id = f.cache->GetImageView(r8_views[0].id).image_id;
        REQUIRE(r8_retired_id);
        CHECK(r8_retired_id != r8_native_id);
        CHECK(Access::Info(*f.cache, r8_retired_id).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, r8_retired_id).native_tiling);
    }

    SECTION("Split-mapped textures require coverage of every mapped device piece") {
        // Map GPU 0x300000..0x308000 (32 KiB) across two non-contiguous 16 KiB device pieces
        // separated by an unrelated 16 KiB gap at device 0x14000..0x18000.
        constexpr GPUVAddr split_gpu = 0x300000;
        constexpr GPUVAddr piece1_gpu = 0x304000;
        constexpr GPUVAddr gap_gpu = 0x310000;
        constexpr GPUVAddr tic_table_gpu = 0x10C000;
        f.memory->Map(split_gpu, 0x10000, 0x4000, Tegra::PTEKind::PITCH, false);
        f.memory->Map(piece1_gpu, 0x18000, 0x4000, Tegra::PTEKind::PITCH, false);
        f.memory->Map(gap_gpu, 0x14000, 0x4000, Tegra::PTEKind::PITCH, false);

        const TICEntry split_tic = make_colour_tic(split_gpu, 64, 128, 0);
        const size_t guest_size =
            VideoCommon::CalculateGuestSizeInBytes(VideoCommon::ImageInfo{split_tic});
        REQUIRE(guest_size == 0x8000);

        // Mark piece 0 (0x10000..0x14000) and the unrelated gap (0x14000..0x18000) native,
        // leaving piece 1 (0x18000..0x1C000) unmarked.
        f.cache->MarkNativeOrderAt(split_gpu, 0x4000);
        f.cache->MarkNativeOrderAt(gap_gpu, 0x4000);

        // Flat [0x10000, 0x18000) is marked, but piece 1 is not: the split texture stays Maxwell.
        std::memcpy(f.bytes + 0xC000, &split_tic, sizeof(split_tic));
        Access::ImageTable(*f.cache).Refresh(tic_table_gpu, 4);
        std::array views{
            VideoCommon::ImageViewInOut{.index = 0, .id = VideoCommon::NULL_IMAGE_VIEW_ID}};
        f.cache->FillImageViews(views, false, false);
        REQUIRE(views[0].id != VideoCommon::NULL_IMAGE_VIEW_ID);
        const auto split_gob_id = f.cache->GetImageView(views[0].id).image_id;
        REQUIRE(split_gob_id);
        CHECK(Access::Info(*f.cache, split_gob_id).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, split_gob_id).native_tiling);
        CHECK(f.cache->UsesMaxwellGobLayoutAt(split_gpu, guest_size));

        // Re-marking only piece 0 must not falsely invalidate the split Maxwell-GOB view.
        f.cache->MarkNativeOrderAt(split_gpu, 0x4000);
        CHECK(Access::HasCachedView(*f.cache, split_tic));

        // Clear the unrelated gap and mark piece 1 native: now both actual pieces are native while
        // the gap between them is unmarked.
        f.cache->WriteMemory(0x14000, 0x4000);
        f.cache->MarkNativeOrderAt(piece1_gpu, 0x4000);
        CHECK_FALSE(Access::HasCachedView(*f.cache, split_tic));
        CHECK_FALSE(f.cache->UsesMaxwellGobLayoutAt(split_gpu, guest_size));

        views[0].id = VideoCommon::NULL_IMAGE_VIEW_ID;
        f.cache->FillImageViews(views, false, false);
        REQUIRE(views[0].id != VideoCommon::NULL_IMAGE_VIEW_ID);
        const auto split_native_id = f.cache->GetImageView(views[0].id).image_id;
        REQUIRE(split_native_id);
        CHECK(split_native_id != split_gob_id);
        CHECK_FALSE(Access::Info(*f.cache, split_native_id).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, split_native_id).native_tiling);
    }

    SECTION("Flushed live native R8 render target stays native for hinted lookups") {
        constexpr GPUVAddr r8_gpu = 0x105000;
        TICEntry r8_tic = make_colour_tic(r8_gpu, 64, 64, 0);
        r8_tic.format.Assign(TextureFormat::R8);
        const VideoCommon::ImageInfo r8_info{r8_tic};
        const size_t guest_size = VideoCommon::CalculateGuestSizeInBytes(r8_info);
        REQUIRE(guest_size == 4096);
        const DAddr r8_cpu = *f.memory->GpuToCpuAddress(r8_gpu);

        VideoCommon::ImageInfo native_r8_info = r8_info;
        native_r8_info.maxwell_gob_layout = false;
        native_r8_info.native_tiling = true;
        const auto rt_id = Access::Insert(*f.cache, native_r8_info, r8_gpu, r8_cpu);
        REQUIRE(rt_id);
        Access::Image(*f.cache, rt_id).gpu_written = true;
        Access::Image(*f.cache, rt_id).flags &=
            ~(VideoCommon::ImageFlagBits::CpuModified | VideoCommon::ImageFlagBits::GpuModified);

        const auto live_id = Access::ImageForView(*f.cache, r8_tic);
        REQUIRE(live_id);
        CHECK_FALSE(Access::Info(*f.cache, live_id).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, live_id).native_tiling);

        // Guest CPU write retires the flushed live R8 target back to Maxwell-GOB.
        f.cache->WriteMemory(r8_cpu, guest_size);
        const auto retired_id = Access::ImageForView(*f.cache, r8_tic);
        REQUIRE(retired_id);
        CHECK(Access::Info(*f.cache, retired_id).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, retired_id).native_tiling);
    }

    SECTION("Evicting a flushed native array with CPU-replaced layers preserves retirement") {
        constexpr GPUVAddr array_gpu = 0x100000;
        TICEntry layer0_tic = make_colour_tic(array_gpu, 64, 64, 0);
        const size_t layer_size =
            VideoCommon::CalculateGuestSizeInBytes(VideoCommon::ImageInfo{layer0_tic});
        REQUIRE(layer_size == 16384);
        TICEntry layer1_tic = make_colour_tic(array_gpu + layer_size, 64, 64, 0);

        VideoCommon::ImageInfo array_info{layer0_tic};
        array_info.type = VideoCommon::ImageType::e2D;
        array_info.resources.layers = 2;
        array_info.layer_stride = static_cast<u32>(layer_size);
        array_info.maxwell_gob_layout = false;
        array_info.native_tiling = true;

        const DAddr array_cpu = *f.memory->GpuToCpuAddress(array_gpu);
        const auto array_id = Access::Insert(*f.cache, array_info, array_gpu, array_cpu);
        REQUIRE(array_id);
        auto& array_img = Access::Image(*f.cache, array_id);
        array_img.gpu_written = true;
        array_img.flags &=
            ~(VideoCommon::ImageFlagBits::CpuModified | VideoCommon::ImageFlagBits::GpuModified);

        // Simulate guest CPU replacing layer 1 while layer 0 stays GPU-written native.
        array_img.flags |= VideoCommon::ImageFlagBits::CpuModified;
        array_img.dirty_layers.assign(1, u64{1} << 1);

        // While live, layer 0 stays native and CPU-replaced layer 1 takes Maxwell-GOB.
        const auto live_l0 = Access::ImageForView(*f.cache, layer0_tic);
        const auto live_l1 = Access::ImageForView(*f.cache, layer1_tic);
        REQUIRE(live_l0);
        REQUIRE(live_l1);
        CHECK_FALSE(Access::Info(*f.cache, live_l0).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, live_l0).native_tiling);
        CHECK(Access::Info(*f.cache, live_l1).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, live_l1).native_tiling);

        // Evicting the array must preserve native provenance on layer 0 without restoring it over
        // CPU-replaced layer 1.
        Access::Delete(*f.cache, array_id);
        const auto post_l0 = Access::ImageForView(*f.cache, layer0_tic);
        const auto post_l1 = Access::ImageForView(*f.cache, layer1_tic);
        REQUIRE(post_l0);
        REQUIRE(post_l1);
        CHECK_FALSE(Access::Info(*f.cache, post_l0).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, post_l0).native_tiling);
        CHECK(Access::Info(*f.cache, post_l1).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, post_l1).native_tiling);

        // Same exclusion for pending dirty_ranges on eviction.
        constexpr GPUVAddr range_gpu = 0x108000;
        TICEntry half0_tic = make_colour_tic(range_gpu, 64, 32, 0);
        const size_t half_size =
            VideoCommon::CalculateGuestSizeInBytes(VideoCommon::ImageInfo{half0_tic});
        REQUIRE(half_size == 8192);
        TICEntry half1_tic = make_colour_tic(range_gpu + half_size, 64, 32, 0);

        VideoCommon::ImageInfo range_info = VideoCommon::ImageInfo{make_colour_tic(range_gpu, 64, 64, 0)};
        range_info.maxwell_gob_layout = false;
        range_info.native_tiling = true;
        const DAddr range_cpu = *f.memory->GpuToCpuAddress(range_gpu);
        const auto range_id = Access::Insert(*f.cache, range_info, range_gpu, range_cpu);
        REQUIRE(range_id);
        auto& range_img = Access::Image(*f.cache, range_id);
        range_img.gpu_written = true;
        range_img.flags &=
            ~(VideoCommon::ImageFlagBits::CpuModified | VideoCommon::ImageFlagBits::GpuModified);
        range_img.flags |= VideoCommon::ImageFlagBits::CpuModified;
        range_img.dirty_ranges.emplace_back(half_size, half_size);

        Access::Delete(*f.cache, range_id);
        const auto post_h0 = Access::ImageForView(*f.cache, half0_tic);
        const auto post_h1 = Access::ImageForView(*f.cache, half1_tic);
        REQUIRE(post_h0);
        REQUIRE(post_h1);
        CHECK_FALSE(Access::Info(*f.cache, post_h0).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, post_h0).native_tiling);
        CHECK(Access::Info(*f.cache, post_h1).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, post_h1).native_tiling);
    }

    SECTION("CPU-replaced layer stays Maxwell-GOB across RefreshContents/UploadWrittenLayers and eviction") {
        // Production path for #4982118523: flushed native array eligible for layer uploads
        // (StreamedLayers -> UploadsByLayer -> MarkLayersWritten -> UploadWrittenLayers).
        f.runtime.allow_cpu_uploads = true;
        constexpr GPUVAddr array_gpu = 0x100000;
        TICEntry layer0_tic = make_colour_tic(array_gpu, 64, 64, 0);
        const VideoCommon::ImageInfo layer0_info{layer0_tic};
        const size_t layer_size = VideoCommon::CalculateGuestSizeInBytes(layer0_info);
        REQUIRE(layer_size == 16384);
        TICEntry layer1_tic = make_colour_tic(array_gpu + layer_size, 64, 64, 0);
        const DAddr array_cpu = *f.memory->GpuToCpuAddress(array_gpu);
        const DAddr layer1_cpu = *f.memory->GpuToCpuAddress(array_gpu + layer_size);

        VideoCommon::ImageInfo array_info = layer0_info;
        array_info.type = VideoCommon::ImageType::e2D;
        array_info.resources.layers = 2;
        array_info.layer_stride = static_cast<u32>(layer_size);
        array_info.maxwell_gob_layout = false;
        array_info.native_tiling = true;

        const auto array_id = Access::Insert(*f.cache, array_info, array_gpu, array_cpu);
        REQUIRE(array_id);
        auto& array_img = Access::Image(*f.cache, array_id);
        array_img.flags |= VideoCommon::ImageFlagBits::StreamedLayers;
        array_img.gpu_written = true;
        array_img.flags &=
            ~(VideoCommon::ImageFlagBits::CpuModified | VideoCommon::ImageFlagBits::GpuModified);

        // Write known Maxwell-GOB bytes into layer 1 guest memory and notify via WriteMemory.
        std::vector<u8> linear(layer_size);
        for (size_t i = 0; i < linear.size(); ++i) {
            linear[i] = static_cast<u8>((i * 37 + 11) & 0xFF);
        }
        std::vector<u8> maxwell_bytes(layer_size);
        Tegra::Texture::SwizzleSubrect(maxwell_bytes, linear, 4, 64, 64, 1, 0, 0, 64, 64, 0, 0,
                                       64 * 4, false);
        std::memcpy(f.bytes + layer_size, maxwell_bytes.data(), layer_size);
        f.cache->WriteMemory(layer1_cpu, layer_size);
        REQUIRE(True(array_img.flags & VideoCommon::ImageFlagBits::CpuModified));
        REQUIRE_FALSE(array_img.dirty_layers.empty());

        // Complete RefreshContents -> UploadWrittenLayers so CpuModified and dirty_layers clear.
        Access::RefreshContents(*f.cache, array_id);
        REQUIRE(False(array_img.flags & VideoCommon::ImageFlagBits::CpuModified));
        REQUIRE(array_img.dirty_layers.empty());

        // Host native upload reads guest memory and does not rewrite guest bytes to native order.
        CHECK(std::memcmp(f.bytes + layer_size, maxwell_bytes.data(), layer_size) == 0);

        // While live after refresh, untouched layer 0 stays native and layer 1 stays Maxwell-GOB.
        const auto live_l0 = Access::ImageForView(*f.cache, layer0_tic);
        const auto live_l1 = Access::ImageForView(*f.cache, layer1_tic);
        REQUIRE(live_l0);
        REQUIRE(live_l1);
        CHECK_FALSE(Access::Info(*f.cache, live_l0).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, live_l0).native_tiling);
        CHECK(Access::Info(*f.cache, live_l1).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, live_l1).native_tiling);

        // Eviction must still keep layer 0 native and NOT restore native provenance over layer 1.
        Access::Delete(*f.cache, array_id);
        const auto post_l0 = Access::ImageForView(*f.cache, layer0_tic);
        const auto post_l1 = Access::ImageForView(*f.cache, layer1_tic);
        REQUIRE(post_l0);
        REQUIRE(post_l1);
        CHECK_FALSE(Access::Info(*f.cache, post_l0).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, post_l0).native_tiling);
        CHECK(Access::Info(*f.cache, post_l1).maxwell_gob_layout);
        CHECK_FALSE(Access::Info(*f.cache, post_l1).native_tiling);

        // Unswizzling layer 1 using the selected layout must recover the exact linear bytes.
        std::vector<u8> decoded(layer_size);
        Tegra::Texture::UnswizzleSubrect(
            decoded, std::span<const u8>(f.bytes + layer_size, layer_size), 4, 64, 64, 1, 0, 0, 64,
            64, 0, 0, 64 * 4, Access::Info(*f.cache, post_l1).native_tiling);
        CHECK(decoded == linear);
    }

    SECTION("Two partial native targets evicted over a cached Maxwell atlas invalidate it only when complete") {
        // Production path for #4982118513: cached Maxwell-GOB atlas overlapped by two half-sized
        // native targets that individually do not cover the atlas.
        constexpr GPUVAddr atlas_gpu = 0x100000;
        constexpr GPUVAddr tic_table_gpu = 0x10C000;
        const TICEntry atlas_tic = make_colour_tic(atlas_gpu, 64, 64, 0);
        const size_t atlas_size =
            VideoCommon::CalculateGuestSizeInBytes(VideoCommon::ImageInfo{atlas_tic});
        REQUIRE(atlas_size == 16384);
        const size_t half_size = atlas_size / 2;

        std::memcpy(f.bytes + 0xC000, &atlas_tic, sizeof(atlas_tic));
        Access::ImageTable(*f.cache).Refresh(tic_table_gpu, 4);
        std::array views{
            VideoCommon::ImageViewInOut{.index = 0, .id = VideoCommon::NULL_IMAGE_VIEW_ID}};
        f.cache->FillImageViews(views, false, false);
        REQUIRE(views[0].id != VideoCommon::NULL_IMAGE_VIEW_ID);
        const auto atlas_gob_id = f.cache->GetImageView(views[0].id).image_id;
        REQUIRE(atlas_gob_id);
        CHECK(Access::Info(*f.cache, atlas_gob_id).maxwell_gob_layout);
        CHECK(Access::HasCachedView(*f.cache, atlas_tic));

        auto make_half_rt = [&](GPUVAddr gpu_addr) {
            VideoCommon::ImageInfo info{make_colour_tic(gpu_addr, 64, 32, 0)};
            info.maxwell_gob_layout = false;
            info.native_tiling = true;
            const DAddr cpu_addr = *f.memory->GpuToCpuAddress(gpu_addr);
            const auto id = Access::Insert(*f.cache, info, gpu_addr, cpu_addr);
            REQUIRE(id);
            Access::LinkOverlap(*f.cache, id, atlas_gob_id);
            Access::WriteGpu(*f.cache, id, {});
            return id;
        };
        const auto rt0_id = make_half_rt(atlas_gpu);
        const auto rt1_id = make_half_rt(atlas_gpu + half_size);

        // Neither partial target alone covers the atlas, so the cached Maxwell atlas survives.
        CHECK(Access::HasCachedView(*f.cache, atlas_tic));

        // Flush both targets (GpuModified cleared, gpu_written retained).
        Access::Image(*f.cache, rt0_id).flags &= ~VideoCommon::ImageFlagBits::GpuModified;
        Access::Image(*f.cache, rt1_id).flags &= ~VideoCommon::ImageFlagBits::GpuModified;

        // Evicting only the first target leaves half uncovered: cached atlas must stay cached.
        Access::Delete(*f.cache, rt0_id);
        CHECK(Access::HasCachedView(*f.cache, atlas_tic));
        const auto partial_fresh = Access::ImageForView(*f.cache, atlas_tic);
        CHECK(Access::Info(*f.cache, partial_fresh).maxwell_gob_layout);

        // Evicting the second target completes full native coverage: cached and fresh lookups
        // must agree on native order.
        Access::Delete(*f.cache, rt1_id);
        CHECK_FALSE(Access::HasCachedView(*f.cache, atlas_tic));

        views[0].id = VideoCommon::NULL_IMAGE_VIEW_ID;
        f.cache->FillImageViews(views, false, false);
        REQUIRE(views[0].id != VideoCommon::NULL_IMAGE_VIEW_ID);
        const auto cached_id = f.cache->GetImageView(views[0].id).image_id;
        const auto fresh_id = Access::ImageForView(*f.cache, atlas_tic);
        REQUIRE(cached_id);
        REQUIRE(fresh_id);
        CHECK(cached_id == fresh_id);
        CHECK_FALSE(Access::Info(*f.cache, cached_id).maxwell_gob_layout);
        CHECK(Access::Info(*f.cache, cached_id).native_tiling);
    }

    SECTION("Split Maxwell atlas agrees across cached and fresh lookups") {
        constexpr GPUVAddr gpu = 0x300000;
        constexpr size_t piece = 0x4000;
        f.memory->Map(gpu, 0x10000, piece, Tegra::PTEKind::PITCH, false);
        f.memory->Map(gpu + piece, 0x18000, piece, Tegra::PTEKind::PITCH, false);
        const TICEntry tic = make_colour_tic(gpu, 64, 128);
        REQUIRE(VideoCommon::CalculateGuestSizeInBytes(VideoCommon::ImageInfo{tic}) == 2 * piece);
        const auto pieces = f.memory->GetSubmappedDeviceRange(gpu, 2 * piece);
        REQUIRE(pieces.size() == 2);
        REQUIRE(pieces[0].first == 0x10000);
        REQUIRE(pieces[1].first == 0x18000);
        std::memcpy(f.bytes + 0xC000, &tic, sizeof(tic));
        Access::ImageTable(*f.cache).Refresh(0x10C000, 4);
        const auto lookup = [&] {
            std::array views{
                VideoCommon::ImageViewInOut{.index = 0, .id = VideoCommon::NULL_IMAGE_VIEW_ID}};
            f.cache->FillImageViews(views, false, false);
            return views[0].id != VideoCommon::NULL_IMAGE_VIEW_ID
                       ? f.cache->GetImageView(views[0].id).image_id
                       : VideoCommon::ImageId{};
        };
        const auto atlas = lookup();
        REQUIRE(atlas);
        REQUIRE(True(Access::Image(*f.cache, atlas).flags &
                     VideoCommon::ImageFlagBits::NonContiguous));
        REQUIRE(Access::Info(*f.cache, atlas).maxwell_gob_layout);
        REQUIRE(Access::HasCachedView(*f.cache, tic));
        const auto write = [&](GPUVAddr addr) {
            VideoCommon::ImageInfo info{make_colour_tic(addr, 64, 64)};
            info.maxwell_gob_layout = false;
            info.native_tiling = true;
            bool retry = false;
            const auto id = Access::FindOrInsert(*f.cache, info, addr, retry);
            REQUIRE(id);
            REQUIRE_FALSE(retry);
            REQUIRE(id != atlas);
            REQUIRE(Access::Image(*f.cache, id).guest_size_bytes == piece);
            Access::WriteGpu(*f.cache, id, std::vector<u8>(piece, addr == gpu ? 0x31 : 0x62));
            return id;
        };
        const auto flush = [&](VideoCommon::ImageId id) {
            Access::Image(*f.cache, id).flags &= ~VideoCommon::ImageFlagBits::GpuModified;
        };
        const auto check = [&](bool native) {
            CHECK(Access::HasCachedView(*f.cache, tic) == !native);
            const auto cached = lookup();
            const auto fresh = Access::ImageForView(*f.cache, tic);
            REQUIRE(cached);
            REQUIRE(fresh);
            REQUIRE(fresh != VideoCommon::NULL_IMAGE_ID);
            CHECK(cached == fresh);
            CHECK(Access::Info(*f.cache, cached).native_tiling == native);
            CHECK(Access::Info(*f.cache, fresh).maxwell_gob_layout == !native);
        };

        const auto first = write(gpu);
        REQUIRE(Access::HasCachedView(*f.cache, tic));
        SECTION("Incomplete coverage") {
            flush(first);
            check(false);
        }
        SECTION("A stored mark completes live coverage") {
            flush(first);
            f.cache->MarkNativeOrderAt(gpu + piece, piece);
            check(true);
        }
        SECTION("A repeat native write supersedes the newer Maxwell atlas") {
            flush(first);
            Access::WriteGpu(*f.cache, atlas, std::vector<u8>(2 * piece, 0xA1));
            std::fill_n(f.bytes + 0x8000, piece, 0x62);
            f.cache->MarkNativeOrderAt(gpu + piece, piece);
            REQUIRE(Access::HasCachedView(*f.cache, tic));
            REQUIRE(Access::ImageForView(*f.cache, tic) == atlas);

            Access::WriteGpu(*f.cache, first, std::vector<u8>(piece, 0xB2));
            CHECK_FALSE(Access::HasCachedView(*f.cache, tic));
            REQUIRE_FALSE(lookup());
            f.runtime.completed_tick = f.runtime.current_tick;
            Access::PollWritebacks(*f.cache);
            flush(first);
            check(true);
            REQUIRE(f.runtime.staging.size() == 2 * piece);
            CHECK(f.runtime.staging[0] == 0xB2);
            CHECK(f.runtime.staging[piece] == 0x62);
        }
        SECTION("A live write completes stored coverage") {
            flush(first);
            Access::Delete(*f.cache, first);
            REQUIRE(Access::HasCachedView(*f.cache, tic));
            write(gpu + piece);
            REQUIRE_FALSE(lookup());
            f.runtime.completed_tick = f.runtime.current_tick;
            Access::PollWritebacks(*f.cache);
            CHECK(f.bytes[0x8000] == 0x62);
            check(true);
        }
        SECTION("Two native targets") {
            const auto second = write(gpu + piece);
            REQUIRE(first != second);
            SECTION("Both GPU modified") {
                f.runtime.separate_downloads = true;
                REQUIRE_FALSE(lookup());
                f.runtime.completed_tick = f.runtime.current_tick;
                Access::PollWritebacks(*f.cache);
                REQUIRE_FALSE(lookup());
                Access::PollWritebacks(*f.cache);
                CHECK(f.runtime.downloads == 2);
                CHECK(f.bytes[0] == 0x31);
                CHECK(f.bytes[0x8000] == 0x62);
                CHECK(f.bytes[0x4000] == 0);
                check(true);
                REQUIRE(f.runtime.staging.size() == 2 * piece);
                CHECK(f.runtime.staging[0] == 0x31);
                CHECK(f.runtime.staging[piece] == 0x62);
            }
            SECTION("Both live after flush") {
                flush(first);
                flush(second);
                check(true);
            }
            SECTION("One evicted") {
                flush(first);
                flush(second);
                Access::Delete(*f.cache, first);
                check(true);
            }
            SECTION("Both evicted") {
                flush(first);
                flush(second);
                Access::Delete(*f.cache, first);
                Access::Delete(*f.cache, second);
                check(true);
            }
        }
    }

    SECTION("A split atlas reads a native layer without overwriting its CPU-written sibling") {
        using namespace VideoCommon;
        constexpr GPUVAddr gpu = 0x300000;
        constexpr GPUVAddr array_gpu = 0x400000;
        constexpr size_t piece = 0x4000;
        f.memory->Map(gpu, 0x20000, piece, Tegra::PTEKind::PITCH, false);
        f.memory->Map(gpu + piece, 0x10000, piece, Tegra::PTEKind::PITCH, false);
        f.memory->Map(array_gpu, 0x20000, 2048 * piece, Tegra::PTEKind::PITCH, true);
        ImageInfo info{make_colour_tic(array_gpu, 64, 64)};
        info.native_tiling = true;
        info.maxwell_gob_layout = false;
        info.resources.layers = 2048;
        info.layer_stride = piece;
        const auto target = Access::Insert(*f.cache, info, array_gpu, 0x20000);
        auto& image = Access::Image(*f.cache, target);
        REQUIRE(Access::UploadsByLayer<Policy>(image));
        Access::WriteGpu(*f.cache, target, std::vector<u8>(piece, 0x31));
        std::fill_n(f.bytes + 0x14000, piece, 0x99);
        f.cache->WriteMemory(0x24000, piece);
        REQUIRE(True(image.flags & ImageFlagBits::CpuModified));
        REQUIRE(HasNativeGpuWrittenLayoutAt(image, 0x20000, piece));
        REQUIRE_FALSE(HasNativeGpuWrittenLayoutAt(image, 0x24000, piece));
        std::fill_n(f.bytes, piece, 0x62);
        f.cache->MarkNativeOrderAt(gpu + piece, piece);

        const auto tic = make_colour_tic(gpu, 64, 128);
        std::memcpy(f.bytes + 0xC000, &tic, sizeof(tic));
        Access::ImageTable(*f.cache).Refresh(0x10C000, 4);
        std::array views{ImageViewInOut{.index = 0, .id = NULL_IMAGE_VIEW_ID}};
        f.cache->FillImageViews(views, false, false);
        REQUIRE(views[0].id == NULL_IMAGE_VIEW_ID);
        REQUIRE(f.runtime.downloads == 1);
        CHECK(f.runtime.staging.size() == piece);
        f.runtime.completed_tick = f.runtime.current_tick;
        Access::PollWritebacks(*f.cache);
        CHECK(f.bytes[0x10000] == 0x31);
        CHECK(std::all_of(f.bytes + 0x14000, f.bytes + 0x18000, [](u8 b) { return b == 0x99; }));
        f.cache->FillImageViews(views, false, false);
        REQUIRE(views[0].id != NULL_IMAGE_VIEW_ID);
        const auto cached = f.cache->GetImageView(views[0].id).image_id;
        CHECK(cached == Access::ImageForView(*f.cache, tic));
        CHECK(Access::Info(*f.cache, cached).native_tiling);
        REQUIRE(f.runtime.staging.size() == 2 * piece);
        CHECK(f.runtime.staging[0] == 0x31);
        CHECK(f.runtime.staging[piece] == 0x62);
    }

    SECTION("Collector publishes native order only for targets written back to the guest") {
        using namespace VideoCommon;
        constexpr GPUVAddr gpu = 0x100000;
        constexpr size_t size = 0x4000;
        const bool discard = GENERATE(false, true);
        CAPTURE(discard);
        f.runtime.allow_finish = true;
        f.runtime.separate_downloads = true;
        const auto tic = make_colour_tic(gpu, 64, 64);
        ImageInfo info{tic};
        info.native_tiling = true;
        info.maxwell_gob_layout = false;
        f.bytes[0x20] = 0x51;
        f.bytes[0x40] = 0x73;
        bool retry = false;
        const auto target = Access::FindOrInsert(*f.cache, info, gpu, retry);
        REQUIRE(target);
        REQUIRE_FALSE(retry);
        if (discard) {
            const auto left = Access::ImageForView(*f.cache, make_colour_tic(gpu, 64, 32));
            const auto right =
                Access::ImageForView(*f.cache, make_colour_tic(gpu + size / 2, 64, 32));
            REQUIRE(left != right);
        }
        REQUIRE(True(Access::Image(*f.cache, target).flags & ImageFlagBits::BadOverlap) == discard);
        std::vector<u8> pixels(size);
        pixels[16] = 0xB7;
        Access::WriteGpu(*f.cache, target, std::move(pixels));
        Access::CollectOutOfMemory(*f.cache);
        REQUIRE(Access::ImagesIn(*f.cache, 0x10000, size) == 0);
        CHECK(f.runtime.downloads == (discard ? 0 : 1));
        CHECK(f.bytes[0x20] == (discard ? 0x51 : 0));
        CHECK(f.bytes[0x40] == (discard ? 0x73 : 0xB7));

        std::memcpy(f.bytes + 0xC000, &tic, sizeof(tic));
        Access::ImageTable(*f.cache).Refresh(0x10C000, 4);
        std::array views{ImageViewInOut{.index = 0, .id = NULL_IMAGE_VIEW_ID}};
        f.cache->FillImageViews(views, false, false);
        REQUIRE(views[0].id != NULL_IMAGE_VIEW_ID);
        const auto cached = f.cache->GetImageView(views[0].id).image_id;
        CHECK(cached == Access::ImageForView(*f.cache, tic));
        CHECK(Access::Info(*f.cache, cached).maxwell_gob_layout == discard);
        REQUIRE(f.runtime.staging.size() == size);
        CHECK(f.runtime.staging[16] == (discard ? 0x51 : 0xB7));
    }
}

TEST_CASE("NativeOrderRanges::Covers distinguishes full coverage from partial coverage",
          "[video_core][texture_cache][gob_layout]") {
    VideoCommon::NativeOrderRanges ranges;
    const auto noop = [](DAddr, u64) {};

    CHECK_FALSE(ranges.Covers(0x10000, 0));
    CHECK_FALSE(ranges.Covers(0x10000, 2048));

    // Sub-page mark covers only the marked half.
    ranges.Mark(0x10000, 2048, noop);
    CHECK(ranges.Covers(0x10000, 2048));
    CHECK(ranges.Covers(0x10200, 1024));
    CHECK_FALSE(ranges.Covers(0x10000, 4096));
    CHECK_FALSE(ranges.Covers(0x10800, 2048));

    // Completing the page promotes coverage to the whole 4 KiB page.
    ranges.Mark(0x10800, 2048, noop);
    CHECK(ranges.Covers(0x10000, 4096));
    CHECK(ranges.Covers(0x10800, 2048));

    // Multi-page range spanning partial head, full middle page, and partial tail.
    ranges.Mark(0x20800, 0x2000, noop);
    CHECK(ranges.Covers(0x20800, 0x2000));
    CHECK(ranges.Covers(0x21000, 0x1000));
    CHECK_FALSE(ranges.Covers(0x20000, 0x2800));
    CHECK_FALSE(ranges.Covers(0x20800, 0x2400));

    // Clearing a sub-range in the middle breaks full-range coverage.
    ranges.Clear(0x21400, 512, noop);
    CHECK_FALSE(ranges.Covers(0x20800, 0x2000));
    CHECK(ranges.Covers(0x20800, 0x0C00));
    CHECK(ranges.Covers(0x21600, 0x1200));
}

TEST_CASE("A texture memo never keeps a view still waiting for its bytes",
          "[video_core][texture_cache][gob_layout][texture_memo]") {
    using VideoCommon::ImageViewInOut;
    using VideoCommon::NULL_IMAGE_VIEW_ID;
    Fixture f;
    auto& cache = *f.cache;
    // Both pools and the handle word sit in mapped, zeroed memory: handle 0 selects entry 0.
    auto& images = Access::ImageTable(cache);
    auto& samplers = Access::SamplerTable(cache);
    images.Refresh(0x100000, 4);
    samplers.Refresh(0x101000, 4);
    REQUIRE(images.Read(*f.memory, 0).second);
    REQUIRE(samplers.Read(*f.memory, 0).second);
    const std::array reads{VideoCommon::TextureHandleRead{.address = 0x102000, .raw = 0}};
    const std::array views{ImageViewInOut{.index = 0, .id = NULL_IMAGE_VIEW_ID}};
    const std::array sampler_ids{VideoCommon::NULL_SAMPLER_ID};
    VideoCommon::SampledTextureMemo memo;

    SECTION("The null view a descriptor resolved to is kept") {
        cache.MemoizeTextures(memo, reads, views, sampler_ids);
        CHECK(memo.valid);
    }
    SECTION("A view whose lookup asked to retry is not kept") {
        // VisitImageView's deferral: the descriptor is read again on the next draw.
        images.Retry(0);
        images.PrepareRead(*f.memory);
        cache.MemoizeTextures(memo, reads, views, sampler_ids);
        CHECK_FALSE(memo.valid);
        REQUIRE(images.ReadIfChangedPrepared(*f.memory, 0) != nullptr);
        cache.MemoizeTextures(memo, reads, views, sampler_ids);
        CHECK(memo.valid);
    }
    SECTION("An evicted descriptor is not kept until it is read again") {
        REQUIRE(images.EvictIndex(0, NULL_IMAGE_VIEW_ID));
        images.PrepareRead(*f.memory);
        cache.MemoizeTextures(memo, reads, views, sampler_ids);
        CHECK_FALSE(memo.valid);
        REQUIRE(images.ReadIfChangedPrepared(*f.memory, 0) != nullptr);
        cache.MemoizeTextures(memo, reads, views, sampler_ids);
        CHECK(memo.valid);
    }
    SECTION("A bound view returned as null until its bytes land is not kept") {
        const auto id = Access::Insert(cache, MakeInfo(), 0x104000, 0x14000);
        images.bound_ids[0] = Access::View(cache, id);
        cache.MemoizeTextures(memo, reads, views, sampler_ids);
        CHECK_FALSE(memo.valid);
    }
}

TEST_CASE("A render target's guest bytes are all pixels only without tiling padding",
          "[video_core][texture_cache][zero_clear]") {
    using VideoCore::Surface::PixelFormat;
    auto info = MakeInfo();
    // XC3 S2E's DLSS scratch alias: 1536x1408 RGBA16F, block height 16 GOBs (128 rows). 12288-byte
    // rows are 192 whole GOBs and 1408 rows 11 whole blocks: 17301504 bytes, every one a pixel.
    info.format = PixelFormat::R16G16B16A16_FLOAT;
    info.size = {1536, 1408, 1};
    info.block = {0, 4, 0};
    REQUIRE(VideoCommon::CalculateGuestSizeInBytes(info) == 17301504);
    CHECK(VideoCommon::GuestBytesArePixels(info));

    // 720 rows end inside a 128-row block: the last block's padding rows are no pixels.
    info.format = PixelFormat::R8_UNORM;
    info.size = {1280, 720, 1};
    CHECK_FALSE(VideoCommon::GuestBytesArePixels(info));

    // 100-byte rows end inside a 64-byte GOB.
    info.size = {100, 128, 1};
    CHECK_FALSE(VideoCommon::GuestBytesArePixels(info));

    // A second layer or level is not covered by one surface's clear.
    info.format = PixelFormat::R16G16B16A16_FLOAT;
    info.size = {1536, 1408, 1};
    info.resources.levels = 2;
    CHECK_FALSE(VideoCommon::GuestBytesArePixels(info));
}

TEST_CASE("NativeOrderRanges balances page traps across sub-page and full-page transitions",
          "[video_core][texture_cache][gob_layout]") {
    VideoCommon::NativeOrderRanges ranges;
    std::map<DAddr, int> refcounts;
    const auto add = [&](DAddr addr, u64 size) {
        REQUIRE(addr % VideoCommon::NativeOrderRanges::PAGE_SIZE == 0);
        REQUIRE(size % VideoCommon::NativeOrderRanges::PAGE_SIZE == 0);
        for (DAddr p = addr; p < addr + size; p += VideoCommon::NativeOrderRanges::PAGE_SIZE) {
            ++refcounts[p];
        }
    };
    const auto remove = [&](DAddr addr, u64 size) {
        REQUIRE(addr % VideoCommon::NativeOrderRanges::PAGE_SIZE == 0);
        REQUIRE(size % VideoCommon::NativeOrderRanges::PAGE_SIZE == 0);
        for (DAddr p = addr; p < addr + size; p += VideoCommon::NativeOrderRanges::PAGE_SIZE) {
            --refcounts[p];
        }
    };

    // Sub-page mark arms the page once without classifying the sibling half.
    ranges.Mark(0x10000, 2048, add);
    CHECK(ranges.Any(0x10000, 2048));
    CHECK_FALSE(ranges.Any(0x10800, 2048));
    CHECK(refcounts[0x10000] == 1);

    // Marking the second half promotes the page to full_pages without double-arming.
    ranges.Mark(0x10800, 2048, add);
    CHECK(ranges.Any(0x10000, 4096));
    CHECK(ranges.Any(0x10800, 2048));
    CHECK(refcounts[0x10000] == 1);

    // Partial clear splits the full page back into a sub-page range, keeping the trap armed.
    ranges.Clear(0x10000, 2048, remove);
    CHECK_FALSE(ranges.Any(0x10000, 2048));
    CHECK(ranges.Any(0x10800, 2048));
    CHECK(refcounts[0x10000] == 1);

    // Clearing the remaining half disarms the trap and returns to empty.
    ranges.Clear(0x10800, 2048, remove);
    CHECK(ranges.Empty());
    CHECK(refcounts[0x10000] == 0);
}

TEST_CASE("SoftwareBlitEngine reports native ranges only for complete nonempty block-linear writes",
          "[video_core][texture_cache][gob_layout]") {
    Fixture f;
    Tegra::Engines::Blitter::SoftwareBlitEngine blitter{*f.memory};

    auto make_surface = [](GPUVAddr addr, u32 width, u32 height) {
        Tegra::Engines::Fermi2D::Surface s{};
        s.format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
        s.linear = Tegra::Engines::Fermi2D::MemoryLayout::BlockLinear;
        s.block_width.Assign(0);
        s.block_height.Assign(0);
        s.block_depth.Assign(0);
        s.depth = 1;
        s.width = width;
        s.height = height;
        s.addr_upper = static_cast<u32>(addr >> 32);
        s.addr_lower = static_cast<u32>(addr);
        return s;
    };

    SECTION("Empty copy reports nothing") {
        auto src = make_surface(0x100000, 64, 64);
        auto dst = make_surface(0x108000, 64, 64);
        Tegra::Engines::Fermi2D::Config cfg{};
        cfg.operation = Tegra::Engines::Fermi2D::Operation::SrcCopy;
        std::pair<GPUVAddr, size_t> written{0xDEAD, 0xBEEF};
        REQUIRE(blitter.Blit(src, dst, cfg, &written));
        CHECK(written.first == 0);
        CHECK(written.second == 0);
    }

    SECTION("Partial 4x1 copy into a 256x8 destination does not report the untouched 8 KiB band") {
        auto src = make_surface(0x100000, 256, 8);
        auto dst = make_surface(0x108000, 256, 8);
        Tegra::Engines::Fermi2D::Config cfg{};
        cfg.operation = Tegra::Engines::Fermi2D::Operation::SrcCopy;
        cfg.src_x1 = 4;
        cfg.src_y1 = 1;
        cfg.dst_x1 = 4;
        cfg.dst_y1 = 1;
        std::pair<GPUVAddr, size_t> written{};
        REQUIRE(blitter.Blit(src, dst, cfg, &written));
        CHECK(written.second == 0);
    }

    SECTION("Complete 64x8 copy reports its exact 2048-byte native span") {
        auto src = make_surface(0x100000, 64, 8);
        auto dst = make_surface(0x108000, 64, 8);
        Tegra::Engines::Fermi2D::Config cfg{};
        cfg.operation = Tegra::Engines::Fermi2D::Operation::SrcCopy;
        cfg.src_x1 = 64;
        cfg.src_y1 = 8;
        cfg.dst_x1 = 64;
        cfg.dst_y1 = 8;
        std::pair<GPUVAddr, size_t> written{};
        REQUIRE(blitter.Blit(src, dst, cfg, &written));
        CHECK(written.first == 0x108000);
        CHECK(written.second == 2048);
    }
}

TEST_CASE("TextureCache DmaImageId validates before arming dma_downloaded",
          "[video_core][texture_cache][d24s8_download]") {
    Fixture f;
    auto info = MakeInfo();
    info.type = VideoCommon::ImageType::e2D;
    info.format = VideoCore::Surface::PixelFormat::D24_UNORM_S8_UINT;
    info.size = {64, 64, 1};
    info.block = {0, 2, 0};
    info.resources = {1, 1};
    info.native_tiling = false;
    const auto id = Access::Insert(*f.cache, info, 0x100000, 0x10000);
    REQUIRE(id != VideoCommon::NULL_IMAGE_ID);
    Access::WriteGpu(*f.cache, id, std::vector<u8>(64 * 64 * 4, 0x11));
    REQUIRE_FALSE(Access::IsDmaDownloaded(*f.cache, id));

    Tegra::DMA::ImageOperand op{};
    op.address = 0x100000;
    op.bytes_per_pixel = 4;
    op.params.block_size.height.Assign(2);
    op.params.width = 64;
    op.params.height = 64;
    op.params.depth = 1;
    op.params.origin.x.Assign(0);
    op.params.origin.y.Assign(0);

    Tegra::DMA::ImageCopy copy_info{};
    copy_info.length_x = 64;
    copy_info.length_y = 64;
    op.remap = Tegra::DMA::RemapKind::RotateRight1;

    Tegra::DMA::BufferOperand buf{};
    buf.address = 0x108000;
    buf.pitch = 64 * 4;
    buf.width = 64;
    buf.height = 64;

    // Rejected upload (DepthStencil / RotateRight1) must return null and not mutate dma_downloaded.
    CHECK(Access::CallDmaImageId(*f.cache, op, copy_info, buf, true) == VideoCommon::NULL_IMAGE_ID);
    CHECK_FALSE(Access::IsDmaDownloaded(*f.cache, id));

    // Rejected download (unaligned byte-unit operand) must return null and keep dma_downloaded false.
    auto bad_dl = op;
    bad_dl.bytes_per_pixel = 1;
    bad_dl.params.width = 64 * 4;
    bad_dl.params.origin.x.Assign(2);
    auto bad_copy = copy_info;
    bad_copy.length_x = 64 * 4;
    CHECK(Access::CallDmaImageId(*f.cache, bad_dl, bad_copy, buf, false) ==
          VideoCommon::NULL_IMAGE_ID);
    CHECK_FALSE(Access::IsDmaDownloaded(*f.cache, id));

    // First valid RotateRight1 download arms dma_downloaded and returns null for CPU fallback;
    // second call succeeds and returns the image id.
    CHECK(Access::CallDmaImageId(*f.cache, op, copy_info, buf, false) ==
          VideoCommon::NULL_IMAGE_ID);
    CHECK(Access::IsDmaDownloaded(*f.cache, id));
    CHECK(Access::CallDmaImageId(*f.cache, op, copy_info, buf, false) == id);
}

TEST_CASE("DownloadImageIntoBuffer preserves guest row padding, final-row padding, and stale "
          "page tracking across non-packed and packed formats",
          "[video_core][texture_cache][d24s8_download]") {
    using VideoCore::Surface::PixelFormat;

    SECTION("Padded non-packed color and single-aspect depth downloads preserve row padding "
            "including final row and trailing rows") {
        struct FormatCase {
            PixelFormat format;
            u32 bpp;
            u32 width_texels;
            u32 row_length_texels;
            u32 copy_rows;
            u32 buffer_rows;
            size_t copy_offset;
            size_t staging_offset;
        };
        const std::array cases{
            FormatCase{PixelFormat::A8B8G8R8_UNORM, 4, 5, 8, 3, 4, 0, 0},
            FormatCase{PixelFormat::D16_UNORM, 2, 7, 16, 3, 3, 0, 0},
            FormatCase{PixelFormat::R8_UNORM, 1, 9, 16, 4, 5, 0, 0},
            FormatCase{PixelFormat::R16G16B16A16_FLOAT, 8, 3, 6, 2, 3, 16, 32},
            FormatCase{PixelFormat::D24_UNORM_S8_UINT, 4, 5, 8, 3, 3, 0, 0},
        };

        for (const auto& tc : cases) {
            Fixture f;
            constexpr GPUVAddr src_gpu = 0x100000;
            constexpr DAddr src_cpu = 0x10000;
            constexpr GPUVAddr dst_gpu = 0x108000;
            constexpr size_t dst_off_in_bytes = 0x8000;

            auto info = MakeInfo();
            info.type = VideoCommon::ImageType::e2D;
            info.format = tc.format;
            info.size = {64, 64, 1};
            info.block = {0, 0, 0};
            info.resources = {1, 1};
            info.native_tiling = false;

            const auto id = Access::Insert(*f.cache, info, src_gpu, src_cpu);
            REQUIRE(id != VideoCommon::NULL_IMAGE_ID);

            const size_t row_bytes = size_t{tc.width_texels} * tc.bpp;
            const size_t row_pitch = size_t{tc.row_length_texels} * tc.bpp;
            const size_t buffer_size = tc.copy_offset + row_pitch * tc.buffer_rows;
            REQUIRE(dst_off_in_bytes + buffer_size <= 0x10000);

            std::vector<u8> gpu_pixels(row_bytes * tc.copy_rows);
            for (size_t i = 0; i < gpu_pixels.size(); ++i) {
                gpu_pixels[i] = static_cast<u8>(0x20 + (i % 0x70));
            }
            Access::WriteGpu(*f.cache, id, gpu_pixels);

            // Distinct known guest sentinel vs distinct recycled staging garbage.
            constexpr u8 guest_sentinel = 0x5A;
            constexpr u8 staging_garbage = 0xEE;
            std::memset(f.bytes + dst_off_in_bytes, guest_sentinel, buffer_size);
            f.runtime.download_staging_fill = staging_garbage;
            f.runtime.download_staging_offset = tc.staging_offset;

            VideoCommon::BufferImageCopy copy{};
            copy.buffer_offset = tc.copy_offset;
            copy.buffer_size = buffer_size - tc.copy_offset;
            copy.buffer_row_length = tc.row_length_texels;
            copy.buffer_image_height = tc.buffer_rows;
            copy.image_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1};
            copy.image_offset = {0, 0, 0};
            copy.image_extent = {tc.width_texels, tc.copy_rows, 1};
            const std::array copies{copy};

            f.cache->DownloadImageIntoBuffer(&Access::Image(*f.cache, id), TestBufferType{}, 0,
                                             copies, dst_gpu, buffer_size);
            f.cache->CommitAsyncFlushes();
            f.cache->PopAsyncFlushes();

            // Leading bytes before copy_offset must remain untouched.
            for (size_t i = 0; i < tc.copy_offset; ++i) {
                CHECK(f.bytes[dst_off_in_bytes + i] == guest_sentinel);
            }
            // Copied rows: [0, row_bytes) gets GPU pixels, [row_bytes, row_pitch) stays sentinel
            // including on the final row.
            for (u32 y = 0; y < tc.copy_rows; ++y) {
                const size_t row_base = dst_off_in_bytes + tc.copy_offset + size_t{y} * row_pitch;
                for (size_t x = 0; x < row_bytes; ++x) {
                    CHECK(f.bytes[row_base + x] == gpu_pixels[size_t{y} * row_bytes + x]);
                }
                for (size_t x = row_bytes; x < row_pitch; ++x) {
                    CHECK(f.bytes[row_base + x] == guest_sentinel);
                }
            }
            // Trailing rows [copy_rows, buffer_rows) must remain untouched.
            for (size_t i = tc.copy_offset + size_t{tc.copy_rows} * row_pitch; i < buffer_size;
                 ++i) {
                CHECK(f.bytes[dst_off_in_bytes + i] == guest_sentinel);
            }
        }
    }

    SECTION("Tight rows (width == pitch and buffer_row_length == 0) write only copied rows") {
        for (const u32 row_length : std::array{8U, 0U}) {
            Fixture f;
            auto info = MakeInfo();
            info.type = VideoCommon::ImageType::e2D;
            info.format = PixelFormat::A8B8G8R8_UNORM;
            info.size = {64, 64, 1};
            info.block = {0, 0, 0};
            info.resources = {1, 1};
            info.native_tiling = false;

            const auto id = Access::Insert(*f.cache, info, 0x100000, 0x10000);
            REQUIRE(id != VideoCommon::NULL_IMAGE_ID);

            constexpr u32 width_texels = 8;
            constexpr u32 copy_rows = 2;
            constexpr u32 buffer_rows = 4;
            constexpr size_t row_bytes = width_texels * 4;
            constexpr size_t buffer_size = row_bytes * buffer_rows;

            std::vector<u8> gpu_pixels(row_bytes * copy_rows, 0x3C);
            Access::WriteGpu(*f.cache, id, gpu_pixels);

            constexpr size_t dst_off = 0x8000;
            std::memset(f.bytes + dst_off, 0x5A, buffer_size);
            f.runtime.download_staging_fill = 0xEE;

            VideoCommon::BufferImageCopy copy{};
            copy.buffer_offset = 0;
            copy.buffer_size = buffer_size;
            copy.buffer_row_length = row_length;
            copy.buffer_image_height = buffer_rows;
            copy.image_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1};
            copy.image_extent = {width_texels, copy_rows, 1};
            const std::array copies{copy};

            f.cache->DownloadImageIntoBuffer(&Access::Image(*f.cache, id), TestBufferType{}, 0,
                                             copies, 0x108000, buffer_size);
            f.cache->CommitAsyncFlushes();
            f.cache->PopAsyncFlushes();

            for (size_t i = 0; i < row_bytes * copy_rows; ++i) {
                CHECK(f.bytes[dst_off + i] == 0x3C);
            }
            for (size_t i = row_bytes * copy_rows; i < buffer_size; ++i) {
                CHECK(f.bytes[dst_off + i] == 0x5A);
            }
        }
    }

    SECTION("ClearStaleGpu only clears pages written by padded rows, keeping padding-only and "
            "trailing pages stale") {
        Fixture f;
        auto info = MakeInfo();
        info.type = VideoCommon::ImageType::e2D;
        info.format = PixelFormat::A8B8G8R8_UNORM;
        info.size = {64, 64, 1};
        info.block = {0, 0, 0};
        info.resources = {1, 1};
        info.native_tiling = false;

        const auto id = Access::Insert(*f.cache, info, 0x100000, 0x10000);
        REQUIRE(id != VideoCommon::NULL_IMAGE_ID);

        // 2-page pitch (8192 bytes = 2048 RGBA8 texels), 64-texel (256-byte) active row, 2 copied
        // rows out of 3 buffer rows -> 6 pages total at GPU 0x108000 (CPU 0x18000..0x1DFFF).
        constexpr u32 width_texels = 64;
        constexpr u32 row_length_texels = 2048;
        constexpr u32 copy_rows = 2;
        constexpr u32 buffer_rows = 3;
        constexpr size_t page_size = 0x1000;
        constexpr size_t buffer_size = size_t{row_length_texels} * 4 * buffer_rows;
        constexpr GPUVAddr dst_gpu = 0x108000;
        constexpr DAddr dst_cpu = 0x18000;

        Access::WriteGpu(*f.cache, id, std::vector<u8>(width_texels * 4 * copy_rows, 0x44));
        std::memset(f.bytes + 0x8000, 0x5A, buffer_size);
        f.runtime.download_staging_fill = 0xEE;
        Access::MarkStale(*f.cache, dst_cpu, buffer_size);
        REQUIRE(Access::IsStale(*f.cache, dst_cpu, buffer_size));

        VideoCommon::BufferImageCopy copy{};
        copy.buffer_offset = 0;
        copy.buffer_size = buffer_size;
        copy.buffer_row_length = row_length_texels;
        copy.buffer_image_height = buffer_rows;
        copy.image_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1};
        copy.image_extent = {width_texels, copy_rows, 1};
        const std::array copies{copy};

        f.cache->DownloadImageIntoBuffer(&Access::Image(*f.cache, id), TestBufferType{}, 0, copies,
                                         dst_gpu, buffer_size);
        f.cache->CommitAsyncFlushes();
        f.cache->PopAsyncFlushes();

        // Pages 0 and 2 hold the written active rows; pages 1, 3 (padding, including final row),
        // and 4, 5 (trailing unused row) were not written and must remain stale.
        CHECK_FALSE(Access::IsStale(*f.cache, dst_cpu + 0 * page_size, page_size));
        CHECK(Access::IsStale(*f.cache, dst_cpu + 1 * page_size, page_size));
        CHECK_FALSE(Access::IsStale(*f.cache, dst_cpu + 2 * page_size, page_size));
        CHECK(Access::IsStale(*f.cache, dst_cpu + 3 * page_size, page_size));
        CHECK(Access::IsStale(*f.cache, dst_cpu + 4 * page_size, page_size));
        CHECK(Access::IsStale(*f.cache, dst_cpu + 5 * page_size, page_size));
    }
}

TEST_CASE("TextureCache DmaImageId rejects rectangles exceeding operand height on both directions",
          "[video_core][texture_cache][d24s8_download]") {
    using VideoCore::Surface::PixelFormat;

    Fixture f;
    auto info = MakeInfo();
    info.type = VideoCommon::ImageType::e2D;
    info.format = PixelFormat::A8B8G8R8_UNORM;
    info.size = {64, 8, 1};
    info.block = {0, 0, 0};
    info.resources = {1, 1};
    info.native_tiling = false;

    const auto id = Access::Insert(*f.cache, info, 0x100000, 0x10000);
    REQUIRE(id != VideoCommon::NULL_IMAGE_ID);
    Access::WriteGpu(*f.cache, id, std::vector<u8>(64 * 8 * 4, 0x33));

    Tegra::DMA::ImageOperand op{};
    op.address = 0x100000;
    op.bytes_per_pixel = 4;
    op.remap = Tegra::DMA::RemapKind::Identity;
    op.params.block_size.height.Assign(0);
    op.params.width = 64;
    op.params.height = 4;
    op.params.depth = 1;
    op.params.origin.x.Assign(0);
    op.params.origin.y.Assign(2);

    Tegra::DMA::ImageCopy in_range_copy{.length_x = 64, .length_y = 2};
    Tegra::DMA::BufferOperand in_range_buf{
        .pitch = 64 * 4, .width = 64, .height = 2, .address = 0x108000};
    // Arm dma_downloaded with an in-range download first, then confirm valid in-range copies work.
    CHECK(Access::CallDmaImageId(*f.cache, op, in_range_copy, in_range_buf, false) ==
          VideoCommon::NULL_IMAGE_ID);
    REQUIRE(Access::IsDmaDownloaded(*f.cache, id));
    CHECK(Access::CallDmaImageId(*f.cache, op, in_range_copy, in_range_buf, false) == id);
    CHECK(Access::CallDmaImageId(*f.cache, op, in_range_copy, in_range_buf, true) == id);

    // Confirm CPU fallback clamps height=4, origin_y=2, length_y=4 to 2 rows and leaves rows 2..3 intact.
    std::vector<u8> linear_src(64 * 8 * 4);
    for (u32 y = 0; y < 8; ++y) {
        std::fill_n(linear_src.data() + y * 64 * 4, 64 * 4, static_cast<u8>(0x10 + y));
    }
    const size_t swizzled_size = Tegra::Texture::CalculateSize(true, 4, 64, 8, 1, 0, 0);
    std::vector<u8> swizzled_src(swizzled_size);
    Tegra::Texture::SwizzleTexture(swizzled_src, linear_src, 4, 64, 8, 1, 0, 0, 1, false);
    std::vector<u8> cpu_dst(4 * 64 * 4, 0x5A);
    Tegra::Texture::UnswizzleSubrect(cpu_dst, swizzled_src, 4, 64, 4, 1, 0, 2, 64, 4, 0, 0,
                                     64 * 4, false);
    CHECK(cpu_dst[0 * 64 * 4] == 0x12);
    CHECK(cpu_dst[1 * 64 * 4] == 0x13);
    CHECK(cpu_dst[2 * 64 * 4] == 0x5A);
    CHECK(cpu_dst[3 * 64 * 4] == 0x5A);

    // Bottom = origin_y (2) + length_y (4) = 6 <= cached height (8), but > operand height (4).
    // Both download and upload must reject acceleration to match CPU fallback clamping.
    Tegra::DMA::ImageCopy oob_copy{.length_x = 64, .length_y = 4};
    Tegra::DMA::BufferOperand oob_buf{
        .pitch = 64 * 4, .width = 64, .height = 4, .address = 0x108000};
    CHECK(Access::CallDmaImageId(*f.cache, op, oob_copy, oob_buf, false) ==
          VideoCommon::NULL_IMAGE_ID);
    CHECK(Access::CallDmaImageId(*f.cache, op, oob_copy, oob_buf, true) ==
          VideoCommon::NULL_IMAGE_ID);
}

TEST_CASE("TextureCache DmaImageId requires compatible effective GOB block layout including mips",
          "[video_core][texture_cache][d24s8_download]") {
    using VideoCore::Surface::PixelFormat;

    SECTION("Cached 64x64 RGBA block.height=2 rejects DMA block.height=0 on download and upload") {
        // Verify guest offset divergence: in block.height=2, texel (16,0) lives at offset 2048
        // while offset 512 holds texel (0,8), which block.height=0 at origin (16,0) selects.
        std::vector<u8> linear(64 * 64 * 4);
        for (u32 y = 0; y < 64; ++y) {
            for (u32 x = 0; x < 64; ++x) {
                const u32 tag = 0xA0000000U | (y << 8) | x;
                std::memcpy(linear.data() + (y * 64 + x) * 4, &tag, sizeof(tag));
            }
        }
        const size_t swizzled_size = Tegra::Texture::CalculateSize(true, 4, 64, 64, 1, 2, 0);
        std::vector<u8> swizzled(swizzled_size);
        Tegra::Texture::SwizzleTexture(swizzled, linear, 4, 64, 64, 1, 2, 0, 1, false);
        u32 word_at_512{};
        u32 word_at_2048{};
        std::memcpy(&word_at_512, swizzled.data() + 512, sizeof(word_at_512));
        std::memcpy(&word_at_2048, swizzled.data() + 2048, sizeof(word_at_2048));
        CHECK(word_at_512 == (0xA0000000U | (8U << 8) | 0U));
        CHECK(word_at_2048 == (0xA0000000U | (0U << 8) | 16U));

        std::vector<u8> cpu_out(16 * 4, 0);
        Tegra::Texture::UnswizzleSubrect(cpu_out, swizzled, 4, 64, 64, 1, 16, 0, 16, 1, 0, 0, 64,
                                         false);
        u32 fallback_first{};
        std::memcpy(&fallback_first, cpu_out.data(), sizeof(fallback_first));
        CHECK(fallback_first == word_at_512);

        Fixture f;
        auto info = MakeInfo();
        info.type = VideoCommon::ImageType::e2D;
        info.format = PixelFormat::A8B8G8R8_UNORM;
        info.size = {64, 64, 1};
        info.block = {0, 2, 0};
        info.resources = {1, 1};
        info.native_tiling = false;

        const auto id = Access::Insert(*f.cache, info, 0x100000, 0x10000);
        REQUIRE(id != VideoCommon::NULL_IMAGE_ID);
        Access::WriteGpu(*f.cache, id, linear);

        Tegra::DMA::ImageOperand bad_op{};
        bad_op.address = 0x100000;
        bad_op.bytes_per_pixel = 4;
        bad_op.remap = Tegra::DMA::RemapKind::Identity;
        bad_op.params.block_size.height.Assign(0);
        bad_op.params.width = 64;
        bad_op.params.height = 64;
        bad_op.params.depth = 1;
        bad_op.params.origin.x.Assign(16);
        bad_op.params.origin.y.Assign(0);
        Tegra::DMA::ImageCopy copy{.length_x = 16, .length_y = 1};
        Tegra::DMA::BufferOperand buf{.pitch = 64, .width = 16, .height = 1, .address = 0x108000};

        // Incompatible block.height=0 must be rejected without arming dma_downloaded.
        CHECK(Access::CallDmaImageId(*f.cache, bad_op, copy, buf, false) ==
              VideoCommon::NULL_IMAGE_ID);
        CHECK_FALSE(Access::IsDmaDownloaded(*f.cache, id));
        CHECK(Access::CallDmaImageId(*f.cache, bad_op, copy, buf, true) ==
              VideoCommon::NULL_IMAGE_ID);

        // Matching block.height=2 arms on first download, accelerates on second, and accelerates uploads.
        auto good_op = bad_op;
        good_op.params.block_size.height.Assign(2);
        CHECK(Access::CallDmaImageId(*f.cache, good_op, copy, buf, false) ==
              VideoCommon::NULL_IMAGE_ID);
        REQUIRE(Access::IsDmaDownloaded(*f.cache, id));
        CHECK(Access::CallDmaImageId(*f.cache, good_op, copy, buf, false) == id);
        CHECK(Access::CallDmaImageId(*f.cache, good_op, copy, buf, true) == id);

        // Even once dma_downloaded is armed, incompatible block.height=0 must still be rejected.
        CHECK(Access::CallDmaImageId(*f.cache, bad_op, copy, buf, false) ==
              VideoCommon::NULL_IMAGE_ID);
    }

    SECTION("Mipmapped cached image accepts valid shrunk mip block layout and rejects mismatched") {
        Fixture f;
        auto info = MakeInfo();
        info.type = VideoCommon::ImageType::e2D;
        info.format = PixelFormat::A8B8G8R8_UNORM;
        info.size = {64, 64, 1};
        info.block = {0, 3, 0};
        info.resources = {3, 1};
        info.native_tiling = false;

        const auto id = Access::Insert(*f.cache, info, 0x100000, 0x10000);
        REQUIRE(id != VideoCommon::NULL_IMAGE_ID);
        auto& image = Access::Image(*f.cache, id);
        Access::WriteGpu(*f.cache, id, std::vector<u8>(image.unswizzled_size_bytes, 0x22));
        const GPUVAddr mip1_addr = 0x100000 + image.mip_level_offsets[1];

        // Mip 1 is 32x32 with effective block.height=2 (shrunk from base block.height=3).
        Tegra::DMA::ImageOperand mip_op{};
        mip_op.address = mip1_addr;
        mip_op.bytes_per_pixel = 4;
        mip_op.remap = Tegra::DMA::RemapKind::Identity;
        mip_op.params.block_size.height.Assign(2);
        mip_op.params.width = 32;
        mip_op.params.height = 32;
        mip_op.params.depth = 1;
        mip_op.params.origin.x.Assign(0);
        mip_op.params.origin.y.Assign(0);
        Tegra::DMA::ImageCopy copy{.length_x = 32, .length_y = 32};
        Tegra::DMA::BufferOperand buf{
            .pitch = 32 * 4, .width = 32, .height = 32, .address = 0x108000};

        CHECK(Access::CallDmaImageId(*f.cache, mip_op, copy, buf, false) ==
              VideoCommon::NULL_IMAGE_ID);
        REQUIRE(Access::IsDmaDownloaded(*f.cache, id));
        CHECK(Access::CallDmaImageId(*f.cache, mip_op, copy, buf, false) == id);
        CHECK(Access::CallDmaImageId(*f.cache, mip_op, copy, buf, true) == id);

        for (u32 bad_bh : {0U, 1U, 3U}) {
            auto bad_mip = mip_op;
            bad_mip.params.block_size.height.Assign(bad_bh);
            CHECK(Access::CallDmaImageId(*f.cache, bad_mip, copy, buf, false) ==
                  VideoCommon::NULL_IMAGE_ID);
            CHECK(Access::CallDmaImageId(*f.cache, bad_mip, copy, buf, true) ==
                  VideoCommon::NULL_IMAGE_ID);
        }
    }
}

TEST_CASE("TextureCache DmaImageId rejects non-packable Vulkan depth-stencil downloads before arming",
          "[video_core][texture_cache][d24s8_download]") {
    using VideoCore::Surface::PixelFormat;

    const auto make_op = [](u32 bpp, Tegra::DMA::RemapKind remap) {
        Tegra::DMA::ImageOperand op{};
        op.address = 0x100000;
        op.bytes_per_pixel = bpp;
        op.remap = remap;
        op.params.block_size.height.Assign(2);
        op.params.width = 64;
        op.params.height = 64;
        op.params.depth = 1;
        return op;
    };
    const Tegra::DMA::ImageCopy copy{.length_x = 64, .length_y = 64};

    SECTION("D32_FLOAT_S8_UINT Identity download is rejected without arming dma_downloaded") {
        Fixture f;
        auto info = MakeInfo();
        info.type = VideoCommon::ImageType::e2D;
        info.format = PixelFormat::D32_FLOAT_S8_UINT;
        info.size = {64, 64, 1};
        info.block = {0, 2, 0};
        info.resources = {1, 1};
        info.native_tiling = false;
        const auto id = Access::Insert(*f.cache, info, 0x100000, 0x10000);
        REQUIRE(id != VideoCommon::NULL_IMAGE_ID);
        Access::WriteGpu(*f.cache, id, std::vector<u8>(64 * 64 * 8, 0x11));

        const auto op = make_op(8, Tegra::DMA::RemapKind::Identity);
        const Tegra::DMA::BufferOperand buf{
            .pitch = 64 * 8, .width = 64, .height = 64, .address = 0x108000};
        CHECK(Access::CallDmaImageId(*f.cache, op, copy, buf, false) == VideoCommon::NULL_IMAGE_ID);
        CHECK_FALSE(Access::IsDmaDownloaded(*f.cache, id));
        CHECK(Access::CallDmaImageId(*f.cache, op, copy, buf, false) == VideoCommon::NULL_IMAGE_ID);
        CHECK_FALSE(Access::IsDmaDownloaded(*f.cache, id));
    }

    SECTION("MSAA D24_UNORM_S8_UINT Identity download is rejected without arming dma_downloaded") {
        Fixture f;
        auto info = MakeInfo();
        info.type = VideoCommon::ImageType::e2D;
        info.format = PixelFormat::D24_UNORM_S8_UINT;
        info.size = {64, 64, 1};
        info.block = {0, 2, 0};
        info.resources = {1, 1};
        info.num_samples = 4;
        info.native_tiling = false;
        const auto id = Access::Insert(*f.cache, info, 0x100000, 0x10000);
        REQUIRE(id != VideoCommon::NULL_IMAGE_ID);
        Access::WriteGpu(*f.cache, id, std::vector<u8>(64 * 64 * 4, 0x11));

        const auto op = make_op(4, Tegra::DMA::RemapKind::Identity);
        const Tegra::DMA::BufferOperand buf{
            .pitch = 64 * 4, .width = 64, .height = 64, .address = 0x108000};
        CHECK(Access::CallDmaImageId(*f.cache, op, copy, buf, false) == VideoCommon::NULL_IMAGE_ID);
        CHECK_FALSE(Access::IsDmaDownloaded(*f.cache, id));
        CHECK(Access::CallDmaImageId(*f.cache, op, copy, buf, false) == VideoCommon::NULL_IMAGE_ID);
        CHECK_FALSE(Access::IsDmaDownloaded(*f.cache, id));
    }

    SECTION("Non-packable host fallback rejects D24S8 and S8D24 Identity and rotated downloads") {
        for (const auto& [format, rotated] :
             std::array<std::pair<PixelFormat, Tegra::DMA::RemapKind>, 2>{{
                 {PixelFormat::D24_UNORM_S8_UINT, Tegra::DMA::RemapKind::RotateRight1},
                 {PixelFormat::S8_UINT_D24_UNORM, Tegra::DMA::RemapKind::RotateLeft1},
             }}) {
            Fixture f;
            auto info = MakeInfo();
            info.type = VideoCommon::ImageType::e2D;
            info.format = format;
            info.size = {64, 64, 1};
            info.block = {0, 2, 0};
            info.resources = {1, 1};
            info.native_tiling = false;
            const auto id = Access::Insert(*f.cache, info, 0x100000, 0x10000);
            REQUIRE(id != VideoCommon::NULL_IMAGE_ID);
            Access::Image(*f.cache, id).can_pack_depth_stencil = false;
            Access::WriteGpu(*f.cache, id, std::vector<u8>(64 * 64 * 4, 0x11));

            const Tegra::DMA::BufferOperand buf{
                .pitch = 64 * 4, .width = 64, .height = 64, .address = 0x108000};
            for (const auto remap : {Tegra::DMA::RemapKind::Identity, rotated}) {
                const auto op = make_op(4, remap);
                CHECK(Access::CallDmaImageId(*f.cache, op, copy, buf, false) ==
                      VideoCommon::NULL_IMAGE_ID);
                CHECK_FALSE(Access::IsDmaDownloaded(*f.cache, id));
            }
        }
    }

    SECTION("Supported single-sample D24S8/S8D24 and single-aspect depth/color downloads still "
            "accelerate") {
        for (const auto& [format, remap] :
             std::array<std::pair<PixelFormat, Tegra::DMA::RemapKind>, 6>{{
                 {PixelFormat::D24_UNORM_S8_UINT, Tegra::DMA::RemapKind::Identity},
                 {PixelFormat::D24_UNORM_S8_UINT, Tegra::DMA::RemapKind::RotateRight1},
                 {PixelFormat::S8_UINT_D24_UNORM, Tegra::DMA::RemapKind::Identity},
                 {PixelFormat::S8_UINT_D24_UNORM, Tegra::DMA::RemapKind::RotateLeft1},
                 {PixelFormat::D32_FLOAT, Tegra::DMA::RemapKind::Identity},
                 {PixelFormat::A8B8G8R8_UNORM, Tegra::DMA::RemapKind::Identity},
             }}) {
            Fixture f;
            auto info = MakeInfo();
            info.type = VideoCommon::ImageType::e2D;
            info.format = format;
            info.size = {64, 64, 1};
            info.block = {0, 2, 0};
            info.resources = {1, 1};
            info.native_tiling = false;
            const auto id = Access::Insert(*f.cache, info, 0x100000, 0x10000);
            REQUIRE(id != VideoCommon::NULL_IMAGE_ID);
            Access::WriteGpu(*f.cache, id, std::vector<u8>(64 * 64 * 4, 0x11));

            const auto op = make_op(4, remap);
            const Tegra::DMA::BufferOperand buf{
                .pitch = 64 * 4, .width = 64, .height = 64, .address = 0x108000};
            CHECK(Access::CallDmaImageId(*f.cache, op, copy, buf, false) ==
                  VideoCommon::NULL_IMAGE_ID);
            REQUIRE(Access::IsDmaDownloaded(*f.cache, id));
            CHECK(Access::CallDmaImageId(*f.cache, op, copy, buf, false) == id);
        }
    }
}
