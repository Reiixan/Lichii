// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <limits>

#include <QAbstractItemView>
#include <QApplication>
#include <QComboBox>
#include <QFile>
#include <QHeaderView>
#include <QHoverEvent>
#include <QImage>
#include <QLineEdit>
#include <QPainter>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QScrollBar>
#include <QStandardItemModel>
#include <QTextStream>
#include <QtTest/QtTest>

#include "lichii/multiplayer/lobby_room_view.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/fullscreen_hint.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/style.h"
#include "lichii/spotlight/theme.h"

namespace {

double Luminance(QRgb pixel) {
    return 0.299 * qRed(pixel) + 0.587 * qGreen(pixel) + 0.114 * qBlue(pixel);
}

QString LoadStyleSheet() {
    QFile file(QStringLiteral(":lichii/style.qss"));
    if (!file.open(QFile::ReadOnly | QFile::Text)) {
        return {};
    }
    return QTextStream(&file).readAll();
}

void ApplyTheme(bool light, int background_tone) {
    Spotlight::SetLight(light);
    Spotlight::SetBackgroundTone(background_tone);
    Spotlight::ApplyAppStyle(true);
    qApp->setStyleSheet(Spotlight::ResolveStyleSheet(LoadStyleSheet()));
}

QImage RenderWidget(QWidget* widget, const QColor& backdrop) {
    const qreal dpr = widget->devicePixelRatioF();
    QImage image(qRound(widget->width() * dpr), qRound(widget->height() * dpr),
                 QImage::Format_ARGB32);
    image.setDevicePixelRatio(dpr);
    image.fill(backdrop);
    widget->render(&image, {}, {}, QWidget::DrawWindowBackground | QWidget::DrawChildren);
    return image;
}

// Measures the worst luminance spike along all four rounded corner arcs relative to the straight
// top border. Positive values indicate a double-blended bright dot (dark) or dark dot (light) at
// Qt's segmented border joins.
double MaxCornerArcSpike(const QImage& image, qreal radius_logical, bool light) {
    const qreal dpr = image.devicePixelRatioF();
    const int width = image.width();
    const int height = image.height();
    const int edge_band = std::max(2, qCeil(2.5 * dpr));

    double straight_ref = light ? std::numeric_limits<double>::max() : 0.0;
    for (int x = width / 3; x < (2 * width) / 3; ++x) {
        double col_ext = light ? std::numeric_limits<double>::max() : 0.0;
        for (int y = 0; y < std::min(height, edge_band); ++y) {
            const double lum = Luminance(image.pixel(x, y));
            col_ext = light ? std::min(col_ext, lum) : std::max(col_ext, lum);
        }
        straight_ref = light ? std::min(straight_ref, col_ext) : std::max(straight_ref, col_ext);
    }

    const double r = radius_logical * dpr;
    const int box = qCeil(r + 2.5 * dpr);
    struct Corner {
        double cx;
        double cy;
        int x0;
        int y0;
    };
    const Corner corners[] = {
        {r, r, 0, 0},
        {width - 1.0 - r, r, std::max(0, width - box), 0},
        {r, height - 1.0 - r, 0, std::max(0, height - box)},
        {width - 1.0 - r, height - 1.0 - r, std::max(0, width - box), std::max(0, height - box)},
    };

    double worst_spike = 0.0;
    for (const auto& corner : corners) {
        const int x1 = std::min(width, corner.x0 + box);
        const int y1 = std::min(height, corner.y0 + box);
        for (int y = corner.y0; y < y1; ++y) {
            for (int x = corner.x0; x < x1; ++x) {
                const double dist = std::hypot(x - corner.cx, y - corner.cy);
                if (dist < r - 2.0 * dpr || dist > r + 1.5 * dpr) {
                    continue;
                }
                const double lum = Luminance(image.pixel(x, y));
                const double spike = light ? (straight_ref - lum) : (lum - straight_ref);
                worst_spike = std::max(worst_spike, spike);
            }
        }
    }
    return worst_spike;
}

} // namespace

