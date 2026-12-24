// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2018 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <cfgmgr32.h>
#endif
#ifdef __linux__
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <unistd.h>
#endif
#include "common/logging.h"
#include "common/math_util.h"
#include "common/param_package.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/thread.h"
#include "common/vector_math.h"
#include "input_common/drivers/joycon2link.h"
#include "input_common/drivers/sdl_driver.h"
#include "input_common/helpers/dualsense_haptics.h"
#include "input_common/helpers/rumble_mapping.h"
#ifdef HAVE_RENHDRUM
#include "input_common/drivers/renhdrum_api.h"
#include "input_common/drivers/renhdrum_pad.h"
#endif
#ifdef HAVE_SWITCH2_BLE
#include "input_common/drivers/switch2_ble.h"
#endif

namespace InputCommon {

namespace {
thread_local bool dispatching_gamepad_input{};
#ifdef _WIN32
bool HasXInput360UsbDevice() {
    constexpr wchar_t enumerator[] = L"USB";
    constexpr ULONG flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
    constexpr std::wstring_view device_id = L"USB\\VID_045E&PID_028E";

    for (int attempt = 0; attempt < 2; ++attempt) {
        ULONG size{};
        if (CM_Get_Device_ID_List_SizeW(&size, enumerator, flags) != CR_SUCCESS || size == 0) {
            return false;
        }

        std::vector<wchar_t> ids(size);
        const auto result = CM_Get_Device_ID_ListW(enumerator, ids.data(), size, flags);
        if (result == CR_BUFFER_SMALL) {
            continue;
        }
        if (result != CR_SUCCESS) {
            return false;
        }

        for (auto* id = ids.data(); *id != L'\0';) {
            const std::wstring_view instance_id{id};
            if (instance_id.size() > device_id.size() &&
                (instance_id[device_id.size()] == L'\\' || instance_id[device_id.size()] == L'&') &&
                CompareStringOrdinal(id, static_cast<int>(device_id.size()), device_id.data(),
                                     static_cast<int>(device_id.size()), TRUE) == CSTR_EQUAL) {
                return true;
            }
            id += instance_id.size() + 1;
        }
        return false;
    }
    return false;
}
#endif

Common::UUID GetGUID(SDL_Joystick* joystick) {
    const SDL_GUID guid = SDL_GetJoystickGUID(joystick);
    std::array<u8, 16> data{};
    std::memcpy(data.data(), guid.data, sizeof(data));
    // Clear controller name crc
    std::memset(data.data() + 2, 0, sizeof(u16));
    return Common::UUID{data};
}

using GamepadBindings = std::vector<SDL_GamepadBinding>;

SDL_GamepadBinding EmptyBinding() {
    SDL_GamepadBinding binding{};
    binding.input_type = SDL_GAMEPAD_BINDTYPE_NONE;
    return binding;
}

GamepadBindings GetBindings(SDL_Gamepad* controller) {
    if (controller == nullptr) {
        return {};
    }

    int binding_count = 0;
    SDL_GamepadBinding** bindings = SDL_GetGamepadBindings(controller, &binding_count);
    if (bindings == nullptr) {
        return {};
    }

    GamepadBindings cached_bindings{};
    cached_bindings.reserve(static_cast<std::size_t>(binding_count));
    for (int i = 0; i < binding_count; ++i) {
        if (const auto* current = bindings[i]) {
            cached_bindings.emplace_back(*current);
        }
    }
    SDL_free(bindings);
    return cached_bindings;
}

template <typename Predicate>
SDL_GamepadBinding FindBinding(const GamepadBindings& bindings, Predicate matches) {
    const auto it = std::find_if(bindings.begin(), bindings.end(), matches);
    return it != bindings.end() ? *it : EmptyBinding();
}

/// Bit mask of the joystick axes the gamepad mapping reads reversed for a stick. Apple's
/// GameController backend reports stick Y up-positive and reverses it in the mapping it
/// generates, while Lichii reads joystick axes in SDL's down-positive convention (#1399).
u64 GetReversedStickAxes([[maybe_unused]] const GamepadBindings& bindings) {
#ifdef __APPLE__
    u64 reversed = 0;
    for (const auto& binding : bindings) {
        if (binding.input_type != SDL_GAMEPAD_BINDTYPE_AXIS ||
            binding.output_type != SDL_GAMEPAD_BINDTYPE_AXIS) {
            continue;
        }
        const auto& input = binding.input.axis;
        const auto& output = binding.output.axis;
        if (output.axis_min == SDL_JOYSTICK_AXIS_MIN && output.axis_max == SDL_JOYSTICK_AXIS_MAX &&
            input.axis_min == SDL_JOYSTICK_AXIS_MAX && input.axis_max == SDL_JOYSTICK_AXIS_MIN &&
            input.axis >= 0 && input.axis < 64) {
            reversed |= u64{1} << input.axis;
        }
    }
    return reversed;
#else
    return 0;
#endif
}

std::string_view GetJoystickBackend(const SDL_GUID& guid) {
    switch (guid.data[14]) {
    case 'h':
        return "HIDAPI";
    case 'm':
        return "GameController";
    case 'r':
        return "RawInput";
    case 'w':
        return "WGI";
    case 'x':
        return "XInput";
    case 'v':
        return "virtual";
    default:
        return "native";
    }
}

void LogJoystickDetails(SDL_Joystick* joystick, SDL_Gamepad* gamepad, u64 reversed_axes) {
    const SDL_GUID guid = SDL_GetJoystickGUID(joystick);
    std::array<char, 33> guid_string{};
    SDL_GUIDToString(guid, guid_string.data(), static_cast<int>(guid_string.size()));
    std::string axes;
    const int axis_count = SDL_GetNumJoystickAxes(joystick);
    for (int axis = 0; axis < axis_count; ++axis) {
        axes += fmt::format("{}{}", axis == 0 ? "" : " ", SDL_GetJoystickAxis(joystick, axis));
    }
    char* const mapping = gamepad != nullptr ? SDL_GetGamepadMapping(gamepad) : nullptr;
    LOG_INFO(Input, "SDL GUID {}, backend {}, axes [{}], reversed stick axes {:#x}, mapping: {}",
             guid_string.data(), GetJoystickBackend(guid), axes, reversed_axes,
             mapping != nullptr ? mapping : "none");
    SDL_free(mapping);
}

SDL_GamepadBinding GetBindingForButton(const GamepadBindings& bindings, SDL_GamepadButton button) {
    return FindBinding(bindings, [button](const SDL_GamepadBinding& current) {
        return current.output_type == SDL_GAMEPAD_BINDTYPE_BUTTON &&
               current.output.button == static_cast<SDL_GamepadButton>(button);
    });
}

SDL_GamepadBinding GetBindingForAxis(const GamepadBindings& bindings, SDL_GamepadAxis axis) {
    return FindBinding(bindings, [axis](const SDL_GamepadBinding& current) {
        return current.output_type == SDL_GAMEPAD_BINDTYPE_AXIS &&
               current.output.axis.axis == static_cast<SDL_GamepadAxis>(axis);
    });
}

bool IsWiredDualSense(SDL_Gamepad* gamepad) {
    return SDL_GetGamepadType(gamepad) == SDL_GAMEPAD_TYPE_PS5 &&
           SDL_GetGamepadConnectionState(gamepad) == SDL_JOYSTICK_CONNECTION_WIRED;
}

int CountWiredDualSenses() {
    int gamepad_count = 0;
    SDL_JoystickID* gamepads = SDL_GetGamepads(&gamepad_count);
    int count = 0;
    for (int i = 0; gamepads != nullptr && i < gamepad_count; ++i) {
        SDL_Gamepad* gamepad = SDL_GetGamepadFromID(gamepads[i]);
        if (gamepad != nullptr && IsWiredDualSense(gamepad)) {
            ++count;
        }
    }
    SDL_free(gamepads);
    return count;
}

constexpr std::chrono::seconds SilentConnectionTimeout{10};

/// The warning for a controller that sent no input since it connected, when the raw HID device
/// behind its evdev node (the path SDL_GetJoystickPath returns) can't be opened. Empty otherwise.
std::string DescribeUnreadableHidraw([[maybe_unused]] const std::string& name,
                                     [[maybe_unused]] const std::string& joystick_path) {
#ifdef __linux__
    constexpr std::string_view input_dir = "/dev/input/";
    if (!joystick_path.starts_with(input_dir)) {
        return {};
    }
    // /sys/class/input/eventN/device is the input device, and its device is the HID device
    std::error_code ec;
    const auto hid_device = std::filesystem::canonical(
        std::filesystem::path{"/sys/class/input"} / joystick_path.substr(input_dir.size()) /
            "device" / "device",
        ec);
    if (ec) {
        return {};
    }
    for (const auto& entry : std::filesystem::directory_iterator{hid_device / "hidraw", ec}) {
        const std::string node = "/dev/" + entry.path().filename().string();
        if (access(node.c_str(), R_OK | W_OK) == 0) {
            continue;
        }
        const std::string error = std::strerror(errno);
        // HID devices are named BUS:VENDOR:PRODUCT.INSTANCE, and the instance changes on reconnect
        std::string hid_name = hid_device.filename().string();
        hid_name = hid_name.substr(0, hid_name.rfind('.'));
        return fmt::format(
            "{} has sent no input in the {} s since it connected, and its raw HID device {} "
            "can't be opened ({}). Bluetooth LE controllers come up through uhid, where logind "
            "often doesn't give your user access to the hidraw node. If the controller does "
            "nothing, allow access with a udev rule, for example in "
            "/etc/udev/rules.d/72-lichii-hidraw.rules: "
            "KERNEL==\"hidraw*\", KERNELS==\"{}.*\", MODE=\"0666\" (then run "
            "\"sudo udevadm control --reload && sudo udevadm trigger\" and reconnect the "
            "controller).",
            name, SilentConnectionTimeout.count(), node, error, hid_name);
    }
#endif
    return {};
}
} // Anonymous namespace

static bool SDLEventWatcher(void* user_data, SDL_Event* event) {
    auto* const sdl_state = static_cast<SDLDriver*>(user_data);

    sdl_state->HandleGameControllerEvent(*event);

    return true;
}

class SDLJoystick {
public:
    SDLJoystick(Common::UUID guid_, int port_, SDL_Joystick* joystick,
                                SDL_Gamepad* game_controller)
                : guid{guid_}, port{port_}, sdl_joystick{joystick, &SDL_CloseJoystick},
                    sdl_controller{game_controller, &SDL_CloseGamepad},
                    reversed_axes{GetReversedStickAxes(GetBindings(game_controller))} {
#ifdef HAVE_RENHDRUM
        renhdrum.Connect(game_controller);
#endif
        EnableMotion();
    }

