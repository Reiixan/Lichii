// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QClipboard>
#include <QEvent>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPainterPath>
#include <QScreen>
#include <QVBoxLayout>

#include "lichii/bug_report_dialog.h"
#include "lichii/bug_report_privacy_dialog.h"
#include "lichii/spotlight/game_overlay_scale.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace {

using Spotlight::PillButton;
namespace Color = Spotlight::Color;

constexpr int PanelWidth = 400;
constexpr int CardWidth = 360;
constexpr int Padding = 20;
constexpr int EdgeGap = 24;
constexpr int MaxDescription = 1000;
constexpr int CloseAfterMs = 8000;
/// X11 reports a window that just opened at the wrong place until its window manager has framed it.
/// A panel that changes its size only after this keeps its place.
constexpr int SettleMs = 300;
constexpr int ShadowBlur = 24;
constexpr int ShadowDrop = 10;
constexpr QMargins CardShadow{ShadowBlur, ShadowBlur - ShadowDrop, ShadowBlur,
                              ShadowBlur + ShadowDrop};

QLabel* MakeLabel(const QString& text, const QFont& font, const QColor& color) {
    auto* const label = new QLabel(text);
    label->setTextFormat(Qt::PlainText);
    label->setFont(font);
    Spotlight::SetTextColor(label, color);
    return label;
}

QLabel* MakeLink(const QString& text) {
    auto* const link = new QLabel(QStringLiteral("<a href=\"open\" style=\"color:%1\">%2</a>")
                                      .arg(Color::Accent().name(), text.toHtmlEscaped()));
    link->setFont(Spotlight::Font(13));
    link->setTextInteractionFlags(Qt::LinksAccessibleByMouse | Qt::LinksAccessibleByKeyboard);
    return link;
}

/// The style sheet gives a plain QWidget the window's background.
void ClearBackground(QWidget* widget) {
    widget->setStyleSheet(QStringLiteral("background: transparent;"));
}

/// The top left of a window in the bottom right corner of `area`, kept on its screen. `margins`
/// is the shadow around the window's card.
QPoint Corner(const QWidget* area, QSize size, const QMargins& margins, int gap) {
    const QWidget* const over = area->isVisible() ? area : area->window();
    const QRect target{over->mapToGlobal(QPoint{}), over->size()};
    QPoint corner = target.bottomRight() - QPoint{gap, gap};
    if (const QScreen* const screen = over->screen()) {
        const QRect available = screen->geometry();
        corner.setX(std::min(corner.x(), available.right() - gap));
        corner.setY(std::min(corner.y(), available.bottom() - gap));
    }
    return corner + QPoint{margins.right() + 1, margins.bottom() + 1} -
           QPoint{size.width(), size.height()};
}

QString MiB(u64 bytes) {
    return QString::number(static_cast<double>(bytes) / (1 << 20), 'f', 1);
}

} // namespace

class BugReportDialog::Preview final : public QWidget {
public:
    Preview() {
        setFixedHeight(201);
    }

    void SetImage(const QImage& next) {
        image = next;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        QPainterPath shape;
        shape.addRoundedRect(rect(), Spotlight::Radius::Tile, Spotlight::Radius::Tile);
        painter.fillPath(shape, Color::Fill());
        if (image.isNull()) {
            painter.setFont(Spotlight::Font(13));
            painter.setPen(Color::TextSecondary());
            painter.drawText(rect(), Qt::AlignCenter, BugReportDialog::tr("Taking a screenshot…"));
            return;
        }
        painter.setClipPath(shape);
        const QSizeF fitted = QSizeF(image.size()).scaled(size(), Qt::KeepAspectRatio);
        painter.drawImage(
            QRectF{QPointF{(width() - fitted.width()) / 2, (height() - fitted.height()) / 2},
                   fitted},
            image);
    }

private:
    QImage image;
};

