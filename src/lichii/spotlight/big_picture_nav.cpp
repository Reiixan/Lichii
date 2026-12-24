// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <limits>

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAbstractSlider>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QCoreApplication>
#include <QDialog>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QPlainTextEdit>
#include <QProgressDialog>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QScrollArea>
#include <QScrollBar>
#include <QTabBar>
#include <QTableView>
#include <QTextEdit>
#include <QTimer>
#include <QTreeView>

#include "lichii/spotlight/big_picture_boot.h"
#include "lichii/spotlight/big_picture_nav.h"
#include "lichii/spotlight/controller_keyboard.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {

namespace {

bool IsFocusableControl(const QWidget* widget) {
    if (widget == nullptr || !widget->isVisible() || !widget->isEnabled()) {
        return false;
    }
    if (!(widget->focusPolicy() & Qt::TabFocus)) {
        const auto* button = qobject_cast<const QAbstractButton*>(widget);
        if (!button || widget->focusPolicy() == Qt::NoFocus ||
            (!button->group() && !button->autoExclusive())) {
            return false;
        }
    }
    if (widget->width() <= 0 || widget->height() <= 0) {
        return false;
    }
    if (qobject_cast<const QScrollBar*>(widget) != nullptr ||
        qobject_cast<const QAbstractSpinBox*>(widget->parentWidget()) != nullptr) {
        return false;
    }
    if (const auto* parent_view = qobject_cast<const QAbstractItemView*>(widget->parentWidget());
        parent_view != nullptr && parent_view->viewport() == widget) {
        return false;
    }
    if (const auto* parent_scroll = qobject_cast<const QScrollArea*>(widget->parentWidget());
        parent_scroll != nullptr && parent_scroll->viewport() == widget) {
        return false;
    }
    if (const auto* group = qobject_cast<const QGroupBox*>(widget)) {
        return group->isCheckable();
    }
    return qobject_cast<const QAbstractButton*>(widget) != nullptr ||
           qobject_cast<const QLineEdit*>(widget) != nullptr ||
           qobject_cast<const QComboBox*>(widget) != nullptr ||
           qobject_cast<const QAbstractSpinBox*>(widget) != nullptr ||
           qobject_cast<const QAbstractSlider*>(widget) != nullptr ||
           qobject_cast<const QAbstractItemView*>(widget) != nullptr ||
           qobject_cast<const QTabBar*>(widget) != nullptr ||
           widget->property("controllerPan").toBool() ||
           qobject_cast<const SegmentedControl*>(widget) != nullptr ||
           qobject_cast<const QPlainTextEdit*>(widget) != nullptr ||
           qobject_cast<const QTextEdit*>(widget) != nullptr;
}

bool IsDirectional(ControllerNavAction action) {
    return action == ControllerNavAction::Up || action == ControllerNavAction::Down ||
           action == ControllerNavAction::Left || action == ControllerNavAction::Right;
}

Qt::Key KeyFromAction(ControllerNavAction action) {
    switch (action) {
    case ControllerNavAction::Up:
        return Qt::Key_Up;
    case ControllerNavAction::Down:
        return Qt::Key_Down;
    case ControllerNavAction::Left:
        return Qt::Key_Left;
    case ControllerNavAction::Right:
        return Qt::Key_Right;
    case ControllerNavAction::Confirm:
        return Qt::Key_Return;
    case ControllerNavAction::Back:
        return Qt::Key_Escape;
    default:
        return Qt::Key_unknown;
    }
}

QPoint CenterInWindow(const QWidget* widget) {
    return widget->mapToGlobal(widget->rect().center());
}

QRect RectInGlobal(const QWidget* widget) {
    return QRect(widget->mapToGlobal(QPoint(0, 0)), widget->size());
}

QRect AnchorRectForSpatialSource(const QWidget* widget) {
    if (const auto* view = qobject_cast<const QAbstractItemView*>(widget);
        view != nullptr && view->viewport() != nullptr) {
        const QModelIndex idx = view->currentIndex();
        if (idx.isValid()) {
            const QRect item_rect = view->visualRect(idx);
            if (item_rect.isValid() && !item_rect.isEmpty() &&
                view->viewport()->rect().intersects(item_rect)) {
                return QRect(view->viewport()->mapToGlobal(item_rect.topLeft()), item_rect.size());
            }
        }
    }
    return RectInGlobal(widget);
}

bool IsTextInput(const QWidget* widget) {
    return qobject_cast<const QLineEdit*>(widget) != nullptr ||
           qobject_cast<const QTextEdit*>(widget) != nullptr ||
           qobject_cast<const QPlainTextEdit*>(widget) != nullptr;
}

QWidget* FindVisibleOverlay(QWidget* root) {
    if (root == nullptr) {
        return nullptr;
    }
    for (const auto& name :
         {QStringLiteral("spotlightModStore"), QStringLiteral("spotlightInGameMenu"),
          QStringLiteral("spotlightBigPictureMenu")}) {
        const auto overlays = root->findChildren<QWidget*>(name);
        for (auto* overlay : overlays) {
            if (overlay != nullptr && overlay->isVisible()) {
                return overlay;
            }
        }
    }
    return nullptr;
}

BigPictureBootOverlay* FindVisibleBootOverlay(QWidget* root) {
    if (root == nullptr) {
        return nullptr;
    }
    auto* boot = root->findChild<BigPictureBootOverlay*>(QStringLiteral("spotlightBigPictureBoot"));
    if (boot != nullptr && boot->isVisible() && boot->IsRunning()) {
        return boot;
    }
    return nullptr;
}

bool HasLocalControllerNav(const QWidget* widget) {
    for (const QWidget* cur = widget; cur != nullptr; cur = cur->parentWidget()) {
        if (cur->property("ownsControllerNavigation").toBool()) {
            return true;
        }
    }
    return false;
}

bool IsSettingsSurface(const QWidget* root) {
    if (root == nullptr) {
        return false;
    }
    if (root->objectName() == QStringLiteral("spotlightSettingsPage")) {
        return true;
    }
    return root->findChild<QWidget*>(QStringLiteral("spotlightSettingsPage")) != nullptr;
}

QWidget* FindBestFocusableInside(QWidget* container) {
    if (container == nullptr) {
        return nullptr;
    }
    if (IsFocusableControl(container)) {
        return container;
    }
    const auto controls = BigPictureNav::CollectFocusableWidgets(container);
    return controls.isEmpty() ? nullptr : controls.first();
}

QWidget* NextSettingsRow(QWidget* panel, QWidget* focused, ControllerNavAction direction) {
    const QPoint origin = CenterInWindow(focused);
    QWidget* best = nullptr;
    int nearest = std::numeric_limits<int>::max();
    int offset = std::numeric_limits<int>::max();
    for (auto* candidate : BigPictureNav::CollectFocusableWidgets(panel)) {
        const QPoint center = CenterInWindow(candidate);
        const int dy = direction == ControllerNavAction::Down ? center.y() - origin.y()
                                                               : origin.y() - center.y();
        if (dy < 10) {
            continue;
        }
        const auto* button = qobject_cast<QAbstractButton*>(candidate);
        const int dx = button && button->isChecked() ? 0 : std::abs(center.x() - origin.x());
        if (dy < nearest - 6 || (std::abs(dy - nearest) <= 6 && dx < offset)) {
            best = candidate;
            nearest = dy;
            offset = dx;
        }
    }
    return best;
}

/// The control Left and Right adjust once Confirm opened it: several choices count as one.
QWidget* AdjustableControl(QWidget* focused) {
    if (auto* parent = focused->parentWidget();
        parent != nullptr && parent->property("quickPresets").toBool()) {
        return parent;
    }
    return qobject_cast<QAbstractSlider*>(focused) != nullptr ||
                   qobject_cast<SegmentedControl*>(focused) != nullptr
               ? focused
               : nullptr;
}

QWidget* CheckedChoice(QWidget* choices) {
    for (auto* button : choices->findChildren<QAbstractButton*>(Qt::FindDirectChildrenOnly)) {
        if (button->isChecked() && button->isEnabled()) {
            return button;
        }
    }
    return nullptr;
}

/// The closest control beside this one, never one of a row above or below.
QWidget* ControlBeside(QWidget* root, QWidget* focused, ControllerNavAction direction,
                       const QWidget* skip = nullptr) {
    const QRect source = RectInGlobal(focused);
    QWidget* best = nullptr;
    int nearest = std::numeric_limits<int>::max();
    for (auto* candidate : BigPictureNav::CollectFocusableWidgets(root)) {
        const QRect target = RectInGlobal(candidate);
        const int distance = direction == ControllerNavAction::Left
                                 ? source.center().x() - target.center().x()
                                 : target.center().x() - source.center().x();
        if (candidate == focused || distance <= 2 || target.bottom() < source.top() ||
            target.top() > source.bottom() || (skip != nullptr && skip->isAncestorOf(candidate))) {
            continue;
        }
        const int score = distance + 2 * std::abs(target.center().y() - source.center().y());
        if (score < nearest) {
            nearest = score;
            best = candidate;
        }
    }
    if (best != nullptr && best->parentWidget()->property("quickPresets").toBool() &&
        best->parentWidget() != focused->parentWidget()) {
        if (auto* choice = CheckedChoice(best->parentWidget())) {
            return choice;
        }
    }
    return best;
}

bool IsCategoryButton(const QWidget* widget) {
    return widget->property("bigPictureCategoryButton").toBool();
}

/// The open category, or null while search results replace it.
QAbstractButton* OpenCategoryButton(const SettingsPage* page) {
    for (auto* button : page->findChildren<QAbstractButton*>()) {
        if (IsCategoryButton(button) && button->isVisible() && button->isChecked()) {
            return button;
        }
    }
    return nullptr;
}

} // namespace

