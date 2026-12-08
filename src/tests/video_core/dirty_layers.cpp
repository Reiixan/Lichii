// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <initializer_list>
#include <new>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/texture_cache/dirty_layers.h"

namespace {

std::vector<u64> Bitmap(u32 num_layers, std::initializer_list<u32> layers) {
    std::vector<u64> bitmap((num_layers + 63) / 64);
    for (const u32 layer : layers) {
        bitmap[layer / 64] |= u64{1} << (layer % 64);
    }
    return bitmap;
}

// TextureCache::UploadWrittenLayers' steps over a bitmap and a CPU-modified flag: take the
// bitmap out, list its layers, and upload them through `upload` unless they are none or all.
// `upload` stands for UploadLayers, whose reads of guest memory can reach MarkLayersWritten on the
// same image (see SetLayer below).
template <typename Upload>
bool UploadWritten(std::vector<u64>& bitmap, bool& cpu_modified, u32 num_layers, Upload&& upload) {
    VideoCommon::TakenDirtyLayers written{bitmap, [&] { return cpu_modified && bitmap.empty(); }};
    const std::vector<u32> layers = VideoCommon::DirtyLayerList(written.Words(), num_layers);
    if (layers.empty() || layers.size() == num_layers) {
        return false;
    }
    upload(std::span<const u32>{layers});
    return true;
}

// TextureCache::MarkLayersWritten for one layer.
void SetLayer(std::vector<u64>& bitmap, bool& cpu_modified, u32 num_layers, u32 layer) {
    if (cpu_modified && bitmap.empty()) {
        return;
    }
    if (!cpu_modified) {
        cpu_modified = true;
        bitmap.assign((num_layers + 63) / 64, 0);
    }
    bitmap[layer / 64] |= u64{1} << (layer % 64);
}

} // Anonymous namespace

TEST_CASE("Dirty layers: a subset is uploaded and the bitmap taken", "[texture_cache]") {
    auto bitmap = Bitmap(70, {1, 3, 65});
    bool cpu_modified = false;
    std::vector<u32> uploaded;
    CHECK(UploadWritten(bitmap, cpu_modified, 70, [&](std::span<const u32> layers) {
        uploaded.assign(layers.begin(), layers.end());
    }));
    CHECK(uploaded == std::vector<u32>{1, 3, 65});
    CHECK(bitmap.empty());
}

TEST_CASE("Dirty layers: none or all of them leave the upload to the whole image",
          "[texture_cache]") {
    for (const bool all : {false, true}) {
        auto bitmap = all ? Bitmap(3, {0, 1, 2}) : Bitmap(3, {});
        bool cpu_modified = false;
        bool called = false;
        CHECK_FALSE(
            UploadWritten(bitmap, cpu_modified, 3, [&](std::span<const u32>) { called = true; }));
        CHECK_FALSE(called);
        CHECK(bitmap.empty());
    }
}

TEST_CASE("Dirty layers: a write during a successful upload stays for the next refresh",
          "[texture_cache]") {
    auto bitmap = Bitmap(8, {2, 5});
    bool cpu_modified = false;
    CHECK(UploadWritten(bitmap, cpu_modified, 8,
                        [&](std::span<const u32>) { SetLayer(bitmap, cpu_modified, 8, 6); }));
    // Only the layer written during the upload is left, with the image CPU modified.
    CHECK(cpu_modified);
    CHECK(bitmap == Bitmap(8, {6}));
}