    f32 GetAxisValue(int axis, s16 value) const {
        const f32 axis_value = value / 32767.0f;
        const bool reversed = axis >= 0 && axis < 64 && ((reversed_axes >> axis) & 1) != 0;
        return reversed ? -axis_value : axis_value;
    }

    u64 GetReversedAxes() const {
        return reversed_axes;
    }

    void EnableMotion() {
        if (!sdl_controller) {
            return;
        }
        SDL_Gamepad* controller = sdl_controller.get();
        last_motion_report = std::chrono::steady_clock::now();
        if (HasMotion()) {
            SDL_SetGamepadSensorEnabled(controller, SDL_SENSOR_ACCEL, false);
            SDL_SetGamepadSensorEnabled(controller, SDL_SENSOR_GYRO, false);
        }
        has_accel = SDL_GamepadHasSensor(controller, SDL_SENSOR_ACCEL);
        has_gyro = SDL_GamepadHasSensor(controller, SDL_SENSOR_GYRO);
        if (has_accel) {
            if (!SDL_SetGamepadSensorEnabled(controller, SDL_SENSOR_ACCEL, true)) {
                LOG_WARNING(Input, "Failed to enable accelerometer sensor: {}", SDL_GetError());
            }
        }
        if (has_gyro) {
            if (!SDL_SetGamepadSensorEnabled(controller, SDL_SENSOR_GYRO, true)) {
                LOG_WARNING(Input, "Failed to enable gyroscope sensor: {}", SDL_GetError());
            }
        }

        // EnableMotion is also called to recover a stalled sensor, so only log when the reported
        // capabilities actually change instead of on every restart.
        if (!motion_capabilities_logged || logged_accel != has_accel || logged_gyro != has_gyro) {
            LOG_INFO(Input, "Controller motion capabilities: accel={} gyro={}", has_accel,
                     has_gyro);
            motion_capabilities_logged = true;
            logged_accel = has_accel;
            logged_gyro = has_gyro;
        }
    }

    bool HasMotion() const {
        return has_gyro || has_accel;
    }

    /// A connected controller with sensors that sent no report for a while: some controllers
    /// stop reporting when another program (Steam Input) changes their sensor mode, or after
    /// they reconnect. Returns true when EnableMotion should restart them, backing off up to
    /// MaxMotionStallRetry while they stay silent.
    bool IsMotionStalled(std::chrono::steady_clock::time_point now) {
        std::scoped_lock lock{mutex};
        if (!sdl_controller || !HasMotion() || now - last_motion_report < motion_stall_retry) {
            return false;
        }
        motion_stall_retry = (std::min)(motion_stall_retry * 2, MaxMotionStallRetry);
        return true;
    }

    bool UpdateMotion(SDL_GamepadSensorEvent event) {
        constexpr float gravity_constant = 9.80665f;
        std::scoped_lock lock{mutex};
        last_motion_report = std::chrono::steady_clock::now();
        motion_stall_retry = InitialMotionStallRetry;
        const u64 sensor_timestamp = event.sensor_timestamp != 0 ? event.sensor_timestamp
                                                                 : event.timestamp;

        if (last_motion_update == 0) {
            last_motion_update = sensor_timestamp;
            return false;
        }
        if (sensor_timestamp < last_motion_update) {
            // The sensor clock went back (a reconnected controller starts it again from zero).
            // Follow it instead of dropping every report until it passes the old value.
            last_motion_update = sensor_timestamp;
            return false;
        }

        // SDL3 reports sensor timestamps in nanoseconds, while the input stack expects
        // delta timestamps in microseconds.
        const u64 time_difference = (sensor_timestamp - last_motion_update) / 1000;
        last_motion_update = sensor_timestamp;
        switch (event.sensor) {
        case SDL_SENSOR_ACCEL: {
            motion.accel_x = -event.data[0] / gravity_constant;
            motion.accel_y = event.data[2] / gravity_constant;
            motion.accel_z = -event.data[1] / gravity_constant;
            break;
        }
        case SDL_SENSOR_GYRO: {
            motion.gyro_x = event.data[0] / (f32(std::numbers::pi_v<float>) * 2);
            motion.gyro_y = -event.data[2] / (f32(std::numbers::pi_v<float>) * 2);
            motion.gyro_z = event.data[1] / (f32(std::numbers::pi_v<float>) * 2);
            break;
        }
        }

        // Ignore duplicated timestamps
        if (time_difference == 0) {
            return false;
        }

        // Motion data is invalid
        if (motion.accel_x == 0 && motion.gyro_x == 0 && motion.accel_y == 0 &&
            motion.gyro_y == 0 && motion.accel_z == 0 && motion.gyro_z == 0) {
            if (motion_error_count++ < motion_restart_threshold) {
                return false;
            }
            // Try restarting the sensor. Back off exponentially so a sensor that keeps reporting
            // zeros (observed on the Steam Deck) isn't toggled several times a
            // second for the whole session.
            motion_error_count = 0;
            motion_restart_threshold =
                std::min(motion_restart_threshold * 2, MaxMotionRestartThreshold);
            EnableMotion();
            return false;
        }

        motion_error_count = 0;
        motion_restart_threshold = InitialMotionRestartThreshold;
        motion.delta_timestamp = time_difference;
        return true;
    }

    const BasicMotion& GetMotion() const {
        return motion;
    }

    void PlayStandard(const Common::Input::VibrationStatus& vibration) {
        const bool linear = vibration.type == Common::Input::VibrationAmplificationType::Linear;
        RumblePlay(vibration, HasHDRumble() ? 1.0f : linear ? 0.5f : 0.35f);
    }

    bool RumblePlay(const Common::Input::VibrationStatus& vibration, f32 curve_factor) {
        constexpr u32 rumble_max_duration_ms = 2000;
        std::scoped_lock lock{rumble_mutex};
        // Both sides of the emulated controller can land on this pad. Keep each side's latest
        // vibration and play the stronger of the two on each motor, so one side doesn't
        // overwrite the other.
        if (vibration.side != Common::Input::VibrationSide::Right) {
            side_vibrations[0] = vibration;
        }
        if (vibration.side != Common::Input::VibrationSide::Left) {
            side_vibrations[1] = vibration;
        }
        const auto map = Settings::values.rumble_frequency_mapping.GetValue()
                             ? MapRumbleByFrequency
                             : MapRumbleByBand;
        const MotorStrengths left = map(side_vibrations[0], curve_factor);
        const MotorStrengths right = map(side_vibrations[1], curve_factor);
        const auto low_amplitude = static_cast<u16>((std::max)(left.low, right.low) * 0xFFFF);
        const auto high_amplitude = static_cast<u16>((std::max)(left.high, right.high) * 0xFFFF);

        if (sdl_controller) {
            const bool rumbled = SDL_RumbleGamepad(sdl_controller.get(), low_amplitude,
                                                   high_amplitude, rumble_max_duration_ms);
            // After the body motors: on Windows with raw input, SDL plays trigger rumble through
            // Windows.Gaming.Input, which sets all four motors at once from the values SDL kept
            // from the last SDL_RumbleGamepad. Sent first, it played the previous update's body
            // rumble over the one XInput had just set.
            TriggerRumblePlay(left.high, right.high, rumble_max_duration_ms);
            return rumbled;
        } else if (sdl_joystick) {
            return SDL_RumbleJoystick(sdl_joystick.get(), low_amplitude, high_amplitude,
                                      rumble_max_duration_ms);
        }

        return false;
    }

    /// On controllers with motors in their triggers, plays each side's light (high band) rumble
    /// on its trigger too, the left side on the left trigger and the right side on the right one,
    /// at Settings::values.trigger_rumble_strength percent. Under rumble_mutex.
    void TriggerRumblePlay(f32 left_high, f32 right_high, u32 duration_ms) {
        const int percent = Settings::values.trigger_rumble_strength.GetValue();
        if (percent == 0 && !triggers_rumbling) {
            return;
        }
        SDL_Gamepad* const gamepad = sdl_controller.get();
        const bool has_trigger_rumble = SDL_GetBooleanProperty(
            SDL_GetGamepadProperties(gamepad), SDL_PROP_GAMEPAD_CAP_TRIGGER_RUMBLE_BOOLEAN, false);
        if (!trigger_rumble_logged) {
            trigger_rumble_logged = true;
            LOG_INFO(Input, "{}: trigger rumble {}", GetControllerName(),
                     has_trigger_rumble ? "available" : "not available");
        }
        if (!has_trigger_rumble) {
            triggers_rumbling = false;
            return;
        }
        const f32 scale = static_cast<f32>(percent) / 100.0f;
        const auto to_motor = [scale](f32 high) {
            return static_cast<u16>(std::clamp(high * scale, 0.0f, 1.0f) * 0xFFFF);
        };
        const u16 left_trigger = to_motor(left_high);
        const u16 right_trigger = to_motor(right_high);
        SDL_RumbleGamepadTriggers(gamepad, left_trigger, right_trigger, duration_ms);
        // (switched off in the menu while rumbling: one more call stops the triggers)
        triggers_rumbling = left_trigger != 0 || right_trigger != 0;
    }

    /// Plays the vibration on the DualSense haptics. Returns false when the controller uses
    /// standard rumble instead.
    bool HapticsPlay(const Common::Input::VibrationStatus& vibration) {
#ifdef HAVE_RENHDRUM
        if (renhdrum.Submit(vibration)) {
            return true;
        }
#endif
        if (!UseDualSenseHaptics()) {
            return false;
        }
        haptics.SetVibration(vibration);
        return true;
    }

