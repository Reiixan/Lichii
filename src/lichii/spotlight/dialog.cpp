// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <optional>

#include "lichii/spotlight/dialog.h"

#include <QApplication>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QEvent>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QProgressBar>
#include <QProgressDialog>
#include <QPushButton>
#include <QRadioButton>
#include <QScreen>
#include <QScrollArea>
#include <QStyle>
#include <QTimer>
#include <QWindow>

#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

#ifdef _WIN32
#include <QAbstractNativeEventFilter>
#include <QOperatingSystemVersion>
#include <qt_windows.h>
#endif

namespace Spotlight {

namespace {

constexpr char ChromeProperty[] = "spotlightChrome";
constexpr char SubtitleProperty[] = "spotlightSubtitle";
constexpr char TitleHiddenProperty[] = "spotlightTitleHidden";
constexpr char CloseHiddenProperty[] = "spotlightCloseHidden";
constexpr char IconProperty[] = "spotlightIcon";
constexpr char IconTintProperty[] = "spotlightIconTint";
constexpr char ToneProperty[] = "spotlightTone";
constexpr char ContentChromeProperty[] = "spotlightContentChrome";
constexpr char MessageChromeProperty[] = "spotlightMessageChrome";
constexpr char PictureWidthProperty[] = "spotlightPictureWidth";

// Room around the card for its shadow (Paper: 0 30 80 #000000a6), which falls down.
constexpr QMargins ShadowMargins{36, 20, 36, 52};
constexpr int ShadowBlur = 28;
constexpr int ShadowOffset = 18;
constexpr int Padding = 24;
constexpr int HeaderGap = 20;
constexpr int HeaderIconSize = 44;
constexpr int HeaderIconGap = 14;
constexpr int SubtitleGap = 4;
constexpr int CloseSize = 32;
constexpr int ButtonGap = 10;

// Message boxes: a 412 px card with the icon beside the title and text.
constexpr int MessageIconGap = 16;
constexpr int MessageTextWidth = 304;
constexpr int MessageWideTextWidth = 456;
constexpr int MessageTitleGap = 6;
constexpr int MessageButtonGap = 18;

// Progress dialogs: a 520 px card with the label and percentage over an 8 px bar.
constexpr int ProgressCardWidth = 520;
constexpr int ProgressRowGap = 10;
constexpr int ProgressBarHeight = 8;

struct DialogMetrics {
    explicit DialogMetrics(const QWidget* dialog) {
        const QWidget* host = dialog;
        while (host->parentWidget()) {
            host = host->parentWidget()->window();
        }
        if (host != dialog && host->isVisible() && !dialog->isFullScreen()) {
            area = host->geometry();
        } else {
            area = dialog->screen() ? dialog->screen()->geometry() : dialog->geometry();
        }
        factor = FormFactorForSize(area.size());
        scale = factor == BigPictureFormFactor::TV ? BigPictureTvScale(area.size()) : 1.0;
    }

    bool Phone() const {
        return factor == BigPictureFormFactor::Phone;
    }

    int Px(int tv, int tablet, int phone) const {
        return factor == BigPictureFormFactor::TV ? qRound(tv * scale) : Phone() ? phone : tablet;
    }

    int MessageWidth() const {
        return Px(760, 460, area.width());
    }

    int Inset() const {
        return Px(48, 28, 20);
    }

    QRect area;
    BigPictureFormFactor factor;
    qreal scale;
};

QPixmap PictureIcon(QStringView name, const QColor& tint, int size, qreal ratio, bool circle) {
    QPixmap tile(qRound(size * ratio), qRound(size * ratio));
    tile.setDevicePixelRatio(ratio);
    tile.fill(Qt::transparent);
    QPainter painter(&tile);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(Color::WithAlpha(tint, 0x24));
    const qreal radius = size * (circle ? 0.5 : 0.3);
    painter.drawRoundedRect(QRectF(0, 0, size, size), radius, radius);
    const int glyph = qRound(size * 0.53);
    const int offset = (size - glyph) / 2;
    painter.drawPixmap(offset, offset, IconPixmap(name, glyph, tint, ratio));
    return tile;
}

struct MessageLook {
    QString icon;
    QColor color;
    int fill_alpha = 0;
};

MessageLook LookOf(const QMessageBox* box) {
    if (box->property(ToneProperty).toString() == QStringLiteral("success")) {
        return {QStringLiteral("check-circle"), Color::Success(), 0x1f};
    }
    switch (box->icon()) {
    case QMessageBox::Information:
        return {QStringLiteral("info"), Color::Info(), 0x1f};
    case QMessageBox::Warning:
        return {QStringLiteral("warning-circle"), Color::Warning(), 0x1f};
    case QMessageBox::Critical:
        return {QStringLiteral("warning-circle"), Color::Destructive(), 0x1f};
    case QMessageBox::Question:
        return {QStringLiteral("question"), Color::Accent(), 0x24};
    case QMessageBox::NoIcon:
        break;
    }
    return {};
}

QPixmap MessageIcon(const MessageLook& look, qreal ratio) {
    QPixmap tile(qRound(HeaderIconSize * ratio), qRound(HeaderIconSize * ratio));
    tile.setDevicePixelRatio(ratio);
    tile.fill(Qt::transparent);
    QPainter painter(&tile);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    QColor fill = look.color;
    fill.setAlpha(look.fill_alpha);
    painter.setBrush(fill);
    painter.drawEllipse(QRectF(0, 0, HeaderIconSize, HeaderIconSize));
    painter.drawPixmap(11, 11, IconPixmap(look.icon, 22, look.color, ratio));
    return tile;
}

QPixmap HeaderIcon(const QString& name, const QColor& tint, qreal ratio) {
    QPixmap tile(qRound(HeaderIconSize * ratio), qRound(HeaderIconSize * ratio));
    tile.setDevicePixelRatio(ratio);
    tile.fill(Qt::transparent);
    QPainter painter(&tile);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(Color::Fill());
    painter.drawRoundedRect(QRectF(0, 0, HeaderIconSize, HeaderIconSize), Radius::Tile,
                            Radius::Tile);
    painter.drawPixmap(11, 11, IconPixmap(name, 22, tint, ratio));
    return tile;
}

// Dims the window under a modal dialog, as Paper draws every dialog.
class Scrim final : public QWidget {
public:
    explicit Scrim(QWidget* window) : QWidget(window) {
        setAttribute(Qt::WA_TransparentForMouseEvents);
        // The style sheet gives a plain QWidget the window background; the scrim only dims.
        ensurePolished();
        setAttribute(Qt::WA_StyledBackground, false);
        setGeometry(window->rect());
        window->installEventFilter(this);
        raise();
        show();
    }

protected:
    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::Resize) {
            setGeometry(parentWidget()->rect());
        }
        return false;
    }

    void paintEvent(QPaintEvent*) override {
        const auto color = Color::DialogScrim();
        QPainter(this).fillRect(rect(),
                                IsBigPictureActive() ? Color::WithAlpha(color, 0x99) : color);
    }
};