BigPictureNav::BigPictureNav(QWidget* root, QObject* parent)
    : QObject(parent), main_window(root) {}

BigPictureNav::~BigPictureNav() {
    SetEnabled(false);
}

void BigPictureNav::SetEnabled(bool on) {
    if (enabled == on) {
        return;
    }
    enabled = on;
    if (enabled) {
        qApp->installEventFilter(this);
        RefreshCues();
    } else {
        qApp->removeEventFilter(this);
        focus_stack.clear();
        StopAdjusting();
    }
}

void BigPictureNav::SetGameplayActive(bool active) {
    gameplay_active = active;
}

void BigPictureNav::SetGameplayActiveCallback(std::function<bool()> callback) {
    gameplay_active_fn = std::move(callback);
}

bool BigPictureNav::IsGameplayActive() const {
    return gameplay_active_fn ? gameplay_active_fn() : gameplay_active;
}

void BigPictureNav::SetCueBar(BigPictureCueBar* bar) {
    cue_bar = bar;
    if (enabled) {
        RefreshCues();
    }
}

void BigPictureNav::SetDefaultFocusTarget(QWidget* target) {
    default_target = target;
}

void BigPictureNav::SendSyntheticKey(QWidget* target, Qt::Key key) {
    if (target == nullptr || key == Qt::Key_unknown) {
        return;
    }
    QScopedValueRollback<bool> guard(dispatching_synthetic, true);
    QPointer<QWidget> receiver{target};
    QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
    QCoreApplication::sendEvent(target, &press);
    if (receiver) {
        QKeyEvent release(QEvent::KeyRelease, key, Qt::NoModifier);
        QCoreApplication::sendEvent(receiver, &release);
    }
}

void BigPictureNav::MarkKeyboardFocus(QWidget* widget) {
    if (widget == nullptr) {
        return;
    }
    if (QWidget* win = widget->window()) {
        win->setAttribute(Qt::WA_KeyboardFocusChange, true);
    }
    widget->setFocus(Qt::TabFocusReason);
    widget->update();
}

