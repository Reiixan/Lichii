// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <utility>
#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>
#include "common/settings.h"
#include "lichii/configuration/shared_widget.h"
#include "lichii/spotlight/dialog.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/quick_settings.h"
#include "lichii/spotlight/settings_metrics.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {
namespace {

class Choice final : public QAbstractButton {
public:
    enum class Kind { Preset, More, Speed };

    Choice(Kind kind_, const QString& label) : kind{kind_} {
        setText(label);
        setProperty("quickChoice", true);
        setCheckable(kind != Kind::Speed);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    }

    QSize sizeHint() const override {
        if (IsBigPictureActive()) {
            const SettingsMetrics m(this);
            const int width = QFontMetrics(Font(m.Px(20, 14, 13), 600)).horizontalAdvance(text());
            if (kind == Kind::Speed) {
                return {width + m.Px(68, 50, 44), m.Px(54, 36, 34)};
            }
            return {width + m.Px(38, 28, 26), m.Px(46, 28, 26)};
        }
        const int text_width = QFontMetrics(Font(14, 600)).horizontalAdvance(text());
        if (kind == Kind::Speed) {
            return {qMax(96, text_width + 56), 35};
        }
        return {kind == Kind::Preset ? qMax(61, text_width + 26) : qMax(73, text_width + 40), 31};
    }

    QSize minimumSizeHint() const override {
        if (IsBigPictureActive()) {
            return {sizeHint().width() - SettingsMetrics(this).Px(18, 12, 14), sizeHint().height()};
        }
        return {QFontMetrics(Font(14, 600)).horizontalAdvance(text()) +
                    (kind == Kind::Preset ? 12 : 30),
                sizeHint().height()};
    }

protected:
    void nextCheckState() override {}

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const bool active = isEnabled() && isChecked();
        const bool hover = isEnabled() && (underMouse() || isDown());
        if (IsBigPictureActive()) {
            const SettingsMetrics m(this);
            const bool speed = kind == Kind::Speed;
            const auto color = !isEnabled() ? Color::TextFaint()
                               : active     ? Color::InverseInk()
                                            : Color::Text();
            painter.setBrush(active  ? Color::Text()
                             : hover ? Color::ControlHover()
                             : speed ? Color::Control()
                                     : QColor(Qt::transparent));
            painter.setPen(HasKeyboardFocus(this) ? QPen(Color::Accent(), 2)
                           : speed                ? QPen(Color::Stroke())
                                                  : QPen(Qt::NoPen));
            painter.drawRoundedRect(QRectF(rect()).adjusted(.5, .5, -.5, -.5), height() / 2.,
                                    height() / 2.);
            painter.setPen(color);
            painter.setFont(Font(m.Px(20, 14, 13), active ? 600 : 500));
            const int arrow = m.Px(17, 12, 12);
            painter.drawText(rect().adjusted(0, 0, speed ? -arrow * 3 / 2 : 0, 0), Qt::AlignCenter,
                             text());
            if (speed) {
                painter.drawPixmap(width() - arrow * 2, (height() - arrow) / 2,
                                   IconPixmap(u"caret-down", arrow, color, devicePixelRatioF()));
            }
            return;
        }
        const auto fill = active                ? Color::Accent()
                          : isChecked()         ? Color::AccentSoft()
                          : hover               ? Color::ControlHover()
                          : kind == Kind::Speed ? Color::Fill()
                                                : QColor(Qt::transparent);
        const auto ink = !isEnabled()         ? Color::TextFaint()
                         : active             ? Color::OnAccent()
                         : kind == Kind::More ? Color::TextSecondary()
                                              : Color::Text();
        painter.setBrush(fill);
        painter.setPen(HasKeyboardFocus(this) ? QPen(Color::Text()) : Qt::NoPen);
        const auto radius = kind == Kind::Speed ? Radius::Field : Radius::Pill(height());
        painter.drawRoundedRect(QRectF(rect()).adjusted(.5, .5, -.5, -.5), radius, radius);
        painter.setPen(ink);
        painter.setFont(Font(14, active ? 600 : 500));
        const int gap = kind == Kind::Speed ? 14 : 6;
        const int tail = kind == Kind::Preset ? 0 : gap + 14;
        painter.drawText(rect().adjusted(0, 0, -tail, 0), Qt::AlignCenter, text());
        if (tail) {
            const int x = (width() + painter.fontMetrics().horizontalAdvance(text()) - tail) / 2;
            painter.drawPixmap(x + gap, (height() - 14) / 2,
                               IconPixmap(u"caret-down", 14, ink, devicePixelRatioF()));
        }
    }

private:
    Kind kind;
};

