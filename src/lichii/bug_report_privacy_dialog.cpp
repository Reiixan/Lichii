// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QFile>
#include <QLabel>
#include <QScreen>
#include <QScrollArea>
#include <QVBoxLayout>

#include "lichii/bug_report_privacy_dialog.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"
#include "lichii/tools_dialog_layout.h"

namespace {

constexpr int CardWidth = 560;
constexpr int MaxHeight = 720;

QLabel* MakeLabel(const QString& text, const QFont& font, const QColor& color) {
    auto* const label = new QLabel(text);
    label->setTextFormat(Qt::MarkdownText);
    label->setFont(font);
    label->setWordWrap(true);
    label->setTextInteractionFlags(Qt::TextBrowserInteraction);
    label->setOpenExternalLinks(true);
    Spotlight::SetTextColor(label, color);
    QPalette palette = label->palette();
    palette.setColor(QPalette::Link, Spotlight::Color::Accent());
    label->setPalette(palette);
    return label;
}

} // namespace

BugReportPrivacyDialog::BugReportPrivacyDialog(QWidget* parent) : Spotlight::Dialog(parent) {
    setObjectName(QStringLiteral("BugReportPrivacyDialog"));
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowModality(Qt::WindowModal);
    setWindowTitle(tr("Privacy of bug reports"));
    SetIcon(u"lock-simple", Spotlight::Color::Accent());
    const Spotlight::ToolsDialogLayout look(this);
    SetCardWidth(look.CardWidth(CardWidth, 1100, 700));

    auto* const root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    auto* const scroll = new QScrollArea;
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    // The arrow keys scroll at once.
    scroll->setFocusPolicy(Qt::StrongFocus);
    root->addWidget(scroll);

    auto* const content = new QWidget;
    auto* const column = new QVBoxLayout(content);
    column->setContentsMargins(0, 0, 14, 0);
    column->setSpacing(6);

    QFile file{QStringLiteral(":/bug-report/privacy.md")};
    const QString text =
        file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString{};
    const int size = look.active ? look.Px(20, 14, 14) : 13;
    const int heading_size = look.active ? look.Px(22, 15, 15) : 15;
    // The page's own title is the window's.
    const QStringList sections = text.section(QLatin1Char('\n'), 1).split(QStringLiteral("\n## "));
    for (qsizetype i = 0; i < sections.size(); ++i) {
        if (i != 0) {
            column->addSpacing(12);
            column->addWidget(MakeLabel(sections[i].section(QLatin1Char('\n'), 0, 0),
                                        Spotlight::Font(heading_size, 600),
                                        Spotlight::Color::Text()));
        }
        column->addWidget(
            MakeLabel(i == 0 ? sections[i] : sections[i].section(QLatin1Char('\n'), 1),
                      Spotlight::Font(size, 400), Spotlight::Color::TextSoft()));
    }
    column->addStretch(1);
    scroll->setWidget(content);
    scroll->viewport()->setAutoFillBackground(false);
    content->setAutoFillBackground(false);

    if (!look.active) {
        // In the middle of Lichii's window, not of the panel in its corner.
        const QWidget* over = parent->window();
        if (over->parentWidget()) {
            over = over->parentWidget()->window();
        }
        const QRect room = over->screen()->availableGeometry();
        resize(width(), std::min(MaxHeight, room.height() * 9 / 10));
        const QPoint corner = over->frameGeometry().center() - rect().center();
        move(std::max(room.left(), std::min(corner.x(), room.right() + 1 - width())),
             std::max(room.top(), std::min(corner.y(), room.bottom() + 1 - height())));
    }
    scroll->setFocus();
}

void BugReportPrivacyDialog::Open(QWidget* parent) {
    (new BugReportPrivacyDialog(parent))->ShowWithControllerFocus();
}

void BugReportPrivacyDialog::AddSettingsRow(Spotlight::SettingsPage& page, int category) {
    auto* const read =
        new Spotlight::PillButton(tr("Read"), {}, Spotlight::PillButton::Kind::Control, 32);
    connect(read, &QAbstractButton::clicked, &page, [&page] { Open(page.window()); });
    page.AddAdvancedRow(category, QString::fromLatin1(SettingsKey), tr("Privacy"),
                        tr("What a report holds, who sees it and how to delete it"), read);
}
