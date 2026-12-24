// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "qt_common/discord/ipc/discord_ipc.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

#include <nlohmann/json.hpp>

#include "common/logging.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace DiscordRPC::Ipc {

namespace {

constexpr std::size_t MaxFrameSize = 16 * 1024;
constexpr std::size_t MaxTextFieldBytes = 128;
constexpr std::size_t MaxUrlFieldBytes = 256;
constexpr std::size_t MaxButtonLabelBytes = 32;
constexpr auto PollSlice = std::chrono::milliseconds{50};

#ifdef _WIN32
int ProcessId() {
    return static_cast<int>(GetCurrentProcessId());
}
#else
int ProcessId() {
    return static_cast<int>(::getpid());
}
#endif

void WriteU32LE(char* dst, std::uint32_t value) {
    dst[0] = static_cast<char>(value & 0xFFu);
    dst[1] = static_cast<char>((value >> 8) & 0xFFu);
    dst[2] = static_cast<char>((value >> 16) & 0xFFu);
    dst[3] = static_cast<char>((value >> 24) & 0xFFu);
}

std::uint32_t ReadU32LE(const std::uint8_t* src) {
    return static_cast<std::uint32_t>(src[0]) | (static_cast<std::uint32_t>(src[1]) << 8) |
           (static_cast<std::uint32_t>(src[2]) << 16) | (static_cast<std::uint32_t>(src[3]) << 24);
}

std::string EventName(const nlohmann::json& message) {
    const auto event = message.find("evt");
    if (event != message.end() && event->is_string()) {
        return event->get<std::string>();
    }
    return {};
}

nlohmann::json ActivityToJson(const Activity& activity) {
    nlohmann::json assets;
    if (!activity.large_image.empty() && activity.large_image.size() <= MaxUrlFieldBytes) {
        assets["large_image"] = activity.large_image;
    }
    if (const auto large_text = SanitizeField(activity.large_text, MaxTextFieldBytes);
        !large_text.empty()) {
        assets["large_text"] = large_text;
    }
    if (!activity.small_image.empty() && activity.small_image.size() <= MaxUrlFieldBytes) {
        assets["small_image"] = activity.small_image;
    }
    if (const auto small_text = SanitizeField(activity.small_text, MaxTextFieldBytes);
        !small_text.empty()) {
        assets["small_text"] = small_text;
    }

    nlohmann::json result;
    if (const auto state = SanitizeField(activity.state, MaxTextFieldBytes); !state.empty()) {
        result["state"] = state;
    }
    if (const auto details = SanitizeField(activity.details, MaxTextFieldBytes); !details.empty()) {
        result["details"] = details;
    }
    if (activity.start_timestamp > 0) {
        result["timestamps"]["start"] = activity.start_timestamp;
    }
    if (!assets.empty()) {
        result["assets"] = std::move(assets);
    }
    if (!activity.buttons.empty()) {
        nlohmann::json buttons = nlohmann::json::array();
        for (const auto& button : activity.buttons) {
            if (button.label.empty() || button.url.empty() ||
                button.url.size() > MaxUrlFieldBytes || buttons.size() >= 2) {
                continue;
            }
            buttons.push_back({{"label", SanitizeField(button.label, MaxButtonLabelBytes)},
                               {"url", button.url}});
        }
        if (!buttons.empty()) {
            result["buttons"] = std::move(buttons);
        }
    }
    result["status_display_type"] = static_cast<int>(activity.status_display_type);
    return result;
}

} // namespace

std::string SanitizeField(std::string_view text, std::size_t max_bytes) {
    if (text.empty() || max_bytes == 0) {
        return {};
    }

    std::size_t len = std::min(text.size(), max_bytes);
    if (len < text.size()) {
        // Walk back past any trailing UTF-8 continuation bytes (10xxxxxx).
        while (len > 0 && (static_cast<unsigned char>(text[len]) & 0xC0u) == 0x80u) {
            --len;
        }
        // Verify the final codepoint fits completely within max_bytes.
        if (len > 0) {
            std::size_t start = len - 1;
            while (start > 0 && (static_cast<unsigned char>(text[start]) & 0xC0u) == 0x80u) {
                --start;
            }
            const auto lead = static_cast<unsigned char>(text[start]);
            std::size_t expected = 1;
            if ((lead & 0xE0u) == 0xC0u) {
                expected = 2;
            } else if ((lead & 0xF0u) == 0xE0u) {
                expected = 3;
            } else if ((lead & 0xF8u) == 0xF0u) {
                expected = 4;
            }
            if (start + expected > len) {
                len = start;
            }
        }
    }

    std::string out{text.substr(0, len)};
    if (out.size() == 1 && max_bytes >= 2) {
        out.push_back(' ');
    }
    return out;
}

Client::Client(std::string application_id_)
    : Client(std::move(application_id_), GetSocketPaths) {}

