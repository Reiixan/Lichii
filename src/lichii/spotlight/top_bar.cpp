// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QAction>
#include <QApplication>
#include <QCursor>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QTimer>
#include <QVBoxLayout>
#include <QWindow>

#ifdef Q_OS_WIN
#include <QtMath>
#include <qt_windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>
#ifdef _MSC_VER
#pragma comment(lib, "Dwmapi.lib")
#endif
#endif

#include "lichii/game/search_field.h"
#include "lichii/spotlight/dialog.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/top_bar.h"
#include "lichii/spotlight/widgets.h"
#include "qt_common/config/uisettings.h"

namespace Spotlight {

bool ClientFrame() {
#ifdef Q_OS_MACOS
    return false;
#else
    static const bool client = !UISettings::values.system_title_bar.GetValue();
    return client;
#endif
}

void UseClientFrame(QWidget* window) {
#ifdef Q_OS_WIN
    if (ClientFrame()) {
        window->setWindowFlags(window->windowFlags() | Qt::WindowMinMaxButtonsHint);
        RoundWindowCorners(window);
    }
#else
    window->setWindowFlag(Qt::FramelessWindowHint, ClientFrame());
#endif
}

namespace {

// The states showNormal() and showMaximized() set, without showing the window again: a visible
// QDialog runs the whole show path again, which puts the native window back at its old normal size
// in the maximized position and replays the fade-in.
void ToggleMaximized(QWidget* window) {
    const auto state = window->windowState() & ~(Qt::WindowMinimized | Qt::WindowFullScreen);
    window->setWindowState(window->isMaximized() ? state & ~Qt::WindowMaximized
                                                 : state | Qt::WindowMaximized);
}

// A modal window has no taskbar button of its own to come back from, so it minimizes the window
// it blocks, which hides it along with that window and shows both again on restore.
void Minimize(QWidget* window) {
    while (window->isModal() && window->parentWidget() != nullptr) {
        window = window->parentWidget()->window();
    }
    window->setWindowState(window->windowState() | Qt::WindowMinimized);
}

} // namespace

class WindowButton final : public QAbstractButton {
    Q_OBJECT

public:
    enum class Kind { Minimize, Maximize, Close };

    WindowButton(Kind kind_, QWidget* parent) : QAbstractButton(parent), kind(kind_) {
        setFixedSize(28, 28);
        setFocusPolicy(Qt::TabFocus);
        setMouseTracking(true);
        connect(this, &QAbstractButton::clicked, this, [this] {
            switch (kind) {
            case Kind::Minimize:
                Minimize(window());
                break;
            case Kind::Maximize:
                ToggleMaximized(window());
                break;
            case Kind::Close:
                window()->close();
                break;
            }
        });
    }

#ifdef Q_OS_WIN
    bool IsMaximizeButton() const {
        return kind == Kind::Maximize;
    }

    void SetNativeHover(bool hover) {
        native_hover = hover;
        update();
    }
#endif

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const bool hover = underMouse() || native_hover;
        const bool focused = HasKeyboardFocus(this);
        const bool close_hover = hover && kind == Kind::Close;
        const auto ink = close_hover ? Color::OnClose() : hover ? Color::Text() : Color::TextSoft();
        if (hover || focused) {
            painter.setPen(focused ? Color::Accent() : Qt::transparent);
            painter.setBrush(close_hover ? Color::CloseHover() : Color::Fill());
            painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 7, 7);
        }
        const auto icon = kind == Kind::Minimize    ? u"minus"
                          : kind == Kind::Close     ? u"x"
                          : window()->isMaximized() ? u"copy"
                                                    : u"square";
        const int size = kind == Kind::Maximize ? 14 : 16;
        painter.drawPixmap((width() - size) / 2, (height() - size) / 2,
                           IconPixmap(icon, size, ink, devicePixelRatioF()));
    }

    void enterEvent(QEnterEvent*) override {
        update();
    }
    void leaveEvent(QEvent*) override {
        update();
    }

private:
    Kind kind;
    bool native_hover = false;
};

namespace {

/// Keeps a press on the button that opened a menu from reopening it: the press closes the menu,
/// and Qt would otherwise replay it to the button.
class MenuButtonPress final : public QObject {
public:
    MenuButtonPress(QWidget* button_, QMenu* menu) : QObject(menu), button(button_) {}

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (event->type() == QEvent::MouseButtonPress && button && button->isVisible()) {
            const auto* press = static_cast<QMouseEvent*>(event);
            if (button->rect().contains(button->mapFromGlobal(press->globalPosition().toPoint()))) {
                static_cast<QWidget*>(watched)->setAttribute(Qt::WA_NoMouseReplay);
            }
        }
        return false;
    }

private:
    QPointer<QWidget> button;
};

/// "Emulation ▾": a pill with a caret, accent-ringed while its menu is open.
class TitleMenuButton final : public QAbstractButton {
public:
    TitleMenuButton(const QString& name, QWidget* parent) : QAbstractButton(parent) {
        setText(name);
        setAccessibleName(name);
        setCheckable(true);
        setFont(Font(12, 600));
        setFixedHeight(26);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::TabFocus);
    }

    QSize sizeHint() const override {
        return {10 + fontMetrics().horizontalAdvance(text()) + 4 + 16 + 6, 26};
    }