class DialogChrome final : public QObject {
public:
    DialogChrome(QDialog* dialog_, bool close_button)
        : QObject(dialog_), dialog(dialog_), box(qobject_cast<QMessageBox*>(dialog_)),
          progress(qobject_cast<QProgressDialog*>(dialog_)) {
        title = new QLabel(dialog);
        title->setObjectName(QStringLiteral("spotlightDialogTitle"));
        title->setFont(DisplayFont(box ? 20 : 22));
        title->setTextFormat(Qt::PlainText);
        title->setWordWrap(true);
        SetTextColor(title, Color::Text());
        subtitle = new QLabel(dialog);
        subtitle->setObjectName(QStringLiteral("spotlightDialogSubtitle"));
        subtitle->setFont(Font(14, 400));
        subtitle->setTextFormat(Qt::PlainText);
        subtitle->setWordWrap(true);
        SetTextColor(subtitle, Color::TextSecondary());
        icon = new QLabel(dialog);
        icon->setFixedSize(HeaderIconSize, HeaderIconSize);
        icon->hide();
        if (close_button) {
            close = new CircleButton(QStringLiteral("x"), CloseSize, dialog);
            close->setToolTip(QDialog::tr("Close"));
            close->setFocusPolicy(Qt::NoFocus);
            connect(close, &QAbstractButton::clicked, dialog, &QDialog::reject);
        }
        dialog->installEventFilter(this);
        Update();
    }

    ~DialogChrome() override {
        delete scrim;
    }

protected:
    bool eventFilter(QObject*, QEvent* event) override {
        switch (event->type()) {
        case QEvent::WindowTitleChange:
        case QEvent::DynamicPropertyChange:
            Update();
            return false;
        case QEvent::Show:
            if (!picture && IsBigPictureActive()) {
                picture.emplace(dialog);
                PreparePicture();
                shown = false;
            }
            if (box) {
                PrepareMessageBox();
            }
            PrepareButtons();
            PrepareProgress();
            Update();
            PlaceProgress();
            ShowScrim();
            if (!shown) {
                shown = true;
                keep_position = !picture && dialog->testAttribute(Qt::WA_Moved);
                if (picture) {
                    FitPicture();
                } else {
                    MakeRoomForChrome();
                }
            }
            Center();
            return false;
        case QEvent::Hide:
            delete scrim;
            if (managed_size) {
                RestorePicture();
            }
            return false;
        case QEvent::Resize:
            if (box) {
                FitMessageBox();
            } else {
                UpdateMargins();
            }
            Place();
            if (shown) {
                Center();
            }
            // QProgressDialog::resizeEvent would put its widgets back where its own layout has
            // them.
            return PlaceProgress();
        case QEvent::LayoutRequest:
            PlaceProgress();
            return false;
        case QEvent::Paint:
            Paint();
            return false;
        case QEvent::MouseButtonPress: {
            if (picture) {
                return false;
            }
            const auto* mouse = static_cast<QMouseEvent*>(event);
            if (mouse->button() == Qt::LeftButton && dialog->windowHandle()) {
                drag_origin = mouse->position().toPoint();
                drag_pending = true;
                manual_drag = false;
                return true;
            }
            return false;
        }
        case QEvent::MouseMove: {
            const auto* mouse = static_cast<QMouseEvent*>(event);
            if (manual_drag) {
                if (mouse->buttons() & Qt::LeftButton) {
                    dialog->move(mouse->globalPosition().toPoint() - manual_drag_offset);
                    return true;
                }
                manual_drag = false;
            }
            if (drag_pending && (mouse->buttons() & Qt::LeftButton) &&
                (mouse->position().toPoint() - drag_origin).manhattanLength() >=
                    QApplication::startDragDistance()) {
                drag_pending = false;
                keep_position = true;
                if (dialog->windowHandle()->startSystemMove()) {
                    return true;
                }
                const QString platform = QGuiApplication::platformName();
                const bool is_wayland = platform == QStringLiteral("wayland") ||
                                        platform == QStringLiteral("wayland-egl");
                if (!is_wayland && !dialog->isMaximized() && !dialog->isFullScreen()) {
                    manual_drag = true;
                    manual_drag_offset =
                        mouse->globalPosition().toPoint() - dialog->frameGeometry().topLeft();
                    return true;
                }
                return true;
            }
            return false;
        }
        case QEvent::MouseButtonRelease:
            if (static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
                drag_pending = false;
                manual_drag = false;
            }
            return false;
        default:
            return false;
        }
    }

private:
    bool Phone() const {
        return picture && picture->Phone();
    }

    bool IsMessage() const {
        return box || dialog->property(MessageChromeProperty).toBool();
    }

    bool ProgressPage() const {
        return Phone() && progress && progress->maximum() > progress->minimum();
    }

    QMargins Shadow() const {
        return Phone() ? QMargins{} : ShadowMargins;
    }

    int Inset() const {
        return picture ? picture->Inset() : Padding;
    }

    int HeaderTop() const {
        return Phone() && CloseShown() ? 66 : Inset();
    }

    QRect Card() const {
        return dialog->rect().marginsRemoved(Shadow());
    }

    QLabel* MessageLabel() const {
        return dialog->findChild<QLabel*>(QStringLiteral("qt_msgbox_label"),
                                          Qt::FindDirectChildrenOnly);
    }

    int TextLeft() const {
        return Card().left() + Inset() + (icon->isHidden() ? 0 : icon->width() + icon_gap);
    }

    int TextRight() const {
        return Card().right() + 1 - Inset() -
               (CloseShown() && !Phone() ? close->width() + icon_gap : 0);
    }

    int HeaderHeight() const {
        const int width = std::max(1, TextRight() - TextLeft());
        int height = title->isHidden() ? 0 : title->heightForWidth(width);
        if (!subtitle->isHidden()) {
            height += SubtitleGap + subtitle->heightForWidth(width);
        }
        if (!icon->isHidden()) {
            height = std::max(height, icon->height());
        }
        if (CloseShown() && !Phone()) {
            height = std::max(height, close->height());
        }
        return height;
    }

    bool CloseShown() const {
        return close && !dialog->property(CloseHiddenProperty).toBool();
    }

    void Update() {
        if (dialog->property(ContentChromeProperty).toBool()) {
            title->hide();
            subtitle->hide();
            icon->hide();
            dialog->setContentsMargins(Shadow());
            return;
        }
        title->setText(dialog->windowTitle());
        if (box) {
            title->setHidden(title->text().isEmpty());
            subtitle->hide();
            dialog->setContentsMargins(Shadow() +
                                       (Phone() ? QMargins(20, 28, 20, 40)
                                                : QMargins(Inset(), Inset(), Inset(), Inset())));
            Place();
            return;
        }
        title->setHidden(title->text().isEmpty() || dialog->property(TitleHiddenProperty).toBool());
        subtitle->setText(dialog->property(SubtitleProperty).toString());
        subtitle->setHidden(subtitle->text().isEmpty());
        const QString icon_name = dialog->property(IconProperty).toString();
        icon->setHidden(icon_name.isEmpty());
        if (close) {
            close->setHidden(!CloseShown() || back);
        }
        if (back) {
            back->setHidden(!CloseShown());
        }
        if (!icon_name.isEmpty()) {
            const auto tint = dialog->property(IconTintProperty).value<QColor>();
            const auto ratio = dialog->devicePixelRatioF();
            icon->setPixmap(picture ? PictureIcon(icon_name, tint, icon->width(), ratio, false)
                                    : HeaderIcon(icon_name, tint, ratio));
        }
        UpdateMargins();
        Place();
    }

    // The header grows when the title or subtitle wraps to another line at the dialog's width.
    void UpdateMargins() {
        if (dialog->property(ContentChromeProperty).toBool()) {
            return;
        }
        const int header = HeaderHeight();
        const int gap = picture ? picture->Px(22, 14, 14) : HeaderGap;
        const QMargins margins =
            Shadow() + QMargins(Inset(), HeaderTop() + header + (header ? gap : 0), Inset(),
                                Phone() ? 30 : Inset());
        if (dialog->contentsMargins() != margins) {
            dialog->setContentsMargins(margins);
        }
    }