BugReportDialog::BugReportDialog(Options options_, QWidget* area_, QWidget* parent)
    : Spotlight::Dialog(parent, Chrome::Content), options(options_), area(area_) {
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle(tr("Report a Bug"));
    SetCardWidth(PanelWidth);

    auto* const column = new QVBoxLayout(this);
    column->setContentsMargins(Padding, Padding, Padding, Padding);
    column->setSpacing(0);

    auto* const header = new QHBoxLayout;
    header->setSpacing(10);
    auto* const icon = new QLabel;
    icon->setPixmap(Spotlight::IconPixmap(u"bug", 22, Color::Accent(), devicePixelRatioF()));
    header->addWidget(icon);
    header->addWidget(MakeLabel(tr("Report a bug"), Spotlight::DisplayFont(20), Color::Text()), 1);
    auto* const close = new Spotlight::CircleButton(QStringLiteral("x"), 28);
    close->setToolTip(tr("Close"));
    close->setAccessibleName(tr("Close"));
    close->setFocusPolicy(Qt::NoFocus);
    header->addWidget(close);
    column->addLayout(header);
    column->addSpacing(14);

    if (options.game) {
        preview = new Preview;
        column->addWidget(preview);
        column->addSpacing(12);
    }

    auto* const question =
        MakeLabel(tr("What went wrong? (optional)"), Spotlight::Font(13), Color::TextSoft());
    column->addWidget(question);
    column->addSpacing(6);
    description = new QLineEdit;
    description->setMaxLength(MaxDescription);
    description->setAccessibleName(question->text());
    description->setStyleSheet(QStringLiteral("min-height: 42px; max-height: 42px;"));
    column->addWidget(description);
    column->addSpacing(12);

    about = MakeLabel(About(options.game ? Pictures::Yes : Pictures::No), Spotlight::Font(13, 400),
                      Color::TextSoft());
    about->setWordWrap(true);
    column->addWidget(about);
    auto* const links = new QHBoxLayout;
    links->setContentsMargins(0, 6, 0, 0);
    links->setSpacing(16);
    if (options.can_send) {
        auto* const save = MakeLink(tr("Save a smaller ZIP to share yourself"));
        save->setWordWrap(true);
        links->addWidget(save, 1);
        connect(save, &QLabel::linkActivated, this, [this] { Submit(false); });
    }
    auto* const privacy = MakeLink(tr("Privacy"));
    privacy->setObjectName(QStringLiteral("BugReportPrivacyLink"));
    links->addWidget(privacy);
    links->addStretch();
    column->addLayout(links);
    connect(privacy, &QLabel::linkActivated, this, [this] { BugReportPrivacyDialog::Open(this); });

    server_message = MakeLabel({}, Spotlight::Font(13), Color::Warning());
    server_message->setWordWrap(true);
    server_message->setContentsMargins(0, 8, 0, 0);
    server_message->hide();
    column->addWidget(server_message);
    column->addSpacing(16);

    auto* const row = new QHBoxLayout;
    row->setSpacing(10);
    auto* const submit = new PillButton(options.can_send ? tr("Send") : tr("Save"),
                                        options.can_send ? QStringLiteral("paper-plane-tilt")
                                                         : QStringLiteral("floppy-disk"),
                                        PillButton::Kind::Accent, 40);
    row->addWidget(submit);
    auto* const cancel = new PillButton(tr("Cancel"), {}, PillButton::Kind::Control, 40);
    row->addWidget(cancel);
    row->addStretch();
    size = MakeLabel({}, Spotlight::Font(13), Color::TextSecondary());
    size->setVisible(options.can_send);
    row->addWidget(size);
    column->addLayout(row);
    SetSizeLimit(options.size_limit);

    connect(submit, &QAbstractButton::clicked, this, [this] { Submit(options.can_send); });
    connect(description, &QLineEdit::returnPressed, this, [this] { Submit(options.can_send); });
    connect(cancel, &QAbstractButton::clicked, this, &QDialog::reject);
    connect(close, &QAbstractButton::clicked, this, &QDialog::reject);
    parent->installEventFilter(this);
    description->setFocus();
    Fit();
}

QString BugReportDialog::About(Pictures pictures) const {
    QString contents = tr("logs with folder and mod names, your settings, your PC’s hardware, and "
                          "what Lichii was doing, with recent crashes");
    if (pictures == Pictures::Yes) {
        contents =
            tr("the screenshot, the game’s images and shaders from this frame, %1").arg(contents);
    } else if (pictures == Pictures::Maybe) {
        contents = tr("the game’s images and shaders if it still shows a frame, %1").arg(contents);
    }
    return options.can_send
               ? tr("This sends a ZIP with %1. It isn’t anonymous. Only Lichii maintainers can "
                    "open it.")
                     .arg(contents)
               : tr("This saves a ZIP on this PC with %1. It isn’t anonymous, so send it only to "
                    "the Lichii maintainers.")
                     .arg(contents);
}

void BugReportDialog::Submit(bool send) {
    emit Submitted(description->text().trimmed(), send);
    accept();
}

