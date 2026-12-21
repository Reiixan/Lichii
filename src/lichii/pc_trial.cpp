// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdlib>
#include <QMenu>
#include "lichii/pc_trial.h"

#ifdef __linux__
#include <algorithm>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <vector>
#include <QApplication>
#include <QDialog>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <fcntl.h>
#include <fmt/format.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include "common/fs/fs_paths.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scm_rev.h"
#include "common/settings.h"
#include "qt_common/config/uisettings.h"

namespace {

using Common::FS::EdenPath;
namespace fs = std::filesystem;

struct Directory {
    EdenPath id;
    const char* name;
    const char* relative;
};

constexpr Directory directories[] = {
    {EdenPath::EdenDir, "EdenDir", ""},
    {EdenPath::AmiiboDir, "AmiiboDir", AMIIBO_DIR},
    {EdenPath::CacheDir, "CacheDir", CACHE_DIR},
    {EdenPath::ConfigDir, "ConfigDir", CONFIG_DIR},
    {EdenPath::CrashDumpsDir, "CrashDumpsDir", CRASH_DUMPS_DIR},
    {EdenPath::DumpDir, "DumpDir", DUMP_DIR},
    {EdenPath::KeysDir, "KeysDir", KEYS_DIR},
    {EdenPath::LoadDir, "LoadDir", LOAD_DIR},
    {EdenPath::LogDir, "LogDir", LOG_DIR},
    {EdenPath::LosslessDir, "LosslessDir", LOSSLESS_DIR},
    {EdenPath::NANDDir, "NANDDir", NAND_DIR},
    {EdenPath::PlayTimeDir, "PlayTimeDir", PLAY_TIME_DIR},
    {EdenPath::PostPresetDir, "PostPresetDir", POST_PRESET_DIR},
    {EdenPath::PostShaderDir, "PostShaderDir", POST_SHADER_DIR},
    {EdenPath::SaveDir, "SaveDir", NAND_DIR},
    {EdenPath::ScreenshotsDir, "ScreenshotsDir", SCREENSHOTS_DIR},
    {EdenPath::SDMCDir, "SDMCDir", SDMC_DIR},
    {EdenPath::ShaderDir, "ShaderDir", CACHE_DIR "/" SHADER_DIR},
    {EdenPath::TASDir, "TASDir", TAS_DIR},
    {EdenPath::IconsDir, "IconsDir", ICONS_DIR},
    {EdenPath::StreamlineDir, "StreamlineDir", STREAMLINE_DIR},
    {EdenPath::FidelityFxDir, "FidelityFxDir", FIDELITYFX_DIR},
    {EdenPath::FlyHighDir, "FlyHighDir", FLYHIGH_DIR},
};

bool ReadOnly(const char* path) {
    struct statvfs info{};
    return statvfs(path, &info) == 0 && (info.f_flag & ST_RDONLY) != 0;
}

bool GuestStorageIdle() {
    std::error_code ec;
    for (fs::directory_iterator it{"/proc/self/fd", ec}, end; it != end && !ec; it.increment(ec)) {
        const auto path = fs::read_symlink(it->path(), ec);
        if (ec == std::errc::no_such_file_or_directory) {
            ec.clear();
            continue;
        }
        if (ec) {
            return false;
        }
        if (path.native().starts_with("/trial/user/nand/") ||
            path.native().starts_with("/trial/user/sdmc/") ||
            path.native().starts_with("/trial/user/load/")) {
            const int flags = fcntl(std::atoi(it->path().filename().c_str()), F_GETFL);
            if (flags == -1 || (flags & O_ACCMODE) != O_RDONLY) {
                return false;
            }
        }
    }
    return !ec;
}

bool EnvEquals(const char* name, std::string_view expected) {
    const char* value = std::getenv(name);
    return value && value == expected;
}

using Snapshot = std::vector<std::pair<bool, std::string>>;
std::optional<Snapshot> approved_settings;

Snapshot OperationalSettings() {
    const auto& settings = Settings::values;
    Snapshot snapshot;
    for (const auto& [category, entries] : settings.linkage.by_category) {
        if (category == Settings::Category::WebService || category == Settings::Category::Network) {
            continue;
        }
        for (const auto* entry : entries) {
            if (entry == &settings.memory_layout_mode) {
                snapshot.emplace_back(true, entry->ToStringGlobal());
            } else {
                snapshot.emplace_back(entry->UsingGlobal(), entry->ToString());
            }
        }
    }
    return snapshot;
}

bool SettingsMatch(bool running = false) {
    const auto& ui = UISettings::values;
    const auto& settings = Settings::values;
    const auto build = ui.last_seen_release.GetValue();
    const auto& layout = settings.memory_layout_mode;
    const bool valid_layout = running && Settings::CurrentProgramIsSwitch2()
                                  ? layout.GetValue() == Settings::MemoryLayout::Memory_12Gb
                                  : layout.UsingGlobal();
    return valid_layout && build && fmt::format("build-{}", build) == Common::g_build_release_tag &&
           !ui.first_start.GetValue() && !ui.check_for_updates.GetValue() &&
           ui.gui_hide_backend_warning.GetValue() && !ui.gui_force_x11.GetValue() &&
           !ui.enable_gamemode.GetValue() && !ui.enable_discord_presence.GetValue() &&
           settings.airplane_mode.GetValue() && !settings.nextendo_enabled.GetValue() &&
           settings.external_content_dirs.empty() && ui.roms_path.empty() &&
           std::ranges::all_of(ui.game_dirs,
                               [](const auto& dir) {
                                   return dir.path == "SDMC" || dir.path == "UserNAND" ||
                                          dir.path == "SysNAND";
                               }) &&
           settings.use_disk_shader_cache.UsingGlobal() &&
           settings.use_disk_shader_cache.GetValue() &&
           settings.use_vulkan_driver_pipeline_cache.UsingGlobal() &&
           settings.use_vulkan_driver_pipeline_cache.GetValue() &&
           settings.vertex_input_dynamic_state.UsingGlobal() &&
           settings.vertex_input_dynamic_state.GetValue();
}

QJsonObject ResolvedPaths() {
    QJsonObject paths;
    const fs::path root{"/trial/user"};
    for (const auto& [id, name, relative] : directories) {
        const auto& path = Common::FS::GetEdenPath(id);
        const auto expected = *relative ? root / relative : root;
        std::error_code ec;
        if (path != expected || fs::canonical(path, ec) != expected ||
            !fs::is_directory(path, ec)) {
            return {};
        }
        paths.insert(QString::fromLatin1(name), QString::fromStdString(path.string()));
    }
    return paths;
}

bool Verify(PcTrial::Stage stage, std::string_view requested, std::string_view filename,
            u64 title) {
    const bool startup = stage == PcTrial::Stage::Global;
    const auto& recent = UISettings::values.recent_files;
    if (startup && !recent.empty()) {
        return false;
    }
    if (!startup &&
        (filename != "/game/title.nup" || !ReadOnly("/game/title.nup") ||
         recent != QStringList{QStringLiteral("/game/title.nup")} || requested == "preflight")) {
        return false;
    }
    if (stage == PcTrial::Stage::PerGame &&
        (!title || requested != fmt::format("{:016X}", title))) {
        return false;
    }
    std::error_code ec;
    if (!Common::FS::IsPortableMode() || fs::current_path(ec) != "/trial" ||
        fs::read_symlink("/proc/self/exe", ec) != "/package/usr/bin/lichii" ||
        !ReadOnly("/package/usr/bin/lichii") || !ReadOnly("/trial/user/keys") ||
        !EnvEquals("HOME", "/trial/home") || !EnvEquals("XDG_DATA_HOME", "/trial/data") ||
        !EnvEquals("XDG_CONFIG_HOME", "/trial/config") ||
        !EnvEquals("XDG_CACHE_HOME", "/trial/cache") ||
        !EnvEquals("XDG_RUNTIME_DIR", "/trial/runtime") ||
        !EnvEquals("__GL_SHADER_DISK_CACHE_PATH", "/trial/driver") ||
        !EnvEquals("__GL_SHADER_DISK_CACHE_SIZE", "10737418240") ||
        !EnvEquals("EDEN_NX2_SPLIT", "2") || !EnvEquals("EDEN_NX2_FENCE_BATCH", "1") ||
        std::getenv("APPIMAGE") || fs::exists("/trial/config/lichii/nx2_switches.txt", ec) || ec ||
        !SettingsMatch()) {
        return false;
    }
    const auto paths = ResolvedPaths();
    if (paths.isEmpty() ||
        (stage == PcTrial::Stage::BeforeLoad && approved_settings != OperationalSettings())) {
        return false;
    }
    const auto data = QJsonDocument(paths).toJson(QJsonDocument::Compact);
    QFile record{QStringLiteral("/trial/user/log/paths-%1.json").arg(static_cast<int>(stage))};
    if (!record.open(QIODevice::WriteOnly | QIODevice::NewOnly) ||
        record.write(data) != data.size() || !record.flush()) {
        return false;
    }
    if (stage == PcTrial::Stage::PerGame) {
        approved_settings = OperationalSettings();
    }
    return true;
}

} // namespace
#endif