    void Place() {
        if (dialog->property(ContentChromeProperty).toBool()) {
            return;
        }
        if (box) {
            PlaceMessageTitle();
            return;
        }
        const QRect card = Card();
        const int top = card.top() + HeaderTop();
        const int left = TextLeft();
        const int width = std::max(1, TextRight() - left);
        icon->move(card.left() + Inset(), top);
        const int title_height = title->heightForWidth(width);
        int y = top;
        if (!icon->isHidden() && subtitle->isHidden()) {
            y += std::max(0, icon->height() - title_height) / 2;
        }
        if (!title->isHidden()) {
            title->setGeometry(left, y, width, title_height);
            y += title_height + SubtitleGap;
        }
        subtitle->setGeometry(left, y, width, subtitle->heightForWidth(width));
        if (back) {
            back->move(Inset(), 12);
        } else if (close) {
            close->move(card.right() + 1 - Inset() - close->width(), top);
        }
    }

    void PlaceMessageTitle() {
        if (picture) {
            return;
        }
        const QLabel* label = MessageLabel();
        if (!label || title->isHidden()) {
            return;
        }
        const QRect text = label->geometry();
        title->setGeometry(text.left(), text.top(), text.width(),
                           title->heightForWidth(text.width()));
    }

    void Paint() {
        QPainter painter(dialog);
        painter.setRenderHint(QPainter::Antialiasing);
        const QRectF card = QRectF(Card()).adjusted(0.5, 0.5, -0.5, -0.5);
        const int radius = picture ? picture->Px(33, 22, 24) : Radius::Dialog;
        if (Phone()) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(Color::DialogSolid());
            if (IsMessage() || (progress && !ProgressPage())) {
                painter.drawRoundedRect(card.adjusted(-1, 0, 1, radius), radius, radius);
            } else {
                painter.drawRect(dialog->rect());
            }
            return;
        }
        painter.setPen(Qt::NoPen);
        QColor shadow = Color::Shadow();
        for (int step = ShadowBlur; step > 0; --step) {
            const qreal t = 1.0 - qreal(step) / ShadowBlur;
            shadow.setAlphaF(0.05f * float(t * t));
            painter.setBrush(shadow);
            const qreal grow = step;
            painter.drawRoundedRect(
                card.translated(0, ShadowOffset * t).adjusted(-grow, -grow, grow, grow),
                radius + grow, radius + grow);
        }
        painter.setPen(QPen(picture ? Color::WindowOutline() : Color::StrokeSubtle(), 1));
        painter.setBrush(Color::DialogSolid());
        painter.drawRoundedRect(card, radius, radius);
    }

    // Centres the card, shadow excluded, over the window the dialog belongs to: its parent's window
    // when that is shown, else the active window, else the screen. A dialog the user or its owner
    // placed keeps its position.
    void Center() {
        if (keep_position || dialog->windowState() != Qt::WindowNoState) {
            return;
        }
        if (picture) {
            const QRect card = Card();
            QRect area = picture->area;
            if (dialog->windowType() == Qt::ToolTip && dialog->parentWidget()) {
                const auto* parent = dialog->parentWidget()->window();
                area = QRect(parent->mapToGlobal(QPoint{}), parent->size());
            }
            dialog->move(Phone() ? area.bottomLeft() - card.bottomLeft()
                                 : area.center() - card.center());
            return;
        }
        QWidget* host = dialog->parentWidget() ? dialog->parentWidget()->window() : nullptr;
        if (!host || !host->isVisible()) {
            host = QApplication::activeWindow();
        }
        if (!host || host == dialog) {
            const auto windows = QApplication::topLevelWidgets();
            const auto main = std::find_if(windows.begin(), windows.end(), [this](QWidget* window) {
                return window != dialog && window->isVisible() && window->isWindow() &&
                       window->windowType() == Qt::Window;
            });
            host = main == windows.end() ? nullptr : *main;
        }
        const QScreen* screen = host && host != dialog ? host->screen() : dialog->screen();
        if (!screen) {
            return;
        }
        const QRect area = screen->availableGeometry();
        QRect over = area;
        if (host && host != dialog) {
            over = host->property(ChromeProperty).toBool()
                       ? host->geometry().marginsRemoved(ShadowMargins)
                       : host->frameGeometry();
        }
        const QRect card = Card();
        QPoint origin = over.center() - card.center();
        origin.setX(std::clamp(origin.x(), area.left() - card.left(),
                               std::max(area.left() - card.left(), area.right() - card.right())));
        origin.setY(std::clamp(origin.y(), area.top() - card.top(),
                               std::max(area.top() - card.top(), area.bottom() - card.bottom())));
        dialog->move(origin);
    }

    void ShowScrim() {
        QWidget* parent = dialog->parentWidget();
        if (scrim || !parent || !dialog->isModal()) {
            return;
        }
        QWidget* window = parent->window();
        if (window->property(ChromeProperty).toBool()) {
            return;
        }
        scrim = new Scrim(window);
        if (picture && !Phone() && box && box->button(QMessageBox::Yes) &&
            box->button(QMessageBox::No)) {
            auto* cues = new BigPictureCueBar(scrim);
            cues->SetFormFactor(picture->factor);
            cues->SetScale(picture->scale);
            cues->SetCues({{ControllerGlyph::A, QDialog::tr("Select")},
                           {ControllerGlyph::B, QDialog::tr("Cancel")}});
            const int height = picture->Px(84, 56, 0);
            cues->setGeometry(0, scrim->height() - height, scrim->width(), height);
        }
    }

    void PreparePicture() {
        const auto& metrics = *picture;
        managed_size = dialog->property(PictureWidthProperty).toInt() > 0;
        if (managed_size) {
            old_size = dialog->size();
            old_minimum = dialog->minimumSize();
            old_maximum = dialog->maximumSize();
            old_shown = shown;
            old_position = dialog->pos();
            old_moved = dialog->testAttribute(Qt::WA_Moved);
            old_resized = dialog->testAttribute(Qt::WA_Resized);
            old_keep_position = keep_position;
        }
        title->setFont(DisplayFont(metrics.Px(40, 26, 24)));
        subtitle->setFont(Font(metrics.Px(21, 14, 14), 400));
        icon_gap = metrics.Px(22, 14, 12);
        const int diameter = metrics.Px(60, 39, 36);
        icon->setFixedSize(diameter, diameter);
        if (close) {
            close->SetDiameter(metrics.Px(40, 32, 40));
            if (Phone()) {
                back = new QPushButton(Icon(u"caret-left", Color::Text(), 18), QDialog::tr("Back"),
                                       dialog);
                back->setAutoDefault(false);
                back->setFocusPolicy(Qt::NoFocus);
                back->setCursor(Qt::PointingHandCursor);
                back->setStyleSheet(QStringLiteral("QPushButton { background:transparent; "
                                                   "border:none; font:500 15px Lexend; "
                                                   "padding:0; min-height:40px; }"));
                back->adjustSize();
                connect(back, &QAbstractButton::clicked, dialog, &QDialog::reject);
            }
        }
        const auto choice_focus =
            QStringLiteral("QCheckBox:focus, QRadioButton:focus { background-color: %1; color: %2; "
                           "border-radius: 6px; }"
                           "QCheckBox::indicator:focus:unchecked { background-color: %2; "
                           "border-radius: 5px; }"
                           "QRadioButton::indicator:focus:unchecked { background-color: %2; "
                           "border-radius: 10px; }")
                .arg(CssColor(Color::Text()), CssColor(Color::Window()));
        if (managed_size) {
            if (dialog->findChild<QCheckBox*>() || dialog->findChild<QRadioButton*>()) {
                old_style = dialog->styleSheet();
                dialog->setStyleSheet(*old_style + choice_focus);
            }
            return;
        }
        const int action = metrics.Px(60, 40, IsMessage() ? 50 : 48);
        const int font = metrics.Px(21, 15, 15);
        const int body = metrics.Px(21, 14, 15);
        const int pad = metrics.Px(25, 17, 12);
        const auto css =
            QStringLiteral(
                "QDialogButtonBox QPushButton, QProgressDialog QPushButton {"
                "font-size:%1px; font-weight:600; min-height:%2px; max-height:%2px;"
                "padding:0 %3px; border-radius:%4px; border:3px solid transparent; }"
                "QDialogButtonBox QPushButton:focus, QProgressDialog QPushButton:focus {"
                "border-color:%5; }"
                "QMessageBox QLabel#qt_msgbox_label, QMessageBox QLabel#qt_msgbox_informativelabel,"
                "QInputDialog QLabel {font-size:%6px; color:%7; }"
                "QLineEdit, QComboBox, QAbstractSpinBox, QPlainTextEdit, QCheckBox, QRadioButton,"
                "QLabel[field=\"true\"], QPushButton[pill=\"true\"] {font-size:%8px;}"
                "QLineEdit[frame=\"true\"], QComboBox, QAbstractSpinBox, QPushButton[pill=\"true\"] "
                "{min-height:%9px;}")
                .arg(font)
                .arg(action - 6)
                .arg(pad - 3)
                .arg(action / 2)
                .arg(CssColor(Color::Text()))
                .arg(body)
                .arg(CssColor(Color::Ink(0xb8)))
                .arg(metrics.Px(19, 14, 14))
                .arg(metrics.Px(46, 34, 40));
        dialog->setStyleSheet(dialog->styleSheet() + css + choice_focus);
        if (qobject_cast<QInputDialog*>(dialog)) {
            title->setStyleSheet(QStringLiteral("font-size:%1px; color:%2;")
                                     .arg(metrics.Px(40, 26, 24))
                                     .arg(CssColor(Color::Text())));
        }
        if (box || progress) {
            return;
        }
        for (auto* label : dialog->findChildren<QLabel*>()) {
            if (label == title || label == subtitle || label->window() != dialog ||
                !label->pixmap().isNull()) {
                continue;
            }
            QFont font_face = label->font();
            const int px = font_face.pixelSize();
            if (px > 0 && px <= 22 && label->maximumHeight() == QWIDGETSIZE_MAX) {
                font_face.setPixelSize(
                    px >= 20 ? metrics.Px(40, 26, 24)
                             : metrics.Px(px * 3 / 2, std::max(13, px), std::max(14, px)));
                label->setFont(font_face);
            }
            if (Phone() && label->maximumHeight() == QWIDGETSIZE_MAX) {
                label->setWordWrap(true);
                label->setMinimumWidth(1);
            }
        }
        for (auto* button : dialog->findChildren<PillButton*>()) {
            if (button->window() == dialog) {
                button->SetButtonHeight(action, font);
                if (Phone() && IsMessage()) {
                    button->setMinimumWidth(0);
                    button->setMaximumWidth(QWIDGETSIZE_MAX);
                } else if (button->minimumWidth() == button->maximumWidth()) {
                    button->setFixedWidth(button->sizeHint().width());
                }
            }
        }
        if (Phone()) {
            for (auto* field : dialog->findChildren<QLineEdit*>()) {
                field->setMinimumWidth(1);
            }
            if (auto* row = dialog->findChild<QHBoxLayout*>(QStringLiteral("topRow"))) {
                row->setDirection(QBoxLayout::TopToBottom);
            }
        }
    }

    void RestorePicture() {
        picture.reset();
        managed_size = false;
        if (old_style) {
            dialog->setStyleSheet(*old_style);
            old_style.reset();
        }
        shown = old_shown;
        icon_gap = HeaderIconGap;
        icon->setFixedSize(HeaderIconSize, HeaderIconSize);
        title->setFont(DisplayFont(22));
        subtitle->setFont(Font(14, 400));
        if (close) {
            close->SetDiameter(CloseSize);
        }
        delete back;
        back = nullptr;
        Update();
        dialog->setMinimumSize(old_minimum);
        dialog->setMaximumSize(old_maximum);
        dialog->resize(old_size);
        dialog->move(old_position);
        dialog->setAttribute(Qt::WA_Moved, old_moved);
        dialog->setAttribute(Qt::WA_Resized, old_resized);
        keep_position = old_keep_position;
    }

    void WrapBody(QLayout* body) {
        QPointer<QWidget> focus = dialog->focusWidget();
        auto* footer = dialog->findChild<QDialogButtonBox*>(QString(), Qt::FindDirectChildrenOnly);
        if (footer && footer->isHidden()) {
            footer = nullptr;
        }
        auto* contents = new QWidget;
        contents->setLayout(body);
        if (!(body->expandingDirections() & Qt::Vertical)) {
            body->setAlignment(Qt::AlignTop);
        }
        body->setSizeConstraint(QLayout::SetMinimumSize);
        auto* scroll = new QScrollArea(dialog);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidgetResizable(true);
        scroll->setFocusPolicy(Qt::NoFocus);
        scroll->setWidget(contents);
        auto* shell = new QVBoxLayout(dialog);
        shell->setContentsMargins(0, 0, 0, 0);
        shell->setSpacing(picture->Px(22, 14, 14));
        shell->addWidget(scroll, 1);
        if (footer) {
            for (auto* layout : contents->findChildren<QLayout*>()) {
                if (layout->indexOf(footer) >= 0) {
                    layout->removeWidget(footer);
                    break;
                }
            }
            shell->addWidget(footer);
            if (Phone()) {
                auto* row = qobject_cast<QBoxLayout*>(footer->layout());
                if (row) {
                    footer->setMinimumWidth(0);
                    const int available = dialog->contentsRect().width();
                    const bool stack = row->minimumSize().width() > available;
                    if (stack) {
                        row->setDirection(QBoxLayout::TopToBottom);
                    }
                    const int count = std::max(1, static_cast<int>(footer->buttons().size()));
                    const int width =
                        stack ? available : (available - ButtonGap * (count - 1)) / count;
                    for (auto* button : footer->buttons()) {
                        button->setFixedWidth(width);
                    }
                }
            }
            footer->show();
        }
        scroll->show();
        if (focus) {
            focus->setFocus(Qt::TabFocusReason);
        }
    }

    void FitPicture() {
        if (box) {
            FitMessageBox();
            return;
        }
        if (progress) {
            PlaceProgress();
            return;
        }
        const auto& metrics = *picture;
        auto* layout = dialog->layout();
        const int outer_width = dialog->width() - ShadowMargins.left() - ShadowMargins.right();
        const int desktop_width = std::clamp(outer_width, 460, 900);
        int width = metrics.Px(std::min(1400, desktop_width * 5 / 3),
                               std::min(860, desktop_width + 20), metrics.area.width());
        if (managed_size) {
            width = dialog->property(PictureWidthProperty).toInt();
        } else if (IsMessage()) {
            width = metrics.MessageWidth();
        } else if (qobject_cast<QInputDialog*>(dialog)) {
            width = metrics.Px(700, 420, metrics.area.width());
        }
        const int limit = metrics.area.height() - metrics.Px(72, 48, 0);
        const int card_width =
            Phone() ? metrics.area.width() : std::min(width, metrics.area.width() - 48);
        const int full_width = card_width + Shadow().left() + Shadow().right();
        if (layout && !managed_size) {
            layout->setSizeConstraint(QLayout::SetNoConstraint);
            layout->setSpacing(IsMessage() ? metrics.Px(18, 11, 14) : metrics.Px(22, 14, 14));
            if (dialog->property(ContentChromeProperty).toBool()) {
                layout->setContentsMargins(Phone() && IsMessage()
                                               ? QMargins(20, 28, 20, 40)
                                               : QMargins(Inset(), Inset(), Inset(), Inset()));
            }
        }
        dialog->setFixedWidth(full_width);
        UpdateMargins();
        const int full_limit = limit + Shadow().top() + Shadow().bottom();
        if (layout) {
            layout->activate();
        }
        int height = dialog->sizeHint().height();
        if (dialog->hasHeightForWidth()) {
            height = dialog->heightForWidth(full_width);
        }
        if (layout && !managed_size &&
            ((Phone() && !IsMessage()) || height > full_limit ||
             layout->totalMinimumSize().width() > full_width)) {
            WrapBody(layout);
            dialog->setFixedWidth(full_width);
        }
        dialog->setMinimumHeight(0);
        dialog->setMaximumHeight(full_limit);
        dialog->resize(full_width,
                       Phone() && !IsMessage() ? full_limit : std::min(full_limit, height));
        Place();
    }

    // setupUi sizes a dialog from its form, which was drawn without the card around it, so a dialog
    // given a size grows by the card's margins, then to what its layout asks for, within the
    // screen.
    void MakeRoomForChrome() {
        if (box) {
            return;
        }
        // The minimum and Qt's size before show used the header margins of the unsized dialog, so a
        // dialog nothing resized starts from its size hint rather than from that size.
        if (dialog->layout()) {
            dialog->layout()->activate();
        }
        QSize given;
        if (dialog->testAttribute(Qt::WA_Resized)) {
            given = dialog->size();
            const QMargins margins = dialog->contentsMargins();
            const QSize minimum = dialog->minimumSize();
            if (given.width() > minimum.width()) {
                given.rwidth() += margins.left() + margins.right();
            }
            if (given.height() > minimum.height()) {
                given.rheight() += margins.top() + margins.bottom();
            }
        }
        QSize available(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
        if (const QScreen* screen = dialog->screen()) {
            available = screen->availableGeometry().size();
        }
        // The header wraps at the final width, so settle the width and the header's margin first.
        const int width = std::min({std::max(given.width(), dialog->sizeHint().width()),
                                    dialog->maximumWidth(), available.width()});
        dialog->resize(width, dialog->height());
        UpdateMargins();
        if (dialog->layout()) {
            dialog->layout()->activate();
        }
        int height = std::max(given.height(), dialog->sizeHint().height());
        // sizeHint ignores word-wrapped labels, which need more height at the final width.
        if (dialog->hasHeightForWidth()) {
            height = std::max(height, dialog->heightForWidth(width));
        }
        height = std::min({height, dialog->maximumHeight(), available.height()});
        dialog->resize(QSize(width, height).expandedTo(dialog->minimumSizeHint()));
    }

    // Runs before QMessageBox::showEvent, which sizes the box from its layout.
    void PrepareMessageBox() {
        MessageLook look = LookOf(box);
        if (picture) {
            if (box->defaultButton() && box->defaultButton() == box->button(QMessageBox::No) &&
                box->button(QMessageBox::Yes)) {
                look = {QStringLiteral("trash"), Color::Destructive()};
            }
            if (!look.icon.isEmpty()) {
                box->setIconPixmap(PictureIcon(look.icon, look.color, picture->Px(64, 42, 38),
                                               box->devicePixelRatioF(), true));
            }
            if (!shown) {
                ArrangePictureMessage();
            }
            return;
        }
        if (!look.icon.isEmpty()) {
            box->setIconPixmap(MessageIcon(look, box->devicePixelRatioF()));
        }
        ApplyMessageSpacing();
    }

    void ArrangePictureMessage() {
        auto* grid = qobject_cast<QGridLayout*>(box->layout());
        if (!grid || !MessageLabel()) {
            return;
        }
        const int width = picture->MessageWidth() - Inset() * 2;
        auto* badge = box->findChild<QLabel*>(QStringLiteral("qt_msgboxex_icon_label"));
        auto* extra = box->findChild<QLabel*>(QStringLiteral("qt_msgbox_informativelabel"));
        auto* buttons = box->findChild<QDialogButtonBox*>();
        grid->setContentsMargins(0, 0, 0, 0);
        grid->setSpacing(picture->Px(18, 11, 14));
        QList<QWidget*> rows{badge, title, MessageLabel(), extra, box->checkBox(), buttons};
        while (auto* item = grid->takeAt(0)) {
            if (auto* widget = item->widget(); widget && !rows.contains(widget)) {
                rows.append(widget);
            }
            delete item;
        }
        int row = 0;
        for (auto* widget : rows) {
            if (!widget) {
                continue;
            }
            widget->setContentsMargins(0, 0, 0, 0);
            if (auto* label = qobject_cast<QLabel*>(widget); label && label != badge) {
                label->setWordWrap(true);
                label->setFixedWidth(width);
                label->setMinimumHeight(label == title ? picture->Px(48, 31, 29)
                                                       : picture->Px(30, 20, 22));
            }
            grid->addWidget(widget, row++, 0, 1, -1,
                            widget == badge ? Qt::AlignLeft : Qt::Alignment{});
        }
        if (buttons) {
            if (auto* layout = qobject_cast<QBoxLayout*>(buttons->layout())) {
                if (Phone()) {
                    layout->setDirection(QBoxLayout::BottomToTop);
                }
                if (auto* no = box->button(QMessageBox::No);
                    no && no == box->defaultButton() && box->button(QMessageBox::Yes)) {
                    no->setStyleSheet(
                        QStringLiteral("QPushButton {background:%1; color:%2;}")
                            .arg(CssColor(Color::Control()), CssColor(Color::Text())));
                    layout->removeWidget(no);
                    layout->insertWidget(layout->indexOf(box->button(QMessageBox::Yes)), no);
                }
                for (auto* button : buttons->buttons()) {
                    button->setMinimumWidth(picture->Px(60, 40, 50));
                }
            }
        }
        const int limit = picture->area.height() - picture->Px(72, 48, 28);
        const int total = grid->totalHeightForWidth(width + box->contentsMargins().left() +
                                                    box->contentsMargins().right());
        if (total > limit + Shadow().top() + Shadow().bottom()) {
            auto* scroll = new QScrollArea(box);
            scroll->setFrameShape(QFrame::NoFrame);
            scroll->setWidgetResizable(true);
            scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            auto* copy = new QWidget;
            auto* column = new QVBoxLayout(copy);
            column->setContentsMargins(0, 0, 0, 0);
            column->setSpacing(grid->spacing());
            for (auto* label : {MessageLabel(), extra}) {
                if (label) {
                    grid->removeWidget(label);
                    label->setFixedWidth(width - 20);
                    label->setFixedHeight(label->heightForWidth(width - 20));
                    column->addWidget(label);
                }
            }
            scroll->setWidget(copy);
            scroll->setFixedHeight(limit / 2);
            grid->addWidget(scroll, 2, 0, 1, -1);
            scroll->show();
        }
    }

    void ApplyMessageSpacing() {
        if (auto* grid = qobject_cast<QGridLayout*>(box->layout())) {
            grid->setContentsMargins(0, 0, 0, 0);
            grid->setHorizontalSpacing(0);
            grid->setVerticalSpacing(0);
        }
        if (auto* icon_label = box->findChild<QLabel*>(QStringLiteral("qt_msgboxex_icon_label"))) {
            icon_label->setContentsMargins(0, 0, MessageIconGap - 7, 0);
        }
        if (auto* informative =
                box->findChild<QLabel*>(QStringLiteral("qt_msgbox_informativelabel"))) {
            informative->setContentsMargins(0, MessageTitleGap, 0, 0);
        }
        if (auto* buttons = box->findChild<QDialogButtonBox*>()) {
            buttons->setContentsMargins(0, MessageButtonGap, 0, 0);
        }
        if (QCheckBox* check = box->checkBox()) {
            check->setContentsMargins(0, 12, 0, 0);
        }
    }

    // QMessageBox fits its text to the screen; Paper's message card wraps it at a fixed width
    // with the title above it, so the box is refitted each time QMessageBox sizes it.
    void FitMessageBox() {
        QLabel* label = MessageLabel();
        if (fitting || !label || !box->layout()) {
            return;
        }
        fitting = true;
        if (picture) {
            const int width = picture->MessageWidth() + Shadow().left() + Shadow().right();
            const int height = std::max(box->layout()->totalHeightForWidth(width),
                                        box->layout()->totalMinimumSize().height());
            if (height > 0) {
                box->setFixedSize(width, height);
            }
            fitting = false;
            return;
        }
        ApplyMessageSpacing();
        auto* informative = box->findChild<QLabel*>(QStringLiteral("qt_msgbox_informativelabel"));
        label->setWordWrap(true);
        int width = MessageTextWidth;
        if (label->heightForWidth(width) > 8 * label->fontMetrics().lineSpacing()) {
            width = MessageWideTextWidth;
        }
        const int title_height = title->isHidden() ? 0 : title->heightForWidth(width);
        label->setContentsMargins(0, title_height ? title_height + MessageTitleGap : 0, 0, 0);
        label->setFixedWidth(width);
        if (informative) {
            informative->setWordWrap(true);
            informative->setFixedWidth(width);
        }
        QLayout* layout = box->layout();
        layout->invalidate();
        layout->activate();
        const int total_width = layout->totalMinimumSize().width();
        const int height = layout->hasHeightForWidth() ? layout->totalHeightForWidth(total_width)
                                                       : layout->totalMinimumSize().height();
        box->setFixedSize(total_width, height);
        fitting = false;
    }

    QLabel* ProgressLabel() const {
        for (auto* label : dialog->findChildren<QLabel*>(Qt::FindDirectChildrenOnly)) {
            if (label != title && label != subtitle && label != icon && label != percent) {
                return label;
            }
        }
        return nullptr;
    }

    void PrepareProgress() {
        if (!progress || percent) {
            return;
        }
        percent = new QLabel(dialog);
        const int font_size = picture ? picture->Px(21, 14, 15) : 14;
        percent->setFont(Font(font_size, 600));
        SetTextColor(percent, Color::Text());
        if (QLabel* label = ProgressLabel()) {
            label->setFont(Font(font_size, 600));
            label->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
            label->setWordWrap(true);
            SetTextColor(label, Color::Text());
        }
        if (auto* bar = dialog->findChild<QProgressBar*>(Qt::FindDirectChildrenOnly)) {
            bar->setTextVisible(false);
            bar->style()->unpolish(bar);
            bar->style()->polish(bar);
            const auto show_percent = [this, bar] {
                const int range = bar->maximum() - bar->minimum();
                percent->setVisible(range > 0);
                if (range > 0) {
                    percent->setText(QStringLiteral("%1%").arg(
                        qRound(100.0 * (bar->value() - bar->minimum()) / range)));
                }
            };
            connect(bar, &QProgressBar::valueChanged, this, show_percent);
            show_percent();
        }
        if (auto* cancel = dialog->findChild<QPushButton*>(Qt::FindDirectChildrenOnly);
            cancel && cancel->property("kind").isNull()) {
            cancel->setProperty("kind", QStringLiteral("destructive"));
            cancel->style()->unpolish(cancel);
            cancel->style()->polish(cancel);
        }
        const int width =
            picture ? picture->Px(1000, 620, picture->area.width()) : ProgressCardWidth;
        dialog->setFixedWidth(width + Shadow().left() + Shadow().right());
    }

    // Places a progress dialog's label, percentage, bar and cancel button as Paper's progress
    // card does, and fits the card's height to them. False when the dialog is no progress dialog.
    bool PlaceProgress() {
        if (!progress || !percent) {
            return false;
        }
        const QRect area = dialog->contentsRect();
        int y = area.top();
        auto* bar = dialog->findChild<QProgressBar*>(Qt::FindDirectChildrenOnly);
        const int bar_height = picture ? picture->Px(12, 8, 8) : ProgressBarHeight;
        if (picture && bar) {
            bar->setGeometry(area.left(), y, area.width(), bar_height);
            y += bar_height + ProgressRowGap;
        }
        int row = percent->isHidden() ? 0 : percent->sizeHint().height();
        if (!percent->isHidden()) {
            const int width = percent->sizeHint().width();
            percent->setGeometry(area.right() + 1 - width, y, width, row);
        }
        if (QLabel* label = ProgressLabel(); label && !label->text().isEmpty()) {
            const int width = area.width() - (percent->isHidden() ? 0 : percent->width() + 8);
            const int height = label->heightForWidth(width);
            label->setGeometry(area.left(), y, width, height);
            row = std::max(row, height);
        }
        y += row ? row + ProgressRowGap : 0;
        if (!picture && bar) {
            bar->setGeometry(area.left(), y, area.width(), bar_height);
            y += bar_height;
        }
        if (auto* cancel = dialog->findChild<QPushButton*>(Qt::FindDirectChildrenOnly);
            cancel && !cancel->isHidden()) {
            y += HeaderGap + 6;
            QSize size = cancel->sizeHint();
            if (Phone()) {
                size.setWidth(area.width());
            }
            if (ProgressPage()) {
                y = picture->area.height() - dialog->contentsMargins().bottom() - size.height();
            }
            cancel->setGeometry(area.right() + 1 - size.width(), y, size.width(), size.height());
            y += size.height();
        }
        const int height = ProgressPage() ? picture->area.height()
                                          : y - area.top() + dialog->contentsMargins().top() +
                                                dialog->contentsMargins().bottom();
        if (dialog->height() != height) {
            dialog->setFixedHeight(height);
        }
        return true;
    }

    void PrepareButtons() {
        for (auto* buttons : dialog->findChildren<QDialogButtonBox*>()) {
            if (buttons->layout()) {
                buttons->layout()->setSpacing(ButtonGap);
            }
            for (auto* button : buttons->buttons()) {
                if (buttons->buttonRole(button) == QDialogButtonBox::DestructiveRole &&
                    button->property("kind").isNull()) {
                    button->setProperty("kind", QStringLiteral("destructive"));
                    button->style()->unpolish(button);
                    button->style()->polish(button);
                }
            }
        }
        // Qt moves the default to whichever auto-default button has focus, and the accent with it;
        // Paper keeps the accent on the dialog's default button, the first accept button unless
        // one is set.
        const auto pushes = dialog->findChildren<QPushButton*>();
        QPushButton* chosen = nullptr;
        for (auto* push : pushes) {
            if (push->isDefault()) {
                chosen = push;
            }
        }
        for (auto* buttons : dialog->findChildren<QDialogButtonBox*>()) {
            for (auto* button : buttons->buttons()) {
                const auto role = buttons->buttonRole(button);
                if (!chosen &&
                    (role == QDialogButtonBox::AcceptRole || role == QDialogButtonBox::YesRole)) {
                    chosen = qobject_cast<QPushButton*>(button);
                }
            }
        }
        if (!chosen) {
            return;
        }
        // A button made default before it joined the dialog is unknown to QDialog, which then
        // loses the default when focus leaves it.
        chosen->setDefault(false);
        chosen->setDefault(true);
        for (auto* push : pushes) {
            push->setAutoDefault(push == chosen);
        }
        // When No is the default, Yes is the answer that removes or overwrites something.
        for (auto* buttons : dialog->findChildren<QDialogButtonBox*>()) {
            if (buttons->buttonRole(chosen) != QDialogButtonBox::NoRole) {
                continue;
            }
            for (auto* button : buttons->buttons()) {
                if (buttons->buttonRole(button) == QDialogButtonBox::YesRole &&
                    button->property("kind").isNull()) {
                    button->setProperty("kind", QStringLiteral("destructive"));
                    button->style()->unpolish(button);
                    button->style()->polish(button);
                }
            }
        }
        // Paper's message cards end the button row with the default button.
        if (picture) {
            return;
        }
        auto* row = box ? qobject_cast<QBoxLayout*>(chosen->parentWidget()->layout()) : nullptr;
        if (!row || !qobject_cast<QDialogButtonBox*>(chosen->parentWidget())) {
            return;
        }
        int last = -1;
        for (int i = 0; i < row->count(); ++i) {
            if (row->itemAt(i)->widget()) {
                last = i;
            }
        }
        const int at = row->indexOf(chosen);
        if (at < 0 || at >= last) {
            return;
        }
        QWidget* before = row->itemAt(last)->widget();
        row->removeWidget(chosen);
        row->insertWidget(last, chosen);
        QWidget::setTabOrder(before, chosen);
    }

    QDialog* dialog;
    QMessageBox* box;
    QProgressDialog* progress;
    QLabel* percent = nullptr;
    QLabel* title;
    QLabel* subtitle;
    QLabel* icon;
    CircleButton* close = nullptr;
    QPushButton* back = nullptr;
    QPointer<Scrim> scrim;
    bool shown = false;
    bool fitting = false;
    bool keep_position = false;
    std::optional<DialogMetrics> picture;
    int icon_gap = HeaderIconGap;
    bool managed_size = false;
    std::optional<QString> old_style;
    bool old_shown = false;
    bool old_moved = false;
    bool old_resized = false;
    bool old_keep_position = false;
    QPoint old_position;
    QSize old_size;
    QSize old_minimum;
    QSize old_maximum;
    QPoint drag_origin;
    QPoint manual_drag_offset;
    bool drag_pending = false;
    bool manual_drag = false;
};

