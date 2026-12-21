// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2026 Three-Dola
// SPDX-License-Identifier: MIT

// Synthesis and Bluetooth report 0x32 layout adapted from RenHDrum
// (src/dualsense/haptics.rs, src/dualsense/bt_haptics.rs): https://github.com/trzz1214/RenHDrum

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>
#include <optional>
#include <string>

#include "common/logging.h"
#include "common/sdl_audio_mutex.h"
#include "common/thread.h"
#include "input_common/helpers/dualsense_haptics.h"

namespace InputCommon {

namespace {
constexpr int SampleRate = 48000;
constexpr int Channels = 4;
// Channels 1 and 2 are the speaker and headset, 3 and 4 the left and right actuators
constexpr std::size_t FirstActuatorChannel = 2;
constexpr std::size_t LeftActuator = 0;
constexpr std::size_t RightActuator = 1;

// Targets are picked up in fixed blocks so the feel doesn't depend on the host buffer size
constexpr int UpdateFrames = 256;

// Keeps sustained output away from the level where the coils heat up and distort
constexpr f32 OutputGain = 0.8f;

// One pole smoothing with a 4ms time constant on amplitude and frequency changes
const f32 SmoothingFactor = static_cast<f32>(1.0 - std::exp(-1000.0 / (SampleRate * 4.0)));

constexpr f32 MinFrequency = 20.0f;
constexpr f32 MaxFrequency = 1000.0f;
constexpr f32 DefaultLowFrequency = 160.0f;
constexpr f32 DefaultHighFrequency = 320.0f;

// Matches the duration SDL rumble requests are sent with
constexpr u64 VibrationTimeoutMs = 2000;

constexpr std::size_t BtDspFrames =
    DualSenseHaptics::BtFramesPerReport * DualSenseHaptics::BtDecimation;
constexpr u64 BtPeriodNs = 1'000'000'000ULL * DualSenseHaptics::BtFramesPerReport / 3000ULL;
constexpr u8 BtBufferLengthDefault = 0xFF;
constexpr std::size_t BtPcmOffset = 13;
constexpr std::size_t BtCrcOffset = DualSenseHaptics::BtReportSize - 4;

// Only one controller can own the audio device
std::atomic<bool> device_in_use{false};

f32 SanitizeAmplitude(f32 amplitude) {
    if (!std::isfinite(amplitude)) {
        return 0.0f;
    }
    // Square root curve so faint vibrations stay above what can be felt on the actuators
    return std::sqrt(std::clamp(amplitude, 0.0f, 1.0f));
}

f32 SanitizeFrequency(f32 frequency, f32 fallback) {
    if (!(frequency > 0.0f)) {
        return fallback;
    }
    return std::clamp(frequency, MinFrequency, MaxFrequency);
}

// The endpoint is named after the USB product ("DualSense Wireless Controller", "DualSense Edge
// Wireless Controller"), but Wine and some Linux setups only show "Wireless Controller"
bool IsDualSenseAudioDeviceName(const char* name) {
    return std::strstr(name, "DualSense") != nullptr ||
           std::strstr(name, "Wireless Controller") != nullptr;
}

// Takes the haptics' reference on SDL's audio subsystem the first time it succeeds, and returns
// whether it is held. SDL counts references, so another user of SDL audio (the audio sink,
// RenHDrum) quitting its own then can't stop the haptics stream. The reference is never given
// back: the last SDL_QuitSubSystem runs SDL_QuitAudio, which frees state that SDL_PumpEvents
// (SDL_UpdateAudio) reads on the thread that pumps SDL events, and Open and Close run on the
// vibration thread. Serialized with the audio sink's references (Common::SdlAudioMutex); callers
// hold haptics_mutex, which comes first in the lock order.
bool AcquireAudio() {
    std::scoped_lock lock{Common::SdlAudioMutex()};
    static bool held = false;
    if (!held) {
        held = SDL_InitSubSystem(SDL_INIT_AUDIO);
    }
    return held;
}
} // Anonymous namespace

DualSenseAudioStream::~DualSenseAudioStream() {
    Close();
}

bool DualSenseAudioStream::Open(SDL_AudioStreamCallback callback, void* userdata) {
    if (stream != nullptr) {
        return true;
    }
    if (device_in_use.exchange(true)) {
        return false;
    }

    if (!AcquireAudio()) {
        LOG_ERROR(Input, "Failed to initialize SDL audio for DualSense haptics: {}",
                  SDL_GetError());
        device_in_use = false;
        return false;
    }

    int device_count = 0;
    SDL_AudioDeviceID* devices = SDL_GetAudioPlaybackDevices(&device_count);
    SDL_AudioDeviceID haptics_device = 0;
    std::string haptics_device_name;
    int candidate_count = 0;
    for (int i = 0; devices != nullptr && i < device_count; ++i) {
        const char* name = SDL_GetAudioDeviceName(devices[i]);
        if (name == nullptr || !IsDualSenseAudioDeviceName(name)) {
            continue;
        }
        // The actuators need all four channels. This also skips the stereo audio device of a
        // DualShock 4, which is called "Wireless Controller" too.
        SDL_AudioSpec device_spec{};
        if (!SDL_GetAudioDeviceFormat(devices[i], &device_spec, nullptr) ||
            device_spec.channels < Channels) {
            continue;
        }
        haptics_device = devices[i];
        haptics_device_name = name;
        ++candidate_count;
    }
    SDL_free(devices);

    // SDL doesn't tell which audio device belongs to which gamepad. With more than one the
    // haptics could end up on the wrong controller, so use standard rumble instead.
    if (candidate_count != 1) {
        if (candidate_count > 1) {
            LOG_DEBUG(Input, "Found {} DualSense audio devices, using standard rumble",
                      candidate_count);
        }
        device_in_use = false;
        return false;
    }
    LOG_INFO(Input, "Using audio device \"{}\" for DualSense haptics", haptics_device_name);

    const SDL_AudioSpec spec{
        .format = SDL_AUDIO_F32,
        .channels = Channels,
        .freq = SampleRate,
    };
    stream = SDL_OpenAudioDeviceStream(haptics_device, &spec, callback, userdata);
    if (stream == nullptr) {
        LOG_ERROR(Input, "Failed to open DualSense haptics stream: {}", SDL_GetError());
        device_in_use = false;
        return false;
    }

    if (!SDL_ResumeAudioStreamDevice(stream)) {
        LOG_ERROR(Input, "Failed to start DualSense haptics stream: {}", SDL_GetError());
        Close();
        return false;
    }
    device = haptics_device;
    return true;
}

void DualSenseAudioStream::Close() {
    if (stream == nullptr) {
        return;
    }
    SDL_DestroyAudioStream(stream);
    stream = nullptr;
    device = 0;
    device_in_use = false;
}

DualSenseHaptics::~DualSenseHaptics() {
    Close();
}

bool DualSenseHaptics::Open() {
    if (audio.IsOpen()) {
        return true;
    }
    Close();
    ResetSynthState();
    return audio.Open(AudioCallback, this);
}

bool DualSenseHaptics::OpenBluetooth(const std::string& hid_path) {
    if (bt_running.load()) {
        return true;
    }
    Close();
    if (hid_path.empty()) {
        LOG_DEBUG(Input, "DualSense on Bluetooth has no HID path, using standard rumble");
        return false;
    }

    SDL_hid_device* hid = SDL_hid_open_path(hid_path.c_str());
    if (hid == nullptr) {
        LOG_WARNING(Input,
                    "Failed to open DualSense Bluetooth HID path ({}), using standard rumble",
                    SDL_GetError());
        return false;
    }

    ResetSynthState();
    bt_hid = hid;
    bt_running.store(true);
    bt_thread = std::thread([this] { BluetoothLoop(); });
    LOG_INFO(Input, "Using Bluetooth HID report 0x32 for DualSense haptics");
    return true;
}

void DualSenseHaptics::Close() {
    bt_running.store(false);
    if (bt_thread.joinable()) {
        bt_thread.join();
    }
    if (bt_hid != nullptr) {
        SDL_hid_close(bt_hid);
        bt_hid = nullptr;
    }
    audio.Close();
}

void DualSenseHaptics::ResetSynthState() {
    actuators = {};
    frames_until_update = 0;
    bt_seq = 0;
    bt_counter = 0;
}

u32 DualSenseHaptics::ComputeBluetoothCrc32(const u8* data, std::size_t size) {
    constexpr u32 Poly = 0xEDB88320U;
    const auto update = [](u32 crc, u8 byte) -> u32 {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1U) != 0 ? Poly : 0U);
        }
        return crc;
    };
    u32 crc = update(0xFFFFFFFFU, 0xA2);
    for (std::size_t i = 0; i < size; ++i) {
        crc = update(crc, data[i]);
    }
    return ~crc;
}