    bool IsHapticsOpen() {
#ifdef HAVE_RENHDRUM
        if (renhdrum.IsActive()) {
            return true;
        }
#endif
        std::scoped_lock lock{haptics_mutex};
        return haptics.IsOpen();
    }

    /// Closes the haptics when their audio device is removed: SDL keeps feeding the stream to a
    /// silent zombie device, so standard rumble takes over until the device can be opened again.
    void CloseHapticsOnDevice(SDL_AudioDeviceID device_id) {
#ifdef HAVE_RENHDRUM
        renhdrum.AudioRemoved(device_id);
#endif
        std::scoped_lock lock{haptics_mutex};
        if (haptics.UsesDevice(device_id)) {
            LOG_INFO(Input, "DualSense haptics audio device removed, using standard rumble");
            haptics.Close();
        }
    }

    bool HasHDRumble() const {
        constexpr Uint16 valve_vendor_id = 0x28DE;
        const auto is_known_hd_type = [](SDL_GamepadType type) {
            return type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO ||
                   type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT ||
                   type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT ||
                   type == SDL_GAMEPAD_TYPE_PS5;
        };

        // Valve hardware doesn't have any enums in SDL, so we have to support it manually.
        // Since they have HD rumble, we can assume that all their hardware supports it, even if we can't detect the exact type.
        if (sdl_controller) {
            if (is_known_hd_type(SDL_GetGamepadType(sdl_controller.get())) ||
                SDL_GetGamepadVendor(sdl_controller.get()) == valve_vendor_id) {
                return true;
            }
        }

        if (sdl_joystick) {
            if (SDL_GetJoystickVendor(sdl_joystick.get()) == valve_vendor_id) {
                return true;
            }
        }

        return false;
    }

    void EnableVibration(bool is_enabled) {
        has_vibration = is_enabled;
        is_vibration_tested = true;
    }

    bool HasVibration() const {
        return has_vibration;
    }

    bool IsVibrationTested() const {
        return is_vibration_tested;
    }

    /// Starts the silent connection check for a new connection at joystick_path.
    void StartSilenceCheck(std::string joystick_path) {
        std::string name = GetControllerName();
        std::scoped_lock lock{silence_mutex};
        silence = SilenceCheck{
            .name = std::move(name),
            .path = std::move(joystick_path),
            .connected_at = std::chrono::steady_clock::now(),
        };
        input_seen = false;
    }

    void MarkInput() {
        input_seen.store(true, std::memory_order_relaxed);
    }

    /// Once per connection, SilentConnectionTimeout after it connected without input: returns
    /// the warning when its raw HID device can't be opened, empty otherwise.
    std::string CheckSilentConnection(std::chrono::steady_clock::time_point now) {
        std::scoped_lock lock{silence_mutex};
        if (!silence || silence->checked || input_seen ||
            now - silence->connected_at < SilentConnectionTimeout) {
            return {};
        }
        silence->checked = true;
        silence->warning = DescribeUnreadableHidraw(silence->name, silence->path);
        return silence->warning;
    }

    /// The silent connection warning, until the controller sends input.
    std::string GetSilenceWarning() const {
        std::scoped_lock lock{silence_mutex};
        if (!silence || input_seen) {
            return {};
        }
        return silence->warning;
    }

    /**
     * The Pad identifier of the joystick
     */
    const PadIdentifier GetPadIdentifier() const {
        return {
            .guid = guid,
            .port = static_cast<std::size_t>(port),
            .pad = 0,
        };
    }

    /**
     * The guid of the joystick
     */
    const Common::UUID& GetGUID() const {
        return guid;
    }

    /**
     * The number of joystick from the same type that were connected before this joystick
     */
    int GetPort() const {
        return port;
    }

    SDL_Joystick* GetSDLJoystick() const {
        return sdl_joystick.get();
    }

    SDL_Gamepad* GetSDLGameController() const {
        return sdl_controller.get();
    }

    void SetSDLJoystick(SDL_Joystick* joystick, SDL_Gamepad* controller) {
#ifdef HAVE_RENHDRUM
        renhdrum.Connect(controller);
#endif
        {
            std::scoped_lock lock{haptics_mutex};
            haptics.Close();
            last_haptics_open_attempt.reset();
        }
        {
            std::scoped_lock lock{silence_mutex};
            silence.reset();
        }
        {
            std::scoped_lock lock{mutex};
            last_motion_update = 0;
            motion_error_count = 0;
            // A new connection (or none) is tested for vibration again.
            is_vibration_tested = false;
            has_vibration = false;
            motion_restart_threshold = InitialMotionRestartThreshold;
        }
        sdl_joystick.reset(joystick);
        sdl_controller.reset(controller);
        reversed_axes = GetReversedStickAxes(GetBindings(controller));
    }

#ifdef HAVE_RENHDRUM
    RenHDrumPad renhdrum;

    void PumpRumble(bool enabled, bool single_dualsense, bool steam_input) {
        const bool was_active = renhdrum.IsActive();
        if (enabled && !was_active && IsHapticsOpen()) {
            std::scoped_lock lock{haptics_mutex};
            haptics.Close();
            last_haptics_open_attempt.reset();
        }
        const auto fallback = renhdrum.Pump(enabled, single_dualsense, steam_input);
        if (!was_active && renhdrum.IsActive()) {
            std::scoped_lock lock{rumble_mutex};
            side_vibrations = {};
            if (triggers_rumbling && sdl_controller) {
                SDL_RumbleGamepadTriggers(sdl_controller.get(), 0, 0, 0);
                triggers_rumbling = false;
            }
        }
        for (const auto& side : fallback) {
            if (side) {
                PlayStandard(*side);
            }
        }
    }
#endif

    bool IsJoyconLeft() const {
        const std::string controller_name = GetControllerName();
        if (std::strstr(controller_name.c_str(), "Joy-Con Left") != nullptr) {
            return true;
        }
        if (std::strstr(controller_name.c_str(), "Joy-Con (L)") != nullptr) {
            return true;
        }
        return false;
    }

    bool IsJoyconRight() const {
        const std::string controller_name = GetControllerName();
        if (std::strstr(controller_name.c_str(), "Joy-Con Right") != nullptr) {
            return true;
        }
        if (std::strstr(controller_name.c_str(), "Joy-Con (R)") != nullptr) {
            return true;
        }
        return false;
    }

    Common::Input::BatteryLevel GetBatteryLevel(SDL_PowerState battery_level, int percent) {
        if (battery_level == SDL_POWERSTATE_CHARGING) {
            return Common::Input::BatteryLevel::Charging;
        }

        if (percent >= 0 && percent <= 100) {
            if (percent <= 5) {
                return Common::Input::BatteryLevel::Empty;
            }
            if (percent <= 20) {
                return Common::Input::BatteryLevel::Critical;
            }
            if (percent <= 40) {
                return Common::Input::BatteryLevel::Low;
            }
            if (percent <= 70) {
                return Common::Input::BatteryLevel::Medium;
            }
            return Common::Input::BatteryLevel::Full;
        }

        switch (battery_level) {
        case SDL_POWERSTATE_ON_BATTERY:
            return Common::Input::BatteryLevel::Medium;
        case SDL_POWERSTATE_NO_BATTERY:
            return Common::Input::BatteryLevel::None;
        case SDL_POWERSTATE_CHARGED:
            return Common::Input::BatteryLevel::Full;
        case SDL_POWERSTATE_ERROR:
        case SDL_POWERSTATE_UNKNOWN:
        default:
            return Common::Input::BatteryLevel::None;
        }
    }

    std::string GetControllerName() const {
        if (sdl_controller) {
            switch (SDL_GetGamepadType(sdl_controller.get())) {
            case SDL_GAMEPAD_TYPE_XBOX360:
                return "Xbox 360 Controller";
            case SDL_GAMEPAD_TYPE_XBOXONE:
                return "Xbox One Controller";
            case SDL_GAMEPAD_TYPE_PS3:
                return "DualShock 3 Controller";
            case SDL_GAMEPAD_TYPE_PS4:
                return "DualShock 4 Controller";
            case SDL_GAMEPAD_TYPE_PS5:
                return "DualSense Controller";
            default:
                break;
            }
            if (SDL_GetGamepadVendor(sdl_controller.get()) == 0x057E &&
                SDL_GetGamepadProduct(sdl_controller.get()) == 0x2069 &&
                !SDL_IsJoystickVirtual(SDL_GetGamepadID(sdl_controller.get()))) {
                return "Nintendo Switch 2 Pro Controller";
            }
            const auto name = SDL_GetGamepadName(sdl_controller.get());
            if (name) {
                return name;
            }
        }

        if (sdl_joystick) {
            const auto name = SDL_GetJoystickName(sdl_joystick.get());
            if (name) {
                return name;
            }
        }

        return "Unknown";
    }

private:
    bool UseDualSenseHaptics() {
#ifdef HAVE_RENHDRUM
        if (Settings::values.enable_renhdrum.GetValue() && RenHDrum().Available()) {
            return false;
        }
#endif
        if (!Settings::values.enable_dualsense_haptics.GetValue()) {
            std::scoped_lock lock{haptics_mutex};
            haptics.Close();
            last_haptics_open_attempt.reset();
            return false;
        }
        {
            std::scoped_lock lock{haptics_mutex};
            if (haptics.IsOpen()) {
                return true;
            }
            // The audio device can show up after the gamepad, so retry occasionally instead of
            // enumerating audio devices on every rumble call
            constexpr u64 retry_interval_ms = 5000;
            const u64 now = SDL_GetTicks();
            if (last_haptics_open_attempt && now - *last_haptics_open_attempt < retry_interval_ms) {
                return false;
            }
            last_haptics_open_attempt = now;
        }

        // USB haptics use the controller's 4-channel audio device (limited to one wired
        // DualSense because SDL does not associate audio endpoints with gamepads). Bluetooth
        // DualSense controllers use HID output report 0x32 on their own HID path.
        // SDL gamepad/joystick queries stay outside haptics_mutex: SDL can hold its joystick
        // lock while it sends the removal event that closes the haptics in SetSDLJoystick.
        SDL_Gamepad* const gamepad = sdl_controller.get();
        SDL_Joystick* const joystick = sdl_joystick.get();
        if (gamepad == nullptr || SDL_GetGamepadType(gamepad) != SDL_GAMEPAD_TYPE_PS5) {
            return false;
        }

        const SDL_JoystickConnectionState connection = SDL_GetGamepadConnectionState(gamepad);
        if (connection == SDL_JOYSTICK_CONNECTION_WIRED) {
            if (CountWiredDualSenses() != 1) {
                return false;
            }
            std::scoped_lock lock{haptics_mutex};
            if (!haptics.Open()) {
                return false;
            }
        } else if (connection == SDL_JOYSTICK_CONNECTION_WIRELESS) {
            const char* const path = joystick != nullptr ? SDL_GetJoystickPath(joystick) : nullptr;
            if (path == nullptr || *path == '\0') {
                return false;
            }
            const std::string hid_path{path};
            std::scoped_lock lock{haptics_mutex};
            if (!haptics.OpenBluetooth(hid_path)) {
                return false;
            }
        } else {
            return false;
        }

        // Stop any rumble emulation so it doesn't play on top of the haptics stream
        SDL_RumbleGamepad(gamepad, 0, 0, 0);
        return true;
    }

