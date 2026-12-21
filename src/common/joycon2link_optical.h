// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <span>

namespace Common::JoyCon2LinkOptical {

using Clock = std::chrono::steady_clock;

struct Sample {
    std::uint16_t x{};
    std::uint16_t y{};
    bool on_surface{};
    Clock::time_point received{};
    std::uint64_t sequence{};
};

inline std::mutex mutex;
inline std::array<std::deque<Sample>, 2> samples;
inline std::uint64_t serial{};
inline std::array<Clock::time_point, 2> requested{};

// A short lease covers both mouse services and expires on stop, focus loss or exit.
inline void Request(std::size_t side) {
    std::scoped_lock lock{mutex};
    requested[side] = Clock::now() + std::chrono::milliseconds{160};
}

inline std::uint8_t Requested() {
    std::scoped_lock lock{mutex};
    const auto now = Clock::now();
    return static_cast<std::uint8_t>((requested[0] > now ? 1 : 0) | (requested[1] > now ? 2 : 0));
}

inline int Delta(std::uint16_t previous, std::uint16_t current) {
    const auto wrapped = static_cast<std::uint16_t>(current - previous);
    return wrapped >= 0x8000u ? static_cast<int>(wrapped) - 0x10000 : wrapped;
}

// Returns true for an optical packet. Its sample is only stored for a hand in 'live_hands' (bit 0
// left, bit 1 right: hands the reader has a live controller connection for) while a guest holds a
// request for it, so nothing else can feed the mouse services.
inline bool Receive(std::span<const std::uint8_t> packet, std::uint8_t live_hands) {
    if (packet.size() != 12 || packet[0] != 'J' || packet[1] != '2' || packet[2] != 'L' ||
        packet[3] != 'M' || packet[4] != 1 || packet[5] >= samples.size() ||
        packet[6] > 1 || packet[7] != 0) {
        return false;
    }
    const std::size_t side = packet[5];
    if ((live_hands & (1u << side)) == 0) {
        return true;
    }
    const auto word = [&](std::size_t offset) {
        return static_cast<std::uint16_t>(packet[offset] | (packet[offset + 1] << 8));
    };
    std::scoped_lock lock{mutex};
    if (requested[side] <= Clock::now()) {
        return true;
    }
    auto& history = samples[side];
    if (history.size() == 64) {
        history.pop_front();
    }
    history.push_back({word(8), word(10), packet[6] != 0, Clock::now(), ++serial});
    return true;
}

inline void Clear(std::size_t side) {
    std::scoped_lock lock{mutex};
    samples[side].clear();
}

struct Movement {
    std::uint64_t sequence{};
    bool on_surface{};
    bool transition{};
    int dx{};
    int dy{};
    std::int64_t interval_us{};
    std::int64_t age_us{};
};

// Peek without consuming. Each guest advances its cursor only when publishing.
// A stale, disconnected or evicted baseline cannot be used to measure a swipe.
inline std::optional<Movement> Read(std::size_t side, std::uint64_t cursor) {
    using namespace std::chrono;
    std::scoped_lock lock{mutex};
    const auto& history = samples[side];
    const auto now = Clock::now();
    constexpr auto freshness = milliseconds{100};
    if (history.empty() || now - history.back().received >= freshness) {
        return std::nullopt;
    }
    const auto& latest = history.back();
    const auto previous = std::find_if(history.rbegin(), history.rend(), [cursor](const Sample& s) {
        return s.sequence == cursor;
    });
    if (previous == history.rend() || now - previous->received >= freshness) {
        return Movement{.sequence = latest.sequence,
                        .on_surface = latest.on_surface,
                        .transition = true,
                        .age_us = duration_cast<microseconds>(now - latest.received).count()};
    }

    // Publish each lift and landing separately. In particular, keep the first
    // landing coordinates even if the next push is already queued.
    const Sample* next = &*previous;
    for (auto it = previous.base(); it != history.end(); ++it) {
        if (it->on_surface != previous->on_surface) {
            // Skip redundant stationary or airborne reports, but deliver
            // any remaining movement before publishing the lift.
            if (!previous->on_surface || (next->x == previous->x && next->y == previous->y)) {
                next = &*it;
            }
            break;
        }
        // Keep a reversal as two strokes instead of cancelling the motion.
        if (it->on_surface && next != &*previous) {
            const auto reverses = [](int total, int step) {
                return (total > 0 && step < 0) || (total < 0 && step > 0);
            };
            if (reverses(Delta(previous->x, next->x), Delta(next->x, it->x)) ||
                reverses(Delta(previous->y, next->y), Delta(next->y, it->y))) {
                break;
            }
        }
        next = &*it;
    }
    const bool move = previous->on_surface && next->on_surface;
    return Movement{
        .sequence = next->sequence,
        .on_surface = next->on_surface,
        .transition = previous->on_surface != next->on_surface,
        .dx = move ? Delta(previous->x, next->x) : 0,
        .dy = move ? Delta(previous->y, next->y) : 0,
        .interval_us = duration_cast<microseconds>(next->received - previous->received).count(),
        .age_us = duration_cast<microseconds>(now - next->received).count(),
    };
}

} // namespace Common::JoyCon2LinkOptical
