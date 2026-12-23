// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <set>
#include <string>
#include <vector>

namespace seabass::gui
{

// The findings no task carries on past (#232): the stick came back as
// another library, or one Seabass cannot name, or read-only, or it could
// not be checked at all. Every other finding is about the files on it,
// which a restore puts back whole: a restore offers Carry On past those
// and advises Check and Repair.
inline constexpr const char *StickMountedReadOnly =
    "the system now has it mounted read-only, which it does with a filesystem it found damaged";
inline constexpr const char *StickAnotherLibrary = "the USB Stick came back with another library on it";
inline constexpr const char *StickUnknownLibrary = "Seabass could not tell which library is on the USB Stick";
inline constexpr const char *StickCheckTimedOut = "Seabass could not check the stick in time";
inline constexpr const char *StickCheckUnreadable = "Seabass could not read the stick to check it";
bool problemBlocksAnyWrite(const std::string &problem);

// A save that waited while its stick was pulled, and the same stick came
// back (#229): nobody knows what happened to the stick in between (a
// player wrote to it, it was pulled in the middle of a write), so before
// the save carries on, a quick look at what it will touch. Every finding
// stops a save's carry-on; the save then ends with nothing changed and
// says what was found. A restore goes on past the findings that
// problemBlocksAnyWrite() leaves out.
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

// A save about to write a stick whose last save did not finish (#418): what
// is wrong with exportLibrary.db, m.db or export.pdb, both empty when they are
// whole (export.pdb is read through, as above).
// Written on, a damaged one stays so, and the offer to undo goes. The full
// integrity_check: the quick one misses rows an index does not name. Copies
// are read, as above. Damaged is only what SQLite says is damaged: a database
// that is locked, or that cannot be read, may be whole, and an undo would be
// the wrong advice. export.pdb the same: only content that does not parse.
//
// One that could not be checked because it does not read is damaged after all
// when it fails to read twice, nothing holds it open and the rest of the stick
// reads (restOfStickReads(), #428): "press Save again" would be said for ever,
// and Undo Last Save can replace it. `archive` is a backup of that save;
// without one it is never called so.
//
// An undo mends only what that save backed up: `backedUp`, the path keys of
// every file its records name (all of them, not one record's). A library
// damaged for another reason stays so, and the save is taken back for nothing.
struct AfterUnfinishedSave
{
    std::string damaged;            // "m.db is damaged", the first of them
    std::set<std::string> mended;   // by the undo: "the Engine library"
    std::set<std::string> staysSo;  // damaged, and not or not all in the backups
    std::string notChecked;  // "m.db could not be checked (database is locked)"
    std::string stickFails;  // "the Engine library": does not read, nor does the rest
};
AfterUnfinishedSave damagedByUnfinishedSave(const std::string &rekordboxPath, const std::string &enginePath,
                                            const std::string &archive = {}, const std::set<std::string> &backedUp = {});

// One file of a stick does not read: is it the file, or a stick that is failing
// or half pulled out, on which nothing may be replaced (#428)? True, the file,
// when `archive`, a backup of the save in question, reads whole, and so does
// one of export.pdb, exportLibrary.db and m.db that is not among `damaged`
// (path keys). A stick with only the one library has no other to try: the
// backup alone decides then. Empty files prove nothing.
bool restOfStickReads(const std::string &archive, const std::string &rekordboxPath, const std::string &enginePath,
                      const std::set<std::string> &damaged);

// SQLite's quick_check, or another check, of a plain (not encrypted) database
// file, opened read-only: its first complaint, or empty when it says "ok".
// Throws, with the reason, when SQLite could not check it: locked for longer
// than five seconds, not to be opened or read, no room for its own files.
std::string plainSqliteCheck(const std::string &path, const char *pragma = "PRAGMA quick_check(1)");

// Whether the check's answer is about a page it could not read (SQLite gives
// the error's code in it), which says nothing about what the page holds.
bool stoppedByAReadError(const std::string &answer);

}  // namespace seabass::gui
