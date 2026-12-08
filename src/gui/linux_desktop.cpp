// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/linux_desktop.hpp"

#include <QtGlobal>

#include <algorithm>

#ifdef Q_OS_LINUX
#include <QDBusConnection>
#include <QDBusMessage>
#endif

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

QByteArray appImagePlatformTheme(const LinuxSession &session, const QByteArray &current, bool portalHasFileChooser)
{
    const bool usersOwn = !current.isEmpty() && current != "gtk2";
    if (!session.insideAppImage || usersOwn || !portalHasFileChooser) {
        return current;
    }
    return "xdgdesktopportal";
}

#ifdef Q_OS_LINUX
namespace
{

// Asks for the FileChooser interface, not just for the portal: a portal
// with no backend for it (sway with only the wlroots one) runs and cannot
// open a dialog. Two seconds at most, for a portal that hangs on start.
bool portalHasFileChooser()
{
    const QString name = QStringLiteral("seabass-portal-check");
    bool answered = false;
    {
        // A connection of its own: the shared session bus must not be
        // opened before the application exists.
        QDBusConnection bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, name);
        if (bus.isConnected()) {
            QDBusMessage get = QDBusMessage::createMethodCall(
                QStringLiteral("org.freedesktop.portal.Desktop"), QStringLiteral("/org/freedesktop/portal/desktop"),
                QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
            get << QStringLiteral("org.freedesktop.portal.FileChooser") << QStringLiteral("version");
            answered = bus.call(get, QDBus::Block, 2000).type() == QDBusMessage::ReplyMessage;
        }
    }
    QDBusConnection::disconnectFromBus(name);
    return answered;
}

}  // namespace
#endif

void applyAppImagePlatformTheme()
{
#ifdef Q_OS_LINUX
    const LinuxSession session = LinuxSession::fromEnvironment();
    const QByteArray current = qgetenv("QT_QPA_PLATFORMTHEME");
    // The portal is asked only where its answer can change anything.
    if (appImagePlatformTheme(session, current, true) == current) {
        return;
    }
    const QByteArray theme = appImagePlatformTheme(session, current, portalHasFileChooser());
    if (theme != current) {
        qputenv("QT_QPA_PLATFORMTHEME", theme);
    }
#endif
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

FontSizes linuxFontSizes(FontSizes fromTheme)
{
    if (fromTheme.general <= 0 || fromTheme.smallest <= fromTheme.general) {
        return fromTheme;
    }
    return {std::max<qreal>(fromTheme.general, 10), 8};
}

}  // namespace seabass::gui