    Common::UUID guid;
    int port;
    std::unique_ptr<SDL_Joystick, decltype(&SDL_CloseJoystick)> sdl_joystick;
    std::unique_ptr<SDL_Gamepad, decltype(&SDL_CloseGamepad)> sdl_controller;
    std::atomic<u64> reversed_axes;
    mutable std::mutex mutex;

    u64 last_motion_update{};
    static constexpr std::size_t InitialMotionRestartThreshold = 200;
    static constexpr std::size_t MaxMotionRestartThreshold = 200 * 64;
    std::size_t motion_error_count{};
    std::size_t motion_restart_threshold{InitialMotionRestartThreshold};
    static constexpr std::chrono::milliseconds InitialMotionStallRetry{1000};
    static constexpr std::chrono::milliseconds MaxMotionStallRetry{8000};
    std::chrono::steady_clock::time_point last_motion_report{};
    std::chrono::milliseconds motion_stall_retry{InitialMotionStallRetry};
    bool motion_capabilities_logged{false};
    bool logged_accel{false};
    bool logged_gyro{false};
    bool has_gyro{false};
    bool has_accel{false};
    bool has_vibration{false};
    bool is_vibration_tested{false};
    BasicMotion motion;

    std::mutex haptics_mutex;
    DualSenseHaptics haptics;
    std::optional<u64> last_haptics_open_attempt;

    struct SilenceCheck {
        std::string name;
        std::string path;
        std::chrono::steady_clock::time_point connected_at;
        bool checked{};
        std::string warning;
    };
    // No SDL calls under silence_mutex: the event watcher holds SDL's joystick lock
    mutable std::mutex silence_mutex;
    std::optional<SilenceCheck> silence; // (under silence_mutex) the current connection
    std::atomic<bool> input_seen{};

    std::mutex rumble_mutex;
    std::array<Common::Input::VibrationStatus, 2> side_vibrations{};
    bool triggers_rumbling{};      // (under rumble_mutex)
    bool trigger_rumble_logged{};  // (under rumble_mutex)
};

std::shared_ptr<SDLJoystick> SDLDriver::GetSDLJoystickByGUID(const Common::UUID& guid, int port) {
    std::scoped_lock lock{joystick_map_mutex};
    const auto it = joystick_map.find(guid);

    if (it != joystick_map.end()) {
        while (it->second.size() <= static_cast<std::size_t>(port)) {
            auto joystick = std::make_shared<SDLJoystick>(guid, static_cast<int>(it->second.size()),
                                                          nullptr, nullptr);
            it->second.emplace_back(std::move(joystick));
        }

        return it->second[static_cast<std::size_t>(port)];
    }

    auto joystick = std::make_shared<SDLJoystick>(guid, 0, nullptr, nullptr);

    return joystick_map[guid].emplace_back(std::move(joystick));
}

std::shared_ptr<SDLJoystick> SDLDriver::GetSDLJoystickByGUID(const std::string& guid, int port) {
    return GetSDLJoystickByGUID(Common::UUID{guid}, port);
}

std::shared_ptr<SDLJoystick> SDLDriver::GetSDLJoystickBySDLID(SDL_JoystickID sdl_id) {
    auto sdl_joystick = SDL_GetJoystickFromID(sdl_id);
    if (sdl_joystick == nullptr) {
        return nullptr;
    }
    const auto guid = GetGUID(sdl_joystick);

    std::scoped_lock lock{joystick_map_mutex};
    const auto map_it = joystick_map.find(guid);

    if (map_it == joystick_map.end()) {
        return nullptr;
    }

    const auto vec_it = std::find_if(map_it->second.begin(), map_it->second.end(),
                                     [&sdl_joystick](const auto& joystick) {
                                         return joystick->GetSDLJoystick() == sdl_joystick;
                                     });

    if (vec_it == map_it->second.end()) {
        return nullptr;
    }

    return *vec_it;
}

Common::ParamPackage SDLDriver::GetGamepadDevice(SDL_JoystickID id) {
    if (const auto joystick = GetSDLJoystickBySDLID(id)) {
        return Common::ParamPackage{{"engine", GetEngineName()},
                                    {"guid", joystick->GetGUID().RawString()},
                                    {"port", std::to_string(joystick->GetPort())}};
    }
    return {};
}

std::vector<Settings::NativeButton::Values> SDLDriver::GetPressedGamepadButtons() {
    std::vector<Settings::NativeButton::Values> buttons;
    int count{};
    auto* ids = SDL_GetGamepads(&count);
    for (int i = 0; i < count && buttons.empty(); ++i) {
        const auto joystick = GetSDLJoystickBySDLID(ids[i]);
        auto* pad = joystick ? joystick->GetSDLGameController() : nullptr;
        if (!pad) {
            continue;
        }
        for (const auto& [native, button] : GetDefaultButtonBinding(joystick)) {
            if (SDL_GetGamepadButton(pad, button)) {
                buttons.push_back(native);
            }
        }
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16384) {
            buttons.push_back(Settings::NativeButton::ZL);
        }
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16384) {
            buttons.push_back(Settings::NativeButton::ZR);
        }
    }
    SDL_free(ids);
    return buttons;
}

std::shared_ptr<SDLJoystick> SDLDriver::GetSDLJoystickByGamepadID(SDL_JoystickID sdl_id) {
    auto* const sdl_gamepad = SDL_GetGamepadFromID(sdl_id);
    if (sdl_gamepad == nullptr) {
        return nullptr;
    }

    auto* const sdl_joystick = SDL_GetGamepadJoystick(sdl_gamepad);
    if (sdl_joystick == nullptr) {
        return nullptr;
    }

    const auto guid = GetGUID(sdl_joystick);

    std::scoped_lock lock{joystick_map_mutex};
    const auto map_it = joystick_map.find(guid);
    if (map_it == joystick_map.end()) {
        return nullptr;
    }

    const auto vec_it = std::find_if(map_it->second.begin(), map_it->second.end(),
                                     [sdl_joystick, sdl_gamepad](const auto& joystick) {
                                         return joystick->GetSDLJoystick() == sdl_joystick ||
                                                joystick->GetSDLGameController() == sdl_gamepad;
                                     });

    if (vec_it == map_it->second.end()) {
        return nullptr;
    }

    return *vec_it;
}

void SDLDriver::InitJoystick(SDL_JoystickID joystick_id) {
    SDL_Joystick* sdl_joystick = SDL_OpenJoystick(joystick_id);
    SDL_Gamepad* sdl_gamecontroller = nullptr;
    int battery_percent = -1;
    SDL_PowerState battery_state = SDL_POWERSTATE_UNKNOWN;

    if (SDL_IsGamepad(joystick_id)) {
        sdl_gamecontroller = SDL_OpenGamepad(joystick_id);
    }

    if (!sdl_joystick) {
        LOG_ERROR(Input, "Failed to open joystick {}", joystick_id);
        return;
    }

    battery_state = SDL_GetJoystickPowerInfo(sdl_joystick, &battery_percent);

    const auto guid = GetGUID(sdl_joystick);

    if (Settings::values.enable_joycon_driver) {
        if (guid.uuid[5] == 0x05 && guid.uuid[4] == 0x7e &&
            (guid.uuid[8] == 0x06 || guid.uuid[8] == 0x07)) {
            LOG_WARNING(Input, "Preferring joycon driver for device index {}", joystick_id);
            {
                std::scoped_lock lock{joystick_map_mutex};
                ignored_joysticks.insert(joystick_id);
            }
            SDL_CloseJoystick(sdl_joystick);
            return;
        }
    }

    if (Settings::values.enable_procon_driver) {
        if (guid.uuid[5] == 0x05 && guid.uuid[4] == 0x7e && guid.uuid[8] == 0x09) {
            LOG_WARNING(Input, "Preferring joycon driver for device index {}", joystick_id);
            {
                std::scoped_lock lock{joystick_map_mutex};
                ignored_joysticks.insert(joystick_id);
            }
            SDL_CloseJoystick(sdl_joystick);
            return;
        }
    }

    const char* const path = SDL_GetJoystickPath(sdl_joystick);
    std::string joystick_path = path != nullptr ? path : "";

    std::scoped_lock lock{joystick_map_mutex};
    auto& joystick_guid_list = joystick_map[guid];
    const auto joystick_it =
        std::find_if(joystick_guid_list.begin(), joystick_guid_list.end(),
                     [](const auto& joystick) { return !joystick->GetSDLJoystick(); });

    std::shared_ptr<SDLJoystick> joystick;
    if (joystick_it != joystick_guid_list.end()) {
        joystick = *joystick_it;
        joystick->SetSDLJoystick(sdl_joystick, sdl_gamecontroller);
    } else {
        const int port = static_cast<int>(joystick_guid_list.size());
        joystick = std::make_shared<SDLJoystick>(guid, port, sdl_joystick, sdl_gamecontroller);
        PreSetController(joystick->GetPadIdentifier());
        joystick_guid_list.emplace_back(joystick);
    }
    joystick->EnableMotion();
    SetBattery(joystick->GetPadIdentifier(),
               joystick->GetBatteryLevel(battery_state, battery_percent));
    LOG_INFO(Input, "{} connected on port {} (instance {}, {})", joystick->GetControllerName(),
             joystick->GetPort(), joystick_id, joystick_path);
    LogJoystickDetails(sdl_joystick, sdl_gamecontroller, joystick->GetReversedAxes());
    joystick->StartSilenceCheck(std::move(joystick_path));
#ifdef HAVE_RENHDRUM
    rumble_devices_changed = true;
#endif
}

