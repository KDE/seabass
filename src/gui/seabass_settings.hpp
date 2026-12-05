// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QSettings>
#include <QString>

namespace seabass::gui
{

// The one place "seabass"/"seabass" QSettings gets constructed, used by
// AppSettingsController, main.cpp's exportMaterialPalette() and
// MediaController's opened-folders store alike -- and by the QML and
// open_folder tests that sandbox it, so a test's redirect actually
// reaches every one of them the same way.
//
// QSettings(organization, application) -- the two-argument constructor
// every one of those used before this existed -- is documented to fall
// back to QSettings::defaultFormat() when no format is given. On this
// Qt6/Windows build it does not: measured directly (a small standalone
// probe, both before and after calling QSettings::setDefaultFormat(
// IniFormat)), that constructor's QSettings::format() reads back
// NativeFormat regardless, and QSettings::fileName() keeps resolving to
// the registry (\HKEY_CURRENT_USER\Software\seabass\seabass) even with
// defaultFormat() and setPath() both pointed elsewhere first. The
// four-argument constructor, given QSettings::defaultFormat() explicitly
// rather than left to resolve it internally, does honour that -- same
// probe, only the constructor call changed, correctly resolves under
// setPath()'s redirected directory. Whatever the four-argument overload
// does differently isn't established here; the difference in behaviour
// is.
//
// A caller that never redirects the format (every real run of the app)
// gets QSettings::defaultFormat()'s untouched value, NativeFormat, which
// is exactly what the two-argument constructor would have produced --
// this changes nothing about where a real user's settings live.
//
// Under SEABASS_HOME, the settings go where everything else Seabass
// keeps on the computer goes (infrastructure/paths/seabass_paths.hpp):
// an INI file under it. The test suite sets SEABASS_HOME for every test
// so that a run can never write into the real tree, and redirects
// XDG_CONFIG_HOME besides, which the native store reads on Linux only:
// CFPreferences on macOS and the registry on Windows read no environment
// variable, so a test that merely constructed a controller wrote the
// developer's own preferences, and read what an earlier run had left
// there (#201: a tempo range one test sets, and never found again on a
// Mac at its default). Read on every call rather than cached, as
// localRoot() is: a test sets it before its first QSettings.
inline QSettings openSeabassSettings(QObject *parent = nullptr)
{
    const QString home = qEnvironmentVariable("SEABASS_HOME");
    if (!home.isEmpty()) {
        return QSettings(home + QStringLiteral("/config/seabass.ini"), QSettings::IniFormat, parent);
    }
    return QSettings(QSettings::defaultFormat(), QSettings::UserScope, QStringLiteral("seabass"),
                      QStringLiteral("seabass"), parent);
}

// Whether "Match System Theme" is offered in Preferences. It is not:
// the Material palette it switches to does not carry the app's own
// colours through (AppSettingsPage.qml hides the choice).
inline constexpr bool SystemThemeOffered = false;

// The useSystemTheme the app starts with, from the settings store: the
// one rule both main() (the controls style, KDE's colour scheme and the
// Windows colour scheme hint, all fixed before any QML loads) and
// AppSettingsController (Theme and Material.theme) read, so the two
// cannot disagree. While the choice is not offered, a value stored when
// it was is left in the store but not applied: everyone gets Kelp.
inline bool startupUseSystemTheme(const QSettings &settings)
{
    return SystemThemeOffered && settings.value(QStringLiteral("useSystemTheme"), false).toBool();
}

}  // namespace seabass::gui
