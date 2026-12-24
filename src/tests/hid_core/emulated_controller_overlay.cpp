// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <map>
#include <memory>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/input.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"

namespace {

using namespace Core::HID;
using Common::Input::InputDevice;
using Common::Input::InputType;

class OverlayPad final : public Common::Input::Factory<InputDevice> {
public:
    std::unique_ptr<InputDevice> Create(const Common::ParamPackage& params) override {
        auto device = std::make_unique<InputDevice>();
        devices[params.Get("id", "")].push_back(device.get());
        return device;
    }

    void Press(const char* id, bool down) {
        devices.at(id).front()->TriggerOnChange({
            .type = InputType::Button,
            .button_status = {.value = down},
        });
    }

    void Stick(const char* id, float x) {
        devices.at(id).front()->TriggerOnChange({
            .type = InputType::Stick,
            .stick_status = {.x = {.raw_value = x}},
        });
    }

    void Trigger(float value) {
        for (auto* device : devices.at("zl")) {
            device->TriggerOnChange({
                .type = InputType::Analog,
                .analog_status = {.raw_value = value},
            });
        }
    }

private:
    std::map<std::string, std::vector<InputDevice*>> devices;
};

TEST_CASE("Controller overlays own guest input without taking navigation or configuration",
          "[hid][emulated_controller][overlay]") {
    auto& player = Settings::values.players.GetValue()[0];
    const auto saved = player;
    auto pad = std::make_shared<OverlayPad>();
    Common::Input::RegisterInputFactory("overlay_pad", pad);
    SCOPE_EXIT {
        Common::Input::UnregisterInputFactory("overlay_pad");
        player = saved;
    };
    player.connected = true;
    player.controller_type = Settings::ControllerType::GameCube;
    player.buttons[Settings::NativeButton::Home] = "engine:overlay_pad,id:home";
    player.buttons[Settings::NativeButton::Screenshot] = "engine:overlay_pad,id:capture";
    player.buttons[Settings::NativeButton::A] = "engine:overlay_pad,id:a";
    player.buttons[Settings::NativeButton::DDown] = "engine:overlay_pad,id:down";
    player.buttons[Settings::NativeButton::ZL] = "engine:overlay_pad,id:zl";
    player.analogs[Settings::NativeAnalog::LStick] = "engine:overlay_pad,id:left";
    player.analogs[Settings::NativeAnalog::RStick] = "engine:overlay_pad,id:right";
    EmulatedController controller{NpadIdType::Player1};
    controller.ReloadFromSettings();

    SECTION("HOME is reserved before the queued Guide tap opens a menu") {
        bool guest_home{};
        bool navigation_home{};
        controller.SetCallback({
            .on_change =
                [&](ControllerTriggerType) {
                    guest_home = controller.GetHomeButtons().home.Value();
                },
            .is_npad_service = true,
        });
        controller.SetCallback({
            .on_change =
                [&](ControllerTriggerType) {
                    navigation_home =
                        controller.GetButtonsValues()[Settings::NativeButton::Home].value;
                },
            .is_npad_service = false,
        });
        pad->Press("home", true);
        REQUIRE(guest_home);
        pad->Press("home", false);
        REQUIRE_FALSE(guest_home);
        controller.SetControllerInputMode(ControllerInputMode::BigPictureGameplay);
        pad->Press("home", true);
        REQUIRE(navigation_home);
        REQUIRE_FALSE(guest_home);
        REQUIRE_FALSE(controller.GetHomeButtons().raw);
        REQUIRE(controller.GetHomeButtonsForChord().raw);
        pad->Press("home", false);
        REQUIRE_FALSE(navigation_home);
        REQUIRE_FALSE(controller.GetHomeButtonsForChord().raw);
        pad->Press("capture", true);
        REQUIRE(controller.GetCaptureButtons().raw);
    }

    SECTION("An overlay masks guest read-time injection too") {
        controller.SetInputInjector([] {
            return InjectedInput{.buttons = NpadButton::A,
                                 .left = AnalogStickState{.x = HID_JOYSTICK_MAX}};
        });
        REQUIRE(controller.GetNpadButtons().a.Value());
        REQUIRE(controller.GetSticks().left.x == HID_JOYSTICK_MAX);
        controller.SetControllerInputMode(ControllerInputMode::Overlay);
        REQUIRE(controller.GetNpadButtons().raw == NpadButton::None);
        REQUIRE(controller.GetSticks().left.x == 0);
    }

    SECTION("Buttons and analog controls re-arm independently on release") {
        controller.SetControllerInputMode(ControllerInputMode::BigPictureGameplay);
        pad->Press("down", true);
        pad->Stick("left", 1.0f);
        REQUIRE(controller.GetNpadButtons().down.Value());
        REQUIRE(controller.GetSticks().left.x > 0);
        controller.SetControllerInputMode(ControllerInputMode::Overlay);
        REQUIRE_FALSE(controller.IsConfiguring());
        REQUIRE(controller.GetNpadButtons().raw == NpadButton::None);
        REQUIRE(controller.GetSticks().left.x == 0);
        controller.EnableConfiguration();
        controller.SetControllerInputMode(ControllerInputMode::Overlay);
        REQUIRE(controller.IsConfiguring());
        controller.DisableConfiguration();
        pad->Press("a", true);
        pad->Press("capture", true);
        pad->Press("home", true);
        pad->Stick("right", -1.0f);
        pad->Trigger(1.0f);
        REQUIRE(controller.GetButtonsValues()[Settings::NativeButton::A].value);
        REQUIRE(controller.GetSticksValues()[Settings::NativeAnalog::RStick].left);
        REQUIRE(controller.GetTriggersValues()[Settings::NativeTrigger::LTrigger].pressed.value);
        REQUIRE(controller.GetNpadButtons().raw == NpadButton::None);
        REQUIRE_FALSE(controller.GetDebugPadButtons().raw);
        REQUIRE_FALSE(controller.GetCaptureButtons().raw);
        REQUIRE_FALSE(controller.GetHomeButtonsForChord().raw);
        REQUIRE(controller.GetSticks().right.x == 0);
        REQUIRE(controller.GetTriggers().left == 0);

        pad->Press("down", false);
        pad->Press("home", false);
        controller.SetControllerInputMode(ControllerInputMode::BigPictureGameplay);
        pad->Press("a", true);
        pad->Stick("left", 0.8f);
        pad->Stick("right", -0.8f);
        pad->Trigger(0.8f);
        REQUIRE(controller.GetNpadButtons().raw == NpadButton::None);
        REQUIRE_FALSE(controller.GetDebugPadButtons().raw);
        REQUIRE_FALSE(controller.GetCaptureButtons().raw);
        REQUIRE(controller.GetSticks().left.x == 0);
        REQUIRE(controller.GetSticks().right.x == 0);
        REQUIRE(controller.GetTriggers().left == 0);
        pad->Press("down", true);
        REQUIRE(controller.GetNpadButtons().down.Value());
        pad->Press("a", false);
        pad->Press("a", true);
        REQUIRE(controller.GetNpadButtons().a.Value());
        REQUIRE(controller.GetDebugPadButtons().a.Value());
        pad->Stick("left", 0.0f);
        pad->Stick("left", 1.0f);
        REQUIRE(controller.GetSticks().left.x > 0);
        REQUIRE(controller.GetNpadButtons().stick_l_right.Value());
        REQUIRE(controller.GetSticks().right.x == 0);
        pad->Trigger(0.0f);
        pad->Trigger(1.0f);
        REQUIRE(controller.GetTriggers().left > 0);
        REQUIRE(controller.GetNpadButtons().zl.Value());
        controller.SetControllerInputMode(ControllerInputMode::Normal);
        pad->Press("home", true);
        REQUIRE(controller.GetHomeButtons().raw);
    }
}

} // namespace
