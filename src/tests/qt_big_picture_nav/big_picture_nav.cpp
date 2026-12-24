// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <QApplication>
#include <QButtonGroup>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPainter>
#include <QPainterPath>
#include <QProgressDialog>
#include <QPushButton>
#include <QRandomGenerator>
#include <QScrollArea>
#include <QScrollBar>
#include <QScroller>
#include <QShortcut>
#include <QSignalSpy>
#include <QSlider>
#include <QStandardItemModel>
#include <QTableWidget>
#include <QTest>
#include <QTreeView>
#include <QVBoxLayout>

#include "lichii/configuration/shared_widget.h"
#include "lichii/game/game_card.h"
#include "lichii/game/game_grid.h"
#include "lichii/game/search_field.h"
#include "lichii/spotlight/banner_switch.h"
#include "lichii/spotlight/big_picture_boot.h"
#include "lichii/spotlight/big_picture_nav.h"
#include "lichii/spotlight/confirm.h"
#include "lichii/spotlight/hero.h"
#include "lichii/spotlight/ingame_menu.h"
#include "lichii/spotlight/library_header.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/nextendo_live.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/style.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/top_bar.h"
#include "lichii/spotlight/widgets.h"
#include "lichii/util/controller_navigation.h"
#include "lichii/util/sequence_dialog/sequence_dialog.h"

namespace ConfigurationShared {
Widget::~Widget() = default;
bool Widget::Valid() const {
    return false;
}
u32 Widget::SettingId() const {
    return 0;
}
} // namespace ConfigurationShared

namespace Spotlight {
NextendoLive::NextendoLive() = default;
NextendoLive& NextendoLive::Instance() {
    static NextendoLive offline;
    return offline;
}
NextendoGameLine::NextendoGameLine(QWidget* parent) : QWidget(parent) {
    hide();
}
void NextendoGameLine::SetProgramId(u64) {}
QSize NextendoGameLine::sizeHint() const {
    return {};
}
void NextendoGameLine::paintEvent(QPaintEvent*) {}
void NextendoGameChip::paintEvent(QPaintEvent*) {}
bool NextendoGameChip::eventFilter(QObject*, QEvent*) {
    return false;
}
QSize NextendoGameChip::sizeHint() const {
    return {};
}
QSize OnlineBadgeSize(u64) {
    return {};
}
void PaintOnlineBadge(QPainter&, const QRect&, u64) {}
QString OnlineBadgeToolTip(u64) {
    return {};
}
} // namespace Spotlight

namespace {
using namespace Spotlight;
using Factor = BigPictureFormFactor;
using NavAction = ControllerNavAction;
using namespace Qt::StringLiterals;

QAbstractButton* Button(QWidget& root, QStringView name) {
    for (auto* button : root.findChildren<QAbstractButton*>()) {
        if (button->isVisible() && (button->text() == name || button->accessibleName() == name)) {
            return button;
        }
    }
    return nullptr;
}

void Show(QWidget& window, QSize size) {
    window.resize(size);
    window.show();
    window.activateWindow();
    QApplication::processEvents();
}

QScrollArea* ScrollParent(QWidget* child) {
    for (auto* parent = child->parentWidget(); parent; parent = parent->parentWidget()) {
        if (auto* area = qobject_cast<QScrollArea*>(parent)) {
            return area;
        }
    }
    return nullptr;
}

bool InView(QWidget* control, QScrollArea* area) {
    auto* viewport = area->viewport();
    return viewport->rect().contains(QRect(control->mapTo(viewport, QPoint{}), control->size()));
}

const QStringList Titles{u"Starlight Drift"_s, u"Cobalt Hollow"_s, u"Solstice Runner"_s,
                         u"Terracotta Isle"_s, u"Prism Foundry"_s, u"Harbor Echo"_s,
                         u"Orchid Signal"_s,   u"Solar Atlas"_s,   u"Jade Passage"_s,
                         u"Indigo Lake"_s,     u"Night Circuit"_s, u"Coral Vista"_s};

void PaintScene(QPainter& painter, QSize size, int index, bool landscape) {
    const int hue = (238 + index * 143) % 360;
    const int w = size.width();
    const int h = size.height();
    const auto color = [hue](int offset, int saturation, int value) {
        return QColor::fromHsv((hue + offset) % 360, saturation, value);
    };
    painter.setRenderHint(QPainter::Antialiasing);
    QLinearGradient sky(0, 0, 0, h);
    sky.setStops({{0, color(0, 190, 76)}, {0.48, color(28, 132, 199)},
                  {0.75, color(80, 116, 246)}, {1, color(0, 200, 60)}});
    painter.fillRect(QRect(QPoint{}, size), sky);
    QRandomGenerator rng(16 + index);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(255, 255, 255, 175));
    for (int i = 0; i < w / 3; ++i) {
        const qreal r = 0.4 + rng.generateDouble() * h * 0.002;
        painter.drawEllipse(QPointF(rng.bounded(w), rng.bounded(h * 2 / 3)), r, r);
    }
    const QPointF center(w * (landscape ? 0.74 : 0.5), h * 0.39);
    const qreal radius = h * (0.16 + index % 3 * 0.025);
    QRadialGradient glow(center, radius * 2.2);
    glow.setColorAt(0, color(134, 85, 255));
    glow.setColorAt(1, Qt::transparent);
    painter.setBrush(glow);
    painter.drawEllipse(center, radius * 2.2, radius * 2.2);
    QLinearGradient planet(0, -radius, 0, radius);
    planet.setColorAt(0, color(154, 40, 255));
    planet.setColorAt(1, color(91, 153, 244));
    painter.save();
    painter.translate(center);
    QPainterPath shape;
    const QRectF disc(-radius, -radius, 2 * radius, 2 * radius);
    switch (index % 4) {
    case 0:
        shape.addEllipse(disc);
        break;
    case 1:
        shape.addEllipse(disc);
        shape.addEllipse(disc.translated(radius * 0.45, -radius * 0.24));
        break;
    case 2:
        for (int i = -5; i <= 5; ++i) {
            shape.addRect(-radius, radius * i / 5, 2 * radius, radius * 0.14);
        }
        {
            QPainterPath boundary;
            boundary.addEllipse(disc);
            shape = shape.intersected(boundary);
        }
        break;
    case 3:
        painter.rotate(45);
        shape.addRoundedRect(disc, radius * 0.1, radius * 0.1);
        shape.addRect(disc.adjusted(radius * 0.34, radius * 0.34, -radius * 0.34, -radius * 0.34));
        break;
    }
    painter.fillPath(shape, planet);
    if (index % 4 == 0) {
        painter.rotate(-24 + index * 7);
        painter.setBrush(Qt::NoBrush);
        painter.setPen(QPen(QColor(255, 252, 231, 200), h * 0.004));
        painter.drawEllipse(QPointF{}, radius * 1.72, radius * 0.26);
    }
    painter.restore();
    painter.setPen(Qt::NoPen);
    for (int layer = 0; layer < 5; ++layer) {
        QPolygonF ridge{{0.0, qreal(h)}};
        for (int x = 0; x <= w + h / 5; x += h / 5) {
            ridge << QPointF(x, h * (0.52 + layer * 0.088 + rng.generateDouble() * 0.17));
        }
        ridge << QPointF(w, h);
        painter.setBrush(color(32 - 7 * layer, 143 + 18 * layer, 142 - 27 * layer));
        painter.drawPolygon(ridge);
    }
}

QPixmap Cover(int index) {
    QPixmap image(320, 320);
    QPainter painter(&image);
    PaintScene(painter, image.size(), index, false);
    painter.setFont(DisplayFont(27));
    painter.setPen(Qt::white);
    painter.drawText(image.rect().adjusted(0, 0, 0, -31), Qt::AlignHCenter | Qt::AlignBottom,
                     Titles[index]);
    return image;
}

class Home final : public QWidget {
public:
    Home(QSize size, GameGrid::Mode mode) : grid(this, mode) {
        setObjectName(u"spotlightLauncher"_s);
        grid_action.setCheckable(true);
        grid_action.setChecked(true);
        for (int i = 0; i < Titles.size(); ++i) {
            auto* row = new QStandardItem(Titles[i]);
            row->setData(Cover(i), Qt::DecorationRole);
            row->setData(true, GameListItemPath::HasIconRole);
            model.appendRow(row);
        }
        grid.setModel(&model);
        hero.SetGame(Titles.first(), Lichii::LibraryPlatform::Switch2, 44760, 0, u"1.2.0"_s);
        header.SetCount(model.rowCount());
        root_column = new QVBoxLayout(this);
        root_column->setContentsMargins(0, 0, 0, 0);
        root_column->setSpacing(0);
        root_column->addWidget(&top);
        root_column->addWidget(&hero, 1);
        library_container = new QWidget(this);
        library_container->setStyleSheet(QStringLiteral("background: transparent;"));
        auto* library = new QGridLayout(library_container);
        library->setContentsMargins(0, 0, 0, 0);
        library->setSpacing(0);
        body->addWidget(&grid);
        library->addLayout(body, 0, 0);
        library->addWidget(&header, 0, 0, Qt::AlignTop);
        header.raise();
        root_column->addWidget(library_container, 1);
        footer = new QWidget(this);
        footer->setStyleSheet(QStringLiteral("background: transparent;"));
        footer_row = new QHBoxLayout(footer);
        footer_row->setContentsMargins(96, 0, 96, 0);
        footer_row->addStretch(1);
        cues.SetEmbedded(true);
        footer_row->addWidget(&cues, 0, Qt::AlignVCenter);
        footer->setVisible(false);
        root_column->addWidget(footer);
        nav.SetCueBar(&cues);
        nav.SetDefaultFocusTarget(&grid);

        trigger.setObjectName(u"spotlightBigPictureMenuTrigger"_s);
        trigger.setAccessibleName(u"Big Picture Menu"_s);
        trigger.setFocusPolicy(Qt::NoFocus);
        menu.setWindowFlags(Qt::Widget);
        menu.setObjectName(u"spotlightBigPictureMenu"_s);
        menu.hide();
        auto* menu_layout = new QVBoxLayout(&menu);
        menu_layout->addWidget(&platforms);
        auto* preferences = new PillButton(u"Settings"_s);
        auto* tools = new PillButton(u"Tools"_s);
        menu_layout->addWidget(preferences);
        menu_layout->addWidget(tools);
        const auto toggle_menu = [this] {
            if (menu.isVisible()) {
                menu.reject();
                return;
            }
            nav.PushFocusRestore();
            menu.adjustSize();
            menu.move(width() - menu.width() - 12, 12);
            menu.show();
            menu.raise();
            platforms.setFocus(Qt::TabFocusReason);
        };
        connect(&trigger, &QAbstractButton::clicked, this, toggle_menu);
        connect(&nav, &BigPictureNav::GuideRequested, this, toggle_menu);
        connect(&menu, &QDialog::finished, &nav, &BigPictureNav::RestoreFocus);
        connect(preferences, &QAbstractButton::clicked, &menu, &QDialog::accept);
        connect(preferences, &QAbstractButton::clicked, &settings, &QAction::trigger);
        connect(tools, &QAbstractButton::clicked, this,
                [this, tools] { more.popup(tools->mapToGlobal(tools->rect().bottomLeft())); });
        search_input.setObjectName(u"spotlightBigPictureSearchInput"_s);
        search_input.hide();
        connect(&nav, &BigPictureNav::OpenSearchRequested, this, [this] {
            if (top.isVisible()) {
                search->setFocus(Qt::TabFocusReason);
                search->selectAll();
                return;
            }
            search_input.show();
            search_input.raise();
            search_input.setFocus(Qt::TabFocusReason);
        });
        resize(size);
        SetMode(IsBigPictureActive());
        Show(*this, size);
        grid.setCurrentIndex(model.index(0, 0));
        grid.setFocus(Qt::TabFocusReason);
        QApplication::processEvents();
    }

