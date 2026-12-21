// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <random>
#include "data_manager.h"
#include "common/assert.h"
#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include <fmt/format.h>

namespace FrontendCommon::DataManager {

namespace fs = std::filesystem;

namespace {

bool RemoveDisposableDir(const fs::path& dir) {
    std::error_code ec;
    const auto st = fs::symlink_status(dir, ec);
    if (st.type() == fs::file_type::not_found) {
        return true;
    }

    fs::remove_all(dir, ec);
    if (!ec) {
        return true;
    }

    if (fs::is_directory(st)) {
        std::error_code perm_ec;
        fs::permissions(dir, fs::perms::owner_all,
                        fs::perm_options::add | fs::perm_options::nofollow, perm_ec);

        std::error_code iter_ec;
        fs::recursive_directory_iterator it(
            dir, fs::directory_options::skip_permission_denied, iter_ec);
        const fs::recursive_directory_iterator end;
        while (!iter_ec && it != end) {
            const fs::directory_entry& entry = *it;
            std::error_code type_ec;
            const auto entry_st = entry.symlink_status(type_ec);
            if (!type_ec && !fs::is_symlink(entry_st)) {
                if (fs::is_directory(entry_st)) {
                    fs::permissions(entry.path(), fs::perms::owner_all,
                                    fs::perm_options::add | fs::perm_options::nofollow, perm_ec);
                }
#ifdef _WIN32
                else if (fs::is_regular_file(entry_st)) {
                    std::error_code link_ec;
                    const auto links = fs::hard_link_count(entry.path(), link_ec);
                    if (!link_ec && links == 1) {
                        fs::permissions(entry.path(), fs::perms::owner_write,
                                        fs::perm_options::add | fs::perm_options::nofollow, perm_ec);
                    }
                }
#endif
            }
            it.increment(iter_ec);
        }

        ec.clear();
        fs::remove_all(dir, ec);
        if (!ec) {
            return true;
        }
    }

    LOG_WARNING(Frontend, "Failed to remove temporary import directory '{}': {}",
                Common::FS::PathToUTF8String(dir), ec.message());
    return false;
}

fs::path ResolveImportTarget(const fs::path& raw_path) {
    const auto is_root_or_empty = [](const fs::path& p) {
        return p.empty() || p == p.root_path() || p == p.parent_path();
    };
    if (is_root_or_empty(raw_path)) {
        return {};
    }
    fs::path path = Common::FS::RemoveTrailingSeparators(raw_path);
    while (!is_root_or_empty(path) && path.filename() == ".") {
        const fs::path parent = path.parent_path();
        if (is_root_or_empty(parent)) {
            return {};
        }
        path = Common::FS::RemoveTrailingSeparators(parent);
    }
    if (is_root_or_empty(path)) {
        return {};
    }
    std::error_code ec;
    if (path.filename() == "..") {
        path = fs::weakly_canonical(path, ec);
        if (ec || is_root_or_empty(path)) {
            return {};
        }
        path = Common::FS::RemoveTrailingSeparators(path);
    } else if (path.has_parent_path()) {
        const fs::path filename = path.filename();
        const fs::path resolved_parent = fs::weakly_canonical(path.parent_path(), ec);
        if (ec || resolved_parent.empty()) {
            return {};
        }
        path = resolved_parent / filename;
    }
    if (is_root_or_empty(path) || !path.has_filename() || path.filename() == "." ||
        path.filename() == "..") {
        return {};
    }
    return path;
}

} // namespace

const fs::path GetDataDir(DataDir dir, const std::string &user_id)
{
    const fs::path nand_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir);
    const fs::path save_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir);

    switch (dir) {
    case DataDir::Saves:
        return (save_dir / "user" / "save" / "0000000000000000" / user_id).string();
    case DataDir::UserNand:
        return (nand_dir / "user" / "Contents" / "registered").string();
    case DataDir::SysNand:
        // NB: do NOT delete save
        // that contains profile data and other stuff
        return (nand_dir / "system" / "Contents" / "registered").string();
    case DataDir::Mods:
        return Common::FS::GetEdenPathString(Common::FS::EdenPath::LoadDir);
    case DataDir::Shaders:
        return Common::FS::GetEdenPathString(Common::FS::EdenPath::ShaderDir);
    default:
        UNIMPLEMENTED();
    }

    return "";
}

