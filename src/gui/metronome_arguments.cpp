// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "metronome_arguments.hpp"

#include <QCommandLineOption>
#include <QCommandLineParser>

namespace seabass::gui
{

MetronomeArguments parseMetronomeArguments(const QStringList &arguments)
{
    QCommandLineParser parser;
    const QCommandLineOption metronome(QStringLiteral("metronome"));
    parser.addOption(metronome);
    parser.addPositionalArgument(QStringLiteral("file"), QStringLiteral("The music file."), QStringLiteral("[file]"));
    // parse(), not process(): process() would end the program on an
    // option it does not know, and the options of Qt and of the
    // platform are none of its business. parse() notes an unknown
    // option and goes on, and "--" still ends the options. "-platform"
    // is one word, not a row of short options.
    parser.setSingleDashWordOptionMode(QCommandLineParser::ParseAsLongOptions);
    parser.parse(arguments);

    MetronomeArguments result;
    result.metronome = parser.isSet(metronome);
    if (result.metronome && !parser.positionalArguments().isEmpty()) {
        result.file = parser.positionalArguments().constFirst();
    }
    return result;
}

} // namespace seabass::gui
