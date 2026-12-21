// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <QAbstractButton>
#include <QApplication>
#include <QFile>
#include <QHBoxLayout>
#include <QImage>
#include <QPainter>
#include <QPushButton>
#include <QTemporaryDir>
#include <QVBoxLayout>
#include <QWidget>
#include <QtTest/QtTest>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <dwmapi.h>
#include <windowsx.h>
#endif

#include "lichii/spotlight/dialog.h"
#include "lichii/spotlight/top_bar.h"
#include "qt_common/config/uisettings.h"

namespace {

constexpr QColor BackdropColor(16, 24, 40);

class TestClientFrameWindow final : public QWidget {
public:
    explicit TestClientFrameWindow(QWidget* parent = nullptr) : QWidget(parent) {
        setAttribute(Qt::WA_OpaquePaintEvent);
        setWindowTitle(QStringLiteral("Lichii Frame Test"));
        Spotlight::UseClientFrame(this);

        auto* root = new QVBoxLayout(this);
        root->setContentsMargins(0, 0, 0, 0);
        root->setSpacing(0);

        drag_bar = new Spotlight::WindowDragBar(this);
        drag_bar->setFixedHeight(64);
        auto* row = new QHBoxLayout(drag_bar);
        row->setContentsMargins(22, 0, 14, 0);
        row->setSpacing(10);

        child_button = new QPushButton(QStringLiteral("Action"), drag_bar);
        child_button->setFixedSize(72, 28);
        row->addWidget(child_button);
        row->addStretch(1);
        drag_bar->AddWindowControls(row);

        root->addWidget(drag_bar);
        root->addStretch(1);

        if (Spotlight::ClientFrame()) {
            edges = new Spotlight::FrameEdges(this);
        }
    }

    Spotlight::WindowDragBar* DragBar() const {
        return drag_bar;
    }

    QPushButton* ChildButton() const {
        return child_button;
    }

    Spotlight::FrameEdges* Edges() const {
        return edges;
    }

    QList<QAbstractButton*> WindowButtons() const {
        QList<QAbstractButton*> buttons;
        for (auto* button : drag_bar->findChildren<QAbstractButton*>()) {
            if (button != child_button) {
                buttons.push_back(button);
            }
        }
        return buttons;
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.fillRect(rect(), BackdropColor);
    }

    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        SyncEdges();
    }

    void changeEvent(QEvent* event) override {
        QWidget::changeEvent(event);
        if (event->type() == QEvent::WindowStateChange) {
            SyncEdges();
        }
    }

#ifdef Q_OS_WIN
    bool event(QEvent* event) override {
        Spotlight::WindowsWindowFrame::HandleEvent(*this, event);
        return QWidget::event(event);
    }

    bool nativeEvent(const QByteArray& event_type, void* message, qintptr* result) override {
        if (event_type == QByteArrayLiteral("windows_generic_MSG") && Spotlight::ClientFrame() &&
            window_frame.HandleMessage(*this, message, result)) {
            return true;
        }
        return QWidget::nativeEvent(event_type, message, result);
    }
#endif

private:
    void SyncEdges() {
        if (edges == nullptr) {
            return;
        }
        edges->setGeometry(rect());
        edges->setVisible(!isMaximized() && !isFullScreen());
        edges->raise();
    }

    Spotlight::WindowDragBar* drag_bar = nullptr;
    QPushButton* child_button = nullptr;
    Spotlight::FrameEdges* edges = nullptr;
#ifdef Q_OS_WIN
    Spotlight::WindowsWindowFrame window_frame;
#endif
};

#ifdef Q_OS_WIN
constexpr UINT TestWmNcUahDrawCaption = 0x00AE;
constexpr UINT TestWmNcUahDrawFrame = 0x00AF;

