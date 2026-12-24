// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>

#include "lichii/spotlight/big_picture_boot.h"
#include "lichii/spotlight/theme.h"

#include <QFontInfo>
#include <QPainter>
#include <QSignalSpy>
#include <QTest>

namespace {

using Spotlight::BigPictureBootOverlay;
using namespace Spotlight::BootMotion;
using Layer = TilePose::Layer;

constexpr QRgb Night = qRgb(11, 12, 16);
constexpr QRgb HomeColor = qRgb(20, 90, 60);
const QSize Sizes[]{{1920, 1080}, {1194, 834}, {834, 1194}, {390, 844}};

std::vector<QPixmap> Library(int count) {
    std::vector<QPixmap> games;
    for (int i = 0; i < count; ++i) {
        QPixmap artwork(256, 256);
        artwork.fill(QColor::fromHsv(i * 47 % 360, 200, 230));
        games.push_back(artwork);
    }
    return games;
}

Stage HomeStage(QSizeF size, int games) {
    Stage stage;
    stage.size = size;
    stage.tiles = std::min(games, MaxTiles);
    stage.dock_mark = QRectF(40, 40, 30, 34);
    stage.dock_word = {130, 57};
    stage.dock_word_size = 24;
    const double side = std::min(size.width() * 0.24, 204.0);
    for (int i = 0; i < stage.tiles; ++i) {
        stage.shelf.emplace_back(40 + i * side * 1.15, size.height() * 0.7, side, side);
    }
    return stage;
}

double Distance(QPointF a, QPointF b) {
    return std::hypot(a.x() - b.x(), a.y() - b.y());
}

QImage Frame(BigPictureBootOverlay& overlay, double seconds) {
    overlay.Seek(seconds);
    QImage image(overlay.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    overlay.render(&image, {}, {}, QWidget::DrawChildren);
    return image;
}

QRect InkBounds(const QImage& image, QRgb background) {
    QRect result;
    for (int y = 0; y < image.height(); ++y) {
        const auto* line = reinterpret_cast<const QRgb*>(image.constScanLine(y));
        for (int x = 0; x < image.width(); ++x) {
            if (line[x] != background) {
                result |= QRect(x, y, 1, 1);
            }
        }
    }
    return result;
}

BigPictureBootOverlay::Landing PlainHome(QSize size, int games) {
    BigPictureBootOverlay::Landing landing;
    landing.empty = QPixmap(size);
    landing.empty.fill(QColor(HomeColor));
    landing.home = landing.empty;
    landing.shelf_area = QRectF({}, size);
    landing.shelf = HomeStage(size, games).shelf;
    return landing;
}

class BigPictureBootTest final : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        Spotlight::LoadFonts();
        QCOMPARE(QFontInfo(Spotlight::DisplayFont(100)).family(), QStringLiteral("Cal Sans"));
        QVERIFY(mark.load(QStringLiteral(LICHII_MARK_PATH)));
        QCOMPARE(mark.size(), QSize(1254, 1254));
    }

    void timing() {
        for (int count = 0; count <= MaxTiles; ++count) {
            const Plan plan(HomeStage({1920, 1080}, count));
            QVERIFY(plan.Rested() < plan.Release());
            QVERIFY(plan.Release() < plan.Land() && plan.Land() < plan.End());
            QVERIFY2(count == 0 ? plan.End() < 2.5 : std::abs(plan.End() - 8) < 0.5,
                     qPrintable(QStringLiteral("%1 games: %2 s").arg(count).arg(plan.End())));
            QCOMPARE(plan.Home(plan.Release()), 0.0);
            QCOMPARE(plan.Home(plan.Land()), 1.0);
        }
    }

