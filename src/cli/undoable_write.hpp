// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "application/ports/backup_store.hpp"
#include "application/ports/operation_log.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/durable_file_write.hpp"

namespace seabass::cli
{

// One part of what a command writes, as its texts name it.
struct WrittenPlace
{
    // "Engine DJ"; empty: all the command writes on the stick.
    std::string library;
    // The stick's root, when the command has more than one.
    std::string stick;

    // " in Engine DJ on the stick at /media/me/ONE", each part when it is
    // set.
    std::string in() const
    {
        return (library.empty() ? std::string() : " in " + library)
            + (stick.empty() ? std::string() : " on the stick at " + stick);
    }
};

// What a command holds while it writes to one stick (#472), as the app's save
// loop does it: a backup, the room to put it back, the app's note of an
// unfinished save, and the put back itself. That runs when this goes without
// done(), so on whatever exception ends the command: make it before the
// writers, whose databases are then closed, and after the store, the log and
// the stick's lock (or give it the lock).
class UndoableWrite
{
public:
    // `label` names the backup and starts the lines in the log. `outcome`
    // gets, after a put back, a line on what came of it, for the user. `force`: also
    // where an earlier save did not finish. `where`: what this writes, when
    // the command writes elsewhere too, so that no text speaks for that.
    UndoableWrite(infrastructure::backup::FilesystemBackupStore &store, application::OperationLog &log,
                  std::string stickRoot, std::string label, bool force, std::string &outcome, WrittenPlace where = {});
    ~UndoableWrite();
    UndoableWrite(const UndoableWrite &) = delete;
    UndoableWrite &operator=(const UndoableWrite &) = delete;

    void hold(std::vector<std::unique_ptr<infrastructure::backup::StickWriteLock>> locks) { m_locks = std::move(locks); }

    // Before the first write: backs up `files`, all the command will write,
    // each named once for every change that writes it. One that is not there
    // yet is noted so, and goes again with a put back. Throws, with nothing
    // changed, when the stick has an unfinished save, or no room.
    application::BackupRecord begin(const std::vector<std::string> &files);
    // A file begin() was not told of, before it is first written.
    void coverLate(const std::string &file);
    // Everything is written: the backup stays, for an undo. When the stick did
    // not take all of it (#542) the note of an unfinished save stays too, and
    // `outcome` says so.
    void done();

private:
    std::string nothingChanged() const { return "Nothing was changed" + m_where.in(); }
    // With the backup on the stick: `needed` is for putting it back, and the
    // backup goes when that is not there.
    void requireRoom(std::uint64_t needed, const std::string &backupId);
    void noteAsBefore();
    bool stickTookAll() const;
    void putBack();

    infrastructure::backup::FilesystemBackupStore &m_store;
    application::OperationLog &m_log;
    std::string m_stickRoot;
    std::string m_backupDir;
    std::string m_label;
    bool m_force;
    std::string &m_outcome;
    WrittenPlace m_where;
    infrastructure::DeviceWriteErrorWatch m_stickWrites;  // from before the backup
    std::vector<std::unique_ptr<infrastructure::backup::StickWriteLock>> m_locks;
    std::vector<std::string> m_earlier;  // the unfinished save's backups
    bool m_writtenSince = false;         // and whether something was written after it
    application::BackupRecord m_record;  // no id: nothing to put back
    std::set<std::string> m_covered;
    std::uint64_t m_roomKept = 0;  // for the put back, while writing
};

}  // namespace seabass::cli
