// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "qt_common/discord/ipc/discord_socket.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace DiscordRPC::Ipc {

#ifdef _WIN32

namespace {

bool WaitOverlapped(HANDLE pipe, OVERLAPPED& ov, HANDLE io_event, HANDLE cancel_evt,
                    std::chrono::steady_clock::time_point deadline, bool allow_when_cancelled,
                    DWORD* transferred) {
    const auto now = std::chrono::steady_clock::now();
    const DWORD wait_ms =
        now >= deadline
            ? 0u
            : static_cast<DWORD>(std::min<std::int64_t>(
                  std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count(),
                  static_cast<std::int64_t>(INFINITE - 1)));

    DWORD wait_result = WAIT_FAILED;
    if (!allow_when_cancelled && cancel_evt != nullptr) {
        HANDLE events[2] = {io_event, cancel_evt};
        wait_result = WaitForMultipleObjects(2, events, FALSE, wait_ms);
    } else {
        wait_result = WaitForSingleObject(io_event, wait_ms);
    }

    if (wait_result == WAIT_OBJECT_0) {
        return GetOverlappedResult(pipe, &ov, transferred, FALSE) != FALSE;
    }

    CancelIoEx(pipe, &ov);
    DWORD ignored = 0;
    (void)GetOverlappedResult(pipe, &ov, &ignored, TRUE);
    return false;
}

} // namespace

std::vector<std::string> GetSocketPaths() {
    std::vector<std::string> paths;
    paths.reserve(10);
    for (int pipe = 0; pipe < 10; ++pipe) {
        paths.push_back("\\\\.\\pipe\\discord-ipc-" + std::to_string(pipe));
    }
    return paths;
}

Socket::Socket() : cancel_event{CreateEventW(nullptr, TRUE, FALSE, nullptr)} {}

Socket::~Socket() {
    Close();
    if (cancel_event != nullptr) {
        CloseHandle(static_cast<HANDLE>(cancel_event));
        cancel_event = nullptr;
    }
}

bool Socket::Open(const std::string& path) {
    Close();
    if (cancel_event != nullptr &&
        WaitForSingleObject(static_cast<HANDLE>(cancel_event), 0) == WAIT_OBJECT_0) {
        return false;
    }
    const std::wstring wide{path.begin(), path.end()};
    handle = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                         FILE_FLAG_OVERLAPPED, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        handle = nullptr;
        return false;
    }
    return true;
}

void Socket::Close() {
    if (handle != nullptr) {
        CloseHandle(static_cast<HANDLE>(handle));
        handle = nullptr;
    }
}

void Socket::Cancel() {
    if (cancel_event != nullptr) {
        SetEvent(static_cast<HANDLE>(cancel_event));
    }
}

bool Socket::IsOpen() const {
    return handle != nullptr;
}

bool Socket::Write(std::string_view data, std::chrono::milliseconds timeout,
                   bool allow_when_cancelled) {
    if (handle == nullptr) {
        return false;
    }
    if (!allow_when_cancelled && cancel_event != nullptr &&
        WaitForSingleObject(static_cast<HANDLE>(cancel_event), 0) == WAIT_OBJECT_0) {
        return false;
    }

    HANDLE io_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (io_event == nullptr) {
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::size_t written = 0;
    bool ok = true;
    while (written < data.size()) {
        if (!allow_when_cancelled && cancel_event != nullptr &&
            WaitForSingleObject(static_cast<HANDLE>(cancel_event), 0) == WAIT_OBJECT_0) {
            ok = false;
            break;
        }
        ResetEvent(io_event);
        OVERLAPPED ov{};
        ov.hEvent = io_event;

        DWORD count = 0;
        const BOOL immediate = WriteFile(static_cast<HANDLE>(handle), data.data() + written,
                                         static_cast<DWORD>(data.size() - written), &count, &ov);
        if (!immediate) {
            if (GetLastError() != ERROR_IO_PENDING) {
                ok = false;
                break;
            }
            if (!WaitOverlapped(static_cast<HANDLE>(handle), ov, io_event,
                                static_cast<HANDLE>(cancel_event), deadline, allow_when_cancelled,
                                &count)) {
                ok = false;
                break;
            }
        }
        if (count == 0) {
            ok = false;
            break;
        }
        written += count;
    }

    CloseHandle(io_event);
    return ok;
}

std::ptrdiff_t Socket::Read(void* data, std::size_t size) {
    if (handle == nullptr) {
        return -1;
    }

    DWORD available = 0;
    if (!PeekNamedPipe(static_cast<HANDLE>(handle), nullptr, 0, nullptr, &available, nullptr)) {
        return -1;
    }
    if (available == 0) {
        return -2;
    }

    HANDLE io_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (io_event == nullptr) {
        return -1;
    }

    OVERLAPPED ov{};
    ov.hEvent = io_event;
    DWORD count = 0;
    const DWORD to_read = static_cast<DWORD>(std::min<std::size_t>(size, available));
    const BOOL immediate = ReadFile(static_cast<HANDLE>(handle), data, to_read, &count, &ov);
    bool ok = immediate != FALSE;
    if (!ok) {
        if (GetLastError() == ERROR_IO_PENDING) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds{500};
            ok = WaitOverlapped(static_cast<HANDLE>(handle), ov, io_event,
                                static_cast<HANDLE>(cancel_event), deadline, false, &count);
        }
    }

    CloseHandle(io_event);
    if (!ok) {
        return -1;
    }
    return static_cast<std::ptrdiff_t>(count);
}