Client::Client(std::string application_id_, SocketPathsProvider socket_paths_provider_)
    : application_id{std::move(application_id_)},
      socket_paths_provider{socket_paths_provider_ ? std::move(socket_paths_provider_)
                                                   : SocketPathsProvider{GetSocketPaths}} {
    worker = std::thread{[this] { Run(); }};
}

Client::~Client() {
    {
        std::lock_guard lock{mutex};
        quit = true;
    }
    socket.Cancel();
    cv.notify_all();
    if (worker.joinable()) {
        worker.join();
    }
    socket.Close();
}

void Client::SetActivity(const Activity& activity) {
    {
        std::lock_guard lock{mutex};
        desired = activity;
        active = true;
        pending = Pending::Set;
        wake_reconnect = true;
    }
    cv.notify_one();
}

void Client::ClearActivity() {
    {
        std::lock_guard lock{mutex};
        active = false;
        pending = Pending::Clear;
        wake_reconnect = true;
    }
    cv.notify_one();
}

bool Client::IsQuitting() {
    std::lock_guard lock{mutex};
    return quit;
}

void Client::Run() {
    using namespace std::chrono_literals;

    auto retry_delay = 500ms;
    while (true) {
        if (IsQuitting()) {
            break;
        }

        if (!socket.IsOpen()) {
            {
                std::lock_guard lock{mutex};
                wake_reconnect = false;
            }
            if (!ConnectAndHandshake()) {
                std::unique_lock lock{mutex};
                cv.wait_for(lock, retry_delay, [this] { return quit || wake_reconnect; });
                if (quit) {
                    break;
                }
                if (wake_reconnect) {
                    retry_delay = 500ms;
                } else {
                    retry_delay = std::min(retry_delay * 2, std::chrono::milliseconds{60000});
                }
                continue;
            }
            retry_delay = 500ms;
            last_ping = std::chrono::steady_clock::now();
            last_received = last_ping;
        }

        if (!FlushPending() || !Pump()) {
            socket.Close();
            sent_active = false;
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now - last_received > 60s) {
            LOG_DEBUG(Frontend, "Discord RPC connection went stale, reconnecting");
            socket.Close();
            sent_active = false;
            continue;
        }
        if (now - last_ping >= 15s) {
            const std::string heartbeat = std::to_string(++nonce);
            if (!SendFrame(Opcode::Ping, heartbeat)) {
                socket.Close();
                sent_active = false;
                continue;
            }
            last_ping = now;
        }

        WaitForWork(250ms);
    }

    SendClearBestEffort();
    socket.Close();
}

bool Client::ConnectAndHandshake() {
    using namespace std::chrono_literals;

    for (const auto& path : socket_paths_provider()) {
        if (IsQuitting()) {
            return false;
        }

        if (!socket.Open(path)) {
            continue;
        }

        const nlohmann::json handshake{{"v", 1}, {"client_id", application_id}};
        if (!SendFrame(Opcode::Handshake,
                       handshake.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace))) {
            socket.Close();
            continue;
        }

        const auto deadline = std::chrono::steady_clock::now() + 2s;
        bool ready = false;
        while (std::chrono::steady_clock::now() < deadline) {
            if (IsQuitting()) {
                socket.Close();
                return false;
            }

            Opcode opcode{};
            std::string body;
            const auto remaining = std::max(
                std::chrono::milliseconds{0},
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now()));
            const auto result = ReadFrame(remaining, &opcode, &body);
            if (result != ReadResult::Ok) {
                break;
            }
            last_received = std::chrono::steady_clock::now();

            if (opcode == Opcode::Ping) {
                if (!SendFrame(Opcode::Pong, body)) {
                    break;
                }
                continue;
            }
            if (opcode != Opcode::Frame) {
                break;
            }

            const auto message = nlohmann::json::parse(body, nullptr, false);
            if (message.is_discarded()) {
                break;
            }

            const auto event = EventName(message);
            if (event == "READY") {
                ready = true;
                break;
            }
            if (event == "ERROR") {
                LOG_DEBUG(Frontend, "Discord RPC handshake rejected: {}", body);
                break;
            }
        }

        if (ready) {
            std::lock_guard lock{mutex};
            sync_required = true;
            LOG_INFO(Frontend, "Discord RPC connected through {}", path);
            return true;
        }
        socket.Close();
    }

    return false;
}

bool Client::FlushPending() {
    Pending action{Pending::None};
    Activity value;
    {
        std::lock_guard lock{mutex};
        if (pending != Pending::None) {
            action = pending;
            pending = Pending::None;
        } else if (sync_required && active) {
            action = Pending::Set;
        }
        sync_required = false;
        value = desired;
    }

    if (action == Pending::None) {
        return true;
    }

    nlohmann::json args{{"pid", ProcessId()}};
    if (action == Pending::Set) {
        args["activity"] = ActivityToJson(value);
    } else {
        args["activity"] = nullptr;
    }

    const nlohmann::json command{
        {"cmd", "SET_ACTIVITY"}, {"args", std::move(args)}, {"nonce", std::to_string(++nonce)}};
    if (SendFrame(Opcode::Frame,
                  command.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace))) {
        sent_active = (action == Pending::Set);
        return true;
    }

    std::lock_guard lock{mutex};
    if (pending == Pending::None) {
        pending = action;
        desired = value;
    }
    return false;
}

