// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

/// Moves Lichii's settings to another install through one file: the global settings (controls and
/// hotkeys included), every game's own settings, the input profiles and nx2_switches.txt. Saves,
/// keys, firmware, NAND, shader caches, logs and sign-ins stay behind.
namespace FrontendCommon::SettingsTransfer {

/// The newest settings file format this build reads, and the one it writes.
inline constexpr int FormatVersion = 1;

/// The settings file's extension, without the dot.
inline constexpr char Extension[] = "lichii-settings";

/// Files by their path relative to the config directory, with '/' separators: qt-config.ini,
/// custom/<game>.ini and input/<profile>.ini; and nx2_switches.txt, the user's one that
/// LoadNx2Switches (lichii/nx2_switches.h) reads from %APPDATA%\lichii or ~/.config/lichii. The
/// copies beside the executable or the AppImage belong to that build and stay out.
using Files = std::map<std::string, std::string>;

/// Where a settings file comes from. The directories are the source install's, with '/'
/// separators, so paths inside them can be moved to this install's directories on import.
struct Manifest {
    int format_version = FormatVersion;
    std::string build;
    std::string revision;
    std::string os;
    std::string created;
    std::string data_dir;
    std::string config_dir;
    std::string cache_dir;
};

struct Bundle {
    Manifest manifest;
    Files files;
};

/// The settings of this install, from the config directory, as an export writes them: without
/// tokens, passwords and API keys. Nullopt when one of the files can't be read.
[[nodiscard]] std::optional<Bundle> Collect();

/// The entries of the settings file: Files plus manifest.ini.
[[nodiscard]] Files Pack(const Bundle& bundle);

enum class OpenError {
    None,
    /// No manifest: not a settings file, or a damaged one.
    NotSettingsFile,
    /// Written by a newer Lichii in a format this build does not read.
    NewerFormat,
};

struct Opened {
    std::optional<Bundle> bundle;
    OpenError error = OpenError::None;
    /// The file's format version and build, also when it is refused.
    Manifest manifest;
};

/// Reads the entries of a settings file. Entries other than the settings files are left out.
[[nodiscard]] Opened Unpack(const Files& entries);

/// A host path in an imported setting that this machine does not have.
struct PathChange {
    std::string file;
    /// The section and the key, joined by '/'.
    std::string key;
    std::string from;
    /// The path the setting uses here: this install's equivalent of a moved path, this install's
    /// own value of a dropped setting, or empty when the setting goes back to its default.
    std::string to;
};

struct ImportPlan {
    /// What the import writes, paths already changed.
    Files files;
    /// Paths inside the source install's data, config or cache directory, moved to this install's.
    std::vector<PathChange> moved;
    /// Paths that exist neither here nor in the source install's directories: the global setting
    /// keeps this install's value, or goes back to its default when it has none; a game or
    /// content folder is removed from its list.
    std::vector<PathChange> dropped;
    bool global = false;
    bool switches = false;
    int games = 0;
    /// Games in the file that have their own settings here already; theirs are replaced.
    int games_replaced = 0;
    int input_profiles = 0;
};

/// What importing the bundle would write here, without writing anything. The global settings keep
/// this install's tokens, passwords and API keys.
[[nodiscard]] ImportPlan Plan(const Bundle& bundle);

/// Keeps a copy of the current settings (see RestoreBackup), then writes the plan's files. Games
/// and input profiles the file does not carry keep their settings. Returns false, with the
/// settings as they were, when a current file can't be copied or a write fails.
bool Apply(const ImportPlan& plan);

/// Whether a copy from before the last import exists.
[[nodiscard]] bool HasBackup();

/// Puts back the settings from before the last import, exactly as they were (games the import
/// added lose their settings again), and removes the copy. Nothing changes when the copy or the
/// current files can't be read.
bool RestoreBackup();

} // namespace FrontendCommon::SettingsTransfer
