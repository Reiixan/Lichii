// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Three-Dola
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <variant>
#include "common/logging.h"
#include "common/settings.h"
#include "input_common/drivers/renhdrum_api.h"
#include "input_common/drivers/renhdrum_pad.h"
#include "input_common/drivers/renhdrum_pro2.h"
#include "input_common/helpers/renhdrum_dualsense.h"

namespace InputCommon {
namespace {
using Common::Input::VibrationSide;
using Common::Input::VibrationStatus;

template <typename Push>
bool PushSides(const VibrationStatus& v, Push push) {
    return (v.side == VibrationSide::Right || push(false) == RENHDRUM_OK) &&
           (v.side == VibrationSide::Left || push(true) == RENHDRUM_OK);
}

class Xbox {
public:
    bool Open(SDL_Gamepad* pad) {
        gamepad = pad;
        has_triggers = SDL_GetBooleanProperty(SDL_GetGamepadProperties(pad),
                                              SDL_PROP_GAMEPAD_CAP_TRIGGER_RUMBLE_BOOLEAN, false);
        return ConfigureMotors();
    }

    ~Xbox() {
        if (rumble) {
            SDL_RumbleGamepad(gamepad, 0, 0, 0);
            if (triggers) {
                SDL_RumbleGamepadTriggers(gamepad, 0, 0, 0);
            }
            RenHDrum().xbox_rumble_destroy(rumble);
        }
    }

    bool Play(const VibrationStatus& v, s64 now) {
        return ConfigureMotors() && PushSides(v, [&](bool right) {
                   return RenHDrum().xbox_rumble_push_half_sample(
                       rumble, now, right, v.low_amplitude, v.low_frequency, v.high_amplitude,
                       v.high_frequency);
               });
    }

    bool Tick() {
        std::array<u16, 4> motors{};
        const auto now_ms = SDL_GetTicks();
        if (refresh_at_ms && now_ms >= refresh_at_ms) {
            if (RenHDrum().xbox_rumble_resend(rumble) != RENHDRUM_OK) {
                return false;
            }
            refresh_at_ms = 0;
        }
        const int send = RenHDrum().xbox_rumble_tick(
            rumble, static_cast<s64>(SDL_GetTicksNS() / 1000), motors.data());
        if (send != 1) {
            return send == 0;
        }
        constexpr u32 body_ms = 2000;
        constexpr u32 trigger_ms = 200;
        if (!SDL_RumbleGamepad(gamepad, motors[0], motors[1], body_ms)) {
            return false;
        }
        refresh_at_ms = motors[0] || motors[1] ? now_ms + body_ms / 2 : 0;
        if (triggers) {
            const u32 strength = Settings::values.trigger_rumble_strength.GetValue();
            if (motors[2] || motors[3]) {
                refresh_at_ms = now_ms + trigger_ms / 2;
            }
            return SDL_RumbleGamepadTriggers(gamepad, static_cast<u16>(motors[2] * strength / 100),
                                             static_cast<u16>(motors[3] * strength / 100),
                                             trigger_ms);
        }
        return true;
    }

private:
    bool ConfigureMotors() {
        const bool enable =
            has_triggers && Settings::values.trigger_rumble_strength.GetValue() != 0;
        if (rumble && triggers == enable) {
            return true;
        }
        if (rumble) {
            if (triggers) {
                SDL_RumbleGamepadTriggers(gamepad, 0, 0, 0);
            }
            RenHDrum().xbox_rumble_destroy(rumble);
        }
        triggers = enable;
        refresh_at_ms = 0;
        rumble = RenHDrum().xbox_rumble_create_motors(SDL_GetGamepadConnectionState(gamepad) !=
                                                          SDL_JOYSTICK_CONNECTION_WIRED,
                                                      triggers ? 4 : 2);
        return rumble != nullptr;
    }