void Client::SendClearBestEffort() {
    bool should_clear = false;
    {
        std::lock_guard lock{mutex};
        should_clear = sent_active || pending == Pending::Clear;
    }
    if (!socket.IsOpen() || !should_clear) {
        return;
    }
    const nlohmann::json command{
        {"cmd", "SET_ACTIVITY"},
        {"args", {{"pid", ProcessId()}, {"activity", nullptr}}},
        {"nonce", std::to_string(++nonce)},
    };
    (void)SendFrame(Opcode::Frame, command.dump(), std::chrono::milliseconds{150}, true);
    sent_active = false;
}

bool Client::Pump() {
    for (;;) {
        Opcode opcode{};
        std::string body;
        const auto result = ReadFrame(std::chrono::milliseconds{0}, &opcode, &body);
        if (result == ReadResult::Timeout) {
            return true;
        }
        if (result != ReadResult::Ok) {
            return false;
        }

        last_received = std::chrono::steady_clock::now();
        if (opcode == Opcode::Ping) {
            if (!SendFrame(Opcode::Pong, body)) {
                return false;
            }
        } else if (opcode == Opcode::Close) {
            return false;
        } else if (opcode == Opcode::Frame && !body.empty()) {
            const auto message = nlohmann::json::parse(body, nullptr, false);
            if (!message.is_discarded() && EventName(message) == "ERROR") {
                LOG_DEBUG(Frontend, "Discord RPC rejected an update: {}", body);
            }
        }
    }
}

bool Client::SendFrame(Opcode opcode, std::string_view body, std::chrono::milliseconds timeout,
                       bool allow_when_cancelled) {
    if (body.size() > MaxFrameSize) {
        return false;
    }

    // Write the 8-byte header and JSON payload in one contiguous buffer so IPC servers that
    // expect an entire frame in a single read (such as Vesktop/arRPC) never see a split header.
    std::string frame;
    frame.resize(8 + body.size());
    WriteU32LE(frame.data(), static_cast<std::uint32_t>(opcode));
    WriteU32LE(frame.data() + 4, static_cast<std::uint32_t>(body.size()));
    if (!body.empty()) {
        std::memcpy(frame.data() + 8, body.data(), body.size());
    }

    return socket.Write(frame, timeout, allow_when_cancelled);
}

Client::ReadResult Client::ReadFrame(std::chrono::milliseconds first_byte_timeout, Opcode* opcode,
                                     std::string* body) {
    if (first_byte_timeout.count() <= 0) {
        if (!socket.WaitReadable(std::chrono::milliseconds{0})) {
            return ReadResult::Timeout;
        }
    } else {
        const auto wait_deadline = std::chrono::steady_clock::now() + first_byte_timeout;
        bool readable = false;
        while (!readable) {
            if (IsQuitting()) {
                return ReadResult::Cancelled;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= wait_deadline) {
                return ReadResult::Timeout;
            }
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(wait_deadline - now);
            const auto slice = std::min(remaining, PollSlice);
            readable = socket.WaitReadable(slice);
        }
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    std::array<std::uint8_t, 8> header{};
    auto result = ReadExact(header.data(), header.size(), deadline);
    if (result != ReadResult::Ok) {
        return result == ReadResult::Timeout ? ReadResult::Error : result;
    }

    const auto raw_opcode = ReadU32LE(header.data());
    const auto length = ReadU32LE(header.data() + 4);
    if (length > MaxFrameSize) {
        return ReadResult::Error;
    }

    body->assign(length, '\0');
    if (length > 0) {
        result = ReadExact(body->data(), length, deadline);
        if (result != ReadResult::Ok) {
            return result == ReadResult::Timeout ? ReadResult::Error : result;
        }
    }

    *opcode = static_cast<Opcode>(raw_opcode);
    return ReadResult::Ok;
}

Client::ReadResult Client::ReadExact(void* data, std::size_t size, TimePoint deadline) {
    auto* output = static_cast<char*>(data);
    std::size_t received = 0;
    while (received < size) {
        const auto result = socket.Read(output + received, size - received);
        if (result > 0) {
            received += static_cast<std::size_t>(result);
            continue;
        }
        if (result == 0) {
            return ReadResult::Closed;
        }
        if (result != -2) {
            return ReadResult::Error;
        }

        if (IsQuitting()) {
            return ReadResult::Cancelled;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return ReadResult::Timeout;
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        (void)socket.WaitReadable(std::min(remaining, PollSlice));
    }
    return ReadResult::Ok;
}

void Client::WaitForWork(std::chrono::milliseconds timeout) {
    std::unique_lock lock{mutex};
    cv.wait_for(lock, timeout, [this] { return quit || pending != Pending::None; });
}

} // namespace DiscordRPC::Ipc
