// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QAbstractButton>
#include <QActionGroup>
#include <QApplication>
#include <QComboBox>
#include <QKeyEvent>
#include <QLabel>
#include <QLayout>
#include <QListView>
#include <QMenuBar>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPointer>
#include <QScreen>
#include <QStyleOptionMenuItem>
#include <QStyledItemDelegate>
#include <QTimer>
#include <QWheelEvent>
#include <QWidgetAction>

#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/style.h"
#include "lichii/spotlight/theme.h"

namespace Spotlight {

namespace {

constexpr char PanelIcon[] = "spotlightIcon";
constexpr char HotkeyHint[] = "spotlightHotkeyHint";
constexpr int MinimumWidth = 240;

QString HintOf(const QAction* action) {
    if (const QString hint = action->property("spotlightHint").toString(); !hint.isEmpty()) {
        return hint;
    }
    const QString hint = action->text().section(QLatin1Char('\t'), 1);
    if (!hint.isEmpty()) {
        return hint;
    }
    const QVariant hotkey = action->property(HotkeyHint);
    return hotkey.isValid() ? hotkey.toString()
                            : action->shortcut().toString(QKeySequence::NativeText);
}

bool InMenuBar(const QMenu& menu) {
    const QWidget* parent = menu.parentWidget();
    while (qobject_cast<const QMenu*>(parent)) {
        parent = parent->parentWidget();
    }
    return qobject_cast<const QMenuBar*>(parent) != nullptr;
}

int TrailingWidth(const QAction* action, const QFontMetrics& hint_metrics) {
    if (action->menu()) {
        return 52;
    }
    const QString hint = HintOf(action);
    return hint.isEmpty() ? 12 : 36 + hint_metrics.horizontalAdvance(hint);
}

int ContentWidth(const QMenu& menu) {
    const QFontMetrics label_metrics(Font(14));
    const QFontMetrics hint_metrics(Font(12));
    int width = 0;
    for (const QAction* action : menu.actions()) {
        if (!action->isVisible() || action->isSeparator()) {
            continue;
        }
        const QString label =
            action->text().section(QLatin1Char('\t'), 0, 0).remove(QLatin1Char('&'));
        width = std::max(width, 43 + label_metrics.horizontalAdvance(label) +
                                    TrailingWidth(action, hint_metrics));
    }
    return std::max(width + 14, MinimumWidth);
}

void PaintMenu(QMenu& menu, const QPaintEvent& event) {
    QPainter painter(&menu);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(Color::BlendOver(Color::MenuStroke(), Color::MenuSurface()), 1));
    painter.setBrush(Color::MenuSurface());
    painter.drawRoundedRect(QRectF(menu.rect()).adjusted(0.5, 0.5, -0.5, -0.5), Radius::Panel,
                            Radius::Panel);
    const auto ratio = menu.devicePixelRatioF();
    const auto direction = menu.layoutDirection();
    const auto align = (direction == Qt::RightToLeft ? Qt::AlignRight : Qt::AlignLeft) |
                       Qt::AlignVCenter;
    const QFontMetrics hint_metrics(Font(12));
    const bool in_menu_bar = InMenuBar(menu);
    for (auto* action : menu.actions()) {
        const QRect row = menu.actionGeometry(action);
        if (!action->isVisible() || row.isEmpty() || !event.rect().intersects(row)) {
            continue;
        }
        if (action->isSeparator()) {
            QStyleOptionMenuItem item;
            item.initFrom(&menu);
            item.menuItemType = QStyleOptionMenuItem::Separator;
            item.rect = row;
            menu.style()->drawControl(QStyle::CE_MenuItem, &item, &painter, &menu);
            continue;
        }
        const bool enabled = action->isEnabled();
        if (action == menu.activeAction() && enabled && !qobject_cast<QWidgetAction*>(action)) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(Color::RowHover());
            painter.drawRoundedRect(row, Radius::Small, Radius::Small);
        }
        const auto visual = [&](const QRect& logical) {
            return QStyle::visualRect(direction, row, logical);
        };
        const QRect leading = visual({row.left() + 12, row.center().y() - 7, 16, 16});
        const auto ink = !enabled ? Color::TextFaint()
                         : action->property("spotlightDestructive").toBool() ? Color::AccentLight()
                                                                             : Color::MenuInk();
        const QIcon panel_icon = action->property(PanelIcon).value<QIcon>();
        const QIcon icon = !panel_icon.isNull() ? panel_icon
                           : in_menu_bar        ? QIcon{}
                                                : action->icon();
        if (action->isChecked()) {
            painter.drawPixmap(leading.topLeft(), IconPixmap(u"check", 16, Color::Accent(), ratio));
        } else if (!icon.isNull()) {
            painter.drawPixmap(leading.topLeft(),
                               icon.pixmap({16, 16}, ratio, enabled ? QIcon::Normal : QIcon::Disabled));
        }
        const QString hint = HintOf(action);
        if (action->menu()) {
            const QRect arrow = visual({row.right() - 27, row.center().y() - 7, 16, 16});
            painter.drawPixmap(arrow.topLeft(),
                               IconPixmap(direction == Qt::RightToLeft ? u"caret-left"
                                                                       : u"caret-right",
                                          16, Color::TextMuted(), ratio));
        } else if (!hint.isEmpty()) {
            painter.setFont(Font(12));
            painter.setPen(Color::TextMuted());
            const int width = hint_metrics.horizontalAdvance(hint);
            painter.drawText(visual({row.right() - 11 - width, row.top(), width, row.height()}),
                             align, hint);
        }
        painter.setFont(Font(14));
        painter.setPen(ink);
        const QRect label = row.adjusted(39, 0, -TrailingWidth(action, hint_metrics), 0);
        painter.drawText(visual(label), align | Qt::TextHideMnemonic,
                         painter.fontMetrics().elidedText(
                             action->text().section(QLatin1Char('\t'), 0, 0), Qt::ElideRight,
                             label.width(), Qt::TextShowMnemonic));
    }
}

