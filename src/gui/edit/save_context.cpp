// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/save_context.hpp"
#include "infrastructure/undo_fingerprint.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/stick_full.hpp"
#include <QStandardPaths>
#include "infrastructure/sqlite_hold_shared.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/save_room.hpp"

#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/absence_check.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/own_checkpoint.hpp"
#include "infrastructure/own_folder.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/library_watch.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/settle_for_put_back.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "infrastructure/stick_catalog_stamps.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <fstream>
#include <iostream>
#include <array>

#include "infrastructure/stick_backup/sqlite_db_set.hpp"


#include "infrastructure/backup/stick_space.hpp"

#include <map>
#include <optional>
#include <set>
#include <vector>

#include <filesystem>

#include "application/path_key.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/logging/file_operation_log.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

SaveContext::SaveContext(application::CancellationToken cancel, application::ProgressReporter &progress,
                         StatusSink status, QString rekordboxPath, QString enginePath)
    : m_cancel(std::move(cancel)),
      m_progress(progress),
      m_status(std::move(status)),
      m_rekordboxPath(std::move(rekordboxPath)),
      m_enginePath(std::move(enginePath))
{
    m_hadLibrary = hasStick() && stickIsThere();
    std::error_code ec;
    m_hadRoot = hasStick() && fs::is_directory(pathFromUtf8(stickRoot()), ec);
    if (hasStick()) {
        m_stickWrites.emplace(stickRoot());
    }
}

std::string SaveContext::notTakenText() const
{
    return std::string(StickDidNotTakeIt::NotTaken)
        + (stickWent() || m_wentBeforeTheEnd                ? ", because it was removed"
               : m_stickWrites && m_stickWrites->lostForRoom() ? ", because it is full"
                                                               : " and may be failing");
}

std::string SaveContext::replugText() const
{
    return stickWent() ? "Plug it in again" : "Unplug it, plug it in again";
}

void SaveContext::stopIfAFlushWasLost(bool nothingWritten) const
{
    if (!m_saveFailed && !infrastructure::puttingBackOnThisThread() && aFlushWasLost()) {
        // What to do about one that wrote something, the save loop says: it
        // knows what there is to go back to.
        throw StickDidNotTakeIt(notTakenText()
                                + (nothingWritten ? ". Nothing was changed. " + replugText() + ", then save again." : ""));
    }
}

// Shared resources die here, after the finish hooks ran (see
// runFinishHooks): a FormatWriteSession's scratch directory is removed
// only once its commit hook has had its chance.
SaveContext::~SaveContext()
{
    // An undo copy nobody joined: the save left before its live files were
    // written (they never are before the join), so the records it made are
    // copies of a stick that did not change, and nothing will undo from
    // them. Waited for, then removed; never thrown out of a destructor.
    if (m_undoCopy.valid()) {
        try {
            for (const UndoCopyDone &done : m_undoCopy.get()) {
                m_backupStore->remove(done.record.id);
            }
        } catch (...) {
            // A copy that failed has removed its own records.
        }
    }
}

SaveContext::EngineDbNotes::~EngineDbNotes()
{
    // Runs after the data landed: nothing may escape. A note lost to a
    // failed allocation or lock only costs a stale strip.
    try {
        for (const std::string &path : paths) {
            infrastructure::noteAnalysisFileWritten(path);
        }
    } catch (...) {
    }
}

namespace
{

// What a save keeps of each durable write on its thread (#413): the hash
// of every byte, and of the first and last MB of a large audio file.
class SaveWriteObserver : public infrastructure::DurableWriteObserver
{
public:
    explicit SaveWriteObserver(SaveContext &ctx) : m_ctx(ctx) {}
    std::string digest(const std::string &path, std::string_view data) override
    {
        infrastructure::hashing::Sha256 sha;
        sha.update(data);
        std::string kept = infrastructure::hashing::toHex(sha.finish());
        m_ctx.noteWriteBegun(path, kept);
        kept += '|';
        if (infrastructure::undoComparesByEnds(pathFromUtf8(path), data.size())) {
            kept += infrastructure::undoEndsHashOf(data);
        }
        return kept;
    }
    void mayBeWritten(const std::string &path) override { m_ctx.noteMayBeWritten(path); }
    // A database settled in place holds whatever its -wal or -journal held:
    // Seabass's own only when the undo did not go on over a yes (#413).
    void settled(const std::string &path, const std::string &whole) override
    {
        m_ctx.noteMayBeWritten(path);
        if (!m_ctx.wentOverAYes()) {
            m_ctx.noteWriteBegun(path, whole);
        }
    }
    void landed(const std::string &path, const std::string &digest) override
    {
        m_ctx.noteMayBeWritten(path);
        const std::size_t bar = digest.find('|');
        if (bar != std::string::npos) {
            m_ctx.noteWrittenFile(path, digest.substr(0, bar), digest.substr(bar + 1));
        }
    }

private:
    SaveContext &m_ctx;
};

}  // namespace

void SaveContext::noteWrittenFile(const std::string &path, const std::string &whole, const std::string &ends)
{
    // Its size and time as it is in place now: a write that does not go
    // through Seabass's writers afterwards moves them, and the undo then
    // reads the file back rather than trust these bytes.
    WrittenFile written{whole, ends, 0, {}, path};
    std::error_code ec;
    const fs::path file = infrastructure::longPathSafe(pathFromUtf8(path));
    written.size = fs::file_size(file, ec);
    if (!ec) {
        written.modified = fs::last_write_time(file, ec);
    }
    const std::string key = application::normalizedPathKey(path);
    const std::lock_guard<std::mutex> guard(m_writtenLock);
    // A song copied (or any file written) is content of Seabass's own for
    // an undo after a cut-off run (#413); not what a rollback puts back,
    // which may be anyone's.
    if (!infrastructure::puttingBackOnThisThread()) {
        m_cutOffWrites.wholes[key].push_back(whole);
        if (const auto place = m_onlyWhereFree.find(key); place != m_onlyWhereFree.end()) {
            place->second.push_back(ec ? std::nullopt : std::optional<std::uintmax_t>(written.size));
            m_readWhole.erase(key);
        }
        if (!ec && !ends.empty()) {
            infrastructure::UndoFingerprint landed;
            landed.present = true;
            landed.kind = infrastructure::UndoFingerprintKind::Ends;
            landed.size = written.size;
            landed.modified = written.modified;
            landed.content = ends;
            landed.whole = whole;
            m_cutOffWrites.landed[key].push_back(std::move(landed));
        }
    }
    if (ec) {
        m_written.erase(key);
        return;
    }
    m_written.insert_or_assign(key, std::move(written));
}

void SaveContext::noteWriteBegun(const std::string &path, const std::string &whole, std::optional<std::uintmax_t> size)
{
    // What a rollback puts back may be anyone's bytes (after a yes to the
    // undo's question): never noted as Seabass's own (#413).
    if (infrastructure::puttingBackOnThisThread()) {
        return;
    }
    const std::string key = application::normalizedPathKey(path);
    const std::lock_guard<std::mutex> guard(m_writtenLock);
    m_cutOffWrites.wholes[key].push_back(whole);
    if (const auto place = m_onlyWhereFree.find(key); place != m_onlyWhereFree.end()) {
        place->second.push_back(size);
        m_readWhole.erase(key);
    }
}

void SaveContext::noteMayBeWritten(const std::string &path)
{
    const std::lock_guard<std::mutex> guard(m_writtenLock);
    m_mayBeWritten.insert(application::normalizedPathKey(path));
}

bool SaveContext::toldToBeWritten(const std::string &path) const
{
    const std::lock_guard<std::mutex> guard(m_writtenLock);
    return m_mayBeWritten.contains(application::normalizedPathKey(path));
}

bool SaveContext::heldAndNeverWritten(const Checkpoint &checkpoint) const
{
    if (!checkpoint.asCopied) {
        return false;
    }
    if (toldToBeWritten(checkpoint.original)) {
        return false;
    }
    const auto now = infrastructure::StickDatabaseStamp::fileStamp(pathFromUtf8(checkpoint.original), 100);
    return now.looked && now.present && !now.headRead && now.sameAsFarAsRead(*checkpoint.asCopied)
           && (checkpoint.timeTold || m_everyWriteIsTold) && infrastructure::fileIsHeldOpen(checkpoint.original);
}

CutOffWrites SaveContext::cutOffWrites() const
{
    const std::lock_guard<std::mutex> guard(m_writtenLock);
    return m_cutOffWrites;
}

void SaveContext::forgetWrittenFile(const std::string &path)
{
    const std::lock_guard<std::mutex> guard(m_writtenLock);
    m_written.erase(application::normalizedPathKey(path));
}

std::optional<SaveContext::WrittenFile> SaveContext::writtenFile(const std::string &path) const
{
    const std::lock_guard<std::mutex> guard(m_writtenLock);
    const auto it = m_written.find(application::normalizedPathKey(path));
    if (it == m_written.end()) {
        return std::nullopt;
    }
    return it->second;
}

void SaveContext::noteOnlyWhereFree(const std::string &path)
{
    const std::lock_guard<std::mutex> guard(m_writtenLock);
    m_onlyWhereFree.try_emplace(application::normalizedPathKey(path));
}

void SaveContext::noteOnlyWhereFree(const std::vector<BackupTarget> &targets)
{
    for (const BackupTarget &target : targets) {
        if (target.onlyWhereFree) {
            noteOnlyWhereFree(target.file);
        }
    }
}

bool SaveContext::isOwnFile(const std::string &path) const
{
    const std::string key = application::normalizedPathKey(path);
    std::vector<std::string> wholes;  // of all this save wrote there
    std::vector<std::optional<std::uintmax_t>> sizes;
    std::optional<ReadWhole> readBefore;
    {
        const std::lock_guard<std::mutex> guard(m_writtenLock);
        const auto place = m_onlyWhereFree.find(key);
        if (place == m_onlyWhereFree.end()) {
            return true;
        }
        sizes = place->second;
        if (const auto it = m_readWhole.find(key); it != m_readWhole.end()) {
            readBefore = it->second;
        }
        if (const auto it = m_cutOffWrites.wholes.find(key); it != m_cutOffWrites.wholes.end()) {
            wholes = it->second;
        }
    }
    if (wholes.empty()) {
        return false;  // nothing of this save's ever got there
    }
    const auto wrote = [&](const std::string &whole) {
        return std::find(wholes.begin(), wholes.end(), whole) != wholes.end();
    };
    const fs::path file = infrastructure::longPathSafe(pathFromUtf8(path));
    std::error_code sizeEc;
    std::error_code timeEc;
    ReadWhole now;
    now.size = fs::file_size(file, sizeEc);
    now.modified = fs::last_write_time(file, timeEc);
    if (!sizeEc && !timeEc) {
        const std::optional<WrittenFile> written = writtenFile(path);
        if (written && wrote(written->whole) && now.size == written->size && now.modified == written->modified) {
            return true;
        }
        if (readBefore && readBefore->size == now.size && readBefore->modified == now.modified) {
            return readBefore->own;
        }
    }
    // Of another size than all this save wrote there: nothing to read.
    // Not where bytes came along with a move (noteMoved()), without a size.
    if (!sizeEc && sizes.size() == wholes.size() && std::none_of(sizes.begin(), sizes.end(), [&](const std::optional<std::uintmax_t> &size) {
            return !size || *size == now.size;
        })) {
        return false;
    }
    // Another time may be the same file: a stick that was away rounds it.
    // Every song of the save may be read for that, so it is said.
    status(QStringLiteral("Checking that %1 is still Seabass's own copy")
               .arg(QString::fromStdString(pathToUtf8(pathFromUtf8(path).filename()))));
    const std::optional<std::string> whole = infrastructure::undoWholeHashOfFile(pathFromUtf8(path));
    if (!whole) {
        throw std::runtime_error("could not remove " + path + ": "
                                 + (stickWent() ? "the stick was taken out"
                                                : "it could not be read to tell whether it is still the file Seabass put there"));
    }
    now.own = wrote(*whole);
    if (!sizeEc && !timeEc) {
        const std::lock_guard<std::mutex> guard(m_writtenLock);
        m_readWhole.insert_or_assign(key, now);
    }
    return now.own;
}

bool SaveContext::isOnlyWhereFree(const std::string &path) const
{
    const std::lock_guard<std::mutex> guard(m_writtenLock);
    return m_onlyWhereFree.contains(application::normalizedPathKey(path));
}

infrastructure::MayReplace SaveContext::mayRemoveOwn(const std::string &path, bool &anothers)
{
    using infrastructure::MayReplace;
    if (!isOnlyWhereFree(path)) {
        return mayReplace(path);  // by the scratch copy
    }
    // Who has it open is asked before the look: on FAT and exFAT under
    // Windows its time moves only as that program lets go (#577).
    const bool held = infrastructure::fileIsHeldOpen(path);
    try {
        anothers = !isOwnFile(path);
    } catch (const std::exception &) {
        if (!held) {
            throw;
        }
        return MayReplace::NotNow;  // held with no sharing: read once it is free
    }
    return anothers ? MayReplace::Changed : held ? MayReplace::NotNow : MayReplace::Yes;
}

bool SaveContext::holdsAnothersFile(const std::string &path) const
{
    if (!isOnlyWhereFree(path)) {
        return false;
    }
    std::error_code ec;
    if (!infrastructure::existsAsWindowsSaysIt(infrastructure::longPathSafe(pathFromUtf8(path)), ec) && !ec) {
        return false;
    }
    try {
        return !isOwnFile(path);
    } catch (const std::exception &) {
        return true;
    }
}

void SaveContext::noteFoundAnothers(const std::string &path)
{
    m_foundAnothers.insert(application::normalizedPathKey(path));
}

bool SaveContext::wasFoundAnothers(const std::string &path) const
{
    return m_foundAnothers.contains(application::normalizedPathKey(path));
}

QString SaveContext::leftInPlace(bool *plural) const
{
    std::vector<std::string> files;
    for (const auto &[key, file] : m_leftInPlace) {
        files.push_back(file);
    }
    return files.empty() ? QString() : namedOnStick(files, stickRoot(), plural);
}

infrastructure::DurableWriteObserver *SaveContext::writeObserver()
{
    if (!m_writeObserver) {
        m_writeObserver = std::make_unique<SaveWriteObserver>(*this);
    }
    return m_writeObserver.get();
}

void SaveContext::notePutBackTime(const Checkpoint &checkpoint)
{
    if (!checkpoint.before) {
        return;
    }
    std::error_code timeEc;
    const fs::file_time_type after =
        fs::last_write_time(infrastructure::longPathSafe(pathFromUtf8(checkpoint.original)), timeEc);
    if (timeEc) {
        return;
    }
    // The time before this save first wrote it, the last one after. A
    // change rolled back first took its copy after an earlier change of
    // this save wrote the file; the save's own copy (keptForSave) has the
    // time from before it.
    const auto [kept, isNew] = m_putBackTimes.try_emplace(
        application::normalizedPathKey(checkpoint.original), PutBackTime{checkpoint.original, *checkpoint.before, after});
    if (checkpoint.keptForSave) {
        kept->second.before = *checkpoint.before;
    }
    kept->second.after = after;
}

std::map<std::string, std::filesystem::file_time_type> SaveContext::writtenTimes() const
{
    const std::lock_guard lock(m_writtenLock);
    std::map<std::string, std::filesystem::file_time_type> times;
    for (const auto &[key, file] : m_written) {
        std::error_code ec;
        const fs::file_time_type now = fs::last_write_time(infrastructure::longPathSafe(pathFromUtf8(file.path)), ec);
        if (!ec) {
            times.emplace(key, now);
        }
    }
    return times;
}

std::vector<SaveContext::PutBackTime> SaveContext::putBackTimes() const
{
    std::vector<PutBackTime> times;
    for (const auto &[key, time] : m_putBackTimes) {
        times.push_back(time);
    }
    return times;
}

void SaveContext::noteRecordFiles(const std::vector<std::string> &files)
{
    for (const std::string &file : files) {
        if (!file.empty() && m_recordFileKeys.insert(application::normalizedPathKey(file)).second) {
            m_recordFiles.push_back(file);
        }
    }
}

void SaveContext::status(const QString &text) const
{
    if (m_log) {
        m_log->release();  // a step ends here: the stick's log is not held open across it
    }
    if (m_status) {
        m_status(text);
    }
}

QString SaveContext::pathFor(const QString &format) const
{
    return format == "engine" ? m_enginePath : m_rekordboxPath;
}

std::string SaveContext::stickRoot() const
{
    const QString &any = m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath;
    return infrastructure::backup::stickRootForCatalogPath(any.toStdString());
}

application::OperationLog &SaveContext::log()
{
    if (!m_log) {
        m_log = std::make_unique<infrastructure::logging::FileOperationLog>(
            infrastructure::backup::operationLogForStickRoot(stickRoot()), stickRoot());
    }
    return *m_log;
}

// Before the first catalog file is written, the stick says which records
// this save made, so a save that never finishes can still be undone by a
// session opened later; see infrastructure/backup/interrupted_save.hpp.
// The session removes the note when the save finishes.
bool SaveContext::noteSaveInProgress()
{
    // The second half of one click names the first half's records first:
    // they are the older ones, and the session that takes the note up
    // restores the last named first, so the files come back as they were
    // before the click (LibraryEditSession::adoptInterruptedSave()).
    // An undo names the records it restores; Carry On's put-back names
    // the first half's (spared) before them, so a put-back cut off in turn
    // still leads back to before the whole click. Each once.
    std::vector<std::string> ids;
    const auto name = [&ids](const std::string &id) {
        if (std::find(ids.begin(), ids.end(), id) == ids.end()) {
            ids.push_back(id);
        }
    };
    for (const std::string &id : m_spareOfThisClick) {
        name(id);
    }
    for (const std::string &id : m_undoRecords) {
        name(id);
    }
    for (const UndoableBackup &backup : m_backups) {
        name(backup.id.toStdString());
    }
    if (ids.empty()) {
        // Every record this save made is gone again, and no earlier half
        // of the same click made any: nothing to undo from, and no note to
        // say otherwise.
        noteAsBeforeSave();
        m_noteMissing = false;
        return true;
    }
    const std::string backupDir = infrastructure::backup::backupDirForStickRoot(stickRoot());
    if (!m_noteBefore) {
        auto note = infrastructure::backup::readInterruptedSaveNote(backupDir);
        if (note.unreadable) {
            m_replacedUnreadableNote = true;
            // One put back or undone is most likely the note's own save.
            log().record(m_undoRecords.empty()
                             ? "the note of an earlier unfinished save in " + backupDir
                                   + " cannot be read and is replaced; that save is not offered for undo any more, its "
                                     "backup stays there"
                             : "the note of an unfinished save in " + backupDir
                                   + " cannot be read and is written anew, for the save that is being put back");
        }
        m_noteBefore = std::move(note);
    }
    m_noteStands = true;
    if (!infrastructure::backup::noteSaveInProgress(backupDir, ids)) {
        // The backup itself is there; only the way back after an
        // interruption is not. noteBeforeWriting() stops the save for it.
        m_noteFailure = infrastructure::lastDurableWriteFailure();
        m_noteMissing = true;
        log().record("could not note the save in progress in " + backupDir
                     + "; if this save is interrupted, Undo Last Save is not offered for it with Seabass started "
                       "again, its backup stays there");
        return false;
    }
    m_noteMissing = false;
    return true;
}

void SaveContext::noteBeforeWriting()
{
    if (noteSaveInProgress()) {
        return;
    }
    if (noteFoundStickFull()) {
        throw infrastructure::stick_backup::ArchiveDiskFullError(std::string(NoteNotWritten) + NoteNotWrittenFull);
    }
    throw std::runtime_error(NoteNotWritten);
}

bool SaveContext::noteUndoInProgress(std::vector<std::string> recordIds, bool ofUnfinishedSave)
{
    m_undoRecords = std::move(recordIds);
    m_undoesUnfinishedSave = ofUnfinishedSave;
    if (!hasStick() || noteSaveInProgress()) {
        return true;
    }
    const std::vector<std::string> noted =
        infrastructure::backup::interruptedSaveRecords(infrastructure::backup::backupDirForStickRoot(stickRoot()));
    return std::all_of(m_undoRecords.begin(), m_undoRecords.end(), [&noted](const std::string &id) {
        return std::find(noted.begin(), noted.end(), id) != noted.end();
    });
}

bool SaveContext::noteFoundStickFull() const
{
    return infrastructure::meansNoRoom(m_noteFailure);
}

void SaveContext::noteAsBeforeSave()
{
    const std::vector<std::string> undoing = std::exchange(m_undoRecords, {});
    m_noteStands = false;
    if (!m_noteBefore) {
        return;  // this save never wrote it
    }
    // The save an undo was to take back is as unfinished as before. A note of
    // it that the pull had taken, damaged or left short is not wanted back:
    // the whole one stays, for a session opened later (#600).
    const std::string backupDir = infrastructure::backup::backupDirForStickRoot(stickRoot());
    std::vector<std::string> note = m_noteBefore->ids;
    const bool namesThem = std::all_of(undoing.begin(), undoing.end(), [&note](const std::string &id) {
        return std::find(note.begin(), note.end(), id) != note.end();
    });
    if (m_undoesUnfinishedSave && !namesThem) {
        note = m_spareOfThisClick;
        for (const std::string &id : undoing) {
            if (std::find(note.begin(), note.end(), id) == note.end()) {
                note.push_back(id);
            }
        }
        // And what else it named: another program's record, after ours (#603).
        for (const std::string &id : m_noteBefore->ids) {
            if (std::find(note.begin(), note.end(), id) == note.end()
                && infrastructure::backup::notedRecordIsThere(backupDir, id)) {
                note.push_back(id);
            }
        }
    }
    if (note.empty()) {
        infrastructure::backup::clearSaveInProgress(backupDir);
    } else if (!infrastructure::backup::noteSaveInProgress(backupDir, note, m_noteBefore->writtenSince)) {
        log().record("could not note the earlier interrupted save in " + backupDir
                     + " again; Undo Last Save may not be offered for it any more, its backup stays there");
    }
    m_noteBefore.reset();
}

