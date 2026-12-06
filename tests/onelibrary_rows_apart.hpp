// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// onelibrary_rows_fixture.hpp for tests that include sqlite3.h (through
// engine_change_fixture.hpp): the two cannot share a translation unit, as
// sqlcipher_dyn.hpp names SQLite's constants itself. Defined in
// onelibrary_rows_apart.cpp.

#include <optional>
#include <string>

#include "../src/domain/track.hpp"

namespace seabass::testing
{

// giveOneLibraryItsOwnAnalysis(): the content id of the row given files of
// its own, and of the row still sharing DeviceLibrary's (empty without
// `addRow`); nothing when it could not be done.
struct OneLibraryRowsApart
{
    std::string shared;
    std::string own;
};
std::optional<OneLibraryRowsApart> giveOneLibraryItsOwnAnalysisApart(const std::string &stickRoot,
                                                                    const std::string &rekordboxId, bool addRow);

// oneLibraryRowWithCues().
std::optional<domain::Track> oneLibraryRowWithCuesApart(const std::string &stickRoot, const std::string &contentId);

}  // namespace seabass::testing