bool Socket::WaitReadable(std::chrono::milliseconds timeout) {
    if (handle == nullptr) {
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (cancel_event != nullptr &&
            WaitForSingleObject(static_cast<HANDLE>(cancel_event), 0) == WAIT_OBJECT_0) {
            return false;
        }
        DWORD available = 0;
        if (!PeekNamedPipe(static_cast<HANDLE>(handle), nullptr, 0, nullptr, &available, nullptr)) {
            return true;
        }
        if (available > 0) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        if (cancel_event != nullptr) {
            if (WaitForSingleObject(static_cast<HANDLE>(cancel_event), 1) == WAIT_OBJECT_0) {
                return false;
            }
        } else {
            Sleep(1);
        }
    }
}

#else

std::vector<std::string> GetSocketPaths() {
    std::vector<std::string> dirs;
    const auto add_dir = [&dirs](std::string dir) {
        while (dir.size() > 1 && dir.back() == '/') {
            dir.pop_back();
        }
        if (!dir.empty() && std::find(dirs.begin(), dirs.end(), dir) == dirs.end()) {
            dirs.push_back(std::move(dir));
        }
    };

    if (const char* runtime = std::getenv("XDG_RUNTIME_DIR"); runtime != nullptr && runtime[0] != '\0') {
        std::string runtime_dir{runtime};
        while (runtime_dir.size() > 1 && runtime_dir.back() == '/') {
            runtime_dir.pop_back();
        }
        add_dir(runtime_dir);
#ifdef __linux__
        for (const char* package : {
                 "app/com.discordapp.Discord",
                 "app/com.discordapp.DiscordCanary",
                 "app/com.discordapp.DiscordPTB",
                 "app/dev.vencord.Vesktop",
                 "app/io.github.equicord.equibop",
                 "app/com.github.legcord.Legcord",
                 "app/app.legcord.Legcord",
                 "app/xyz.armcord.ArmCord",
                 "snap.discord",
                 "snap.discord-canary",
                 "snap.discord-ptb",
             }) {
            add_dir(runtime_dir + "/" + package);
        }
#endif
    }

    for (const char* variable : {"TMPDIR", "TMP", "TEMP"}) {
        if (const char* value = std::getenv(variable); value != nullptr && value[0] != '\0') {
            add_dir(value);
        }
    }
    add_dir("/tmp");

    std::vector<std::string> paths;
    for (const auto& dir : dirs) {
        for (int pipe = 0; pipe < 10; ++pipe) {
            std::string path = dir + "/discord-ipc-" + std::to_string(pipe);
            struct stat status {};
            if (::stat(path.c_str(), &status) == 0 && S_ISSOCK(status.st_mode)) {
                paths.push_back(std::move(path));
            }
        }
    }
    return paths;
}

Socket::Socket() = default;

Socket::~Socket() {
    Close();
}