void SaveContext::aboutToRemoveForGood()
{
    if (!m_withoutUndoCopy || m_removedWithoutUndoCopy) {
        return;
    }
    const std::string backupDir = infrastructure::backup::backupDirForStickRoot(stickRoot());
    if (!infrastructure::backup::interruptedSaveRecords(backupDir).empty()) {
        infrastructure::backup::clearSaveInProgress(backupDir);
        // On the stick before the first removal is.
        infrastructure::fsyncDirectoryContaining(pathToUtf8(infrastructure::backup::interruptedSaveNote(backupDir)));
        const auto left = infrastructure::backup::readInterruptedSaveNote(backupDir);
        if (left.unreadable || !left.ids.empty()) {
            throw std::runtime_error("Nothing was deleted: the note of an earlier save that did not finish could not be "
                                     "taken off the stick. Check the stick, then save again.");
        }
        log().record("save: an earlier save that did not finish is no longer offered for undo; its backup stays in "
                     + backupDir);
    }
    m_removedWithoutUndoCopy = true;
}

application::BackupStore &SaveContext::backupStore()
{
    return archiveStore();
}

infrastructure::backup::FilesystemBackupStore &SaveContext::archiveStore()
{
    // Never alongside the undo copy, which has the store to itself until
    // the join. A failed copy does not throw from here: cleaning up after
    // it is what the store is wanted for then.
    if (m_undoCopy.valid()) {
        joinUndoCopyQuietly();
    }
    if (!m_backupStore) {
        m_backupStore = std::make_unique<infrastructure::backup::FilesystemBackupStore>(
            infrastructure::backup::backupDirForStickRoot(stickRoot()), stickRoot());
        m_backupStore->setArchiveRepairLog([this](const std::string &note) { log().record("save: " + note); });
    }
    return *m_backupStore;
}

namespace {
std::filesystem::path &checkpointFolderForTesting()
{
    static std::filesystem::path folder;
    return folder;
}
constexpr const char *SaveCheckpointPrefix = "seabass-save-checkpoint-";
constexpr const char *ChangeCheckpointPrefix = "seabass-change-checkpoint-";
}  // namespace

std::filesystem::path SaveContext::checkpointFolder()
{
    std::error_code ec;
    fs::path folder = checkpointFolderForTesting();
    if (folder.empty()) {
        const QString cache = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
        if (!cache.isEmpty()) {
            folder = pathFromQString(cache) / "seabass" / "checkpoints";
        }
    }
    if (!folder.empty()) {
        fs::create_directories(folder, ec);
        if (!ec && fs::is_directory(folder, ec)) {
            return folder;
        }
    }
    // No cache folder to be had: the temporary one, as before. The room
    // check in protectFile() measures whichever is used.
    return fs::temp_directory_path();
}

void SaveContext::removeStaleCheckpointFolders() noexcept
{
    try {
        std::vector<fs::path> places{checkpointFolder()};
        std::error_code ec;
        const fs::path temp = fs::temp_directory_path(ec);
        if (!ec && temp != places.front()) {
            places.push_back(temp);
        }
        for (const fs::path &place : places) {
            std::error_code listEc;
            for (const auto &entry : fs::directory_iterator(place, listEc)) {
                const std::string name = pathToUtf8(entry.path().filename());
                std::error_code typeEc;
                if (!entry.is_directory(typeEc)
                    || !(infrastructure::ownerIsGone(name, SaveCheckpointPrefix)
                         || infrastructure::ownerIsGone(name, ChangeCheckpointPrefix))) {
                    continue;
                }
                // Not one a day old or younger either: the cache folder can be shared by programs that
                // cannot see each other's process ids (a Flatpak's own pid namespace, a home folder on
                // the network), and then a living save's folder looks like a dead one's.
                std::error_code timeEc;
                const auto written = entry.last_write_time(timeEc);
                if (!timeEc && fs::file_time_type::clock::now() - written < std::chrono::hours(24)) {
                    continue;
                }
                std::error_code removeEc;
                fs::remove_all(entry.path(), removeEc);
            }
        }
    } catch (const std::exception &) {
    }
}

// Set before any save starts: protectFile() reads it from the save's thread.
void SaveContext::setCheckpointFolderForTesting(const std::filesystem::path &folder)
{
    checkpointFolderForTesting() = folder;
}

namespace {
std::optional<infrastructure::backup::StickSpace> &defaultSpaceForTesting()
{
    static std::optional<infrastructure::backup::StickSpace> space;
    return space;
}
}  // namespace

void SaveContext::setDefaultMeasuredSpaceForTesting(const std::optional<infrastructure::backup::StickSpace> &space)
{
    defaultSpaceForTesting() = space;
}

namespace {
std::optional<SaveContext::StickWriteCosts> &defaultWriteCostsForTesting()
{
    static std::optional<SaveContext::StickWriteCosts> costs;
    return costs;
}

double secondsSince(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}
}  // namespace

void SaveContext::setDefaultStickWriteCostsForTesting(const std::optional<StickWriteCosts> &costs)
{
    defaultWriteCostsForTesting() = costs;
}

const SaveContext::StickWriteCosts &SaveContext::stickWriteCosts() const
{
    if (defaultWriteCostsForTesting()) {
        return *defaultWriteCostsForTesting();
    }
    return m_writeCosts;
}

void SaveContext::noteWriteMeasured(std::uintmax_t bytes, double seconds)
{
    if (bytes < kMeasuredWriteMinBytes || seconds <= 0.0) {
        return;
    }
    m_measured.writeBytes += bytes;
    m_measured.writeSeconds += seconds;
    noteChangeTimeNotEdit(seconds);
}

void SaveContext::noteChangeTimeNotEdit(double seconds)
{
    if (m_inChange && seconds > 0.0) {
        m_changeNotEditSeconds += seconds;
    }
}

void SaveContext::noteFoldMeasured(double seconds)
{
    if (seconds <= 0.0) {
        return;
    }
    m_measured.foldSeconds += seconds;
    ++m_measured.folds;
}

void SaveContext::noteEngineEditStarted()
{
    if (m_inChange) {
        m_engineEditStart = std::chrono::steady_clock::now();
        m_engineEditNotEditBefore = m_changeNotEditSeconds;
    }
}

void SaveContext::noteEngineEditDone()
{
    if (!m_inChange || !m_engineEditStart) {
        return;
    }
    // Less what of it was a backup or a wait for the undo copy: counted
    // apart (noteChangeTimeNotEdit()), and not the edit's own.
    const double edit = secondsSince(*m_engineEditStart) - (m_changeNotEditSeconds - m_engineEditNotEditBefore);
    m_changeEngineSeconds += std::max(0.0, edit);
    ++m_changeEngineEdits;
    m_engineEditStart.reset();
}

void SaveContext::noteChangeMeasured(double seconds)
{
    if (m_changeWorkOfMany || infrastructure::openFileWaits() != m_changeWaitsBefore) {
        return;
    }
    m_measured.engineEditSeconds += m_changeEngineSeconds;
    m_measured.engineEdits += m_changeEngineEdits;
    if (m_changeOneLibraryDirect) {
        const double rest = seconds - m_changeEngineSeconds - m_changeNotEditSeconds;
        if (rest > 0.0) {
            m_measured.oneLibraryEditSeconds += rest;
            ++m_measured.oneLibraryEdits;
        }
    }
}

bool SaveContext::stagedChangeNeeds(const std::string &place) const
{
    return m_stagedNeed.anyAtOrUnder(place);
}

std::uint64_t SaveContext::releaseAutomaticBackupsIfTight()
{
    if (m_spaceForTesting) {
        return releaseAutomaticBackupsIfTight(*m_spaceForTesting);
    }
    if (defaultSpaceForTesting()) {
        return releaseAutomaticBackupsIfTight(*defaultSpaceForTesting());
    }
    // Free space only: the decision below goes by capacity and free bytes,
    // and walking PIONEER/USBANLZ for the worst-case backup size took up to
    // seconds on a cold stick for a figure this never reads.
    return releaseAutomaticBackupsIfTight(infrastructure::backup::measureStickFreeSpace(pathFromUtf8(stickRoot())));
}

std::uint64_t SaveContext::releaseAutomaticBackupsIfTight(const infrastructure::backup::StickSpace &space)
{
    if (space.capacityBytes == 0) {
        // measureStickFreeSpace() returns zeros for a stick it could not read
        // rather than throwing. Nothing measured means nothing deleted:
        // "I could not tell how full it is" is not a reason to start
        // removing the user's undo history.
        return 0;
    }
    const std::uint64_t headroom = space.headroomBytes();
    if (space.freeBytes >= headroom) {
        return 0;
    }

    try {
        // No lock is taken here. The stick's write lock is already held,
        // by whoever started this save (LibraryEditSession takes it around
        // the whole save loop), and StickWriteLock is flock() on an open
        // file description: deliberately NOT reentrant, so a second
        // acquisition from inside the first one throws StickBusyError
        // exactly as a second session would. Taking it here therefore did
        // not protect the records, it guaranteed this never ran -- the
        // catch below turned every call into a silent "released 0 bytes".
        // The caller's lock is the stronger guarantee and covers the whole
        // save, this tidy-up included.
        if (m_replacedUnreadableNote) {
            // Any backup may be one of the earlier unfinished save's (#428).
            // This keeps them through this click only, both halves and a
            // Carry On included: the torn note is gone afterwards.
            log().record("save: the stick is short of room, but no automatic backup was deleted: the note of an "
                         "earlier unfinished save could not be read, so any of them may belong to that save");
            return 0;
        }
        // Every record this save made, not only the newest: together they
        // are the undo the user has just been offered.
        // With them the first half's, when this is the second half of
        // one click: Undo restores both.
        std::set<std::string> thisSave(m_spareOfThisClick.begin(), m_spareOfThisClick.end());
        for (const UndoableBackup &backup : m_backups) {
            thisSave.insert(backup.id.toStdString());
        }
        const std::set<std::string> restoredFrom(m_undoRecords.begin(), m_undoRecords.end());
        const bool undone = !restoredFrom.empty();
        // Carry On's put-back, gone through: the records it restored from
        // are no longer needed and may be released. The note stops naming
        // them first, so a pull in between does not leave it naming a
        // record that is gone (the next session would refuse a good undo).
        // Not known to be on the stick, no record goes, and they stay named
        // here as they may still be there.
        if (m_noteStands && !m_undoRecords.empty() && !m_spareOfThisClick.empty()) {
            const std::vector<std::string> putBack = std::exchange(m_undoRecords, {});
            const std::string backupDir = infrastructure::backup::backupDirForStickRoot(stickRoot());
            if (!noteSaveInProgress()
                || !infrastructure::fsyncDirectoryContaining(
                    pathToUtf8(infrastructure::backup::interruptedSaveNote(backupDir)))) {
                m_undoRecords = putBack;
                log().record("save: the stick is short of room, but no automatic backup was deleted: the note of the "
                             "save in progress may still name them");
                return 0;
            }
        } else if (m_noteStands && !m_undoRecords.empty()) {
            // Any other undo, gone through: nothing is unfinished any more.
            // On the stick before a record goes; and while it is there, no
            // record goes.
            const std::string backupDir = infrastructure::backup::backupDirForStickRoot(stickRoot());
            const fs::path note = infrastructure::backup::interruptedSaveNote(backupDir);
            infrastructure::backup::clearSaveInProgress(backupDir);
            if (infrastructure::lookAt(note).presence != infrastructure::Presence::NotThere
                || !infrastructure::fsyncDirectoryContaining(pathToUtf8(note))) {
                log().record("save: the stick is short of room, but no automatic backup was deleted: the note of the "
                             "undone save may still be there");
                return 0;
            }
            m_undoRecords.clear();
            m_noteStands = false;
            m_noteBefore.reset();
        }
        // What an undo that stays on offer restores from: the last save's
        // records where this one made none and removed nothing for good, and
        // whatever the note on the stick names by now.
        if (!undone && m_backups.empty() && !m_removedWithoutUndoCopy) {
            thisSave.insert(m_undoMayNeed.begin(), m_undoMayNeed.end());
        }
        if (hasStick()) {
            const auto note = infrastructure::backup::readInterruptedSaveNote(
                infrastructure::backup::backupDirForStickRoot(stickRoot()));
            if (note.unreadable) {
                log().record("save: the stick is short of room, but no automatic backup was deleted: the note of an "
                             "earlier unfinished save cannot be read, so any of them may belong to that save");
                return 0;
            }
            thisSave.insert(note.ids.begin(), note.ids.end());
        }
        std::vector<std::string> released;
        const std::uint64_t freed = archiveStore().releaseAutomaticBackups(headroom - space.freeBytes, thisSave, &released);
        m_undoRecordsReleased = std::any_of(released.begin(), released.end(),
                                            [&](const std::string &id) { return restoredFrom.contains(id); });
        // A record that goes is an undo that is gone, so the stick says so,
        // as Free Up Space does for each one it deletes.
        if (hasStick()) {
            for (const std::string &id : released) {
                log().record("save: the stick is short of room, deleted automatic backup from an earlier save -> " + id);
            }
            // And once for the whole release, with why: how far under its
            // headroom the stick was and what came back. Without it a
            // release left only the per-record lines, which say what went
            // but not how much or for what threshold.
            if (!released.empty()) {
                log().record("save: released " + std::to_string(released.size()) + " automatic backup"
                             + (released.size() == 1 ? "" : "s") + " (" + std::to_string(freed)
                             + " bytes): the stick had " + std::to_string(space.freeBytes)
                             + " bytes free, under its headroom of " + std::to_string(headroom) + " bytes");
            }
        }
        return freed;
    } catch (const std::exception &e) {
        // Still never fails the save: this is an opportunistic tidy-up on
        // a save that already succeeded, and a warning saying "could not
        // free space" beside "your changes are saved" would read as half
        // a failure. But it no longer passes in silence. The old handler
        // returned 0 and said nothing, which is how a nested-lock throw
        // on every single call went unnoticed for as long as it did: the
        // stick filled up, the number said zero, and zero is also what a
        // stick with plenty of room reports.
        if (hasStick()) {
            log().record(std::string("save: the stick is below its headroom and the automatic backups "
                                     "could not be released: ")
                         + e.what());
        }
        return 0;
    }
}

std::vector<std::string> SaveContext::walSidecarsOf(const std::string &file)
{
    return infrastructure::backup::walSidecarsOf(file);
}

// The files backupAllNow() copies for `targets`, grouped by label in
// first-seen order, because a save may hold several kinds of change from
// one page and each keeps its own record.
//
// Deduplicated (both here and against what the save already backed up)
// by normalizedPathKey(), not the raw string: two call sites can spell
// the same file differently (one built with fs::path's native
// separators, another by plain string concatenation with a literal '/')
// and did, on Windows -- the raw-string dedup let export.pdb through
// twice, backed up under two "different" keys for the one real file.
SaveContext::BackupPlan SaveContext::planBackup(const std::vector<BackupTarget> &targets) const
{
    BackupPlan plan;
    std::set<std::string> seen;
    auto add = [&](const std::string &file, const std::string &label, bool absent) {
        if (file.empty() || m_backedUp.contains(application::normalizedPathKey(file))
            || !seen.insert(application::normalizedPathKey(file)).second) {
            return;
        }
        if (!plan.byLabel.contains(label) && !plan.absentByLabel.contains(label)) {
            plan.labelOrder.push_back(label);
        }
        (absent ? plan.absentByLabel : plan.byLabel)[label].push_back(file);
    };
    for (const auto &target : targets) {
        for (const std::string &sidecar : walSidecarsOf(target.file)) {
            add(sidecar, target.label, false);
        }
        bool absent = false;
        if (target.removeOnRestoreIfAbsent && !target.file.empty()) {
            // A stat that fails is not "absent": that file goes the
            // ordinary way, and a removal is never recorded on a guess.
            std::error_code ec;
            // Prefixed, since Windows calls a file past MAX_PATH absent.
            absent = !infrastructure::existsAsWindowsSaysIt(infrastructure::longPathSafe(pathFromUtf8(target.file)), ec) && !ec;
        }
        add(target.file, target.label, absent);
    }
    return plan;
}

size_t SaveContext::BackupPlan::files() const
{
    size_t total = 0;
    for (const auto &entry : byLabel) {
        total += entry.second.size();
    }
    return total;
}

std::uint64_t SaveContext::BackupPlan::unitsOf(const std::vector<std::string> &files)
{
    // The store's own rule (#345): a file counts one unit per
    // CopyChunkBytes it holds, rounded up, and at least one; a file that
    // is not there counts one. Asked as the store asks it, so a long path
    // on Windows is sized, not counted as absent.
    constexpr std::uint64_t chunk = infrastructure::backup::FilesystemBackupStore::CopyChunkBytes;
    std::uint64_t total = 0;
    for (const std::string &file : files) {
        std::error_code ec;
        const std::uintmax_t size = fs::file_size(infrastructure::longPathSafe(pathFromUtf8(file)), ec);
        if (ec) {
            total += 1;
        } else {
            total += std::max<std::uint64_t>(1, (static_cast<std::uint64_t>(size) + chunk - 1) / chunk);
        }
    }
    return total;
}

std::uint64_t SaveContext::BackupPlan::units() const
{
    std::uint64_t total = 0;
    for (const auto &entry : byLabel) {
        total += unitsOf(entry.second);
    }
    for (const auto &entry : absentByLabel) {
        total += entry.second.size();
    }
    return total + checkUnits();
}

std::uint64_t SaveContext::BackupPlan::checkUnits() const
{
    return files() / UndoCopyFilesCheckedPerUnit;
}

std::uint64_t SaveContext::countBackupUnits(const std::vector<BackupTarget> &targets) const
{
    return planBackup(targets).units();
}

namespace
{

std::string databaseOf(const std::string &path);

using infrastructure::backup::bytesOf;
using infrastructure::backup::LateBackupReserve;

std::vector<infrastructure::backup::FileToWrite> filesOf(const std::vector<BackupTarget> &targets)
{
    std::vector<infrastructure::backup::FileToWrite> files;
    files.reserve(targets.size());
    for (const BackupTarget &target : targets) {
        files.push_back({target.file, target.removeOnRestoreIfAbsent, target.adds});
    }
    return files;
}

}  // namespace

std::uint64_t SaveContext::roomToPutBack(const std::vector<BackupTarget> &targets)
{
    return infrastructure::backup::roomToPutBack(filesOf(targets));
}

std::uint64_t SaveContext::roomToSave(const std::vector<BackupTarget> &targets)
{
    return infrastructure::backup::roomToSave(filesOf(targets));
}

void SaveContext::countedForRoom(const std::vector<BackupTarget> &targets)
{
    m_counted.emplace();
    m_roomKept = 0;
    std::uint64_t largest = 0;
    for (const BackupTarget &target : targets) {
        m_counted->insert(application::normalizedPathKey(target.file));
        largest = std::max(largest, bytesOf({target.file}));
        for (const std::string &sidecar : walSidecarsOf(target.file)) {
            largest = std::max(largest, bytesOf({sidecar}));
        }
    }
    if (roomToPutBack(targets) != 0) {
        m_roomKept = largest + LateBackupReserve;
    }
}

void SaveContext::lookAtLateBackup(const std::string &file)
{
    if (!m_counted || m_counted->contains(application::normalizedPathKey(databaseOf(file)))
        || m_counted->contains(application::normalizedPathKey(file))) {
        return;
    }
    m_undeclared.push_back(file);
    log().record("save: backed up late, not declared before the first write: " + file);
    if (qEnvironmentVariableIsSet("SEABASS_TELL_UNDECLARED")) {
        std::cerr << "UNDECLARED: " << file << std::endl;  // for a whole ctest run
    }
    if (!m_inChange || m_roomKept == 0) {
        return;
    }
    const std::uint64_t size = bytesOf({file});
    const auto free = infrastructure::backup::availableBytes(pathFromUtf8(stickRoot()));
    if (free && *free < size + std::max(m_roomKept, size + LateBackupReserve)) {
        throw std::system_error(std::make_error_code(std::errc::no_space_on_device),
                                "no room to back up " + pathToUtf8(pathFromUtf8(file).filename())
                                    + " and still put everything back");
    }
    m_roomKept = std::max(m_roomKept, size + LateBackupReserve);  // it goes back like the others
}

void SaveContext::lookAtNewFile(const std::string &file)
{
    if (!m_counted || m_roomKept == 0 || m_counted->contains(application::normalizedPathKey(file))) {
        return;
    }
    const auto free = infrastructure::backup::availableBytes(pathFromUtf8(stickRoot()));
    if (free && *free < m_roomKept) {
        throw std::system_error(std::make_error_code(std::errc::no_space_on_device),
                                "no room to write " + pathToUtf8(pathFromUtf8(file).filename())
                                    + " and still put everything back");
    }
}

std::optional<SaveContext::ShortOfRoom> SaveContext::shortOfRoomToPutBack(const std::vector<BackupTarget> &targets,
                                                                         bool withUndoCopy) const
{
    ShortOfRoom room;
    room.needed = roomToPutBack(targets);
    if (room.needed == 0) {
        return std::nullopt;
    }
    if (withUndoCopy) {
        for (const auto &[label, files] : planBackup(targets).byLabel) {
            room.needed += bytesOf(files);
        }
    }
    const auto free = infrastructure::backup::availableBytes(pathFromUtf8(stickRoot()));
    if (!free || *free >= room.needed) {
        return std::nullopt;
    }
    room.free = *free;
    return room;
}

std::optional<SaveContext::ShortOfRoom> SaveContext::shortOfRoomForUndoCopy(const std::vector<BackupTarget> &targets) const
{
    ShortOfRoom room;
    room.needed = roomToPutBack(targets);
    if (room.needed == 0) {
        room.needed = LateBackupReserve;
    }
    for (const auto &[label, files] : planBackup(targets).byLabel) {
        room.needed += bytesOf(files);
    }
    const auto free = infrastructure::backup::availableBytes(pathFromUtf8(stickRoot()));
    if (!free || *free >= room.needed) {
        return std::nullopt;
    }
    room.free = *free;
    return room;
}

