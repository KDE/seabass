// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <stdexcept>
#include <string>

#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::engine
{

// Before load_database() opens a library to write it: it takes a
// Database2/m.db it cannot look at for one that is not there, and then
// opens a 1.x database left beside it (#415).
inline void requireLookableDatabase(const std::string &engineLibraryPath)
{
    if (lookAt(pathFromUtf8(engineLibraryPath) / "Database2" / "m.db").cannotTell()) {
        throw std::runtime_error("Could not look at the Engine database, so it was left as it is. "
                                 "Check the stick, then try again.");
    }
}

}  // namespace seabass::infrastructure::engine