    SDL_Gamepad* gamepad{};
    RenHdcXboxRumble* rumble{};
    u64 refresh_at_ms{};
    bool has_triggers{};
    bool triggers{};
};

class SteamGrips {
public:
    bool Open(SDL_Gamepad* pad) {
        const char* path = SDL_GetGamepadPath(pad);
        if (!path || !*path || !(hid = SDL_hid_open_path(path))) {
            return false;
        }
        const auto* info = SDL_hid_get_device_info(hid);
        if (!info || info->vendor_id != SDL_GetGamepadVendor(pad) ||
            info->product_id != SDL_GetGamepadProduct(pad)) {
            return false;
        }
        const bool usb = SDL_GetGamepadProduct(pad) == 0x1302;
        format = usb ? RENHDRUM_VALVE_GRIP_FORMAT_MULAW_8K : RENHDRUM_VALVE_GRIP_FORMAT_MULAW_4K;
        period = usb ? RENHDRUM_VALVE_GRIP_PERIOD_NS_8K : RENHDRUM_VALVE_GRIP_PERIOD_NS_4K;
        dsp = RenHDrum().valve_grip_dsp_create_ex(100, false, true);
        if (!dsp) {
            return false;
        }
        sender = SDL_CreateThread(SendLoop, "RenHDrumSteamGrips", this);
        return sender != nullptr;
    }

    ~SteamGrips() {
        if (sender) {
            active = false;
            Wake();
            SDL_WaitThread(sender, nullptr);
        }
        if (dsp) {
            for (const u8 fmt : {format, u8{0}}) {
                ModeReports reports{};
                RenHDrum().valve_grip_mode_off(fmt, reports.data());
                WriteMode(reports);
            }
            RenHDrum().dualsense_dsp_destroy(dsp);
        }
        if (hid) {
            SDL_hid_close(hid);
        }
    }

    bool Play(const VibrationStatus& v) {
        const bool set = PushSides(v, [&](bool right) {
            return RenHDrum().dualsense_dsp_set_half_target(
                dsp, right, v.low_amplitude, v.low_frequency, v.high_amplitude, v.high_frequency);
        });
        if (set && (v.low_amplitude > 0 || v.high_amplitude > 0)) {
            Wake();
        }
        return set;
    }

    bool Tick() const {
        return active;
    }

private:
    void Wake() {
        wake = true;
        wake.notify_one();
    }

    static int SDLCALL SendLoop(void* userdata) {
        auto& self = *static_cast<SteamGrips*>(userdata);
        u64 next = 0;
        while (self.active) {
            if (!self.tail_until) {
                self.wake.wait(false);
                self.wake = false;
                if (!self.active) {
                    break;
                }
                next = SDL_GetTicksNS();
            }
            if (!self.WriteReport(SDL_GetTicksNS())) {
                self.active = false;
                break;
            }
            next += self.period;
            const u64 now = SDL_GetTicksNS();
            if (next <= now) {
                next = now + self.period;
            }
            SDL_DelayNS(next - now);
        }
        return 0;
    }

    bool WriteReport(u64 now) {
        std::array<u8, RENHDRUM_VALVE_GRIP_REPORT_SIZE> report{};
        const int built = RenHDrum().valve_grip_build_report(dsp, format, report.data());
        ModeReports mode{};
        const int count = RenHDrum().valve_grip_mode_tick(dsp, format, now, false, mode.data());
        if (built < 0 || count < 0 || (count > 0 && !WriteMode(mode))) {
            return false;
        }
        if (built == 1 || built == RENHDRUM_VALVE_GRIP_SKIP) {
            tail_until = now + 100'000'000;
        }
        if (now >= tail_until) {
            tail_until = 0;
            return true;
        }
        return built == RENHDRUM_VALVE_GRIP_SKIP ||
               SDL_hid_write(hid, report.data(), report.size()) == RENHDRUM_VALVE_GRIP_REPORT_SIZE;
    }

    using ModeReports = std::array<u8, RENHDRUM_VALVE_GRIP_MODE_REPORTS_SIZE>;
    bool WriteMode(const ModeReports& reports) {
        constexpr int size = RENHDRUM_VALVE_GRIP_MODE_REPORT_SIZE;
        const int left = SDL_hid_write(hid, reports.data(), size);
        const int right = SDL_hid_write(hid, reports.data() + size, size);
        return left == size && right == size;
    }

