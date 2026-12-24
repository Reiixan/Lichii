// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "qt_common/discord/ipc/discord_ipc.h"
#include "qt_common/discord/ipc/discord_socket.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace {

using namespace std::chrono_literals;
namespace fs = std::filesystem;

struct RecordedFrame {
    std::uint32_t opcode{};
    std::string body;
    bool received_in_single_read{false};
};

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

std::string EncodeFrame(std::uint32_t opcode, std::string_view body) {
    std::string out(8 + body.size(), '\0');
    WriteU32LE(out.data(), opcode);
    WriteU32LE(out.data() + 4, static_cast<std::uint32_t>(body.size()));
    if (!body.empty()) {
        std::memcpy(out.data() + 8, body.data(), body.size());
    }
    return out;
}

#ifndef _WIN32

struct ScopedEnv {
    std::string name;
    std::optional<std::string> previous;

    ScopedEnv(std::string name_, std::optional<std::string> value) : name{std::move(name_)} {
        if (const char* old = std::getenv(name.c_str()); old != nullptr) {
            previous = std::string{old};
        }
        if (value.has_value()) {
            ::setenv(name.c_str(), value->c_str(), 1);
        } else {
            ::unsetenv(name.c_str());
        }
    }

    ~ScopedEnv() {
        if (previous.has_value()) {
            ::setenv(name.c_str(), previous->c_str(), 1);
        } else {
            ::unsetenv(name.c_str());
        }
    }
};

int CreateUnixStreamSocket() {
#ifdef SOCK_CLOEXEC
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
#endif
    if (fd < 0) {
        return fd;
    }
#ifndef SOCK_CLOEXEC
    const int fd_flags = ::fcntl(fd, F_GETFD, 0);
    if (fd_flags >= 0) {
        ::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
    }
#endif
#ifdef SO_NOSIGPIPE
    int enable = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enable, sizeof(enable));
#endif
    return fd;
}

struct TempDir {
    fs::path path;

