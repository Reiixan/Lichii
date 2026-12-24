// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QVBoxLayout>

#include "lichii/spotlight/hero.h"
#include "lichii/spotlight/nextendo_live.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {

namespace {

// Hero content with every row shown: metadata 24, title 50, online 20, gap 8, buttons 44 and five
// 12 px spacings. A shorter banner drops the metadata row and tightens the spacing.
constexpr int FullContent = 206;

class BannerGrip final : public QWidget {
public:
    explicit BannerGrip(Hero* hero_) : QWidget(hero_), hero(hero_) {
        setCursor(Qt::SizeVerCursor);
        setAttribute(Qt::WA_Hover);
        setStyleSheet(QStringLiteral("background: transparent;"));
    }

protected:
    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() != Qt::LeftButton) {
            return;
        }
        dragging = true;
        start_y = event->globalPosition().y();
        start_height = hero->height();
        update();
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        if (dragging) {
            emit hero->HeightDragged(start_height + qRound(event->globalPosition().y() - start_y));
        }
    }

    void mouseReleaseEvent(QMouseEvent*) override {
        dragging = false;
        update();
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton) {
            emit hero->HeightReset();
        }
    }

    bool event(QEvent* event) override {
        if (event->type() == QEvent::HoverEnter || event->type() == QEvent::HoverLeave) {
            update();
        }
        return QWidget::event(event);
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        const bool active = dragging || underMouse();
        painter.setBrush(active ? Color::Ink(0x8c, 0x80) : Color::Ink(0x2e, 0x30));
        const QRectF pill(width() / 2.0 - 20, height() / 2.0 - 2, 40, 4);
        painter.drawRoundedRect(pill, 2, 2);
    }

private:
    Hero* hero;
    bool dragging = false;
    qreal start_y = 0;
    int start_height = 0;
};

} // namespace

Hero::Hero(QWidget* parent)
    : QWidget(parent), details(new QWidget(this)), platform(new QLabel(this)),
      playtime(new QLabel(this)), version(new QLabel(this)), online(new NextendoGameLine(this)),
      title(new QLabel(this)),
      play(new PillButton(tr("Play"), QStringLiteral("play-fill"), PillButton::Kind::Accent, 44,
                          this)),
      menu(new CircleButton(QStringLiteral("dots-three"), 44, this)),
      add(new PillButton(tr("Add game folder"), QStringLiteral("folder-open"),
                         PillButton::Kind::Accent, 44, this)),
      grip(new BannerGrip(this)) {
    setObjectName(QStringLiteral("spotlightHero"));
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Ignored);
    setMaximumHeight(MaximumHeight);
    auto* column = new QVBoxLayout(this);
    column->setContentsMargins(40, 8, 40, 0);
    column->setSpacing(12);
    column->addStretch(0);

    details->setObjectName(QStringLiteral("spotlightHeroDetails"));
    details->setStyleSheet(QStringLiteral("#spotlightHeroDetails { background: transparent; }"));
    metadata_row = new QHBoxLayout(details);
    metadata_row->setContentsMargins(0, 0, 0, 0);
    metadata_row->setSpacing(12);
    platform->setFont(Font(12, 600));
    platform->setAlignment(Qt::AlignCenter);
    platform->setFixedHeight(24);
    platform->setProperty("spotlightPlatform", true);
    metadata_row->addWidget(platform);
    playtime->setFont(Font(14));
    playtime->setProperty("spotlightInk", QStringLiteral("soft"));
    metadata_row->addWidget(playtime);
    metadata_row->addStretch();
    column->addWidget(details);

    title->setFont(DisplayFont(42));
    title->setFixedHeight(50);
    title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    title->setTextFormat(Qt::PlainText);
    column->addWidget(title);
    column->addWidget(online);
    column->addSpacing(8);

    buttons_row = new QHBoxLayout;
    buttons_row->setSpacing(10);
    play->setFixedWidth(play->fontMetrics().horizontalAdvance(play->text()) + 67);
    buttons_row->addWidget(play);
    connect(qApp, &QApplication::focusChanged, this, [this](QWidget* from, QWidget* to) {
        if (from == play || to == play) {
            update();
        }
    });
    buttons_row->addWidget(menu);
    buttons_row->addWidget(add);
    version->setFont(Font(14));
    version->setTextFormat(Qt::PlainText);
    version->setProperty("spotlightInk", QStringLiteral("soft"));
    buttons_row->addWidget(version);
    buttons_row->addStretch();
    column->addLayout(buttons_row);
    column->addStretch(1);

    menu->setAccessibleName(tr("Selected game actions"));
    menu->setToolTip(tr("Selected game actions"));
    connect(play, &QAbstractButton::clicked, this, &Hero::PlayRequested);
    connect(menu, &QAbstractButton::clicked, this,
            [this] { emit MenuRequested(menu->mapToGlobal(QPoint(0, menu->height() + 5))); });
    connect(add, &QAbstractButton::clicked, this, &Hero::AddDirectoryRequested);
    grip->setAccessibleName(tr("Resize banner"));
    grip->setToolTip(tr("Drag to resize the banner. Double-click to reset it."));
    SetEmpty(false, false);
}