void SaveContext::backupAllNow(const std::vector<BackupTarget> &targets, bool tickProgress,
                               std::optional<std::uint64_t> progressCap)
{
    joinUndoCopy();
    noteOnlyWhereFree(targets);
    BackupPlan plan = planBackup(targets);
    std::vector<std::string> &labelOrder = plan.labelOrder;
    std::map<std::string, std::vector<std::string>> &byLabel = plan.byLabel;
    if (m_inChange) {
        for (const auto &[label, files] : byLabel) {
            for (const std::string &file : files) {
                lookAtLateBackup(file);
            }
        }
        for (const auto &[label, files] : plan.absentByLabel) {
            for (const std::string &file : files) {
                lookAtNewFile(file);
            }
        }
    }

    // The records this call makes, so that when a later label's backup
    // fails (the stick filled up) the earlier ones go with it: the save
    // is refused as a whole, and a record with no save behind it would
    // sit in Manage Backups taking space on a stick that has none. A
    // label that already had a record keeps it -- addToArchive() leaves
    // a record exactly as it was when it fails.
    // Ticked for the progress bar, in the undo copy's units: a sync of a
    // few hundred tracks backs up a few hundred analysis files over USB,
    // which took long enough with a still bar to look like a hang, and
    // most of an undo copy is a few large database files, which step only
    // once per file counted that way, so a file larger than one chunk
    // ticks once per chunk as it copies (#345). Not announced here: the
    // save loop announced its one bar already, with countBackupUnits() as
    // the first stretch of the total (#58), passed as `progressCap` so a
    // file that grew since that count cannot tick past it.
    const std::uint64_t totalUnits = plan.units();
    const std::uint64_t cap = progressCap.value_or(totalUnits);
    std::uint64_t unitsBefore = 0;
    // The units the store told for the label it is copying, and the
    // highest tick given: a label's stretch is what its copy told, not
    // its files' sizes asked again, so a file that shrank once copied (a
    // WAL checkpointed meanwhile) cannot step the bar back (#345).
    std::uint64_t toldInLabel = 0;
    std::uint64_t ticked = 0;
    const auto tickTo = [this, &ticked, cap](std::uint64_t reached) {
        ticked = std::max(ticked, std::min(reached, cap));
        progress().tick(static_cast<size_t>(ticked));
    };
    const bool storeTells = tickProgress && totalUnits > 0;
    struct ClearCopyProgress
    {
        infrastructure::backup::FilesystemBackupStore &store;
        ~ClearCopyProgress()
        {
            store.setCopyProgress({});
            store.setFileProgress({});
            store.setCopyingFile({});
        }
    } clearCopyProgress{archiveStore()};
    if (storeTells) {
        archiveStore().setCopyProgress([&unitsBefore, &toldInLabel, &tickTo](std::uint64_t done) {
            toldInLabel = std::max(toldInLabel, done);
            tickTo(unitsBefore + done);
        });
    }
    // Every file is noted before the first copy, so that one another
    // program changes while the copy waits for an earlier, held file stops
    // the save, also when it is not copied yet (stopIfCopiedFilesChanged()):
    // copied as the other program left it, the save would write over its
    // change without a word. Noted by size and time only, which the system
    // answers from what the plan has just asked of every file: the note's
    // first 100 bytes used to be read here too, one more open of every file
    // on the stick, thousands for an Analyse again of a whole stick and ten
    // seconds and more on a USB stick, with the bar standing still. They
    // are read just before each file is copied, and kept where its size and
    // time are still the ones noted; a file that moved on by then keeps the
    // first note, so the change is still seen.
    //
    // The bar moves through this pass too, one unit per
    // UndoCopyFilesCheckedPerUnit files (BackupPlan::checkUnits()), and the
    // label says so. A file written in the last two seconds has its head
    // read here too (noteSizeAndTimeBeforeCopying()). Then it says what is being copied: a large file by its
    // name and how far it is, so a few hundred MB of database do not sit
    // under one still line, and many small ones by how many are done. At
    // most ten labels a second, except a file's first and last.
    const size_t filesToCopy = plan.files();
    size_t filesBegun = 0;
    QString lastLabel;
    auto lastLabelAt = std::chrono::steady_clock::time_point{};
    const auto say = [&, this](const QString &text, bool always) {
        const auto now = std::chrono::steady_clock::now();
        if (!tickProgress || text == lastLabel || (!always && now - lastLabelAt < std::chrono::milliseconds(100))) {
            return;
        }
        lastLabel = text;
        lastLabelAt = now;
        status(text);
    };
    {
        size_t checked = 0;
        for (const auto &entry : plan.byLabel) {
            const std::vector<std::string> &files = entry.second;
            for (const std::string &file : files) {
                noteSizeAndTimeBeforeCopying(file);
                ++checked;
                say(QStringLiteral("Saving an undo copy: checking %1 of %2 files").arg(checked).arg(filesToCopy), checked == filesToCopy);
                if (tickProgress && checked % UndoCopyFilesCheckedPerUnit == 0) {
                    tickTo(checked / UndoCopyFilesCheckedPerUnit);
                }
            }
        }
        // The absent ones are not copied, so the store does not tell them.
        for (const auto &entry : plan.absentByLabel) {
            const std::vector<std::string> &files = entry.second;
            std::for_each(files.begin(), files.end(), [this](const std::string &file) { noteBeforeCopying(file); });
        }
        unitsBefore = plan.checkUnits();
    }
    archiveStore().setCopyingFile([&, this](const std::string &file, std::uint64_t done, std::uint64_t size) {
        if (done == 0) {
            noteHeadBeforeCopying(file);
            ++filesBegun;
        }
        if (size >= UndoCopyLargeFileBytes) {
            constexpr std::uint64_t mb = 1024 * 1024;
            say(QStringLiteral("Saving an undo copy: %1 (%2 of %3 MB)")
                    .arg(pathToQString(pathFromUtf8(file).filename()))
                    .arg(done >= size ? (size + mb / 2) / mb : done / mb)
                    .arg((size + mb / 2) / mb),
                done == 0 || done >= size);
        } else if (done == 0 && filesToCopy > 1) {
            say(QStringLiteral("Saving an undo copy: %1 of %2 files").arg(filesBegun).arg(filesToCopy),
                filesBegun == 1 || filesBegun == filesToCopy);
        }
    });

    std::vector<std::string> madeHere;
    const size_t backupsBefore = m_backups.size();
    try {
        for (const std::string &label : labelOrder) {
            const std::vector<std::string> &files = byLabel[label];
            const std::vector<std::string> &absent = plan.absentByLabel[label];
            toldInLabel = 0;
            auto existing = m_recordByLabel.find(label);
            application::BackupRecord record;
            if (existing != m_recordByLabel.end() && m_noteMissing) {
                noteBeforeWriting();
            }
            const auto started = std::chrono::steady_clock::now();
            if (existing == m_recordByLabel.end()) {
                // A label with only absent files still gets its record:
                // backup() leaves an empty archive, and the absent lines
                // are what its restore acts on. Noted in the same write
                // of the manifest as the copies: on a FAT32 stick every
                // durable rewrite of it is a writable close the kernel
                // waits a tenth of a second at.
                record = archiveStore().backup(files, label, absent);
                noteRecordFiles(files);
                noteRecordFiles(absent);
                noteChangeTimeNotEdit(secondsSince(started));
                madeHere.push_back(record.id);
                m_recordByLabel[label] = record.id;
                m_backups.push_back({pathToQString(pathFromUtf8(record.path).parent_path()),
                                     QString::fromStdString(record.id), QString::fromStdString(stickRoot()), QString::fromStdString(record.identity)});
                noteBeforeWriting();
            } else if (!files.empty()) {
                record = archiveStore().addToArchive(existing->second, files, absent);
                noteRecordFiles(files);
                noteRecordFiles(absent);
                noteChangeTimeNotEdit(secondsSince(started));
            } else {
                // Nothing to copy into the record this save already has;
                // only absent files to note in it. Logged by its id.
                record.id = existing->second;
                record.path = record.id;
                archiveStore().recordAbsent(record.id, absent);
                noteRecordFiles(absent);
            }
            log().record(label + ": backed up " + std::to_string(files.size()) + " file(s) -> " + record.path);
            const auto syncStarted = std::chrono::steady_clock::now();
            syncBackupLine();
            noteChangeTimeNotEdit(secondsSince(syncStarted));
            for (const std::string &file : absent) {
                log().record(label + ": " + pathToUtf8(pathFromUtf8(file).filename())
                             + " is not there yet; undoing this save removes it");
            }
            for (const std::string &file : files) {
                m_backedUp[application::normalizedPathKey(file)] = record.id;
            }
            for (const std::string &file : absent) {
                m_backedUp[application::normalizedPathKey(file)] = record.id;
            }
            unitsBefore += (storeTells ? toldInLabel : BackupPlan::unitsOf(files))
                + static_cast<std::uint64_t>(absent.size());
            if (tickProgress) {
                tickTo(unitsBefore);
            }
        }
        stopIfCopiedFilesChanged();
    } catch (...) {
        int removedHere = 0;
        std::vector<std::string> stayedHere;
        for (const std::string &madeId : madeHere) {
            // Counted, not assumed. remove() answers false without
            // throwing when the record will not go, and a record still
            // on the stick that has been dropped from m_backups is one
            // nothing can undo from and nothing will clean up -- under a
            // log line saying it was removed. discardBackupsTakenThisSave()
            // below was fixed for exactly this ("Counting calls rather
            // than removals is how a leftover survives under a log line
            // saying it was removed"); this path was not.
            if (archiveStore().remove(madeId)) {
                ++removedHere;
                std::erase_if(m_recordByLabel, [&](const auto &entry) { return entry.second == madeId; });
                std::erase_if(m_backedUp, [&](const auto &entry) { return entry.second == madeId; });
            } else {
                stayedHere.push_back(madeId);
            }
        }
        // Only the records that really went are forgotten -- by id, not
        // by count. The first version of this resized the list back only
        // when EVERY removal succeeded, which is the opposite of what
        // this comment said: one record that would not go kept every
        // successfully DELETED record in m_backups, and takeBackups()
        // then handed the save loop an Undo pointing at an archive that
        // is no longer on the stick.
        //
        // A record that stayed keeps its place, so the save still knows
        // it is there; a record that went leaves, whatever happened to
        // the others.
        std::erase_if(m_backups, [&](const UndoableBackup &backup) {
            const std::string id = backup.id.toStdString();
            return std::find(madeHere.begin(), madeHere.end(), id) != madeHere.end()
                && std::find(stayedHere.begin(), stayedHere.end(), id) == stayedHere.end();
        });
        // The note followed m_backups up; it follows it down too, or it
        // would name records that are gone.
        noteSaveInProgress();
        if (!madeHere.empty()) {
            log().record("backup failed: removed " + std::to_string(removedHere) + " of "
                         + std::to_string(madeHere.size()) + " record(s) this save had already made");
        }
        for (const std::string &id : stayedHere) {
            log().record("backup failed: record " + id + " could NOT be removed and is still on the stick");
        }
        throw;
    }
}

namespace
{
// A background undo copy that failed: what failed, and what became of the
// records it had made by then, for the log at the join.
class UndoCopyFailed : public std::runtime_error
{
public:
    UndoCopyFailed(const std::string &what, int made, int removed, std::vector<std::string> stayed, bool metOpenFile,
                   bool stickFull)
        : std::runtime_error(what), made(made), removed(removed), stayed(std::move(stayed)),
          metOpenFile(metOpenFile), stickFull(stickFull)
    {
    }
    int made;
    int removed;
    std::vector<std::string> stayed;
    bool metOpenFile;
    bool stickFull;
};
// The database a -wal or -journal belongs to; any other file itself.
std::string databaseOf(const std::string &path);
}  // namespace

namespace
{
std::chrono::milliseconds &undoCopyDelayForTesting()
{
    static std::chrono::milliseconds delay{0};
    return delay;
}

std::optional<std::uintmax_t> &undoCopyHashBudgetForTesting()
{
    static std::optional<std::uintmax_t> bytes;
    return bytes;
}
}  // namespace

void SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds delay)
{
    undoCopyDelayForTesting() = delay;
}

void SaveContext::setUndoCopyHashBudgetForTesting(std::optional<std::uintmax_t> bytes)
{
    undoCopyHashBudgetForTesting() = bytes;
}

bool SaveContext::startUndoCopyInBackground(const std::vector<BackupTarget> &targets)
{
    joinUndoCopy();
    if (!m_recordByLabel.empty()) {
        return false;
    }
    noteOnlyWhereFree(targets);
    infrastructure::backup::FilesystemBackupStore &store = archiveStore();
    BackupPlan plan = planBackup(targets);
    std::set<std::string> pending;
    for (const auto &entry : plan.byLabel) {
        for (const std::string &file : entry.second) {
            pending.insert(application::normalizedPathKey(file));
        }
    }
    for (const auto &entry : plan.absentByLabel) {
        for (const std::string &file : entry.second) {
            pending.insert(application::normalizedPathKey(file));
        }
    }
    {
        const std::lock_guard<std::mutex> lock(m_undoCopyNotesMutex);
        m_undoCopyNotes.clear();
    }
    store.setFileProgress({});
    store.setCopyingFile({});
    // Nor in units: the save's own thread ticks those, once per change,
    // and a worker ticking them too would race it.
    store.setCopyProgress({});
    store.setArchiveRepairLog([this](const std::string &note) {
        const std::lock_guard<std::mutex> lock(m_undoCopyNotesMutex);
        m_undoCopyNotes.push_back(note);
    });
    const size_t files = plan.files();
    std::vector<Copied> before;
    for (const auto *byLabelOf : {&plan.byLabel, &plan.absentByLabel}) {
        for (const auto &entry : *byLabelOf) {
            for (const std::string &file : entry.second) {
                before.push_back({file, infrastructure::ContentStamp::of(pathFromUtf8(file)), {}});
            }
        }
    }
    // What each holds as well, the smallest first, up to the budget. No
    // change has read them yet, so this is what the save's edits start from.
    // It costs the stick little: the first change copies the same files
    // aside right after this, from what the system has just read.
    std::vector<std::pair<std::uintmax_t, Copied *>> bySize;
    for (Copied &file : before) {
        bySize.emplace_back(file.before.stamp.size, &file);
    }
    std::sort(bySize.begin(), bySize.end());
    const std::uintmax_t budget = undoCopyHashBudgetForTesting().value_or(infrastructure::WholeFileStampBudget);
    std::uintmax_t left = budget;
    std::size_t hashed = 0;
    const auto hashStarted = std::chrono::steady_clock::now();
    for (const auto &[size, file] : bySize) {
        // Cancelled before its first change the save writes nothing, and a
        // slow stick takes seconds for this. A file not hashed only means a
        // time that moves on it counts as a change.
        if (m_cancel.cancelled()) {
            break;
        }
        if (!file->before.stamp.present || size > left) {
            continue;
        }
        left -= size;
        ++hashed;
        const fs::path path = pathFromUtf8(file->path);
        const auto whole = infrastructure::stampWholeFile(path, true).db;
        if (whole.headRead && infrastructure::StickDatabaseStamp::fileStamp(path, 100) == file->before.stamp) {
            file->whole = whole.head;
        }
    }
    if (hashed > 0) {
        log().record("save: hashed " + std::to_string(hashed) + " of " + std::to_string(before.size()) + " file(s), "
                     + std::to_string(budget - left) + " bytes, in "
                     + std::to_string(std::llround(secondsSince(hashStarted) * 1000.0)) + " ms before the undo copy");
    }
    try {
        // The thread touches the store and the files, nothing of this
        // object: the records are registered at the join, on this thread.
        m_undoCopy = std::async(std::launch::async, [&store, plan = std::move(plan),
                                                     delay = undoCopyDelayForTesting()]() mutable {
            if (delay.count() > 0) {
                std::this_thread::sleep_for(delay);
            }
            const infrastructure::NeverWait here;
            const std::uint64_t waitsBefore = infrastructure::openFileWaits();
            std::vector<UndoCopyDone> done;
            try {
                for (const std::string &label : plan.labelOrder) {
                    UndoCopyDone copy;
                    copy.label = label;
                    copy.files = plan.byLabel[label];
                    copy.absent = plan.absentByLabel[label];
                    // The absent files in the same manifest write as the
                    // copies, as backupAllNow() notes them.
                    copy.record = store.backup(copy.files, label, copy.absent);
                    done.push_back(copy);
                }
            } catch (const std::exception &e) {
                // As backupAllNow() does: the records made here go, counted.
                int removed = 0;
                std::vector<std::string> stayed;
                for (const UndoCopyDone &copy : done) {
                    if (store.remove(copy.record.id)) {
                        ++removed;
                    } else {
                        stayed.push_back(copy.record.id);
                    }
                }
                throw UndoCopyFailed(e.what(), static_cast<int>(done.size()), removed, std::move(stayed),
                                     infrastructure::openFileWaits() != waitsBefore, isStickFull(e));
            }
            return done;
        });
    } catch (const std::system_error &) {
        // No thread: nothing started, nothing changed but the log hook.
        store.setArchiveRepairLog([this](const std::string &note) { log().record("save: " + note); });
        return false;
    }
    m_undoCopyPending = std::move(pending);
    m_undoCopyAwaited.clear();
    m_undoCopyFiles = files;
    m_undoCopyTargets = targets;
    m_undoCopyBefore = std::move(before);
    return true;
}

// Before the commits: nothing of the stick's own is written yet. The
// detail is in the log; a full stick is said in its own words, and in the
// type, so that isStickFull() still tells it further up.
void SaveContext::throwUndoCopyFailed() const
{
    if (m_undoCopyFoundStickFull) {
        throw infrastructure::stick_backup::ArchiveDiskFullError(stickFullMessage(true));
    }
    throw std::runtime_error(*m_undoCopyFailed);
}

void SaveContext::joinUndoCopy()
{
    if (m_undoCopyFailed) {
        throwUndoCopyFailed();
    }
    if (m_undoCopy.valid()) {
        collectUndoCopy();
    }
    // Not for a save that failed: it has written nothing of the stick's own
    // and goes back, so there is nothing to undo, and nothing to wait for.
    if (m_undoCopyOwed && !m_saveFailed) {
        retakeUndoCopy();
    }
}

void SaveContext::retakeUndoCopy()
{
    m_undoCopyOwed = false;
    m_undoCopyPending.clear();
    struct Retaking
    {
        bool &on;
        explicit Retaking(bool &flag) : on(flag) { on = true; }
        ~Retaking() { on = false; }
    } retaking{m_undoCopyRetaking};
    const auto started = std::chrono::steady_clock::now();
    try {
        // Times its own archives for the change running.
        const double notEditBefore = m_changeNotEditSeconds;
        backupAllNow(m_undoCopyTargets);
        std::string changed;
        std::string notLookedAt;
        for (Copied &file : m_undoCopyBefore) {
            const std::string key = application::normalizedPathKey(databaseOf(file.path));
            // Compared by its commit (mayReplace()), which knows a time that
            // moved on the same bytes is no change.
            if (m_scratchSources.contains(key) && m_redirects.contains(key)) {
                continue;
            }
            const auto differs = [this, &file, &notLookedAt] {
                const auto now = infrastructure::StickDatabaseStamp::fileStamp(pathFromUtf8(file.path), 100);
                const auto since = sinceNoted(file.path, file.before, now);
                if (since == infrastructure::ContentStamp::Since::CannotTell && !file.before.mayBeWritten()) {
                    notLookedAt = pathToUtf8(pathFromUtf8(file.path).filename());
                }
                // Nothing is written yet: what is not as the copy is theirs.
                return since == infrastructure::ContentStamp::Since::Changed || file.before.mayBeWritten();
            };
            // Again once the stick is known to be there: one that went is
            // nobody's change.
            if (differs() && settled() && differs()) {
                m_changedByOthers.insert(application::normalizedPathKey(file.path));
                changed = pathToUtf8(pathFromUtf8(file.path).filename());
            }
        }
        if (!changed.empty()) {
            throw std::runtime_error(changed
                                     + " was changed by another program while Seabass waited for an open file. Open "
                                       "the stick again to see what is on it now.");
        }
        if (!notLookedAt.empty()) {
            throw std::runtime_error(notLookedAt + " could not be looked at");
        }
        m_changeNotEditSeconds = notEditBefore;
    } catch (const std::exception &e) {
        m_undoCopyFailed = std::string("could not back up before saving: ") + e.what();
        m_undoCopyFoundStickFull = isStickFull(e);
        log().record("save: " + *m_undoCopyFailed);
        throwUndoCopyFailed();
    }
    log().record("save: undo copy of " + std::to_string(m_undoCopyFiles)
                 + " file(s) taken again, after another program had one of them open");
    noteChangeTimeNotEdit(secondsSince(started));
}

infrastructure::ContentStamp::Known SaveContext::knownContent(const std::string &path)
{
    return [this, path](const std::string &whole) -> std::optional<bool> {
        if (databaseOf(path) != path) {
            return std::nullopt;  // a log: the database beside it is asked about
        }
        const std::string key = application::normalizedPathKey(path);
        bool wrote = false;
        {
            const std::lock_guard<std::mutex> guard(m_writtenLock);
            if (const auto it = m_cutOffWrites.wholes.find(key); it != m_cutOffWrites.wholes.end()) {
                wrote = !it->second.empty();
                if (std::find(it->second.begin(), it->second.end(), whole) != it->second.end()) {
                    return true;
                }
            }
        }
        // While a rollback runs, what it puts back is as good as put back.
        if (m_goingBack && std::any_of(m_goingBack->begin(), m_goingBack->end(), [&](const Checkpoint &c) {
                return !c.copy.empty() && application::normalizedPathKey(c.original) == key
                       && infrastructure::stampWholeFile(pathFromUtf8(c.copy), true).db.head == whole;
            })) {
            return true;
        }
        Checkpoint *copy = saveCopyOf(key);
        if (!copy) {
            return wrote ? std::optional<bool>(false) : std::nullopt;
        }
        return hashOfCopy(*copy) == whole
               || (path.ends_with(".db")
                   && infrastructure::onlyItsLogChanged(pathFromUtf8(path), pathFromUtf8(copy->copy)));
    };
}

SaveContext::Checkpoint *SaveContext::saveCopyOf(const std::string &key)
{
    const auto copy = std::find_if(m_saveCheckpoints.begin(), m_saveCheckpoints.end(), [&key](const Checkpoint &c) {
        return application::normalizedPathKey(c.original) == key;
    });
    return copy != m_saveCheckpoints.end() && !copy->copy.empty() ? &*copy : nullptr;
}

const std::string &SaveContext::hashOfCopy(Checkpoint &checkpoint)
{
    // Nobody writes the local copy: hashed once, read or not.
    if (!checkpoint.copyHash) {
        checkpoint.copyHash = infrastructure::stampWholeFile(pathFromUtf8(checkpoint.copy), true).db.head;
    }
    return *checkpoint.copyHash;
}