class Presets final : public QWidget {
public:
    Presets(const QList<QPair<int, QString>>& options, const QString& label)
        : more{new Choice(Choice::Kind::More, label)}, more_label{label} {
        setProperty("spotlightTransparent", true);
        setProperty("quickPresets", true);
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
        auto* row = new QHBoxLayout(this);
        const int inset = IsBigPictureActive() ? 4 : 3;
        row->setContentsMargins(inset, inset, inset, inset);
        row->setSpacing(2);
        choices.setExclusive(false);
        for (const auto& [value, name] : options) {
            auto* button = new Choice(Choice::Kind::Preset, name);
            choices.addButton(button, value);
            row->addWidget(button);
        }
        more->setAccessibleName(label);
        row->addWidget(more);
    }

    void Select(int value, const QString& text) {
        for (auto* button : choices.buttons()) {
            button->setChecked(choices.id(button) == value);
        }
        more->setChecked(!choices.button(value));
        more->setText(more->isChecked() ? text : more_label);
    }

    QButtonGroup choices;
    Choice* more;

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const bool adjusting = property("controllerAdjusting").toBool();
        painter.setPen(adjusting              ? QPen(Color::Accent(), 2)
                       : IsBigPictureActive() ? QPen(Color::Stroke())
                                              : QPen(Qt::NoPen));
        painter.setBrush(Color::Fill());
        const QRectF frame = adjusting ? QRectF(rect()).adjusted(1, 1, -1, -1) : QRectF(rect());
        painter.drawRoundedRect(frame, Radius::Pill(height()), Radius::Pill(height()));
    }

private:
    QString more_label;
};

class EnabledMirror final : public QObject {
public:
    EnabledMirror(QWidget* source, QWidget* target_) : QObject(target_), target{target_} {
        target->setEnabled(source->isEnabled());
        source->installEventFilter(this);
    }

protected:
    bool eventFilter(QObject* source, QEvent* event) override {
        if (event->type() == QEvent::EnabledChange) {
            target->setEnabled(static_cast<QWidget*>(source)->isEnabled());
        }
        return false;
    }

private:
    QWidget* target;
};

QWidget* Bind(ConfigurationShared::Widget* source, QWidget* editor, QWidget* control,
              const QString& global_value) {
    if (auto* reset = source->restore_button) {
        control = SettingsPage::WithOverride(
            control, [source] { return source->property("custom").toBool(); },
            [reset] { reset->click(); }, global_value);
        SettingsPage::WatchOverride(source, control,
                                    [control] { SettingsPage::RefreshOverride(control); });
    }
    new EnabledMirror(editor, control);
    return control;
}

QString SpeedLabel(bool limited, int speed) {
    return limited ? SettingsPage::tr("%1%").arg(speed) : SettingsPage::tr("Unlimited");
}

