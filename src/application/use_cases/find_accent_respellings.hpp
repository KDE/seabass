// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>
#include <vector>

#include "application/use_cases/find_unreferenced_files.hpp"
#include "domain/moved_files.hpp"
#include "domain/track.hpp"

namespace seabass::application
{

// A track whose file is on the stick under a name that only writes an accented
// letter another way than the library does (#501), in how its accent is stored
// or as a capital (otherAccentForms()), and what can be done about it.
struct AccentRespelling
{
    // The rows that can be pointed at the file, OneLibrary's and Engine's,
    // and the file as the one candidate. High confidence: the size every one
    // of them stores is the file's. Else a person confirms it, as another
    // song may have the name.
    domain::MovedFileFinding finding;
    // export.pdb's rows: its path field cannot be written with an accent, so
    // these stay as they are.
    std::vector<domain::Track> staying;
    // Why nothing is offered, in a page's words; empty when it is.
    std::string whyNot;

    bool offered() const { return whyNot.empty(); }
};

// One for each path among `rows` (any library's) with no file under the name
// as it is stored and one or more in the other form. Any other row is left
// out. `catalogs` is every library on the stick, unscoped: a library that
// has another row for the file has nothing to be put right here. Only looks.
std::vector<AccentRespelling> findAccentRespellings(const std::vector<domain::Track> &rows,
                                                    const CatalogTracks &catalogs, const std::string &stickRoot);

}  // namespace seabass::application