void BigPictureNav::EnsureWidgetVisible(QWidget* widget) {
    if (widget == nullptr) {
        return;
    }
    // Settings highlight the whole row and fade the edges that scroll on.
    QWidget* row = nullptr;
    bool settings = false;
    for (auto* parent = widget->parentWidget(); parent != nullptr;
         parent = parent->parentWidget()) {
        if (row == nullptr && parent->objectName() == QStringLiteral("settingsRow")) {
            row = parent;
        }
        settings |= qobject_cast<SettingsPage*>(parent) != nullptr;
    }
    for (QWidget* parent = widget->parentWidget(); parent != nullptr;
         parent = parent->parentWidget()) {
        if (auto* area = qobject_cast<QScrollArea*>(parent)) {
            if (settings && area->widget() != nullptr && area->widget()->isAncestorOf(widget)) {
                constexpr int Margin = 36;
                const bool fits = row != nullptr && area->widget()->isAncestorOf(row) &&
                                  row->height() + 2 * Margin <= area->viewport()->height();
                const QWidget* shown = fits ? row : widget;
                const QPoint center = shown->mapTo(area->widget(), shown->rect().center());
                area->ensureVisible(center.x(), center.y(), shown->width() / 2 + Margin,
                                    shown->height() / 2 + Margin);
            } else if (qobject_cast<QLineEdit*>(widget) && area->widget() &&
                       area->widget()->isAncestorOf(widget)) {
                const auto center = widget->mapTo(area->widget(), widget->rect().center());
                area->ensureVisible(center.x(), center.y(), 36, widget->height() / 2 + 6);
            } else {
                area->ensureWidgetVisible(widget, 36, 48);
            }
        }
    }
}

void BigPictureNav::FocusWidget(QWidget* widget) {
    if (widget == nullptr || !widget->isVisible() || !widget->isEnabled()) {
        return;
    }
    EnsureWidgetVisible(widget);
    MarkKeyboardFocus(widget);
    if (auto* view = qobject_cast<QAbstractItemView*>(widget)) {
        if (view->model() != nullptr && view->model()->rowCount() > 0 &&
            !view->currentIndex().isValid()) {
            const QModelIndex first = view->model()->index(0, 0);
            view->setCurrentIndex(first);
            view->scrollTo(first, QAbstractItemView::PositionAtCenter);
        }
    }
    RefreshCues();
}

void BigPictureNav::StartAdjusting(QWidget* control) {
    StopAdjusting();
    adjusting = control;
    control->setProperty("controllerAdjusting", true);
    control->update();
}

void BigPictureNav::StopAdjusting() {
    if (adjusting != nullptr) {
        adjusting->setProperty("controllerAdjusting", false);
        adjusting->update();
        adjusting = nullptr;
    }
}

bool BigPictureNav::MoveInSettings(SettingsPage* page, QWidget* focused,
                                   ControllerNavAction action) {
    auto* control = AdjustableControl(focused);
    if (control != nullptr && control == adjusting) {
        if (control != focused) {
            if (auto* choice = ControlBeside(control, focused, action)) {
                FocusWidget(choice);
            }
        } else if (auto* slider = qobject_cast<QAbstractSlider*>(focused)) {
            StepSlider(slider, action);
        } else {
            SendSyntheticKey(focused, KeyFromAction(action));
        }
        return true;
    }
    const bool in_row = page->Rows()->isAncestorOf(focused);
    if (auto* next = ControlBeside(in_row ? page->Rows() : page, focused, action, control);
        next != nullptr && IsCategoryButton(next) == IsCategoryButton(focused)) {
        FocusWidget(next);
        return true;
    }
    if (action == ControllerNavAction::Left && !IsCategoryButton(focused)) {
        QWidget* category = OpenCategoryButton(page);
        if (category == nullptr) {
            const auto controls = CollectFocusableWidgets(page);
            const auto first = std::ranges::find_if(controls, IsCategoryButton);
            category = first != controls.end() ? *first : nullptr;
        }
        if (category != nullptr) {
            settings_row = in_row ? focused : nullptr;
            FocusWidget(category);
        }
    }
    return true;
}

bool BigPictureNav::EnterSettingsRows(SettingsPage* page, QWidget* category) {
    if (auto* open = OpenCategoryButton(page); open != nullptr && open != category) {
        static_cast<QAbstractButton*>(category)->click();
    }
    QWidget* target = settings_row;
    if (target == nullptr || !IsFocusableControl(target) || !page->Rows()->isAncestorOf(target)) {
        target = FindBestFocusableInside(page->CurrentPanel());
    }
    if (target == nullptr) {
        target = FindBestFocusableInside(page->Rows());
    }
    if (target == nullptr) {
        return false;
    }
    FocusWidget(target);
    return true;
}

void BigPictureNav::StepSlider(QAbstractSlider* slider, ControllerNavAction action) {
    const int step = std::max(slider->singleStep(), (slider->maximum() - slider->minimum()) / 20);
    slider->setValue(slider->value() + (action == ControllerNavAction::Right ? step : -step));
}

void BigPictureNav::PushFocusRestore(QWidget* widget) {
    QWidget* target = widget != nullptr ? widget : QApplication::focusWidget();
    if (target == nullptr) {
        return;
    }
    focus_stack.removeAll(QPointer<QWidget>(target));
    focus_stack.push_back(target);
    if (focus_stack.size() > 16) {
        focus_stack.removeFirst();
    }
}

void BigPictureNav::RestoreFocus() {
    QWidget* root = ActiveRoot();
    while (!focus_stack.isEmpty()) {
        const auto target = focus_stack.last();
        if (!target || !target->isVisible() || !target->isEnabled()) {
            focus_stack.removeLast();
            continue;
        }
        if (root && target != root && !root->isAncestorOf(target)) {
            if (root->isAncestorOf(QApplication::focusWidget())) {
                return;
            }
            break;
        }
        focus_stack.removeLast();
        FocusWidget(target);
        return;
    }
    FocusInitial();
}

