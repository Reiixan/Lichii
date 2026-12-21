// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2026 Three-Dola
// SPDX-License-Identifier: MIT

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <string>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>

#include "common/common_types.h"
#include "common/input.h"

namespace InputCommon {

class DualSenseAudioStream {
public:
    DualSenseAudioStream() = default;
    ~DualSenseAudioStream();

    DualSenseAudioStream(const DualSenseAudioStream&) = delete;
    DualSenseAudioStream& operator=(const DualSenseAudioStream&) = delete;

    // Opens the DualSense audio device. Returns false if there is none, more than one, or it is
    // already used by another controller.
    bool Open(SDL_AudioStreamCallback callback, void* userdata);
    void Close();

    bool IsOpen() const {
        return stream != nullptr;
    }

    // True when the stream plays on the given physical audio device
    bool UsesDevice(SDL_AudioDeviceID device_id) const {
        return stream != nullptr && device == device_id;
    }

private:
    SDL_AudioStream* stream{};
    SDL_AudioDeviceID device{};
};

// Drives the DualSense voice coil actuators either through the controller's USB 4-channel audio
// device (channels 3 and 4) or over Bluetooth via HID output report 0x32 (3 kHz stereo s8 PCM).
// HD rumble is reproduced by synthesizing the requested frequencies instead of collapsing them
// into motor strengths. The left side of the emulated controller plays on the left actuator and
// the right side on the right one.
class DualSenseHaptics {
public:
    static constexpr u8 BtReportId = 0x32;
    static constexpr std::size_t BtReportSize = 142;
    static constexpr std::size_t BtFramesPerReport = 32;
    static constexpr std::size_t BtDecimation = 16;

    DualSenseHaptics() = default;
    ~DualSenseHaptics();

    DualSenseHaptics(const DualSenseHaptics&) = delete;
    DualSenseHaptics& operator=(const DualSenseHaptics&) = delete;

    // Opens the DualSense USB audio device. Returns false if there is none, more than one, or it
    // is already used by another controller.
    bool Open();

    // Opens a Bluetooth DualSense HID handle and starts sending report 0x32 haptics packets.
    bool OpenBluetooth(const std::string& hid_path);

    void Close();

    bool IsOpen() const {
        return audio.IsOpen() || bt_running.load();
    }

    bool UsesDevice(SDL_AudioDeviceID device_id) const {
        return audio.UsesDevice(device_id);
    }

    // Amplitudes are in the range [0, 1], frequencies in Hz.
    void SetVibration(const Common::Input::VibrationStatus& vibration);

    // CRC-32 (0xEDB88320) seeded with the 0xA2 Bluetooth HID output report header byte.
    static u32 ComputeBluetoothCrc32(const u8* data, std::size_t size);

    // Renders one 10.667 ms block (512 frames at 48 kHz -> 32 stereo s8 frames at 3 kHz) into a
    // DualSense Bluetooth report 0x32. Returns true if the block contains any non-zero sample.
    bool BuildBluetoothReport(std::array<u8, BtReportSize>& out, u64 now_ms);

private:
    struct Band {
        f32 amplitude{};
        f32 frequency{};
        f64 phase{};
    };

    // Latest request for one actuator
    struct Target {
        std::atomic<f32> low_amplitude{};
        std::atomic<f32> low_frequency{160.0f};
        std::atomic<f32> high_amplitude{};
        std::atomic<f32> high_frequency{320.0f};
    };

    // Only touched from the active render thread (audio callback or Bluetooth sender)
    struct Actuator {
        Band low{.frequency = 160.0f};
        Band high{.frequency = 320.0f};
        Band low_target{.frequency = 160.0f};
        Band high_target{.frequency = 320.0f};
    };

    static void SDLCALL AudioCallback(void* userdata, SDL_AudioStream* stream,
                                      int additional_amount, int total_amount);
    static void Advance(Band& band, const Band& target);
    void ResetSynthState();
    void Render(int frames, u64 now_ms);
    void UpdateTargets(u64 now_ms);
    void BluetoothLoop();

    SDL_hid_device* bt_hid{};
    std::thread bt_thread;
    std::atomic<bool> bt_running{false};
    u8 bt_seq{};
    u8 bt_counter{};
    std::array<Target, 2> targets;
    std::atomic<u64> last_update_ms{};

    std::array<Actuator, 2> actuators;
    int frames_until_update{};
    std::vector<f32> buffer;
    DualSenseAudioStream audio;
};

} // namespace InputCommon
