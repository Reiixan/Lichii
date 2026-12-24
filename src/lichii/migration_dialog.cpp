// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "migration_dialog.h"

#include <QAbstractButton>
#include <QCheckBox>
#include <QLabel>
#include <QPushButton>
#include <QTextLayout>

#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"
#include "lichii/tools_dialog_layout.h"

namespace {

// A check box or radio indicator and the gap after it, so a description lines up with the text.
constexpr int OptionIndent = 30;

} // namespace

MigrationDialog::MigrationDialog(QWidget* parent) : Spotlight::Dialog(parent) {
    const Spotlight::ToolsDialogLayout look(this);
    SetIcon(look.active ? u"arrows-left-right" : u"arrow-square-out",
            look.active ? Spotlight::Color::Accent() : Spotlight::Color::Success());
    SetCardWidth(look.CardWidth(600));

    QVBoxLayout* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(20);

    m_boxes = new QVBoxLayout;
    m_boxes->setSpacing(look.active ? look.Px(22, 14, 14) : 12);
    m_buttons = new QHBoxLayout;
    m_buttons->setContentsMargins(0, 6, 0, 0);
    m_buttons->setSpacing(10);
    if (!look.phone) {
        m_buttons->addStretch(1);
    }

    layout->addLayout(m_boxes);
    layout->addLayout(m_buttons);
}

MigrationDialog::~MigrationDialog() = default;

void MigrationDialog::setText(const QString& text) {
    SetSubtitle(text);
}

void MigrationDialog::addField(const QString& label, QWidget* field) {
    const Spotlight::ToolsDialogLayout look(this);
    auto* column = new QVBoxLayout;
    column->setSpacing(8);
    auto* caption = new QLabel(label);
    caption->setFont(Spotlight::Font(13, 600));
    Spotlight::SetTextColor(caption, Spotlight::Color::TextSecondary());
    caption->setBuddy(field);
    if (look.active) {
        caption->setFont(Spotlight::Font(look.Px(21, 14, 15), 600));
        field->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        if (!look.phone) {
            column->setDirection(QBoxLayout::LeftToRight);
            column->addWidget(caption, 2);
            column->addWidget(field, 3);
            m_boxes->addLayout(column);
            return;
        }
    }
    column->addWidget(caption);
    column->addWidget(field);
    m_boxes->addLayout(column);
}

void MigrationDialog::addOption(QAbstractButton* option, const QString& description) {
    const Spotlight::ToolsDialogLayout look(this);
    auto* column = new QVBoxLayout;
    column->setSpacing(0);
    option->setFont(Spotlight::Font(14, 600));
    column->addWidget(option);
    auto* detail = new QLabel(description);
    detail->setFont(Spotlight::Font(13, 400));
    detail->setWordWrap(true);
    detail->setContentsMargins(OptionIndent, 0, 0, 0);
    Spotlight::SetTextColor(detail, Spotlight::Color::TextSecondary());
    column->addWidget(detail);
    if (look.active) {
        auto* card = new QWidget;
        card->setObjectName(QStringLiteral("migrationChoice"));
        card->setAttribute(Qt::WA_StyledBackground);
        card->setLayout(column);
        const int x = look.Px(17, 11, 12);
        const int y = look.Px(12, 8, 9);
        column->setContentsMargins(x, y, x, y);
        option->setFont(Spotlight::Font(look.Px(21, 14, 15), 600));
        detail->setFont(Spotlight::Font(look.Px(20, 14, 14), 400));
        const auto highlight = [card, look](bool selected) {
            card->setStyleSheet(
                QStringLiteral("#migrationChoice {background:%1; border:1px solid %2; "
                               "border-radius:%3px;}")
                    .arg(Spotlight::CssColor(selected ? Spotlight::Color::AccentSoft()
                                                      : Spotlight::Color::FillFaint()),
                         Spotlight::CssColor(selected ? Spotlight::Color::Accent()
                                                      : Spotlight::Color::StrokeSubtle()))
                    .arg(look.Px(17, 11, 12)));
        };
        connect(option, &QAbstractButton::toggled, card, highlight);
        highlight(option->isChecked());
        m_boxes->addWidget(card);
    } else {
        m_boxes->addLayout(column);
    }
}

void MigrationDialog::addBox(QWidget* box) {
    const Spotlight::ToolsDialogLayout look(this);
    if (auto* check = qobject_cast<QCheckBox*>(box); look.active && check) {
        check->setFont(Spotlight::Font(look.Px(21, 14, 15), 500));
        check->setAccessibleName(check->text());
        QTextLayout text(check->text(), check->font());
        QStringList lines;
        text.beginLayout();
        for (auto line = text.createLine(); line.isValid(); line = text.createLine()) {
            line.setLineWidth(look.CardWidth(600) - look.Px(150, 96, 82));
            lines << check->text().mid(line.textStart(), line.textLength()).trimmed();
        }
        text.endLayout();
        check->setText(lines.join(u'\n'));
    }
    m_boxes->addWidget(box);
}

QAbstractButton* MigrationDialog::addButton(const QString& text, const bool reject) {
    QPushButton* button = new QPushButton(text, this);
    if (reject) {
        button->setProperty("kind", QStringLiteral("ghost"));
        button->setAutoDefault(false);
        m_buttons->insertWidget(0, button);
    } else {
        button->setIcon(Spotlight::Icon(u"download-simple", Spotlight::Color::OnAccent(), 15));
        button->setIconSize({15, 15});
        button->setDefault(true);
        m_buttons->addWidget(button);
    }

    connect(button, &QAbstractButton::clicked, this, [this, button, reject]() {
        m_clickedButton = button;

        if (reject) {
            this->reject();
        } else {
            this->accept();
        }
    });
    return button;
}

QAbstractButton* MigrationDialog::clickedButton() const {
    return m_clickedButton;
}