    SDL_hid_device* hid{};
    RenHdcDualSenseDsp* dsp{};
    u8 format{};
    u64 period{};
    u64 tail_until{};
    SDL_Thread* sender{};
    std::atomic<bool> active{true};
    std::atomic<bool> wake{};
};
} // namespace

RumbleBackend SelectRumbleBackend(u16 vendor, u16 product, SDL_GamepadType type, bool steam_input) {
    RenHdcDeviceInfo info{};
    info.struct_size = sizeof(info);
    if (steam_input || !RenHDrum().Available() ||
        RenHDrum().device_classify(vendor, product, &info) != RENHDRUM_OK) {
        return RumbleBackend::Standard;
    }
    switch (info.family) {
    case RENHDRUM_FAMILY_SWITCH2:
        return RumbleBackend::Pro2;
    case RENHDRUM_FAMILY_DUALSENSE:
    case RENHDRUM_FAMILY_DUALSENSE_EDGE:
        return RumbleBackend::DualSense;
    case RENHDRUM_FAMILY_XBOX:
        return type == SDL_GAMEPAD_TYPE_XBOXONE ? RumbleBackend::Xbox : RumbleBackend::Standard;
    case RENHDRUM_FAMILY_STEAM:
#ifndef _WIN32
        if (product == 0x1303) {
            return RumbleBackend::Standard;
        }
#endif
        return RumbleBackend::Steam;
    default:
        return RumbleBackend::Standard;
    }
}

struct RenHDrumPad::Connection {
    std::unique_ptr<SDL_Gamepad, decltype(&SDL_CloseGamepad)> gamepad{nullptr, SDL_CloseGamepad};
    std::variant<RenHDrumPro2, RenHDrumDualSense, Xbox, SteamGrips> output;
    std::vector<Sample> samples;
    std::optional<s64> last_signal_us;

    bool Open(SDL_JoystickID instance, bool single_dualsense, bool steam_input) {
        gamepad.reset(SDL_OpenGamepad(instance));
        auto* pad = gamepad.get();
        if (!pad) {
            return false;
        }
        switch (SelectRumbleBackend(SDL_GetGamepadVendor(pad), SDL_GetGamepadProduct(pad),
                                    SDL_GetGamepadType(pad), SDL_GetGamepadSteamHandle(pad) != 0)) {
        case RumbleBackend::Pro2:
            return output.emplace<RenHDrumPro2>().Open(pad);
        case RumbleBackend::DualSense:
            if (SDL_GetGamepadConnectionState(pad) == SDL_JOYSTICK_CONNECTION_WIRED &&
                !single_dualsense) {
                return false;
            }
            return output.emplace<RenHDrumDualSense>().Open(pad);
        case RumbleBackend::Xbox:
            return output.emplace<Xbox>().Open(pad);
        case RumbleBackend::Steam:
            return !steam_input && output.emplace<SteamGrips>().Open(pad);
        default:
            return false;
        }
    }