void BigPictureNav::FocusInitial() {
    if (QWidget* root = ActiveRoot(); root != nullptr && root != main_window) {
        if (QWidget* target = FindBestFocusableInside(root)) {
            FocusWidget(target);
            return;
        }
    }
    if (default_target != nullptr && default_target->isVisible() && default_target->isEnabled()) {
        if (QWidget* target = FindBestFocusableInside(default_target)) {
            FocusWidget(target);
            return;
        }
    }
    if (main_window != nullptr) {
        if (QWidget* target = FindBestFocusableInside(main_window)) {
            FocusWidget(target);
        }
    }
}

QWidget* BigPictureNav::ActiveRoot() const {
    if (QWidget* popup = QApplication::activePopupWidget(); popup != nullptr && popup->isVisible()) {
        return popup;
    }
    if (QWidget* modal = QApplication::activeModalWidget(); modal != nullptr && modal->isVisible()) {
        if (QWidget* overlay = FindVisibleOverlay(modal)) {
            return overlay;
        }
        return modal;
    }
    if (QWidget* overlay = FindVisibleOverlay(main_window); overlay != nullptr) {
        return overlay;
    }
    if (QWidget* active = QApplication::activeWindow(); active != nullptr && active->isVisible()) {
        if (QWidget* overlay = FindVisibleOverlay(active); overlay != nullptr) {
            return overlay;
        }
        return active;
    }
    return main_window;
}

QList<QWidget*> BigPictureNav::CollectFocusableWidgets(QWidget* root) {
    QList<QWidget*> result;
    if (root == nullptr) {
        return result;
    }
    const auto children = root->findChildren<QWidget*>();
    result.reserve(children.size());
    for (QWidget* child : children) {
        if (!IsFocusableControl(child)) {
            continue;
        }
        if (auto* parent_menu = qobject_cast<QMenu*>(child->window());
            parent_menu != nullptr && root != parent_menu) {
            continue;
        }
        result.push_back(child);
    }
    return result;
}

QWidget* BigPictureNav::FindSpatialNeighbor(QWidget* root, QWidget* current,
                                            ControllerNavAction direction) {
    if (root == nullptr || !IsDirectional(direction)) {
        return nullptr;
    }
    const QList<QWidget*> candidates = CollectFocusableWidgets(root);
    if (candidates.isEmpty()) {
        return nullptr;
    }
    if (current == nullptr || !candidates.contains(current)) {
        return candidates.first();
    }

    const QRect src = AnchorRectForSpatialSource(current);
    const QPoint src_center = src.center();
    QWidget* best = nullptr;
    double best_score = std::numeric_limits<double>::max();

    const bool menu_row = root->objectName() == QStringLiteral("spotlightInGameMenu") &&
                          (direction == ControllerNavAction::Up ||
                           direction == ControllerNavAction::Down);
    for (QWidget* candidate : candidates) {
        if (candidate == current) {
            continue;
        }
        const QRect dst = RectInGlobal(candidate);
        const QPoint dst_center = CenterInWindow(candidate);
        const double dx = dst_center.x() - src_center.x();
        const double dy = dst_center.y() - src_center.y();

        double primary = 0.0;
        double secondary = 0.0;
        bool overlaps_cross_axis = false;

        switch (direction) {
        case ControllerNavAction::Right:
            if (dx <= 2.0) {
                continue;
            }
            primary = dx;
            secondary = std::abs(dy);
            overlaps_cross_axis = dst.bottom() >= src.top() && dst.top() <= src.bottom();
            break;
        case ControllerNavAction::Left:
            if (dx >= -2.0) {
                continue;
            }
            primary = -dx;
            secondary = std::abs(dy);
            overlaps_cross_axis = dst.bottom() >= src.top() && dst.top() <= src.bottom();
            break;
        case ControllerNavAction::Down:
            if (dy <= 2.0) {
                continue;
            }
            primary = dy;
            secondary = std::abs(dx);
            overlaps_cross_axis = dst.right() >= src.left() && dst.left() <= src.right();
            break;
        case ControllerNavAction::Up:
            if (dy >= -2.0) {
                continue;
            }
            primary = -dy;
            secondary = std::abs(dx);
            overlaps_cross_axis = dst.right() >= src.left() && dst.left() <= src.right();
            break;
        default:
            continue;
        }

        const double weight = overlaps_cross_axis ? 1.15 : 2.6;
        const double score = menu_row ? primary * (root->width() + 1) + secondary
                                      : primary + secondary * weight;
        if (score < best_score) {
            best_score = score;
            best = candidate;
        }
    }
    return best;
}

bool BigPictureNav::IsItemViewAtBoundary(QWidget* view_widget, ControllerNavAction direction) {
    auto* view = qobject_cast<QAbstractItemView*>(view_widget);
    if (view == nullptr || view->model() == nullptr) {
        return true;
    }
    const QModelIndex current = view->currentIndex();
    if (!current.isValid()) {
        return true;
    }

    if (auto* tree = qobject_cast<QTreeView*>(view)) {
        switch (direction) {
        case ControllerNavAction::Up:
            return !tree->indexAbove(current).isValid();
        case ControllerNavAction::Down:
            return !tree->indexBelow(current).isValid();
        case ControllerNavAction::Left:
            return !tree->isExpanded(current) && current.parent() == tree->rootIndex();
        case ControllerNavAction::Right:
            return !tree->itemsExpandable() || !tree->model()->hasChildren(current);
        default:
            return true;
        }
    }
    if (qobject_cast<QTableView*>(view) != nullptr &&
        (direction == ControllerNavAction::Left || direction == ControllerNavAction::Right)) {
        const int step = direction == ControllerNavAction::Left ? -1 : 1;
        for (int column = current.column() + step;
             column >= 0 && column < view->model()->columnCount(); column += step) {
            if (view->visualRect(current.siblingAtColumn(column)).isValid()) {
                return false;
            }
        }
        return true;
    }
    if (auto* list_view = qobject_cast<QListView*>(view)) {
        if (!list_view->isWrapping() && list_view->flow() == QListView::TopToBottom &&
            (direction == ControllerNavAction::Left || direction == ControllerNavAction::Right)) {
            return true;
        }
        const bool single_row_carousel =
            !list_view->isWrapping() && list_view->flow() == QListView::LeftToRight;
        if (single_row_carousel) {
            if (direction == ControllerNavAction::Up || direction == ControllerNavAction::Down) {
                return true;
            }
            if (direction == ControllerNavAction::Left) {
                return current.row() <= 0;
            }
            if (direction == ControllerNavAction::Right) {
                return current.row() >= view->model()->rowCount() - 1;
            }
        }
    }

    const QRect rect = view->visualRect(current);
    if (!rect.isValid()) {
        return false;
    }
    const int rows = view->model()->rowCount();
    if (direction == ControllerNavAction::Up) {
        for (int r = 0; r < rows; ++r) {
            const QRect other = view->visualRect(view->model()->index(r, 0));
            if (other.isValid() && other.center().y() < rect.top() - 4) {
                return false;
            }
        }
        return true;
    }
    if (direction == ControllerNavAction::Down) {
        for (int r = 0; r < rows; ++r) {
            const QRect other = view->visualRect(view->model()->index(r, current.column()));
            if (other.isValid() && other.center().y() > rect.bottom() + 4 &&
                other.left() <= rect.right() && other.right() >= rect.left()) {
                return false;
            }
        }
        return true;
    }
    if (direction == ControllerNavAction::Left) {
        return current.row() <= 0;
    }
    if (direction == ControllerNavAction::Right) {
        return current.row() >= rows - 1;
    }
    return false;
}

