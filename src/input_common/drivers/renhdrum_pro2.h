// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"

struct RenHdcPro2;
struct SDL_Gamepad;

namespace Common::Input {
struct VibrationStatus;
}

namespace InputCommon {

class RenHDrumPro2 {
public:
    RenHDrumPro2() = default;
    ~RenHDrumPro2();
    RenHDrumPro2(const RenHDrumPro2&) = delete;
    RenHDrumPro2& operator=(const RenHDrumPro2&) = delete;

    bool Open(SDL_Gamepad* controller);
    bool Play(const Common::Input::VibrationStatus& vibration, s64 now);
    bool Tick();

private:
    SDL_Gamepad* gamepad{};
    RenHdcPro2* engine{};
};

} // namespace InputCommon