bool Socket::Open(const std::string& path) {
    Close();
    if (cancelled.load(std::memory_order_acquire)) {
        return false;
    }

    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path)) {
        return false;
    }
    std::memcpy(address.sun_path, path.data(), path.size());
    address.sun_path[path.size()] = '\0';

#ifdef SOCK_CLOEXEC
    fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
#endif
    if (fd < 0) {
        return false;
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

    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    int connect_res = 0;
    do {
        connect_res = ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    } while (connect_res != 0 && errno == EINTR);

    if (connect_res != 0) {
        if (errno != EINPROGRESS && errno != EAGAIN) {
            Close();
            return false;
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{500};
        for (;;) {
            if (cancelled.load(std::memory_order_acquire)) {
                Close();
                return false;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                Close();
                return false;
            }
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
            const int slice_ms = static_cast<int>(
                std::clamp<std::int64_t>(remaining.count(), 1, 50));
            pollfd poll_fd{};
            poll_fd.fd = fd;
            poll_fd.events = POLLOUT;
            const int poll_res = ::poll(&poll_fd, 1, slice_ms);
            if (poll_res < 0) {
                if (errno == EINTR) {
                    continue;
                }
                Close();
                return false;
            }
            if (poll_res == 0) {
                continue;
            }
            break;
        }

        int error = 0;
        socklen_t error_length = sizeof(error);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &error_length) != 0 || error != 0) {
            Close();
            return false;
        }
    }
    return true;
}

void Socket::Close() {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

void Socket::Cancel() {
    cancelled.store(true, std::memory_order_release);
}

bool Socket::IsOpen() const {
    return fd >= 0;
}

bool Socket::Write(std::string_view data, std::chrono::milliseconds timeout,
                   bool allow_when_cancelled) {
    if (fd < 0) {
        return false;
    }
    if (!allow_when_cancelled && cancelled.load(std::memory_order_acquire)) {
        return false;
    }

#ifdef MSG_NOSIGNAL
    constexpr int send_flags = MSG_NOSIGNAL;
#else
    constexpr int send_flags = 0;
#endif

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::size_t written = 0;
    while (written < data.size()) {
        if (!allow_when_cancelled && cancelled.load(std::memory_order_acquire)) {
            return false;
        }
        const ssize_t result = ::send(fd, data.data() + written, data.size() - written, send_flags);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    return false;
                }
                const auto remaining =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
                const int slice_ms = static_cast<int>(
                    std::clamp<std::int64_t>(remaining.count(), 1, 50));
                pollfd poll_fd{};
                poll_fd.fd = fd;
                poll_fd.events = POLLOUT;
                const int poll_res = ::poll(&poll_fd, 1, slice_ms);
                if (poll_res < 0 && errno != EINTR) {
                    return false;
                }
                continue;
            }
            return false;
        }
        if (result == 0) {
            return false;
        }
        written += static_cast<std::size_t>(result);
    }
    return true;
}

std::ptrdiff_t Socket::Read(void* data, std::size_t size) {
    if (fd < 0) {
        return -1;
    }

#ifdef MSG_NOSIGNAL
    constexpr int recv_flags = MSG_NOSIGNAL;
#else
    constexpr int recv_flags = 0;
#endif

    for (;;) {
        const ssize_t result = ::recv(fd, data, size, recv_flags);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return -2;
            }
            return -1;
        }
        return static_cast<std::ptrdiff_t>(result);
    }
}

bool Socket::WaitReadable(std::chrono::milliseconds timeout) {
    if (fd < 0) {
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (cancelled.load(std::memory_order_acquire)) {
            return false;
        }
        int wait_ms = 0;
        if (timeout.count() > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                wait_ms = 0;
            } else {
                wait_ms = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            }
        }

        pollfd poll_fd{};
        poll_fd.fd = fd;
        poll_fd.events = POLLIN;
        const int result = ::poll(&poll_fd, 1, wait_ms);
        if (result < 0) {
            if (errno == EINTR) {
                if (timeout.count() <= 0 || std::chrono::steady_clock::now() >= deadline) {
                    return false;
                }
                continue;
            }
            return false;
        }
        return result > 0;
    }
}

#endif

} // namespace DiscordRPC::Ipc
