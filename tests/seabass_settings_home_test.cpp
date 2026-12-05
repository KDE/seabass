// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// SEABASS_HOME redirects everything Seabass keeps on the computer, the
// settings included: under it, openSeabassSettings() reads and writes an
// INI file there, on every platform. The test suite relies on that for
// every test it runs. XDG_CONFIG_HOME, the other redirect it sets, only
// reaches a native store that is a file under it, which is Linux's:
// CFPreferences on macOS and the registry on Windows read no environment
// variable, so a test that merely constructed a controller wrote the
// developer's own preferences, and the next run read them (#201: the
// tempo range track_import_controller_test sets stayed set on a Mac,
// and its "default" tempo came out doubled).

#include <QCoreApplication>
#include <QSettings>
#include <QString>

#include <cassert>
#include <filesystem>
#include <iostream>

#include "gui/seabass_settings.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using seabass::gui::openSeabassSettings;

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const fs::path home = seabass::testing::scratchRoot() / "seabass_settings_home";
    fs::remove_all(home);
    fs::create_directories(home);
    qputenv("SEABASS_HOME", QByteArray::fromStdString(seabass::pathToUtf8(home)));

    QString file;
    {
        QSettings settings = openSeabassSettings();
        settings.setValue(QStringLiteral("probe/answer"), 42);
        settings.sync();
        assert(settings.status() == QSettings::NoError);
        file = settings.fileName();
    }
    const fs::path where = seabass::pathFromUtf8(file.toStdString());
    std::cout << "  settings file: " << file.toStdString() << "\n";
    std::error_code ec;
    const fs::path homeResolved = fs::weakly_canonical(home, ec);
    const fs::path whereResolved = fs::weakly_canonical(where, ec);
    const std::string homeText = seabass::pathToUtf8(homeResolved), whereText = seabass::pathToUtf8(whereResolved);
    assert(whereText.rfind(homeText, 0) == 0 && "the settings file is under SEABASS_HOME, not in the platform's store");
    assert(fs::is_regular_file(where) && "and it was written");
    {
        const QSettings again = openSeabassSettings();
        assert(again.value(QStringLiteral("probe/answer")).toInt() == 42 && "a second QSettings reads it back");
    }

    // Without SEABASS_HOME the store is the platform's own, untouched here.
    qunsetenv("SEABASS_HOME");
    {
        const QSettings native = openSeabassSettings();
        assert(native.fileName() != file && "the platform's store is another file");
        assert(native.format() == QSettings::defaultFormat());
    }
    fs::remove_all(home);
    std::cout << "seabass_settings_home_test: ok\n";
    return 0;
}
