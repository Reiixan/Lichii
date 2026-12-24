// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QKeyEvent>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QSignalBlocker>
#include <QStandardPaths>

#include "lichii/game_dialog_layout.h"
#include "qt_common/abstract/file_picker.h"

namespace Spotlight {

class FilePicker final : public Dialog {
public:
    FilePicker(QWidget* parent, const QString& title, QFileDialog::FileMode mode_)
        : Dialog(QApplication::activeModalWidget() ? QApplication::activeModalWidget() : parent),
          mode{mode_} {
        setWindowTitle(title);
        SetIcon(u"folder-open", Color::Accent());
        SetBigPictureCardWidth(metrics.width);

        auto* body = new QVBoxLayout(this);
        body->setContentsMargins(0, 0, 0, 0);
        body->setSpacing(metrics.Gap());
        for (auto* combo : {places, filters}) {
            combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            combo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
            metrics.StyleField(combo);
            body->addWidget(combo);
        }
        places->setAccessibleName(tr("Location"));
        places->addItem(QString{});
        for (const auto location :
             {QStandardPaths::HomeLocation, QStandardPaths::DownloadLocation,
              QStandardPaths::DocumentsLocation, QStandardPaths::PicturesLocation,
              QStandardPaths::DesktopLocation}) {
            const auto path = QStandardPaths::writableLocation(location);
            if (QFileInfo(path).isDir() && places->findData(path) < 0) {
                places->addItem(QStandardPaths::displayName(location), path);
            }
        }
        for (const auto& drive : QDir::drives()) {
            places->addItem(QDir::toNativeSeparators(drive.filePath()), drive.filePath());
        }
        connect(places, &QComboBox::currentIndexChanged, this,
                [this](int index) { Browse(places->itemData(index).toString()); });
        filters->setAccessibleName(tr("File type"));
        connect(filters, &QComboBox::currentIndexChanged, this, [this] { Refresh(); });

        entries->setUniformItemSizes(true);
        entries->setTextElideMode(Qt::ElideMiddle);
        entries->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        entries->setIconSize(QSize(icon_size, icon_size));
        entries->setStyleSheet(QStringLiteral("QListWidget {font-size:%1px;} "
                                              "QListWidget::item {min-height:%2px;}")
                                   .arg(metrics.Text())
                                   .arg(metrics.Px(56, 40)));
        entries->setMinimumHeight(qMin(metrics.Px(380, 260), metrics.body_height / 2));
        body->addWidget(entries, 1);
        entries->installEventFilter(this);
        connect(entries, &QListWidget::itemActivated, this, &FilePicker::Activate);
        connect(entries, &QListWidget::itemChanged, this, &FilePicker::UpdateSelection);

        if (mode == QFileDialog::AnyFile) {
            name = new QLineEdit(this);
            name->setPlaceholderText(tr("File name"));
            metrics.StyleField(name);
            body->addWidget(name);
            connect(name, &QLineEdit::textChanged, this, &FilePicker::UpdateSelection);
        }
        auto* footer = new QHBoxLayout;
        hidden->setText(tr("Show hidden"));
        hidden->setStyleSheet(QStringLiteral("font-size:%1px;").arg(metrics.Text()));
        connect(hidden, &QCheckBox::toggled, this, [this] { Refresh(); });
        auto* actions = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
        const QString open = mode == QFileDialog::Directory ? tr("Select folder") : tr("Open");
        commit = actions->addButton(name ? tr("Save") : open, QDialogButtonBox::AcceptRole);
        for (auto* button : actions->buttons()) {
            metrics.StyleButton(button, true);
        }
        connect(actions, &QDialogButtonBox::accepted, this, &FilePicker::Commit);
        connect(actions, &QDialogButtonBox::rejected, this, &QDialog::reject);
        if (metrics.phone) {
            body->addWidget(hidden);
        } else {
            footer->addWidget(hidden);
        }
        footer->addStretch();
        footer->addWidget(actions);
        body->addLayout(footer);
        auto* cues = new BigPictureCueBar(this);
        cues->SetEmbedded(true);
        cues->SetFormFactor(metrics.tv ? BigPictureFormFactor::TV : BigPictureFormFactor::Tablet);
        cues->SetScale(metrics.scale);
        cues->SetCues({{ControllerGlyph::A, tr("Select")}, {ControllerGlyph::B, tr("Cancel")}});
        body->addWidget(cues);
    }