// Masks a window to a rounded rectangle. A mask has hard edges, so the corner is one pixel smaller
// than Radius::Tile and the masked window keeps no shadow; the window manager draws its frame.
class WindowCorners final : public QObject {
public:
    explicit WindowCorners(QWidget* window_) : QObject(window_), window(window_) {
        window->installEventFilter(this);
        Update();
    }

protected:
    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::Resize || event->type() == QEvent::WindowStateChange) {
            Update();
        }
        return false;
    }

private:
    void Update() {
        if (window->windowState() & (Qt::WindowMaximized | Qt::WindowFullScreen)) {
            window->clearMask();
            window->setProperty(WindowCornerRadiusProperty, 0);
            return;
        }
        QPainterPath path;
        path.addRoundedRect(QRectF(window->rect()), Radius::Tile, Radius::Tile);
        window->setMask(QRegion(path.toFillPolygon().toPolygon()));
        window->setProperty(WindowCornerRadiusProperty, Radius::Tile);
    }

    QWidget* window;
};

#ifdef _WIN32
// Clips a window to the rounded corners Windows 11 draws, on Windows 10, which leaves windows
// square. A per-pixel translucent window would smooth the edge, but the main window hosts the
// game's Vulkan surface and would repaint through UpdateLayeredWindow, so this sets a window
// region, in window coordinates, which also holds for the main window's native frame. A region has
// hard edges; FrameEdges' antialiased outline runs along it. The region follows the native window
// rect, which changes without a Qt resize when the caption is removed after creation or when a
// maximized window is restored.
class NativeWindowCorners final : public QObject, public QAbstractNativeEventFilter {
public:
    explicit NativeWindowCorners(QWidget* window_) : QObject(window_), window(window_) {
        window->installEventFilter(this);
        qApp->installNativeEventFilter(this);
        Update();
    }

