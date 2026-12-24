// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <bitset>
#include <map>
#include <QDialog>
#include <QMetaObject>
#include <QWidget>
#include <SDL3/SDL.h>

#include "common/settings_input.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "input_common/main.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/util/controller_navigation.h"

namespace {
constexpr int RepeatInitialDelayMs = 360;
constexpr int RepeatIntervalMs = 110;
constexpr auto GuideMaxTapDuration = std::chrono::milliseconds(800);
} // namespace

class ControllerNavigation::Gamepads final : public QObject {
public:
    Gamepads(ControllerNavigation& owner_, InputCommon::InputSubsystem& input_)
        : owner{owner_}, input{input_} {
        SDL_AddEventWatch(Watch, this);
        SelectSoleGamepad();
    }

    ~Gamepads() override {
        SDL_RemoveEventWatch(Watch, this);
        SelectGamepad(0);
    }

    static void ObserveBinding(ControllerNavigation& nav, auto read_binding) {
        QMetaObject::invokeMethod(
            &nav,
            [&nav, read_binding] {
                if (!nav.gamepads || !nav.gamepads->active) {
                    return;
                }
                const auto binding = read_binding();
                if (binding.Has("guid") && binding.Get("engine", "") != "sdl" &&
                    !binding.Has("alt")) {
                    nav.gamepads->SelectGamepad(0);
                }
            },
            Qt::QueuedConnection);
    }

private:
    struct Pad {
        std::bitset<SDL_GAMEPAD_BUTTON_COUNT> buttons;
        int x{};
        int y{};
        bool chord{};
        std::chrono::steady_clock::time_point guide_down{};
        std::optional<ControllerNavAction> direction;

        std::optional<ControllerNavAction> Direction() const {
            if (buttons[SDL_GAMEPAD_BUTTON_GUIDE]) {
                return {};
            }
            if (buttons[SDL_GAMEPAD_BUTTON_DPAD_DOWN]) {
                return ControllerNavAction::Down;
            }
            if (buttons[SDL_GAMEPAD_BUTTON_DPAD_UP]) {
                return ControllerNavAction::Up;
            }
            if (buttons[SDL_GAMEPAD_BUTTON_DPAD_LEFT]) {
                return ControllerNavAction::Left;
            }
            if (buttons[SDL_GAMEPAD_BUTTON_DPAD_RIGHT]) {
                return ControllerNavAction::Right;
            }
            const int threshold = direction ? 12000 : 18000;
            if (std::max(std::abs(x), std::abs(y)) < threshold) {
                return {};
            }
            if (std::abs(x) > std::abs(y)) {
                return x > 0 ? ControllerNavAction::Right : ControllerNavAction::Left;
            }
            return y > 0 ? ControllerNavAction::Down : ControllerNavAction::Up;
        }
    };

    static bool SDLCALL Watch(void* data, SDL_Event* event) {
        auto* self = static_cast<Gamepads*>(data);
        const auto post = [self](auto fn) {
            QMetaObject::invokeMethod(self, fn, Qt::QueuedConnection);
        };
        switch (event->type) {
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
            post([self, button = event->gbutton] { self->Button(button); });
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            if (event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX ||
                event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
                post([self, axis = event->gaxis] {
                    auto& pad = self->pads[axis.which];
                    (axis.axis == SDL_GAMEPAD_AXIS_LEFTX ? pad.x : pad.y) = axis.value;
                    self->Move(axis.which, pad);
                });
            }
            break;
        case SDL_EVENT_GAMEPAD_ADDED:
            post([self] {
                if (!self->active) {
                    self->SelectSoleGamepad();
                }
            });
            break;
        case SDL_EVENT_GAMEPAD_REMOVED:
            post([self, id = event->gdevice.which] {
                self->pads.erase(id);
                self->Release(id);
                if (self->active == id) {
                    self->SelectSoleGamepad();
                }
            });
            break;
        }
        return true;
    }

    void SelectSoleGamepad() {
        int count{};
        auto* ids = SDL_GetGamepads(&count);
        SelectGamepad(count == 1 ? ids[0] : 0);
        SDL_free(ids);
    }

