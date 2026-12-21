// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <boost/asio.hpp>
#include "common/joycon2link_optical.h"
#include "common/logging.h"
#include "common/settings.h"
#include "input_common/drivers/joycon2link.h"
#include "input_common/helpers/joycon2link_wire.h"

namespace InputCommon {
namespace {

using namespace std::chrono_literals;
using Settings::NativeButton::Values;
struct ButtonBinding {
    Values button;
    unsigned bit;
};

constexpr std::array left_buttons{
    ButtonBinding{Values::Minus, 8}, ButtonBinding{Values::LStick, 11},
    ButtonBinding{Values::Screenshot, 13}, ButtonBinding{Values::DDown, 16},
    ButtonBinding{Values::DUp, 17}, ButtonBinding{Values::DRight, 18},
    ButtonBinding{Values::DLeft, 19}, ButtonBinding{Values::SRLeft, 20},
    ButtonBinding{Values::SLLeft, 21}, ButtonBinding{Values::L, 22}, ButtonBinding{Values::ZL, 23},
};
constexpr std::array right_buttons{
    ButtonBinding{Values::Y, 0}, ButtonBinding{Values::X, 1}, ButtonBinding{Values::B, 2},
    ButtonBinding{Values::A, 3}, ButtonBinding{Values::SRRight, 4}, ButtonBinding{Values::SLRight, 5},
    ButtonBinding{Values::R, 6}, ButtonBinding{Values::ZR, 7}, ButtonBinding{Values::Plus, 9},
    ButtonBinding{Values::RStick, 10}, ButtonBinding{Values::Home, 12},
};

std::span<const ButtonBinding> Buttons(int side) {
    return side == 0 ? std::span<const ButtonBinding>{left_buttons}
                     : std::span<const ButtonBinding>{right_buttons};
}

// Keep these physical inputs separate from the console's default button mapping.
constexpr int grip_button_ids[] = {0x100, 0x101};
constexpr std::uint32_t grip_button_masks[] = {1u << 25, 1u << 24};

// Set while a reader is listening for JoyCon2Link Direct reports (see JoyCon2LinkDirectListening).
std::atomic<bool> direct_listening{};

PadIdentifier Identifier(int side) {
    const auto guid = side == 0 ? Common::UUID{"4a324c4b-0000-0000-0000-000000000001"}
                                : Common::UUID{"4a324c4b-0000-0000-0000-000000000002"};
    return {.guid = guid, .port = 0, .pad = static_cast<std::size_t>(side)};
}

// ParamPackage keeps its keys unordered, so compare the serialized entries in sorted order.
bool SameParams(const Common::ParamPackage& a, const Common::ParamPackage& b) {
    const auto entries = [](const Common::ParamPackage& param) {
        const std::string serialized = param.Serialize();
        std::vector<std::string> result;
        std::size_t begin = 0;
        while (begin < serialized.size()) {
            const std::size_t end = std::min(serialized.find(',', begin), serialized.size());
            result.emplace_back(serialized, begin, end - begin);
            begin = end + 1;
        }
        std::sort(result.begin(), result.end());
        return result;
    };
    return entries(a) == entries(b);
}
} // namespace

JoyCon2LinkBindings JoyCon2LinkBindingsFromMappings(const ButtonMapping& buttons,
                                                    const AnalogMapping& sticks,
                                                    const MotionMapping& motions) {
    JoyCon2LinkBindings bindings;
    const auto copy = [](const auto& mapping, auto& target) {
        for (const auto& [index, param] : mapping) {
            const auto slot = static_cast<std::size_t>(index);
            if (slot < target.size()) {
                target[slot] = param;
            }
        }
    };
    copy(buttons, bindings.buttons);
    copy(sticks, bindings.sticks);
    copy(motions, bindings.motions);
    return bindings;
}

void KeepCustomJoyCon2LinkBindings(JoyCon2LinkBindings& target, const JoyCon2LinkBindings& previous,
                                   const JoyCon2LinkBindings& defaults, int hand) {
    const auto reads_hand = [hand](const Common::ParamPackage& param) {
        return param.Get("engine", "") == "joycon2link" &&
               (hand < 0 || param.Get("pad", -1) == hand);
    };
    const auto keep = [&reads_hand](auto& to, const auto& from, const auto& base) {
        for (std::size_t i = 0; i < to.size(); ++i) {
            const auto& param = from[i];
            if (SameParams(param, base[i])) {
                continue;
            }
            // A second binding ("alt") may read the other hand, so each binding follows the hand
            // it reads. A second binding from another engine stays with the first one.
            Common::ParamPackage first = param;
            first.Erase("alt");
            const bool has_alt = param.Has("alt");
            const auto alt = has_alt ? Common::ParamPackage{param.Get("alt", "")}
                                     : Common::ParamPackage{};
            const bool alt_direct = alt.Get("engine", "") == "joycon2link";
            if (reads_hand(first)) {
                if (!has_alt || !alt_direct || reads_hand(alt)) {
                    to[i] = param;
                } else if (!SameParams(first, base[i])) {
                    to[i] = first;
                }
                continue;
            }
            if (!alt_direct || !reads_hand(alt)) {
                continue;
            }
            if (!to[i].Has("engine")) {
                to[i] = alt;
                continue;
            }
            Common::ParamPackage to_first = to[i];
            to_first.Erase("alt");
            if (!SameParams(to_first, alt)) {
                to_first.Set("alt", alt.Serialize());
                to[i] = to_first;
            }
        }
    };
    keep(target.buttons, previous.buttons, defaults.buttons);
    keep(target.sticks, previous.sticks, defaults.sticks);
    keep(target.motions, previous.motions, defaults.motions);
}

bool JoyCon2LinkDirectListening() {
    return direct_listening.load();
}

void NotifyJoyCon2LinkLayout(bool split) {
    using boost::asio::ip::udp;
    boost::asio::io_context context;
    udp::socket socket{context};
    boost::system::error_code error;
    socket.open(udp::v4(), error);
    if (error) {
        return;
    }
    socket.non_blocking(true, error);
    if (error) {
        return;
    }
    const std::array<std::uint8_t, 6> packet{'J', '2', 'L', 'F', 1,
                                            static_cast<std::uint8_t>(split)};
    socket.send_to(boost::asio::buffer(packet),
                   {boost::asio::ip::address_v4::loopback(), 26772}, 0, error);
}

JoyCon2Link::JoyCon2Link(std::string engine) : JoyCon2Link(std::move(engine), 26771) {}

JoyCon2Link::JoyCon2Link(std::string engine, std::uint16_t port)
    : InputEngine(std::move(engine)), listen_port{port} {
    for (int side = 0; side < 2; ++side) {
        const auto id = Identifier(side);
        PreSetController(id);
        for (const auto& binding : Buttons(side)) {
            PreSetButton(id, static_cast<int>(binding.button));
        }
        PreSetButton(id, grip_button_ids[side]);
        PreSetAxis(id, 0);
        PreSetAxis(id, 1);
        PreSetMotion(id, 0);
    }
    const char* enabled = std::getenv("LICHII_JOYCON2LINK");
    if (Settings::values.enable_joycon2link_direct.GetValue() ||
        (enabled != nullptr && std::string_view{enabled} == "1")) {
        // Wait for the socket setup, so SDL (set up after this engine) knows whether Direct can
        // take the Joy-Con 2 hands. Run() answers before it starts reading.
        std::promise<bool> listening;
        auto listening_result = listening.get_future();
        reader = std::jthread([this, listening = std::move(listening)](std::stop_token stop) mutable {
            Run(stop, listening);
        });
        direct_listening.store(listening_result.get());
    }
}

std::uint16_t JoyCon2Link::GetListenPort() const {
    return bound_port.load();
}

Common::Input::ButtonNames JoyCon2Link::GetUIName(const Common::ParamPackage& params) const {
    using Common::Input::ButtonNames;
    const int button = params.Get("button", -1);
    if (button == grip_button_ids[0]) {
        return ButtonNames::ButtonGL;
    }
    if (button == grip_button_ids[1]) {
        return ButtonNames::ButtonGR;
    }
    return InputEngine::GetUIName(params);
}

bool JoyCon2Link::IsVibrationEnabled(const PadIdentifier& identifier) {
    // Rumble only goes out while Controls -> JoyCon2Link Direct is on.
    if (!Settings::values.enable_joycon2link_direct.GetValue() || !available.load()) {
        return false;
    }
    return identifier == Identifier(0) || identifier == Identifier(1);
}

Common::Input::DriverResult JoyCon2Link::SetVibration(
    const PadIdentifier& identifier, const Common::Input::VibrationStatus& vibration) {
    if (!Settings::values.enable_joycon2link_direct.GetValue() || !available.load()) {
        return Common::Input::DriverResult::NotSupported;
    }
    int hand = -1;
    for (int side = 0; side < 2; ++side) {
        if (identifier == Identifier(side)) {
            hand = side;
        }
    }
    if (hand < 0) {
        return Common::Input::DriverResult::InvalidHandle;
    }
    // Joy-Con 2 plays HD rumble, so amplitudes go through unshaped (SDL uses a curve factor
    // of 1.0 for HD rumble pads too). JoyCon2Link maps them onto the hand's two bands.
    const JoyCon2LinkWire::Rumble rumble{
        .low_amplitude = vibration.low_amplitude,
        .low_frequency = vibration.low_frequency,
        .high_amplitude = vibration.high_amplitude,
        .high_frequency = vibration.high_frequency,
    };
    std::scoped_lock lock{rumble_mutex};
    if (!rumble_hand_live[static_cast<std::size_t>(hand)]) {
        // No connection owns this hand. Do not cache the request for the next connection.
        return Common::Input::DriverResult::Success;
    }
    auto& sides = rumble_sides[static_cast<std::size_t>(hand)];
    if (vibration.side != Common::Input::VibrationSide::Right) {
        sides[0] = rumble;
    }
    if (vibration.side != Common::Input::VibrationSide::Left) {
        sides[1] = rumble;
    }
    return Common::Input::DriverResult::Success;
}

bool JoyCon2Link::HoldsVibration(const PadIdentifier& identifier,
                                 Common::Input::VibrationSide side) {
    // ClearRumble() forgets every cached vibration when vibration or Direct is turned off, with no
    // request going through EmulatedController at that time. This lets it see that, so a later
    // request for the same value is sent again instead of being skipped as a duplicate. Only the
    // slots the request writes count (see SetVibration), so a value another emulated side set on
    // the same hand cannot stand in for this one.
    std::scoped_lock lock{rumble_mutex};
    for (std::size_t hand = 0; hand < rumble_sides.size(); ++hand) {
        if (identifier != Identifier(static_cast<int>(hand))) {
            continue;
        }
        const auto holds = [](const JoyCon2LinkWire::Rumble& rumble) {
            return rumble.low_amplitude != 0.0f || rumble.high_amplitude != 0.0f;
        };
        const auto& sides = rumble_sides[hand];
        return (side == Common::Input::VibrationSide::Right || holds(sides[0])) &&
               (side == Common::Input::VibrationSide::Left || holds(sides[1]));
    }
    return true;
}

void JoyCon2Link::ClearRumble() {
    std::scoped_lock lock{rumble_mutex};
    rumble_sides = {};
}

void JoyCon2Link::EndHandRumbleSession(int side) {
    std::scoped_lock lock{rumble_mutex};
    const auto hand = static_cast<std::size_t>(side);
    rumble_sides[hand] = {};
    rumble_hand_live[hand] = false;
    ++rumble_sessions[hand];
}

void JoyCon2Link::BeginHandRumbleSession(int side) {
    std::scoped_lock lock{rumble_mutex};
    const auto hand = static_cast<std::size_t>(side);
    rumble_sides[hand] = {};
    rumble_hand_live[hand] = true;
    ++rumble_sessions[hand];
}

std::uint64_t JoyCon2Link::HandRumbleSession(int side) {
    std::scoped_lock lock{rumble_mutex};
    return rumble_sessions[static_cast<std::size_t>(side)];
}

JoyCon2LinkWire::Rumble JoyCon2Link::DesiredRumble(int side) {
    std::scoped_lock lock{rumble_mutex};
    const auto& sides = rumble_sides[static_cast<std::size_t>(side)];
    const auto& low = sides[0].low_amplitude >= sides[1].low_amplitude ? sides[0] : sides[1];
    const auto& high = sides[0].high_amplitude >= sides[1].high_amplitude ? sides[0] : sides[1];
    return {
        .low_amplitude = low.low_amplitude,
        .low_frequency = low.low_frequency,
        .high_amplitude = high.high_amplitude,
        .high_frequency = high.high_frequency,
    };
}

Common::ParamPackage JoyCon2Link::Binding(int side) const {
    return {{"engine", GetEngineName()}, {"guid", Identifier(side).guid.RawString()},
            {"port", "0"}, {"pad", std::to_string(side)}};
}

std::vector<Common::ParamPackage> JoyCon2Link::GetInputDevices() const {
    if (!available.load()) {
        return {};
    }
    auto left = Binding(0);
    auto right = Binding(1);
    left.Set("display", "JoyCon2Link Direct (Left)");
    right.Set("display", "JoyCon2Link Direct (Right)");
    auto pair = left;
    pair.Set("pad", 2);
    pair.Set("guid2", right.Get("guid", ""));
    pair.Set("display", "JoyCon2Link Direct (Dual)");
    return {std::move(left), std::move(right), std::move(pair)};
}

ButtonMapping JoyCon2Link::GetButtonMappingForDevice(const Common::ParamPackage& params) {
    const int side = params.Get("pad", -1);
    if (side < 0 || side > 2) {
        return {};
    }
    ButtonMapping mapping;
    for (int hand = 0; hand < 2; ++hand) {
        if (side != 2 && side != hand) {
            continue;
        }
        for (const auto& binding : Buttons(hand)) {
            auto param = Binding(hand);
            param.Set("button", static_cast<int>(binding.button));
            mapping.emplace(binding.button, std::move(param));
        }
    }
    return mapping;
}

AnalogMapping JoyCon2Link::GetAnalogMappingForDevice(const Common::ParamPackage& params) {
    const int side = params.Get("pad", -1);
    if (side < 0 || side > 2) {
        return {};
    }
    AnalogMapping mapping;
    for (int hand = 0; hand < 2; ++hand) {
        if (side == 2 || side == hand) {
            auto param = Binding(hand);
            param.Set("axis_x", 0);
            param.Set("axis_y", 1);
            mapping.emplace(hand == 0 ? Settings::NativeAnalog::LStick :
                                          Settings::NativeAnalog::RStick, std::move(param));
        }
    }
    return mapping;
}

MotionMapping JoyCon2Link::GetMotionMappingForDevice(const Common::ParamPackage& params) {
    const int side = params.Get("pad", -1);
    if (side < 0 || side > 2) {
        return {};
    }
    MotionMapping mapping;
    for (int hand = 0; hand < 2; ++hand) {
        if (side == 2 || side == hand) {
            auto param = Binding(hand);
            param.Set("motion", 0);
            mapping.emplace(hand == 0 ? Settings::NativeMotion::MotionLeft :
                                          Settings::NativeMotion::MotionRight, std::move(param));
        }
    }
    return mapping;
}

void JoyCon2Link::Run(std::stop_token stop, std::promise<bool>& listening) {
    using boost::asio::ip::udp;
    using Clock = std::chrono::steady_clock;
    boost::asio::io_context context;
    udp::socket socket{context};
    boost::system::error_code error;
    socket.open(udp::v4(), error);
    if (!error) {
        socket.bind({boost::asio::ip::address_v4::loopback(), listen_port}, error);
    }
    if (!error) {
        socket.non_blocking(true, error);
    }
    if (error) {
        LOG_ERROR(Input, "JoyCon2Link Direct socket setup failed: {}", error.message());
        listening.set_value(false);
        return;
    }
    available.store(true);
    bound_port.store(socket.local_endpoint(error).port());
    listening.set_value(true);
    struct State {
        Clock::time_point received{};
        std::uint64_t timestamp{};
        bool connected{};
    };
    std::array<State, 2> hands{};
    udp::endpoint client;
    Clock::time_point next_request{};
    std::uint8_t last_request{};
    struct RumbleOut {
        JoyCon2LinkWire::Rumble sent{};
        Clock::time_point next{};
        std::uint16_t sequence{};
        int stops_left{};
        std::uint64_t session{};
    };
    std::array<RumbleOut, 2> rumble_out{};
    const auto neutral = [&](int side) {
        Common::JoyCon2LinkOptical::Clear(static_cast<std::size_t>(side));
        ResetControllerInput(Identifier(side));
        // A hand that comes back must not resume the old vibration without a new request.
        EndHandRumbleSession(side);
    };
    while (!stop.stop_requested()) {
        // Bound the drain so disconnect timeouts and shutdown can run under load.
        for (int i = 0; i < 64; ++i) {
            std::array<std::uint8_t, 53> bytes{};
            udp::endpoint sender;
            const auto size = socket.receive_from(boost::asio::buffer(bytes), sender, 0, error);
            if (error) {
                break;
            }
            const auto packet = std::span{bytes}.first(size);
            // While a hand is live, only the sender that connected it (the JoyCon2Link
            // companion) is heard. Another local sender is only taken once both hands are gone.
            const bool live = hands[0].connected || hands[1].connected;
            if (live && sender != client) {
                continue;
            }
            const auto live_hands = static_cast<std::uint8_t>((hands[0].connected ? 1 : 0) |
                                                              (hands[1].connected ? 2 : 0));
            if (Common::JoyCon2LinkOptical::Receive(packet, live_hands)) {
                continue;
            }
            const auto report = JoyCon2LinkWire::Decode(packet);
            if (!report) {
                continue;
            }
            auto& hand = hands[report->side];
            if (hand.connected && report->timestamp <= hand.timestamp) {
                continue;
            }
            const auto delta = hand.connected ? report->timestamp - hand.timestamp : 0;
            const bool was_connected = hand.connected;
            hand = {Clock::now(), report->timestamp, report->connected};
            if (!report->connected) {
                neutral(report->side);
                continue;
            }
            client = sender;
            if (!was_connected) {
                // A new connection for this hand starts without rumble or stop retries kept for an
                // earlier connection, which may have gone to another endpoint.
                BeginHandRumbleSession(report->side);
            }
            const auto id = Identifier(report->side);
            for (const auto& binding : Buttons(report->side)) {
                SetButton(id, static_cast<int>(binding.button),
                          (report->buttons & (1u << binding.bit)) != 0);
            }
            SetButton(id, grip_button_ids[report->side],
                      (report->buttons & grip_button_masks[report->side]) != 0);
            const auto& a = report->axes;
            SetAxis(id, 0, a[0]);
            // The sender uses positive-down wire Y. The input engine uses positive-up.
            SetAxis(id, 1, -a[1]);
            if (report->has_motion) {
                SetMotion(id, 0, {a[2], a[3], a[4], a[5], a[6], a[7], delta <= 50000 ? delta : 0});
            } else {
                SetMotion(id, 0, {});
            }
        }
        const auto now = Clock::now();
        for (int side = 0; side < 2; ++side) {
            auto& hand = hands[static_cast<std::size_t>(side)];
            if (hand.connected && now - hand.received > 250ms) {
                hand = {};
                neutral(side);
            }
        }
        // Reply on the sender's ephemeral loopback port. This works with older
        // senders too, and needs no additional listening port in JoyCon2Link.
        const auto mask = Common::JoyCon2LinkOptical::Requested();
        if (client.address().is_loopback() && (hands[0].connected || hands[1].connected) &&
            (mask != last_request || (mask && now >= next_request))) {
            const std::array<std::uint8_t, 6> request{'J', '2', 'L', 'Q', 1, mask};
            socket.send_to(boost::asio::buffer(request), client, 0, error);
            next_request = now + 50ms;
            last_request = mask;
        }
        // Rumble (J2LR) on the same reply path. A held vibration is not repeated by the HID
        // service, so it is refreshed here well inside its time-to-live; JoyCon2Link stops the
        // motor by itself if these stop arriving. A stop is sent a few times, as UDP may drop one.
        // Vibration off (globally, or Direct off) cancels the cached vibration for good, so
        // it cannot come back when vibration is enabled again. A single player's vibration being
        // off is cancelled by EmulatedController, which sends the device a zero.
        const bool rumble_on = Settings::values.enable_joycon2link_direct.GetValue() &&
                               Settings::values.vibration_enabled.GetValue();
        if (!rumble_on) {
            ClearRumble();
        }
        for (int side = 0; side < 2; ++side) {
            auto& out = rumble_out[static_cast<std::size_t>(side)];
            // Drop what was sent, and stop retries still pending, for an earlier connection of
            // this hand, so they are not delivered to the connection that owns it now.
            if (const auto session = HandRumbleSession(side); session != out.session) {
                out.session = session;
                out.sent = {};
                out.stops_left = 0;
                out.next = {};
            }
            auto want = rumble_on ? DesiredRumble(side) : JoyCon2LinkWire::Rumble{};
            if (want.Silent()) {
                want = {};
            }
            const bool changed = !(want == out.sent);
            if (changed) {
                out.stops_left = want.Silent() ? 3 : 0;
            }
            const bool due = now >= out.next && (!want.Silent() || out.stops_left > 0);
            if (!changed && !due) {
                continue;
            }
            out.sent = want;
            if (!client.address().is_loopback() || !hands[static_cast<std::size_t>(side)].connected) {
                continue;
            }
            const auto packet = JoyCon2LinkWire::EncodeRumble(static_cast<std::uint8_t>(side),
                                                              ++out.sequence, want);
            socket.send_to(boost::asio::buffer(packet), client, 0, error);
            if (want.Silent() && out.stops_left > 0) {
                --out.stops_left;
            }
            out.next = now + 50ms;
        }
        std::this_thread::sleep_for(1ms);
    }
    // Leave no motor running on shutdown (JoyCon2Link would also stop it after the timeout).
    if (client.address().is_loopback()) {
        for (int side = 0; side < 2; ++side) {
            auto& out = rumble_out[static_cast<std::size_t>(side)];
            if (!out.sent.Silent()) {
                const auto packet = JoyCon2LinkWire::EncodeRumble(static_cast<std::uint8_t>(side),
                                                                  ++out.sequence, {});
                socket.send_to(boost::asio::buffer(packet), client, 0, error);
            }
        }
    }
    available.store(false);
    bound_port.store(0);
    direct_listening.store(false);
}

} // namespace InputCommon
