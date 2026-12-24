// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <tuple>

#include <QActionGroup>
#include <QCoreApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QPainter>
#include <QToolButton>

#include "lichii/spotlight/library_header.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {

namespace {

class LibraryMenuButton final : public QAbstractButton {
public:
    LibraryMenuButton(QStringView icon_name, QWidget* parent)
        : QAbstractButton(parent), glyph(icon_name) {
        SetMetrics(34, 13, 15, 14);
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::TabFocus);
    }

    void SetMetrics(int height_px, int font_px, int icon_px, int caret_px) {
        btn_height = height_px;
        icon_size = icon_px;
        caret_size = caret_px;
        setFixedHeight(btn_height);
        setFont(Font(font_px, height_px >= 42 ? 500 : 600));
        updateGeometry();
        update();
    }

    QSize sizeHint() const override {
        const int pad = btn_height >= 42 ? 19 : 12;
        const int gap = btn_height >= 42 ? 10 : 8;
        return {pad * 2 + icon_size + gap + fontMetrics().horizontalAdvance(text()) + gap +
                    caret_size + 4,
                btn_height};
    }

    QSize minimumSizeHint() const override {
        return {btn_height >= 42 ? 64 : 48, btn_height};
    }

    void SetOpen(bool open_) {
        open = open_;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const qreal radius = height() / 2.0;
        painter.setPen(HasKeyboardFocus(this) ? Color::Accent() : Color::Stroke());
        painter.setBrush(underMouse() || open ? Color::ControlHover() : Color::Ink(0x24, 0x14));
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
        if (IsBigPictureActive() && HasKeyboardFocus(this)) {
            PaintBigPictureFocusRing(painter, QRectF(rect()).adjusted(1.0, 1.0, -1.0, -1.0),
                                     radius);
        }
        const auto ratio = devicePixelRatioF();
        const bool icon_only = width() < 100;
        const int pad = icon_only ? 8 : (btn_height >= 42 ? 19 : 12);
        const int gap = btn_height >= 42 ? 10 : 8;
        painter.drawPixmap(pad, (height() - icon_size) / 2,
                           IconPixmap(glyph, icon_size, Color::Text(), ratio));
        painter.drawPixmap(
            width() - pad - caret_size, (height() - caret_size) / 2,
            IconPixmap(open ? u"caret-up" : u"caret-down", caret_size, Color::TextSecondary(),
                       ratio));
        if (icon_only) {
            return;
        }
        const int text_x = pad + icon_size + gap;
        const int text_w = std::max(0, width() - text_x - pad - caret_size - gap);
        painter.setPen(Color::Text());
        painter.setFont(font());
        painter.drawText(QRect(text_x, 0, text_w, height()), Qt::AlignVCenter | Qt::AlignLeft,
                         fontMetrics().elidedText(text(), Qt::ElideRight, text_w));
    }

    void enterEvent(QEnterEvent*) override {
        update();
    }
    void leaveEvent(QEvent*) override {
        update();
    }

private:
    QStringView glyph;
    int btn_height = 34;
    int icon_size = 15;
    int caret_size = 14;
    bool open = false;
};

void AttachMenu(LibraryMenuButton* button, QMenu* menu) {
    QObject::connect(menu, &QMenu::aboutToShow, button, [button] { button->SetOpen(true); });
    QObject::connect(menu, &QMenu::aboutToHide, button, [button] { button->SetOpen(false); });
    QObject::connect(button, &QAbstractButton::clicked, menu, [button, menu] {
        menu->popup(button->mapToGlobal(
            QPoint(button->width() - menu->sizeHint().width(), button->height() + 5)));
    });
}

