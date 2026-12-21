// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include <SDL3/SDL.h>
#include "input_common/drivers/renhdrum_api.h"

#include "common/input.h"
#include "input_common/drivers/renhdrum_pro2.h"

namespace InputCommon {
namespace {

using Report = std::array<u8, RENHDRUM_PRO2_REPORT_SIZE>;

s64 NowUs() {
    return static_cast<s64>(SDL_GetTicksNS() / 1'000);
}

bool SendSilence(SDL_Gamepad* gamepad, RenHdcPro2* engine) {
    Report report;
    return RenHDrum().pro2_silent_report(engine, report.data()) == RENHDRUM_OK &&
           SDL_SendGamepadEffect(gamepad, report.data(), static_cast<int>(report.size()));
}

} // Anonymous namespace

RenHDrumPro2::~RenHDrumPro2() {
    if (engine) {
        SendSilence(gamepad, engine);
        RenHDrum().pro2_destroy(engine);
    }
}

bool RenHDrumPro2::Open(SDL_Gamepad* controller) {
    if (engine || !controller || !RenHDrum().Available() ||
        SDL_GetGamepadVendor(controller) != RENHDRUM_PRO2_VID ||
        SDL_GetGamepadProduct(controller) != RENHDRUM_PRO2_PID ||
        (SDL_GetGamepadConnectionState(controller) != SDL_JOYSTICK_CONNECTION_WIRED &&
         !SDL_IsJoystickVirtual(SDL_GetGamepadID(controller)))) {
        return false;
    }
    auto* handle = RenHDrum().pro2_create(0);
    if (!handle) {
        return false;
    }
    if (!SendSilence(controller, handle)) {
        RenHDrum().pro2_destroy(handle);
        return false;
    }
    SDL_RumbleGamepad(controller, 0, 0, 0);
    engine = handle;
    gamepad = controller;
    return true;
}

bool RenHDrumPro2::Play(const Common::Input::VibrationStatus& vibration, s64 now) {
    if (!engine) {
        return false;
    }
    const auto push = [&](bool right) {
        return RenHDrum().pro2_push_half_sample(engine, now, right, vibration.low_amplitude,
                                                vibration.low_frequency, vibration.high_amplitude,
                                                vibration.high_frequency) == RENHDRUM_OK;
    };
    using Common::Input::VibrationSide;
    switch (vibration.side) {
    case VibrationSide::Left:
        return push(false);
    case VibrationSide::Right:
        return push(true);
    case VibrationSide::Both:
        return push(false) && push(true);
    }
    return false;
}

bool RenHDrumPro2::Tick() {
    if (!engine) {
        return false;
    }
    Report report;
    const auto result = RenHDrum().pro2_build_report(engine, NowUs(), report.data());
    if (result != 1) {
        return result == 0;
    }
    return SDL_SendGamepadEffect(gamepad, report.data(), static_cast<int>(report.size()));
}

} // namespace InputCommon
