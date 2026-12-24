// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QHBoxLayout>
#include <QLabel>
#include <QSlider>

#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace ConfigurationShared {

inline void UseInputStepper(QHBoxLayout* row, QLabel* name, QSlider* slider, QLabel* value) {
    name->setMinimumWidth(0);
    name->setWordWrap(true);
    slider->hide();
    auto* field = new QFrame;
    field->setObjectName(QStringLiteral("inputStepper"));
    field->setStyleSheet(Spotlight::ResolveStyleSheet(QStringLiteral(
        "QFrame#inputStepper { background: @fill@; border-radius: 17px; }")));
    auto* controls = new QHBoxLayout(field);
    controls->setContentsMargins(4, 4, 4, 4);
    controls->setSpacing(2);
    auto* minus = new Spotlight::CircleButton(QStringLiteral("minus"), 26);
    auto* plus = new Spotlight::CircleButton(QStringLiteral("plus"), 26);
    minus->setAccessibleName(QObject::tr("Decrease %1").arg(name->text()));
    plus->setAccessibleName(QObject::tr("Increase %1").arg(name->text()));
    for (auto* step : {minus, plus}) {
        step->setFocusPolicy(Qt::StrongFocus);
        step->setAutoRepeat(true);
    }
    value->setAlignment(Qt::AlignCenter);
    controls->addWidget(minus);
    controls->addWidget(value);
    controls->addWidget(plus);
    row->addWidget(field);
    QObject::connect(minus, &QAbstractButton::clicked, slider,
                     [slider] { slider->triggerAction(QAbstractSlider::SliderSingleStepSub); });
    QObject::connect(plus, &QAbstractButton::clicked, slider,
                     [slider] { slider->triggerAction(QAbstractSlider::SliderSingleStepAdd); });
}

} // namespace ConfigurationShared