void Hero::SetGame(const QString& name, Lichii::LibraryPlatform console, u64 seconds,
                   u64 program_id, const QString& game_version) {
    online->SetProgramId(program_id);
    using enum Lichii::LibraryPlatform;
    platform->setText(console == Switch2 ? tr("Switch 2") : tr("Switch 1"));
    platform->setVisible(console != All);
    if (seconds == 0) {
        playtime->setText(tr("Not played yet"));
    } else if (seconds >= 3600) {
        playtime->setText(tr("%1h %2m played").arg(seconds / 3600).arg(seconds / 60 % 60));
    } else {
        playtime->setText(tr("%1m played").arg(std::max<u64>(1, seconds / 60)));
    }
    playtime->show();
    version->setText(tr("Version %1").arg(game_version));
    version->setVisible(!game_version.isEmpty());
    play->show();
    menu->show();
    add->hide();
    has_game = true;
    UpdateDetails();
    SetTitle(name);
}

void Hero::SetEmpty(bool has_library, bool filtered) {
    online->SetProgramId(0);
    platform->hide();
    playtime->hide();
    version->hide();
    play->hide();
    menu->hide();
    add->setVisible(!has_library);
    has_game = false;
    UpdateDetails();
    SetTitle(!has_library ? tr("Add your games")
             : filtered   ? tr("No games found")
                          : tr("Select a game"));
}

void Hero::SetTitle(const QString& text) {
    title_text = text;
    UpdateTitle();
}

void Hero::UpdateTitle() {
    const QString elided =
        title->fontMetrics().elidedText(title_text, Qt::ElideRight, title->width());
    title->setText(elided);
    title->setToolTip(elided == title_text ? QString{} : title_text.toHtmlEscaped());
}

void Hero::SetFormFactor(BigPictureFormFactor factor, qreal next_scale) {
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

    grip->setVisible(!bp);
    setSizePolicy(QSizePolicy::Preferred,
                  phone ? QSizePolicy::Fixed : QSizePolicy::Ignored);
    setMaximumHeight(bp ? QWIDGETSIZE_MAX : MaximumHeight);

    auto* column = static_cast<QVBoxLayout*>(layout());
    // Big Picture bottom-anchors the game info stack so extra vertical space sits above it (Paper R10.03).
    column->setStretch(0, bp ? 1 : 0);
    column->setStretch(column->count() - 1, bp ? 0 : 1);

    const int title_px = tv ? qRound(72.0 * tv_scale) : phone ? 34 : tablet ? 44 : 42;
    title->setFont(DisplayFont(title_px));
    title->setFixedHeight(tv ? qRound(79.0 * tv_scale) : tablet ? 48 : phone ? 42 : 50);

    const int button_h = tv ? qRound(66.0 * tv_scale) : phone ? 48 : 44;
    const int action_px = tv ? qRound(21.0 * tv_scale) : bp ? 15 : 0;
    play->SetButtonHeight(button_h, action_px);
    play->SetExternalFocusRing(bp);
    play->SetTrailingGlyph(tv ? std::optional<ControllerGlyph>{ControllerGlyph::A} : std::nullopt);
    menu->SetDiameter(button_h);
    add->SetButtonHeight(button_h, action_px);
    buttons_row->setSpacing(tv ? qRound(15.0 * tv_scale) : 10);

    if (phone) {
        play->setMinimumWidth(0);
        play->setMaximumWidth(QWIDGETSIZE_MAX);
        play->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        buttons_row->setStretchFactor(play, 1);
    } else {
        play->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        buttons_row->setStretchFactor(play, 0);
        play->setFixedWidth(bp ? std::max(play->sizeHint().width(),
                                          tv ? qRound(181.0 * tv_scale) : 96)
                               : play->fontMetrics().horizontalAdvance(play->text()) + 67);
    }

    // In Big Picture, move Version next to Platform as a dark pill chip (Paper R10.01 / R10.03).
    buttons_row->removeWidget(version);
    metadata_row->removeWidget(version);
    if (bp) {
        metadata_row->insertWidget(1, version);
    } else {
        buttons_row->insertWidget(3, version);
    }

    const int chip_h = tv ? qRound(36.0 * tv_scale) : 24;
    const int chip_px = tv ? qRound(18.0 * tv_scale) : 12;
    const int chip_pad = tv ? qRound(15.0 * tv_scale) : 10;
    const int meta_px = tv ? qRound(21.0 * tv_scale) : phone ? 13 : 14;
    metadata_row->setSpacing(tv ? qRound(15.0 * tv_scale) : 10);
    playtime->setFont(Font(meta_px, bp ? 500 : 400));
    platform->setFont(Font(chip_px, 600));
    platform->setFixedHeight(chip_h);
    version->setFont(Font(bp ? chip_px : meta_px, bp ? 600 : 400));
    version->setFixedHeight(bp ? chip_h : QWIDGETSIZE_MAX);
    version->setAlignment(bp ? Qt::AlignCenter : (Qt::AlignVCenter | Qt::AlignLeft));
    if (bp) {
        platform->setStyleSheet(
            QStringLiteral("QLabel { color: %1; background: %2; border-radius: %3px; padding: 0 %4px; }")
                .arg(Color::OnAccent().name(QColor::HexArgb),
                     Color::Accent().name(QColor::HexArgb))
                .arg(chip_h / 2)
                .arg(chip_pad));
        version->setStyleSheet(
            QStringLiteral("QLabel { color: %1; background: rgba(255, 255, 255, 20); "
                           "border-radius: %2px; padding: 0 %3px; }")
                .arg(Color::Text().name(QColor::HexArgb))
                .arg(chip_h / 2)
                .arg(chip_pad));
    } else {
        platform->setStyleSheet({});
        version->setStyleSheet({});
    }

    const int side = tv ? qRound(96.0 * tv_scale) : phone ? 20 : tablet ? 48 : 40;
    const int bottom = tv ? qRound(30.0 * tv_scale) : tablet ? 20 : phone ? 16 : 0;
    const int gap = tv ? qRound(18.0 * tv_scale) : tablet ? 12 : phone ? 8 : 12;
    column->setContentsMargins(side, bp ? 8 : 8, side, bottom);
    column->setSpacing(gap);
    UpdateDetails();
    UpdateTitle();
    updateGeometry();
}