void EditNumber(QWidget* parent, QSpinBox* source, QCheckBox* speed_limit = nullptr) {
    auto* dialog = new Dialog(parent);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(speed_limit ? SettingsPage::tr("Game speed")
                                       : SettingsPage::tr("Custom limit"));
    dialog->SetCardWidth(390);
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(10);
    const auto apply = [dialog, source, speed_limit](int value) {
        if (speed_limit && speed_limit->isChecked() != (value >= 0)) {
            speed_limit->click();
        }
        if (value >= 0 && source->isEnabled()) {
            source->setValue(value);
        }
        dialog->accept();
    };
    if (speed_limit) {
        QList<QWidget*> shortcuts;
        for (const int speed : {50, 100, 200, -1}) {
            auto* button = new PillButton(SpeedLabel(speed >= 0, speed));
            shortcuts.append(button);
            QObject::connect(button, &QAbstractButton::clicked, source,
                             [apply, speed] { apply(speed); });
        }
        if (dialog->IsPhoneDialog()) {
            layout->addWidget(SettingsPage::ActionBar(shortcuts));
        } else {
            auto* row = new QHBoxLayout;
            for (auto* button : shortcuts) {
                row->addWidget(button);
            }
            layout->addLayout(row);
        }
    }
    const auto field =
        speed_limit ? SettingsPage::tr("Game speed (%)") : SettingsPage::tr("Custom FPS");
    layout->addWidget(SettingsPage::Text(field, 14, 600));
    auto* input = new QLineEdit;
    input->setAccessibleName(field);
    input->setInputMethodHints(Qt::ImhDigitsOnly);
    input->setFont(Font(15));
    input->setMinimumHeight(44);
    if (source->value() || speed_limit) {
        input->setText(QString::number(source->value()));
        input->selectAll();
    }
    layout->addWidget(input);
    const int minimum = speed_limit ? source->minimum() : 1;
    const int maximum = source->maximum();
    auto* error = SettingsPage::Text(
        SettingsPage::tr("Enter a whole number from %1 to %2.").arg(minimum).arg(maximum), 13);
    error->setWordWrap(true);
    SetTextColor(error, Color::Accent());
    if (IsBigPictureActive()) {
        auto policy = error->sizePolicy();
        policy.setRetainSizeWhenHidden(true);
        error->setSizePolicy(policy);
    }
    error->hide();
    layout->addWidget(error);
    layout->addWidget(SettingsPage::Text(
        (speed_limit ? SettingsPage::tr("%1–%2%") : SettingsPage::tr("%1–%2 FPS"))
            .arg(minimum)
            .arg(maximum),
        14, 400, true));
    layout->addSpacing(6);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
    buttons->addButton(SettingsPage::tr("Apply"), QDialogButtonBox::AcceptRole);
    layout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::rejected, dialog, &Dialog::reject);
    QObject::connect(input, &QLineEdit::textEdited, error, &QWidget::hide);
    QObject::connect(buttons, &QDialogButtonBox::accepted, source, [=] {
        bool ok = false;
        const int number = input->text().toInt(&ok);
        if (!ok || number < minimum || number > maximum) {
            error->show();
            input->setFocus();
            input->selectAll();
            return;
        }
        apply(number);
    });
    input->setFocus();
    dialog->open();
}

QWidget* ScaleControl(ConfigurationShared::Widget* source) {
    auto* combo = source->combobox;
    const auto index = [combo](Settings::ResolutionSetup setup) {
        return combo->findData(static_cast<u32>(setup));
    };
    auto* presets = new Presets({{index(Settings::ResolutionSetup::Res1X), QStringLiteral("1×")},
                                 {index(Settings::ResolutionSetup::Res2X), QStringLiteral("2×")}},
                                SettingsPage::tr("More"));
    const auto update = [presets, combo, source] {
        const int current = combo->currentIndex();
        presets->Select(current,
                        SettingsPage::ClosedSettingLabel(combo, source->SettingId(), current));
    };
    update();
    QObject::connect(combo, &QComboBox::currentIndexChanged, presets, update);
    QObject::connect(&presets->choices, &QButtonGroup::idClicked, combo,
                     [combo](int value) { SettingsPage::SetComboIndex(combo, value); });
    QObject::connect(presets->more, &QAbstractButton::clicked, combo, [presets, combo] {
        auto* menu = new Menu(presets);
        menu->setAttribute(Qt::WA_DeleteOnClose);
        for (int i = 0; i < combo->count(); ++i) {
            if (presets->choices.button(i)) {
                continue;
            }
            auto* action = menu->addAction(combo->itemText(i));
            action->setCheckable(true);
            action->setChecked(i == combo->currentIndex());
            action->setEnabled(combo->model()->index(i, 0).flags().testFlag(Qt::ItemIsEnabled));
            QObject::connect(action, &QAction::triggered, combo,
                             [combo, i] { SettingsPage::SetComboIndex(combo, i); });
        }
        menu->popup(presets->mapToGlobal(
            QPoint{presets->width() - menu->sizeHint().width(), presets->height() + 4}));
    });
    Settings::ResolutionScalingInfo info{};
    Settings::TranslateResolutionInfo(Settings::values.resolution_setup.GetValue(true), info);
    return Bind(source, combo, presets, SettingsPage::tr("%1×").arg(info.up_factor));
}