    void SetMode(bool enabled) {
        SetBigPictureActive(enabled);
        const auto factor = FormFactorForSize(size());
        const qreal scale = factor == Factor::TV ? BigPictureTvScale(size()) : 1.0;
        top.setVisible(true);
        top.SetFormFactor(factor, scale);
        hero.SetFormFactor(factor, scale);
        header.SetFormFactor(factor, scale);
        grid.SetFormFactor(factor, scale);
        cues.SetScale(scale);
        cues.SetFormFactor(factor);
        const bool bp_carousel = enabled && factor != Factor::Phone && !grid.isWrapping();
        footer->setVisible(enabled && (factor == Factor::TV || factor == Factor::Tablet));
        if (factor == Factor::TV) {
            const int side = qRound(96.0 * scale);
            footer->setFixedHeight(qRound(84.0 * scale));
            footer_row->setContentsMargins(side, 0, side, 0);
        } else if (factor == Factor::Tablet) {
            footer->setFixedHeight(56);
            footer_row->setContentsMargins(48, 0, 48, 0);
        }
        trigger.setVisible(top.isHidden() &&
                           (factor == Factor::Phone || factor == Factor::Tablet));
        const int margin = factor == Factor::Phone ? 14 : 20;
        trigger.move(width() - trigger.width() - margin, margin);
        trigger.raise();
        menu.hide();
        search_input.hide();
        nav.SetEnabled(enabled);
        if (bp_carousel) {
            const int header_h = header.height();
            const int gap = factor == Factor::TV ? qRound(24.0 * scale) : 16;
            const int glow = grid.BigPictureCarouselGlowPad();
            const int tile = grid.BigPictureCarouselTileSize();
            const int bottom_pad = factor == Factor::TV ? qRound(16.0 * scale) : 14;
            body->setContentsMargins(0, std::max(0, header_h + gap - glow), 0, 0);
            library_container->setFixedHeight(header_h + gap + tile + bottom_pad);
            root_column->setStretchFactor(&hero, 1);
            root_column->setStretchFactor(library_container, 0);
            hero.setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Ignored);
            hero.setMinimumHeight(0);
            hero.setMaximumHeight(QWIDGETSIZE_MAX);
        } else if (enabled) {
            library_container->setMinimumHeight(0);
            library_container->setMaximumHeight(QWIDGETSIZE_MAX);
            body->setContentsMargins(0, header.height() + (factor == Factor::Phone ? 12 : 16), 0, 0);
            root_column->setStretchFactor(&hero, 0);
            root_column->setStretchFactor(library_container, 1);
            hero.setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
            hero.setFixedHeight(std::clamp(height() * 30 / 100, 196, 232));
        } else {
            library_container->setMinimumHeight(0);
            library_container->setMaximumHeight(QWIDGETSIZE_MAX);
            body->setContentsMargins(0, header.minimumHeight() - GameGrid::HeaderOverlap, 0, 0);
            root_column->setStretchFactor(&hero, 1);
            root_column->setStretchFactor(library_container, 1);
            hero.setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Ignored);
            hero.setMinimumHeight(0);
            const int budget = 186 + (height() - 800) * 45 / 100;
            hero.setMaximumHeight(std::clamp(std::min(width() / 4, budget), 180, 260));
        }
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.fillRect(rect(), Color::WindowBottom());
        const int h = hero.geometry().bottom() + height() / 5;
        PaintScene(painter, {width(), h}, 0, true);
        QLinearGradient shade(0, 0, width(), 0);
        shade.setStops({{0, Color::Scrim()}, {0.6, Color::WithAlpha(Color::Scrim(), 75)},
                        {1, Qt::transparent}});
        painter.fillRect(rect(), shade);
        QLinearGradient bottom(0, 0, 0, h);
        bottom.setStops({{0, Color::WithAlpha(Color::Scrim(), 156)}, {0.33, Qt::transparent},
                         {0.9, Color::WindowBottom()}});
        painter.fillRect(rect(), bottom);
    }

    QStandardItemModel model;
    QAction grid_action, list_action, settings;
    Menu multiplayer, add, more, artwork;
    GameListSearchField* search = new GameListSearchField;
    TopBar top{search, &multiplayer, &add, &settings, &more, this};
    Hero hero{this};
    QVBoxLayout* root_column = nullptr;
    LibraryHeader header{&grid_action, &list_action, &artwork, this};
    QWidget* library_container = nullptr;
    GameGrid grid;
    QVBoxLayout* body = new QVBoxLayout;
    QWidget* footer = nullptr;
    QHBoxLayout* footer_row = nullptr;
    BigPictureCueBar cues{this};
    CircleButton trigger{u"list"_s, 40, this};
    QLineEdit search_input{this};
    QDialog menu{this};
    SegmentedControl platforms{{u"All"_s, u"Switch 2"_s, u"Switch 1"_s},
                               SegmentedControl::Kind::Accent, 36, &menu};
    BigPictureNav nav{this};
};

class Preferences final : public QDialog {
public:
    explicit Preferences(QSize size) {
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->addWidget(&page);
        connect(&page, &SettingsPage::BackRequested, this, &QDialog::reject);
        const int general = page.AddCategory(u"General"_s, {}, u"gear-six"_s, Color::Info());
        const int graphics = page.AddCategory(u"Graphics"_s, {}, u"monitor"_s, Color::Purple());
        page.AddCategory(u"Audio"_s, {}, u"speaker-high"_s, Color::Success());
        page.AddCategory(u"Controls"_s, {}, u"game-controller"_s, Color::Warning());
        page.AddCategory(u"Network"_s, {}, u"users"_s, Color::Info());
        page.AddCategory(u"System"_s, {}, u"sliders-horizontal"_s, Color::Accent());
        const auto section = [&](QString title, QString icon,
                                 std::initializer_list<std::pair<QString, QString>> rows) {
            auto* group = page.AddSection(general, title);
            for (const auto& [label, description] : rows) {
                auto* toggle = new ToggleSwitch;
                toggle->setChecked(switches.size() % 3 != 1);
                SettingsPage::AddRow(group, label, description, icon, Color::Info(), toggle);
                switches.append(toggle);
            }
        };
        section(u"Library"_s, u"squares-four"_s,
                {{u"Show banner"_s, u"Display the selected game above your library."_s},
                 {u"Show game names"_s, u"Place titles below the artwork."_s},
                 {u"Show favorites"_s, u"Keep favorite games together."_s},
                 {u"Scan subfolders"_s, u"Include games in nested folders."_s}});
        section(u"Window"_s, u"monitor"_s,
                {{u"Start in fullscreen"_s, u"Use the whole display when a game starts."_s},
                 {u"Show fullscreen hint"_s, u"Show how to leave fullscreen."_s},
                 {u"Show menu bar"_s, u"Keep the desktop menus visible."_s},
                 {u"Show status bar"_s, u"Display performance information."_s}});
        section(u"Gameplay"_s, u"game-controller"_s,
                {{u"Pause in background"_s, u"Pause when another window is active."_s},
                 {u"Mute in background"_s, u"Silence audio while away."_s},
                 {u"Confirm before stopping"_s, u"Ask before ending a game."_s},
                 {u"Confirm before exit"_s, u"Ask before closing the window."_s}});
        SettingsPage::AddRow(page.AddSection(graphics, u"Display"_s), u"VSync"_s, {}, {},
                             Color::Info(), &vsync);
        page.SetCategory(general);
        Show(*this, size);
    }

    SettingsPage page{this, false};
    ToggleSwitch vsync;
    QList<ToggleSwitch*> switches;
};

class Session final : public QWidget {
public:
    Session() {
        actions.pause = new QAction(u"Resume"_s, this);
        actions.restart = new QAction(u"Restart"_s, this);
        actions.stop = new QAction(u"Stop"_s, this);
        actions.capture = new QAction(u"Capture"_s, this);
        actions.fullscreen = new QAction(u"Fullscreen"_s, this);
        actions.frame_gen = new QAction(u"Frame generation"_s, this);
        actions.effects = new QAction(u"Effects"_s, this);
        actions.turbo = new QAction(u"Turbo"_s, this);
        auto& controls = actions.controls;
        controls.settings = new QAction(u"Settings"_s, this);
        controls.decrease_volume = new QAction(this);
        controls.increase_volume = new QAction(this);
        controls.rescan = new QAction(u"Rescan controllers"_s, this);
        controls.performance_overlay = new QAction(u"Performance overlay"_s, this);
        controls.filter = new Menu(this);
        controls.frame_gen = new Menu(this);
        controls.accuracy = new Menu(this);
        controls.anti_aliasing = new Menu(this);
        menu = new InGameMenu(actions, this);
        menu->SetSummary({u"Vulkan"_s, u"1×"_s, u"Bilinear"_s, u"Off"_s, u"Normal"_s, u"FXAA"_s,
                          {}, 1, true});
        menu->SetVolume(75, false);
        menu->SetConsoleMode(true);
        Show(*this, {1920, 1080});
    }

    void Open() {
        menu->Open(this, QKeySequence(Qt::CTRL | Qt::Key_G), Cover(0), Titles.first(),
                   u"12h 26m played"_s, true);
        QApplication::processEvents();
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        PaintScene(painter, size(), 0, true);
    }

    InGameMenu::Actions actions{};
    InGameMenu* menu;
};

class BigPictureNavTest final : public QObject {
    Q_OBJECT

