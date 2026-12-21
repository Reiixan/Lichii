// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QDateTime>
#include <QDialogButtonBox>
#include <QDir>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPainter>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>
#include "lichii/settings_transfer_dialog.h"
#include "lichii/spotlight/dialog.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace ST = FrontendCommon::SettingsTransfer;

namespace {

struct Row {
    QString icon;
    QString title;
    QString detail;
    QColor detail_color;
};

class Divider : public QWidget {
public:
    Divider() {
        setFixedHeight(1);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter(this).fillRect(rect(), Spotlight::Color::Divider());
    }
};

// A rounded panel of rows, each an icon, a title and a detail under it. More rows than fit
// scroll inside it.
class RowList : public QWidget {
public:
    explicit RowList(const std::vector<Row>& rows, int visible_rows = 5) {
        constexpr int RowHeight = 52;

        auto* content = new QWidget;
        auto* column = new QVBoxLayout(content);
        column->setContentsMargins(0, 0, 0, 0);
        column->setSpacing(0);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (i != 0) {
                auto* inset = new QHBoxLayout;
                inset->setContentsMargins(18, 0, 18, 0);
                inset->addWidget(new Divider);
                column->addLayout(inset);
            }
            auto* row = new QHBoxLayout;
            row->setContentsMargins(16, 8, 16, 8);
            row->setSpacing(12);
            auto* icon = new QLabel;
            icon->setPixmap(Spotlight::Icon(rows[i].icon, Spotlight::Color::TextSecondary(), 18)
                                .pixmap(18, 18));
            icon->setAlignment(Qt::AlignTop);
            auto* text = new QVBoxLayout;
            text->setSpacing(2);
            auto* title = new QLabel(rows[i].title);
            title->setFont(Spotlight::Font(14, 500));
            title->setWordWrap(true);
            Spotlight::SetTextColor(title, Spotlight::Color::Text());
            text->addWidget(title);
            if (!rows[i].detail.isEmpty()) {
                auto* detail = new QLabel(rows[i].detail);
                detail->setFont(Spotlight::Font(12, 400));
                detail->setWordWrap(true);
                detail->setTextInteractionFlags(Qt::TextSelectableByMouse);
                Spotlight::SetTextColor(detail, rows[i].detail_color.isValid()
                                                    ? rows[i].detail_color
                                                    : Spotlight::Color::TextMuted());
                text->addWidget(detail);
            }
            row->addWidget(icon);
            row->addLayout(text, 1);
            auto* holder = new QWidget;
            holder->setMinimumHeight(RowHeight);
            holder->setLayout(row);
            column->addWidget(holder);
        }

        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(1, 1, 1, 1);
        if (static_cast<int>(rows.size()) <= visible_rows) {
            layout->addWidget(content);
            return;
        }
        auto* scroll = new QScrollArea;
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        scroll->setWidgetResizable(true);
        scroll->setWidget(content);
        scroll->viewport()->setAutoFillBackground(false);
        content->setAutoFillBackground(false);
        scroll->setFixedHeight(visible_rows * (RowHeight + 1) - 1 + RowHeight / 2);
        layout->addWidget(scroll);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(QPen(Spotlight::Color::StrokeSubtle(), 1));
        painter.setBrush(Spotlight::Color::FillFaint());
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5),
                                Spotlight::Radius::Inset, Spotlight::Radius::Inset);
    }
};

QLabel* Text(const QString& text, int size, const QColor& color, int weight = 400) {
    auto* label = new QLabel(text);
    label->setFont(Spotlight::Font(size, weight));
    label->setWordWrap(true);
    Spotlight::SetTextColor(label, color);
    return label;
}

struct Contents {
    bool global = false;
    bool switches = false;
    int games = 0;
    int games_replaced = 0;
    int input_profiles = 0;
};

Contents ContentsOf(const ST::Files& files) {
    Contents contents;
    for (const auto& [name, data] : files) {
        if (name == "qt-config.ini") {
            contents.global = true;
        } else if (name == "nx2_switches.txt") {
            contents.switches = true;
        } else if (name.starts_with("custom/")) {
            ++contents.games;
        } else {
            ++contents.input_profiles;
        }
    }
    return contents;
}

