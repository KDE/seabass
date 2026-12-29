// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "cli/undoable_write.hpp"

#include <algorithm>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "infrastructure/backup/cover_file_late.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/save_room.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/absence_check.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::cli
{

namespace backup = infrastructure::backup;

UndoableWrite::UndoableWrite(backup::FilesystemBackupStore &store, application::OperationLog &log, std::string stickRoot,
                             std::string label, bool force, std::string &outcome, WrittenPlace where)
    : m_store(store)
    , m_log(log)
    , m_stickRoot(std::move(stickRoot))
    , m_backupDir(backup::backupDirForStickRoot(m_stickRoot))
    , m_label(std::move(label))
    , m_force(force)
    , m_outcome(outcome)
    , m_where(std::move(where))
    , m_stickWrites(m_stickRoot)
{
}

UndoableWrite::~UndoableWrite()
{
    if (m_record.id.empty()) {
        return;
    }
    try {
        putBack();
    } catch (const std::exception &e) {
        // The note and the backup stand.
        m_outcome += std::string(m_outcome.empty() ? "" : "\n") + "Not everything could be put back" + m_where.in() + ": " + e.what()
            + ". Open Seabass with this stick and choose Undo Last Save there.";
    }
}

application::BackupRecord UndoableWrite::begin(const std::vector<std::string> &files)
{
    const backup::InterruptedSaveNote note = backup::readInterruptedSaveNote(m_backupDir);
    if (note.unreadable || !note.ids.empty()) {
        if (!m_force) {
            throw std::runtime_error(nothingChanged() + ": an earlier save on this stick did not finish. Open Seabass with "
                                     "this stick, which offers to carry on with that save or to undo it, then run the "
                                     "command again. To write all the same, pass --force.");
        }
        m_log.record(m_label + ": writing although an earlier save did not finish, because of --force"
                     + (note.unreadable ? " (its note could not be read, and is replaced)" : ""));
    }
    m_earlier = note.ids;
    m_writtenSince = note.writtenSince;

    std::vector<std::string> present;
    std::vector<std::string> absent;
    std::vector<backup::FileToWrite> toWrite;
    for (const std::string &file : files) {
        std::error_code ec;
        // One that cannot be looked at goes to the backup as there, which
        // then says what could not be read.
        const bool there =
            infrastructure::existsAsWindowsSaysIt(infrastructure::longPathSafe(pathFromUtf8(file)), ec) || ec;
        toWrite.push_back({file, !there});
        if (!m_covered.insert(file).second) {
            continue;
        }
        (there ? present : absent).push_back(file);
        for (const std::string &sidecar : there ? backup::walSidecarsOf(file) : std::vector<std::string>()) {
            if (m_covered.insert(sidecar).second) {
                present.push_back(sidecar);
            }
        }
    }
    const std::uint64_t needed = backup::roomToPutBack(toWrite);
    application::BackupRecord record;
    try {
        record = m_store.backup(present, m_label, absent);
    } catch (const std::exception &e) {
        throw std::runtime_error(nothingChanged() + ": the backup that comes first could not be made. " + e.what());
    }
    requireRoom(needed, record.id);
    try {
        std::vector<std::string> ids = m_earlier;
        ids.push_back(record.id);
        if (!backup::noteSaveInProgress(m_backupDir, ids)) {
            throw std::runtime_error(nothingChanged() + ": the note that lets Seabass undo an unfinished save could not be "
                                     "written to the stick. Check that it can be written to, then run the command again.");
        }
    } catch (...) {
        m_store.remove(record.id);
        throw;
    }
    if (needed != 0) {
        for (const std::string &file : present) {
            m_roomKept = std::max(m_roomKept, backup::bytesOf({file}));
        }
        m_roomKept += backup::LateBackupReserve;
    }
    m_record = record;
    m_log.record(m_label + ": backed up " + std::to_string(present.size()) + " file(s) before writing -> " + record.path);
    return record;
}

void UndoableWrite::requireRoom(std::uint64_t needed, const std::string &backupId)
{
    // A stick that cannot be measured is not short: a write that fails says so.
    const auto available = needed == 0 ? std::nullopt : backup::availableBytes(pathFromUtf8(m_stickRoot));
    if (!available || *available >= needed) {
        return;
    }
    // The backup goes, so what it took is free again and part of what is needed.
    m_store.remove(backupId);
    const std::uint64_t free =
        std::max(backup::availableBytes(pathFromUtf8(m_stickRoot)).value_or(*available), *available);
    m_log.record(m_label + ": refused before anything was written: putting it back could need " + std::to_string(needed)
                 + " bytes, the stick has " + std::to_string(*available));
    throw std::runtime_error(backup::shortOfRoomMessage(needed + (free - *available), free, "run the command again",
                                                        nothingChanged()));
}

void UndoableWrite::coverLate(const std::string &file)
{
    if (m_covered.contains(file)) {
        return;
    }
    if (m_record.id.empty()) {
        throw std::runtime_error("not written: there is no backup yet to take " + file);
    }
    if (m_roomKept != 0) {
        // As SaveContext::lookAtLateBackup() and lookAtNewFile() have it.
        const std::uint64_t size = backup::bytesOf({file});
        const std::uint64_t needed =
            size == 0 ? m_roomKept : size + std::max(m_roomKept, size + backup::LateBackupReserve);
        const auto available = backup::availableBytes(pathFromUtf8(m_stickRoot));
        if (available && *available < needed) {
            throw std::runtime_error("there is no room to back up " + file + " and still put everything back");
        }
        if (size != 0) {
            m_roomKept = std::max(m_roomKept, size + backup::LateBackupReserve);  // it goes back like the others
        }
    }
    backup::coverFileLate(m_store, m_record.id, file, m_label);
    m_covered.insert(file);
}

void UndoableWrite::noteAsBefore()
{
    if (m_earlier.empty()) {
        backup::clearSaveInProgress(m_backupDir);
    } else if (!backup::noteSaveInProgress(m_backupDir, m_earlier, m_writtenSince)) {
        m_log.record(m_label + ": the note of the earlier unfinished save could not be written again, and names this one too");
    }
}

void UndoableWrite::done()
{
    if (m_record.id.empty()) {
        return;  // nothing was written, and an earlier save's note stays
    }
    const application::BackupRecord record = std::exchange(m_record, {});
    if (stickTookAll()) {
        // Carry On must not take the files for that save's own (#603).
        m_writtenSince = true;
        noteAsBefore();
        return;
    }
    m_outcome += std::string(m_outcome.empty() ? "" : "\n") + infrastructure::StickDidNotTakeEverything + m_where.in()
        + ", so files may be missing or damaged. Unplug it, plug it in again and open Seabass with it, which offers "
          "Undo Last Save. The backup is " + record.path + ".";
    m_log.record(m_label + ": written, but the stick did not take everything; the backup and its note stay: " + record.path);
}

bool UndoableWrite::stickTookAll() const
{
    infrastructure::flushFilesystemOf(m_stickRoot);
    return m_stickWrites.lostFlushes() == 0;
}

void UndoableWrite::putBack()
{
    const std::string lineBreak = m_outcome.empty() ? "" : "\n";
    const bool putBackAll = m_store.putBackChanged(m_record.id);
    if (putBackAll && !stickTookAll()) {
        // Back, for all this computer knows: the note and the backup stay.
        m_outcome += lineBreak + infrastructure::StickDidNotTakeEverything + m_where.in()
            + ", so what was put back may not be there. Unplug it, plug it in again and open Seabass with it, which offers "
              "Undo Last Save. The backup is " + m_record.path + ".";
        m_log.record(m_label + ": failed and put back, but the stick did not take everything; the backup and its note stay: "
                     + m_record.path);
        return;
    }
    if (putBackAll) {
        m_log.record(m_label + ": failed; everything was put back from " + m_record.path);
        noteAsBefore();
        m_store.remove(m_record.id);
        const std::string stick = m_where.stick.empty() ? std::string() : "the stick at " + m_where.stick;
        if (!m_where.library.empty()) {
            m_outcome += lineBreak + "What was written to " + m_where.library + (stick.empty() ? "" : " on " + stick)
                + " was put back.";
        } else if (!stick.empty()) {
            m_outcome += lineBreak + "Everything on " + stick + " is as it was.";
        } else {
            m_outcome += lineBreak + "What was written before that went back: everything was put back as it was.";
        }
        return;
    }
    const std::string why = m_store.lastRestoreError();
    // First, since the log is on the same stick.
    m_outcome += lineBreak + "Not everything could be put back" + m_where.in() + ": " + why + ".\nThe backup " + m_record.path
        + " has all files as they were, and stays. Before the stick is used in a player, open Seabass with it and "
          "choose Undo Last Save.";
    m_log.record(m_label + ": failed, and not everything could be put back: " + why + "; the backup stays: " + m_record.path);
}

}  // namespace seabass::cli