void BugReportDialog::SetScreenshot(const QImage& image) {
    if (!preview) {
        return;
    }
    if (image.isNull()) {
        QTimer::singleShot(SettleMs, this, [this] {
            preview->hide();
            about->setText(About(Pictures::Maybe));
            Fit();
        });
    } else {
        preview->SetImage(image);
    }
}

void BugReportDialog::SetSizeLimit(u64 bytes) {
    size->setText(tr("Up to %1 MiB").arg(bytes >> 20));
}

void BugReportDialog::SetServerMessage(const QString& message) {
    if (message == server_message->text()) {
        return;
    }
    QTimer::singleShot(SettleMs, this, [this, message] {
        server_message->setText(message);
        server_message->setHidden(message.isEmpty());
        Fit();
    });
}

void BugReportDialog::Fit() {
    if (Spotlight::IsBigPictureActive()) {
        if (isVisible() && !IsPhoneDialog()) {
            layout()->activate();
            resize(width(), heightForWidth(width()));
        }
        return;
    }
    // The window gets its final geometry before it is first shown: a window manager may answer a
    // change made while it opens with the old one.
    for (auto* const child : findChildren<QWidget*>()) {
        child->ensurePolished();
    }
    layout()->invalidate();
    layout()->activate();
    const QSize fitted{width(), heightForWidth(width())};
    // Where the player dragged it, it stays.
    if (placed.isNull() || pos() == placed) {
        placed = Corner(area, fitted, contentsMargins(), EdgeGap);
        setGeometry(QRect{placed, fitted});
    } else {
        resize(fitted);
    }
    if (!isVisible()) {
        // The card's chrome adds its margins to a size that was asked for.
        setAttribute(Qt::WA_Resized, false);
    }
}

bool BugReportDialog::eventFilter(QObject* watched, QEvent* event) {
    if (isVisible() && (event->type() == QEvent::Move || event->type() == QEvent::Resize)) {
        Fit();
    }
    return Spotlight::Dialog::eventFilter(watched, event);
}

class BugReportCard::Track final : public QWidget {
public:
    void SetDone(double next) {
        done = next;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        const qreal radius = height() / 2.0;
        painter.setBrush(Color::Control());
        painter.drawRoundedRect(rect(), radius, radius);
        if (done > 0) {
            painter.setBrush(Color::Accent());
            painter.drawRoundedRect(
                QRectF{0, 0, std::max<qreal>(height(), width() * done), qreal(height())}, radius,
                radius);
        }
    }

private:
    double done{};
};

class BugReportCard::IdRow final : public QWidget {
public:
    IdRow() {
        ClearBackground(this);
        row = new QHBoxLayout(this);
        name = MakeLabel(BugReportCard::tr("Report ID"), {}, Color::TextSoft());
        id = MakeLabel({}, {}, Color::Text());
        copy = new PillButton(BugReportCard::tr("Copy"), QStringLiteral("copy"),
                              PillButton::Kind::Control, 32);
        copy->setFocusPolicy(Qt::NoFocus);
        row->addWidget(name);
        row->addWidget(id);
        row->addStretch();
        row->addWidget(copy);
        connect(copy, &QAbstractButton::clicked, this, [this] {
            QGuiApplication::clipboard()->setText(id->text());
            copy->setText(BugReportCard::tr("Copied"));
        });
    }

    void SetId(const QString& report_id) {
        id->setText(report_id);
        copy->setText(BugReportCard::tr("Copy"));
        setHidden(report_id.isEmpty());
    }

    void ApplyScale(qreal factor) {
        const auto px = [factor](int size) { return qRound(size * factor); };
        setFixedHeight(px(44));
        row->setContentsMargins(px(16), 0, px(6), 0);
        row->setSpacing(px(8));
        name->setFont(Spotlight::Font(px(14)));
        QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        mono.setPixelSize(px(16));
        mono.setWeight(QFont::DemiBold);
        id->setFont(mono);
        copy->SetButtonHeight(px(32), factor > 1.0 ? px(13) : 0);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(QPen(Color::StrokeSubtle(), 1));
        painter.setBrush(Color::Fill());
        const QRectF pill = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        painter.drawRoundedRect(pill, pill.height() / 2, pill.height() / 2);
    }

private:
    QHBoxLayout* row;
    QLabel* name;
    QLabel* id;
    PillButton* copy;
};