infrastructure::ContentStamp::Since SaveContext::sinceNoted(const std::string &path, infrastructure::ContentStamp &before,
                                                            const infrastructure::StickDatabaseStamp::File &now, bool theirsAlready)
{
    using Since = infrastructure::ContentStamp::Since;
    auto is = now;
    if (is.sameAsFarAsRead(before.stamp)) {
        const infrastructure::ContentStamp::Known asItIs = [](const std::string &) { return std::nullopt; };
        const Since since = before.contentSince(pathFromUtf8(path), is, theirsAlready ? asItIs : knownContent(path));
        if (since != Since::Changed) {
            return since;
        }
        // A program that let go since `now` moved the time only then (#577),
        // with or without a write.
        is = infrastructure::StickDatabaseStamp::fileStamp(pathFromUtf8(path), 100);
        if (is.sameAsFarAsRead(before.stamp)) {
            return Since::Changed;
        }
    }
    if (!is.looked || !before.stamp.looked) {
        return Since::CannotTell;
    }
    if (!onlyTimeMoved(path, before.stamp, is)) {
        return Since::Changed;
    }
    before = infrastructure::ContentStamp::of(pathFromUtf8(path), is);  // not compared with the old time again
    return Since::Same;
}

bool SaveContext::onlyTimeMoved(const std::string &path, const infrastructure::StickDatabaseStamp::File &before,
                                const infrastructure::StickDatabaseStamp::File &now)
{
    if (!m_undoCopy.valid() && !m_undoCopyOwed && !m_undoCopyRetaking) {
        return false;
    }
    if (!before.present || !now.present || now.size != before.size
        || (before.headRead && now.headRead && now.head != before.head)) {
        return false;
    }
    const std::string key = application::normalizedPathKey(path);
    const auto began = std::find_if(m_undoCopyBefore.begin(), m_undoCopyBefore.end(), [&key](const Copied &file) {
        return application::normalizedPathKey(file.path) == key;
    });
    std::string was = began != m_undoCopyBefore.end() ? began->whole : std::string();
    const auto kept = std::find_if(m_saveCheckpoints.begin(), m_saveCheckpoints.end(), [&key](const Checkpoint &c) {
        return application::normalizedPathKey(c.original) == key;
    });
    const bool hasCopy = kept != m_saveCheckpoints.end();
    if (was.empty() && !(hasCopy && kept->asUndoCopyBegan)) {
        return false;  // nothing says what it held: no file is hashed for that
    }
    if (hasCopy) {
        if (was.empty()) {
            was = hashOfCopy(*kept);
        }
        if (was.empty() || hashOfCopy(*kept) != was) {
            return false;
        }
    }
    const auto live = infrastructure::stampWholeFile(pathFromUtf8(path), true).db;
    return live.headRead && live.head == was;
}

void SaveContext::collectUndoCopy()
{
    // The wait and the registration are not the edit of a change that
    // joins: timed whole, and left out of its time (noteChangeMeasured()).
    // The copy's own seconds are not: it ran alongside, mostly while
    // nothing waited for it.
    const auto joinStarted = std::chrono::steady_clock::now();
    // Moved out first: every path below is past the copy, and the store's
    // accessor must not try to join it again.
    std::future<std::vector<UndoCopyDone>> copy = std::move(m_undoCopy);
    std::vector<UndoCopyDone> done;
    std::optional<std::string> failure;
    bool stickFull = false;
    try {
        done = copy.get();
    } catch (const UndoCopyFailed &e) {
        failure = e.what();
        stickFull = e.stickFull;
        m_undoCopyOwed = e.metOpenFile;
        if (e.made > 0) {
            log().record("backup failed: removed " + std::to_string(e.removed) + " of " + std::to_string(e.made)
                         + " record(s) this save had already made");
        }
        for (const std::string &id : e.stayed) {
            log().record("backup failed: record " + id + " could NOT be removed and is still on the stick");
        }
    } catch (const std::exception &e) {
        failure = e.what();
        stickFull = isStickFull(e);
    } catch (...) {
        failure = "unknown error";
    }
    m_backupStore->setArchiveRepairLog([this](const std::string &note) { log().record("save: " + note); });
    std::vector<std::string> notes;
    {
        const std::lock_guard<std::mutex> lock(m_undoCopyNotesMutex);
        notes.swap(m_undoCopyNotes);
    }
    for (const std::string &note : notes) {
        log().record("save: " + note);
    }
    if (m_undoCopyOwed) {
        // Its files stay pending: none has its copy yet.
        log().record("save: the undo copy met an open file and is taken again: " + *failure);
        return;
    }
    m_undoCopyPending.clear();
    if (failure) {
        m_undoCopyFailed = "could not back up before saving: " + *failure;
        m_undoCopyFoundStickFull = stickFull;
        log().record("save: " + *m_undoCopyFailed);
        throwUndoCopyFailed();
    }
    for (const UndoCopyDone &made : done) {
        m_recordByLabel[made.label] = made.record.id;
        noteRecordFiles(made.files);
        noteRecordFiles(made.absent);
        m_backups.push_back({pathToQString(pathFromUtf8(made.record.path).parent_path()),
                             QString::fromStdString(made.record.id), QString::fromStdString(stickRoot()), QString::fromStdString(made.record.identity)});
        log().record(made.label + ": backed up " + std::to_string(made.files.size()) + " file(s) -> "
                     + made.record.path);
        syncBackupLine();
        for (const std::string &file : made.absent) {
            log().record(made.label + ": " + pathToUtf8(pathFromUtf8(file).filename())
                         + " is not there yet; undoing this save removes it");
        }
        for (const std::string &file : made.files) {
            m_backedUp[application::normalizedPathKey(file)] = made.record.id;
        }
        for (const std::string &file : made.absent) {
            m_backedUp[application::normalizedPathKey(file)] = made.record.id;
        }
    }
    // Before the first catalog file is written, as backupAllNow() notes it:
    // nothing of the stick's own is written before this join.
    try {
        noteBeforeWriting();
        stopIfAFlushWasLost(true);
    } catch (const std::exception &e) {
        m_undoCopyFailed = e.what();  // for every later join
        m_undoCopyFoundStickFull = isStickFull(e);
        log().record("save: " + *m_undoCopyFailed);
        // Copies of a stick this save never changed, as before the first
        // change (runSaveLoop()).
        discardBackupsTakenThisSave();
        noteAsBeforeSave();
        if (m_undoCopyFoundStickFull) {
            throwUndoCopyFailed();
        }
        throw;
    }
    log().record("save: undo copy of " + std::to_string(m_undoCopyFiles)
                 + " file(s) taken while the changes were applied to local copies");
    noteChangeTimeNotEdit(secondsSince(joinStarted));
}

void SaveContext::joinUndoCopyQuietly() noexcept
{
    try {
        if (m_undoCopy.valid()) {
            collectUndoCopy();
        }
    } catch (...) {
        // Kept in m_undoCopyFailed for the next join to throw.
    }
}

void SaveContext::discardBackupsTakenThisSave()
{
    joinUndoCopyQuietly();
    if (m_recordByLabel.empty()) {
        return;
    }
    // Never throws out of here: this runs after a save has already failed
    // and been put back, so the caller is in the middle of reporting that
    // failure. Anything escaping would take the progress bar and the
    // summary with it.
    try {
        // No lock is taken here, for the reason spelled out in
        // releaseAutomaticBackupsIfTight(): the save already holds the
        // stick's write lock and flock() does not nest, so asking for it
        // again threw StickBusyError on every single save. Round 4's
        // leftover record was not a missing call -- this function ran,
        // failed on its own lock, and said so only in the stick log.
        int removed = 0;
        std::vector<std::string> stayed;
        // The note first stops naming them, then they go: a pull in between
        // leaves records nobody needs, never a note naming one that is gone
        // (whose undo would then refuse). Those that stay are said below.
        const std::map<std::string, std::string> toRemove = std::exchange(m_recordByLabel, {});
        m_backedUp.clear();
        m_backups.clear();
        noteSaveInProgress();
        for (const auto &[label, id] : toRemove) {
            // remove() ANSWERS, it does not throw: FilesystemBackupStore
            // works in error_code overloads throughout. Counting calls
            // rather than removals is how a leftover survives under a log
            // line saying it was removed, which is the shape of the very
            // bug this function exists to fix.
            if (archiveStore().remove(id)) {
                ++removed;
            } else {
                stayed.push_back(id);
            }
        }
        if (hasStick() && removed > 0) {
            log().record("save: everything went back as it was before the save, so " + std::to_string(removed)
                         + " backup record(s) this save had taken were removed");
        }
        if (hasStick() && !stayed.empty()) {
            std::string list;
            for (const std::string &id : stayed) {
                list += (list.empty() ? "" : ", ") + id;
            }
            log().record("save: " + std::to_string(stayed.size())
                         + " backup record(s) this save had taken could NOT be removed and are still on the stick: "
                         + list);
        }
    } catch (const std::exception &e) {
        m_recordByLabel.clear();
        m_backedUp.clear();
        m_backups.clear();
        if (hasStick()) {
            log().record(std::string("save: the backup records this save took could not be cleared up: ") + e.what());
        }
    }
}

void SaveContext::syncBackupLine()
{
    if (!m_backupLineSynced) {
        log().sync();
        m_backupLineSynced = true;
    }
}

bool SaveContext::backupOnce(const std::string &file, const std::string &label)
{
    // Every file a save backs up is one Carry On compares (#232).
    if (!file.empty()) {
        trackForCarryOn(file);
    }
    // See backupAllNow()'s own comment: keyed by normalizedPathKey(), not
    // the raw string, so a file already backed up under one spelling of
    // its path is recognised under another.
    if (file.empty() || m_backedUp.contains(application::normalizedPathKey(file))) {
        // A file backed up once for the whole save is still written again
        // by every later change, and each of those needs its own copy to
        // roll back to.
        protectForThisChange(file);
        return false;
    }
    // In the undo copy running alongside: that copy is the one for the
    // whole save, registered at the join, before the stick is written.
    // Who asks may go on reading the file, but not write it: what writes a
    // catalog of the stick joins the copy first (FormatWriteSession, the
    // OneLibrary writer, landHeldWrites(), runFinishHooks()). A file
    // written straight onto the stick does not pass through any of those,
    // so its writer must join first itself, as backupOnceRemovable() does.
    if (m_undoCopyPending.contains(application::normalizedPathKey(file))) {
        if (m_undoCopyAwaited.insert(application::normalizedPathKey(file)).second) {
            log().record(label + ": " + pathToUtf8(pathFromUtf8(file).filename())
                         + " has no undo copy of its own yet: it is in the one being taken, which is complete "
                           "before the file is written");
        }
        protectForThisChange(file);
        return false;
    }
    joinUndoCopy();
    // A SQLite database in WAL mode keeps committed pages in its -wal
    // until a checkpoint; a backup of the main file alone would restore
    // an older state than the one on the stick. Back the sidecar up
    // first, under the same label, so the record holds the whole set.
    for (const std::string &sidecar : walSidecarsOf(file)) {
        backupOnce(sidecar, label);
    }
    lookAtLateBackup(file);
    noteBeforeCopying(file);
    auto existing = m_recordByLabel.find(label);
    application::BackupRecord record;
    // One deflated archive per save rather than a directory of loose
    // copies. A save that removes a cue from 200 tracks used to make 200
    // durable whole-file writes here -- about 118 ms each on Linux -- and
    // leave 71.5 MB on a stick permanently; the same files are 45.5 MB in
    // an archive. The central directory is rewritten and made durable
    // after every file, so the record stays complete and readable at
    // every point a crash could happen, exactly as the loose layout was.
    // See docs/write-path-performance.md, rounds 9-16.
    const auto started = std::chrono::steady_clock::now();
    if (existing == m_recordByLabel.end()) {
        record = archiveStore().backup({file}, label);
        noteRecordFiles({file});
        noteChangeTimeNotEdit(secondsSince(started));
        m_recordByLabel[label] = record.id;
        m_backups.push_back({pathToQString(pathFromUtf8(record.path).parent_path()),
                             QString::fromStdString(record.id), QString::fromStdString(stickRoot()), QString::fromStdString(record.identity)});
        noteBeforeWriting();
    } else {
        if (m_noteMissing) {
            noteBeforeWriting();
        }
        record = archiveStore().addToArchive(existing->second, {file});
        noteRecordFiles({file});
        noteChangeTimeNotEdit(secondsSince(started));
    }
    log().record(label + ": backed up " + pathToUtf8(pathFromUtf8(file).filename()) + " -> " + record.path);
    const auto syncStarted = std::chrono::steady_clock::now();
    syncBackupLine();
    noteChangeTimeNotEdit(secondsSince(syncStarted));
    m_backedUp[application::normalizedPathKey(file)] = record.id;
    // Last, as it also checks that the file is still the one backed up.
    protectForThisChange(file);
    return true;
}

bool SaveContext::backupOnceRemovable(const std::string &file, const std::string &label)
{
    // Every file a save backs up is one Carry On compares (#232).
    if (!file.empty()) {
        trackForCarryOn(file);
    }
    if (file.empty() || m_backedUp.contains(application::normalizedPathKey(file))) {
        protectForThisChange(file);
        return false;
    }
    if (m_undoCopyPending.contains(application::normalizedPathKey(file))) {
        // In the undo copy being taken, but unlike a catalog this file is
        // written straight onto the stick right after (the Engine folder
        // marks), not through a writer that joins first. So join here: a
        // copy still running would otherwise find the file already
        // written, and either refuse to note it absent or keep the new
        // bytes as the old ones (#436). A copy that failed throws from the
        // join, before the caller writes anything.
        joinUndoCopy();
        if (m_backedUp.contains(application::normalizedPathKey(file))) {
            protectForThisChange(file);
            return false;
        }
        // Not in the copy after all: the ordinary way below.
    }
    std::error_code ec;
    // Absent only when the filesystem says so; a stat that failed is not
    // "absent" and the file goes the ordinary way.
    if (!infrastructure::existsAsWindowsSaysIt(infrastructure::longPathSafe(pathFromUtf8(file)), ec) && !ec) {
        joinUndoCopy();
        noteBeforeCopying(file);
        auto existing = m_recordByLabel.find(label);
        std::string id;
        if (existing == m_recordByLabel.end()) {
            // A record with no copies in it, as a label with only absent
            // files gets: the note is what its restore acts on.
            const application::BackupRecord record = archiveStore().backup({}, label);
            id = record.id;
            m_recordByLabel[label] = id;
            m_backups.push_back({pathToQString(pathFromUtf8(record.path).parent_path()),
                                 QString::fromStdString(record.id), QString::fromStdString(stickRoot()), QString::fromStdString(record.identity)});
            noteBeforeWriting();
        } else {
            if (m_noteMissing) {
                noteBeforeWriting();
            }
            id = existing->second;
        }
        archiveStore().recordAbsent(id, {file});
        noteRecordFiles({file});
        log().record(label + ": " + pathToUtf8(pathFromUtf8(file).filename())
                     + " is not there yet; undoing this save removes it");
        m_backedUp[application::normalizedPathKey(file)] = id;
        protectForThisChange(file);
        return true;
    }
    return backupOnce(file, label);
}

void SaveContext::noteMoved(const std::string &from, const std::string &to, const std::string &label,
                            const std::vector<application::LibraryNamingPlace> &namedBefore)
{
    joinUndoCopy();
    {
        // What this save wrote at the old name goes along to the new one.
        const std::lock_guard<std::mutex> guard(m_writtenLock);
        m_cutOffWrites.moves.emplace_back(from, to);
        const std::string fromKey = application::normalizedPathKey(from);
        const std::string toKey = application::normalizedPathKey(to);
        if (const auto it = m_cutOffWrites.wholes.find(fromKey); it != m_cutOffWrites.wholes.end()) {
            const std::vector<std::string> wholes = it->second;
            auto &into = m_cutOffWrites.wholes[toKey];
            into.insert(into.end(), wholes.begin(), wholes.end());
        }
        if (const auto it = m_cutOffWrites.landed.find(fromKey); it != m_cutOffWrites.landed.end()) {
            const std::vector<infrastructure::UndoFingerprint> landed = it->second;
            auto &into = m_cutOffWrites.landed[toKey];
            into.insert(into.end(), landed.begin(), landed.end());
        }
    }
    forgetWrittenFile(from);
    forgetWrittenFile(to);
    std::error_code sizeEc;
    const std::uintmax_t size = fs::file_size(pathFromUtf8(from), sizeEc);
    if (sizeEc) {
        throw std::runtime_error("could not read the size of " + from + ": " + sizeEc.message());
    }
    auto existing = m_recordByLabel.find(label);
    std::string id;
    if (existing == m_recordByLabel.end()) {
        // A record with no copies in it, as a label with only absent files
        // gets: the note is what its restore acts on.
        const application::BackupRecord record = archiveStore().backup({}, label);
        id = record.id;
        m_recordByLabel[label] = id;
        m_backups.push_back({pathToQString(pathFromUtf8(record.path).parent_path()),
                             QString::fromStdString(id), QString::fromStdString(stickRoot()), QString::fromStdString(record.identity)});
        noteBeforeWriting();
    } else {
        if (m_noteMissing) {
            noteBeforeWriting();
        }
        id = existing->second;
    }
    archiveStore().recordMoved(id, from, to, size, namedBefore);
    noteRecordFiles({from, to});
    if (m_inChange) {
        m_movesThisChange.push_back(moveOf(from, to, size));
    }
    m_movesThisSave.push_back(moveOf(from, to, size));
    log().record(label + ": moving " + from + " to " + to + "; undoing this save moves it back");
}

std::string SaveContext::setAside(const std::string &file, const std::string &label)
{
    // Every file a save backs up is one Carry On compares (#232).
    if (!file.empty()) {
        trackForCarryOn(file);
    }
    const fs::path from = infrastructure::longPathSafe(pathFromUtf8(file));
    const std::string key = application::normalizedPathKey(file);
    if (m_protected.contains(key) || m_saveProtected.contains(key)) {
        throw std::runtime_error(file + " was written in this save and cannot be read any more, so the stick may be "
                                        "failing. Back up the stick before you save to it again");
    }
    std::string aside;
    std::error_code ec;
    for (int i = 1;; ++i) {
        aside = file + ".unreadable" + (i > 1 ? "-" + std::to_string(i) : std::string());
        const fs::file_type type = fs::symlink_status(infrastructure::longPathSafe(pathFromUtf8(aside)), ec).type();
        if (type == fs::file_type::not_found) {
            break;
        }
        if (type == fs::file_type::none || i == 100) {
            throw std::runtime_error("could not find a free name to set " + file + " aside under"
                                     + (i == 100 ? std::string(". Back up the stick, then delete the files beside it that "
                                                               "end in .unreadable and a number")
                                                 : ": " + ec.message() + ". Check that the stick is still plugged in, then "
                                                                         "save again"));
        }
    }
    noteMoved(file, aside, label);
    m_movesThisSave.back().setAside = true;
    if (m_inChange) {
        m_movesThisChange.back().setAside = true;
    }
    ec.clear();
    if (!infrastructure::retryWhileOpen(file, [&] {
            infrastructure::renameEntry(pathFromUtf8(file), pathFromUtf8(aside), ec);
            return !ec;
        })) {
        throw std::runtime_error("could not set " + file + " aside" + infrastructure::lastReplaceNote() + ": "
                                 + ec.message() + ". Back up the stick, then check it in Library Health");
    }
    // Best effort: a rename that does not last leaves the old file where it
    // was, which Undo takes as never moved.
    (void)infrastructure::fsyncDirectoryContaining(file);
    // Now nothing has its name: what comes there is removed again, by Undo
    // as by a rollback.
    const std::string id = m_recordByLabel.at(label);
    archiveStore().recordAbsent(id, {file});
    noteRecordFiles({file});
    m_backedUp[key] = id;
    protectForThisChange(file);
    return aside;
}

void SaveContext::noteMovedForRollback(const std::string &from, const std::string &to, std::uintmax_t sizeBytes)
{
    {
        const std::lock_guard<std::mutex> guard(m_writtenLock);
        m_cutOffWrites.moves.emplace_back(from, to);
    }
    if (m_inChange) {
        m_movesThisChange.push_back(moveOf(from, to, sizeBytes));
    }
    m_movesThisSave.push_back(moveOf(from, to, sizeBytes));
}

SaveContext::Move SaveContext::moveOf(const std::string &from, const std::string &to, std::uintmax_t sizeBytes) const
{
    const std::string fromKey = application::normalizedPathKey(from);
    const std::string toKey = application::normalizedPathKey(to);
    Move move{from, to, sizeBytes};
    move.afterChangeCheckpoint = m_protected.contains(fromKey) || m_protected.contains(toKey);
    move.afterSaveCheckpoint = m_saveProtected.contains(fromKey) || m_saveProtected.contains(toKey);
    return move;
}

std::optional<QString> SaveContext::putBackWithMoves(const std::vector<Checkpoint> &checkpoints, std::vector<Move> &moves,
                                                     bool Move::*afterCheckpoint, std::set<std::string> &notPutBack,
                                                     int &putBackCount)
{
    std::vector<Move> first;
    std::vector<Move> last;
    for (const Move &move : moves) {
        (move.*afterCheckpoint ? first : last).push_back(move);
    }
    std::optional<QString> firstError = putBackMoves(first, putBackCount);
    std::set<std::string> leave;
    for (const Move &move : first) {
        leave.insert(application::normalizedPathKey(move.from));
        leave.insert(application::normalizedPathKey(move.to));
    }
    std::vector<Checkpoint> toPutBack;
    for (const Checkpoint &checkpoint : checkpoints) {
        const std::string key = application::normalizedPathKey(checkpoint.original);
        if (leave.contains(key)) {
            notPutBack.insert(key);
        } else {
            toPutBack.push_back(checkpoint);
        }
    }
    const std::optional<QString> putBackError = putBack(toPutBack, notPutBack, putBackCount);
    // After the catalogs, so that nothing names a file mid-move.
    const std::optional<QString> moveError = putBackMoves(last, putBackCount);
    moves = std::move(first);
    moves.insert(moves.end(), last.begin(), last.end());
    return firstError ? firstError : putBackError ? putBackError : moveError;
}

