// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>

#include <QList>
#include <QObject>
#include <QPointer>
#include <QWidget>

#include "lichii/spotlight/big_picture.h"
#include "lichii/util/controller_navigation.h"

class QAbstractSlider;
class QMenu;

namespace Spotlight {

class SettingsPage;

/// Unified controller and keyboard focus router for Big Picture mode.
/// Handles Home zones, menus, Settings, In-Game Menu, dialogs, scrolling, and focus restoration
/// while never stealing input from active gameplay.
class BigPictureNav final : public QObject {
    Q_OBJECT

public:
    explicit BigPictureNav(QWidget* root, QObject* parent = nullptr);
    ~BigPictureNav() override;

    void SetEnabled(bool enabled);
    [[nodiscard]] bool IsEnabled() const {
        return enabled;
    }

    void SetGameplayActive(bool active);
    void SetGameplayActiveCallback(std::function<bool()> callback);
    [[nodiscard]] bool IsGameplayActive() const;

    void SetCueBar(BigPictureCueBar* bar);
    void SetDefaultFocusTarget(QWidget* target);

    /// Moves focus to the primary landing target (default focus target or first focusable control).
    void FocusInitial();

    /// Processes a semantic navigation action (from controller, keyboard, or tests).
    /// Returns true if handled. Always returns false when disabled or gameplay is active.
    bool HandleAction(ControllerNavAction action);

    /// Saves the current focus target before entering a menu, dialog, or overlay.
    void PushFocusRestore(QWidget* widget = nullptr);

    /// Restores the most recent valid focus target (falling back to the default target).
    void RestoreFocus();

    /// Recomputes cues for the currently active screen & focus widget and updates CueBar.
    void RefreshCues();

    /// Pure spatial focus helper: finds the best next focusable widget in a direction within root.
    static QWidget* FindSpatialNeighbor(QWidget* root, QWidget* current,
                                        ControllerNavAction direction);

    /// Collects visible, enabled, focusable descendant widgets inside root.
    static QList<QWidget*> CollectFocusableWidgets(QWidget* root);

    /// Scrolls any ancestor QScrollArea so widget stays comfortably visible.
    static void EnsureWidgetVisible(QWidget* widget);

signals:
    void GuideRequested();
    void OpenSettingsRequested();
    void OpenSearchRequested();
    void CyclePlatformRequested(int delta);
    void ExitBigPictureRequested();
    void ContextMenuRequested();
    void OverlayChanged();
    void CuesChanged(QList<ControllerCue> cues);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    QWidget* ActiveRoot() const;
    bool HandleMenuAction(QMenu* menu, ControllerNavAction action);
    bool HandleItemViewAction(QWidget* view, ControllerNavAction action);
    bool HandleFocusedWidgetAction(QWidget* root, QWidget* focused, ControllerNavAction action);
    bool HandleBack(QWidget* root, QWidget* focused);
    bool HandlePageStep(QWidget* root, int delta);
    /// Left and Right inside a settings page: along the row, then out to its category. They change
    /// a value only after Confirm on it.
    bool MoveInSettings(SettingsPage* page, QWidget* focused, ControllerNavAction action);
    /// Opens this category when it is not open yet, then focuses the row Left came from or the
    /// first.
    bool EnterSettingsRows(SettingsPage* page, QWidget* category);
    void StartAdjusting(QWidget* control);
    void StopAdjusting();
    static void StepSlider(QAbstractSlider* slider, ControllerNavAction action);
    void SendSyntheticKey(QWidget* target, Qt::Key key);
    void FocusWidget(QWidget* widget);
    static void MarkKeyboardFocus(QWidget* widget);
    static bool IsItemViewAtBoundary(QWidget* view, ControllerNavAction direction);

    QPointer<QWidget> main_window;
    QPointer<BigPictureCueBar> cue_bar;
    QPointer<QWidget> default_target;
    QPointer<QWidget> adjusting;
    /// The settings row Left came from, for Right to go back to.
    QPointer<QWidget> settings_row;
    bool enabled = false;
    bool gameplay_active = false;
    std::function<bool()> gameplay_active_fn;
    bool dispatching_synthetic = false;
    bool refresh_pending = false;
    QList<QPointer<QWidget>> focus_stack;
    QList<ControllerCue> last_cues;
};

} // namespace Spotlight