    void landsOnHome() {
        for (const QSize size : Sizes) {
            for (const bool along_row : {false, true}) {
                Stage stage = HomeStage(size, 12);
                stage.dock_along_row = along_row;
                const Plan plan(stage);
                const auto fruit = plan.Mark(plan.Land());
                QVERIFY(Distance(fruit.center, stage.dock_mark.center()) < 1e-6);
                QVERIFY(std::abs(fruit.height - stage.dock_mark.height()) < 1e-6);
                QVERIFY(std::abs(fruit.angle) < 1e-9 && std::abs(fruit.stretch) < 1e-9);
                const auto word = plan.Word(plan.Land());
                QVERIFY(Distance(word.center, stage.dock_word) < 1e-6);
                QVERIFY(std::abs(word.size - stage.dock_word_size) < 1e-6);
                for (int i = 0; i < stage.tiles; ++i) {
                    const auto tile = plan.Tile(i, plan.Land());
                    QCOMPARE(tile.layer, Layer::Front);
                    QVERIFY(std::abs(tile.side - stage.shelf[i].width()) < 1e-6);
                    QVERIFY(std::abs(tile.angle) < 1e-9);
                    if (stage.shelf[i].intersects(QRectF({}, stage.size))) {
                        QVERIFY(Distance(tile.center, stage.shelf[i].center()) < 1e-6);
                    } else {
                        const QRectF drawn(tile.center - QPointF(tile.side, tile.side) / 2,
                                           QSizeF(tile.side, tile.side));
                        QVERIFY(!drawn.intersects(QRectF({}, stage.size)));
                    }
                }
            }
        }
    }

    void movesWithoutJumps() {
        constexpr double Step = 1 / 240.0;
        for (const QSize size : Sizes) {
            for (const int count : {0, 1, 12, MaxTiles}) {
                const Plan plan(HomeStage(size, count));
                const double reach = std::max(size.width(), size.height()) * 0.06;
                for (double t = Step; t <= plan.End(); t += Step) {
                    const auto before = plan.Mark(t - Step);
                    const auto after = plan.Mark(t);
                    QVERIFY(Distance(before.center, after.center) < reach);
                    QVERIFY(after.height > 0);
                    QVERIFY(Distance(plan.Word(t - Step).center, plan.Word(t).center) < reach);
                    for (int i = 0; i < count; ++i) {
                        const auto from = plan.Tile(i, t - Step);
                        const auto to = plan.Tile(i, t);
                        QVERIFY(to.layer == Layer::Hidden || to.side > 0);
                        if (from.layer != Layer::Hidden) {
                            QVERIFY(Distance(from.center, to.center) < reach);
                            QVERIFY(std::abs(std::log(to.side / from.side)) < 0.2);
                        }
                    }
                }
            }
        }
    }

    void neverHoldsStill() {
        constexpr double Step = 0.05;
        for (const QSize size : Sizes) {
            for (const int count : {1, 2, 3, 4, 12, MaxTiles}) {
                const Plan plan(HomeStage(size, count));
                const double slow = std::min(size.width(), size.height()) * 0.014 * Step;
                double still = 0;
                for (double t = 0; t < plan.Land(); t += Step) {
                    double moved = Distance(plan.Mark(t).center, plan.Mark(t + Step).center);
                    for (int i = 0; i < count; ++i) {
                        if (plan.Tile(i, t).layer != Layer::Hidden) {
                            moved = std::max(moved, Distance(plan.Tile(i, t).center,
                                                             plan.Tile(i, t + Step).center));
                        }
                    }
                    still = moved < slow ? still + Step : 0;
                    QVERIFY2(still < 0.6, qPrintable(QStringLiteral("%1 games at %2 s, %3 px wide")
                                                         .arg(count)
                                                         .arg(t)
                                                         .arg(size.width())));
                }
            }
        }
    }

    void fewGamesCircleTheLychee() {
        for (const int count : {1, 2, 3, 4}) {
            const Plan plan(HomeStage({1920, 1080}, count));
            for (int i = 0; i < count; ++i) {
                bool behind = false;
                for (double t = 0; t < plan.Release(); t += 0.02) {
                    const auto tile = plan.Tile(i, t);
                    behind |= tile.layer == Layer::Behind;
                    if (tile.layer == Layer::Behind) {
                        QVERIFY(tile.depth < 0);
                    }
                }
                QCOMPARE(behind, count < 4);
            }
        }
    }

