// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/entry_holds_bytes.hpp"
#include "application/human_bytes.hpp"
#include "application/path_key.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/archive_refusal.hpp"
#include "application/use_cases/archive_rewrite.hpp"
#include "domain/library_fingerprint.hpp"
#include "domain/product_names.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <ctime>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <system_error>
#include <thread>
#include <unordered_map>

#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/media/volume_label.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/archive_recovery.hpp"
#include "infrastructure/stick_backup/archive_stats.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/file_entry_source.hpp"
#include "infrastructure/stick_backup/not_read_note.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/restore_aside_record.hpp"
#include "infrastructure/stick_backup/sqlite_db_set.hpp"
#include "infrastructure/stick_backup/stat_diff.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"
#include "storageprobe/disk_space.hpp"

namespace seabass::application
{

namespace fs = std::filesystem;
using namespace infrastructure::stick_backup;
namespace engine = infrastructure::engine;

std::function<void()> stickWaitForTesting;
std::function<void()> archiveOpenedForTesting;
std::function<void()> archiveWriteForTesting;
std::function<void(std::string_view file, std::string_view op)> archiveFileOpForTesting;

namespace
{

std::int64_t nowUnix()
{
    return static_cast<std::int64_t>(std::time(nullptr));
}

// One line of the archive's own history, appended as it commits. Called
// from both commit sites -- a full run and a kept partial one -- because
// a cancelled backup that someone chose to keep is a generation too, and
// leaving it out would make the log disagree with the archive.
void recordGeneration(BackupManifest &manifest, const BackupStickOutcome &outcome)
{
    GenerationRow generation;
    generation.createdAtUnix = manifest.createdAtUnix;
    generation.status = manifest.status;
    generation.added = outcome.added;
    generation.changed = outcome.changed;
    generation.removed = outcome.removed;
    generation.bytesRead = outcome.bytesRead;
    generation.userName = manifest.userName;
    manifest.generations.push_back(std::move(generation));
    if (manifest.generations.size() > MaxGenerationRows) {
        manifest.generations.erase(manifest.generations.begin(),
                                    manifest.generations.begin()
                                        + static_cast<std::ptrdiff_t>(manifest.generations.size() - MaxGenerationRows));
    }
}

std::string entryNameFor(const TreeEntry &entry)
{
    return entry.isDirectory ? entry.relativePath + "/" : entry.relativePath;
}


// Stops handing out bytes at `limit`, the way a stick with a bad
// cluster stops. Wraps rather than replaces the real source, so
// everything before the limit is the file's own bytes read the usual
// way -- a stand-in that generated its own data would prove the archive
// stores what the stand-in made up.
class LimitedSource : public EntrySource
{
public:
    LimitedSource(EntrySource &inner, std::optional<std::uint64_t> limit) : m_inner(inner), m_limit(limit) {}
    std::size_t read(std::span<std::byte> out) override
    {
        if (!m_limit) {
            return m_inner.read(out);
        }
        if (m_done >= *m_limit) {
            return 0;
        }
        const std::uint64_t room = *m_limit - m_done;
        if (out.size() > room) {
            out = out.first(static_cast<std::size_t>(room));
        }
        const std::size_t got = m_inner.read(out);
        m_done += got;
        return got;
    }

private:
    EntrySource &m_inner;
    std::optional<std::uint64_t> m_limit;
    std::uint64_t m_done = 0;
};

// The salvage log's text: every file this archive holds only part of,
// plus everything this run could not read at all, in plain words.
//
// Built from the MANIFEST rather than from this run's counters, so it
// describes the archive as it now is rather than as this run left it. A
// backup updated later by a healthy run still holds the entries an
// earlier salvage saved, and their rows are carried forward, so they
// belong in the log even though this run never touched them.
//
// The run's own warnings are appended because they say what is NOT in
// the archive at all -- a file whose open failed leaves no row behind to
// find later.
// `salvage`: the stick was read-only, or a file is here only in part. Else
// a backup of a healthy stick that could not read everything, which says
// only that, and what.
std::string salvageLogText(const BackupManifest &manifest, const std::vector<std::string> &warnings,
                           const std::optional<NotReadNote> &notRead, bool salvage)
{
    if (!salvage) {
        std::string out = "This backup could not read everything on the stick.\n";
        if (!warnings.empty()) {
            out += "\nWhat this run could not do:\n";
            for (const std::string &warning : warnings) {
                out += "  " + warning + "\n";
            }
        }
        out += "\nThe lines below list what is not in this backup as it was on the stick, for Seabass to read.\n\n";
        return out + serializeNotReadNote(*notRead);
    }
    std::string out = "This backup was taken off a stick that could not be read in full.\n"
                      "Some of the files below are here only in part, and some are not here at all.\n\n";
    std::size_t partial = 0;
    for (const ManifestRow &row : manifest.rows) {
        if (row.salvagedFromSize == 0) {
            continue;
        }
        ++partial;
        out += "PARTIAL  " + row.path + "\n";
        out += "         " + humanBytes(row.size) + " of " + humanBytes(row.salvagedFromSize) + " was readable\n";
    }
    if (partial == 0) {
        out += "No file in this backup is truncated.\n";
    }
    if (!warnings.empty()) {
        out += "\nWhat this run could not do:\n";
        for (const std::string &warning : warnings) {
            out += "  " + warning + "\n";
        }
    }
    out += "\nThe authoritative record is SEABASS-MANIFEST.tsv: each row's eighth\n"
           "field is the size the file had on the stick, where the archive holds\n"
           "less than that. This file is the readable companion to it.\n";
    if (notRead) {
        out += "\nThe lines below list what is not in this backup as it was on the stick, for Seabass to read.\n\n"
            + serializeNotReadNote(*notRead);
    }
    return out;
}

// Said by a look at the backup and by a run that is refused, on the Stick
// Backup and the Clone page alike.
constexpr const char *BackupInUse = "Something is writing to this backup right now (a backup, a restore or a compaction). "
                                    "Open this page again once that has finished.";

// Only by a lock file that is there: looking makes none.
bool isLocked(const fs::path &lockPath)
{
    std::error_code ec;
    try {
        if (fs::exists(lockPath, ec)) {
            infrastructure::backup::StickWriteLock probe(lockPath);
        }
    } catch (const infrastructure::backup::StickBusyError &) {
        return true;
    } catch (const std::exception &) {  // a folder nobody can write to: nor does anyone
    }
    return false;
}

// Every read and write of the archive or its journal passes through here,
// so one flag knows whether any of them failed for a read or write error:
// what a drive pulled from under the run looks like (#232). A full disk
// is not that. Nor is an archive that reads but does not verify, which
// throws ArchiveFormatError, not ArchiveIoError.
class WatchedArchiveFile final : public ArchiveFile
{
public:
    WatchedArchiveFile(std::unique_ptr<ArchiveFile> file, std::string_view name, std::shared_ptr<std::atomic<bool>> failed)
        : m_file(std::move(file)), m_name(name), m_failed(std::move(failed))
    {
    }

    std::uint64_t size() const override
    {
        return watch("size", [&] { return m_file->size(); });
    }
    void append(std::span<const std::byte> bytes) override
    {
        watch("append", [&] { m_file->append(bytes); });
    }
    void readAt(std::uint64_t offset, std::span<std::byte> out) const override
    {
        watch("readAt", [&] { m_file->readAt(offset, out); });
    }
    void truncate(std::uint64_t newSize) override
    {
        watch("truncate", [&] { m_file->truncate(newSize); });
    }
    void barrier() override
    {
        watch("barrier", [&] { m_file->barrier(); });
    }

    // Also for what stands in for a write in tests (archiveWriteForTesting).
    template<typename F>
    auto watch(std::string_view op, F &&f) const -> decltype(f())
    {
        return watched(m_name, op, m_failed, std::forward<F>(f));
    }

    template<typename F>
    static auto watched(std::string_view name, std::string_view op, const std::shared_ptr<std::atomic<bool>> &failed, F &&f)
        -> decltype(f())
    {
        try {
            if (archiveFileOpForTesting) {
                archiveFileOpForTesting(name, op);
            }
            return f();
        } catch (const ArchiveDiskFullError &) {
            throw;
        } catch (const ArchiveIoError &) {
            failed->store(true);
            throw;
        }
    }

private:
    std::unique_ptr<ArchiveFile> m_file;
    std::string_view m_name;
    std::shared_ptr<std::atomic<bool>> m_failed;
};

// The archive and its journal, opened and recovered, plus what the
// previous generation says. Owns the files: Zip64Reader keeps a pointer
// into `archive`.
struct OpenedArchive
{
    // Whether a read or write of either file failed: set by WatchedArchiveFile.
    std::shared_ptr<std::atomic<bool>> ioFailed = std::make_shared<std::atomic<bool>>(false);
    std::unique_ptr<WatchedArchiveFile> archive;
    std::unique_ptr<WatchedArchiveFile> journal;
    // The backup as it was before an update that did not finish, which is
    // what the next run rolls it back to. Before `reader`, which reads it.
    std::unique_ptr<SettledArchiveView> settled;
    bool existedBefore = false;
    std::optional<Zip64Reader> reader;
    std::optional<BackupManifest> manifest;
    std::unordered_map<std::string, const ManifestRow *> rowsByPath;
    std::unordered_map<std::string, const CentralEntry *> entriesByName;
    // A first backup kept whole with damaged entries (recoverOnOpen): their
    // names. Their rows are left out of `manifest`, so the stat diff takes
    // them for new and they are read from the stick again, not carried.
    std::vector<std::string> damagedEntries;
    std::string error;

    const ArchiveFile &readable() const { return settled ? static_cast<const ArchiveFile &>(*settled) : *archive; }

    std::unique_ptr<WatchedArchiveFile> watchedFile(const fs::path &path, std::string_view name, PosixArchiveFile::OpenMode mode) const
    {
        return WatchedArchiveFile::watched(name, "open", ioFailed, [&] {
            return std::make_unique<WatchedArchiveFile>(std::make_unique<PosixArchiveFile>(path, mode), name, ioFailed);
        });
    }

