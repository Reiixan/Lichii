// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <exception>
#include <span>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace VideoCommon {

/// The layers set in a dirty-layer bitmap (64 to a word, bit i of word w for layer w * 64 + i), in
/// order. Layers past the bitmap's words are not set.
[[nodiscard]] inline std::vector<u32> DirtyLayerList(std::span<const u64> dirty_layers,
                                                     u32 num_layers) {
    std::vector<u32> layers;
    for (u32 layer = 0; layer < num_layers; ++layer) {
        if (layer / 64 < dirty_layers.size() && ((dirty_layers[layer / 64] >> (layer % 64)) & 1)) {
            layers.push_back(layer);
        }
    }
    return layers;
}

/// ORs `words` into `into`, allocating nothing: the longer of the two ends up in `into`.
inline void MergeDirtyLayers(std::vector<u64>& into, std::vector<u64>& words) noexcept {
    if (words.size() > into.size()) {
        std::swap(into, words);
    }
    for (size_t index = 0; index < words.size(); ++index) {
        into[index] |= words[index];
    }
}

/// Takes a dirty-layer bitmap out for an upload of the layers it names, leaving it empty, as
/// clearing it before the upload did: a write during the upload (MarkLayersWritten) then starts a
/// bitmap of its own, which the upload leaves for the next refresh. If the upload throws, the
/// taken words go back into the bitmap, ORed with any such write's, so a retry uploads the same
/// layers; not when `all_dirty()` says by then that the whole image is dirty, which an empty
/// bitmap stands for and the retry's whole upload covers. A return leaves the bitmap as it is.
template <typename AllDirty>
class TakenDirtyLayers {
public:
    TakenDirtyLayers(std::vector<u64>& bitmap_, AllDirty all_dirty_)
        : bitmap{bitmap_}, taken{std::exchange(bitmap_, {})}, all_dirty{std::move(all_dirty_)},
          exceptions{std::uncaught_exceptions()} {}

    ~TakenDirtyLayers() {
        if (std::uncaught_exceptions() > exceptions && !all_dirty()) {
            MergeDirtyLayers(bitmap, taken);
        }
    }

    TakenDirtyLayers(const TakenDirtyLayers&) = delete;
    TakenDirtyLayers& operator=(const TakenDirtyLayers&) = delete;

    [[nodiscard]] std::span<const u64> Words() const noexcept {
        return taken;
    }

private:
    std::vector<u64>& bitmap;
    std::vector<u64> taken;
    AllDirty all_dirty;
    int exceptions;
};

/// A compact-layer image's refresh: uploads, through `upload`, the layers the bitmap names, or
/// every layer when it is empty (the whole image is dirty). The bitmap is taken out as by
/// TakenDirtyLayers, so a write during the upload starts a bitmap of its own, which a successful
/// upload leaves for the next refresh. If the upload throws, a bitmap that named some layers gets
/// them back, ORed with any such write's; one that stood for the whole image is left empty, so the
/// retry uploads the whole image again instead of only what was written during the upload.
template <typename AllDirty, typename Upload>
void UploadCompactLayers(std::vector<u64>& bitmap, u32 num_layers, AllDirty all_dirty,
                         Upload&& upload) {
    TakenDirtyLayers written{bitmap, std::move(all_dirty)};
    const bool whole = written.Words().empty();
    std::vector<u32> layers;
    if (whole) {
        layers.reserve(num_layers);
        for (u32 layer = 0; layer < num_layers; ++layer) {
            layers.push_back(layer);
        }
    } else {
        layers = DirtyLayerList(written.Words(), num_layers);
    }
    if (layers.empty()) {
        return;
    }
    try {
        upload(std::span<const u32>{layers});
    } catch (...) {
        if (whole) {
            bitmap.clear();
        }
        throw;
    }
}

} // namespace VideoCommon
