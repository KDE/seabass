// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QStringList>

namespace seabass::gui
{

// `seabass --justplay`: the game alone, in a window of its own, with
// no stick and no library.
struct GameArguments
{
    bool justPlay = false;
};

GameArguments parseGameArguments(const QStringList &arguments);

} // namespace seabass::gui