protected:
    void nextCheckState() override {}

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(hasFocus() || isChecked() ? QPen(Color::Accent()) : Qt::NoPen);
        const bool hovered = rect().contains(mapFromGlobal(QCursor::pos()));
        painter.setBrush(isChecked()           ? Color::AccentSoft()
                         : hovered || isDown() ? Color::ControlHover()
                                               : Color::Fill());
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 13, 13);
        painter.setFont(font());
        painter.setPen(Color::Text());
        painter.drawText(QRect{10, 0, width() - 36, height()}, Qt::AlignVCenter, text());
        painter.drawPixmap(
            width() - 22, 5,
            IconPixmap(u"caret-down", 16, Color::TextSecondary(), devicePixelRatioF()));
    }

    void enterEvent(QEnterEvent*) override {
        update();
    }
    void leaveEvent(QEvent*) override {
        update();
    }
};

} // namespace

#ifdef Q_OS_WIN
namespace {

POINT NativeClientPoint(const MSG& msg) {
    POINT point{GET_X_LPARAM(msg.lParam), GET_Y_LPARAM(msg.lParam)};
    MapWindowPoints(HWND_DESKTOP, msg.hwnd, &point, 1);
    return point;
}

QWidget* CaptionChildAt(QWidget& window, const MSG& msg) {
    const auto point = NativeClientPoint(msg);
    const auto scale = window.devicePixelRatioF();
    return window.childAt(qFloor(point.x / scale), qFloor(point.y / scale));
}

WindowButton* MaximizeButton(QWidget* child) {
    auto* button = qobject_cast<WindowButton*>(child);
    return button && button->IsMaximizeButton() && button->isEnabled() ? button : nullptr;
}

void FitMaximizedClient(RECT& bounds) {
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    const auto handle = MonitorFromRect(&bounds, MONITOR_DEFAULTTONEAREST);
    RECT client{};
    if (!GetMonitorInfoW(handle, &monitor) || !IntersectRect(&client, &bounds, &monitor.rcWork)) {
        return;
    }
    bounds = client;

    APPBARDATA bar{};
    bar.cbSize = sizeof(bar);
    bar.rc = monitor.rcMonitor;
    for (const auto edge : {ABE_LEFT, ABE_TOP, ABE_RIGHT, ABE_BOTTOM}) {
        bar.uEdge = edge;
        if (!SHAppBarMessage(ABM_GETAUTOHIDEBAREX, &bar)) {
            continue;
        }
        switch (edge) {
        case ABE_LEFT:
            bounds.left += 2;
            break;
        case ABE_TOP:
            bounds.top += 2;
            break;
        case ABE_RIGHT:
            bounds.right -= 2;
            break;
        case ABE_BOTTOM:
            bounds.bottom -= 2;
            break;
        }
    }
}

// Qt keeps the client size it last saw in WM_SIZE. A size change Qt did not record, such as one
// a DPI change makes, leaves it painting only that old size; a WM_SIZE makes it read the real one.
void SyncClientGeometry(QWidget& window) {
    const auto hwnd = reinterpret_cast<HWND>(window.internalWinId());
    RECT client{};
    if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd) || !GetClientRect(hwnd, &client)) {
        return;
    }
    const qreal ratio = window.devicePixelRatioF();
    if (qAbs(client.right - qRound(window.width() * ratio)) <= 1 &&
        qAbs(client.bottom - qRound(window.height() * ratio)) <= 1) {
        return;
    }
    SendMessageW(hwnd, WM_SIZE, IsZoomed(hwnd) ? SIZE_MAXIMIZED : SIZE_RESTORED,
                 MAKELPARAM(client.right, client.bottom));
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

// Undocumented messages Windows sends a captioned window to paint its themed caption and frame.
constexpr UINT NcUahDrawCaption = 0x00AE;
constexpr UINT NcUahDrawFrame = 0x00AF;

// On Windows 10 (where NativeWindowCorners applies a window region that disables DWM non-client
// rendering) or whenever DWM non-client rendering is off, DefWindowProc(WM_NCPAINT) paints classic
// caption buttons and a 1 px caption-bottom line into the window DC over the client area. On
// Windows 11 with DWM composing the frame normally, leaving WM_NCPAINT to DefWindowProc keeps
// DWM's rounded border and drop shadow intact.
bool SuppressNonClientPaint(HWND hwnd) {
    if (!SystemRoundsWindows()) {
        return true;
    }
    BOOL nc_rendering = FALSE;
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_NCRENDERING_ENABLED, &nc_rendering,
                                     sizeof(nc_rendering))) ||
        !nc_rendering) {
        return true;
    }
    RECT rgn_box{};
    return GetWindowRgnBox(hwnd, &rgn_box) != ERROR;
}

qintptr NativeResizeHit(QWidget& window, const MSG& msg) {
    RECT bounds{};
    if (IsZoomed(msg.hwnd) || !GetWindowRect(msg.hwnd, &bounds)) {
        return HTCLIENT;
    }
    const auto dpi = GetDpiForWindow(msg.hwnd);
    const int padding = GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    const int width = GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) + padding;
    const int height = GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) + padding;
    const int x = GET_X_LPARAM(msg.lParam);
    const int y = GET_Y_LPARAM(msg.lParam);
    const bool horizontal = window.minimumWidth() != window.maximumWidth();
    const bool vertical = window.minimumHeight() != window.maximumHeight();
    const bool left = horizontal && x < bounds.left + width;
    const bool right = horizontal && x >= bounds.right - width;
    if (vertical && y < bounds.top + height) {
        return left ? HTTOPLEFT : right ? HTTOPRIGHT : HTTOP;
    }
    if (vertical && y >= bounds.bottom - height) {
        return left ? HTBOTTOMLEFT : right ? HTBOTTOMRIGHT : HTBOTTOM;
    }
    return left ? HTLEFT : right ? HTRIGHT : HTCLIENT;
}

} // namespace

