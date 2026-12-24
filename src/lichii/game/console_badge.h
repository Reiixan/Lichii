// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QSize>
#include <QString>

#include "lichii/game/common.h"

class QPainter;
class QRect;

/// The chip that tells the consoles apart in the All library: the Switch symbol for a Switch 1
/// game, the symbol and its 2 for a Switch 2 game. The shapes differ, so it never relies on color.
namespace ConsoleBadge {

/// The chip's size; the compact one is for artwork too small for the full one.
QSize Size(Lichii::LibraryPlatform console, bool compact);

/// The console's name for tooltips and screen readers.
QString Name(Lichii::LibraryPlatform console);

/// Paints the chip in a rect of either Size.
void Paint(QPainter& painter, const QRect& rect, Lichii::LibraryPlatform console);

} // namespace ConsoleBadge