QImage CaptureWindowDC(HWND hwnd) {
    RECT rect{};
    if (!GetWindowRect(hwnd, &rect)) {
        return {};
    }
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) {
        return {};
    }

    HDC window_dc = GetWindowDC(hwnd);
    if (!window_dc) {
        return {};
    }
    HDC mem_dc = CreateCompatibleDC(window_dc);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(window_dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    QImage result;
    if (mem_dc && bitmap && bits) {
        HGDIOBJ old_obj = SelectObject(mem_dc, bitmap);
        if (BitBlt(mem_dc, 0, 0, width, height, window_dc, 0, 0, SRCCOPY)) {
            result = QImage(static_cast<const uchar*>(bits), width, height, QImage::Format_RGB32)
                         .copy();
        }
        SelectObject(mem_dc, old_obj);
    }
    if (bitmap) {
        DeleteObject(bitmap);
    }
    if (mem_dc) {
        DeleteDC(mem_dc);
    }
    ReleaseDC(hwnd, window_dc);
    return result;
}

int CountNonBackdropBrightPixels(const QImage& image, const QRect& region) {
    const QRect clamped = region.intersected(image.rect());
    int count = 0;
    for (int y = clamped.top(); y <= clamped.bottom(); ++y) {
        for (int x = clamped.left(); x <= clamped.right(); ++x) {
            const QRgb px = image.pixel(x, y);
            if (qRed(px) > 64 || qGreen(px) > 64 || qBlue(px) > 64) {
                ++count;
            }
        }
    }
    return count;
}

bool PixelNearBackdrop(QRgb px) {
    return std::abs(qRed(px) - BackdropColor.red()) <= 8 &&
           std::abs(qGreen(px) - BackdropColor.green()) <= 8 &&
           std::abs(qBlue(px) - BackdropColor.blue()) <= 8;
}

LRESULT CALLBACK UnprotectedBaselineWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
    case WM_NCCALCSIZE:
        return wparam ? WVR_REDRAW : 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT client{};
        GetClientRect(hwnd, &client);
        HBRUSH brush =
            CreateSolidBrush(RGB(BackdropColor.red(), BackdropColor.green(), BackdropColor.blue()));
        FillRect(dc, &client, brush);
        DeleteObject(brush);
        EndPaint(hwnd, &ps);
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

void ProbeBaselineWin10Artifact(int width, int height, const QRect& line_band,
                                const QRect& button_band) {
    constexpr wchar_t ClassName[] = L"LichiiUnprotectedFrameProbe";
    WNDCLASSW wc{};
    wc.lpfnWndProc = UnprotectedBaselineWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = ClassName;
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0, ClassName, L"Lichii Baseline Probe", WS_OVERLAPPEDWINDOW, 100,
                                100, width, height, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        UnregisterClassW(ClassName, wc.hInstance);
        return;
    }
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    const UINT dpi = GetDpiForWindow(hwnd);
    const int diameter = MulDiv(16, dpi ? dpi : 96, 96);
    if (HRGN rgn = CreateRoundRectRgn(0, 0, width + 1, height + 1, diameter, diameter)) {
        if (!SetWindowRgn(hwnd, rgn, TRUE)) {
            DeleteObject(rgn);
        }
    }
    UpdateWindow(hwnd);
    RedrawWindow(hwnd, nullptr, nullptr, RDW_FRAME | RDW_UPDATENOW);
    SendMessageW(hwnd, WM_NCPAINT, 1, 0);
    SendMessageW(hwnd, WM_NCACTIVATE, TRUE, 0);
    SendMessageW(hwnd, TestWmNcUahDrawCaption, DC_ACTIVE | DC_TEXT | DC_ICON | DC_GRADIENT, 0);
    SetWindowTextW(hwnd, L"Lichii Baseline Updated");

    const QImage shot = CaptureWindowDC(hwnd);
    if (!shot.isNull()) {
        const QRgb probe = shot.pixel(shot.width() / 2, shot.height() / 2);
        const int line_px = CountNonBackdropBrightPixels(shot, line_band);
        const int button_px = CountNonBackdropBrightPixels(shot, button_band);
        qInfo("Baseline (unprotected WS_OVERLAPPEDWINDOW + WM_NCCALCSIZE + SetWindowRgn): "
              "center=(%d,%d,%d) line_band_bright=%d button_band_bright=%d",
              qRed(probe), qGreen(probe), qBlue(probe), line_px, button_px);
    }
    DestroyWindow(hwnd);
    UnregisterClassW(ClassName, wc.hInstance);
}

