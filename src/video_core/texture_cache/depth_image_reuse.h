// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <deque>
#include <utility>

#include "common/common_types.h"

namespace VideoCommon {

constexpr bool AllowDepthImageReuse(u64 program_id, bool radv, bool reports_budget) {
    return program_id == 0x0400380020056000ULL && radv && reports_budget;
}

struct DepthImageReuseKey {
    u32 width;
    u32 height;
    u32 layers;

    bool operator==(const DepthImageReuseKey&) const = default;
};

template <typename Resource>
class DepthImageReusePool {
public:
    static constexpr u64 MaxBytes = u64{128} << 20;
    static constexpr u64 MaxAge = 30;
    static constexpr size_t MaxImages = 4;

    Resource Acquire(DepthImageReuseKey key) {
        const auto it = std::ranges::find(entries, key, &Entry::key);
        if (it == entries.end()) {
            ++misses;
            return {};
        }
        Resource resource = std::move(it->resource);
        bytes -= it->bytes;
        entries.erase(it);
        ++hits;
        return resource;
    }

    bool Recycle(DepthImageReuseKey key, Resource& resource, u64 charge) {
        if (charge == 0 || charge > MaxBytes) {
            return false;
        }
        while (bytes > MaxBytes - charge || entries.size() == MaxImages) {
            DropOldest();
        }
        entries.push_back({key, std::move(resource), charge, frame});
        bytes += charge;
        ++recycled;
        return true;
    }

    void Tick() {
        ++frame;
        while (!entries.empty() && frame - entries.front().frame >= MaxAge) {
            DropOldest();
        }
    }

    void Clear() {
        entries.clear();
        bytes = 0;
    }

    auto TakeEntries() {
        bytes = 0;
        return std::exchange(entries, {});
    }

    u64 Bytes() const { return bytes; }
    size_t Size() const { return entries.size(); }
    u64 Hits() const { return hits; }
    u64 Misses() const { return misses; }
    u64 Recycled() const { return recycled; }

private:
    struct Entry {
        DepthImageReuseKey key;
        Resource resource;
        u64 bytes;
        u64 frame;
    };

    void DropOldest() {
        bytes -= entries.front().bytes;
        entries.pop_front();
    }

    std::deque<Entry> entries;
    u64 bytes{};
    u64 frame{};
    u64 hits{};
    u64 misses{};
    u64 recycled{};
};

struct TransientImageReuseKey {
    u32 format{};
    u32 width{};
    u32 height{};
    u32 layers{};
    u32 levels{};
    u32 samples{};
    u32 flags{};
    u32 usage{};
    u64 view_formats_hash{};

    [[nodiscard]] bool IsValid() const noexcept {
        return width != 0 && height != 0 && layers != 0 && levels != 0;
    }

    bool operator==(const TransientImageReuseKey&) const = default;
};

template <typename Resource>
class TransientImageReusePool {
public:
    static constexpr u64 MaxBytes = u64{512} << 20;
    static constexpr u64 MaxAge = 45;
    static constexpr size_t MaxImages = 256;
    static constexpr size_t MaxExpiresPerTick = 4;

    void Configure(u64 max_bytes_, size_t max_images_, u64 max_age_) {
        max_bytes = max_bytes_;
        max_images = max_images_;
        max_age = max_age_;
        while (!entries.empty() && (bytes > max_bytes || entries.size() > max_images)) {
            DropOldest();
        }
    }

    Resource Acquire(const TransientImageReuseKey& key) {
        if (!key.IsValid()) {
            return {};
        }
        const u64 hash = HashKey(key);
        // Search from newest to oldest to prefer hot VRAM blocks.
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            if (it->hash == hash && it->key == key) {
                Resource resource = std::move(it->resource);
                bytes -= it->bytes;
                entries.erase(std::next(it).base());
                ++hits;
                return resource;
            }
        }
        ++misses;
        return {};
    }

    bool Recycle(const TransientImageReuseKey& key, Resource& resource, u64 charge) {
        if (!key.IsValid() || charge == 0 || charge > max_bytes || max_images == 0) {
            return false;
        }
        while (!entries.empty() && (bytes > max_bytes - charge || entries.size() >= max_images)) {
            DropOldest();
        }
        entries.push_back({HashKey(key), key, std::move(resource), charge, frame});
        bytes += charge;
        ++recycled;
        return true;
    }

    void Tick() {
        ++frame;
        size_t expired = 0;
        while (expired < MaxExpiresPerTick && !entries.empty() &&
               frame - entries.front().frame >= max_age) {
            DropOldest();
            ++expired;
        }
    }

    void Clear() {
        entries.clear();
        bytes = 0;
    }

    auto TakeEntries() {
        bytes = 0;
        return std::exchange(entries, {});
    }

    u64 Bytes() const { return bytes; }
    size_t Size() const { return entries.size(); }
    u64 Hits() const { return hits; }
    u64 Misses() const { return misses; }
    u64 Recycled() const { return recycled; }

private:
    static constexpr u64 HashKey(const TransientImageReuseKey& k) noexcept {
        u64 h = static_cast<u64>(k.format) | (static_cast<u64>(k.width) << 32);
        h ^= (static_cast<u64>(k.height) | (static_cast<u64>(k.layers) << 32)) *
             0x9e3779b97f4a7c15ULL;
        h ^= (static_cast<u64>(k.levels) | (static_cast<u64>(k.samples) << 16) |
              (static_cast<u64>(k.usage) << 32)) *
             0xbf58476d1ce4e5b9ULL;
        h ^= (static_cast<u64>(k.flags) ^ k.view_formats_hash) * 0x94d049bb133111ebULL;
        return h ^ (h >> 31);
    }

    struct Entry {
        u64 hash;
        TransientImageReuseKey key;
        Resource resource;
        u64 bytes;
        u64 frame;
    };

    void DropOldest() {
        bytes -= entries.front().bytes;
        entries.pop_front();
    }

    std::deque<Entry> entries;
    u64 max_bytes{MaxBytes};
    size_t max_images{MaxImages};
    u64 max_age{MaxAge};
    u64 bytes{};
    u64 frame{};
    u64 hits{};
    u64 misses{};
    u64 recycled{};
};

} // namespace VideoCommon
