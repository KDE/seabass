// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/track_metadata_probe.hpp"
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
    // and the file as the one candidate, with the title and artist of its own
    // tags. High confidence: every one of them has the file's size and its
    // title, and no other artist. Else a person confirms it: the track's own
    // file may be gone, and another song have the name.
    domain::MovedFileFinding finding;
    // export.pdb's rows: its path field cannot be written with an accent, so
    // these stay as they are.
    std::vector<domain::Track> staying;
    // Why nothing is offered, in a page's words; empty when it is.
    std::string whyNot;
    // And what a person can do then: whole sentences.
    std::string whatNext;

    bool offered() const { return whyNot.empty(); }
    // Only export.pdb has the other spelling: there is nothing left to do.
    bool onlyDeviceLibrary() const { return finding.rows.empty() && !staying.empty(); }
};

// How the two names of one file differ, which look alike on the screen: one
// or two whole sentences. Empty when they don't.
std::string howNamesDiffer(const std::string &inLibrary, const std::string &onStick);

// What a file's own tags say; nullopt when it cannot be read.
using TagsOf = std::function<std::optional<FileMetadata>(const std::string &file)>;

// One for each path among `rows` (any library's) with no file under the name
// as it is stored and one or more in the other form. Any other row is left
// out. `catalogs` is every library on the stick, unscoped: a library that
// has another row for the file has nothing to be put right here. `tagsOf` is
// asked for each file offered. Only looks.
std::vector<AccentRespelling> findAccentRespellings(const std::vector<domain::Track> &rows,
                                                    const CatalogTracks &catalogs, const std::string &stickRoot,
                                                    const TagsOf &tagsOf);

}  // namespace seabass::application