    void gamesGatherInTheLychee() {
        for (const QSize size : Sizes) {
            for (const int count : {1, 3, 12, MaxTiles}) {
                const Plan plan(HomeStage(size, count));
                const double t = plan.Release() - 0.05;
                const auto fruit = plan.Mark(t);
                for (int i = 0; i < count; ++i) {
                    const auto entrance = plan.Tile(i, 0.12);
                    if (entrance.layer != Layer::Hidden) {
                        QVERIFY(!QRectF({}, size).contains(entrance.center));
                    }
                    const auto tile = plan.Tile(i, t);
                    QCOMPARE(tile.layer, Layer::Inside);
                    QVERIFY(Distance(tile.center, fruit.center) + tile.side / 2 < fruit.height / 2);
                }
                if (count >= 12) {
                    QRectF spread;
                    for (int i = 0; i < count; ++i) {
                        const QPointF at = plan.Tile(i, t).center;
                        spread |= QRectF(at, QSizeF(1, 1));
                    }
                    QVERIFY(spread.width() > fruit.height * 0.3);
                }
            }
        }
    }

    void drawsTheBrandWithoutGames() {
        BigPictureBootOverlay overlay;
        overlay.resize(1920, 1080);
        overlay.SetMarkImage(mark);
        overlay.SetGames({});
        QVERIFY(InkBounds(Frame(overlay, 0), Night).isEmpty());
        const QRect ink = InkBounds(Frame(overlay, 1.1), Night);
        QVERIFY(QRect(480, 100, 960, 900).contains(ink));
        QVERIFY(std::abs(ink.center().x() - 960) < 30);
    }

    void cropsArtworkToASquare() {
        QPixmap wide(400, 100);
        wide.fill(Qt::red);
        QPainter painter(&wide);
        painter.fillRect(150, 0, 100, 100, Qt::green);
        painter.end();
        BigPictureBootOverlay overlay;
        overlay.resize(1920, 1080);
        overlay.SetGames({wide});
        const Plan plan(HomeStage(overlay.size(), 1));
        const auto tile = plan.Tile(0, 1.1);
        QCOMPARE(tile.layer, Layer::Front);
        const auto image = Frame(overlay, 1.1);
        QCOMPARE(image.pixel(tile.center.toPoint()), qRgb(0, 255, 0));
        for (const double side : {-0.44, 0.44}) {
            const QPointF edge =
                tile.center +
                tile.side * side * QPointF(std::cos(tile.angle), std::sin(tile.angle));
            QCOMPARE(image.pixel(edge.toPoint()), qRgb(0, 255, 0));
        }
    }

    void revealsHome() {
        for (const QSize size : Sizes) {
            BigPictureBootOverlay overlay;
            overlay.SetMarkImage(mark);
            overlay.resize(size);
            overlay.SetGames(Library(12));
            overlay.SetDockTarget({40, 40, 36, 36}, {84, 44, 80, 28}, 24);
            int asked = 0;
            overlay.SetLandingSource([&] {
                ++asked;
                return PlainHome(overlay.size(), 12);
            });
            overlay.show();
            const double end = overlay.TotalDuration();
            QCOMPARE(Frame(overlay, end - 2.6).pixel(size.width() - 1, 0), Night);
            QCOMPARE(asked, 0);
            const QImage landed = Frame(overlay, end - 0.02);
            QCOMPARE(asked, 1);
            QCOMPARE(landed.pixel(size.width() - 1, 0), HomeColor);
            QVERIFY(qAlpha(landed.pixel(0, 0)) == 255);

            overlay.resize(size.transposed());
            const QImage turned = Frame(overlay, overlay.TotalDuration() - 0.02);
            QCOMPARE(asked, 2);
            QCOMPARE(turned.pixel(turned.width() - 1, 0), HomeColor);
        }
    }

    void fadesOverALiveHome() {
        QWidget home;
        home.resize(1194, 834);
        home.setAutoFillBackground(true);
        home.setPalette(QPalette(QColor(HomeColor)));
        BigPictureBootOverlay overlay(&home);
        overlay.setGeometry(home.rect());
        overlay.SetChromelessLanding(true);
        overlay.SetGames(Library(3));
        overlay.show();
        const auto corner = [&](double t) {
            overlay.Seek(t);
            QImage frame(home.size(), QImage::Format_ARGB32_Premultiplied);
            home.render(&frame);
            return frame.pixel(home.width() - 1, 0);
        };
        QCOMPARE(corner(0.5), Night);
        QCOMPARE(corner(overlay.TotalDuration() - 0.02), HomeColor);
        QCOMPARE(corner(overlay.TotalDuration()), HomeColor);
        QVERIFY(overlay.isHidden());
    }

