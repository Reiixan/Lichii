// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <string_view>
#include "common/common_types.h"

class QMenu;

namespace PcTrial {

enum class Stage { Global, PerGame, BeforeLoad };

[[nodiscard]] bool SettingsLocked();
void LockSettingsMenu(QMenu& menu);
[[nodiscard]] bool Check(Stage stage, std::string_view filename = {}, u64 title = 0);
[[nodiscard]] std::optional<bool> SupervisedClose(u64 title);

} // namespace PcTrial