    TempDir() {
        static std::atomic<int> counter{0};
        // Keep the base directory short so Unix domain socket paths stay well below macOS's
        // 104-byte sockaddr_un::sun_path limit.
        const fs::path base = fs::exists("/tmp") ? fs::path("/tmp") : fs::temp_directory_path();
        path = base / ("lch_ipc_" + std::to_string(::getpid()) + "_" + std::to_string(++counter));
        fs::remove_all(path);
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

bool WriteAllFd(int fd, std::string_view data) {
#ifdef MSG_NOSIGNAL
    constexpr int send_flags = MSG_NOSIGNAL;
#else
    constexpr int send_flags = 0;
#endif
    std::size_t written = 0;
    while (written < data.size()) {
        const ssize_t res = ::send(fd, data.data() + written, data.size() - written, send_flags);
        if (res <= 0) {
            return false;
        }
        written += static_cast<std::size_t>(res);
    }
    return true;
}

struct FakeUnixPeerOptions {
    bool split_ready{false};
    bool ping_during_handshake{false};
    bool ping_after_first_activity{false};
    bool send_error_on_first_activity{false};
    bool hang_silently{false};
    int drop_after_activity_count{0};
    int max_connections{1};
};

class FakeUnixDiscordPeer {
public:
    using Options = FakeUnixPeerOptions;

    explicit FakeUnixDiscordPeer(std::string socket_path_, Options options_ = {})
        : socket_path{std::move(socket_path_)}, options{options_} {
        ::unlink(socket_path.c_str());
        listen_fd = CreateUnixStreamSocket();
        REQUIRE(listen_fd >= 0);

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        REQUIRE(socket_path.size() < sizeof(addr.sun_path));
        std::memcpy(addr.sun_path, socket_path.data(), socket_path.size());
        REQUIRE(::bind(listen_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(::listen(listen_fd, 4) == 0);

        thread = std::thread{[this] { Serve(); }};
    }

    ~FakeUnixDiscordPeer() {
        Stop();
    }

    void Stop() {
        stop_requested.store(true);
        if (thread.joinable()) {
            thread.join();
        }
        if (listen_fd >= 0) {
            ::close(listen_fd);
            listen_fd = -1;
        }
        ::unlink(socket_path.c_str());
    }

    bool WaitForFrames(std::size_t count, std::chrono::milliseconds timeout = 3000ms) {
        std::unique_lock lock{mutex};
        return cv.wait_for(lock, timeout, [&] { return frames.size() >= count; });
    }

    bool WaitForConnections(int count, std::chrono::milliseconds timeout = 3000ms) {
        std::unique_lock lock{mutex};
        return cv.wait_for(lock, timeout, [&] { return connections >= count; });
    }

    std::vector<RecordedFrame> Frames() {
        std::lock_guard lock{mutex};
        return frames;
    }

private:
    void Serve() {
        for (int conn = 0; conn < options.max_connections && !stop_requested.load(); ++conn) {
            int client_fd = -1;
            while (!stop_requested.load()) {
                pollfd pfd{};
                pfd.fd = listen_fd;
                pfd.events = POLLIN;
                const int ready = ::poll(&pfd, 1, 50);
                if (ready > 0) {
                    client_fd = ::accept(listen_fd, nullptr, nullptr);
                    break;
                }
                if (ready < 0) {
                    return;
                }
            }
            if (client_fd < 0) {
                return;
            }
#ifdef SO_NOSIGPIPE
            int enable = 1;
            ::setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &enable, sizeof(enable));
#endif

            {
                std::lock_guard lock{mutex};
                ++connections;
            }
            cv.notify_all();

            HandleClient(client_fd);
            ::close(client_fd);
        }
    }

    void HandleClient(int fd) {
        if (options.hang_silently) {
            while (!stop_requested.load()) {
                std::this_thread::sleep_for(20ms);
            }
            return;
        }

        int activity_seen = 0;
        std::string buffer;
        while (!stop_requested.load()) {
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            const int ready = ::poll(&pfd, 1, 50);
            if (ready == 0) {
                continue;
            }
            if (ready < 0) {
                break;
            }

            char chunk[4096];
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) {
                break;
            }
            const bool buffer_was_empty = buffer.empty();
            buffer.append(chunk, static_cast<std::size_t>(n));

            while (buffer.size() >= 8) {
                const auto op = ReadU32LE(reinterpret_cast<const std::uint8_t*>(buffer.data()));
                const auto len = ReadU32LE(reinterpret_cast<const std::uint8_t*>(buffer.data() + 4));
                if (buffer.size() < 8 + len) {
                    break;
                }
                RecordedFrame rec;
                rec.opcode = op;
                rec.body = buffer.substr(8, len);
                rec.received_in_single_read = buffer_was_empty && buffer.size() >= 8 + len;
                buffer.erase(0, 8 + len);

                {
                    std::lock_guard lock{mutex};
                    frames.push_back(rec);
                }
                cv.notify_all();

                if (op == 0) {
                    if (options.ping_during_handshake) {
                        WriteAllFd(fd, EncodeFrame(3, R"("hs-ping")"));
                    }
                    const std::string ready_body =
                        R"({"cmd":"DISPATCH","evt":"READY","data":{"v":1,"user":{"id":"1","username":"fake"}}})";
                    if (options.split_ready) {
                        const std::string encoded = EncodeFrame(1, ready_body);
                        WriteAllFd(fd, std::string_view{encoded.data(), 8});
                        std::this_thread::sleep_for(40ms);
                        WriteAllFd(fd, std::string_view{encoded.data() + 8, 5});
                        std::this_thread::sleep_for(40ms);
                        WriteAllFd(fd, std::string_view{encoded.data() + 13, encoded.size() - 13});
                    } else {
                        WriteAllFd(fd, EncodeFrame(1, ready_body));
                    }
                } else if (op == 1) {
                    const auto msg = nlohmann::json::parse(rec.body, nullptr, false);
                    if (!msg.is_discarded() && msg.value("cmd", "") == "SET_ACTIVITY") {
                        ++activity_seen;
                        const std::string nonce = msg.value("nonce", "");
                        if (options.send_error_on_first_activity && activity_seen == 1) {
                            const nlohmann::json err{
                                {"cmd", "SET_ACTIVITY"},
                                {"evt", "ERROR"},
                                {"nonce", nonce},
                                {"data", {{"code", 4000}, {"message", "test error"}}},
                            };
                            WriteAllFd(fd, EncodeFrame(1, err.dump()));
                        } else {
                            const nlohmann::json ack{
                                {"cmd", "SET_ACTIVITY"},
                                {"evt", nullptr},
                                {"nonce", nonce},
                                {"data", nullptr},
                            };
                            WriteAllFd(fd, EncodeFrame(1, ack.dump()));
                        }
                        if (options.ping_after_first_activity && activity_seen == 1) {
                            WriteAllFd(fd, EncodeFrame(3, R"("live-ping")"));
                        }
                        if (options.drop_after_activity_count > 0 &&
                            activity_seen == options.drop_after_activity_count) {
                            return;
                        }
                    }
                } else if (op == 3) {
                    WriteAllFd(fd, EncodeFrame(4, rec.body));
                }
            }
        }
    }

    std::string socket_path;
    Options options;
    int listen_fd{-1};
    std::atomic<bool> stop_requested{false};
    std::mutex mutex;
    std::condition_variable cv;
    int connections{0};
    std::vector<RecordedFrame> frames;
    std::thread thread;
};

#else

struct FakeWinPeerOptions {
    bool stall_after_handshake{false};
    DWORD pipe_buffer_bytes{16384};
};

class FakeWinDiscordPeer {
public:
    using Options = FakeWinPeerOptions;

    explicit FakeWinDiscordPeer(std::string pipe_path_, Options options_ = {})
        : pipe_path{std::move(pipe_path_)}, options{options_} {
        const std::wstring wide{pipe_path.begin(), pipe_path.end()};
        pipe = CreateNamedPipeW(wide.c_str(), PIPE_ACCESS_DUPLEX,
                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1,
                                options.pipe_buffer_bytes, options.pipe_buffer_bytes, 0, nullptr);
        REQUIRE(pipe != INVALID_HANDLE_VALUE);
        thread = std::thread{[this] { Serve(); }};
    }

    ~FakeWinDiscordPeer() {
        Stop();
    }

    void Stop() {
        stop_requested.store(true);
        if (pipe != INVALID_HANDLE_VALUE) {
            CancelIoEx(pipe, nullptr);
            // If Serve() is still blocked in ConnectNamedPipe, a brief dummy open wakes it.
            const std::wstring wide{pipe_path.begin(), pipe_path.end()};
            HANDLE wake = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                      OPEN_EXISTING, 0, nullptr);
            if (wake != INVALID_HANDLE_VALUE) {
                CloseHandle(wake);
            }
        }
        if (thread.joinable()) {
            thread.join();
        }
        if (pipe != INVALID_HANDLE_VALUE) {
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
        }
    }

    bool WaitForFrames(std::size_t count, std::chrono::milliseconds timeout = 3000ms) {
        std::unique_lock lock{mutex};
        return cv.wait_for(lock, timeout, [&] { return frames.size() >= count; });
    }

    std::vector<RecordedFrame> Frames() {
        std::lock_guard lock{mutex};
        return frames;
    }

private:
    bool WriteAll(std::string_view data) {
        std::size_t written = 0;
        while (written < data.size()) {
            DWORD count = 0;
            if (!WriteFile(pipe, data.data() + written,
                           static_cast<DWORD>(data.size() - written), &count, nullptr) ||
                count == 0) {
                return false;
            }
            written += count;
        }
        return true;
    }

    void Serve() {
        if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
            return;
        }

        std::string buffer;
        while (!stop_requested.load()) {
            char chunk[4096];
            DWORD n = 0;
            if (!ReadFile(pipe, chunk, sizeof(chunk), &n, nullptr) || n == 0) {
                break;
            }
            const bool buffer_was_empty = buffer.empty();
            buffer.append(chunk, n);

            while (buffer.size() >= 8) {
                const auto op = ReadU32LE(reinterpret_cast<const std::uint8_t*>(buffer.data()));
                const auto len = ReadU32LE(reinterpret_cast<const std::uint8_t*>(buffer.data() + 4));
                if (buffer.size() < 8 + len) {
                    break;
                }
                RecordedFrame rec;
                rec.opcode = op;
                rec.body = buffer.substr(8, len);
                rec.received_in_single_read = buffer_was_empty && buffer.size() >= 8 + len;
                buffer.erase(0, 8 + len);

                {
                    std::lock_guard lock{mutex};
                    frames.push_back(rec);
                }
                cv.notify_all();

                if (op == 0) {
                    const std::string ready_body =
                        R"({"cmd":"DISPATCH","evt":"READY","data":{"v":1,"user":{"id":"1","username":"fake"}}})";
                    WriteAll(EncodeFrame(1, ready_body));
                    if (options.stall_after_handshake) {
                        while (!stop_requested.load()) {
                            Sleep(10);
                        }
                        return;
                    }
                } else if (op == 3) {
                    WriteAll(EncodeFrame(4, rec.body));
                }
            }
        }
    }

