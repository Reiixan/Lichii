// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "input_common/helpers/renhdrum_dualsense.h"

#include <algorithm>
#include <array>

#include "input_common/drivers/renhdrum_api.h"

#include "common/logging.h"

namespace InputCommon {

RenHDrumDualSense::~RenHDrumDualSense() {
    Close();
}

void RenHDrumDualSense::Close() {
    active = false;
    if (sender) {
        wake_sender = true;
        wake_sender.notify_one();
        SDL_WaitThread(sender, nullptr);
        sender = nullptr;
        wake_sender = false;
    }
    if (hid) {
        SDL_hid_close(hid);
        hid = nullptr;
    }
    audio.Close();
    if (dsp) {
        RenHDrum().dualsense_dsp_destroy(dsp);
    }
    dsp = nullptr;
}

bool RenHDrumDualSense::Open(SDL_Gamepad* gamepad) {
    if (dsp || !gamepad || SDL_GetGamepadVendor(gamepad) != 0x054C || !RenHDrum().Available()) {
        return false;
    }
    const auto product = SDL_GetGamepadProduct(gamepad);
    if (product != 0x0CE6 && product != 0x0DF2) {
        return false;
    }
    const auto connection = SDL_GetGamepadConnectionState(gamepad);
    const bool wired = connection == SDL_JOYSTICK_CONNECTION_WIRED;
    if (!wired && connection != SDL_JOYSTICK_CONNECTION_WIRELESS) {
        return false;
    }

    dsp = RenHDrum().dualsense_dsp_create(100, false);
    if (!dsp) {
        return false;
    }
    active = true;
    const bool opened = wired ? audio.Open(AudioCallback, this) : OpenBluetooth(gamepad);
    if (!opened || !SDL_RumbleGamepad(gamepad, 0, 0, 0)) {
        Close();
        return false;
    }
    LOG_INFO(Input, "RenHDrum: DualSense haptics over {}", wired ? "USB" : "Bluetooth");
    return true;
}

bool RenHDrumDualSense::Play(const Common::Input::VibrationStatus& vibration) {
    if (!active) {
        return false;
    }
    using Common::Input::VibrationSide;
    int result;
    if (vibration.side == VibrationSide::Both) {
        result = RenHDrum().dualsense_dsp_set_target(
            dsp, vibration.low_amplitude, vibration.low_frequency, vibration.high_amplitude,
            vibration.high_frequency, vibration.low_amplitude, vibration.low_frequency,
            vibration.high_amplitude, vibration.high_frequency);
    } else {
        result = RenHDrum().dualsense_dsp_set_half_target(
            dsp, vibration.side == VibrationSide::Right, vibration.low_amplitude,
            vibration.low_frequency, vibration.high_amplitude, vibration.high_frequency);
    }
    if (result != RENHDRUM_OK) {
        return false;
    }
    if (sender && (vibration.low_amplitude > 0.0f || vibration.high_amplitude > 0.0f)) {
        wake_sender = true;
        wake_sender.notify_one();
    }
    return true;
}

void SDLCALL RenHDrumDualSense::AudioCallback(void* userdata, SDL_AudioStream* stream,
                                              int additional_amount, int) {
    auto& self = *static_cast<RenHDrumDualSense*>(userdata);
    constexpr int FrameBytes = 4 * static_cast<int>(sizeof(f32));
    constexpr int ChunkFrames = 256;
    std::array<f32, ChunkFrames * 4> chunk;
    int frames = additional_amount / FrameBytes;
    while (frames > 0) {
        const int count = std::min(frames, ChunkFrames);
        if (!self.active ||
            RenHDrum().dualsense_dsp_fill_f32(self.dsp, chunk.data(), count) != RENHDRUM_OK) {
            self.active = false;
            chunk.fill(0.0f);
        }
        if (!SDL_PutAudioStreamData(stream, chunk.data(), count * FrameBytes)) {
            self.active = false;
            return;
        }
        frames -= count;
    }
}

bool RenHDrumDualSense::OpenBluetooth(SDL_Gamepad* gamepad) {
    const char* path = SDL_GetGamepadPath(gamepad);
    if (!path || !*path) {
        return false;
    }
    hid = SDL_hid_open_path(path);
    if (!hid) {
        return false;
    }
    const auto* info = SDL_hid_get_device_info(hid);
    if (!info || info->vendor_id != SDL_GetGamepadVendor(gamepad) ||
        info->product_id != SDL_GetGamepadProduct(gamepad) ||
        info->bus_type == SDL_HID_API_BUS_USB) {
        return false;
    }
    sender = SDL_CreateThread(BluetoothLoop, "RenHDrumDS5BT", this);
    return sender != nullptr;
}

int SDLCALL RenHDrumDualSense::BluetoothLoop(void* userdata) {
    auto& self = *static_cast<RenHDrumDualSense*>(userdata);
    constexpr u64 KeepSendingNs = 2'000'000'000;
    std::array<u8, RENHDRUM_DS5_BT_REPORT_SIZE> report;
    u64 next = 0;
    u64 send_until = 0;
    while (self.active) {
        if (send_until == 0) {
            self.wake_sender.wait(false);
            self.wake_sender = false;
            if (!self.active) {
                break;
            }
            next = SDL_GetTicksNS();
        }
        const int built = RenHDrum().dualsense_dsp_build_bt_report(
            self.dsp, RENHDRUM_DS5_BT_BUFFER_LENGTH_DEFAULT, report.data());
        if (built < 0) {
            break;
        }
        const u64 now = SDL_GetTicksNS();
        if (built == 1) {
            send_until = now + KeepSendingNs;
        }
        if (now >= send_until) {
            send_until = 0;
            continue;
        }
        if (SDL_hid_write(self.hid, report.data(), report.size()) < RENHDRUM_DS5_BT_REPORT_SIZE) {
            LOG_WARNING(Input, "RenHDrum: DualSense Bluetooth write failed: {}", SDL_GetError());
            break;
        }
        next += RENHDRUM_DS5_BT_PERIOD_NS;
        const u64 after_write = SDL_GetTicksNS();
        if (next <= after_write) {
            next = after_write + RENHDRUM_DS5_BT_PERIOD_NS;
        }
        SDL_DelayNS(next - after_write);
    }
    self.active = false;
    return 0;
}

} // namespace InputCommon
