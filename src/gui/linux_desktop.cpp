// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/linux_desktop.hpp"

#include <QtGlobal>

namespace seabass::gui
{

LinuxSession LinuxSession::fromEnvironment()
{
    return {qgetenv("XDG_CURRENT_DESKTOP"), qgetenv("KDE_FULL_SESSION"), !qEnvironmentVariableIsEmpty("APPIMAGE")};
}

bool isPlasma(const LinuxSession &session)
{
    if (session.currentDesktop.isEmpty()) {
        return !session.kdeFullSession.isEmpty();
    }
    const QList<QByteArray> names = session.currentDesktop.toUpper().split(':');
    return names.contains("KDE");
}

QByteArray linuxControlsStyle(const LinuxSession &session)
{
    if (!isPlasma(session)) {
        return "SeabassStyle";
    }
    return session.insideAppImage ? QByteArray("org.kde.desktop") : QByteArray();
}

SessionStyleVariables::SessionStyleVariables()
{
    for (const char *name : {"QT_QUICK_CONTROLS_STYLE", "QT_QUICK_CONTROLS_FALLBACK_STYLE", "QT_QPA_PLATFORMTHEME"}) {
        m_values.append({name, qgetenv(name)});
    }
}

void SessionStyleVariables::restore() const
{
    for (const auto &[name, value] : m_values) {
        if (value.isEmpty()) {
            qunsetenv(name);
        } else {
            qputenv(name, value);
        }
    }
}

}  // namespace seabass::gui