QWidget* FpsControl(ConfigurationShared::Widget* source) {
    auto* spin = source->spinbox;
    auto* presets = new Presets({{0, SettingsPage::tr("Auto")},
                                 {30, QStringLiteral("30")},
                                 {60, QStringLiteral("60")},
                                 {120, QStringLiteral("120")}},
                                SettingsPage::tr("Custom"));
    const auto update = [presets](int value) { presets->Select(value, QString::number(value)); };
    update(spin->value());
    QObject::connect(spin, &QSpinBox::valueChanged, presets, update);
    QObject::connect(&presets->choices, &QButtonGroup::idClicked, spin, &QSpinBox::setValue);
    QObject::connect(presets->more, &QAbstractButton::clicked, spin,
                     [presets, spin] { EditNumber(presets, spin); });
    const auto global = Settings::values.fps_limit.GetValue(true);
    return Bind(source, spin, presets, global ? QString::number(global) : SettingsPage::tr("Auto"));
}

void AddDisplayRows(SettingsPage* page, int category, QWidget* graphics, bool resolution_locked,
                    QVBoxLayout* quick) {
    const auto add = [=](const QString& key, const QString& title, const QString& hint,
                         QWidget* control) {
        return quick ? SettingsPage::AddRow(quick, title, hint, {}, {}, control)
                     : page->AddAdvancedRow(category, key, title, hint, control);
    };
    const auto resolution = SettingsPage::tr("Resolution");
    if (resolution_locked) {
        add(QStringLiteral("resolution_setup"), resolution,
            SettingsPage::tr("Keeps turf points and special gauge gain accurate."),
            SettingsPage::Badge(SettingsPage::tr("Locked to 1×"), Color::Control(), Color::Text()));
    } else if (auto* source = SettingsPage::Editor(graphics, Settings::values.resolution_setup)) {
        auto* detail =
            add(QStringLiteral("resolution_setup"), resolution, {}, ScaleControl(source));
        if (detail && !source->restore_button) {
            const auto describe = [detail, combo = source->combobox] {
                Settings::ResolutionScalingInfo info{};
                Settings::TranslateResolutionInfo(
                    static_cast<Settings::ResolutionSetup>(combo->currentData().toUInt()), info);
                detail->setText(SettingsPage::tr("%1p handheld · %2p docked")
                                    .arg(qRound(720 * info.up_factor))
                                    .arg(qRound(1080 * info.up_factor)));
                detail->show();
            };
            QObject::connect(source->combobox, &QComboBox::currentIndexChanged, detail, describe);
            describe();
        }
    }
    if (auto* source = SettingsPage::Editor(graphics, Settings::values.fps_limit)) {
        add(QStringLiteral("fps_limit"), SettingsPage::tr("Max FPS"),
            source->restore_button ? QString{} : SettingsPage::tr("Auto follows the game"),
            FpsControl(source));
    }
}