void SDLDriver::CloseJoystick(SDL_Joystick* sdl_joystick) {
    if (sdl_joystick == nullptr) {
        return;
    }
    const auto guid = GetGUID(sdl_joystick);

    std::scoped_lock lock{joystick_map_mutex};
    // This call to guid is safe since the joystick is guaranteed to be in the map
    const auto& joystick_guid_list = joystick_map[guid];
    const auto joystick_it = std::find_if(joystick_guid_list.begin(), joystick_guid_list.end(),
                                          [&sdl_joystick](const auto& joystick) {
                                              return joystick->GetSDLJoystick() == sdl_joystick;
                                          });

    if (joystick_it != joystick_guid_list.end()) {
        LOG_INFO(Input, "{} on port {} disconnected (instance {})",
                 (*joystick_it)->GetControllerName(), (*joystick_it)->GetPort(),
                 SDL_GetJoystickID(sdl_joystick));
        (*joystick_it)->SetSDLJoystick(nullptr, nullptr);
#ifdef HAVE_RENHDRUM
        rumble_devices_changed = true;
#endif
    }
}

void SDLDriver::PumpEvents() {
    if (!initialized) {
        return;
    }
#ifdef HAVE_SWITCH2_BLE
    switch2_ble->Pump();
#endif
    SDL_PumpEvents();
#ifdef HAVE_RENHDRUM
    const bool enabled = Settings::values.enable_renhdrum.GetValue() &&
                         Settings::values.vibration_enabled.GetValue() && RenHDrum().Available();
    if (enabled && rumble_devices_changed.exchange(false)) {
        rumble_devices.clear();
        {
            std::scoped_lock lock{joystick_map_mutex};
            for (const auto& [guid, joysticks] : joystick_map) {
                rumble_devices.insert(rumble_devices.end(), joysticks.begin(), joysticks.end());
            }
        }
        single_dualsense = CountWiredDualSenses() == 1;
        steam_input = false;
        int count = 0;
        auto* ids = SDL_GetGamepads(&count);
        for (int i = 0; ids && i < count; ++i) {
            if (auto* pad = SDL_GetGamepadFromID(ids[i]); pad && SDL_GetGamepadSteamHandle(pad)) {
                steam_input = true;
            }
        }
        SDL_free(ids);
    }
    for (const auto& joystick : rumble_devices) {
        joystick->PumpRumble(enabled, single_dualsense, steam_input);
    }
    if (!enabled && !rumble_devices.empty()) {
        rumble_devices.clear();
        rumble_devices_changed = true;
    }
#endif
    const auto now = std::chrono::steady_clock::now();
    // A pad that appears after start-up can be missed when the event watch is not pumped for a
    // while, such as a Sunshine virtual gamepad created seconds after the app launches while the
    // core is still loading. Reconcile with SDL's current joystick list so it is opened anyway.
    if (now - last_joystick_reconcile >= std::chrono::seconds{1}) {
        last_joystick_reconcile = now;
        int joystick_count = 0;
        if (SDL_JoystickID* joysticks = SDL_GetJoysticks(&joystick_count)) {
            for (int i = 0; i < joystick_count; ++i) {
                bool ignored = false;
                {
                    std::scoped_lock lock{joystick_map_mutex};
                    ignored = ignored_joysticks.contains(joysticks[i]);
                }
                if (ignored) {
                    continue;
                }
                if (GetSDLJoystickBySDLID(joysticks[i]) == nullptr) {
                    InitJoystick(joysticks[i]);
                }
            }
            SDL_free(joysticks);
        }
    }
    if (now - last_motion_stall_check < std::chrono::milliseconds{250}) {
        return;
    }
    last_motion_stall_check = now;
    std::scoped_lock lock{joystick_map_mutex};
    for (const auto& [guid, joysticks] : joystick_map) {
        for (const auto& joystick : joysticks) {
            if (joystick->IsMotionStalled(now)) {
                LOG_INFO(Input, "Motion sensor of {} port {} stopped reporting, restarting it",
                         joystick->GetControllerName(), joystick->GetPort());
                joystick->EnableMotion();
            }
            if (const auto warning = joystick->CheckSilentConnection(now); !warning.empty()) {
                LOG_WARNING(Input, "{}", warning);
            }
        }
    }
}

bool SDLDriver::IsDispatchingGamepadInput() {
    return dispatching_gamepad_input;
}

void SDLDriver::HandleGameControllerEvent(const SDL_Event& event) {
    switch (event.type) {
    case SDL_EVENT_JOYSTICK_BUTTON_UP:
    case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
    case SDL_EVENT_JOYSTICK_HAT_MOTION:
    case SDL_EVENT_JOYSTICK_AXIS_MOTION: {
        const auto id = event.type == SDL_EVENT_JOYSTICK_AXIS_MOTION ? event.jaxis.which
                      : event.type == SDL_EVENT_JOYSTICK_HAT_MOTION  ? event.jhat.which
                                                                     : event.jbutton.which;
        const auto joystick = GetSDLJoystickBySDLID(id);
        if (!joystick) {
            break;
        }
        const bool previous = dispatching_gamepad_input;
        dispatching_gamepad_input = joystick->GetSDLGameController() != nullptr;
        SCOPE_EXIT { dispatching_gamepad_input = previous; };
        joystick->MarkInput();
        const PadIdentifier identifier = joystick->GetPadIdentifier();
        if (event.type == SDL_EVENT_JOYSTICK_AXIS_MOTION) {
            SetAxis(identifier, event.jaxis.axis,
                    joystick->GetAxisValue(event.jaxis.axis, event.jaxis.value));
        } else if (event.type == SDL_EVENT_JOYSTICK_HAT_MOTION) {
            SetHatButton(identifier, event.jhat.hat, event.jhat.value);
        } else {
            SetButton(identifier, event.jbutton.button, event.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN);
        }
        break;
    }
    case SDL_EVENT_GAMEPAD_SENSOR_UPDATE: {
        auto joystick = GetSDLJoystickByGamepadID(event.gsensor.which);
        if (!joystick) {
            joystick = GetSDLJoystickBySDLID(event.gsensor.which);
        }
        if (joystick) {
            joystick->MarkInput();
            if (joystick->UpdateMotion(event.gsensor)) {
                const PadIdentifier identifier = joystick->GetPadIdentifier();
                SetMotion(identifier, 0, joystick->GetMotion());
            }
        }
        break;
    }
    case SDL_EVENT_JOYSTICK_BATTERY_UPDATED: {
        if (auto joystick = GetSDLJoystickBySDLID(event.jbattery.which)) {
            const PadIdentifier identifier = joystick->GetPadIdentifier();
            SetBattery(identifier,
                       joystick->GetBatteryLevel(event.jbattery.state, event.jbattery.percent));
        }
        break;
    }
    case SDL_EVENT_JOYSTICK_REMOVED:
        {
            std::scoped_lock lock{joystick_map_mutex};
            ignored_joysticks.erase(event.jdevice.which);
        }
        CloseJoystick(SDL_GetJoystickFromID(event.jdevice.which));
        break;
    case SDL_EVENT_JOYSTICK_ADDED:
        InitJoystick(event.jdevice.which);
        break;
#ifdef HAVE_RENHDRUM
    case SDL_EVENT_GAMEPAD_STEAM_HANDLE_UPDATED:
        rumble_devices_changed = true;
        break;
#endif
    case SDL_EVENT_AUDIO_DEVICE_REMOVED: {
        if (event.adevice.recording) {
            break;
        }
        std::scoped_lock lock{joystick_map_mutex};
        for (const auto& [guid, joysticks] : joystick_map) {
            for (const auto& joystick : joysticks) {
                joystick->CloseHapticsOnDevice(event.adevice.which);
            }
        }
        break;
    }
    }
}

std::string SDLDriver::GetSilenceWarning(const Common::ParamPackage& params) {
    std::scoped_lock lock{joystick_map_mutex};
    const auto it = joystick_map.find(Common::UUID{params.Get("guid", "")});
    const auto port = static_cast<std::size_t>(params.Get("port", 0));
    if (it == joystick_map.end() || port >= it->second.size()) {
        return {};
    }
    return it->second[port]->GetSilenceWarning();
}

void SDLDriver::CloseJoysticks() {
#ifdef HAVE_RENHDRUM
    rumble_devices.clear();
#endif
    decltype(joystick_map) closing;
    std::scoped_lock lock{joystick_map_mutex};
    closing.swap(joystick_map);
}