    QStringList Choose(const QString& initial, const QString& filter = {},
                       QString* selected_filter = nullptr) {
        {
            const QSignalBlocker block(filters);
            for (const auto& option : filter.split(QStringLiteral(";;"), Qt::SkipEmptyParts)) {
                filters->addItem(option.trimmed());
            }
            if (selected_filter && filters->findText(*selected_filter) >= 0) {
                filters->setCurrentText(*selected_filter);
            }
            filters->setVisible(filters->count() > 1);
        }
        const QFileInfo info(initial);
        const bool is_dir = !initial.isEmpty() && info.isDir();
        if (name && !is_dir) {
            name->setText(info.fileName());
        }
        const QFileInfo path(is_dir ? initial : info.path());
        Browse(!initial.isEmpty() && path.filePath() != QStringLiteral(".") && path.isDir() &&
                       path.isReadable()
                   ? path.absoluteFilePath()
                   : QDir::homePath());
        entries->setFocus(Qt::TabFocusReason);
        if (exec() != QDialog::Accepted) {
            return {};
        }
        if (selected_filter) {
            *selected_filter = filters->currentText();
        }
        return selection;
    }

private:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (watched == entries && event->type() == QEvent::KeyPress) {
            const int key = static_cast<QKeyEvent*>(event)->key();
            if (key == Qt::Key_Left) {
                entries->setCurrentRow(0);
                return true;
            }
            if (key == Qt::Key_Right && commit->isEnabled()) {
                commit->setFocus(Qt::TabFocusReason);
                return true;
            }
            if (key == Qt::Key_Return || key == Qt::Key_Enter) {
                if (auto* row = entries->currentItem()) {
                    Activate(row);
                }
                return true;
            }
        }
        return Dialog::eventFilter(watched, event);
    }

    QStringList Patterns() const {
        const auto filter = filters->currentText();
        QString patterns = filter.section(QLatin1Char('('), -1).section(QLatin1Char(')'), 0, 0);
        if (!filter.contains(QLatin1Char('('))) {
            patterns = filter.section(QLatin1Char(';'), -1);
        }
        return QDir::nameFiltersFromString(
            patterns.replace(QStringLiteral("*.*"), QStringLiteral("*")));
    }

    void Browse(const QString& path) {
        const QDir next(path);
        if (!next.exists() || !next.isReadable()) {
            QMessageBox::warning(this, windowTitle(), tr("Cannot open this folder."));
            places->setCurrentIndex(0);
            return;
        }
        const QString previous = entries->count() ? folder.path() : QString{};
        folder = next.absolutePath();
        const QSignalBlocker block(places);
        places->setCurrentIndex(0);
        places->setItemText(0, places->fontMetrics().elidedText(
                                   QDir::toNativeSeparators(folder.path()), Qt::ElideMiddle,
                                   metrics.content_width - metrics.Px(100, 70)));
        places->setItemData(0, folder.path());
        Refresh(previous);
    }

    void Refresh(const QString& previous = {}) {
        const QSignalBlocker block(entries);
        entries->clear();
        if (!folder.isRoot()) {
            auto* up = new QListWidgetItem(Icon(u"arrow-up", Color::TextSoft, icon_size),
                                           tr("Parent folder"), entries);
            up->setData(Qt::UserRole, QDir::cleanPath(folder.filePath(QStringLiteral(".."))));
        }
        QDir::Filters flags = QDir::AllDirs | QDir::NoDotAndDotDot;
        if (mode != QFileDialog::Directory) {
            flags |= QDir::Files;
        }
        if (hidden->isChecked()) {
            flags |= QDir::Hidden;
        }
        const auto items = folder.entryInfoList(Patterns(), flags,
                                                QDir::DirsFirst | QDir::Name | QDir::IgnoreCase);
        if (items.isEmpty()) {
            SetSubtitle(mode == QFileDialog::Directory ? tr("No subfolders")
                                                       : tr("No matching files or folders"));
        } else {
            SetSubtitle(filters->count() == 1 ? filters->currentText() : QString{});
        }
        const auto directory_icon = Icon(u"folder", Color::Accent, icon_size);
        const auto file_icon = Icon(u"file", Color::TextSoft, icon_size);
        for (const auto& info : items) {
            auto* row = new QListWidgetItem(info.isDir() ? directory_icon : file_icon,
                                            info.fileName(), entries);
            row->setData(Qt::UserRole, info.absoluteFilePath());
            if (mode == QFileDialog::ExistingFiles && info.isFile()) {
                row->setCheckState(Qt::Unchecked);
            }
            if (info.absoluteFilePath() == previous) {
                entries->setCurrentItem(row);
            }
        }
        if (!entries->currentItem()) {
            entries->setCurrentRow(0);
        }
        UpdateSelection();
    }

    void Activate(QListWidgetItem* row) {
        const QFileInfo info(row->data(Qt::UserRole).toString());
        if (info.isDir()) {
            Browse(info.filePath());
            entries->setFocus(Qt::TabFocusReason);
        } else if (!info.isFile()) {
            QMessageBox::warning(this, windowTitle(), tr("This item is no longer available."));
            Refresh();
        } else if (name) {
            name->setText(info.fileName());
            name->setFocus(Qt::TabFocusReason);
        } else if (mode == QFileDialog::ExistingFiles) {
            row->setCheckState(row->checkState() == Qt::Checked ? Qt::Unchecked : Qt::Checked);
        } else if (mode == QFileDialog::ExistingFile) {
            selection = {info.filePath()};
            accept();
        }
    }

