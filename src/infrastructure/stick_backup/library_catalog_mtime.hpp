// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace seabass::infrastructure::stick_backup
{

// When the library on a stick was last written: the newest mtime among
// its catalog databases -- rekordbox's export.pdb, OneLibrary's
// exportLibrary.db and its write-ahead log, Engine's m.db and its
// write-ahead log, and hm.db. OneLibrary counts because a cue edit on a
// rekordbox stick writes it (and the analysis files) but not export.pdb.
// Audio files are not consulted: adding a
// track also rewrites the catalog, and the catalog is what an update
// between two copies of a library is about. 0 when none of them exist
// or can be stat'ed. Unix seconds; FAT keeps them at 2 s resolution.
std::int64_t libraryCatalogModifiedAt(const std::filesystem::path &stickRoot);

// The same for telling which of two copies is the newer one: 0, not known,
// once a database has a time that cannot be right. A player without a clock
// stamps what it writes with 1 January of a year long gone (the XDJ-RX2: 2017),
// and the DJ's newest work looked older than any backup of it. `now`: when it
// was looked at, in Unix seconds.
std::int64_t libraryChangedAt(const std::filesystem::path &stickRoot, std::int64_t now);

// Of whatever holds those files: `timeOf` has the time of one by its path on
// the stick, or nothing where it is not there.
std::int64_t libraryChangedAt(const std::function<std::optional<std::int64_t>(const std::filesystem::path &)> &timeOf,
                              std::int64_t now);

// Whether a file can have been changed at `unix`, seen from `now`: not in the
// future, and not on a 1 January over a year ago, which is what a player
// without a clock stamps.
bool canBeTimeOfChange(std::int64_t unix, std::int64_t now);

// Whether two times this many seconds apart, read at different moments or on
// different computers, can be of one file nobody touched. FAT keeps local
// time: after the change to summer time, or on a trip, it reads whole hours or
// quarters of one earlier or later.
bool canBeClockShift(std::int64_t apart);

// The files it looks at under `stickRoot`, whether they are there or not.
std::vector<std::filesystem::path> libraryCatalogFiles(const std::filesystem::path &stickRoot);

}  // namespace seabass::infrastructure::stick_backup