bool FitsPanel(const QMenu& menu) {
    const auto items = menu.actions();
    return std::none_of(items.cbegin(), items.cend(), [&menu](QAction* action) {
        const QRect row = menu.actionGeometry(action);
        return action->isVisible() && !row.isEmpty() && !menu.rect().contains(row);
    });
}

QString MenuText(const QString& text) {
    QString label = text.section(QLatin1Char('\t'), 0, 0);
    for (int i = 0; i + 1 < label.size(); ++i) {
        if (label.at(i) == QLatin1Char('&') && !label.at(i + 1).isSpace()) {
            label.remove(i, 1);
        }
    }
    return label;
}

struct PanelMetrics {
    explicit PanelMetrics(QSize size)
        : factor(FormFactorForSize(size)), scale(BigPictureTvScale(size)) {}

    int Px(int tv, int tablet, int phone) const {
        switch (factor) {
        case BigPictureFormFactor::TV:
            return qRound(tv * scale);
        case BigPictureFormFactor::Phone:
            return phone;
        default:
            return tablet;
        }
    }

    BigPictureFormFactor factor;
    qreal scale;
    int inset = Px(40, 24, 20);
    int top = Px(48, 24, 29);
    int bottom = Px(100, 84, 34);
    int title = Px(32, 22, 20);
    int detail = Px(18, 13, 13);
    int row = Px(58, 48, 48);
    int label = Px(22, 15, 16);
    int hint = Px(16, 12, 12);
    int icon = Px(26, 18, 20);
    int radio = Px(30, 20, 22);
    int padding = Px(15, 10, 11);
    int gap = Px(13, 9, 10);
    int radius = Px(13, 11, 11);
};

QRect PopupBounds(QWidget* popup) {
    QWidget* owner = QApplication::activeModalWidget();
    if (!owner) {
        owner = QApplication::activeWindow();
    }
    if (!owner || owner->windowType() == Qt::Popup) {
        owner = popup->parentWidget();
    }
    if (owner) {
        owner = owner->window();
        while (owner->parentWidget() && owner->parentWidget()->window()->isVisible()) {
            owner = owner->parentWidget()->window();
        }
        return {owner->mapToGlobal(QPoint{}), owner->size()};
    }
    return popup->screen()->availableGeometry();
}

class MenuHeading final : public QLabel {
public:
    using QLabel::QLabel;