    void SelectGamepad(SDL_JoystickID id) {
        if (active == id) {
            return;
        }
        active = id;
        using Layout = Spotlight::ControllerHints::Layout;
        auto layout = Layout::Nintendo;
        switch (id ? SDL_GetGamepadTypeForID(id) : SDL_GAMEPAD_TYPE_UNKNOWN) {
        case SDL_GAMEPAD_TYPE_PS3:
        case SDL_GAMEPAD_TYPE_PS4:
        case SDL_GAMEPAD_TYPE_PS5:
            layout = Layout::PlayStation;
            break;
        case SDL_GAMEPAD_TYPE_XBOX360:
        case SDL_GAMEPAD_TYPE_XBOXONE:
            layout = Layout::Xbox;
            break;
        default:
            break;
        }
        Spotlight::ControllerHints::Instance().SetLayout(layout);
    }

    bool IsAvailable(SDL_JoystickID id) const {
        return input.GetGamepadDevice(id).Has("guid");
    }

    void Release(SDL_JoystickID id) {
        if (repeating == id) {
            repeating = 0;
            std::scoped_lock lock{owner.mutex};
            owner.gamepad_direction.reset();
            owner.SyncHeldDirection();
        }
    }

    void Move(SDL_JoystickID id, Pad& pad) {
        const auto next = pad.Direction();
        if (pad.direction == next) {
            return;
        }
        pad.direction = next;
        if (next) {
            SelectGamepad(id);
        }
        if (!next || !IsAvailable(id)) {
            Release(id);
            return;
        }
        repeating = id;
        std::scoped_lock lock{owner.mutex};
        owner.gamepad_direction = next;
        owner.SyncHeldDirection();
        owner.QueueAction(*next);
    }

    void Button(SDL_GamepadButtonEvent event) {
        auto& pad = pads[event.which];
        if (event.button >= pad.buttons.size() || pad.buttons[event.button] == event.down) {
            return;
        }
        pad.buttons[event.button] = event.down;
        if (event.down) {
            SelectGamepad(event.which);
        }
        Move(event.which, pad);
        if (event.button == SDL_GAMEPAD_BUTTON_GUIDE) {
            const auto now = std::chrono::steady_clock::now();
            if (event.down) {
                pad.guide_down = now;
                pad.chord = pad.buttons.count() > 1;
            } else if (!pad.chord && now - pad.guide_down <= GuideMaxTapDuration &&
                       IsAvailable(event.which)) {
                owner.QueueAction(ControllerNavAction::Guide);
            }
            return;
        }
        if (pad.buttons[SDL_GAMEPAD_BUTTON_GUIDE]) {
            pad.chord = true;
            return;
        }
        if (!event.down || !IsAvailable(event.which)) {
            return;
        }
        switch (event.button) {
        case SDL_GAMEPAD_BUTTON_EAST:
            owner.QueueAction(ControllerNavAction::Confirm);
            break;
        case SDL_GAMEPAD_BUTTON_SOUTH:
            owner.QueueAction(ControllerNavAction::Back);
            break;
        case SDL_GAMEPAD_BUTTON_NORTH:
            owner.QueueAction(ControllerNavAction::ContextMenu);
            break;
        case SDL_GAMEPAD_BUTTON_WEST:
            owner.QueueAction(ControllerNavAction::Search);
            break;
        case SDL_GAMEPAD_BUTTON_START:
            owner.QueueAction(ControllerNavAction::Settings);
            break;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER:
            owner.QueueAction(ControllerNavAction::PagePrev);
            break;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER:
            owner.QueueAction(ControllerNavAction::PageNext);
            break;
        }
    }

    ControllerNavigation& owner;
    InputCommon::InputSubsystem& input;
    std::map<SDL_JoystickID, Pad> pads;
    SDL_JoystickID active{};
    SDL_JoystickID repeating{};
};

