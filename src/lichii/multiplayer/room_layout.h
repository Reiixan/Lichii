// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <utility>
#include <QGridLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>

#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/dialog.h"
#include "lichii/spotlight/theme.h"

namespace Multiplayer {

struct RoomMetrics {
    explicit RoomMetrics(QSize size)
        : factor(Spotlight::FormFactorForSize(size)), scale(Spotlight::BigPictureTvScale(size)) {}

    int Pixels(int tv, int tablet, int phone) const {
        return factor == Spotlight::BigPictureFormFactor::TV       ? qRound(tv * scale)
               : factor == Spotlight::BigPictureFormFactor::Tablet ? tablet
                                                                   : phone;
    }

    bool Phone() const {
        return factor == Spotlight::BigPictureFormFactor::Phone;
    }

    int Gap() const {
        return Pixels(22, 14, 14);
    }

    int Text() const {
        return Pixels(20, 14, 14);
    }

    void Style(QWidget* body) const {
        const int field = Pixels(60, 40, 44);
        const int action = Pixels(60, 40, 48);
        body->setStyleSheet(
            QStringLiteral(
                "QLabel { font-size: %1px; color: white; }"
                "QLineEdit, QComboBox, QSpinBox, QTextEdit#room_description {"
                " font-size: %1px; min-height: %2px; max-height: %2px; padding: 0 %3px;"
                " border-radius: %4px; background-color: rgba(255,255,255,18);"
                " border: 2px solid rgba(255,255,255,32); color: white; }"
                "QComboBox, QSpinBox { padding-right: 24px; }"
                "QComboBox QAbstractItemView { font-size: %1px; }"
                "QComboBox QAbstractItemView::item { min-height: %2px; }"
                "QPushButton { font-size: %1px; min-height: %5px; padding: 0 %3px;"
                " border-radius: %6px; border: 2px solid rgba(255,255,255,30);"
                " background: rgba(255,255,255,31); color: white; }"
                "QPushButton[kind=\"primary\"] { background: #ff6b95; color: #190c11; }"
                "QPushButton[kind=\"destructive\"] { background: #392732; color: #ffb6ca; }"
                "QPushButton:disabled { color: #92848d; background: #352e34; }"
                "QCheckBox { font-size: %1px; color: white; border: 2px solid transparent;"
                " border-radius: 6px; }"
                "QCheckBox::indicator { width: %7px; height: %7px; }"
                "QPushButton:focus, QLineEdit:focus, QComboBox:focus, QSpinBox:focus,"
                " QTextEdit#room_description:focus, QCheckBox:focus { border: 2px solid #ff6b95; }"
                "QPushButton[kind=\"primary\"]:focus { border: 2px solid white; }")
                .arg(Text())
                .arg(field - 4)
                .arg(Pixels(20, 14, 10))
                .arg(field / 2)
                .arg(action - 4)
                .arg(action / 2)
                .arg(Pixels(30, 20, 22)));
    }

    Spotlight::BigPictureFormFactor factor;
    qreal scale;
};

class RoomForm {
public:
    RoomForm(Spotlight::Dialog* owner, const RoomMetrics& metrics, int tv, int tablet)
        : dialog(owner), root(static_cast<QVBoxLayout*>(owner->layout())),
          desktop_size(owner->size()), desktop_min(owner->minimumSize()),
          desktop_max(owner->maximumSize()) {
        dialog->setMinimumSize(0, 0);
        dialog->setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
        dialog->SetBigPictureCardWidth(
            metrics.Pixels(tv, tablet, dialog->parentWidget()->window()->width()));
        sheet = new QWidget(dialog);
        sheet->setProperty("spotlightBreadcrumb", owner->windowTitle());
        metrics.Style(sheet);
        auto* layout = new QVBoxLayout(sheet);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(metrics.Gap());
        scroll = new QScrollArea(sheet);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidgetResizable(true);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        scroll->setFocusPolicy(Qt::NoFocus);
        auto* body = new QWidget;
        grid = new QGridLayout(body);
        grid->setContentsMargins(0, 0, 0, 0);
        grid->setSpacing(metrics.Gap());
        grid->setColumnStretch(0, 1);
        grid->setColumnStretch(1, 1);
        scroll->setWidget(body);
        scroll->viewport()->setAutoFillBackground(false);
        body->setAutoFillBackground(false);
        layout->addWidget(scroll, 1);
        buttons = new QHBoxLayout;
        buttons->setSpacing(metrics.Pixels(12, 10, 10));
        if (!metrics.Phone()) {
            buttons->addStretch();
        }
        layout->addLayout(buttons);
    }

    void Finish(const RoomMetrics& metrics) {
        while (auto* item = root->takeAt(0)) {
            original_layout.append(item);
        }
        root->addWidget(sheet);
        const int available =
            dialog->parentWidget()->window()->height() - metrics.Pixels(334, 210, 240);
        scroll->setMinimumHeight(qMin(grid->sizeHint().height(), qMax(140, available)));
    }

    ~RoomForm() {
        for (auto* item : original_layout) {
            root->addItem(item);
            if (auto* layout = item->layout()) {
                layout->setParent(root);
            }
        }
        for (auto [widget, slot] : original) {
            widget->setParent(dialog);
            delete root->replaceWidget(slot, widget);
            delete slot;
            widget->show();
        }
        delete sheet;
        dialog->SetBigPictureCardWidth(0);
        dialog->setMinimumSize(desktop_min);
        dialog->setMaximumSize(desktop_max);
        dialog->resize(desktop_size);
    }

    QWidget* Take(QWidget* widget) {
        auto* slot = new QWidget(dialog);
        slot->hide();
        delete root->replaceWidget(widget, slot);
        original.emplaceBack(widget, slot);
        return widget;
    }

    void Field(int row, int column, int span, QLabel* label, QWidget* input,
               QLabel* hint = nullptr) {
        auto* group = new QVBoxLayout;
        group->setSpacing(6);
        group->addWidget(Take(label));
        group->addWidget(Take(input));
        if (hint) {
            group->addWidget(Take(hint));
        }
        group->addStretch();
        grid->addLayout(group, row, column, 1, span);
    }

    QGridLayout* grid{};
    QHBoxLayout* buttons{};

private:
    Spotlight::Dialog* dialog;
    QVBoxLayout* root;
    QSize desktop_size;
    QSize desktop_min;
    QSize desktop_max;
    QWidget* sheet{};
    QScrollArea* scroll{};
    QList<QLayoutItem*> original_layout;
    QList<std::pair<QWidget*, QWidget*>> original;
};

} // namespace Multiplayer
