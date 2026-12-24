// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2016 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <memory>
#include <thread>

#include <QMessageBox>
#include <QScrollArea>
#include <QScrollBar>
#include <QScroller>
#include <QSignalBlocker>
#include <QTabBar>
#include <QVBoxLayout>

#include "common/settings.h"
#include "common/settings_enums.h"
#include "core/core.h"
#include "core/hle/service/am/am.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/sm/sm.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "input_common/drivers/joycon2link.h"
#include "ui_configure_input.h"
#include "ui_configure_input_advanced.h"
#include "ui_configure_input_player.h"
#include "lichii/configuration/configure_camera.h"
#include "lichii/configuration/configure_debug_controller.h"
#include "lichii/configuration/configure_input.h"
#include "lichii/configuration/configure_input_advanced.h"
#include "lichii/configuration/configure_input_player.h"
#include "lichii/configuration/configure_microphone.h"
#include "lichii/configuration/configure_motion_touch.h"
#include "lichii/configuration/configure_ringcon.h"
#include "lichii/configuration/configure_touchscreen_advanced.h"
#include "lichii/configuration/configure_vibration.h"
#include "lichii/configuration/input_profiles.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace {
class MappingToolbar final : public QWidget {
public:
    MappingToolbar(Spotlight::SegmentedControl* players_, Spotlight::PillButton* view_,
                   Spotlight::PillButton* reset_)
        : players{players_}, view{view_}, reset{reset_} {
        setProperty("spotlightTransparent", true);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(10);
        strip->setFrameShape(QFrame::NoFrame);
        strip->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        strip->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        strip->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        strip->setWidget(players);
        strip->viewport()->setAutoFillBackground(false);
        players->setAutoFillBackground(false);
        QScroller::grabGesture(strip->viewport(), QScroller::TouchGesture);
        layout->addWidget(strip, 1);
        auto* actions = new QHBoxLayout;
        actions->setSpacing(8);
        actions->addWidget(view);
        actions->addWidget(reset);
        layout->addLayout(actions);
        connect(players, &Spotlight::SegmentedControl::CurrentChanged, this,
                &MappingToolbar::ShowSelection);
    }

protected:
    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        using namespace Spotlight;
        const auto factor = FormFactorForSize(window()->size());
        const bool tv = factor == BigPictureFormFactor::TV;
        const bool phone = factor == BigPictureFormFactor::Phone;
        const int height = tv ? qRound(50 * BigPictureTvScale(window()->size())) : phone ? 34 : 36;
        players->SetControlHeight(height);
        ShowSelection();
        strip->setFixedHeight(height);
        for (auto* button : {view, reset}) {
            button->SetButtonHeight(height, tv ? qRound(height * 0.42) : phone ? 14 : 15);
        }
        const bool stacked = width() < players->width() + view->sizeHint().width() +
                                           reset->sizeHint().width() + 18;
        layout->setDirection(stacked ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    }

private:
    void ShowSelection() {
        players->setFont(Spotlight::Font(qRound(players->size().height() * 0.4)));
        players->adjustSize();
        auto* scroll = strip->horizontalScrollBar();
        scroll->setValue(players->CurrentIndex() >= 4 ? scroll->maximum() : 0);
    }

    Spotlight::SegmentedControl* players;
    Spotlight::PillButton* view;
    Spotlight::PillButton* reset;
    QBoxLayout* layout = new QHBoxLayout(this);
    QScrollArea* strip = new QScrollArea;
};

template <typename Dialog, typename... Args>
void CallConfigureDialog(ConfigureInput& parent, Args&&... args) {
    Dialog dialog(&parent, std::forward<Args>(args)...);

    const auto res = dialog.exec();
    if (res == QDialog::Accepted) {
        dialog.ApplyConfiguration();
    }
}
} // Anonymous namespace

void OnDockedModeChanged(bool last_state, bool new_state, Core::System& system) {
    if (last_state == new_state) {
        return;
    }

    if (!system.IsPoweredOn()) {
        return;
    }

    system.GetAppletManager().OperationModeChanged();
}

ConfigureInput::ConfigureInput(Core::System& system_, QWidget* parent)
    : QWidget(parent), ui(std::make_unique<Ui::ConfigureInput>()),
      profiles(std::make_unique<InputProfiles>()), system{system_} {
    ui->setupUi(this);
    console_mode = new Spotlight::SegmentedControl({tr("Docked"), tr("Handheld")},
                                                   Spotlight::SegmentedControl::Kind::Light, 38);
    console_mode->setAccessibleName(tr("Console Mode"));
    ui->consoleInputSettingsLayout->insertWidget(
        ui->consoleInputSettingsLayout->indexOf(ui->handheldGroup), console_mode);
    connect(console_mode, &Spotlight::SegmentedControl::CurrentChanged, this,
            [this](int index) { (index == 0 ? ui->radioDocked : ui->radioUndocked)->setChecked(true); });
    connect(ui->radioDocked, &QRadioButton::toggled, console_mode, [this](bool docked) {
        const QSignalBlocker blocker(console_mode);
        console_mode->SetCurrentIndex(docked ? 0 : 1);
    });
    for (auto* widget : {ui->consoleInputSettings, ui->connectedControllers}) {
        widget->setProperty("spotlightTransparent", true);
    }
    for (auto* group : {ui->vibrationGroup, ui->motionGroup}) {
        ui->consoleInputSettingsLayout->insertWidget(
            ui->consoleInputSettingsLayout->indexOf(group) + 1,
            Spotlight::SettingsPage::BindToggle(group));
    }
}

ConfigureInput::~ConfigureInput() = default;

/// Initialize controller and microphone pages, sharing the active system with host capture preview.
void ConfigureInput::Initialize(InputCommon::InputSubsystem* input_subsystem,
                                std::size_t max_players) {
    player_count = std::min<std::size_t>(max_players, player_tabs.size());
    const bool is_powered_on = system.IsPoweredOn();
    auto& hid_core = system.HIDCore();
    player_controllers = {
        new ConfigureInputPlayer(this, 0, ui->consoleInputSettings, input_subsystem, profiles.get(),
                                 hid_core, is_powered_on),
        new ConfigureInputPlayer(this, 1, ui->consoleInputSettings, input_subsystem, profiles.get(),
                                 hid_core, is_powered_on),
        new ConfigureInputPlayer(this, 2, ui->consoleInputSettings, input_subsystem, profiles.get(),
                                 hid_core, is_powered_on),
        new ConfigureInputPlayer(this, 3, ui->consoleInputSettings, input_subsystem, profiles.get(),
                                 hid_core, is_powered_on),
        new ConfigureInputPlayer(this, 4, ui->consoleInputSettings, input_subsystem, profiles.get(),
                                 hid_core, is_powered_on),
        new ConfigureInputPlayer(this, 5, ui->consoleInputSettings, input_subsystem, profiles.get(),
                                 hid_core, is_powered_on),
        new ConfigureInputPlayer(this, 6, ui->consoleInputSettings, input_subsystem, profiles.get(),
                                 hid_core, is_powered_on),
        new ConfigureInputPlayer(this, 7, ui->consoleInputSettings, input_subsystem, profiles.get(),
                                 hid_core, is_powered_on),
    };

    player_tabs = {
        ui->tabPlayer1, ui->tabPlayer2, ui->tabPlayer3, ui->tabPlayer4,
        ui->tabPlayer5, ui->tabPlayer6, ui->tabPlayer7, ui->tabPlayer8,
    };

    connected_controller_checkboxes = {
        ui->checkboxPlayer1Connected, ui->checkboxPlayer2Connected, ui->checkboxPlayer3Connected,
        ui->checkboxPlayer4Connected, ui->checkboxPlayer5Connected, ui->checkboxPlayer6Connected,
        ui->checkboxPlayer7Connected, ui->checkboxPlayer8Connected,
    };

    std::array<QLabel*, 8> connected_controller_labels = {
        ui->label,   ui->label_3, ui->label_4, ui->label_5,
        ui->label_6, ui->label_7, ui->label_8, ui->label_9,
    };

    for (std::size_t i = 0; i < player_tabs.size(); ++i) {
        QHBoxLayout* tab_layout = new QHBoxLayout(player_tabs[i]);
        tab_layout->setContentsMargins(0, 0, 0, 0);
        tab_layout->addWidget(player_controllers[i]);
        connect(player_controllers[i], &ConfigureInputPlayer::Connected, [this, i](bool checked) {
            // Ensures that connecting a controller changes the number of players
            if (connected_controller_checkboxes[i]->isChecked() != checked) {
                // Ensures that the players are always connected in sequential order
                PropagatePlayerNumberChanged(i, checked);
            }
        });
        connect(connected_controller_checkboxes[i], &QCheckBox::clicked, [this, i](bool checked) {
            // Reconnect current controller if it was the last one checked
            // (player number was reduced by more than one)
            const bool reconnect_first = !checked &&
                                         i < connected_controller_checkboxes.size() - 1 &&
                                         connected_controller_checkboxes[i + 1]->isChecked();

            // Ensures that the players are always connected in sequential order
            PropagatePlayerNumberChanged(i, checked, reconnect_first);
        });
        connect(player_controllers[i], &ConfigureInputPlayer::RefreshInputDevices, this,
                &ConfigureInput::UpdateAllInputDevices);
        connect(player_controllers[i], &ConfigureInputPlayer::RefreshInputProfiles, this,
                &ConfigureInput::UpdateAllInputProfiles, Qt::QueuedConnection);
        connect(connected_controller_checkboxes[i], &QCheckBox::toggled, player_controllers[i],
                &ConfigureInputPlayer::ConnectPlayer);

        // Remove/hide all the elements that exceed max_players, if applicable.
        if (i >= max_players) {
            ui->tabWidget->removeTab(static_cast<int>(max_players));
            connected_controller_checkboxes[i]->hide();
            connected_controller_labels[i]->hide();
        }
    }
    // Only the first player can choose handheld mode so connect the signal just to player 1
    connect(player_controllers[0], &ConfigureInputPlayer::HandheldStateChanged,
            [this](bool is_handheld) { UpdateDockedState(is_handheld); });

    advanced = new ConfigureInputAdvanced(hid_core, this);
    microphone = new ConfigureMicrophone(system, this);
    ui->tabWidget->addTab(microphone, tr("Microphone"));

    QHBoxLayout* advancedLayout = new QHBoxLayout(ui->tabAdvanced);
    advancedLayout->addWidget(advanced);

    connect(advanced, &ConfigureInputAdvanced::CallDebugControllerDialog,
            [this, input_subsystem, &hid_core, is_powered_on] {
                CallConfigureDialog<ConfigureDebugController>(
                    *this, input_subsystem, profiles.get(), hid_core, is_powered_on);
            });
    connect(advanced, &ConfigureInputAdvanced::CallTouchscreenConfigDialog,
            [this] { CallConfigureDialog<ConfigureTouchscreenAdvanced>(*this); });
    connect(advanced, &ConfigureInputAdvanced::CallMotionTouchConfigDialog,
            [this, input_subsystem] {
                CallConfigureDialog<ConfigureMotionTouch>(*this, input_subsystem);
            });
    connect(advanced, &ConfigureInputAdvanced::CallRingControllerDialog,
            [this, input_subsystem, &hid_core] {
                CallConfigureDialog<ConfigureRingController>(*this, input_subsystem, hid_core);
            });
    connect(advanced, &ConfigureInputAdvanced::CallCameraDialog, [this, input_subsystem] {
        CallConfigureDialog<ConfigureCamera>(*this, input_subsystem);
    });

    connect(ui->vibrationButton, &QPushButton::clicked,
            [this, &hid_core] { CallConfigureDialog<ConfigureVibration>(*this, hid_core); });

    connect(ui->motionButton, &QPushButton::clicked, [this, input_subsystem] {
        CallConfigureDialog<ConfigureMotionTouch>(*this, input_subsystem);
    });

    const bool can_join = player_controllers[0]->CanSelectDirectJoyCon(2);
    const bool can_split = max_players >= 2 && player_controllers[0]->CanSelectDirectJoyCon(0) &&
                           player_controllers[1]->CanSelectDirectJoyCon(1);
    if (can_join || can_split) {
        direct_joycon_actions = new QWidget(this);
        direct_joycon_actions->setProperty("spotlightTransparent", true);
    }
    auto* direct_controls = direct_joycon_actions ? new QHBoxLayout(direct_joycon_actions) : nullptr;
    if (direct_controls) {
        direct_controls->setContentsMargins(0, 0, 0, 0);
        if (Spotlight::IsBigPictureActive() &&
            Spotlight::FormFactorForSize(window()->size()) == Spotlight::BigPictureFormFactor::Phone) {
            direct_controls->setDirection(QBoxLayout::TopToBottom);
        }
        ui->verticalLayout_5->insertWidget(0, direct_joycon_actions);
    }
    if (can_join) {
        auto* join = new Spotlight::PillButton(tr("Join Joy-Cons on P1"), {});
        direct_controls->addWidget(join);
        connect(join, &QAbstractButton::clicked, this, [this] {
            auto* const p1 = player_controllers[0];
            auto* const p2 = player_controllers[1];
            if (!p1->CanSelectDirectJoyCon(2)) {
                return;
            }
            // Keep the bindings each player customized, P1's over P2's.
            const auto p1_previous = p1->CurrentBindings();
            const auto p1_defaults = p1->DirectLayoutDefaults();
            const auto p2_previous = p2->CurrentBindings();
            const auto p2_defaults = p2->DirectLayoutDefaults();
            p1->SelectDirectJoyCon(2);
            p1->KeepCustomDirectBindings(p2_previous, p2_defaults, 1);
            p1->KeepCustomDirectBindings(p1_previous, p1_defaults, -1);
            connected_controller_checkboxes[0]->setChecked(true);
            if (player_controllers[1]->UsesDirectJoyCon()) {
                PropagatePlayerNumberChanged(1, false);
            }
        });
    }
    if (can_split) {
        auto* split = new Spotlight::PillButton(tr("Split Joy-Cons across P1 and P2"), {});
        direct_controls->addWidget(split);
        connect(split, &QAbstractButton::clicked, this, [this] {
            auto* const p1 = player_controllers[0];
            auto* const p2 = player_controllers[1];
            if (!p1->CanSelectDirectJoyCon(0) || !p2->CanSelectDirectJoyCon(1)) {
                return;
            }
            // As the Join/Split hotkey does, do not take over a connected P2 that is not a
            // JoyCon2Link Direct controller: Split would replace its device and lose its custom
            // bindings.
            if (connected_controller_checkboxes[1]->isChecked() && !p2->UsesDirectJoyCon()) {
                QMessageBox::information(
                    this, tr("Split Joy-Cons across P1 and P2"),
                    tr("Player 2 is connected with a controller that is not a JoyCon2Link Direct "
                       "Joy-Con. Disconnect Player 2 or change its device first."));
                return;
            }
            // Keep the bindings each player customized on the hand it now has, P1's over P2's.
            const auto p1_previous = p1->CurrentBindings();
            const auto p1_defaults = p1->DirectLayoutDefaults();
            const auto p2_previous = p2->CurrentBindings();
            const auto p2_defaults = p2->DirectLayoutDefaults();
            p1->SelectDirectJoyCon(0);
            p2->SelectDirectJoyCon(1);
            p1->KeepCustomDirectBindings(p1_previous, p1_defaults, 0);
            p2->KeepCustomDirectBindings(p2_previous, p2_defaults, 1);
            p2->KeepCustomDirectBindings(p1_previous, p1_defaults, 1);
            connected_controller_checkboxes[0]->setChecked(true);
            connected_controller_checkboxes[1]->setChecked(true);
        });
    }

    connect(ui->buttonClearAll, &QPushButton::clicked, [this] { ClearAll(); });
    connect(ui->buttonRestoreDefaults, &QPushButton::clicked, [this] { RestoreDefaults(); });

    RetranslateUI();
    LoadConfiguration();
    last_applied_direct_split = AppliedDirectSplit();
}

void ConfigureInput::PropagatePlayerNumberChanged(size_t player_index, bool checked,
                                                  bool reconnect_current) {
    connected_controller_checkboxes[player_index]->setChecked(checked);

    if (checked) {
        // Check all previous buttons when checked
        if (player_index > 0) {
            PropagatePlayerNumberChanged(player_index - 1, checked);
        }
    } else {
        // Unchecked all following buttons when unchecked
        if (player_index < connected_controller_checkboxes.size() - 1) {
            PropagatePlayerNumberChanged(player_index + 1, checked);
        }
    }

    if (reconnect_current) {
        connected_controller_checkboxes[player_index]->setCheckState(Qt::Checked);
    }
}

QList<QWidget*> ConfigureInput::GetSubTabs() const {
    return {
        ui->tabPlayer1, ui->tabPlayer2, ui->tabPlayer3, ui->tabPlayer4,  ui->tabPlayer5,
        ui->tabPlayer6, ui->tabPlayer7, ui->tabPlayer8, ui->tabAdvanced, microphone,
    };
}

QTabWidget* ConfigureInput::PlayerTabs() const {
    return ui->tabWidget;
}

QCheckBox* ConfigureInput::PlayerConnected(std::size_t player) const {
    return connected_controller_checkboxes[player];
}

ConfigureInputPlayer* ConfigureInput::Player(std::size_t player) const {
    return player_controllers[player];
}

QWidget* ConfigureInput::DirectJoyConActions() const {
    return direct_joycon_actions;
}

QWidget* ConfigureInput::BindConsoleMode() {
    auto* mode = new Spotlight::SegmentedControl({tr("Handheld"), tr("Docked")},
                                                 Spotlight::SegmentedControl::Kind::Accent, 38);
    const auto sync = [this, mode] {
        const QSignalBlocker blocker(mode);
        mode->SetCurrentIndex(ui->radioDocked->isChecked() ? 1 : 0);
        mode->setEnabled(ui->radioDocked->isEnabled() || ui->radioUndocked->isEnabled());
    };
    connect(ui->radioDocked, &QAbstractButton::toggled, mode, sync);
    connect(this, &ConfigureInput::DockedStateChanged, mode, sync);
    connect(mode, &Spotlight::SegmentedControl::CurrentChanged, this, [this, sync](int index) {
        (index == 1 ? ui->radioDocked : ui->radioUndocked)->click();
        sync();
    });
    sync();
    return mode;
}

QWidget* ConfigureInput::MappingPage() {
    if (mapping_page != nullptr) {
        return mapping_page;
    }
    mapping_page = new QWidget;
    mapping_page->setProperty("spotlightTransparent", true);
    auto* layout = new QVBoxLayout(mapping_page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(16);
    const int advanced_index = static_cast<int>(player_count);
    const auto options = [advanced_index](int current) {
        QStringList labels;
        for (int i = 0; i < advanced_index; ++i) {
            labels.append(i == current ? ConfigureInput::tr("Player %1").arg(i + 1)
                                       : QString::number(i + 1));
        }
        labels.append(ConfigureInput::tr("Advanced"));
        return labels;
    };
    auto* players = new Spotlight::SegmentedControl(
        options(ui->tabWidget->currentIndex()), Spotlight::SegmentedControl::Kind::Light, 38);
    players->setAccessibleName(tr("Player"));
    const auto show_player = [players, options](int index) {
        const QSignalBlocker blocker(players);
        const auto font = players->font();
        players->SetOptions(options(index));
        if (Spotlight::IsBigPictureActive()) {
            players->setFont(font);
        }
        players->SetCurrentIndex(index);
    };
    show_player(ui->tabWidget->currentIndex());
    connect(players, &Spotlight::SegmentedControl::CurrentChanged, this,
            [this, advanced_index, show_player](int index) {
                if (index == advanced_index) {
                    show_player(ui->tabWidget->currentIndex());
                    emit AdvancedRequested();
                    return;
                }
                ui->tabWidget->setCurrentIndex(index);
            });
    connect(ui->tabWidget, &QTabWidget::currentChanged, players, show_player);
    const auto size_to_current = [this] {
        for (int i = 0; i < ui->tabWidget->count(); ++i) {
            const auto policy = i == ui->tabWidget->currentIndex() ? QSizePolicy::Preferred
                                                                   : QSizePolicy::Ignored;
            ui->tabWidget->widget(i)->setSizePolicy(policy, policy);
        }
    };
    size_to_current();
    connect(ui->tabWidget, &QTabWidget::currentChanged, mapping_page, size_to_current);
    auto* view = new Spotlight::PillButton(tr("Controller view"));
    auto* reset = new Spotlight::PillButton(tr("Restore defaults"),
                                            QStringLiteral("arrow-counter-clockwise"));
    if (Spotlight::IsBigPictureActive()) {
        layout->addWidget(new MappingToolbar(players, view, reset));
    } else {
        auto* actions = new QHBoxLayout;
        actions->addWidget(players);
        actions->addStretch();
        actions->addWidget(view);
        actions->addWidget(reset);
        layout->addLayout(actions);
    }
    for (int index = 0; index < static_cast<int>(player_count); ++index) {
        auto* device = Player(index)->findChild<QComboBox*>(QStringLiteral("comboDevices"));
        connect(device, &QComboBox::currentIndexChanged, reset,
                [this, index, reset](int selection) {
                    if (ui->tabWidget->currentIndex() == index) {
                        reset->setEnabled(selection > 0);
                    }
                });
    }
    const auto show_bindings = [this, view, reset](int index) {
        if (index < 0 || index >= static_cast<int>(player_count)) {
            return;
        }
        auto* player = Player(index);
        player->SetBindingListVisible(!view->isChecked());
        auto* device = player->findChild<QComboBox*>(QStringLiteral("comboDevices"));
        reset->setEnabled(device->currentIndex() > 0);
    };
    view->setCheckable(true);
    connect(view, &QAbstractButton::toggled, this, [this, view, show_bindings](bool diagram) {
        view->setText(diagram ? tr("Button list") : tr("Controller view"));
        show_bindings(ui->tabWidget->currentIndex());
    });
    connect(ui->tabWidget, &QTabWidget::currentChanged, mapping_page, show_bindings);
    connect(reset, &QAbstractButton::clicked, this,
            [this] { Player(ui->tabWidget->currentIndex())->RestoreDefaults(); });
    show_bindings(ui->tabWidget->currentIndex());
    for (auto* tab : player_tabs) {
        tab->setProperty("spotlightTransparent", true);
    }
    ui->tabWidget->tabBar()->hide();
    ui->tabWidget->setDocumentMode(true);
    ui->tabWidget->setStyleSheet(QStringLiteral("QTabWidget::pane { top: 0; } QTabWidget > QStackedWidget { background: transparent; }"));
    layout->addWidget(ui->tabWidget);
    return mapping_page;
}

/// Apply all Controls pages, including the saved microphone device and gain.
void ConfigureInput::ApplyConfiguration() {
    const bool was_global = Settings::values.players.UsingGlobal();
    Settings::values.players.SetGlobal(true);
    for (auto* controller : player_controllers) {
        controller->ApplyConfiguration();
    }

    advanced->ApplyConfiguration();
    microphone->ApplyConfiguration();

    const bool pre_docked_mode = Settings::IsDockedMode();
    const bool docked_mode_selected = ui->radioDocked->isChecked();
    Settings::values.use_docked_mode.SetValue(
        docked_mode_selected ? Settings::ConsoleMode::Docked : Settings::ConsoleMode::Handheld);
    OnDockedModeChanged(pre_docked_mode, docked_mode_selected, system);

    Settings::values.vibration_enabled.SetValue(ui->vibrationGroup->isChecked());
    Settings::values.motion_enabled.SetValue(ui->motionGroup->isChecked());
    Settings::values.players.SetGlobal(was_global);

    const auto applied_split = AppliedDirectSplit();
    if (applied_split && applied_split != last_applied_direct_split) {
        InputCommon::NotifyJoyCon2LinkLayout(*applied_split);
    }
    last_applied_direct_split = applied_split;
}

std::optional<bool> ConfigureInput::AppliedDirectSplit() const {
    const auto* p1 = system.HIDCore().GetEmulatedControllerByIndex(0);
    if (!p1->IsConnected(false) || !player_controllers[0]->UsesDirectJoyCon()) {
        return std::nullopt;
    }
    using Style = Core::HID::NpadStyleIndex;
    const auto p1_style = p1->GetNpadStyleIndex(false);
    if (p1_style == Style::JoyconDual) {
        return false;
    }
    const auto* p2 = system.HIDCore().GetEmulatedControllerByIndex(1);
    if (p1_style == Style::JoyconLeft && p2->IsConnected(false) &&
        p2->GetNpadStyleIndex(false) == Style::JoyconRight &&
        player_controllers[1]->UsesDirectJoyCon()) {
        return true;
    }
    return std::nullopt;
}

void ConfigureInput::RestoreConfiguration() {
    for (auto* controller : player_controllers) {
        controller->RestoreConfiguration();
    }
}

void ConfigureInput::changeEvent(QEvent* event) {
    if (event->type() == QEvent::LanguageChange) {
        RetranslateUI();
    }

    QWidget::changeEvent(event);
}

void ConfigureInput::RetranslateUI() {
    ui->retranslateUi(this);
    console_mode->SetOptions({tr("Docked"), tr("Handheld")});
}

void ConfigureInput::LoadConfiguration() {
    const auto* handheld = system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Handheld);

    LoadPlayerControllerIndices();
    UpdateDockedState(handheld->IsConnected());

    ui->vibrationGroup->setChecked(Settings::values.vibration_enabled.GetValue());
    ui->motionGroup->setChecked(Settings::values.motion_enabled.GetValue());
}

void ConfigureInput::LoadPlayerControllerIndices() {
    for (std::size_t i = 0; i < connected_controller_checkboxes.size(); ++i) {
        if (i == 0) {
            auto* handheld =
                system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Handheld);
            if (handheld->IsConnected()) {
                connected_controller_checkboxes[i]->setChecked(true);
                continue;
            }
        }
        const auto* controller = system.HIDCore().GetEmulatedControllerByIndex(i);
        connected_controller_checkboxes[i]->setChecked(controller->IsConnected());
    }
}

void ConfigureInput::ClearAll() {
    // We don't have a good way to know what tab is active, but we can find out by getting the
    // parent of the consoleInputSettings
    auto* player_tab = static_cast<ConfigureInputPlayer*>(ui->consoleInputSettings->parent());
    player_tab->ClearAll();
}

void ConfigureInput::RestoreDefaults() {
    // We don't have a good way to know what tab is active, but we can find out by getting the
    // parent of the consoleInputSettings
    auto* player_tab = static_cast<ConfigureInputPlayer*>(ui->consoleInputSettings->parent());
    player_tab->RestoreDefaults();

    ui->radioDocked->setChecked(true);
    ui->radioUndocked->setChecked(false);
    ui->vibrationGroup->setChecked(true);
    ui->motionGroup->setChecked(true);
}

void ConfigureInput::UpdateDockedState(bool is_handheld) {
    // Disallow changing the console mode if the controller type is handheld.
    ui->radioDocked->setEnabled(!is_handheld);
    ui->radioUndocked->setEnabled(!is_handheld);
    console_mode->setEnabled(!is_handheld);

    ui->radioDocked->setChecked(Settings::IsDockedMode());
    ui->radioUndocked->setChecked(!Settings::IsDockedMode());

    // Also force into undocked mode if the controller type is handheld.
    if (is_handheld) {
        ui->radioUndocked->setChecked(true);
    }
    emit DockedStateChanged();
}

void ConfigureInput::UpdateAllInputDevices() {
    for (const auto& player : player_controllers) {
        player->UpdateInputDeviceCombobox();
    }
}

void ConfigureInput::UpdateAllInputProfiles(std::size_t player_index) {
    for (std::size_t i = 0; i < player_controllers.size(); ++i) {
        if (i == player_index) {
            continue;
        }

        player_controllers[i]->UpdateInputProfiles();
    }
}