std::optional<QString> SaveContext::putBackMoves(std::vector<Move> &moves, int &putBack)
{
    const infrastructure::PuttingBack now;
    std::optional<QString> firstError;
    std::vector<Move> left;
    std::vector<std::string> renamed;
    for (auto it = moves.rbegin(); it != moves.rend(); ++it) {
        const bool mayMove = settled();
        const fs::path from = pathFromUtf8(it->from);
        const fs::path to = pathFromUtf8(it->to);
        std::error_code fromEc;
        std::error_code toEc;
        const bool atFrom = infrastructure::existsAsWindowsSaysIt(from, fromEc);
        const bool atTo = infrastructure::existsAsWindowsSaysIt(to, toEc);
        QString error;
        if (!mayMove) {
            error = QStringLiteral("could not move %1 back: the stick is not there").arg(pathToQString(to));
        } else if (fromEc || toEc) {
            error = QStringLiteral("could not tell whether %1 is there (%2). It was not moved back; check that Seabass "
                                   "may read that folder on the stick, then undo again")
                        .arg(pathToQString(fromEc ? from : to), QString::fromStdString((fromEc ? fromEc : toEc).message()));
        } else if (atFrom && !atTo) {
            continue;  // never moved
        } else if (!atFrom && !atTo && settled() && !infrastructure::existsAsWindowsSaysIt(from, fromEc)
                   && !infrastructure::existsAsWindowsSaysIt(to, toEc) && !fromEc
                   && !toEc) {
            // In neither place, with the stick there: somebody removed it,
            // and no Undo could move it either.
            if (hasStick()) {
                log().record("save: nothing to move back to " + it->from + ": it is gone, and so is " + it->to);
            }
            continue;
        } else if (atFrom == atTo) {
            error = atFrom ? QStringLiteral("%1 and %2 are both there").arg(pathToQString(from), pathToQString(to))
                           : QStringLiteral("%1 is gone").arg(pathToQString(to));
        } else if (std::error_code sizeEc; fs::file_size(to, sizeEc) != it->sizeBytes || sizeEc) {
            // Not the file this save moved there: something else put
            // another one in its place since, and moving that away is not
            // putting the stick back.
            error = sizeEc ? QStringLiteral("could not read the size of %1").arg(pathToQString(to))
                           : QStringLiteral("%1 is no longer the file this save moved there (%2 bytes, it moved %3), "
                                            "so it is left where it is")
                                 .arg(pathToQString(to))
                                 .arg(static_cast<qulonglong>(fs::file_size(to, sizeEc)))
                                 .arg(static_cast<qulonglong>(it->sizeBytes));
        } else {
            std::error_code moveEc;
            if (!infrastructure::retryWhileOpen(it->to, [&] {
                    infrastructure::renameEntry(to, from, moveEc);
                    forgetWrittenFile(it->from);
                    forgetWrittenFile(it->to);
                    return !moveEc;
                })) {
                error = QStringLiteral("could not move %1 back to %2%3: %4")
                            .arg(pathToQString(to), pathToQString(from),
                                 QString::fromStdString(infrastructure::lastReplaceNote()),
                                 stickWent() ? QStringLiteral("the stick was taken out")
                                             : QString::fromStdString(moveEc.message()));
            } else {
                ++putBack;
                renamed.insert(renamed.end(), {it->from, it->to});
                continue;
            }
        }
        left.insert(left.begin(), *it);
        if (!firstError) {
            firstError = error;
        }
    }
    infrastructure::fsyncDirectoriesContaining(renamed);
    moves = std::move(left);
    return firstError;
}

std::string SaveContext::backupIdOf(const std::string &file) const
{
    auto it = m_backedUp.find(application::normalizedPathKey(file));
    return it == m_backedUp.end() ? std::string() : it->second;
}

namespace
{

bool sameBytes(const std::string &a, const std::string &b)
{
    std::error_code ec;
    if (fs::file_size(pathFromUtf8(a), ec) != fs::file_size(pathFromUtf8(b), ec) || ec) {
        return false;
    }
    if (infrastructure::unreadableForTesting(b)) {
        return false;
    }
    std::ifstream left(pathFromUtf8(a), std::ios::binary);
    std::ifstream right(pathFromUtf8(b), std::ios::binary);
    // "I could not read them" is not "they are the same". Neither
    // stream was checked, so if either would not open -- a sharing
    // violation on Windows, a path this filesystem will not resolve --
    // the loop never ran and this answered true. Its one caller is
    // rollBackChange(), which then skips the file: nothing put back,
    // nothing in notPutBack, nothing in firstError, and the log records
    // the rollback as complete.
    if (!left.is_open() || !right.is_open()) {
        return false;
    }
    std::array<char, 65536> l{};
    std::array<char, 65536> r{};
    while (left && right) {
        left.read(l.data(), l.size());
        right.read(r.data(), r.size());
        if (left.gcount() != right.gcount() || !std::equal(l.begin(), l.begin() + left.gcount(), r.begin())) {
            return false;
        }
    }
    // And a read that stopped partway is not a match either. `while
    // (left && right)` leaves on badbit as readily as on eofbit, so a
    // stick that refused halfway through the comparison used to fall
    // out of the loop and return true. Both streams have to have
    // reached the end for "identical" to mean anything -- the same
    // lesson as hashFile() and copyFileDurablyAtomic(), which is now
    // three places in this codebase where a truncated read passed for a
    // complete one.
    return left.eof() && right.eof() && !left.bad() && !right.bad();
}

}  // namespace

void SaveContext::beginChange(const std::vector<BackupTarget> &declared)
{
    m_inChange = true;
    m_engineEditStart.reset();
    m_changeEngineSeconds = 0.0;
    m_changeEngineEdits = 0;
    m_changeNotEditSeconds = 0.0;
    m_engineEditNotEditBefore = 0.0;
    m_changeOneLibraryDirect = false;
    m_changeWorkOfMany = false;
    m_changeWaitsBefore = infrastructure::openFileWaits();
    noteOnlyWhereFree(declared);
    std::vector<std::string> files;
    for (const BackupTarget &target : declared) {
        noteEngineDbWrite(target.file);
        files.push_back(target.file);
    }
    protectFiles(files);
}

void SaveContext::noteEngineDbWrite(const std::string &file)
{
    if (infrastructure::isEngineDbPath(file) && !isScratchCopy(file)) {
        m_engineDbNotes.paths.insert(file);
    }
}

void SaveContext::protectForThisChange(const std::string &file)
{
    noteEngineDbWrite(file);
    if (m_inChange) {
        protectFiles({file});
    }
}

std::vector<std::string> SaveContext::protectForUndo(const std::string &file)
{
    std::vector<std::string> damaged;
    noteEngineDbWrite(file);
    if (m_inChange) {
        protectFiles({file}, &damaged);
    }
    return damaged;
}

SaveContext::Copies SaveContext::copiesSoFar() const
{
    return {m_checkpoints.size(), m_saveCheckpoints.size()};
}

void SaveContext::forgetCopiesSince(const Copies &before)
{
    for (; m_checkpoints.size() > before.ofChange; m_checkpoints.pop_back()) {
        m_protected.erase(application::normalizedPathKey(m_checkpoints.back().original));
    }
    for (; m_saveCheckpoints.size() > before.ofSave; m_saveCheckpoints.pop_back()) {
        m_saveProtected.erase(application::normalizedPathKey(m_saveCheckpoints.back().original));
    }
}

void SaveContext::noteBeforeCopying(const std::string &file)
{
    const std::string key = application::normalizedPathKey(file);
    // One this change may have written already is not compared.
    if (!m_protected.contains(key) && !m_copied.contains(key)) {
        // Nobody else writes a scratch copy: its content is not read for this.
        infrastructure::ContentStamp before;
        if (isScratchCopy(file)) {
            before.stamp = infrastructure::StickDatabaseStamp::fileStamp(pathFromUtf8(file), 100);
        } else {
            before = infrastructure::ContentStamp::of(pathFromUtf8(file));
        }
        m_copied.emplace(key, Copied{file, std::move(before), {}});
    }
}

void SaveContext::noteSizeAndTimeBeforeCopying(const std::string &file)
{
    const std::string key = application::normalizedPathKey(file);
    if (!m_protected.contains(key) && !m_copied.contains(key)) {
        infrastructure::ContentStamp before;
        before.stamp = infrastructure::StickDatabaseStamp::fileStamp(pathFromUtf8(file), 0);
        if (before.stamp.present
            && (infrastructure::timeMayHideAWrite(before.stamp.modified)
                || fs::file_time_type::clock::now() - before.stamp.modified < std::chrono::seconds(2))) {
            // Written just now: a rewrite could keep this time, as FAT's go
            // in steps of two seconds. Its head is read now as well, and all
            // of it where the time says that it may; there are few such files.
            before = infrastructure::ContentStamp::of(pathFromUtf8(file));
        } else {
            // Not read: the size and the time decide, until the head is
            // read just before the copy (noteHeadBeforeCopying()).
            before.stamp.headRead = false;
        }
        m_copied.emplace(key, Copied{file, std::move(before), {}});
    }
}

void SaveContext::noteHeadBeforeCopying(const std::string &file)
{
    const auto noted = m_copied.find(application::normalizedPathKey(file));
    if (noted == m_copied.end()) {
        noteBeforeCopying(file);
        return;
    }
    if (noted->second.before.stamp.headRead) {
        return;
    }
    infrastructure::StickDatabaseStamp::File now = infrastructure::StickDatabaseStamp::fileStamp(pathFromUtf8(file), 100);
    // Only where nothing moved since the first note: a file another program
    // changed in between keeps the note that tells it.
    if (now.sameAsFarAsRead(noted->second.before.stamp)) {
        noted->second.before.stamp = std::move(now);
    }
}

void SaveContext::stopIfCopiedFilesChanged()
{
    if (m_waitsSeen == infrastructure::openFileWaits()) {
        return;
    }
    for (auto &[key, copied] : m_copied) {
        const fs::path path = pathFromUtf8(copied.path);
        const auto now = infrastructure::StickDatabaseStamp::fileStamp(path, 100);
        const auto since = sinceNoted(copied.path, copied.before, now);
        if (since == infrastructure::ContentStamp::Since::CannotTell && !copied.before.mayBeWritten()) {
            throw std::runtime_error(pathToUtf8(path.filename()) + " could not be looked at");
        }
        if (since != infrastructure::ContentStamp::Since::Same && since != infrastructure::ContentStamp::Since::Held) {
            throw std::runtime_error(pathToUtf8(path.filename())
                                     + " was changed by another program while Seabass waited for an open file. Open "
                                       "the stick again to see what is on it now.");
        }
    }
    m_waitsSeen = infrastructure::openFileWaits();
}

void SaveContext::protectFiles(const std::vector<std::string> &files, std::vector<std::string> *damaged)
{
    stopIfAFlushWasLost();  // what these may name, and their backup
    const Copies before = copiesSoFar();
    try {
        for (const std::string &file : files) {
            if (!file.empty()) {
                protectFile(file, damaged);
            }
        }
        stopIfCopiedFilesChanged();
    } catch (...) {
        // Nothing has been written to these since they were copied.
        forgetCopiesSince(before);
        throw;
    }
    // The save may write these from here on.
    for (std::size_t i = before.ofChange; i < m_checkpoints.size(); ++i) {
        m_copied.erase(application::normalizedPathKey(m_checkpoints[i].original));
    }
}

void SaveContext::protectFile(const std::string &file, std::vector<std::string> *damaged)
{
    // Before anything of this save copies or writes it, by the name the
    // records give it (not a scratch copy's), with its sidecars.
    if (!m_checkBeforeWriting.empty()) {
        std::vector<std::string> names{file};
        if (pathFromUtf8(file).extension() == ".db") {
            names.push_back(file + "-wal");
            names.push_back(file + "-journal");
        }
        for (const std::string &name : names) {
            const auto it = m_checkBeforeWriting.find(application::normalizedPathKey(name));
            if (it == m_checkBeforeWriting.end()) {
                continue;
            }
            // A change marks it changed for good; a file that cannot be
            // read just now, or one nothing vouches for, stays unknown for
            // good: no fingerprint taken after this write vouches for it.
            const auto verdict = infrastructure::compareUndoFingerprintWithFile(it->second, pathFromUtf8(name));
            if (verdict == infrastructure::UndoFingerprintVerdict::CannotTell
                || verdict == infrastructure::UndoFingerprintVerdict::Unreadable) {
                m_unknownBeforeWriting.insert(it->first);
            } else if (verdict == infrastructure::UndoFingerprintVerdict::Changed) {
                m_changedBeforeWriting.insert(it->first);
                if (hasStick()) {
                    log().record("save: " + name + " changed since the save Carry On finishes; Undo Last Save will "
                                 "not put anything back over it");
                }
            }
            m_checkBeforeWriting.erase(it);
        }
    }
    trackForCarryOn(file);
    const std::string target = writeTargetFor(file);
    // A SQLite database is its sidecars too. Absent ones are recorded as
    // absent, so one the change created is removed again.
    std::vector<std::string> members{target};
    if (pathFromUtf8(target).extension() == ".db") {
        members.push_back(target + "-wal");
        members.push_back(target + "-journal");
    }
    for (const std::string &member : members) {
        const std::string key = application::normalizedPathKey(member);
        if (m_protected.contains(key)) {
            continue;
        }
        noteBeforeCopying(member);
        // The first time this save protects a file, the copy is the file
        // as it was before the save, and the save keeps it (rollBackSave()).
        // Not for a scratch copy: it is not on the stick, and a failed save
        // throws it away rather than putting anything back into it.
        const bool firstInSave = !isScratchCopy(member) && !m_saveProtected.contains(key);
        Checkpoint checkpoint{member, {}, firstInSave};
        // Prefixed, since Windows calls a file past MAX_PATH not there: with
        // no copy it would count as one the change made, and the rollback,
        // which does find it, would remove it.
        const fs::path memberPath = infrastructure::longPathSafe(pathFromUtf8(member));
        std::error_code ec;
        const bool isFile = fs::is_regular_file(memberPath, ec);
        if (isFile) {
            std::error_code timeEc;
            const fs::file_time_type before = fs::last_write_time(memberPath, timeEc);
            if (!timeEc) {
                checkpoint.before = before;
            }
            if (infrastructure::isLibraryFile(member)) {
                auto is = infrastructure::StickDatabaseStamp::fileStamp(pathFromUtf8(member), 100);
                if (is.looked && is.present) {
                    checkpoint.timeTold = !infrastructure::timeMayHideAWrite(is.modified);
                    checkpoint.asCopied = std::move(is);
                }
            }
        }
        if (!isFile) {
            // No copy is recorded as "was not there", and a rollback removes
            // what has none. So "not a file" has to really be "nothing
            // there": a folder at the path (or a link to nowhere, or
            // anything else) is not this save's to copy back or to remove,
            // and neither is a path the filesystem would not answer for.
            // The change is refused before it writes (#141).
            std::error_code lec;
            const fs::file_type type = fs::symlink_status(memberPath, lec).type();
            if (type == fs::file_type::none || type == fs::file_type::unknown) {
                throw std::runtime_error("could not tell what is at " + member + " before writing it: "
                                         + (lec ? lec.message() : std::string("unknown file type")));
            }
            if (type != fs::file_type::not_found) {
                throw std::runtime_error(
                    member + (type == fs::file_type::directory ? " is a folder" : " is not a regular file")
                    + " where a file is to be written; nothing was written");
            }
        }
        if (isFile) {
            std::optional<infrastructure::ScratchDirGuard> &dir = firstInSave ? m_saveCheckpointDir : m_checkpointDir;
            if (!dir) {
                dir.emplace(infrastructure::makeOwnFolder(
                    checkpointFolder(), firstInSave ? SaveCheckpointPrefix : ChangeCheckpointPrefix));
            }
            // Refused up front with the numbers, rather than as a bare "no
            // space left" halfway through a copy. Either way the change
            // fails before it has written anything.
            const std::uintmax_t size = fs::file_size(memberPath);
            std::error_code spaceEc;
            const auto available = infrastructure::backup::availableBytes(dir->path, spaceEc);
            if (!available) {
                throw std::runtime_error("could not measure the free space in "
                                         + pathToUtf8(dir->path.parent_path()) + " to protect "
                                         + pathToUtf8(memberPath.filename()) + " before writing it: "
                                         + spaceEc.message());
            }
            if (*available < size) {
                throw std::runtime_error("Not saved: the computer's disk (" + pathToUtf8(dir->path.parent_path())
                                         + ") needs " + std::to_string((size + 1024 * 1024 - 1) / (1024 * 1024))
                                         + " MB free for the safety copy of " + pathToUtf8(memberPath.filename())
                                         + " before it is changed and has " + std::to_string(*available / (1024 * 1024))
                                         + " MB. Free some space on it, then save again.");
            }
            // A counter, not m_checkpoints.size(): see the member's own
            // comment. The vector shrinks under redirectWrites() and the
            // names must not be reissued when it does.
            const fs::path copy = dir->path / std::to_string(m_nextCheckpointName++);
            checkpoint.copy = pathToUtf8(copy);
            // A file another program has open with no sharing cannot be
            // read either: waited for like the databases, so that the save
            // names it and carries on by itself when it is let go (#271).
            std::error_code copyEc;
            // What the undo copy alongside found, if it holds this file too.
            const auto began = std::find_if(m_undoCopyBefore.begin(), m_undoCopyBefore.end(), [&](const Copied &file) {
                return firstInSave && m_undoCopyPending.contains(key)
                       && application::normalizedPathKey(file.path) == key;
            });
            const auto asItBegan = [&] {
                return began != m_undoCopyBefore.end()
                       && infrastructure::StickDatabaseStamp::fileStamp(memberPath, 100) == began->before.stamp;
            };
            const bool asItBeganBefore = asItBegan();
            const bool copied = infrastructure::readWhileOpen(member, [&] {
                copyEc.clear();
                fs::copy_file(memberPath, copy, fs::copy_options::overwrite_existing, copyEc);
                if (const auto &hook = infrastructure::readStopsAtForTesting(); !copyEc && hook && hook(member)) {
                    copyEc = std::make_error_code(std::errc::io_error);
                }
                return !copyEc;
            });
            if (!copied) {
                const std::string note = infrastructure::lastReplaceNote();
                const std::string damage = damaged ? infrastructure::damageReading(member) : std::string();
                if (damage.empty() || !settled()) {
                    throw std::runtime_error("could not copy " + member + " aside before writing it" + (copyEc ? ": " + copyEc.message() : std::string())
                                             + note);
                }
                std::error_code removeEc;
                fs::remove(copy, removeEc); // what came of it
                checkpoint.copy.clear();
                checkpoint.damaged = true;
                damaged->push_back(member);
                if (hasStick()) {
                    log().record("save: " + member + " is damaged and could not be copied aside (" + damage + ")");
                }
            }
            checkpoint.asUndoCopyBegan = copied && asItBeganBefore && asItBegan();
        }
        if (firstInSave) {
            // Only once the copy exists: a copy that threw above leaves the
            // file unprotected for the save too, and the change fails before
            // it writes anything.
            m_saveProtected.insert(key);
            m_saveCheckpoints.push_back(checkpoint);
        }
        m_protected.insert(key);
        m_checkpoints.push_back(std::move(checkpoint));
    }
}

bool SaveContext::isScratchCopy(const std::string &file) const
{
    const std::string key = application::normalizedPathKey(file);
    for (const auto &[live, written] : m_redirects) {
        for (const char *suffix : {"", "-wal", "-journal"}) {
            if (application::normalizedPathKey(written + suffix) == key) {
                return true;
            }
        }
    }
    return false;
}

std::string SaveContext::writeTargetFor(const std::string &liveFile) const
{
    if (auto redirect = m_redirects.find(application::normalizedPathKey(liveFile)); redirect != m_redirects.end()) {
        return redirect->second;
    }
    return liveFile;
}

bool SaveContext::writesScratchCopyOf(const std::string &liveFile) const
{
    return m_redirects.count(application::normalizedPathKey(liveFile)) != 0;
}

void SaveContext::redirectWrites(const std::string &liveFile, const std::string &writtenFile)
{
    m_redirects[application::normalizedPathKey(liveFile)] = writtenFile;
    if (const auto source = m_scratchSources.find(application::normalizedPathKey(liveFile));
        source != m_scratchSources.end()) {
        ScratchSource &from = source->second;
        from.hash = infrastructure::stampWholeFile(pathFromUtf8(writtenFile), true).db.head;
        // Held when it was looked at, and copied once it was let go: what the
        // copy holds is what the file is compared with. Not beside a log,
        // which the copy may have taken in.
        if (from.db.wasHeld() && !from.before.wal.present && !from.hash.empty()) {
            from.db = infrastructure::ContentStamp::holding(from.db.stamp, from.hash);
        }
    }
    // The live file is not written again until the session commits, after
    // every change, so this change has no use for a copy of it -- a whole
    // database held in temp beside the scratch copy and that copy's own
    // checkpoint. Unless the copy is the save's: a commit that lands
    // before another one fails has replaced the live file, and that copy
    // is what rollBackSave() puts back. It stays in m_saveCheckpoints.
    std::vector<std::string> live{liveFile};
    if (pathFromUtf8(liveFile).extension() == ".db") {
        live.push_back(liveFile + "-wal");
        live.push_back(liveFile + "-journal");
    }
    for (const std::string &member : live) {
        const std::string key = application::normalizedPathKey(member);
        if (m_protected.erase(key) == 0) {
            continue;
        }
        std::erase_if(m_checkpoints, [&](const Checkpoint &checkpoint) {
            if (application::normalizedPathKey(checkpoint.original) != key) {
                return false;
            }
            std::error_code ec;
            if (!checkpoint.copy.empty() && !checkpoint.keptForSave) {
                fs::remove(pathFromUtf8(checkpoint.copy), ec);
            }
            return true;
        });
    }
}

void SaveContext::runThisChangeEnd(bool done)
{
    std::vector<std::function<void(bool)>> hooks;
    hooks.swap(m_thisChangeEndHooks);
    for (auto &hook : hooks) {
        hook(done);
    }
}

void SaveContext::endChange(bool done)
{
    runThisChangeEnd(done);
    for (auto &hook : m_changeEndHooks) {
        hook(true);
    }
    // What the change wrote, as it stands now.
    for (const std::string &key : m_carryOnUnstamped) {
        restampForCarryOn(key);
    }
    m_carryOnUnstamped.clear();
    m_checkpoints.clear();
    m_protected.clear();
    m_checkpointDir.reset();
    m_movesThisChange.clear();
    m_restored.clear();
    m_inChange = false;
}