bool WindowsWindowFrame::HandleMessage(QWidget& window, void* message, qintptr* result) {
    const auto& msg = *static_cast<const MSG*>(message);
    if (msg.message == WM_NCMOUSELEAVE || msg.message == WM_MOUSEMOVE ||
        (msg.message == WM_SHOWWINDOW && !msg.wParam)) {
        SetHoveredMaximize(nullptr);
        return false;
    }

    const auto style = GetWindowLongPtrW(msg.hwnd, GWL_STYLE);
    constexpr auto caption_frame = WS_CAPTION | WS_THICKFRAME;
    if ((style & caption_frame) != caption_frame) {
        return false;
    }

    // DefWindowProc paints classic non-client chrome (caption buttons and the 1 px caption-bottom
    // rule) into the window DC for these messages once WM_NCCALCSIZE removes the non-client area,
    // especially on Windows 10 where SetWindowRgn disables DWM non-client composition.
    switch (msg.message) {
    case NcUahDrawCaption:
    case NcUahDrawFrame:
        *result = 0;
        return true;
    case WM_NCPAINT:
        if (SuppressNonClientPaint(msg.hwnd)) {
            *result = 0;
            return true;
        }
        return false;
    case WM_NCACTIVATE:
        if (IsIconic(msg.hwnd)) {
            return false;
        }
        // An lParam of -1 updates the activation state without repainting the non-client area.
        *result = DefWindowProcW(msg.hwnd, WM_NCACTIVATE, msg.wParam, -1);
        return true;
    case WM_SETTEXT:
    case WM_SETICON:
        // Without WS_CAPTION DefWindowProc updates the title or icon (taskbar, Alt+Tab) without
        // painting a caption. Restoring the style without SWP_FRAMECHANGED keeps the frame intact.
        SetWindowLongPtrW(msg.hwnd, GWL_STYLE, style & ~WS_CAPTION);
        *result = DefWindowProcW(msg.hwnd, msg.message, msg.wParam, msg.lParam);
        if (IsWindow(msg.hwnd)) {
            SetWindowLongPtrW(msg.hwnd, GWL_STYLE,
                              GetWindowLongPtrW(msg.hwnd, GWL_STYLE) | (style & WS_CAPTION));
        }
        return true;
    case WM_NCCALCSIZE: {
        auto& bounds = msg.wParam ? reinterpret_cast<NCCALCSIZE_PARAMS*>(msg.lParam)->rgrc[0]
                                  : *reinterpret_cast<RECT*>(msg.lParam);
        if (IsZoomed(msg.hwnd)) {
            FitMaximizedClient(bounds);
        }
        // Repaint the whole client after a resize instead of keeping the old pixels in a corner.
        *result = msg.wParam ? WVR_REDRAW : 0;
        return true;
    }
    case WM_WINDOWPOSCHANGED:
        if (const auto flags = reinterpret_cast<const WINDOWPOS*>(msg.lParam)->flags;
            !(flags & SWP_NOSIZE) || (flags & SWP_SHOWWINDOW)) {
            ScheduleGeometrySync(window);
        }
        return false;
    case WM_DPICHANGED:
        ScheduleGeometrySync(window);
        return false;
    case WM_NCHITTEST: {
        *result = HTCLIENT;
        if (QApplication::activePopupWidget()) {
            return true;
        }
        auto* child = CaptionChildAt(window, msg);
        // Only Windows 11 shows Snap Layouts on HTMAXBUTTON hover; on Windows 10 leaving the
        // button in HTCLIENT keeps DefWindowProc from handling HTMAXBUTTON non-client mouse events.
        if (SystemRoundsWindows() && (style & WS_MAXIMIZEBOX) && MaximizeButton(child)) {
            *result = HTMAXBUTTON;
            return true;
        }
        for (auto* parent = child ? child->parentWidget() : nullptr; parent && parent != &window;
             parent = parent->parentWidget()) {
            if (qobject_cast<WindowDragBar*>(parent)) {
                return true;
            }
        }
        *result = NativeResizeHit(window, msg);
        if (*result == HTCLIENT && qobject_cast<WindowDragBar*>(child)) {
            *result = HTCAPTION;
        }
        return true;
    }
    case WM_NCMOUSEMOVE: {
        auto* button =
            msg.wParam == HTMAXBUTTON ? MaximizeButton(CaptionChildAt(window, msg)) : nullptr;
        if (button && !hovered_maximize) {
            TRACKMOUSEEVENT track{sizeof(TRACKMOUSEEVENT), TME_LEAVE | TME_NONCLIENT, msg.hwnd, 0};
            TrackMouseEvent(&track);
        }
        SetHoveredMaximize(button);
        return false;
    }
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK:
    case WM_NCLBUTTONUP:
        if (msg.wParam == HTMAXBUTTON) {
            const auto point = NativeClientPoint(msg);
            const bool pressed = msg.message != WM_NCLBUTTONUP;
            const auto keys = (pressed ? MK_LBUTTON : 0) |
                              (GetKeyState(VK_SHIFT) < 0 ? MK_SHIFT : 0) |
                              (GetKeyState(VK_CONTROL) < 0 ? MK_CONTROL : 0);
            SendMessageW(msg.hwnd, pressed ? WM_LBUTTONDOWN : WM_LBUTTONUP, keys,
                         MAKELPARAM(point.x, point.y));
            *result = 0;
            return true;
        }
        break;
    }
    return false;
}

