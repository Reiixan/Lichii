// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <string>
#include <SDL3/SDL.h>
#include <renhdrum.h>

namespace InputCommon {

class RenHDrumApi {
    static SDL_SharedObject* Open() {
        const char* base = SDL_GetBasePath();
        if (!base || !*base) {
            return nullptr;
        }
#ifdef _WIN32
        return SDL_LoadObject((std::string{base} + "renhdrum.dll").c_str());
#else
        return SDL_LoadObject((std::string{base} + "librenhdrum.so").c_str());
#endif
    }

    template <typename T>
    T Load(const char* name) {
        if (!complete) {
            return nullptr;
        }
        const auto address = SDL_LoadFunction(library.get(), name);
        complete = address != nullptr;
        return reinterpret_cast<T>(address);
    }

    std::unique_ptr<SDL_SharedObject, decltype(&SDL_UnloadObject)> library{Open(),
                                                                           SDL_UnloadObject};
    bool complete{library != nullptr};

public:
#define RENHDRUM_BIND(name)                                                                        \
    decltype(&renhdrum_##name) name = Load<decltype(name)>("renhdrum_" #name)
    RENHDRUM_BIND(version);
    RENHDRUM_BIND(device_classify);
    RENHDRUM_BIND(set_nx2_mode);
    RENHDRUM_BIND(dualsense_dsp_create);
    RENHDRUM_BIND(dualsense_dsp_destroy);
    RENHDRUM_BIND(dualsense_dsp_set_target);
    RENHDRUM_BIND(dualsense_dsp_set_half_target);
    RENHDRUM_BIND(dualsense_dsp_fill_f32);
    RENHDRUM_BIND(dualsense_dsp_build_bt_report);
    RENHDRUM_BIND(pro2_create);
    RENHDRUM_BIND(pro2_destroy);
    RENHDRUM_BIND(pro2_push_half_sample);
    RENHDRUM_BIND(pro2_build_report);
    RENHDRUM_BIND(pro2_silent_report);
    RENHDRUM_BIND(xbox_rumble_create_motors);
    RENHDRUM_BIND(xbox_rumble_destroy);
    RENHDRUM_BIND(xbox_rumble_push_half_sample);
    RENHDRUM_BIND(xbox_rumble_tick);
    RENHDRUM_BIND(xbox_rumble_resend);
    RENHDRUM_BIND(valve_grip_dsp_create_ex);
    RENHDRUM_BIND(valve_grip_build_report);
    RENHDRUM_BIND(valve_grip_mode_off);
    RENHDRUM_BIND(valve_grip_mode_tick);
#undef RENHDRUM_BIND

    bool Available() const {
        return complete && version() == RENHDRUM_VERSION;
    }
};

inline const RenHDrumApi& RenHDrum() {
    static const RenHDrumApi api;
    return api;
}

} // namespace InputCommon