    std::string pipe_path;
    Options options;
    HANDLE pipe{INVALID_HANDLE_VALUE};
    std::atomic<bool> stop_requested{false};
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<RecordedFrame> frames;
    std::thread thread;
};

#endif

} // namespace

TEST_CASE("Discord IPC SanitizeField enforces UTF-8 boundaries and Discord length limits",
          "[discord_ipc]") {
    using DiscordRPC::Ipc::SanitizeField;

    CHECK(SanitizeField("").empty());
    CHECK(SanitizeField("X") == "X ");
    CHECK(SanitizeField("OK") == "OK");

    const std::string exact(128, 'a');
    CHECK(SanitizeField(exact) == exact);

    const std::string too_long(200, 'b');
    CHECK(SanitizeField(too_long).size() == 128);

    // 3-byte UTF-8 character 'あ' (E3 81 82): 43 copies = 129 bytes -> must truncate to 42 copies (126 bytes).
    std::string cjk;
    for (int i = 0; i < 43; ++i) {
        cjk += "\xE3\x81\x82";
    }
    const std::string clamped = SanitizeField(cjk, 128);
    CHECK(clamped.size() == 126);
    CHECK(clamped.substr(clamped.size() - 3) == "\xE3\x81\x82");

    // 4-byte UTF-8 emoji '🎮' (F0 9F 8E AE) right across the 128-byte boundary.
    const std::string edge = std::string(126, 'z') + "\xF0\x9F\x8E\xAE";
    CHECK(SanitizeField(edge, 128) == std::string(126, 'z'));
}

