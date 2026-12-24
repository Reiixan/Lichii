// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QWidget>

#ifdef Q_OS_WIN
#include <QPointer>
#endif

#include "lichii/game/common.h"
#include "lichii/spotlight/big_picture.h"

class QAction;
class GameListSearchField;
class QLabel;
class QHBoxLayout;
class QMenu;

namespace Spotlight {

class CircleButton;
class PillButton;
class SegmentedControl;

#ifdef Q_OS_MACOS
inline constexpr bool HiddenMenuBar = false;
#else
/// The main window's menu bar stays hidden until Alt or the pin in the More menu shows it, and the
/// running game's menus sit in RunningTitleBar.
inline constexpr bool HiddenMenuBar = true;
#endif

/// Whether windows draw their own title bar, window controls and resize edges instead of the
/// system's. Off on macOS and with the system title bar setting; read once, so a change applies
/// after a restart.
bool ClientFrame();

#ifdef Q_OS_WIN
inline constexpr bool NativeMainWindowFrame = true;

class WindowButton;

class WindowsWindowFrame {
public:
    bool HandleMessage(QWidget& window, void* message, qintptr* result);
    /// Call from the window's event(): a new native window has its frame computed again, now
    /// that HandleMessage sees its messages.
    static void HandleEvent(QWidget& window, QEvent* event);

private:
    void SetHoveredMaximize(WindowButton* button);
    void ScheduleGeometrySync(QWidget& window);

    QPointer<WindowButton> hovered_maximize;
    bool geometry_sync_pending = false;
};
#else
inline constexpr bool NativeMainWindowFrame = false;
#endif

/// Gives a top-level window other than the main window the client frame when ClientFrame() is on.
/// On Windows it keeps the native frame with minimize and maximize, as the main window does, and
/// must forward its native messages to a WindowsWindowFrame; elsewhere it is a Qt frameless window.
/// Call it before the window is created.
void UseClientFrame(QWidget* window);

/// Whether the main window is a Qt frameless window with FrameEdges for resizing. On Windows it
/// keeps its native frame, and WindowsWindowFrame removes the caption.
inline bool QtFramelessMainWindow() {
    return ClientFrame() && !NativeMainWindowFrame;
}

/// Resize handles along the edges of a frameless window, masked to leave the inside clickable.
/// They also draw the window's 1 px outline, which Windows 11 draws itself. On Windows they only
/// draw it: the native frame handles resizing.
class FrameEdges final : public QWidget {
public:
    explicit FrameEdges(QWidget* parent);

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;

private:
    Qt::Edges EdgesAt(QPoint point) const;
    void ApplyManualResize(QPoint global_pos);

    static constexpr int Size = 6;
    static constexpr int CornerSize = 16;

    Qt::Edges manual_resize_edges;
    QPoint resize_origin;
    QRect resize_start_geometry;
};

class WindowDragBar : public QWidget {
    Q_OBJECT

public:
    explicit WindowDragBar(QWidget* parent);
    void AddWindowControls(QHBoxLayout* row);
    void SetWindowControlsVisible(bool visible);

protected:
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;

private:
    QWidget* window_controls = nullptr;
    QPoint drag_origin;
    QPoint manual_drag_offset;
    bool drag_pending = false;
    bool manual_drag = false;
};

class TopBar final : public WindowDragBar {
    Q_OBJECT

public:
    TopBar(GameListSearchField* search, QMenu* multiplayer, QMenu* add, QAction* settings,
           QMenu* more, QWidget* parent = nullptr);

    QSize minimumSizeHint() const override;
    void SetFormFactor(BigPictureFormFactor factor, qreal tv_scale = 1.0);
    void SetPlatform(Lichii::LibraryPlatform platform);
    void CyclePlatform(int delta);
    void SetPhoneViews(QWidget* views, QAction* search);
    QRect BrandMarkRectIn(const QWidget* target) const;
    QRect BrandWordmarkRectIn(const QWidget* target) const;
    int BrandWordmarkPixelSize() const;
    /// Whether controls wrapped to a row below the brand.
    bool IsCompact() const {
        return compact;
    }

signals:
    void PlatformChanged(Lichii::LibraryPlatform platform);

protected:
    void resizeEvent(QResizeEvent* event) override;

private:
    void UpdateResponsiveLayout(int width);

    QHBoxLayout* row;
    QHBoxLayout* compact_row;
    QLabel* logo = nullptr;
    QLabel* wordmark = nullptr;
    SegmentedControl* platforms;
    PillButton* multiplayer_button = nullptr;
    CircleButton* add_button = nullptr;
    PillButton* settings_button = nullptr;
    PillButton* more_button = nullptr;
    GameListSearchField* search_field;
    QWidget* phone_views = nullptr;
    CircleButton* phone_search = nullptr;
    BigPictureFormFactor form_factor = BigPictureFormFactor::Desktop;
    qreal tv_scale = 1.0;
    int wide_minimum = 0;
    int compact_minimum = 0;
    bool compact = false;
    bool compact_phone_layout = false;
};

class RunningTitleBar final : public WindowDragBar {
    Q_OBJECT

public:
    static constexpr int Height = 36;

    explicit RunningTitleBar(QWidget* parent);
    void SetGameTitle(const QString& value);
    /// Floats only the window controls over `screen` while it is shown, without a bar or title.
    void FloatOver(QWidget* screen);
    /// Adds a dropdown button after the game title that opens `menu` below it.
    void AddMenu(const QString& name, QMenu* menu);
    /// Grows the docked bar past its base height, with its row centred, to take up letterboxing.
    void SetExtraHeight(int extra);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    void SetFloating(bool value);

    QLabel* title;
    QWidget* menus;
    QHBoxLayout* menu_row;
    QHBoxLayout* row;
    QWidget* floating_screen = nullptr;
    bool floating = false;
    int extra_height = 0;
};

} // namespace Spotlight