LRESULT HitTestAtClient(HWND hwnd, int client_x, int client_y) {
    POINT pt{client_x, client_y};
    ClientToScreen(hwnd, &pt);
    return SendMessageW(hwnd, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y));
}
#endif

} // namespace

class WindowFrameTests final : public QObject {
    Q_OBJECT

private slots:
    void TopBarAndRunningTitleBarClientFrameControls() {
#ifdef Q_OS_MACOS
        QVERIFY(!Spotlight::ClientFrame());
        TestClientFrameWindow window;
        QCOMPARE(window.WindowButtons().size(), 0);
        QVERIFY(window.Edges() == nullptr);
#else
        QVERIFY(Spotlight::ClientFrame());

        TestClientFrameWindow window;
        QCOMPARE(window.WindowButtons().size(), 3);
        QVERIFY(window.Edges() != nullptr);

        QWidget host;
        auto* layout = new QVBoxLayout(&host);
        auto* running = new Spotlight::RunningTitleBar(&host);
        running->SetGameTitle(QStringLiteral("Test Game"));
        layout->addWidget(running);
        auto* loading = new QWidget(&host);
        layout->addWidget(loading);
        running->FloatOver(loading);
        host.resize(640, 360);
        host.show();
        QApplication::processEvents();
        QCOMPARE(running->findChildren<QAbstractButton*>().size(), 3);
#endif
    }

#ifdef Q_OS_WIN
    void SuppressesNativeCaptionPainting() {
        TestClientFrameWindow window;
        window.resize(640, 360);
        window.move(120, 120);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QApplication::processEvents();
        window.repaint();
        QApplication::processEvents();

        const auto hwnd = reinterpret_cast<HWND>(window.internalWinId());
        QVERIFY(hwnd != nullptr);

        const auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        QCOMPARE(style & (WS_CAPTION | WS_THICKFRAME),
                 static_cast<LONG_PTR>(WS_CAPTION | WS_THICKFRAME));

        RECT win_rect{};
        RECT client_rect{};
        QVERIFY(GetWindowRect(hwnd, &win_rect));
        QVERIFY(GetClientRect(hwnd, &client_rect));
        const int win_w = win_rect.right - win_rect.left;
        const int win_h = win_rect.bottom - win_rect.top;
        QCOMPARE(client_rect.right - client_rect.left, win_w);
        QCOMPARE(client_rect.bottom - client_rect.top, win_h);

        RECT rgn_box{};
        if (!Spotlight::SystemRoundsWindows()) {
            QCOMPARE(GetWindowRgnBox(hwnd, &rgn_box), COMPLEXREGION);
            QCOMPARE(window.property(Spotlight::WindowCornerRadiusProperty).toInt(), 8);
        }

        const UINT dpi = GetDpiForWindow(hwnd);
        const UINT effective_dpi = dpi ? dpi : 96;
        const int frame_x = GetSystemMetricsForDpi(SM_CXSIZEFRAME, effective_dpi) +
                            GetSystemMetricsForDpi(SM_CXPADDEDBORDER, effective_dpi);
        const int frame_y = GetSystemMetricsForDpi(SM_CYSIZEFRAME, effective_dpi) +
                            GetSystemMetricsForDpi(SM_CXPADDEDBORDER, effective_dpi);
        const int caption_h = GetSystemMetricsForDpi(SM_CYCAPTION, effective_dpi);
        const qreal dpr = window.devicePixelRatioF();

        // Empty middle of the custom header spanning frame_y through the classic 1 px
        // caption-bottom rule at y = frame_y + caption_h - 1.
        const QRect line_band(qRound(120 * dpr), frame_y,
                              std::max(1, win_w - qRound(320 * dpr)), caption_h + 4);
        // Top-right strip where classic caption buttons draw (y = frame_y..), staying above our
        // custom 28x28 WindowButtons (which start at y = 18 logical px in a 64 px bar).
        const int button_band_bottom = std::min(frame_y + caption_h - 2, qRound(16 * dpr));
        const QRect button_band(std::max(0, win_w - frame_x - qRound(66 * dpr)), frame_y,
                                qRound(66 * dpr),
                                std::max(1, button_band_bottom - frame_y + 1));

        if (!Spotlight::SystemRoundsWindows()) {
            ProbeBaselineWin10Artifact(win_w, win_h, line_band, button_band);
        }

        // Trigger every Win32 message that causes DefWindowProc to paint classic caption chrome.
        RedrawWindow(hwnd, nullptr, nullptr, RDW_FRAME | RDW_UPDATENOW);
        QCOMPARE(SendMessageW(hwnd, WM_NCPAINT, 1, 0), static_cast<LRESULT>(0));
        QVERIFY(SendMessageW(hwnd, WM_NCACTIVATE, FALSE, 0) != 0);
        QVERIFY(SendMessageW(hwnd, WM_NCACTIVATE, TRUE, 0) != 0);
        QCOMPARE(
            SendMessageW(hwnd, TestWmNcUahDrawCaption, DC_ACTIVE | DC_TEXT | DC_ICON | DC_GRADIENT, 0),
            static_cast<LRESULT>(0));
        QCOMPARE(SendMessageW(hwnd, TestWmNcUahDrawFrame, 0, 0), static_cast<LRESULT>(0));

        const QString updated_title = QStringLiteral("Lichii Updated Title");
        window.setWindowTitle(updated_title);
        std::array<wchar_t, 128> title_buf{};
        const int copied =
            GetWindowTextW(hwnd, title_buf.data(), static_cast<int>(title_buf.size()));
        QCOMPARE(QString::fromWCharArray(title_buf.data(), copied), updated_title);
        QCOMPARE(GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CAPTION,
                 static_cast<LONG_PTR>(WS_CAPTION));

        SendMessageW(hwnd, WM_SETICON, ICON_SMALL,
                     reinterpret_cast<LPARAM>(LoadIconW(nullptr, IDI_APPLICATION)));
        QCOMPARE(GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CAPTION,
                 static_cast<LONG_PTR>(WS_CAPTION));

        // Exercise non-client hover/leave messages too.
        const auto buttons = window.WindowButtons();
        QCOMPARE(buttons.size(), 3);
        const QPoint max_center = buttons[1]->mapTo(&window, buttons[1]->rect().center());
        const LRESULT max_ht = HitTestAtClient(hwnd, qRound(max_center.x() * dpr),
                                               qRound(max_center.y() * dpr));
        SendMessageW(hwnd, WM_NCMOUSEMOVE, static_cast<WPARAM>(max_ht), 0);
        SendMessageW(hwnd, WM_NCMOUSELEAVE, 0, 0);

        const QImage shot = CaptureWindowDC(hwnd);
        QVERIFY(!shot.isNull());
        const QRgb center_px = shot.pixel(shot.width() / 2, shot.height() / 2);
        qInfo("Fixed client-frame window (SystemRoundsWindows=%d): center=(%d,%d,%d)",
              Spotlight::SystemRoundsWindows() ? 1 : 0, qRed(center_px), qGreen(center_px),
              qBlue(center_px));
        if (PixelNearBackdrop(center_px)) {
            const int line_bright = CountNonBackdropBrightPixels(shot, line_band);
            const int button_bright = CountNonBackdropBrightPixels(shot, button_band);
            qInfo("Fixed window DC scan: line_band_bright=%d button_band_bright=%d", line_bright,
                  button_bright);
            QCOMPARE(line_bright, 0);
            QCOMPARE(button_bright, 0);
        } else {
            qInfo("Window DC did not expose painted framebuffer pixels on this session; skipping "
                  "pixel assertion");
        }
    }