BugReportCard::BugReportCard(QWidget* area_, QWidget* parent)
    : QWidget(parent,
              (QGuiApplication::platformName().startsWith(QStringLiteral("wayland")) ? Qt::ToolTip
                                                                                     : Qt::Tool) |
                  Qt::FramelessWindowHint),
      area(area_) {
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setWindowTitle(tr("Bug report"));

    auto* const column = new QVBoxLayout(this);
    column->setSpacing(0);
    header = new QHBoxLayout;
    header->setSpacing(10);
    icon = new QLabel;
    title = MakeLabel({}, {}, Color::Text());
    amount = MakeLabel({}, {}, Color::TextSoft());
    close = new Spotlight::CircleButton(QStringLiteral("x"), 28);
    close->setToolTip(tr("Close"));
    close->setAccessibleName(tr("Close"));
    close->setFocusPolicy(Qt::NoFocus);
    header->addWidget(icon);
    header->addWidget(title, 1);
    header->addWidget(amount);
    header->addWidget(close);
    column->addLayout(header);
    track = new Track;
    ClearBackground(track);
    column->addWidget(track);
    text = MakeLabel({}, {}, Color::TextSoft());
    text->setWordWrap(true);
    column->addWidget(text);
    id_row = new IdRow;
    column->addWidget(id_row);

    actions = new QWidget;
    ClearBackground(actions);
    auto* const row = new QHBoxLayout(actions);
    row->setSpacing(10);
    const auto button = [&](const QString& label, const QString& name, PillButton::Kind look) {
        auto* const made = new PillButton(label, name, look, 36);
        made->setFocusPolicy(Qt::NoFocus);
        row->addWidget(made);
        return made;
    };
    retry = button(tr("Try again"), QStringLiteral("arrow-clockwise"), PillButton::Kind::Accent);
    open_folder =
        button(tr("Open folder"), QStringLiteral("folder-open"), PillButton::Kind::Control);
    cancel = button(tr("Cancel"), {}, PillButton::Kind::Control);
    row->addStretch();
    column->addWidget(actions);

    hide_timer.setSingleShot(true);
    hide_timer.setInterval(CloseAfterMs);
    connect(&hide_timer, &QTimer::timeout, this, &QWidget::hide);
    connect(close, &QAbstractButton::clicked, this, &QWidget::hide);
    connect(retry, &QAbstractButton::clicked, this, &BugReportCard::RetryRequested);
    connect(open_folder, &QAbstractButton::clicked, this, &BugReportCard::OpenFolderRequested);
    connect(cancel, &QAbstractButton::clicked, this, &BugReportCard::CancelRequested);
    parent->installEventFilter(this);
    ApplyScale();
}

void BugReportCard::ApplyScale() {
    scale =
        Spotlight::IsBigPictureActive() ? Spotlight::GameOverlayScale(area->window()->size()) : 1.0;
    const auto px = [this](int size) { return qRound(size * scale); };
    setFixedWidth(px(CardWidth) + CardShadow.left() + CardShadow.right());
    layout()->setContentsMargins(CardShadow +
                                 QMargins{px(Padding), px(Padding), px(Padding), px(Padding)});
    title->setFont(Spotlight::DisplayFont(px(20)));
    amount->setFont(Spotlight::Font(px(13)));
    text->setFont(Spotlight::Font(px(14), 400));
    close->SetDiameter(px(28));
    track->setFixedHeight(px(6));
    id_row->ApplyScale(scale);
    actions->layout()->setContentsMargins(0, px(14), 0, 0);
    for (auto* const pill : {retry, open_folder, cancel}) {
        pill->SetButtonHeight(px(36), scale > 1.0 ? px(14) : 0);
    }
}

void BugReportCard::Present(Kind next, const QString& heading, const QString& body,
                            const QString& id) {
    kind = next;
    ApplyScale();
    const auto px = [this](int size) { return qRound(size * scale); };
    const auto [icon_name, tint] = [this]() -> std::pair<QStringView, QColor> {
        switch (kind) {
        case Kind::Sent:
        case Kind::Saved:
            return {u"check-circle-fill", Color::Success()};
        case Kind::Waiting:
            return {u"clock", Color::Warning()};
        case Kind::Failed:
            return {u"warning-circle", Color::Warning()};
        case Kind::Cancelled:
            return {u"x", Color::TextSoft()};
        default:
            return {};
        }
    }();
    icon->setHidden(icon_name.isEmpty());
    if (!icon_name.isEmpty()) {
        icon->setPixmap(Spotlight::IconPixmap(icon_name, px(22), tint, devicePixelRatioF()));
    }
    title->setText(heading);
    amount->setVisible(kind == Kind::Sending);
    track->setVisible(kind == Kind::Sending);
    text->setText(body);
    header->setContentsMargins(0, 0, 0, px(kind == Kind::Sending ? 12 : 8));
    text->setContentsMargins(0, kind == Kind::Sending ? px(12) : 0, 0, id.isEmpty() ? 0 : px(14));
    id_row->SetId(kind == Kind::Sending ? QString{} : id);
    retry->setVisible(false);
    open_folder->setVisible(kind == Kind::Saved || kind == Kind::Cancelled || kind == Kind::Failed);
    cancel->setVisible(kind == Kind::Sending || kind == Kind::Waiting);
    actions->setVisible(!open_folder->isHidden() || !cancel->isHidden());
    // A controller can't reach the card, so nothing may stay over the game in Big Picture.
    if ((kind != Kind::Preparing && kind != Kind::Sending && kind != Kind::Failed) ||
        Spotlight::IsBigPictureActive()) {
        hide_timer.start();
    } else {
        hide_timer.stop();
    }
}

