// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QFile>
#include <QFontDatabase>
#include <QGlyphRun>
#include <QHBoxLayout>
#include <QHelpEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QRawFont>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalSpy>
#include <QSpinBox>
#include <QTemporaryDir>
#include <QTest>
#include <QTextDocument>
#include <QToolTip>
#include <QVBoxLayout>
#include <SDL3/SDL.h>
#include "common/fs/path_util.h"
#include "common/fs/profile_migration.h"
#include "common/scope_exit.h"
#include <QTextLayout>
#include "common/settings.h"
#include "core/core.h"
#include "frontend_common/profile_import.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "input_common/main.h"
#include "lichii/bug_report_dialog.h"
#include "lichii/bug_report_privacy_dialog.h"
#include "lichii/util/controller_navigation.h"
#include "lichii/configuration/shared_widget.h"
#include "lichii/spotlight/fullscreen_hint.h"
#include "lichii/spotlight/quick_settings.h"
#include "lichii/spotlight/settings_page.h"
#include "qt_common/config/qt_config.h"
#include "qt_common/config/uisettings.h"
#include "lichii/spotlight/theme.h"

namespace {

QAbstractButton* FindButton(QWidget& parent, const QString& text) {
    for (auto* button : parent.findChildren<QAbstractButton*>()) {
        if (button->isVisible() && (button->text() == text || button->accessibleName() == text)) {
            return button;
        }
    }
    return nullptr;
}

class SettingsTests final : public QObject {
    Q_OBJECT

private slots:
    void GamepadNavigation() {
        using namespace Common::FS;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const std::filesystem::path root{temp.path().toStdU16String()};
        const auto nand = GetEdenPath(EdenPath::NANDDir);
        const auto sdmc = GetEdenPath(EdenPath::SDMCDir);
        std::filesystem::create_directories(nand);
        std::filesystem::create_directories(sdmc);
        SetEdenPath(EdenPath::NANDDir, root);
        SetEdenPath(EdenPath::SDMCDir, root);
        SCOPE_EXIT {
            SetEdenPath(EdenPath::NANDDir, nand);
            SetEdenPath(EdenPath::SDMCDir, sdmc);
        };
        const bool old = Settings::values.controller_navigation.GetValue();
        Settings::values.controller_navigation = false;
        InputCommon::InputSubsystem input;
        input.Initialize();
        SCOPE_EXIT {
            input.Shutdown();
            Settings::values.controller_navigation = old;
        };
        Core::System system;
        QTimer pump;
        connect(&pump, &QTimer::timeout, &pump, [&] { input.PumpEvents(); });
        pump.start(16);
        ControllerNavigation nav(system.HIDCore());
        QList<ControllerNavAction> actions;
        connect(&nav, &ControllerNavigation::TriggerAction, &nav,
                [&](ControllerNavAction action) { actions.append(action); });
        nav.SetBigPictureEnabled(true, input);
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.vendor_id = 0x054c;
        desc.product_id = 0x0ce6;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        const auto id = SDL_AttachVirtualJoystick(&desc);
        QVERIFY(id);
        auto* joystick = SDL_OpenJoystick(id);
        SCOPE_EXIT {
            SDL_CloseJoystick(joystick);
            SDL_DetachVirtualJoystick(id);
        };
        QVERIFY(joystick);
        input.PumpEvents();
        const auto tap = [&](SDL_GamepadButton button) {
            QVERIFY(SDL_SetJoystickVirtualButton(joystick, button, true));
            input.PumpEvents();
            QVERIFY(SDL_SetJoystickVirtualButton(joystick, button, false));
            input.PumpEvents();
        };
        tap(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
        QVERIFY(SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTY, -26000));
        input.PumpEvents();
        QVERIFY(SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTY, 0));
        input.PumpEvents();
        tap(SDL_GAMEPAD_BUTTON_START);
        tap(SDL_GAMEPAD_BUTTON_EAST);
        tap(SDL_GAMEPAD_BUTTON_SOUTH);
        tap(SDL_GAMEPAD_BUTTON_GUIDE);
        using A = ControllerNavAction;
        const QList<A> expected{A::Right, A::Up, A::Settings, A::Confirm, A::Back, A::Guide};
        QTRY_COMPARE(actions, expected);
        auto* p1 = system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
        p1->SetNpadStyleIndex(Core::HID::NpadStyleIndex::Fullkey);
        const auto device = input.GetGamepadDevice(id);
        const auto mapping = input.GetButtonMappingForDevice(device);
        p1->SetButtonParam(Settings::NativeButton::A, mapping.at(Settings::NativeButton::A));
        actions.clear();
        tap(SDL_GAMEPAD_BUTTON_EAST);
        QTRY_COMPARE(actions, QList<A>{A::Confirm});
        p1->SetButtonParam(Settings::NativeButton::A, mapping.at(Settings::NativeButton::Y));
        actions.clear();
        tap(SDL_GAMEPAD_BUTTON_WEST);
        tap(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
        tap(SDL_GAMEPAD_BUTTON_SOUTH);
        tap(SDL_GAMEPAD_BUTTON_EAST);
        QTRY_COMPARE(actions, (QList<A>{A::Search, A::Down, A::Back, A::Confirm}));
        p1->SetButtonParam(Settings::NativeButton::A, mapping.at(Settings::NativeButton::A));
        using Core::HID::ControllerInputMode;
        system.HIDCore().SetControllerInputMode(ControllerInputMode::Overlay);
        actions.clear();
        QVERIFY(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, true));
        input.PumpEvents();
        QTRY_COMPARE(actions, QList<A>{A::Confirm});
        QVERIFY(!p1->GetNpadButtons().a.Value());
        system.HIDCore().SetControllerInputMode(ControllerInputMode::BigPictureGameplay);
        QVERIFY(!p1->GetNpadButtons().a.Value());
        QVERIFY(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, false));
        input.PumpEvents();
        QVERIFY(!p1->GetNpadButtons().a.Value());
        actions.clear();
        QVERIFY(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, true));
        input.PumpEvents();
        QTRY_COMPARE(actions, QList<A>{A::Confirm});
        QVERIFY(p1->GetNpadButtons().a.Value());
        QVERIFY(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, false));
        input.PumpEvents();
        system.HIDCore().SetControllerInputMode(ControllerInputMode::Normal);
        nav.SetBigPictureEnabled(false, input);
        tap(SDL_GAMEPAD_BUTTON_START);
        QCoreApplication::processEvents();
        QCOMPARE(actions, QList<A>{A::Confirm});
    }

    void BigPictureDefaults() {
        QVERIFY(!UISettings::values.big_picture_mode.GetDefault());
        const auto& hotkeys = UISettings::default_hotkeys;
        const auto menu = std::ranges::find(hotkeys, "In-game Menu", &UISettings::Shortcut::name);
        QVERIFY(menu != hotkeys.end());
        QCOMPARE(menu->shortcut.keyseq, std::string("Ctrl+G"));
        QVERIFY(menu->shortcut.controller_keyseq.empty());
        const auto toggle =
            std::ranges::find(hotkeys, "Toggle Big Picture Mode", &UISettings::Shortcut::name);
        QVERIFY(toggle != hotkeys.end());
        QVERIFY(toggle->shortcut.keyseq.empty());
        QVERIFY(toggle->shortcut.controller_keyseq.empty());
    }

    void PresetsAndInheritance() {
        Settings::SetConfiguringGlobal(false);
        QWidget source;
        ConfigurationShared::Builder builder(&source, true);
        std::vector<std::function<void(bool)>> apply;
        auto& values = Settings::values;
        auto* fps = builder.BuildWidget(&values.fps_limit, apply);
        auto* scale = builder.BuildWidget(&values.resolution_setup, apply);
        QVERIFY(fps && scale);
        Spotlight::SettingsPage page(nullptr, true);
        const int quick = page.AddQuickCategory();
        Spotlight::AddQuickSettings(&page, quick, &source, &source, &source, false, [] {}, [] {});
        page.SetCategory(quick);
        page.show();
        auto* twice = FindButton(page, QStringLiteral("2×"));
        auto* sixty = FindButton(page, QStringLiteral("60"));
        auto* custom = FindButton(page, QStringLiteral("Custom"));
        QVERIFY(twice && sixty && custom);
        twice->click();
        sixty->click();
        QCOMPARE(scale->combobox->currentData().toUInt(),
                 static_cast<u32>(Settings::ResolutionSetup::Res2X));
        QCOMPARE(fps->spinbox->value(), 60);
        custom->click();
        auto* dialog = page.findChild<QDialog*>();
        QVERIFY(dialog);
        auto* edit = dialog->findChild<QLineEdit*>();
        auto* accept = FindButton(*dialog, QStringLiteral("Apply"));
        QVERIFY(edit && accept);
        edit->setText(QStringLiteral("481"));
        accept->click();
        QVERIFY(dialog->isVisible());
        QCOMPARE(fps->spinbox->value(), 60);
        edit->setText(QStringLiteral("90"));
        accept->click();
        QCOMPARE(fps->spinbox->value(), 90);
        for (const auto& save : apply) {
            save(false);
        }
        QCOMPARE(values.fps_limit.GetValue(), 90U);
        QCOMPARE(values.resolution_setup.GetValue(), Settings::ResolutionSetup::Res2X);
        QCOMPARE(values.fps_limit.GetValue(true), 0U);
        for (auto* reset : page.findChildren<QAbstractButton*>(QStringLiteral("overrideReset"))) {
            reset->click();
        }
        for (const auto& save : apply) {
            save(false);
        }
        QVERIFY(values.fps_limit.UsingGlobal());
        QVERIFY(values.resolution_setup.UsingGlobal());
        Settings::SetConfiguringGlobal(true);
    }

    void UnlimitedSpeedInheritance() {
        auto& values = Settings::values;
        const auto limited = values.use_speed_limit.GetValue(true);
        values.use_speed_limit.SetValue(false);
        Settings::SetConfiguringGlobal(false);
        QWidget source;
        ConfigurationShared::Builder builder(&source, true);
        std::vector<std::function<void(bool)>> apply;
        auto* speed = builder.BuildWidget(&values.speed_limit, apply);
        QVERIFY(speed && speed->checkbox && speed->spinbox);
        auto* control = Spotlight::SettingsPage::BindSetting(speed);
        control->setParent(&source);
        const auto* status = control->findChild<QLabel*>(QStringLiteral("overrideStatus"));
        QVERIFY(status);
        QCOMPARE(status->text(), QStringLiteral("Global · Unlimited"));
        speed->checkbox->click();
        QCOMPARE(status->text(), QStringLiteral("Changed · Global: Unlimited"));
        Settings::SetConfiguringGlobal(true);
        values.use_speed_limit.SetValue(limited);
    }

    void AliasDestinations() {
        Spotlight::SettingsPage page(nullptr, false);
        const int quick = page.AddQuickCategory();
        const int graphics =
            page.AddCategory(QStringLiteral("Graphics"), {}, QStringLiteral("monitor"), Qt::yellow);
        const auto shader_key = QStringLiteral("use_asynchronous_shaders");
        const auto skip_key = QStringLiteral("skip_cpu_inner_invalidation");
        const auto present_key = QStringLiteral("async_presentation");
        page.SetAdvancedSections(
            graphics, {{{}, {}, {shader_key, skip_key}, QStringLiteral("Advanced graphics")},
                       {{}, {}, {present_key}, QStringLiteral("Vulkan")}});
        auto* shader = new QCheckBox;
        auto* invalidation = new QCheckBox;
        auto* presentation = new QCheckBox;
        page.AddAdvancedRow(graphics, shader_key, QStringLiteral("Shader"), {}, shader);
        page.AddAdvancedRow(graphics, skip_key, QStringLiteral("Invalidation"), {}, invalidation);
        page.AddAdvancedRow(graphics, present_key, QStringLiteral("Presentation"), {},
                            presentation);
        page.SetCategory(quick);
        page.show();
        auto* search = page.findChild<QLineEdit*>();
        QVERIFY(search);
        search->setText(QStringLiteral("async"));
        QVERIFY(shader->isVisible() && presentation->isVisible());
        QVERIFY(!invalidation->isVisible());
        search->setText(QStringLiteral("skip CPU inner validation"));
        QVERIFY(!shader->isVisible() && !presentation->isVisible());
        QVERIFY(invalidation->isVisible());
        auto* link =
            FindButton(page, QStringLiteral("Show Invalidation in Graphics › Advanced graphics"));
        QVERIFY(link);
        link->click();
        QVERIFY(search->text().isEmpty());
        QVERIFY(invalidation->isVisible() && shader->isVisible());
        QVERIFY(!presentation->isVisible());
    }

    void ShowLibraryBannerPersistence() {
        QTemporaryDir temp_dir;
        QVERIFY(temp_dir.isValid());
        const std::filesystem::path root{temp_dir.path().toStdU16String()};
        const std::filesystem::path eden_dir = root / "eden";
        const std::filesystem::path config_dir = root / "config";
        QVERIFY(std::filesystem::create_directories(eden_dir));
        QVERIFY(std::filesystem::create_directories(config_dir));

        const auto orig_eden = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir);
        const auto orig_config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
        const bool orig_banner = UISettings::values.show_library_banner.GetValue();
        const bool orig_global = UISettings::values.show_library_banner.UsingGlobal();
        SCOPE_EXIT {
            Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, orig_eden);
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, orig_config);
            UISettings::values.show_library_banner.SetGlobal(orig_global);
            UISettings::values.show_library_banner.SetValue(orig_banner);
        };

        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, eden_dir);
        Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, config_dir);
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());

        UISettings::values.show_library_banner.SetGlobal(true);
        QVERIFY(UISettings::values.show_library_banner.GetValue());

        {
            QtConfig config{"qt-config", Config::ConfigType::GlobalConfig};
            QVERIFY(UISettings::values.show_library_banner.GetValue());
            UISettings::values.show_library_banner.SetValue(false);
            config.SaveAllValues();
        }

        UISettings::values.show_library_banner.SetValue(true);
        {
            QtConfig reloaded{"qt-config", Config::ConfigType::GlobalConfig};
            QCOMPARE(UISettings::values.show_library_banner.GetValue(), false);
            UISettings::values.show_library_banner.SetValue(true);
            reloaded.SaveAllValues();
        }

        UISettings::values.show_library_banner.SetValue(false);
        {
            QtConfig reloaded_true{"qt-config", Config::ConfigType::GlobalConfig};
            QCOMPARE(UISettings::values.show_library_banner.GetValue(), true);
        }
    }

    void ShowConsoleBadgesPersistence() {
        QTemporaryDir temp_dir;
        QVERIFY(temp_dir.isValid());
        const std::filesystem::path root{temp_dir.path().toStdU16String()};
        const auto orig_eden = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir);
        const auto orig_config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
        auto& setting = UISettings::values.show_console_badges;
        const bool orig_badges = setting.GetValue();
        SCOPE_EXIT {
            Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, orig_eden);
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, orig_config);
            setting.SetValue(orig_badges);
        };
        QVERIFY(std::filesystem::create_directories(root / "eden"));
        QVERIFY(std::filesystem::create_directories(root / "config"));
        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, root / "eden");
        Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, root / "config");
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());

        QVERIFY(setting.GetDefault());
        setting.SetValue(false);
        {
            QtConfig config{"qt-config", Config::ConfigType::GlobalConfig};
            QVERIFY(setting.GetValue());
            setting.SetValue(false);
            config.SaveAllValues();
        }
        setting.SetValue(true);
        QtConfig reloaded{"qt-config", Config::ConfigType::GlobalConfig};
        QVERIFY(!setting.GetValue());
    }

    void WindowsChineseFallbackFont() {
#ifndef _WIN32
        QSKIP("Windows Chinese fallback test");
#else
        const QString yahei = QStringLiteral("Microsoft YaHei");
        if (!QFontDatabase::hasFamily(yahei)) {
            const QString msyh_path = QStringLiteral("C:/Windows/Fonts/msyh.ttc");
            if (!QFile::exists(msyh_path)) {
                QSKIP("Microsoft YaHei font not available on this host");
            }
            const int id = QFontDatabase::addApplicationFont(msyh_path);
            QVERIFY2(id != -1, "Failed to load C:/Windows/Fonts/msyh.ttc");
        }
        QVERIFY(QFontDatabase::hasFamily(yahei));

        Spotlight::LoadFonts();

        const QString sample = QStringLiteral("Lichii \u4e2d\u6587");
        const auto verify_fallback = [&](const QFont& font, const QString& expected_latin) {
            QTextLayout layout(sample, font);
            layout.beginLayout();
            layout.createLine();
            layout.endLayout();

            bool saw_latin = false;
            bool saw_cjk = false;
            for (const QGlyphRun& run :
                 layout.glyphRuns(-1, -1, QTextLayout::RetrieveStringIndexes)) {
                const QString family = run.rawFont().familyName();
                for (const int index : run.stringIndexes()) {
                    const QChar ch = sample.at(index);
                    if (ch.isLetter() && ch.unicode() < 0x80) {
                        saw_latin = true;
                        QCOMPARE(family, expected_latin);
                    } else if (ch.unicode() >= 0x4e00 && ch.unicode() <= 0x9fff) {
                        saw_cjk = true;
                        QVERIFY2(family.startsWith(yahei),
                                 qPrintable(QStringLiteral("Expected Microsoft YaHei, got %1")
                                                .arg(family)));
                        QVERIFY(family != QStringLiteral("SimSun"));
                    }
                }
            }
            QVERIFY(saw_latin);
            QVERIFY(saw_cjk);
        };

        verify_fallback(Spotlight::Font(13), QStringLiteral("Lexend"));
        verify_fallback(Spotlight::DisplayFont(24), QStringLiteral("Cal Sans"));

        QLabel label(sample);
        label.setStyleSheet(QStringLiteral("font: 600 13px \"Lexend\";"));
        label.ensurePolished();
        verify_fallback(label.font(), QStringLiteral("Lexend"));
#endif
    }

    void FullscreenHintDismissalAndPersistence() {
        QWidget anchor;
        anchor.resize(800, 600);
        anchor.show();

        Spotlight::FullscreenHint controls(Spotlight::FullscreenHint::Kind::Controls, &anchor);
        QSignalSpy dismissed(&controls, &Spotlight::FullscreenHint::Dismissed);

        controls.ShowControls(&anchor, QStringLiteral("F10"), QStringLiteral("Home"),
                              QStringLiteral("F11"));
        QVERIFY(controls.isVisible());

        // Auto-fade hides directly without emitting Dismissed so ignored hints reappear.
        controls.hide();
        QVERIFY(!controls.isVisible());
        QCOMPARE(dismissed.count(), 0);

        controls.ShowControls(&anchor, QStringLiteral("F10"), QStringLiteral("Home"),
                              QStringLiteral("F11"));
        QVERIFY(controls.isVisible());
        QTest::mouseClick(&controls, Qt::LeftButton, Qt::NoModifier,
                          controls.DismissRect().center());
        QVERIFY(!controls.isVisible());
        QCOMPARE(dismissed.count(), 1);

        const QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto temp_root = std::filesystem::path{dir.path().toStdU16String()};
        const auto temp_eden = temp_root / "eden";
        const auto temp_config = temp_root / "config";
        std::error_code create_error;
        std::filesystem::create_directories(temp_eden, create_error);
        QVERIFY(!create_error && std::filesystem::is_directory(temp_eden));
        std::filesystem::create_directories(temp_config, create_error);
        QVERIFY(!create_error && std::filesystem::is_directory(temp_config));

        const auto previous_eden = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir);
        const auto previous_config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
        const auto previous_show = UISettings::values.show_fullscreen_hint.GetValue();
        SCOPE_EXIT {
            std::error_code error;
            std::filesystem::create_directories(previous_eden, error);
            std::filesystem::create_directories(previous_config, error);
            Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, previous_eden);
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, previous_config);
            UISettings::values.show_fullscreen_hint = previous_show;
        };

        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, temp_eden);
        Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, temp_config);
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());
        {
            QtConfig config;
            config.SaveShowFullscreenHint(false);
        }
        UISettings::values.show_fullscreen_hint = true;
        {
            QtConfig reloaded;
            QCOMPARE(UISettings::values.show_fullscreen_hint.GetValue(), false);
        }
    }

    void BugReportPrivacyFromPanelAndSettings() {
        const auto shown = [](QWidget& parent) {
            const auto open = parent.findChildren<BugReportPrivacyDialog*>();
            return open.size() == 1 && open.first()->isVisible() ? open.first() : nullptr;
        };
        const auto text = [](QWidget& dialog) {
            QString all;
            for (const auto* const label : dialog.findChildren<QLabel*>()) {
                all += label->text() + QLatin1Char('\n');
            }
            return all;
        };
        QWidget window;
        window.resize(900, 700);
        window.show();
        for (const bool can_send : {true, false}) {
            QPointer<BugReportDialog> panel =
                new BugReportDialog({.can_send = can_send}, &window, &window);
            panel->show();
            auto* const description = panel->findChild<QLineEdit*>();
            QVERIFY(description);
            description->setText(QStringLiteral("The water is pink"));
            QSignalSpy submitted(panel, &BugReportDialog::Submitted);
            auto* const link = panel->findChild<QLabel*>(QStringLiteral("BugReportPrivacyLink"));
            QVERIFY(link && link->isVisible());
            QTest::mouseClick(link, Qt::LeftButton, {}, QPoint{8, link->height() / 2});
            QPointer<BugReportPrivacyDialog> privacy = shown(*panel);
            QVERIFY(privacy);
            const QString page = text(*privacy);
            for (const char* const part : {"not anonymous", "Cloudflare", "Capy", "90 days",
                                           "github.com/zortos293"}) {
                QVERIFY2(page.contains(QLatin1String(part)), part);
            }
            privacy->resize(privacy->width(), 320);
            QTRY_VERIFY(privacy->findChild<QScrollArea*>()->verticalScrollBar()->maximum() > 0);
            privacy->reject();
            QTRY_VERIFY(!privacy);
            QVERIFY(panel && panel->isVisible());
            QCOMPARE(description->text(), QStringLiteral("The water is pink"));
            QCOMPARE(submitted.count(), 0);
            description->setFocus();
            QTest::keyClick(description, Qt::Key_Return);
            QCOMPARE(submitted.count(), 1);
            QCOMPARE(submitted.first().first().toString(), QStringLiteral("The water is pink"));
            QTRY_VERIFY(!panel);
        }

        Spotlight::SettingsPage page(nullptr, true);
        const int category = page.AddCategory(QStringLiteral("Diagnostics"), {},
                                              QStringLiteral("bug"), Qt::magenta);
        page.SetAdvancedSections(
            category, {{QStringLiteral("Sent bug reports"),
                        {},
                        {QString::fromLatin1(BugReportPrivacyDialog::SettingsKey)},
                        QStringLiteral("Logging")}});
        page.SetAdvancedBuilder(
            category, [&] { BugReportPrivacyDialog::AddSettingsRow(page, category); });
        page.resize(900, 700);
        page.show();
        page.SetCategory(category);
        QAbstractButton* read{};
        QTRY_VERIFY((read = FindButton(page, QStringLiteral("Read"))));
        read->click();
        QVERIFY(shown(page));
    }

    void AddonsLongMetadataStaysWithinViewport() {
        using Spotlight::SettingsPage;

        SettingsPage page(nullptr, true);
        const int addons = page.AddCategory(QStringLiteral("Add-ons"), {},
                                            QStringLiteral("puzzle-piece"), Qt::magenta);

        auto* add_folder = new QPushButton(QStringLiteral("Add folder"));
        add_folder->setFixedSize(128, 36);
        auto* add_zip = new QPushButton(QStringLiteral("Add ZIP"));
        add_zip->setFixedSize(110, 36);
        auto* browse = new QPushButton(QStringLiteral("Browse the Mod Store"));
        browse->setFixedSize(202, 36);
        auto* mod_actions = SettingsPage::ActionBar({add_folder, add_zip, browse});

        const QString mods_chip = QStringLiteral("Mods and cheats");
        page.SetAdvancedSections(
            addons,
            {{QStringLiteral("Your own files"), QStringLiteral("Cheats included"),
              {QStringLiteral("addon_own")}, mods_chip, mod_actions},
             {QStringLiteral("From the Mod Store"), {}, {QStringLiteral("addon_store")}, mods_chip}});

        const QString long_version =
            QStringLiteral("a1b2c3d4e5f60718293a4b5c6d7e8f9000000000000000000000000000000000-"
                           "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
        const QString long_detail =
            QStringLiteral("Mod Store · %1 · by <b>SurrogateAuthor</b> &amp; Co").arg(long_version);
        const QString short_detail = QStringLiteral("Mod Store · 1.0");

        QLabel* long_title_label = nullptr;
        QLabel* long_detail_label = nullptr;
        QLabel* short_detail_label = nullptr;
        QPushButton* update_button = nullptr;
        QPushButton* more_button = nullptr;

        page.SetAdvancedBuilder(addons, [&] {
            auto* own_holder = new QWidget;
            own_holder->setProperty("spotlightTransparent", true);
            auto* own_rows = new QVBoxLayout(own_holder);
            own_rows->setContentsMargins(0, 0, 0, 0);
            own_rows->addWidget(SettingsPage::Text(QStringLiteral("No mods yet"), 14, 600));
            page.AddAdvancedWidget(addons, QStringLiteral("addon_own"), own_holder,
                                   QStringLiteral("Your own files"));

            auto* store_holder = new QWidget;
            store_holder->setObjectName(QStringLiteral("addonRows"));
            store_holder->setProperty("spotlightTransparent", true);
            auto* store_rows = new QVBoxLayout(store_holder);
            store_rows->setContentsMargins(0, 0, 0, 0);
            store_rows->setSpacing(0);

            auto make_row = [&](const QString& title, const QString& detail,
                                QWidget* trailing) -> std::pair<QLabel*, QLabel*> {
                auto* row = new QWidget;
                row->setObjectName(QStringLiteral("settingsRow"));
                row->setProperty("spotlightTransparent", true);
                row->setProperty("searchText", QString(title + QLatin1Char('\n') + detail));
                row->setMinimumHeight(56);
                auto* layout = new QHBoxLayout(row);
                layout->setContentsMargins(14, 8, 16, 8);
                layout->setSpacing(12);
                auto* copy = new QVBoxLayout;
                copy->setSpacing(2);
                auto* title_label = SettingsPage::ElidingText(title, 14, 600);
                auto* detail_label =
                    SettingsPage::ElidingText(detail, 12, 400, true, Qt::ElideMiddle);
                copy->addWidget(title_label);
                copy->addWidget(detail_label);
                layout->addLayout(copy, 1);
                layout->addWidget(trailing, 0, Qt::AlignVCenter);
                store_rows->addWidget(row);
                return {title_label, detail_label};
            };

            auto* long_trailing = new QWidget;
            auto* trailing_layout = new QHBoxLayout(long_trailing);
            trailing_layout->setContentsMargins(0, 0, 0, 0);
            trailing_layout->setSpacing(10);
            update_button = new QPushButton(QStringLiteral("Update"));
            update_button->setFixedSize(80, 30);
            more_button = new QPushButton(QStringLiteral("More"));
            more_button->setFixedSize(32, 32);
            trailing_layout->addWidget(update_button);
            trailing_layout->addWidget(more_button);
            std::tie(long_title_label, long_detail_label) =
                make_row(QStringLiteral("Static 60 FPS"), long_detail, long_trailing);

            auto* short_more = new QPushButton(QStringLiteral("ShortMore"));
            short_more->setFixedSize(32, 32);
            short_detail_label = make_row(QStringLiteral("Fast UI"), short_detail, short_more).second;

            page.AddAdvancedWidget(addons, QStringLiteral("addon_store"), store_holder,
                                   QStringLiteral("From the Mod Store"));
        });

        page.SetCategory(addons);
        page.resize(1287, 724);
        page.show();
        QVERIFY(QTest::qWaitForWindowExposed(&page));

        auto find_main_scroll = [&]() -> QScrollArea* {
            QScrollArea* widest = nullptr;
            for (auto* sa : page.findChildren<QScrollArea*>()) {
                if (sa->isVisible() && (widest == nullptr || sa->width() > widest->width())) {
                    widest = sa;
                }
            }
            return widest;
        };

        QScrollArea* scroll = find_main_scroll();
        QVERIFY(scroll != nullptr && scroll->widget() != nullptr);

        auto verify_bounds = [&](const QSize& size) {
            page.resize(size);
            QCoreApplication::processEvents();
            QTest::qWait(20);
            QCoreApplication::processEvents();

            const QWidget* vp = scroll->viewport();
            const QWidget* body = scroll->widget();
            QVERIFY2(body->width() <= vp->width(),
                     qPrintable(QStringLiteral("Horizontal overflow at %1x%2: body=%3 vp=%4")
                                    .arg(size.width())
                                    .arg(size.height())
                                    .arg(body->width())
                                    .arg(vp->width())));
            QCOMPARE(scroll->horizontalScrollBar()->maximum(), 0);

            const QList<QAbstractButton*> buttons{add_folder, add_zip, browse, update_button,
                                                  more_button};
            for (auto* button : buttons) {
                QVERIFY(button != nullptr && button->isVisible());
                const QRect in_vp(button->mapTo(vp, QPoint(0, 0)), button->size());
                QVERIFY2(in_vp.left() >= 0 && in_vp.right() < vp->width(),
                         qPrintable(QStringLiteral("Button %1 clipped horizontally at %2x%3: %4 vs %5")
                                        .arg(button->text())
                                        .arg(size.width())
                                        .arg(size.height())
                                        .arg(in_vp.right())
                                        .arg(vp->width())));
                QVERIFY(in_vp.height() == button->height());
            }

            // Verify toolbar pills do not overlap each other and stay inside their header.
            QWidget* header = mod_actions->parentWidget();
            QVERIFY(header != nullptr);
            QCOMPARE(header->height(), header->heightForWidth(header->width()));
            const QList<QWidget*> pills{add_folder, add_zip, browse};
            for (int i = 0; i < pills.size(); ++i) {
                const QRect a(pills[i]->mapTo(header, QPoint(0, 0)), pills[i]->size());
                QVERIFY(header->rect().contains(a));
                for (int j = i + 1; j < pills.size(); ++j) {
                    const QRect b(pills[j]->mapTo(header, QPoint(0, 0)), pills[j]->size());
                    QVERIFY(!a.intersects(b));
                }
            }
        };

        verify_bounds({1287, 724});
        // Wide viewport: toolbar stays on a single horizontal row next to the section title.
        QCOMPARE(add_folder->mapTo(mod_actions, QPoint(0, 0)).y(),
                 browse->mapTo(mod_actions, QPoint(0, 0)).y());
        QCOMPARE(long_detail_label->text(), long_detail);
        QCOMPARE(long_detail_label->toolTip(),
                 QStringLiteral("<qt>%1</qt>").arg(long_detail.toHtmlEscaped()));
        // Exercise the real Qt tooltip path to verify literal markup is preserved.
        const QPoint tip_local = long_detail_label->rect().center();
        QHelpEvent tip_event(QEvent::ToolTip, tip_local,
                             long_detail_label->mapToGlobal(tip_local));
        QCoreApplication::sendEvent(long_detail_label, &tip_event);
        QCoreApplication::processEvents();
        QLabel* tip_label = nullptr;
        for (auto* widget : QApplication::topLevelWidgets()) {
            if (widget->inherits("QTipLabel")) {
                tip_label = qobject_cast<QLabel*>(widget);
                break;
            }
        }
        QVERIFY(tip_label != nullptr);
        QTextDocument rendered_tip;
        rendered_tip.setHtml(tip_label->text());
        QCOMPARE(rendered_tip.toPlainText(), long_detail);
        QToolTip::hideText();
        QCOMPARE(short_detail_label->text(), short_detail);
        QVERIFY(short_detail_label->toolTip().isEmpty());

        verify_bounds({1600, 900});
        verify_bounds({800, 640});
        // Narrow viewport: toolbar stacks beneath the title instead of overflowing.
        QVERIFY(mod_actions->y() > 0);

        verify_bounds({760, 640});
        verify_bounds({620, 640});
        // Ultra-narrow viewport: ActionBar wraps its third pill onto a second row.
        QVERIFY(browse->mapTo(mod_actions, QPoint(0, 0)).y() >
                add_folder->mapTo(mod_actions, QPoint(0, 0)).y());

        // Resizing back to desktop width restores the single-row header layout.
        verify_bounds({1287, 724});
        QCOMPARE(mod_actions->y(), 0);
        QCOMPARE(add_folder->mapTo(mod_actions, QPoint(0, 0)).y(),
                 browse->mapTo(mod_actions, QPoint(0, 0)).y());

        // Toolbar and trailing row actions remain clickable without scrolling.
        QSignalSpy browse_clicks(browse, &QAbstractButton::clicked);
        QSignalSpy more_clicks(more_button, &QAbstractButton::clicked);
        QTest::mouseClick(browse, Qt::LeftButton);
        QTest::mouseClick(more_button, Qt::LeftButton);
        QCOMPARE(browse_clicks.count(), 1);
        QCOMPARE(more_clicks.count(), 1);

        // Settings search still finds rows by untruncated version ID and literal author text.
        auto* search = page.findChild<QLineEdit*>();
        QVERIFY(search != nullptr);
        search->setText(QStringLiteral("6d7e8f90000000"));
        QCoreApplication::processEvents();
        QVERIFY(long_title_label->isVisible());
        QVERIFY(!short_detail_label->isVisible());
        search->setText(QStringLiteral("<b>SurrogateAuthor</b>"));
        QCoreApplication::processEvents();
        QVERIFY(long_title_label->isVisible());
        QVERIFY(!short_detail_label->isVisible());
    }
};

} // namespace

QTEST_MAIN(SettingsTests)
#include "settings.moc"

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif
