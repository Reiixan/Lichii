// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <QMessageBox>
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/settings.h"
#include "qt_common/abstract/file_picker.h"
#include "qt_common/config/uisettings.h"
#include "ui_configure_tas.h"
#include "lichii/configuration/configure_tas.h"
#include "lichii/spotlight/notice.h"
#include "lichii/spotlight/theme.h"
#include "lichii/tools_dialog_layout.h"

ConfigureTasDialog::ConfigureTasDialog(QWidget* parent)
    : Spotlight::Dialog(parent), ui(std::make_unique<Ui::ConfigureTas>()) {

    ui->setupUi(this);
    SetIcon(QStringLiteral("record"), Spotlight::Color::Accent());
    SetSubtitle(tr("Tool-assisted input scripts"));

    const Spotlight::ToolsDialogLayout look(this);
    if (look.active) {
        SetCardWidth(look.CardWidth(620));
        setStyleSheet({});
        const int gap = look.Px(22, 14, 14);
        ui->rows->setSpacing(gap);
        for (auto* label : {ui->label_1, ui->label_2, ui->label_3}) {
            label->setMinimumWidth(0);
            label->setFont(Spotlight::Font(look.Px(21, 14, 15), 400));
            Spotlight::SetTextColor(label, Spotlight::Color::TextSoft());
        }
        ui->notes->removeWidget(ui->label_1);
        ui->notes->removeWidget(ui->label_3);
        auto* warning = new Spotlight::Notice;
        warning->SetTone(Spotlight::Notice::Tone::Warning);
        warning->setFont(Spotlight::Font(look.Px(19, 13, 14), 400));
        warning->setTextFormat(Qt::RichText);
        warning->setText(ui->label_3->text());
        ui->label_3->hide();
        ui->rows->insertWidget(0, warning);
        ui->rows->insertWidget(1, ui->label_1);
        for (auto* label : {ui->tas_enableLabel, ui->tas_loop_scriptLabel,
                            ui->tas_show_recording_dialogLabel, ui->label_4}) {
            label->setWordWrap(true);
            label->setFont(Spotlight::Font(look.Px(21, 14, 15), 500));
        }
        for (auto* toggle : {ui->tas_enable, ui->tas_loop_script, ui->tas_show_recording_dialog}) {
            toggle->setFixedSize(look.Px(63, 42, 52), look.Px(36, 24, 30));
        }
        ui->folderRow->setDirection(QBoxLayout::TopToBottom);
        ui->folderRow->setSpacing(gap);
        ui->folderRow->setAlignment(ui->tas_path_button, Qt::AlignLeading);
        ui->tas_path_button->setIcon(Spotlight::Icon(u"folder-open", Spotlight::Color::Text(),
                                                     look.Px(22, 15, 16)));
        ui->tas_path_button->setAutoDefault(false);
        const int field_height = look.Px(60, 40, 44);
        ui->tas_path_edit->setStyleSheet(
            QStringLiteral("QLineEdit { background:%1; border:1px solid %2; border-radius:%3px;"
                           "padding:0 14px; min-height:%4px; font:500 %5px 'Lexend'; }"
                           "QLineEdit:focus { border:2px solid %6; }")
                .arg(Spotlight::CssColor(Spotlight::Color::Field()),
                     Spotlight::CssColor(Spotlight::Color::Stroke()))
                .arg(field_height / 2)
                .arg(field_height)
                .arg(look.Px(20, 14, 14))
                .arg(Spotlight::CssColor(Spotlight::Color::Accent())));
        ui->tas_enable->setFocus();
    }

    setFocusPolicy(Qt::ClickFocus);

    connect(ui->tas_path_button, &QPushButton::clicked, this,
            [this] { SetDirectory(DirectoryTarget::TAS, ui->tas_path_edit); });

    LoadConfiguration();
}

ConfigureTasDialog::~ConfigureTasDialog() = default;

void ConfigureTasDialog::LoadConfiguration() {
    ui->tas_path_edit->setText(
        QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::TASDir)));
    ui->tas_enable->setChecked(Settings::values.tas_enable.GetValue());
    ui->tas_loop_script->setChecked(Settings::values.tas_loop.GetValue());
    ui->tas_show_recording_dialog->setChecked(
        Settings::values.tas_show_recording_dialog.GetValue());
}

void ConfigureTasDialog::ApplyConfiguration() {
    Common::FS::SetEdenPath(Common::FS::EdenPath::TASDir, ui->tas_path_edit->text().toStdString());
    Settings::values.tas_enable.SetValue(ui->tas_enable->isChecked());
    Settings::values.tas_loop.SetValue(ui->tas_loop_script->isChecked());
    Settings::values.tas_show_recording_dialog.SetValue(ui->tas_show_recording_dialog->isChecked());
}

void ConfigureTasDialog::SetDirectory(DirectoryTarget target, QLineEdit* edit) {
    QString caption;

    switch (target) {
    case DirectoryTarget::TAS:
        caption = tr("Select TAS Load Directory...");
        break;
    }

    QString str = QtCommon::FilePicker::GetExistingDirectory(this, caption, edit->text());

    if (str.isEmpty()) {
        return;
    }

    if (str.back() != QChar::fromLatin1('/')) {
        str.append(QChar::fromLatin1('/'));
    }

    edit->setText(str);
}

void ConfigureTasDialog::changeEvent(QEvent* event) {
    if (event->type() == QEvent::LanguageChange) {
        RetranslateUI();
    }

    Spotlight::Dialog::changeEvent(event);
}

void ConfigureTasDialog::RetranslateUI() {
    ui->retranslateUi(this);
}

void ConfigureTasDialog::HandleApplyButtonClicked() {
    UISettings::values.configuration_applied = true;
    ApplyConfiguration();
}