    QSize sizeHint() const override {
        return panel_height ? QSize(1, panel_height) : QLabel::sizeHint();
    }

    QSize minimumSizeHint() const override {
        return panel_height ? sizeHint() : QLabel::minimumSizeHint();
    }

    int panel_height = 0;

protected:
    void paintEvent(QPaintEvent* event) override {
        if (!panel_height) {
            QLabel::paintEvent(event);
        }
    }
};

struct PanelRow {
    QString label;
    QIcon icon;
    bool active;
    bool enabled;
    bool destructive = false;
    bool submenu = false;
    bool radio = false;
    bool checked = false;
};

class PopupPanel final : public QStyledItemDelegate {
public:
    PopupPanel(QWidget* widget, PopupPanel* previous)
        : QStyledItemDelegate(widget), popup(widget), menu(qobject_cast<QMenu*>(widget)),
          combo(menu ? nullptr : qobject_cast<QComboBox*>(widget->parentWidget())),
          parent_panel(previous), bounds(previous ? previous->bounds : PopupBounds(widget)),
          m(bounds.size()), old_min(widget->minimumSize()), old_max(widget->maximumSize()),
          old_margins(widget->contentsMargins()), old_style(widget->styleSheet()) {
        connect(&ControllerHints::Instance(), &ControllerHints::Changed, this,
                [this] { (menu ? popup : combo->view()->viewport())->update(); });
        if (previous) {
            previous->covered = true;
            previous->popup->update();
            breadcrumb = previous->title;
        }
        ReadHeader();
        int header = m.top;
        if (!breadcrumb.isEmpty()) {
            header += m.Px(29, 23, 23);
        }
        if (!title.isEmpty()) {
            header += m.Px(38, 26, 24);
        }
        if (!subtitle.isEmpty()) {
            header += m.Px(30, 23, 23);
        }
        header += m.Px(24, 16, 18);
        const int available = std::max(m.row, bounds.height() - header - m.bottom);
        int columns = 1;
        int extent = 0;
        popup->setFixedSize(bounds.size());
        if (menu) {
            for (auto* action : menu->actions()) {
                if (auto* heading = Heading(action)) {
                    heading->panel_height = m.Px(41, 32, 32);
                }
            }
            menu->setStyleSheet(QStringLiteral("QMenu { background: transparent; border: none; "
                                               "padding: 0; menu-scrollable: 1; }"
                                               "QMenu::item { min-height: %1px; padding: 0; }"
                                               "QMenu::separator { height: 1px; margin: 7px 0; }")
                                    .arg(m.row));
            extent = menu->sizeHint().height();
        } else {
            auto* view = combo->view();
            list = qobject_cast<QListView*>(view);
            const int count = combo->count();
            if (list && m.factor != BigPictureFormFactor::Phone && count * m.row > available) {
                const int rows_per_column = available / m.row;
                const int required = (count + rows_per_column - 1) / rows_per_column;
                if (required <= 4) {
                    columns = required;
                }
            }
            extent = m.row * ((count + columns - 1) / columns);
        }
        const int width = std::min(bounds.width(), columns > 1 ? m.Px(1180, 720, bounds.width())
                                                               : m.Px(680, 420, bounds.width()));
        const int height = m.factor == BigPictureFormFactor::Phone
                               ? std::min(bounds.height() - 44, header + extent + m.bottom)
                               : bounds.height();
        panel = QRect(bounds.width() - width, bounds.height() - height, width, height);
        rows = panel.adjusted(m.inset, header, -m.inset,
                              -std::min(m.bottom, std::max(4, height - header - extent)));
        if (menu) {
            LayoutMenu();
        } else {
            LayoutCombo(columns, extent);
        }
        popup->setGeometry(bounds);
    }

    void Restore() {
        if (parent_panel) {
            parent_panel->covered = false;
            parent_panel->popup->update();
        }
        if (menu) {
            for (auto* action : menu->actions()) {
                if (auto* heading = Heading(action)) {
                    heading->panel_height = 0;
                }
            }
            menu->setStyleSheet(old_style);
            menu->setContentsMargins(old_margins);
        } else {
            auto* view = combo->view();
            view->setItemDelegate(old_delegate);
            view->setMinimumSize(old_view_min);
            if (list) {
                list->setWrapping(old_wrap);
                list->setGridSize(old_grid);
            }
            popup->layout()->setContentsMargins(old_layout);
        }
        popup->setMinimumSize(old_min);
        popup->setMaximumSize(old_max);
    }

    QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const override {
        return {1, m.row};
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override {
        painter->save();
        const QRect row = option.rect.adjusted(4, 0, -4, 0);
        if (index.data(Qt::AccessibleDescriptionRole).toString() == QStringLiteral("separator")) {
            painter->fillRect(row.left() + 12, row.center().y(), row.width() - 24, 1,
                              Color::Divider());
        } else {
            PaintRow(*painter, row,
                     {.label = index.data().toString(),
                      .icon = index.data(Qt::DecorationRole).value<QIcon>(),
                      .active = index == combo->view()->currentIndex(),
                      .enabled = index.flags().testFlag(Qt::ItemIsEnabled),
                      .radio = true,
                      .checked = combo->currentIndex() == index.row()});
        }
        painter->restore();
    }

    bool Handle(QEvent* event) {
        switch (event->type()) {
        case QEvent::Paint:
            Paint();
            return true;
        case QEvent::MouseMove:
            return menu && !rows.contains(static_cast<QMouseEvent*>(event)->position().toPoint());
        case QEvent::MouseButtonPress: {
            const auto point = static_cast<QMouseEvent*>(event)->position().toPoint();
            if (!panel.contains(point) || (!breadcrumb.isEmpty() && point.y() < rows.top())) {
                popup->setAttribute(Qt::WA_NoMouseReplay);
                if (menu) {
                    menu->close();
                } else {
                    combo->hidePopup();
                }
                return true;
            }
            if (menu && !rows.contains(point)) {
                return true;
            }
            break;
        }
        case QEvent::Wheel:
            if (menu) {
                const int delta = static_cast<QWheelEvent*>(event)->angleDelta().y();
                QKeyEvent move(QEvent::KeyPress, delta > 0 ? Qt::Key_Up : Qt::Key_Down,
                               Qt::NoModifier);
                QApplication::sendEvent(menu, &move);
                return true;
            }
            break;
        default:
            break;
        }
        return false;
    }

private:
    void ReadHeader() {
        if (menu) {
            title = MenuText(menu->title());
            subtitle = menu->property("spotlightSubtitle").toString();
            if (title.isEmpty()) {
                if (auto* button = qobject_cast<QAbstractButton*>(menu->parentWidget())) {
                    title = button->accessibleName().isEmpty() ? MenuText(button->text())
                                                               : button->accessibleName();
                }
            }
            return;
        }
        for (QWidget* source = combo; source; source = source->parentWidget()) {
            if (title.isEmpty()) {
                title = source->accessibleName();
            }
            if (breadcrumb.isEmpty()) {
                breadcrumb = source->property("spotlightBreadcrumb").toString();
            }
            if (source->isWindow()) {
                break;
            }
        }
        if (title.isEmpty()) {
            title = combo->currentText();
        }
    }

    void LayoutMenu() {
        menu->setContentsMargins(rows.left(), rows.top(), m.inset, 0);
        connect(menu, &QMenu::hovered, this, [this, top = rows.top()](QAction* action) mutable {
            const QRect rect = menu->actionGeometry(action);
            if (rect.isEmpty() || (rect.top() >= rows.top() && rect.bottom() <= rows.bottom())) {
                return;
            }
            top +=
                rect.top() < rows.top() ? rows.top() - rect.top() : rows.bottom() - rect.bottom();
            menu->setContentsMargins(rows.left(), top, m.inset, 0);
            menu->update();
        });
        QTimer::singleShot(0, this, [this] {
            if (!menu->isVisible() || menu->activeAction()) {
                return;
            }
            for (auto* action : menu->actions()) {
                if (action->isVisible() && action->isEnabled() && action->isChecked() &&
                    !action->menu()) {
                    menu->setActiveAction(action);
                    return;
                }
            }
            QKeyEvent first(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
            QApplication::sendEvent(menu, &first);
        });
    }

    void LayoutCombo(int columns, int extent) {
        auto* view = combo->view();
        old_delegate = view->itemDelegate();
        old_view_min = view->minimumSize();
        old_layout = popup->layout()->contentsMargins();
        view->setMinimumSize(0, 0);
        if (list) {
            old_grid = list->gridSize();
            old_wrap = list->isWrapping();
            list->setWrapping(columns > 1);
            list->setGridSize(columns > 1 ? QSize(rows.width() / columns, m.row) : QSize());
        }
        const int view_height = std::min(rows.height(), extent + 1);
        const QMargins margins(rows.left(), rows.top(), m.inset,
                               bounds.height() - rows.top() - view_height);
        popup->layout()->setContentsMargins(margins - view->contentsMargins());
        popup->layout()->activate();
        view->setItemDelegate(this);
        view->doItemsLayout();
    }

    static MenuHeading* Heading(QAction* action) {
        auto* widget = qobject_cast<QWidgetAction*>(action);
        return widget && action->property("spotlightHeading").toBool()
                   ? static_cast<MenuHeading*>(widget->defaultWidget())
                   : nullptr;
    }

    void PaintRow(QPainter& p, QRect row, const PanelRow& item) const {
        const auto& [label, icon, active, enabled, destructive, submenu, radio, checked] = item;
        p.setRenderHint(QPainter::Antialiasing);
        row.adjust(0, 1, 0, -1);
        if (active && enabled) {
            p.setPen(Qt::NoPen);
            p.setBrush(Color::Surface(0x2a1620, 0xffe8ef));
            p.drawRoundedRect(row, m.radius, m.radius);
            if (m.factor == BigPictureFormFactor::TV) {
                p.save();
                p.setClipRect(row.adjusted(0, -1, 0, 1), Qt::IntersectClip);
                PaintBigPictureFocusRing(p, QRectF(row).adjusted(1, 1, -1, -1), m.radius);
                p.restore();
            }
        }
        const auto visual = [&](QRect r) {
            return QStyle::visualRect(popup->layoutDirection(), row, r);
        };
        const int size = radio ? m.radio : m.icon;
        const QRect leading =
            visual({row.left() + m.padding, row.center().y() - size / 2, size, size});
        const qreal dpr = popup->devicePixelRatioF();
        if (radio) {
            p.setPen(QPen(checked ? Color::Accent() : Color::Stroke(), 2));
            p.setBrush(Qt::NoBrush);
            p.drawEllipse(leading.adjusted(1, 1, -1, -1));
            if (checked) {
                p.setPen(Qt::NoPen);
                p.setBrush(Color::Accent());
                const int margin = size / 4;
                p.drawEllipse(leading.adjusted(margin, margin, -margin, -margin));
            }
        } else if (checked) {
            p.drawPixmap(leading.topLeft(), IconPixmap(u"check", size, Color::Accent(), dpr));
        } else if (!icon.isNull()) {
            p.drawPixmap(leading, icon.pixmap(leading.size(), dpr,
                                              enabled ? QIcon::Normal : QIcon::Disabled));
        }
        int trailing = m.padding;
        if (submenu) {
            const int arrow = m.label;
            const QRect box = visual(
                {row.right() - trailing - arrow, row.center().y() - arrow / 2, arrow, arrow});
            p.drawPixmap(box.topLeft(),
                         IconPixmap(popup->isRightToLeft() ? u"caret-left" : u"caret-right", arrow,
                                    Color::TextMuted(), dpr));
            trailing += arrow + m.gap;
        } else if (active && enabled) {
            const QRect box = visual(
                {row.right() - trailing - m.icon, row.center().y() - m.icon / 2, m.icon, m.icon});
            PaintControllerGlyph(p, box, ControllerGlyph::A, Color::Text(), Color::InverseInk());
            trailing += m.icon + m.gap;
        }
        int indent = m.padding + size + m.gap;
        if (radio && !icon.isNull()) {
            const QRect box =
                visual({row.left() + indent, row.center().y() - m.icon / 2, m.icon, m.icon});
            p.drawPixmap(box,
                         icon.pixmap(box.size(), dpr, enabled ? QIcon::Normal : QIcon::Disabled));
            indent += m.icon + m.gap;
        }
        const QRect text = visual(row.adjusted(indent, 0, -trailing, 0));
        p.setFont(Font(m.label));
        p.setPen(!enabled      ? Color::TextDisabled()
                 : destructive ? Color::DestructiveText()
                               : Color::Text());
        const auto flags = Qt::AlignVCenter | Qt::TextWordWrap;
        const QRect wrapped = p.boundingRect(text, flags, label);
        if (wrapped.width() <= text.width() && wrapped.height() <= text.height()) {
            p.drawText(text, flags, label);
        } else {
            p.drawText(text, Qt::AlignVCenter,
                       p.fontMetrics().elidedText(label, Qt::ElideRight, text.width()));
        }
    }

    void Paint() const {
        QPainter p(popup);
        p.setCompositionMode(QPainter::CompositionMode_Source);
        p.fillRect(popup->rect(), covered ? QColor(Qt::transparent)
                                          : Color::WithAlpha(Color::DialogScrim(), 0x99));
        if (covered) {
            return;
        }
        p.setCompositionMode(QPainter::CompositionMode_SourceOver);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(Color::Stroke(), 1));
        const bool phone = m.factor == BigPictureFormFactor::Phone;
        if (phone) {
            p.setBrush(Color::MenuSurface());
            p.drawRoundedRect(panel.adjusted(-1, 0, 1, 25), 24, 24);
            p.setPen(Qt::NoPen);
            p.setBrush(Color::Ink(0x4d));
            p.drawRoundedRect(panel.center().x() - 20, panel.top() + 10, 40, 5, 3, 3);
        } else {
            p.setBrush(Color::WithAlpha(Color::MenuSurface(), 0xf7));
            p.drawRect(panel.adjusted(0, -1, 1, 1));
        }
        int y = panel.top() + m.top;
        const auto line = [&](const QString& text, const QFont& font, int height, int indent = 0) {
            p.setFont(font);
            const int width = rows.width() - indent;
            p.drawText(QRect(rows.left() + indent, y, width, height), Qt::AlignVCenter,
                       p.fontMetrics().elidedText(text, Qt::ElideRight, width));
            y += height;
        };
        if (!breadcrumb.isEmpty()) {
            p.setPen(Color::TextSoft());
            p.drawPixmap(
                rows.left(), y + 2,
                IconPixmap(u"caret-left", m.detail, Color::TextSoft(), popup->devicePixelRatioF()));
            line(breadcrumb, Font(m.detail), m.Px(23, 17, 17), m.detail + 8);
            y += 6;
        }
        if (!title.isEmpty()) {
            p.setPen(Color::Text());
            line(title, DisplayFont(m.title), m.Px(38, 26, 24));
        }
        if (!subtitle.isEmpty()) {
            y += 6;
            p.setPen(Color::TextSoft());
            line(subtitle, Font(m.detail, 400), m.Px(24, 17, 17));
        }
        if (!menu) {
            return;
        }
        p.setClipRect(rows.adjusted(-5, -5, 5, 5));
        for (QAction* action : menu->actions()) {
            QRect row = menu->actionGeometry(action);
            if (!action->isVisible() || !row.intersects(rows)) {
                continue;
            }
            row.setWidth(rows.width());
            if (auto* heading = Heading(action)) {
                QFont font = Font(m.hint, 600);
                font.setLetterSpacing(QFont::PercentageSpacing, 108);
                p.setFont(font);
                p.setPen(Color::TextMuted());
                const QRect text = row.adjusted(m.padding, 0, -m.padding, -7);
                p.drawText(text, Qt::AlignBottom,
                           p.fontMetrics().elidedText(heading->text().toUpper(), Qt::ElideRight,
                                                      text.width()));
                continue;
            }
            if (action->isSeparator()) {
                p.fillRect(row.left() + 12, row.center().y(), row.width() - 24, 1,
                           Color::Divider());
                continue;
            }
            const QIcon icon = action->property(PanelIcon).value<QIcon>();
            PaintRow(p, row,
                     {.label = MenuText(action->text()),
                      .icon = icon.isNull() ? action->icon() : icon,
                      .active = action == menu->activeAction(),
                      .enabled = action->isEnabled(),
                      .destructive = action->property("spotlightDestructive").toBool(),
                      .submenu = action->menu() != nullptr,
                      .radio = action->isCheckable() && action->actionGroup() &&
                               action->actionGroup()->isExclusive(),
                      .checked = action->isChecked()});
        }
    }

    QWidget* popup;
    QMenu* menu;
    QComboBox* combo;
    QPointer<PopupPanel> parent_panel;
    QRect bounds;
    PanelMetrics m;
    QSize old_min;
    QSize old_max;
    QMargins old_margins;
    QString old_style;
    QPointer<QAbstractItemDelegate> old_delegate;
    QSize old_view_min;
    QMargins old_layout;
    QListView* list = nullptr;
    QSize old_grid;
    bool old_wrap = false;
    bool covered = false;
    QString title;
    QString subtitle;
    QString breadcrumb;
    QRect panel;
    QRect rows;
};

class MenuStyle final : public QObject {
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (!panels.isEmpty()) {
            if (auto* panel = panels.value(watched)) {
                if (event->type() == QEvent::Hide) {
                    panels.remove(watched);
                    panel->Restore();
                    delete panel;
                    return false;
                }
                return panel->Handle(event);
            }
        }
        auto* menu = qobject_cast<QMenu*>(watched);
        if (event->type() == QEvent::Show && IsBigPictureActive() &&
            (menu || (watched->inherits("QComboBoxPrivateContainer") &&
                      qobject_cast<QComboBox*>(watched->parent())))) {
            auto* panel = new PopupPanel(static_cast<QWidget*>(watched),
                                         panels.value(QApplication::activePopupWidget()));
            panels.insert(watched, panel);
            connect(watched, &QObject::destroyed, panel,
                    [this, watched] { panels.remove(watched); });
            return false;
        }
        if (!menu) {
            return false;
        }
        switch (event->type()) {
        case QEvent::Polish:
            PreparePopupWindow(menu);
            if (!menu->property("spotlightSized").toBool()) {
                menu->setProperty("spotlightSized", true);
                connect(menu, &QMenu::aboutToShow, menu, [menu] {
                    menu->setMinimumWidth(std::max(menu->minimumWidth(), ContentWidth(*menu)));
                });
            }
            return false;
        case QEvent::Paint:
            if (!FitsPanel(*menu)) {
                return false;
            }
            PaintMenu(*menu, *static_cast<QPaintEvent*>(event));
            return true;
        default:
            return false;
        }
    }

private:
    QHash<QObject*, PopupPanel*> panels;
};

} // namespace