bool BigPictureNav::HandleMenuAction(QMenu* menu, ControllerNavAction action) {
    if (menu == nullptr) {
        return false;
    }
    switch (action) {
    case ControllerNavAction::Up:
    case ControllerNavAction::Down:
        SendSyntheticKey(menu, KeyFromAction(action));
        return true;
    case ControllerNavAction::Right:
        SendSyntheticKey(menu, Qt::Key_Right);
        return true;
    case ControllerNavAction::Left:
    case ControllerNavAction::Back: {
        SendSyntheticKey(menu, Qt::Key_Escape);
        if (!QApplication::activePopupWidget()) {
            RestoreFocus();
        }
        return true;
    }
    case ControllerNavAction::Confirm: {
        if (!menu->activeAction()) {
            SendSyntheticKey(menu, Qt::Key_Down);
        }
        if (auto* active = menu->activeAction()) {
            SendSyntheticKey(menu, active->menu() ? Qt::Key_Right : Qt::Key_Return);
            if (!QApplication::activePopupWidget() && !QApplication::activeModalWidget()) {
                RestoreFocus();
            }
        }
        return true;
    }
    default:
        return true;
    }
}

bool BigPictureNav::HandleItemViewAction(QWidget* view_widget, ControllerNavAction action) {
    auto* view = qobject_cast<QAbstractItemView*>(view_widget);
    if (view == nullptr) {
        return false;
    }
    if (action == ControllerNavAction::Confirm) {
        const QModelIndex current = view->currentIndex();
        if (current.isValid()) {
            PushFocusRestore(view);
            SendSyntheticKey(view, Qt::Key_Return);
            return true;
        }
        return false;
    }
    if (IsDirectional(action)) {
        if (IsItemViewAtBoundary(view, action)) {
            return false;
        }
        if (auto* list_view = qobject_cast<QListView*>(view);
            list_view != nullptr && !list_view->isWrapping() &&
            list_view->flow() == QListView::LeftToRight) {
            const int delta = action == ControllerNavAction::Right ? 1 : -1;
            const int next_row =
                std::clamp(view->currentIndex().row() + delta, 0, view->model()->rowCount() - 1);
            const QModelIndex next = view->model()->index(next_row, 0);
            if (next.isValid()) {
                view->setCurrentIndex(next);
                view->scrollTo(next, QAbstractItemView::PositionAtCenter);
                return true;
            }
        }
        SendSyntheticKey(view, KeyFromAction(action));
        if (view->currentIndex().isValid()) {
            view->scrollTo(view->currentIndex(), QAbstractItemView::EnsureVisible);
        }
        return true;
    }
    return false;
}

bool BigPictureNav::HandlePageStep(QWidget* root, int delta) {
    if (root == nullptr) {
        return false;
    }
    QList<QAbstractButton*> category_buttons;
    const auto buttons = root->findChildren<QAbstractButton*>();
    for (auto* button : buttons) {
        if (button != nullptr && button->isVisible() && button->isEnabled() &&
            button->property("bigPictureCategoryButton").toBool()) {
            category_buttons.push_back(button);
        }
    }
    if (!category_buttons.isEmpty()) {
        int current = -1;
        for (int i = 0; i < category_buttons.size(); ++i) {
            if (category_buttons[i]->isChecked()) {
                current = i;
                break;
            }
        }
        const int next =
            current < 0
                ? 0
                : (current + delta + category_buttons.size()) % category_buttons.size();
        category_buttons[next]->click();
        FocusWidget(category_buttons[next]);
        return true;
    }
    if (root == main_window) {
        emit CyclePlatformRequested(delta);
        return true;
    }
    return false;
}

bool BigPictureNav::HandleBack(QWidget* root, QWidget* focused) {
    if (auto* page = root->findChild<SettingsPage*>(); page && page->isVisible() &&
        page->NavigateBack()) {
        RestoreFocus();
        return true;
    }
    if (auto* combo = qobject_cast<QComboBox*>(focused);
        combo != nullptr && combo->view() != nullptr && combo->view()->isVisible()) {
        combo->hidePopup();
        return true;
    }
    if (auto* edit = qobject_cast<QLineEdit*>(focused); edit && root == main_window) {
        if (!edit->text().isEmpty()) {
            edit->clear();
            return true;
        }
        if (QWidget* pill = edit->parentWidget();
            pill != nullptr && pill->objectName() == QStringLiteral("spotlightBigPictureSearch")) {
            pill->hide();
        }
        RestoreFocus();
        return true;
    }
    if (root != nullptr &&
        (root->objectName() == QStringLiteral("spotlightInGameMenu") ||
         root->objectName() == QStringLiteral("spotlightBigPictureMenu") ||
         root->objectName() == QStringLiteral("spotlightModStore"))) {
        SendSyntheticKey(root, Qt::Key_Escape);
        return true;
    }
    if (auto* progress = qobject_cast<QProgressDialog*>(root)) {
        if (auto* cancel = progress->findChild<QPushButton*>(Qt::FindDirectChildrenOnly);
            cancel && cancel->isVisible()) {
            cancel->click();
        }
        return true;
    }
    if (auto* dialog = qobject_cast<QDialog*>(root)) {
        const bool keyboard = root->objectName() == QStringLiteral("spotlightControllerKeyboard");
        dialog->reject();
        if (!keyboard) {
            RestoreFocus();
        }
        return true;
    }
    if (root != nullptr && root != main_window) {
        SendSyntheticKey(root, Qt::Key_Escape);
        return true;
    }
    if (default_target != nullptr && default_target->isVisible() && focused != default_target &&
        !default_target->isAncestorOf(focused)) {
        FocusInitial();
        return true;
    }
    return false;
}