    ~NativeWindowCorners() override {
        qApp->removeNativeEventFilter(this);
    }

    bool nativeEventFilter(const QByteArray& event_type, void* message, qintptr*) override {
        if (event_type != QByteArrayLiteral("windows_generic_MSG")) {
            return false;
        }
        const auto& msg = *static_cast<const MSG*>(message);
        if (msg.message != WM_WINDOWPOSCHANGED || msg.hwnd == nullptr ||
            msg.hwnd != reinterpret_cast<HWND>(window->internalWinId())) {
            return false;
        }
        const auto flags = reinterpret_cast<const WINDOWPOS*>(msg.lParam)->flags;
        if (!(flags & SWP_NOSIZE) || (flags & (SWP_FRAMECHANGED | SWP_SHOWWINDOW))) {
            Update();
        }
        return false;
    }

protected:
    bool eventFilter(QObject*, QEvent* event) override {
        switch (event->type()) {
        case QEvent::Move:
        case QEvent::Resize:
        case QEvent::WindowStateChange:
        case QEvent::WinIdChange:
        case QEvent::Show:
            Update();
            break;
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
        case QEvent::DevicePixelRatioChange:
#endif
        case QEvent::ScreenChangeInternal:
            // A scale change resizes the native window without a logical Resize. Look once the
            // system has moved it to the size the new DPI suggests.
            QTimer::singleShot(0, this, [this] { Update(); });
            break;
        default:
            break;
        }
        return false;
    }

private:
    // Windows 11's corner radius.
    static constexpr int CornerRadius = 8;

