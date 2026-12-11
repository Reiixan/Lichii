// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// What the settings need of FlyHigh frame generation without its library's header: where its
// model lives and which files it is.

#pragma once

#include <array>
#include <filesystem>
#include <string_view>

#include "common/common_types.h"

namespace VideoCore::FrameGen {

/// The model, downloaded on request from the engine's repository at a pinned release.
namespace FlyHighModel {
inline constexpr std::string_view DOWNLOAD_HOST = "https://raw.githubusercontent.com";
/// flyhigh-engine at tag v0.15.3.
inline constexpr std::string_view DOWNLOAD_PATH =
    "/getflyhigh/flyhigh-engine/5e61fa02c074ccef41e3c9904bca756b3429a68f/models/";
inline constexpr std::string_view RELEASE_PAGE =
    "https://github.com/getflyhigh/flyhigh-engine/tree/v0.15.3/models";
inline constexpr std::string_view LICENSE_FILE = "WEIGHTS_LICENSE.md";

struct File {
    std::string_view name;
    u64 size;
    std::string_view sha256; ///< Lower-case hex.
};

inline constexpr std::array FILES{
    File{"graph.json", 14642, "5d367b59abf2a086c8529b3c8b7ba3990e11189a4b2150b362c4597c75d87d12"},
    File{"flyhighfg.json", 7412,
         "c236ae13b2f1fe5d405d8c7c1bccfa09420585a115de0bbbcac16386053ab848"},
    File{"flyhighfg.bin", 1551622,
         "7580818cad626fb862fbb16f883fd20f9fc1abaa36b866d182f2e70085738de6"},
};
} // namespace FlyHighModel

/// Where the model files (graph.json, flyhighfg.json, flyhighfg.bin) are kept.
[[nodiscard]] std::filesystem::path FlyHighModelDir();

/// Where the engine keeps its kernel timings, measured once per GPU, driver and frame size.
[[nodiscard]] std::filesystem::path FlyHighTuneDir();

/// Whether every model file is in FlyHighModelDir() with its pinned size (not hashed).
[[nodiscard]] bool FlyHighModelInstalled();

/// Whether the library beside the executable loads and has everything this Lichii calls.
[[nodiscard]] bool FlyHighLibraryPresent();

} // namespace VideoCore::FrameGen