    bool Play(const VibrationStatus& v, s64 time_us) {
        RenHDrum().set_nx2_mode(v.nx2_mode2 ? 2 : 0);
        return std::visit(
            [&](auto& device) {
                if constexpr (requires { device.Play(v, time_us); }) {
                    return device.Play(v, time_us);
                } else {
                    return device.Play(v);
                }
            },
            output);
    }
};

RenHDrumPad::RenHDrumPad() = default;
RenHDrumPad::~RenHDrumPad() = default;

void RenHDrumPad::Connect(SDL_Gamepad* gamepad) {
    const auto instance = gamepad ? SDL_GetGamepadID(gamepad) : 0;
    std::scoped_lock lock{mutex};
    id = instance;
    active = false;
    pending.clear();
    latest = {};
    last_submission_us.reset();
    removed_audio.clear();
}

void RenHDrumPad::AudioRemoved(SDL_AudioDeviceID device) {
    std::scoped_lock lock{mutex};
    if (active) {
        removed_audio.push_back(device);
    }
}

bool RenHDrumPad::IsActive() const {
    std::scoped_lock lock{mutex};
    return active;
}

bool RenHDrumPad::Submit(const VibrationStatus& vibration) {
    std::scoped_lock lock{mutex};
    if (!active) {
        return false;
    }
    const auto now_us = static_cast<s64>(SDL_GetTicksNS() / 1000);
    if (last_submission_us && now_us - *last_submission_us >= idle_timeout_us) {
        latest = {};
        pending.clear();
    }
    last_submission_us = now_us;
    if (pending.size() == 32) {
        pending.erase(pending.begin());
    }
    pending.push_back({vibration, now_us});
    if (vibration.side != VibrationSide::Right) {
        latest[0] = vibration;
        latest[0]->side = VibrationSide::Left;
    }
    if (vibration.side != VibrationSide::Left) {
        latest[1] = vibration;
        latest[1]->side = VibrationSide::Right;
    }
    return true;
}

RenHDrumPad::Fallback RenHDrumPad::Pump(bool enabled, bool single_dualsense, bool steam_input) {
    SDL_JoystickID instance;
    std::vector<SDL_AudioDeviceID> removed;
    {
        std::scoped_lock lock{mutex};
        instance = enabled ? id : 0;
        removed.swap(removed_audio);
        if (!instance) {
            active = false;
            pending.clear();
        }
    }
    const u64 now = SDL_GetTicks();
    if (instance != attempted_id) {
        connection.reset();
        attempted_id = instance;
        retry_at = 0;
    }
    if (!instance) {
        return {};
    }
    if (!connection) {
        if (now < retry_at) {
            return {};
        }
        retry_at = now + 5000;
        auto candidate = std::make_unique<Connection>();
        if (!candidate->Open(instance, single_dualsense, steam_input)) {
            return {};
        }
        connection = std::move(candidate);
        if (std::holds_alternative<Xbox>(connection->output) ||
            std::holds_alternative<SteamGrips>(connection->output)) {
            SDL_RumbleGamepad(connection->gamepad.get(), 0, 0, 0);
        }
        std::scoped_lock lock{mutex};
        latest = {};
        last_submission_us.reset();
        idle_timeout_us = std::holds_alternative<Xbox>(connection->output) ? 750'000 : 1'000'000;
        active = id == instance;
        return {};
    }
    auto& output = connection->output;
    bool ready = SDL_GamepadConnected(connection->gamepad.get());
    if (auto* dualsense = std::get_if<RenHDrumDualSense>(&output)) {
        if ((!single_dualsense && SDL_GetGamepadConnectionState(connection->gamepad.get()) ==
                                      SDL_JOYSTICK_CONNECTION_WIRED) ||
            std::ranges::any_of(removed,
                                [&](auto device) { return dualsense->UsesAudioDevice(device); })) {
            ready = false;
        }
    }
    if (steam_input && std::holds_alternative<SteamGrips>(output)) {
        ready = false;
    }
    auto& samples = connection->samples;
    samples.clear();
    {
        std::scoped_lock lock{mutex};
        samples.swap(pending);
    }
    for (const auto& sample : samples) {
        ready = ready && connection->Play(sample.vibration, sample.time_us);
        connection->last_signal_us = sample.time_us;
    }
    const s64 now_us = static_cast<s64>(SDL_GetTicksNS() / 1000);
    if (connection->last_signal_us && now_us - *connection->last_signal_us >= idle_timeout_us) {
        ready = ready && connection->Play({}, now_us);
        connection->last_signal_us.reset();
    }
    if (ready && std::visit([](auto& device) { return device.Tick(); }, output)) {
        return {};
    }
    connection.reset();
    retry_at = now + 5000;
    LOG_WARNING(Input, "RenHDrum output lost on gamepad {}, using regular rumble", instance);
    std::scoped_lock lock{mutex};
    active = false;
    pending.clear();
    if (id == instance && last_submission_us && now_us - *last_submission_us < idle_timeout_us) {
        return latest;
    }
    return {};
}

} // namespace InputCommon