    static void CheckChrome(Home& home, bool desktop) {
        QVERIFY(home.top.isVisible());
        QVERIFY(home.search->isVisible());
        QVERIFY(home.top.BrandMarkRectIn(&home).isValid());
        QVERIFY(home.top.BrandWordmarkRectIn(&home).isValid());
        QVERIFY(!home.top.findChild<QAbstractButton*>(u"spotlightBigPictureToggle"_s));
        for (auto* button : home.top.findChildren<QAbstractButton*>()) {
            QVERIFY(!button->accessibleName().contains(u"Big Picture"_s));
        }
        for (const auto* name :
             {u"Multiplayer", u"Settings", u"Tools & help", u"Add or load games"}) {
            QVERIFY(Button(home.top, name) != nullptr);
        }
        if (!desktop) {
            for (const auto* win_btn :
                 {u"Minimize window", u"Maximize or restore window", u"Close window"}) {
                QVERIFY(Button(home.top, win_btn) == nullptr);
            }
        }
        QVERIFY(home.header.isVisible());
        QVERIFY(Button(home.header, u"Recently played") != nullptr);
        QVERIFY(Button(home.header, u"Artwork size") != nullptr);
        const bool phone = FormFactorForSize(home.size()) == Factor::Phone;
        QCOMPARE(Button(home.header, u"Grid view") != nullptr, !phone);
        QCOMPARE(Button(home.header, u"List view") != nullptr, !phone);
        const bool expect_cues = !desktop && !phone;
        QCOMPARE(home.cues.isVisible(), expect_cues);
        QVERIFY(!home.menu.isVisible());
        QVERIFY(!home.search_input.isVisible());
    }

private slots:
    void initTestCase() {
        LoadFonts();
        InstallMenuStyle(*qApp);
        SetLight(false);
        SetBackgroundTone(0);
        ApplyAppStyle(true);
        QFile file(QStringLiteral(":lichii/style.qss"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        qApp->setStyleSheet(ResolveStyleSheet(QString::fromUtf8(file.readAll())));
    }

    void init() {
        SetBigPictureActive(true);
    }

    void cleanup() {
        SetBigPictureActive(false);
    }

    void formFactors() {
        QCOMPARE(FormFactorForSize({1920, 1080}), Factor::TV);
        QCOMPARE(FormFactorForSize({2560, 1440}), Factor::TV);
        QCOMPARE(FormFactorForSize({1280, 720}), Factor::TV);
        QCOMPARE(FormFactorForSize({1194, 834}), Factor::Tablet);
        QCOMPARE(FormFactorForSize({834, 1194}), Factor::Tablet);
        QCOMPARE(FormFactorForSize({390, 844}), Factor::Phone);
        QCOMPARE(FormFactorForSize({430, 932}), Factor::Phone);
        QCOMPARE(FormFactorForSize({599, 844}), Factor::Phone);
        QCOMPARE(FormFactorForSize({600, 844}), Factor::Tablet);
        QCOMPARE(FormFactorForSize({1279, 720}), Factor::Tablet);
        QCOMPARE(FormFactorForSize({1280, 1280}), Factor::TV);
        QCOMPARE(FormFactorForSize({1280, 1281}), Factor::Tablet);
        SetBigPictureActive(false);
        QCOMPARE(FormFactorForSize({1920, 1080}), Factor::Desktop);
        QCOMPARE(FormFactorForSize({390, 844}), Factor::Desktop);
    }

    void desktop() {
        SetBigPictureActive(false);
        for (auto mode : {GameGrid::Mode::Grid, GameGrid::Mode::Carousel}) {
            Home home({1440, 900}, mode);
            CheckChrome(home, true);
            QVERIFY(!home.trigger.isVisible());
            QCOMPARE(home.top.height(), 64);
            QCOMPARE(home.top.BrandMarkRectIn(&home).size(), QSize(26, 26));
            QCOMPARE(home.top.BrandWordmarkPixelSize(), 18);
            QCOMPARE(home.header.height(), 48);
            QCOMPARE(home.header.layout()->contentsMargins(), QMargins(40, 0, 40, 14));
            QVERIFY(Button(home.header, u"Grid view"));
            auto* play = Button(home.hero, u"Play");
            QVERIFY(play);
            QCOMPARE(play->height(), 44);
            QCOMPARE(home.hero.layout()->contentsMargins().left(), 40);
            QVERIFY(!home.cues.isVisible());
            QCOMPARE(home.grid.isWrapping(), mode == GameGrid::Mode::Grid);
            QCOMPARE(home.grid.gridSize().width(), mode == GameGrid::Mode::Grid ? 220 : 268);
            QLabel* title = nullptr;
            for (auto* label : home.hero.findChildren<QLabel*>()) {
                if (label->text() == Titles.first()) {
                    title = label;
                }
            }
            QVERIFY(title);
            const QSize original_title = title->size();
            const auto original_header = home.header.layout()->contentsMargins();
            const auto original_grid = home.grid.gridSize();
            home.SetMode(true);
            QApplication::processEvents();
            CheckChrome(home, false);
            const qreal expected_scale = BigPictureTvScale({1440, 900});
            QCOMPARE(home.top.BrandWordmarkPixelSize(), qRound(27.0 * expected_scale));
            QCOMPARE(play->height(), qRound(66.0 * expected_scale));
            home.SetMode(false);
            QApplication::processEvents();
            CheckChrome(home, true);
            QCOMPARE(home.top.height(), 64);
            QCOMPARE(play->height(), 44);
            QCOMPARE(title->size(), original_title);
            QCOMPARE(home.header.layout()->contentsMargins(), original_header);
            QCOMPARE(home.grid.gridSize(), original_grid);
            home.resize(800, 800);
            QApplication::processEvents();
            CheckChrome(home, true);
            QCOMPARE(home.top.height(), 108);
            home.SetMode(true);
            QApplication::processEvents();
            CheckChrome(home, false);
            QCOMPARE(home.top.height(), 116);
            QVERIFY(!home.trigger.isVisible());
            home.SetMode(false);
            QApplication::processEvents();
            CheckChrome(home, true);
            QVERIFY(!home.trigger.isVisible());
            QCOMPARE(home.top.height(), 108);
        }
        Preferences prefs({1440, 900});
        auto* category = Button(prefs.page, u"General");
        QVERIFY(category && category->property("bigPictureCategoryButton").toBool());
        auto* cues = prefs.findChild<BigPictureCueBar*>();
        QVERIFY(cues && !cues->isVisible());
    }

    void desktopInGameMenu() {
        SetBigPictureActive(false);
        Session session;
        auto* exit = session.menu->findChild<QAbstractButton*>(u"spotlightInGameExitBigPicture"_s);
        QVERIFY(exit);
        for (bool enabled : {false, true, false}) {
            SetBigPictureActive(enabled);
            session.Open();
            QVERIFY(session.menu->isVisible());
            QCOMPARE(exit->isVisible(), enabled);
            session.menu->hide();
        }
    }

    void paper1080pAndScaledGeometry() {
        // Exact Paper R10.03 (a12XC) geometry check at 1920x1080.
        {
            Home home({1920, 1080}, GameGrid::Mode::Carousel);
            auto* card = qobject_cast<GameCard*>(home.grid.itemDelegate());
            QVERIFY(card);
            const QRect header_rect(home.header.mapTo(&home, QPoint(0, 0)), home.header.size());
            const QRect cell = home.grid.visualRect(home.model.index(0, 0));
            const QRect tile = card->CardRect(cell);
            const QPoint tile_in_home = home.grid.viewport()->mapTo(&home, tile.topLeft());
            QCOMPARE(home.top.height(), 120);
            QCOMPARE(header_rect.height(), 50);
            QCOMPARE(tile.size(), QSize(264, 264));
            // Exact 24 px gap from 50 px Library heading row to 264 px focused tile row.
            QCOMPARE(tile_in_home.y() - (header_rect.bottom() + 1), 24);
            QCOMPARE(tile_in_home.x(), 96);
            QCOMPARE(home.footer->height(), 84);
            QVERIFY(home.cues.isVisible());
            // Hero sits bottom-anchored right above Library; extra space sits above Play/Meta.
            auto* play = Button(home.hero, u"Play");
            QVERIFY(play);
            QCOMPARE(play->height(), 66);
            const int play_bottom = play->mapTo(&home, QPoint(0, play->height())).y();
            QVERIFY2(header_rect.top() - play_bottom <= 36 && header_rect.top() - play_bottom >= 24,
                     qPrintable(QStringLiteral("header.top=%1 play_bottom=%2")
                                    .arg(header_rect.top())
                                    .arg(play_bottom)));
            // TV Search font scales to Paper 21 px (not desktop 14 px).
            QCOMPARE(home.search->font().pixelSize(), 21);
            // Exact 30 px horizontal gaps between focused/resting and resting/resting tiles,
            // matching Paper R10.03 (x=96..359, 390..593, 624..827) and 7 full tiles in R10.01.
            const auto tile_in = [&](int row) {
                const QModelIndex idx = home.model.index(row, 0);
                const QRect r = card->CardRect(home.grid.visualRect(idx), idx);
                return QRect(home.grid.viewport()->mapTo(&home, r.topLeft()), r.size());
            };
            QCOMPARE(tile_in(0), QRect(96, 716, 264, 264));
            QCOMPARE(tile_in(1), QRect(390, 746, 204, 204));
            QCOMPARE(tile_in(2), QRect(624, 746, 204, 204));
            QCOMPARE(tile_in(1).left() - (tile_in(0).right() + 1), 30);
            QCOMPARE(tile_in(2).left() - (tile_in(1).right() + 1), 30);
            QVERIFY(tile_in(6).right() <= home.width() - 96);
            // Moving selection Right keeps exact 30 px gaps on both sides of the focused tile.
            QVERIFY(home.nav.HandleAction(NavAction::Right));
            QApplication::processEvents();
            QCOMPARE(home.grid.currentIndex(), home.model.index(1, 0));
            QCOMPARE(tile_in(0), QRect(96, 746, 204, 204));
            QCOMPARE(tile_in(1), QRect(330, 716, 264, 264));
            QCOMPARE(tile_in(2), QRect(624, 746, 204, 204));
            QCOMPARE(tile_in(1).left() - (tile_in(0).right() + 1), 30);
            QCOMPARE(tile_in(2).left() - (tile_in(1).right() + 1), 30);
            // Scrolling all the way to the last tile keeps it fully inside the viewport,
            // and returning to index 0 restores x=96.
            for (int i = 1; i < Titles.size() - 1; ++i) {
                QVERIFY(home.nav.HandleAction(NavAction::Right));
            }
            QApplication::processEvents();
            const QModelIndex last = home.model.index(Titles.size() - 1, 0);
            QCOMPARE(home.grid.currentIndex(), last);
            const QRect last_card = card->CardRect(home.grid.visualRect(last), last);
            QVERIFY(home.grid.horizontalScrollBar()->value() > 0);
            QVERIFY(home.grid.viewport()->rect().contains(last_card));
            for (int i = 0; i < Titles.size() - 1; ++i) {
                QVERIFY(home.nav.HandleAction(NavAction::Left));
            }
            QApplication::processEvents();
            QCOMPARE(home.grid.currentIndex(), home.model.index(0, 0));
            QCOMPARE(tile_in(0).left(), 96);
        }
        // Tablet landscape (1194x834) exact Paper R10.01 (a12FN) 20 px carousel gaps.
        {
            Home home({1194, 834}, GameGrid::Mode::Carousel);
            auto* card = qobject_cast<GameCard*>(home.grid.itemDelegate());
            QVERIFY(card);
            const auto tile_in = [&](int row) {
                const QModelIndex idx = home.model.index(row, 0);
                const QRect r = card->CardRect(home.grid.visualRect(idx), idx);
                return QRect(home.grid.viewport()->mapTo(&home, r.topLeft()), r.size());
            };
            QCOMPARE(tile_in(0).left(), 48);
            QCOMPARE(tile_in(0).size(), QSize(176, 176));
            QCOMPARE(tile_in(1).size(), QSize(136, 136));
            QCOMPARE(tile_in(1).left() - (tile_in(0).right() + 1), 20);
            QCOMPARE(tile_in(2).left() - (tile_in(1).right() + 1), 20);
        }
        // Proportional TV scaling at 2560x1440 (1.333x): no runaway gap between header and tiles.
        {
            Home home({2560, 1440}, GameGrid::Mode::Carousel);
            auto* card = qobject_cast<GameCard*>(home.grid.itemDelegate());
            QVERIFY(card);
            const QRect header_rect(home.header.mapTo(&home, QPoint(0, 0)), home.header.size());
            const auto tile_in = [&](int row) {
                const QModelIndex idx = home.model.index(row, 0);
                const QRect r = card->CardRect(home.grid.visualRect(idx), idx);
                return QRect(home.grid.viewport()->mapTo(&home, r.topLeft()), r.size());
            };
            const QRect tile = tile_in(0);
            const qreal s = BigPictureTvScale({2560, 1440});
            QCOMPARE(home.top.height(), qRound(120.0 * s));
            QCOMPARE(header_rect.height(), qRound(50.0 * s));
            QCOMPARE(tile.width(), qRound(264.0 * s));
            QCOMPARE(tile.y() - (header_rect.bottom() + 1), qRound(24.0 * s));
            QCOMPARE(tile_in(1).width(), qRound(204.0 * s));
            QCOMPARE(tile_in(1).left() - (tile.right() + 1), qRound(30.0 * s));
            QCOMPARE(tile_in(2).left() - (tile_in(1).right() + 1), qRound(30.0 * s));
            QCOMPARE(home.search->font().pixelSize(), qRound(21.0 * s));
        }
    }

    void bigPictureTopBarHome_data() {
        QTest::addColumn<QSize>("size");
        QTest::addColumn<int>("expected_top_height");
        QTest::newRow("TV") << QSize(1920, 1080) << 120;
        QTest::newRow("tablet-landscape") << QSize(1194, 834) << 116;
        QTest::newRow("tablet-portrait") << QSize(834, 1194) << 116;
        QTest::newRow("phone") << QSize(390, 844) << 104;
    }

    void bigPictureTopBarHome() {
        QFETCH(QSize, size);
        QFETCH(int, expected_top_height);
        Home home(size, GameGrid::Mode::Carousel);
        QCOMPARE(home.size(), size);
        CheckChrome(home, false);
        QCOMPARE(home.top.height(), expected_top_height);
        QVERIFY(!home.trigger.isVisible());
        QVERIFY(home.top.rect().contains(home.top.BrandMarkRectIn(&home.top)));
        QVERIFY(home.top.rect().contains(home.top.BrandWordmarkRectIn(&home.top)));
        auto* top_platforms = home.top.findChild<SegmentedControl*>();
        QVERIFY(top_platforms && top_platforms->isVisible());
        QVERIFY(home.top.rect().contains(top_platforms->geometry()));
        QVERIFY(home.top.rect().contains(home.search->geometry()));

        auto* card = qobject_cast<GameCard*>(home.grid.itemDelegate());
        QVERIFY(card);
        QPixmap icon(128, 128);
        icon.fill(Qt::green);
        const auto index = home.model.index(0, 0);
        home.model.setData(index, icon, Qt::DecorationRole);
        QStyleOptionViewItem option;
        option.rect = QRect(QPoint{}, home.grid.visualRect(index).size());
        const auto tile = card->CardRect(option.rect, index);
        const auto artwork_width = [&](QStyle::State state) {
            QImage image(tile.right() + 1, tile.bottom() + 1, QImage::Format_ARGB32_Premultiplied);
            image.fill(Qt::transparent);
            QPainter painter(&image);
            option.state = state;
            card->paint(&painter, option, index);
            painter.end();
            const auto* line =
                reinterpret_cast<const QRgb*>(image.constScanLine(tile.center().y()));
            return std::count(line, line + image.width(), qRgb(0, 255, 0));
        };
        const auto resting = artwork_width(QStyle::State_Enabled);
        const auto focused = artwork_width(QStyle::State_Enabled | QStyle::State_Selected |
                                           QStyle::State_HasFocus);
        QVERIFY(resting > 0);
        if (FormFactorForSize(size) == Factor::Phone) {
            QCOMPARE(focused, resting);
        } else {
            QVERIFY(focused > resting);
        }
    }

    void phoneHeroOnlineNoClipping() {
        for (const QSize size : {QSize(390, 844), QSize(390, 640)}) {
            Home home(size, GameGrid::Mode::Grid);
            auto* online = home.hero.findChild<NextendoGameLine*>();
            QVERIFY(online);
            online->show();
            home.hero.layout()->activate();
            QApplication::processEvents();
            auto* play = Button(home.hero, u"Play");
            auto* menu = Button(home.hero, u"Selected game actions");
            QVERIFY(play && menu);
            QVERIFY2(play->geometry().bottom() < home.hero.height(),
                     qPrintable(QStringLiteral("size=%1x%2 play.bottom=%3 hero.h=%4")
                                    .arg(size.width())
                                    .arg(size.height())
                                    .arg(play->geometry().bottom())
                                    .arg(home.hero.height())));
            QVERIFY(menu->geometry().bottom() < home.hero.height());
            QVERIFY(online->geometry().bottom() < play->geometry().top());
        }
    }

    void phoneGrid() {
        for (auto mode : {GameGrid::Mode::Grid, GameGrid::Mode::Carousel}) {
            Home home({390, 844}, mode);
            QCOMPARE(home.size(), QSize(390, 844));
            QVERIFY2(home.library_container->geometry().top() >= home.hero.geometry().bottom(),
                     qPrintable(QStringLiteral("top=%1,%2 hero=%3,%4 lib=%5,%6 hdr=%7,%8 grid=%9,%10")
                                    .arg(home.top.y()).arg(home.top.height())
                                    .arg(home.hero.y()).arg(home.hero.height())
                                    .arg(home.library_container->y()).arg(home.library_container->height())
                                    .arg(home.header.y()).arg(home.header.height())
                                    .arg(home.grid.y()).arg(home.grid.height())));
            QVERIFY(home.grid.isWrapping());
            QVERIFY(!home.cues.isVisible());
            auto* card = qobject_cast<GameCard*>(home.grid.itemDelegate());
            QVERIFY(card);
            const auto tile = [&](int row) {
                return card->CardRect(home.grid.visualRect(home.model.index(row, 0)));
            };
            QCOMPARE(tile(0).width(), tile(0).height());
            QCOMPARE(tile(0).top(), tile(2).top());
            QVERIFY(tile(2).right() < home.grid.viewport()->width());
            QVERIFY(tile(3).top() > tile(0).bottom());
            QCOMPARE(tile(3).left(), tile(0).left());
            QCOMPARE(home.grid.indexAt(tile(2).center()), home.model.index(2, 0));
            QCOMPARE(home.grid.indexAt(tile(2).topLeft() + QPoint(8, 8)), home.model.index(2, 0));
        }
    }

    void consoleFilters() {
        for (const QSize size : {QSize(390, 844), QSize(1194, 834), QSize(1920, 1080)}) {
            Home home(size, GameGrid::Mode::Carousel);
            QVERIFY(home.nav.HandleAction(NavAction::Guide));
            QVERIFY(home.menu.isVisible());
            auto* filters = home.menu.findChild<SegmentedControl*>();
            QVERIFY(filters && filters->isVisible());
            QVERIFY(filters->width() >= filters->sizeHint().width());
            QVERIFY(home.menu.rect().contains(filters->geometry()));
            QVERIFY(home.rect().contains(home.menu.geometry()));
            QVERIFY(!home.search_input.isVisible());
            filters->setFocus(Qt::TabFocusReason);
            QVERIFY(home.nav.HandleAction(NavAction::Right));
            QCOMPARE(filters->CurrentIndex(), 1);
            QVERIFY(home.nav.HandleAction(NavAction::Right));
            QCOMPARE(filters->CurrentIndex(), 2);
            QVERIFY(home.nav.HandleAction(NavAction::Left));
            QCOMPARE(filters->CurrentIndex(), 1);
        }
    }

    void responsiveSettings() {
        Preferences prefs({390, 844});
        auto* cues = prefs.findChild<BigPictureCueBar*>();
        QVERIFY(cues && !cues->isVisible());
        QVERIFY(prefs.switches.first()->isVisible());
        QVERIFY(!prefs.vsync.isVisible());
        QCOMPARE(prefs.size(), QSize(390, 844));
        auto* first = Button(prefs.page, u"General");
        auto* second = Button(prefs.page, u"Graphics");
        QVERIFY(qobject_cast<PillButton*>(first) && qobject_cast<PillButton*>(second));
        QVERIFY(first->isChecked());
        QVERIFY(second->x() > first->x());
        auto* area = ScrollParent(first);
        QVERIFY(area && area->horizontalScrollBar()->maximum() > 0);
        QVERIFY(InView(first, area));
        BigPictureNav nav(&prefs);
        nav.SetEnabled(true);
        first->setFocus(Qt::TabFocusReason);
        QVERIFY(nav.HandleAction(NavAction::Right));
        QCOMPARE(QApplication::focusWidget(), second);
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QVERIFY(second->isChecked() && !first->isChecked());
        QVERIFY(prefs.vsync.isVisible() && !prefs.switches.first()->isVisible());
        QApplication::processEvents();
        QCOMPARE(prefs.size(), QSize(390, 844));
        QVERIFY(first->isVisible() && second->isVisible());
        QVERIFY(nav.HandleAction(NavAction::Left));
        QCOMPARE(QApplication::focusWidget(), first);
        auto* last = Button(*area, u"System");
        QVERIFY(last && !InView(last, area));
        for (int i = 0; i < 5; ++i) {
            QVERIFY(nav.HandleAction(NavAction::Right));
        }
        QCOMPARE(QApplication::focusWidget(), last);
        QVERIFY(InView(last, area));
        prefs.resize(1400, 860);
        QApplication::processEvents();
        auto* general = Button(prefs.page, u"General");
        auto* graphics = Button(prefs.page, u"Graphics");
        QVERIFY(general && graphics && graphics->isChecked());
        QVERIFY(graphics->y() > general->y());
        QVERIFY(!second->isVisible());
        QVERIFY(cues->isVisible());
        prefs.resize(390, 844);
        QApplication::processEvents();
        QCOMPARE(prefs.size(), QSize(390, 844));
        QVERIFY(second->isVisible() && !graphics->isVisible());
        QVERIFY(second->isChecked());
        QVERIFY(nav.HandleAction(NavAction::PagePrev));
        QVERIFY(first->isChecked() && !prefs.vsync.isVisible());
        QVERIFY(InView(first, area));
        QVERIFY(nav.HandleAction(NavAction::PageNext));
        QVERIFY(second->isChecked() && prefs.vsync.isVisible());
        for (int i = 0; i < 4; ++i) {
            QVERIFY(nav.HandleAction(NavAction::PageNext));
        }
        QVERIFY(last->isChecked() && InView(last, area));
        QVERIFY(QScroller::hasScroller(area->viewport()));
    }

    void settingsNavigation() {
        QWidget host;
        BigPictureNav nav(&host);
        nav.SetEnabled(true);
        Preferences prefs({1400, 860});
        auto* general = Button(prefs.page, u"General");
        auto* graphics = Button(prefs.page, u"Graphics");
        QVERIFY(general && graphics);
        general->setFocus(Qt::TabFocusReason);
        QVERIFY(nav.HandleAction(NavAction::Down));
        QCOMPARE(QApplication::focusWidget(), graphics);
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QVERIFY(prefs.vsync.isVisible());
        QVERIFY(nav.HandleAction(NavAction::Up));
        QCOMPARE(QApplication::focusWidget(), general);
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QApplication::processEvents();
        QVERIFY(!prefs.vsync.isVisible());
        auto* first = prefs.switches.first();
        auto* last = prefs.switches.last();
        auto* area = ScrollParent(first);
        QVERIFY(area && !InView(last, area));
        QVERIFY(nav.HandleAction(NavAction::Right));
        if (prefs.page.ScopeButton()->hasFocus()) {
            QVERIFY(nav.HandleAction(NavAction::Right));
        }
        if (!first->hasFocus()) {
            QVERIFY(nav.HandleAction(NavAction::Down));
        }
        QCOMPARE(QApplication::focusWidget(), first);
        QSignalSpy toggled(first, &ToggleSwitch::toggled);
        const bool before = first->isChecked();
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QCOMPARE(first->isChecked(), !before);
        QCOMPARE(toggled.count(), 1);
        for (auto* toggle : prefs.switches.sliced(1)) {
            QVERIFY(nav.HandleAction(NavAction::Down));
            QCOMPARE(QApplication::focusWidget(), toggle);
            QVERIFY(InView(toggle, area));
        }
        QVERIFY(area->verticalScrollBar()->value() > 0);
        QVERIFY(nav.HandleAction(NavAction::Up));
        QCOMPARE(QApplication::focusWidget(), prefs.switches[prefs.switches.size() - 2]);
        QVERIFY(nav.HandleAction(NavAction::PageNext));
        QVERIFY(graphics->hasFocus() && graphics->isChecked() && prefs.vsync.isVisible());
        QVERIFY(nav.HandleAction(NavAction::PagePrev));
        QVERIFY(general->hasFocus() && general->isChecked() && first->isVisible());
        QSignalSpy closed(&prefs, &QDialog::finished);
        QVERIFY(nav.HandleAction(NavAction::Back));
        QCOMPARE(closed.count(), 1);
        QVERIFY(!prefs.isVisible());
    }

    void settingsValueRows() {
        QWidget host;
        BigPictureNav nav(&host);
        nav.SetEnabled(true);
        Preferences prefs({1400, 860});
        auto* category = Button(prefs.page, u"Graphics");
        QVERIFY(category);
        category->click();
        auto* choices = new QWidget;
        choices->setProperty("quickPresets", true);
        auto* row = new QHBoxLayout(choices);
        QList<QPushButton*> speeds;
        for (const auto& text : {u"Auto"_s, u"30"_s, u"60"_s, u"120"_s}) {
            auto* button = new QPushButton(text);
            button->setCheckable(true);
            button->setAutoExclusive(true);
            button->setFocusPolicy(Qt::StrongFocus);
            row->addWidget(button);
            speeds.append(button);
        }
        speeds[2]->setChecked(true);
        auto* slider = new QSlider(Qt::Horizontal);
        slider->setFocusPolicy(Qt::StrongFocus);
        slider->setRange(0, 100);
        slider->setValue(50);
        auto* segments = new SegmentedControl({u"One"_s, u"Two"_s, u"Three"_s});
        segments->SetCurrentIndex(1);
        auto* combo = new QComboBox;
        combo->addItems({u"First"_s, u"Second"_s, u"Third"_s});
        combo->setCurrentIndex(1);
        auto* group = prefs.page.AddSection(1, u"Values"_s);
        for (QWidget* control : std::initializer_list<QWidget*>{choices, slider, segments, combo}) {
            SettingsPage::AddRow(group, u"Value"_s, {}, {}, Color::Info(), control);
        }
        prefs.page.SetCategory(1);
        QApplication::processEvents();

        // One Left leaves any value for the open category without changing it; Right comes back.
        for (QWidget* control :
             std::initializer_list<QWidget*>{speeds[2], slider, segments, combo}) {
            control->setFocus(Qt::TabFocusReason);
            QVERIFY(nav.HandleAction(NavAction::Left));
            QCOMPARE(QApplication::focusWidget(), category);
            QVERIFY(nav.HandleAction(NavAction::Right));
            QCOMPARE(QApplication::focusWidget(), control);
            QVERIFY(nav.HandleAction(NavAction::Right));
            QCOMPARE(QApplication::focusWidget(), control);
        }
        QVERIFY(speeds[2]->isChecked());
        QCOMPARE(slider->value(), 50);
        QCOMPARE(segments->CurrentIndex(), 1);
        QCOMPARE(combo->currentIndex(), 1);
        QVERIFY(nav.HandleAction(NavAction::Down));
        QCOMPARE(QApplication::focusWidget(), combo);

        // Confirm opens a value for Left and Right.
        speeds[2]->setFocus(Qt::TabFocusReason);
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QVERIFY(nav.HandleAction(NavAction::Right));
        QCOMPARE(QApplication::focusWidget(), speeds[3]);
        QVERIFY(speeds[2]->isChecked());
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QVERIFY(speeds[3]->isChecked());
        QVERIFY(nav.HandleAction(NavAction::Left));
        QCOMPARE(QApplication::focusWidget(), category);

        slider->setFocus(Qt::TabFocusReason);
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QVERIFY(nav.HandleAction(NavAction::Right));
        const int value = slider->value();
        QVERIFY(value > 50);
        QVERIFY(nav.HandleAction(NavAction::Back));
        QVERIFY(prefs.isVisible());
        QVERIFY(nav.HandleAction(NavAction::Left));
        QCOMPARE(QApplication::focusWidget(), category);
        QCOMPARE(slider->value(), value);

        segments->setFocus(Qt::TabFocusReason);
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QVERIFY(nav.HandleAction(NavAction::Left));
        QCOMPARE(segments->CurrentIndex(), 0);
        QVERIFY(nav.HandleAction(NavAction::Down));
        QCOMPARE(QApplication::focusWidget(), combo);
        QVERIFY(nav.HandleAction(NavAction::Up));
        QCOMPARE(QApplication::focusWidget(), segments);
        QVERIFY(nav.HandleAction(NavAction::Left));
        QCOMPARE(QApplication::focusWidget(), category);
        QCOMPARE(segments->CurrentIndex(), 0);

        // Another category opens on the way in instead of leading back to the old page.
        QVERIFY(nav.HandleAction(NavAction::Up));
        QVERIFY(nav.HandleAction(NavAction::Right));
        QVERIFY(Button(prefs.page, u"General")->isChecked());
        QCOMPARE(QApplication::focusWidget(), prefs.switches.first());
    }

    void settingsRowInView_data() {
        QTest::addColumn<QSize>("size");
        QTest::newRow("TV") << QSize(1920, 1080);
        QTest::newRow("tablet") << QSize(1194, 834);
        QTest::newRow("phone") << QSize(390, 844);
    }

    void settingsRowInView() {
        QFETCH(QSize, size);
        QWidget host;
        BigPictureNav nav(&host);
        nav.SetEnabled(true);
        Preferences prefs(size);
        auto* area = ScrollParent(prefs.switches.first());
        QVERIFY(area && area->verticalScrollBar()->maximum() > 0);
        // The whole highlighted row stays clear of the edges, not only its control.
        const auto clear = [area](QWidget* control) {
            auto* row = control->parentWidget();
            while (row != nullptr && row->objectName() != u"settingsRow"_s) {
                row = row->parentWidget();
            }
            if (row == nullptr) {
                return false;
            }
            const auto* bar = area->verticalScrollBar();
            const int top = row->mapTo(area->viewport(), QPoint{}).y();
            const int below = area->viewport()->height() - top - row->height();
            return (top >= 32 || (bar->value() == bar->minimum() && top >= 0)) &&
                   (below >= 32 || (bar->value() == bar->maximum() && below >= 0));
        };
        prefs.switches.first()->setFocus(Qt::TabFocusReason);
        for (auto* toggle : prefs.switches.sliced(1)) {
            QVERIFY(nav.HandleAction(NavAction::Down));
            QCOMPARE(QApplication::focusWidget(), toggle);
            QVERIFY(clear(toggle));
        }
        for (int i = static_cast<int>(prefs.switches.size()) - 2; i >= 0; --i) {
            QVERIFY(nav.HandleAction(NavAction::Up));
            QCOMPARE(QApplication::focusWidget(), prefs.switches[i]);
            QVERIFY(clear(prefs.switches[i]));
        }
    }

    void shelfEnds() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        const int last = home.grid.model()->rowCount() - 1;
        for (const auto& [row, action] :
             {std::pair{0, NavAction::Left}, std::pair{last, NavAction::Right}}) {
            home.grid.setCurrentIndex(home.grid.model()->index(row, 0));
            home.grid.setFocus();
            QVERIFY(home.nav.HandleAction(action));
            QCOMPARE(QApplication::focusWidget(), &home.grid);
            QCOMPARE(home.grid.currentIndex().row(), row);
        }
        // Tiles run off the screen edges, and the last one stops at the page margin.
        auto* shelf = home.grid.viewport();
        QCOMPARE(shelf->mapTo(&home, QPoint{}).x(), 0);
        QCOMPARE(shelf->width(), home.width());
        auto* card = qobject_cast<GameCard*>(home.grid.itemDelegate());
        QVERIFY(card);
        const QModelIndex index = home.grid.currentIndex();
        QCOMPARE(card->CardRect(home.grid.visualRect(index), index).right() + 1, home.width() - 96);
    }

    void bannerSwitch() {
        struct Frame {
            QSize banner;
            bool box_art;
        };
        QList<Frame> shown;
        BannerSwitch banner([&shown](const QImage& image, const QPixmap&, bool box_art) {
            shown.append({image.size(), box_art});
        });
        const QImage first(32, 10, QImage::Format_RGB32);
        const QImage second(64, 20, QImage::Format_RGB32);
        const QPixmap icon(8, 8);

        // A banner that loads in time replaces the previous one directly.
        banner.Update(first, false, icon);
        banner.Update({}, true, icon);
        QCOMPARE(shown.size(), 1);
        banner.Update(second, false, icon);
        QTest::qWait(static_cast<int>(BannerSwitch::Hold.count()) + 100);
        QCOMPARE(shown.size(), 2);
        QCOMPARE(shown.last().banner, second.size());

        // A slow one waits on the game's colour, never on its box art.
        banner.Update({}, true, icon);
        QTRY_COMPARE(shown.size(), 3);
        QVERIFY(shown.last().banner.isEmpty() && !shown.last().box_art);
        banner.Update(first, false, icon);
        QCOMPARE(shown.last().banner, first.size());
        QVERIFY(!shown.last().box_art);

        // Only a game without a banner shows its box art.
        banner.Update({}, true, icon);
        banner.Update({}, false, icon);
        QCOMPARE(shown.size(), 5);
        QVERIFY(shown.last().banner.isEmpty() && shown.last().box_art);
    }

    void homeNavigation() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        auto& nav = home.nav;
        auto* play = Button(home.hero, u"Play");
        auto* actions = Button(home.hero, u"Selected game actions");
        QVERIFY(play && actions);
        play->setFocus(Qt::TabFocusReason);
        QSignalSpy launch(&home.hero, &Hero::PlayRequested);
        QSignalSpy more(&home.hero, &Hero::MenuRequested);
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QCOMPARE(launch.count(), 1);
        QVERIFY(nav.HandleAction(NavAction::Right));
        QCOMPARE(QApplication::focusWidget(), actions);
        QVERIFY(HasKeyboardFocus(actions));
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QCOMPARE(more.count(), 1);
        QVERIFY(nav.HandleAction(NavAction::Left));
        QCOMPARE(QApplication::focusWidget(), play);
        QVERIFY(nav.HandleAction(NavAction::Up));
        QVERIFY(home.top.isAncestorOf(QApplication::focusWidget()));
        auto* top_platforms = home.top.findChild<SegmentedControl*>();
        QVERIFY(top_platforms);
        top_platforms->setFocus(Qt::TabFocusReason);
        QCOMPARE(top_platforms->CurrentIndex(), 0);
        QVERIFY(nav.HandleAction(NavAction::Right));
        QCOMPARE(top_platforms->CurrentIndex(), 1);
        QVERIFY(nav.HandleAction(NavAction::Right));
        QCOMPARE(top_platforms->CurrentIndex(), 2);
        QVERIFY(nav.HandleAction(NavAction::Right));
        QCOMPARE(QApplication::focusWidget(), Button(home.top, u"Multiplayer"));
        QVERIFY(nav.HandleAction(NavAction::Right));
        QCOMPARE(QApplication::focusWidget(), home.search);
        QVERIFY(nav.HandleAction(NavAction::Right));
        QCOMPARE(QApplication::focusWidget(), Button(home.top, u"Add or load games"));
        QVERIFY(nav.HandleAction(NavAction::Right));
        QCOMPARE(QApplication::focusWidget(), Button(home.top, u"Settings"));
        QVERIFY(nav.HandleAction(NavAction::Right));
        QCOMPARE(QApplication::focusWidget(), Button(home.top, u"Tools & help"));
        QVERIFY(nav.HandleAction(NavAction::Down));
        QVERIFY(home.hero.isAncestorOf(QApplication::focusWidget()) ||
                home.header.isAncestorOf(QApplication::focusWidget()) || home.grid.hasFocus());
        play->setFocus(Qt::TabFocusReason);
        QVERIFY(nav.HandleAction(NavAction::Down));
        QVERIFY(home.grid.hasFocus());
        QVERIFY(nav.HandleAction(NavAction::Up));
        QVERIFY(home.hero.isAncestorOf(QApplication::focusWidget()));
        auto* before_menu = QApplication::focusWidget();
        QVERIFY(nav.HandleAction(NavAction::Guide));
        auto* settings = Button(home.menu, u"Settings");
        QVERIFY(settings);
        settings->setFocus(Qt::TabFocusReason);
        QSignalSpy opened(&home.settings, &QAction::triggered);
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QCOMPARE(opened.count(), 1);
        QVERIFY(!home.menu.isVisible());
        QCOMPARE(QApplication::focusWidget(), before_menu);
        QVERIFY(nav.HandleAction(NavAction::Back));
        QVERIFY(home.grid.hasFocus());
        QTest::keyClick(&home.grid, Qt::Key_Escape);
        QVERIFY(home.menu.isVisible());
        QTest::keyClick(QApplication::focusWidget(), Qt::Key_Escape);
        QVERIFY(!home.menu.isVisible());
        QVERIFY(home.grid.hasFocus());

        // Empty-library case: when the default game list is hidden, Escape still opens the Guide menu.
        home.grid.hide();
        play->setFocus(Qt::TabFocusReason);
        QTest::keyClick(play, Qt::Key_Escape);
        QVERIFY(home.menu.isVisible());
        QTest::keyClick(QApplication::focusWidget(), Qt::Key_Escape);
        QVERIFY(!home.menu.isVisible());
    }