#ifndef _WIN32
TEST_CASE("Discord IPC replaces invalid UTF-8 instead of throwing in worker", "[discord_ipc]") {
    TempDir tmp;
    const std::string sock = (tmp.path / "discord-ipc-0").string();
    FakeUnixDiscordPeer peer(sock);

    {
        DiscordRPC::Ipc::Client client("1397286652128264252", [sock] {
            return std::vector<std::string>{sock};
        });
        DiscordRPC::Ipc::Activity activity;
        activity.state = std::string("Broken\xFFTitle", 12);
        activity.details = "Version 1.0";
        client.SetActivity(activity);
        REQUIRE(peer.WaitForFrames(2));
    }

    const auto frames = peer.Frames();
    REQUIRE(frames.size() >= 2);
    const auto cmd = nlohmann::json::parse(frames[1].body);
    CHECK(cmd["cmd"] == "SET_ACTIVITY");
    const std::string state = cmd["args"]["activity"]["state"].get<std::string>();
    CHECK(state.find("Broken") == 0);
    CHECK(state.find("Title") != std::string::npos);
}
#endif

#ifndef _WIN32

TEST_CASE("Discord IPC discovers native, Flatpak, Vesktop, Snap and TMPDIR sockets on Linux",
          "[discord_ipc]") {
    TempDir tmp;
    const fs::path runtime = tmp.path / "runtime";
    const fs::path tmpdir = tmp.path / "tmpdir";
    fs::create_directories(runtime);
    fs::create_directories(tmpdir);
#ifdef __linux__
    const fs::path flatpak_discord = runtime / "app/com.discordapp.Discord";
    const fs::path flatpak_vesktop = runtime / "app/dev.vencord.Vesktop";
    const fs::path flatpak_equibop = runtime / "app/io.github.equicord.equibop";
    const fs::path snap_discord = runtime / "snap.discord";

    fs::create_directories(flatpak_discord);
    fs::create_directories(flatpak_vesktop);
    fs::create_directories(flatpak_equibop);
    fs::create_directories(snap_discord);
#endif

    // Non-socket regular file must be ignored.
    {
        std::ofstream regular(runtime / "discord-ipc-2");
        regular << "not a socket";
    }

    FakeUnixDiscordPeer native_peer((runtime / "discord-ipc-0").string());
#ifdef __linux__
    FakeUnixDiscordPeer fp_discord_peer((flatpak_discord / "discord-ipc-0").string());
    FakeUnixDiscordPeer fp_vesktop_peer((flatpak_vesktop / "discord-ipc-0").string());
    FakeUnixDiscordPeer fp_equibop_peer((flatpak_equibop / "discord-ipc-0").string());
    FakeUnixDiscordPeer snap_peer((snap_discord / "discord-ipc-0").string());
#endif
    FakeUnixDiscordPeer tmp_peer((tmpdir / "discord-ipc-1").string());

    ScopedEnv env_xdg("XDG_RUNTIME_DIR", runtime.string());
    ScopedEnv env_tmpdir("TMPDIR", tmpdir.string());
    ScopedEnv env_tmp("TMP", std::nullopt);
    ScopedEnv env_temp("TEMP", std::nullopt);

    const auto paths = DiscordRPC::Ipc::GetSocketPaths();
    const auto contains = [&](const fs::path& p) {
        return std::find(paths.begin(), paths.end(), p.string()) != paths.end();
    };

    CHECK(contains(runtime / "discord-ipc-0"));
    CHECK_FALSE(contains(runtime / "discord-ipc-2"));
    CHECK(contains(tmpdir / "discord-ipc-1"));
#ifdef __linux__
    CHECK(contains(flatpak_discord / "discord-ipc-0"));
    CHECK(contains(flatpak_vesktop / "discord-ipc-0"));
    CHECK(contains(flatpak_equibop / "discord-ipc-0"));
    CHECK(contains(snap_discord / "discord-ipc-0"));
#endif
}

