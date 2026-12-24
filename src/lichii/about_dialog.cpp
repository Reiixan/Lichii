// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <utility>
#include <QAbstractButton>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QUrl>
#include <QVBoxLayout>
#include <fmt/ranges.h>
#include "common/scm_rev.h"
#include "lichii/about_dialog.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"
#include "lichii/tools_dialog_layout.h"

namespace {

QLabel* AboutLabel(QWidget* parent, const QString& name, const QFont& font, const QColor& color) {
    auto* label = new QLabel(parent);
    label->setObjectName(name);
    label->setFont(font);
    label->setWordWrap(true);
    Spotlight::SetTextColor(label, color);
    return label;
}

// A row of the links card: an external-link glyph and the link's name.
class LinkRow final : public QAbstractButton {
public:
    LinkRow(const QString& text, const QString& url, QStringView icon, QWidget* parent)
        : QAbstractButton(parent), glyph(icon) {
        setText(text);
        setToolTip(url);
        setAccessibleName(text);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::TabFocus);
        setFont(Spotlight::Font(look.active ? look.Px(21, 14, 15) : 13, 600));
        setMinimumHeight(look.active ? look.Px(52, 36, 44) : 44);
        connect(this, &QAbstractButton::clicked, this,
                [url] { QDesktopServices::openUrl(QUrl(url)); });
    }

    QSize sizeHint() const override {
        return {14 + 17 + 12 + fontMetrics().horizontalAdvance(text()) + 14, 44};
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const bool focused = Spotlight::HasKeyboardFocus(this);
        const qreal shown = focused ? 1.0 : hover.Value();
        if (look.active) {
            const int size = look.Px(25, 17, 18);
            const int inset = look.Px(17, 11, 12);
            const int y = (height() - size) / 2;
            const int radius = look.Px(15, 10, 12);
            painter.setPen(Qt::NoPen);
            painter.setBrush(shown > 0 ? Spotlight::Color::ControlHover()
                                       : Spotlight::Color::FillFaint());
            painter.drawRoundedRect(rect(), radius, radius);
            if (focused) {
                Spotlight::PaintBigPictureFocusRing(painter, QRectF(rect()).adjusted(2, 2, -2, -2),
                                                     radius);
            }
            painter.drawPixmap(inset, y, Spotlight::IconPixmap(glyph, size, Spotlight::Color::Text(),
                                                               devicePixelRatioF()));
            painter.drawPixmap(width() - inset - size, y,
                               Spotlight::IconPixmap(u"caret-right", size,
                                                     Spotlight::Color::TextSecondary(),
                                                     devicePixelRatioF()));
            const int margin = inset + size + look.Px(15, 10, 10);
            const auto bounds = rect().adjusted(margin, 0, -margin, 0);
            painter.setPen(Spotlight::Color::Text());
            painter.drawText(bounds, Qt::AlignVCenter | Qt::AlignLeft,
                             fontMetrics().elidedText(text(), Qt::ElideRight, bounds.width()));
            return;
        }
        if (shown > 0) {
            QColor fill = Spotlight::Color::Fill();
            fill.setAlphaF(fill.alphaF() * float(shown));
            painter.setPen(focused ? QPen(Spotlight::Color::Text(), 1) : Qt::NoPen);
            painter.setBrush(fill);
            painter.drawRoundedRect(QRectF(rect()).adjusted(4.5, 2.5, -4.5, -2.5),
                                    Spotlight::Radius::Small, Spotlight::Radius::Small);
        }
        painter.drawPixmap(14, (height() - 17) / 2,
                           Spotlight::IconPixmap(u"arrow-square-out", 17, Spotlight::Color::Info(),
                                                 devicePixelRatioF()));
        painter.setPen(Spotlight::Color::Text());
        painter.drawText(rect().adjusted(14 + 17 + 12, 0, -14, 0), Qt::AlignVCenter | Qt::AlignLeft,
                         text());
    }

    void enterEvent(QEnterEvent*) override {
        hover.SetHovered(true);
    }

    void leaveEvent(QEvent*) override {
        hover.SetHovered(false);
    }

private:
    const Spotlight::ToolsDialogLayout look{window()};
    const QStringView glyph;
    Spotlight::HoverFade hover{this};
};

QWidget* Divider(QWidget* parent) {
    auto* holder = new QWidget(parent);
    auto* layout = new QHBoxLayout(holder);
    layout->setContentsMargins(18, 0, 18, 0);
    auto* line = new QWidget(holder);
    line->setFixedHeight(1);
    line->setAttribute(Qt::WA_StyledBackground);
    line->setStyleSheet(QStringLiteral("background-color: %1;")
                            .arg(Spotlight::CssColor(Spotlight::Color::Divider())));
    layout->addWidget(line);
    return holder;
}

} // namespace