void Hero::UpdateDetails() {
    details->setVisible(has_game && (!compact || form_factor != BigPictureFormFactor::Desktop));
}

void Hero::paintEvent(QPaintEvent*) {
    if (form_factor == BigPictureFormFactor::Desktop || !HasKeyboardFocus(play)) {
        return;
    }
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    const QRectF pill = play->geometry();
    const qreal scale = pill.height() / 66.0;
    const auto surround = [&](qreal spread, QColor color) {
        const qreal radius = pill.height() / 2 + spread;
        painter.setBrush(color);
        painter.drawRoundedRect(pill.adjusted(-spread, -spread, spread, spread), radius, radius);
    };
    for (int i = 24; i > 0; --i) {
        surround((3 + i) * scale, Color::WithAlpha(Color::Accent(), 16 - i * 2 / 3));
    }
    surround(std::max(2.0, 3.0 * scale), Qt::white);
}

void Hero::resizeEvent(QResizeEvent* event) {
    constexpr int min_margin = 8;
    const bool bp = form_factor != BigPictureFormFactor::Desktop;
    const bool tv = form_factor == BigPictureFormFactor::TV;
    const bool tablet = form_factor == BigPictureFormFactor::Tablet;
    const bool phone = form_factor == BigPictureFormFactor::Phone;
    compact = !bp && height() < FullContent + min_margin;
    auto* column = static_cast<QVBoxLayout*>(layout());
    const int spacing = compact ? 8
                        : tv    ? qRound(18.0 * tv_scale)
                        : phone ? (height() < 220 ? 6 : 8)
                                : 12;
    const int bottom_margin = !bp    ? 0
                              : tv   ? qRound(30.0 * tv_scale)
                              : tablet ? 20
                              : (height() < 210 ? 8 : 16);
    const int top_margin =
        !bp ? std::clamp((height() - FullContent - min_margin) / 3, min_margin, 24) : 8;
    const int side = tv ? qRound(96.0 * tv_scale) : phone ? 20 : tablet ? 48 : 40;
    column->setContentsMargins(side, top_margin, side, bottom_margin);
    column->setSpacing(spacing);
    UpdateDetails();
    constexpr int grip_height = 10;
    grip->setGeometry(0, height() - grip_height, width(), grip_height);
    grip->raise();
    QWidget::resizeEvent(event);
    UpdateTitle();
}

} // namespace Spotlight