TEST_CASE("Dirty layers: an upload that fails keeps its layers for the retry", "[texture_cache]") {
    SECTION("No write during the upload") {
        auto bitmap = Bitmap(8, {2, 5});
        bool cpu_modified = false;
        CHECK_THROWS_AS(UploadWritten(bitmap, cpu_modified, 8,
                                      [](std::span<const u32>) { throw std::bad_alloc{}; }),
                        std::bad_alloc);
        CHECK(bitmap == Bitmap(8, {2, 5}));
        // RefreshContents marks the image CPU modified again: the retry uploads exactly those.
        cpu_modified = true;
        std::vector<u32> uploaded;
        CHECK(UploadWritten(bitmap, cpu_modified, 8, [&](std::span<const u32> layers) {
            uploaded.assign(layers.begin(), layers.end());
        }));
        CHECK(uploaded == std::vector<u32>{2, 5});
    }
    SECTION("A layer written during the upload is kept too") {
        auto bitmap = Bitmap(8, {2, 5});
        bool cpu_modified = false;
        CHECK_THROWS_AS(UploadWritten(bitmap, cpu_modified, 8,
                                      [&](std::span<const u32>) {
                                          SetLayer(bitmap, cpu_modified, 8, 6);
                                          throw std::bad_alloc{};
                                      }),
                        std::bad_alloc);
        CHECK(bitmap == Bitmap(8, {2, 5, 6}));
    }
    SECTION("The whole image marked dirty during the upload stays whole") {
        auto bitmap = Bitmap(8, {2, 5});
        bool cpu_modified = false;
        CHECK_THROWS_AS(UploadWritten(bitmap, cpu_modified, 8,
                                      [&](std::span<const u32>) {
                                          cpu_modified = true;
                                          bitmap.clear(); // all of it, as a full write marks it
                                          throw std::bad_alloc{};
                                      }),
                        std::bad_alloc);
        CHECK(bitmap.empty());
    }
}

TEST_CASE("Dirty layers: any exception gives the layers back, not only bad_alloc",
          "[texture_cache]") {
    // RefreshContents marks the image CPU modified again for every exception it sees leave
    // UploadWrittenLayers, so the restored bits are never left without the flag.
    auto bitmap = Bitmap(8, {1, 4});
    bool cpu_modified = false;
    CHECK_THROWS_AS(UploadWritten(bitmap, cpu_modified, 8,
                                  [](std::span<const u32>) { throw std::runtime_error{"lost"}; }),
                    std::runtime_error);
    CHECK(bitmap == Bitmap(8, {1, 4}));
}

TEST_CASE("Dirty layers: a bitmap shorter than the layers", "[texture_cache]") {
    // One word for an image of 70 layers: layers past it read as clean, nothing past it is read.
    std::vector<u64> bitmap{u64{1} << 3};
    bool cpu_modified = false;
    std::vector<u32> uploaded;
    CHECK(UploadWritten(bitmap, cpu_modified, 70, [&](std::span<const u32> layers) {
        uploaded.assign(layers.begin(), layers.end());
    }));
    CHECK(uploaded == std::vector<u32>{3});
    // Merging back a longer bitmap into a shorter one keeps every word.
    std::vector<u64> into{1};
    std::vector<u64> words{2, 4};
    VideoCommon::MergeDirtyLayers(into, words);
    CHECK(into == std::vector<u64>{3, 4});
}

namespace {

// TextureCache::RefreshContents' compact-layer branch over a bitmap and a CPU-modified flag.
template <typename Upload>
void UploadCompact(std::vector<u64>& bitmap, bool& cpu_modified, u32 num_layers, Upload&& upload) {
    VideoCommon::UploadCompactLayers(
        bitmap, num_layers, [&] { return cpu_modified && bitmap.empty(); },
        std::forward<Upload>(upload));
}

std::vector<u32> Retry(std::vector<u64>& bitmap, bool& cpu_modified, u32 num_layers) {
    // RefreshContents marked the image CPU modified again after the failure; the retry's refresh
    // clears the flag before it uploads, as the first one did. The layers the retry uploads.
    REQUIRE(cpu_modified);
    cpu_modified = false;
    std::vector<u32> uploaded;
    UploadCompact(bitmap, cpu_modified, num_layers, [&](std::span<const u32> layers) {
        uploaded.assign(layers.begin(), layers.end());
    });
    return uploaded;
}

} // Anonymous namespace

