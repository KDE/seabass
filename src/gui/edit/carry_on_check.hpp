// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>
#include <vector>

namespace seabass::gui
{

// A save that waited while its stick was pulled, and the same stick came
// back (#229): nobody knows what happened to the stick in between (a
// player wrote to it, it was pulled in the middle of a write), so before
// the save carries on, a quick look at what it will touch. Every finding
// stops the carry-on; the save then ends with nothing changed and says
// what was found.
//
// What is looked at, each the cheap form of a check Seabass already has:
//  - the filesystem: mounted read-only now, which is how the system marks
//    one it found damaged (infrastructure::media::isMountedReadOnly, the
//    detection Check and Repair offers its repair for);
//  - an interrupted write: a Seabass temporary (".tmp-seabass-write") or
//    a database's unfinished transaction ("-journal") beside the catalog;
//  - the catalogs themselves: export.pdb is read through, and m.db and
//    exportLibrary.db pass SQLite's quick_check (not the full
//    integrity_check).
// The analysis files (ANLZ) are not read: which of them a save touches is
// decided change by change, and every save that writes one reads it first
// and refuses one that does not parse.
//
// `rekordboxPath` is the PIONEER folder, `enginePath` the Engine Library
// folder; either may be empty. Reads only, never the stick's own m.db
// where a read would write beside it (StickDatabaseRead).
std::vector<std::string> stickProblemsBeforeCarryingOn(const std::string &rekordboxPath,
                                                       const std::string &enginePath);

// SQLite's quick_check of a plain (not encrypted) database file, opened
// read-only: its first complaint, or empty when it says "ok".
std::string plainSqliteQuickCheck(const std::string &path);

}  // namespace seabass::gui