    // Snapped windows, like maximized ones, stay square.
    static bool Arranged(HWND hwnd) {
        using IsWindowArranged = BOOL(WINAPI*)(HWND);
        static const auto is_arranged = reinterpret_cast<IsWindowArranged>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "IsWindowArranged"));
        return is_arranged != nullptr && is_arranged(hwnd);
    }

    void Update() {
        const auto hwnd = reinterpret_cast<HWND>(window->internalWinId());
        RECT bounds{};
        if (updating || hwnd == nullptr || IsIconic(hwnd) || !GetWindowRect(hwnd, &bounds)) {
            return;
        }
        const bool square = IsZoomed(hwnd) || window->isFullScreen() ||
                            window->property(BorderlessFullscreenProperty).toBool() ||
                            Arranged(hwnd);
        const UINT dpi = GetDpiForWindow(hwnd);
        if (dpi == 0) {
            return;
        }
        const int diameter = square ? 0 : MulDiv(2 * CornerRadius, dpi, 96);
        const QSize size(bounds.right - bounds.left, bounds.bottom - bounds.top);
        if (hwnd == shaped_window && size == shaped_size && diameter == shaped_diameter) {
            return;
        }
        const HRGN region = square ? nullptr
                                   : CreateRoundRectRgn(0, 0, size.width() + 1, size.height() + 1,
                                                        diameter, diameter);
        if (!square && region == nullptr) {
            return;
        }
        // The system owns the region once it is set. Setting it repositions the window, which
        // comes back here through WM_WINDOWPOSCHANGED.
        updating = true;
        const bool set = SetWindowRgn(hwnd, region, TRUE);
        updating = false;
        if (!set) {
            if (region != nullptr) {
                DeleteObject(region);
            }
            return;
        }
        shaped_window = hwnd;
        shaped_size = size;
        shaped_diameter = diameter;
        window->setProperty(WindowCornerRadiusProperty, square ? 0 : CornerRadius);
    }

    QWidget* window;
    HWND shaped_window = nullptr;
    QSize shaped_size;
    int shaped_diameter = -1;
    bool updating = false;
};
#endif

} // namespace