void BugReportCard::ShowPreparing() {
    Present(Kind::Preparing, tr("Getting the report ready"), tr("You can keep playing."), {});
    Fit();
    show();
}

void BugReportCard::ShowSending(const QString& id, u64 sent, u64 bytes, bool open) {
    if (kind != Kind::Sending || open) {
        Present(Kind::Sending, tr("Sending"),
                tr("You can keep playing. If you close Lichii, it continues next time."), id);
        Fit();
    }
    amount->setText(tr("%1 of %2 MiB").arg(MiB(sent), MiB(bytes)));
    track->SetDone(bytes ? static_cast<double>(sent) / static_cast<double>(bytes) : 0);
    if (open) {
        show();
    }
}

void BugReportCard::ShowWaiting(const QString& id, bool offline) {
    if (kind == Kind::Waiting && offline == waiting_offline) {
        return;
    }
    waiting_offline = offline;
    Present(Kind::Waiting, tr("Saved for later"),
            offline ? tr("No connection right now. Lichii sends it when you’re back online.")
                    : tr("The server can’t take it right now. Lichii tries again by itself."),
            id);
    Fit();
}

void BugReportCard::ShowSent(const QString& id) {
    Present(Kind::Sent, tr("Sent"),
            tr("Mention this ID if you ask about it. It’s also in Settings, under Diagnostics."),
            id);
    Fit();
    show();
}

void BugReportCard::ShowSaved(const QString& body) {
    Present(Kind::Saved, tr("Saved"), body, {});
    Fit();
    show();
}

void BugReportCard::ShowCancelled() {
    Present(Kind::Cancelled, tr("Not sent"), tr("The ZIP is still on this PC."), {});
    Fit();
}

void BugReportCard::ShowFailed(const QString& body, bool can_retry) {
    Present(Kind::Failed, tr("Couldn’t send it"), body, {});
    retry->setVisible(can_retry);
    Fit();
    show();
}

bool BugReportCard::IsBusy() const {
    return isVisible() &&
           (kind == Kind::Preparing || kind == Kind::Sending || kind == Kind::Waiting);
}

void BugReportCard::Fit() {
    layout()->invalidate();
    layout()->activate();
    const QSize fitted{width(), heightForWidth(width())};
    setGeometry(QRect{Corner(area, fitted, CardShadow, qRound(EdgeGap * scale)), fitted});
}

bool BugReportCard::eventFilter(QObject* watched, QEvent* event) {
    if (isVisible() && (event->type() == QEvent::Move || event->type() == QEvent::Resize)) {
        Fit();
    }
    return QWidget::eventFilter(watched, event);
}

void BugReportCard::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const QRectF card = QRectF(rect().marginsRemoved(CardShadow)).adjusted(0.5, 0.5, -0.5, -0.5);
    const qreal radius = Spotlight::Radius::Dialog * scale;
    painter.setPen(Qt::NoPen);
    QColor shadow = Color::Shadow();
    for (int step = ShadowBlur; step > 0; --step) {
        const qreal t = 1.0 - qreal(step) / ShadowBlur;
        shadow.setAlphaF(0.05f * float(t * t));
        painter.setBrush(shadow);
        painter.drawRoundedRect(
            card.translated(0, ShadowDrop * t).adjusted(-step, -step, step, step), radius + step,
            radius + step);
    }
    painter.setPen(QPen(Color::Stroke(), 1));
    painter.setBrush(Color::DialogSolid());
    painter.drawRoundedRect(card, radius, radius);
}