    // `recover`: apply a leftover journal, truncating the archive back to
    // its pre-update length, before reading. Only execute() does that.
    //
    // preview() and verify() pass false, because recovery is a write and
    // a running backup has a live journal by design -- a preview that
    // recovered would truncate an archive out from under the run that is
    // still appending to it. The same mistake on the restore side cost a
    // real 12 GB backup; see restore_stick_backup.cpp's Opened::open()
    // and tests/backup_archive_concurrent_reader_test.cpp. They read the
    // settled view instead, and the run that follows recovers properly.
    bool open(const BackupStickOptions &options, bool recover)
    {
        std::error_code ec;
        bool unfinished = false;
        // A first guess only, and one that cannot be trusted: entryHoldsBytes
        // answers true when it could not look, so this can try to open an
        // archive that is not there. It decides whether to open at all; the
        // authoritative answer is taken from the opened file below.
        existedBefore = infrastructure::entryHoldsBytes(options.archivePath);
        if (!recover && !existedBefore) {
            // Nothing to read yet (a first backup's preview, or verify of
            // an archive that is not there). Opening read-write here used
            // to create the file, and every preview of a stick that was
            // never backed up left an empty .zip in the backup folder.
            return true;
        }
        try {
            if (recover) {
                fs::create_directories(options.archivePath.parent_path(), ec);
                archive = watchedFile(options.archivePath, "archive", PosixArchiveFile::OpenMode::ReadWrite);
                journal = watchedFile(BackupStick::journalPathFor(options.archivePath), "journal",
                                      PosixArchiveFile::OpenMode::ReadWrite);
                // Read before the recovery, whose findings are lost if they cannot be added to the list.
                const auto listed = infrastructure::stick_backup::journal::readDamagedList(options.archivePath);
                if (!listed) {
                    // Taken as empty, the backup ended Complete and removed the list.
                    error = "Could not read the list of damaged files beside this backup ("
                            + pathToUtf8(infrastructure::stick_backup::journal::damagedListPathFor(options.archivePath))
                            + "), so the backup was not started. Check the drive the backup is on, then start the backup "
                              "again. If the drive is fine, give the backup another name to start a new one. This one stays.";
                    return false;
                }
                const RecoveryOutcome recovered = recoverOnOpen(*archive, *journal, false);
                // What an earlier run that did not finish mending left, and what this open found. Written down
                // again, since only a committed backup of those files settles it.
                damagedEntries = *listed;
                const std::size_t alreadyWritten = damagedEntries.size();
                for (const std::string &name : recovered.damagedEntries) {
                    if (std::find(damagedEntries.begin(), damagedEntries.end(), name) == damagedEntries.end()) {
                        damagedEntries.push_back(name);
                    }
                }
                if (damagedEntries.size() != alreadyWritten
                    && !infrastructure::stick_backup::journal::writeDamagedList(options.archivePath, damagedEntries)) {
                    // Without the list a mending run that stops leaves the next one knowing nothing.
                    error = "Could not write the list of damaged files beside this backup, so the backup was not started. "
                            "Check that the backup folder has free space and is not write-protected, then start the backup again.";
                    return false;
                }
            } else {
                // Reading only, so read-only: a backup that is write
                // protected (a reference copy, a read-only share) can
                // still be previewed against and verified.
                archive = watchedFile(options.archivePath, "archive", PosixArchiveFile::OpenMode::ReadOnly);
                if (archiveOpenedForTesting) {
                    archiveOpenedForTesting();
                }
                const fs::path journalPath = BackupStick::journalPathFor(options.archivePath);
                const auto opensFromItsEnd = [this] {
                    try {
                        return Zip64Reader::tryOpen(*archive).has_value();
                    } catch (const ArchiveIoError &) {
                        return false;  // Keep or Discard made it shorter since
                    }
                };
                if (fs::exists(journalPath, ec) && !opensFromItsEnd()) {
                    const JournalState state = journal::read(PosixArchiveFile(journalPath, PosixArchiveFile::OpenMode::ReadOnly));
                    unfinished = state.kind == JournalState::Kind::Valid;
                    if (unfinished && !options.archiveHeldByCaller && isLocked(journal::lockPathFor(options.archivePath))) {
                        error = BackupInUse;
                        return false;
                    }
                    if (!unfinished) {
                        // A run may have finished since: its end is past the
                        // size remembered from the first opening.
                        archive = watchedFile(options.archivePath, "archive", PosixArchiveFile::OpenMode::ReadOnly);
                    }
                    if (unfinished && state.record.preLength <= archive->size()) {
                        settled = std::make_unique<SettledArchiveView>(*archive, state.record.preLength);
                    }
                }
            }
        } catch (const std::exception &e) {
            error = std::string("could not open the backup archive: ") + e.what();
            return false;
        }
        // Set from the open file, not merely cleared by it. This line
        // only ever cleared the flag, so a transient failure of the
        // exists() above left existedBefore false for an archive that is
        // plainly there -- and firstBackup is !existedBefore, and
        // discard() on a first backup fs::remove()s the archive. That is
        // a pre-existing, possibly multi-gigabyte backup deleted by a
        // run that only meant to roll itself back.
        existedBefore = readable().size() > 0;
        if (!existedBefore) {
            damagedEntries.clear();  // a list left beside an archive that is not there is no one's
            return true;
        }
        // All three of these refusals leave the person stuck unless the
        // way out is named. Refusing is right -- an archive that cannot be
        // read is one that cannot be safely appended to, and appending
        // anyway would destroy whatever is still in there -- but "it is
        // broken" on its own reads as "you can never back this stick up
        // again". Deleting the archive from Manage Backups is the answer
        // to each, and that page handles unreadable ones specifically.
        // A write-protected one or a link is not deleted there, so that
        // advice gives way to what does help.
        const std::string deleteRefusal = refusalFor(options.archivePath, ArchiveAction::DeleteDamaged);
        const std::string wayOut = deleteRefusal.empty()
            ? ". Delete it from Manage Backups and back up again to start a fresh archive; "
              "this backup's contents cannot be recovered."
            : ". This backup's contents cannot be recovered. " + deleteRefusal;

        std::string openError;
        reader = Zip64Reader::tryOpen(readable(), &openError);
        if (!reader) {
            error = "the existing backup archive is unreadable: " + openError
                + (unfinished ? ". Back this stick up under another name in Full Stick Backup to start a new one." : wayOut);
            return false;
        }
        std::optional<std::size_t> manifestIndex = reader->findEntry(ManifestEntryName);
        if (!manifestIndex) {
            error = std::string("the existing backup archive has no manifest") + wayOut;
            return false;
        }
        std::string manifestError;
        BackupManifest parsed;
        switch (checkBackupManifest(*reader, *manifestIndex, parsed, manifestError)) {
        case ManifestOpen::Ok:
            manifest = std::move(parsed);
            break;
        case ManifestOpen::NewerVersion:
            // A newer Seabass's backup is not damaged: deleting it, which
            // the way out says, would throw a whole backup away.
            error = std::string(NewerSeabassBackupMessage);
            return false;
        case ManifestOpen::Damaged:
            error = std::string(DamagedManifestRefusal)
                    + " Back this stick up under another name in Full Stick Backup to start a new one.";
            return false;
        case ManifestOpen::Unreadable:
            error = "the existing backup archive's manifest is damaged: " + manifestError + wayOut;
            return false;
        }
        for (const CentralEntry &entry : reader->entries()) {
            entriesByName.emplace(entry.name, &entry);
        }
        if (!damagedEntries.empty()) {
            // A first backup is kept only for damage in its entries, with the manifest agreeing with them
            // (recoverOnOpen): their rows go, so the stat diff reads those files from the stick again, and a
            // database as a whole set (the capture takes the set whenever one of its rows is not carried).
            std::erase_if(manifest->rows, [&](const ManifestRow &row) {
                return std::find(damagedEntries.begin(), damagedEntries.end(), row.path) != damagedEntries.end();
            });
        }
        for (const ManifestRow &row : manifest->rows) {
            rowsByPath.emplace(row.path, &row);
        }
        return true;
    }
};

// The plan for one run: the stat diff, adjusted for SQLite database sets,
// which are captured or carried as a unit.
struct RunPlan
{
    TreeWalk walk;
    DiffResult diff;
    // Added + changed, minus DB-set members. First the new files that can
    // join the library as the backup has it without changing it, then the
    // rest, the catalogs last.
    std::vector<const TreeEntry *> filesToRead;
    std::size_t independentFiles = 0;  // how many of filesToRead come first
    std::vector<const TreeEntry *> independentDirectories;  // added, the same way
    std::vector<const TreeEntry *> directoriesToAdd;
    std::vector<const TreeEntry *> carried;          // unchanged, including carried DB sets
    std::vector<std::string> dbSetsToCapture;        // main-file relative paths
    std::set<std::string> dbSetMemberPaths;          // every member of every set to capture
    // In the backup, and where the walk could not look on the stick: kept
    // as they are, not taken for deleted.
    std::vector<const ManifestRow *> keptUnseen;
    // The earlier row of a stick path under another spelling, and back (#489):
    // a backup a Mac made before names were stored as the stick has them
    // holds every accented name decomposed. Only where it is the one row of
    // that composed spelling, and its own name is not on the stick.
    std::map<std::string, const ManifestRow *> earlierUnderOtherSpelling;
    std::map<std::string, std::string> stickPathOfRow;
    // The backup's row for a file or folder on the stick, or none.
    const ManifestRow *earlierRow(const OpenedArchive &opened, const std::string &stickPath) const
    {
        if (const auto row = opened.rowsByPath.find(stickPath); row != opened.rowsByPath.end()) {
            return row->second;
        }
        const auto other = earlierUnderOtherSpelling.find(stickPath);
        return other == earlierUnderOtherSpelling.end() ? nullptr : other->second;
    }
    // The stick's name for a row of the backup.
    const std::string &stickPath(const std::string &rowPath) const
    {
        const auto other = stickPathOfRow.find(rowPath);
        return other == stickPathOfRow.end() ? rowPath : other->second;
    }
    // Databases that stand without their -wal or -journal because a restore
    // stopped (#481), by main file. Not read: the backup keeps what it had
    // of them, a first backup none. Off a read-only stick, where nothing can
    // finish the restore, read all the same, or kept as the backup had them.
    struct WithoutLog
    {
        std::string log;       // the log's own name
        std::string leftover;  // what the restore left: the log moved aside, or the backup's log half written
        bool recordless = false;  // moved aside with no record of its database, so a restore may never put it back
        bool beingWritten = false;  // the restore was writing the backup's own log
        bool keptOld = false;  // the backup keeps its earlier copy of the set
        bool oldWhole = false;  // that copy is known to be whole
        bool inDoubt = false;  // kept aside by a restore that left the database as another program made it (#511)
    };
    std::map<std::string, WithoutLog> withoutLog;
    std::uint64_t bytesToRead = 0;
    bool cancelled = false;
    // The stick, or what its backup would be compared with, is not known.
    bool stickNotRead = false;
};

// The main database a file belongs to, by name alone.
std::optional<std::string> dbSetOf(const std::string &path)
{
    if (const auto main = engine::dbSetMainFile(seabass::pathFromUtf8(path))) {
        return pathToGenericUtf8(*main);
    }
    return std::nullopt;
}

// New on the stick, and no part of the library the backup already has: music,
// and the analysis of new tracks. Kept from an update that did not finish
// (PendingBackup::Impl::keepOldLibrary), where everything else waits for a
// run that does.
class IndependentFiles
{
public:
    explicit IndependentFiles(const DiffResult &diff, const OpenedArchive &opened) : m_opened(opened)
    {
        for (const std::string &path : diff.removed) {
            m_removed.insert(normalizedPathKey(path));
        }
        for (const TreeEntry *entry : diff.added) {
            m_added.insert(entry->relativePath);
        }
        // Folders alone do not count: an unfinished update keeps those of
        // all new tracks at once.
        for (const auto &[path, row] : opened.rowsByPath) {
            if (row->kind == ManifestRow::Kind::File && path.starts_with("PIONEER/USBANLZ/")) {
                m_analysed.insert(path.substr(0, path.rfind('/')));  // path-ok: a file path on the stick
            }
        }
    }
    bool operator()(const TreeEntry &entry) const
    {
        const std::string &path = entry.relativePath;
        if (m_added.count(path) == 0 || path.starts_with("PIONEER/rekordbox/") || path.starts_with("Seabass/")
            || dbSetOf(path)) {
            return false;
        }
        // Renamed in upper and lower case, or in how an accent is stored: the
        // old name stays for now, and a restore to FAT cannot have both. Nor
        // below such a folder, or below one that was a file.
        if (m_removed.count(normalizedPathKey(path)) != 0) {
            return false;
        }
        for (std::size_t slash = path.find('/'); slash != std::string::npos; slash = path.find('/', slash + 1)) {  // path-ok: a file path on the stick
            const std::string parent = path.substr(0, slash);
            const auto old = m_opened.rowsByPath.find(parent);
            if (m_removed.count(normalizedPathKey(parent)) != 0
                || (old != m_opened.rowsByPath.end() && old->second->kind == ManifestRow::Kind::File)) {
                return false;
            }
        }
        // The files of one track's analysis belong together.
        return !path.starts_with("PIONEER/USBANLZ/") || m_analysed.count(path.substr(0, path.rfind('/'))) == 0;  // path-ok: a file path on the stick
    }

private:
    const OpenedArchive &m_opened;
    std::set<std::string> m_removed;
    std::set<std::string> m_added;
    std::set<std::string> m_analysed;
};

RunPlan planRun(const BackupStickOptions &options, const OpenedArchive &opened)
{
    RunPlan plan;
    plan.walk = walkStickTree(options.stickRoot, options.cancel);
    if (plan.walk.cancelled) {
        plan.cancelled = true;
        return plan;
    }
    // A first backup takes what there is: no file can be lost from it.
    if (!plan.walk.rootError.empty() || (plan.walk.rootListedInPart && opened.manifest)) {
        plan.stickNotRead = true;
        return plan;
    }
    plan.diff = diffTreeAgainstManifest(plan.walk, opened.manifest ? &*opened.manifest : nullptr);
    if (opened.manifest) {
        std::set<std::string_view> walked;
        for (const TreeEntry &entry : plan.walk.entries) {
            walked.insert(entry.relativePath);
        }
        std::map<std::string, std::vector<const ManifestRow *>> rowsByComposed;
        for (const ManifestRow &row : opened.manifest->rows) {
            if (walked.count(row.path) == 0
                && std::any_of(row.path.begin(), row.path.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; })) {
                rowsByComposed[composedPathSpelling(row.path)].push_back(&row);
            }
        }
        std::map<const ManifestRow *, int> claimed;
        for (const TreeEntry &entry : plan.walk.entries) {
            if (rowsByComposed.empty() || opened.rowsByPath.count(entry.relativePath) != 0) {
                continue;
            }
            const auto rows = rowsByComposed.find(composedPathSpelling(entry.relativePath));
            if (rows != rowsByComposed.end() && rows->second.size() == 1
                && (rows->second.front()->kind == ManifestRow::Kind::Directory) == entry.isDirectory) {
                plan.earlierUnderOtherSpelling.emplace(entry.relativePath, rows->second.front());
                ++claimed[rows->second.front()];
            }
        }
        std::erase_if(plan.earlierUnderOtherSpelling, [&claimed](const auto &entry) { return claimed[entry.second] > 1; });
        for (const auto &[path, row] : plan.earlierUnderOtherSpelling) {
            plan.stickPathOfRow.emplace(row->path, path);
        }
    }

