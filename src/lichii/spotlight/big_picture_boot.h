// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <vector>

#include <QElapsedTimer>
#include <QImage>
#include <QPixmap>
#include <QTimer>
#include <QWidget>

namespace Spotlight {

/// The boot's motion. Every pose is a function of time, so a frame can be drawn at any moment and
/// a resize or a late change in the library only moves where things are heading.
namespace BootMotion {

/// More games than this stay on the shelf: the stream reads as a full library well before it.
inline constexpr int MaxTiles = 36;

struct Stage {
    QSizeF size;
    int tiles = 0;
    /// The lychee and the wordmark in Home's top bar. A null mark fades both out in place.
    QRectF dock_mark;
    QPointF dock_word;
    double dock_word_size = 0;
    /// Set when the brand sits above other controls: it then comes in along its row, not across
    /// them.
    bool dock_along_row = false;
    /// Where Home shows each tile. Tiles without a place here leave the screen.
    std::vector<QRectF> shelf;
};

struct MarkPose {
    QPointF center;
    double height;
    double angle;
    double stretch;
    double show;
};

struct TilePose {
    enum class Layer { Hidden, Behind, Inside, Front };

    QPointF center;
    double side;
    double angle;
    double depth;
    Layer layer = Layer::Hidden;
};

struct WordPose {
    QPointF center;
    double size;
};

class Plan {
public:
    explicit Plan(Stage stage);

    MarkPose Mark(double t) const;
    TilePose Tile(int index, double t) const;
    WordPose Word(double t) const;
    /// How far below its line a letter of the wordmark still is, in font heights.
    double LetterDrop(int letter, double t) const;
    double LetterShow(int letter, double t) const;
    /// How much of Home shows behind the tiles.
    double Home(double t) const;
    /// How far things still are from their place in Home, from 1 to 0.
    double Travel(double t) const;

    /// The whole library is in and the lychee has yet to crouch.
    double Rested() const;
    /// The library leaves the lychee.
    double Release() const {
        return release;
    }
    /// Everything rests where Home has it.
    double Land() const {
        return land;
    }
    double End() const;

private:
    struct Track {
        double launch;
        double dive;
        double release;
        double speed;
        double start;
        double radius;
        double side;
        double drift;
        double lean;
        double inner_radius;
        double inner_angle;
    };

    MarkPose Rest(double t) const;
    TilePose Flow(int index, double t) const;

    Stage stage;
    std::vector<Track> tracks;
    QPointF center;
    double mark_height;
    double orbit_x;
    double orbit_y;
    double orbit_tilt;
    double word_size;
    /// How fast things move: a library takes its time, an empty one goes straight to Home.
    double pace;
    double word;
    double release;
    double land;
};

} // namespace BootMotion

class BigPictureBootOverlay final : public QWidget {
    Q_OBJECT

public:
    /// Home as the boot lands on it, drawn at the overlay's size.
    struct Landing {
        /// Without the brand and the game tiles, which arrive on their own.
        QPixmap empty;
        QPixmap home;
        std::vector<QRectF> shelf;
        /// The part of the overlay that shows game tiles.
        QRectF shelf_area;
    };

    explicit BigPictureBootOverlay(QWidget* parent = nullptr);

    void SetGames(const std::vector<QPixmap>& artwork);
    void SetMarkImage(const QImage& mark_image);
    void SetDockTarget(const QRectF& mark, const QRectF& wordmark, int wordmark_pixel_size,
                       bool along_row = false);
    void SetChromelessLanding(bool chromeless);
    void SetReducedMotion(bool reduced);
    /// Asked for once ahead of the boot to warm Home's caches, then right before the library leaves
    /// the lychee, and again after a resize.
    void SetLandingSource(std::function<Landing()> source);
    void Start();
    void Stop();
    void Skip();
    void Seek(double seconds);
    double CurrentTime() const;
    double TotalDuration() const;
    bool IsRunning() const;
    bool IsFinished() const;

signals:
    void Finished();
    void Skipped();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;

private:
    /// An image and its halves, so a small tile stays as clean as a large one.
    using Mipmaps = std::vector<QPixmap>;

    void Finish(bool skipped);
    void UpdatePlan();
    Landing CaptureLanding();
    void PrepareLanding();
    void Advance();
    double Revealed() const;
    void DrawMark(QPainter& painter, const Mipmaps& image, const BootMotion::MarkPose& pose) const;
    void DrawWord(QPainter& painter, double t, double opacity) const;
    static Mipmaps MakeMipmaps(QPixmap image, int smallest);
    static const QPixmap& Pick(const Mipmaps& mipmaps, double pixels);

    std::vector<Mipmaps> tiles;
    Mipmaps mark;
    /// The mark with a see-through skin, drawn over the tiles inside it.
    Mipmaps glass;
    /// The visible part of the mark in its square image, from 0 to 1.
    QRectF mark_ink{0, 0, 1, 1};
    BootMotion::Stage stage;
    BootMotion::Plan plan{{}};
    std::function<Landing()> landing_source;
    Landing landing;
    bool landing_ready = false;
    bool capturing = false;
    bool reduced_motion = false;
    QTimer timer;
    QElapsedTimer elapsed;
    double start_time = 0;
    double current = 0;
};

} // namespace Spotlight
