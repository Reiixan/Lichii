// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QFileInfo>
#include <QString>

namespace QtBaseTranslation {

/// The base name of Qt's own translation (qtbase_<language>) to load next to the app translation
/// loaded from app_qm_path: ":/languages/es.qm" gives "qtbase_es". QTranslator::load then tries
/// that name and shorter ones (qtbase_pt_BR, then qtbase_pt), so it stays in the app's language.
/// Empty when the app shows English (en.qm, which only holds plurals) or loaded nothing: Qt's
/// texts are English already. Taking the language from the file the app loaded, rather than
/// walking the system's languages again, keeps the two from differing: with the languages
/// en_US then es, the app loads en.qm and Qt's texts stay English too.
[[nodiscard]] inline QString NameFor(const QString& app_qm_path) {
    const QString language = QFileInfo(app_qm_path).completeBaseName();
    if (language.isEmpty() || language == QStringLiteral("en") ||
        language.startsWith(QStringLiteral("en_"))) {
        return {};
    }
    return QStringLiteral("qtbase_") + language;
}

} // namespace QtBaseTranslation