TEST_CASE("Discord IPC handshake, atomic arRPC frames, SET_ACTIVITY, clear on shutdown, no side effects",
          "[discord_ipc]") {
    TempDir tmp;
    const fs::path fake_home = tmp.path / "home";
    fs::create_directories(fake_home);
    ScopedEnv env_home("HOME", fake_home.string());

    const std::string sock = (tmp.path / "discord-ipc-0").string();
    FakeUnixDiscordPeer peer(sock);

    {
        DiscordRPC::Ipc::Client client("1397286652128264252", [sock] {
            return std::vector<std::string>{sock};
        });

        DiscordRPC::Ipc::Activity activity;
        activity.state = "The Legend of Zelda: Ocarina of Time";
        activity.details = "Version 1.0.0 | Lichii";
        activity.large_image = "https://example.invalid/cover.png";
        activity.large_text = "The Legend of Zelda: Ocarina of Time";
        activity.small_image = "https://example.invalid/lichii.png";
        activity.small_text = "Lichii";
        activity.start_timestamp = 1700000000;
        activity.status_display_type = DiscordRPC::Ipc::StatusDisplayType::State;
        client.SetActivity(activity);

        REQUIRE(peer.WaitForFrames(2));
    }

    // Destructor must flush SET_ACTIVITY with activity: null before closing the socket.
    REQUIRE(peer.WaitForFrames(3));
    const auto frames = peer.Frames();
    REQUIRE(frames.size() >= 3);

    CHECK(frames[0].opcode == 0);
    CHECK(frames[0].received_in_single_read);
    const auto hs = nlohmann::json::parse(frames[0].body);
    CHECK(hs["v"] == 1);
    CHECK(hs["client_id"] == "1397286652128264252");

    CHECK(frames[1].opcode == 1);
    CHECK(frames[1].received_in_single_read);
    const auto set_cmd = nlohmann::json::parse(frames[1].body);
    CHECK(set_cmd["cmd"] == "SET_ACTIVITY");
    CHECK(set_cmd["args"]["activity"]["state"] == "The Legend of Zelda: Ocarina of Time");
    CHECK(set_cmd["args"]["activity"]["details"] == "Version 1.0.0 | Lichii");
    CHECK(set_cmd["args"]["activity"]["timestamps"]["start"] == 1700000000);
    CHECK(set_cmd["args"]["activity"]["status_display_type"] == 1);

    CHECK(frames[2].opcode == 1);
    CHECK(frames[2].received_in_single_read);
    const auto clear_cmd = nlohmann::json::parse(frames[2].body);
    CHECK(clear_cmd["cmd"] == "SET_ACTIVITY");
    CHECK(clear_cmd["args"]["activity"].is_null());

    // Must never write .desktop protocol-handler registrations to $HOME.
    CHECK_FALSE(fs::exists(fake_home / ".local"));
}