bool PcTrial::SettingsLocked() {
    return std::getenv("LICHII_PC_TRIAL") != nullptr;
}

void PcTrial::LockSettingsMenu(QMenu& menu) {
    if (SettingsLocked()) {
        menu.setEnabled(false);
        for (auto* action : menu.actions()) {
            action->setEnabled(false);
        }
    }
}

bool PcTrial::Check(Stage stage, std::string_view filename, u64 title) {
    const char* requested = std::getenv("LICHII_PC_TRIAL");
    if (!requested) {
        return true;
    }
#ifdef __linux__
    if (Verify(stage, requested, filename, title)) {
        return true;
    }
    LOG_ERROR(Frontend, "PC trial refused at stage {}", static_cast<int>(stage));
#else
    static_cast<void>(stage);
    static_cast<void>(filename);
    static_cast<void>(title);
#endif
    return false;
}

std::optional<bool> PcTrial::SupervisedClose(u64 title) {
#ifdef __linux__
    const char* channel = std::getenv("LICHII_PC_CLOSE_FD");
    if (!channel || !SettingsLocked()) {
        return std::nullopt;
    }
    const auto fd = QByteArray(channel).toInt();
    struct stat info{};
    const int flags = fcntl(fd, F_GETFL);
    if (fd < 3 || flags == -1 || !(flags & O_NONBLOCK) || fstat(fd, &info) != 0 ||
        !S_ISFIFO(info.st_mode)) {
        return false;
    }
    char message[96];
    const auto length = read(fd, message, sizeof(message));
    if (length == 0 || (length < 0 && errno == EAGAIN)) {
        return std::nullopt;
    }
    const auto prefix = fmt::format("{}:{:016X}:", getpid(), title);
    if (length < 0 || !std::string_view{message, static_cast<size_t>(length)}.starts_with(prefix)) {
        return false;
    }
    s64 issued{};
    const auto [last, error] = std::from_chars(message + prefix.size(), message + length, issued);
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
    if (error != std::errc{} || last != message + length || issued > now || issued < now - 5000 ||
        !title || !EnvEquals("LICHII_PC_TRIAL", fmt::format("{:016X}", title)) ||
        !ReadOnly("/game/title.nup") || !ReadOnly("/trial/user/keys") ||
        !SettingsMatch(true) || approved_settings != OperationalSettings() ||
        !QFile::exists(QStringLiteral("/trial/user/log/paths-2.json")) || ResolvedPaths().isEmpty() ||
        QApplication::activeModalWidget() || QApplication::activePopupWidget() ||
        std::ranges::any_of(
            QApplication::topLevelWidgets(),
            [](const QWidget* widget) {
                return widget->isVisible() && qobject_cast<const QDialog*>(widget);
            }) ||
        !GuestStorageIdle()) {
        return false;
    }
    return true;
#else
    static_cast<void>(title);
    return std::nullopt;
#endif
}
