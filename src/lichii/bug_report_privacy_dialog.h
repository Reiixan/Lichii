// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lichii/spotlight/dialog.h"

namespace Spotlight {
class SettingsPage;
}

/// What a bug report holds, who sees it and how to get it deleted. The text, with the contact, is
/// docs/nx2/bug-report-privacy.md, built into Lichii.
class BugReportPrivacyDialog final : public Spotlight::Dialog {
    Q_OBJECT

public:
    /// The key of the settings row, for the section that lists it
    static constexpr char SettingsKey[] = "bug_report_privacy";

    explicit BugReportPrivacyDialog(QWidget* parent);

    static void Open(QWidget* parent);
    static void AddSettingsRow(Spotlight::SettingsPage& page, int category);
};