const std::string GetDataDirString(DataDir dir, const std::string &user_id)
{
    auto dirString = GetDataDir(dir, user_id).string();
    std::filesystem::create_directories(dirString);
    return dirString;
}

u64 ClearDir(DataDir dir, const std::string &user_id)
{
    fs::path data_dir = GetDataDir(dir, user_id);
    std::error_code ec;
    u64 result = fs::remove_all(data_dir, ec);
    // mkpath at the end just so it actually exists
    fs::create_directories(data_dir, ec);
    return result;
}

AtomicReplaceResult AtomicReplaceDataDirWithStatus(
    DataDir dir, const std::string& user_id,
    const std::function<bool(const std::filesystem::path& staging_dir)>& populate_staging) {
    AtomicReplaceResult result{};
    if (!populate_staging) {
        return result;
    }

    const fs::path target_dir = ResolveImportTarget(GetDataDir(dir, user_id));
    if (target_dir.empty()) {
        return result;
    }

    const fs::path parent_dir = target_dir.parent_path();
    std::error_code ec;
    fs::create_directories(parent_dir, ec);
    if (ec) {
        return result;
    }

    std::random_device rd;
    const u64 suffix = (static_cast<u64>(rd()) << 32) ^ static_cast<u64>(rd());
    const fs::path staging_dir =
        parent_dir / Common::FS::ToU8String(fmt::format(".lichii_import_staging_{:016x}", suffix));
    const fs::path backup_dir =
        parent_dir / Common::FS::ToU8String(fmt::format(".lichii_import_backup_{:016x}", suffix));

    fs::create_directories(staging_dir, ec);
    if (ec) {
        return result;
    }

    bool populated = false;
    try {
        populated = populate_staging(staging_dir);
    } catch (...) {
        populated = false;
    }
    if (!populated) {
        RemoveDisposableDir(staging_dir);
        return result;
    }

    const auto st = fs::symlink_status(target_dir, ec);
    if (ec && st.type() != fs::file_type::not_found) {
        RemoveDisposableDir(staging_dir);
        return result;
    }
    const bool had_target = st.type() != fs::file_type::not_found;

    if (had_target) {
        fs::rename(target_dir, backup_dir, ec);
        if (ec) {
            RemoveDisposableDir(staging_dir);
            return result;
        }
    }

    ec.clear();
    fs::rename(staging_dir, target_dir, ec);
    if (ec) {
        if (had_target) {
            std::error_code restore_ec;
            fs::rename(backup_dir, target_dir, restore_ec);
            if (restore_ec) {
                LOG_ERROR(Frontend,
                          "Failed to restore previous data directory '{}' from backup '{}': {}",
                          Common::FS::PathToUTF8String(target_dir),
                          Common::FS::PathToUTF8String(backup_dir), restore_ec.message());
                result.retained_backup_dir = backup_dir;
            }
        }
        RemoveDisposableDir(staging_dir);
        return result;
    }

    result.succeeded = true;
    if (had_target && !RemoveDisposableDir(backup_dir)) {
        result.retained_backup_dir = backup_dir;
    }

    return result;
}

bool AtomicReplaceDataDir(
    DataDir dir, const std::string& user_id,
    const std::function<bool(const std::filesystem::path& staging_dir)>& populate_staging) {
    return AtomicReplaceDataDirWithStatus(dir, user_id, populate_staging).succeeded;
}

std::string ReadableBytesSize(u64 size) noexcept {
    std::array<std::string_view, 6> const units{"B", "KB", "MB", "GB", "TB", "PB"};
    u64 const base = 1000;
    if (size == 0)
        return "0 B";
    auto const digit_groups = std::min<u64>(u64(std::log10(size) / std::log10(base)), u64(units.size()));
    return fmt::format("{:.1f} {}", size / std::pow(base, digit_groups), units[digit_groups]);
}

u64 DataDirSize(DataDir dir)
{
    fs::path data_dir = GetDataDir(dir);
    u64 size = 0;

    if (!fs::exists(data_dir))
        return 0;

    for (const auto &entry : fs::recursive_directory_iterator(data_dir)) {
        if (!entry.is_directory()) {
            size += entry.file_size();
        }
    }

    return size;
}

} // namespace FrontendCommon::DataManager