    void libraryTiles() {
        for (const auto mode : {GameGrid::Mode::Carousel, GameGrid::Mode::Grid}) {
            const bool grid = mode == GameGrid::Mode::Grid;
            Home home(grid ? QSize(390, 844) : QSize(1920, 1080), mode);
            auto& nav = home.nav;
            auto* play = Button(home.hero, u"Play");
            QVERIFY(play);
            play->setFocus(Qt::TabFocusReason);
            QVERIFY(play->hasFocus());
            nav.FocusInitial();
            QVERIFY(home.grid.hasFocus());
            QCOMPARE(home.grid.currentIndex().row(), 0);
            QVERIFY(nav.HandleAction(NavAction::Right));
            QCOMPARE(home.grid.currentIndex().row(), 1);
            QVERIFY(nav.HandleAction(NavAction::Left));
            QCOMPARE(home.grid.currentIndex().row(), 0);
            if (grid) {
                QVERIFY(nav.HandleAction(NavAction::Down));
                QCOMPARE(home.grid.currentIndex().row(), 3);
                QVERIFY(nav.HandleAction(NavAction::Up));
                QCOMPARE(home.grid.currentIndex().row(), 0);
            }
            QSignalSpy activated(&home.grid, &GameGrid::activated);
            QVERIFY(nav.HandleAction(NavAction::Confirm));
            QCOMPARE(activated.count(), 1);
            QCOMPARE(activated.first().first().toModelIndex(), home.model.index(0, 0));
            QVERIFY(nav.HandleAction(NavAction::Up));
            QVERIFY(!home.grid.hasFocus());
        }
    }

