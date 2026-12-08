// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Which Qt Quick Controls style and which platform theme Seabass asks for
// on a Linux desktop, and the font sizes it makes of the platform's.

#include <QByteArray>

#include <cstdlib>
#include <iostream>

#include "gui/linux_desktop.hpp"

using namespace seabass::gui;

namespace
{

void check(bool ok, const char *what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        std::exit(1);
    }
}

}  // namespace

int main()
{
    // Plasma, as it and others announce themselves.
    for (const char *name : {"KDE", "kde", "neon:KDE", "KDE:wayland"}) {
        check(isPlasma({name, {}, false}), name);
    }
    for (const char *name : {"GNOME", "ubuntu:GNOME", "XFCE", "X-Cinnamon", "sway", "Hyprland", "NOTKDE"}) {
        check(!isPlasma({name, {}, false}), name);
    }
    check(!isPlasma({{}, {}, false}), "a session that says nothing is not Plasma");
    check(isPlasma({{}, "true", false}), "KDE_FULL_SESSION decides where XDG_CURRENT_DESKTOP is unset");
    check(!isPlasma({"GNOME", "true", false}), "and only there");

    // The style: on Plasma exactly what it was, elsewhere SeabassStyle.
    check(linuxControlsStyle({"KDE", "true", false}).isEmpty(), "Plasma picks its own style");
    check(linuxControlsStyle({"KDE", "true", true}) == "org.kde.desktop", "an AppImage on Plasma asks for it by name");
    for (const char *name : {"ubuntu:GNOME", "XFCE", "X-Cinnamon", "sway", ""}) {
        check(linuxControlsStyle({name, {}, false}) == "SeabassStyle", name);
        check(linuxControlsStyle({name, {}, true}) == "SeabassStyle", name);
    }

    // The platform theme: only an AppImage, only with a portal that can
    // open a file dialog, never over the user's own.
    const LinuxSession gnome{"ubuntu:GNOME", {}, true};
    check(appImagePlatformTheme(gnome, "gtk2", true) == "xdgdesktopportal", "linuxdeploy's gtk2 is replaced");
    check(appImagePlatformTheme({"sway", {}, true}, {}, true) == "xdgdesktopportal", "and so is nothing at all");
    check(appImagePlatformTheme(gnome, "gtk2", false) == "gtk2", "not without a portal");
    check(appImagePlatformTheme(gnome, "qt6ct", true) == "qt6ct", "not a theme the user named");
    check(appImagePlatformTheme({"KDE", "true", true}, {}, true) == "xdgdesktopportal", "on Plasma too");
    check(appImagePlatformTheme({"ubuntu:GNOME", {}, false}, {}, true).isEmpty(), "not outside an AppImage");

    // What a program started from Seabass finds: the session's own.
    qputenv("QT_QPA_PLATFORMTHEME", "gtk2");
    qunsetenv("QT_QUICK_CONTROLS_STYLE");
    const SessionStyleVariables session;
    qputenv("QT_QPA_PLATFORMTHEME", "xdgdesktopportal");
    qputenv("QT_QUICK_CONTROLS_STYLE", "SeabassStyle");
    session.restore();
    check(qgetenv("QT_QPA_PLATFORMTHEME") == "gtk2", "a variable that was set is put back");
    check(!qEnvironmentVariableIsSet("QT_QUICK_CONTROLS_STYLE"), "one that was not is unset again");

    // The font sizes.
    const auto same = [](FontSizes a, FontSizes b) { return a.general == b.general && a.smallest == b.smallest; };
    check(same(linuxFontSizes({10, 8}), {10, 8}), "Plasma's sizes stay");
    check(same(linuxFontSizes({11, 11}), {11, 11}), "GNOME's through the GTK theme stay");
    check(same(linuxFontSizes({9, 12}), {10, 8}), "a small font larger than the general one is no answer");
    check(same(linuxFontSizes({11, 12}), {11, 8}), "and a general size above 10 is kept");
    check(same(linuxFontSizes({-1, 12}), {-1, 12}), "a font set in pixels is left alone");

    std::cout << "linux_desktop_test: all passed\n";
    return 0;
}
