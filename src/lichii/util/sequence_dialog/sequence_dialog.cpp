// SPDX-FileCopyrightText: 2018 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <QCheckBox>
#include <QComboBox>
#include <QGridLayout>
#include <QKeySequenceEdit>
#include <QLineEdit>
#include "lichii/configuration/settings_dialog.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/util/sequence_dialog/sequence_dialog.h"

namespace {

class KeyWell final : public QWidget {
public:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setBrush(QColor(0xff, 0xff, 0xff, 0x08));
        painter.setPen(QPen(QColor(0xff, 0x6b, 0x95, 0x80), 2, Qt::DashLine));
        const QRectF bounds = QRectF(rect()).adjusted(1, 1, -1, -1);
        painter.drawRoundedRect(bounds, Spotlight::Radius::Panel + 2, Spotlight::Radius::Panel + 2);
    }
};

void AddKeyPicker(QVBoxLayout* layout, QKeySequenceEdit* edit) {
    auto* keys = new QComboBox(edit);
    keys->hide();
    const auto add = [keys](int key) {
        keys->addItem(QKeySequence(key).toString(QKeySequence::NativeText), key);
    };
    for (int key = Qt::Key_F1; key <= Qt::Key_F24; ++key) {
        add(key);
    }
    for (int key = Qt::Key_A; key <= Qt::Key_Z; ++key) {
        add(key);
    }
    for (int key = Qt::Key_Space; key <= Qt::Key_AsciiTilde; ++key) {
        if (!(key >= Qt::Key_A && key <= Qt::Key_Z) && !(key >= 'a' && key <= 'z')) {
            add(key);
        }
    }
    for (auto key : {Qt::Key_Escape, Qt::Key_Tab, Qt::Key_Backspace, Qt::Key_Return,
                     Qt::Key_Enter, Qt::Key_Insert, Qt::Key_Delete, Qt::Key_Home, Qt::Key_End,
                     Qt::Key_Left, Qt::Key_Right, Qt::Key_Up, Qt::Key_Down, Qt::Key_PageUp,
                     Qt::Key_PageDown, Qt::Key_Pause, Qt::Key_Print, Qt::Key_Menu}) {
        add(key);
    }
    keys->setCurrentIndex(-1);
    auto* picker = Spotlight::SettingsPage::BindCombo(keys, SequenceDialog::tr("Choose key"));
    picker->setAccessibleName(SequenceDialog::tr("Choose key"));
    layout->addWidget(picker, 0, Qt::AlignCenter);
    auto* modifiers = new QHBoxLayout;
    layout->addLayout(modifiers);
    static constexpr std::array flags{Qt::ControlModifier, Qt::AltModifier, Qt::ShiftModifier,
                                      Qt::MetaModifier};
    std::array<QCheckBox*, flags.size()> boxes;
    for (size_t i = 0; i < flags.size(); ++i) {
        const auto flag = flags[i];
        const auto name = QKeySequence(QKeyCombination(flag, Qt::Key_A))
                              .toString(QKeySequence::NativeText)
                              .chopped(1)
                              .remove(u'+');
        auto* box = new QCheckBox(name);
        boxes[i] = box;
        box->setStyleSheet(QStringLiteral("QCheckBox { border: 2px solid transparent; "
                                          "border-radius: 6px; padding: 2px; } "
                                          "QCheckBox:focus { border-color: %1; }")
                               .arg(Spotlight::CssColor(Spotlight::Color::Accent())));
        box->setFocusPolicy(Qt::StrongFocus);
        modifiers->addWidget(box);
        QObject::connect(edit, &QKeySequenceEdit::keySequenceChanged, box,
                         [box, flag](const QKeySequence& seq) {
                             box->setChecked(!seq.isEmpty() && seq[0].keyboardModifiers().testFlag(flag));
                         });
    }
    const auto update = [edit, keys, boxes] {
        if (keys->currentIndex() < 0) {
            return;
        }
        Qt::KeyboardModifiers mods;
        for (size_t i = 0; i < boxes.size(); ++i) {
            mods.setFlag(flags[i], boxes[i]->isChecked());
        }
        const auto key = static_cast<Qt::Key>(keys->currentData().toInt());
        edit->setKeySequence(QKeyCombination(mods, key));
    };
    QObject::connect(keys, &QComboBox::activated, edit, update);
    for (auto* box : boxes) {
        QObject::connect(box, &QCheckBox::clicked, edit, update);
    }
    QObject::connect(edit, &QKeySequenceEdit::keySequenceChanged, keys,
                     [keys](const QKeySequence& seq) {
                         const int index = seq.isEmpty() ? -1 : keys->findData(int(seq[0].key()));
                         keys->setCurrentIndex(index);
                     });
    edit->setFocusPolicy(Qt::ClickFocus);
    picker->setFocus(Qt::TabFocusReason);
}

} // namespace

