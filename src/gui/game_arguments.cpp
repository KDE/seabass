// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "game_arguments.hpp"

#include <QCommandLineOption>
#include <QCommandLineParser>

namespace seabass::gui
{

GameArguments parseGameArguments(const QStringList &arguments)
{
    QCommandLineParser parser;
    const QCommandLineOption justPlay(QStringLiteral("justplay"));
    parser.addOption(justPlay);
    // As the metronome's parser: parse(), never process(), so the
    // options of Qt and of the platform stay none of its business, and
    // "-platform" is one word.
    parser.setSingleDashWordOptionMode(QCommandLineParser::ParseAsLongOptions);
    parser.parse(arguments);

    GameArguments result;
    result.justPlay = parser.isSet(justPlay);
    return result;
}

} // namespace seabass::gui
