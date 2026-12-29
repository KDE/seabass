// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace seabass::application
{

// Who asked for a backup, which decides whether Seabass may delete it on
// its own. Automatic backups are Seabass's own safety copies and Seabass
// may release them when the stick is tight; anything the user asked for
// is the user's, and only the user deletes it.
enum class BackupOrigin
{
    Automatic,
    UserRequested,
};

// A library that named a song's place before a save moved the song there
// (#645), and its database as it was then.
struct LibraryNamingPlace
{
    std::string library;  // a Track's format: "rekordbox", "onelibrary" or "engine"
    // Its size and time, when both could be read.
    struct Database
    {
        std::uint64_t size = 0;
        std::int64_t modifiedUnix = 0;
    };
    std::optional<Database> database;
};

struct BackupRecord
{
    std::string id;         // directory name, sorts chronologically (e.g. "20260826T193000-hot-cues")
    // What this record is, apart from its name: a random token written
    // into the record when it is made (FilesystemBackupStore::identityOf).
    // Empty for a record made by a Seabass before 1.1, which has none.
    std::string identity;
    std::string path;       // full path to the backup directory
    std::string label;
    std::string description;  // user-editable free text, empty unless set via setDescription()
    std::uint64_t sizeBytes = 0;
    // Original paths of every file this backup holds a copy of -- e.g.
    // lets a caller tell whether a given backup included OneLibrary's
    // exportLibrary.db alongside export.pdb.
    std::vector<std::string> filePaths;
    // Original paths of files that did not exist when this backup was
    // made: restoring it removes them (FilesystemBackupStore::recordAbsent).
    std::vector<std::string> absentPaths;
    // Files the backed-up save moved, from and to (FilesystemBackupStore
    // ::recordMoved): restoring moves each back.
    std::vector<std::pair<std::string, std::string>> movedPaths;
    // For the second path of those, the libraries that named it before the
    // move. No entry in a record without such a note, as by an earlier
    // Seabass; an empty one where the note is there and tells of none.
    std::map<std::string, std::vector<LibraryNamingPlace>> namedBeforeMove;
    // The note is there and could not be read: every entry is empty.
    bool namedBeforeUnread = false;
    // Defaults to Automatic because that is what a record with nothing
    // recorded actually is: until this field existed, every record in
    // this store was written by a save. See readOrigin() in
    // filesystem_backup_store.cpp for the one exception.
    BackupOrigin origin = BackupOrigin::Automatic;
};

// What a prune did. It used to be just the byte count, which cannot
// tell "there was nothing old enough to remove" from "three backups are
// still there because the filesystem refused to remove them" -- both
// report nothing freed, and the second is the one worth saying out
// loud, since the space the user asked for is still gone and something
// is wrong with the stick or the folder.
struct PruneResult
{
    std::uint64_t bytesFreed = 0;
    size_t removed = 0;
    size_t failed = 0;  // selected for removal, still on disk afterwards
    // Old enough to go, and kept: the backups of a save that did not finish,
    // which Undo Last Save restores from.
    size_t keptForUndo = 0;
    // The note of such a save is there and does not read. It may name any
    // backup, so none was removed.
    bool noteUnreadable = false;
    // It could not be read just now, and may be once the stick is plugged
    // in again. False for a damaged one, which stays so.
    bool noteReadFailed = false;
};

// Port for keeping "undo" copies of files before a mutating write touches
// them. Every write Seabass performs must go through here first -- see
// the plan's Backups section: manageable size (only the files actually
// touched, not a full stick copy), with a way to prune old ones.
class BackupStore
{
public:
    virtual ~BackupStore() = default;

    virtual BackupRecord backup(const std::vector<std::string> &filePaths, const std::string &label,
                                BackupOrigin origin = BackupOrigin::Automatic) = 0;
    virtual std::vector<BackupRecord> list() = 0;

    // Deletes the oldest AUTOMATIC backups so at most keepCount of them
    // remain.
    //
    // User-requested records are neither deleted nor counted towards
    // keepCount: they are not Seabass's to tidy away, and counting them
    // would let a few of the user's own backups push out every safety
    // copy Seabass still needs. Deleting one of those is remove(), which
    // takes an id and therefore only ever happens because someone named
    // it.
    virtual PruneResult prune(size_t keepCount) = 0;

    // Attaches/replaces a user-editable note on an existing backup (e.g.
    // "before Berlin gig"). No-op if id doesn't exist.
    virtual void setDescription(const std::string &id, const std::string &description) = 0;

    // Copies every file in the backup back to the original path it was
    // backed up from (recorded at backup() time). The current contents of
    // each target path are themselves backed up first (label
    // "pre-restore"), so a restore can itself be undone. A file the
    // backup holds as absent is removed. Returns false if
    // the backup can't be found, holds nothing, or is not a shape this
    // build wrote.
    virtual bool restore(const std::string &id) = 0;

    // Permanently deletes a single backup. Returns false if id doesn't
    // exist.
    virtual bool remove(const std::string &id) = 0;
};

}  // namespace seabass::application
