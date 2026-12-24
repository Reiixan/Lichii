// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <type_traits>

#include <QAbstractButton>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QDialog>
#include <QGridLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPointer>
#include <QTextEdit>
#include <QVBoxLayout>

#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/controller_keyboard.h"
#include "lichii/spotlight/theme.h"

namespace Spotlight {
namespace {

constexpr QStringView Lower = u"1234567890-"
                              u"qwertyuiop/"
                              u"asdfghjkl;'"
                              u"zxcvbnm,.\\="
                              u"[]`";
constexpr QStringView Upper = u"!@#$%^&*()_"
                              u"QWERTYUIOP?"
                              u"ASDFGHJKL:\""
                              u"ZXCVBNM<>|+"
                              u"{}~";
constexpr int Columns = 11;
static_assert(Lower.size() == Upper.size() && Lower.size() == 4 * Columns + 3);

class Key final : public QAbstractButton {
public:
    explicit Key(const QString& label, QWidget* parent) : QAbstractButton(parent) {
        setText(label);
        setFocusPolicy(Qt::StrongFocus);
    }

    void paintEvent(QPaintEvent*) override {
        const bool accent = isChecked() || objectName() == QStringLiteral("keyboardOk");
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const qreal border = std::max(1.5, height() * 0.045);
        const qreal radius = height() * 0.24;
        painter.setPen(hasFocus() ? QPen(Color::Text(), border) : Qt::NoPen);
        painter.setBrush(accent                     ? Color::Accent()
                         : isDown() || underMouse() ? Color::ControlHover()
                                                    : Color::Fill());
        painter.drawRoundedRect(
            QRectF(rect()).adjusted(border / 2, border / 2, -border / 2, -border / 2), radius,
            radius);
        if (!icon().isNull()) {
            icon().paint(&painter, rect().adjusted(0, height() / 4, 0, -height() / 4));
        } else {
            painter.setPen(accent ? Color::OnAccent() : Color::Text());
            painter.drawText(rect(), Qt::AlignCenter, text());
        }
    }
};

template <typename Editor>
class Draft final : public Editor {
public:
    bool event(QEvent* event) override {
        if constexpr (std::is_same_v<Editor, QLineEdit>) {
            if (event->type() == QEvent::WindowActivate && this->hasSelectedText()) {
                return QWidget::event(event);
            }
        }
        return Editor::event(event);
    }

    void Press(Qt::Key key, const QString& text = {}) {
        QKeyEvent event(QEvent::KeyPress, key, Qt::NoModifier, text);
        this->keyPressEvent(&event);
    }

    void paintEvent(QPaintEvent* event) override {
        Editor::paintEvent(event);
        if constexpr (std::is_same_v<Editor, QLineEdit>) {
            if (this->hasSelectedText() || this->echoMode() == QLineEdit::NoEcho) {
                return;
            }
            QPainter painter(this);
            const QRect cursor = this->cursorRect();
            painter.fillRect(cursor.center().x(), cursor.y(), 2, cursor.height(), Color::Accent());
        } else if (!this->textCursor().hasSelection()) {
            QPainter painter(this->viewport());
            const QRect cursor = this->cursorRect();
            painter.fillRect(cursor.x(), cursor.y(), 2, cursor.height(), Color::Accent());
        }
    }
};

class ControllerKeyboard final : public QDialog {
public:
    template <typename Editor>
    ControllerKeyboard(QWidget* target, Draft<Editor>* draft)
        : QDialog(target->window(), Qt::Dialog | Qt::FramelessWindowHint) {
        setObjectName(QStringLiteral("spotlightControllerKeyboard"));
        setAttribute(Qt::WA_DeleteOnClose);
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_KeyboardFocusChange);
        setStyleSheet(QStringLiteral("background: transparent;"));
        QWidget* host = parentWidget();
        while (host->parentWidget()) {
            host = host->parentWidget()->window();
        }
        const QRect area = host->geometry();
        setGeometry(area);
        const auto factor = FormFactorForSize(area.size());
        const bool phone = factor == BigPictureFormFactor::Phone;
        const bool tv = factor == BigPictureFormFactor::TV;
        const qreal scale = tv ? BigPictureTvScale(area.size()) : 1.0;
        const auto px = [=](int large, int medium, int small) {
            return tv ? qRound(large * scale) : phone ? small : medium;
        };
        const int width = std::min(area.width(), px(1180, 720, area.width()));
        const int inset = std::min(px(48, 28, 14), area.height() / 24);
        const int gap = px(6, 4, 2);
        const auto title =
            draft->placeholderText().isEmpty() ? tr("Enter text") : draft->placeholderText();
        setWindowTitle(title);
        auto* overlay = new QVBoxLayout(this);
        overlay->setContentsMargins(0, 0, 0, 0);
        card = new QWidget(this);
        card->setFixedWidth(width);
        radius = px(32, 22, 18);
        overlay->addWidget(card, 0, phone ? Qt::AlignBottom : Qt::AlignCenter);
        auto* column = new QVBoxLayout(card);
        column->setContentsMargins(inset, inset, inset, inset);
        column->setSpacing(std::min(px(16, 10, 9), area.height() / 50));
        auto* header = new QHBoxLayout;
        header->addStretch();
        auto* icon = new QLabel(card);
        icon->setPixmap(
            IconPixmap(u"keyboard", px(36, 24, 22), Color::Accent(), devicePixelRatioF()));
        header->addWidget(icon);
        auto* heading = new QLabel(card);
        heading->setTextFormat(Qt::PlainText);
        heading->setFont(DisplayFont(px(40, 26, 22)));
        heading->setText(heading->fontMetrics().elidedText(title, Qt::ElideRight,
                                                           width - 2 * inset - px(60, 42, 36)));
        header->addWidget(heading);
        header->addStretch();
        column->addLayout(header);