    void reducedMotion() {
        BigPictureBootOverlay overlay;
        overlay.resize(1920, 1080);
        overlay.SetMarkImage(mark);
        overlay.SetGames(Library(12));
        overlay.SetReducedMotion(true);
        overlay.SetLandingSource([&] { return PlainHome(overlay.size(), 12); });
        QVERIFY(overlay.TotalDuration() <= 1.2);
        const QImage early = Frame(overlay, 0.35);
        const QRect ink = InkBounds(early, Night);
        QVERIFY(QRect(480, 100, 960, 900).contains(ink));
        QCOMPARE(Frame(overlay, 0.75), early);
        QCOMPARE(Frame(overlay, overlay.TotalDuration() - 0.001).pixel(960, 400), HomeColor);
        overlay.Start();
        QVERIFY(overlay.IsRunning());
        overlay.Skip();
        QVERIFY(overlay.IsFinished() && overlay.isHidden());
    }

    void skipping() {
        BigPictureBootOverlay overlay;
        QSignalSpy skipped(&overlay, &BigPictureBootOverlay::Skipped);
        QSignalSpy finished(&overlay, &BigPictureBootOverlay::Finished);
        for (const auto key : {Qt::Key_Escape, Qt::Key_Return, Qt::Key_Enter, Qt::Key_Space}) {
            overlay.Start();
            QVERIFY(overlay.IsRunning());
            QVERIFY(!overlay.IsFinished());
            QTest::keyPress(&overlay, key);
            QVERIFY(!overlay.IsRunning());
            QVERIFY(overlay.IsFinished());
            QVERIFY(overlay.isHidden());
            QCOMPARE(overlay.CurrentTime(), overlay.TotalDuration());
        }
        QCOMPARE(skipped.count(), 4);
        QCOMPARE(finished.count(), 4);
        overlay.SetGames(Library(3));
        overlay.Start();
        QTest::mousePress(&overlay, Qt::LeftButton);
        QCOMPARE(skipped.count(), 5);
        QCOMPARE(finished.count(), 5);
        overlay.Start();
        overlay.Skip();
        overlay.Skip();
        QCOMPARE(skipped.count(), 6);
        QCOMPARE(finished.count(), 6);
    }

    void wallClock() {
        BigPictureBootOverlay overlay;
        QSignalSpy finished(&overlay, &BigPictureBootOverlay::Finished);
        QSignalSpy skipped(&overlay, &BigPictureBootOverlay::Skipped);
        overlay.Start();
        QTest::qSleep(80);
        QCoreApplication::processEvents();
        QVERIFY(overlay.CurrentTime() >= 0.075);
        overlay.Stop();
        QVERIFY(!overlay.IsRunning());
        QCOMPARE(finished.count(), 0);
        overlay.Start();
        overlay.Seek(overlay.TotalDuration() - 0.04);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 500);
        QVERIFY(overlay.IsFinished());
        QVERIFY(!overlay.IsRunning());
        QVERIFY(overlay.isHidden());
        QCOMPARE(overlay.CurrentTime(), overlay.TotalDuration());
        QCOMPARE(skipped.count(), 0);
    }

    void largeLibrary() {
        BigPictureBootOverlay overlay;
        overlay.resize(1920, 1080);
        overlay.SetMarkImage(mark);
        overlay.SetGames(Library(MaxTiles));
        const double full = overlay.TotalDuration();
        const auto games = Library(1000);
        QElapsedTimer clock;
        clock.start();
        overlay.SetGames(games);
        const double setup_ms = clock.nsecsElapsed() / 1.0e6;
        QCOMPARE(overlay.TotalDuration(), full);
        double worst_ms = 0;
        for (double t = 0; t < full; t += 0.1) {
            clock.restart();
            Frame(overlay, t);
            worst_ms = std::max(worst_ms, clock.nsecsElapsed() / 1.0e6);
        }
        qInfo("Setup: %.1f ms; slowest frame: %.1f ms", setup_ms, worst_ms);
    }

private:
    QImage mark;
};

} // namespace

QTEST_MAIN(BigPictureBootTest)
#include "big_picture_boot.moc"