bool BigPictureNav::HandleFocusedWidgetAction(QWidget* root, QWidget* focused,
                                              ControllerNavAction action) {
    if (focused == nullptr) {
        return false;
    }
    if (action == ControllerNavAction::Confirm && OpenControllerKeyboard(focused)) {
        return true;
    }
    if (focused->property("controllerPan").toBool()) {
        if (IsDirectional(action)) {
            SendSyntheticKey(focused, KeyFromAction(action));
            return true;
        }
        if (action == ControllerNavAction::Confirm) {
            action = ControllerNavAction::Down;
        }
    }
    if (auto* tabs = qobject_cast<QTabBar*>(focused);
        tabs && (action == ControllerNavAction::Left || action == ControllerNavAction::Right)) {
        const int tab = tabs->currentIndex();
        SendSyntheticKey(tabs, KeyFromAction(action));
        if (tabs->currentIndex() != tab || root->findChild<SettingsPage*>() == nullptr) {
            return true;
        }
    }
    if (auto* group = qobject_cast<QGroupBox*>(focused);
        group && group->isCheckable() && action == ControllerNavAction::Confirm) {
        SendSyntheticKey(group, Qt::Key_Space);
        return true;
    }
    if ((action == ControllerNavAction::Up || action == ControllerNavAction::Down) &&
        (qobject_cast<QTextEdit*>(focused) || qobject_cast<QPlainTextEdit*>(focused))) {
        auto* scroll = static_cast<QAbstractScrollArea*>(focused)->verticalScrollBar();
        const bool down = action == ControllerNavAction::Down;
        if (down ? scroll->value() < scroll->maximum() : scroll->value() > scroll->minimum()) {
            scroll->triggerAction(down ? QAbstractSlider::SliderSingleStepAdd
                                       : QAbstractSlider::SliderSingleStepSub);
            return true;
        }
    }
    const bool phone_category = qobject_cast<PillButton*>(focused) != nullptr;
    if (focused->property("bigPictureCategoryButton").toBool() &&
        action == (phone_category ? ControllerNavAction::Down : ControllerNavAction::Right)) {
        if (auto* page = root->findChild<SettingsPage*>()) {
            if (EnterSettingsRows(page, focused)) {
                return true;
            }
        }
    }
    if (auto* page = root->findChild<SettingsPage*>();
        page != nullptr && page->isVisible() && page->isAncestorOf(focused)) {
        if (action == ControllerNavAction::Left || action == ControllerNavAction::Right) {
            return (qobject_cast<QAbstractItemView*>(focused) != nullptr &&
                    HandleItemViewAction(focused, action)) ||
                   MoveInSettings(page, focused, action);
        }
        if (auto* control = AdjustableControl(focused); control != nullptr &&
                                                        action == ControllerNavAction::Confirm &&
                                                        page->Rows()->isAncestorOf(focused)) {
            if (control != adjusting) {
                StartAdjusting(control);
                return true;
            }
            StopAdjusting();
            if (control == focused) {
                return true;
            }
        }
    }
    if (auto* spin = qobject_cast<QAbstractSpinBox*>(focused)) {
        if (action == ControllerNavAction::Left || action == ControllerNavAction::Right) {
            spin->stepBy(action == ControllerNavAction::Right ? 1 : -1);
            return true;
        }
    }
    if (auto* slider = qobject_cast<QAbstractSlider*>(focused)) {
        if (action == ControllerNavAction::Left || action == ControllerNavAction::Right) {
            StepSlider(slider, action);
            return true;
        }
    }
    if (auto* segments = qobject_cast<SegmentedControl*>(focused)) {
        if (action == ControllerNavAction::Left || action == ControllerNavAction::Right) {
            const int step = action == ControllerNavAction::Right ? 1 : -1;
            if (segments->CanStep(step)) {
                SendSyntheticKey(segments, KeyFromAction(action));
                return true;
            }
        }
    }
    if (auto* combo = qobject_cast<QComboBox*>(focused)) {
        if (action == ControllerNavAction::Confirm) {
            combo->showPopup();
            return true;
        }
        if (action == ControllerNavAction::Left || action == ControllerNavAction::Right) {
            if (auto* row = combo->parentWidget(); row && qobject_cast<QHBoxLayout*>(row->layout())) {
                if (auto* next = FindSpatialNeighbor(row, combo, action)) {
                    FocusWidget(next);
                    return true;
                }
            }
            SendSyntheticKey(combo, action == ControllerNavAction::Right ? Qt::Key_Down
                                                                        : Qt::Key_Up);
            return true;
        }
    }
    if (auto* button = qobject_cast<QAbstractButton*>(focused)) {
        if (action == ControllerNavAction::Confirm) {
            if (root->objectName() != QStringLiteral("spotlightControllerKeyboard")) {
                PushFocusRestore(button);
            }
            button->click();
            return true;
        }
    }
    if (qobject_cast<QAbstractItemView*>(focused) != nullptr) {
        if (HandleItemViewAction(focused, action)) {
            return true;
        }
        if (root == main_window && default_target != nullptr &&
            (focused == default_target || default_target->isAncestorOf(focused)) &&
            (action == ControllerNavAction::Left || action == ControllerNavAction::Right)) {
            // The ends of the shelf hold: Up reaches the buttons above it.
            return true;
        }
    }
    if (IsDirectional(action)) {
        if (action == ControllerNavAction::Up || action == ControllerNavAction::Down) {
            StopAdjusting();
            if (auto* page = root->findChild<SettingsPage*>();
                page != nullptr && page->isVisible() && page->isAncestorOf(focused)) {
                QWidget* next = page->Rows()->isAncestorOf(focused)
                                    ? NextSettingsRow(page->Rows(), focused, action)
                                    : nullptr;
                if (next == nullptr) {
                    next = FindSpatialNeighbor(page->PaneOf(focused), focused, action);
                }
                FocusWidget(next);
                return true;
            }
        }
        if (QWidget* next = FindSpatialNeighbor(root, focused, action)) {
            FocusWidget(next);
            return true;
        }
        if (action == ControllerNavAction::Down &&
            root->objectName() == QStringLiteral("spotlightInGameMenu")) {
            for (auto* parent = focused->parentWidget(); parent && parent != root;
                 parent = parent->parentWidget()) {
                if (auto* area = qobject_cast<QScrollArea*>(parent)) {
                    auto* bar = area->verticalScrollBar();
                    bar->setValue(bar->maximum());
                    return true;
                }
            }
        }
    }
    return false;
}