void AddSpeed(QVBoxLayout* rows, QWidget* system) {
    auto* source = SettingsPage::Editor(system, Settings::values.speed_limit);
    if (!source) {
        return;
    }
    auto* speed = new Choice(Choice::Kind::Speed, {});
    auto* check = source->checkbox;
    auto* spin = source->spinbox;
    const auto update = [speed, check, spin] {
        speed->setText(SpeedLabel(check->isChecked(), spin->value()));
    };
    update();
    QObject::connect(spin, &QSpinBox::valueChanged, speed, update);
    QObject::connect(check, &QCheckBox::toggled, speed, update);
    QObject::connect(speed, &QAbstractButton::clicked, source,
                     [speed, spin, check] { EditNumber(speed, spin, check); });
    const auto global = SpeedLabel(Settings::values.use_speed_limit.GetValue(true),
                                   Settings::values.speed_limit.GetValue(true));
    SettingsPage::AddRow(rows, SettingsPage::tr("Game speed"),
                         source->restore_button ? QString{}
                                                : SettingsPage::tr("100% is full speed"),
                         {}, {}, Bind(source, check, speed, global));
}

void AddSwitch(QVBoxLayout* rows, QWidget* page, const Settings::SwitchableSetting<bool>& setting,
               const QString& title, const QString& hint) {
    auto* source = SettingsPage::Editor(page, setting);
    if (!source) {
        return;
    }
    auto* check = source->checkbox;
    auto* toggle = new ToggleSwitch;
    toggle->setAccessibleName(title);
    toggle->setChecked(check->isChecked());
    QObject::connect(check, &QCheckBox::toggled, toggle, &QAbstractButton::setChecked);
    QObject::connect(toggle, &QAbstractButton::clicked, check, &QAbstractButton::click);
    auto* control = Bind(source, check, toggle,
                         setting.GetValue(true) ? SettingsPage::tr("On") : SettingsPage::tr("Off"));
    const bool inherited_hint =
        source->restore_button && setting.Id() == Settings::values.frame_gen.Id();
    SettingsPage::AddRow(rows, title, inherited_hint ? QString{} : hint, {}, {}, control);
}

} // namespace

void AddQuickSettings(SettingsPage* page, int category, QWidget* graphics, QWidget* extensions,
                      QWidget* system, bool resolution_locked,
                      std::function<void()> open_frame_rate,
                      std::function<void()> open_advanced_graphics) {
    auto* frame_rate = SettingsPage::SectionLink(SettingsPage::tr("Frame rate"));
    QObject::connect(frame_rate, &QAbstractButton::clicked, page, std::move(open_frame_rate));
    auto* picture =
        page->AddSection(category, SettingsPage::tr("Picture & speed"), false, frame_rate);
    AddDisplayRows(page, category, graphics, resolution_locked, picture);
    AddSpeed(picture, system);
    AddSwitch(picture, graphics, Settings::values.frame_gen, SettingsPage::tr("Frame generation"),
              SettingsPage::tr("Adds frames between rendered frames"));

    auto* advanced = SettingsPage::SectionLink(SettingsPage::tr("Advanced graphics"));
    QObject::connect(advanced, &QAbstractButton::clicked, page, std::move(open_advanced_graphics));
    auto* tweaks = page->AddSection(category, SettingsPage::tr("Graphics"), false, advanced);
    AddSwitch(tweaks, extensions, Settings::values.use_asynchronous_shaders,
              SettingsPage::tr("Async shader compilation"),
              SettingsPage::tr("Less stutter, but objects may briefly disappear."));
    AddSwitch(tweaks, extensions, Settings::values.skip_cpu_inner_invalidation,
              SettingsPage::tr("Skip CPU inner invalidation"),
              SettingsPage::tr("Reduces CPU work but can cause games to hang."));
}

void AddPictureAndFpsRows(SettingsPage* page, int category, QWidget* graphics,
                          bool resolution_locked) {
    AddDisplayRows(page, category, graphics, resolution_locked, nullptr);
}

} // namespace Spotlight
