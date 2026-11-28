// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

namespace seabass::gui
{

// What the command line says of `seabass --metronome [file]`.
struct MetronomeArguments
{
    bool metronome = false;
    // The one positional argument as typed, empty if none.
    QString file;
};

// `arguments` as QCoreApplication::arguments() has them, the program
// first. Only `--metronome` is known: every other option (Qt's own
// -platform and -style among them, and all of them when the app starts
// as itself) is left alone, never refused, and the first positional
// argument is the file. A file that starts with a dash is named after
// a "--".
MetronomeArguments parseMetronomeArguments(const QStringList &arguments);

} // namespace seabass::gui
