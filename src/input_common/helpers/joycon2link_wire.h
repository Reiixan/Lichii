// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>

namespace InputCommon::JoyCon2LinkWire {

// J2LK v1, 52 little-endian bytes: magic, version, side (0=L, 1=R), flags,
// reserved, monotonic us, native button mask, stick XY, gyro XYZ, accel XYZ.
// Flag 0 means connected; flag 1 means motion is present. Motion is already
// in the native input engine's body frame, in turns/s and g.
struct Report {
    std::uint8_t side{};
    bool connected{};
    bool has_motion{};
    std::uint64_t timestamp{};
    std::uint32_t buttons{};
    std::array<float, 8> axes{};
};

inline std::optional<Report> Decode(std::span<const std::uint8_t> bytes) {
    if (bytes.size() != 52 || bytes[0] != 'J' || bytes[1] != '2' ||
        bytes[2] != 'L' || bytes[3] != 'K' || bytes[4] != 1 || bytes[5] > 1 ||
        bytes[6] > 3 || bytes[7] != 0) {
        return std::nullopt;
    }
    const auto word = [&](std::size_t at) {
        return std::uint32_t{bytes[at]} | (std::uint32_t{bytes[at + 1]} << 8) |
               (std::uint32_t{bytes[at + 2]} << 16) | (std::uint32_t{bytes[at + 3]} << 24);
    };
    Report report{
        .side = bytes[5],
        .connected = (bytes[6] & 1) != 0,
        .has_motion = (bytes[6] & 2) != 0,
        .timestamp = std::uint64_t{word(8)} | (std::uint64_t{word(12)} << 32),
        .buttons = word(16),
    };
    for (std::size_t i = 0; i < report.axes.size(); ++i) {
        report.axes[i] = std::bit_cast<float>(word(20 + i * 4));
        if (!std::isfinite(report.axes[i]) ||
            std::abs(report.axes[i]) > (i < 2 ? 1.0f : 32.0f)) {
            return std::nullopt;
        }
    }
    return report;
}

// J2LR v1, 28 little-endian bytes, Lichii -> JoyCon2Link on the sender's port:
// magic, version, side (0=L, 1=R), u16 sequence, u16 time-to-live ms, u16 reserved,
// f32 low amplitude, f32 low frequency Hz, f32 high amplitude, f32 high frequency Hz.
// Amplitudes are 0..1 after the per-player vibration strength. The receiver stops the
// motor when the time-to-live passes without another packet for that hand. Older
// JoyCon2Link builds ignore it; they only read the 6-byte J2LQ answer.
constexpr std::size_t rumble_size = 28;
constexpr std::uint16_t rumble_ttl_ms = 200;

struct Rumble {
    float low_amplitude{};
    float low_frequency{};
    float high_amplitude{};
    float high_frequency{};

    bool Silent() const {
        return low_amplitude <= 0.0f && high_amplitude <= 0.0f;
    }
    bool operator==(const Rumble&) const = default;
};

inline std::array<std::uint8_t, rumble_size> EncodeRumble(std::uint8_t side,
                                                          std::uint16_t sequence,
                                                          const Rumble& rumble,
                                                          std::uint16_t ttl_ms = rumble_ttl_ms) {
    std::array<std::uint8_t, rumble_size> bytes{'J', '2', 'L', 'R', 1, side};
    const auto put16 = [&](std::size_t at, std::uint16_t value) {
        bytes[at] = static_cast<std::uint8_t>(value);
        bytes[at + 1] = static_cast<std::uint8_t>(value >> 8);
    };
    const auto put32 = [&](std::size_t at, float value) {
        if (!std::isfinite(value)) {
            value = 0.0f;
        }
        const auto word = std::bit_cast<std::uint32_t>(value);
        for (std::size_t i = 0; i < 4; ++i) {
            bytes[at + i] = static_cast<std::uint8_t>(word >> (8 * i));
        }
    };
    const auto amplitude = [](float value) {
        return std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0.0f;
    };
    put16(6, sequence);
    put16(8, ttl_ms);
    put16(10, 0);
    put32(12, amplitude(rumble.low_amplitude));
    put32(16, std::clamp(rumble.low_frequency, 0.0f, 4000.0f));
    put32(20, amplitude(rumble.high_amplitude));
    put32(24, std::clamp(rumble.high_frequency, 0.0f, 4000.0f));
    return bytes;
}

} // namespace InputCommon::JoyCon2LinkWire