namespace {

// JoyCon2Link Direct: leave the Joy-Con 2 hands to JoyCon2Link.
//
// With Controls -> Advanced -> JoyCon2Link Direct on, JoyCon2Link owns the Joy-Con 2 hands and sends
// their buttons, sticks and motion to Lichii itself. SDL's Switch 2 HIDAPI driver would also open the
// hands' USB vendor interface (MI_01) through libusb, which stops JoyCon2Link from setting the player
// LEDs and starting USB motion while the hands sit in the charging grip, and would add a second copy of
// their input. So, only while that setting is on, SDL is told in code, before SDL_Init, to ignore the
// two Joy-Con 2 devices (SDL's Switch 2 HIDAPI driver stays on: it also serves the USB Switch 2 Pro
// Controller and the Switch 2 GameCube controller, which JoyCon2Link does not replace). Override
// priority makes this hold however Lichii is launched (a Steam non-Steam game, a shortcut, a script),
// whatever the environment says. With Direct off none of this runs and SDL behaves as stock. SDL
// starts once per Lichii start, so a change of the setting applies the next time Lichii starts.
constexpr const char* kJoyCon2LinkHidapiIgnoreHint = "SDL_HIDAPI_IGNORE_DEVICES";
constexpr const char* kJoyCon2LinkGamepadIgnoreHint = "SDL_GAMECONTROLLER_IGNORE_DEVICES";
// Joy-Con 2 (R) 057E:2066 and Joy-Con 2 (L) 057E:2067. USB and Bluetooth LE use the same IDs.
constexpr const char* kJoyCon2LinkDeviceIds = "0x057E/0x2066,0x057E/0x2067";
bool joycon2link_hints_applied = false;

// The ignore list SDL should see for 'hint': the Joy-Con 2 IDs plus whatever the user or the
// environment already has there, so existing entries are kept. SDL_GAMECONTROLLER_IGNORE_DEVICES also
// takes "@path" and then reads the IDs from that file, but a value of "@path,0x057E/..." would be taken
// as one file name and drop every entry, so the file is expanded here ('expand_file'). If it can't be
// read, SDL would have ignored nothing from it either. SDL_HIDAPI_IGNORE_DEVICES is a plain text match
// with no file form, so it is merged as is. Our IDs go first so an odd trailing entry in a file can't
// pair up with them.
std::string JoyCon2LinkIgnoreList(const char* hint, bool expand_file) {
    std::string merged{kJoyCon2LinkDeviceIds};
    const char* const current = SDL_GetHint(hint);
    if (current == nullptr || *current == '\0') {
        return merged;
    }
    if (expand_file && *current == '@') {
        std::size_t size = 0;
        void* const data = SDL_LoadFile(current + 1, &size);
        if (data != nullptr) {
            merged += ",";
            merged.append(static_cast<const char*>(data), size);
            SDL_free(data);
        }
        return merged;
    }
    merged += ",";
    merged += current;
    return merged;
}

void ApplyJoyCon2LinkDirectHints(bool direct) {
    if (!direct) {
        if (joycon2link_hints_applied) {
            // Direct was switched off since SDL last started in this process: restore stock values.
            SDL_ResetHint(kJoyCon2LinkHidapiIgnoreHint);
            SDL_ResetHint(kJoyCon2LinkGamepadIgnoreHint);
            joycon2link_hints_applied = false;
        }
        return;
    }
    if (joycon2link_hints_applied) {
        return;
    }
    const std::string hidapi_ignore = JoyCon2LinkIgnoreList(kJoyCon2LinkHidapiIgnoreHint, false);
    const std::string gamepad_ignore = JoyCon2LinkIgnoreList(kJoyCon2LinkGamepadIgnoreHint, true);
    SDL_SetHintWithPriority(kJoyCon2LinkHidapiIgnoreHint, hidapi_ignore.c_str(), SDL_HINT_OVERRIDE);
    SDL_SetHintWithPriority(kJoyCon2LinkGamepadIgnoreHint, gamepad_ignore.c_str(), SDL_HINT_OVERRIDE);
    joycon2link_hints_applied = true;
    LOG_INFO(Input,
             "JoyCon2Link Direct is on: SDL leaves the Joy-Con 2 hands (057E:2066, 057E:2067) to "
             "JoyCon2Link");
}

} // namespace

SDLDriver::SDLDriver(std::string input_engine_) : InputEngine(std::move(input_engine_)) {
    // Set our application name. Passed to DBus by SDL and visible to the user through their
    // desktop environment, and read by the audio backends to name the audio stream.
    SDL_SetHint(SDL_HINT_APP_NAME, "Lichii");

    // Disable raw input. When enabled this setting causes SDL to die when a web applet opens
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, Settings::values.enable_raw_input ? "1" : "0");

#ifdef _WIN32
    if (Settings::values.disable_wgi_xinput) {
        SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_RAWINPUT_CORRELATE_XINPUT, "0", SDL_HINT_OVERRIDE);
        SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_WGI, "0", SDL_HINT_OVERRIDE);
    }
    // SDL is built with libusb on Windows for Switch 2 controllers. Leave the GameCube adapter to
    // the GC adapter driver, which claims it through libusb itself.
    SDL_SetHint(SDL_HINT_HIDAPI_LIBUSB_GAMECUBE, "0");
#endif

    // SDL3 defaults Steam Controller Bluetooth HIDAPI support to off, which can disable gyro.
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_STEAM, "1");
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_SENSOR_FUSION, "1");
    SDL_SetHint(SDL_HINT_AUTO_UPDATE_SENSORS, "1");

    // Enable HIDAPI rumble. This prevents SDL from disabling motion on PS4 and PS5 controllers
    SDL_SetHint(SDL_HINT_JOYSTICK_ENHANCED_REPORTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");

    // Disable hidapi drivers for joycon controllers when the custom joycon driver is enabled
    if (Settings::values.enable_joycon_driver) {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_JOY_CONS, "0");
    } else {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_JOY_CONS, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_JOYCON_HOME_LED, "0");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_COMBINE_JOY_CONS, "0");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_VERTICAL_JOY_CONS, "1");
    }

    // Disable hidapi drivers for pro controllers when the custom joycon driver is enabled
    if (Settings::values.enable_procon_driver) {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH, "0");
    } else {
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH_HOME_LED, "0");
    }

    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH_PLAYER_LED, "1");
    // Disable hidapi driver for xbox. Already default on Windows, this causes conflict with native
    // driver on Linux.
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_XBOX, "0");

    // JoyCon2Link Direct: keep SDL off the Joy-Con 2 hands. Must run before SDL_Init below.
    // The JoyCon2Link engine is set up before this one. If its reader could not listen, Direct
    // cannot take the hands, so SDL keeps them as it would with Direct off.
    const bool direct = Settings::values.enable_joycon2link_direct.GetValue();
    if (direct && !JoyCon2LinkDirectListening()) {
        LOG_WARNING(Input, "JoyCon2Link Direct is not listening: SDL keeps the Joy-Con 2 hands");
    }
    ApplyJoyCon2LinkDirectHints(direct && JoyCon2LinkDirectListening());

    // If the frontend is going to manage the event loop, then we don't start one here
    start_thread = SDL_WasInit(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD) == 0;
    if (start_thread) {
#ifdef _WIN32
        if (HasXInput360UsbDevice() &&
            SDL_SetHintWithPriority(SDL_HINT_HIDAPI_LIBUSB, "0", SDL_HINT_OVERRIDE)) {
            LOG_INFO(Input, "SDL libusb disabled for this launch: USB device 045E:028E is present");
        }
#endif
        LOG_INFO(Input, "Starting SDL joystick/gamepad initialization");
        if (!SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD)) {
            LOG_CRITICAL(Input, "SDL_Init failed with: {}", SDL_GetError());
            return;
        }
        LOG_INFO(Input, "Finished SDL joystick/gamepad initialization");
    }

    SDL_AddEventWatch(&SDLEventWatcher, this);

    initialized = true;
    // Because the events for joystick connection happens before we have our event watcher added, we
    // can just open all the joysticks right here
    int joystick_count = 0;
    SDL_JoystickID* joysticks = SDL_GetJoysticks(&joystick_count);
    if (joysticks != nullptr) {
        for (int i = 0; i < joystick_count; ++i) {
            InitJoystick(joysticks[i]);
        }
        SDL_free(joysticks);
    }
#ifdef HAVE_SWITCH2_BLE
    switch2_ble = std::make_unique<Switch2Ble>();
#endif
}

SDLDriver::~SDLDriver() {
    SDL_RemoveEventWatch(&SDLEventWatcher, this);
#ifdef HAVE_RENHDRUM
    for (const auto& joystick : rumble_devices) {
        joystick->PumpRumble(false, false, false);
    }
#endif
#ifdef HAVE_SWITCH2_BLE
    switch2_ble.reset();
#endif
    CloseJoysticks();

    initialized = false;
    if (start_thread) {
        SDL_QuitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD);
    }
}

std::vector<Common::ParamPackage> SDLDriver::GetInputDevices() const {
    std::vector<Common::ParamPackage> devices;
    ::Common::unordered_map<int, std::shared_ptr<SDLJoystick>> joycon_pairs;
    for (const auto& [key, value] : joystick_map) {
        for (const auto& joystick : value) {
            if (!joystick->GetSDLJoystick()) {
                continue;
            }
            const std::string name =
                fmt::format("{} {}", joystick->GetControllerName(), joystick->GetPort());
            devices.emplace_back(Common::ParamPackage{
                {"engine", GetEngineName()},
                {"display", std::move(name)},
                {"guid", joystick->GetGUID().RawString()},
                {"port", std::to_string(joystick->GetPort())},
            });
            if (joystick->IsJoyconLeft()) {
                joycon_pairs.insert_or_assign(joystick->GetPort(), joystick);
            }
        }
    }

    // Add dual controllers
    for (const auto& [key, value] : joystick_map) {
        for (const auto& joystick : value) {
            if (joystick->IsJoyconRight()) {
                if (!joycon_pairs.contains(joystick->GetPort())) {
                    continue;
                }
                const auto joystick2 = joycon_pairs.at(joystick->GetPort());

                const std::string name =
                    fmt::format("{} {}", "Nintendo Dual Joy-Con", joystick->GetPort());
                devices.emplace_back(Common::ParamPackage{
                    {"engine", GetEngineName()},
                    {"display", std::move(name)},
                    {"guid", joystick->GetGUID().RawString()},
                    {"guid2", joystick2->GetGUID().RawString()},
                    {"port", std::to_string(joystick->GetPort())},
                });
            }
        }
    }
    return devices;
}

Common::Input::DriverResult SDLDriver::SetVibration(
    const PadIdentifier& identifier, const Common::Input::VibrationStatus& vibration) {
    const auto joystick =
        GetSDLJoystickByGUID(identifier.guid.RawString(), static_cast<int>(identifier.port));
    if (joystick->HapticsPlay(vibration)) {
        return Common::Input::DriverResult::Success;
    }

    joystick->PlayStandard(vibration);

    return Common::Input::DriverResult::Success;
}