    void PreservesHitTestResizeMaximizeRestoreAndFullscreen() {
        TestClientFrameWindow window;
        window.resize(640, 360);
        window.move(140, 140);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QApplication::processEvents();

        const auto hwnd = reinterpret_cast<HWND>(window.internalWinId());
        QVERIFY(hwnd != nullptr);

        RECT win_rect{};
        QVERIFY(GetWindowRect(hwnd, &win_rect));
        const int win_w = win_rect.right - win_rect.left;
        const int win_h = win_rect.bottom - win_rect.top;
        const qreal dpr = window.devicePixelRatioF();

        // Empty drag bar area -> HTCAPTION (native drag, Aero Snap, double-click maximize).
        QCOMPARE(HitTestAtClient(hwnd, win_w / 2, qRound(32 * dpr)),
                 static_cast<LRESULT>(HTCAPTION));

        // Interactive child inside drag bar -> HTCLIENT.
        const QPoint action_center =
            window.ChildButton()->mapTo(&window, window.ChildButton()->rect().center());
        QCOMPARE(HitTestAtClient(hwnd, qRound(action_center.x() * dpr),
                                 qRound(action_center.y() * dpr)),
                 static_cast<LRESULT>(HTCLIENT));

        // Window controls: Minimize & Close -> HTCLIENT; Maximize -> HTMAXBUTTON only on Win11.
        const auto buttons = window.WindowButtons();
        QCOMPARE(buttons.size(), 3);
        const auto hit_button = [&](int idx) {
            const QPoint c = buttons[idx]->mapTo(&window, buttons[idx]->rect().center());
            return HitTestAtClient(hwnd, qRound(c.x() * dpr), qRound(c.y() * dpr));
        };
        QCOMPARE(hit_button(0), static_cast<LRESULT>(HTCLIENT));
        QCOMPARE(hit_button(1),
                 static_cast<LRESULT>(Spotlight::SystemRoundsWindows() ? HTMAXBUTTON : HTCLIENT));
        QCOMPARE(hit_button(2), static_cast<LRESULT>(HTCLIENT));

        // All 8 native resize borders and corners when normal.
        QCOMPARE(HitTestAtClient(hwnd, 1, 1), static_cast<LRESULT>(HTTOPLEFT));
        QCOMPARE(HitTestAtClient(hwnd, win_w / 2, 1), static_cast<LRESULT>(HTTOP));
        QCOMPARE(HitTestAtClient(hwnd, win_w - 2, 1), static_cast<LRESULT>(HTTOPRIGHT));
        QCOMPARE(HitTestAtClient(hwnd, 1, win_h / 2), static_cast<LRESULT>(HTLEFT));
        QCOMPARE(HitTestAtClient(hwnd, win_w - 2, win_h / 2), static_cast<LRESULT>(HTRIGHT));
        QCOMPARE(HitTestAtClient(hwnd, 1, win_h - 2), static_cast<LRESULT>(HTBOTTOMLEFT));
        QCOMPARE(HitTestAtClient(hwnd, win_w / 2, win_h - 2), static_cast<LRESULT>(HTBOTTOM));
        QCOMPARE(HitTestAtClient(hwnd, win_w - 2, win_h - 2), static_cast<LRESULT>(HTBOTTOMRIGHT));

        // Maximize -> client fits monitor work area, Win10 rounded region clears, edges disable.
        window.setWindowState(window.windowState() | Qt::WindowMaximized);
        QTRY_VERIFY(IsZoomed(hwnd));
        QApplication::processEvents();
        if (!Spotlight::SystemRoundsWindows()) {
            RECT rgn_box{};
            // Maximized windows may still carry a rectangular SIMPLEREGION from the system,
            // never the rounded COMPLEXREGION applied for normal windows.
            QTRY_VERIFY(GetWindowRgnBox(hwnd, &rgn_box) != COMPLEXREGION);
            QCOMPARE(window.property(Spotlight::WindowCornerRadiusProperty).toInt(), 0);
        }
        const int body_y = qRound(100 * dpr);
        QCOMPARE(HitTestAtClient(hwnd, 1, body_y), static_cast<LRESULT>(HTCLIENT));
        QVERIFY(!window.Edges()->isVisible());

        // Restore -> normal size returns, Win10 rounded region reapplies, resize edges work again.
        window.setWindowState(window.windowState() & ~Qt::WindowMaximized);
        QTRY_VERIFY(!IsZoomed(hwnd));
        QApplication::processEvents();
        if (!Spotlight::SystemRoundsWindows()) {
            RECT rgn_box{};
            QTRY_COMPARE(GetWindowRgnBox(hwnd, &rgn_box), COMPLEXREGION);
            QCOMPARE(window.property(Spotlight::WindowCornerRadiusProperty).toInt(), 8);
        }
        QVERIFY(window.Edges()->isVisible());
        QCOMPARE(HitTestAtClient(hwnd, 1, body_y), static_cast<LRESULT>(HTLEFT));

        // Borderless fullscreen transition clears WS_CAPTION and Win10 region; exiting restores
        // them.
        window.setProperty(Spotlight::BorderlessFullscreenProperty, true);
        window.hide();
        window.setWindowFlags(window.windowFlags() | Qt::FramelessWindowHint);
        window.showNormal();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QApplication::processEvents();
        const auto fs_hwnd = reinterpret_cast<HWND>(window.internalWinId());
        QCOMPARE(GetWindowLongPtrW(fs_hwnd, GWL_STYLE) & WS_CAPTION, static_cast<LONG_PTR>(0));
        if (!Spotlight::SystemRoundsWindows()) {
            RECT rgn_box{};
            QTRY_VERIFY(GetWindowRgnBox(fs_hwnd, &rgn_box) != COMPLEXREGION);
            QCOMPARE(window.property(Spotlight::WindowCornerRadiusProperty).toInt(), 0);
        }

        window.setProperty(Spotlight::BorderlessFullscreenProperty, false);
        window.hide();
        window.setWindowFlag(Qt::FramelessWindowHint, false);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QApplication::processEvents();
        const auto restored_hwnd = reinterpret_cast<HWND>(window.internalWinId());
        QCOMPARE(GetWindowLongPtrW(restored_hwnd, GWL_STYLE) & (WS_CAPTION | WS_THICKFRAME),
                 static_cast<LONG_PTR>(WS_CAPTION | WS_THICKFRAME));
        if (!Spotlight::SystemRoundsWindows()) {
            RECT rgn_box{};
            QTRY_COMPARE(GetWindowRgnBox(restored_hwnd, &rgn_box), COMPLEXREGION);
            QCOMPARE(window.property(Spotlight::WindowCornerRadiusProperty).toInt(), 8);
        }
    }
#endif
};

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
#ifdef Q_OS_WIN
    qputenv("QT_FORCE_STDERR_LOGGING", "1");
#endif
    UISettings::values.system_title_bar.SetValue(false);
    QApplication app(argc, argv);
    WindowFrameTests tests;
#ifdef Q_OS_WIN
    // QtTest routes default stdout logging to OutputDebugString when no console is attached
    // (such as CTest on Windows CI). Mirror a plain-text log file to stdout when no -o flag
    // is passed so test output is always visible in CTest.
    bool has_output_arg = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-o") == 0) {
            has_output_arg = true;
            break;
        }
    }
    if (!has_output_arg) {
        QTemporaryDir log_dir;
        if (log_dir.isValid()) {
            const QString log_path = log_dir.filePath(QStringLiteral("qtest.txt"));
            QStringList args = QCoreApplication::arguments();
            args << QStringLiteral("-o") << (log_path + QStringLiteral(",txt"));
            const int rc = QTest::qExec(&tests, args);
            QFile reader(log_path);
            if (reader.open(QIODevice::ReadOnly)) {
                const QByteArray bytes = reader.readAll();
                std::fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), stdout);
                std::fflush(stdout);
            }
            return rc;
        }
    }
#endif
    return QTest::qExec(&tests, argc, argv);
}

#include "window_frame.moc"