TEST_CASE("Discord IPC handles split READY reads, interleaved PINGs, ERROR replies, and stale sockets",
          "[discord_ipc]") {
    TempDir tmp;
    const std::string stale_sock = (tmp.path / "discord-ipc-0").string();
    const std::string live_sock = (tmp.path / "discord-ipc-1").string();

    // Create a stale socket file with no listening server behind it.
    {
        const int fd = CreateUnixStreamSocket();
        REQUIRE(fd >= 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, stale_sock.data(), stale_sock.size());
        REQUIRE(::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
        ::close(fd);
    }

    FakeUnixDiscordPeer::Options opts;
    opts.split_ready = true;
    opts.ping_during_handshake = true;
    opts.ping_after_first_activity = true;
    opts.send_error_on_first_activity = true;
    FakeUnixDiscordPeer peer(live_sock, opts);

    DiscordRPC::Ipc::Client client("1397286652128264252", [stale_sock, live_sock] {
        return std::vector<std::string>{stale_sock, live_sock};
    });

    DiscordRPC::Ipc::Activity a1;
    a1.state = "Game One";
    client.SetActivity(a1);

    // Expect: Handshake(0), Pong("hs-ping"), SET_ACTIVITY(a1), Pong("live-ping")
    REQUIRE(peer.WaitForFrames(4));

    DiscordRPC::Ipc::Activity a2;
    a2.state = "Game Two";
    client.SetActivity(a2);
    REQUIRE(peer.WaitForFrames(5));

    const auto frames = peer.Frames();
    bool saw_hs_pong = false;
    bool saw_live_pong = false;
    bool saw_game_two = false;
    for (const auto& f : frames) {
        if (f.opcode == 4 && f.body == R"("hs-ping")") {
            saw_hs_pong = true;
        }
        if (f.opcode == 4 && f.body == R"("live-ping")") {
            saw_live_pong = true;
        }
        if (f.opcode == 1 && f.body.find("Game Two") != std::string::npos) {
            saw_game_two = true;
        }
    }
    CHECK(saw_hs_pong);
    CHECK(saw_live_pong);
    CHECK(saw_game_two);
}

TEST_CASE("Discord IPC reconnects after peer drop and wakes immediately when peer starts late",
          "[discord_ipc]") {
    TempDir tmp;
    const std::string sock = (tmp.path / "discord-ipc-0").string();

    // Start client while no Discord peer is running yet.
    DiscordRPC::Ipc::Client client("1397286652128264252", [sock] {
        struct stat st {};
        if (::stat(sock.c_str(), &st) == 0 && S_ISSOCK(st.st_mode)) {
            return std::vector<std::string>{sock};
        }
        return std::vector<std::string>{};
    });

    // Let it enter retry backoff.
    std::this_thread::sleep_for(150ms);

    // Now start the fake Discord peer configured to drop after first activity and accept reconnect.
    FakeUnixDiscordPeer::Options opts;
    opts.drop_after_activity_count = 1;
    opts.max_connections = 2;
    FakeUnixDiscordPeer peer(sock, opts);

    DiscordRPC::Ipc::Activity activity;
    activity.state = "Reconnect Test Game";
    client.SetActivity(activity);

    // Must wake immediately from backoff, connect, send activity, then reconnect and resync.
    REQUIRE(peer.WaitForConnections(2, 4000ms));
    REQUIRE(peer.WaitForFrames(4, 4000ms));

    const auto frames = peer.Frames();
    int set_count = 0;
    for (const auto& f : frames) {
        if (f.opcode == 1 && f.body.find("Reconnect Test Game") != std::string::npos) {
            ++set_count;
        }
    }
    CHECK(set_count >= 2);
}

TEST_CASE("Discord IPC shuts down promptly even when peer hangs silently", "[discord_ipc]") {
    TempDir tmp;
    const std::string sock = (tmp.path / "discord-ipc-0").string();

    FakeUnixDiscordPeer::Options opts;
    opts.hang_silently = true;
    FakeUnixDiscordPeer peer(sock, opts);

    const auto start = std::chrono::steady_clock::now();
    {
        DiscordRPC::Ipc::Client client("1397286652128264252", [sock] {
            return std::vector<std::string>{sock};
        });
        REQUIRE(peer.WaitForConnections(1, 2000ms));
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(elapsed < 1000ms);
}

#else

TEST_CASE("Discord IPC Windows socket paths and named pipe handshake/activity/clear",
          "[discord_ipc]") {
    const auto default_paths = DiscordRPC::Ipc::GetSocketPaths();
    REQUIRE(default_paths.size() == 10);
    CHECK(default_paths[0] == R"(\\.\pipe\discord-ipc-0)");
    CHECK(default_paths[9] == R"(\\.\pipe\discord-ipc-9)");

    const std::string pipe_path =
        R"(\\.\pipe\lichii-discord-ipc-test-)" + std::to_string(GetCurrentProcessId());
    FakeWinDiscordPeer peer(pipe_path);

    {
        DiscordRPC::Ipc::Client client("1397286652128264252", [pipe_path] {
            return std::vector<std::string>{pipe_path};
        });

        DiscordRPC::Ipc::Activity activity;
        activity.state = "Windows Pipe Game";
        activity.details = "Version 1.0.0 | Lichii";
        activity.start_timestamp = 1700000000;
        activity.status_display_type = DiscordRPC::Ipc::StatusDisplayType::State;
        client.SetActivity(activity);

        REQUIRE(peer.WaitForFrames(2));
    }

    REQUIRE(peer.WaitForFrames(3));
    const auto frames = peer.Frames();
    REQUIRE(frames.size() >= 3);
    CHECK(frames[0].opcode == 0);
    CHECK(frames[1].opcode == 1);
    CHECK(nlohmann::json::parse(frames[1].body)["args"]["activity"]["state"] == "Windows Pipe Game");
    CHECK(frames[2].opcode == 1);
    CHECK(nlohmann::json::parse(frames[2].body)["args"]["activity"].is_null());
}

TEST_CASE("Discord IPC Windows shutdown does not hang when peer stops reading on a full pipe",
          "[discord_ipc]") {
    const std::string pipe_path = R"(\\.\pipe\lichii-discord-ipc-stall-)" +
                                  std::to_string(GetCurrentProcessId());
    FakeWinDiscordPeer::Options opts;
    opts.stall_after_handshake = true;
    opts.pipe_buffer_bytes = 256;
    FakeWinDiscordPeer peer(pipe_path, opts);

    auto shutdown_start = std::chrono::steady_clock::now();
    {
        DiscordRPC::Ipc::Client client("1397286652128264252", [pipe_path] {
            return std::vector<std::string>{pipe_path};
        });
        REQUIRE(peer.WaitForFrames(1));

        // Fill the tiny pipe buffer with large activity payloads while the peer never drains it.
        DiscordRPC::Ipc::Activity activity;
        activity.state = std::string(120, 'A');
        activity.details = std::string(120, 'B');
        activity.large_image = "https://example.invalid/" + std::string(200, 'c') + ".png";
        activity.large_text = std::string(120, 'D');
        activity.small_image = "https://example.invalid/" + std::string(200, 'e') + ".png";
        activity.small_text = std::string(120, 'F');
        for (int i = 0; i < 4; ++i) {
            activity.start_timestamp = 1700000000 + i;
            client.SetActivity(activity);
            std::this_thread::sleep_for(25ms);
        }

        shutdown_start = std::chrono::steady_clock::now();
    }
    const auto elapsed = std::chrono::steady_clock::now() - shutdown_start;
    CHECK(elapsed < 1000ms);
}

#endif