TEST_CASE("Compact layers: the named layers, or all of them, are uploaded", "[texture_cache]") {
    SECTION("Named") {
        auto bitmap = Bitmap(4, {0, 3});
        bool cpu_modified = false;
        std::vector<u32> uploaded;
        UploadCompact(bitmap, cpu_modified, 4, [&](std::span<const u32> layers) {
            uploaded.assign(layers.begin(), layers.end());
        });
        CHECK(uploaded == std::vector<u32>{0, 3});
        CHECK(bitmap.empty());
    }
    SECTION("Whole") {
        std::vector<u64> bitmap;
        bool cpu_modified = false;
        std::vector<u32> uploaded;
        UploadCompact(bitmap, cpu_modified, 4, [&](std::span<const u32> layers) {
            uploaded.assign(layers.begin(), layers.end());
        });
        CHECK(uploaded == std::vector<u32>{0, 1, 2, 3});
        CHECK(bitmap.empty());
    }
}

TEST_CASE("Compact layers: a write during a successful upload stays for the next refresh",
          "[texture_cache]") {
    auto bitmap = Bitmap(4, {0});
    bool cpu_modified = false;
    UploadCompact(bitmap, cpu_modified, 4,
                  [&](std::span<const u32>) { SetLayer(bitmap, cpu_modified, 4, 1); });
    CHECK(cpu_modified);
    CHECK(bitmap == Bitmap(4, {1}));
}

TEST_CASE("Compact layers: a failure after a write during the upload keeps the layers being "
          "uploaded",
          "[texture_cache]") {
    SECTION("Layer 0 dirty, layer 1 written during the upload, failure before layer 0 lands") {
        auto bitmap = Bitmap(4, {0});
        bool cpu_modified = false;
        CHECK_THROWS_AS(UploadCompact(bitmap, cpu_modified, 4,
                                      [&](std::span<const u32>) {
                                          SetLayer(bitmap, cpu_modified, 4, 1);
                                          throw std::bad_alloc{};
                                      }),
                        std::bad_alloc);
        cpu_modified = true; // RefreshContents' catch
        CHECK(Retry(bitmap, cpu_modified, 4) == std::vector<u32>{0, 1});
    }
    SECTION("The whole image dirty, a layer written during the upload") {
        std::vector<u64> bitmap;
        bool cpu_modified = false;
        CHECK_THROWS_AS(UploadCompact(bitmap, cpu_modified, 4,
                                      [&](std::span<const u32>) {
                                          SetLayer(bitmap, cpu_modified, 4, 2);
                                          throw std::bad_alloc{};
                                      }),
                        std::bad_alloc);
        // Not only the layer written during the upload: the whole image again.
        CHECK(bitmap.empty());
        cpu_modified = true; // RefreshContents' catch
        CHECK(Retry(bitmap, cpu_modified, 4) == std::vector<u32>{0, 1, 2, 3});
    }
    SECTION("Some layers dirty, the whole image marked dirty during the upload") {
        auto bitmap = Bitmap(4, {1});
        bool cpu_modified = false;
        CHECK_THROWS_AS(UploadCompact(bitmap, cpu_modified, 4,
                                      [&](std::span<const u32>) {
                                          // A full write: the flag set, the bitmap left empty.
                                          cpu_modified = true;
                                          bitmap.clear();
                                          throw std::bad_alloc{};
                                      }),
                        std::bad_alloc);
        CHECK(bitmap.empty());
        CHECK(Retry(bitmap, cpu_modified, 4) == std::vector<u32>{0, 1, 2, 3});
    }
    SECTION("Any exception, not only bad_alloc") {
        auto bitmap = Bitmap(4, {3});
        bool cpu_modified = false;
        CHECK_THROWS_AS(UploadCompact(bitmap, cpu_modified, 4,
                                      [&](std::span<const u32>) {
                                          SetLayer(bitmap, cpu_modified, 4, 0);
                                          throw std::runtime_error{"lost"};
                                      }),
                        std::runtime_error);
        cpu_modified = true; // RefreshContents' catch
        CHECK(Retry(bitmap, cpu_modified, 4) == std::vector<u32>{0, 3});
    }
}