AboutDialog::AboutDialog(QWidget* parent) : Spotlight::Dialog(parent) {
    static const std::string build_id = std::string{Common::g_build_id};
    // Published builds show only their tag (build-N), so add the commit a report came from.
    static const std::string version =
        Common::g_is_dev_build
            ? std::string{Common::g_build_version}
            : fmt::format("{} ({:.10})", Common::g_build_version, Common::g_scm_rev);
    static const std::string lichii_build =
        fmt::format("{} | {} | {}", std::string{Common::g_build_name}, version,
                    std::string{Common::g_compiler_id});

    const auto override_build =
        fmt::format(fmt::runtime(std::string(Common::g_title_bar_format_idle)), build_id);
    const auto lichii_build_version = override_build.empty() ? lichii_build : override_build;

    setObjectName(QStringLiteral("AboutDialog"));
    setWindowTitle(tr("About Lichii"));
    const Spotlight::ToolsDialogLayout look(this);
    if (look.active) {
        SetIcon(u"info", Spotlight::Color::Accent());
        SetCardWidth(look.CardWidth(620));
    } else {
        setFixedWidth(540);
    }

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(look.active ? look.Px(22, 14, 14) : 14);

    auto* identity_row = new QHBoxLayout;
    identity_row->setSpacing(16);
    auto* logo = new QLabel(this);
    logo->setPixmap(QIcon::fromTheme(QStringLiteral("io.github.zortos293.lichii"),
                                     QIcon(QStringLiteral(":/img/lichii.ico")))
                        .pixmap(look.active ? look.Px(52, 36, 40) : 66));
    identity_row->addWidget(logo);
    auto* identity = new QVBoxLayout;
    identity->setSpacing(4);
    const auto label = QString::fromUtf8(Common::g_build_label);
    auto* name = new QLabel(label.isEmpty() ? QStringLiteral("Lichii") : label, this);
    name->setFont(Spotlight::DisplayFont(look.active ? look.Px(25, 17, 18)
                                                     : label.isEmpty() ? 34 : 19));
    name->setWordWrap(true);
    identity->addWidget(name);
    QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    mono.setPixelSize(look.active ? look.Px(14, 12, 12) : 12);
    auto* build = AboutLabel(this, QStringLiteral("labelBuildInfo"), mono,
                             Spotlight::Color::TextSecondary());
    build->setTextFormat(Qt::PlainText);
    if (look.active) {
        build->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    }
    build->setTextInteractionFlags(Qt::TextSelectableByMouse);
    const auto date = QString::fromUtf8(Common::g_build_date).left(10);
    if (label.isEmpty()) {
        build->setText(
            QStringLiteral("%1 (%2)").arg(QString::fromStdString(lichii_build_version), date));
    } else {
        build->setText(QStringLiteral("%1 | %2 (%3)\n%4")
                           .arg(QString::fromUtf8(Common::g_build_release_tag),
                                QString::fromUtf8(Common::g_compiler_id), date,
                                QString::fromUtf8(Common::g_scm_rev)));
    }
    identity->addWidget(build);
    identity_row->addLayout(identity, 1);
    layout->addLayout(identity_row);

    const auto copy = Spotlight::Font(look.active ? look.Px(21, 14, 15) : 13, 400);
    const auto ink = look.active ? Spotlight::Color::TextSoft() : Spotlight::Color::TextSecondary();
    auto* about = AboutLabel(this, QStringLiteral("labelAbout"), copy, ink);
    about->setText(tr("Lichii is an experimental open-source emulator for the Nintendo Switch 2, "
                      "based on Eglantine and Eden.\n\nThis software should not be used to play "
                      "games you have not legally obtained."));
    layout->addWidget(about);

    auto* links = new QWidget(this);
    links->setObjectName(QStringLiteral("aboutLinks"));
    links->setAttribute(Qt::WA_StyledBackground);
    links->setStyleSheet(
        QStringLiteral("#aboutLinks { background-color: rgba(255, 255, 255, 13); "
                       "border: 1px solid rgba(255, 255, 255, 20); border-radius: 18px; }"));
    auto* links_layout = new QVBoxLayout(links);
    links_layout->setContentsMargins(0, 0, 0, 0);
    if (look.active) {
        links->setStyleSheet({});
    }
    links_layout->setSpacing(look.active ? look.Px(7, 5, 5) : 0);
    struct Link {
        QString text;
        QString url;
        QStringView icon;
    };
    const Link link_targets[] = {
        {tr("Source Code"), QStringLiteral("https://github.com/zortos293/Eglantine"), u"github-logo"},
        {tr("Report an Issue"), QStringLiteral("https://github.com/zortos293/Eglantine/issues"),
         u"bug"},
        {tr("Credits and License"),
         QStringLiteral("https://github.com/zortos293/Eglantine#credits-and-license"), u"info"},
    };
    for (const auto& [text, url, icon] : link_targets) {
        if (!look.active && links_layout->count() > 0) {
            links_layout->addWidget(Divider(links));
        }
        links_layout->addWidget(new LinkRow(text, url, icon, links));
    }
    layout->addWidget(links);

    auto* liability = AboutLabel(this, QStringLiteral("labelLiability"), copy, ink);
    liability->setText(tr("\"Nintendo Switch\" is a trademark of Nintendo. Lichii is not "
                          "affiliated with Nintendo in any way."));
    layout->addWidget(liability);

    if (look.active) {
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok);
        connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
        layout->addWidget(buttons);
        buttons->button(QDialogButtonBox::Ok)->setFocus();
        return;
    }
    auto* footer = new QHBoxLayout;
    footer->setContentsMargins(0, 12, 0, 0);
    footer->addStretch(1);
    auto* done = new Spotlight::PillButton(tr("OK"), {}, Spotlight::PillButton::Kind::Accent, 40,
                                           this);
    done->setFont(Spotlight::Font(14, 600));
    connect(done, &QAbstractButton::clicked, this, &QDialog::accept);
    footer->addWidget(done);
    layout->addLayout(footer);
    done->setFocus();
}
