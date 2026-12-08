// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QByteArray>
#include <QList>

#include <utility>

namespace seabass::gui
{

// What a Linux desktop session says about itself, read from the
// environment once so the choices below are pure.
struct LinuxSession
{
    QByteArray currentDesktop;   // XDG_CURRENT_DESKTOP, "ubuntu:GNOME"
    QByteArray kdeFullSession;   // KDE_FULL_SESSION, "true" under Plasma
    bool insideAppImage = false;  // APPIMAGE, set by the AppImage runtime

    static LinuxSession fromEnvironment();
};

// Plasma: "KDE" is one of XDG_CURRENT_DESKTOP's colon-separated names.
// Only where that is unset does KDE_FULL_SESSION decide, the order Qt
// itself asks in. GNOME, Xfce, Cinnamon, sway and a session that says
// nothing are not Plasma.
bool isPlasma(const LinuxSession &session);

// The Qt Quick Controls style to ask for; empty leaves the choice to Qt.
//
// On Plasma nothing is asked for and Plasma's platform theme picks
// org.kde.desktop. An AppImage cannot load that plugin, so there it is
// asked for by name. Anywhere else SeabassStyle, as on macOS: Qt would
// take Fusion, and org.kde.desktop without Plasma's settings paints with
// Fusion too, which draws the text of an icon-only button over its icon.
QByteArray linuxControlsStyle(const LinuxSession &session);

// The platform theme an AppImage should run under, given
// QT_QPA_PLATFORMTHEME as it is; the same value back means leave it.
//
// An AppImage has neither GNOME's nor Plasma's plugin, which left Qt's
// own file dialog, with pale text on white in its path bar, on both.
// (linuxdeploy's start script sets "gtk2" on GNOME and Xfce, a plugin no
// Qt 6 AppImage carries either.) The portal's plugin is in the AppImage
// and opens the desktop's own dialog; fonts and colours stay what they
// were. Only with a portal that answers: without one its dialogs never
// open at all. A theme the user named stays.
QByteArray appImagePlatformTheme(const LinuxSession &session, const QByteArray &current, bool portalHasFileChooser);

// Applies appImagePlatformTheme(). Before the QGuiApplication exists.
void applyAppImagePlatformTheme();

// The style and platform theme variables as the session had them. Seabass
// sets them for itself, and a program it starts inherits them: a browser
// or file manager opened from it would look for SeabassStyle too. So main()
// puts them back once Qt has read them, which is when Main.qml is loaded.
class SessionStyleVariables
{
public:
    SessionStyleVariables();
    void restore() const;

private:
    QList<std::pair<const char *, QByteArray>> m_values;
};

// The point sizes of the interface font and of the smallest readable one,
// from what the platform theme says. A theme that names no small font
// gets Qt's 12 point default as its answer, and next to a general font of
// 9 that is no floor: Theme's text came out at 12 and every control at 9.
// Then the sizes are Plasma's defaults, 10 and 8, or the theme's general
// size where it is larger.
struct FontSizes
{
    qreal general = 0;
    qreal smallest = 0;
};
FontSizes linuxFontSizes(FontSizes fromTheme);

}  // namespace seabass::gui
