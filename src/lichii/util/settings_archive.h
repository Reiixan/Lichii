// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <QString>
#include "frontend_common/settings_transfer.h"

/// The zip container of a settings file (FrontendCommon::SettingsTransfer).
namespace SettingsArchive {

/// Writes the entries as a zip at path, replacing a file there only after a complete write.
bool Write(const QString& path, const FrontendCommon::SettingsTransfer::Files& entries);

/// The entries of the zip at path, or nullopt when it can't be read as one or is far larger than
/// a settings file.
std::optional<FrontendCommon::SettingsTransfer::Files> Read(const QString& path);

} // namespace SettingsArchive