    // A database and its -wal and -journal are kept together or not at
    // all: an old log beside a new main file, or the other way round, is a
    // damaged database.
    std::set<std::string> keptDbSetMembers;
    // A restore that stopped can leave a database without its log (#481):
    // moved aside under a name SQLite never opens, or the backup's own log
    // half written under a temporary name, after the restored database was
    // put in place. Taken as it stands, the database lacks the log's
    // changes, and a -journal moved aside may leave it half written; the
    // only whole copy may be the one being restored. So the set is not
    // read: the backup keeps what it had, and says how to finish the
    // restore. Only a whole record naming a main file of another size or
    // content says the aside is the old log of a database the restore
    // already replaced; an aside that is empty holds nothing.
    const bool earlierComplete = opened.manifest && opened.manifest->status == BackupStatus::Complete;
    const std::optional<NotReadNote> earlierNote =
        opened.manifest && opened.reader && !earlierComplete ? notReadNoteOf(*opened.reader, *opened.manifest) : std::nullopt;
    for (const std::string &leftover : plan.walk.restoreLeftovers) {
        const std::size_t slash = leftover.rfind('/');  // path-ok: a file path
        std::string side;
        bool beingWritten = false;
        if (engine::endsWith(leftover, RestoreTempSuffix)) {
            side = leftover.substr(0, leftover.size() - RestoreTempSuffix.size());
            beingWritten = true;
        } else {
            const std::size_t at = leftover.rfind(RestoreAsideSuffix);
            if (at == std::string::npos || (slash != std::string::npos && at < slash)) {
                continue;
            }
            const std::string_view rest = std::string_view(leftover).substr(at + RestoreAsideSuffix.size());
            if (!rest.empty() && rest != RestoreSecondAsideSuffix.substr(RestoreAsideSuffix.size())) {
                continue;  // a record, or a name no restore makes
            }
            side = leftover.substr(0, at);
        }
        const std::optional<std::string> mainDb = dbSetOf(side);
        if (!mainDb || *mainDb == side || plan.withoutLog.count(*mainDb) != 0) {
            continue;  // not a -wal or -journal: the main file's own temporary file leaves the old set whole
        }
        const fs::path main = options.stickRoot / seabass::pathFromUtf8(*mainDb);
        const fs::path left = options.stickRoot / seabass::pathFromUtf8(leftover);
        std::error_code ec;
        if (!fs::is_regular_file(main, ec)) {
            continue;
        }
        bool recordless = false;
        if (!beingWritten) {
            const std::uintmax_t size = fs::file_size(left, ec);
            if (!ec && size == 0) {
                continue;
            }
            if (asideRecordNamesAnotherFile(main, left)) {
                continue;
            }
            recordless = !fs::exists(fs::symlink_status(asideRecordPath(left), ec));
        }
        RunPlan::WithoutLog set{side, leftover, recordless, beingWritten, false};
        set.inDoubt = !beingWritten && asideKeptInDoubt(left);
        // Off a read-only stick a restore cannot be finished: the database
        // is read as it stands, unless the backup has a copy of the set.
        set.keptOld = plan.earlierRow(opened, *mainDb) != nullptr;
        if (set.keptOld) {
            // Known whole only when the earlier backup was complete or its
            // note did not name the set, and holds no part of it (R3).
            const std::array<std::string, 3> members{*mainDb, *mainDb + "-wal", *mainDb + "-journal"};
            const bool noPart = std::none_of(members.begin(), members.end(), [&](const std::string &member) {
                const ManifestRow *row = plan.earlierRow(opened, member);
                return row != nullptr && row->salvagedFromSize != 0;
            });
            const bool notNamed = earlierNote && std::none_of(members.begin(), members.end(), [&](const std::string &member) {
                const ManifestRow *row = plan.earlierRow(opened, member);
                return earlierNote->names(row != nullptr ? row->path : member);
            });
            set.oldWhole = noPart && (earlierComplete || notNamed);
        }
        if (!options.sourceReadOnly || set.keptOld) {
            keptDbSetMembers.insert({*mainDb, *mainDb + "-wal", *mainDb + "-journal"});
        }
        plan.withoutLog.emplace(*mainDb, std::move(set));
    }
    std::map<std::string_view, bool> seenIsDirectory;
    if (!plan.walk.unreadable.empty()) {
        for (const TreeEntry &entry : plan.walk.entries) {
            seenIsDirectory.emplace(entry.relativePath, entry.isDirectory);
        }
    }
    // Not seen, rather than gone. A path that was seen as the other kind,
    // or is below one that is a file now, is gone. Seen under another
    // spelling too (#489).
    const auto unseen = [&plan, &seenIsDirectory](const std::string &path) {
        if (!plan.walk.couldNotLookAt(path) || seenIsDirectory.count(plan.stickPath(path)) != 0) {
            return false;
        }
        for (std::size_t slash = path.find('/'); slash != std::string::npos; slash = path.find('/', slash + 1)) {  // path-ok: a file path on the stick
            const auto parent = seenIsDirectory.find(plan.stickPath(path.substr(0, slash)));
            if (parent != seenIsDirectory.end() && !parent->second) {
                return false;
            }
        }
        return true;
    };
    for (const std::string &path : plan.diff.removed) {
        if (!unseen(path)) {
            continue;
        }
        std::string mainDb = path;
        for (const std::string_view suffix : {std::string_view("-wal"), std::string_view("-journal")}) {
            if (engine::endsWith(path, suffix)) {
                mainDb.resize(path.size() - suffix.size());
            }
        }
        if (engine::isSqliteDatabaseFile(mainDb)) {
            keptDbSetMembers.insert({mainDb, mainDb + "-wal", mainDb + "-journal"});
        }
    }
    // An update keeps a set whole, too, when the walk could not look at one
    // of its members: the database alone would lack its log's changes, a
    // log alone would be applied to another database. A first backup
    // leaves such a set out (leaveOutLogsAlone).
    if (opened.manifest && !plan.walk.unreadable.empty()) {
        std::set<std::string> mains;
        for (const TreeEntry &entry : plan.walk.entries) {
            if (const std::optional<std::string> set = entry.isDirectory ? std::nullopt : dbSetOf(entry.relativePath)) {
                mains.insert(*set);
            }
        }
        for (const auto &[path, row] : opened.rowsByPath) {
            if (const std::optional<std::string> set = row->kind == ManifestRow::Kind::File ? dbSetOf(plan.stickPath(path)) : std::nullopt) {
                mains.insert(*set);
            }
        }
        for (const std::string &mainDb : mains) {
            // Off a read-only stick a database is read without its log,
            // better than nothing, but a log never without its database.
            if ((unseen(mainDb) || unseen(mainDb + "-wal") || unseen(mainDb + "-journal"))
                && (!options.sourceReadOnly || plan.earlierRow(opened, mainDb) != nullptr || unseen(mainDb))) {
                keptDbSetMembers.insert({mainDb, mainDb + "-wal", mainDb + "-journal"});
            }
        }
    }
    const auto keptUnseen = [&plan, &unseen, &keptDbSetMembers](const std::string &path) {
        return unseen(path) || keptDbSetMembers.count(plan.stickPath(path)) != 0;
    };
    for (const std::string &path : plan.diff.removed) {
        if (keptUnseen(path)) {
            plan.keptUnseen.push_back(opened.rowsByPath.at(path));
        }
    }
    std::erase_if(plan.diff.removed, keptUnseen);
    for (std::vector<const TreeEntry *> *group : {&plan.diff.unchanged, &plan.diff.added, &plan.diff.changed}) {
        std::erase_if(*group, [&](const TreeEntry *entry) {
            if (keptDbSetMembers.count(entry->relativePath) == 0) {
                return false;
            }
            // A row under another spelling is in diff.removed, and kept there.
            if (const auto row = opened.rowsByPath.find(entry->relativePath); row != opened.rowsByPath.end()) {
                plan.keptUnseen.push_back(row->second);
            }
            return true;
        });
    }

    // Classify every SQLite database set: carried only when the header
    // fingerprint and every member's stat are unchanged, otherwise the
    // whole set is re-read together.
    std::set<std::string> unchangedPaths;
    for (const TreeEntry *entry : plan.diff.unchanged) {
        unchangedPaths.insert(entry->relativePath);
    }
    std::set<std::string> removedPaths(plan.diff.removed.begin(), plan.diff.removed.end());
    for (const TreeEntry &entry : plan.walk.entries) {
        if (entry.isDirectory || !engine::isSqliteDatabaseFile(entry.relativePath)
            || keptDbSetMembers.count(entry.relativePath) != 0) {
            continue;
        }
        fs::path mainDb = options.stickRoot / seabass::pathFromUtf8(entry.relativePath);
        std::optional<DbSetFingerprint> fingerprint = fingerprintDbSet(mainDb);
        if (!fingerprint) {
            if (unchangedPaths.count(entry.relativePath) != 0 || !dbSetSidecarRefused(mainDb)) {
                // Not SQLite after all: an ordinary file. Or a database
                // nothing can be said about just now whose main file is
                // as the last backup has it: that copy is carried, as
                // it always was, and a later run looks again.
                continue;
            }
            // A database all the same, with a -wal or -journal that is
            // refused just now: on Windows, a journal a commit has
            // deleted while somebody else still has it open. Its main
            // file is new or has changed, and called an ordinary file
            // it was read alone, with nothing read twice and nothing to
            // notice a writer, and stored as if it were whole. It is a
            // set to capture, and the capture lists it again when it
            // gets there. Both sidecar names are its members, so
            // neither is copied as a file of its own.
            plan.dbSetsToCapture.push_back(entry.relativePath);
            plan.dbSetMemberPaths.insert(entry.relativePath);
            plan.dbSetMemberPaths.insert(entry.relativePath + "-wal");
            plan.dbSetMemberPaths.insert(entry.relativePath + "-journal");
            continue;
        }
        std::vector<std::string> members;
        for (const fs::path &member : dbSetMembers(mainDb)) {
            members.push_back(entry.relativePath + pathToGenericUtf8(member.filename()).substr(pathToGenericUtf8(mainDb.filename()).size()));
        }
        bool carried = true;
        auto row = opened.rowsByPath.find(entry.relativePath);
        if (row == opened.rowsByPath.end() || row->second->extra != fingerprint->toHex()) {
            carried = false;
        }
        // A main file whose row the archive rewrote (a vacuum) carries the
        // stick-side stat and was compared against it by the diff; its
        // sidecar rows were dropped with the sidecar entries, so they have
        // no stat of their own to be unchanged by -- the fingerprint above
        // covers them (the WAL's size and salts are in it).
        const bool mainRewritten = row != opened.rowsByPath.end() && row->second->stickSize != 0;
        for (const std::string &member : members) {
            if (!mainRewritten || member == entry.relativePath) {
                if (unchangedPaths.count(member) == 0) {
                    carried = false;
                }
            }
        }
        for (const char *suffix : {"-wal", "-journal"}) {
            if (removedPaths.count(entry.relativePath + suffix) != 0) {
                carried = false;
            }
        }
        if (!carried) {
            plan.dbSetsToCapture.push_back(entry.relativePath);
            plan.dbSetMemberPaths.insert(members.begin(), members.end());
        }
    }

    for (const TreeEntry *entry : plan.diff.unchanged) {
        if (plan.dbSetMemberPaths.count(entry->relativePath) == 0) {
            plan.carried.push_back(entry);
        }
    }
    for (const std::vector<const TreeEntry *> *group : {&plan.diff.added, &plan.diff.changed}) {
        for (const TreeEntry *entry : *group) {
            if (entry->isDirectory) {
                plan.directoriesToAdd.push_back(entry);
            } else if (plan.dbSetMemberPaths.count(entry->relativePath) == 0) {
                plan.filesToRead.push_back(entry);
            }
        }
    }
    auto byPath = [](const TreeEntry *a, const TreeEntry *b) { return a->relativePath < b->relativePath; };
    const IndependentFiles independent(plan.diff, opened);
    std::map<const TreeEntry *, int> rank;
    for (const TreeEntry *file : plan.filesToRead) {
        rank[file] = independent(*file)                                ? 0
            : file->relativePath.starts_with("PIONEER/rekordbox/")     ? 3
            : file->relativePath.starts_with("PIONEER/USBANLZ/")       ? 2
                                                                       : 1;
        plan.independentFiles += rank[file] == 0 ? 1 : 0;
    }
    std::sort(plan.filesToRead.begin(), plan.filesToRead.end(), [&rank, &byPath](const TreeEntry *a, const TreeEntry *b) {
        const int rankA = rank.at(a);
        const int rankB = rank.at(b);
        return rankA != rankB ? rankA < rankB : byPath(a, b);
    });
    std::sort(plan.directoriesToAdd.begin(), plan.directoriesToAdd.end(), byPath);
    const auto rest = std::stable_partition(plan.directoriesToAdd.begin(), plan.directoriesToAdd.end(),
                                            [&independent](const TreeEntry *dir) { return independent(*dir); });
    plan.independentDirectories.assign(plan.directoriesToAdd.begin(), rest);
    plan.directoriesToAdd.erase(plan.directoriesToAdd.begin(), rest);