ControllerNavigation::ControllerNavigation(Core::HID::HIDCore& hid_core, QWidget* parent)
    : QObject(parent) {
    if (Spotlight::IsBigPictureActive() && qobject_cast<QDialog*>(parent)) {
        return;
    }
    repeat_delay_timer.setSingleShot(true);
    repeat_delay_timer.setInterval(RepeatInitialDelayMs);
    repeat_interval_timer.setInterval(RepeatIntervalMs);
    connect(&repeat_delay_timer, &QTimer::timeout, this, [this] {
        std::optional<ControllerNavAction> dir;
        bool bp = false;
        {
            std::scoped_lock lock{mutex};
            dir = held_direction;
            bp = big_picture_enabled;
        }
        if (bp && dir.has_value()) {
            emit TriggerAction(*dir);
            repeat_interval_timer.start();
        }
    });
    connect(&repeat_interval_timer, &QTimer::timeout, this, [this] {
        std::optional<ControllerNavAction> dir;
        bool bp = false;
        {
            std::scoped_lock lock{mutex};
            dir = held_direction;
            bp = big_picture_enabled;
        }
        if (bp && dir.has_value()) {
            emit TriggerAction(*dir);
        } else {
            repeat_interval_timer.stop();
        }
    });

    player1_controller = hid_core.GetEmulatedController(Core::HID::NpadIdType::Player1);
    handheld_controller = hid_core.GetEmulatedController(Core::HID::NpadIdType::Handheld);
    Core::HID::ControllerUpdateCallback engine_callback{
        .on_change = [this](Core::HID::ControllerTriggerType type) { ControllerUpdateEvent(type); },
        .is_npad_service = false,
    };
    player1_callback_key = player1_controller->SetCallback(engine_callback);
    handheld_callback_key = handheld_controller->SetCallback(engine_callback);
    is_controller_set = true;
}

ControllerNavigation::~ControllerNavigation() {
    UnloadController();
}

void ControllerNavigation::UnloadController() {
    gamepads.reset();
    StopRepeat();
    if (is_controller_set) {
        player1_controller->DeleteCallback(player1_callback_key);
        handheld_controller->DeleteCallback(handheld_callback_key);
        is_controller_set = false;
    }
}

void ControllerNavigation::SetBigPictureEnabled(bool enabled, InputCommon::InputSubsystem& input) {
    {
        std::scoped_lock lock{mutex};
        big_picture_enabled = enabled;
        home_pressed = false;
        home_chord_used = false;
    }
    if (enabled && !gamepads) {
        gamepads = std::make_unique<Gamepads>(*this, input);
    } else if (!enabled) {
        gamepads.reset();
        StopRepeat();
    }
}

std::optional<Qt::Key> ControllerNavigation::KeyForAction(ControllerNavAction action) {
    switch (action) {
    case ControllerNavAction::Up:
        return Qt::Key_Up;
    case ControllerNavAction::Down:
        return Qt::Key_Down;
    case ControllerNavAction::Left:
        return Qt::Key_Left;
    case ControllerNavAction::Right:
        return Qt::Key_Right;
    case ControllerNavAction::Confirm:
        return Qt::Key_Enter;
    case ControllerNavAction::Back:
        return Qt::Key_Escape;
    default:
        return std::nullopt;
    }
}

void ControllerNavigation::DispatchAction(ControllerNavAction action) {
    if (!big_picture_enabled) {
        if (const auto key = KeyForAction(action); key.has_value()) {
            emit TriggerKeyboardEvent(*key);
        }
        return;
    }
    emit TriggerAction(action);
}

void ControllerNavigation::StopRepeat() {
    {
        std::scoped_lock lock{mutex};
        held_dpad.reset();
        held_stick.reset();
        gamepad_direction.reset();
        held_direction.reset();
    }
    QMetaObject::invokeMethod(
        this,
        [this] {
            repeat_delay_timer.stop();
            repeat_interval_timer.stop();
        },
        Qt::QueuedConnection);
}

void ControllerNavigation::UpdateHeldDpad(std::optional<ControllerNavAction> direction) {
    held_dpad = direction;
    SyncHeldDirection();
}