namespace
{

// The database a sidecar belongs to; any other path as it is.
std::string databaseOf(const std::string &path)
{
    for (const std::string_view suffix : {"-wal", "-journal"}) {
        if (path.ends_with(suffix)) {
            return path.substr(0, path.size() - suffix.size());
        }
    }
    return path;
}

infrastructure::StickDatabaseStamp::File stampOf(const std::string &path, bool head)
{
    const auto stamp = infrastructure::StickDatabaseStamp::fileStamp(pathFromUtf8(path), head ? 100 : 0);
    // An empty log is none: a program that only reads may leave one. One that
    // could not be looked at is not empty.
    return stamp.looked && stamp.size == 0 && databaseOf(path) != path ? infrastructure::StickDatabaseStamp::File{} : stamp;
}

// Another program has it open and shares it with nobody. Not one that shares
// it, as SQLite does, Seabass's own connection included: that one may still
// need the log beside it.
bool heldWithNoSharing(const std::string &path, const infrastructure::StickDatabaseStamp::File &is)
{
    return is.looked && is.present && !is.headRead && infrastructure::fileIsHeldOpen(path);
}

bool hasLog(const std::string &database)
{
    return infrastructure::sidecarHasContent(pathFromUtf8(database + "-wal"))
           || infrastructure::sidecarHasContent(pathFromUtf8(database + "-journal"));
}

infrastructure::StickDatabaseStamp stampOfSet(const std::string &database)
{
    return {stampOf(database, true), stampOf(database + "-wal", true), stampOf(database + "-journal", true)};
}

}  // namespace

void SaveContext::beforeScratchCopy(const std::string &liveFile)
{
    using infrastructure::ContentStamp;
    const infrastructure::StickDatabaseStamp before = stampOfSet(liveFile);
    m_scratchSources[application::normalizedPathKey(liveFile)] = {
        before, {}, ContentStamp::of(pathFromUtf8(liveFile), before.db), ContentStamp::of(pathFromUtf8(liveFile + "-wal"), before.wal),
        ContentStamp::of(pathFromUtf8(liveFile + "-journal"), before.journal)};
}

infrastructure::MayReplace SaveContext::mayReplace(const std::string &path)
{
    using infrastructure::MayReplace;
    m_notLookedAt.clear();
    const std::string database = databaseOf(path);
    const auto source = m_scratchSources.find(application::normalizedPathKey(database));
    if (source == m_scratchSources.end()) {
        return MayReplace::Yes;
    }
    infrastructure::StickDatabaseStamp &before = source->second.before;
    auto now = stampOfSet(database);
    if (!now.sameAsFarAsRead(before)) {
        // A stick that went is nobody's change. Looked at again once it is
        // there: it may have come back after the first look.
        if (!settled()) {
            return MayReplace::NotNow;
        }
        now = stampOfSet(database);
    }
    // What cannot be looked at, now or when the copy was made, may have been
    // changed: nothing is put over it, and no program is blamed (#418).
    for (const auto &[file, was, suffix] : {std::tuple{&now.db, &before.db, ""}, std::tuple{&now.wal, &before.wal, "-wal"},
                                            std::tuple{&now.journal, &before.journal, "-journal"}}) {
        if (!file->looked || !was->looked) {
            m_notLookedAt = pathToUtf8(pathFromUtf8(database + suffix).filename());
            return MayReplace::CannotTell;
        }
    }
    bool logsSame = now.wal.sameAsFarAsRead(before.wal) && now.journal.sameAsFarAsRead(before.journal);
    // Held with no sharing, so what it holds cannot be told yet, and it
    // cannot be replaced yet either.
    if (logsSame && now.db.present && !now.db.headRead && infrastructure::fileIsHeldOpen(database)) {
        return MayReplace::NotNow;
    }
    bool same = now.sameAsFarAsRead(before);
    if (same) {
        using Since = infrastructure::ContentStamp::Since;
        Since since = Since::Same;
        for (const auto &[held, file, suffix] : {std::tuple{&source->second.db, &now.db, ""},
                                                 std::tuple{&source->second.wal, &now.wal, "-wal"},
                                                 std::tuple{&source->second.journal, &now.journal, "-journal"}}) {
            const fs::path path = pathFromUtf8(database + suffix);
            // What the scratch copy was made from is known, unless it took a
            // log in as well.
            since = held->contentSince(path, *file, [&](const std::string &whole) -> std::optional<bool> {
                if (*suffix != 0 || whole == source->second.hash) {
                    return *suffix != 0 ? std::nullopt : std::optional<bool>(true);
                }
                const std::optional<bool> known = knownContent(database)(whole);
                return known || before.wal.present ? known : std::optional<bool>(false);
            });
            if (held->mayBeWritten()) {
                since = Since::Changed;  // not what was copied
            }
            if (since == Since::CannotTell) {
                m_notLookedAt = pathToUtf8(path.filename());
            }
            if (since != Since::Same) {
                break;
            }
        }
        if (since == Since::Same) {
            return MayReplace::Yes;
        }
        if (since == Since::Held) {
            return MayReplace::NotNow;
        }
        if (since == Since::CannotTell) {
            return settled() ? MayReplace::CannotTell : MayReplace::NotNow;
        }
        // A program that let go since `now` moved the time only then (#577),
        // with or without a write: asked below by the content.
        now = stampOfSet(database);
        if (!now.db.looked || !now.wal.looked || !now.journal.looked) {
            return MayReplace::NotNow;  // the next try says which
        }
        logsSame = now.wal.sameAsFarAsRead(before.wal) && now.journal.sameAsFarAsRead(before.journal);
        same = now.sameAsFarAsRead(before);
    }
    // Another time on the same bytes is no change: FAT rounds it, and the
    // system may set it late.
    if (!same && logsSame && now.db.present) {
        const auto whole = infrastructure::stampWholeFile(pathFromUtf8(database), true).db;
        if (whole.headRead && !whole.head.empty() && whole.head == source->second.hash) {
            before.db = now.db;
            source->second.db = infrastructure::ContentStamp::holding(now.db, whole.head);
            return MayReplace::Yes;
        }
        if (!whole.headRead && infrastructure::fileIsHeldOpen(database)) {
            return MayReplace::NotNow;
        }
    }
    if (!settled()) {
        return MayReplace::NotNow;
    }
    m_changedByOthers.insert(application::normalizedPathKey(database));
    // Theirs, also when they write the database only later (#517).
    // A second guard: no wait looks at a set whose scratch copy waits.
    if (!now.wal.sameAsFarAsRead(before.wal)) {
        m_changedByOthers.insert(application::normalizedPathKey(database + "-wal"));
    }
    if (!now.journal.sameAsFarAsRead(before.journal)) {
        m_changedByOthers.insert(application::normalizedPathKey(database + "-journal"));
    }
    return MayReplace::Changed;
}

bool SaveContext::commitScratchCopy(const std::string &scratchFile, const std::string &liveFile)
{
    if (!infrastructure::copyFileDurablyAtomic(scratchFile, liveFile, infrastructure::WhenOpen::Wait,
                                               replaceGuard(liveFile))) {
        return false;
    }
    // Seabass's own from here on.
    m_scratchSources.erase(application::normalizedPathKey(liveFile));
    return true;
}

std::string SaveContext::notLookedAtNote() const
{
    return m_notLookedAt.empty() ? std::string() : " (" + m_notLookedAt + " could not be looked at)";
}

void SaveContext::noteWrittenBesideScratch(const std::string &liveFile)
{
    m_scratchSources.erase(application::normalizedPathKey(liveFile));
}

std::function<infrastructure::MayReplace()> SaveContext::replaceGuard(const std::string &path)
{
    if (!m_scratchSources.contains(application::normalizedPathKey(databaseOf(path)))) {
        return {};
    }
    return [this, path] { return mayReplace(path); };
}

void SaveContext::trackForCarryOn(const std::string &liveFile)
{
    if (isScratchCopy(liveFile)) {
        return;
    }
    std::vector<std::string> members{liveFile};
    if (pathFromUtf8(liveFile).extension() == ".db") {
        members.push_back(liveFile + "-wal");
        members.push_back(liveFile + "-journal");
    }
    for (const std::string &member : members) {
        const std::string key = application::normalizedPathKey(member);
        m_carryOnFiles.try_emplace(key, CarryOnFile{member, std::nullopt});
        m_carryOnUnstamped.insert(key);
    }
}

void SaveContext::restampForCarryOn(const std::string &key)
{
    const auto file = m_carryOnFiles.find(key);
    if (file == m_carryOnFiles.end()) {
        return;
    }
    // What cannot be seen now keeps what was seen before: a pulled stick
    // does not undo what was written while it was there.
    if (auto now = stampForCarryOn(file->second.path)) {
        file->second.stamp = std::move(now);
    }
}

std::optional<infrastructure::StickDatabaseStamp::File> SaveContext::stampForCarryOn(const std::string &path)
{
    const fs::path file = infrastructure::longPathSafe(pathFromUtf8(path));
    std::error_code ec;
    const fs::file_status status = fs::status(file, ec);
    if (status.type() == fs::file_type::not_found) {
        std::error_code folderEc;
        if (!fs::is_directory(file.parent_path(), folderEc)) {
            return std::nullopt;
        }
        return infrastructure::StickDatabaseStamp::File{};
    }
    if (ec || status.type() != fs::file_type::regular) {
        return std::nullopt;
    }
    auto stamp = stampOf(path, true);
    if (!stamp.looked || !stamp.headRead || (!stamp.present && databaseOf(path) == path)) {
        return std::nullopt;
    }
    return stamp;
}

CarryOnStamps SaveContext::carryOnStamps() const
{
    CarryOnStamps out;
    for (const auto &[key, file] : m_carryOnFiles) {
        // Seen now beats seen before; neither leaves it unknown.
        auto stamp = stampForCarryOn(file.path);
        if (!stamp && !m_carryOnUnstamped.contains(key)) {
            stamp = file.stamp;
        }
        // Another program's file is not what this save left there: unknown,
        // so that Carry On asks before it removes it (#583).
        if (stamp && holdsAnothersFile(file.path)) {
            stamp.reset();
        }
        if (stamp) {
            out.known.emplace_back(file.path, *stamp);
        } else {
            out.unknown.push_back(file.path);
        }
    }
    return out;
}

void SaveContext::noteOwnPutBack(const std::string &path, const std::string &from)
{
    // A removal; a copy put back was noted by its writer just now.
    if (from.empty()) {
        forgetWrittenFile(path);
    }
    if (!isScratchCopy(path)) {
        const std::string key = application::normalizedPathKey(path);
        restampForCarryOn(key);
        m_carryOnUnstamped.erase(key);
    }
    const std::string database = databaseOf(path);
    const auto source = m_scratchSources.find(application::normalizedPathKey(database));
    if (source == m_scratchSources.end()) {
        return;
    }
    infrastructure::StickDatabaseStamp &before = source->second.before;
    if (path == database) {
        before.db = stampOf(path, true);
        // Hashed from the local copy it now holds, not read again off the stick.
        source->second.hash =
            from.empty() ? std::string() : infrastructure::stampWholeFile(pathFromUtf8(from), true).db.head;
        source->second.db = infrastructure::ContentStamp::holding(before.db, source->second.hash);
    } else {
        const bool wal = path.ends_with("-wal");
        infrastructure::StickDatabaseStamp::File &log = wal ? before.wal : before.journal;
        log = stampOf(path, true);
        (wal ? source->second.wal : source->second.journal) = infrastructure::ContentStamp::of(pathFromUtf8(path), log);
    }
}

bool SaveContext::stickWentBeforeTheEnd()
{
    if (m_wentBeforeTheEnd || !hasStick()) {
        return m_wentBeforeTheEnd;
    }
    if (m_stickWasPulled && m_stickWasPulled()) {
        m_wentBeforeTheEnd = true;
    } else if (m_hadRoot) {
        // Not by the library folders: an undo of the save that made them
        // takes them away. A mount point can stay behind, empty.
        std::error_code ec;
        const fs::path root = pathFromUtf8(stickRoot());
        m_wentBeforeTheEnd = !fs::is_directory(root, ec) || (fs::is_empty(root, ec) && !ec);
    }
    return m_wentBeforeTheEnd;
}

bool SaveContext::stickIsThere() const
{
    const auto there = [](const QString &folder) {
        std::error_code ec;
        return !folder.isEmpty() && fs::exists(pathFromUtf8(folder.toStdString()), ec);
    };
    return !hasStick() || there(m_rekordboxPath) || there(m_enginePath);
}

void SaveContext::WaitWatch::stamp(bool analysisFiles)
{
    const std::size_t before = m_stamps.size();
    // The logs first: one written before the look at its database differs from
    // its stamp then, and is not taken for the older one (#517).
    // The databases with a log before them as well, without their content: one
    // written in between is not how it was, or a rollback would go over it
    // (#523).
    std::map<std::string, infrastructure::StickDatabaseStamp::File> earlier;
    std::vector<const Checkpoint *> checkpoints;
    for (const bool logs : {true, false}) {
        for (const Checkpoint &checkpoint : m_ctx.m_saveCheckpoints) {
            if ((databaseOf(checkpoint.original) != checkpoint.original) == logs) {
                checkpoints.push_back(&checkpoint);
                if (logs && !analysisFiles && !earlier.contains(databaseOf(checkpoint.original))) {
                    earlier.emplace(databaseOf(checkpoint.original), stampOf(databaseOf(checkpoint.original), true));
                }
            }
        }
    }
    for (const Checkpoint *checkpoint : checkpoints) {
        const std::string &path = checkpoint->original;
        // A database whose scratch copy is made and waits to be committed is
        // mayReplace()'s to judge: it knows a time that moved on the same
        // bytes is no change. While the copy is still being waited for
        // (m.db held, stamped before the first try) nothing else looks.
        const std::string key = application::normalizedPathKey(databaseOf(path));
        if (m_ctx.m_scratchSources.contains(key) && m_ctx.m_redirects.contains(key)) {
            continue;
        }
        const bool own = m_files.contains(application::normalizedPathKey(path));
        const bool analysis = !own && infrastructure::isAnalysisFilePath(path);
        if (analysis == analysisFiles) {
            // Of the analysis files, which may be thousands, only the size
            // and the time.
            infrastructure::ContentStamp is;
            is.stamp = stampOf(path, !analysis);
            if (!analysis) {
                const auto first = earlier.find(path);
                is = first == earlier.end() ? infrastructure::ContentStamp::of(pathFromUtf8(path), std::move(is.stamp))
                                            : infrastructure::ContentStamp::asBefore(first->second, pathFromUtf8(path), std::move(is.stamp));
                if (is.writtenSince()) {
                    // Its logs, looked at in between, may be of either.
                    for (Stamp &log : m_stamps) {
                        log.heldAlone = log.heldAlone || databaseOf(log.path) == path;
                    }
                }
            }
            // A log let go of right after the look is still not known whose.
            const bool heldAlone = !analysis
                && (is.wasHeld() || heldWithNoSharing(path, is.stamp)
                    || (databaseOf(path) != path && is.stamp.present && !is.stamp.headRead));
            m_stamps.push_back({path, !analysis, own,
                                m_sets.contains(application::normalizedPathKey(databaseOf(path))), heldAlone, std::move(is)});
            // Looked at after each file, here and in compare(): a stick
            // that goes in between is seen to be gone, and a list of
            // thousands may last as long as a replug.
            if (!m_ctx.stickIsThere()) {
                m_stamps.erase(m_stamps.begin() + static_cast<std::ptrdiff_t>(before), m_stamps.end());
                return;
            }
        }
    }
}

void SaveContext::WaitWatch::noteHolds()
{
    for (Stamp &stamp : m_stamps) {
        if (!stamp.heldAlone && stamp.path.ends_with(".db") && hasLog(stamp.path)) {
            stamp.heldAlone = heldWithNoSharing(stamp.path, stampOf(stamp.path, true));
        }
    }
}

void SaveContext::WaitWatch::noteOlderLogs(const std::vector<std::string> &changed)
{
    const auto isChanged = [&changed](const std::string &path) {
        return std::find(changed.begin(), changed.end(), application::normalizedPathKey(path)) != changed.end();
    };
    for (const Stamp &database : m_stamps) {
        if (!database.heldAlone || !database.path.ends_with(".db") || !isChanged(database.path)) {
            continue;
        }
        for (Stamp &log : m_stamps) {
            // One they wrote is theirs, also where an earlier wait saw that,
            // and one held at the first look may be. A second guard: the
            // rollback asks m_changedByOthers again before it moves one.
            if (log.path == database.path || databaseOf(log.path) != database.path || isChanged(log.path)
                || changedByAnother(log.path)
                || !log.before.stamp.looked || !log.before.stamp.present || log.before.stamp.size == 0) {
                continue;
            }
            const auto since = m_ctx.sinceNoted(log.path, log.before, stampOf(log.path, log.head));
            if (since == infrastructure::ContentStamp::Since::Same || since == infrastructure::ContentStamp::Since::Held) {
                if (log.heldAlone) {
                    m_ctx.m_maybeOlderLogs.insert(application::normalizedPathKey(log.path));
                } else {
                    m_ctx.m_olderLogs.insert_or_assign(application::normalizedPathKey(log.path), log.before);
                }
            }
        }
    }
}

void SaveContext::WaitWatch::olderLogStayed(const std::string &log, bool sure)
{
    if (changedByAnother(log)) {
        return;  // seen to be theirs in an earlier wait; the rollback asks again
    }
    if (!sure) {
        m_ctx.m_maybeOlderLogs.insert(application::normalizedPathKey(log));
        return;
    }
    m_ctx.m_olderLogs.insert_or_assign(application::normalizedPathKey(log),
                                       infrastructure::ContentStamp::of(pathFromUtf8(log)));
}

bool SaveContext::WaitWatch::changedByAnother(const std::string &file) const
{
    return m_ctx.m_changedByOthers.contains(application::normalizedPathKey(file));
}

bool SaveContext::WaitWatch::compare(const std::function<bool(const Stamp &)> &which)
{
    noteHolds();
    std::vector<std::string> changed;
    m_unsettled = false;
    m_cannotTell = false;
    const auto differs = [this](Stamp &stamp) {
        const auto now = stampOf(stamp.path, stamp.head);
        const bool neverLooked = !now.looked && !stamp.before.stamp.looked;
        // One seen to be theirs in an earlier wait, and let go of in this one,
        // is no news: the wait goes on, as one to move Seabass's own log away
        // from it has to.
        const auto since = m_ctx.sinceNoted(stamp.path, stamp.before, now, m_ctx.changedByOthers(stamp.path));
        if (stamp.before.mayBeWritten()) {
            noteMayBeChanged(stamp);
            return true;
        }
        // Not known to be changed (#418). One that could be looked at and no
        // longer can, or the other way round, is not tried on.
        m_cannotTell = m_cannotTell || (!neverLooked && since == infrastructure::ContentStamp::Since::CannotTell);
        // Held, m.db may still have been written: by a program that opened
        // it after the first look, where its time counted and nothing was
        // read, at the same size and first bytes, its time left (#543). Not
        // taken for changed; closeWritersBesideOthers() holds it where it is
        // not as before the save.
        if (since == infrastructure::ContentStamp::Since::Held && pathFromUtf8(stamp.path).filename() == "m.db"
            && hasLog(stamp.path)) {
            m_ctx.m_heldBesideOurLog.insert(application::normalizedPathKey(stamp.path));
        }
        return since == infrastructure::ContentStamp::Since::Changed;
    };
    for (Stamp &stamp : m_stamps) {
        if (which(stamp) && differs(stamp)) {
            if (!m_ctx.stickIsThere()) {
                m_unsettled = true;
                return false;
            }
            // Again: the stick may have come back after the first look.
            if (differs(stamp)) {
                changed.push_back(application::normalizedPathKey(stamp.path));
            }
        }
    }
    for (const Stamp &stamp : m_stamps) {
        if (!stamp.before.mayBeWritten() && std::find(changed.begin(), changed.end(), application::normalizedPathKey(stamp.path)) != changed.end()) {
            m_ctx.m_onlyMayHaveChanged.erase(application::normalizedPathKey(databaseOf(stamp.path)));
        }
    }
    noteOlderLogs(changed);
    m_ctx.m_changedByOthers.insert(changed.begin(), changed.end());
    return !changed.empty();
}

void SaveContext::WaitWatch::noteMayBeChanged(const Stamp &database)
{
    // Of any other file every write of Seabass's is known, so what it holds
    // is another program's. A database Seabass may have written through
    // SQLite.
    const std::string key = application::normalizedPathKey(database.path);
    if (!database.path.ends_with(".db")) {
        return;
    }
    if (!m_ctx.changedByOthers(database.path)) {
        m_ctx.m_onlyMayHaveChanged.insert(key);
    }
    // Its log stays, and that is said: only a write known to be theirs says
    // that Seabass's log is of an older database. Pages the log doesn't hold
    // may be of an earlier connection of Seabass's, which took its own log in
    // as it closed.
    for (Stamp &log : m_stamps) {
        log.heldAlone = log.heldAlone || (log.path != database.path && databaseOf(log.path) == database.path);
    }
}

bool SaveContext::WaitWatch::onlyMayHaveChanged(const std::string &file) const
{
    return m_ctx.onlyMayHaveChanged({file});
}

bool SaveContext::WaitWatch::settle()
{
    if (m_unsettled) {
        compare([](const Stamp &) { return true; });
    }
    return !m_unsettled;
}

void SaveContext::WaitWatch::begins(const std::vector<std::string> &files)
{
    settle();
    if (m_waiting && !m_unsettled) {
        // Told of a change in the middle of a wait: what this wait has seen
        // goes with its stamps.
        compare([](const Stamp &) { return true; });
    }
    m_waiting = true;
    m_files.clear();
    m_sets.clear();
    for (const std::string &file : files) {
        m_files.insert(application::normalizedPathKey(file));
        m_sets.insert(application::normalizedPathKey(databaseOf(file)));
    }
    m_began = std::chrono::steady_clock::now();
    if (m_unsettled) {
        // Still without the stick: what the files were before it went is
        // what they are compared with when it is back.
        for (Stamp &stamp : m_stamps) {
            stamp.own = m_files.contains(application::normalizedPathKey(stamp.path));
            stamp.ownSet = m_sets.contains(application::normalizedPathKey(databaseOf(stamp.path)));
        }
        return;
    }
    m_stamps.clear();
    m_cannotTell = false;
    m_allStamped = false;
    stamp(false);
}

bool SaveContext::WaitWatch::changed(bool seen)
{
    if (seen) {
        m_ctx.m_changedByOthers.insert(m_files.begin(), m_files.end());
        for (const std::string &set : m_sets) {
            m_ctx.m_onlyMayHaveChanged.erase(set);
        }
    }
    // The other analysis files, of which a save may have thousands, only
    // in a wait that lasts.
    if (!m_allStamped && std::chrono::steady_clock::now() - m_began >= std::chrono::milliseconds(100)) {
        m_allStamped = true;
        stamp(true);
    }
    return compare([](const Stamp &stamp) { return stamp.ownSet; });
}

void SaveContext::WaitWatch::ends(bool done)
{
    m_waiting = false;
    if (done) {
        // Seabass's work now, also when the rest is compared later.
        std::erase_if(m_stamps, [](const Stamp &stamp) { return stamp.own; });
    }
    compare([](const Stamp &) { return true; });
}