class SpotlightSurfacesTest final : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        Spotlight::LoadFonts();
        Spotlight::InstallMenuStyle(*qApp);
    }

    void BigPictureFullscreenHints() {
        using Spotlight::FullscreenHint;
        const auto restore = qScopeGuard(
            [active = Spotlight::IsBigPictureActive()] { Spotlight::SetBigPictureActive(active); });
        QWidget game;
        game.resize(1280, 720);
        game.show();
        Spotlight::SetBigPictureActive(false);
        FullscreenHint shaders(FullscreenHint::Kind::Shaders, &game);
        FullscreenHint controls(FullscreenHint::Kind::Controls, &game);
        shaders.ShowShaders(&game, 190);
        QCOMPARE(shaders.windowType(), Qt::Tool);
        shaders.hide();

        Spotlight::SetBigPictureActive(true);
        shaders.ShowShaders(&game, 190);
        QVERIFY(shaders.isVisible());
        QCOMPARE(shaders.windowType(), Qt::ToolTip);
        QVERIFY(!QApplication::activePopupWidget());
        QVERIFY(shaders.windowFlags().testFlag(Qt::WindowTransparentForInput));
        QVERIFY(shaders.windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus));
        const auto corner = game.mapToGlobal(game.rect().topRight());
        QVERIFY(shaders.geometry().right() < corner.x());
        QVERIFY(shaders.geometry().right() > corner.x() - 40);
        QVERIFY(shaders.geometry().top() > corner.y());
        QVERIFY(shaders.geometry().top() < corner.y() + 40);
        shaders.SetShaderCount(1);
        QVERIFY(shaders.isVisible());
        shaders.SetShaderCount(0);
        QVERIFY(!shaders.isVisible());

        controls.ShowControls(&game, {}, QStringLiteral("Guide"), {});
        QCOMPARE(controls.windowType(), Qt::ToolTip);
        QVERIFY(!QApplication::activePopupWidget());
        QTest::mouseClick(&controls, Qt::LeftButton, Qt::NoModifier,
                          controls.DismissRect().center());
        QVERIFY(!controls.isVisible());

        Spotlight::SetBigPictureActive(false);
        shaders.ShowShaders(&game, 103);
        QCOMPARE(shaders.windowType(), Qt::Tool);
        QVERIFY(shaders.isVisible());
    }

    void ResolvedRoundedBorderTokensAreOpaque() {
        QCOMPARE(Spotlight::Color::BlendOver(QColor(255, 255, 255, 255), QColor(10, 20, 30)),
                 QColor(255, 255, 255, 255));
        QCOMPARE(Spotlight::Color::BlendOver(QColor(255, 255, 255, 0), QColor(10, 20, 30)),
                 QColor(10, 20, 30, 255));
        QCOMPARE(Spotlight::Color::BlendOver(QColor(255, 255, 255, 128), QColor(0, 0, 0)),
                 QColor(128, 128, 128, 255));

        const QString tokens = QStringLiteral(
            "@menuStroke@ @stroke@ @strokeSubtle@ @strokeHover@ @strokeFocus@ "
            "@accentFocusStroke@ @accentCustomStroke@");
        const QRegularExpression rgba_re(QStringLiteral("rgba\\((\\d+),(\\d+),(\\d+),(\\d+)\\)"));

        for (const auto& [light, tone] :
             {std::pair{false, 0}, std::pair{false, -25}, std::pair{true, 0}}) {
            Spotlight::SetLight(light);
            Spotlight::SetBackgroundTone(tone);
            const QString resolved = Spotlight::ResolveStyleSheet(tokens);
            auto it = rgba_re.globalMatch(resolved);
            int count = 0;
            while (it.hasNext()) {
                const auto match = it.next();
                QCOMPARE(match.captured(4).toInt(), 255);
                ++count;
            }
            QCOMPARE(count, 7);
        }

        // Verify every rounded border rule in style.qss resolves to opaque or transparent.
        Spotlight::SetLight(false);
        Spotlight::SetBackgroundTone(0);
        const QString sheet = Spotlight::ResolveStyleSheet(LoadStyleSheet());
        QVERIFY(!sheet.isEmpty());
        const QRegularExpression block_re(QStringLiteral("\\{([^\\}]*)\\}"));
        const QRegularExpression border_rgba_re(
            QStringLiteral("border(?:-color)?\\s*:[^;]*rgba\\((\\d+),(\\d+),(\\d+),(\\d+)\\)"));
        auto block_it = block_re.globalMatch(sheet);
        while (block_it.hasNext()) {
            const QString body = block_it.next().captured(1);
            if (!body.contains(QStringLiteral("border-radius"))) {
                continue;
            }
            if (body.contains(QStringLiteral("border-radius: 0"))) {
                continue;
            }
            auto border_it = border_rgba_re.globalMatch(body);
            while (border_it.hasNext()) {
                const auto m = border_it.next();
                const int alpha = m.captured(4).toInt();
                QVERIFY2(alpha == 255 || alpha == 0,
                         qPrintable(QStringLiteral("Translucent rounded QSS border found: %1")
                                        .arg(m.captured(0))));
            }
        }
    }

    void MenuCornersHaveNoSeamSpikes() {
        for (const auto& [light, tone] :
             {std::pair{false, 0}, std::pair{false, -25}, std::pair{true, 0}}) {
            ApplyTheme(light, tone);
            Spotlight::Menu menu;
            QVERIFY(menu.testAttribute(Qt::WA_TranslucentBackground));
            QVERIFY(menu.windowFlags().testFlag(Qt::FramelessWindowHint));
            QVERIFY(menu.windowFlags().testFlag(Qt::NoDropShadowWindowHint));

            menu.addAction(QStringLiteral("Play\tEnter"));
            menu.addAction(QStringLiteral("Settings\tCtrl+E"));
            menu.addSeparator();
            menu.addAction(QStringLiteral("Open Folder"));
            menu.resize(menu.sizeHint());
            menu.show();
            QApplication::processEvents();

            const QImage alpha_shot = RenderWidget(&menu, Qt::transparent);
            QCOMPARE(qAlpha(alpha_shot.pixel(0, 0)), 0);
            QCOMPARE(qAlpha(alpha_shot.pixel(alpha_shot.width() - 1, 0)), 0);

            const QColor backdrop = light ? QColor(0xe8, 0xe4, 0xee) : QColor(0x06, 0x06, 0x06);
            QImage composited(alpha_shot.size(), QImage::Format_ARGB32);
            composited.setDevicePixelRatio(alpha_shot.devicePixelRatioF());
            composited.fill(backdrop);
            {
                QPainter painter(&composited);
                painter.drawImage(0, 0, alpha_shot);
            }
            const double spike = MaxCornerArcSpike(composited, Spotlight::Radius::Panel, light);
            QVERIFY2(spike <= 1.0,
                     qPrintable(QStringLiteral("Menu corner spike %1 (light=%2 tone=%3)")
                                    .arg(spike)
                                    .arg(light)
                                    .arg(tone)));
            menu.hide();
        }
    }

    void LineEditCornersHaveNoSeamSpikes() {
        for (const auto& [light, tone] :
             {std::pair{false, 0}, std::pair{false, -25}, std::pair{true, 0}}) {
            ApplyTheme(light, tone);
            QWidget host;
            host.resize(400, 100);
            QLineEdit edit(QStringLiteral("PlayerOne"), &host);
            edit.setGeometry(20, 20, 360, 42);
            host.show();
            host.setFocus();
            QApplication::processEvents();

            const QImage shot = RenderWidget(&edit, Spotlight::Color::DialogSolid());
            const double spike = MaxCornerArcSpike(shot, Spotlight::Radius::Field, light);
            QVERIFY2(spike <= 1.0,
                     qPrintable(QStringLiteral("LineEdit corner spike %1 (light=%2 tone=%3)")
                                    .arg(spike)
                                    .arg(light)
                                    .arg(tone)));
            host.hide();
        }
    }

    void ScrolledComboPopupCornersStayClean() {
        ApplyTheme(false, 0);
        QWidget host;
        host.resize(360, 120);
        QComboBox combo(&host);
        combo.setGeometry(20, 20, 300, 40);
        for (int i = 1; i <= 20; ++i) {
            combo.addItem(QStringLiteral("Synthetic Option %1").arg(i));
        }
        host.show();
        QApplication::processEvents();

        combo.showPopup();
        QApplication::processEvents();
        QWidget* popup = combo.view()->window();
        QVERIFY(popup != nullptr);
        QVERIFY(popup->testAttribute(Qt::WA_TranslucentBackground));

        QScrollBar* vbar = combo.view()->verticalScrollBar();
        QVERIFY(vbar != nullptr);
        QVERIFY(vbar->maximum() > 0);
        vbar->setValue(vbar->maximum() / 2);
        QApplication::processEvents();

        const QImage alpha_shot = RenderWidget(popup, Qt::transparent);
        QCOMPARE(qAlpha(alpha_shot.pixel(0, 0)), 0);
        QCOMPARE(qAlpha(alpha_shot.pixel(alpha_shot.width() - 1, 0)), 0);
        QCOMPARE(qAlpha(alpha_shot.pixel(alpha_shot.width() - 1, alpha_shot.height() - 1)), 0);

        QImage composited(alpha_shot.size(), QImage::Format_ARGB32);
        composited.setDevicePixelRatio(alpha_shot.devicePixelRatioF());
        composited.fill(QColor(0x06, 0x06, 0x06));
        {
            QPainter painter(&composited);
            painter.drawImage(0, 0, alpha_shot);
        }
        const double spike = MaxCornerArcSpike(composited, Spotlight::Radius::Tile, false);
        QVERIFY2(spike <= 1.0,
                 qPrintable(QStringLiteral("Combo popup corner spike %1").arg(spike)));

        combo.hidePopup();
        host.hide();
    }

    void LobbyRoomViewCornersScrollbarAndUnifiedSelection() {
        for (const auto& [light, tone] :
             {std::pair{false, 0}, std::pair{false, -25}, std::pair{true, 0}}) {
            ApplyTheme(light, tone);

            QWidget host;
            host.resize(700, 320);
            LobbyRoomView view(&host);
            view.setGeometry(10, 10, 676, 282);

            QStandardItemModel model(&view);
            model.setHorizontalHeaderLabels({
                QStringLiteral("Preferred Game"),
                QStringLiteral("Room Name"),
                QStringLiteral("Players"),
                QStringLiteral("Host"),
            });
            for (int i = 0; i < 20; ++i) {
                auto* game = new QStandardItem(QStringLiteral("Synthetic Game %1").arg(i + 1));
                auto* room = new QStandardItem(QStringLiteral("Synthetic Room %1").arg(i + 1));
                auto* players = new QStandardItem(QStringLiteral("%1 / 16").arg(i + 1));
                auto* host_name = new QStandardItem(QStringLiteral("Host%1").arg(i + 1));
                model.appendRow({game, room, players, host_name});
                game->appendRow(new QStandardItem(QStringLiteral("Synthetic room description")));
            }

            view.setModel(&model);
            view.header()->setStretchLastSection(false);
            view.header()->setSectionResizeMode(QHeaderView::Interactive);
            view.header()->setSectionResizeMode(1, QHeaderView::Stretch);
            view.header()->resizeSection(0, 220);
            view.header()->resizeSection(2, 74);
            view.header()->resizeSection(3, 110);
            view.setSelectionMode(QAbstractItemView::SingleSelection);
            view.setSelectionBehavior(QAbstractItemView::SelectRows);
            view.setSortingEnabled(true);
            for (int i = 0; i < model.rowCount(); ++i) {
                view.setFirstColumnSpanned(0, model.index(i, 0), true);
            }

            host.show();
            QApplication::processEvents();
            view.setCurrentIndex(model.index(0, 0));
            view.selectionModel()->select(
                model.index(0, 0), QItemSelectionModel::Select | QItemSelectionModel::Rows);
            QApplication::processEvents();

            // 1. Scrollbar stays below the header and clear of bottom rounded corners.
            QScrollBar* vbar = view.verticalScrollBar();
            QVERIFY(vbar != nullptr);
            QVERIFY(vbar->isVisible());
            QVERIFY(vbar->maximum() > 0);
            const QPoint vbar_top = vbar->mapTo(&view, QPoint(0, 0));
            const QPoint vbar_bottom = vbar->mapTo(&view, QPoint(0, vbar->height() - 1));
            QVERIFY2(vbar_top.y() >= view.header()->geometry().bottom() + 4,
                     qPrintable(QStringLiteral("vbar top %1 overlaps header bottom %2")
                                    .arg(vbar_top.y())
                                    .arg(view.header()->geometry().bottom())));
            QVERIFY2(vbar_bottom.y() <= view.height() - Spotlight::Radius::Inset,
                     qPrintable(QStringLiteral("vbar bottom %1 enters bottom corner (height=%2)")
                                    .arg(vbar_bottom.y())
                                    .arg(view.height())));

            // 2. Outer 18px rounded corners have no seam spikes.
            const QImage shot = RenderWidget(&view, Spotlight::Color::DialogSolid());
            const double spike = MaxCornerArcSpike(shot, Spotlight::Radius::Inset, light);
            QVERIFY2(spike <= 1.0,
                     qPrintable(QStringLiteral("LobbyRoomView corner spike %1 (light=%2 tone=%3)")
                                    .arg(spike)
                                    .arg(light)
                                    .arg(tone)));

            // 3. Selected row forms one continuous pill across the branch-to-column-0 boundary
            // (no V-notch cutout at the top of the selected row).
            const QRect row0_vp = view.visualRect(model.index(0, 0));
            const QPoint row0_top = view.viewport()->mapTo(&view, row0_vp.topLeft());
            const qreal dpr = shot.devicePixelRatioF();
            const int sample_y = qRound((row0_top.y() + 4) * dpr);
            const int branch_x = qRound((row0_top.x() - 1) * dpr);
            const int col0_x = qRound((row0_top.x() + 1) * dpr);
            const double lum_left = Luminance(shot.pixel(branch_x, sample_y));
            const double lum_right = Luminance(shot.pixel(col0_x, sample_y));
            QVERIFY2(std::abs(lum_left - lum_right) <= 2.0,
                     qPrintable(QStringLiteral("Selected row split seam at branch boundary: %1 vs %2")
                                    .arg(lum_left)
                                    .arg(lum_right)));

            // 4. Hovering an unselected row paints a continuous rounded pill and clears on leave.
            const QRect row1_vp = view.visualRect(model.index(1, 0));
            const QPoint row1_hover_vp = row1_vp.center();
            const QPoint row1_top = view.viewport()->mapTo(&view, row1_vp.topLeft());
            const int hover_y = qRound((row1_top.y() + 4) * dpr);
            const int hover_x = qRound((row1_top.x() + 1) * dpr);
            const double idle_lum = Luminance(shot.pixel(hover_x, hover_y));

            QHoverEvent hover_move(QEvent::HoverMove, QPointF(row1_hover_vp),
                                   QPointF(view.viewport()->mapToGlobal(row1_hover_vp)),
                                   QPointF(0, 0));
            QApplication::sendEvent(view.viewport(), &hover_move);
            QApplication::processEvents();
            const QImage hovered_shot = RenderWidget(&view, Spotlight::Color::DialogSolid());
            const double hover_branch_lum = Luminance(hovered_shot.pixel(branch_x, hover_y));
            const double hover_col0_lum = Luminance(hovered_shot.pixel(hover_x, hover_y));
            QVERIFY2(std::abs(hover_col0_lum - idle_lum) >= 5.0,
                     qPrintable(QStringLiteral("Row hover pill did not paint: idle=%1 hover=%2")
                                    .arg(idle_lum)
                                    .arg(hover_col0_lum)));
            QVERIFY2(std::abs(hover_branch_lum - hover_col0_lum) <= 2.0,
                     qPrintable(QStringLiteral("Hovered row split seam: %1 vs %2")
                                    .arg(hover_branch_lum)
                                    .arg(hover_col0_lum)));

            QHoverEvent hover_leave(QEvent::HoverLeave, QPointF(-1, -1), QPointF(-1, -1),
                                    QPointF(row1_hover_vp));
            QApplication::sendEvent(view.viewport(), &hover_leave);
            QApplication::processEvents();
            const QImage left_shot = RenderWidget(&view, Spotlight::Color::DialogSolid());
            QVERIFY2(std::abs(Luminance(left_shot.pixel(hover_x, hover_y)) - idle_lum) <= 1.0,
                     "Row hover pill did not clear on leave");

            // 5. Interactive expand/collapse, sort, and scroll remain functional.
            view.expand(model.index(0, 0));
            QApplication::processEvents();
            QVERIFY(view.isExpanded(model.index(0, 0)));
            view.collapse(model.index(0, 0));
            QApplication::processEvents();
            QVERIFY(!view.isExpanded(model.index(0, 0)));

            view.sortByColumn(1, Qt::DescendingOrder);
            QApplication::processEvents();
            vbar->setValue(vbar->maximum());
            QApplication::processEvents();
            QCOMPARE(vbar->value(), vbar->maximum());

            host.hide();
        }
    }
};

QTEST_MAIN(SpotlightSurfacesTest)
#include "spotlight_surfaces.moc"
