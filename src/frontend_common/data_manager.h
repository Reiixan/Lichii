// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"
#include <filesystem>
#include <functional>
#include <string>

namespace FrontendCommon::DataManager {

enum class DataDir { Saves, UserNand, SysNand, Mods, Shaders };

const std::filesystem::path GetDataDir(DataDir dir, const std::string &user_id = "");
const std::string GetDataDirString(DataDir dir, const std::string &user_id = "");

struct AtomicReplaceResult {
    bool succeeded{};
    std::filesystem::path retained_backup_dir;
};

u64 ClearDir(DataDir dir, const std::string &user_id = "");
AtomicReplaceResult AtomicReplaceDataDirWithStatus(
    DataDir dir, const std::string& user_id,
    const std::function<bool(const std::filesystem::path& staging_dir)>& populate_staging);
bool AtomicReplaceDataDir(
    DataDir dir, const std::string& user_id,
    const std::function<bool(const std::filesystem::path& staging_dir)>& populate_staging);
std::string ReadableBytesSize(u64 size) noexcept;

u64 DataDirSize(DataDir dir);

}; // namespace FrontendCommon::DataManager
