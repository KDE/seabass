// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>
#include <string>

namespace seabass::domain
{

// A new name and colour for a cue that stays the cue it is (#102): nothing
// keeps the one it has, an empty one takes it away.
struct CueLabel
{
    std::optional<std::string> name;
    std::optional<std::string> color;  // "#RRGGBB"

    bool any() const { return name || color; }
};

}  // namespace seabass::domain
