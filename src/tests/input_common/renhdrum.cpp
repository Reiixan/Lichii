// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <catch2/catch_test_macros.hpp>
#include "input_common/drivers/renhdrum_api.h"
#include "input_common/drivers/renhdrum_pad.h"

namespace {
using InputCommon::RenHDrum;
using InputCommon::RumbleBackend;
using InputCommon::SelectRumbleBackend;

TEST_CASE("RenHDrum claims only supported gamepads", "[renhdrum]") {
    REQUIRE(RenHDrum().Available());
    CHECK(SelectRumbleBackend(0x057e, 0x2069, SDL_GAMEPAD_TYPE_STANDARD, false) ==
          RumbleBackend::Pro2);
    CHECK(SelectRumbleBackend(0x057e, 0x2073, SDL_GAMEPAD_TYPE_STANDARD, false) ==
          RumbleBackend::Standard);
    CHECK(SelectRumbleBackend(0x054c, 0x0ce6, SDL_GAMEPAD_TYPE_PS5, false) ==
          RumbleBackend::DualSense);
    CHECK(SelectRumbleBackend(0x045e, 0x0b20, SDL_GAMEPAD_TYPE_XBOXONE, false) ==
          RumbleBackend::Xbox);
    CHECK(SelectRumbleBackend(0x045e, 0x028e, SDL_GAMEPAD_TYPE_XBOX360, false) ==
          RumbleBackend::Standard);
    CHECK(SelectRumbleBackend(0x28de, 0x1302, SDL_GAMEPAD_TYPE_STANDARD, false) ==
          RumbleBackend::Steam);
    CHECK(SelectRumbleBackend(0x28de, 0x1304, SDL_GAMEPAD_TYPE_STANDARD, true) ==
          RumbleBackend::Standard);
    CHECK(SelectRumbleBackend(0x28de, 0x1102, SDL_GAMEPAD_TYPE_STANDARD, false) ==
          RumbleBackend::Standard);
}

struct VirtualPad {
    VirtualPad() {
        SDL_VirtualJoystickDesc desc{};
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.vendor_id = RENHDRUM_PRO2_VID;
        desc.product_id = RENHDRUM_PRO2_PID;
        desc.nbuttons = 2;
        desc.userdata = this;
        desc.SendEffect = [](void* data, const void* bytes, int size) {
            auto& self = *static_cast<VirtualPad*>(data);
            if (size != RENHDRUM_PRO2_REPORT_SIZE || self.refuse) {
                return false;
            }
            std::copy_n(static_cast<const u8*>(bytes), self.last.size(), self.last.begin());
            ++self.writes;
            return true;
        };
        desc.Rumble = [](void* data, Uint16 low, Uint16 high) {
            if (low || high) {
                ++static_cast<VirtualPad*>(data)->regular;
            }
            return true;
        };
        id = SDL_AttachVirtualJoystick(&desc);
        gamepad = SDL_OpenGamepad(id);
    }
    ~VirtualPad() {
        SDL_CloseGamepad(gamepad);
        SDL_DetachVirtualJoystick(id);
    }
    SDL_JoystickID id{};
    SDL_Gamepad* gamepad{};
    bool refuse{};
    int writes{};
    int regular{};
    std::array<u8, RENHDRUM_PRO2_REPORT_SIZE> last{};
};

TEST_CASE("RenHDrum stops, releases rejected output and reconnects without a stale sample",
          "[renhdrum]") {
    REQUIRE(RenHDrum().Available());
    REQUIRE(SDL_InitSubSystem(SDL_INIT_GAMEPAD));
    {
        VirtualPad first;
        VirtualPad second;
        REQUIRE(first.gamepad);
        REQUIRE(second.gamepad);
        InputCommon::RenHDrumPad pad;
        pad.Connect(first.gamepad);
        pad.Pump(false, false, false);
        CHECK(first.writes == 0);
        constexpr Common::Input::VibrationStatus left{.low_amplitude = 0.5f,
                                                      .low_frequency = 120.0f,
                                                      .high_amplitude = 0.4f,
                                                      .high_frequency = 280.0f,
                                                      .side = Common::Input::VibrationSide::Left};
        CHECK_FALSE(pad.Submit(left));
        first.refuse = true;
        pad.Pump(true, false, false);
        CHECK_FALSE(pad.Submit(left));
        pad.Connect(second.gamepad);
        pad.Pump(true, false, false);
        REQUIRE(pad.IsActive());
        REQUIRE(SDL_SetJoystickVirtualButton(SDL_GetGamepadJoystick(second.gamepad), 0, true));
        SDL_UpdateJoysticks();
        const auto silent = second.last;
        REQUIRE(pad.Submit(left));
        SDL_Delay(RENHDRUM_PRO2_PERIOD_US / 1000 + 1);
        pad.Pump(true, false, false);
        REQUIRE(second.writes >= 2);
        CHECK(second.last[0] == 0x02);
        CHECK((second.last[1] & 0xf0) == 0x70);
        CHECK_FALSE(
            std::equal(second.last.begin() + 2, second.last.begin() + 17, silent.begin() + 2));
        CHECK(std::equal(second.last.begin() + 18, second.last.begin() + 33, silent.begin() + 18));
        CHECK(second.regular == 0);
        CHECK(first.writes == 0);
        CHECK(SDL_GetGamepadButton(second.gamepad, SDL_GAMEPAD_BUTTON_SOUTH));
        CHECK_FALSE(SDL_GetGamepadButton(first.gamepad, SDL_GAMEPAD_BUTTON_SOUTH));
        REQUIRE(pad.Submit(left));
        pad.Connect(nullptr);
        pad.Pump(true, false, false);
        CHECK_FALSE(pad.IsActive());
        CHECK(std::equal(second.last.begin() + 2, second.last.begin() + 17, silent.begin() + 2));
        first.refuse = false;
        pad.Connect(first.gamepad);
        pad.Pump(true, false, false);
        pad.Pump(true, false, false);
        CHECK(first.writes == 1);
        first.refuse = true;
        REQUIRE(pad.Submit(left));
        REQUIRE(pad.Submit({.side = Common::Input::VibrationSide::Right}));
        SDL_Delay(RENHDRUM_PRO2_PERIOD_US / 1000 + 1);
        const auto fallback = pad.Pump(true, false, false);
        REQUIRE(fallback[0]);
        CHECK(fallback[0]->low_amplitude == left.low_amplitude);
        REQUIRE(fallback[1]);
        CHECK(fallback[1]->side == Common::Input::VibrationSide::Right);
        CHECK(fallback[1]->low_amplitude == 0.0f);
        CHECK_FALSE(pad.IsActive());
        pad.Pump(false, false, false);
        CHECK_FALSE(pad.Submit(left));
        pad.Connect(second.gamepad);
        pad.Pump(true, false, false);
        REQUIRE(pad.Submit(left));
        pad.Pump(true, false, false);
        SDL_Delay(1010);
        auto right = left;
        right.side = Common::Input::VibrationSide::Right;
        REQUIRE(pad.Submit(right));
        second.refuse = true;
        SDL_Delay(RENHDRUM_PRO2_PERIOD_US / 1000 + 1);
        const auto after_idle = pad.Pump(true, false, false);
        CHECK_FALSE(after_idle[0]);
        REQUIRE(after_idle[1]);
        CHECK(after_idle[1]->low_amplitude == right.low_amplitude);
    }
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
}

TEST_CASE("RenHDrum renders separate DualSense coils and encodes wireless haptics", "[renhdrum]") {
    REQUIRE(RenHDrum().Available());
    std::unique_ptr<RenHdcDualSenseDsp, decltype(&renhdrum_dualsense_dsp_destroy)> dsp{
        RenHDrum().dualsense_dsp_create(100, false), RenHDrum().dualsense_dsp_destroy};
    REQUIRE(dsp);
    REQUIRE(RenHDrum().dualsense_dsp_set_half_target(dsp.get(), true, 0.5f, 160, 0.4f, 320) ==
            RENHDRUM_OK);
    std::array<float, 4 * 512> frames{};
    REQUIRE(RenHDrum().dualsense_dsp_fill_f32(dsp.get(), frames.data(), 512) == RENHDRUM_OK);
    float right{};
    float other{};
    for (std::size_t i = 0; i < frames.size(); i += 4) {
        right += std::abs(frames[i + 3]);
        other += std::abs(frames[i]) + std::abs(frames[i + 1]) + std::abs(frames[i + 2]);
    }
    CHECK(right > 0.0f);
    CHECK(other == 0.0f);
    std::array<u8, RENHDRUM_DS5_BT_REPORT_SIZE> report{};
    REQUIRE(RenHDrum().dualsense_dsp_build_bt_report(
                dsp.get(), RENHDRUM_DS5_BT_BUFFER_LENGTH_DEFAULT, report.data()) == 1);
    CHECK(report.front() == 0x32);
}

TEST_CASE("RenHDrum translates the signal to grip motors and Valve PCM", "[renhdrum]") {
    REQUIRE(RenHDrum().Available());
    std::unique_ptr<RenHdcXboxRumble, decltype(&renhdrum_xbox_rumble_destroy)> xbox{
        RenHDrum().xbox_rumble_create_motors(false, 2), RenHDrum().xbox_rumble_destroy};
    REQUIRE(xbox);
    REQUIRE(RenHDrum().xbox_rumble_push_half_sample(xbox.get(), 0, false, 0.5f, 160, 0, 320) ==
            RENHDRUM_OK);
    std::array<u16, 4> motors{};
    REQUIRE(RenHDrum().xbox_rumble_tick(xbox.get(), 0, motors.data()) == 1);
    CHECK(motors[0] > 0);
    CHECK(motors[2] == 0);
    CHECK(motors[3] == 0);

    std::unique_ptr<RenHdcDualSenseDsp, decltype(&renhdrum_dualsense_dsp_destroy)> steam{
        RenHDrum().valve_grip_dsp_create_ex(100, false, true), RenHDrum().dualsense_dsp_destroy};
    REQUIRE(steam);
    REQUIRE(RenHDrum().dualsense_dsp_set_half_target(steam.get(), false, 0.5f, 160, 0, 320) ==
            RENHDRUM_OK);
    std::array<u8, RENHDRUM_VALVE_GRIP_REPORT_SIZE> report{};
    constexpr auto format = RENHDRUM_VALVE_GRIP_FORMAT_MULAW_8K;
    REQUIRE(RenHDrum().valve_grip_build_report(steam.get(), format, report.data()) == 1);
    CHECK(report.front() == 0x88);
    std::array<u8, RENHDRUM_VALVE_GRIP_MODE_REPORTS_SIZE> mode{};
    REQUIRE(RenHDrum().valve_grip_mode_tick(steam.get(), format, 1, false, mode.data()) == 2);
    CHECK(mode[1] == 2);
    REQUIRE(RenHDrum().valve_grip_mode_off(format, mode.data()) == 2);
    CHECK(mode[1] == 1);
    CHECK(mode[5] == 1);
}
} // namespace