    void UpdateSelection() {
        if (mode == QFileDialog::ExistingFiles) {
            selection.clear();
            for (int i = 0; i < entries->count(); ++i) {
                auto* row = entries->item(i);
                if (row->checkState() == Qt::Checked) {
                    selection.append(row->data(Qt::UserRole).toString());
                }
            }
            commit->setText(tr("Open (%1)").arg(selection.size()));
            commit->setEnabled(!selection.isEmpty());
        } else if (name) {
            const QString file = name->text();
            commit->setEnabled(!file.trimmed().isEmpty() && file != QStringLiteral(".") &&
                               file != QStringLiteral("..") && QFileInfo(file).fileName() == file);
        } else if (mode == QFileDialog::ExistingFile) {
            commit->setEnabled(entries->currentItem() != nullptr);
        }
    }

    void Commit() {
        if (!QFileInfo(folder.path()).isDir()) {
            QMessageBox::warning(this, windowTitle(), tr("This folder is no longer available."));
            Browse(QDir::homePath());
            return;
        }
        if (mode == QFileDialog::ExistingFile) {
            Activate(entries->currentItem());
            return;
        }
        if (mode == QFileDialog::ExistingFiles) {
            for (const auto& file : selection) {
                if (!QFileInfo(file).isFile()) {
                    QMessageBox::warning(this, windowTitle(),
                                         tr("A selected file is no longer available."));
                    Refresh();
                    return;
                }
            }
        }
        if (name) {
            QString file = name->text();
            const QStringList patterns = Patterns();
            if (patterns.size() == 1 && patterns.first().startsWith(QStringLiteral("*."))) {
                const QString suffix = patterns.first().mid(1);
                if (!file.endsWith(suffix, Qt::CaseInsensitive)) {
                    file += suffix;
                }
            }
            const QFileInfo target(folder, file);
            if (target.isDir()) {
                QMessageBox::warning(this, windowTitle(), tr("A folder already has this name."));
                return;
            }
            if (target.exists() || target.isSymLink()) {
                QMessageBox prompt(QMessageBox::Question, tr("Replace file?"),
                                   tr("Replace “%1”?").arg(file),
                                   QMessageBox::Yes | QMessageBox::No, this);
                prompt.setTextFormat(Qt::PlainText);
                prompt.setDefaultButton(QMessageBox::No);
                if (prompt.exec() != QMessageBox::Yes) {
                    return;
                }
            }
            selection = {target.filePath()};
        } else if (mode == QFileDialog::Directory) {
            selection = {folder.path()};
        }
        accept();
    }

    const QFileDialog::FileMode mode;
    const GameDialogLayout metrics{this};
    const int icon_size = metrics.Px(30, 21);
    QComboBox* places = new QComboBox(this);
    QComboBox* filters = new QComboBox(this);
    QListWidget* entries = new QListWidget(this);
    QCheckBox* hidden = new QCheckBox(this);
    QLineEdit* name = nullptr;
    QPushButton* commit;
    QDir folder;
    QStringList selection;
};

} // namespace Spotlight

namespace QtCommon::FilePicker {

QString ChooseOpenFile(QWidget* parent, const QString& title, const QString& dir,
                        const QString& filter, QString* selected_filter) {
    if (!Spotlight::IsBigPictureActive()) {
        return QFileDialog::getOpenFileName(parent, title, dir, filter, selected_filter);
    }
    return Spotlight::FilePicker(parent, title, QFileDialog::ExistingFile)
        .Choose(dir, filter, selected_filter)
        .value(0);
}

QStringList GetOpenFileNames(QWidget* parent, const QString& title, const QString& dir,
                             const QString& filter, QString* selected_filter) {
    if (!Spotlight::IsBigPictureActive()) {
        return QFileDialog::getOpenFileNames(parent, title, dir, filter, selected_filter);
    }
    return Spotlight::FilePicker(parent, title, QFileDialog::ExistingFiles)
        .Choose(dir, filter, selected_filter);
}

QString ChooseSaveFile(QWidget* parent, const QString& title, const QString& dir,
                        const QString& filter, QString* selected_filter) {
    if (!Spotlight::IsBigPictureActive()) {
        return QFileDialog::getSaveFileName(parent, title, dir, filter, selected_filter);
    }
    return Spotlight::FilePicker(parent, title, QFileDialog::AnyFile)
        .Choose(dir, filter, selected_filter)
        .value(0);
}

QString GetExistingDirectory(QWidget* parent, const QString& title, const QString& dir) {
    if (!Spotlight::IsBigPictureActive()) {
        return QFileDialog::getExistingDirectory(parent, title, dir);
    }
    return Spotlight::FilePicker(parent, title, QFileDialog::Directory).Choose(dir).value(0);
}

} // namespace QtCommon::FilePicker
