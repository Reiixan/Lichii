// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QCoreApplication>
#include "frontend_common/settings_transfer.h"

class QWidget;

/// The dialogs around exporting and importing the settings (frontend_common/settings_transfer.h).
class SettingsTransferDialog {
    Q_DECLARE_TR_FUNCTIONS(SettingsTransferDialog)

public:
    /// Shows what an export holds and leaves out. True when the user goes on to pick a file.
    static bool AskExport(QWidget* parent, const FrontendCommon::SettingsTransfer::Bundle& bundle);

    /// A settings file of this install can't be read, so nothing is exported.
    static void ShowReadFailed(QWidget* parent);
    static void ShowExported(QWidget* parent, const QString& path);
    static void ShowExportFailed(QWidget* parent, const QString& path);

    /// Says why a file can't be imported; the settings stay as they are.
    static void ShowOpenError(QWidget* parent,
                              const FrontendCommon::SettingsTransfer::Opened& opened);

    /// Shows what importing the file changes. True when the user imports it.
    static bool AskImport(QWidget* parent, const FrontendCommon::SettingsTransfer::Manifest& source,
                          const FrontendCommon::SettingsTransfer::ImportPlan& plan);

    static void ShowImported(QWidget* parent,
                             const FrontendCommon::SettingsTransfer::ImportPlan& plan);
    static void ShowImportFailed(QWidget* parent);

    /// Asks whether to put back the settings from before the last import.
    static bool AskUndo(QWidget* parent);
    static void ShowUndone(QWidget* parent, bool restored);
};