bool SDLDriver::IsVibrationEnabled(const PadIdentifier& identifier) {
    const auto joystick =
        GetSDLJoystickByGUID(identifier.guid.RawString(), static_cast<int>(identifier.port));
    if (!joystick) {
        return false;
    }
    // SDL knows whether the pad has rumble motors. The test below can't tell: with no motor, its
    // zero-strength stop may succeed without reaching the driver.
    // An unplugged pad keeps its wrapper, without a handle: it can't vibrate now.
    SDL_Joystick* const sdl_joystick = joystick->GetSDLJoystick();
    if (sdl_joystick == nullptr) {
        return false;
    }
#ifdef HAVE_RENHDRUM
    if (joystick->renhdrum.IsActive()) {
        return true;
    }
#endif
    if (!SDL_GetBooleanProperty(SDL_GetJoystickProperties(sdl_joystick),
                                SDL_PROP_JOYSTICK_CAP_RUMBLE_BOOLEAN, false)) {
        joystick->EnableVibration(false);
        return false;
    }

    static constexpr Common::Input::VibrationStatus test_vibration{
        .low_amplitude = 1.0f / 0xFFFF,
        .low_frequency = 160.0f,
        .high_amplitude = 1.0f / 0xFFFF,
        .high_frequency = 320.0f,
        .type = Common::Input::VibrationAmplificationType::Exponential,
    };

    static constexpr Common::Input::VibrationStatus zero_vibration{
        .low_amplitude = 0,
        .low_frequency = 160.0f,
        .high_amplitude = 0,
        .high_frequency = 320.0f,
        .type = Common::Input::VibrationAmplificationType::Exponential,
    };

    if (joystick->IsVibrationTested()) {
        return joystick->HasVibration();
    }

    // First vibration might fail
    joystick->RumblePlay(test_vibration, 1.0f);

    // Wait for about 15ms to ensure the controller is ready for the stop command
    std::this_thread::sleep_for(std::chrono::milliseconds(15));

    if (!joystick->RumblePlay(zero_vibration, 1.0f)) {
        joystick->EnableVibration(false);
        return false;
    }

    joystick->EnableVibration(true);
    return true;
}

bool SDLDriver::IsVibrationStreamed(const PadIdentifier& identifier) {
    const auto joystick = GetSDLJoystickByGUID(identifier.guid, static_cast<int>(identifier.port));
    return joystick->IsHapticsOpen();
}

Common::ParamPackage SDLDriver::BuildAnalogParamPackageForButton(int port, const Common::UUID& guid,
                                                                 s32 axis, float value) const {
    Common::ParamPackage params{};
    params.Set("engine", GetEngineName());
    params.Set("port", port);
    params.Set("guid", guid.RawString());
    params.Set("axis", axis);
    params.Set("threshold", "0.5");
    params.Set("invert", value < 0 ? "-" : "+");
    return params;
}

Common::ParamPackage SDLDriver::BuildButtonParamPackageForButton(int port, const Common::UUID& guid,
                                                                 s32 button) const {
    Common::ParamPackage params{};
    params.Set("engine", GetEngineName());
    params.Set("port", port);
    params.Set("guid", guid.RawString());
    params.Set("button", button);
    return params;
}

Common::ParamPackage SDLDriver::BuildHatParamPackageForButton(int port, const Common::UUID& guid,
                                                              s32 hat, u8 value) const {
    Common::ParamPackage params{};
    params.Set("engine", GetEngineName());
    params.Set("port", port);
    params.Set("guid", guid.RawString());
    params.Set("hat", hat);
    params.Set("direction", GetHatButtonName(value));
    return params;
}

Common::ParamPackage SDLDriver::BuildMotionParam(int port, const Common::UUID& guid) const {
    Common::ParamPackage params{};
    params.Set("engine", GetEngineName());
    params.Set("motion", 0);
    params.Set("port", port);
    params.Set("guid", guid.RawString());
    return params;
}

Common::ParamPackage SDLDriver::BuildParamPackageForBinding(
    int port, const Common::UUID& guid, const SDL_GamepadBinding& binding) const {
    switch (binding.input_type) {
    case SDL_GAMEPAD_BINDTYPE_NONE:
        break;
    case SDL_GAMEPAD_BINDTYPE_AXIS:
        return BuildAnalogParamPackageForButton(port, guid, binding.input.axis.axis);
    case SDL_GAMEPAD_BINDTYPE_BUTTON:
        return BuildButtonParamPackageForButton(port, guid, binding.input.button);
    case SDL_GAMEPAD_BINDTYPE_HAT:
        return BuildHatParamPackageForButton(port, guid, binding.input.hat.hat,
                                             static_cast<u8>(binding.input.hat.hat_mask));
    }
    return {};
}

Common::ParamPackage SDLDriver::BuildParamPackageForAnalog(PadIdentifier identifier, int axis_x,
                                                           int axis_y, float offset_x,
                                                           float offset_y) const {
    Common::ParamPackage params;
    params.Set("engine", GetEngineName());
    params.Set("port", static_cast<int>(identifier.port));
    params.Set("guid", identifier.guid.RawString());
    params.Set("axis_x", axis_x);
    params.Set("axis_y", axis_y);
    params.Set("offset_x", offset_x);
    params.Set("offset_y", offset_y);
    params.Set("invert_x", "+");
    params.Set("invert_y", "+");
    return params;
}