std::vector<Row> ContentRows(const Contents& contents, bool importing) {
    using D = SettingsTransferDialog;
    std::vector<Row> rows;
    if (contents.global) {
        rows.push_back({QStringLiteral("sliders-horizontal"),
                        D::tr("Settings"),
                        D::tr("Everything in Settings: graphics, audio, system, controls, hotkeys "
                              "and game folders"),
                        {}});
    }
    if (contents.games > 0) {
        QString detail = D::tr("Each game's own settings from Game settings");
        if (importing && contents.games_replaced > 0) {
            detail = contents.games_replaced == 1
                         ? D::tr("1 of them already has settings here, which it replaces; games "
                                 "not in the file keep theirs")
                         : D::tr("%1 of them already have settings here, which they replace; "
                                 "games not in the file keep theirs")
                               .arg(contents.games_replaced);
        } else if (importing) {
            detail = D::tr("Games not in the file keep their settings");
        }
        rows.push_back({QStringLiteral("game-controller"),
                        contents.games == 1
                            ? D::tr("Game settings for 1 game")
                            : D::tr("Game settings for %1 games").arg(contents.games),
                        detail,
                        {}});
    }
    if (contents.input_profiles > 0) {
        rows.push_back({QStringLiteral("keyboard"),
                        contents.input_profiles == 1
                            ? D::tr("1 input profile")
                            : D::tr("%1 input profiles").arg(contents.input_profiles),
                        D::tr("Saved controller mappings"),
                        {}});
    }
    if (contents.switches) {
        rows.push_back({QStringLiteral("file"),
                        D::tr("nx2_switches.txt"),
                        D::tr("The switches file in the settings folder"),
                        {}});
    }
    return rows;
}

// What a dropped path was, in the words Settings uses.
QString PathName(const ST::PathChange& change) {
    using D = SettingsTransferDialog;
    const QString key = QString::fromStdString(change.key);
    const auto has = [&](const char* name) { return key.contains(QLatin1String(name)); };
    if (change.file != "qt-config.ini") {
        return D::tr("A folder in %1").arg(QString::fromStdString(change.file));
    }
    if (has("gamedirs")) {
        return D::tr("Game folder");
    }
    if (has("external_content_dirs")) {
        return D::tr("Update and DLC folder");
    }
    if (has("nand_directory")) {
        return D::tr("NAND folder");
    }
    if (has("sdmc_directory")) {
        return D::tr("SD card folder");
    }
    if (has("save_directory")) {
        return D::tr("Save data folder");
    }
    if (has("load_directory")) {
        return D::tr("Mod folder");
    }
    if (has("screenshot_path")) {
        return D::tr("Screenshots folder");
    }
    if (has("ryujinx")) {
        return D::tr("Linked Ryujinx folder");
    }
    return D::tr("Folder setting %1").arg(key.section(QLatin1Char{'/'}, -1));
}

std::vector<Row> DroppedRows(const ST::ImportPlan& plan) {
    using D = SettingsTransferDialog;
    std::vector<Row> rows;
    for (const auto& change : plan.dropped) {
        const QString from = QDir::toNativeSeparators(QString::fromStdString(change.from));
        QString detail;
        if (change.to.empty()) {
            detail = D::tr("%1 is not on this PC, so it is left out").arg(from);
        } else {
            detail = D::tr("%1 is not on this PC; keeps %2")
                         .arg(from, QDir::toNativeSeparators(QString::fromStdString(change.to)));
        }
        rows.push_back(
            {QStringLiteral("folder"), PathName(change), detail, Spotlight::Color::WarningText()});
    }
    return rows;
}

QString SourceLine(const ST::Manifest& source) {
    using D = SettingsTransferDialog;
    QString build = QString::fromStdString(source.build);
    const QString revision = QString::fromStdString(source.revision).left(10);
    if (!revision.isEmpty() && !build.contains(revision)) {
        build = D::tr("%1 (%2)", "%1 is the build, %2 its commit").arg(build, revision);
    }
    const auto created = QDateTime::fromString(QString::fromStdString(source.created), Qt::ISODate);
    const QString when = created.isValid()
                             ? QLocale().toString(created.toLocalTime(), QLocale::ShortFormat)
                             : QString::fromStdString(source.created);
    return D::tr("Exported from %1 on %2, %3").arg(build, QString::fromStdString(source.os), when);
}

