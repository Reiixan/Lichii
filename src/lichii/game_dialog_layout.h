// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QAbstractButton>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QTextLayout>
#include <QVBoxLayout>

#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/dialog.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {

struct GameDialogLayout {
    explicit GameDialogLayout(const QWidget* child) {
        if (!IsBigPictureActive()) {
            return;
        }
        const QWidget* root = child;
        while (root->parentWidget()) {
            root = root->parentWidget();
        }
        const QSize size =
            root != child && root->isVisible() ? root->size() : child->screen()->size();
        const auto factor = FormFactorForSize(size);
        active = true;
        phone = factor == BigPictureFormFactor::Phone;
        tv = factor == BigPictureFormFactor::TV;
        scale = tv ? BigPictureTvScale(size) : 1.0;
        width = phone ? size.width() : qMin(Px(1000, 620), size.width() - 64);
        content_width = width - 2 * Px(48, phone ? 20 : 28);
        body_height = qMax(120, size.height() - Px(380, phone ? 270 : 290));
    }

    int Px(int television, int compact) const {
        return tv ? qRound(television * scale) : compact;
    }

    int Gap() const {
        return Px(22, 14);
    }

    int Text() const {
        return Px(20, 14);
    }

    int ButtonText() const {
        return Px(21, phone ? 15 : 14);
    }

    int FieldHeight() const {
        return Px(60, phone ? 44 : 40);
    }

    int ButtonHeight() const {
        return Px(60, phone ? 48 : 40);
    }

    void Apply(Dialog* dialog, int desktop_width) const {
        if (active) {
            dialog->SetBigPictureCardWidth(width);
        } else {
            dialog->SetCardWidth(desktop_width);
        }
    }

    void StyleButton(QAbstractButton* button, bool primary_row) const {
        if (!active) {
            return;
        }
        const int height = primary_row ? ButtonHeight() : Px(54, phone ? 40 : 36);
        if (auto* pill = qobject_cast<PillButton*>(button)) {
            pill->SetButtonHeight(height, ButtonText());
        } else {
            button->setStyleSheet(
                QStringLiteral("QPushButton { font-size: %1px; border-radius: %2px; "
                               "min-height: %4px; max-height: %4px; padding: 0 %3px; }"
                               "QPushButton:focus { border-color: white; }")
                    .arg(ButtonText())
                    .arg(height / 2)
                    .arg(Px(25, phone ? 10 : 16))
                    .arg(height - 2));
        }
        button->setFixedHeight(height);
        button->setFont(Font(ButtonText(), 600));
        button->setFocusPolicy(Qt::StrongFocus);
    }

    void StyleField(QWidget* field) const {
        if (!active) {
            return;
        }
        field->setFixedHeight(FieldHeight());
        field->setStyleSheet(
            QStringLiteral(
                "QLineEdit[frame=\"true\"], QAbstractSpinBox, QComboBox { font-size: %1px; "
                "border-radius: %2px; min-height: %3px; max-height: %3px; }")
                .arg(Text())
                .arg(FieldHeight() / 2)
                .arg(FieldHeight() - 2));
    }

    void WrapCheck(QAbstractButton* check) const {
        const QString text = check->text();
        check->setAccessibleName(text);
        check->setFont(Font(Text(), 500));
        check->setStyleSheet(QStringLiteral("QCheckBox { font-size: %1px; }").arg(Text()));
        QTextLayout layout(text, check->font());
        QStringList lines;
        layout.beginLayout();
        for (auto line = layout.createLine(); line.isValid(); line = layout.createLine()) {
            line.setLineWidth(content_width - Px(100, 72));
            lines.append(text.mid(line.textStart(), line.textLength()).trimmed());
        }
        layout.endLayout();
        check->setText(lines.join(QLatin1Char('\n')));
    }

    bool active{};
    bool phone{};
    bool tv{};
    qreal scale{1.0};
    int width{};
    int content_width{};
    int body_height{};
};

class GameDialogScroll final : public QScrollArea {
public:
    GameDialogScroll(QWidget* content, const GameDialogLayout& metrics)
        : available{metrics.content_width, metrics.body_height} {
        setWidgetResizable(true);
        setFrameShape(QFrame::NoFrame);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setWidget(content);
        viewport()->setAutoFillBackground(false);
        content->setAutoFillBackground(false);
        setFocusPolicy(Qt::NoFocus);
    }

    QSize sizeHint() const override {
        const int height = widget()->hasHeightForWidth()
                               ? widget()->heightForWidth(available.width())
                               : widget()->sizeHint().height();
        return {available.width(), qBound(0, height, available.height())};
    }

private:
    QSize available;
};

class GameDialogChoice final : public QAbstractButton {
public:
    GameDialogChoice(const GameDialogLayout& metrics, const QString& title, const QString& detail,
                     QWidget* parent)
        : QAbstractButton(parent), inset{metrics.Px(17, metrics.phone ? 12 : 11)},
          diameter{metrics.Px(30, metrics.phone ? 22 : 20)} {
        setCheckable(true);
        setAccessibleName(title);
        setAccessibleDescription(detail);
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::PointingHandCursor);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        setMinimumWidth(1);
        auto* labels = new QVBoxLayout(this);
        const int vertical = metrics.Px(13, metrics.phone ? 9 : 8);
        labels->setContentsMargins(inset + diameter + metrics.Px(15, 10), vertical, inset,
                                   vertical);
        labels->setSpacing(2);
        auto* name = new QLabel(title, this);
        name->setFont(Font(metrics.ButtonText(), 600));
        SetTextColor(name, Color::Text());
        auto* about = new QLabel(detail, this);
        about->setFont(Font(metrics.Text(), 400));
        SetTextColor(about, Color::TextSecondary());
        for (auto* label : {name, about}) {
            label->setTextFormat(Qt::PlainText);
            label->setWordWrap(true);
            label->setAttribute(Qt::WA_TransparentForMouseEvents);
            labels->addWidget(label);
        }
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        if (!isEnabled()) {
            painter.setOpacity(0.45);
        }
        const QRectF frame = QRectF(rect()).adjusted(1, 1, -1, -1);
        QColor fill = Color::Accent();
        fill.setAlpha(0x24);
        painter.setPen(QPen(isChecked() ? Color::Accent() : Color::StrokeSubtle(), 1));
        painter.setBrush(isChecked() ? fill : underMouse() ? Color::Fill() : Color::FillFaint());
        painter.drawRoundedRect(frame, inset, inset);
        painter.setPen(QPen(isChecked() ? Color::Accent() : Color::Stroke(), 2));
        painter.setBrush(Qt::NoBrush);
        const QRectF mark(inset, (height() - diameter) / 2.0, diameter, diameter);
        painter.drawEllipse(mark);
        if (isChecked()) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(Color::Accent());
            painter.drawEllipse(mark.center(), diameter / 4.0, diameter / 4.0);
        }
        if (HasKeyboardFocus(this)) {
            PaintBigPictureFocusRing(painter, frame, inset);
        }
    }

private:
    int inset;
    int diameter;
};

} // namespace Spotlight