ButtonMapping SDLDriver::GetButtonMappingForDevice(const Common::ParamPackage& params) {
    if (!params.Has("guid") || !params.Has("port")) {
        return {};
    }
    const auto joystick = GetSDLJoystickByGUID(params.Get("guid", ""), params.Get("port", 0));

    // This list is missing ZL/ZR since those are not considered buttons in SDL GameController.
    // We will add those afterwards
    ButtonBindings switch_to_sdl_button = GetDefaultButtonBinding(joystick);
    // Add the missing bindings for ZL/ZR
    static constexpr ZButtonBindings switch_to_sdl_axis{{
        {Settings::NativeButton::ZL, SDL_GAMEPAD_AXIS_LEFT_TRIGGER},
        {Settings::NativeButton::ZR, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER},
    }};
    if (auto* controller = joystick->GetSDLGameController(); controller) {
        // Parameters contain two joysticks return dual
        if (params.Has("guid2")) {
            const auto joystick2 = GetSDLJoystickByGUID(params.Get("guid2", ""), params.Get("port", 0));
            if (joystick2->GetSDLGameController())
                return GetDualControllerMapping(joystick, joystick2, switch_to_sdl_button, switch_to_sdl_axis);
        }
        return GetSingleControllerMapping(joystick, switch_to_sdl_button, switch_to_sdl_axis);
    }
    // Default mappings for when the controller doesn't have an associated gamepad
    // This fixes issues where SDL uses a backend which doesn't support gamepad remappings
    ButtonMapping mapping;
    for (const auto& pair : switch_to_sdl_button) {
        SDL_GamepadBinding binding{};
        binding.input_type = SDL_GAMEPAD_BINDTYPE_BUTTON;
        binding.input.button = pair.second;
        mapping.insert_or_assign(pair.first, BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }
    for (const auto& pair : switch_to_sdl_axis) {
        SDL_GamepadBinding binding{};
        binding.input_type = SDL_GAMEPAD_BINDTYPE_AXIS;
        binding.input.axis.axis = pair.second;
        mapping.insert_or_assign(pair.first, BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }
    return mapping;
}

ButtonBindings SDLDriver::GetDefaultButtonBinding(
    const std::shared_ptr<SDLJoystick>& joystick) const {
    // Default SL/SR mapping for other controllers
    auto sll_button = SDL_GAMEPAD_BUTTON_LEFT_SHOULDER;
    auto srl_button = SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;
    auto slr_button = SDL_GAMEPAD_BUTTON_LEFT_SHOULDER;
    auto srr_button = SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;

    if (joystick->IsJoyconLeft()) {
        sll_button = SDL_GAMEPAD_BUTTON_LEFT_PADDLE1;
        srl_button = SDL_GAMEPAD_BUTTON_LEFT_PADDLE2;
    }
    if (joystick->IsJoyconRight()) {
        slr_button = SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2;
        srr_button = SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1;
    }

    return {
        std::pair{Settings::NativeButton::A, SDL_GAMEPAD_BUTTON_EAST},
        {Settings::NativeButton::B, SDL_GAMEPAD_BUTTON_SOUTH},
        {Settings::NativeButton::X, SDL_GAMEPAD_BUTTON_NORTH},
        {Settings::NativeButton::Y, SDL_GAMEPAD_BUTTON_WEST},
        {Settings::NativeButton::LStick, SDL_GAMEPAD_BUTTON_LEFT_STICK},
        {Settings::NativeButton::RStick, SDL_GAMEPAD_BUTTON_RIGHT_STICK},
        {Settings::NativeButton::L, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER},
        {Settings::NativeButton::R, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
        {Settings::NativeButton::Plus, SDL_GAMEPAD_BUTTON_START},
        {Settings::NativeButton::Minus, SDL_GAMEPAD_BUTTON_BACK},
        {Settings::NativeButton::DLeft, SDL_GAMEPAD_BUTTON_DPAD_LEFT},
        {Settings::NativeButton::DUp, SDL_GAMEPAD_BUTTON_DPAD_UP},
        {Settings::NativeButton::DRight, SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
        {Settings::NativeButton::DDown, SDL_GAMEPAD_BUTTON_DPAD_DOWN},
        {Settings::NativeButton::SLLeft, sll_button},
        {Settings::NativeButton::SRLeft, srl_button},
        {Settings::NativeButton::SLRight, slr_button},
        {Settings::NativeButton::SRRight, srr_button},
        {Settings::NativeButton::Home, SDL_GAMEPAD_BUTTON_GUIDE},
        {Settings::NativeButton::Screenshot, SDL_GAMEPAD_BUTTON_MISC1},
    };
}

ButtonMapping SDLDriver::GetSingleControllerMapping(
    const std::shared_ptr<SDLJoystick>& joystick, const ButtonBindings& switch_to_sdl_button,
    const ZButtonBindings& switch_to_sdl_axis) const {
    ButtonMapping mapping;
    mapping.reserve(switch_to_sdl_button.size() + switch_to_sdl_axis.size());
    auto* controller = joystick->GetSDLGameController();
    const auto bindings = GetBindings(controller);

    for (const auto& [switch_button, sdl_button] : switch_to_sdl_button) {
        const auto binding = GetBindingForButton(bindings, sdl_button);
        mapping.insert_or_assign(
            switch_button,
            BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }
    for (const auto& [switch_button, sdl_axis] : switch_to_sdl_axis) {
        const auto binding = GetBindingForAxis(bindings, sdl_axis);
        mapping.insert_or_assign(
            switch_button,
            BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }

    return mapping;
}

ButtonMapping SDLDriver::GetDualControllerMapping(const std::shared_ptr<SDLJoystick>& joystick,
                                                  const std::shared_ptr<SDLJoystick>& joystick2,
                                                  const ButtonBindings& switch_to_sdl_button,
                                                  const ZButtonBindings& switch_to_sdl_axis) const {
    ButtonMapping mapping;
    mapping.reserve(switch_to_sdl_button.size() + switch_to_sdl_axis.size());
    auto* controller = joystick->GetSDLGameController();
    auto* controller2 = joystick2->GetSDLGameController();
    const auto bindings = GetBindings(controller);
    const auto bindings2 = GetBindings(controller2);

    for (const auto& [switch_button, sdl_button] : switch_to_sdl_button) {
        if (IsButtonOnLeftSide(switch_button)) {
            const auto binding = GetBindingForButton(bindings2, sdl_button);
            mapping.insert_or_assign(
                switch_button,
                BuildParamPackageForBinding(joystick2->GetPort(), joystick2->GetGUID(), binding));
            continue;
        }
        const auto binding = GetBindingForButton(bindings, sdl_button);
        mapping.insert_or_assign(
            switch_button,
            BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }
    for (const auto& [switch_button, sdl_axis] : switch_to_sdl_axis) {
        if (IsButtonOnLeftSide(switch_button)) {
            const auto binding = GetBindingForAxis(bindings2, sdl_axis);
            mapping.insert_or_assign(
                switch_button,
                BuildParamPackageForBinding(joystick2->GetPort(), joystick2->GetGUID(), binding));
            continue;
        }
        const auto binding = GetBindingForAxis(bindings, sdl_axis);
        mapping.insert_or_assign(
            switch_button,
            BuildParamPackageForBinding(joystick->GetPort(), joystick->GetGUID(), binding));
    }

    return mapping;
}

bool SDLDriver::IsButtonOnLeftSide(Settings::NativeButton::Values button) const {
    switch (button) {
    case Settings::NativeButton::DDown:
    case Settings::NativeButton::DLeft:
    case Settings::NativeButton::DRight:
    case Settings::NativeButton::DUp:
    case Settings::NativeButton::L:
    case Settings::NativeButton::LStick:
    case Settings::NativeButton::Minus:
    case Settings::NativeButton::Screenshot:
    case Settings::NativeButton::ZL:
        return true;
    default:
        return false;
    }
}

AnalogMapping SDLDriver::GetAnalogMappingForDevice(const Common::ParamPackage& params) {
    if (!params.Has("guid") || !params.Has("port")) {
        return {};
    }
    const auto joystick = GetSDLJoystickByGUID(params.Get("guid", ""), params.Get("port", 0));
    const auto joystick2 = GetSDLJoystickByGUID(params.Get("guid2", ""), params.Get("port", 0));
    auto* controller = joystick->GetSDLGameController();
    if (controller == nullptr) {
        return {};
    }

    AnalogMapping mapping = {};
    const auto bindings = GetBindings(controller);
    const auto binding_left_x = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_LEFTX);
    const auto binding_left_y = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_LEFTY);
    if (params.Has("guid2")) {
        const auto identifier = joystick2->GetPadIdentifier();
        PreSetController(identifier);
        PreSetAxis(identifier, binding_left_x.input.axis.axis);
        PreSetAxis(identifier, binding_left_y.input.axis.axis);
        const auto left_offset_x = -GetAxis(identifier, binding_left_x.input.axis.axis);
        const auto left_offset_y = GetAxis(identifier, binding_left_y.input.axis.axis);
        mapping.insert_or_assign(Settings::NativeAnalog::LStick,
                     BuildParamPackageForAnalog(identifier, binding_left_x.input.axis.axis,
                                    binding_left_y.input.axis.axis,
                                                            left_offset_x, left_offset_y));
    } else {
        const auto identifier = joystick->GetPadIdentifier();
        PreSetController(identifier);
        PreSetAxis(identifier, binding_left_x.input.axis.axis);
        PreSetAxis(identifier, binding_left_y.input.axis.axis);
        const auto left_offset_x = -GetAxis(identifier, binding_left_x.input.axis.axis);
        const auto left_offset_y = GetAxis(identifier, binding_left_y.input.axis.axis);
        mapping.insert_or_assign(Settings::NativeAnalog::LStick,
                     BuildParamPackageForAnalog(identifier, binding_left_x.input.axis.axis,
                                    binding_left_y.input.axis.axis,
                                                            left_offset_x, left_offset_y));
    }
    const auto binding_right_x = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_RIGHTX);
    const auto binding_right_y = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_RIGHTY);
    const auto identifier = joystick->GetPadIdentifier();
    PreSetController(identifier);
    PreSetAxis(identifier, binding_right_x.input.axis.axis);
    PreSetAxis(identifier, binding_right_y.input.axis.axis);
    const auto right_offset_x = -GetAxis(identifier, binding_right_x.input.axis.axis);
    const auto right_offset_y = GetAxis(identifier, binding_right_y.input.axis.axis);
    mapping.insert_or_assign(Settings::NativeAnalog::RStick,
                             BuildParamPackageForAnalog(identifier, binding_right_x.input.axis.axis,
                                                        binding_right_y.input.axis.axis, right_offset_x,
                                                        right_offset_y));
    return mapping;
}

MotionMapping SDLDriver::GetMotionMappingForDevice(const Common::ParamPackage& params) {
    if (!params.Has("guid") || !params.Has("port")) {
        return {};
    }
    const auto joystick = GetSDLJoystickByGUID(params.Get("guid", ""), params.Get("port", 0));
    const auto joystick2 = GetSDLJoystickByGUID(params.Get("guid2", ""), params.Get("port", 0));
    auto* controller = joystick->GetSDLGameController();
    if (controller == nullptr) {
        return {};
    }

    MotionMapping mapping = {};
    joystick->EnableMotion();

    if (joystick->HasMotion()) {
        mapping.insert_or_assign(Settings::NativeMotion::MotionRight,
                                 BuildMotionParam(joystick->GetPort(), joystick->GetGUID()));
    }
    if (params.Has("guid2")) {
        joystick2->EnableMotion();
        if (joystick2->HasMotion()) {
            mapping.insert_or_assign(Settings::NativeMotion::MotionLeft,
                                     BuildMotionParam(joystick2->GetPort(), joystick2->GetGUID()));
        }
    } else {
        if (joystick->HasMotion()) {
            mapping.insert_or_assign(Settings::NativeMotion::MotionLeft,
                                     BuildMotionParam(joystick->GetPort(), joystick->GetGUID()));
        }
    }

    return mapping;
}

Common::Input::ButtonNames SDLDriver::GetUIName(const Common::ParamPackage& params) const {
    if (params.Has("button")) {
        // TODO(German77): Find how to substitute the values for real button names
        return Common::Input::ButtonNames::Value;
    }
    if (params.Has("hat")) {
        return Common::Input::ButtonNames::Value;
    }
    if (params.Has("axis")) {
        return Common::Input::ButtonNames::Value;
    }
    if (params.Has("axis_x") && params.Has("axis_y") && params.Has("axis_z")) {
        return Common::Input::ButtonNames::Value;
    }
    if (params.Has("motion")) {
        return Common::Input::ButtonNames::Engine;
    }

    return Common::Input::ButtonNames::Invalid;
}

std::string SDLDriver::GetHatButtonName(u8 direction_value) const {
    switch (direction_value) {
    case SDL_HAT_UP:
        return "up";
    case SDL_HAT_DOWN:
        return "down";
    case SDL_HAT_LEFT:
        return "left";
    case SDL_HAT_RIGHT:
        return "right";
    default:
        return {};
    }
}

u8 SDLDriver::GetHatButtonId(const std::string& direction_name) const {
    Uint8 direction;
    if (direction_name == "up") {
        direction = SDL_HAT_UP;
    } else if (direction_name == "down") {
        direction = SDL_HAT_DOWN;
    } else if (direction_name == "left") {
        direction = SDL_HAT_LEFT;
    } else if (direction_name == "right") {
        direction = SDL_HAT_RIGHT;
    } else {
        direction = 0;
    }
    return direction;
}

bool SDLDriver::IsStickInverted(const Common::ParamPackage& params) {
    if (!params.Has("guid") || !params.Has("port")) {
        return false;
    }
    const auto joystick = GetSDLJoystickByGUID(params.Get("guid", ""), params.Get("port", 0));
    if (joystick == nullptr) {
        return false;
    }
    auto* controller = joystick->GetSDLGameController();
    if (controller == nullptr) {
        return false;
    }

    const auto& axis_x = params.Get("axis_x", 0);
    const auto& axis_y = params.Get("axis_y", 0);
    const auto bindings = GetBindings(controller);
    const auto binding_left_x = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_LEFTX);
    const auto binding_right_x = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_RIGHTX);
    const auto binding_left_y = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_LEFTY);
    const auto binding_right_y = GetBindingForAxis(bindings, SDL_GAMEPAD_AXIS_RIGHTY);

    if (axis_x != binding_left_y.input.axis.axis && axis_x != binding_right_y.input.axis.axis) {
        return false;
    }
    if (axis_y != binding_left_x.input.axis.axis && axis_y != binding_right_x.input.axis.axis) {
        return false;
    }
    return true;
}

} // namespace InputCommon