// Runs the card with the widgets above the buttons; returns the button the user clicked.
QAbstractButton* Show(Spotlight::Dialog& dialog, QStringView icon, const QColor& tint,
                      const QString& subtitle, const std::vector<QWidget*>& widgets,
                      QDialogButtonBox* buttons) {
    dialog.SetIcon(icon, tint);
    dialog.SetSubtitle(subtitle);
    dialog.SetCardWidth(580);

    auto* layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(12);
    for (auto* widget : widgets) {
        layout->addWidget(widget);
    }
    layout->addStretch();
    buttons->setContentsMargins(0, 6, 0, 0);
    layout->addWidget(buttons);
    for (auto* button : buttons->buttons()) {
        if (auto* push = qobject_cast<QPushButton*>(button); push && push->isDefault()) {
            push->setFocus();
        }
    }

    QAbstractButton* clicked = nullptr;
    QObject::connect(buttons, &QDialogButtonBox::clicked, &dialog, [&](QAbstractButton* button) {
        clicked = button;
        dialog.done(buttons->buttonRole(button) == QDialogButtonBox::AcceptRole
                        ? QDialog::Accepted
                        : QDialog::Rejected);
    });
    dialog.exec();
    return clicked;
}

QString NotIncluded() {
    return SettingsTransferDialog::tr(
        "Not included: saves, keys, firmware, installed games, NAND and SD card contents, mods, "
        "shader caches, logs, and sign-ins, tokens and API keys.");
}

} // namespace

bool SettingsTransferDialog::AskExport(QWidget* parent, const ST::Bundle& bundle) {
    Spotlight::Dialog dialog(parent);
    dialog.setWindowTitle(tr("Export settings"));
    auto* buttons = new QDialogButtonBox;
    auto* const save = buttons->addButton(tr("Export..."), QDialogButtonBox::AcceptRole);
    buttons->addButton(tr("Cancel"), QDialogButtonBox::RejectRole);
    save->setDefault(true);
    return Show(dialog, u"export", Spotlight::Color::Info(),
                tr("Save your settings to one file, then import it into a new Lichii install or "
                   "on another PC."),
                {new RowList(ContentRows(ContentsOf(bundle.files), false)),
                 Text(NotIncluded(), 12, Spotlight::Color::TextSecondary())},
                buttons) == save;
}

void SettingsTransferDialog::ShowExported(QWidget* parent, const QString& path) {
    Spotlight::Dialog dialog(parent);
    dialog.setWindowTitle(tr("Settings exported"));
    auto* location = Text(QDir::toNativeSeparators(path), 13, Spotlight::Color::Text(), 500);
    location->setTextInteractionFlags(Qt::TextSelectableByMouse);
    Show(dialog, u"check-circle", Spotlight::Color::Success(),
         tr("Your settings are saved in this file:"),
         {location, Text(tr("To use them, open Tools \u203a Import Settings... in the other Lichii "
                            "and pick this file."),
                         12, Spotlight::Color::TextSecondary())},
         new QDialogButtonBox(QDialogButtonBox::Ok));
}

void SettingsTransferDialog::ShowReadFailed(QWidget* parent) {
    QMessageBox::warning(parent, tr("Export settings"),
                         tr("A settings file can't be read, so nothing was exported. The log names "
                            "the file."));
}

void SettingsTransferDialog::ShowExportFailed(QWidget* parent, const QString& path) {
    QMessageBox::warning(parent, tr("Export settings"),
                         tr("The settings could not be saved to %1. Pick another folder.")
                             .arg(QDir::toNativeSeparators(path)));
}

