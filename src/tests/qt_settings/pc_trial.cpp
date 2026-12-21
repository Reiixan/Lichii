// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <QApplication>
#include <QDialog>
#include <QFile>
#include <QMenu>
#include <fcntl.h>
#include <fmt/format.h>
#include <unistd.h>
#include "common/fs/path_util.h"
#include "common/settings.h"
#include "lichii/nx2_switches.h"
#include "lichii/pc_trial.h"
#include "qt_common/config/qt_config.h"
#include "qt_common/config/uisettings.h"

bool TestQuickControls(bool locked) {
    QMenu controls;
    QMenu shared;
    int changes = 0;
    auto* action = controls.addAction(QStringLiteral("Toggle"), [&] { ++changes; });
    shared.addAction(action);
    PcTrial::LockSettingsMenu(controls);
    shared.actions().first()->trigger();
    return controls.isEnabled() == !locked && action->isEnabled() == !locked &&
           changes == (locked ? 0 : 1);
}

bool TestClose() {
    int ends[2];
    if (pipe2(ends, O_NONBLOCK | O_CLOEXEC) != 0 ||
        !qputenv("LICHII_PC_CLOSE_FD", QByteArray::number(ends[0]))) {
        return false;
    }
    const auto request = [&](int pid, s64 delay) {
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count();
        const auto message = fmt::format("{}:0000000000000001:{}", pid, now - delay);
        return write(ends[1], message.data(), message.size()) ==
               static_cast<ssize_t>(message.size());
    };
    if (PcTrial::SupervisedClose(1).has_value() || !request(getpid(), 0) ||
        PcTrial::SupervisedClose(2) != false || !request(getpid() + 1, 0) ||
        PcTrial::SupervisedClose(1) != false || !request(getpid(), 6000) ||
        PcTrial::SupervisedClose(1) != false) {
        return false;
    }
    QDialog other;
    other.setModal(true);
    other.show();
    if (!request(getpid(), 0) || PcTrial::SupervisedClose(1) != false) {
        return false;
    }
    other.hide();
    const auto rejects_change = [&](auto& setting, auto value) {
        const auto original = setting.GetValue();
        setting.SetValue(value);
        const bool rejected = original != setting.GetValue() && request(getpid(), 0) &&
                              PcTrial::SupervisedClose(1) == false;
        setting.SetValue(original);
        return rejected;
    };
    auto& settings = Settings::values;
    if (!rejects_change(settings.gpu_accuracy, Settings::GpuAccuracy::High) ||
        !rejects_change(settings.use_docked_mode, Settings::ConsoleMode::Docked) ||
        !rejects_change(settings.current_speed_mode, Settings::SpeedMode::Turbo) ||
        !rejects_change(settings.volume, u8{37}) ||
        !rejects_change(settings.frame_gen, true) ||
        !rejects_change(settings.post_shader_enabled, !settings.post_shader_enabled.GetValue()) ||
        !rejects_change(settings.vertex_input_dynamic_state, false) ||
        !rejects_change(UISettings::values.check_for_updates, true)) {
        return false;
    }
    Settings::SetCurrentProgramIsSwitch2(true);
    settings.memory_layout_mode.SetGlobal(false);
    settings.memory_layout_mode.SetValue(Settings::MemoryLayout::Memory_12Gb);
    if (!rejects_change(settings.memory_layout_mode, Settings::MemoryLayout::Memory_4Gb)) {
        return false;
    }
    for (const auto& name :
         {"/trial/user/nand/write", "/trial/user/sdmc/write", "/trial/user/load/write"}) {
        QFile writing{QString::fromLatin1(name)};
        if (!writing.open(QIODevice::WriteOnly | QIODevice::NewOnly) || !request(getpid(), 0) ||
            PcTrial::SupervisedClose(1) != false) {
            return false;
        }
    }
    using namespace Common::FS;
    for (const auto path : {EdenPath::DumpDir, EdenPath::TASDir, EdenPath::ScreenshotsDir}) {
        const auto expected = GetEdenPath(path);
        for (const auto* redirect : {"/protected", "/trial/user/cache"}) {
            SetEdenPath(path, redirect);
            if (GetEdenPath(path) != redirect || !request(getpid(), 0) ||
                PcTrial::SupervisedClose(1) != false) {
                return false;
            }
            SetEdenPath(path, expected);
        }
    }
    QFile cache{QStringLiteral("/trial/user/cache/writable")};
    if (!cache.open(QIODevice::WriteOnly | QIODevice::NewOnly) || !request(getpid(), 0) ||
        PcTrial::SupervisedClose(1) != true || PcTrial::SupervisedClose(1).has_value()) {
        return false;
    }
    close(ends[0]);
    close(ends[1]);
    qunsetenv("LICHII_PC_CLOSE_FD");
    return !PcTrial::SupervisedClose(1).has_value() && qunsetenv("LICHII_PC_TRIAL") &&
           !PcTrial::SettingsLocked() && PcTrial::Check(PcTrial::Stage::BeforeLoad) &&
           !PcTrial::SupervisedClose(1).has_value();
}

