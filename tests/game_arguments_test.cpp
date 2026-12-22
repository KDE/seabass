// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// `seabass --justplay`: what the command line says. Only the option
// starts the game; options of Qt's and a file's name never do.

#include <QCoreApplication>
#include <QStringList>

#include <iostream>

#include "gui/game_arguments.hpp"

namespace
{

int failures = 0;

void expect(const QStringList &arguments, bool justPlay)
{
    const auto got = seabass::gui::parseGameArguments(arguments);
    if (got.justPlay != justPlay) {
        ++failures;
        std::cerr << "FAIL: " << arguments.join(QLatin1Char(' ')).toStdString() << "\n  want justPlay=" << justPlay
                  << " got " << got.justPlay << "\n";
    }
}

} // namespace

int main()
{
    using L = QStringList;
    expect(L{"seabass"}, false);
    expect(L{"seabass", "--justplay"}, true);
    expect(L{"seabass", "-justplay"}, true);
    expect(L{"seabass", "--metronome"}, false);
    expect(L{"seabass", "file.mp3"}, false);
    expect(L{"seabass", "--", "--justplay"}, false);
    expect(L{"seabass", "-style", "Fusion"}, false);
    expect(L{"seabass", "-platform=offscreen", "--justplay", "--unknown"}, true);
    expect(L{"seabass", "--unknown", "--justplay"}, true);
    return failures == 0 ? 0 : 1;
}
