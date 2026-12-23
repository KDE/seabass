// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "infrastructure/undo_fingerprint.hpp"

namespace seabass::gui
{

// What each file the last save wrote looked like at its end (#413), by
// application::normalizedPathKey: Undo Last Save restores nothing while
// one of them differs, nor over one it has none for.
using UndoFingerprints = std::map<std::string, infrastructure::UndoFingerprint>;

// What a run cut off by a pull (a save, or Undo Last Save) may have left in
// the files it wrote (#413): every content it began to put in each, its
// whole SHA-256 as its writer was given it, before the write; the files it
// was still writing when it stopped; and the moves it made. With the
// backups and the fingerprints from before, these are the states a file
// can be in that are Seabass's own: anything else is newer work.
struct CutOffWrites
{
    std::map<std::string, std::vector<std::string>> wholes;  // by application::normalizedPathKey
    std::set<std::string> inProgress;                        // keys: begun, not known to have landed
    std::map<std::string, std::string> paths;                // key -> the path as written
    std::vector<std::pair<std::string, std::string>> moves;  // from, to: the file went from one to the other
    bool empty() const { return wholes.empty() && inProgress.empty() && moves.empty(); }
    void merge(const CutOffWrites &more)
    {
        for (const auto &[key, list] : more.wholes) {
            auto &into = wholes[key];
            into.insert(into.end(), list.begin(), list.end());
        }
        inProgress.insert(more.inProgress.begin(), more.inProgress.end());
        paths.insert(more.paths.begin(), more.paths.end());
        moves.insert(moves.end(), more.moves.begin(), more.moves.end());
    }
};

// One backup made as part of a just-completed write operation, kept just
// long enough to support "Undo Last Operation": restoring every tracked
// backup puts every file that operation touched back exactly as it was
// before it ran. backupDir is the FilesystemBackupStore base directory the
// backup lives under (BackupRecord::path's parent) -- not the record's own
// per-backup directory -- so a fresh store can be pointed at it to call
// restore(id).
struct UndoableBackup
{
    QString backupDir;
    QString id;
    // The root of the stick the backups folder is on, when it is known: the restore makes the folders of
    // what it puts back only while that is a stick root (infrastructure::paths::makeFolderOnStick, #308).
    // Empty: derived from the spelling of backupDir, "<root>/Seabass/backups", or not known to be on a stick.
    QString stickRoot;
    // The record's identity as the save that made it knew it
    // (application::BackupRecord::identity): Undo Last Save restores the
    // record only while it still has it, so a record of the same name made
    // later is never taken for it. Empty for a record made before 1.1,
    // which has none: restored by its name, as before.
    QString identity;
};

}  // namespace seabass::gui
