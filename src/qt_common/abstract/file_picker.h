// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QStringList>

class QWidget;

namespace QtCommon::FilePicker {

QString ChooseOpenFile(QWidget* parent, const QString& title, const QString& dir,
                        const QString& filter, QString* selected_filter = nullptr);
QStringList GetOpenFileNames(QWidget* parent, const QString& title, const QString& dir,
                             const QString& filter, QString* selected_filter = nullptr);
QString ChooseSaveFile(QWidget* parent, const QString& title, const QString& dir,
                        const QString& filter = {}, QString* selected_filter = nullptr);
QString GetExistingDirectory(QWidget* parent, const QString& title, const QString& dir = {});

} // namespace QtCommon::FilePicker