    for (const TreeEntry *entry : plan.filesToRead) {
        plan.bytesToRead += entry->size;
    }
    for (const TreeEntry &entry : plan.walk.entries) {
        if (plan.dbSetMemberPaths.count(entry.relativePath) != 0) {
            plan.bytesToRead += entry.size;
        }
    }
    return plan;
}

std::uint64_t freeBytesAt(const fs::path &archivePath)
{
    // The backup folder need not exist yet: the first backup creates it,
    // and a preview no longer does. Ask the nearest folder that exists --
    // the volume the backup will land on.
    std::error_code ec;
    fs::path folder = archivePath.parent_path();
    while (!folder.empty() && !fs::exists(folder, ec)) {
        const fs::path up = folder.parent_path();
        if (up == folder) {
            break;
        }
        folder = up;
    }
    fs::space_info info = storageprobe::diskSpace(folder, ec);
    return ec ? 0 : info.available;
}

ManifestRow rowForEntry(const TreeEntry &entry, const ArchiveUpdater::AppendedEntry *appended)
{
    ManifestRow row;
    row.kind = entry.isDirectory ? ManifestRow::Kind::Directory : ManifestRow::Kind::File;
    row.path = entry.relativePath;
    row.mtimeUnix = entry.mtimeUnix;
    if (appended != nullptr) {
        row.size = appended->entry.size;
        row.sha256 = appended->sha256;
        row.crc32 = appended->entry.crc32;
    }
    return row;
}

// One failed read of the identifier is not a stick that went: with the root
// still readable it is asked again, three times, two seconds apart. Another
// stick never matches. False as well when cancelled meanwhile.
bool stickStillThere(const BackupStickOptions &options)
{
    std::error_code ec;
    for (int retriesLeft = 3; stickRootReadable(options.stickRoot, ec); --retriesLeft) {
        if (!options.stickStillThere || options.stickStillThere()) {
            return true;
        }
        for (int slept = 0; slept < 20; ++slept) {
            if (retriesLeft == 0 || options.cancel.cancelled()) {
                return false;
            }
            if (stickWaitForTesting) {
                stickWaitForTesting();
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    }
    return false;
}

constexpr const char *StickNotRead = "The stick could not be read, so the backup was not changed.";

// How much of a backup, in bytes, must be on the stick at the same path and
// size for the files to say it is this stick's.
constexpr double SameFilesShare = 0.9;

bool hasOwnIdentifier(const std::string &identifier, const std::string &label)
{
    return !identifier.empty() && !infrastructure::system::isFallbackStickIdentifier(identifier, label);
}

// Whether the libraries are the same collection, as the advice decides it
// (advise_stick_backup.cpp): also when the cues differ. nullopt: there is
// no stored fingerprint, the library cannot be read now, or it is too small
// to tell.
std::optional<bool> librariesDecide(const BackupStickOptions &options, const BackupManifest &manifest)
{
    const std::optional<domain::LibraryFingerprint> stored = domain::LibraryFingerprint::parse(manifest.libraryFingerprint);
    const auto &read = options.readLibraryIdentity ? options.readLibraryIdentity : options.readLibraryFingerprint;
    if (!stored || !read) {
        return std::nullopt;
    }
    std::string text;
    try {
        text = read();
    } catch (const std::exception &) {
        return std::nullopt;
    }
    const std::optional<domain::LibraryFingerprint> live = domain::LibraryFingerprint::parse(text);
    if (!live) {
        return std::nullopt;
    }
    const auto verdict = domain::compareFingerprints(*live, *stored).verdict;
    if (verdict == domain::FingerprintSimilarity::Verdict::Unknown) {
        return std::nullopt;
    }
    return domain::isSameCollection(verdict);
}

// By bytes, so the music counts and the small files every stick has do not.
bool sameFilesOnStick(const BackupStickOptions &options, const BackupManifest &manifest)
{
    std::uint64_t stored = 0;
    std::uint64_t onStick = 0;
    for (const ManifestRow &row : manifest.rows) {
        if (row.kind != ManifestRow::Kind::File) {
            continue;
        }
        if (options.cancel.cancelled()) {
            return false;
        }
        stored += row.size;
        std::error_code ec;
        const std::uint64_t size = fs::file_size(options.stickRoot / pathFromUtf8(row.path), ec);
        if (!ec && size == row.size) {
            onStick += size;
        }
    }
    return stored > 0 && static_cast<double>(onStick) >= SameFilesShare * static_cast<double>(stored);
}

// The identifiers first, then the libraries, then, for a backup that has
// this stick's label and size, the files. Not for a whole backup with the
// plain name and no stored fingerprint: that one gets a "(2)" beside it. A
// first backup that was stopped and kept has none yet, and goes on. Unsure
// is another stick's: wrongly saying "another" costs one more backup, wrongly saying
// "same" drops another stick's files (#243).
//
// A backup without an identifier that records another label (exact compare)
// is another stick's as well, where the files would otherwise call it this
// stick's: on a case-insensitive backup folder, a stick labelled "MAIN" opens
// the "Main.zip" of a stick labelled "Main" (#330). The same label, or one
// not known on either side, says nothing.
bool belongsToAnotherStick(const BackupStickOptions &options, const BackupManifest &manifest)
{
    if (const auto same = identifiersDecide(options, manifest.stickIdentifier, manifest.stickLabel)) {
        return !*same;
    }
    if (const auto same = librariesDecide(options, manifest)) {
        return !*same;
    }
    const std::string &stored = manifest.stickIdentifier;
    if (stored.empty() && !manifest.stickLabel.empty() && !options.stickLabel.empty() && manifest.stickLabel != options.stickLabel
        && !infrastructure::media::recordedLabelMayBe(manifest.stickLabel, options.stickLabel)) {
        return true;
    }
    const bool agree = stored.empty() ? options.laterName && options.stickIdentifier.empty()
                                      : stored == options.stickIdentifier || stored == options.legacyStickIdentifier;
    const bool whole = manifest.status == BackupStatus::Complete || manifest.wholeLibraryFrom().has_value();
    const bool filesMaySpeak = options.laterName || !manifest.libraryFingerprint.empty() || !whole;
    return !agree || !filesMaySpeak || !sameFilesOnStick(options, manifest);
}

std::string anotherSticksMessage(const BackupStickOptions &options, const BackupManifest &manifest)
{
    const bool certain = identifiersDecide(options, manifest.stickIdentifier, manifest.stickLabel).has_value();
    return pathToUtf8(options.archivePath.filename())
        + (certain ? " is the backup of another stick (" + manifest.stickLabel + ")"
                   : std::string(" may be the backup of another stick"))
        + ", so it was not updated.";
}

}  // namespace

std::string namedPlaces(const std::vector<std::string> &places)
{
    if (places.empty()) {
        return {};
    }
    return places.front() + (places.size() == 1 ? std::string() : " and " + std::to_string(places.size() - 1) + " more");
}

std::string notReadHeadline(const BackupStickOutcome &outcome)
{
    // Off a read-only stick, what became of a database a stopped restore
    // left is said too, after what else could not be read.
    const std::string readOnlyNote =
        outcome.unfinishedRestoreReadOnly.empty() ? std::string() : " " + outcome.unfinishedRestoreReadOnly;
    if (outcome.keptOld > 0) {
        return "Some files could not be read this time. The rest is backed up, and the copies of those files from the "
               "last backup are kept."
            + readOnlyNote;
    }
    if (outcome.partOfStickNotRead && outcome.onlyNamesNotRead) {
        return "This Mac cannot read some names on the stick (" + namedPlaces(outcome.placesNotRead)
            + "). The rest is backed up"
            + (outcome.keptUnseen > 0 ? ", and the copies the backup already had of them are kept." : ".")
            + " Make the backup on a Windows or Linux computer, or rename them there, then run Library Health if a "
              "library lists them."
            + readOnlyNote;
    }
    if (outcome.partOfStickNotRead) {
        const std::string places = namedPlaces(outcome.placesNotRead);
        return "Part of the stick could not be read" + (places.empty() ? std::string() : " (" + places + ")")
            + (outcome.keptUnseen > 0 ? ". The rest is backed up, and what the backup already had from that part is kept."
                                      : ". The rest is backed up.")
            + " Check the stick, then back up again." + readOnlyNote;
    }
    return readOnlyNote.empty() ? std::string() : readOnlyNote.substr(1);
}

// ---- PendingBackup ----

struct PendingBackup::Impl
{
    BackupStickOptions options;
    // Held from just before OpenedArchive::open() until keep()/discard()
    // actually runs -- which, for a cancelled-and-pending backup, can be
    // much later than execute() returning. Keeps a restore, a clone or
    // another backup from opening this same archive for writing while
    // this one is still in flight or awaiting a decision.
    std::unique_ptr<infrastructure::backup::StickWriteLock> lock;
    OpenedArchive opened;
    std::unique_ptr<ArchiveUpdater> updater;
    BackupManifest manifest;  // rows for carried + completed entries
    BackupStickOutcome partial;  // counts so far
    bool firstBackup = false;
    bool decided = false;
    // What the walk found on the stick, by the name it stores.
    std::set<std::string> walked;

    // Whether the backup this run updates had its names as the stick
    // stores them (namesAreAsStored()).
    bool earlierAsStored = false;

    // The comment the archive ends with: the mark that its names are as the
    // stick stores them (#489). Rows of a backup whose names were as stored
    // stay so. Of another, unless a row keeps a decomposed name this run
    // did not find on the stick by that very name. Such a row may be one a
    // Mac before #489 backed up, and a restore then judges it itself.
    std::string_view endComment() const
    {
        if (earlierAsStored) {
            return infrastructure::stick_backup::NamesAsStoredMark;
        }
        for (const ManifestRow &row : manifest.rows) {
            if (composedPathSpelling(row.path) != row.path && walked.count(row.path) == 0) {
                return {};
            }
        }
        return infrastructure::stick_backup::NamesAsStoredMark;
    }

    // After a failed write: what the run added goes at once, or it would
    // fill the disk until the next run.
    BackupStickOutcome rollBack(const std::exception &e)
    {
        BackupStickOutcome outcome;
        const bool diskFull = dynamic_cast<const ArchiveDiskFullError *>(&e) != nullptr;
        outcome.message = diskFull
            ? std::string("The disk with the backups is full, so ")
                + (firstBackup ? "no backup was made" : "the backup was not changed") + ". Free up some space and try again."
            : std::string("The backup could not be written, so ") + (firstBackup ? "no backup was made: " : "it was not changed: ")
                + e.what();
        try {
            updater->abort();
            if (firstBackup) {
                removeFirstBackup();
            }
        } catch (const std::exception &) {
            // The journal stays: the next open rolls back, or keeps a first backup that still opens and reads its damaged entries again.
        }
        return outcome;
    }

    // Where the update stood after the last new file that can join the old
    // library without changing it.
    ArchiveUpdater::Mark keepMark;
    std::size_t keepRows = 0;
    std::size_t keepFiles = 0;
    std::size_t keepAdded = 0;  // folders included

    bool hadWholeLibrary() const
    {
        return opened.manifest && (opened.manifest->status == BackupStatus::Complete || opened.manifest->wholeLibraryFrom());
    }

    // For an update that did not finish: every file the backup had stays as
    // it was, and only those new ones are added. A changed file waits for a
    // run that does finish, so export.pdb always fits its analysis files.
    // False when there is nothing new to keep. A first backup keeps all it has.
    bool keepOldLibrary(BackupStickOutcome &outcome)
    {
        if (!opened.manifest) {
            leaveOutLogsAlone(outcome);
            return true;
        }
        if (keepFiles == 0) {
            return false;
        }
        manifest.rows.resize(keepRows);
        std::set<std::string> have;
        for (const ManifestRow &row : manifest.rows) {
            have.insert(row.path);
        }
        std::vector<CentralEntry> old;
        for (const ManifestRow &row : opened.manifest->rows) {
            if (have.count(row.path) == 0) {
                old.push_back(*opened.entriesByName.at(row.kind == ManifestRow::Kind::Directory ? row.path + "/" : row.path));
                manifest.rows.push_back(row);
            }
        }
        updater->returnTo(keepMark, old);
        outcome.added = keepAdded;
        outcome.changed = 0;
        outcome.removed = 0;
        outcome.carried = opened.manifest->rows.size();
        return true;
    }

    // For a first backup: a log whose database was not read is left out,
    // also when the walk could not look at the database: it may be there.
    // Restored onto a stick that has the database, it would be applied to it.
    // And a database whose -wal or -journal is on the stick and was not read
    // goes with it: restored alone it would lack the changes its log had.
    // Off a damaged stick what was read is better than nothing, so the
    // database stays, and the result says so. An update keeps the two
    // together anyway (keepOldCopies).
    std::set<std::string> databasesOnStick;
    std::set<std::string> logsOnStick;
    TreeWalk notLookedAt;  // only `unreadable`: the places the walk could not look at
    void leaveOutLogsAlone(BackupStickOutcome &outcome)
    {
        std::set<std::string> have;
        for (const ManifestRow &row : manifest.rows) {
            have.insert(row.path);
        }
        std::set<std::string> withoutLog;
        for (const ManifestRow &row : manifest.rows) {
            if (row.kind != ManifestRow::Kind::File || dbSetOf(row.path) != row.path) {
                continue;
            }
            for (const char *suffix : {"-wal", "-journal"}) {
                const std::string log = row.path + suffix;
                if (have.count(log) != 0 || (logsOnStick.count(log) == 0 && !notLookedAt.couldNotLookAt(log))) {
                    continue;
                }
                // Listed, it is there; in a folder listed only in part,
                // nobody knows.
                const bool seen = logsOnStick.count(log) != 0
                    || std::find(notLookedAt.unreadable.begin(), notLookedAt.unreadable.end(), log) != notLookedAt.unreadable.end();
                if (options.sourceReadOnly) {
                    outcome.warnings.push_back(row.path + (seen ? ": kept without its " + std::string(suffix) + ", which was not read"
                                                                : ": kept, though Seabass could not see whether it has a "
                                                                      + std::string(suffix))
                                               + ", so its latest changes may be missing");
                } else if (withoutLog.insert(row.path).second) {
                    outcome.warnings.push_back(row.path + (seen ? ": left out, because its " + std::string(suffix) + " was not read"
                                                                : ": left out, because Seabass could not see whether it has a "
                                                                      + std::string(suffix)));
                }
            }
        }
        std::set<std::string> forgotten;
        std::erase_if(manifest.rows, [&](const ManifestRow &row) {
            const std::optional<std::string> set = dbSetOf(row.path);
            return row.kind == ManifestRow::Kind::File && set
                && ((have.count(*set) == 0 && (databasesOnStick.count(*set) != 0 || notLookedAt.couldNotLookAt(*set)))
                    || withoutLog.count(*set) != 0)
                && forgotten.insert(row.path).second;
        });
        updater->forgetEntries(forgotten);
        std::erase_if(outcome.salvaged, [&forgotten](const SalvagedFile &file) { return forgotten.count(file.path) != 0; });
    }

    void keepOldCopies(const RunPlan &plan, BackupStickOutcome &outcome, bool damagedStick)
    {
        std::map<std::string, std::uint64_t> have;  // salvagedFromSize
        for (const ManifestRow &row : manifest.rows) {
            have.emplace(row.path, row.salvagedFromSize);
        }
        const std::set<std::string> captured(plan.dbSetsToCapture.begin(), plan.dbSetsToCapture.end());
        const auto oldWhole = [this, &plan](const std::string &path) {
            const ManifestRow *row = plan.earlierRow(opened, path);
            return row != nullptr && row->kind == ManifestRow::Kind::File && row->salvagedFromSize == 0;
        };
        std::set<std::string> again;       // ordinary files
        std::set<std::string> failedSets;  // by main file
        for (const std::string &mainDb : captured) {
            if (have.count(mainDb) == 0) {
                failedSets.insert(mainDb);
            }
        }
        for (const std::vector<const TreeEntry *> *group : {&plan.diff.added, &plan.diff.changed}) {
            for (const TreeEntry *entry : *group) {
                if (entry->isDirectory) {
                    continue;
                }
                const auto read = have.find(entry->relativePath);
                const std::optional<std::string> set = dbSetOf(entry->relativePath);
                if (!set) {
                    if (read == have.end()) {
                        again.insert(entry->relativePath);
                    }
                } else if (captured.count(*set) == 0
                           && (read == have.end() || (read->second != 0 && oldWhole(*set)))) {
                    failedSets.insert(*set);
                }
            }
        }
        if (damagedStick) {
            // What was read of it is better than nothing, or than another part.
            std::erase_if(failedSets, [&](const std::string &set) { return have.count(set) != 0 && !oldWhole(set); });
        }
        if (again.empty() && failedSets.empty()) {
            return;
        }

        std::set<std::string> carried;
        for (const TreeEntry *entry : plan.carried) {
            carried.insert(entry->relativePath);
        }
        for (const ManifestRow *row : plan.keptUnseen) {
            carried.insert(row->path);
        }
        const auto ofFailedSet = [&](const std::string &path) {
            const std::optional<std::string> set = dbSetOf(plan.stickPath(path));
            return set && failedSets.count(*set) != 0 && carried.count(path) == 0;
        };
        // The earlier rows of the files read again, under the backup's name.
        std::set<std::string> againRows;
        for (const std::string &path : again) {
            if (const ManifestRow *row = plan.earlierRow(opened, path)) {
                againRows.insert(row->path);
            }
        }
        std::set<std::string> forgotten;
        std::erase_if(manifest.rows, [&](const ManifestRow &row) {
            return row.kind == ManifestRow::Kind::File && ofFailedSet(row.path) && forgotten.insert(row.path).second;
        });
        updater->forgetEntries(forgotten);
        std::erase_if(outcome.salvaged, [&forgotten](const SalvagedFile &file) { return forgotten.count(file.path) != 0; });

        std::vector<CentralEntry> old;
        for (const ManifestRow &row : opened.manifest->rows) {
            if (row.kind == ManifestRow::Kind::File && (againRows.count(row.path) != 0 || ofFailedSet(row.path))) {
                old.push_back(*opened.entriesByName.at(row.path));
                manifest.rows.push_back(row);
                outcome.keptOld += againRows.count(row.path);
            }
        }
        for (const std::string &set : failedSets) {
            outcome.keptOld += plan.earlierRow(opened, set) != nullptr ? 1 : 0;
        }
        updater->returnTo(updater->mark(), old);
    }

    // For a first backup that came to nothing. Removed while the lock is
    // still held, so nothing can open the archive between its removal and
    // the release -- and then the lock file too, which would otherwise sit
    // beside a backup that never came to exist.
    void removeFirstBackup()
    {
        updater.reset();
        opened.reader.reset();
        opened.archive.reset();
        opened.journal.reset();
        std::error_code ec;
        fs::remove(options.archivePath, ec);
        fs::remove(BackupStick::journalPathFor(options.archivePath), ec);
        fs::remove(infrastructure::stick_backup::journal::damagedListPathFor(options.archivePath), ec);
        if (lock) {
            lock->releaseAndRemoveFile();
        }
    }
};

PendingBackup::PendingBackup(std::unique_ptr<Impl> impl) : m_impl(std::move(impl))
{
}

PendingBackup::~PendingBackup() = default;

bool PendingBackup::decided() const
{
    return m_impl->decided;
}

BackupStickOutcome PendingBackup::keep()
{
    BackupStickOutcome outcome = std::move(m_impl->partial);
    m_impl->partial = BackupStickOutcome{};
    if (m_impl->decided) {
        outcome.status = BackupOutcomeStatus::Failed;
        outcome.message = "already decided";
        return outcome;
    }
    m_impl->decided = true;
    m_impl->manifest.status = BackupStatus::PartialCancelled;
    m_impl->manifest.createdAtUnix = nowUnix();
    try {
        if (!m_impl->keepOldLibrary(outcome)) {
            m_impl->updater->abort();
            m_impl->lock.reset();
            outcome.status = BackupOutcomeStatus::Discarded;
            outcome.message = "No new file was finished yet, so the backup is as it was.";
            outcome.archiveBytes = m_impl->opened.archive->size();
            return outcome;
        }
        // `outcome`, not m_impl->partial: partial was moved from and cleared
        // above, so logging it would record a generation of all zeroes for a
        // run that copied real files.
        recordGeneration(m_impl->manifest, outcome);
        if (m_impl->hadWholeLibrary()) {
            m_impl->manifest.markWholeLibrary();
        }
        m_impl->updater->commit(m_impl->manifest, m_impl->endComment());
    } catch (const ArchiveDiskFullError &e) {
        outcome = m_impl->rollBack(e);
        m_impl->lock.reset();
        return outcome;
    } catch (const std::exception &e) {
        // Written, or explicitly left for recovery -- either way this
        // archive is done being touched by this session. Release now:
        // a caller keeping the PendingBackup around just to check
        // decided() must not still be blocking a resume.
        m_impl->lock.reset();
        outcome.status = BackupOutcomeStatus::Failed;
        outcome.message = e.what();
        return outcome;
    }
    m_impl->lock.reset();
    outcome.status = BackupOutcomeStatus::KeptPartial;
    outcome.archiveBytes = m_impl->opened.archive->size();
    if (std::optional<Zip64Reader> reader = Zip64Reader::tryOpen(*m_impl->opened.archive)) {
        outcome.deadBytes = deadSpace(*reader).deadBytes;
    }
    return outcome;
}

BackupStickOutcome PendingBackup::discard()
{
    BackupStickOutcome outcome;
    if (m_impl->decided) {
        outcome.message = "already decided";
        return outcome;
    }
    m_impl->decided = true;
    try {
        m_impl->updater->abort();
    } catch (const std::exception &e) {
        // See the matching comment in keep(): abort() has now run,
        // regardless of outcome, so this archive is done being touched
        // by this session.
        m_impl->lock.reset();
        outcome.message = e.what();
        return outcome;
    }
    outcome.status = BackupOutcomeStatus::Discarded;
    outcome.archiveBytes = m_impl->opened.archive->size();
    if (m_impl->firstBackup) {
        m_impl->removeFirstBackup();
        outcome.archiveBytes = 0;
    }
    m_impl->lock.reset();
    return outcome;
}

// ---- BackupStick ----

fs::path BackupStick::journalPathFor(const fs::path &archivePath)
{
    return journal::journalPathFor(archivePath);
}

VerifyOutcome BackupStick::verify(const fs::path &archivePath, CancellationToken cancel,
                                  const std::function<void(std::uint64_t, std::uint64_t)> &onProgress)
{
    VerifyOutcome outcome;
    BackupStickOptions options;
    options.archivePath = archivePath;
    OpenedArchive opened;
    if (!opened.open(options, false)) {
        outcome.error = opened.error;
        return outcome;
    }
    if (!opened.reader) {
        outcome.error = "there is no backup to verify";
        return outcome;
    }
    std::string structural;
    if (!verifyArchiveTail(opened.readable(), 0, &structural, nullptr, &outcome.damagedEntries)) {
        outcome.error = structural;
        return outcome;
    }
    outcome.status = opened.manifest->status;
    std::uint64_t total = 0;
    for (const CentralEntry &entry : opened.reader->entries()) {
        total += entry.size;
    }
    std::uint64_t done = 0;
    for (std::size_t i = 0; i < opened.reader->entries().size(); ++i) {
        const CentralEntry &entry = opened.reader->entries()[i];
        if (entry.isDirectory || isArchiveMetadataEntry(entry.name)) {
            continue;
        }
        if (cancel.cancelled()) {
            outcome.error = "cancelled";
            return outcome;
        }
        auto row = opened.rowsByPath.find(entry.name);
        infrastructure::hashing::Sha256 hasher;
        opened.reader->readEntry(i, [&](std::span<const std::byte> piece) {
            hasher.update(piece);
            done += piece.size();
            if (onProgress) {
                onProgress(done, total);
            }
        });
        if (row == opened.rowsByPath.end() || hasher.finish() != row->second->sha256) {
            outcome.failures.push_back(entry.name);
        }
        ++outcome.entriesChecked;
        outcome.bytesChecked += entry.size;
    }
    outcome.ok = outcome.failures.empty();
    return outcome;
}

namespace
{

// A stick backup being browsed is a catalogs-only cache of an archive.
// Backing it up -- or cloning from it, which is a backup underneath --
// would diff that cache against the archive's manifest, call every
// analysis and audio file "removed", and rewrite the user's full backup
// down to the catalogs. Refused here, where the write happens, rather
// than at whichever button led here: the stick list withholds its own
// cards, but a *different* row's Clone card resolves the same archive by
// label, and there is always another button.
}  // namespace

std::optional<bool> identifiersDecide(const BackupStickOptions &options, const std::string &storedIdentifier,
                                      const std::string &storedLabel)
{
    if (!hasOwnIdentifier(options.stickIdentifier, options.stickLabel)) {
        return std::nullopt;
    }
    if (storedIdentifier == options.stickIdentifier) {
        return true;
    }
    if (!hasOwnIdentifier(storedIdentifier, storedLabel) || storedIdentifier == options.legacyStickIdentifier) {
        return std::nullopt;
    }
    return false;
}

bool BackupStick::holdsThisStick(const BackupStickOptions &options)
{
    OpenedArchive opened;
    return opened.open(options, false) && opened.manifest && !belongsToAnotherStick(options, *opened.manifest);
}

BackupPreview BackupStick::preview(const BackupStickOptions &options, ProgressReporter &reporter)
{
    BackupPreview preview;
    if (infrastructure::local::isBrowsedBackupRoot(options.stickRoot)) {
        preview.error = infrastructure::local::browsedBackupRefusal(options.stickLabel);
        return preview;
    }
    preview.updateRefused = refusalFor(options.archivePath, ArchiveAction::Update);
    std::error_code ec;
    if (!preview.updateRefused.empty() && !fs::is_regular_file(options.archivePath, ec)) {
        // A dead link, or one to a folder: no backup to compare with, and
        // not a first backup either.
        preview.error = preview.updateRefused;
        return preview;
    }
    OpenedArchive opened;
    if (!opened.open(options, false)) {
        preview.error = opened.error;
        return preview;
    }
    preview.archiveExists = opened.existedBefore;
    if (opened.manifest) {
        preview.previousStatus = opened.manifest->status;
        preview.previousWholeLibraryFrom = opened.manifest->wholeLibraryFrom();
        preview.previousLibrariesHeld = opened.manifest->librariesHeld();
        preview.previousCreatedAtUnix = opened.manifest->createdAtUnix;
        preview.previousIdentifier = opened.manifest->stickIdentifier;
        preview.previousLabel = opened.manifest->stickLabel;
        preview.previousUserName = opened.manifest->userName;
        preview.identifierMismatch = belongsToAnotherStick(options, *opened.manifest);
        if (preview.identifierMismatch) {
            preview.anotherSticksMessage = anotherSticksMessage(options, *opened.manifest);
        }
        preview.archiveBytes = opened.readable().size();
        preview.deadBytes = deadSpace(*opened.reader).deadBytes;
    }

    reporter.start("Scanning stick", 0);
    RunPlan plan = planRun(options, opened);
    reporter.finish();
    if (plan.stickNotRead) {
        preview.error = "The stick could not be read.";
        preview.stickNotRead = true;
        preview.identifierMismatch = false;
        return preview;
    }
    preview.entriesOnStick = plan.walk.entries.size();
    preview.stickBytes = plan.walk.totalFileBytes;
    preview.added = plan.diff.added.size();
    preview.changed = plan.diff.changed.size();
    preview.removed = plan.diff.removed.size();
    preview.unchanged = plan.diff.unchanged.size();
    preview.databaseChanged = !plan.dbSetsToCapture.empty();
    preview.bytesToRead = plan.bytesToRead;
    preview.uniformShiftSeconds = plan.diff.uniformShiftSeconds;
    preview.skipped = plan.walk.skipped;
    preview.freeBytesAtDestination = freeBytesAt(options.archivePath);
    preview.enoughFreeSpace = preview.freeBytesAtDestination >= plan.bytesToRead + options.freeSpaceMarginBytes;
    return preview;
}

BackupStickOutcome BackupStick::execute(const BackupStickOptions &options, ProgressReporter &reporter)
{
    const auto archiveIoFailed = std::make_shared<std::atomic<bool>>(false);
    BackupStickOutcome outcome = executeRun(options, reporter, archiveIoFailed);
    // The one place, whatever exit the run took: a run that failed while the archive or its journal failed a read
    // or a write, which is what a pull of the drive they are on looks like.
    outcome.archiveWriteFailed = outcome.status == BackupOutcomeStatus::Failed && archiveIoFailed->load();
    return outcome;
}

BackupStickOutcome BackupStick::executeRun(const BackupStickOptions &options, ProgressReporter &reporter,
                                           const std::shared_ptr<std::atomic<bool>> &archiveIoFailed)
{
    BackupStickOutcome outcome;
    if (infrastructure::local::isBrowsedBackupRoot(options.stickRoot)) {
        outcome.message = infrastructure::local::browsedBackupRefusal(options.stickLabel);
        return outcome;
    }
    // Before the lock file, the archive or its journal is touched.
    outcome.message = refusalFor(options.archivePath, ArchiveAction::Update);
    if (!outcome.message.empty()) {
        return outcome;
    }
    // Nor for a stick that is not there: every file would count as deleted.
    std::error_code rootEc;
    if (!stickRootReadable(options.stickRoot, rootEc)) {
        outcome.message = StickNotRead;
        outcome.stickGone = true;
        return outcome;
    }
    auto impl = std::make_unique<PendingBackup::Impl>();
    impl->options = options;
    try {
        impl->lock = std::make_unique<infrastructure::backup::StickWriteLock>(
            journal::lockPathFor(options.archivePath));
    } catch (const infrastructure::backup::StickBusyError &) {
        outcome.message = BackupInUse;
        return outcome;
    } catch (const std::exception &e) {
        // Not "somebody else holds it" but "it could not be created":
        // a destination folder nothing can write to, a lock file
        // another account owns. Unlike a restore, which may read from a
        // folder it cannot write and so runs unlocked there, a backup
        // has to write the archive -- so this is the end of it, and it
        // has to be a sentence rather than an exception thrown out of
        // the QtConcurrent task the GUI runs this in.
        outcome.message = std::string("could not lock the backup: ") + e.what();
        return outcome;
    }
    OpenedArchive &opened = impl->opened;
    opened.ioFailed = archiveIoFailed;
    if (!opened.open(options, true)) {
        outcome.message = opened.error;
        return outcome;
    }
    impl->firstBackup = !opened.existedBefore;
    BackupProgress progress;
    auto report = [&](BackupProgress::Phase phase) {
        progress.phase = phase;
        if (options.onProgress) {
            options.onProgress(progress);
        }
    };
    // Before the question below, which may read the stick's library.
    report(BackupProgress::Phase::Scanning);
    // The archive is chosen by label, and two sticks can share one. An
    // update from a different stick would diff the newcomer against the
    // archive and record every file of the original as removed, which is
    // the original's backup gone. Refuse; preview flags the same thing.
    if (opened.manifest && belongsToAnotherStick(options, *opened.manifest)) {
        // Not so when the library went unread because the run was stopped
        // or the stick went.
        const bool certain =
            identifiersDecide(options, opened.manifest->stickIdentifier, opened.manifest->stickLabel).has_value();
        const bool there = certain || stickStillThere(options);
        if (!certain && options.cancel.cancelled()) {
            outcome.status = BackupOutcomeStatus::Cancelled;
            outcome.message = "Cancelled. The backup was not changed.";
        } else if (!there) {
            outcome.message = StickNotRead;
            outcome.stickGone = true;
        } else {
            outcome.anotherSticksBackup = true;
            outcome.message = anotherSticksMessage(options, *opened.manifest);
        }
        return outcome;
    }

    reporter.start("Scanning stick", 0);
    RunPlan plan = planRun(options, opened);
    reporter.finish();
    if (plan.cancelled) {
        outcome.status = BackupOutcomeStatus::Cancelled;
        outcome.message = "cancelled while scanning the stick; nothing was written";
        return outcome;
    }
    const bool stillThere = stickStillThere(options);
    if (plan.stickNotRead || !stillThere) {
        outcome.message = StickNotRead;
        // A stick that is there but could not be read was not pulled.
        outcome.stickGone = !stillThere;
        if (options.cancel.cancelled()) {
            outcome.status = BackupOutcomeStatus::Cancelled;
            outcome.message = "Cancelled. The backup was not changed.";
            outcome.stickGone = false;
        }
        if (impl->firstBackup) {
            impl->removeFirstBackup();
        }
        return outcome;
    }
    outcome.warnings = plan.walk.skipped;
    if (!opened.damagedEntries.empty()) {
        // The first backup was kept whole with damaged files (a leftover journal and a damaged byte): said here,
        // where they are read from the stick again, or found no longer to be on it.
        std::set<std::string> onStick;
        for (const TreeEntry &entry : plan.walk.entries) {
            onStick.insert(entry.relativePath);
        }
        std::string again;
        std::string gone;
        for (const std::string &name : opened.damagedEntries) {
            std::string &list = onStick.count(name) != 0 ? again : gone;
            list += (list.empty() ? "" : ", ") + name;
        }
        if (!again.empty()) {
            outcome.warnings.push_back("The earlier backup held damaged files, read from the stick again: " + again);
        }
        if (!gone.empty()) {
            outcome.warnings.push_back("The earlier backup held damaged files that are no longer on the stick: " + gone);
        }
    }
    // Deliberate skips (symlinks, excluded folders) are warnings the
    // walk explains; anything added after this line is a file the
    // backup meant to capture and could not.
    if (!plan.withoutLog.empty()) {
        std::string kept;
        std::string notBackedUp;
        std::string where;
        bool several = false;
        for (const auto &[mainDb, set] : plan.withoutLog) {
            const std::string suffix = set.log.substr(mainDb.size());
            if (options.sourceReadOnly) {
                // Nothing can finish the restore on this stick: what is
                // there is better than nothing.
                outcome.warnings.push_back(
                    set.keptOld ? mainDb + ": this backup keeps its earlier copy, because a stopped restore "
                                      + (set.beingWritten ? "did not finish writing its " : "moved its ") + suffix
                                      + (set.beingWritten ? "" : " aside")
                                : mainDb + ": kept without its " + suffix + ", which a stopped restore "
                                      + (set.beingWritten ? "did not finish writing" : "moved aside")
                                      + ", so its latest changes may be missing");
                outcome.unfinishedRestoreReadOnly += (outcome.unfinishedRestoreReadOnly.empty() ? "" : " ")
                    + outcome.warnings.back() + ".";
                continue;
            }
            std::string &names = set.keptOld ? kept : notBackedUp;
            several = several || (!set.keptOld && !names.empty());
            names += (names.empty() ? "" : " and ") + mainDb;
            (set.keptOld ? outcome.unfinishedRestoreKept : outcome.unfinishedRestoreLeftOut).push_back(mainDb);
            if (!set.beingWritten) {
                where += " Its " + suffix + " waits as " + set.leftover + ".";
                if (set.recordless) {
                    where += " If restoring again leaves that file there, copy it off the stick and remove it.";
                } else if (set.inDoubt) {
                    // The other way out, for someone who keeps working on
                    // the stick: otherwise every backup keeps the old copy.
                    // Opening the library proves little with a -journal set
                    // aside, so all of it is looked at, and the backup's
                    // earlier copy kept first.
                    std::string lower = mainDb;
                    std::transform(lower.begin(), lower.end(), lower.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    const std::string program = lower.find("engine library/") != std::string::npos
                                                    ? std::string(domain::product_names::kEngineDj)
                                                    : lower.find("rekordbox/") != std::string::npos
                                                        ? std::string(domain::product_names::kRekordbox)
                                                        : std::string("the program that made it");
                    // Copied off before opening: opening may write to it.
                    where += " If you want to keep the library on the stick as it is instead: first copy "
                        + std::string(set.keptOld ? "this backup, " : "")
                        + "the library and that file off the stick somewhere else"
                        + (set.keptOld ? " (the next backup replaces the earlier copy of the library in this backup)"
                                       : "")
                        + ". Then open the stick in " + program
                        + " and check that all playlists and tracks are there. If anything is missing, restore again "
                          "instead. If all is there, remove that file from the stick; the next backup then takes the "
                          "library as it is.";
                }
            } else {
                where += " If it still says so after that, remove " + set.leftover
                    + " from the stick, and the next backup takes the database as it is.";
            }
        }
        if (!kept.empty() || !notBackedUp.empty()) {
            outcome.unfinishedRestore = "Restore again, or use Carry On, then back up. A restore of this stick did not finish, so "
                + (notBackedUp.empty() ? std::string() : notBackedUp + (several ? " were" : " was") + " not backed up this time")
                + (!notBackedUp.empty() && !kept.empty() ? ", and " : "")
                + (kept.empty() ? std::string() : "this backup keeps its earlier copy of " + kept) + "." + where;
            outcome.warnings.push_back(outcome.unfinishedRestore);
        }
    }
    // Said above, as a stick the restore left, not as files the backup
    // could not read; it makes the backup incomplete all the same.
    const std::size_t walkWarnings = outcome.warnings.size();
    outcome.updatedBackup = opened.manifest.has_value();
    outcome.added = plan.diff.added.size();
    outcome.changed = plan.diff.changed.size();
    outcome.removed = plan.diff.removed.size();
    outcome.carried = plan.carried.size() + plan.keptUnseen.size();
    // Not counting the sets a stopped restore left (#481): nothing failed to
    // read there, and the result says what happened to them.
    outcome.keptUnseen = std::count_if(plan.keptUnseen.begin(), plan.keptUnseen.end(), [&plan](const ManifestRow *row) {
        const std::optional<std::string> set = dbSetOf(row->path);
        return !set || plan.withoutLog.count(*set) == 0;
    });
    // With nothing earlier to carry it from, what could not be looked at is
    // not in keptUnseen, and is missing all the same.
    for (const std::string &place : plan.walk.unreadable) {
        if (!isUnreadableOnAHealthyStick(place, plan.walk.broken.count(place) != 0)) {
            outcome.placesNotRead.push_back(place.ends_with('/') ? place.substr(0, place.size() - 1) : place);
        }
    }
    outcome.partOfStickNotRead =
        outcome.keptUnseen > 0 || plan.walk.rootListedInPart || !outcome.placesNotRead.empty();
    outcome.onlyNamesNotRead = !plan.walk.rootListedInPart && !outcome.placesNotRead.empty()
        && std::all_of(outcome.placesNotRead.begin(), outcome.placesNotRead.end(),
                       [&plan](const std::string &place) { return plan.walk.unreadableNames.count(place) != 0; });
    std::sort(outcome.placesNotRead.begin(), outcome.placesNotRead.end());
    outcome.placesNotRead.erase(std::unique(outcome.placesNotRead.begin(), outcome.placesNotRead.end()),
                                outcome.placesNotRead.end());

    const bool previousComplete = opened.manifest && opened.manifest->status == BackupStatus::Complete;
    if (opened.existedBefore && previousComplete && plan.filesToRead.empty() && plan.directoriesToAdd.empty()
        && plan.independentDirectories.empty() && plan.dbSetsToCapture.empty() && plan.diff.removed.empty()
        && !outcome.partOfStickNotRead && plan.withoutLog.empty()) {
        outcome.status = BackupOutcomeStatus::NothingToDo;
        outcome.archiveBytes = opened.archive->size();
        outcome.deadBytes = deadSpace(*opened.reader).deadBytes;
        outcome.databaseCaptured = true;
        return outcome;
    }

    // Refused before a single byte is written, never half-way through:
    // a backup that runs for twenty minutes and then fails on space is
    // worse than one that never starts, and an archive abandoned part
    // way is exactly the "looks like a backup, isn't one" outcome this
    // whole feature exists to avoid. Sizes are spelled out the way the
    // UI shows them so the message says what to actually free up.
    std::uint64_t freeBytes = freeBytesAt(options.archivePath);
    const std::uint64_t needed = plan.bytesToRead + options.freeSpaceMarginBytes;
    if (freeBytes < needed) {
        outcome.message = "not enough free space to back this stick up: needs " + humanBytes(needed) + ", only "
                          + humanBytes(freeBytes) + " free where the backup goes. Free up "
                          + humanBytes(needed - freeBytes) + " and try again.";
        return outcome;
    }

    for (const TreeEntry &entry : plan.walk.entries) {
        if (entry.isDirectory) {
            continue;
        }
        if (const std::optional<std::string> set = dbSetOf(entry.relativePath); set == entry.relativePath) {
            impl->databasesOnStick.insert(entry.relativePath);
        } else if (set) {
            impl->logsOnStick.insert(entry.relativePath);
        }
    }
    impl->notLookedAt.unreadable = plan.walk.unreadable;
    for (const auto &entry : plan.walk.entries) {
        impl->walked.insert(entry.relativePath);
    }
    impl->earlierAsStored = opened.reader && opened.manifest
                            && infrastructure::stick_backup::namesAreAsStored(opened.reader->endComment(), *opened.manifest);

    // Carried entries and their manifest rows come straight from the
    // previous generation.
    std::vector<CentralEntry> carriedEntries;
    BackupManifest &manifest = impl->manifest;
    // A stick whose identifier could not be read keeps the one the archive
    // has: neither nothing nor label and size replaces a volume's own.
    manifest.stickIdentifier = options.stickIdentifier;
    if (opened.manifest && !hasOwnIdentifier(options.stickIdentifier, options.stickLabel)
        && (options.stickIdentifier.empty()
            || hasOwnIdentifier(opened.manifest->stickIdentifier, opened.manifest->stickLabel))) {
        manifest.stickIdentifier = opened.manifest->stickIdentifier;
    }
    manifest.stickLabel = options.stickLabel;
    // Starts as whatever the previous generation recorded. A run that
    // completes replaces it further down, once the files are captured; a
    // run that is cancelled keeps this, because a partial archive does
    // not hold the library its header would otherwise claim.
    manifest.libraryFingerprint = opened.manifest ? opened.manifest->libraryFingerprint : std::string();
    // Sticky unless this run says otherwise: updating a backup must not
    // silently drop the name it was given when it was created, and every
    // caller that does not care about names leaves this unset. An empty
    // value that was actually supplied still clears it, which is why this
    // is an optional and not a string.
    manifest.userName = options.userName ? *options.userName
                                          : (opened.manifest ? opened.manifest->userName : std::string());
    // The archive's own history, carried forward and appended to at
    // commit. Without this line every update would start the log again.
    manifest.generations = opened.manifest ? opened.manifest->generations : std::vector<GenerationRow>{};
    // Sticky across generations: an update carries entries captured in
    // the run that read the damaged stick, so the archive goes on holding
    // data of unknown quality even when the stick is healthy again. The
    // mark comes off by making a new backup, not by updating this one.
    manifest.sourceReadOnly = options.sourceReadOnly || (opened.manifest && opened.manifest->sourceReadOnly);
    for (const TreeEntry *entry : plan.carried) {
        auto found = opened.entriesByName.find(entryNameFor(*entry));
        auto row = opened.rowsByPath.find(entry->relativePath);
        if (found == opened.entriesByName.end() || row == opened.rowsByPath.end()) {
            outcome.message = "internal error: carried entry missing from the archive: " + entry->relativePath;
            return outcome;
        }
        carriedEntries.push_back(*found->second);
        manifest.rows.push_back(*row->second);
    }
    for (const ManifestRow *row : plan.keptUnseen) {
        auto found = opened.entriesByName.find(row->kind == ManifestRow::Kind::Directory ? row->path + "/" : row->path);
        if (found == opened.entriesByName.end()) {
            outcome.message = "internal error: kept entry missing from the archive: " + row->path;
            return outcome;
        }
        carriedEntries.push_back(*found->second);
        manifest.rows.push_back(*row);
    }
    std::uint64_t priorEocd = opened.reader ? opened.reader->layout().endOfCentralDirectoryOffset : 0;
    impl->updater = std::make_unique<ArchiveUpdater>(*opened.archive, *opened.journal, std::move(carriedEntries), priorEocd,
                                                     options.chunkSize);
    ArchiveUpdater &updater = *impl->updater;
    try {
        if (!opened.damagedEntries.empty()) {
            // Kept until here: a run that ended before this point (the stick not read, cancelled) leaves it for
            // the next. The update's own journal takes its place now, and the damaged files are in this run's plan.
            infrastructure::stick_backup::journal::clear(*opened.journal);
        }
        updater.begin();
    } catch (const std::exception &e) {
        outcome.message = e.what();
        return outcome;
    }

    // Process probe, rate limited.
    auto lastProbe = std::chrono::steady_clock::now() - options.probeInterval;
    bool conflict = false;
    auto probe = [&]() {
        if (conflict || !options.conflictingProcessProbe) {
            return conflict;
        }
        auto now = std::chrono::steady_clock::now();
        if (now - lastProbe >= options.probeInterval) {
            lastProbe = now;
            conflict = options.conflictingProcessProbe();
        }
        return conflict;
    };

    // BackupStickOutcome owns the PendingBackup, so it is move-only; the
    // counts are copied field by field into the pending handle and the
    // returned outcome.
    auto copyCounts = [](const BackupStickOutcome &from, BackupStickOutcome &to) {
        to.added = from.added;
        to.changed = from.changed;
        to.removed = from.removed;
        to.carried = from.carried;
        to.bytesRead = from.bytesRead;
        to.warnings = from.warnings;
    };
    auto makePending = [&](const BackupStickOutcome &soFar) {
        if (impl->updater) {
            impl->updater->releaseHashThread();
        }
        copyCounts(soFar, impl->partial);
        impl->partial.status = BackupOutcomeStatus::Cancelled;
        BackupStickOutcome result;
        copyCounts(soFar, result);
        result.status = BackupOutcomeStatus::Cancelled;
        result.message = "cancelled; the files copied so far can be kept for a later run or discarded";
        result.pending = std::unique_ptr<PendingBackup>(new PendingBackup(std::move(impl)));
        return result;
    };

    progress.filesTotal = plan.filesToRead.size() + plan.dbSetMemberPaths.size();
    progress.bytesTotal = plan.bytesToRead;
    report(BackupProgress::Phase::Reading);
    reporter.start("Reading stick", plan.filesToRead.size());

    // A copy the backup has whole, for a file that cannot be read whole now.
    const auto hasWholeCopy = [&opened, &plan](const std::string &path) {
        const ManifestRow *row = plan.earlierRow(opened, path);
        return row != nullptr && row->kind == ManifestRow::Kind::File && row->salvagedFromSize == 0;
    };
    const auto appendDirectories = [&](const std::vector<const TreeEntry *> &directories) {
        for (const TreeEntry *dir : directories) {
            updater.appendDirectory(dir->relativePath, dir->mtimeUnix);
            manifest.rows.push_back(rowForEntry(*dir, nullptr));
        }
    };
    try {
        appendDirectories(plan.independentDirectories);
    } catch (const std::exception &e) {
        return impl->rollBack(e);
    }

    std::size_t filesDone = 0;
    // What this run copied whole, by path: checked against the stick once
    // more at the end (#402).
    std::set<std::string> copiedThisRun;
    for (std::size_t index = 0; index <= plan.filesToRead.size(); ++index) {
        if (index == plan.independentFiles) {
            try {
                appendDirectories(plan.directoriesToAdd);
            } catch (const std::exception &e) {
                return impl->rollBack(e);
            }
        }
        if (index == plan.filesToRead.size()) {
            break;
        }
        const TreeEntry *file = plan.filesToRead[index];
        if (options.cancel.cancelled()) {
            return makePending(outcome);
        }
        if (probe()) {
            break;
        }
        progress.currentFile = file->relativePath;
        fs::path fullPath = options.stickRoot / seabass::pathFromUtf8(file->relativePath);
        infrastructure::stick_backup::FileEntrySource source(fullPath);
        // A stick that stops giving bytes part-way through a file. The
        // hook is unset in every real run, so this is the plain source.
        std::optional<std::uint64_t> limit;
        if (options.readLimitForTesting) {
            limit = options.readLimitForTesting(file->relativePath);
        }
        LimitedSource limited(source, limit);
        EntrySource &bytes = limit ? static_cast<EntrySource &>(limited) : static_cast<EntrySource &>(source);
        if (!source.ok()) {
            outcome.warnings.push_back(file->relativePath + ": could not open, skipped");
            continue;
        }
        std::uint64_t bytesBefore = progress.bytesDone;
        std::optional<ArchiveUpdater::AppendedEntry> appended;
        try {
            if (archiveWriteForTesting) {
                opened.archive->watch("write", archiveWriteForTesting);
            }
            appended = updater.appendFile(file->relativePath, file->mtimeUnix, bytes, options.cancel,
                                          [&](std::uint64_t bytes) {
                                              progress.bytesDone = bytesBefore + bytes;
                                              report(BackupProgress::Phase::Reading);
                                          });
        } catch (const std::exception &e) {
            return impl->rollBack(e);
        }
        if (!appended) {
            outcome.bytesRead = progress.bytesDone;
            return makePending(outcome);
        }
        // Re-stat: a file that changed underneath the read is not the file
        // the manifest would describe. Leave it for the next run.
        std::error_code ec;
        std::uint64_t sizeNow = fs::file_size(fullPath, ec);
        std::int64_t mtimeNow = ec ? 0 : toUnixSeconds(fs::last_write_time(fullPath, ec));
        // A stat that FAILED and a stat that came back different are
        // different findings, and lumping them together threw away the
        // bytes salvage exists to keep.
        //
        // On a read-only stick the file cannot have changed -- the
        // kernel has already refused writes to it, which is the same
        // argument the salvage branch below makes -- so a failing
        // file_size() there is the device being unwell, not the file
        // moving. And a failing stat is exactly what a damaged stick
        // hands back for the file whose read just stopped. Treating it
        // as "changed underneath" dropped the readable bytes, wrote no
        // salvagedFromSize row, put nothing in the salvage log, and told
        // the user it was "left for the next run" on a stick where there
        // is no next run.
        const bool statFailed = static_cast<bool>(ec);
        const bool valuesDiffer = !statFailed && (sizeNow != file->size || mtimeNow != file->mtimeUnix);
        const bool changedUnderneath = valuesDiffer || (statFailed && !options.sourceReadOnly);
        const bool shortRead = appended->entry.size != file->size;
        if (changedUnderneath) {
            updater.forgetLastEntries(1);
            outcome.warnings.push_back(file->relativePath + ": changed while it was being read, left for the next run");
        } else if (shortRead && options.sourceReadOnly && hasWholeCopy(file->relativePath)) {
            updater.forgetLastEntries(1);
            outcome.warnings.push_back(file->relativePath + ": only " + humanBytes(appended->entry.size) + " of "
                                       + humanBytes(file->size) + " could be read, so the copy from the last backup is kept");
        } else if (shortRead && options.sourceReadOnly) {
            // A salvage run keeps what it got. The file did not change --
            // it cannot, the kernel has already refused writes to this
            // stick -- so fewer bytes than the stick claims means the
            // read stopped, and those bytes are the only copy anybody is
            // going to get. Throwing them away to keep the archive tidy
            // is the wrong trade when what is at stake is somebody's own
            // work.
            //
            // The row says both numbers, so nothing downstream can
            // present four megabytes of a nine megabyte track as a whole
            // one. See ManifestRow::salvagedFromSize.
            ManifestRow row = rowForEntry(*file, &*appended);
            row.salvagedFromSize = file->size;
            manifest.rows.push_back(row);
            outcome.salvaged.push_back({file->relativePath, appended->entry.size, file->size,
                                        source.readFailed() ? "the stick refused to read past this point"
                                                            : "the file ended sooner than the stick said it would"});
            outcome.warnings.push_back(file->relativePath + ": only " + humanBytes(appended->entry.size) + " of "
                                        + humanBytes(file->size) + " could be read");
        } else if (shortRead) {
            // A healthy stick that reads short is a real fault, and
            // stays one. Named for what it is rather than as a change:
            // nothing about this file moved.
            updater.forgetLastEntries(1);
            outcome.warnings.push_back(file->relativePath + ": could not be read in full, left for the next run");
        } else {
            manifest.rows.push_back(rowForEntry(*file, &*appended));
            copiedThisRun.insert(file->relativePath);
        }
        if (index < plan.independentFiles && !manifest.rows.empty() && manifest.rows.back().path == file->relativePath) {
            impl->keepMark = updater.mark();
            impl->keepRows = manifest.rows.size();
            impl->keepAdded = plan.independentDirectories.size() + ++impl->keepFiles;
        }
        progress.bytesDone = bytesBefore + appended->entry.size;
        progress.filesDone = ++filesDone;
        reporter.tick(filesDone);
        report(BackupProgress::Phase::Reading);
    }
    reporter.finish();
    outcome.bytesRead = progress.bytesDone;

    // Database sets last, each only if nothing conflicting is running.
    BackupStatus status = BackupStatus::Complete;
    outcome.databaseCaptured = true;
    if (!plan.dbSetsToCapture.empty()) {
        report(BackupProgress::Phase::Database);
        reporter.start("Capturing database", plan.dbSetsToCapture.size());
        std::size_t setsDone = 0;
        for (const std::string &mainDb : plan.dbSetsToCapture) {
            if (options.cancel.cancelled()) {
                return makePending(outcome);
            }
            if (probe()) {
                break;
            }
            progress.currentFile = mainDb;
            std::uint64_t bytesBefore = progress.bytesDone;
            DbSetCapture capture;
            try {
                if (archiveWriteForTesting) {
                    opened.archive->watch("write", archiveWriteForTesting);
                }
                capture = captureDbSet(
                    options.stickRoot, mainDb, updater, 3,
                    [&](std::uint64_t bytes) {
                        progress.bytesDone = bytesBefore + bytes;
                        report(BackupProgress::Phase::Database);
                    },
                    options.sourceReadOnly, options.readLimitForTesting);
            } catch (const std::exception &e) {
                return impl->rollBack(e);
            }
            outcome.bytesRead += capture.bytesRead;
            progress.bytesDone = bytesBefore + capture.bytesRead;
            // Salvaged is stored exactly like Captured -- the entries are
            // there and the rows describe them truthfully -- and then
            // said out loud, because what is in the archive may not be a
            // database that opens. Refusing it instead, which is what
            // every other status does, would throw away the one thing on
            // the stick worth most.
            const bool inPart = std::any_of(capture.memberSalvagedFromSizes.begin(), capture.memberSalvagedFromSizes.end(),
                                            [](std::uint64_t size) { return size != 0; });
            if (capture.status == DbSetCapture::Status::Salvaged && inPart && hasWholeCopy(mainDb)) {
                updater.forgetLastEntries(capture.entries.size());
                outcome.databaseCaptured = false;
                outcome.warnings.push_back(mainDb + ": could only be read in part, so the copy from the last backup is kept");
                progress.filesDone += capture.entries.size();
                reporter.tick(++setsDone);
                continue;
            }
            if (capture.status == DbSetCapture::Status::Salvaged) {
                // A warning for the set, and a SalvagedFile only for a
                // member that really is truncated. A set whose members
                // are all here in full is not missing anything -- what
                // is wrong with it is that they may not agree -- and
                // listing it would have printed "12 MiB of 12 MiB" and
                // counted it as read only in part, which it is not.
                outcome.warnings.push_back(mainDb + ": " + capture.detail);
                for (std::size_t i = 0; i < capture.entries.size(); ++i) {
                    if (capture.memberSalvagedFromSizes[i] != 0) {
                        outcome.salvaged.push_back({capture.memberRelativePaths[i], capture.entries[i].entry.size,
                                                    capture.memberSalvagedFromSizes[i],
                                                    "the stick refused to read past this point"});
                    }
                }
            }
            if (capture.status == DbSetCapture::Status::Captured
                || capture.status == DbSetCapture::Status::Salvaged) {
                for (std::size_t i = 0; i < capture.entries.size(); ++i) {
                    ManifestRow row;
                    row.kind = ManifestRow::Kind::File;
                    row.path = capture.memberRelativePaths[i];
                    row.mtimeUnix = capture.memberMtimes[i];
                    row.size = capture.entries[i].entry.size;
                    row.sha256 = capture.entries[i].sha256;
                    row.crc32 = capture.entries[i].entry.crc32;
                    row.salvagedFromSize = capture.memberSalvagedFromSizes[i];
                    if (i == 0) {
                        row.extra = capture.fingerprint.toHex();
                    }
                    if (row.salvagedFromSize == 0) {
                        copiedThisRun.insert(row.path);
                    }
                    manifest.rows.push_back(row);
                }
            } else {
                outcome.databaseCaptured = false;
                outcome.warnings.push_back(mainDb + " not backed up: " + capture.detail
                                           + (opened.rowsByPath.count(mainDb) != 0
                                                  ? ". The copy from the last backup is kept."
                                                  : ""));
                if (capture.status == DbSetCapture::Status::TooLarge) {
                    if (status == BackupStatus::Complete) {
                        status = BackupStatus::PartialDbTooLarge;
                    }
                    outcome.status = BackupOutcomeStatus::DbTooLarge;
                } else {
                    status = BackupStatus::PartialConflict;
                    outcome.status = BackupOutcomeStatus::DbUnstable;
                }
            }
            progress.filesDone += capture.entries.size();
            reporter.tick(++setsDone);
        }
        reporter.finish();
    }
    if (conflict) {
        status = BackupStatus::PartialConflict;
        outcome.databaseCaptured = plan.dbSetsToCapture.empty() ? outcome.databaseCaptured : false;
        outcome.status = BackupOutcomeStatus::ConflictAborted;
        outcome.message = "Engine DJ or rekordbox started during the backup; what was copied is kept, the database was not read";
    }

    // A stick that went while it was read, or DJ software that started: the
    // run did not finish, so an update leaves the old library as it was and
    // adds only new music. A first backup keeps what was copied, as a
    // cancelled one does, and is never complete. With another stick in its
    // place, or nothing new, a backup that was there is not touched.
    const bool gone = !stickStillThere(options);
    const std::string keptNewMusic = impl->hadWholeLibrary()
        ? " New music that was copied is kept, and the library in this backup is as it was."
        : " New music that was copied is kept, and the next backup continues from here.";
    if (opened.manifest && (gone || conflict)) {
        const bool exchanged = gone && options.anotherStickThere && options.anotherStickThere();
        bool kept = false;
        try {
            kept = !exchanged && !(gone && options.cancel.cancelled()) && impl->keepOldLibrary(outcome);
            if (!kept) {
                updater.abort();
            }
        } catch (const std::exception &) {
            // The journal stays: the next open rolls back, or keeps a first backup that still opens and reads its damaged entries again.
            kept = false;
        }
        if (!kept) {
            BackupStickOutcome unchanged;
            unchanged.updatedBackup = true;
            unchanged.message = gone ? StickNotRead
                                     : "Engine DJ or rekordbox started during the backup, so the backup was not changed.";
            unchanged.status = gone ? BackupOutcomeStatus::Failed : BackupOutcomeStatus::ConflictAborted;
            unchanged.stickGone = gone;
            if (gone && options.cancel.cancelled()) {
                unchanged.status = BackupOutcomeStatus::Cancelled;
                unchanged.message = "Cancelled. The backup was not changed.";
            }
            return unchanged;
        }
        std::erase_if(outcome.salvaged, [&manifest](const SalvagedFile &file) {
            return std::none_of(manifest.rows.begin(), manifest.rows.end(),
                                [&file](const ManifestRow &row) { return row.path == file.path; });
        });
        outcome.message = "Engine DJ or rekordbox started during the backup." + keptNewMusic;
    }
    if (opened.manifest && (gone || conflict)) {
        status = BackupStatus::PartialCancelled;
    } else if (gone) {
        status = BackupStatus::PartialSkipped;
    }
    if (gone) {
        outcome.status = BackupOutcomeStatus::KeptPartial;
        outcome.stickGone = true;
        outcome.message = "The stick could not be read to the end."
            + (opened.manifest ? keptNewMusic : " What was copied is kept, and the next backup continues from here.");
    }

    // A run that finished, and could not read every changed file: those keep
    // the copy from the last backup. A database does with its log, by name, so
    // that the two are always of one run.
    if (!opened.manifest || (!gone && !conflict)) {
        try {
            if (opened.manifest) {
                impl->keepOldCopies(plan, outcome, options.sourceReadOnly);
            } else {
                impl->leaveOutLogsAlone(outcome);
            }
        } catch (const std::exception &e) {
            return impl->rollBack(e);
        }
    }

    // The catalogs once more, now that everything is read (#402): a file
    // the check after its own read found unchanged can still have changed
    // since, by a save or a player while the rest was copied. The archive
    // then holds a library the stick no longer has, a mix of before and
    // after, and must not call itself complete. Every catalog file this
    // run copied or carried, and a -wal or -journal that has appeared
    // beside a database since, is compared with what the archive holds.
    // Not on a read-only stick, which cannot change, nor when the stick
    // went or DJ software started: that is said already.
    std::vector<std::string> changedSince;
    if (!options.sourceReadOnly && !gone && !conflict) {
        std::set<std::string> checked = copiedThisRun;
        for (const TreeEntry *entry : plan.carried) {
            checked.insert(entry->relativePath);
        }
        std::set<std::string> inArchive;
        for (const ManifestRow &row : manifest.rows) {
            inArchive.insert(row.path);
        }
        const auto isCatalog = [](const std::string &path) {
            return path.starts_with("PIONEER/") || path.starts_with("Engine Library/");
        };
        for (const ManifestRow &row : manifest.rows) {
            if (row.kind != ManifestRow::Kind::File || !isCatalog(row.path) || checked.count(row.path) == 0) {
                continue;
            }
            const fs::path onStick = options.stickRoot / seabass::pathFromUtf8(row.path);
            const std::uint64_t expectedSize = row.stickSize != 0 ? row.stickSize : row.size;
            const std::int64_t expectedMtime = row.stickSize != 0 ? row.stickMtimeUnix : row.mtimeUnix;
            std::error_code ec;
            const std::uint64_t sizeNow = fs::file_size(onStick, ec);
            const std::int64_t mtimeNow = ec ? 0 : toUnixSeconds(fs::last_write_time(onStick, ec));
            if (ec || sizeNow != expectedSize || mtimeNow != expectedMtime) {
                changedSince.push_back(row.path);
            }
            if (!engine::isSqliteDatabaseFile(row.path)) {
                continue;
            }
            for (const char *suffix : {"-wal", "-journal"}) {
                const std::string sidecar = row.path + suffix;
                if (inArchive.count(sidecar) != 0) {
                    continue;  // a member of the set: compared as a row of its own
                }
                std::error_code sidecarEc;
                const fs::path sidecarOnStick = options.stickRoot / seabass::pathFromUtf8(sidecar);
                if (fs::is_regular_file(sidecarOnStick, sidecarEc) && fs::file_size(sidecarOnStick, sidecarEc) > 0
                    && !sidecarEc) {
                    changedSince.push_back(sidecar);
                }
            }
        }
        for (const std::string &path : changedSince) {
            outcome.warnings.push_back(path + ": changed during the backup; back up again");
        }
    }

    // A file that could not be read, or changed while it was, is not in
    // this backup, or only as the previous one had it. A record with holes
    // must not present itself as complete: the restore page would call it
    // VERIFIED and the advisor would stop asking for a new one.
    // Nor is one holding files the stick could not show this time.
    outcome.filesNotRead = outcome.warnings.size() > walkWarnings;
    outcome.notAllRead = outcome.filesNotRead || outcome.partOfStickNotRead || !plan.withoutLog.empty();
    if (status == BackupStatus::Complete && outcome.notAllRead) {
        status = BackupStatus::PartialSkipped;
    }
    manifest.status = status;
    // Read here, with every file already captured, and only for a backup
    // that holds the whole library. Taken any earlier it would describe
    // the catalogs as some caller last saw them rather than as this
    // archive stores them, which is the gap that let a header claim 143
    // tracks over catalogs holding 156. A partial keeps the previous
    // generation's, set when the manifest was built: a half-copied stick
    // has no library identity of its own to record.
    //
    // Failure is not fatal and not silent: a backup that copied every
    // byte must not be thrown away because a catalog would not parse. It
    // leaves the previous value and says so in the outcome. Without one
    // the next run may start a new backup instead of updating this one
    // (belongsToAnotherStick).
    if (status == BackupStatus::Complete && options.readLibraryFingerprint) {
        try {
            if (const std::string fresh = options.readLibraryFingerprint(); !fresh.empty()) {
                manifest.libraryFingerprint = fresh;
            } else {
                outcome.warnings.push_back(
                    "the library's catalogs could not be read after the copy, so this backup keeps the previous "
                    "fingerprint and the stick list may not recognise it");
            }
        } catch (const std::exception &e) {
            outcome.warnings.push_back(std::string("the library fingerprint could not be taken after the copy (")
                                       + e.what() + "), so this backup keeps the previous one");
        }
    }
    manifest.createdAtUnix = nowUnix();
    recordGeneration(manifest, outcome);
    if ((gone || conflict) && impl->hadWholeLibrary()) {
        manifest.markWholeLibrary();
    }
    // A salvage backup carries its own account of what is missing, so it
    // can be read on a machine that has never heard of Seabass -- which
    // is the machine somebody reaches for when a stick has died.
    //
    // Written whenever the archive holds a truncated file or this run
    // could not read something, and rewritten every commit rather than
    // carried, so it can never describe a state the archive has left.
    // The old copy becomes dead space, which compaction reclaims; it is
    // a few hundred bytes.
    // Only when there is really something to say. A backup of a healthy
    // stick that skipped a symlink has a warning and has lost nothing,
    // and a file headed "some of these are here only in part" inside an
    // archive where none of them are is worse than no file at all: it is
    // there when somebody is frightened, and it says the wrong thing.
    const bool holdsATruncatedFile = std::any_of(manifest.rows.begin(), manifest.rows.end(),
                                                  [](const ManifestRow &row) { return row.salvagedFromSize != 0; });
    const bool anythingToSalvageLog = holdsATruncatedFile || (options.sourceReadOnly && !outcome.warnings.empty());
    // A backup that ran to its end and could not read everything notes what
    // it lacks (#484): every file the walk found that it does not hold as
    // the stick had it, and every place the walk could not look into. A
    // restore then knows a log it lacks from one that came later.
    std::optional<NotReadNote> notRead;
    if (manifest.status == BackupStatus::PartialSkipped && !manifest.wholeLibraryFrom()) {
        notRead.emplace();
        notRead->createdAtUnix = manifest.createdAtUnix;
        std::map<std::string_view, const ManifestRow *> rowsByPath;
        for (const ManifestRow &row : manifest.rows) {
            rowsByPath.emplace(row.path, &row);
        }
        std::set<std::string> named(changedSince.begin(), changedSince.end());
        for (const TreeEntry &entry : plan.walk.entries) {
            if (entry.isDirectory) {
                continue;
            }
            const auto found = rowsByPath.find(entry.relativePath);
            const ManifestRow *row = found == rowsByPath.end() ? nullptr : found->second;
            const bool asOnStick = row != nullptr && row->kind == ManifestRow::Kind::File && row->salvagedFromSize == 0
                && (row->stickSize != 0 ? row->stickSize : row->size) == entry.size
                && (row->stickSize != 0 ? row->stickMtimeUnix : row->mtimeUnix) == entry.mtimeUnix;
            if (!asOnStick) {
                named.insert(entry.relativePath);
            }
        }
        // A set the backup keeps as it had it, known whole, is not in question,
        // whatever the stick has of it now: a restore writes it, and so
        // finishes the stopped one, which was writing that very set.
        for (const auto &[mainDb, set] : plan.withoutLog) {
            if (set.keptOld && set.oldWhole) {
                for (const std::string &member : {mainDb, mainDb + "-wal", mainDb + "-journal"}) {
                    named.erase(member);
                }
            } else {
                named.insert(mainDb);
                named.insert(set.log);
            }
        }
        notRead->files.assign(named.begin(), named.end());
        notRead->places = outcome.placesNotRead;
        if (plan.walk.rootListedInPart) {
            notRead->places.push_back({});  // the whole stick
        }
    }
    if (anythingToSalvageLog || notRead) {
        const std::string log = salvageLogText(manifest, outcome.warnings, notRead, anythingToSalvageLog);
        try {
            updater.appendFromMemory(std::string(SalvageLogEntryName), manifest.createdAtUnix,
                                     std::as_bytes(std::span<const char>(log.data(), log.size())));
        } catch (const std::exception &e) {
            return impl->rollBack(e);
        }
    }
    report(BackupProgress::Phase::Writing);
    reporter.start("Writing index", 0);
    try {
        report(BackupProgress::Phase::Verifying);
        updater.commit(manifest, impl->endComment());
    } catch (const ArchiveDiskFullError &e) {
        reporter.finish();
        return impl->rollBack(e);
    } catch (const std::exception &e) {
        reporter.finish();
        outcome.status = BackupOutcomeStatus::Failed;
        outcome.message = std::string("the backup did not verify after writing: ") + e.what()
                          + ". The next backup of this stick mends it: a first backup is kept and what did not verify is read from the stick again, an update is rolled back.";
        return outcome;
    }
    reporter.finish();

    if (outcome.status == BackupOutcomeStatus::Failed) {  // nothing above set a partial status
        outcome.status = BackupOutcomeStatus::Complete;
    }
    if (outcome.status == BackupOutcomeStatus::Complete) {
        // Only a whole run settles the damaged files of a kept first backup: a partial one may not have read them.
        infrastructure::stick_backup::journal::writeDamagedList(options.archivePath, {});
    }
    outcome.archiveBytes = opened.archive->size();
    if (std::optional<Zip64Reader> reader = Zip64Reader::tryOpen(*opened.archive)) {
        outcome.deadBytes = deadSpace(*reader).deadBytes;
    }
    return outcome;
}

}  // namespace seabass::application