    void popupMenu() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        auto& nav = home.nav;
        QVERIFY(nav.HandleAction(NavAction::Guide));
        auto* tools = Button(home.menu, u"Tools");
        QVERIFY(tools);
        auto* first = home.more.addAction(u"Tools"_s);
        home.more.addSeparator();
        home.more.addAction(u"Unavailable"_s)->setEnabled(false);
        auto* second = home.more.addAction(u"Help"_s);
        QSignalSpy selected(second, &QAction::triggered);
        tools->setFocus(Qt::TabFocusReason);
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QVERIFY(home.more.isVisible());
        if (!home.more.activeAction()) {
            QVERIFY(nav.HandleAction(NavAction::Down));
        }
        QCOMPARE(home.more.activeAction(), first);
        QVERIFY(nav.HandleAction(NavAction::Down));
        QCOMPARE(home.more.activeAction(), second);
        QVERIFY(nav.HandleAction(NavAction::Up));
        QCOMPARE(home.more.activeAction(), first);
        QVERIFY(nav.HandleAction(NavAction::Back));
        QVERIFY(!home.more.isVisible());
        QTRY_COMPARE(QApplication::focusWidget(), tools);
        QCOMPARE(selected.count(), 0);
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QVERIFY(home.more.isVisible());
        if (!home.more.activeAction()) {
            QVERIFY(nav.HandleAction(NavAction::Down));
        }
        QCOMPARE(home.more.activeAction(), first);
        QVERIFY(nav.HandleAction(NavAction::Down));
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QCOMPARE(selected.count(), 1);
        QVERIFY(!home.more.isVisible());
    }

    void menuExecReturnsSelection() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        QMenu menu(&home);
        auto* child = menu.addMenu(u"Options"_s);
        auto* choice = child->addAction(u"Apply"_s);
        QSignalSpy activated(choice, &QAction::triggered);
        QTimer::singleShot(0, &menu, [&] {
            home.nav.HandleAction(NavAction::Down);
            home.nav.HandleAction(NavAction::Confirm);
            home.nav.HandleAction(NavAction::Confirm);
        });
        QTimer::singleShot(1000, &menu, &QMenu::close);
        QCOMPARE(menu.exec(home.mapToGlobal(QPoint{50, 50})), choice);
        QCOMPARE(activated.count(), 1);
    }

    void movePastSubmenu() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        QMenu menu(&home);
        auto* first = menu.addAction(u"Play"_s);
        auto* child = menu.addMenu(u"Custom setup"_s);
        auto* play = child->addAction(u"Play with defaults"_s);
        auto* settings = menu.addAction(u"Game settings"_s);
        QSignalSpy launched(play, &QAction::triggered);
        QSignalSpy configured(settings, &QAction::triggered);
        menu.popup(home.mapToGlobal(QPoint{50, 50}));
        menu.setActiveAction(first);
        QVERIFY(home.nav.HandleAction(NavAction::Down));
        QCOMPARE(menu.activeAction(), child->menuAction());
        QTest::qWait(350);
        QVERIFY(!child->isVisible());
        QVERIFY(home.nav.HandleAction(NavAction::Confirm));
        QVERIFY(child->isVisible());
        QVERIFY(home.nav.HandleAction(NavAction::Back));
        QVERIFY(home.nav.HandleAction(NavAction::Down));
        QTest::qWait(350);
        QCOMPARE(menu.activeAction(), settings);
        QVERIFY(!child->isVisible());
        QVERIFY(home.nav.HandleAction(NavAction::Confirm));
        QCOMPARE(configured.count(), 1);
        QCOMPARE(launched.count(), 0);
    }

    void controllerProfileActions() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        QWidget row(&home);
        QHBoxLayout layout(&row);
        QPushButton create(u"New profile"_s);
        QPushButton save(u"Save profile"_s);
        QComboBox profiles;
        layout.addWidget(&create);
        layout.addWidget(&save);
        layout.addWidget(&profiles);
        row.show();
        profiles.setFocus();
        QVERIFY(home.nav.HandleAction(NavAction::Left));
        QCOMPARE(QApplication::focusWidget(), &save);
        QVERIFY(home.nav.HandleAction(NavAction::Left));
        QCOMPARE(QApplication::focusWidget(), &create);
        profiles.addItems({u"First"_s, u"Second"_s});
        profiles.setCurrentIndex(1);
        profiles.setFocus();
        QVERIFY(home.nav.HandleAction(NavAction::Left));
        QCOMPARE(QApplication::focusWidget(), &save);
        QCOMPARE(profiles.currentIndex(), 1);
    }

    void controllerTableRows() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        QTableWidget table(3, 2, &home);
        table.setSelectionBehavior(QAbstractItemView::SelectRows);
        table.setSelectionMode(QAbstractItemView::SingleSelection);
        table.show();
        table.setCurrentCell(0, 0);
        table.setFocus();
        QVERIFY(home.nav.HandleAction(NavAction::Right));
        QCOMPARE(table.currentColumn(), 1);
        QVERIFY(home.nav.HandleAction(NavAction::Down));
        QCOMPARE(table.currentRow(), 1);
        QCOMPARE(table.currentColumn(), 1);
        QCOMPARE(QApplication::focusWidget(), &table);
    }

    void controllerRoomTree() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        QTreeView tree(&home);
        QStandardItemModel model;
        auto* room = new QStandardItem(u"Room"_s);
        room->appendRow(new QStandardItem(u"Members"_s));
        model.appendRow(room);
        tree.setModel(&model);
        tree.show();
        tree.setCurrentIndex(room->index());
        tree.setFocus();
        QVERIFY(home.nav.HandleAction(NavAction::Right));
        QVERIFY(tree.isExpanded(room->index()));
        QVERIFY(home.nav.HandleAction(NavAction::Down));
        QCOMPARE(tree.currentIndex(), room->child(0)->index());
        QVERIFY(home.nav.HandleAction(NavAction::Up));
        QVERIFY(home.nav.HandleAction(NavAction::Left));
        QVERIFY(!tree.isExpanded(room->index()));
        QDialog prompt(&home);
        connect(&tree, &QTreeView::activated, &prompt, &QDialog::open);
        QVERIFY(home.nav.HandleAction(NavAction::Confirm));
        QTRY_VERIFY(prompt.isVisible());
        QVERIFY(home.nav.HandleAction(NavAction::Back));
        QTRY_COMPARE(QApplication::focusWidget(), &tree);
    }

    void progressBackRespectsCancellation() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        QProgressDialog progress(&home);
        progress.setWindowModality(Qt::ApplicationModal);
        progress.setCancelButton(nullptr);
        progress.show();
        QVERIFY(home.nav.HandleAction(NavAction::Back));
        QVERIFY(progress.isVisible());
        QVERIFY(!progress.wasCanceled());
        progress.setCancelButtonText(u"Cancel"_s);
        QSignalSpy canceled(&progress, &QProgressDialog::canceled);
        QCoreApplication::processEvents();
        QVERIFY(home.nav.HandleAction(NavAction::Back));
        QCOMPARE(canceled.count(), 1);
        QVERIFY(progress.wasCanceled());
    }

    void modStoreOwnsNestedFocus() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        QVERIFY(home.nav.HandleAction(NavAction::Guide));
        QDialog settings(&home);
        for (QWidget* host : {static_cast<QWidget*>(&home), static_cast<QWidget*>(&settings)}) {
            if (host == &settings) {
                settings.open();
            }
            QWidget store(host);
            store.setObjectName(u"spotlightModStore"_s);
            QPushButton card(u"Example"_s, &store);
            QSignalSpy selected(&card, &QPushButton::clicked);
            store.show();
            card.setFocus();
            QTRY_COMPARE(QApplication::focusWidget(), &card);
            QVERIFY(home.nav.HandleAction(NavAction::Confirm));
            QCOMPARE(selected.count(), 1);
        }
    }

    void comboPopup() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        QComboBox combo(&home);
        combo.addItems({u"First"_s, u"Second"_s});
        combo.show();
        combo.setFocus();
        QVERIFY(home.nav.HandleAction(NavAction::Confirm));
        QVERIFY(combo.view()->isVisible());
        QVERIFY(home.nav.HandleAction(NavAction::Down));
        QVERIFY(home.nav.HandleAction(NavAction::Confirm));
        QCOMPARE(combo.currentIndex(), 1);
        QVERIFY(!combo.view()->isVisible());
        QVERIFY(home.nav.HandleAction(NavAction::Confirm));
        QVERIFY(home.nav.HandleAction(NavAction::Up));
        QVERIFY(home.nav.HandleAction(NavAction::Back));
        QVERIFY(!combo.view()->isVisible());
        QCOMPARE(combo.currentIndex(), 1);
    }

    void overlayBackWithEscapeShortcut() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        QShortcut shortcut(QKeySequence(Qt::Key_Escape), &home.menu);
        QSignalSpy triggered(&shortcut, &QShortcut::activated);
        QVERIFY(home.nav.HandleAction(NavAction::Guide));
        QVERIFY(home.menu.isVisible());
        QVERIFY(home.nav.HandleAction(NavAction::Back));
        QVERIFY(!home.menu.isVisible());
        QCOMPARE(triggered.count(), 0);
    }

    void homeShortcuts() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        auto& nav = home.nav;
        nav.SetEnabled(false);
        QSignalSpy context(&nav, &BigPictureNav::ContextMenuRequested);
        QSignalSpy search(&nav, &BigPictureNav::OpenSearchRequested);
        QSignalSpy cycle(&nav, &BigPictureNav::CyclePlatformRequested);
        QSignalSpy settings(&nav, &BigPictureNav::OpenSettingsRequested);
        QSignalSpy exit(&nav, &BigPictureNav::ExitBigPictureRequested);
        QVERIFY(!nav.HandleAction(NavAction::Search));
        QCOMPARE(search.count(), 0);
        nav.SetEnabled(true);
        QVERIFY(nav.HandleAction(NavAction::ContextMenu));
        QCOMPARE(context.count(), 1);
        QVERIFY(nav.HandleAction(NavAction::Search));
        QCOMPARE(search.count(), 1);
        QCOMPARE(QApplication::focusWidget(), home.search);
        QVERIFY(home.top.isVisible());
        QVERIFY(home.cues.isVisible());
        QCOMPARE(home.cues.Cues().size(), 1);
        QCOMPARE(home.cues.Cues().first().glyph, ControllerGlyph::B);
        home.search->setText(u"Drift"_s);
        QVERIFY(nav.HandleAction(NavAction::Back));
        QVERIFY(home.search->text().isEmpty() && home.search->hasFocus());
        QVERIFY(nav.HandleAction(NavAction::Back));
        QVERIFY(home.grid.hasFocus());
        QVERIFY(nav.HandleAction(NavAction::PagePrev));
        QCOMPARE(cycle.count(), 1);
        QCOMPARE(cycle.takeFirst().first().toInt(), -1);
        QVERIFY(nav.HandleAction(NavAction::PageNext));
        QCOMPARE(cycle.count(), 1);
        QCOMPARE(cycle.takeFirst().first().toInt(), 1);
        QVERIFY(nav.HandleAction(NavAction::Settings));
        QCOMPARE(settings.count(), 1);
        QVERIFY(nav.HandleAction(NavAction::ExitBigPicture));
        QCOMPARE(exit.count(), 1);
    }

    void gameplayDoesNotStealInput() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        auto& nav = home.nav;
        nav.SetGameplayActiveCallback([&] { return !home.menu.isVisible(); });
        QVERIFY(nav.IsGameplayActive());
        QSignalSpy context(&nav, &BigPictureNav::ContextMenuRequested);
        QSignalSpy search(&nav, &BigPictureNav::OpenSearchRequested);
        QSignalSpy cycle(&nav, &BigPictureNav::CyclePlatformRequested);
        QSignalSpy settings(&nav, &BigPictureNav::OpenSettingsRequested);
        QSignalSpy exit(&nav, &BigPictureNav::ExitBigPictureRequested);
        auto* play = Button(home.hero, u"Play");
        QVERIFY(play);
        play->setFocus(Qt::TabFocusReason);
        QSignalSpy changes(qApp, &QApplication::focusChanged);
        QSignalSpy activated(&home.hero, &Hero::PlayRequested);
        QSignalSpy cues(&nav, &BigPictureNav::CuesChanged);
        for (const auto action : {NavAction::Up, NavAction::Down, NavAction::Left, NavAction::Right,
                                  NavAction::Confirm, NavAction::Back, NavAction::ContextMenu,
                                  NavAction::Search, NavAction::PagePrev, NavAction::PageNext,
                                  NavAction::Settings, NavAction::ExitBigPicture}) {
            QVERIFY(!nav.HandleAction(action));
            QCOMPARE(QApplication::focusWidget(), play);
        }
        QCOMPARE(changes.count(), 0);
        QCOMPARE(activated.count(), 0);
        QCOMPARE(cues.count(), 0);
        QCOMPARE(context.count(), 0);
        QCOMPARE(search.count(), 0);
        QCOMPARE(cycle.count(), 0);
        QCOMPARE(settings.count(), 0);
        QCOMPARE(exit.count(), 0);
    }

    void guideAndLiveGameplayGuard() {
        Session session;
        BigPictureNav nav(&session);
        nav.SetGameplayActiveCallback([&] { return !session.menu->isVisible(); });
        nav.SetEnabled(true);
        connect(&nav, &BigPictureNav::GuideRequested, &session, &Session::Open);
        QSignalSpy guide(&nav, &BigPictureNav::GuideRequested);
        QSignalSpy exit(session.menu, &InGameMenu::ExitBigPictureRequested);
        QSignalSpy dismissed(session.menu, &InGameMenu::Dismissed);
        auto* row = session.menu->findChild<QAbstractButton*>(u"spotlightInGameExitBigPicture"_s);
        QVERIFY(row);
        enum class Dismiss { Escape, OutsideClick, ExitButton };
        for (auto method : {Dismiss::Escape, Dismiss::OutsideClick, Dismiss::ExitButton}) {
            QVERIFY(nav.IsGameplayActive());
            QVERIFY(!nav.HandleAction(NavAction::Confirm));
            QVERIFY(nav.HandleAction(NavAction::Guide));
            QCOMPARE(guide.count(), 1);
            guide.clear();
            QVERIFY(!nav.IsGameplayActive());
            QVERIFY(row->isVisible());
            QCOMPARE(QApplication::focusWidget(), Button(*session.menu, u"Resume"));
            QVERIFY(nav.HandleAction(NavAction::Right));
            QCOMPARE(QApplication::focusWidget(), Button(*session.menu, u"Restart"));
            switch (method) {
            case Dismiss::Escape:
                QTest::keyClick(session.menu, Qt::Key_Escape);
                break;
            case Dismiss::OutsideClick:
                QTest::mouseClick(session.menu, Qt::LeftButton, Qt::NoModifier, {10, 10});
                break;
            case Dismiss::ExitButton:
                QTest::mouseClick(row, Qt::LeftButton);
                break;
            }
            QVERIFY(nav.IsGameplayActive());
            QVERIFY(!nav.HandleAction(NavAction::Right));
            QVERIFY(!session.menu->isVisible());
            QCOMPARE(dismissed.count(), 1);
            dismissed.clear();
            QCOMPARE(exit.count(), method == Dismiss::ExitButton ? 1 : 0);
        }
    }

    void presetChoices() {
        Home home({1194, 834}, GameGrid::Mode::Carousel);
        QDialog dialog(&home);
        auto* layout = new QHBoxLayout(&dialog);
        QButtonGroup choices;
        choices.setExclusive(false);
        PillButton first(u"1×"_s);
        PillButton second(u"2×"_s);
        PillButton more(u"More"_s);
        for (auto* button : {&first, &second}) {
            button->setCheckable(true);
            button->setFocusPolicy(Qt::StrongFocus);
            choices.addButton(button);
            layout->addWidget(button);
        }
        layout->addWidget(&more);
        first.setChecked(true);
        dialog.setModal(true);
        Show(dialog, {360, 100});
        first.setFocus(Qt::TabFocusReason);
        QVERIFY(home.nav.HandleAction(NavAction::Right));
        QCOMPARE(QApplication::focusWidget(), &second);
        QVERIFY(home.nav.HandleAction(NavAction::Confirm));
        QVERIFY(second.isChecked());
    }

    void controllerTextEntry() {
        Home home({1194, 834}, GameGrid::Mode::Carousel);
        auto& nav = home.nav;
        QVERIFY(nav.HandleAction(NavAction::Search));
        QCOMPARE(QApplication::focusWidget(), home.search);
        for (const bool save : {false, true}) {
            QVERIFY(nav.HandleAction(NavAction::Confirm));
            QTRY_VERIFY(QApplication::activeModalWidget());
            auto* keyboard = QApplication::activeModalWidget();
            QCOMPARE(keyboard->objectName(), u"spotlightControllerKeyboard"_s);
            QTRY_COMPARE(QApplication::focusWidget(), Button(*keyboard, u"q"));
            QVERIFY(nav.HandleAction(NavAction::Confirm));
            QVERIFY(home.search->text().isEmpty());
            if (save) {
                QVERIFY(nav.HandleAction(NavAction::Down));
                for (int step = 0; step < 11; ++step) {
                    QVERIFY(nav.HandleAction(NavAction::Right));
                }
                QCOMPARE(QApplication::focusWidget(), Button(*keyboard, u"OK"));
                QVERIFY(nav.HandleAction(NavAction::Confirm));
            } else {
                QVERIFY(nav.HandleAction(NavAction::Back));
            }
            QTRY_COMPARE(QApplication::focusWidget(), home.search);
            QCOMPARE(home.search->text(), save ? u"q"_s : QString{});
        }
    }

    void nestedMenuRestoresGuideBeforeLibrary() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        home.nav.FocusInitial();
        QVERIFY(home.grid.hasFocus());
        QVERIFY(home.nav.HandleAction(NavAction::Guide));
        auto* tools = Button(home.menu, u"Tools");
        QVERIFY(tools);
        tools->setFocus(Qt::TabFocusReason);
        home.nav.PushFocusRestore();
        home.nav.RestoreFocus();
        home.nav.RestoreFocus();
        QCOMPARE(QApplication::focusWidget(), tools);
        QVERIFY(home.nav.HandleAction(NavAction::Back));
        QTRY_VERIFY(home.grid.hasFocus());
    }

    void chooseKeyboardShortcut() {
        Home home({1194, 834}, GameGrid::Mode::Carousel);
        SequenceDialog dialog(&home, u"Toggle speed"_s);
        dialog.open();
        QTRY_COMPARE(QApplication::activeModalWidget(), &dialog);
        QTRY_VERIFY(qobject_cast<QComboBox*>(QApplication::focusWidget()));
        QVERIFY(dialog.GetSequence().isEmpty());
        QVERIFY(home.nav.HandleAction(NavAction::Right));
        QCOMPARE(dialog.GetSequence(), QKeySequence(Qt::Key_F1));
        QVERIFY(home.nav.HandleAction(NavAction::Down));
        QVERIFY(home.nav.HandleAction(NavAction::Confirm));
        QVERIFY(dialog.GetSequence()[0].keyboardModifiers() != Qt::NoModifier);
        QVERIFY(home.nav.HandleAction(NavAction::Back));
        QCOMPARE(dialog.result(), QDialog::Rejected);
    }

    void modalOwnsControllerNavigation() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        QDialog dialog(&home);
        dialog.setProperty("ownsControllerNavigation", true);
        auto* layout = new QVBoxLayout(&dialog);
        PillButton first(u"First"_s);
        PillButton second(u"Second"_s);
        layout->addWidget(&first);
        layout->addWidget(&second);
        dialog.setModal(true);
        Show(dialog, {320, 200});
        first.setFocus(Qt::TabFocusReason);
        QCOMPARE(QApplication::activeModalWidget(), &dialog);
        QSignalSpy guide(&home.nav, &BigPictureNav::GuideRequested);
        QSignalSpy clicked(&first, &QAbstractButton::clicked);
        for (auto action :
             {NavAction::Down, NavAction::Confirm, NavAction::Back, NavAction::Guide}) {
            QVERIFY(!home.nav.HandleAction(action));
            QVERIFY(first.hasFocus());
            QVERIFY(dialog.isVisible());
        }
        QCOMPARE(guide.count(), 0);
        QCOMPARE(clicked.count(), 0);
    }

    void bootEscapeGuard() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        BigPictureBootOverlay boot(&home);
        boot.setGeometry(home.rect());
        boot.SetChromelessLanding(true);
        boot.Start();
        QCOMPARE(boot.objectName(), u"spotlightBigPictureBoot"_s);
        QVERIFY(boot.isVisible() && boot.IsRunning());
        QVERIFY(boot.hasFocus());
        boot.clearFocus();
        QVERIFY(!QApplication::focusWidget());
        QSignalSpy focus(qApp, &QApplication::focusChanged);
        QSignalSpy guide(&home.nav, &BigPictureNav::GuideRequested);
        QSignalSpy skipped(&boot, &BigPictureBootOverlay::Skipped);
        QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QVERIFY(QApplication::sendEvent(qApp, &escape));
        QCOMPARE(skipped.count(), 1);
        QVERIFY(boot.IsFinished() && !boot.IsRunning() && boot.isHidden());
        QCOMPARE(focus.count(), 0);
        QCOMPARE(guide.count(), 0);
        QVERIFY(!QApplication::focusWidget());
    }

    void bootKeepsHomeCues() {
        Home home({1920, 1080}, GameGrid::Mode::Carousel);
        QSignalSpy cues(&home.nav, &BigPictureNav::CuesChanged);
        BigPictureBootOverlay boot(&home);
        boot.setGeometry(home.rect());
        boot.SetChromelessLanding(true);
        boot.Start();
        QVERIFY(boot.hasFocus());
        QApplication::processEvents();
        home.nav.RefreshCues();
        QCOMPARE(cues.count(), 0);
        boot.Skip();
    }

    void gameplayAndOverlay() {
        Session session;
        BigPictureNav nav(&session);
        nav.SetEnabled(true);
        nav.SetGameplayActive(true);
        session.Open();
        auto* resume = Button(*session.menu, u"Resume");
        auto* more = Button(*session.menu, u"More controls");
        QVERIFY(resume && more);
        QCOMPARE(QApplication::focusWidget(), resume);
        auto* bar = session.menu->findChild<BigPictureCueBar*>();
        QVERIFY(bar && bar->isVisible());
        QVERIFY(!nav.HandleAction(NavAction::Right));
        QCOMPARE(QApplication::focusWidget(), resume);
        nav.SetGameplayActive(false);
        QVERIFY(nav.HandleAction(NavAction::Right));
        QCOMPARE(QApplication::focusWidget(), Button(*session.menu, u"Restart"));
        QVERIFY(nav.HandleAction(NavAction::Left));
        QCOMPARE(QApplication::focusWidget(), resume);
        for (int i = 0; i < 10 && !more->hasFocus(); ++i) {
            QVERIFY(nav.HandleAction(NavAction::Down));
        }
        QCOMPARE(QApplication::focusWidget(), more);
        QSignalSpy dismissed(session.menu, &InGameMenu::Dismissed);
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        auto* back = Button(*session.menu, u"Back");
        QVERIFY(back && back->hasFocus());
        QVERIFY(!more->isVisible());
        QVERIFY(nav.HandleAction(NavAction::Back));
        QVERIFY(more->isVisible() && more->hasFocus());
        QCOMPARE(dismissed.count(), 0);
        QVERIFY(nav.HandleAction(NavAction::Back));
        QCOMPARE(dismissed.count(), 1);
        QVERIFY(!session.menu->isVisible());
    }

    void actionTextSurvivesFocus() {
        Home home({2560, 1440}, GameGrid::Mode::Carousel);
        for (const auto name : {u"Play", u"Multiplayer", u"Settings", u"Tools & help"}) {
            auto* button = Button(home, name);
            QVERIFY(button);
            button->setFocus(Qt::TabFocusReason);
            button->style()->unpolish(button);
            button->style()->polish(button);
            QCOMPARE(button->font().pixelSize(), 28);
            button->clearFocus();
            QCOMPARE(button->font().pixelSize(), 28);
        }
    }

    void guidePerformanceToggle() {
        Session session;
        auto* action = session.actions.controls.performance_overlay;
        action->setCheckable(true);
        BigPictureNav nav(&session);
        nav.SetEnabled(true);
        for (const auto size : {QSize(2560, 1440), QSize(1920, 1080), QSize(1194, 834),
                                QSize(700, 560), QSize(390, 844)}) {
            session.resize(size);
            for (const bool enable : {true, false}) {
                session.Open();
                auto* button = Button(*session.menu, u"Performance overlay");
                QVERIFY(button);
                auto* scroll = ScrollParent(button);
                QVERIFY(scroll && InView(button, scroll));
                QCOMPARE(button->isChecked(), !enable);
                QVERIFY(nav.HandleAction(NavAction::Down));
                QVERIFY(button->hasFocus());
                QCOMPARE(scroll->verticalScrollBar()->value(), 0);
                QVERIFY(nav.HandleAction(NavAction::Confirm));
                QCOMPARE(button->isChecked(), enable);
                QCOMPARE(action->isChecked(), enable);
                QVERIFY(nav.HandleAction(enable ? NavAction::Back : NavAction::Guide));
                QVERIFY(!session.menu->isVisible());
            }
        }
    }

    void compactGuideRoundTrip() {
        Session session;
        session.resize(700, 560);
        BigPictureNav nav(&session);
        nav.SetEnabled(true);
        session.Open();
        auto* resume = Button(*session.menu, u"Resume");
        auto* exit = session.menu->findChild<QAbstractButton*>(u"spotlightInGameExitBigPicture"_s);
        auto* cues = session.menu->findChild<BigPictureCueBar*>();
        QVERIFY(resume && exit && cues && cues->isVisible());
        auto* scroll = ScrollParent(resume);
        QVERIFY(scroll);
        QVERIFY(scroll->verticalScrollBar()->maximum() > 0);
        QVERIFY(cues->y() > scroll->mapTo(session.menu, scroll->rect().bottomLeft()).y());
        for (int i = 0; i < 12 && !exit->hasFocus(); ++i) {
            QVERIFY(nav.HandleAction(NavAction::Down));
            QVERIFY(InView(QApplication::focusWidget(), scroll));
        }
        QVERIFY(exit->hasFocus());
        for (int i = 0; i < 12 && scroll->verticalScrollBar()->value() != 0; ++i) {
            QVERIFY(nav.HandleAction(NavAction::Up));
            QVERIFY(InView(QApplication::focusWidget(), scroll));
        }
        QCOMPARE(scroll->verticalScrollBar()->value(), 0);
        for (int i = 0; i < 5 && !resume->hasFocus(); ++i) {
            nav.HandleAction(NavAction::Up);
            nav.HandleAction(NavAction::Left);
        }
        QVERIFY(resume->hasFocus());
        auto* more = Button(*session.menu, u"More controls");
        QVERIFY(more);
        for (int i = 0; i < 12 && !more->hasFocus(); ++i) {
            QVERIFY(nav.HandleAction(NavAction::Down));
        }
        QVERIFY(more->hasFocus());
        QVERIFY(nav.HandleAction(NavAction::Confirm));
        QVERIFY(nav.HandleAction(NavAction::Guide));
        QVERIFY(!session.menu->isVisible());
        session.Open();
        QVERIFY(resume->hasFocus());
        QCOMPARE(scroll->verticalScrollBar()->value(), 0);
        QVERIFY(nav.HandleAction(NavAction::Back));
        QVERIFY(!session.menu->isVisible());
    }

    void phoneConfirmation() {
        QWidget host;
        Show(host, {390, 844});
        ConfirmDialog dialog(&host, u"Stop game?"_s, u"Unsaved progress will be lost."_s,
                             u"Stop"_s, u"x"_s);
        dialog.open();
        QApplication::processEvents();
        QCOMPARE(dialog.size(), host.size());
        auto* cues = dialog.findChild<BigPictureCueBar*>();
        QVERIFY(cues && cues->isVisible());
        auto* card = cues->parentWidget();
        QCOMPARE(card->width(), 358);
        QVERIFY(dialog.rect().contains(card->geometry()));
        QVERIFY(card->rect().contains(cues->geometry()));
        QVERIFY(cues->width() >= cues->sizeHint().width());
        QCOMPARE(cues->Cues().size(), 3);
    }

    void renders() {
        const QString path = qEnvironmentVariable("LICHII_BP_RENDER_DIR");
        if (path.isEmpty() || qApp->devicePixelRatio() != 1) {
            return;
        }
        const QDir output(path);
        QVERIFY(output.mkpath(u"."_s));
        const auto save = [&](QWidget& window, QString name, QSize size, QWidget* overlay = nullptr) {
            QApplication::processEvents();
            QCOMPARE(window.size(), size);
            QImage image(size, QImage::Format_ARGB32_Premultiplied);
            image.fill(Color::Window());
            window.render(&image);
            if (overlay) {
                QCOMPARE(overlay->size(), size);
                overlay->render(&image, {}, {}, QWidget::DrawChildren);
            }
            const QString file = output.filePath(name + u".png"_s);
            QVERIFY2(image.save(file), qPrintable(file));
            QCOMPARE(QImage(file).size(), size);
        };
        const auto home = [&](QString name, QSize size, GameGrid::Mode mode) {
            Home view(size, mode);
            QVERIFY(view.grid.hasFocus());
            save(view, name, size);
        };
        home(u"bp-tv-home"_s, {1920, 1080}, GameGrid::Mode::Carousel);
        home(u"bp-tablet-home"_s, {1194, 834}, GameGrid::Mode::Carousel);
        home(u"bp-tablet-portrait-home"_s, {834, 1194}, GameGrid::Mode::Carousel);
        home(u"bp-phone-home"_s, {390, 844}, GameGrid::Mode::Grid);
        const auto settings = [&](QString name, QSize size) {
            Preferences prefs(size);
            prefs.switches.first()->setFocus(Qt::TabFocusReason);
            QVERIFY(prefs.switches.first()->hasFocus());
            save(prefs, name, size);
        };
        settings(u"bp-settings-tv"_s, {1920, 1080});
        settings(u"bp-settings-phone"_s, {390, 844});
        {
            Session session;
            session.Open();
            QTRY_VERIFY(session.menu->graphicsEffect() == nullptr);
            QCOMPARE(QApplication::focusWidget(), Button(*session.menu, u"Resume"));
            save(session, u"bp-ingame-menu"_s, {1920, 1080}, session.menu);
        }
        SetBigPictureActive(false);
        home(u"desktop-home"_s, {1280, 800}, GameGrid::Mode::Grid);
    }
};
} // namespace

QTEST_MAIN(BigPictureNavTest)
#include "big_picture_nav.moc"