void ControllerNavigation::UpdateHeldStick(std::optional<ControllerNavAction> direction) {
    held_stick = direction;
    SyncHeldDirection();
}

void ControllerNavigation::SyncHeldDirection() {
    if (!big_picture_enabled) {
        return;
    }
    const auto combined = gamepad_direction ? gamepad_direction : (held_dpad ? held_dpad : held_stick);
    if (held_direction == combined) {
        return;
    }
    held_direction = combined;
    QMetaObject::invokeMethod(
        this,
        [this, active = combined.has_value()] {
            repeat_interval_timer.stop();
            if (active) {
                repeat_delay_timer.start();
            } else {
                repeat_delay_timer.stop();
            }
        },
        Qt::QueuedConnection);
}

void ControllerNavigation::QueueAction(ControllerNavAction action) {
    QMetaObject::invokeMethod(
        this, [this, action] { emit TriggerAction(action); }, Qt::QueuedConnection);
}

void ControllerNavigation::QueueKeyboardEvent(Qt::Key key) {
    QMetaObject::invokeMethod(
        this, [this, key] { emit TriggerKeyboardEvent(key); }, Qt::QueuedConnection);
}

void ControllerNavigation::TriggerButton(Settings::NativeButton::Values native_button, Qt::Key key,
                                         ControllerNavAction action) {
    if (button_values[native_button].value && !button_values[native_button].locked) {
        if (big_picture_enabled) {
            QueueAction(action);
        } else {
            QueueKeyboardEvent(key);
        }
    }
}

void ControllerNavigation::TriggerExtraButton(Settings::NativeButton::Values native_button,
                                              ControllerNavAction action) {
    if (big_picture_enabled && button_values[native_button].value &&
        !button_values[native_button].locked) {
        QueueAction(action);
    }
}

void ControllerNavigation::ControllerUpdateEvent(Core::HID::ControllerTriggerType type) {
    std::scoped_lock lock{mutex};
    if (!Settings::values.controller_navigation && !big_picture_enabled) {
        return;
    }
    if (big_picture_enabled && InputCommon::InputSubsystem::IsDispatchingGamepadInput()) {
        return;
    }
    if (type == Core::HID::ControllerTriggerType::Button) {
        ControllerUpdateButton();
        return;
    }

    if (type == Core::HID::ControllerTriggerType::Stick) {
        ControllerUpdateStick();
        return;
    }
}

