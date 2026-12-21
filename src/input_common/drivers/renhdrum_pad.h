// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include <SDL3/SDL.h>
#include "common/input.h"

namespace InputCommon {

enum class RumbleBackend { Standard, Pro2, DualSense, Xbox, Steam };

RumbleBackend SelectRumbleBackend(u16 vendor, u16 product, SDL_GamepadType type, bool steam_input);

class RenHDrumPad {
public:
    RenHDrumPad();
    ~RenHDrumPad();

    void Connect(SDL_Gamepad* gamepad);
    void AudioRemoved(SDL_AudioDeviceID device);
    bool IsActive() const;
    bool Submit(const Common::Input::VibrationStatus& vibration);
    using Fallback = std::array<std::optional<Common::Input::VibrationStatus>, 2>;
    Fallback Pump(bool enabled, bool single_dualsense, bool steam_input);

private:
    struct Connection;
    std::unique_ptr<Connection> connection;
    u64 retry_at{};
    SDL_JoystickID attempted_id{};
    mutable std::mutex mutex;
    SDL_JoystickID id{};
    std::vector<SDL_AudioDeviceID> removed_audio;
    bool active{};
    struct Sample {
        Common::Input::VibrationStatus vibration;
        s64 time_us;
    };
    std::vector<Sample> pending;
    Fallback latest;
    std::optional<s64> last_submission_us;
    s64 idle_timeout_us{};
};

} // namespace InputCommon
