// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <string_view>

namespace seabass::infrastructure
{

// Test only: a row this answers true for is read as if its stored path could
// not be, which a real database does only when it is damaged.
inline std::function<bool(std::string_view format, std::string_view sourceId)> pathUnreadableForTesting;
// For tests (#368): the genre of the row with this id reads as unreadable,
// as when its field cannot be read. Engine only.
inline std::function<bool(std::string_view format, std::string_view sourceId)> genreUnreadableForTesting;

}  // namespace seabass::infrastructure