bool BigPictureNav::HandleAction(ControllerNavAction action) {
    if (!enabled) {
        return false;
    }

    if (action == ControllerNavAction::Guide) {
        if (auto* popup = QApplication::activePopupWidget();
            popup && popup->objectName() == QStringLiteral("spotlightInGameMenu")) {
            popup->hide();
            return true;
        }
        if (auto* modal = QApplication::activeModalWidget();
            modal != nullptr && modal->isVisible() && HasLocalControllerNav(modal)) {
            return false;
        }
        if (QApplication::activePopupWidget() || QApplication::activeModalWidget()) {
            return HandleAction(ControllerNavAction::Back);
        }
        emit GuideRequested();
        RefreshCues();
        return true;
    }

    if (IsGameplayActive()) {
        return false;
    }

    if (auto* boot = FindVisibleBootOverlay(main_window)) {
        switch (action) {
        case ControllerNavAction::Confirm:
        case ControllerNavAction::Back:
        case ControllerNavAction::ContextMenu:
        case ControllerNavAction::Search:
        case ControllerNavAction::Settings:
        case ControllerNavAction::ExitBigPicture:
            boot->Skip();
            break;
        default:
            break;
        }
        return true;
    }

    if (auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        menu != nullptr && menu->isVisible()) {
        return HandleMenuAction(menu, action);
    }

    QWidget* root = ActiveRoot();
    if (root == nullptr || HasLocalControllerNav(root)) {
        return false;
    }

    QWidget* focused = QApplication::focusWidget();
    if (focused == nullptr || !root->isAncestorOf(focused)) {
        if (focused != root) {
            focused = nullptr;
        }
    }

    if (action == ControllerNavAction::PagePrev) {
        return HandlePageStep(root, -1);
    }
    if (action == ControllerNavAction::PageNext) {
        return HandlePageStep(root, 1);
    }
    if (action == ControllerNavAction::Search && root == main_window) {
        PushFocusRestore(focused);
        emit OpenSearchRequested();
        RefreshCues();
        return true;
    }
    if (action == ControllerNavAction::Search) {
        if (auto* search = root->findChild<QLineEdit*>(QStringLiteral("spotlightSettingsSearch"));
            search && search->isVisible()) {
            FocusWidget(search);
            return OpenControllerKeyboard(search);
        }
    }
    if (action == ControllerNavAction::ContextMenu && root == main_window) {
        PushFocusRestore(focused);
        emit ContextMenuRequested();
        return true;
    }
    if (action == ControllerNavAction::ContextMenu && focused) {
        PushFocusRestore(focused);
        const auto pos = focused->rect().center();
        QContextMenuEvent context(QContextMenuEvent::Keyboard, pos, focused->mapToGlobal(pos));
        QCoreApplication::sendEvent(focused, &context);
        return context.isAccepted();
    }
    if (action == ControllerNavAction::Settings && root == main_window) {
        PushFocusRestore(focused);
        emit OpenSettingsRequested();
        return true;
    }
    if (action == ControllerNavAction::ExitBigPicture && root == main_window) {
        emit ExitBigPictureRequested();
        return true;
    }
    if (action == ControllerNavAction::Back && adjusting != nullptr) {
        const QPointer<QWidget> control = adjusting;
        StopAdjusting();
        if (auto* choice = CheckedChoice(control)) {
            FocusWidget(choice);
        }
        RefreshCues();
        return true;
    }
    if (action == ControllerNavAction::Back) {
        const bool handled = HandleBack(root, focused);
        RefreshCues();
        return handled;
    }

    if (focused == nullptr) {
        if (QWidget* first = FindBestFocusableInside(root)) {
            FocusWidget(first);
            return true;
        }
        return false;
    }

    const bool handled = HandleFocusedWidgetAction(root, focused, action);
    RefreshCues();
    return handled;
}

