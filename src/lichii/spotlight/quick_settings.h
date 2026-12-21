// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>

class QWidget;

namespace Spotlight {

class SettingsPage;

void AddQuickSettings(SettingsPage* page, int category, QWidget* graphics, QWidget* extensions,
                      QWidget* system, bool resolution_locked,
                      std::function<void()> open_frame_rate,
                      std::function<void()> open_advanced_graphics);

void AddPictureAndFpsRows(SettingsPage* page, int category, QWidget* graphics,
                          bool resolution_locked);

} // namespace Spotlight