bool DualSenseHaptics::BuildBluetoothReport(std::array<u8, BtReportSize>& out, u64 now_ms) {
    Render(static_cast<int>(BtDspFrames), now_ms);

    out.fill(0);
    out[0] = BtReportId;
    out[1] = static_cast<u8>(bt_seq << 4);
    out[2] = 0x11 | 0x80; // packet 0x11, sized
    out[3] = 7;
    out[4] = 0xFE; // haptics path on, microphone session closed
    out[9] = BtBufferLengthDefault;
    out[10] = bt_counter;
    out[11] = 0x12 | 0x80; // packet 0x12, sized
    out[12] = static_cast<u8>(BtFramesPerReport * 2);

    bool has_signal = false;
    for (std::size_t frame = 0; frame < BtFramesPerReport; ++frame) {
        for (std::size_t side = 0; side < 2; ++side) {
            f32 sum = 0.0f;
            for (std::size_t sub = 0; sub < BtDecimation; ++sub) {
                const std::size_t idx = (frame * BtDecimation + sub) * Channels;
                sum += buffer[idx + FirstActuatorChannel + side];
            }
            const f32 mean = sum / static_cast<f32>(BtDecimation);
            const auto sample =
                static_cast<s8>(std::clamp(std::round(mean * 127.0f), -128.0f, 127.0f));
            out[BtPcmOffset + frame * 2 + side] = static_cast<u8>(sample);
            has_signal |= sample != 0;
        }
    }

    const u32 crc = ComputeBluetoothCrc32(out.data(), BtCrcOffset);
    out[BtCrcOffset + 0] = static_cast<u8>(crc & 0xFFU);
    out[BtCrcOffset + 1] = static_cast<u8>((crc >> 8) & 0xFFU);
    out[BtCrcOffset + 2] = static_cast<u8>((crc >> 16) & 0xFFU);
    out[BtCrcOffset + 3] = static_cast<u8>((crc >> 24) & 0xFFU);

    bt_seq = static_cast<u8>((bt_seq + 1) & 0x0F);
    ++bt_counter;
    return has_signal;
}