PromptCard::PromptCard(QDialog* dialog, const QString& title, const QString& text, QStringView icon,
                       const QColor& tint, bool controller_cues)
    : QWidget(dialog) {
    const DialogMetrics metrics(dialog);
    sheet = metrics.Phone();
    radius = metrics.Px(33, 22, 24);
    button_height = metrics.Px(60, 40, 50);
    button_font = metrics.Px(21, 15, 15);
    glyphs = controller_cues && metrics.factor == BigPictureFormFactor::TV;
    if (!dialog->isFullScreen()) {
        dialog->setGeometry(metrics.area);
    }
    auto* overlay = new QVBoxLayout(dialog);
    overlay->setContentsMargins(0, 0, 0, 0);
    overlay->addWidget(this, 0, sheet ? Qt::AlignBottom : Qt::AlignCenter);
    setFixedWidth(metrics.MessageWidth());
    auto* frame = new QVBoxLayout(this);
    const int padding = metrics.Inset();
    frame->setContentsMargins(sheet ? QMargins(16, 28, 16, 40)
                                    : QMargins(padding, padding, padding, padding));
    auto* contents = new QWidget(this);
    frame->addWidget(contents);
    column = new QVBoxLayout(contents);
    column->setContentsMargins(sheet ? 4 : 0, 0, sheet ? 4 : 0, 0);
    column->setSpacing(metrics.Px(18, 11, 14));
    if (!icon.isEmpty()) {
        auto* badge = new QLabel(contents);
        badge->setPixmap(
            PictureIcon(icon, tint, metrics.Px(64, 42, 38), devicePixelRatioF(), true));
        column->addWidget(badge, 0, Qt::AlignLeft);
    }
    const auto add_text = [&](const QString& value, QFont font, QColor color, int line_height) {
        auto* label = new QLabel(contents);
        label->setTextFormat(Qt::PlainText);
        label->setText(value);
        label->setFont(font);
        label->setWordWrap(true);
        label->setMinimumWidth(1);
        label->setMinimumHeight(line_height);
        SetTextColor(label, color);
        column->addWidget(label);
    };
    add_text(title, DisplayFont(metrics.Px(40, 26, 24)), Color::Text(), metrics.Px(48, 31, 29));
    add_text(text, Font(metrics.Px(21, 14, 15), 400), Color::Ink(0xb8), metrics.Px(30, 20, 22));
    buttons = new QHBoxLayout;
    buttons->setSpacing(ButtonGap);
    if (sheet) {
        buttons->setDirection(QBoxLayout::BottomToTop);
    } else {
        buttons->addStretch();
    }
    column->addLayout(buttons);
    if (controller_cues) {
        auto* cue = new BigPictureCueBar(sheet ? contents : dialog);
        cue->SetFormFactor(sheet ? BigPictureFormFactor::Tablet : metrics.factor);
        cue->SetScale(metrics.scale);
        if (sheet) {
            cue->SetEmbedded(true);
            cue->SetCues({{ControllerGlyph::Dpad, tr("Choose")},
                          {ControllerGlyph::A, tr("Confirm")},
                          {ControllerGlyph::B, tr("Cancel")}});
            column->addWidget(cue, 0, Qt::AlignRight);
        } else {
            cue->SetCues({{ControllerGlyph::A, tr("Select")}, {ControllerGlyph::B, tr("Cancel")}});
            const int height = metrics.Px(84, 56, 0);
            cue->setGeometry(0, dialog->height() - height, dialog->width(), height);
        }
    }
}