        auto* entry = new QHBoxLayout;
        constexpr bool single_line = std::is_same_v<Editor, QLineEdit>;
        const int height =
            single_line ? px(62, 42, 40) : std::min(px(108, 72, 68), area.height() / 6);
        draft->setFocusPolicy(Qt::NoFocus);
        draft->setAttribute(Qt::WA_TransparentForMouseEvents);
        draft->setStyleSheet(QStringLiteral("QLineEdit, QPlainTextEdit { background:%1; color:%2;"
                                            "border:2px solid %3; border-radius:%4px;"
                                            "padding:0 %5px; font:500 %6px 'Lexend';"
                                            "min-height:%7px; max-height:%7px; }")
                                 .arg(CssColor(Color::Fill()), CssColor(Color::Text()),
                                      CssColor(Color::WithAlpha(Color::Accent(), 0x99)))
                                 .arg(px(26, 18, 15))
                                 .arg(px(20, 12, 8))
                                 .arg(px(21, 15, 15))
                                 .arg(height - 4));
        entry->addWidget(draft, 1);
        column->addLayout(entry);
        if constexpr (single_line) {
            auto* status = new QLabel(card);
            status->setFont(Font(px(19, 14, 12)));
            entry->addWidget(status);
            const auto update_status = [draft, status] {
                if (!draft->hasAcceptableInput()) {
                    status->setText(tr("Invalid input"));
                } else if (draft->maxLength() < 32767 && draft->echoMode() == QLineEdit::Normal) {
                    status->setText(
                        QStringLiteral("%1/%2").arg(draft->text().size()).arg(draft->maxLength()));
                } else {
                    status->clear();
                }
            };
            connect(draft, &QLineEdit::textChanged, status, update_status);
            update_status();
        }

        auto* cues = new BigPictureCueBar(card);
        cues->SetEmbedded(true);
        cues->SetFormFactor(phone ? BigPictureFormFactor::Tablet : factor);
        cues->SetScale(scale);
        cues->SetCues({{ControllerGlyph::A, tr("Select")}, {ControllerGlyph::B, tr("Cancel")}});
        const int grid_width = width - 2 * inset;
        const int grid_height = area.height() - 2 * inset - 3 * column->spacing() - height -
                                header->sizeHint().height() - cues->sizeHint().height();
        const int unit =
            std::max(16, std::min({px(64, 42, 40), (grid_width + gap) * 2 / (2 * Columns + 3),
                                   (grid_height + gap) / 5}));
        column->addLayout(BuildKeys(draft, unit, gap, px(21, 14, 13)));
        column->addWidget(cues, 0, Qt::AlignHCenter);
        connect(target, &QObject::destroyed, this, &QDialog::reject);
        auto* previous = QApplication::focusWidget();
        if (!previous) {
            previous = target;
        }
        connect(
            this, &QDialog::finished, previous,
            [previous] {
                if (previous->isVisible() && previous->isEnabled()) {
                    if (!QApplication::activeWindow()) {
                        previous->window()->activateWindow();
                    }
                    previous->setFocus(Qt::OtherFocusReason);
                }
            },
            Qt::QueuedConnection);
    }

private:
    template <typename Editor>
    QGridLayout* BuildKeys(Draft<Editor>* draft, int unit, int gap, int font_size) {
        const int key = unit - gap;
        const int font = std::min(font_size, qRound(key * 0.46));
        auto* grid = new QGridLayout;
        grid->setSpacing(gap);
        grid->setAlignment(Qt::AlignCenter);
        const auto add = [&](int row, int col, const QString& text, int span = 1) {
            auto* button = new Key(text, card);
            button->setFixedSize(col == Columns ? unit * 3 / 2 - gap : unit * span - gap, key);
            button->setFont(Font(col == Columns ? std::min(font, qRound(unit * 0.35)) : font, 600));
            grid->addWidget(button, row, col, 1, span);
            return button;
        };
        auto* shift = add(3, Columns, tr("Shift"));
        shift->setCheckable(true);
        for (int i = 0; i < Lower.size(); ++i) {
            auto* button = add(i / Columns, i % Columns, QString(Lower[i]));
            connect(shift, &Key::toggled, button,
                    [button, i](bool on) { button->setText(QString(on ? Upper[i] : Lower[i])); });
            connect(button, &Key::clicked, draft,
                    [draft, button] { draft->Press(Qt::Key_unknown, button->text()); });
            if (i == Columns) {
                button->setFocus(Qt::TabFocusReason);
            }
        }
        const auto add_icon = [&](int row, int col, QStringView image, const QString& name,
                                  Qt::Key code) {
            auto* button = add(row, col, {});
            button->setAccessibleName(name);
            button->setIcon(Icon(image, Color::Text, key / 2));
            connect(button, &Key::clicked, draft, [draft, code] { draft->Press(code); });
        };
        add_icon(0, Columns, u"backspace", tr("Backspace"), Qt::Key_Backspace);
        add_icon(4, 9, u"arrow-left", tr("Move left"), Qt::Key_Left);
        add_icon(4, 10, u"arrow-right", tr("Move right"), Qt::Key_Right);
        connect(add(4, 3, tr("Space"), 6), &Key::clicked, draft,
                [draft] { draft->Press(Qt::Key_Space, QStringLiteral(" ")); });
        if constexpr (std::is_same_v<Editor, QLineEdit>) {
            connect(add(1, Columns, tr("Clear")), &Key::clicked, draft, &QLineEdit::clear);
        } else {
            connect(add(1, Columns, tr("Return")), &Key::clicked, draft,
                    [draft] { draft->Press(Qt::Key_Return); });
        }
        auto* ok = add(2, Columns, tr("OK"));
        ok->setObjectName(QStringLiteral("keyboardOk"));
        connect(ok, &Key::clicked, this, &ControllerKeyboard::accept);
        connect(add(4, Columns, tr("Cancel")), &Key::clicked, this, &QDialog::reject);
        return grid;
    }

