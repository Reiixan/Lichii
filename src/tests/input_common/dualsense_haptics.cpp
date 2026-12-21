// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <catch2/catch_test_macros.hpp>

#include "input_common/helpers/dualsense_haptics.h"

namespace {
u32 ReadLe32(const std::array<u8, InputCommon::DualSenseHaptics::BtReportSize>& report,
             std::size_t offset) {
    return static_cast<u32>(report[offset]) | (static_cast<u32>(report[offset + 1]) << 8) |
           (static_cast<u32>(report[offset + 2]) << 16) |
           (static_cast<u32>(report[offset + 3]) << 24);
}
} // Anonymous namespace

TEST_CASE("DualSense Bluetooth report 0x32 header, sequence, and CRC-32", "[input_common]") {
    using InputCommon::DualSenseHaptics;

    DualSenseHaptics haptics;
    std::array<u8, DualSenseHaptics::BtReportSize> report{};

    const bool has_signal = haptics.BuildBluetoothReport(report, SDL_GetTicks());
    REQUIRE_FALSE(has_signal);

    REQUIRE(report[0] == DualSenseHaptics::BtReportId);
    REQUIRE(report[1] == 0x00);
    REQUIRE(report[2] == 0x91);
    REQUIRE(report[3] == 7);
    REQUIRE(report[4] == 0xFE);
    REQUIRE(report[9] == 0xFF);
    REQUIRE(report[10] == 0);
    REQUIRE(report[11] == 0x92);
    REQUIRE(report[12] == 64);

    for (std::size_t i = 13; i < 13 + 64; ++i) {
        REQUIRE(report[i] == 0);
    }

    // Independently verified with Python zlib.crc32(bytes([0xA2]) + report[:138])
    constexpr u32 ExpectedSilentReport0Crc = 0x26E20C96U;
    const u32 computed_crc =
        DualSenseHaptics::ComputeBluetoothCrc32(report.data(), DualSenseHaptics::BtReportSize - 4);
    REQUIRE(computed_crc == ExpectedSilentReport0Crc);
    REQUIRE(ReadLe32(report, DualSenseHaptics::BtReportSize - 4) == computed_crc);

    // Sequence nibble wraps after 16 reports while the packet counter keeps incrementing.
    for (u8 i = 1; i <= 16; ++i) {
        haptics.BuildBluetoothReport(report, SDL_GetTicks());
        REQUIRE(report[1] == static_cast<u8>((i & 0x0F) << 4));
        REQUIRE(report[10] == i);
    }
}

TEST_CASE("DualSense Bluetooth report 0x32 routes left and right sides independently and fades out",
          "[input_common]") {
    using InputCommon::DualSenseHaptics;

    DualSenseHaptics haptics;
    std::array<u8, DualSenseHaptics::BtReportSize> report{};

    haptics.SetVibration({
        .low_amplitude = 0.8f,
        .low_frequency = 160.0f,
        .high_amplitude = 0.0f,
        .high_frequency = 320.0f,
        .type = Common::Input::VibrationAmplificationType::Linear,
        .side = Common::Input::VibrationSide::Left,
    });

    const u64 active_now = SDL_GetTicks();
    bool left_active = false;
    bool right_active = false;
    for (int block = 0; block < 3; ++block) {
        const bool has_signal = haptics.BuildBluetoothReport(report, active_now);
        REQUIRE(has_signal);
        for (std::size_t frame = 0; frame < DualSenseHaptics::BtFramesPerReport; ++frame) {
            left_active |= report[13 + frame * 2] != 0;
            right_active |= report[13 + frame * 2 + 1] != 0;
        }
    }
    REQUIRE(left_active);
    REQUIRE_FALSE(right_active);

    // After the 2 s vibration timeout, the smoothed envelope decays back to silence.
    const u64 timed_out_now = active_now + 3000;
    bool faded_out = false;
    for (int block = 0; block < 20; ++block) {
        if (!haptics.BuildBluetoothReport(report, timed_out_now)) {
            faded_out = true;
            break;
        }
    }
    REQUIRE(faded_out);
}