QAbstractButton* PromptCard::AddButton(const QString& label, bool accent) {
    auto* button = new PillButton(
        label, {}, accent ? PillButton::Kind::Accent : PillButton::Kind::Control, button_height);
    button->SetButtonHeight(button_height, button_font);
    if (glyphs) {
        button->SetTrailingGlyph(accent ? ControllerGlyph::A : ControllerGlyph::B);
    }
    buttons->addWidget(button);
    return button;
}

void PromptCard::AddCheckBox(QAbstractButton* check) {
    column->insertWidget(column->indexOf(buttons), check);
}

void PromptCard::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setBrush(Color::DialogSolid());
    painter.setPen(sheet ? Qt::NoPen : QPen(Color::WindowOutline(), 1));
    painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, sheet ? radius : -0.5), radius,
                            radius);
}

bool SystemRoundsWindows() {
#ifdef _WIN32
    static const bool rounds =
        QOperatingSystemVersion::current() >=
        QOperatingSystemVersion(QOperatingSystemVersion::Windows, 10, 0, 22000);
    return rounds;
#else
    return false;
#endif
}

void RoundWindowCorners(QWidget* window) {
    if (window->findChild<QObject*>(QStringLiteral("windowCorners"), Qt::FindDirectChildrenOnly)) {
        return;
    }
#ifdef _WIN32
    // Windows 11 rounds the window itself (DWMWA_WINDOW_CORNER_PREFERENCE).
    if (SystemRoundsWindows()) {
        return;
    }
    auto* corners = new NativeWindowCorners(window);
#else
    auto* corners = new WindowCorners(window);
#endif
    corners->setObjectName(QStringLiteral("windowCorners"));
}

void Dialog::ShowWithControllerFocus() {
    if (IsBigPictureActive()) {
        open();
    } else {
        show();
    }
}

Dialog::Dialog(QWidget* parent, Qt::WindowFlags flags) : QDialog(parent, flags) {
    AdoptDialogChrome(this);
}

Dialog::Dialog(QWidget* parent, Chrome chrome) : QDialog(parent) {
    setProperty(ContentChromeProperty, true);
    if (chrome == Chrome::Message) {
        setProperty(MessageChromeProperty, true);
    }
    AdoptDialogChrome(this, false);
}

void Dialog::SetSubtitle(const QString& subtitle) {
    setProperty(SubtitleProperty, subtitle);
}

void Dialog::SetIcon(QStringView name, const QColor& tint) {
    setProperty(IconTintProperty, tint);
    setProperty(IconProperty, name.toString());
}

void Dialog::SetCardWidth(int width) {
    setFixedWidth(width + ShadowMargins.left() + ShadowMargins.right());
}

void Dialog::SetBigPictureCardWidth(int width) {
    setProperty(PictureWidthProperty, width);
}

bool Dialog::IsPhoneDialog() const {
    return IsBigPictureActive() && DialogMetrics(this).Phone();
}

void Dialog::SetTitleVisible(bool visible) {
    setProperty(TitleHiddenProperty, !visible);
}

void Dialog::SetCloseVisible(bool visible) {
    setProperty(CloseHiddenProperty, !visible);
}

void MarkSuccess(QMessageBox* box) {
    box->setProperty(ToneProperty, QStringLiteral("success"));
}

void AdoptDialogChrome(QDialog* dialog, bool close_button) {
    if (dialog->property(ChromeProperty).toBool() || dialog->testAttribute(Qt::WA_WState_Created)) {
        return;
    }
    dialog->setProperty(ChromeProperty, true);
    dialog->setAttribute(Qt::WA_TranslucentBackground);
    dialog->overrideWindowFlags(dialog->windowFlags() | Qt::FramelessWindowHint);
    new DialogChrome(dialog, close_button);
}

void AdoptFormDialog(QDialog* dialog, int card_width, QStringView icon, QStringView subtitle) {
    dialog->setProperty(IconTintProperty, Color::Accent());
    dialog->setProperty(IconProperty, icon.toString());
    dialog->setProperty(SubtitleProperty, subtitle.toString());
    dialog->setFixedWidth(card_width + ShadowMargins.left() + ShadowMargins.right());
    AdoptDialogChrome(dialog);
}

} // namespace Spotlight