    void accept() override {
        if (auto* input = findChild<QLineEdit*>(); !input || input->hasAcceptableInput()) {
            QDialog::accept();
        }
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.fillRect(rect(), Color::WithAlpha(Color::DialogScrim(), 0x99));
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setBrush(Color::DialogSolid());
        painter.setPen(Color::WindowOutline());
        painter.drawRoundedRect(card->geometry(), radius, radius);
    }

    QWidget* card;
    int radius;
};

bool OpenLine(QLineEdit* target) {
    if (!target || target->isReadOnly()) {
        return false;
    }
    auto* draft = new Draft<QLineEdit>;
    draft->setEchoMode(target->echoMode() == QLineEdit::PasswordEchoOnEdit ? QLineEdit::Password
                                                                           : target->echoMode());
    draft->setPlaceholderText(target->placeholderText());
    draft->setMaxLength(target->maxLength());
    draft->setInputMask(target->inputMask());
    draft->setValidator(target->validator());
    draft->setText(target->text());
    auto* dialog = new ControllerKeyboard(target, draft);
    if (target->hasSelectedText()) {
        draft->setSelection(target->selectionStart(), target->selectionLength());
    } else {
        draft->setCursorPosition(target->cursorPosition());
    }
    QObject::connect(dialog, &QDialog::accepted, target, [target, draft] {
        if (target->isReadOnly() || !target->isEnabled() || draft->text() == target->text()) {
            return;
        }
        QPointer<QAbstractSpinBox> spin = qobject_cast<QAbstractSpinBox*>(target->parentWidget());
        target->selectAll();
        target->insert(draft->text());
        if (spin) {
            spin->interpretText();
        }
    });
    dialog->open();
    return true;
}

template <typename Editor>
bool OpenMultiline(Editor* target) {
    if (target->isReadOnly()) {
        return false;
    }
    auto* draft = new Draft<QPlainTextEdit>;
    draft->setPlaceholderText(target->placeholderText());
    draft->setPlainText(target->toPlainText());
    auto cursor = draft->textCursor();
    cursor.setPosition(target->textCursor().anchor());
    cursor.setPosition(target->textCursor().position(), QTextCursor::KeepAnchor);
    draft->setTextCursor(cursor);
    auto* dialog = new ControllerKeyboard(target, draft);
    QObject::connect(dialog, &QDialog::accepted, target, [target, draft] {
        if (!target->isReadOnly() && target->isEnabled() &&
            target->toPlainText() != draft->toPlainText()) {
            target->selectAll();
            target->insertPlainText(draft->toPlainText());
        }
    });
    dialog->open();
    return true;
}

} // namespace

bool OpenControllerKeyboard(QWidget* focused) {
    if (!focused || !focused->isEnabled()) {
        return false;
    }
    if (auto* spin = qobject_cast<QAbstractSpinBox*>(focused)) {
        return OpenLine(spin->findChild<QLineEdit*>());
    }
    if (auto* plain = qobject_cast<QPlainTextEdit*>(focused)) {
        return OpenMultiline(plain);
    }
    if (auto* text = qobject_cast<QTextEdit*>(focused)) {
        return OpenMultiline(text);
    }
    return OpenLine(qobject_cast<QLineEdit*>(focused));
}

} // namespace Spotlight