void DualSenseHaptics::BluetoothLoop() {
    Common::SetCurrentThreadName("DualSenseBTHaptics");
    constexpr u64 KeepSendingNs = 2'000'000'000ULL;
    constexpr u64 ResyncNs = 100'000'000ULL;
    constexpr u64 FailureBudgetNs = 500'000'000ULL;

    std::array<u8, BtReportSize> report{};
    u64 next = SDL_GetTicksNS();
    u64 last_signal = 0;
    std::optional<u64> first_fail_ns;

    while (bt_running.load()) {
        next += BtPeriodNs;
        const bool has_signal = BuildBluetoothReport(report, SDL_GetTicks());
        const u64 now = SDL_GetTicksNS();
        if (has_signal) {
            last_signal = now;
        }
        if (last_signal != 0 && now - last_signal < KeepSendingNs) {
            if (SDL_hid_write(bt_hid, report.data(), report.size()) < 0) {
                const u64 fail_end = SDL_GetTicksNS();
                if (!first_fail_ns) {
                    first_fail_ns = now;
                }
                if (fail_end - *first_fail_ns >= FailureBudgetNs) {
                    LOG_WARNING(
                        Input,
                        "DualSense Bluetooth haptics writes failing ({}), using standard rumble",
                        SDL_GetError());
                    break;
                }
            } else {
                first_fail_ns.reset();
            }
        }
        const u64 after_write = SDL_GetTicksNS();
        if (next > after_write) {
            SDL_DelayPrecise(next - after_write);
        } else if (after_write - next > ResyncNs) {
            next = after_write;
        }
    }
    bt_running.store(false);
}