class ViewButtons final : public QWidget {
    Q_DECLARE_TR_FUNCTIONS(Spotlight::ViewButtons)

public:
    ViewButtons(QAction* grid, QAction* list, QWidget* parent) : QWidget(parent) {
        setFixedSize(72, 34);
        setStyleSheet(QStringLiteral("background: transparent;"));
        auto* row = new QHBoxLayout(this);
        row->setContentsMargins(3, 3, 3, 3);
        row->setSpacing(2);
        const auto add = [&](QAction* action, QStringView icon_name, const QString& label) {
            auto* button = new QToolButton(this);
            button->setFixedSize(32, 28);
            button->setIconSize({15, 15});
            button->setToolTip(label);
            button->setAccessibleName(label);
            button->setCheckable(true);
            button->setCursor(Qt::PointingHandCursor);
            button->setFocusPolicy(Qt::TabFocus);
            button->setProperty("spotlightView", true);
            button->setIcon(Icon(icon_name, Color::Text, 15));
            const auto sync = [button, action] { button->setChecked(action->isChecked()); };
            sync();
            connect(action, &QAction::changed, button, sync);
            connect(button, &QToolButton::clicked, action, [action, sync] {
                action->trigger();
                sync();
            });
            row->addWidget(button);
        };
        add(grid, u"squares-four", tr("Grid view"));
        add(list, u"list", tr("List view"));
    }

    void SetMetrics(int total_h, int btn_w, int btn_h, int icon_px) {
        setFixedSize(btn_w * 2 + 10, total_h);
        const auto buttons = findChildren<QToolButton*>();
        for (int i = 0; i < buttons.size(); ++i) {
            buttons[i]->setFixedSize(btn_w, btn_h);
            buttons[i]->setIconSize({icon_px, icon_px});
            buttons[i]->setIcon(Icon(i == 0 ? u"squares-four" : u"list", Color::Text, icon_px));
        }
        updateGeometry();
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(IsBigPictureActive() ? QPen(Color::Stroke(), 1.0) : Qt::NoPen);
        painter.setBrush(Color::Fill());
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 12, 12);
    }
};

} // namespace

LibraryHeader::LibraryHeader(QAction* grid, QAction* list, QMenu* artwork_size, QWidget* parent)
    : QWidget(parent), heading(new QLabel(tr("Library"), this)), count(new QLabel(this)),
      sort(new LibraryMenuButton(u"sort-ascending", this)),
      size_button(new LibraryMenuButton(u"image", this)),
      view_buttons(new ViewButtons(grid, list, this)), sort_choices(new QActionGroup(this)) {
    setObjectName(QStringLiteral("spotlightLibraryHeader"));
    auto* row = new QHBoxLayout(this);
    setFixedHeight(48);
    row->setContentsMargins(40, 0, 40, 14);
    row->setSpacing(10);
    heading->setFont(DisplayFont(20));
    row->addWidget(heading);
    count->setFont(Font(13));
    count->setProperty("spotlightInk", QStringLiteral("soft"));
    row->addWidget(count);
    row->addStretch();
    SetCount(0);

    sort->setToolTip(tr("Sort library"));
    sort->setText(tr("Recently played"));
    row->addWidget(sort);

    auto* menu = new Menu(this);
    menu->setTitle(sort->toolTip());
    connect(menu, &QMenu::aboutToShow, this,
            [this, menu] { menu->setProperty("spotlightSubtitle", sort->text()); });
    menu->setMinimumWidth(260);
    menu->AddHeading(tr("Sort by"), Menu::Heading::Label);
    using enum Lichii::LibrarySort;
    const std::array options{
        std::tuple{Recent, tr("Recently played"), tr("Recently played")},
        std::tuple{Name, tr("Name"), tr("Name (A–Z)")},
        std::tuple{PlayTime, tr("Play time"), tr("Play time (most first)")},
        std::tuple{Size, tr("Size"), tr("Size (largest first)")},
    };
    for (const auto& [key, sort_label, text] : options) {
        auto* choice = menu->addAction(text);
        choice->setData(sort_label);
        choice->setCheckable(true);
        choice->setChecked(key == Recent);
        sort_choices->addAction(choice);
        connect(choice, &QAction::triggered, this, [this, key] { emit SortChanged(key); });
    }
    AttachMenu(static_cast<LibraryMenuButton*>(sort), menu);
    size_button->setObjectName(QStringLiteral("spotlightArtworkSize"));
    size_button->setText(tr("Artwork size"));
    size_button->setAccessibleName(tr("Artwork size"));
    size_button->setToolTip(tr("Change artwork size for this library view"));
    artwork_size->setProperty("spotlightSubtitle", size_button->toolTip());
    AttachMenu(static_cast<LibraryMenuButton*>(size_button), artwork_size);
    row->addWidget(size_button);
    row->addWidget(view_buttons);
}

