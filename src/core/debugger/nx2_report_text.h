// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"

namespace Settings {
class BasicSetting;
}

/// The text files of a bug report (docs/nx2/bug-bundle.md), without the names in them.
namespace Core::Nx2Debug {

/// Whether a setting stays out of reports: every Web Service and Multiplayer setting, and text the
/// player or the PC chose (names, paths, addresses).
[[nodiscard]] bool IsPrivateSetting(const Settings::BasicSetting& setting);

/// Replaces the PC's user name, the folder name after Users or home in any path, and the Lichii
/// user name and console name when the player chose them.
[[nodiscard]] std::string Redact(std::string text);

/// Redact for a log, from this session or an earlier one: also leaves out the values of private
/// settings the log lists, those values anywhere else in it, profile names and room chat.
[[nodiscard]] std::string RedactLog(std::string log);

/// "[Category] name = value (default: x)" for every setting outside Web Service and Multiplayer.
/// A private one says only whether it was changed.
[[nodiscard]] std::string SettingsReport();

/// Adds an event (Common::Nx2Activity) for each setting changed since the last call.
void NoteSettings();

/// The beginning and the end of a log with a gap between them, without the messages the gap cut:
/// RedactLog can't tell what the rest of one is.
[[nodiscard]] std::string JoinLogParts(std::string_view head, std::string_view tail);

struct TrimmedLog {
    std::string text;
    /// What was cut, empty when nothing was
    std::string note;
};
/// A log over limit bytes keeps its beginning, its end and the first warnings and errors of each
/// source line between them, cut at line ends.
[[nodiscard]] TrimmedLog TrimLog(std::string log, size_t limit);

/// The build, the last boot, the crash lines and the end of a log whose session crashed or lost
/// the GPU, and an empty string for any other log.
[[nodiscard]] std::string CrashRecord(std::string_view log);

} // namespace Core::Nx2Debug
