// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "input_common/helpers/dualsense_haptics.h"

struct RenHdcDualSenseDsp;

namespace InputCommon {

class RenHDrumDualSense {
public:
    ~RenHDrumDualSense();

    bool Open(SDL_Gamepad* gamepad);
    bool Play(const Common::Input::VibrationStatus& vibration);
    bool Tick() const {
        return active.load();
    }

    bool UsesAudioDevice(SDL_AudioDeviceID device_id) const {
        return audio.UsesDevice(device_id);
    }

private:
    void Close();
    bool OpenBluetooth(SDL_Gamepad* gamepad);
    static int SDLCALL BluetoothLoop(void* userdata);
    static void SDLCALL AudioCallback(void* userdata, SDL_AudioStream* stream,
                                      int additional_amount, int total_amount);

    RenHdcDualSenseDsp* dsp{};
    DualSenseAudioStream audio;
    SDL_hid_device* hid{};
    SDL_Thread* sender{};
    std::atomic<bool> active{};
    std::atomic<bool> wake_sender{};
};

} // namespace InputCommon