void LibraryHeader::SetFormFactor(BigPictureFormFactor factor, qreal next_scale) {
    const qreal clamped = std::clamp(next_scale, 0.72, 2.0);
    if (form_factor == factor && qFuzzyCompare(tv_scale, clamped)) {
        return;
    }
    form_factor = factor;
    tv_scale = clamped;
    const bool tv = factor == BigPictureFormFactor::TV;
    const bool phone = factor == BigPictureFormFactor::Phone;
    const bool tablet = factor == BigPictureFormFactor::Tablet;
    const bool bp = factor != BigPictureFormFactor::Desktop;
    auto* row = static_cast<QHBoxLayout*>(layout());
    const int side = tv ? qRound(96.0 * tv_scale) : phone ? 20 : tablet ? 48 : 40;
    setFixedHeight(tv ? qRound(50.0 * tv_scale) : bp ? 36 : 48);
    row->setContentsMargins(side, 0, side, bp ? 0 : 14);
    row->setSpacing(tv ? qRound(12.0 * tv_scale) : phone ? 6 : 10);
    heading->setFont(DisplayFont(tv ? qRound(30.0 * tv_scale) : 20));
    count->setFont(Font(tv ? qRound(20.0 * tv_scale) : 13, tv ? 500 : 400));

    auto* sort_btn = static_cast<LibraryMenuButton*>(sort);
    auto* size_btn = static_cast<LibraryMenuButton*>(size_button);
    auto* views = static_cast<ViewButtons*>(view_buttons);
    if (tv) {
        const int bh = qRound(48.0 * tv_scale);
        const int fp = qRound(20.0 * tv_scale);
        const int ip = qRound(20.0 * tv_scale);
        const int cp = qRound(16.0 * tv_scale);
        sort_btn->SetMetrics(bh, fp, ip, cp);
        size_btn->SetMetrics(bh, fp, ip, cp);
        views->SetMetrics(qRound(50.0 * tv_scale), qRound(48.0 * tv_scale),
                          qRound(42.0 * tv_scale), ip);
    } else if (bp) {
        sort_btn->SetMetrics(32, 13, 13, 11);
        size_btn->SetMetrics(32, 13, 13, 11);
        views->SetMetrics(36, 32, 28, 15);
    } else {
        sort_btn->SetMetrics(34, 13, 15, 14);
        size_btn->SetMetrics(34, 13, 15, 14);
        views->SetMetrics(34, 32, 28, 15);
    }

    sort->setVisible(true);
    size_button->setVisible(true);
    size_button->setMaximumWidth(phone ? 58 : QWIDGETSIZE_MAX);
    if (!phone && view_buttons->parentWidget() != this) {
        row->addWidget(view_buttons);
    }
    view_buttons->setVisible(!phone || view_buttons->parentWidget() != this);
}

void LibraryHeader::SetCount(int games) {
    count->setText(games == 1 ? tr("1 game") : tr("%1 games").arg(games));
}

void LibraryHeader::SetSortLabel(const QString& column_name) {
    const auto label = column_name.isEmpty() ? tr("Recently played") : column_name;
    sort->setText(label);
    for (auto* choice : sort_choices->actions()) {
        choice->setChecked(choice->data().toString() == label);
    }
}

} // namespace Spotlight
