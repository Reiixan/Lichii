// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <utility>

#include "lichii/spotlight/big_picture_boot.h"
#include "lichii/spotlight/theme.h"

#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QtMath>

namespace Spotlight {
namespace {

using std::numbers::pi;

constexpr QColor StageColor(0x0b, 0x0c, 0x10);
constexpr double Settled = 0.16;
constexpr double LandingLead = 0.04;
constexpr double ReducedHold = 0.8;
constexpr double ReducedEnd = 1.15;
constexpr double DiveTime = 0.62;
constexpr double CrouchTime = 0.3;
constexpr double InnerSpeed = 1.7;

double Segment(double t, double start, double end) {
    return std::clamp((t - start) / (end - start), 0.0, 1.0);
}

double Ease(double t, double start, double end) {
    const double u = Segment(t, start, end);
    return u * u * u * (u * (u * 6 - 15) + 10);
}

/// A damped spring's distance from rest, let go at a distance and with a velocity.
double Spring(double distance, double velocity, double frequency, double damping, double t) {
    if (t <= 0) {
        return distance;
    }
    if (damping >= 1) {
        return (distance + (velocity + frequency * distance) * t) * std::exp(-frequency * t);
    }
    const double wave = frequency * std::sqrt(1 - damping * damping);
    return std::exp(-damping * frequency * t) *
           (distance * std::cos(wave * t) +
            (velocity + damping * frequency * distance) / wave * std::sin(wave * t));
}

/// A repeatable number from 0 to 1, so no two games move alike but every boot is the same.
double Vary(int index, int salt) {
    const double value = std::sin(index * 12.9898 + salt * 78.233) * 43758.5453;
    return value - std::floor(value);
}

QPointF Rotated(double x, double y, double angle) {
    return {x * std::cos(angle) - y * std::sin(angle), x * std::sin(angle) + y * std::cos(angle)};
}

/// A point on the lychee, from its center and in its heights.
QPointF OnMark(const BootMotion::MarkPose& mark, QPointF point) {
    return mark.center + Rotated(point.x() * mark.height * (1 + mark.stretch),
                                 point.y() * mark.height * (1 - 0.9 * mark.stretch), mark.angle);
}

} // namespace

namespace BootMotion {

Plan::Plan(Stage stage_) : stage(std::move(stage_)) {
    const double width = stage.size.width();
    const double height = stage.size.height();
    const bool wide = width > height;
    mark_height = wide ? std::min(height * 0.5, width * 0.42) : std::min(width * 0.6, height * 0.4);
    center = {width / 2, height * (wide ? 0.435 : 0.42)};
    orbit_x = wide ? mark_height * 1.22 : width * 0.56;
    orbit_y = orbit_x * (wide ? 0.3 : 0.42);
    orbit_tilt = wide ? -0.26 : -0.49;
    word_size = wide ? std::min(height * 0.125, width * 0.1) : mark_height * 0.26;

    const int count = std::min(stage.tiles, MaxTiles);
    pace = count > 0 ? 0.6 : 1;
    // A few games circle the lychee once more in the time a whole library takes to stream in.
    const bool lap = count < 4;
    const double gap = count > 1 ? (lap ? 0.45 : 2.6) / (count - 1) : 0;
    const double crowd = count > 14 ? std::pow(14.0 / count, 0.42) : 1;
    double launch = 0.2;
    double last = 0;
    for (int k = 0; k < count; ++k) {
        Track track{};
        track.drift = Vary(k, 1) - 0.5;
        track.lean = Vary(k, 2) - 0.5;
        const double scale = Vary(k, 3) - 0.5;
        track.launch = launch;
        launch += gap * (0.55 + 0.9 * Vary(k, 6));
        track.speed = 4.9 * pace * (1 + 0.1 * track.lean);
        track.start = -0.55 + 0.25 * scale - (lap ? 2 * pi : 0);
        track.radius = 1 + (count > 14 ? 0.42 : 0.18) * track.drift;
        track.side = mark_height * 0.27 * crowd * (1 + 0.22 * scale);
        track.dive = track.launch + (pi - track.start) / track.speed;
        track.inner_radius = 0.62 + 0.38 * Vary(k, 4);
        last = std::max(last, track.dive + DiveTime / pace * 0.6);
        tracks.push_back(track);
    }
    // Inside, the first games run ahead of the rest until the library fills the whole turn.
    for (int k = 0; k < count; ++k) {
        tracks[k].inner_angle = pi - InnerSpeed * pace * (last - DiveTime / pace * 0.6) +
                                2 * pi * (count - 1 - k) / count + 0.5 * tracks[k].drift;
    }
    word = count > 0 ? std::max(0.9, last - 0.42 / pace) : 0.4;
    release = count > 0 ? last + 0.8 / pace : 1.35;
    land = release + (count > 0 ? 1.16 : 0.85) / pace;
    for (int k = 0; k < count; ++k) {
        tracks[k].release = release + (0.028 * std::min(k, 9) + 0.02 * tracks[k].lean) / pace;
    }
}

double Plan::End() const {
    return land + Settled;
}

double Plan::Rested() const {
    return release - CrouchTime / pace;
}

double Plan::Home(double t) const {
    return Ease((t - release) * pace, 0.06, 0.66);
}

double Plan::Travel(double t) const {
    return 1 - Ease(t, land - 0.2 / pace, land);
}

/// The lychee before it leaves: it hops in, takes each game with a gulp and drifts.
MarkPose Plan::Rest(double t) const {
    MarkPose mark{center, mark_height, 0, 0, Segment(t * pace, 0, 0.1)};
    mark.center.ry() += Spring(stage.size.height() * 0.42, 0, 9.5, 0.62, t * pace) +
                        mark_height * 0.01 * std::sin(2.3 * t);
    mark.height *= 1 - Spring(0.62, 0, 10.5, 0.6, t * pace);
    mark.angle = Spring(-0.55, 0, 8, 0.5, t * pace) + 0.018 * std::sin(1.7 * t);
    double gulp = 0;
    double nudge = 0;
    double fill = 0;
    for (const Track& track : tracks) {
        const double u = (t - track.dive) * pace - DiveTime * 0.6;
        if (u > 0) {
            const double decay = std::exp(-6.5 * u);
            gulp += decay * std::sin(19 * u);
            nudge += decay * std::sin(13 * u) * (track.drift > 0 ? 1 : -0.6);
            fill += 1 - std::exp(-5 * u);
        }
    }
    if (!tracks.empty()) {
        const double count = static_cast<double>(tracks.size());
        mark.stretch = 0.12 * gulp / std::sqrt(count);
        mark.angle += 0.05 * nudge / std::sqrt(count);
        mark.height *= 1 + 0.06 * fill / count;
    }
    const double crouch = Ease((t - release) * pace, -CrouchTime, -0.02);
    mark.stretch += 0.1 * crouch;
    mark.center.ry() += mark.height * 0.045 * crouch;
    return mark;
}

MarkPose Plan::Mark(double t) const {
    if (t <= release) {
        return Rest(t);
    }
    const double u = (t - release) * pace;
    const MarkPose from = Rest(release);
    const double travel = Travel(t);
    MarkPose mark = from;
    mark.stretch = Spring(from.stretch, 0, 17, 0.42, u) * travel;
    if (stage.dock_mark.isNull()) {
        mark.center.ry() -= mark.height * 0.045 * Ease(u, 0, 0.2);
        mark.show = 1 - Ease(t, release + 0.1 / pace, land - 0.3 / pace);
        return mark;
    }
    const QSizeF& size = stage.size;
    const QPointF dock = stage.dock_mark.center();
    mark.height = stage.dock_mark.height() * std::pow(from.height / stage.dock_mark.height(),
                                                      Spring(1, 0.6, 7.2, 1, u) * travel);
    const bool along = stage.dock_along_row;
    mark.center = dock + QPointF(Spring(from.center.x() - dock.x(), size.width() * 0.12,
                                        along ? 6.8 : 9.5, 0.95, u),
                                 Spring(from.center.y() - dock.y(), -size.height() * 0.9,
                                        along ? 11 : 7.2, 0.95, u)) *
                             travel;
    mark.angle =
        (from.angle * std::exp(-4 * u) - 0.3 * std::sin(std::min(1.0, u / 0.75) * pi)) * travel;
    return mark;
}

/// A tile before the release: around the lychee on a tilted orbit, then in behind its skin.
TilePose Plan::Flow(int index, double t) const {
    const Track& track = tracks[index];
    const double width = stage.size.width();
    const double height = stage.size.height();
    const MarkPose mark = Rest(t);
    const double u = t - track.launch;

    const double angle = track.start + track.speed * u;
    const double tilt = orbit_tilt + 0.1 * track.lean;
    const auto orbit = [&](double at) {
        const double closeness = 1 / (1 - 0.3 * std::sin(at));
        return Rotated(-std::cos(at) * track.radius * orbit_x,
                       std::sin(at) * track.radius * orbit_y, tilt) *
               closeness;
    };
    const QPointF entrance =
        width > height ? QPointF(-0.1 * width - track.side, height * (0.86 + 0.3 * track.lean))
                       : QPointF(width * (0.02 + 0.3 * track.lean), height + track.side * 1.5);
    const QPointF orbit_center(0, mark_height * 0.04);
    const double approach = Spring(1, 0, 6.2, 1, u * pace);
    const QPointF outside = mark.center + orbit_center + orbit(angle) +
                            (entrance - center - orbit_center - orbit(track.start)) * approach;
    const double outside_side = track.side / (1 - 0.3 * std::sin(angle)) * (1 + 1.3 * approach);

    const double inside_time = std::max(0.0, t - track.dive) * pace;
    const double swirl =
        track.inner_angle + InnerSpeed * pace * t +
        (pi - track.inner_angle - InnerSpeed * pace * track.dive) * std::exp(-1.9 * inside_time);
    const QPointF inside = OnMark(
        mark, QPointF(-0.045, -0.055) +
                  Rotated(-std::cos(swirl) * 0.25 * track.inner_radius,
                          std::sin(swirl) * 0.1 * track.inner_radius + 0.09 * track.drift, -0.4));
    const double crowd = tracks.size() > 14 ? std::pow(14.0 / tracks.size(), 0.38) : 1;
    const double inside_side =
        0.2 * crowd * mark.height * (1 + 0.28 * std::sin(swirl)) * (1 + 0.25 * track.lean);

    const double dive = Ease(inside_time, 0, DiveTime);
    TilePose tile;
    tile.center = outside * (1 - dive) + inside * dive;
    tile.side = outside_side * std::pow(inside_side / outside_side, dive);
    tile.depth = std::lerp(std::sin(angle), std::sin(swirl), dive);
    tile.angle = (0.22 * track.drift - 0.16 * std::cos(angle) - 0.35 * approach) * (1 - dive) +
                 (0.2 * std::cos(swirl) + 0.3 * track.lean) * dive;
    const bool around = angle > track.start + pi && std::sin(angle) < 0;
    tile.layer = t > track.dive ? TilePose::Layer::Inside
                 : around       ? TilePose::Layer::Behind
                                : TilePose::Layer::Front;
    return tile;
}

TilePose Plan::Tile(int index, double t) const {
    const Track& track = tracks[index];
    if (t < track.launch) {
        return {};
    }
    if (t <= track.release) {
        return Flow(index, t);
    }
    const double width = stage.size.width();
    const double height = stage.size.height();
    const QRectF screen({}, stage.size);
    const TilePose from = Flow(index, track.release);
    QRectF target = index < static_cast<int>(stage.shelf.size()) ? stage.shelf[index] : QRectF();
    if (target.isEmpty()) {
        target = QRectF(0, 0, track.side, track.side);
        target.moveCenter({width * (0.5 + track.drift), height + track.side * 2});
    } else if (!target.intersects(screen)) {
        // Games further along the shelf head for it without crossing the whole library.
        const double reach = target.width() * (0.9 + 0.8 * Vary(index, 7));
        target.moveCenter({std::clamp(target.center().x(), -reach, width + reach),
                           std::clamp(target.center().y(), -reach, height + reach)});
    }

    const double u = (t - track.release) * pace;
    const double travel = Travel(t);
    const QPointF away = from.center - target.center();
    TilePose tile;
    tile.center = target.center() +
                  QPointF(Spring(away.x(), -1.1 * away.x(), 7.6 + 0.8 * track.drift, 0.92, u),
                          Spring(away.y(), -height * (2.1 + 0.6 * track.lean),
                                 8 + 0.8 * track.drift, 0.8, u)) *
                      travel;
    tile.side = target.width() *
                std::exp(Spring(std::log(from.side / target.width()), 1.5, 9.5, 0.86, u) * travel);
    tile.angle = Spring(from.angle, away.x() < 0 ? 2.6 : -2.6, 8.5, 0.6, u) * travel;
    tile.depth = -index;
    tile.layer = u < 0.05 ? TilePose::Layer::Inside : TilePose::Layer::Front;
    return tile;
}

WordPose Plan::Word(double t) const {
    const QPointF rest(center.x(), center.y() + mark_height * 0.5 + word_size * 0.95);
    const double u = (t - release) * pace - 0.03;
    if (u <= 0 || stage.dock_mark.isNull()) {
        return {rest, word_size};
    }
    const double travel = Travel(t);
    const QPointF away = rest - stage.dock_word;
    const bool along = stage.dock_along_row;
    return {stage.dock_word +
                QPointF(Spring(away.x(), 0, along ? 6.8 : 9.5, 1, u),
                        Spring(away.y(), -stage.size.height() * 0.9, along ? 11.5 : 7.6, 1, u)) *
                    travel,
            stage.dock_word_size *
                std::pow(word_size / stage.dock_word_size, Spring(1, 0, 8.4, 1, u) * travel)};
}

double Plan::LetterDrop(int letter, double t) const {
    return Spring(0.6, 0, 13, 0.62, (t - word) * pace - 0.045 * letter);
}

double Plan::LetterShow(int letter, double t) const {
    const double show = Segment((t - word) * pace - 0.045 * letter, 0, 0.12);
    return stage.dock_mark.isNull() ? show * (1 - Ease(t, release + 0.1 / pace, land - 0.3 / pace))
                                    : show;
}

} // namespace BootMotion

namespace {

/// The peeled half of the lychee, in the pixels of its 1254 pixel wide artwork.
QPainterPath PeeledHalf() {
    QPainterPath path(QPointF(238, 700));
    path.cubicTo(250, 600, 300, 480, 420, 405);
    path.cubicTo(520, 340, 690, 325, 790, 385);
    path.cubicTo(850, 420, 890, 470, 897, 515);
    path.cubicTo(890, 600, 800, 690, 690, 735);
    path.cubicTo(560, 790, 420, 812, 340, 808);
    path.cubicTo(270, 800, 238, 760, 238, 700);
    path.closeSubpath();
    return path;
}

/// The mark with its peeled half turned to glass: clearest in the middle, with its highlights.
QImage MakeGlass(const QImage& mark) {
    const double scale = mark.width() / 1254.0;
    QImage half(mark.size(), QImage::Format_ARGB32_Premultiplied);
    half.fill(Qt::black);
    QPainter painter(&half);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.scale(scale, scale);
    painter.fillPath(PeeledHalf(), Qt::white);
    painter.end();
    const auto blurred = [scale](const QImage& image, double radius) {
        return image
            .scaled((image.size() / (radius * scale)).expandedTo({1, 1}), Qt::IgnoreAspectRatio,
                    Qt::SmoothTransformation)
            .scaled(image.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    };
    const QImage soft = blurred(half, 24);
    // The artwork is grainy, which would speckle the edges of its highlights.
    QImage highlights(mark.size(), QImage::Format_Grayscale8);
    for (int y = 0; y < mark.height(); ++y) {
        const auto* pixels = reinterpret_cast<const QRgb*>(mark.constScanLine(y));
        std::transform(pixels, pixels + mark.width(), highlights.scanLine(y), [](QRgb pixel) {
            const int white = std::min({qRed(pixel), qGreen(pixel), qBlue(pixel)});
            return static_cast<uchar>(qRound(255 * Segment(white, 236, 251)));
        });
    }
    highlights = blurred(blurred(highlights, 4), 7).convertToFormat(QImage::Format_Grayscale8);
    QImage glass = mark;
    for (int y = 0; y < glass.height(); ++y) {
        auto* pixels = reinterpret_cast<QRgb*>(glass.scanLine(y));
        const auto* half_line = reinterpret_cast<const QRgb*>(half.constScanLine(y));
        const auto* soft_line = reinterpret_cast<const QRgb*>(soft.constScanLine(y));
        const uchar* highlight_line = highlights.constScanLine(y);
        for (int x = 0; x < glass.width(); ++x) {
            const double inside = qRed(half_line[x]) / 255.0;
            if (inside <= 0) {
                continue;
            }
            const QRgb pixel = pixels[x];
            const double middle = std::clamp((qRed(soft_line[x]) / 255.0 - 0.5) * 2, 0.0, 1.0);
            const double highlight = Ease(highlight_line[x] / 255.0, 0.2, 0.85);
            const double skin = std::max(std::lerp(0.8, 0.26, middle), highlight * 0.92);
            const double keep = 1 - (1 - skin) * inside;
            pixels[x] = qRgba(qRound(qRed(pixel) * keep), qRound(qGreen(pixel) * keep),
                              qRound(qBlue(pixel) * keep), qRound(qAlpha(pixel) * keep));
        }
    }
    return glass;
}

/// What is not faint enough to be a leftover of the artwork's export.
QRect VisibleBounds(const QImage& image) {
    constexpr int Faint = 8;
    QRect bounds;
    for (int y = 0; y < image.height(); ++y) {
        const auto* row = reinterpret_cast<const QRgb*>(image.constScanLine(y));
        const auto visible = [](QRgb pixel) { return qAlpha(pixel) > Faint; };
        const auto* first = std::find_if(row, row + image.width(), visible);
        if (first == row + image.width()) {
            continue;
        }
        int last = image.width() - 1;
        while (!visible(row[last])) {
            --last;
        }
        bounds |= QRect(QPoint(static_cast<int>(first - row), y), QPoint(last, y));
    }
    return bounds;
}

QPixmap MakeTile(const QPixmap& artwork) {
    constexpr int Side = 384;
    QPixmap tile(Side, Side);
    tile.fill(Qt::transparent);
    if (artwork.isNull()) {
        return tile;
    }
    const int crop = std::min(artwork.width(), artwork.height());
    const QImage square =
        artwork.toImage()
            .copy((artwork.width() - crop) / 2, (artwork.height() - crop) / 2, crop, crop)
            .scaled(Side, Side, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    QPainter painter(&tile);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(square);
    painter.drawRoundedRect(tile.rect(), Side * 0.103, Side * 0.103);
    return tile;
}

const QString& BrandName() {
    static const QString name = QStringLiteral("Lichii");
    return name;
}

} // namespace

BigPictureBootOverlay::BigPictureBootOverlay(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("spotlightBigPictureBoot"));
    hide();
    setFocusPolicy(Qt::StrongFocus);
    QImage image(QStringLiteral(":/img/lichii_mark.png"));
    if (image.isNull()) {
        image.load(QStringLiteral(":/img/lichii.ico"));
    }
    SetMarkImage(image);
    timer.setInterval(16);
    timer.setTimerType(Qt::PreciseTimer);
    connect(&timer, &QTimer::timeout, this, [this] {
        const double seconds = start_time + elapsed.nsecsElapsed() / 1.0e9;
        if (seconds >= TotalDuration()) {
            Finish(false);
            return;
        }
        current = seconds;
        Advance();
    });
}

BigPictureBootOverlay::Mipmaps BigPictureBootOverlay::MakeMipmaps(QPixmap image, int smallest) {
    Mipmaps mipmaps;
    while (!image.isNull()) {
        mipmaps.push_back(image);
        if (image.height() / 2 < smallest) {
            break;
        }
        image = image.scaled(image.size() / 2, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    return mipmaps;
}

const QPixmap& BigPictureBootOverlay::Pick(const Mipmaps& mipmaps, double pixels) {
    std::size_t level = 0;
    while (level + 1 < mipmaps.size() && mipmaps[level + 1].height() >= pixels) {
        ++level;
    }
    return mipmaps[level];
}

void BigPictureBootOverlay::SetGames(const std::vector<QPixmap>& artwork) {
    tiles.clear();
    const std::size_t count =
        std::min(artwork.size(), static_cast<std::size_t>(BootMotion::MaxTiles));
    for (std::size_t i = 0; i < count; ++i) {
        tiles.push_back(MakeMipmaps(MakeTile(artwork[i]), 48));
    }
    stage.shelf.clear();
    landing = {};
    landing_ready = false;
    UpdatePlan();
    Seek(0);
}

void BigPictureBootOverlay::SetMarkImage(const QImage& mark_image) {
    const QImage image = mark_image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    const QRect bounds = VisibleBounds(image);
    mark.clear();
    glass.clear();
    if (!bounds.isEmpty()) {
        mark = MakeMipmaps(QPixmap::fromImage(image.copy(bounds)), 24);
        glass = MakeMipmaps(QPixmap::fromImage(MakeGlass(image).copy(bounds)), 24);
        mark_ink = QRectF(double(bounds.x()) / image.width(), double(bounds.y()) / image.height(),
                          double(bounds.width()) / image.width(),
                          double(bounds.height()) / image.height());
    }
    update();
}

void BigPictureBootOverlay::SetDockTarget(const QRectF& mark_rect, const QRectF& wordmark,
                                          int wordmark_pixel_size, bool along_row) {
    stage.dock_mark =
        QRectF(mark_rect.x() + mark_ink.x() * mark_rect.width(),
               mark_rect.y() + mark_ink.y() * mark_rect.height(),
               mark_ink.width() * mark_rect.width(), mark_ink.height() * mark_rect.height());
    const QFontMetricsF metrics(DisplayFont(wordmark_pixel_size));
    const QPointF baseline(wordmark.x(),
                           wordmark.center().y() + (metrics.ascent() - metrics.descent()) / 2);
    stage.dock_word = baseline + metrics.tightBoundingRect(BrandName()).center();
    stage.dock_word_size = wordmark_pixel_size;
    stage.dock_along_row = along_row;
    UpdatePlan();
}

void BigPictureBootOverlay::SetChromelessLanding(bool chromeless) {
    if (chromeless) {
        stage.dock_mark = {};
        UpdatePlan();
    }
}

void BigPictureBootOverlay::SetReducedMotion(bool reduced) {
    reduced_motion = reduced;
    update();
}

void BigPictureBootOverlay::SetLandingSource(std::function<Landing()> source) {
    landing_source = std::move(source);
}

void BigPictureBootOverlay::UpdatePlan() {
    stage.size = size();
    stage.tiles = static_cast<int>(tiles.size());
    plan = BootMotion::Plan(stage);
    update();
}

BigPictureBootOverlay::Landing BigPictureBootOverlay::CaptureLanding() {
    // Home is drawn from behind the overlay, which therefore steps aside for a moment.
    capturing = true;
    setAttribute(Qt::WA_OpaquePaintEvent, false);
    Landing captured = landing_source();
    capturing = false;
    return captured;
}

void BigPictureBootOverlay::PrepareLanding() {
    const double start = (reduced_motion ? ReducedHold : plan.Release()) - LandingLead;
    if (landing_ready || !landing_source || current < start) {
        return;
    }
    landing_ready = true;
    landing = CaptureLanding();
    if (IsRunning()) {
        // The lychee holds its crouch for as long as this took instead of skipping ahead.
        start_time = current;
        elapsed.restart();
    }
    stage.shelf = landing.shelf;
    UpdatePlan();
}

void BigPictureBootOverlay::Advance() {
    PrepareLanding();
    // Nothing behind the overlay repaints while it covers every pixel.
    setAttribute(Qt::WA_OpaquePaintEvent, !landing.home.isNull() || Revealed() <= 0);
    update();
}

double BigPictureBootOverlay::Revealed() const {
    return reduced_motion ? Ease(current, ReducedHold, ReducedEnd) : plan.Home(current);
}

void BigPictureBootOverlay::Start() {
    if (landing_source) {
        CaptureLanding();
    }
    Seek(0);
    elapsed.start();
    timer.start();
    show();
    if (parentWidget()) {
        raise();
    }
    setFocus();
}

void BigPictureBootOverlay::Stop() {
    timer.stop();
    hide();
    landing = {};
    landing_ready = false;
}

void BigPictureBootOverlay::Skip() {
    Finish(true);
}

void BigPictureBootOverlay::Finish(bool skipped) {
    if (IsFinished()) {
        return;
    }
    current = TotalDuration();
    Stop();
    if (skipped) {
        const QPointer<BigPictureBootOverlay> guard(this);
        emit Skipped();
        if (!guard) {
            return;
        }
    }
    emit Finished();
}

void BigPictureBootOverlay::Seek(double seconds) {
    if (seconds >= TotalDuration()) {
        Finish(false);
        return;
    }
    start_time = current = std::max(0.0, seconds);
    if (IsRunning()) {
        elapsed.restart();
    }
    Advance();
}

double BigPictureBootOverlay::CurrentTime() const {
    return current;
}

double BigPictureBootOverlay::TotalDuration() const {
    return reduced_motion ? ReducedEnd : plan.End();
}

bool BigPictureBootOverlay::IsRunning() const {
    return timer.isActive();
}

bool BigPictureBootOverlay::IsFinished() const {
    return current >= TotalDuration();
}

void BigPictureBootOverlay::keyPressEvent(QKeyEvent* event) {
    event->accept();
    Skip();
}

void BigPictureBootOverlay::mousePressEvent(QMouseEvent* event) {
    event->accept();
    Skip();
}

void BigPictureBootOverlay::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    landing = {};
    landing_ready = false;
    UpdatePlan();
}

void BigPictureBootOverlay::DrawMark(QPainter& painter, const Mipmaps& image,
                                     const BootMotion::MarkPose& pose) const {
    if (image.empty() || pose.show <= 0) {
        return;
    }
    const double width = pose.height * image.front().width() / image.front().height();
    painter.save();
    painter.setOpacity(pose.show);
    painter.translate(pose.center);
    painter.rotate(qRadiansToDegrees(pose.angle));
    painter.scale(1 + pose.stretch, 1 - 0.9 * pose.stretch);
    const QPixmap& pixmap = Pick(image, pose.height * devicePixelRatioF());
    painter.drawPixmap(QRectF(-width / 2, -pose.height / 2, width, pose.height), pixmap,
                       pixmap.rect());
    painter.restore();
}

void BigPictureBootOverlay::DrawWord(QPainter& painter, double t, double opacity) const {
    constexpr int DrawnSize = 200;
    QFont font = DisplayFont(DrawnSize);
    font.setHintingPreference(QFont::PreferNoHinting);
    const QFontMetricsF metrics(font);
    const QPointF middle = metrics.tightBoundingRect(BrandName()).center();
    const auto pose = plan.Word(t);
    painter.save();
    painter.translate(pose.center);
    painter.scale(pose.size / DrawnSize, pose.size / DrawnSize);
    painter.setFont(font);
    painter.setPen(Qt::white);
    for (int i = 0; i < BrandName().size(); ++i) {
        const double show = opacity * plan.LetterShow(i, t);
        if (show > 0) {
            painter.setOpacity(show);
            painter.drawText(QPointF(metrics.horizontalAdvance(BrandName().left(i)),
                                     plan.LetterDrop(i, t) * DrawnSize) -
                                 middle,
                             BrandName().mid(i, 1));
        }
    }
    painter.restore();
}

void BigPictureBootOverlay::paintEvent(QPaintEvent*) {
    if (capturing || IsFinished() || size().isEmpty()) {
        return;
    }
    using Layer = BootMotion::TilePose::Layer;
    const double t = current;
    QPainter painter(this);
    painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
    const double revealed = Revealed();
    const QPixmap& backdrop = reduced_motion ? landing.home : landing.empty;
    if (revealed > 0 && !backdrop.isNull()) {
        painter.drawPixmap(rect(), backdrop);
    }
    if (revealed < 1) {
        painter.setOpacity(1 - revealed);
        painter.fillRect(rect(), StageColor);
        painter.setOpacity(1);
    }

    if (reduced_motion) {
        const double rest = plan.Rested();
        const double show = Ease(t, 0, 0.3) * (1 - revealed);
        auto pose = plan.Mark(rest);
        pose = {{pose.center.x(), pose.center.y()}, pose.height, 0, 0, show};
        DrawMark(painter, mark, pose);
        DrawWord(painter, rest, show);
        return;
    }

    std::array<std::vector<std::pair<BootMotion::TilePose, std::size_t>>, 3> layers;
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        const auto pose = plan.Tile(static_cast<int>(i), t);
        if (pose.layer != Layer::Hidden) {
            layers[static_cast<std::size_t>(pose.layer) - 1].emplace_back(pose, i);
        }
    }
    const double travel = plan.Travel(t);
    const auto draw_tiles = [&](auto& layer) {
        std::ranges::stable_sort(layer, {}, [](const auto& tile) { return tile.first.depth; });
        painter.save();
        if (t > plan.Release() && !landing.shelf_area.isEmpty()) {
            const double loose = travel * std::max(width(), height());
            painter.setClipRect(landing.shelf_area.adjusted(-loose, -loose, loose, loose));
        }
        for (const auto& [pose, index] : layer) {
            painter.save();
            painter.translate(pose.center);
            painter.rotate(qRadiansToDegrees(pose.angle));
            const QPixmap& pixmap = Pick(tiles[index], pose.side * devicePixelRatioF());
            painter.drawPixmap(QRectF(-pose.side / 2, -pose.side / 2, pose.side, pose.side), pixmap,
                               pixmap.rect());
            painter.restore();
        }
        painter.restore();
    };
    auto& [behind, inside, front] = layers;
    const auto pose = plan.Mark(t);
    draw_tiles(behind);
    DrawMark(painter, mark, pose);
    if (!inside.empty()) {
        draw_tiles(inside);
        DrawMark(painter, glass, pose);
    }
    DrawWord(painter, t, 1);
    draw_tiles(front);

    if (const double settled = Segment(t, plan.Land(), plan.End());
        settled > 0 && !landing.home.isNull()) {
        painter.setOpacity(settled);
        painter.drawPixmap(rect(), landing.home);
    }
}

} // namespace Spotlight