void DualSenseHaptics::SetVibration(const Common::Input::VibrationStatus& vibration) {
    f32 low_amplitude = SanitizeAmplitude(vibration.low_amplitude);
    f32 high_amplitude = SanitizeAmplitude(vibration.high_amplitude);

    // Both bands are mixed into the same signal, keep the sum within full scale
    const f32 total = low_amplitude + high_amplitude;
    if (total > 1.0f) {
        low_amplitude /= total;
        high_amplitude /= total;
    }

    const f32 low_frequency = SanitizeFrequency(vibration.low_frequency, DefaultLowFrequency);
    const f32 high_frequency = SanitizeFrequency(vibration.high_frequency, DefaultHighFrequency);
    const auto set_target = [&](Target& target) {
        target.low_amplitude = low_amplitude;
        target.low_frequency = low_frequency;
        target.high_amplitude = high_amplitude;
        target.high_frequency = high_frequency;
    };
    if (vibration.side != Common::Input::VibrationSide::Right) {
        set_target(targets[LeftActuator]);
    }
    if (vibration.side != Common::Input::VibrationSide::Left) {
        set_target(targets[RightActuator]);
    }
    last_update_ms = SDL_GetTicks();
}

void SDLCALL DualSenseHaptics::AudioCallback(void* userdata, SDL_AudioStream* stream,
                                             int additional_amount, int total_amount) {
    if (additional_amount <= 0) {
        return;
    }
    auto* haptics = static_cast<DualSenseHaptics*>(userdata);
    const int frames = additional_amount / static_cast<int>(sizeof(f32) * Channels);
    haptics->Render(frames, SDL_GetTicks());
    SDL_PutAudioStreamData(stream, haptics->buffer.data(),
                           static_cast<int>(haptics->buffer.size() * sizeof(f32)));
}

void DualSenseHaptics::Advance(Band& band, const Band& target) {
    band.amplitude += (target.amplitude - band.amplitude) * SmoothingFactor;
    band.frequency += (target.frequency - band.frequency) * SmoothingFactor;
    band.phase += static_cast<f64>(band.frequency) / SampleRate;
    if (band.phase >= 1.0) {
        band.phase -= 1.0;
    }
}

void DualSenseHaptics::UpdateTargets(u64 now_ms) {
    // Both sides fade out together once neither has been updated for a while
    const u64 last = last_update_ms.load();
    const bool timed_out = now_ms >= last && now_ms - last > VibrationTimeoutMs;
    for (std::size_t i = 0; i < actuators.size(); ++i) {
        const Target& target = targets[i];
        Actuator& actuator = actuators[i];
        actuator.low_target.amplitude = timed_out ? 0.0f : target.low_amplitude.load();
        actuator.low_target.frequency = target.low_frequency.load();
        actuator.high_target.amplitude = timed_out ? 0.0f : target.high_amplitude.load();
        actuator.high_target.frequency = target.high_frequency.load();
    }
    frames_until_update = UpdateFrames;
}

void DualSenseHaptics::Render(int frames, u64 now_ms) {
    constexpr f64 TwoPi = 2.0 * std::numbers::pi;
    buffer.assign(static_cast<std::size_t>(frames) * Channels, 0.0f);

    for (int i = 0; i < frames; ++i) {
        if (frames_until_update == 0) {
            UpdateTargets(now_ms);
        }
        --frames_until_update;

        f32* frame = &buffer[static_cast<std::size_t>(i) * Channels];
        for (std::size_t a = 0; a < actuators.size(); ++a) {
            Actuator& actuator = actuators[a];
            Advance(actuator.low, actuator.low_target);
            Advance(actuator.high, actuator.high_target);

            const f64 value = actuator.low.amplitude * std::sin(TwoPi * actuator.low.phase) +
                              actuator.high.amplitude * std::sin(TwoPi * actuator.high.phase);
            frame[FirstActuatorChannel + a] =
                static_cast<f32>(std::clamp(value, -1.0, 1.0)) * OutputGain;
        }
    }
}

} // namespace InputCommon
