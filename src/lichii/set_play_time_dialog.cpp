// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

#include "frontend_common/play_time_manager.h"
#include "lichii/game_dialog_layout.h"
#include "lichii/set_play_time_dialog.h"
#include "lichii/spotlight/notice.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace {

QSpinBox* AddField(const Spotlight::GameDialogLayout& metrics, QHBoxLayout* row,
                   const QString& label_text, int maximum, const std::string& value) {
    auto* column = new QVBoxLayout;
    column->setSpacing(8);
    auto* label = new QLabel(label_text);
    label->setFont(Spotlight::Font(metrics.active ? metrics.Text() : 13, 600));
    Spotlight::SetTextColor(label, Spotlight::Color::TextSecondary());
    auto* field = new QSpinBox;
    field->setRange(0, maximum);
    field->setButtonSymbols(QAbstractSpinBox::NoButtons);
    field->ensurePolished();
    const int digits = field->fontMetrics().horizontalAdvance(QString::number(maximum));
    if (metrics.active) {
        field->setFont(Spotlight::Font(metrics.Text(), 500));
        metrics.StyleField(field);
        field->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        field->setAccessibleName(label_text);
    } else {
        field->setFixedWidth(std::max(label->sizeHint().width(), digits + 30));
    }
    field->setValue(QString::fromStdString(value).toInt());
    label->setBuddy(field);
    column->addWidget(label);
    column->addWidget(field);
    if (metrics.active) {
        auto* range = new QLabel(QStringLiteral("0–%1").arg(maximum));
        range->setFont(Spotlight::Font(metrics.Text(), 400));
        Spotlight::SetTextColor(range, Spotlight::Color::TextSecondary());
        column->addWidget(range);
    }
    row->addLayout(column);
    return field;
}

} // namespace

SetPlayTimeDialog::SetPlayTimeDialog(QWidget* parent, const QString& title, u64 current_play_time)
    : Spotlight::Dialog(parent) {
    setWindowTitle(tr("Play time"));
    SetIcon(u"clock", Spotlight::Color::Info());
    SetSubtitle(title);
    setModal(true);
    const Spotlight::GameDialogLayout metrics(this);
    metrics.Apply(this, 440);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(metrics.Gap());

    auto* fields = new QHBoxLayout;
    fields->setSpacing(metrics.active ? metrics.Gap() : 10);
    hours = AddField(metrics, fields, tr("Hours"), 9999,
                     PlayTime::PlayTimeManager::GetPlayTimeHours(current_play_time));
    minutes = AddField(metrics, fields, tr("Minutes"), 59,
                       PlayTime::PlayTimeManager::GetPlayTimeMinutes(current_play_time));
    auto* last_row = metrics.active ? new QHBoxLayout : fields;
    seconds = AddField(metrics, last_row, tr("Seconds"), 59,
                       PlayTime::PlayTimeManager::GetPlayTimeSeconds(current_play_time));
    layout->addLayout(fields);
    if (metrics.active) {
        fields->setStretch(0, 1);
        fields->setStretch(1, 1);
        layout->addLayout(last_row);
        hours->setFocus(Qt::TabFocusReason);
    } else {
        fields->addStretch();
    }

    auto* reset = new QPushButton(
        Spotlight::Icon(u"arrow-counter-clockwise", Spotlight::Color::Destructive(), 15),
        tr("Reset to zero…"));
    reset->setProperty("kind", QStringLiteral("destructive"));
    reset->setProperty("compact", true);
    reset->setIconSize({15, 15});
    reset->setAutoDefault(false);
    connect(reset, &QPushButton::clicked, this, [this] {
        hours->setValue(0);
        minutes->setValue(0);
        seconds->setValue(0);
    });
    metrics.StyleButton(reset, false);
    layout->addWidget(reset, 0, metrics.active ? Qt::AlignLeft : Qt::Alignment{});

    error = new Spotlight::Notice;
    error->SetTone(Spotlight::Notice::Tone::Error);
    error->setText(tr("Total play time reached maximum."));
    error->hide();
    layout->addWidget(error);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel);
    if (metrics.active) {
        buttons->button(QDialogButtonBox::Save)->setText(tr("OK"));
        for (auto* button : buttons->buttons()) {
            metrics.StyleButton(button, true);
        }
        error->setFont(Spotlight::Font(metrics.Text(), 400));
    }
    buttons->setContentsMargins(0, 6, 0, 0);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);

    for (QSpinBox* field : {hours, minutes, seconds}) {
        connect(field, &QSpinBox::valueChanged, this, &SetPlayTimeDialog::OnValueChanged);
    }
}

SetPlayTimeDialog::~SetPlayTimeDialog() = default;

u64 SetPlayTimeDialog::GetTotalSeconds() const {
    return static_cast<u64>(hours->value()) * 3600 + static_cast<u64>(minutes->value()) * 60 +
           static_cast<u64>(seconds->value());
}

void SetPlayTimeDialog::OnValueChanged() {
    constexpr u64 max_reasonable_time = 9999ULL * 3600;
    error->setVisible(GetTotalSeconds() > max_reasonable_time);
}