void SettingsTransferDialog::ShowOpenError(QWidget* parent, const ST::Opened& opened) {
    if (opened.error == ST::OpenError::NewerFormat) {
        QMessageBox::warning(
            parent, tr("Import settings"),
            tr("This file comes from a newer Lichii (%1) and uses a settings format this build "
               "can't read (format %2; this build reads up to format %3). Update Lichii, then "
               "import it again.\n\nYour settings did not change.")
                .arg(QString::fromStdString(opened.manifest.build))
                .arg(opened.manifest.format_version)
                .arg(ST::FormatVersion));
        return;
    }
    QMessageBox::warning(parent, tr("Import settings"),
                         tr("This file is not a Lichii settings file, or it is damaged.\n\nYour "
                            "settings did not change."));
}

bool SettingsTransferDialog::AskImport(QWidget* parent, const ST::Manifest& source,
                                       const ST::ImportPlan& plan) {
    Spotlight::Dialog dialog(parent);
    dialog.setWindowTitle(tr("Import settings"));
    auto* buttons = new QDialogButtonBox;
    auto* const import = buttons->addButton(tr("Import"), QDialogButtonBox::AcceptRole);
    buttons->addButton(tr("Cancel"), QDialogButtonBox::RejectRole);
    import->setDefault(true);

    Contents contents = ContentsOf(plan.files);
    contents.games_replaced = plan.games_replaced;
    std::vector<QWidget*> widgets{new RowList(ContentRows(contents, true))};
    if (!plan.dropped.empty()) {
        widgets.push_back(
            Text(tr("Folders this PC doesn't have"), 13, Spotlight::Color::Text(), 600));
        widgets.push_back(new RowList(DroppedRows(plan), 3));
    }
    QString footer = tr("Lichii keeps a copy of your current settings: Tools \u203a Undo Settings "
                        "Import puts them back.");
    if (!plan.moved.empty()) {
        footer.prepend(tr("Folders inside the other install's Lichii folders use this install's "
                          "instead. "));
    }
    widgets.push_back(Text(footer, 12, Spotlight::Color::TextSecondary()));
    return Show(dialog, u"download-simple", Spotlight::Color::Info(), SourceLine(source), widgets,
                buttons) == import;
}

void SettingsTransferDialog::ShowImported(QWidget* parent, const ST::ImportPlan& plan) {
    Spotlight::Dialog dialog(parent);
    dialog.setWindowTitle(tr("Settings imported"));
    Contents contents = ContentsOf(plan.files);
    contents.games_replaced = plan.games_replaced;
    std::vector<QWidget*> widgets{new RowList(ContentRows(contents, true))};
    if (!plan.dropped.empty()) {
        widgets.push_back(
            Text(tr("Folders this PC doesn't have"), 13, Spotlight::Color::Text(), 600));
        widgets.push_back(new RowList(DroppedRows(plan), 3));
    }
    widgets.push_back(Text(tr("A few settings, such as the language, apply the next time Lichii "
                              "starts. To go back, use Tools \u203a Undo Settings Import."),
                           12, Spotlight::Color::TextSecondary()));
    Show(dialog, u"check-circle", Spotlight::Color::Success(),
         tr("Lichii now uses the imported settings."), widgets,
         new QDialogButtonBox(QDialogButtonBox::Ok));
}

void SettingsTransferDialog::ShowImportFailed(QWidget* parent) {
    QMessageBox::warning(parent, tr("Import settings"),
                         tr("The settings could not be imported: a current settings file can't be "
                            "copied, or the new ones can't be written. Your settings are as they "
                            "were; the log has the details."));
}

bool SettingsTransferDialog::AskUndo(QWidget* parent) {
    return QMessageBox::question(
               parent, tr("Undo settings import"),
               tr("Put back the settings you had before the last import? Changes made since "
                  "the import are lost."),
               QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Yes) == QMessageBox::Yes;
}

void SettingsTransferDialog::ShowUndone(QWidget* parent, bool restored) {
    if (restored) {
        QMessageBox::information(parent, tr("Undo settings import"),
                                 tr("Your settings from before the import are back."));
    } else {
        QMessageBox::warning(parent, tr("Undo settings import"),
                             tr("The previous settings could not be put back; the log has the "
                                "details."));
    }
}