int main(int argc, char* argv[]) {
    if (qgetenv("LICHII_PC_TRIAL") != "0000000000000001" ||
        qgetenv("LICHII_TEST_FIXTURE") != "pc-trial-synthetic-v1") {
        return 1;
    }
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app{argc, argv};
    if (!PcTrial::SettingsLocked() || !TestQuickControls(true) || !qunsetenv("LICHII_PC_TRIAL") ||
        !TestQuickControls(false) ||
        PcTrial::SettingsLocked() || !PcTrial::Check(PcTrial::Stage::Global) ||
        !qputenv("LICHII_PC_TRIAL", "0000000000000001")) {
        return 8;
    }
    LoadNx2Switches(argv[0]);
    Common::FS::CreateEdenPaths();
    QtConfig global;
    if (!PcTrial::Check(PcTrial::Stage::Global)) {
        return 2;
    }
    const auto& values = Settings::values;
    if (values.scaling_filter.GetValue() != Settings::ScalingFilter::Fsr3 ||
        values.gpu_accuracy.GetValue() != Settings::GpuAccuracy::Low ||
        values.nvdec_emulation.GetValue() != Settings::NvdecEmulation::Gpu ||
        !values.async_presentation.GetValue() || !values.use_asynchronous_shaders.GetValue() ||
        values.device_name.GetValue() != "Lichii" || values.eden_username.GetValue() != "Lichii") {
        return 6;
    }
    UISettings::values.recent_files.prepend(QStringLiteral("/game/title.nup"));
    QtConfig per_game{"0000000000000001", Config::ConfigType::PerGameConfig};
    if (PcTrial::Check(PcTrial::Stage::PerGame, "/game/title.nup", 2) ||
        !PcTrial::Check(PcTrial::Stage::PerGame, "/game/title.nup", 1)) {
        return 3;
    }
    Common::FS::SetEdenPath(Common::FS::EdenPath::ScreenshotsDir, "/protected");
    if (PcTrial::Check(PcTrial::Stage::BeforeLoad, "/game/title.nup")) {
        return 4;
    }
    Common::FS::SetEdenPath(Common::FS::EdenPath::ScreenshotsDir, "/trial/user/screenshots");
    Settings::values.gpu_accuracy.SetValue(Settings::GpuAccuracy::High);
    if (PcTrial::Check(PcTrial::Stage::BeforeLoad, "/game/title.nup")) {
        return 9;
    }
    Settings::values.gpu_accuracy.SetValue(Settings::GpuAccuracy::Low);
    if (!PcTrial::Check(PcTrial::Stage::BeforeLoad, "/game/title.nup")) {
        return 5;
    }
    return TestClose() ? 0 : 7;
}