void WindowsWindowFrame::HandleEvent(QWidget& window, QEvent* event) {
    if (event->type() == QEvent::WinIdChange && window.internalWinId() &&
        !window.windowFlags().testFlag(Qt::FramelessWindowHint)) {
        SetWindowPos(reinterpret_cast<HWND>(window.internalWinId()), nullptr, 0, 0, 0, 0,
                     SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

void WindowsWindowFrame::ScheduleGeometrySync(QWidget& window) {
    if (geometry_sync_pending) {
        return;
    }
    geometry_sync_pending = true;
    // Late enough that Qt has delivered the geometry of the WM_SIZE it handled itself.
    QTimer::singleShot(200, &window, [this, &window] {
        geometry_sync_pending = false;
        SyncClientGeometry(window);
    });
}

void WindowsWindowFrame::SetHoveredMaximize(WindowButton* button) {
    if (hovered_maximize == button) {
        return;
    }
    if (hovered_maximize) {
        hovered_maximize->SetNativeHover(false);
    }
    hovered_maximize = button;
    if (button) {
        button->SetNativeHover(true);
    }
}
#endif

FrameEdges::FrameEdges(QWidget* parent) : QWidget(parent) {
    setAttribute(Qt::WA_NoSystemBackground);
    setMouseTracking(true);
    setProperty("spotlightFrameEdges", true);
}

void FrameEdges::paintEvent(QPaintEvent*) {
    const QWidget* frame = window();
    // On Windows the main window keeps its native frame without the caption.
    if ((!frame->windowFlags().testFlag(Qt::FramelessWindowHint) && !NativeMainWindowFrame) ||
        (frame->windowState() & (Qt::WindowMaximized | Qt::WindowFullScreen))) {
        return;
    }
    // DWM draws the border of the rounded windows ApplyDarkToTopLevel asks for.
    if (SystemRoundsWindows()) {
        return;
    }
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(Color::WindowOutline(), 1));
    painter.setBrush(Qt::NoBrush);
    const qreal radius = std::max(0.0, frame->property(WindowCornerRadiusProperty).toReal() - 0.5);
    painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
}

void FrameEdges::resizeEvent(QResizeEvent*) {
    setMask(QRegion(rect()) - QRegion(rect().adjusted(Size, Size, -Size, -Size)));
}

void FrameEdges::leaveEvent(QEvent*) {
    if (manual_resize_edges == Qt::Edges()) {
        unsetCursor();
    }
}

void FrameEdges::mouseMoveEvent(QMouseEvent* event) {
    if (manual_resize_edges != Qt::Edges()) {
        if (event->buttons() & Qt::LeftButton) {
            ApplyManualResize(event->globalPosition().toPoint());
            event->accept();
            return;
        }
        manual_resize_edges = Qt::Edges();
    }
    const auto edges = EdgesAt(event->pos());
    if (edges == Qt::Edges()) {
        unsetCursor();
        return;
    }
    const bool horizontal = edges & (Qt::LeftEdge | Qt::RightEdge);
    const bool vertical = edges & (Qt::TopEdge | Qt::BottomEdge);
    if (horizontal && vertical) {
        const bool descending =
            edges == (Qt::TopEdge | Qt::LeftEdge) || edges == (Qt::BottomEdge | Qt::RightEdge);
        setCursor(descending ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor);
    } else {
        setCursor(horizontal ? Qt::SizeHorCursor : Qt::SizeVerCursor);
    }
}

void FrameEdges::mousePressEvent(QMouseEvent* event) {
    const auto edges = EdgesAt(event->pos());
    if (event->button() == Qt::LeftButton && edges != Qt::Edges()) {
        if (window()->windowHandle() && window()->windowHandle()->startSystemResize(edges)) {
            event->accept();
            return;
        }
        const QString platform = QGuiApplication::platformName();
        const bool is_wayland =
            platform == QStringLiteral("wayland") || platform == QStringLiteral("wayland-egl");
        if (!is_wayland) {
            manual_resize_edges = edges;
            resize_origin = event->globalPosition().toPoint();
            resize_start_geometry = window()->geometry();
            event->accept();
            return;
        }
    }
    QWidget::mousePressEvent(event);
}

void FrameEdges::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton && manual_resize_edges != Qt::Edges()) {
        manual_resize_edges = Qt::Edges();
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

Qt::Edges FrameEdges::EdgesAt(QPoint point) const {
    Qt::Edges result;
    const bool on_left = point.x() < Size;
    const bool on_right = point.x() >= width() - Size;
    const bool on_top = point.y() < Size;
    const bool on_bottom = point.y() >= height() - Size;
    if (on_left) {
        result |= Qt::LeftEdge;
    } else if (on_right) {
        result |= Qt::RightEdge;
    }
    if (on_top) {
        result |= Qt::TopEdge;
    } else if (on_bottom) {
        result |= Qt::BottomEdge;
    }
    // Expand corner diagonal hit zones along the outer edge strip so rounded corners stay easy to
    // grab.
    if (on_left || on_right) {
        if (point.y() < CornerSize) {
            result |= Qt::TopEdge;
        } else if (point.y() >= height() - CornerSize) {
            result |= Qt::BottomEdge;
        }
    }
    if (on_top || on_bottom) {
        if (point.x() < CornerSize) {
            result |= Qt::LeftEdge;
        } else if (point.x() >= width() - CornerSize) {
            result |= Qt::RightEdge;
        }
    }
    return result;
}

void FrameEdges::ApplyManualResize(QPoint global_pos) {
    QWidget* top = window();
    if (top == nullptr || top->isMaximized() || top->isFullScreen()) {
        return;
    }
    const QPoint delta = global_pos - resize_origin;
    const QSize min_size = top->minimumSize().expandedTo(QSize(1, 1));
    const QSize max_size = top->maximumSize();
    QRect geom = resize_start_geometry;
    if (manual_resize_edges & Qt::LeftEdge) {
        const int new_width =
            std::clamp(resize_start_geometry.width() - delta.x(), min_size.width(), max_size.width());
        geom.setLeft(resize_start_geometry.right() - new_width + 1);
    } else if (manual_resize_edges & Qt::RightEdge) {
        const int new_width =
            std::clamp(resize_start_geometry.width() + delta.x(), min_size.width(), max_size.width());
        geom.setWidth(new_width);
    }
    if (manual_resize_edges & Qt::TopEdge) {
        const int new_height = std::clamp(resize_start_geometry.height() - delta.y(),
                                          min_size.height(), max_size.height());
        geom.setTop(resize_start_geometry.bottom() - new_height + 1);
    } else if (manual_resize_edges & Qt::BottomEdge) {
        const int new_height = std::clamp(resize_start_geometry.height() + delta.y(),
                                          min_size.height(), max_size.height());
        geom.setHeight(new_height);
    }
    top->setGeometry(geom);
}

WindowDragBar::WindowDragBar(QWidget* parent) : QWidget(parent) {}

void WindowDragBar::AddWindowControls(QHBoxLayout* row) {
    if (!ClientFrame()) {
        return;
    }
    window_controls = new QWidget(this);
    window_controls->setStyleSheet(QStringLiteral("background: transparent;"));
    auto* controls = new QHBoxLayout(window_controls);
    controls->setContentsMargins(5, 0, 0, 0);
    controls->setSpacing(3);
    using enum WindowButton::Kind;
    const auto add = [&](WindowButton::Kind kind, const QString& description) {
        auto* button = new WindowButton(kind, window_controls);
        button->setToolTip(description);
        button->setAccessibleName(description);
        controls->addWidget(button);
    };
    add(Minimize, QWidget::tr("Minimize window"));
    add(Maximize, QWidget::tr("Maximize or restore window"));
    add(Close, QWidget::tr("Close window"));
    row->addWidget(window_controls);
}

void WindowDragBar::SetWindowControlsVisible(bool visible) {
    if (window_controls != nullptr) {
        window_controls->setVisible(visible);
    }
}

void WindowDragBar::mousePressEvent(QMouseEvent* event) {
    if (ClientFrame() && !window()->isFullScreen() && event->button() == Qt::LeftButton) {
        drag_origin = event->position().toPoint();
        drag_pending = true;
        manual_drag = false;
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void WindowDragBar::mouseMoveEvent(QMouseEvent* event) {
    if (manual_drag) {
        if (event->buttons() & Qt::LeftButton) {
            window()->move(event->globalPosition().toPoint() - manual_drag_offset);
            event->accept();
            return;
        }
        manual_drag = false;
    }
    if (drag_pending && (event->buttons() & Qt::LeftButton) &&
        (event->position().toPoint() - drag_origin).manhattanLength() >=
            QApplication::startDragDistance()) {
        drag_pending = false;
        if (window()->windowHandle() && window()->windowHandle()->startSystemMove()) {
            event->accept();
            return;
        }
        const QString platform = QGuiApplication::platformName();
        const bool is_wayland =
            platform == QStringLiteral("wayland") || platform == QStringLiteral("wayland-egl");
        if (!is_wayland && !window()->isMaximized() && !window()->isFullScreen()) {
            manual_drag = true;
            manual_drag_offset =
                event->globalPosition().toPoint() - window()->frameGeometry().topLeft();
            event->accept();
            return;
        }
    }
    QWidget::mouseMoveEvent(event);
}

void WindowDragBar::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) {
        drag_pending = false;
        manual_drag = false;
    }
    QWidget::mouseReleaseEvent(event);
}

void WindowDragBar::mouseDoubleClickEvent(QMouseEvent* event) {
    if (ClientFrame() && !window()->isFullScreen() && event->button() == Qt::LeftButton) {
        drag_pending = false;
        manual_drag = false;
        ToggleMaximized(window());
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

TopBar::TopBar(GameListSearchField* search, QMenu* multiplayer, QMenu* add, QAction* settings,
               QMenu* more, QWidget* parent)
    : WindowDragBar(parent), row(new QHBoxLayout), compact_row(new QHBoxLayout),
      platforms(new SegmentedControl({tr("All"), tr("Switch 2"), tr("Switch 1")},
                                     SegmentedControl::Kind::Light, 40, this)),
      search_field(search) {
    setObjectName(QStringLiteral("spotlightTopBar"));
    setFixedHeight(64);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addLayout(row, 1);
    layout->addLayout(compact_row);
    row->setContentsMargins(22, 0, ClientFrame() ? 14 : 20, 0);
    row->setSpacing(10);
    compact_row->setContentsMargins(row->contentsMargins());
    compact_row->setSpacing(row->spacing());

    logo = new QLabel(this);
    logo->setPixmap(
        QIcon(QStringLiteral(":/img/lichii.ico")).pixmap({26, 26}, devicePixelRatioF()));
    logo->setFixedSize(26, 26);
    logo->setAttribute(Qt::WA_TransparentForMouseEvents);
    row->addWidget(logo);

    wordmark = new QLabel(tr("Lichii"), this);
    wordmark->setFont(DisplayFont(18));
    wordmark->setAttribute(Qt::WA_TransparentForMouseEvents);
    row->addWidget(wordmark);
    row->addSpacing(21);

    platforms->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    platforms->setAccessibleName(tr("Filter by console"));
    connect(platforms, &SegmentedControl::CurrentChanged, this, [this](int index) {
        emit PlatformChanged(static_cast<Lichii::LibraryPlatform>(index));
    });
    row->addWidget(platforms);

    const auto link_menu = [this](QAbstractButton* button, QMenu* menu, bool align_left = false) {
        menu->installEventFilter(new MenuButtonPress(button, menu));
        const auto open_menu = [button, menu, align_left] {
            button->setDown(false);
            const int x = align_left ? 0 : button->width() - menu->sizeHint().width();
            menu->popup(button->mapToGlobal(QPoint(x, button->height() + 5)));
        };
        connect(button, &QAbstractButton::pressed, this, open_menu);
        connect(button, &QAbstractButton::clicked, this, [menu, open_menu] {
            if (IsBigPictureActive() && !menu->isVisible()) {
                open_menu();
            }
        });
    };

    if (multiplayer != nullptr) {
        multiplayer_button = new PillButton(tr("Multiplayer"), QStringLiteral("users"),
                                            PillButton::Kind::Control, 40, this);
        multiplayer_button->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        multiplayer_button->setToolTip(tr("Multiplayer rooms and public lobby"));
        multiplayer_button->setAccessibleName(tr("Multiplayer"));
        row->addWidget(multiplayer_button);
        connect(multiplayer_button, &QAbstractButton::pressed, multiplayer_button,
                [button = multiplayer_button] { button->SetKind(PillButton::Kind::Light); });
        connect(multiplayer, &QMenu::aboutToHide, multiplayer_button,
                [button = multiplayer_button] { button->SetKind(PillButton::Kind::Control); });
        link_menu(multiplayer_button, multiplayer, true);
    }

    row->addStretch();
    row->addWidget(search);

    add_button = new CircleButton(QStringLiteral("plus"), 38, this);
    add_button->setToolTip(tr("Add or load games"));
    add_button->setAccessibleName(add_button->toolTip());
    row->addWidget(add_button);
    link_menu(add_button, add);

    const auto action_button = [this](const QString& text, const QString& icon) {
        auto* button = new PillButton(text, icon, PillButton::Kind::Control, 40, this);
        button->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        button->setAccessibleName(text);
        row->addWidget(button);
        return button;
    };
    settings_button = action_button(tr("Settings"), QStringLiteral("gear-six"));
    settings_button->setEnabled(settings->isEnabled());
    connect(settings, &QAction::changed, settings_button,
            [btn = settings_button, settings] { btn->setEnabled(settings->isEnabled()); });
    connect(settings_button, &QAbstractButton::clicked, settings, &QAction::trigger);
    more_button = action_button(tr("Tools & help"), QStringLiteral("dots-three"));
    link_menu(more_button, more);
    AddWindowControls(row);
    wide_minimum = row->minimumSize().width();
    const int multiplayer_width =
        multiplayer_button != nullptr ? multiplayer_button->sizeHint().width() + row->spacing() : 0;
    const int filters_width =
        platforms->sizeHint().width() + multiplayer_width + search_field->minimumWidth();
    compact_minimum = std::max(wide_minimum - filters_width - 2 * row->spacing(),
                               filters_width + row->spacing() + row->contentsMargins().left() +
                                   row->contentsMargins().right());
}

void TopBar::SetPhoneViews(QWidget* views, QAction* search) {
    phone_views = views;
    phone_search = new CircleButton(QStringLiteral("magnifying-glass"), 38, this);
    phone_search->setAccessibleName(tr("Search games"));
    phone_search->hide();
    row->insertWidget(row->indexOf(add_button), phone_search);
    connect(phone_search, &QAbstractButton::clicked, search, &QAction::trigger);
}

void TopBar::SetFormFactor(BigPictureFormFactor factor, qreal next_scale) {
    const qreal clamped = std::clamp(next_scale, 0.72, 2.0);
    if (form_factor == factor && qFuzzyCompare(tv_scale, clamped)) {
        return;
    }
    form_factor = factor;
    tv_scale = clamped;
    const bool bp = factor != BigPictureFormFactor::Desktop;
    const bool tv = factor == BigPictureFormFactor::TV;
    const bool tablet = factor == BigPictureFormFactor::Tablet;
    const bool phone = factor == BigPictureFormFactor::Phone;

    SetWindowControlsVisible(!bp);

    const int logo_side = tv ? qRound(39.0 * tv_scale) : tablet ? 28 : 26;
    logo->setFixedSize(logo_side, logo_side);
    logo->setPixmap(QIcon(QStringLiteral(":/img/lichii.ico"))
                        .pixmap({logo_side, logo_side}, devicePixelRatioF()));
    wordmark->setFont(DisplayFont(tv ? qRound(27.0 * tv_scale) : tablet ? 20 : 18));

    const int ctrl_h = tv ? qRound(60.0 * tv_scale) : phone ? 38 : 40;
    const int action_px = tv ? qRound(21.0 * tv_scale) : bp ? 14 : 0;
    platforms->SetControlHeight(ctrl_h);
    if (add_button != nullptr) {
        add_button->SetDiameter(tv ? ctrl_h : bp ? ctrl_h : 38);
    }
    if (multiplayer_button != nullptr) {
        multiplayer_button->SetButtonHeight(ctrl_h, action_px);
        multiplayer_button->setText(phone ? QString{} : tr("Multiplayer"));
    }
    if (settings_button != nullptr) {
        settings_button->SetButtonHeight(ctrl_h, action_px);
        settings_button->setText(phone ? QString{} : tr("Settings"));
    }
    if (more_button != nullptr) {
        more_button->SetButtonHeight(ctrl_h, action_px);
        more_button->setText(phone ? QString{} : tr("Tools & help"));
    }

    const int search_max_w = tv ? qRound(400.0 * tv_scale) : tablet ? 280 : 300;
    search_field->SetFieldHeight(ctrl_h, search_max_w);
    search_field->setMinimumWidth(phone ? 84 : tv ? qRound(220.0 * tv_scale) : 145);

    const int side = tv ? qRound(96.0 * tv_scale) : phone ? 16 : tablet ? 48 : 22;
    const int right_side = bp ? side : (ClientFrame() ? 14 : 20);
    const int top_pad = tv ? qRound(48.0 * tv_scale) : tablet ? 28 : phone ? 8 : 0;
    const int gap = tv ? qRound(14.0 * tv_scale) : phone ? 6 : tablet ? 8 : 10;
    row->setContentsMargins(side, top_pad, right_side, 0);
    row->setSpacing(gap);
    compact_row->setContentsMargins(side, 0, right_side, bp ? (tablet ? 4 : 8) : 0);
    compact_row->setSpacing(gap);

    UpdateResponsiveLayout(width());
}

void TopBar::SetPlatform(Lichii::LibraryPlatform platform) {
    if (platforms != nullptr) {
        platforms->SetCurrentIndex(static_cast<int>(platform));
    }
}

void TopBar::CyclePlatform(int delta) {
    constexpr int Count = 3;
    const int next = (platforms->CurrentIndex() + delta + Count) % Count;
    platforms->SetCurrentIndex(next);
}

QRect TopBar::BrandMarkRectIn(const QWidget* target) const {
    if (logo == nullptr || target == nullptr) {
        return {};
    }
    return QRect(logo->mapTo(target, QPoint(0, 0)), logo->size());
}

QRect TopBar::BrandWordmarkRectIn(const QWidget* target) const {
    if (wordmark == nullptr || target == nullptr) {
        return {};
    }
    return QRect(wordmark->mapTo(target, QPoint(0, 0)), wordmark->size());
}

int TopBar::BrandWordmarkPixelSize() const {
    return wordmark != nullptr ? wordmark->font().pixelSize() : 18;
}

QSize TopBar::minimumSizeHint() const {
    if (form_factor == BigPictureFormFactor::Phone) {
        return {320, height()};
    }
    return {compact_minimum, height()};
}

void TopBar::UpdateResponsiveLayout(int width) {
    const bool bp = form_factor != BigPictureFormFactor::Desktop;
    const bool tv = form_factor == BigPictureFormFactor::TV;
    const bool phone = form_factor == BigPictureFormFactor::Phone;

    const bool tablet = form_factor == BigPictureFormFactor::Tablet;
    if (tv) {
        const int side = qRound(96.0 * tv_scale);
        const int top_pad = qRound(48.0 * tv_scale);
        row->setContentsMargins(side, top_pad, side, 0);
        compact_row->setContentsMargins(side, 0, side, 8);
    }

    const int live_wide_min =
        bp ? row->contentsMargins().left() + row->contentsMargins().right() +
                 logo->sizeHint().width() + wordmark->sizeHint().width() +
                 platforms->sizeHint().width() +
                 (multiplayer_button != nullptr ? multiplayer_button->sizeHint().width() : 0) +
                 search_field->minimumWidth() +
                 (add_button != nullptr ? add_button->sizeHint().width() : 0) +
                 (settings_button != nullptr ? settings_button->sizeHint().width() : 0) +
                 (more_button != nullptr ? more_button->sizeHint().width() : 0) +
                 qRound(120.0 * tv_scale)
           : wide_minimum;
    const bool needs_compact =
        bp ? (phone || tablet || width < live_wide_min) : (width < wide_minimum);
    const bool want_phone_layout = needs_compact && phone;

    if (needs_compact != compact || want_phone_layout != compact_phone_layout) {
        compact = needs_compact;
        compact_phone_layout = want_phone_layout;
        if (phone_search) {
            phone_search->setVisible(want_phone_layout);
            search_field->setVisible(!want_phone_layout);
        }
        row->removeWidget(platforms);
        compact_row->removeWidget(platforms);
        if (multiplayer_button != nullptr) {
            row->removeWidget(multiplayer_button);
            compact_row->removeWidget(multiplayer_button);
        }
        row->removeWidget(search_field);
        compact_row->removeWidget(search_field);
        while (QLayoutItem* item = compact_row->takeAt(0)) {
            delete item;
        }

        if (compact) {
            compact_row->addWidget(platforms);
            if (multiplayer_button != nullptr) {
                if (want_phone_layout) {
                    const int add_index = add_button != nullptr ? row->indexOf(add_button) : -1;
                    row->insertWidget(add_index >= 0 ? add_index : row->count(),
                                      multiplayer_button);
                } else {
                    compact_row->addWidget(multiplayer_button);
                }
            }
            if (!want_phone_layout) {
                compact_row->addStretch(1);
            }
            if (want_phone_layout && phone_views) {
                compact_row->addStretch();
                compact_row->addWidget(phone_views);
            } else {
                compact_row->addWidget(search_field, 1);
            }
        } else {
            row->insertWidget(3, platforms);
            if (multiplayer_button != nullptr) {
                row->insertWidget(4, multiplayer_button);
            }
            const int add_index = add_button != nullptr ? row->indexOf(add_button) : -1;
            row->insertWidget(add_index >= 0 ? add_index : row->count(), search_field);
        }
    }

    const int tv_wide_h = qRound(120.0 * tv_scale);
    const int tv_compact_h = qRound(184.0 * tv_scale);
    const int target_h = bp ? (compact ? (phone ? 104 : tablet ? 116 : tv_compact_h)
                                       : (tv ? tv_wide_h : 64))
                            : (compact ? 108 : 64);
    if (height() != target_h) {
        setFixedHeight(target_h);
    }
}

void TopBar::resizeEvent(QResizeEvent* event) {
    UpdateResponsiveLayout(event->size().width());
    WindowDragBar::resizeEvent(event);
}

RunningTitleBar::RunningTitleBar(QWidget* parent)
    : WindowDragBar(parent), title(new QLabel(this)), menus(new QWidget(this)),
      menu_row(new QHBoxLayout(menus)), row(new QHBoxLayout(this)) {
    setFixedHeight(Height);
    row->setContentsMargins(14, 0, 10, 0);
    row->setSpacing(9);
    title->setFont(Font(13, 600));
    title->setAttribute(Qt::WA_TransparentForMouseEvents);
    row->addWidget(title);
    row->addSpacing(6);
    menus->setStyleSheet(QStringLiteral("background: transparent;"));
    menu_row->setContentsMargins(0, 0, 0, 0);
    menu_row->setSpacing(6);
    row->addWidget(menus);
    row->addStretch(1);
    AddWindowControls(row);
    hide();
}

void RunningTitleBar::SetGameTitle(const QString& value) {
    title->setText(title->fontMetrics().elidedText(value, Qt::ElideRight, 320));
    title->setToolTip(title->text() == value ? QString{} : value);
}

void RunningTitleBar::AddMenu(const QString& name, QMenu* menu) {
    auto* button = new TitleMenuButton(name, menus);
    menu_row->addWidget(button);
    menu->installEventFilter(new MenuButtonPress(button, menu));
    connect(button, &QAbstractButton::pressed, menu, [button, menu] {
        button->setDown(false);
        button->setChecked(true);
        menu->popup(button->mapToGlobal(QPoint{0, button->height() + 6}));
    });
    connect(menu, &QMenu::aboutToHide, button, [button] { button->setChecked(false); });
}

void RunningTitleBar::SetExtraHeight(int extra) {
    extra_height = extra;
    if (!floating) {
        setFixedHeight(Height + extra_height);
    }
}

void RunningTitleBar::FloatOver(QWidget* screen) {
    floating_screen = screen;
    screen->installEventFilter(this);
    parentWidget()->installEventFilter(this);
    SetFloating(screen->isVisible());
}

bool RunningTitleBar::eventFilter(QObject* watched, QEvent* event) {
    if (watched == floating_screen &&
        (event->type() == QEvent::Show || event->type() == QEvent::Hide)) {
        SetFloating(event->type() == QEvent::Show);
    } else if (floating && watched == parentWidget() && event->type() == QEvent::Resize) {
        setGeometry(0, 0, parentWidget()->width(), height());
    }
    return WindowDragBar::eventFilter(watched, event);
}

void RunningTitleBar::SetFloating(bool value) {
    auto* frame = qobject_cast<QBoxLayout*>(parentWidget()->layout());
    if (floating == value || !frame) {
        return;
    }
    floating = value;
    // Without window controls the floating bar shows nothing, so clicks go to the screen below.
    setAttribute(Qt::WA_TransparentForMouseEvents, floating && !ClientFrame());
    title->setVisible(!floating);
    menus->setVisible(!floating);
    setFixedHeight(floating ? 52 : Height + extra_height);
    row->setContentsMargins(14, 0, floating ? 14 : 10, 0);
    if (floating) {
        frame->removeWidget(this);
        setGeometry(0, 0, parentWidget()->width(), height());
        raise();
        for (auto* child : parentWidget()->children()) {
            if (auto* widget = qobject_cast<QWidget*>(child);
                widget != nullptr && widget->property("spotlightFrameEdges").toBool()) {
                widget->raise();
                break;
            }
        }
    } else {
        frame->insertWidget(0, this);
    }
    update();
}

void RunningTitleBar::paintEvent(QPaintEvent*) {
    if (floating) {
        return;
    }
    QPainter painter(this);
    painter.fillRect(rect(), Color::Panel());
    painter.setPen(Color::Divider());
    painter.drawLine(rect().bottomLeft(), rect().bottomRight());
}

} // namespace Spotlight

#include "top_bar.moc"