bool SaveContext::changedByOthers(const std::string &path) const
{
    const std::string database = databaseOf(path);
    return m_changedByOthers.contains(application::normalizedPathKey(database))
           || m_changedByOthers.contains(application::normalizedPathKey(database + "-wal"))
           || m_changedByOthers.contains(application::normalizedPathKey(database + "-journal"));
}

bool SaveContext::onlyMayHaveChanged(const std::vector<std::string> &files) const
{
    return std::any_of(files.begin(), files.end(), [this](const std::string &file) {
        return m_onlyMayHaveChanged.contains(application::normalizedPathKey(databaseOf(file)));
    });
}

bool SaveContext::othersOnlyMayHaveChanged() const
{
    std::vector<std::string> files;
    for (const auto &[key, file] : m_leftToOthers) {
        files.push_back(file);
    }
    return onlyMayHaveChanged(files);
}

QString SaveContext::leftToOthers() const
{
    std::vector<std::string> files;
    for (const auto &[key, file] : m_leftToOthers) {
        files.push_back(file);
    }
    return namedOnStick(files, stickRoot());
}

// Each library once (#523). `besides`: libraries named already, left out.
// A log that would not move, and that was seen to be the other program's,
// also where that was told after the rollback (a wait looks apart), is left
// out only where noteLogsLeftBesideOthers() took it, and
// logsStayBesideOthers() says it: one first found changed while the save
// was put back is in no list the rollback asked that of, and is said here.
// One that may be theirs, and was seen to be, is not said at all.
std::vector<std::string> SaveContext::logsStayedBeside(const std::map<std::string, std::string> &stayed,
                                                       const std::set<std::string> &besides, bool sure) const
{
    std::vector<std::string> databases;
    std::set<std::string> named = besides;
    for (const auto &[key, database] : stayed) {
        const bool theirs = m_changedByOthers.contains(key);
        const bool saidBesideOthers = m_logsLeftBesideOthers.contains(application::normalizedPathKey(database));
        if ((sure ? !(theirs && saidBesideOthers) : !theirs) && named.insert(application::normalizedPathKey(database)).second) {
            databases.push_back(database);
        }
    }
    return databases;
}

QString SaveContext::olderLogsBeside(bool *plural) const
{
    const std::vector<std::string> databases = logsStayedBeside(m_olderLogsStayed, {}, true);
    return databases.empty() ? QString() : namedOnStick(databases, stickRoot(), plural);
}

QString SaveContext::maybeOlderLogsBeside(bool *plural) const
{
    // A library with a log Seabass is sure of is named for that one alone.
    std::set<std::string> sure;
    for (const std::string &database : logsStayedBeside(m_olderLogsStayed, {}, true)) {
        sure.insert(application::normalizedPathKey(database));
    }
    const std::vector<std::string> databases = logsStayedBeside(m_maybeOlderLogsStayed, sure, false);
    return databases.empty() ? QString() : namedOnStick(databases, stickRoot(), plural);
}

std::optional<QString> SaveContext::withLeftToOthers(const std::optional<QString> &error) const
{
    if (m_leftToOthers.empty()) {
        return error;
    }
    const QString left =
        (othersOnlyMayHaveChanged()
             ? QStringLiteral("another program had %1 open and may have changed it, so Seabass left that as it is now")
             : QStringLiteral("another program changed %1 while Seabass waited, so Seabass left that as it is now"))
            .arg(leftToOthers());
    return error ? *error + QStringLiteral("; ") + left : left;
}

std::optional<QString> SaveContext::putBack(const std::vector<Checkpoint> &checkpoints,
                                            std::set<std::string> &notPutBack, int &putBackCount)
{
    const infrastructure::PuttingBack now;
    struct GoingBack {
        const std::vector<Checkpoint> *&what;
        ~GoingBack() { what = nullptr; }
    } const goingBack{m_goingBack};
    m_goingBack = &checkpoints;
    std::optional<QString> firstError;
    const auto leave = [&](const std::string &file) {
        const std::string database = databaseOf(file);
        notPutBack.insert(application::normalizedPathKey(file));
        m_leftToOthers[application::normalizedPathKey(database)] = database;
        if (hasStick()) {
            log().record("put back: left " + database + " as it is, which another program "
                         + (onlyMayHaveChanged({database}) ? "had open and may have changed" : "changed"));
            for (const char *suffix : {"-wal", "-journal"}) {
                const std::string aside = database + suffix + infrastructure::SetAsideSuffix;
                if (infrastructure::lookAt(pathFromUtf8(aside)).isFile()) {
                    log().record("put back: Seabass's log of the one before is " + aside + " now");
                }
            }
        }
    };
    // Where cues were first goes back after the cues: a stick pulled in
    // between still says it for every cue that is moved yet (#241).
    std::vector<const Checkpoint *> order;
    for (auto it = checkpoints.rbegin(); it != checkpoints.rend(); ++it) {
        order.push_back(&*it);
    }
    std::stable_partition(order.begin(), order.end(), [](const Checkpoint *checkpoint) {
        return !infrastructure::paths::isInCueOriginsDir(pathFromUtf8(checkpoint->original));
    });
    // A database before its own -wal and -journal (#418). The other way
    // round the older log lies beside the newer database for as long as the
    // database takes to write, and a stick pulled then reads as a mix of the
    // two. The older database without its log is an older state, but whole.
    std::map<std::string, std::vector<const Checkpoint *>> logs;
    std::set<std::string> databases;
    for (const Checkpoint *checkpoint : order) {
        if (checkpoint->original.ends_with(".db")) {
            databases.insert(application::normalizedPathKey(checkpoint->original));
        }
    }
    std::erase_if(order, [&](const Checkpoint *checkpoint) {
        const std::string database = databaseOf(checkpoint->original);
        if (database == checkpoint->original || !databases.contains(application::normalizedPathKey(database))) {
            return false;
        }
        logs[application::normalizedPathKey(database)].push_back(checkpoint);
        return true;
    });
    for (std::size_t i = 0; i < order.size() && !logs.empty(); ++i) {
        const std::string &file = order[i]->original;
        if (!file.ends_with(".db")) {
            continue;
        }
        if (const auto own = logs.extract(application::normalizedPathKey(file))) {
            order.insert(order.begin() + static_cast<std::ptrdiff_t>(i) + 1, own.mapped().begin(), own.mapped().end());
        }
    }
    m_leftWhole.clear();
    for (const Checkpoint *it : order) {
        const bool mayWrite = settled();
        // A cue that is still moved keeps its record of where it was.
        if (!notPutBack.empty() && infrastructure::paths::isInCueOriginsDir(pathFromUtf8(it->original))) {
            continue;
        }
        // Nor does a database that stayed get the log of another state.
        if (const std::string database = databaseOf(it->original);
            database != it->original && m_leftWhole.contains(application::normalizedPathKey(database))) {
            notPutBack.insert(application::normalizedPathKey(it->original));
            continue;
        }
        bool copying = !mayWrite;  // the copy is what could not be put back
        try {
            if (!mayWrite) {
                throw std::runtime_error("could not put back " + it->original + ": the stick is not there");
            }
            if (it->damaged) {
                // Before the branch below, which would remove it.
                if (!infrastructure::damageReading(it->original).empty()) {
                    continue; // as it was: nothing has written it
                }
                // Another program has it open, or it reads again. A removal
                // is not told of, so it has to be there.
                if (std::error_code thereEc; m_everyWriteIsTold && !toldToBeWritten(it->original)
                    && infrastructure::existsAsWindowsSaysIt(infrastructure::longPathSafe(pathFromUtf8(it->original)), thereEc)
                    && !thereEc) {
                    continue;
                }
                throw std::runtime_error(it->original
                                         + " was damaged on the stick before this undo, so there is no copy of it to "
                                           "put back, and it stays as the undo left it");
            }
            std::error_code ec;
            if (it->copy.empty()) {
                // No copy means the file did not exist before this change,
                // so putting it back means deleting it. Unless it is a file
                // another program put where this save was to put its own
                // (noteOnlyWhereFree()): that one stays (#583).
                //
                // Through removeEntry() rather than fs::remove(): the
                // plain call answers "did I unlink something" and reports
                // a path it cannot resolve as a quiet false with no error
                // -- past MAX_PATH on Windows, which a track under a long
                // artist/album path reaches. That left a file a failed
                // change had created sitting on the stick while the save
                // reported the rollback complete. Treated like the error
                // below, because a rollback that did not roll back is the
                // same kind of lie either way.
                // The existence test is long-path prefixed too. Measured
                // on Windows against a real file at a 337-unit path:
                // fs::exists() unprefixed returns FALSE with ec unset, so
                // the guard this replaced short-circuited and never even
                // reached the remove. Prefixing only the remove would
                // have left the bug exactly where it was.
                const fs::path original = infrastructure::longPathSafe(pathFromUtf8(it->original));
                // "Is it there" can fail without being a no: EIO on a
                // dying stick, a sharing violation on Windows, a parent
                // directory that cannot be searched. fs::exists() answers
                // all of those with false and sets ec, and taking that
                // false at face value would count the file as already
                // gone -- no put-back, nothing in notPutBack, and a
                // rollback that reports itself complete while a file the
                // failed change created is still on the stick. That is
                // the same lie as a remove that did not remove, so it
                // goes the same way.
                const bool stillThere = infrastructure::existsAsWindowsSaysIt(original, ec);
                if (ec) {
                    throw std::runtime_error("could not tell whether " + it->original
                                             + " is still there: " + ec.message());
                }
                if (stillThere) {
                    (void)mayReplace(it->original);
                }
                if (stillThere && changedByOthers(it->original)) {
                    leave(it->original);
                    continue;
                }
                if (stillThere) {
                    std::string failure;
                    bool anothers = false;
                    // Asked before every try: another program may write the
                    // file while Seabass waits for it (#577). With nothing
                    // here to ask by, its size and time say it.
                    std::function<infrastructure::MayReplace()> mayRemove;
                    if (isOnlyWhereFree(it->original)
                        || m_scratchSources.contains(application::normalizedPathKey(databaseOf(it->original)))) {
                        mayRemove = [&] { return mayRemoveOwn(it->original, anothers); };
                    }
                    if (!infrastructure::removeWhileOpen(it->original, failure, mayRemove)) {
                        if (anothers) {
                            m_leftInPlace[application::normalizedPathKey(it->original)] = it->original;
                            if (hasStick()) {
                                log().record("put back: left " + it->original + ", which is not the file this save put there");
                            }
                            continue;
                        }
                        if (changedByOthers(it->original)) {
                            leave(it->original);
                            continue;
                        }
                        const std::string note = infrastructure::lastReplaceNote();
                        if (failure.empty() && note.empty()) {
                            failure = infrastructure::whyNotWritten();
                        }
                        const std::string why = stickWent() ? "the stick was taken out" : failure;
                        throw std::runtime_error("could not remove " + it->original + note + (why.empty() ? "" : ": " + why));
                    }
                }
                // Not found on a stick that went is not removed. Looked for
                // again after that: the stick may be back by then.
                if (stickWent() || fs::is_regular_file(original, ec)) {
                    throw std::runtime_error("could not remove " + it->original + ": the stick was taken out");
                }
                noteOwnPutBack(it->original, {});
                putBackCount += stillThere ? 1 : 0;
                continue;
            }
            // Byte for byte, not by mtime: FAT keeps two-second mtimes, so
            // a same-size rewrite inside that window looks untouched.
            // And not once a flush was lost (#542): what is read then may be
            // this computer's memory, and not what the stick holds.
            if (!aFlushWasLost() && fs::exists(pathFromUtf8(it->original), ec) && sameBytes(it->copy, it->original)) {
                // Its bytes from before the save under a time of now (a
                // database whose own transaction went back): noted as a
                // put-back, for the earlier save's Undo.
                notePutBackTime(*it);
                continue;
            }
            // Waited for, it would be put back over what it already is, or
            // said to hold what this save wrote.
            if (!changedByOthers(it->original) && heldAndNeverWritten(*it)) {
                if (hasStick()) {
                    log().record("put back: " + it->original + " was never written, and another program has it open");
                }
                continue;
            }
            (void)mayReplace(it->original);
            if (changedByOthers(it->original)) {
                leave(it->original);
                continue;
            }
            copying = true;
            putCopyBack(it->copy, it->original);
            copying = false;
            noteOwnPutBack(it->original, it->copy);
            m_restored.insert(application::normalizedPathKey(it->original));
            ++putBackCount;
            notePutBackTime(*it);
        } catch (const std::exception &e) {
            // Why, asked before anything else writes.
            const std::string why = infrastructure::whyNotWritten();
            const bool heldOpen = infrastructure::lastReplaceFoundFileOpen() && !infrastructure::lastReplaceFoundFileChanged();
            // Changed in the wait of this very put-back.
            if (changedByOthers(it->original)) {
                leave(it->original);
                continue;
            }
            notPutBack.insert(application::normalizedPathKey(it->original));
            // Still a file, or out of sight (with the stick, or because it
            // cannot be looked at): as it was, with its own log. Something
            // else in its place, or nothing, is not.
            if (it->original.ends_with(".db")) {
                const infrastructure::Looked looked = infrastructure::lookAt(pathFromUtf8(it->original));
                if (looked.isFile() || looked.cannotTell() || stickWent()) {
                    m_leftWhole.insert(application::normalizedPathKey(it->original));
                }
            }
            if (copying && hasStick() && mayWrite && !stickWent()) {
                log().record(std::string("put back: ") + e.what());
                m_putBackHeldOpen = m_putBackHeldOpen || heldOpen;
            }
            if (!firstError && copying) {
                // By what it is; the path is in the log.
                firstError = QStringLiteral("%1 could not be put back: %2")
                                 .arg(namedOnStick({it->original}, stickRoot()),
                                      !mayWrite || stickWent() ? QStringLiteral("the stick was taken out")
                                                               : QString::fromStdString(why));
            } else if (!firstError) {
                firstError = QString::fromStdString(e.what());
            }
        }
    }
    if (!settled() && !firstError) {
        firstError = QStringLiteral("the stick was taken out");
    }
    return firstError;
}

void SaveContext::putCopyBack(const std::string &copy, const std::string &original)
{
    // Not a scratch copy, which no player opens; and not one whose guard
    // compares its bytes (m_scratchSources): settling would change them, and
    // the guard would take that for another program's work.
    std::string failure;
    std::function<infrastructure::MayReplace()> guard = replaceGuard(original);
    if (original.ends_with(".db") && !isScratchCopy(original)
        && !m_scratchSources.contains(application::normalizedPathKey(original))) {
        infrastructure::DatabasePutBack database;
        database.target = pathFromUtf8(original);
        database.stickGone = [this] { return !settled(); };
        database.known = knownContent(original);
        database.writeTo = [&](const std::string &path) { return infrastructure::copyFileDurablyAtomic(copy, path); };
        const auto prepared = infrastructure::settleForPutBack(database, failure, guard);
        forgetWrittenFile(original + infrastructure::RestoredBesideSuffix);  // renamed or removed
        switch (prepared) {
        case infrastructure::PutBackPrepared::Written:
            forgetWrittenFile(original);  // what the save noted is gone
            return;
        case infrastructure::PutBackPrepared::Failed:
            throw std::runtime_error(failure);
        case infrastructure::PutBackPrepared::Ready:
            break;
        }
    }
    if (!infrastructure::copyFileDurablyAtomic(copy, original, infrastructure::WhenOpen::Wait, guard)) {
        throw std::runtime_error("could not put back " + original + infrastructure::lastReplaceNote() + notLookedAtNote()
                                 + (failure.empty() ? "" : ": " + failure));
    }
}

void SaveContext::removeSharedMemoryFiles(const std::vector<Checkpoint> &checkpoints)
{
    for (const Checkpoint &checkpoint : checkpoints) {
        const std::string suffix = "-wal";
        if (checkpoint.original.size() > suffix.size()
            && checkpoint.original.compare(checkpoint.original.size() - suffix.size(), suffix.size(), suffix) == 0) {
            std::error_code ec;
            const std::string base = checkpoint.original.substr(0, checkpoint.original.size() - suffix.size());
            if (!changedByOthers(base)) {
                fs::remove(pathFromUtf8(base + "-shm"), ec);
            }
        }
    }
}

bool SaveContext::setAsideMixedSidecars(const std::string &dbPath, const std::set<std::string> &notPutBack)
{
    const bool othersChangedIt = changedByOthers(dbPath);
    const bool mixed = othersChangedIt || notPutBack.contains(application::normalizedPathKey(dbPath))
                       || notPutBack.contains(application::normalizedPathKey(dbPath + "-wal"))
                       || notPutBack.contains(application::normalizedPathKey(dbPath + "-journal"));
    if (!mixed) {
        return false;
    }
    if (!othersChangedIt && m_leftWhole.contains(application::normalizedPathKey(dbPath))) {
        // It could not go back, so nothing of its set did: its own log
        // stays where SQLite looks for it (#418). Not folded either.
        if (hasStick()) {
            log().record("save: left " + pathToUtf8(pathFromUtf8(dbPath).filename())
                         + " and its log as they were: the rollback could not put it back");
        }
        return true;
    }
    // One generation's database beside another's sidecars. Leaving
    // them in place is NOT inert: SQLite replays a valid -wal (or
    // rolls back a -journal) into whatever .db sits beside it on the
    // next open, with no cross-check -- and something opens it within
    // seconds. So the sidecars are renamed out of SQLite's reach.
    // Renamed rather than removed, the way FilesystemBackupStore
    // treats a restore's stale sidecars but keeping the bytes: this
    // path is already a failure, and nothing here should destroy
    // what someone may still want back.
    // Of a set another program changed, only a log this rollback gave
    // content back to before it knew: the rest is as that program has it.
    std::vector<std::string> moved;
    for (const char *suffix : {"-wal", "-shm", "-journal"}) {
        const fs::path side = pathFromUtf8(dbPath + suffix);
        const std::string key = application::normalizedPathKey(dbPath + suffix);
        const auto older = othersChangedIt ? m_olderLogs.find(key) : m_olderLogs.end();
        // Seen to be theirs is so, also where that was told after it was taken
        // for the older one: an undo and this save's waits look apart (#517).
        const bool isOlder = older != m_olderLogs.end() && !m_changedByOthers.contains(key);
        if (othersChangedIt && !isOlder && (!m_restored.contains(key) || m_changedByOthers.contains(key))) {
            if (m_maybeOlderLogs.contains(key) && !m_changedByOthers.contains(key) && infrastructure::sidecarHasContent(side)) {
                m_maybeOlderLogsStayed[key] = dbPath;
            }
            continue;
        }
        m_olderLogsStayed.erase(key);
        // One that cannot be looked at may well be there. Left where it is
        // beside a database that is as it was before the save, when the save
        // wrote a copy of it: no log on the stick is of Seabass's making then.
        const infrastructure::Looked looked = infrastructure::lookAt(side);
        if (looked.notThere()
            || (looked.cannotTell() && m_scratchSources.contains(application::normalizedPathKey(dbPath))
                && !notPutBack.contains(application::normalizedPathKey(dbPath)))) {
            continue;
        }
        std::error_code ec;
        fs::path stale = side;
        stale += ".seabass-stale";
        // Written since, it is theirs.
        bool theirs = false;
        const infrastructure::PuttingBack now;
        const bool done = infrastructure::retryWhileOpen(dbPath + suffix, [&] {
            if (isOlder) {
                using Since = infrastructure::ContentStamp::Since;
                const Since since = sinceNoted(dbPath + suffix, older->second, stampOf(dbPath + suffix, true));
                theirs = since == Since::Changed;
                if (since != Since::Same) {
                    ec = std::make_error_code(std::errc::device_or_resource_busy);
                    return theirs;
                }
            }
            fs::remove(stale, ec);
            fs::rename(side, stale, ec);
            return !ec;
        });
        if (theirs) {
            continue;
        }
        if (done) {
            moved.push_back(pathToUtf8(side.filename()));
            m_setAsideThisSave.push_back(pathToUtf8(stale));
            continue;
        }
        if (othersChangedIt) {
            m_olderLogsStayed[key] = dbPath;
        }
        if (hasStick()) {
            log().record("save: could not move " + pathToUtf8(side.filename()) + " aside: " + ec.message());
        }
    }
    if (!moved.empty()) {
        infrastructure::fsyncDirectoryContaining(dbPath);
    }
    if (!moved.empty() && hasStick()) {
        std::string list;
        for (const std::string &name : moved) {
            list += (list.empty() ? "" : ", ") + name;
        }
        log().record("save: moved " + list + " aside as .seabass-stale: the rollback could not put "
                     + pathToUtf8(pathFromUtf8(dbPath).filename())
                     + " back in step with them, and SQLite would replay them into the wrong generation "
                       "on the next open. The backup taken before this save holds the state to go back to.");
    }
    return true;
}

