// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <future>
#include <mutex>
#include <thread>
#include "common/param_package.h"
#include "common/settings_input.h"
#include "input_common/helpers/joycon2link_wire.h"
#include "input_common/input_engine.h"

namespace InputCommon {

void NotifyJoyCon2LinkLayout(bool split);

// One controller's bindings by native index. A JoyCon2Link Direct Join or Split rebinds from the
// backend defaults and uses these to keep the bindings a user customized.
struct JoyCon2LinkBindings {
    std::array<Common::ParamPackage, Settings::NativeButton::NumButtons> buttons;
    std::array<Common::ParamPackage, Settings::NativeAnalog::NumAnalogs> sticks;
    std::array<Common::ParamPackage, Settings::NativeMotion::NumMotions> motions;
};

// The default mapping of a JoyCon2Link Direct device as bindings.
JoyCon2LinkBindings JoyCon2LinkBindingsFromMappings(const ButtonMapping& buttons,
                                                    const AnalogMapping& sticks,
                                                    const MotionMapping& motions);

// Copies into 'target' each binding of 'previous' that reads JoyCon2Link Direct hand 'hand'
// (0 = left, 1 = right, -1 = either) and differs from 'defaults', the default mapping of the Direct
// device 'previous' was set up from. Those are the bindings the user customized. A button's second
// binding ("alt") is kept by the hand it reads, so a Split leaves it on the player with that hand.
void KeepCustomJoyCon2LinkBindings(JoyCon2LinkBindings& target, const JoyCon2LinkBindings& previous,
                                   const JoyCon2LinkBindings& defaults, int hand);

// True while JoyCon2Link Direct has its reader listening for reports. False when Direct is off or
// its socket could not be set up (for example the port is taken), so SDL keeps the Joy-Con 2 hands.
bool JoyCon2LinkDirectListening();

class JoyCon2Link final : public InputEngine {
public:
    explicit JoyCon2Link(std::string engine);
    /// Listens on 'port' instead of the JoyCon2Link Direct port (26771), so tests can use a
    /// free port. 0 lets the system pick one, which GetListenPort() returns once listening.
    JoyCon2Link(std::string engine, std::uint16_t port);
    std::vector<Common::ParamPackage> GetInputDevices() const override;
    ButtonMapping GetButtonMappingForDevice(const Common::ParamPackage& params) override;
    AnalogMapping GetAnalogMappingForDevice(const Common::ParamPackage& params) override;
    MotionMapping GetMotionMappingForDevice(const Common::ParamPackage& params) override;
    Common::Input::ButtonNames GetUIName(const Common::ParamPackage& params) const override;
    Common::Input::DriverResult SetVibration(
        const PadIdentifier& identifier,
        const Common::Input::VibrationStatus& vibration) override;
    bool IsVibrationEnabled(const PadIdentifier& identifier) override;
    bool HoldsVibration(const PadIdentifier& identifier,
                        Common::Input::VibrationSide side) override;
    /// The port the reader listens on, or 0 when it is not listening.
    std::uint16_t GetListenPort() const;

private:
    void Run(std::stop_token stop, std::promise<bool>& listening);
    Common::ParamPackage Binding(int side) const;
    // Latest rumble per hand, the stronger of each emulated side on each band (as SDL does).
    JoyCon2LinkWire::Rumble DesiredRumble(int side);
    // Forget every cached vibration (vibration or Direct turned off).
    void ClearRumble();
    // Forget one hand's cached vibration and mark the hand as not live (that hand disconnected or
    // timed out). Starts a new rumble session for the hand.
    void EndHandRumbleSession(int side);
    // Mark a hand as live with no cached vibration (that hand connected). Starts a new rumble
    // session for the hand.
    void BeginHandRumbleSession(int side);
    // Number of rumble sessions started for a hand. It changes whenever the hand disconnects,
    // times out or connects, so rumble output kept for an earlier connection can be dropped.
    std::uint64_t HandRumbleSession(int side);

    std::mutex rumble_mutex;
    // [hand][emulated side: 0 = left or both, 1 = right or both]
    std::array<std::array<JoyCon2LinkWire::Rumble, 2>, 2> rumble_sides{};
    // [hand] True while a controller connection owns the hand. Requests while it is false are
    // ignored, so a hand that connects later does not start with an old vibration.
    std::array<bool, 2> rumble_hand_live{};
    std::array<std::uint64_t, 2> rumble_sessions{};

    std::atomic<bool> available{};
    std::uint16_t listen_port{26771};
    std::atomic<std::uint16_t> bound_port{};
    std::jthread reader;
};

} // namespace InputCommon
