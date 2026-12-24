// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace DiscordRPC::Ipc {

[[nodiscard]] std::vector<std::string> GetSocketPaths();

class Socket {
public:
    Socket();
    ~Socket();

    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&&) = delete;
    Socket& operator=(Socket&&) = delete;

    bool Open(const std::string& path);
    void Close();
    // Thread-safe: unblocks in-flight waits/writes so worker teardown cannot hang.
    void Cancel();
    [[nodiscard]] bool IsOpen() const;

    bool Write(std::string_view data,
               std::chrono::milliseconds timeout = std::chrono::milliseconds{1000},
               bool allow_when_cancelled = false);

    // Returns >0 bytes read, 0 on clean EOF, -2 when no data is currently available, -1 on error.
    [[nodiscard]] std::ptrdiff_t Read(void* data, std::size_t size);

    [[nodiscard]] bool WaitReadable(std::chrono::milliseconds timeout);

private:
#ifdef _WIN32
    void* handle{nullptr};
    void* cancel_event{nullptr};
#else
    int fd{-1};
    std::atomic<bool> cancelled{false};
#endif
};

} // namespace DiscordRPC::Ipc
