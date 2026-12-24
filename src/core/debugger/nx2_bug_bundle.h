// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/common_types.h"

namespace Core {
class System;
}

namespace Core::Nx2Debug {

/// Keeps a text record of the previous session when its log ends in a crash or a lost GPU, in
/// <log dir>/crash-records. Call it once at startup, after the logs were rotated.
void KeepCrashRecord();

/// A one-press bug report (docs/nx2/bug-bundle.md): one zip with the logs, the system, game and
/// settings report, what every thread and the GPU were doing, a screenshot, a capture of the next
/// frame with the shaders it used, and the last minutes of frame times, kept under a size limit.
/// Capture runs while the game does, stuck or not, or with no game at all; Write uses only what
/// Capture kept, so the game may stop in between.
class BugBundle {
public:
    /// Under Discord's 20 MB limit for free accounts and GitHub's 25 MB attachments.
    static constexpr u64 DEFAULT_SIZE_LIMIT = 19ULL << 20;
    /// For a report that is uploaded: what adds up beyond this is seldom worth the wait.
    static constexpr u64 UPLOAD_SIZE_LIMIT = 100ULL << 20;

    struct Options {
        /// "ui" (Help menu or hotkey) or "debug_server"
        std::string trigger;
        /// Where the zip goes; DefaultDirectory() when empty
        std::filesystem::path directory;
        u64 size_limit{DEFAULT_SIZE_LIMIT};
        std::chrono::seconds capture_timeout{90};
        /// How long the frame capture waits for a first frame from a game that shows none
        std::chrono::seconds first_frame_timeout{15};
        /// Gets the screenshot's PNG, empty when there is none, as soon as Capture has it. Called
        /// on Capture's thread.
        std::function<void(const std::vector<u8>&)> on_screenshot;
    };

    struct Result {
        std::filesystem::path path;
        u64 bytes{};
        /// What was left out to fit, one line each
        std::vector<std::string> dropped;
        /// Why the frame capture is missing, empty when it is in the zip
        std::string frame_error;
        /// bundle.json
        nlohmann::json manifest;
    };

    BugBundle(System& system, Options options);
    ~BugBundle();

    BugBundle(const BugBundle&) = delete;
    BugBundle& operator=(const BugBundle&) = delete;

    /// Takes the screenshot and the frame capture and collects the report. Blocks until the
    /// capture is written, the capture timeout passes or stop is set. Every part has its own time
    /// limit. Call it from a thread that does not present frames.
    void Capture(const std::atomic<bool>& stop);

    /// Writes the zip; description is the player's text. Throws std::runtime_error. A second call
    /// with another size limit writes the report again.
    [[nodiscard]] Result Write(std::string_view description, std::optional<u64> size_limit = {});

    /// <log dir>/bug-reports
    [[nodiscard]] static std::filesystem::path DefaultDirectory();

private:
    System& system;
    Options options;
    std::filesystem::path work;
    std::string file_name;
    nlohmann::json report;
    nlohmann::json system_report;
    nlohmann::json mods;
    nlohmann::json frame_times;
    nlohmann::json activity;
    nlohmann::json frame_history;
    nlohmann::json memory;
    nlohmann::json incomplete = nlohmann::json::array();
    std::string events;
    std::string host_threads;
    std::string guest_threads;
    std::string settings;
    std::vector<u8> screenshot;
    std::string screenshot_error;
    std::string frame_error;
};

} // namespace Core::Nx2Debug