void ControllerNavigation::ControllerUpdateButton() {
    const auto controller_type = player1_controller->GetNpadStyleIndex();
    const auto& player1_buttons = player1_controller->GetButtonsValues();
    const auto& handheld_buttons = handheld_controller->GetButtonsValues();

    bool any_other_button_held = false;
    for (std::size_t i = 0; i < player1_buttons.size(); ++i) {
        const bool button = player1_buttons[i].value || handheld_buttons[i].value;
        // Trigger only once
        button_values[i].locked = button == button_values[i].value;
        button_values[i].value = button;
        if (big_picture_enabled && button && !button_values[i].locked) {
            const auto* source =
                player1_buttons[i].value ? player1_controller : handheld_controller;
            Gamepads::ObserveBinding(*this, [source, i] { return source->GetButtonParam(i); });
        }
        if (button && i != Settings::NativeButton::Home) {
            any_other_button_held = true;
        }
    }

    if (big_picture_enabled) {
        const bool home_now = button_values[Settings::NativeButton::Home].value;
        if (home_now) {
            if (!home_pressed) {
                home_pressed = true;
                home_chord_used = any_other_button_held;
                home_press_time = std::chrono::steady_clock::now();
            } else if (any_other_button_held) {
                home_chord_used = true;
            }
            // Never emit ordinary navigation while Home/Guide is held in Big Picture.
            held_dpad.reset();
            held_stick.reset();
            SyncHeldDirection();
            return;
        }
        if (home_pressed) {
            const bool solo_tap =
                !home_chord_used &&
                (std::chrono::steady_clock::now() - home_press_time) <= GuideMaxTapDuration;
            home_pressed = false;
            home_chord_used = false;
            if (solo_tap) {
                QueueAction(ControllerNavAction::Guide);
                return;
            }
        }
    } else {
        home_pressed = false;
        home_chord_used = false;
    }

    std::optional<ControllerNavAction> active_dpad{};
    switch (controller_type) {
    case Core::HID::NpadStyleIndex::Fullkey:
    case Core::HID::NpadStyleIndex::JoyconDual:
    case Core::HID::NpadStyleIndex::Handheld:
    case Core::HID::NpadStyleIndex::GameCube:
        TriggerButton(Settings::NativeButton::A, Qt::Key_Enter, ControllerNavAction::Confirm);
        TriggerButton(Settings::NativeButton::B, Qt::Key_Escape, ControllerNavAction::Back);
        TriggerButton(Settings::NativeButton::DDown, Qt::Key_Down, ControllerNavAction::Down);
        TriggerButton(Settings::NativeButton::DLeft, Qt::Key_Left, ControllerNavAction::Left);
        TriggerButton(Settings::NativeButton::DRight, Qt::Key_Right, ControllerNavAction::Right);
        TriggerButton(Settings::NativeButton::DUp, Qt::Key_Up, ControllerNavAction::Up);
        TriggerExtraButton(Settings::NativeButton::X, ControllerNavAction::ContextMenu);
        TriggerExtraButton(Settings::NativeButton::Plus, ControllerNavAction::Settings);
        TriggerExtraButton(Settings::NativeButton::Y, ControllerNavAction::Search);
        TriggerExtraButton(Settings::NativeButton::L, ControllerNavAction::PagePrev);
        TriggerExtraButton(Settings::NativeButton::R, ControllerNavAction::PageNext);
        if (button_values[Settings::NativeButton::DDown].value) {
            active_dpad = ControllerNavAction::Down;
        } else if (button_values[Settings::NativeButton::DUp].value) {
            active_dpad = ControllerNavAction::Up;
        } else if (button_values[Settings::NativeButton::DLeft].value) {
            active_dpad = ControllerNavAction::Left;
        } else if (button_values[Settings::NativeButton::DRight].value) {
            active_dpad = ControllerNavAction::Right;
        }
        break;
    case Core::HID::NpadStyleIndex::JoyconLeft:
        TriggerButton(Settings::NativeButton::DDown, Qt::Key_Enter, ControllerNavAction::Confirm);
        TriggerButton(Settings::NativeButton::DLeft, Qt::Key_Escape, ControllerNavAction::Back);
        TriggerExtraButton(Settings::NativeButton::DUp, ControllerNavAction::ContextMenu);
        TriggerExtraButton(Settings::NativeButton::Minus, ControllerNavAction::Settings);
        TriggerExtraButton(Settings::NativeButton::SLLeft, ControllerNavAction::PagePrev);
        TriggerExtraButton(Settings::NativeButton::SRLeft, ControllerNavAction::PageNext);
        break;
    case Core::HID::NpadStyleIndex::JoyconRight:
        TriggerButton(Settings::NativeButton::X, Qt::Key_Enter, ControllerNavAction::Confirm);
        TriggerButton(Settings::NativeButton::A, Qt::Key_Escape, ControllerNavAction::Back);
        TriggerExtraButton(Settings::NativeButton::Y, ControllerNavAction::ContextMenu);
        TriggerExtraButton(Settings::NativeButton::Plus, ControllerNavAction::Settings);
        TriggerExtraButton(Settings::NativeButton::SLRight, ControllerNavAction::PagePrev);
        TriggerExtraButton(Settings::NativeButton::SRRight, ControllerNavAction::PageNext);
        break;
    default:
        break;
    }

    UpdateHeldDpad(active_dpad);
}

