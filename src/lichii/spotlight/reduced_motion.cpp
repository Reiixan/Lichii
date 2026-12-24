// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/reduced_motion.h"

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#elif defined(__unix__)
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusReply>
#include <QMap>
#include <QVariantMap>
#endif

namespace Spotlight {

bool PrefersReducedMotion() {
#if defined(_WIN32)
    BOOL animations = TRUE;
    return SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animations, 0) && !animations;
#elif defined(__APPLE__)
    return CFPreferencesGetAppBooleanValue(CFSTR("reduceMotion"),
                                           CFSTR("com.apple.universalaccess"), nullptr);
#elif defined(__unix__)
    constexpr int TimeoutMs = 200;
    const QString portal = QStringLiteral("org.freedesktop.appearance");
    const QString gnome = QStringLiteral("org.gnome.desktop.interface");
    const QString kde = QStringLiteral("org.kde.kdeglobals.KDE");
    qDBusRegisterMetaType<QMap<QString, QVariantMap>>();
    auto call = QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.portal.Desktop"),
                                               QStringLiteral("/org/freedesktop/portal/desktop"),
                                               QStringLiteral("org.freedesktop.portal.Settings"),
                                               QStringLiteral("ReadAll"));
    call << QStringList{portal, gnome, kde};
    const QDBusReply<QMap<QString, QVariantMap>> reply =
        QDBusConnection::sessionBus().call(call, QDBus::Block, TimeoutMs);
    if (!reply.isValid()) {
        return false;
    }
    const auto settings = reply.value();
    const auto duration = settings[kde].value(QStringLiteral("AnimationDurationFactor"));
    return settings[portal].value(QStringLiteral("reduced-motion")).toUInt() == 1 ||
           !settings[gnome].value(QStringLiteral("enable-animations"), true).toBool() ||
           (duration.isValid() && duration.toDouble() == 0);
#else
    return false;
#endif
}

} // namespace Spotlight