void BigPictureNav::RefreshCues() {
    QList<ControllerCue> cues;
    SettingsPage* page = nullptr;
    if (!enabled) {
        return;
    }
    if (qobject_cast<QMenu*>(QApplication::activePopupWidget()) != nullptr) {
        cues = {
            {ControllerGlyph::Dpad, tr("Move")},
            {ControllerGlyph::A, tr("Select")},
            {ControllerGlyph::B, tr("Back")},
        };
    } else {
        QWidget* root = ActiveRoot();
        QWidget* focused = QApplication::focusWidget();
        page = root != nullptr ? root->findChild<SettingsPage*>() : nullptr;
        if (root != nullptr && root->objectName() == QStringLiteral("spotlightInGameMenu")) {
            cues = {
                {ControllerGlyph::Dpad, tr("Navigate")},
                {ControllerGlyph::A, tr("Select")},
                {ControllerGlyph::B, tr("Resume")},
            };
        } else if (root != nullptr &&
                   root->objectName() == QStringLiteral("spotlightBigPictureMenu")) {
            cues = {
                {ControllerGlyph::Dpad, tr("Navigate")},
                {ControllerGlyph::A, tr("Select")},
                {ControllerGlyph::B, tr("Close")},
            };
        } else if (adjusting != nullptr) {
            cues = {
                {ControllerGlyph::Dpad, tr("Adjust")},
                {ControllerGlyph::A, tr("Done")},
            };
        } else if (IsSettingsSurface(root)) {
            cues = {
                {ControllerGlyph::Dpad, tr("Navigate")},
                {ControllerGlyph::A, page != nullptr && focused != nullptr &&
                                             page->Rows()->isAncestorOf(focused) &&
                                             AdjustableControl(focused) != nullptr
                                         ? tr("Change")
                                         : tr("Select")},
                {ControllerGlyph::L, tr("Prev")},
                {ControllerGlyph::R, tr("Next")},
                {ControllerGlyph::B, tr("Back")},
            };
        } else if (qobject_cast<QDialog*>(root) != nullptr) {
            cues = {
                {ControllerGlyph::Dpad, tr("Navigate")},
                {ControllerGlyph::A, tr("Confirm")},
                {ControllerGlyph::B, tr("Back")},
            };
        } else if (IsTextInput(focused)) {
            cues = {
                {ControllerGlyph::B, tr("Done")},
            };
        } else if (qobject_cast<QAbstractItemView*>(focused) != nullptr ||
                   focused == default_target ||
                   (FindVisibleBootOverlay(main_window) != nullptr && default_target != nullptr &&
                    default_target->isVisible())) {
            cues = {
                {ControllerGlyph::Dpad, tr("Choose a game")},
                {ControllerGlyph::A, tr("Play")},
            };
        } else {
            cues = {
                {ControllerGlyph::Dpad, tr("Navigate")},
                {ControllerGlyph::A, tr("Select")},
                {ControllerGlyph::B, tr("Back")},
            };
        }
    }

    if (cues != last_cues) {
        last_cues = cues;
        if (cue_bar != nullptr) {
            cue_bar->SetCues(cues);
        }
        if (page != nullptr) {
            page->SetCues(cues);
        }
        emit CuesChanged(cues);
    }
}

bool BigPictureNav::eventFilter(QObject* watched, QEvent* event) {
    if (dispatching_synthetic && event->type() == QEvent::ShortcutOverride &&
        static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        event->accept();
        return true;
    }
    if (!enabled) {
        return QObject::eventFilter(watched, event);
    }
    if (event->type() == QEvent::FocusIn || event->type() == QEvent::Show ||
        event->type() == QEvent::Hide) {
        if (auto* focused = QApplication::focusWidget();
            adjusting != nullptr && focused != adjusting && !adjusting->isAncestorOf(focused)) {
            StopAdjusting();
        }
        if (event->type() == QEvent::Show) {
            if (auto* widget = qobject_cast<QWidget*>(watched);
                widget && widget->isWindow() && (widget->isModal() || widget->windowType() == Qt::Popup)) {
                emit OverlayChanged();
            }
        }
        if (!refresh_pending) {
            refresh_pending = true;
            QTimer::singleShot(0, this, [this] {
                refresh_pending = false;
                if (enabled) {
                    emit OverlayChanged();
                    if (!IsGameplayActive()) {
                        RefreshCues();
                    }
                }
            });
        }
        return QObject::eventFilter(watched, event);
    }
    if (dispatching_synthetic || QWidget::keyboardGrabber() || IsGameplayActive()) {
        return QObject::eventFilter(watched, event);
    }
    if (event->type() == QEvent::ShortcutOverride) {
        auto* key_event = static_cast<QKeyEvent*>(event);
        if (key_event->modifiers() == Qt::NoModifier &&
            (key_event->key() == Qt::Key_Escape || key_event->key() == Qt::Key_Menu)) {
            key_event->accept();
            return true;
        }
        return QObject::eventFilter(watched, event);
    }
    if (event->type() != QEvent::KeyPress) {
        return QObject::eventFilter(watched, event);
    }

    auto* key_event = static_cast<QKeyEvent*>(event);
    if (auto* boot = FindVisibleBootOverlay(main_window)) {
        if (!key_event->isAutoRepeat()) {
            switch (key_event->key()) {
            case Qt::Key_Escape:
            case Qt::Key_Return:
            case Qt::Key_Enter:
            case Qt::Key_Space:
                boot->Skip();
                return true;
            default:
                break;
            }
        }
        return true;
    }

    if (key_event->modifiers() != Qt::NoModifier) {
        return QObject::eventFilter(watched, event);
    }

    if (key_event->key() == Qt::Key_Menu && !key_event->isAutoRepeat()) {
        return HandleAction(ControllerNavAction::Guide);
    }

    QWidget* focused = QApplication::focusWidget();
    if (IsTextInput(focused) && key_event->key() != Qt::Key_Escape &&
        key_event->key() != Qt::Key_Down && key_event->key() != Qt::Key_Up) {
        return QObject::eventFilter(watched, event);
    }

    switch (key_event->key()) {
    case Qt::Key_Up:
        return HandleAction(ControllerNavAction::Up);
    case Qt::Key_Down:
        return HandleAction(ControllerNavAction::Down);
    case Qt::Key_Left:
        return HandleAction(ControllerNavAction::Left);
    case Qt::Key_Right:
        return HandleAction(ControllerNavAction::Right);
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Space:
        if (IsTextInput(focused)) {
            return false;
        }
        return HandleAction(ControllerNavAction::Confirm);
    case Qt::Key_Escape:
        if (HandleAction(ControllerNavAction::Back)) {
            return true;
        }
        if (!key_event->isAutoRepeat()) {
            return HandleAction(ControllerNavAction::Guide);
        }
        return false;
    default:
        break;
    }
    return QObject::eventFilter(watched, event);
}

} // namespace Spotlight
