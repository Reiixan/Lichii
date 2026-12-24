// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <span>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "common/common_types.h"

namespace Core {
class System;
}

/// What the emulator was doing when a bug report was made (docs/nx2/bug-bundle.md).
namespace Core::Nx2Debug {

/// Times are Common::Nx2Activity::NowNs, 0 for never.
struct Liveness {
    bool powered;
    bool paused;
    s64 now_ns;
    s64 session_start_ns;
    s64 last_present_ns;
    s64 last_load_step_ns;
};
/// "menu", "loading", "running", "paused" or "stuck": no frame for 5 s, or no first frame and no
/// step of the loading screen for 60 s.
[[nodiscard]] std::string_view ReportState(const Liveness& live);

/// Frames per second and the longest frame of each second up to now_ns, and every frame that took
/// over 50 ms. present_ns is sorted.
[[nodiscard]] nlohmann::json FrameHistory(std::span<const s64> present_ns, s64 now_ns);

/// Common::Nx2Activity as JSON: presents, GPU queue, running and finished work, audio and video.
/// Takes no emulator lock.
[[nodiscard]] nlohmann::json ActivityReport(s64 now_ns);

/// The session's events, a line each.
[[nodiscard]] std::string EventsReport(s64 now_ns);

/// This process's and the host's memory.
[[nodiscard]] nlohmann::json HostMemoryReport();

/// Every guest thread with its state, what it waits for and its call stack. early gets the threads
/// without names and stacks. Waits for kernel locks, so it can hang in a stuck game.
[[nodiscard]] std::string GuestThreadsReport(System& system,
                                             const std::function<void(std::string)>& early);

} // namespace Core::Nx2Debug