void ControllerNavigation::ControllerUpdateStick() {
    if (home_pressed) {
        return;
    }
    const auto controller_type = player1_controller->GetNpadStyleIndex();
    const auto& player1_sticks = player1_controller->GetSticksValues();
    const auto& handheld_sticks = handheld_controller->GetSticksValues();
    std::optional<ControllerNavAction> active_stick{};

    for (std::size_t i = 0; i < player1_sticks.size(); ++i) {
        const bool player1 = player1_sticks[i].down || player1_sticks[i].left ||
                             player1_sticks[i].right || player1_sticks[i].up;
        const auto& stick = player1 ? player1_sticks[i] : handheld_sticks[i];
        stick_values[i].down = stick.down && !stick_values[i].down;
        stick_values[i].left = stick.left && !stick_values[i].left;
        stick_values[i].right = stick.right && !stick_values[i].right;
        stick_values[i].up = stick.up && !stick_values[i].up;

        const auto emit_dir = [this, player1, i](Qt::Key key, ControllerNavAction action) {
            if (big_picture_enabled) {
                const auto* source = player1 ? player1_controller : handheld_controller;
                Gamepads::ObserveBinding(*this, [source, i] { return source->GetStickParam(i); });
                QueueAction(action);
            } else {
                QueueKeyboardEvent(key);
            }
        };

        if (i == Settings::NativeAnalog::LStick) {
            switch (controller_type) {
            case Core::HID::NpadStyleIndex::Fullkey:
            case Core::HID::NpadStyleIndex::JoyconDual:
            case Core::HID::NpadStyleIndex::Handheld:
            case Core::HID::NpadStyleIndex::GameCube:
                if (stick_values[i].down) {
                    emit_dir(Qt::Key_Down, ControllerNavAction::Down);
                } else if (stick_values[i].left) {
                    emit_dir(Qt::Key_Left, ControllerNavAction::Left);
                } else if (stick_values[i].right) {
                    emit_dir(Qt::Key_Right, ControllerNavAction::Right);
                } else if (stick_values[i].up) {
                    emit_dir(Qt::Key_Up, ControllerNavAction::Up);
                }
                if (stick.down) {
                    active_stick = ControllerNavAction::Down;
                } else if (stick.left) {
                    active_stick = ControllerNavAction::Left;
                } else if (stick.right) {
                    active_stick = ControllerNavAction::Right;
                } else if (stick.up) {
                    active_stick = ControllerNavAction::Up;
                }
                break;
            case Core::HID::NpadStyleIndex::JoyconLeft:
                if (stick_values[i].left) {
                    emit_dir(Qt::Key_Down, ControllerNavAction::Down);
                } else if (stick_values[i].up) {
                    emit_dir(Qt::Key_Left, ControllerNavAction::Left);
                } else if (stick_values[i].down) {
                    emit_dir(Qt::Key_Right, ControllerNavAction::Right);
                } else if (stick_values[i].right) {
                    emit_dir(Qt::Key_Up, ControllerNavAction::Up);
                }
                if (stick.left) {
                    active_stick = ControllerNavAction::Down;
                } else if (stick.up) {
                    active_stick = ControllerNavAction::Left;
                } else if (stick.down) {
                    active_stick = ControllerNavAction::Right;
                } else if (stick.right) {
                    active_stick = ControllerNavAction::Up;
                }
                break;
            default:
                break;
            }
        }

        if (i == Settings::NativeAnalog::RStick &&
            controller_type == Core::HID::NpadStyleIndex::JoyconRight) {
            if (stick_values[i].right) {
                emit_dir(Qt::Key_Down, ControllerNavAction::Down);
            } else if (stick_values[i].down) {
                emit_dir(Qt::Key_Left, ControllerNavAction::Left);
            } else if (stick_values[i].up) {
                emit_dir(Qt::Key_Right, ControllerNavAction::Right);
            } else if (stick_values[i].left) {
                emit_dir(Qt::Key_Up, ControllerNavAction::Up);
            }
            if (stick.right) {
                active_stick = ControllerNavAction::Down;
            } else if (stick.down) {
                active_stick = ControllerNavAction::Left;
            } else if (stick.up) {
                active_stick = ControllerNavAction::Right;
            } else if (stick.left) {
                active_stick = ControllerNavAction::Up;
            }
        }
        stick_values[i] = stick;
    }
    UpdateHeldStick(active_stick);
}