std::optional<QString> SaveContext::rollBackChange(bool skipped)
{
    // Puts files back onto the stick: never under the undo copy reading them.
    joinUndoCopyQuietly();
    if (m_waitWatch) {
        m_waitWatch->settle();  // closing the writers may write
    }
    // Which registered databases this save actually wrote -- asked now,
    // because the next line destroys the writers that know.
    std::set<std::string> written;
    for (const auto &[key, database] : m_walDatabases) {
        if (database.wrote && database.wrote()) {
            written.insert(key);
        }
    }

    // Writers first. A SQLite connection that closes checkpoints its WAL
    // into the database, so closing one after the restore would write the
    // failed change straight back over it. Nor into a database another
    // program changed while the save waited (#514).
    const std::vector<std::string> besideOthers = closeWritersBesideOthers(false);

    // Which files did NOT go back. A database with any of its set in here
    // has its .db from one generation beside sidecars from another.
    std::set<std::string> notPutBack;
    int putBackCount = 0;
    m_leftToOthers.clear();
    m_leftInPlace.clear();
    m_putBackHeldOpen = false;
    m_restored.clear();
    // And the files this change moved (#103), back where they were. The
    // save's own list forgets them too: moved back, they are not the
    // save's to move back again. One that did not go back still is.
    const std::vector<Move> moved = m_movesThisChange;
    std::optional<QString> firstError =
        putBackWithMoves(m_checkpoints, m_movesThisChange, &Move::afterChangeCheckpoint, notPutBack, putBackCount);
    if (!moved.empty()) {
        m_movesThisSave.resize(m_movesThisSave.size() >= moved.size() ? m_movesThisSave.size() - moved.size() : 0);
        // One set aside left its name free, and the save's own list has that
        // name as one nothing had (setAside() takes no other). With the file
        // back under it that is no longer so: rollBackSave() would remove the
        // file itself.
        for (const Move &move : moved) {
            if (!move.setAside) {
                continue;
            }
            const std::string key = application::normalizedPathKey(move.from);
            const bool stillAway = std::any_of(m_movesThisChange.begin(), m_movesThisChange.end(), [&](const Move &left) {
                return application::normalizedPathKey(left.from) == key;
            });
            if (!stillAway && std::erase_if(m_saveCheckpoints, [&](const Checkpoint &checkpoint) {
                    return application::normalizedPathKey(checkpoint.original) == key;
                }) > 0) {
                m_saveProtected.erase(key);
            }
        }
        m_movesThisSave.insert(m_movesThisSave.end(), m_movesThisChange.begin(), m_movesThisChange.end());
    }
    // Not known to be the same stick: nothing more is written to it.
    const bool mayWrite = settled();
    if (mayWrite) {
        removeSharedMemoryFiles(m_checkpoints);
    } else if (!firstError) {
        firstError = QStringLiteral("the stick was taken out");
    }

    firstError = withLeftToOthers(firstError);

    // Then the logs themselves. Keyed on the databases this save WROTE, not
    // on the files the failing change protected: a save whose OneLibrary
    // rows came from earlier changes leaves a log nobody folds when the
    // change that fails never touched that database. The writers were
    // destroyed before the restore (above), so their close did whatever
    // passive checkpoint it could and nothing will try again.
    for (const auto &[key, database] : m_walDatabases) {
        if (!mayWrite) {
            break;
        }
        if (setAsideMixedSidecars(database.path, notPutBack)) {
            continue;
        }
        if (!written.contains(key)) {
            // The save never opened this database for writing, so there is
            // no log of its own to fold -- and opening it read-write here
            // would touch a log someone else (a player) may have left.
            continue;
        }
        const std::optional<std::uint64_t> left = database.fold(database.path);
        if (!hasStick()) {
            continue;
        }
        if (!left) {
            log().record("save: after the rollback, could not tell whether "
                         + pathToUtf8(pathFromUtf8(database.path).filename())
                         + " still has a write-ahead log beside it");
        } else if (*left > 0) {
            log().record("save: after the rollback " + pathToUtf8(pathFromUtf8(database.path).filename())
                         + " kept " + std::to_string(*left)
                         + " bytes in its write-ahead log; the rows of the changes that did apply are not in it "
                           "until something folds them");
        }
    }
    if (mayWrite) {
        noteLogsLeftBesideOthers(besideOthers, true);
    }
    if (hasStick()) {
        const std::string which = skipped ? "the skipped change" : "the failed change";
        log().record(firstError ? "save: putting back what " + which + " had written FAILED: "
                                      + firstError->toStdString()
                                : "save: put back " + std::to_string(putBackCount) + " file(s) " + which
                                      + " had written");
    }

    runThisChangeEnd(false);
    for (auto &hook : m_changeEndHooks) {
        hook(false);
    }
    m_checkpoints.clear();
    m_protected.clear();
    m_checkpointDir.reset();
    // Moved back above, and out of the save's list with them: a save that
    // goes on past a skipped change must not move them back again in a
    // later rollback.
    m_movesThisChange.clear();
    m_inChange = false;
    return firstError;
}

void SaveContext::closeWriters()
{
    m_shared.clear();
    // Their hooks point into the sessions.
    m_changeEndHooks.clear();
    m_thisChangeEndHooks.clear();
    m_finishHooks.clear();
    m_landHeldWrites.clear();
    m_wholeSaveShared.clear();
}

std::optional<QString> SaveContext::rollBackSave()
{
    joinUndoCopyQuietly();
    if (m_waitWatch) {
        m_waitWatch->settle();
    }
    // Every writer closed before anything goes back, for the reason
    // rollBackChange() gives; the write sessions too, whose finish hooks
    // have run by now and whose scratch copies are not coming back.
    // The held writes go too: landed after the stick went back, they would
    // write the failed save's rows onto it. None checkpoints into a database
    // another program changed while the save waited (#514).
    const std::vector<std::string> besideOthers = closeWritersBesideOthers(true);

    std::set<std::string> notPutBack;
    int putBackCount = 0;
    m_leftToOthers.clear();
    m_leftInPlace.clear();
    m_putBackHeldOpen = false;
    // With every file a change of this save moved (#103), back where it was.
    std::optional<QString> firstError =
        putBackWithMoves(m_saveCheckpoints, m_movesThisSave, &Move::afterSaveCheckpoint, notPutBack, putBackCount);
    m_movesThisSave.clear();
    const bool mayWrite = settled();
    if (mayWrite) {
        removeSharedMemoryFiles(m_saveCheckpoints);
    } else if (!firstError) {
        firstError = QStringLiteral("the stick was taken out");
    }

    m_notPutBack.clear();
    if (firstError && mayWrite && !stickWent()) {
        std::set<std::string> stayed;
        for (const Checkpoint &checkpoint : m_saveCheckpoints) {
            if (notPutBack.contains(application::normalizedPathKey(checkpoint.original))) {
                stayed.insert(databaseOf(checkpoint.original));
            }
        }
        if (!stayed.empty()) {
            m_notPutBack = namedOnStick({stayed.begin(), stayed.end()}, stickRoot());
        }
    }
    m_onlyLeftToOthers = firstError ? QString() : leftToOthers();
    firstError = withLeftToOthers(firstError);

    // No log is folded here, unlike after a change: each database went back
    // together with its sidecars, as they were before the save, and folding
    // would rewrite the .db from what was already beside it. Only a database
    // with part of its set put back is dealt with, the same way.
    for (const std::string &database : databasesOfSave()) {
        if (mayWrite) {
            setAsideMixedSidecars(database, notPutBack);
        }
    }
    if (mayWrite) {
        noteLogsLeftBesideOthers(besideOthers, true);
    }
    if (hasStick()) {
        log().record(firstError ? "save: putting the stick back as it was before this save FAILED: "
                                      + firstError->toStdString()
                                : "save: put the stick back as it was before this save (" + std::to_string(putBackCount)
                                      + " file(s) put back)");
    }
    if (!firstError) {
        // A failed change's rollback that could not put a database back
        // moved its sidecars aside. Everything is as it was before the save
        // now, so those bytes are of a state the stick never kept.
        for (const std::string &stale : m_setAsideThisSave) {
            std::error_code ec;
            fs::remove(pathFromUtf8(stale), ec);
        }
    }
    m_setAsideThisSave.clear();
    m_saveCheckpoints.clear();
    m_saveProtected.clear();
    m_saveCheckpointDir.reset();
    return firstError;
}

std::set<std::string> SaveContext::databasesOfSave() const
{
    std::set<std::string> databases;
    for (const Checkpoint &checkpoint : m_saveCheckpoints) {
        std::string path = checkpoint.original;
        for (const std::string suffix : {"-wal", "-journal"}) {
            if (path.size() > suffix.size() && path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0) {
                path.resize(path.size() - suffix.size());
            }
        }
        if (pathFromUtf8(path).extension() == ".db") {
            databases.insert(path);
        }
    }
    return databases;
}

SaveContext::ChangedByOthers SaveContext::setAsideLogsOfLibrariesChangedByOthers()
{
    ChangedByOthers changed;
    joinUndoCopyQuietly();
    if (m_waitWatch) {
        m_waitWatch->settle();
    }
    changed.databases = closeWritersBesideOthers(true);
    if (changed.databases.empty()) {
        return changed;
    }
    const std::size_t before = m_setAsideThisSave.size();
    const bool settledNow = settled();
    if (settledNow) {
        for (const std::string &database : changed.databases) {
            setAsideMixedSidecars(database, {});
        }
        noteLogsLeftBesideOthers(changed.databases, false);
    }
    changed.setAside.assign(m_setAsideThisSave.begin() + static_cast<std::ptrdiff_t>(before), m_setAsideThisSave.end());
    if (hasStick()) {
        for (const std::string &database : changed.databases) {
            const std::string name = pathToUtf8(pathFromUtf8(database).filename());
            const std::string key = application::normalizedPathKey(database);
            const std::string wal = application::normalizedPathKey(database + "-wal");
            std::string logIs;
            if (!settledNow) {
                logIs = "the stick could not be looked at, so its logs were left as they were";
            } else if (m_olderLogsStayed.contains(wal)) {
                logIs = "this save's own log would not move and is still beside it";
            } else if (m_maybeOlderLogsStayed.contains(wal) || m_logsLeftBesideOthers.contains(key)) {
                logIs = "the log beside it stays, as it may hold this save's frames or be shared with that program";
            } else if (m_sharedLogsBesideOthers.contains(key)) {
                logIs = "the log beside it holds what that program and this save wrote, and stays";
            } else if (m_changedByOthers.contains(wal)) {
                logIs = "the log beside it was written by that program too, and stays";
            } else {
                logIs = "no log of this save's is left beside it";
            }
            log().record("save: " + name
                         + (onlyMayHaveChanged({database}) ? " was open in another program while this save waited and may have been changed"
                                                           : " was changed by another program while this save waited")
                         + "; the save stands, and "
                         + logIs);
        }
    }
    return changed;
}

void SaveContext::noteLogLeftAloneBy(const std::string &dbPath, std::function<bool()> leave)
{
    m_logKeepers.insert_or_assign(application::normalizedPathKey(dbPath), std::pair{dbPath, std::move(leave)});
}

void SaveContext::leaveLogAloneOf(const std::string &dbPath)
{
    const std::string key = application::normalizedPathKey(dbPath);
    const auto keeper = m_logKeepers.find(key);
    if (keeper == m_logKeepers.end()) {
        return;
    }
    // Asked while its connections are open: whether the log holds frames of
    // the save's (sharedLogsBesideOthers()).
    if (const auto wal = m_walDatabases.find(key); wal != m_walDatabases.end() && wal->second.wrote && wal->second.wrote()) {
        m_wroteBesideOthers.insert(key);
    }
    if (!keeper->second.second()) {
        m_logsNotKeptOut[key] = dbPath;
        if (hasStick()) {
            log().record("save: could not keep the connections to " + pathToUtf8(pathFromUtf8(dbPath).filename())
                         + " from checkpointing as they close, so closing them may play this save's log into it");
        }
    }
}

// Only at the close: SQLite's automatic checkpoint (1000 pages) stays on, as
// with it off the log would grow through a whole large save, and on an almost
// full stick that is a new way to fail; a wait in its middle is very rare, and
// a log that stays is said anyway.
std::vector<std::string> SaveContext::closeWritersBesideOthers(bool wholeSave)
{
    std::map<std::string, std::string> databases;
    for (const std::string &database : databasesOfSave()) {
        databases.emplace(application::normalizedPathKey(database), database);
    }
    for (const auto &[key, keeper] : m_logKeepers) {
        databases.emplace(key, keeper.first);
    }
    std::vector<std::string> changed;
    // Also after rollBackChange() closed the change's writers this way: what
    // the whole save shares may have a connection of its own. A hold too many
    // costs a needless warning at worst, one too few their database.
    const bool writersOpen = !m_shared.empty() || (wholeSave && !m_wholeSaveShared.empty());
    // A -wal with frames in it: a connection of the save's may still have
    // them to checkpoint as it closes, into the other program's database.
    // SQLite checkpoints on close only under an exclusive lock, which it
    // does not get while another connection has the database shared: one
    // is kept open here until the writers are closed. Read-only, and it
    // never checkpoints, not even as it closes itself. Only for m.db, by
    // name (libdjinterop's connection is out of reach): exportLibrary.db's
    // writer is told directly, and a hold opened with plain SQLite on that
    // encrypted file would only fail. Not for a database in rollback mode:
    // there a reader would roll a -journal back into it, and a connection
    // that closes with nothing open writes nothing.
    std::vector<std::unique_ptr<infrastructure::SqliteHoldShared>> holds;
    for (const auto &[key, database] : databases) {
        // An m.db a wait found held beside a log of the save's may have been
        // written unseen (#543): held too, but not said to be changed.
        const bool onlyHeld = !changedByOthers(database);
        if (!onlyHeld) {
            changed.push_back(database);
        } else if (!m_heldBesideOurLog.contains(key)) {
            continue;
        }
        if (!writersOpen) {
            continue;
        }
        if (!onlyHeld && m_logKeepers.contains(key)) {
            leaveLogAloneOf(database);
            continue;
        }
        if (pathFromUtf8(database).filename() != "m.db" || !infrastructure::sidecarHasContent(pathFromUtf8(database + "-wal"))) {
            continue;
        }
        if (onlyHeld) {
            // As the save's own copy from before its first write: nobody
            // wrote it, and the log is folded in as ever. One that can't be
            // compared is held.
            if (Checkpoint *copy = saveCopyOf(key)) {
                const auto live = infrastructure::stampWholeFile(pathFromUtf8(database), true).db;
                if (!hashOfCopy(*copy).empty() && live.headRead && live.head == hashOfCopy(*copy)) {
                    continue;
                }
            }
        }
        holds.push_back(std::make_unique<infrastructure::SqliteHoldShared>(database));
        const std::string name = pathToUtf8(pathFromUtf8(database).filename());
        if (!holds.back()->error().empty()) {
            // Not where it was only held: nobody is known to have written
            // it, so nothing says it may be damaged.
            if (!onlyHeld) {
                m_logsNotKeptOut[key] = database;
            }
            if (hasStick()) {
                log().record("save: could not hold " + name
                             + " while the writers closed, so closing them may have played this save's log into it: "
                             + holds.back()->error());
            }
        } else if (onlyHeld && hasStick()) {
            log().record("save: held " + name + " while the writers closed: another program had it open and it is not as "
                         "before this save, so this save's log stays beside it");
        }
    }
    if (wholeSave) {
        closeWriters();
    } else {
        m_shared.clear();
    }
    // Only now, with no connection of the save's open: Windows refuses to
    // rename a file that is open, and the holds have the -wal open.
    holds.clear();
    return changed;
}

void SaveContext::noteLogsLeftBesideOthers(const std::vector<std::string> &databases, bool goingBack)
{
    for (const std::string &database : databases) {
        const std::string key = application::normalizedPathKey(database);
        const std::string wal = application::normalizedPathKey(database + "-wal");
        if (!infrastructure::sidecarHasContent(pathFromUtf8(database + "-wal"))) {
            m_logsLeftBesideOthers.erase(key);
            m_sharedLogsBesideOthers.erase(key);
            continue;
        }
        // Said already, in the words of a log that would not move or may be
        // that program's. Not one that would not move and was seen to be
        // written by that program since: those words leave it out (#523).
        if ((m_olderLogsStayed.contains(wal) && !m_changedByOthers.contains(wal)) || m_maybeOlderLogsStayed.contains(wal)) {
            continue;
        }
        // A log of the save's that stays beside a database that changed (it
        // was not seen to be theirs alone, so it was not moved): a program
        // that shares the database through SQLite may have played the save's
        // frames in already, or be about to, and taking the log away would
        // lose pages. It stays and is said. One they wrote to as well is
        // theirs too: after a save that lands it folds what both wrote,
        // which is right, and is said only where a player does not read it
        // (exportLibrary.db); after one that went back it holds what went
        // back, and is said.
        if (!m_changedByOthers.contains(wal) || goingBack) {
            m_logsLeftBesideOthers[key] = database;
            m_sharedLogsBesideOthers.erase(key);
        } else if (m_logKeepers.contains(key) && m_wroteBesideOthers.contains(key) && !m_logsLeftBesideOthers.contains(key)) {
            m_sharedLogsBesideOthers[key] = database;
        }
    }
}

namespace
{
std::vector<std::string> valuesOf(const std::map<std::string, std::string> &map)
{
    std::vector<std::string> values;
    for (const auto &[key, value] : map) {
        values.push_back(value);
    }
    return values;
}
}  // namespace

QString SaveContext::logsNotKeptOut(bool *plural) const
{
    return m_logsNotKeptOut.empty() ? QString() : namedOnStick(valuesOf(m_logsNotKeptOut), stickRoot(), plural);
}

QString SaveContext::logsStayBesideOthers(bool newOnly, bool *plural) const
{
    std::map<std::string, std::string> databases;
    for (const auto &[key, database] : m_logsLeftBesideOthers) {
        const std::string wal = application::normalizedPathKey(database + "-wal");
        if (!newOnly
            || ((!m_olderLogsStayed.contains(wal) || m_changedByOthers.contains(wal)) && !m_maybeOlderLogsStayed.contains(wal))) {
            databases.emplace(key, database);
        }
    }
    if (!newOnly) {
        for (const auto *stayed : {&m_olderLogsStayed, &m_maybeOlderLogsStayed}) {
            for (const auto &[key, database] : *stayed) {
                databases.emplace(application::normalizedPathKey(database), database);
            }
        }
    }
    return databases.empty() ? QString() : namedOnStick(valuesOf(databases), stickRoot(), plural);
}

QString SaveContext::sharedLogsBesideOthers() const
{
    return m_sharedLogsBesideOthers.empty() ? QString() : namedOnStick(valuesOf(m_sharedLogsBesideOthers), stickRoot());
}

void SaveContext::onThisChangeEnd(std::function<void(bool)> hook)
{
    m_thisChangeEndHooks.push_back(std::move(hook));
}

void SaveContext::onChangeEnd(std::function<void(bool)> hook)
{
    m_changeEndHooks.push_back(std::move(hook));
}

void SaveContext::noteWalDatabase(const std::string &dbPath,
                                  std::function<std::optional<std::uint64_t>(const std::string &)> fold,
                                  std::function<bool()> wrote)
{
    m_walDatabases.insert(
        {application::normalizedPathKey(dbPath), WalDatabase{dbPath, std::move(fold), std::move(wrote)}});
}

void SaveContext::onAfterCommit(std::function<void(const AfterCommit &)> hook)
{
    m_afterCommitHooks.push_back(std::move(hook));
}

std::vector<QString> SaveContext::runAfterCommitHooks(const AfterCommit &after)
{
    std::vector<QString> warnings;
    if (m_afterCommitRan) {
        return warnings;
    }
    m_afterCommitRan = true;
    // A wait in which the stick went is compared now, not at the next one:
    // a hook asks changedByOthers() (#551 review, m13).
    if (m_waitWatch) {
        m_waitWatch->settle();
    }
    // Written by now: only what is copied from here on is compared.
    m_copied.clear();
    for (auto &hook : m_afterCommitHooks) {
        try {
            hook(after);
        } catch (const std::exception &e) {
            if (hasStick()) {
                log().record(std::string("save: after the commit: ") + e.what());
            }
            warnings.push_back(QString::fromUtf8(e.what()));
        }
    }
    return warnings;
}

void SaveContext::onLandHeldWrites(std::function<void()> land)
{
    m_landHeldWrites.push_back(std::move(land));
}

void SaveContext::landHeldWrites()
{
    joinUndoCopy();
    for (auto &land : m_landHeldWrites) {
        land();
    }
}

void SaveContext::onFinish(std::function<void(bool)> hook)
{
    m_finishHooks.push_back(std::move(hook));
}

SaveContext::FinishOutcome SaveContext::runFinishHooks(bool ok)
{
    FinishOutcome outcome;
    if (m_hooksRan) {
        return outcome;
    }
    m_hooksRan = true;
    // Their commits write live files: what was seen of them before says
    // nothing any more (carryOnStamps()). After a failed save the format
    // commits discard their copies and write nothing; only a writer's fold
    // still writes its database and sidecars (change_helpers.cpp), so the
    // stamps of every other file stand. Those are what Carry On compares
    // after a pull, when nothing on the stick can be seen at the end.
    for (auto &[key, file] : m_carryOnFiles) {
        const bool database =
            file.path.ends_with(".db") || file.path.ends_with(".db-wal") || file.path.ends_with(".db-journal");
        if (!m_saveFailed || database) {
            file.stamp.reset();
            m_carryOnUnstamped.insert(key);
        }
    }
    // The commits write the stick: the undo copy is complete first. One
    // that failed fails the save here, if nothing has already, and the
    // hooks then commit nothing.
    try {
        joinUndoCopy();
    } catch (const std::exception &e) {
        if (!m_saveFailed && !outcome.error) {
            outcome.error = QString::fromUtf8(e.what());
        }
        m_saveFailed = true;
        ok = false;
    }
    std::vector<std::function<void(bool)>> hooks = m_finishFirstHooks;
    hooks.insert(hooks.end(), m_finishHooks.begin(), m_finishHooks.end());
    hooks.insert(hooks.end(), m_finishLastHooks.begin(), m_finishLastHooks.end());
    hooks.insert(hooks.end(), m_librariesCommittedHooks.begin(), m_librariesCommittedHooks.end());
    for (auto &hook : hooks) {
        try {
            hook(ok);
            if (ok) {
                stopIfAFlushWasLost();
            }
        } catch (const SaveTidyUpFailed &e) {
            // Same shape as the fold below: what the save wrote is on the
            // stick, and something beside it is not. The hook has already
            // put the detail in the operation log; this is the half the
            // person sees.
            log().record(std::string("save: ") + e.what());
            if (!outcome.warning) {
                outcome.warning = QString::fromUtf8(e.what());
            }
        } catch (const seabass::infrastructure::onelibrary::OneLibraryLogNotFolded &e) {
            // The rows are committed; only the fold is missing. Nothing of
            // ours will fold it later -- finishWriting() has already closed
            // every connection -- so the frames sit outside exportLibrary.db
            // until something else opens and checkpoints it. Hence saying so
            // out loud. What it must never do is report the save as
            // unapplied: that would have the user save again and apply every
            // removal a second time.
            log().record(std::string("save: ") + e.what());
            if (!outcome.warning) {
                outcome.warning = QString::fromStdString(e.what());
            }
        } catch (const std::exception &e) {
            if (!outcome.error) {
                // A commit may have written part of the stick: not "nothing
                // was changed", though the save goes back.
                outcome.error = isStickFull(e) ? QString::fromStdString(stickFullMessage(false))
                                               : QString::fromStdString(e.what());
            }
            log().record(std::string("save: ") + e.what());
            // The save goes back whole (rollBackSave()), so the hooks still
            // to run commit nothing: a scratch copy written onto the stick
            // only to be put back is two whole databases written to a stick
            // that has just failed a write.
            m_saveFailed = true;
        }
    }
    return outcome;
}

std::vector<UndoableBackup> SaveContext::takeBackups()
{
    joinUndoCopyQuietly();
    return std::move(m_backups);
}

}  // namespace seabass::gui
