// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <memory>
#include <mutex>
#include <optional>

#include <QKeyEvent>
#include <QObject>
#include <QTimer>

#include "common/input.h"
#include "common/settings_input.h"

namespace InputCommon {
class InputSubsystem;
}

namespace Core::HID {
using ButtonValues = std::array<Common::Input::ButtonStatus, Settings::NativeButton::NumButtons>;
using SticksValues = std::array<Common::Input::StickStatus, Settings::NativeAnalog::NumAnalogs>;
enum class ControllerTriggerType;
class EmulatedController;
class HIDCore;
} // namespace Core::HID

enum class ControllerNavAction {
    Up,
    Down,
    Left,
    Right,
    Confirm,
    Back,
    ContextMenu,
    Search,
    PagePrev,
    PageNext,
    Settings,
    ExitBigPicture,
    Guide,
};

class ControllerNavigation : public QObject {
    Q_OBJECT

public:
    explicit ControllerNavigation(Core::HID::HIDCore& hid_core, QWidget* parent = nullptr);
    ~ControllerNavigation() override;

    /// Disables events from the emulated controller
    void UnloadController();

    /// Enables Big Picture semantic actions, solo Guide overlay press, and held-direction repeat.
    /// Off by default so desktop controller navigation remains identical to ordinary desktop mode.
    void SetBigPictureEnabled(bool enabled, InputCommon::InputSubsystem& input);

    /// Emits a navigation action directly (used for virtual controller input and tests).
    void DispatchAction(ControllerNavAction action);

signals:
    void TriggerKeyboardEvent(Qt::Key key);
    void TriggerAction(ControllerNavAction action);

private:
    class Gamepads;
    std::unique_ptr<Gamepads> gamepads;
    void QueueAction(ControllerNavAction action);
    void QueueKeyboardEvent(Qt::Key key);
    void TriggerButton(Settings::NativeButton::Values native_button, Qt::Key key,
                       ControllerNavAction action);
    void TriggerExtraButton(Settings::NativeButton::Values native_button,
                            ControllerNavAction action);
    void ControllerUpdateEvent(Core::HID::ControllerTriggerType type);
    void ControllerUpdateButton();
    void ControllerUpdateStick();
    void UpdateHeldDpad(std::optional<ControllerNavAction> direction);
    void UpdateHeldStick(std::optional<ControllerNavAction> direction);
    void SyncHeldDirection();
    void StopRepeat();
    static std::optional<Qt::Key> KeyForAction(ControllerNavAction action);

    std::mutex mutex;

    Core::HID::EmulatedController* player1_controller{};
    Core::HID::EmulatedController* handheld_controller{};
    Core::HID::ButtonValues button_values{};
    Core::HID::SticksValues stick_values{};

    int player1_callback_key{};
    int handheld_callback_key{};
    bool is_controller_set{};
    bool big_picture_enabled{};
    bool home_pressed{};
    bool home_chord_used{};
    std::chrono::steady_clock::time_point home_press_time{};
    std::optional<ControllerNavAction> held_dpad{};
    std::optional<ControllerNavAction> held_stick{};
    std::optional<ControllerNavAction> held_direction{};
    std::optional<ControllerNavAction> gamepad_direction{};
    QTimer repeat_delay_timer;
    QTimer repeat_interval_timer;
};