Menu::Menu(QWidget* parent) : QMenu(parent) {
    PreparePopupWindow(this);
}

Menu* Menu::AddSubmenu(const QIcon& icon, const QString& title) {
    auto* menu = new Menu(this);
    menu->setTitle(title);
    menu->setIcon(icon);
    addMenu(menu);
    return menu;
}

void Menu::AddSharedMenu(QMenu* menu, const QIcon& icon) {
    addMenu(menu)->setProperty(PanelIcon, icon);
}

void Menu::AddHeading(const QString& text, Heading style) {
    const bool caps = style == Heading::Caps;
    auto* label = new MenuHeading(text, this);
    QFont font = Font(caps ? 11 : 12, 600);
    if (caps) {
        font.setCapitalization(QFont::AllUppercase);
        font.setLetterSpacing(QFont::PercentageSpacing, 106);
    }
    label->setFont(font);
    label->setContentsMargins(12, caps ? 8 : 6, 12, caps ? 4 : 6);
    label->setStyleSheet(
        QStringLiteral("color: %1; background: transparent;")
            .arg((caps ? Color::TextMuted() : Color::TextSecondary()).name(QColor::HexArgb)));
    auto* action = new QWidgetAction(this);
    action->setProperty("spotlightHeading", true);
    action->setDefaultWidget(label);
    action->setEnabled(false);
    addAction(action);
}

void SetHotkeyHint(QAction* action, const QKeySequence& keys, const QString& controller) {
    const QString key = keys.toString(QKeySequence::NativeText);
    QStringList parts{key, controller};
    parts.removeAll(QString{});
    action->setProperty(HotkeyHint, parts.join(QStringLiteral(" · ")));
    action->setProperty("spotlightKey", key);
}

void InstallMenuStyle(QApplication& application) {
    application.installEventFilter(new MenuStyle(&application));
}

} // namespace Spotlight