SequenceDialog::SequenceDialog(QWidget* parent, const QString& action)
    : Spotlight::Dialog(parent, Chrome::Content) {
    using namespace SettingsCard;
    auto* layout = Layout(*this, 440);
    Header(*this, *layout, tr("Enter a hotkey"), QStringLiteral("keyboard"),
           IsBigPictureActive() ? tr("%1 · Choose a key and modifiers").arg(action)
                                : tr("%1 · Press the new key combination").arg(action), true,
           Spotlight::SettingsColor::Gold());

    auto* well = new KeyWell;
    well->setFixedHeight(92);
    auto* stack = new QGridLayout(well);
    stack->setContentsMargins(4, 4, 4, 4);
    key_sequence = new QKeySequenceEdit;
    key_sequence->setMaximumSequenceLength(1);
    key_sequence->setAccessibleName(tr("Press the new key combination"));
    key_sequence->setStyleSheet(
        QStringLiteral("QKeySequenceEdit, QLineEdit { background: transparent; border: none; "
                       "color: transparent; selection-background-color: transparent; "
                       "selection-color: transparent; }"));
    key_sequence->findChild<QLineEdit*>()->setPlaceholderText({});
    stack->addWidget(key_sequence, 0, 0);
    auto* preview = new QWidget;
    preview->setAttribute(Qt::WA_TransparentForMouseEvents);
    auto* caps = new QHBoxLayout(preview);
    caps->setContentsMargins(0, 0, 0, 0);
    caps->setSpacing(4);
    stack->addWidget(preview, 0, 0, Qt::AlignCenter);
    layout->addWidget(well);

    if (IsBigPictureActive()) {
        AddKeyPicker(layout, key_sequence);
    } else {
        key_sequence->setFocus();
    }
    auto* footer = new QHBoxLayout;
    footer->setSpacing(10);
    footer->setContentsMargins(0, 6, 0, 0);
    footer->addStretch();
    auto* cancel = new Button(tr("Cancel"), ButtonKind::Control);
    auto* okay = new Button(tr("OK"), ButtonKind::Accent);
    footer->addWidget(cancel);
    footer->addWidget(okay);
    layout->addLayout(footer);

    const auto render_keys = [caps, okay](const QKeySequence& sequence) {
        while (auto* item = caps->takeAt(0)) {
            delete item->widget();
            delete item;
        }
        const QString formatted = sequence.toString(QKeySequence::NativeText);
        if (formatted.isEmpty()) {
            caps->addWidget(Text(IsBigPictureActive() ? tr("Choose a key")
                                                      : tr("Press the new key combination"),
                                 14, 400, Color::TextSecondary()));
        } else {
            auto remaining = QStringView(formatted);
            for (qsizetype separator = remaining.indexOf(u'+');
                 separator > 0 && separator < remaining.size() - 1;
                 separator = remaining.indexOf(u'+')) {
                caps->addWidget(new KeyCap(remaining.first(separator).toString()));
                remaining = remaining.sliced(separator + 1);
            }
            caps->addWidget(new KeyCap(remaining.toString()));
        }
        okay->setEnabled(!sequence.isEmpty());
    };
    render_keys({});
    connect(key_sequence, &QKeySequenceEdit::keySequenceChanged, this, render_keys);
    connect(cancel, &QAbstractButton::clicked, this, &QDialog::reject);
    connect(okay, &QAbstractButton::clicked, this, &QDialog::accept);
    adjustSize();
}

QKeySequence SequenceDialog::GetSequence() const {
    return key_sequence->keySequence();
}

void SequenceDialog::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        if (auto* focused = qobject_cast<QAbstractButton*>(focusWidget())) {
            focused->click();
            return;
        }
    }
    Dialog::keyPressEvent(event);
}
