// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/restore_stick_backup.hpp"
#include "domain/product_names.hpp"
#include "application/use_cases/archive_refusal.hpp"

#include "application/prefetch_registry.hpp"
#include "application/target_look.hpp"

#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/entry_holds_bytes.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/presence.hpp"

#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <string>
#include <fstream>
#include <iterator>
#include <chrono>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <iostream>
#include <set>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/hashing/background_checksum.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/no_replace_rename.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/stick_catalog_stamps.hpp"
#include "infrastructure/stick_file_writer.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/archive_recovery.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/archive_vacuum.hpp"
#include "infrastructure/stick_backup/library_catalog_mtime.hpp"
#include "infrastructure/stick_backup/not_read_note.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/restore_aside_record.hpp"
#include "infrastructure/stick_backup/restore_path_sanitizer.hpp"
#include "infrastructure/stick_backup/restored_databases.hpp"
#include "infrastructure/stick_backup/sqlite_db_set.hpp"
#include "infrastructure/stick_backup/stat_diff.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"
#include "infrastructure/work_counters.hpp"

namespace seabass::application
{

namespace fs = std::filesystem;
using namespace infrastructure::stick_backup;
namespace engine = infrastructure::engine;
using infrastructure::NoReplaceRename;
using infrastructure::renameNoReplace;

namespace
{

// What a run says of itself: a restore of a backup, or the writing half of
// Clone Stick, whose person made no backup and has none to restore. Every text
// here that speaks of a backup or a restore and that a clone can show has its
// other half (tests/clone_words_test.py).
struct RunWords
{
    bool isCopy = false;
    std::string operator()(const char *restore, const char *copy) const { return isCopy ? copy : restore; }
};

// Both left out of every stick walk (stick_tree_walker.hpp): the next
// backup never stores one a stopped restore left behind.
constexpr std::string_view TempSuffix = infrastructure::stick_backup::RestoreTempSuffix;
// What a database's old -wal, -journal or -shm is renamed to while the
// restored main file is put in its place: a name SQLite never opens.
constexpr std::string_view SidecarAsideSuffix = infrastructure::stick_backup::RestoreAsideSuffix;
constexpr std::string_view AsideMainSuffix = infrastructure::stick_backup::RestoreAsideMainSuffix;

// Removes an aside and its record. A record left behind on its own is
// removed by the next sweep.
bool removeAsideAndRecord(const fs::path &aside, std::string &failure)
{
    if (!infrastructure::removeEntry(aside, failure)) {
        return false;
    }
    std::string recordFailure;
    infrastructure::removeEntry(asideRecordPath(aside), recordFailure);
    return true;
}

// A main file's size and time, as far as they can be looked at.
struct MainLook
{
    bool looked = false;
    std::uintmax_t size = 0;
    std::int64_t mtime = 0;  // Unix seconds
    bool operator==(const MainLook &) const = default;
};

MainLook lookAtMain(const fs::path &main)
{
    std::error_code ec;
    MainLook look;
    look.size = fs::file_size(longPathSafe(main), ec);
    if (ec) {
        return {};
    }
    const fs::file_time_type mtime = fs::last_write_time(longPathSafe(main), ec);
    if (ec) {
        return {};
    }
    look.mtime = toUnixSeconds(mtime);
    look.looked = true;
    return look;
}

// A database this run put in place, as it was then: its size and time read
// back, and the content the backup holds of it.
struct PlacedMain
{
    fs::path path;
    MainLook look;
    infrastructure::hashing::Sha256Digest sha256{};
    std::set<fs::path> logsPlaced;  // its logs this run put in beside it since
};

// Empty when `placed` still stands as it was placed; otherwise why not.
// Another size is another database. Otherwise the content decides, as it
// is known for certain: a time the drive or system rounds or sets late is
// no write. One whose content could be read when placed and cannot now
// (held by another program, after the wait for that) cannot be told: the
// log is kept, as at the put-back.
std::string whyNotAsPlaced(const PlacedMain &placed, const RunWords &forRun)
{
    const std::string name = pathToUtf8(placed.path.filename());
    const MainLook now = lookAtMain(placed.path);
    if (!now.looked) {
        return name + forRun(" could not be looked at after it was restored", " could not be looked at after it was copied");
    }
    const std::string written = name + forRun(" was written after it was restored, by another program perhaps",
                                              " was written after it was copied, by another program perhaps");
    if (now.size != placed.look.size) {
        return written;
    }
    std::optional<infrastructure::hashing::Sha256Digest> content;
    infrastructure::readWhileOpen(pathToUtf8(placed.path), [&] {
        content = contentHashOf(placed.path, now.size);
        return content.has_value();
    });
    if (!content) {
        return name
               + forRun(" could not be read after it was restored, so it cannot be told whether another program wrote it",
                        " could not be read after it was copied, so it cannot be told whether another program wrote it");
    }
    return *content == placed.sha256 ? std::string() : written;
}

// Why the log moved aside as `aside` may not go back beside `main` after the
// restored file could not be put in place; empty when it may. Another
// program may have written the database in the meantime, and SQLite never
// checks that a log belongs to the database beside it: it would call the
// database damaged, or play the old changes into it (#511). So the log goes
// back only beside the main file its record names: size and time first,
// then the SHA-256 of all of it (FAT times go in 2 s steps). A database that
// can be read now and could not then, or the other way round, cannot be told
// to be the same one. One whose content could be read neither time is told
// by its size and time, as they were at the move (`atMove`, this run's own
// log only): the same for a damaged file, or one another program held both
// times and did not write; neither looked at says nothing changed.
std::string whyNotBesideItsDatabase(const fs::path &main, const fs::path &aside, const std::optional<MainLook> &atMove)
{
    const std::string name = pathToUtf8(main.filename());
    const std::string written = name + " was written while it was moved aside, by another program perhaps, so the log "
                                       "may not belong to it any more";
    const std::string notReadThen = name + " could not be read when it was moved aside, so it cannot be told whether "
                                           "it is still that database";
    switch (compareWithAsideRecord(main, aside)) {
    case AsideRecordAnswer::Same:
        return {};
    case AsideRecordAnswer::Changed:
        return written;
    case AsideRecordAnswer::MainUnreadable:
        return name + " could not be read to tell whether it is still the database it belongs to";
    case AsideRecordAnswer::RecordUnreadable:
        return "what it belongs to could not be read back, so it cannot be told whether " + name
               + " is still that database";
    case AsideRecordAnswer::RecordEmpty:
        break;
    }
    if (!atMove || !mainFileRecord(main).empty()) {
        return notReadThen;
    }
    const MainLook now = lookAtMain(main);
    if (now.looked != atMove->looked) {
        return notReadThen;
    }
    return now == *atMove ? std::string() : written;
}

// A corrupted archive can still parse a perfectly plausible central
// directory -- names, sizes and mtimes are metadata the writer commits
// once, up front, and describe() / preview() never read a single content
// byte to confirm it. The only cheap, whole-archive check available
// before actually restoring is dataOffset(): it reads each entry's local
// header (tens of bytes, no file content) and confirms it is still where
// the central directory says it is. This is what caught a real archive
// where 19818 of 19828 entries -- everything except the last few files
// written -- had a well-formed central directory entry pointing at bytes
// that were, on disk, all zero: the restore ground through the whole
// plan file by file, created thousands of directories for content that
// was never coming, and only reported "9 files, but with problems" at
// the very end, past the point a person could still back out.
//
// Not a full CRC pass: that means reading the archive's entire content
// once (comparable cost to the restore itself), which is a much bigger
// ask to run before every preview. dataOffset() catches exactly the
// failure mode above -- a header that isn't there -- while staying cheap
// enough to run unconditionally.
std::size_t countUnreadableEntries(const Zip64Reader &reader)
{
    std::size_t unreadable = 0;
    for (std::size_t i = 0; i < reader.entries().size(); ++i) {
        try {
            reader.dataOffset(i);
        } catch (const ArchiveFormatError &) {
            ++unreadable;
        }
    }
    return unreadable;
}

// Every read of the backup passes through here, so one flag knows whether
// any of them failed for a read error: what the backup's drive pulled
// from under a restore looks like (#232). An entry that reads but does not
// verify throws ArchiveFormatError, which is not that.
class ReadWatchedArchiveFile final : public ArchiveFile
{
public:
    ReadWatchedArchiveFile(const ArchiveFile &file, std::shared_ptr<std::atomic<bool>> failed)
        : m_file(file), m_failed(std::move(failed))
    {
    }
    std::uint64_t size() const override
    {
        return watch([&] { return m_file.size(); });
    }
    void readAt(std::uint64_t offset, std::span<std::byte> out) const override
    {
        watch([&] {
            if (restoreArchiveReadForTesting) {
                restoreArchiveReadForTesting();
            }
            m_file.readAt(offset, out);
        });
    }
    void append(std::span<const std::byte>) override { throw ArchiveIoError("the backup is read only here"); }
    void truncate(std::uint64_t) override { throw ArchiveIoError("the backup is read only here"); }
    void barrier() override {}

private:
    template<typename F>
    auto watch(F &&f) const -> decltype(f())
    {
        try {
            return f();
        } catch (const ArchiveDiskFullError &) {
            throw;
        } catch (const ArchiveIoError &) {
            m_failed->store(true);
            throw;
        }
    }
    const ArchiveFile &m_file;
    std::shared_ptr<std::atomic<bool>> m_failed;
};

struct Opened
{
    std::unique_ptr<PosixArchiveFile> archive;
    std::unique_ptr<PosixArchiveFile> journal;
    // Whether a read of the backup failed (ReadWatchedArchiveFile), and the
    // archive read through that watch. Before `settled`, which reads it.
    std::shared_ptr<std::atomic<bool>> ioFailed = std::make_shared<std::atomic<bool>>(false);
    std::unique_ptr<ReadWatchedArchiveFile> watched;
    // Preview of an unfinished update: what the rollback will leave. Declared
    // before `reader`, which reads through it and must go first.
    std::unique_ptr<ArchiveFile> settled;
    bool rollsBackUnfinishedUpdate = false;
    std::optional<Zip64Reader> reader;
    std::optional<BackupManifest> manifest;
    std::string error;
    // The manifest is in a format version only a newer Seabass knows:
    // `error` says so, and nothing about it is damaged.
    bool newerVersion = false;
    std::size_t unreadableEntries = 0;

    enum class Journal
    {
        // Listing: read-only, and cheap, because the backup list is read over
        // and over while a backup runs. An archive that does not open from
        // its end is read as the generation its last update started from.
        List,
        // Preview of one archive: read-only, but checks everything an update
        // appended, so its figures are exactly what the restore will write.
        Preview,
        // The restore itself: with the lock, hand the journal to
        // recoverOnOpen, which rolls an unfinished update back or clears a
        // journal that outlived a finished one. Without the lock, or when
        // the archive cannot be opened for writing, read like Preview.
        Recover,
    };

    // Set by execute(): whether it holds the archive's write lock. A folder
    // nobody can write to cannot hold the lock file -- nor a backup writing
    // into it -- so the restore still reads the archive (its settled
    // generation, if an update did not finish) but rolls nothing back.
    bool canWrite = true;

    const ArchiveFile &readable() const
    {
        return settled ? static_cast<const ArchiveFile &>(*settled)
                       : watched ? static_cast<const ArchiveFile &>(*watched) : *archive;
    }

    // The journal record of an update that did not finish, if there is one.
    // Read-only: looks at the journal, never clears it. `thorough` checks the
    // bytes an update appended the way the rollback does -- an archive can
    // open from its end and still be unfinished, when an update wrote its
    // central directory and then failed its own verification.
    std::optional<JournalRecord> unfinishedUpdate(const fs::path &journalPath, bool thorough) const
    {
        if (!infrastructure::entryHoldsBytes(journalPath)) {
            return std::nullopt;
        }
        const JournalState state = journal::read(PosixArchiveFile(journalPath, PosixArchiveFile::OpenMode::ReadOnly));
        if (state.kind != JournalState::Kind::Valid) {
            return std::nullopt;  // absent, or corrupt: nothing was appended
        }
        if (archive->size() < state.record.preLength) {
            return state.record;
        }
        // Listing settles for "opens from its end": a thorough check of a
        // large first backup's journal would re-read the whole archive on
        // every pass of the list. The rare update that wrote its central
        // directory and then failed verification is listed as it opens, and
        // its preview -- thorough -- shows the rollback.
        std::vector<std::string> damagedEntries;
        bool manifestAgrees = true;
        const bool finished = thorough
            ? (verifyArchiveTail(*archive, state.record.preLength, nullptr, nullptr, &damagedEntries, &manifestAgrees)
               // The same rule recoverOnOpen applies on the recovering
               // open: a first backup (preLength 0) that opens with a
               // readable manifest is finished and kept whole, so the
               // preview describes the backup the restore will write,
               // not the empty generation the leftover journal suggests.
               || finishedFirstBackup(*archive, state.record.preLength, damagedEntries, manifestAgrees))
            : Zip64Reader::tryOpen(*archive).has_value();
        if (finished) {
            return std::nullopt;  // the update finished; only its journal outlived it
        }
        return state.record;
    }

    void readSettled(const JournalRecord &record)
    {
        if (archive->size() < record.preLength) {
            throw ArchiveIoError("the backup is shorter than its journaled pre-update length");
        }
        settled = std::make_unique<SettledArchiveView>(*watched, record.preLength);
        rollsBackUnfinishedUpdate = true;
    }

    // Opens read-only whenever it can. Preview used to open read-write and
    // recover like execute(): it could not read a write-protected backup at
    // all, and it truncated an archive a running backup was still appending
    // to -- the damage BackupAdvisorController once did to a real 12 GB
    // backup through describe(). See
    // tests/backup_archive_concurrent_reader_test.cpp.
    bool open(const fs::path &archivePath, Journal mode)
    {
        try {
            archive = std::make_unique<PosixArchiveFile>(archivePath, PosixArchiveFile::OpenMode::ReadOnly);
            const fs::path journalPath = journal::journalPathFor(archivePath);
            std::error_code ec;
            const bool journalPresent = infrastructure::entryHoldsBytes(journalPath);
            bool recovered = false;
            // Opening a link for writing would change the permissions of
            // the file it points to, and a rollback would shorten it.
            if (mode == Journal::Recover && canWrite && journalPresent
                && !refusalFor(archivePath, ArchiveAction::Recover).empty()) {
                canWrite = false;
            }
            if (mode == Journal::Recover && canWrite && journalPresent) {
                std::unique_ptr<PosixArchiveFile> writableArchive;
                std::unique_ptr<PosixArchiveFile> writableJournal;
                try {
                    writableArchive = std::make_unique<PosixArchiveFile>(archivePath, PosixArchiveFile::OpenMode::ReadWrite);
                    writableJournal = std::make_unique<PosixArchiveFile>(journalPath, PosixArchiveFile::OpenMode::ReadWrite);
                } catch (const std::exception &) {
                    // A write-protected archive (or journal) in a writable
                    // folder: roll nothing back, read what is settled.
                    canWrite = false;
                }
                if (writableArchive && writableJournal) {
                    archive = std::move(writableArchive);
                    journal = std::move(writableJournal);
                    // One pass: rolls an unfinished update back, or clears a
                    // journal that outlived a finished one (or a corrupt one).
                    recoverOnOpen(*archive, *journal, false);
                    recovered = true;
                }
            }
            watched = std::make_unique<ReadWatchedArchiveFile>(*archive, ioFailed);
            // For a link, the journal may lie beside the file it points to,
            // where an update of that file put it.
            std::vector<fs::path> journals;
            if (infrastructure::isSymlinkOrJunction(archivePath, ec) || ec) {
                const fs::path real = infrastructure::linkResolved(archivePath, ec);
                if (!ec) {
                    journals.push_back(journal::journalPathFor(real));
                }
            }
            journals.push_back(journalPath);
            for (const fs::path &candidate : journals) {
                if (recovered || settled) {
                    break;
                }
                if (std::optional<JournalRecord> record = unfinishedUpdate(candidate, mode != Journal::List)) {
                    readSettled(*record);
                }
            }
        } catch (const std::exception &e) {
            error = std::string("could not open the backup: ") + e.what();
            return false;
        }
        if (readable().size() == 0) {
            error = "the backup file is empty";
            return false;
        }
        std::string openError;
        reader = Zip64Reader::tryOpen(readable(), &openError);
        if (!reader) {
            error = "the backup is unreadable: " + openError;
            return false;
        }
        std::optional<std::size_t> manifestIndex = reader->findEntry(ManifestEntryName);
        std::string manifestError;
        if (manifestIndex) {
            try {
                // Unchecked: a restore must stay as usable with one wrong
                // byte as before the CRC check, and every file it writes is
                // checked by writeEntry anyway.
                manifest = BackupManifest::parse(reader->readEntryToStringUnchecked(*manifestIndex), &manifestError);
            } catch (const ArchiveFormatError &e) {
                manifestError = e.what();
            }
        }
        if (!manifest) {
            newerVersion = isUnsupportedManifestVersion(manifestError);
            error = newerVersion ? std::string(NewerSeabassBackupMessage)
                                 : "the backup's manifest is missing or damaged: " + manifestError;
            return false;
        }
        unreadableEntries = countUnreadableEntries(*reader);
        return true;
    }
};

// What reading a file already on the target came to.
enum class OnTarget {
    Same,       // the backup's bytes
    Differs,
    Unreadable  // the drive did not give all of them
};

struct PlannedEntry
{
    std::size_t index = 0;        // in reader.entries()
    std::string name;             // archive name
    fs::path relative;            // sanitized
    bool isDirectory = false;
    std::uint64_t size = 0;
    bool unchanged = false;       // on the target with the same size and mtime (and, for a database set, the same fingerprint); execute() also compares the content
    OnTarget content = OnTarget::Same;  // what compareContent() found of one that looked unchanged
    bool databaseMember = false;  // written last, sets kept together
    std::string setMainPath;      // databaseMember only: archive path of the set's main file
};

struct RestorePlan
{
    std::vector<PlannedEntry> directories;
    std::vector<PlannedEntry> files;  // non-DB first, then DB members grouped by set
    std::vector<std::pair<std::string, std::string>> rejected;
    std::size_t unchanged = 0;
    std::uint64_t bytesToWrite = 0;
    std::uint64_t totalBytes = 0;
    std::set<std::string> backupPaths;  // relative paths (files and dirs) the backup contains
    std::set<std::string> backupDirectories;  // the directories among them
    // The files among them, by size: the candidates an extra could be the same
    // file as (see extraIsBackupFile).
    std::multimap<std::uint64_t, fs::path> backupFilesBySize;
    // Database sets (archive path of the main file) the target holds as an
    // earlier restore of this very backup left them: the backup's database
    // with the covers made label-proof after it (restored_databases.hpp).
    // Not written again, and none of their members is an extra.
    std::set<std::string> setsAsRestored;
    // The files the record says that restore put beside them (the covers
    // it copied into the Engine library), as normalizedPathKey()s, and the
    // folders they are in: none of them is an extra either.
    std::set<std::string> filesAsRestored;
    std::set<std::string> foldersAsRestored;
    // The record as the plan took it, so the run's end keeps the covers it
    // names from this one read and not from a second that could fail.
    infrastructure::stick_backup::RestoredDatabases restoredRecord;
    // Database sets the backup holds a log of, without the database itself,
    // while the target has one: the log stays out of its way.
    std::set<std::string> setsWithoutMain;
    // Database sets left as they are on the target, with a log the backup
    // lacks: the backup did not read the whole stick, so it cannot say
    // that there was none. By main file, the names of the logs.
    std::map<std::string, std::string> setsLeftWithLog;
    // Database sets written over a log on the target the backup lacks: the
    // log goes with the old database. By main file, the names of the logs.
    std::map<std::string, std::string> setsWrittenOverLog;
    std::size_t heldBack = 0;  // files neither written nor known to be the target's: see isHeldBack()
    // Of the names the backup holds decomposed, those that go under another
    // spelling (respellings()), files and folders, and the
    // target's other spellings of those, kept and named.
    std::set<std::string> respelledPaths;
    std::set<std::string> keptSpellings;
    // Asking the target about a file failed (not "it is not there"): a
    // reason to read every file that looks unchanged (#407).
    bool targetStatFailed = false;
};

// A log goes only beside its own database. Beside the one the drive has,
// SQLite would play it into that. And a database left with a log the backup
// may have missed looks unchanged, but nobody can say that it is.
bool isHeldBack(const RestorePlan &plan, const PlannedEntry &file)
{
    return file.databaseMember
        && (plan.setsLeftWithLog.count(file.setMainPath) != 0
            || (!file.unchanged && plan.setsWithoutMain.count(file.setMainPath) != 0));
}

// The database sets a restore neither writes nor takes apart.
std::set<std::string> setsLeftAlone(const RestorePlan &plan)
{
    std::set<std::string> mains = plan.setsWithoutMain;
    for (const auto &[main, logs] : plan.setsLeftWithLog) {
        mains.insert(main);
    }
    return mains;
}

// What the plan leaves alone and what it writes.
void countPlan(RestorePlan &plan)
{
    plan.unchanged = 0;
    plan.heldBack = 0;
    plan.bytesToWrite = 0;
    for (const PlannedEntry &file : plan.files) {
        if (isHeldBack(plan, file)) {
            ++plan.heldBack;
        } else if (file.unchanged) {
            ++plan.unchanged;
        } else {
            plan.bytesToWrite += file.size;
        }
    }
}

// One bar over two kinds of work: reading what is already on the target,
// then writing what is not. Reading moves it by every byte read. How much
// there is to write is only known once all is read, as a damaged file is
// both, so writing fills whatever is left of the bar, at its own scale.
// With nothing damaged that scale is one to one. Where next to nothing was
// planned to be written, reading stops a fiftieth short: a damaged file
// would otherwise be written with the bar standing at its end.
struct RestoreBar
{
    std::uint64_t total = 0;
    std::uint64_t toRead = 0;
    std::uint64_t toWrite = 0;

    static std::uint64_t scaled(std::uint64_t done, std::uint64_t of, std::uint64_t onto)
    {
        if (done >= of) {
            return onto;
        }
        if (of == onto) {
            return done;
        }
        return std::min(onto, static_cast<std::uint64_t>(static_cast<double>(done) / static_cast<double>(of)
                                                         * static_cast<double>(onto)));
    }
    std::uint64_t readPart() const { return std::min(toRead, total - total / 50); }
    std::uint64_t reading(std::uint64_t done) const { return toRead == 0 ? 0 : scaled(done, toRead, readPart()); }
    std::uint64_t writing(std::uint64_t done) const
    {
        return readPart() + scaled(done, toWrite, total - readPart());
    }
};

// Whether this restore makes the Engine library's player links
// label-proof after writing it (see the end of execute()): onto a stick,
// labelled or not, whose label is not the backup's.
bool makesCoversLabelProof(const RestoreOptions &options, const BackupManifest &manifest)
{
    const bool targetIsStick = options.targetIsStick || !options.targetLabel.empty();
    return targetIsStick && !infrastructure::engine::sameStickLabel(options.targetLabel, manifest.stickLabel);
}

// The names of the -wal and -journal beside `main`, a database's main file
// relative to the target, on the target that are not among `backupPaths`;
// empty: none. An empty log holds nothing to play.
std::string logsBeside(const fs::path &targetRoot, const fs::path &main, const std::set<std::string> &backupPaths)
{
    std::string names;
    for (const char *suffix : {"-wal", "-journal"}) {
        fs::path log = main;
        log += suffix;
        if (backupPaths.count(pathToGenericUtf8(log)) != 0 || !databaseLogMayBeThere(targetRoot / log)) {
            continue;
        }
        std::error_code ec;
        if (fs::file_size(longPathSafe(targetRoot / log), ec) == 0 && !ec) {
            continue;
        }
        names += (names.empty() ? "" : " and ") + pathToUtf8(log.filename());
    }
    return names;
}

// The logs beside `member`, a database's main file, that the backup does not
// hold. The main file may then be the backup's to the byte, and the database
// is another one all the same: SQLite plays the log into it. A fingerprint
// knows, but Device Library Plus's database is encrypted and has none.
std::string logsTheBackupLacks(const fs::path &targetRoot, const PlannedEntry &member, const std::set<std::string> &backupPaths)
{
    return member.setMainPath == member.name ? logsBeside(targetRoot, member.relative, backupPaths) : std::string();
}

// Two files of the backup a Mac would keep as one, made where an accented
// and a decomposed spelling can lie side by side (#478, #487), by entry
// index: `refused` where their content differs, by size or SHA-256, as the
// second would be written over the first; `skipped` where it is the same
// song twice, as a restore by Seabass 1.0 of a Mac's backup left it, and
// written once. Folders are never a conflict: each file below one is
// judged by its own whole name, foldedText() of it.
struct KeptAsOne
{
    std::set<std::size_t> refused;
    std::set<std::size_t> skipped;
};

KeptAsOne namesKeptAsOne(const Zip64Reader &reader, const std::map<std::string, const ManifestRow *> &rowsByPath)
{
    KeptAsOne kept;
#if !defined(__APPLE__)
    if (!keepsTwoSpellingsAsOneForTesting) {
        return kept;
    }
#endif
    std::map<std::string, std::vector<std::size_t>> files;
    for (std::size_t i = 0; i < reader.entries().size(); ++i) {
        const CentralEntry &entry = reader.entries()[i];
        if (!entry.isDirectory && !entry.name.ends_with('/')) {
            files[foldedText(entry.name)].push_back(i);
        }
    }
    const auto same = [&](const CentralEntry &a, const CentralEntry &b) {
        const auto ra = rowsByPath.find(a.name);
        const auto rb = rowsByPath.find(b.name);
        return ra != rowsByPath.end() && rb != rowsByPath.end() && ra->second->size == rb->second->size
            && ra->second->sha256 == rb->second->sha256;
    };
    for (const auto &[key, indices] : files) {
        const CentralEntry &first = reader.entries()[indices.front()];
        // Spellings that differ in case alone are not told apart here.
        const bool twoSpellings = std::any_of(indices.begin() + 1, indices.end(), [&](std::size_t i) {
            const std::string &name = reader.entries()[i].name;
            return name != first.name && (composedPathSpelling(name) != name || composedPathSpelling(first.name) != first.name);
        });
        if (!twoSpellings) {
            continue;
        }
        const bool conflict = std::any_of(indices.begin() + 1, indices.end(),
                                          [&](std::size_t i) { return !same(first, reader.entries()[i]); });
        for (std::size_t n = 0; n < indices.size(); ++n) {
            if (conflict) {
                kept.refused.insert(indices[n]);
            } else if (n > 0) {
                kept.skipped.insert(indices[n]);
            }
        }
    }
    return kept;
}

// A backup made on a Mac holds every accented name decomposed, though the
// stick has it composed (#489). The composed spellings of the backup's names
// it holds in more than one spelling, folded: two files, each restored as it
// is (#478).
std::set<std::string> spelledTwice(const Zip64Reader &reader)
{
    std::map<std::string, std::string> seen;
    std::set<std::string> twice;
    for (const CentralEntry &entry : reader.entries()) {
        std::string name = entry.name;
        while (name.ends_with('/')) {
            name.pop_back();
        }
        const auto [first, fresh] = seen.emplace(foldedText(name), name);
        if (!fresh && first->second != name) {
            twice.insert(first->first);
        }
    }
    return twice;
}

// The names in a folder of the target; empty when it is not there, nothing
// when it could not be read.
std::optional<std::vector<std::string>> namesInFolder(const fs::path &folder)
{
    std::vector<std::string> names;
    std::error_code ec;
    infrastructure::DirectoryReader reader(folder, ec);
    if (ec) {
        return ec == std::errc::no_such_file_or_directory ? std::optional<std::vector<std::string>>(names) : std::nullopt;
    }
    fs::path child;
    while (reader.next(child, ec)) {
        names.push_back(pathToUtf8(child.filename()));
    }
    return ec ? std::nullopt : std::optional<std::vector<std::string>>(std::move(names));
}

// Where a name a backup without the mark of names as stored holds
// decomposed goes on the target, part by part: composed, the name a stick
// normally stores, and the target's other spellings of it go into `kept`.
// Judged name by name: an update that could not read every file keeps old
// decomposed rows beside new composed ones. `listings` keeps the target's
// folders as read.
std::string spellingOnTarget(const fs::path &targetRoot, const std::string &path,
                             std::map<std::string, std::optional<std::vector<std::string>>> &listings, std::set<std::string> &kept)
{
    std::string spelled;
    for (std::size_t start = 0;;) {
        const std::size_t slash = path.find('/', start);  // path-ok: a stick-relative path
        const std::string part = path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        const std::string composed = composedPathSpelling(part);
        std::string chosen = part;
        if (composed != part) {
            auto listing = listings.find(spelled);
            if (listing == listings.end()) {
                listing = listings.emplace(spelled, namesInFolder(targetRoot / seabass::pathFromUtf8(spelled))).first;
            }
            std::vector<std::string> same;
            for (const std::string &name : listing->second.value_or(std::vector<std::string>{})) {
                if (composedPathSpelling(name) == composed) {
                    same.push_back(name);
                }
            }
            chosen = composed;
            for (const std::string &name : same) {
                if (name != composed) {
                    kept.insert(spelled + name);
                }
            }
        }
        spelled += chosen;
        if (slash == std::string::npos) {
            return spelled;
        }
        spelled += '/';
        start = slash + 1;
    }
}

// One warning for the files and folders kept beside a backup file that has
// the same name with its accents stored otherwise (#489): the first three by
// name, what is below a kept folder not again.
std::string keptSpellingsWarning(const std::set<std::string> &kept)
{
    std::vector<std::string> names;
    for (const std::string &path : kept) {
        const auto below = [&path](const std::string &folder) {
            return path.starts_with(folder + "/");  // path-ok: stick-relative paths
        };
        if (std::none_of(names.begin(), names.end(), below)) {
            names.push_back(path);
        }
    }
    if (names.empty()) {
        return {};
    }
    std::string said = names.front();
    for (std::size_t i = 1; i < std::min<std::size_t>(names.size(), 3); ++i) {
        said += (i + 1 == names.size() ? " and " : ", ") + names[i];
    }
    if (names.size() > 3) {
        said += " and " + std::to_string(names.size() - 3) + " more";
    }
    return said + (names.size() == 1 ? " was kept: another file here has" : " were kept: for each, another file here has")
           + " the same name with its accents stored differently. Leave both where they are: your library may use either one.";
}

// The entries of the backup that go under another name than the archive's,
// by index (spellingOnTarget()). Not one where the backup holds the name in
// two spellings, nor one that would then share its name with another entry.
std::map<std::size_t, std::string> respellings(const Zip64Reader &reader, const fs::path &targetRoot, std::set<std::string> &kept)
{
    std::map<std::size_t, std::string> respelled;
    const std::set<std::string> twice = spelledTwice(reader);
    std::map<std::string, std::optional<std::vector<std::string>>> listings;
    std::map<std::string, int> uses;  // folded name on the target -> entries
    for (std::size_t i = 0; i < reader.entries().size(); ++i) {
        const CentralEntry &entry = reader.entries()[i];
        if (infrastructure::stick_backup::isArchiveMetadataEntry(entry.name)) {
            continue;
        }
        std::string reason;
        bool isDirectory = false;
        const std::optional<fs::path> relative = sanitizeEntryName(entry.name, hostTargetOs(), &reason, &isDirectory);
        if (!relative) {
            continue;
        }
        const std::string asStored = pathToGenericUtf8(*relative);
        std::string onTarget = asStored;
        if (composedPathSpelling(asStored) != asStored) {
            bool twin = false;
            for (std::size_t at = 0; !twin && at != std::string::npos;) {
                at = asStored.find('/', at + 1);  // path-ok: a stick-relative path
                twin = twice.count(foldedText(asStored.substr(0, at))) != 0;
            }
            if (!twin) {
                onTarget = spellingOnTarget(targetRoot, asStored, listings, kept);
            }
            if (onTarget != asStored) {
                respelled.emplace(i, onTarget);
            }
        }
        ++uses[foldedText(onTarget)];
    }
    std::erase_if(respelled, [&uses](const auto &entry) { return uses[foldedText(entry.second)] > 1; });
    return respelled;
}

// hashDbSet() hex of the database `main` as the stick had it, from the hashes
// the manifest has of its files. Nothing when the backup holds only a part of
// one, or a vacuum rewrote it since.
std::optional<std::string> contentOnStick(const BackupManifest &manifest, const std::string &main)
{
    std::vector<std::pair<std::string, infrastructure::hashing::Sha256Digest>> members;
    for (const char *suffix : {"", "-wal", "-journal"}) {
        const ManifestRow *row = manifest.findRow(main + suffix);
        if (row == nullptr) {
            continue;
        }
        if (row->salvagedFromSize != 0 || row->stickSize != 0) {
            return std::nullopt;
        }
        members.emplace_back(suffix, row->sha256);
    }
    return infrastructure::hashing::toHex(infrastructure::stick_backup::hashOfDbSet(members));
}

// Only when this restore makes the covers label-proof
// (makesCoversLabelProof()) is a database the record says an earlier
// restore of this backup made label-proof what this one would write; onto
// the backup's own stick, or into a folder, the backup's database is
// written as it is. And only a record that vouches for the target under
// the label this restore writes it for (vouchedRestoredDatabases(), the
// one test the stick list goes by too) is taken at its word.
RestorePlan planRestore(const Zip64Reader &reader, const BackupManifest &manifest, const RestoreOptions &options)
{
    RestorePlan plan;
    const fs::path &targetRoot = options.targetRoot;
    // Nor after a flush that failed (#532): the database is written again.
    plan.restoredRecord = makesCoversLabelProof(options, manifest) && !options.earlierFailedFlush
                              ? infrastructure::stick_backup::vouchedRestoredDatabases(targetRoot, options.targetLabel)
                              : infrastructure::stick_backup::RestoredDatabases{};
    const infrastructure::stick_backup::RestoredDatabases &restored = plan.restoredRecord;
    std::vector<PlannedEntry> databaseFiles;
    std::map<std::string, const ManifestRow *> rowsByPath;
    for (const ManifestRow &row : manifest.rows) {
        rowsByPath.emplace(row.path, &row);
    }
    const KeptAsOne keptAsOne = namesKeptAsOne(reader, rowsByPath);
    const RunWords forRun{options.isCopy};
    // A Mac writes the composed spelling itself.
#if !defined(__APPLE__)
    const std::map<std::size_t, std::string> respelled =
        options.namesAsStored || infrastructure::stick_backup::namesAreAsStored(reader.endComment(), manifest)
            ? std::map<std::size_t, std::string>{}
            : respellings(reader, targetRoot, plan.keptSpellings);
#endif
    for (std::size_t i = 0; i < reader.entries().size(); ++i) {
        const CentralEntry &entry = reader.entries()[i];
        if (infrastructure::stick_backup::isArchiveMetadataEntry(entry.name)) {
            continue;
        }
        std::string reason;
        bool isDirectory = false;
        std::optional<fs::path> relative = sanitizeEntryName(entry.name, hostTargetOs(), &reason, &isDirectory);
        if (!relative) {
            plan.rejected.emplace_back(entry.name, reason);
            continue;
        }
        if (keptAsOne.skipped.count(i) != 0) {
            plan.backupPaths.insert(pathToGenericUtf8(*relative));  // in the backup, so no extra
            continue;
        }
        if (keptAsOne.refused.count(i) != 0) {
            plan.backupPaths.insert(pathToGenericUtf8(*relative));  // in the backup, so no extra
            plan.rejected.emplace_back(entry.name,
                                       forRun("the backup holds two names here that differ only in accents or capitals, and "
                                              "this Mac can keep only one. Restore on a Windows or Linux computer",
                                              "the source stick has two names here that differ only in accents or capitals, "
                                              "and this Mac can keep only one. Clone it on a Windows or Linux computer"));
            continue;
        }
        PlannedEntry planned;
        planned.index = i;
        planned.name = entry.name;
        planned.isDirectory = isDirectory || entry.isDirectory;
#if !defined(__APPLE__)
        if (const auto spelled = respelled.find(i); spelled != respelled.end()) {
            relative = seabass::pathFromUtf8(spelled->second);
            plan.respelledPaths.insert(spelled->second);
        }
#endif
        planned.relative = *relative;
        plan.backupPaths.insert(pathToGenericUtf8(*relative));
        if (planned.isDirectory) {
            plan.backupDirectories.insert(pathToGenericUtf8(*relative));
            plan.directories.push_back(std::move(planned));
            continue;
        }
        plan.backupFilesBySize.emplace(entry.size, *relative);
        plan.totalBytes += entry.size;
        planned.size = entry.size;
        std::error_code ec;
        fs::path target = targetRoot / *relative;
        // A file the target lacks is no error: most restores bring some
        // back. Only a stat that failed for another reason says the drive
        // may not tell the truth about the files that look unchanged.
        const fs::file_status status = fs::status(target, ec);
        const bool missing = status.type() == fs::file_type::not_found
            || ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory;
        plan.targetStatFailed = plan.targetStatFailed || (ec && !missing);
        const bool isFile = !ec && fs::is_regular_file(status);
        std::int64_t mtime = 0;
        if (isFile) {
            std::uint64_t size = fs::file_size(target, ec);
            mtime = ec ? 0 : toUnixSeconds(fs::last_write_time(target, ec));
            plan.targetStatFailed = plan.targetStatFailed || static_cast<bool>(ec);
            if (!ec && size == entry.size
                && infrastructure::stick_backup::mtimeMatchesRecorded(entry.mtimeUnix, mtime)) {
                planned.unchanged = true;
            }
        }
        std::string filename = pathToGenericUtf8(relative->filename());
        if (const std::optional<fs::path> mainFile = engine::dbSetMainFile(relative->filename())) {
            planned.databaseMember = true;
            planned.setMainPath = entry.name.substr(0, entry.name.size() - filename.size()) + pathToGenericUtf8(*mainFile);
            // Size and mtime cannot tell a database apart from itself one
            // commit later (SQLite reuses pages; FAT keeps 2 s mtimes): a
            // set whose main file the manifest fingerprinted is unchanged
            // only when the target's fingerprint is the same.
            if (planned.setMainPath == entry.name) {
                auto row = rowsByPath.find(entry.name);
                if (row != rowsByPath.end() && !row->second->extra.empty()) {
                    const std::optional<DbSetFingerprint> live = fingerprintDbSet(target);
                    if (planned.unchanged) {
                        planned.unchanged = live && live->toHex() == row->second->extra;
                    }
                    // Not the backup's bytes, and not their size either, but
                    // exactly what a restore of this database left here: the
                    // record names this backup's fingerprint and the one the
                    // target still has, and the record vouched for the
                    // content too (the fingerprint does not move on every
                    // write). A set written since is written again as before.
                    // Two databases can have the same fingerprint: a source
                    // written once more, and a clone of it with its covers. So
                    // the content has to be the one the record names. It is
                    // not known of a backup that was compacted. A restore gives
                    // the database the time it has in the backup, so another
                    // time is another backup too (#530).
                    const auto recorded = restored.find(entry.name);
                    const bool sameTime = infrastructure::stick_backup::mtimeMatchesRecorded(entry.mtimeUnix, mtime)
                        || (row->second->stickSize != 0
                            && infrastructure::stick_backup::mtimeMatchesRecorded(row->second->stickMtimeUnix, mtime));
                    if (!planned.unchanged && live && sameTime && recorded != restored.end()
                        && infrastructure::stick_backup::holdsBackupDatabase(restored, entry.name, row->second->extra,
                                                                             live->toHex(),
                                                                             contentOnStick(manifest, entry.name).value_or(""))) {
                        plan.setsAsRestored.insert(entry.name);
                        for (const std::string &file : recorded->second.files) {
                            plan.filesAsRestored.insert(normalizedPathKey(file));
                            for (std::size_t slash = file.rfind('/'); slash != std::string::npos && slash > 0;  // path-ok: a file path
                                 slash = file.rfind('/', slash - 1)) {  // path-ok: a file path
                                plan.foldersAsRestored.insert(normalizedPathKey(file.substr(0, slash)));
                            }
                        }
                    }
                }
            }
        }
        (planned.databaseMember ? databaseFiles : plan.files).push_back(std::move(planned));
    }
    // A database set is written whole or not at all: any member that
    // changed (or a main file whose fingerprint moved) takes its
    // siblings with it.
    std::set<std::string> setsToWrite;
    std::set<std::string> mainsInBackup;
    for (PlannedEntry &member : databaseFiles) {
        if (member.setMainPath == member.name) {
            mainsInBackup.insert(member.name);
        }
        if (plan.setsAsRestored.count(member.setMainPath) != 0) {
            member.unchanged = true;
        } else if (!member.unchanged) {
            setsToWrite.insert(member.setMainPath);
        }
    }
    const bool backupReadAll = extrasStayReason(manifest).empty();
    // What a backup that ran to its end without reading everything notes it
    // did not get (#484). A log on the target it does not name, beside a
    // database it does not name, was not on the stick then: it came later.
    // Without a note, any log may be one the backup missed.
    const std::optional<infrastructure::stick_backup::NotReadNote> notRead =
        backupReadAll ? std::nullopt : infrastructure::stick_backup::notReadNoteOf(reader, manifest);
    const auto mayHaveMissed = [&notRead](const PlannedEntry &member) {
        if (!notRead) {
            return true;
        }
        const std::string main = pathToGenericUtf8(member.relative);
        return notRead->names(main) || notRead->names(main + "-wal") || notRead->names(main + "-journal");
    };
    for (const PlannedEntry &member : databaseFiles) {
        if (plan.setsAsRestored.count(member.setMainPath) != 0) {
            continue;
        }
        if (const std::string logs = logsTheBackupLacks(targetRoot, member, plan.backupPaths); !logs.empty()) {
            // The database looks like the backup's, and its log may be the
            // one the backup could not read, which this database needs.
            if (setsToWrite.count(member.setMainPath) != 0 || backupReadAll || !mayHaveMissed(member)) {
                setsToWrite.insert(member.setMainPath);
                plan.setsWrittenOverLog.emplace(member.name, logs);
            } else {
                plan.setsLeftWithLog.emplace(member.name, logs);
            }
        }
    }
    for (const PlannedEntry &member : databaseFiles) {
        if (mainsInBackup.count(member.setMainPath) != 0) {
            continue;
        }
        const fs::path main = targetRoot / member.relative.parent_path() / seabass::pathFromUtf8(member.setMainPath).filename();
        std::error_code mainEc;
        if (fs::symlink_status(longPathSafe(main), mainEc).type() != fs::file_type::not_found) {
            plan.setsWithoutMain.insert(member.setMainPath);
        }
    }
    for (PlannedEntry &member : databaseFiles) {
        if (setsToWrite.count(member.setMainPath) != 0) {
            member.unchanged = false;
        }
    }
    auto byName = [](const PlannedEntry &a, const PlannedEntry &b) { return a.name < b.name; };
    std::sort(plan.directories.begin(), plan.directories.end(), byName);
    std::sort(plan.files.begin(), plan.files.end(), byName);
    // Database members sort by name too, which keeps X.db, X.db-journal,
    // X.db-wal adjacent -- one set is written without other files between.
    std::sort(databaseFiles.begin(), databaseFiles.end(), byName);
    plan.files.insert(plan.files.end(), databaseFiles.begin(), databaseFiles.end());
    countPlan(plan);
    return plan;
}

// Reads the file at `path` and compares it with what the backup recorded
// for it.
OnTarget contentOnTarget(const fs::path &path, const CentralEntry &entry, const ManifestRow *row,
                         const RestoreOptions &options, const std::function<void(std::uint64_t)> &progress)
{
    std::ifstream in(longPathSafe(path), std::ios::binary);
    if (!in) {
        return OnTarget::Unreadable;
    }
    const bool failsForTest = options.targetReadFailsForTesting && options.targetReadFailsForTesting(path);
    // As in writeEntry(): a thread per small file costs more than it saves.
    constexpr std::uint64_t HashOnThreadFrom = 1u << 20;
    infrastructure::hashing::BackgroundChecksum checksum(
        8u << 20, infrastructure::hashing::Sha256::Implementation::Automatic, entry.size >= HashOnThreadFrom);
    std::vector<char> buffer(static_cast<std::size_t>(
        std::clamp<std::uint64_t>(entry.size, 1, std::max<std::size_t>(options.chunkSize, 1))));
    std::uint64_t read = 0;
    while (in && !options.cancel.cancelled()) {
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto got = static_cast<std::size_t>(in.gcount());
        if (got == 0) {
            break;
        }
        checksum.feed(std::as_bytes(std::span<const char>(buffer.data(), got)));
        read += got;
        progress(read);
        if (failsForTest) {
            in.setstate(std::ios::badbit);
        }
    }
    const infrastructure::hashing::Checksums sums = checksum.finish();
    // It had the backup's size when it was planned, so one that ends early
    // did not give its bytes either.
    if (in.bad() || read < entry.size) {
        return OnTarget::Unreadable;
    }
    const bool same = read == entry.size && (row != nullptr ? sums.sha256 == row->sha256 : sums.crc32 == entry.crc32);
    return same ? OnTarget::Same : OnTarget::Differs;
}

// Reads every file the plan would leave alone, and plans the ones that do
// not hold the backup's bytes to be written: a bad sector or a stick pulled
// in the middle of a write changes neither size nor mtime (#373). A
// database member takes its whole set with it. `compared` is told how many
// files and bytes have been looked at so far, right or not. False when it
// stopped early: it was cancelled, or the target went away.
bool compareContent(RestorePlan &plan, const Zip64Reader &reader, const BackupManifest &manifest,
                    const RestoreOptions &options,
                    const std::function<void(const PlannedEntry &, std::size_t, std::uint64_t)> &compared)
{
    std::map<std::string, const ManifestRow *> rowsByPath;
    for (const ManifestRow &row : manifest.rows) {
        rowsByPath.emplace(row.path, &row);
    }
    std::set<std::string> setsToWrite;
    std::size_t files = 0;
    std::uint64_t bytes = 0;
    for (PlannedEntry &file : plan.files) {
        if (!file.unchanged) {
            continue;
        }
        // A database an earlier restore made label-proof is not the
        // backup's bytes and is not meant to be.
        if (!file.databaseMember || plan.setsAsRestored.count(file.setMainPath) == 0) {
            compared(file, files, bytes);
            const auto row = rowsByPath.find(file.name);
            file.content = contentOnTarget(
                options.targetRoot / file.relative, reader.entries()[file.index],
                row == rowsByPath.end() ? nullptr : row->second, options,
                [&](std::uint64_t read) { compared(file, files, bytes + std::min(read, file.size)); });
            if (options.cancel.cancelled()) {
                return false;
            }
            if (file.content != OnTarget::Same) {
                std::error_code ec;
                if (!fs::is_directory(options.targetRoot, ec)) {
                    return false;
                }
                file.unchanged = false;
                if (file.databaseMember) {
                    setsToWrite.insert(file.setMainPath);
                }
            }
        }
        ++files;
        bytes += file.size;
        compared(file, files, bytes);
    }
    for (PlannedEntry &file : plan.files) {
        if (file.databaseMember && setsToWrite.count(file.setMainPath) != 0) {
            file.unchanged = false;
            // Another database after all, written over its log.
            if (const auto left = plan.setsLeftWithLog.find(file.setMainPath); left != plan.setsLeftWithLog.end()) {
                plan.setsWrittenOverLog.insert(*left);
                plan.setsLeftWithLog.erase(left);
            }
        }
    }
    countPlan(plan);
    return true;
}

// What exact mode removes: everything on the target the backup does not hold.
//
// Compared by normalizedPathKey, not byte for byte, and only file with file,
// directory with directory. DJ sticks are exFAT or FAT32, where
// "Contents/ARTBAT" and "Contents/Artbat" are one folder: a byte-exact list
// called the stick's spelling of a file the restore had just written an extra
// and deleted it. The folding is an approximation of what a filesystem treats
// as one name, though -- extraIsBackupFile asks the filesystem itself before
// anything is removed.
//
// The folders holding the stick's own write lock are not extras either: the
// walk skips the lock file itself, so they are never empty and removing them
// could only fail.
// Whether `a` and `b` are one file on the target. Two files when either is
// not there (before the writes the backup's spelling may not be yet).
// Nothing when the filesystem could not say: a failing drive, a name it
// cannot look at. Never "two files" for an error, since that answer
// removes one (#232).
std::optional<bool> sameFileOnTarget(const fs::path &a, const fs::path &b)
{
    if (restoreLookFailsForTesting && restoreLookFailsForTesting(a)) {
        return std::nullopt;
    }
    const infrastructure::Looked atA = infrastructure::lookAt(a);
    const infrastructure::Looked atB = infrastructure::lookAt(b);
    if (atA.notThere() || atB.notThere()) {
        return false;
    }
    if (atA.cannotTell() || atB.cannotTell()) {
        return std::nullopt;
    }
    std::error_code ec;
    const bool same = fs::equivalent(longPathSafe(a), longPathSafe(b), ec);
    if (ec) {
        return std::nullopt;
    }
    return same;
}

// `undecided`: what matched a backup file only after folding and could not
// be compared with it; kept, as it may be the restored file itself.
// `keptSpellings`: what matched one with its accents stored otherwise; kept,
// it may be the library's file or another (#489).
std::vector<std::string> extrasOnTarget(const fs::path &targetRoot, const RestorePlan &plan,
                                        std::vector<std::string> *restoreLeftovers = nullptr,
                                        std::vector<std::string> *undecided = nullptr,
                                        std::set<std::string> *keptSpellings = nullptr,
                                        std::vector<std::string> *shmFiles = nullptr)
{
    // Key -> the backup's own spelling, so a match that is only a match
    // after folding can be put to the filesystem (below).
    std::map<std::string, std::string> fileKeys;
    std::map<std::string, std::string> directoryKeys;
    for (const std::string &path : plan.backupPaths) {
        (plan.backupDirectories.count(path) != 0 ? directoryKeys : fileKeys).emplace(normalizedPathKey(path), path);
    }
    const std::string lockPath = "Seabass/backups/.write.lock";
    const std::string recordPath(infrastructure::stick_backup::RestoredDatabasesPath);
    std::set<std::string> asRestoredKeys;
    for (const std::string &main : plan.setsAsRestored) {
        asRestoredKeys.insert(normalizedPathKey(main));
    }
    std::vector<std::string> extras;
    TreeWalk walk = walkStickTree(targetRoot, CancellationToken::none());
    if (restoreLeftovers != nullptr) {
        *restoreLeftovers = walk.restoreLeftovers;
    }
    // No walk lists a -shm as a file of the stick, so none is counted. It is
    // of no use without its database: the removal takes it once that is gone.
    if (shmFiles != nullptr) {
        for (const std::string &shm : walk.shmFiles) {
            const std::string main = shm.substr(0, shm.size() - std::string_view("-shm").size());
            if (fileKeys.count(normalizedPathKey(main)) == 0) {
                shmFiles->push_back(shm);
            }
        }
    }
    for (const TreeEntry &entry : walk.entries) {
        const std::string &path = entry.relativePath;
        if (plan.backupPaths.count(path) != 0 && (plan.backupDirectories.count(path) != 0) == entry.isDirectory) {
            continue;  // the backup's own name, also where it holds another spelling of it
        }
        const std::map<std::string, std::string> &keys = entry.isDirectory ? directoryKeys : fileKeys;
        if (const auto match = keys.find(normalizedPathKey(path)); match != keys.end()) {
            // The backup's spelling, or another the filesystem resolves to
            // the same file: on exFAT "CONTENTS/B.MP3" is the backup's
            // "Contents/b.mp3". On a case-sensitive filesystem the two are
            // separate files and the variant is a stale extra; skipping it
            // on the key alone made an exact restore there not exact.
            if (match->second == path) {
                continue;
            }
            const std::optional<bool> same = sameFileOnTarget(targetRoot / seabass::pathFromUtf8(path),
                                                              targetRoot / seabass::pathFromUtf8(match->second));
            if (!same) {
                if (undecided != nullptr) {
                    undecided->push_back(path);
                }
                continue;
            }
            if (*same) {
                continue;
            }
            // The same name with its accents stored the other way, also in
            // another case: the library's file, or a second one. Kept (#489).
            if (composedPathSpelling(path) != path || composedPathSpelling(match->second) != match->second
                || plan.respelledPaths.count(match->second) != 0) {
                if (keptSpellings != nullptr) {
                    keptSpellings->insert(path);
                }
                continue;
            }
        }
        if (entry.isDirectory
            && (lockPath.compare(0, path.size() + 1, path + "/") == 0
                || recordPath.compare(0, path.size() + 1, path + "/") == 0
                || plan.foldersAsRestored.count(normalizedPathKey(path)) != 0)) {
            continue;
        }
        if (!entry.isDirectory && plan.filesAsRestored.count(normalizedPathKey(path)) != 0) {
            continue;
        }
        // A -wal or -journal beside a database the target holds as a
        // restore of this backup left it is part of that database.
        if (!entry.isDirectory && !asRestoredKeys.empty()) {
            const std::size_t slash = path.rfind('/');  // path-ok: a file path
            const std::string dir = slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
            const auto main = engine::dbSetMainFile(seabass::pathFromUtf8(path.substr(dir.size())));
            if (main && asRestoredKeys.count(normalizedPathKey(dir + pathToGenericUtf8(*main))) != 0) {
                continue;
            }
        }
        extras.push_back(path);
    }
    return extras;
}

// Takes these databases and their -wal, -journal and -shm out of the extras.
void dropSetsFromExtras(std::vector<std::string> &extras, const std::set<std::string> &mains)
{
    std::set<std::string> keys;
    for (const std::string &main : mains) {
        keys.insert(normalizedPathKey(main));
    }
    std::erase_if(extras, [&keys](const std::string &extra) {
        // Stick-relative, forward slashes, UTF-8: split as a string, not
        // through fs::path.
        const std::size_t slash = extra.rfind('/');  // path-ok: a file path
        const std::string dir = slash == std::string::npos ? std::string() : extra.substr(0, slash + 1);
        const auto main = engine::dbSetMainFile(seabass::pathFromUtf8(extra.substr(dir.size())));
        return main && keys.count(normalizedPathKey(dir + pathToGenericUtf8(*main))) != 0;
    });
}

// Whether the extra at `extraPath` is, on this filesystem, the very same file
// as one the backup holds -- a name the filesystem folds together that
// normalizedPathKey does not (letters beyond its tables, Greek final sigma,
// NFC against NFD on macOS). Asked just before removal, after the restore has
// written: removing it would remove the restored file. Nothing when the
// filesystem could not say, and the extra is kept then (#232).
std::optional<bool> extraIsBackupFile(const fs::path &targetRoot, const fs::path &extraPath, const RestorePlan &plan)
{
    if (restoreLookFailsForTesting && restoreLookFailsForTesting(extraPath)) {
        return std::nullopt;
    }
    const infrastructure::Looked looked = infrastructure::lookAt(extraPath);
    if (looked.cannotTell()) {
        return std::nullopt;
    }
    if (!looked.isFile()) {
        return false;  // gone by now, or no plain file: no backup file either
    }
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(longPathSafe(extraPath), ec);
    if (ec) {
        return std::nullopt;
    }
    bool unsure = false;
    const auto [first, last] = plan.backupFilesBySize.equal_range(static_cast<std::uint64_t>(size));
    for (auto it = first; it != last; ++it) {
        const std::optional<bool> same = sameFileOnTarget(extraPath, targetRoot / it->second);
        if (same && *same) {
            return true;
        }
        unsure = unsure || !same;
    }
    return unsure ? std::nullopt : std::optional<bool>(false);
}

using infrastructure::backup::availableBytes;

// Streams one database set member to `destination` via a temporary
// sibling (every other file goes through writeInPlace()), verifying
// both the CRC from the central directory and the SHA-256 from the
// manifest on what was read, flushing, then renaming into place and
// restoring the mtime. With `replaceSidecars` (a database main file), the
// destination's -wal, -journal and -shm are moved aside before the rename,
// the move made durable first, and removed once the new file is in place;
// if the rename fails they are put back. A sidecar left aside that cannot
// be removed afterwards goes into `warnings`. `logsKeptAside` is set when
// they were left there because the drive did not confirm the new file.
// Each of `logMarks` (the temporary names of the set's own logs, which
// the backup has) is made, if not there yet, and flushed right before the
// rename: until that log is written, it marks the database as standing
// without it (#481, #518). `marksMade` gets the ones this run made. `keptAsides` gets
// the logs kept aside and named in the error when the database could not be
// placed (#511): the sweep does not name them again. `placedMain`, for
// the backup's own log of a database this run placed, is that database as
// placed: the log goes in only beside it unchanged, and never over a log
// that is there; otherwise it stays under its temporary name, the mark
// (#511), and `keptApart` is set: the error names it, the sweep does not.
// Returns an error message or empty.
std::string writeEntry(const RunWords &forRun, const Zip64Reader &reader, const PlannedEntry &planned, const ManifestRow *row,
                       const fs::path &destination, std::size_t chunkSize,
                       const std::function<void(std::uint64_t)> &progress, bool replaceSidecars = false, std::vector<std::string> *warnings = nullptr,
                       bool *logsKeptAside = nullptr, const std::vector<fs::path> &logMarks = {},
                       std::vector<fs::path> *marksMade = nullptr,
                       std::vector<fs::path> *keptAsides = nullptr, const PlacedMain *placedMain = nullptr,
                       bool *keptApart = nullptr)
{
    const CentralEntry &entry = reader.entries()[planned.index];
    if (row == nullptr) {
        return entry.name + forRun(" is not described by the backup's manifest; not restored",
                                   " is not described by the backup's manifest; not copied");
    }
    if (const std::error_code doubt = infrastructure::doubtAboutName(destination)) {
        return "could not write " + entry.name + ": " + doubt.message();
    }
    fs::path temp = destination;
    temp += std::string(TempSuffix);
    std::error_code ec;
    fs::remove(longPathSafe(temp), ec);
    bool damaged = false;
    try {
        {
            PosixArchiveFile out(longPathSafe(temp), PosixArchiveFile::OpenMode::ReadWrite);
            // The temp file belongs to this function alone and must start
            // empty, but ReadWrite opens without truncating (OPEN_ALWAYS /
            // O_CREAT, which ArchiveUpdater depends on to resume an existing
            // archive). Truncating here is what makes the entry correct,
            // rather than the remove above having worked -- and that remove
            // cannot be relied on: on Windows a destination past MAX_PATH
            // makes the unprefixed fs::remove fail while *reporting success*
            // in its error_code, so a leftover temp survives and append()
            // starts at its end, writing the entry after the stale bytes.
            //
            // Nothing downstream would catch that. The CRC, the SHA-256 and
            // the byte count are all computed over the bytes read out of the
            // archive, never over the file on disk, so all three still match,
            // the corrupt file is renamed into place, and the restore reports
            // Restored with no warning at all.
            out.truncate(0);
            // CRC-32 and SHA-256 run on a second thread while this one
            // writes; the sums are compared below, before anything is
            // renamed, exactly as when they were computed inline. An
            // exception out of the read or the write drops the hashing
            // thread's queue in the destructor.
            // A small entry (most ANLZ and artwork files) is hashed inline:
            // a thread per file would cost more than the hash saves.
            constexpr std::uint64_t HashOnThreadFrom = 1u << 20;
            infrastructure::hashing::BackgroundChecksum checksum(
                8u << 20, infrastructure::hashing::Sha256::Implementation::Automatic, entry.size >= HashOnThreadFrom);
            std::uint64_t written = 0;
            reader.readEntry(
                planned.index,
                [&](std::span<const std::byte> piece) {
                    checksum.feed(piece);
                    out.append(piece);
                    written += piece.size();
                    if (progress) {
                        progress(written);
                    }
                },
                chunkSize);
            const infrastructure::hashing::Checksums sums = checksum.finish();
            damaged = sums.crc32 != entry.crc32 || written != entry.size || sums.sha256 != row->sha256;
            if (!damaged) {
                out.barrier();
                infrastructure::WorkCounters::instance().noteFileFlush();
            }
        }
        if (damaged) {
            // Removed once `out` is closed: Windows cannot remove an open file.
            fs::remove(longPathSafe(temp), ec);
            return "backup data for " + entry.name
                   + forRun(" is damaged (checksum mismatch); not restored", " is damaged (checksum mismatch); not copied");
        }
        // A database main file never lands beside the destination's own
        // -wal, -journal or -shm: they belong to the database being
        // replaced, and SQLite would replay the old log's pages over the
        // restored file on its next open (the restore undone, or, when the
        // page layout differs, a malformed database). Moved aside under a
        // name SQLite never looks at, and that move flushed to the
        // directory before the rename below: FAT and exFAT can otherwise
        // persist the rename without it. A crash in between leaves the old
        // main file without its log (consistent as of its last
        // checkpoint, with the log still there under the aside name), never
        // the new one with it.
        //
        // Before a -wal or -journal is moved, a record of the main file it
        // belongs to is written beside it and flushed: the log goes back
        // under its name only beside that same main file (see
        // mainMatchesAsideRecord), never beside one placed since.
        //
        // A log an earlier, stopped restore left aside is taken along: it
        // goes once the main file is placed. A live log beside it is moved
        // under a second aside name (with its own record), so neither is
        // overwritten and the database can still be restored.
        struct MovedAside
        {
            fs::path side;
            fs::path aside;
            bool movedNow = false;   // moved by this run: it is the live log, and goes back first
            bool mayPutBack = true;  // false: its main file is not the one its record names
            bool isBack = false;     // put back under its own name
            std::optional<MainLook> atMove = std::nullopt;  // the main file's size and time at this run's move
        };
        std::vector<MovedAside> movedAside;
        // A log kept aside because the database beside it may not be the one
        // it belongs to any more, or because another program took its name
        // meanwhile (#511); and whether one of those is this run's own.
        bool keptInDoubt = false;
        bool ownInDoubt = false;
        int inDoubt = 0;
        // Puts back what may go back: this run's own first, then one an
        // earlier run left whose record named the main file here when it
        // was taken along, the second aside (the newer) before the first,
        // and each only beside the database its record names, asked right
        // before its rename (whyNotBesideItsDatabase()): another program may
        // have written it since. Never over a name another program took
        // meanwhile, its own or the other log's: renameNoReplace(). On most
        // drives that cannot replace; on a Mac with FAT or exFAT, and on
        // drivers without the flag, it is a look and then a rename, a gap
        // of microseconds that cannot be made smaller from here. Between the
        // check and the rename a write to the database is not seen: a rename
        // cannot depend on content, so that narrower window stays. The -shm
        // goes back only with its -wal, else it is dropped: SQLite rebuilds
        // it. Names in `kept` the logs that stay aside, and adds them to
        // `keptAsides`: said there, the sweep does not name them again.
        auto putBack = [&](std::string *kept) {
            bool allBack = true;
            bool walBack = false;
            for (const bool now : {true, false}) {
                for (MovedAside &moved : movedAside) {
                    if (moved.movedNow != now) {
                        continue;
                    }
                    const bool isShm = engine::endsWith(pathToUtf8(moved.side), "-shm");
                    std::error_code backEc;
                    if (isShm) {
                        std::string dropFailure;
                        if (walBack) {
                            const NoReplaceRename shmBack = renameNoReplace(moved.aside, moved.side);
                            if (shmBack.status == NoReplaceRename::Status::Renamed) {
                                moved.isBack = true;
                                if (shmBack.oldNameRemains) {
                                    infrastructure::removeEntry(moved.aside, dropFailure);
                                }
                                continue;
                            }
                        }
                        infrastructure::removeEntry(moved.aside, dropFailure);
                        continue;
                    }
                    const fs::file_type sideType = fs::symlink_status(longPathSafe(moved.side), backEc).type();
                    // The other log's name: one there now that this run did
                    // not put back does not belong with this one.
                    fs::path otherLog = destination;
                    otherLog += engine::endsWith(pathToUtf8(moved.side), "-wal") ? "-journal" : "-wal";
                    const bool otherBack = std::any_of(movedAside.begin(), movedAside.end(), [&](const MovedAside &m) {
                        return m.isBack && m.side == otherLog;
                    });
                    const bool otherThere =
                        !otherBack && fs::symlink_status(longPathSafe(otherLog), backEc).type() != fs::file_type::not_found;
                    bool taken = sideType != fs::file_type::not_found || otherThere;
                    const std::string doubt = moved.mayPutBack && !taken
                                                  ? whyNotBesideItsDatabase(destination, moved.aside, moved.atMove)
                                                  : std::string();
                    std::string renameError;
                    if (moved.mayPutBack && !taken && doubt.empty()) {
                        if (restorePutBackHookForTesting) {
                            restorePutBackHookForTesting(moved.side);
                        }
                        const NoReplaceRename back = renameNoReplace(moved.aside, moved.side);
                        if (back.status == NoReplaceRename::Status::Renamed) {
                            std::string recordFailure;
                            if (back.oldNameRemains && !infrastructure::removeEntry(moved.aside, recordFailure)
                                && warnings != nullptr) {
                                warnings->push_back(entry.name + ": " + pathToUtf8(moved.aside.filename())
                                                    + " is a second name of " + pathToUtf8(moved.side.filename())
                                                    + " now and could not be removed: " + recordFailure);
                            }
                            infrastructure::removeEntry(asideRecordPath(moved.aside), recordFailure);
                            moved.isBack = true;
                            walBack = walBack || engine::endsWith(pathToUtf8(moved.side), "-wal");
                            continue;
                        }
                        taken = back.status == NoReplaceRename::Status::TargetExists;
                        renameError = back.error;
                    }
                    if (now) {
                        allBack = false;
                    }
                    // Kept with its record: a later restore or backup reads
                    // it, and finds whether it names the main file there.
                    // This run's own log whose name another program took is
                    // as much a sign that one is at work.
                    if (!doubt.empty() || (moved.movedNow && taken)) {
                        keptInDoubt = true;
                        ownInDoubt = ownInDoubt || moved.movedNow;
                        ++inDoubt;
                        // Said in its record, for the next backup: the
                        // database may lack this log, and is not taken
                        // whole while it waits there.
                        const fs::path record = asideRecordPath(moved.aside);
                        std::ifstream in(longPathSafe(record), std::ios::binary);
                        if (in) {
                            const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                            in.close();
                            const std::string marked = withKeptInDoubtLine(text);
                            std::error_code goneEc;
                            if (marked != text && !infrastructure::writeFileDurablyAtomic(pathToUtf8(record), marked)
                                && warnings != nullptr
                                && fs::exists(longPathSafe(destination.parent_path()), goneEc)) {
                                warnings->push_back(entry.name + ": what " + pathToUtf8(moved.aside.filename())
                                                    + forRun(" is kept aside for could not be noted beside it, so a backup of the stick "
                                                             "may take the database without it. Restore again before you back the stick up",
                                                             " is kept aside for could not be noted beside it, so a backup of the stick "
                                                             "may take the database without it. Clone again before you back the stick up"));
                            }
                        }
                    }
                    if (kept != nullptr) {
                        if (keptAsides != nullptr) {
                            keptAsides->push_back(moved.aside);
                        }
                        // Each with its own reason: a log whose record
                        // matched is kept only because its name is taken.
                        const std::string why = !doubt.empty()       ? doubt
                                                : !moved.mayPutBack ? "nothing says it belongs to the database here"
                                                : taken && otherThere
                                                    ? pathToUtf8(otherLog.filename())
                                                          + " is there, made by another program perhaps"
                                                : taken && sideType == fs::file_type::none
                                                    ? pathToUtf8(moved.side.filename()) + " could not be looked at"
                                                : taken ? pathToUtf8(moved.side.filename()) + " is there again"
                                                              + (moved.movedNow ? ", made by another program perhaps" : "")
                                                                    : "it could not be renamed back (" + renameError + ")";
                        *kept += (kept->empty() ? "" : ", ") + pathToUtf8(moved.aside.filename()) + " ("
                                 + (moved.movedNow ? std::string()
                                                  : forRun("left by an earlier restore that stopped; ",
                                                           "left by an earlier restore or copy that stopped; ")) + why + ")";
                    }
                }
            }
            if (!movedAside.empty()) {
                infrastructure::fsyncDirectoryContaining(pathToUtf8(destination));
            }
            return allBack;
        };
        // What went back under its own name: this run's logs, then each one
        // an earlier restore left, with where it was.
        auto namesPutBack = [&]() {
            std::string names;
            for (const MovedAside &moved : movedAside) {
                if (moved.movedNow && moved.isBack && !engine::endsWith(pathToUtf8(moved.side), "-shm")) {
                    names += (names.empty() ? "" : ", ") + pathToUtf8(moved.side.filename());
                }
            }
            std::string said = names.empty() ? std::string() : "; " + names + " beside it put back";
            for (const MovedAside &moved : movedAside) {
                if (!moved.movedNow && moved.isBack) {
                    said += "; " + pathToUtf8(moved.side.filename()) + " put back from "
                            + pathToUtf8(moved.aside.filename())
                            + forRun(", left by an earlier restore that stopped", ", left by an earlier restore or copy that stopped");
                }
            }
            return said;
        };
        // What to do about what was kept aside: restoring again replaces the
        // library, and the changes in the logs kept aside with it (the next
        // restore that places it removes them).
        auto advice = [&](bool keptSome) {
            std::error_code goneEc;
            if (keptSome && !fs::exists(longPathSafe(destination.parent_path()), goneEc)) {
                return forRun(". The stick was taken out. Plug it in again, then restore again",
                              ". The stick was taken out. Plug it in again, then clone again");
            }
            if (keptInDoubt) {
                const std::string logs = inDoubt > 1 ? "logs" : "log";
                return ". Another program may have changed " + entry.name + " meanwhile, so Seabass left it as it is"
                       + (ownInDoubt ? ", without the changes in its " + logs + " kept aside" : std::string())
                       + ". Don't use the stick in players, " + std::string(domain::product_names::kRekordbox) + " or "
                       + std::string(domain::product_names::kEngineDj)
                       + forRun(" yet. Close other programs that use it, then restore again. That replaces the library with "
                                "the one in the backup, and the changes in the ",
                                " yet. Close other programs that use it, then clone again. That replaces the library with "
                                "the one from the source stick, and the changes in the ")
                       + logs + " kept aside with it";
            }
            return keptSome ? forRun(". What is kept aside stays where no program reads it; restoring again removes it",
                                     ". What is kept aside stays where no program reads it; cloning again removes it")
                            : std::string();
        };
        auto refuse = [&](const std::string &why) {
            std::string kept;
            putBack(&kept);
            fs::remove(longPathSafe(temp), ec);
            return forRun("could not restore ", "could not copy ") + entry.name + ": " + why
                   + forRun("; not restored", "; not copied") + namesPutBack()
                   + (kept.empty() ? std::string() : "; kept aside: " + kept) + advice(!kept.empty());
        };
        const auto step = [&destination]() {
            if (restoreDatabaseStepHookForTesting) {
                restoreDatabaseStepHookForTesting(destination);
            }
        };
        step();
        if (replaceSidecars) {
            for (const char *suffix : {"-wal", "-journal", "-shm"}) {
                const bool isLog = std::string_view(suffix) != "-shm";
                fs::path side = destination;
                side += suffix;
                fs::path aside = side;
                aside += std::string(SidecarAsideSuffix);
                fs::path secondAside = side;
                secondAside += std::string(infrastructure::stick_backup::RestoreSecondAsideSuffix);
                std::error_code existsEc;
                // A log the drive will not tell about counts as there: moving
                // it then fails, and the database is not restored beside it.
                // An -shm holds nothing of the database.
                const fs::file_status sideStatus = fs::symlink_status(longPathSafe(side), existsEc);
                const bool sideThere = isLog ? sideStatus.type() != fs::file_type::not_found : fs::exists(sideStatus);
                const bool asideThere = fs::exists(fs::symlink_status(longPathSafe(aside), existsEc));
                const bool secondThere = fs::exists(fs::symlink_status(longPathSafe(secondAside), existsEc));
                if (!isLog) {
                    // An index SQLite rebuilds: nothing in it to keep.
                    for (const fs::path &stale : {aside, secondAside}) {
                        std::string staleFailure;
                        if (!removeAsideAndRecord(stale, staleFailure) && warnings != nullptr) {
                            warnings->push_back(entry.name + ": " + pathToUtf8(stale.filename())
                                                + forRun(", left by an earlier restore, could not be removed: ",
                                                         ", left by an earlier restore or copy, could not be removed: ")
                                                + staleFailure);
                        }
                    }
                } else {
                    if (asideThere && secondThere && sideThere) {
                        // Three logs of one database: a live one and two an
                        // earlier restore left. There is no free name to
                        // move the live one to.
                        return refuse(pathToUtf8(side.filename()) + ", " + pathToUtf8(aside.filename()) + " and "
                                      + pathToUtf8(secondAside.filename())
                                      + forRun(" are beside it, left by earlier restores that stopped, and any could hold "
                                               "the database's latest changes; all kept",
                                               " are beside it, left by earlier restores or copies that stopped, and any "
                                               "could hold the database's latest changes; all kept"));
                    }
                    if (secondThere && !asideThere && sideThere) {
                        // A second aside alone beside a live log: it moves to
                        // the first name, record first, so the live log can
                        // take the second and the second stays the newer.
                        // Stopped in between, each is still under a name
                        // the sweep reads, and one without its record is
                        // kept, never put back.
                        std::error_code shiftEc;
                        fs::rename(longPathSafe(asideRecordPath(secondAside)), longPathSafe(asideRecordPath(aside)), shiftEc);
                        shiftEc.clear();
                        fs::rename(longPathSafe(secondAside), longPathSafe(aside), shiftEc);
                        if (shiftEc) {
                            // The log stays where it was: its record goes
                            // back beside it.
                            std::error_code recordEc;
                            fs::rename(longPathSafe(asideRecordPath(aside)), longPathSafe(asideRecordPath(secondAside)), recordEc);
                            return refuse(pathToUtf8(secondAside.filename()) + forRun(", left by an earlier restore that stopped, could not be renamed to make room for ",
                                                   ", left by an earlier restore or copy that stopped, could not be renamed to "
                                                   "make room for ")
                                          + pathToUtf8(side.filename())
                                          + " (" + shiftEc.message() + "); both kept");
                        }
                        infrastructure::fsyncDirectoryContaining(pathToUtf8(destination));
                        movedAside.push_back({side, aside, false, mainMatchesAsideRecord(destination, aside)});
                    }
                    // The second aside, when there, is the newer: taken
                    // first, so it is the one put back first.
                    if (secondThere && (asideThere || !sideThere)) {
                        movedAside.push_back({side, secondAside, false, mainMatchesAsideRecord(destination, secondAside)});
                    }
                    if (asideThere) {
                        movedAside.push_back({side, aside, false, mainMatchesAsideRecord(destination, aside)});
                    }
                }
                if (!sideThere) {
                    continue;
                }
                // The first name is taken now if either aside was there.
                const fs::path to = (isLog && (asideThere || secondThere)) ? secondAside : aside;
                // Its size and time with the record: for a database whose
                // content cannot be read, they tell at the put-back (#511).
                const MainLook atMove = lookAtMain(destination);
                if (isLog && !infrastructure::writeFileDurablyAtomic(pathToUtf8(asideRecordPath(to)),
                                                                     mainFileRecord(destination))) {
                    return refuse("what " + pathToUtf8(side.filename())
                                  + " beside it belongs to could not be noted before moving it aside");
                }
                step();
                std::error_code moveEc;
                fs::rename(longPathSafe(side), longPathSafe(to), moveEc);
                if (moveEc) {
                    std::string recordFailure;
                    infrastructure::removeEntry(asideRecordPath(to), recordFailure);
                    if (moveEc == std::errc::no_such_file_or_directory) {
                        continue;  // it is not there after all
                    }
                    return refuse(pathToUtf8(side.filename()) + " beside it could not be moved aside ("
                                  + moveEc.message() + ")"
                                  + (isLog ? forRun(", and its contents would be replayed over the restored database",
                                                   ", and its contents would be replayed over the copied database")
                                          : std::string()));
                }
                movedAside.push_back({side, to, true, true, false, atMove});
                step();
            }
            if (std::error_code flushEc;
                !movedAside.empty() && !infrastructure::fsyncDirectoryContaining(pathToUtf8(destination), &flushEc)) {
                // The drive may still have the old log under its own name.
                return refuse("the drive did not confirm that the files beside it were moved aside (" + flushEc.message() + ")");
            }
        }
        for (const fs::path &logMark : logMarks) {
            // An older one, a restore before this one left, stays as it is.
            std::error_code markEc;
            if (!fs::exists(fs::symlink_status(longPathSafe(logMark), markEc))) {
                std::ofstream(longPathSafe(logMark), std::ios::binary | std::ios::trunc);
                if (!fs::exists(fs::symlink_status(longPathSafe(logMark), markEc))) {
                    return refuse("what it stands without until its log is written could not be noted");
                }
                if (marksMade != nullptr) {
                    marksMade->push_back(logMark);
                }
            }
            if (!infrastructure::fsyncDirectoryContaining(pathToUtf8(logMark), &markEc)) {
                return refuse("the drive did not confirm the note that it stands without its log (" + markEc.message() + ")");
            }
            step();
        }
        if (replaceSidecars && restoreBeforePlacingMainHookForTesting) {
            restoreBeforePlacingMainHookForTesting(destination);
        }
        fs::last_write_time(longPathSafe(temp), fromUnixSeconds(entry.mtimeUnix), ec);
        if (placedMain != nullptr) {
            // SQLite never asks whether a log belongs to the database beside
            // it: one written since it was placed would get the backup's
            // log replayed over it. The rename is renameNoReplace(): on a Mac with
            // FAT or exFAT, and on drivers without the flag, that is a look
            // and then a rename, with a gap of microseconds.
            const std::string mainName = pathToUtf8(placedMain->path.filename());
            const std::string advice = ". Don't use the stick in players, " + std::string(domain::product_names::kRekordbox)
                                       + " or " + std::string(domain::product_names::kEngineDj)
                                       + forRun(" yet. Close other programs that use it, then restore again. That replaces the "
                                                "library with the one in the backup, and the changes another program made",
                                                " yet. Close other programs that use it, then clone again. That replaces the "
                                                "library with the one from the source stick, and the changes another program "
                                                "made");
            // The other log's name as well: a -journal made while the -wal
            // goes in, or the other way round, does not belong with it.
            fs::path otherLog = placedMain->path;
            otherLog += engine::endsWith(pathToUtf8(destination), "-wal") ? "-journal" : "-wal";
            std::error_code otherEc;
            // One this run put in beside it is the backup's own, as the
            // put-back counts one it put back.
            const fs::file_type otherType = placedMain->logsPlaced.count(otherLog) != 0
                                                ? fs::file_type::not_found
                                                : fs::symlink_status(longPathSafe(otherLog), otherEc).type();
            const auto keptApartBecause = [&](const std::string &why) {
                if (keptApart != nullptr) {
                    *keptApart = true;
                }
                return "could not write " + entry.name + ": " + why;
            };
            if (const std::string why = whyNotAsPlaced(*placedMain, forRun); !why.empty()) {
                return keptApartBecause(why
                                        + forRun(", so the backup's log may not belong to it any more. Seabass left ",
                                                 ", so the source stick's log may not belong to it any more. Seabass left ")
                                        + mainName + " as it is and kept the log apart, as "
                                        + pathToUtf8(temp.filename()) + advice);
            }
            if (otherType != fs::file_type::not_found) {
                const std::string otherName = pathToUtf8(otherLog.filename());
                return keptApartBecause(
                    (otherType == fs::file_type::none ? otherName + " could not be looked at"
                                                      : otherName + " is there, made by another program perhaps")
                    + ", so Seabass left it and " + mainName + forRun(" as they are and kept the backup's log apart, as ",
                                                            " as they are and kept the source stick's log apart, as ")
                    + pathToUtf8(temp.filename()) + advice);
            }
            const NoReplaceRename placed = renameNoReplace(temp, destination);
            if (placed.status == NoReplaceRename::Status::TargetExists) {
                return keptApartBecause(pathToUtf8(destination.filename())
                                        + " is there, made by another program perhaps, so Seabass left it and "
                                        + mainName + forRun(" as they are and kept the backup's log apart, as ",
                                                            " as they are and kept the source stick's log apart, as ")
                                        + pathToUtf8(temp.filename()) + advice);
            }
            if (placed.status == NoReplaceRename::Status::Failed) {
                return keptApartBecause(placed.error
                                        + forRun(". The backup's log is kept apart, as ", ". The source stick's log is kept apart, as ")
                                        + pathToUtf8(temp.filename()) + forRun(". Restore again", ". Clone again"));
            }
            if (placed.oldNameRemains) {
                fs::remove(longPathSafe(temp), ec);
            }
            ec.clear();
        } else {
            fs::rename(longPathSafe(temp), longPathSafe(destination), ec);
        }
        if (ec) {
            const std::string message = ec.message();
            fs::remove(longPathSafe(temp), ec);
            if (movedAside.empty()) {
                return "could not place " + entry.name + ": " + message;
            }
            std::string kept;
            putBack(&kept);
            // Each one not put back is in `kept`, with its reason.
            std::string result = "could not place " + entry.name + ": " + message + namesPutBack();
            if (!kept.empty()) {
                result += "; kept aside: " + kept;
            }
            return result + advice(!kept.empty());
        }
        if (marksMade != nullptr) {
            marksMade->clear();  // the database is placed: the marks are needed now
        }
        // The new main file is on the drive before the old log goes: pulled
        // in between, the drive could otherwise hold the old one with its
        // latest changes gone. The next restore removes a log kept here.
        std::error_code flushEc;
        const bool placed = movedAside.empty() || infrastructure::fsyncDirectoryContaining(pathToUtf8(destination), &flushEc);
        step();
        if (!placed) {
            std::string names;
            for (const MovedAside &moved : movedAside) {
                names += (names.empty() ? "" : ", ") + pathToUtf8(moved.aside.filename());
            }
            if (warnings != nullptr) {
                warnings->push_back(entry.name
                                    + forRun(": the drive did not confirm the restored file (", ": the drive did not confirm the copied file (")
                                    + flushEc.message()
                                    + "), so what was beside the old one is kept as " + names
                                    + forRun(". Restore again to finish it", ". Clone again to finish it"));
            }
            if (logsKeptAside != nullptr) {
                *logsKeptAside = true;
            }
            movedAside.clear();
        }
        for (const MovedAside &moved : movedAside) {
            std::string failure;
            if (!removeAsideAndRecord(moved.aside, failure) && warnings != nullptr) {
                // Harmless to the database (SQLite never opens that name),
                // but not what the stick had: said, not hidden.
                warnings->push_back(entry.name + ": the old " + pathToUtf8(moved.side.filename()) + " moved aside as "
                                    + pathToUtf8(moved.aside.filename()) + " could not be removed: " + failure);
            }
            step();
        }
        // Placed by rename, not through writeFileDurablyAtomic(), and with
        // the time the backup recorded: an analysis kept on the computer
        // could not tell it from the file it replaces.
        if (infrastructure::isAnalysisFilePath(pathToUtf8(destination))
            || infrastructure::isExportPdbPath(pathToUtf8(destination))
            || infrastructure::isEngineDbPath(pathToUtf8(destination))) {
            infrastructure::noteAnalysisFileWritten(pathToUtf8(destination));
        }
    } catch (const std::exception &e) {
        fs::remove(longPathSafe(temp), ec);
        return "could not write " + entry.name + ": " + e.what();
    }
    return {};
}

// Streams one entry straight to `destination`, under its own name, and
// leaves it to the cache: the drive is flushed once, at the end of the
// restore (#386). A restore stopped part-way is a restore to run again,
// not a stick to use, so a file here owes no temp, rename or flush of its
// own; thousands of small analysis and artwork files paid one of each, and
// on a FAT32 stick every flush rewrites the FAT and a directory entry.
//
// What the end result needs stays. The file is truncated on open, so one
// that was longer keeps none of its old bytes; a link at the name is
// replaced, never written through. CRC-32, SHA-256 and size are checked on
// what was read, and a file that does not match, or whose write failed, is
// taken away again, so no wrong bytes stay at the name. The mtime is the
// backup's. A database set member never comes here: its old -wal, -journal
// and -shm must be moved aside before it is in place (writeEntry()).
// Returns an error message or empty.
std::string writeInPlace(const RunWords &forRun, const Zip64Reader &reader, const PlannedEntry &planned, const ManifestRow *row,
                         const fs::path &destination, std::size_t chunkSize,
                         const std::function<void(std::uint64_t)> &progress, std::vector<std::string> *keptTemps = nullptr)
{
    const CentralEntry &entry = reader.entries()[planned.index];
    if (row == nullptr) {
        return entry.name + forRun(" is not described by the backup's manifest; not restored",
                                   " is not described by the backup's manifest; not copied");
    }
    if (const std::error_code doubt = infrastructure::doubtAboutName(destination)) {
        return "could not write " + entry.name + ": " + doubt.message();
    }
    std::error_code ec;
    if (fs::is_symlink(fs::symlink_status(longPathSafe(destination), ec))) {
        fs::remove(longPathSafe(destination), ec);
    }
    // A file that is there already (an older version, one that is read-only)
    // is replaced through a temporary sibling, as before: an entry that turns
    // out to be damaged then leaves the old file as it was, and a read-only
    // one is replaced rather than refused. No flush: the file is flushed with
    // the group, by its own name. Where nothing is there the data goes
    // straight to the name.
    const bool replacing = fs::is_regular_file(longPathSafe(destination), ec);
    fs::path temp = destination;
    temp += std::string(TempSuffix);
    const fs::path target = replacing ? temp : destination;
    if (replacing) {
        fs::remove(longPathSafe(temp), ec);
    }
    bool damaged = false;
    try {
        {
            // Sends a track on to the stick as it is written, so the bar
            // says what is on its way, and closes it later: with a tenth of
            // a second for each close on a FAT32 stick, twenty thousand
            // small files waited half an hour (#524).
            infrastructure::StickFileWriter out(longPathSafe(target), pathToUtf8(destination));
            // As in writeEntry(): a small entry is hashed inline, a big one
            // on a second thread while this one writes.
            constexpr std::uint64_t HashOnThreadFrom = 1u << 20;
            const bool big = entry.size >= HashOnThreadFrom;
            infrastructure::hashing::BackgroundChecksum checksum(
                8u << 20, infrastructure::hashing::Sha256::Implementation::Automatic, big);
            std::uint64_t written = 0;
            reader.readEntry(
                planned.index,
                [&](std::span<const std::byte> piece) {
                    checksum.feed(piece);
                    out.append(piece);
                    written += piece.size();
                    if (progress) {
                        progress(written);
                    }
                },
                chunkSize);
            const infrastructure::hashing::Checksums sums = checksum.finish();
            damaged = sums.crc32 != entry.crc32 || written != entry.size || sums.sha256 != row->sha256;
            if (!damaged) {
                out.finish();
            }
        }
        if (damaged) {
            // Removed once `out` is closed: Windows cannot remove an open file.
            // A file that was there before is left as it was.
            fs::remove(longPathSafe(target), ec);
            return "backup data for " + entry.name
                   + forRun(" is damaged (checksum mismatch); not restored", " is damaged (checksum mismatch); not copied")
                   + (replacing ? "; the file on the drive was left as it was" : "");
        }
        if (replacing) {
            using infrastructure::WrittenFilePlaced;
            const auto place = [&] {
                return infrastructure::placeWrittenFile(longPathSafe(temp), longPathSafe(destination), entry.size, ec);
            };
            WrittenFilePlaced placed = place();
            std::error_code refused = ec;
            bool oldFileGone = false;
            // What is at the temporary name after a refusal: only a copy that
            // was seen there is said to be there.
            const auto copySeen = [&] {
                std::error_code look;
                if (infrastructure::isStillAsWritten(longPathSafe(temp), entry.size, look)) {
                    return true;
                }
                if (!look) {
                    placed = WrittenFilePlaced::NotOurs;
                } else if (look == std::errc::no_such_file_or_directory) {
                    placed = WrittenFilePlaced::Gone;
                }
                return false;
            };
            bool seen = placed == WrittenFilePlaced::Refused && copySeen();
            if (seen) {
                // Windows will not replace a read-only file: take it away
                // first, but only with the new one still there to follow it.
                oldFileGone = fs::remove(longPathSafe(destination), ec);
                placed = place();
                refused = ec;
                seen = placed == WrittenFilePlaced::Refused && copySeen();
            }
            const char *const oldFile = oldFileGone ? "; the file is missing from the drive now"
                                                    : "; the file on the drive was left as it was";
            if (placed == WrittenFilePlaced::NotOurs) {
                // The sweep at the end of the run takes what has that name.
                return "could not replace " + entry.name + ": another program changed " + pathToUtf8(temp.filename())
                       + " before it got its name" + oldFile;
            }
            if (placed == WrittenFilePlaced::Gone) {
                return "could not replace " + entry.name
                       + ": Seabass's new copy of it was gone before it could take its place, as when a stick is pulled" + oldFile
                       + (oldFileGone ? forRun(". Restore again to put it back.", ". Clone again to put it back.")
                                      : forRun(". Restore again to replace it.", ". Clone again to replace it."));
            }
            if (placed == WrittenFilePlaced::Refused) {
                // The old file may be gone by now: the temporary file is the one copy left then, and stays.
                // The leftover sweep of this same run must not take it, seen or not: it is told of it here.
                if (keptTemps != nullptr) {
                    keptTemps->push_back(normalizedPathKey(pathToGenericUtf8(temp)));
                }
                return "could not replace " + entry.name + ": " + refused.message() + oldFile
                       + (seen ? forRun("; the restored copy was left as ", "; the new copy was left as ") + pathToUtf8(temp.filename())
                               : std::string("; Seabass could not look at its new copy"));
            }
        }
        fs::last_write_time(longPathSafe(destination), fromUnixSeconds(entry.mtimeUnix), ec);
        if (infrastructure::isAnalysisFilePath(pathToUtf8(destination))
            || infrastructure::isExportPdbPath(pathToUtf8(destination))
            || infrastructure::isEngineDbPath(pathToUtf8(destination))) {
            infrastructure::noteAnalysisFileWritten(pathToUtf8(destination));
        }
    } catch (const std::exception &e) {
        fs::remove(longPathSafe(target), ec);
        return "could not write " + entry.name + ": " + e.what();
    }
    return {};
}

// Whether a new file can be created in `folder`: the only portable test,
// since permission bits say nothing on Windows or on a read-only mount.
// Creates and removes one uniquely named empty file; only asked after the
// lock file itself could not be created there.
bool folderIsWritable(const fs::path &folder)
{
    const fs::path probe = folder / (".seabass-write-probe-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    {
        std::ofstream out(probe, std::ios::binary);
        if (!out.is_open()) {
            return false;
        }
    }
    std::error_code ec;
    fs::remove(probe, ec);
    return true;
}

// The pictures rekordbox's list on this drive has for each song.
engine::RekordboxCovers rekordboxCoversOn(const fs::path &root)
{
    engine::RekordboxCovers covers;
    try {
        infrastructure::rekordbox::KaitaiRekordboxReader reader(seabass::pathToUtf8(root / "PIONEER"));
        reader.setTolerateDamagedEntries(true);
        for (const domain::Track &track : reader.readTracks()) {
            if (track.filePath.empty()) {
                continue;
            }
            if (track.artworkUnread) {
                covers.unread.insert(engine::artworkSourceKey(track.filePath));
            } else if (!track.artworkPath.empty()) {
                covers.pictures[engine::artworkSourceKey(track.filePath)].push_back(track.artworkPath);
            }
        }
        covers.whole = !reader.damage().tracksMissing();
    } catch (const std::exception &e) {
        covers = {};
        covers.whole = false;
        std::cerr << "warning: the covers were not compared with rekordbox's list: " << e.what() << "\n";
    }
    return covers;
}

// Whether the file on this drive is the one the backup holds, byte for byte;
// empty when it did not read to tell.
std::optional<bool> isTheBackups(const fs::path &file, const ManifestRow &row)
{
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(longPathSafe(file), ec);
    if (ec) {
        return std::nullopt;
    }
    if (size != row.size) {
        return false;
    }
    std::ifstream in(longPathSafe(file), std::ios::binary);
    infrastructure::hashing::Sha256 sha;
    std::vector<char> block(1 << 20);
    std::uint64_t came = 0;
    while (in.read(block.data(), static_cast<std::streamsize>(block.size())) || in.gcount() > 0) {
        sha.update(std::string_view(block.data(), static_cast<std::size_t>(in.gcount())));
        came += static_cast<std::uint64_t>(in.gcount());
    }
    if (came != row.size) {
        return std::nullopt;
    }
    return sha.finish() == row.sha256;
}

// Whether the backup can lack rekordbox's list although the stick had one: it
// did not get everything, and has no note of what that says it was not this.
bool mayLackRekordboxsList(const Zip64Reader &reader, const BackupManifest &manifest)
{
    if (extrasStayReason(manifest).empty()) {
        return false;
    }
    const auto note = infrastructure::stick_backup::notReadNoteOf(reader, manifest);
    return !note || note->names("PIONEER/rekordbox/export.pdb");
}

// Whose list the drive has now. `row`: the backup's, null when it has none;
// `backupMissedIt`: because it did not get everything off the stick.
RestoreSummary::RekordboxList rekordboxListOn(const fs::path &root, const ManifestRow *row, bool backupMissedIt)
{
    using List = RestoreSummary::RekordboxList;
    const fs::path file = root / seabass::pathFromUtf8(row != nullptr ? row->path : "PIONEER/rekordbox/export.pdb");
    std::error_code ec;
    const fs::file_status there = fs::status(longPathSafe(file), ec);
    if (there.type() == fs::file_type::not_found || fs::is_directory(there)) {
        return row != nullptr ? List::NotOnDrive : backupMissedIt ? List::NotInBackup : List::Read;
    }
    if (row == nullptr) {
        return List::DrivesOwn;
    }
    const std::optional<bool> same = isTheBackups(file, *row);
    return !same ? List::NotCompared : *same ? List::Read : List::DrivesOwn;
}

// Why covers were left on their links, after "N covers ".
std::string notComparedText(RestoreSummary::RekordboxList list, const RunWords &forRun)
{
    switch (list) {
    case RestoreSummary::RekordboxList::Read: break;
    case RestoreSummary::RekordboxList::PartlyRead:
        return "could not be compared, because rekordbox's list could not be read whole.";
    case RestoreSummary::RekordboxList::DrivesOwn:
        return forRun("could not be compared, because rekordbox's list on this drive is not the one from the backup.",
                      "could not be compared, because rekordbox's list on this drive is not the one from the source stick.");
    case RestoreSummary::RekordboxList::NotOnDrive:
        return forRun("could not be compared, because rekordbox's list from the backup is not on this drive.",
                      "could not be compared, because rekordbox's list from the source stick is not on this drive.");
    case RestoreSummary::RekordboxList::NotCompared:
        return "could not be compared, because rekordbox's list on this drive could not be read.";
    case RestoreSummary::RekordboxList::NotInBackup:
        return forRun("could not be compared, because the backup is not complete and does not have rekordbox's list.",
                      "could not be compared, because rekordbox's list on the source stick could not be read.");
    }
    return "could not be compared with rekordbox's list.";
}

// What to do about the covers left. Never Cover Art while the list on this
// drive is, or may be, another one than the backup's: it would take the
// pictures that one names for the right ones, and put them in for good.
std::string coverLinksNextStep(RestoreSummary::RekordboxList list, int covers, const RunWords &forRun)
{
    switch (list) {
    case RestoreSummary::RekordboxList::Read:
    case RestoreSummary::RekordboxList::PartlyRead: break;
    case RestoreSummary::RekordboxList::DrivesOwn: return {};  // said in a warning, also when no cover was left
    case RestoreSummary::RekordboxList::NotOnDrive: return forRun(" Restore again.", " Clone again.");
    case RestoreSummary::RekordboxList::NotCompared:
        return forRun(" Restore again before you use Cover Art on this drive. If this happens again, the drive may be failing.",
                      " Clone again before you use Cover Art on this drive. If this happens again, the drive may be failing.");
    case RestoreSummary::RekordboxList::NotInBackup:
        return forRun(" If the original stick can still be read, make a new backup of it and restore that. Or export the songs to "
                      "this drive again in rekordbox.",
                      " If the source stick can still be read, clone it again. Or export the songs to this drive again in "
                      "rekordbox.");
    }
    return std::string(" Open Library Health > Cover Art: it looks for the right ") + (covers == 1 ? "one." : "ones.");
}

}  // namespace

std::string libraryKeptSentence(const RestoreSummary &summary)
{
    std::string names;
    for (const std::string &library : summary.librariesKept) {
        names += (names.empty() ? "" : ", ") + library;
    }
    const RunWords forRun{summary.isCopy};
    return names.empty() ? names
                         : forRun("Already on the drive from this backup, so not written: ",
                                  "Already on the drive as on the source stick, so not written: ")
                               + names + ".";
}

std::string coverLinksSentence(const RestoreSummary &summary)
{
    const RunWords forRun{summary.isCopy};
    std::string text;
    if (!summary.coverLinksLabel.empty()) {
        text = std::to_string(summary.coversCopied) + " covers copied into the " + std::string(domain::product_names::kEngineDjLibrary) + ", "
            + std::to_string(summary.coverLinksRenamed) + " renamed to " + summary.coverLinksLabel + ".";
    } else if (summary.coversCopied != 0 || summary.coverLinksLeft != 0) {
        // A stick without a label: nothing could be renamed.
        text = std::to_string(summary.coversCopied) + " covers copied into the " + std::string(domain::product_names::kEngineDjLibrary) + ", "
            + std::to_string(summary.coverLinksLeft) + " left naming another drive.";
    }
    // Several reasons, one thing to do about them.
    const auto say = [&text](int covers, const std::string &one, const std::string &many) {
        if (covers > 0) {
            text += (text.empty() ? "" : " ") + (covers == 1 ? "1 cover " + one : std::to_string(covers) + " covers " + many);
        }
    };
    say(summary.coverLinksUnknown, "still names another stick, so players may not show it.",
        "still name another stick, so players may not show them.");
    say(summary.coverLinksOtherPicture, "still names another stick, because this drive has another picture under its number.",
        "still name another stick, because this drive has other pictures under their numbers.");
    say(summary.coverLinksNamedThis,
        forRun("named this stick before it was restored, so players may show another picture for it.",
               "named this stick before it was copied, so players may show another picture for it."),
        forRun("named this stick before it was restored, so players may show other pictures for them.",
               "named this stick before they were copied, so players may show other pictures for them."));
    const std::string notCompared = notComparedText(summary.rekordboxList, forRun);
    say(summary.coverLinksNotCompared, notCompared, notCompared);
    if (const int left = summary.coverLinksUnknown + summary.coverLinksOtherPicture + summary.coverLinksNamedThis
            + summary.coverLinksNotCompared;
        left > 0) {
        text += coverLinksNextStep(summary.rekordboxList, left, forRun);
    }
    return text;
}

std::string spellingSentence(const RestoreSummary &summary)
{
    if (summary.filesUnderStickSpelling == 0) {
        return {};
    }
    return summary.filesUnderStickSpelling == 1
               ? "1 file has accents in the name. Its name is kept the way a stick normally stores it; there is nothing to do."
               : std::to_string(summary.filesUnderStickSpelling)
                     + " files have accents in the name. Their names are kept the way a stick normally stores them; there is "
                       "nothing to do.";
}

bool everyFileIsThere(const RestoreSummary &summary)
{
    return summary.status == RestoreSummary::Status::Restored
        || (summary.status == RestoreSummary::Status::RestoredWithProblems && summary.writeErrors.empty()
            && !summary.archiveReadFailed && summary.databasesNotConfirmed == 0 && !summary.flushFailedEarlier);
}

std::string failedFlushSentence(const RestoreSummary &summary)
{
    if (!summary.flushFailed && !summary.flushFailedEarlier) {
        return {};
    }
    if (!summary.targetIsStick) {
        return "This drive did not take everything written to it, so some files may be missing or damaged. Restore to "
               "another drive.";
    }
    if (summary.flushFailedAgain) {
        return "This USB Stick did not take everything written to it, again after it was unplugged and plugged in. "
               "It may be failing: use another one.";
    }
    return "This USB Stick did not take everything written to it, so some files may be missing or damaged. Unplug it, plug "
           "it in again, then start again.";
}

std::string repairedSentence(const RestoreSummary &summary)
{
    const RunWords forRun{summary.isCopy};
    std::string said;
    if (summary.filesRepaired == 1) {
        said = forRun("1 file already on the drive did not match the backup and was replaced.",
                      "1 file already on the drive did not match the source stick and was replaced.");
    } else if (summary.filesRepaired > 1) {
        said = std::to_string(summary.filesRepaired)
               + forRun(" files already on the drive did not match the backup and were replaced.",
                        " files already on the drive did not match the source stick and were replaced.");
    }
    if (summary.filesUnreadable > 0) {
        said += (said.empty() ? "" : " ")
                + (summary.filesUnreadable == 1
                       ? std::string("1 file on the drive could not be read and was written again.")
                       : std::to_string(summary.filesUnreadable)
                             + " files on the drive could not be read and were written again.")
                + " The drive may be failing.";
    }
    return said;
}

std::string extrasStayReason(const BackupManifest &manifest)
{
    using infrastructure::stick_backup::BackupStatus;
    // Rolled back to its last complete run, the backup is that run's
    // record of the whole stick.
    if (manifest.status == BackupStatus::Complete || manifest.wholeLibraryFrom()) {
        return {};
    }
    switch (manifest.status) {
    case BackupStatus::PartialCancelled: return "the backup was stopped before it had read the whole stick";
    case BackupStatus::PartialConflict:
        // DJ software started, the database kept changing, or reading it
        // failed: the status does not tell them apart.
        return "the backup could not read every library";
    case BackupStatus::PartialDbTooLarge: return "the backup left out a library that was too large";
    case BackupStatus::PartialSkipped:
    case BackupStatus::Complete: break;
    }
    return "the backup could not read the whole stick";
}

namespace
{

// Judged by what a catalog leaves beside it. A stick with OneLibrary alone
// has no export.pdb, and then no exportExt.pdb either.
bool lacksCatalog(const BackupManifest &manifest)
{
    if (manifest.status == infrastructure::stick_backup::BackupStatus::Complete || manifest.wholeLibraryFrom()) {
        return false;
    }
    const auto has = [&manifest](std::string_view path) { return manifest.findRow(path) != nullptr; };
    const bool pdb = has("PIONEER/rekordbox/export.pdb");
    const bool rekordbox = pdb || has("PIONEER/rekordbox/exportLibrary.db");
    const bool engine = has("Engine Library/Database2/m.db");
    return (!rekordbox && !engine) || (!rekordbox && has("PIONEER/rekordbox")) || (!pdb && has("PIONEER/rekordbox/exportExt.pdb"))
        || (!engine && has("Engine Library/Database2"));
}

}  // namespace

std::string RestoreStickBackup::fileStamp(const fs::path &archivePath)
{
    std::error_code sizeEc;
    std::error_code timeEc;
    const std::uintmax_t size = fs::file_size(archivePath, sizeEc);
    const fs::file_time_type written = fs::last_write_time(archivePath, timeEc);
    if (sizeEc || timeEc) {
        return {};
    }
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(written.time_since_epoch()).count();
    return std::to_string(size) + " " + std::to_string(static_cast<long long>(ns));
}

StickBackupDescription RestoreStickBackup::describe(const fs::path &archivePath, bool measureVacuum)
{
    StickBackupDescription description;
    description.archivePath = archivePath;
    // First: a file written while this reads is another one than described.
    description.fileStamp = fileStamp(archivePath);
    Opened opened;
    // Listing only: read-only, and an unfinished update is listed as the
    // backup it will roll back to rather than as unreadable -- otherwise the
    // Restore page could not offer it. Safe to run against a folder someone
    // is backing up into right now.
    if (!opened.open(archivePath, Opened::Journal::List)) {
        description.error = opened.error;
        description.newerVersion = opened.newerVersion;
        return description;
    }
    description.stickLabel = opened.manifest->stickLabel;
    description.stickIdentifier = opened.manifest->stickIdentifier;
    description.status = opened.manifest->status;
    description.wholeLibraryFrom = opened.manifest->wholeLibraryFrom();
    description.librariesHeld = opened.manifest->librariesHeld();
    description.createdAtUnix = opened.manifest->createdAtUnix;
    description.entries = opened.manifest->rows.size();
    // The settled size for an unfinished update: what a restore would read.
    description.archiveBytes = opened.readable().size();
    description.libraryFingerprint = opened.manifest->libraryFingerprint;
    description.sourceReadOnly = opened.manifest->sourceReadOnly;
    description.userName = opened.manifest->userName;
    for (const ManifestRow &row : opened.manifest->rows) {
        if (!row.extra.empty()) {
            description.databaseFingerprints.emplace_back(row.path, row.extra);
            if (const std::optional<std::string> content = contentOnStick(*opened.manifest, row.path)) {
                description.databaseContents.emplace(row.path, *content);
            }
        }
    }
    description.catalogModifiedAtUnix = infrastructure::stick_backup::libraryChangedAt(
        [&opened](const fs::path &file) -> std::optional<std::int64_t> {
            const ManifestRow *row = opened.manifest->findRow(pathToGenericUtf8(file));
            if (row == nullptr) {
                return std::nullopt;
            }
            return row->stickSize != 0 ? row->stickMtimeUnix : row->mtimeUnix;
        },
        description.createdAtUnix);
    description.lacksCatalog = lacksCatalog(*opened.manifest);
    if (measureVacuum) {
        // The reader above, over the settled view when an update did not
        // finish: the figure describes the same archive as the size and
        // the counts beside it.
        try {
            const infrastructure::stick_backup::VacuumSpaceReport report =
                infrastructure::stick_backup::vacuumableSpace(*opened.reader, *opened.manifest);
            description.vacuumReclaimableBytes = report.reclaimableBytes;
            description.vacuumSuggested = report.suggested;
            if (report.reclaimableBytes > 0) {
                description.vacuumRefusal = refusalFor(archivePath, ArchiveAction::Vacuum);
                if (!description.vacuumRefusal.empty()) {
                    description.vacuumReclaimableBytes = 0;
                    description.vacuumSuggested = false;
                }
            }
        } catch (const std::exception &) {
            // Left at zero: the backup lists fine without the figure.
        }
    }
    return description;
}

std::vector<StickBackupDescription> RestoreStickBackup::describeAll(const fs::path &directory, bool measureVacuum)
{
    std::vector<StickBackupDescription> descriptions;
    std::error_code ec;
    for (const fs::directory_entry &entry : fs::directory_iterator(directory, ec)) {
        if (!entry.is_regular_file(ec) || entry.path().extension() != ".zip") {
            continue;
        }
        descriptions.push_back(describe(entry.path(), measureVacuum));
    }
    std::stable_sort(descriptions.begin(), descriptions.end(),
                     [](const StickBackupDescription &a, const StickBackupDescription &b) {
                         if (a.error.empty() != b.error.empty()) {
                             return a.error.empty();
                         }
                         return a.createdAtUnix > b.createdAtUnix;
                     });
    return descriptions;
}

int RestoreStickBackup::countArchives(const fs::path &directory)
{
    int count = 0;
    std::error_code ec;
    for (const fs::directory_entry &entry : fs::directory_iterator(directory, ec)) {
        if (entry.is_regular_file(ec) && entry.path().extension() == ".zip") {
            count++;
        }
    }
    return count;
}

namespace
{
std::string asciiLower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// The first folder of a stick-relative path, in lower case: "engine library"
// for Engine DJ's libraries, "pioneer" for rekordbox's.
std::string topFolder(const std::string &path)
{
    return asciiLower(path.substr(0, path.find('/')));  // path-ok: a stick-relative path
}

// The libraries on the target with a log beside them that the backup does
// not have, and what the restore does with each (#499). The plan already
// found those beside the databases the backup holds; `extras` (before the
// databases left alone are taken out) has the others.
std::vector<RestoreLogNote> logNotesOf(const fs::path &targetRoot, const RestorePlan &plan, const std::vector<std::string> &extras,
                                       const std::string &extrasStay)
{
    std::vector<RestoreLogNote> notes;
    const auto add = [&notes](const std::string &main, const std::string &logs, RestoreLogNote::Fate fate) -> RestoreLogNote * {
        const std::string top = topFolder(main);
        if (logs.empty() || (top != "engine library" && top != "pioneer")) {
            return nullptr;
        }
        RestoreLogNote &note = notes.emplace_back();
        note.database = main;
        note.logs = logs;
        note.fate = fate;
        return &note;
    };
    for (const auto &[main, logs] : plan.setsWrittenOverLog) {
        add(main, logs, RestoreLogNote::Fate::Replaced);
    }
    for (const auto &[main, logs] : plan.setsLeftWithLog) {
        if (RestoreLogNote *note = add(main, logs, RestoreLogNote::Fate::LeftUnread)) {
            note->reason = extrasStay;
        }
    }
    std::set<std::string> leftAlone;
    for (const std::string &main : setsLeftAlone(plan)) {
        leftAlone.insert(normalizedPathKey(main));
    }
    for (const std::string &extra : extras) {
        if (!engine::isSqliteDatabaseFile(extra)) {
            continue;
        }
        // Every log beside it is the stick's own: the backup has no database for it.
        if (RestoreLogNote *note = add(extra, logsBeside(targetRoot, seabass::pathFromUtf8(extra), {}),
                                       RestoreLogNote::Fate::NotInBackup)) {
            note->exactRemoves = extrasStay.empty() && leftAlone.count(normalizedPathKey(extra)) == 0;
        }
    }
    std::sort(notes.begin(), notes.end(),
              [](const RestoreLogNote &a, const RestoreLogNote &b) { return a.database < b.database; });
    return notes;
}
}  // namespace

std::string logNoteSentence(const RestoreLogNote &note, bool exact)
{
    const bool engineLibrary = topFolder(note.database) == "engine library";
    const std::string file = asciiLower(note.database.substr(note.database.rfind('/') + 1));  // path-ok: a stick-relative path
    const std::string library = engineLibrary ? "the " + std::string(domain::product_names::kEngineDjLibrary)
                                : file == "exportlibrary.db" ? std::string("OneLibrary")
                                                             : "the " + std::string(domain::product_names::kRekordbox) + " library";
    const std::string program(engineLibrary ? domain::product_names::kEngineDj : domain::product_names::kRekordbox);
    const bool several = note.logs.find(" and ") != std::string::npos;
    const std::string said = "In " + library + " (" + note.database + "), the last changes were not finished: " + note.logs
                             + (several ? " lie" : " lies") + " beside it. ";
    const std::string advice = "To finish the changes, put the stick into the player or open it in " + program
                               + ", and eject it properly before you restore.";
    switch (note.fate) {
    case RestoreLogNote::Fate::Replaced:
        // writeEntry() moves the old logs aside with the old database and
        // removes them once the drive has the backup's.
        return said + "The restore puts the backup's library in its place, and " + note.logs + (several ? " go" : " goes")
               + " with the old one.";
    case RestoreLogNote::Fate::LeftUnread:
        return said + "The restore leaves this library as it is, because " + note.reason
               + ", so Seabass cannot tell whether the library needs " + (several ? "them. " : "it. ") + advice;
    case RestoreLogNote::Fate::NotInBackup:
        if (exact && note.exactRemoves) {
            return said + "The backup does not hold this library, so this exact restore removes it, with " + note.logs + ".";
        }
        return said + "The backup does not hold this library, so the restore leaves it as it is. " + advice;
    }
    return said;
}

namespace {
// The size and time of a regular file among the extras, or nothing.
std::optional<RestoreExtraStamp> extraStampOf(const fs::path &targetRoot, const std::string &extra)
{
    std::error_code ec;
    const fs::path onStick = longPathSafe(targetRoot / seabass::pathFromUtf8(extra));
    if (!fs::is_regular_file(fs::symlink_status(onStick, ec)) || ec) {
        return std::nullopt;
    }
    RestoreExtraStamp stamp;
    stamp.size = fs::file_size(onStick, ec);
    if (ec) {
        return std::nullopt;
    }
    const auto mtime = fs::last_write_time(onStick, ec);
    if (ec) {
        return std::nullopt;
    }
    stamp.mtimeUnix = toUnixSeconds(mtime);
    return stamp;
}

// The stamps of a list of extras. A path is looked up as it is first: two
// names that differ only in case are two files on some drives. Then as the
// same file under another spelling.
class SeenStamps
{
public:
    explicit SeenStamps(const std::map<std::string, RestoreExtraStamp> &stamps) : m_exact(stamps)
    {
        for (const auto &[path, stamp] : stamps) {
            m_bySpelling[normalizedPathKey(path)] = stamp;
        }
    }
    const RestoreExtraStamp *of(const std::string &path) const
    {
        if (const auto exact = m_exact.find(path); exact != m_exact.end()) {
            return &exact->second;
        }
        const auto other = m_bySpelling.find(normalizedPathKey(path));
        return other == m_bySpelling.end() ? nullptr : &other->second;
    }

private:
    std::map<std::string, RestoreExtraStamp> m_exact;
    std::map<std::string, RestoreExtraStamp> m_bySpelling;
};

RestoreExtras extrasAsSeen(const fs::path &targetRoot, const std::vector<std::string> &extras)
{
    RestoreExtras seen;
    for (const std::string &extra : extras) {
        seen.paths.insert(extra);
        if (const auto stamp = extraStampOf(targetRoot, extra)) {
            seen.stamps[extra] = *stamp;
        }
    }
    return seen;
}

// The databases this run writes over the target's: their old logs go with
// them, and are no extras.
std::set<std::string> setsWritten(const RestorePlan &plan, const std::set<std::string> &setsKept)
{
    std::set<std::string> mains;
    for (const PlannedEntry &file : plan.files) {
        if (file.databaseMember && file.setMainPath == file.name && !file.unchanged && setsKept.count(file.name) == 0) {
            mains.insert(file.name);
        }
    }
    return mains;
}

// The order an exact restore removes in: the longest path first, so a folder
// comes after what is in it. A -shm comes after every other file of its
// folder and before the folder: by then its database is gone, or it stays.
void sortForRemoval(std::vector<std::string> &paths)
{
    const auto rank = [](const std::string &path) {
        if (!engine::isSqliteShmFile(path)) {
            return path.size();
        }
        const std::size_t slash = path.rfind('/');  // path-ok: a file path
        return slash == std::string::npos ? std::size_t{0} : slash + 1;
    };
    std::sort(paths.begin(), paths.end(),
              [&rank](const std::string &a, const std::string &b) { return rank(a) > rank(b); });
}

// Whether neither the database this -shm is of nor a log of it is there. One
// that cannot be looked at counts as there.
bool shmIsAlone(const fs::path &targetRoot, const std::string &shm)
{
    const std::string main = shm.substr(0, shm.size() - std::string_view("-shm").size());
    for (const char *suffix : {"", "-wal", "-journal"}) {
        std::error_code ec;
        if (fs::symlink_status(longPathSafe(targetRoot / seabass::pathFromUtf8(main + suffix)), ec).type()
            != fs::file_type::not_found) {
            return false;
        }
    }
    return true;
}

// A counted file that is another one by the time it would go.
std::string keptAsChanged(const std::string &extra, bool isCopy)
{
    const std::string run = isCopy ? "copy" : "restore";
    for (const std::string_view log : {"-wal", "-journal"}) {
        if (extra.ends_with(log)) {
            return extra.substr(0, extra.size() - log.size()) + " and " + extra
                   + " were kept: a program wrote to them while the " + run + " ran. Remove both by hand if they should go";
        }
    }
    return extra + " was kept: it changed while the " + run + " ran. Remove it by hand if it should go";
}

// The logs beside the databases among `extras` that are not among them: a
// program opened the database since. What it wrote is in the log, and the
// database itself keeps its size and time.
std::vector<std::string> newLogsBeside(const fs::path &targetRoot, const std::vector<std::string> &extras)
{
    std::set<std::string> known;
    for (const std::string &extra : extras) {
        known.insert(normalizedPathKey(extra));
    }
    std::vector<std::string> logs;
    for (const std::string &extra : extras) {
        if (!normalizedPathKey(extra).ends_with(".db")) {
            continue;
        }
        for (const char *suffix : {"-wal", "-journal"}) {
            const std::string log = extra + suffix;
            std::error_code ec;
            if (known.count(normalizedPathKey(log)) == 0
                && fs::symlink_status(longPathSafe(targetRoot / seabass::pathFromUtf8(log)), ec).type()
                       != fs::file_type::not_found) {
                logs.push_back(log);
            }
        }
    }
    return logs;
}

// How many files of `extras` the person did not see when they confirmed: one
// that came since, or whose size or time is another now. A folder is not
// counted, only what is in it, and a file that went since is no loss.
std::size_t extrasNotSeen(const fs::path &targetRoot, const std::vector<std::string> &extras, const RestoreExtras &confirmed)
{
    const SeenStamps seen(confirmed.stamps);
    std::size_t count = 0;
    for (const std::string &extra : extras) {
        std::error_code ec;
        const fs::file_status status = fs::symlink_status(longPathSafe(targetRoot / seabass::pathFromUtf8(extra)), ec);
        if (fs::is_directory(status) || status.type() == fs::file_type::not_found) {
            continue;
        }
        const RestoreExtraStamp *before = seen.of(extra);
        if (!before || extraStampOf(targetRoot, extra) != *before) {
            ++count;
        }
    }
    return count;
}

// The paths of the stick at `root` in place of the backup's, for telling
// what a target has that this stick has not. As they were when it cannot be
// read.
void countAgainstStick(RestorePlan &plan, const fs::path &root, const CancellationToken &cancel)
{
    const TreeWalk walk = walkStickTree(root, cancel);
    if (!walk.rootError.empty() || walk.cancelled) {
        return;
    }
    plan.backupPaths.clear();
    plan.backupDirectories.clear();
    for (const TreeEntry &entry : walk.entries) {
        plan.backupPaths.insert(entry.relativePath);
        if (entry.isDirectory) {
            plan.backupDirectories.insert(entry.relativePath);
        }
    }
}
}  // namespace

RestoreExtras RestoreStickBackup::extrasMissingFrom(const fs::path &stickRoot, const fs::path &targetRoot,
                                                    const CancellationToken &cancel)
{
    RestorePlan plan;
    countAgainstStick(plan, stickRoot, cancel);
    if (plan.backupPaths.empty()) {
        return {};  // nothing is known of the stick, so nothing is known to be missing from it
    }
    return extrasAsSeen(targetRoot, extrasOnTarget(targetRoot, plan));
}

RestorePreview RestoreStickBackup::preview(const RestoreOptions &options)
{
    RestorePreview preview;
    Opened opened;
    if (!opened.open(options.archivePath, Opened::Journal::Preview)) {
        preview.error = opened.error;
        return preview;
    }
    preview.stickLabel = opened.manifest->stickLabel;
    preview.stickIdentifier = opened.manifest->stickIdentifier;
    preview.status = opened.manifest->status;
    preview.wholeLibraryFrom = opened.manifest->wholeLibraryFrom();
    preview.librariesHeld = opened.manifest->librariesHeld();
    preview.sourceReadOnly = opened.manifest->sourceReadOnly;
    preview.createdAtUnix = opened.manifest->createdAtUnix;
    preview.unreadableEntries = opened.unreadableEntries;
    preview.rollsBackUnfinishedUpdate = opened.rollsBackUnfinishedUpdate;

    RestorePlan plan = planRestore(*opened.reader, *opened.manifest, options);
    preview.entries = plan.directories.size() + plan.files.size();
    preview.bytes = plan.totalBytes;
    preview.filesUnchanged = plan.unchanged;
    preview.filesHeldBack = plan.heldBack;
    preview.filesToWrite = plan.files.size() - plan.unchanged - plan.heldBack;
    preview.bytesToWrite = plan.bytesToWrite;
    preview.rejected = plan.rejected;
    std::error_code ec;
    if (fs::is_directory(options.targetRoot, ec)) {
        if (!options.extrasMissingFrom.empty()) {
            countAgainstStick(plan, options.extrasMissingFrom, options.cancel);
        }
        std::vector<std::string> extras = extrasOnTarget(options.targetRoot, plan);
        preview.extrasStay = extrasStayReason(*opened.manifest);
        preview.logNotes = logNotesOf(options.targetRoot, plan, extras, preview.extrasStay);
        dropSetsFromExtras(extras, setsLeftAlone(plan));
        preview.extras = extras.size();
        preview.extrasSeen = extrasAsSeen(options.targetRoot, extras);
        preview.targetHasEngineLibrary = fs::exists(engine::engineMainDatabasePath(options.targetRoot), ec);
        preview.freeBytesAtTarget = availableBytes(options.targetRoot);
        preview.enoughFreeSpace = preview.freeBytesAtTarget
            && *preview.freeBytesAtTarget >= plan.bytesToWrite + options.freeSpaceMarginBytes;
    }
    return preview;
}

namespace {
// What a run found out about how it failed, kept outside the summary so
// every way out of executeRun() reports it (#232).
struct RunFailures
{
    std::shared_ptr<std::atomic<bool>> archiveRead = std::make_shared<std::atomic<bool>>(false);
    bool targetWrite = false;
};

RestoreSummary executeRun(const RestoreOptions &options, ProgressReporter &reporter, RunFailures &failures);
}  // namespace

RestoreSummary RestoreStickBackup::execute(const RestoreOptions &options, ProgressReporter &reporter)
{
    RunFailures failures;
    RestoreSummary summary = executeRun(options, reporter, failures);
    summary.archiveReadFailed = failures.archiveRead->load();
    summary.targetWriteFailed = failures.targetWrite;
    return summary;
}

namespace {
// Sync after Rekordbox Export's record of the stick (#476): what the
// libraries were when a Sync last saved. A backup without one was taken
// before that Sync, so once the restore writes a library database (either
// one alone too) or one of rekordbox's analysis files, the record describes libraries the stick no longer
// has, and Sync would take the restored rekordbox values for changes made
// in rekordbox and tick them over the player's. It goes before the first
// file is written: a file that fails, or a run that stops part way,
// leaves libraries the record does not describe either. Sync then asks
// as on a stick it never recorded. A restore that writes no library file
// leaves the record: without one, Sync takes what only rekordbox has for
// added there (a playlist deleted on the player would come back). A
// backup that holds a record of its own other than the stick's takes the
// stick's away too, before it writes its own. A failed removal is a
// warning.
//
// The record's companion (Seabass/rekordbox-baseline-more.tsv.gz, #368)
// speaks of the same libraries: the tracks deleted from them, the genres
// both held. Kept, a restored track would still count as deleted. It is
// decided apart from the record, since a deletion writes the companion and
// leaves the record as it was: the stick's goes when a library file is
// written or the record goes, at the same moment, unless it already is the
// backup's. A backup that holds its own writes it afterwards, as any file;
// if that write fails, the stick has no companion rather than a stale one.
//
// And so with the list of the Engine playlists that hold rekordbox's My Tags
// (Seabass/engine-my-tags.tsv, #369), when Engine's m.db is written: it tells
// them by their ids, which the older library may have given a playlist of the
// DJ's.
void removeRecordTheBackupLacks(const fs::path &targetRoot, const RestorePlan &plan,
                                const std::set<std::string> &setsHeldOnTarget, RestoreSummary &summary)
{
    const RunWords forRun{summary.isCopy};
    const fs::path record = infrastructure::paths::stickRekordboxBaseline(targetRoot);
    const std::string recordKey = normalizedPathKey(pathToGenericUtf8(record.lexically_relative(targetRoot)));
    const fs::path companion = infrastructure::paths::stickRekordboxBaselineMore(targetRoot);
    const std::string companionKey = normalizedPathKey(pathToGenericUtf8(companion.lexically_relative(targetRoot)));
    std::set<std::string> databases;
    for (const char *database : {"PIONEER/rekordbox/export.pdb", "PIONEER/rekordbox/exportLibrary.db"}) {
        databases.insert(normalizedPathKey(database));
    }
    const std::string engineKey =
        normalizedPathKey(pathToGenericUtf8(engine::engineMainDatabasePath(targetRoot).lexically_relative(targetRoot)));
    databases.insert(engineKey);
    const fs::path tagLists = infrastructure::paths::stickEngineMyTags(targetRoot);
    const std::string tagListsKey = normalizedPathKey(pathToGenericUtf8(tagLists.lexically_relative(targetRoot)));
    // rekordbox's cues live in its analysis files: a backup may hold those
    // without a database.
    const std::string analysis = normalizedPathKey("PIONEER/USBANLZ") + "/";
    bool writesLibrary = false;
    const PlannedEntry *backupRecord = nullptr;
    const PlannedEntry *backupCompanion = nullptr;
    bool writesEngine = false;
    bool tagListsUnchanged = false;
    for (const PlannedEntry &file : plan.files) {
        const std::string key = normalizedPathKey(pathToGenericUtf8(file.relative));
        if (key == recordKey) {
            backupRecord = &file;
            continue;
        }
        if (key == companionKey) {
            backupCompanion = &file;
            continue;
        }
        if (key == tagListsKey) {
            tagListsUnchanged = file.unchanged;
            continue;
        }
        const bool written = !file.unchanged && !isHeldBack(plan, file) && !(file.databaseMember && setsHeldOnTarget.count(file.setMainPath) != 0);
        const std::string library = file.databaseMember ? normalizedPathKey(file.setMainPath) : key;
        writesLibrary = writesLibrary || (written && (databases.count(library) != 0 || library.rfind(analysis, 0) == 0));
        writesEngine = writesEngine || (written && library == engineKey);
    }
    // The backup's own record is restored with its libraries. When it is
    // not the stick's, the stick's goes first all the same: a write of the
    // backup's that fails must not leave the later one over the older
    // libraries.
    const bool removes = backupRecord != nullptr ? !backupRecord->unchanged : writesLibrary;
    const bool removesCompanion =
        (writesLibrary || removes) && !(backupCompanion != nullptr && backupCompanion->unchanged);
    const bool removesTagLists = writesEngine && !tagListsUnchanged;
    if (!removes && !removesCompanion && !removesTagLists) {
        return;
    }
    const std::string libraries = forRun(", does not describe the libraries this backup brings back and could not be ",
                                         ", does not describe the libraries copied from the source stick and could not be ");
    bool removed = false;
    const auto removeFromStick = [&](const fs::path &file, const std::string &what, const std::string &advice) {
        const std::string name = pathToGenericUtf8(file.lexically_relative(targetRoot));
        std::error_code ec;
        const fs::file_status status = fs::symlink_status(longPathSafe(file), ec);
        if (status.type() == fs::file_type::not_found) {
            return;
        }
        if (ec) {
            summary.warnings.push_back(name + what + libraries + "looked at: " + ec.message() + advice);
            return;
        }
        std::string failure;
        if (!infrastructure::removeEntry(file, failure)) {
            summary.warnings.push_back(name + what + libraries + "removed: " + failure + advice);
            return;
        }
        removed = true;
    };
    if (removes) {
        removeFromStick(record, ", the record of the last Sync after rekordbox Export",
                        forRun(". Sync may take the restored rekordbox values for changes made in rekordbox; remove the file "
                               "before you sync.",
                               ". Sync may take the copied rekordbox values for changes made in rekordbox; remove the file "
                               "before you sync."));
    }
    if (removesCompanion) {
        removeFromStick(companion, ", the companion of the record of the last Sync after rekordbox Export",
                        forRun(". Sync may take restored tracks for deleted ones; remove the file before you sync.",
                               ". Sync may take copied tracks for deleted ones; remove the file before you sync."));
    }
    if (removesTagLists) {
        removeFromStick(tagLists, ", the list of the Engine playlists that hold rekordbox's My Tags",
                        ". Sync may take a playlist of your own for one of them; remove the file before you sync.");
    }
    if (removed) {
        // On the drive before the libraries are.
        infrastructure::fsyncDirectoryContaining(seabass::pathToUtf8(record));
    }
}

RestoreSummary executeRun(const RestoreOptions &options, ProgressReporter &reporter, RunFailures &failures)
{
    RestoreSummary summary;
    summary.isCopy = options.isCopy;
    const RunWords forRun{options.isCopy};
    // Every way out before the first write (#232): the stick is as this
    // run found it, which the page says, and the record of an earlier
    // restore stays as it was. A stick already partly restored is not
    // "unchanged" in the sense the user reads.
    const auto untouched = [&summary, &options](std::string reason, const std::string &after = {}) {
        summary.stickUntouched = true;
        summary.stillPartlyRestored = options.targetPartlyRestored;
        summary.message = std::move(reason)
                          + (options.targetPartlyRestored
                                 ? "; nothing more was written, and the stick is still only partly restored from the "
                                   "restore that stopped earlier"
                                 : "; nothing was changed")
                          + after;
        return summary;
    };
    // Held for the whole call, before the recovering open below: recovery
    // truncates an in-flight archive, so this must exclude a concurrent
    // BackupStick/CompactStickBackup/another restore on the same archive,
    // not just the restore's own writes.
    std::unique_ptr<infrastructure::backup::StickWriteLock> lock;
    Opened opened;
    try {
        lock = std::make_unique<infrastructure::backup::StickWriteLock>(
            journal::lockPathFor(options.archivePath));
    } catch (const infrastructure::backup::StickBusyError &e) {
        return untouched(e.what());
    } catch (const std::exception &e) {
        // Only a folder nobody can write to (a read-only share, a
        // write-protected folder) may do without the lock: nothing can be
        // writing the archive there either. Any other failure -- a full
        // disk, a lock file another account owns -- is reported, not
        // quietly run unlocked beside a backup that may hold the lock.
        if (folderIsWritable(options.archivePath.parent_path())) {
            return untouched(std::string("could not lock the backup: ") + e.what());
        }
        opened.canWrite = false;
    }
    opened.ioFailed = failures.archiveRead;
    if (!opened.open(options.archivePath, Opened::Journal::Recover)) {
        return untouched(opened.error);
    }
    // Half is a deliberately blunt line. A handful of unreadable entries
    // among thousands is already handled per-file below (one line in
    // writeErrors, everything else still restores); this is for the other
    // case, where the archive itself is not usable and every one of those
    // per-file attempts is doomed before it starts. Refusing here is what
    // stands between that and grinding through the whole plan file by
    // file, creating a directory for every one of them, to land on
    // "Restored 9 files, but with problems" as the first hint of the
    // real scale of it -- past the point of taking the target stick back.
    if (const std::size_t total = opened.reader->entries().size(); total > 0 && opened.unreadableEntries * 2 > total) {
        return untouched(std::to_string(opened.unreadableEntries) + " of " + std::to_string(total)
                         + forRun(" entries in this backup have no readable data: the archive appears to be damaged",
                                  " entries in the backup of the source stick have no readable data: the archive appears "
                                  "to be damaged"));
    }
    std::error_code ec;
    if (!fs::is_directory(options.targetRoot, ec)) {
        return untouched(forRun("the restore target is not a directory: ", "the target is not a directory: ") + seabass::pathToUtf8(options.targetRoot));
    }
    // The background prefetches reading the target stop, and nothing is
    // replaced until they have let go of its files (#229): Windows refuses
    // to replace a file that is open. Held to the end of the restore, so
    // none starts on a half restored stick.
    PrefetchRegistry::WaitOptions wait;
    wait.cancel = options.cancel;
    wait.stickIdentity = options.targetIdentity;
    wait.stickSerial = options.targetSerial;
    const std::string targetRoot = infrastructure::paths::normalStickRoot(seabass::pathToUtf8(options.targetRoot));
    // The target's catalogs before the wait: the restore was asked for
    // the stick as it was, not as something else left it while it was
    // away.
    const std::string targetPioneer = seabass::pathToUtf8(options.targetRoot / "PIONEER");
    const std::string targetEngine = seabass::pathToUtf8(options.targetRoot / "Engine Library");
    const infrastructure::StickCatalogStamps catalogsBefore =
        infrastructure::stampStickCatalogs(targetPioneer, targetEngine);
    const PrefetchRegistry::WriteScope reads = PrefetchRegistry::instance().beginWrite(targetRoot, wait);
    switch (reads.entered()) {
    case PrefetchRegistry::Entered::Cancelled:
    case PrefetchRegistry::Entered::Quitting:
        return untouched("cancelled");
    case PrefetchRegistry::Entered::StickGone:
        return untouched("the stick was removed, and what came back could not be verified as the same stick");
    case PrefetchRegistry::Entered::StickElsewhere:
        return untouched("the stick was removed and came back at another place");
    case PrefetchRegistry::Entered::LibraryClosed:
        return untouched("the target folder was closed");
    case PrefetchRegistry::Entered::Clear:
        break;
    }
    if (reads.stickCameBack()
        && !infrastructure::stickCatalogsChangedSince(catalogsBefore, targetPioneer, targetEngine).empty()) {
        return untouched("the stick was changed elsewhere while Seabass waited for it to come back");
    }
    // A backup kept on the target itself was open on the filesystem that
    // went away: nothing more can be read from it.
    if (reads.stickCameBack() && pathIsAtOrUnder(seabass::pathToUtf8(options.archivePath), targetRoot)) {
        return untouched(forRun("the stick was removed while the restore waited, and the backup on it with it",
                                "the stick was removed while the copy waited, and the backup of the source stick on it with it"),
                         forRun(". Start the restore again", ". Start the copy again"));
    }

    RestoreProgress progress;
    auto report = [&](RestoreProgress::Phase phase) {
        progress.phase = phase;
        if (options.onProgress) {
            options.onProgress(progress);
        }
    };
    report(RestoreProgress::Phase::Analyzing);
    RestorePlan plan = planRestore(*opened.reader, *opened.manifest, options);
    progress.filesTotal = plan.files.size();
    {
        std::map<std::string, const ManifestRow *> rows;
        for (const ManifestRow &row : opened.manifest->rows) {
            rows.emplace(row.path, &row);
        }
        for (const PlannedEntry &file : plan.files) {
            RestoreFileStamp stamp;
            stamp.relative = pathToGenericUtf8(file.relative);
            if (!isPlayerWrittenPath(stamp.relative) || (file.databaseMember && file.setMainPath != file.name)) {
                continue;  // the music no player writes; a database's logs its main file's fingerprint covers
            }
            const CentralEntry &entry = opened.reader->entries()[file.index];
            stamp.backupSize = entry.size;
            stamp.backupMtimeUnix = entry.mtimeUnix;
            const fs::path target = longPathSafe(options.targetRoot / file.relative);
            std::error_code stampEc;
            if (fs::is_regular_file(target, stampEc)) {
                stamp.startSize = fs::file_size(target, stampEc);
                const fs::file_time_type time = stampEc ? fs::file_time_type{} : fs::last_write_time(target, stampEc);
                stamp.startMtimeUnix = stampEc ? 0 : toUnixSeconds(time);
                stamp.presentAtStart = !stampEc;
            }
            if (file.databaseMember) {
                stamp.database = true;
                const auto row = rows.find(file.name);
                stamp.backupFingerprint = row == rows.end() ? std::string() : row->second->extra;
                if (const std::optional<DbSetFingerprint> live = fingerprintDbSet(target)) {
                    stamp.startFingerprint = live->toHex();
                }
            }
            summary.libraryStamps.push_back(std::move(stamp));
        }
    }
    progress.bytesTotal = plan.totalBytes;
    RestoreBar bar;
    bar.total = plan.totalBytes;
    // Only with a reason to doubt the drive (#407): otherwise a file with
    // the backup's size and mtime is the backup's, and is not read. Its
    // part of the bar is the same either way: read, or done from the start.
    // And after a run that was cut short: a file can have its size and time
    // there without all of its content (#604). A run that was stopped with
    // all it wrote confirmed leaves no doubt (targetPartlyRestored). Not while a flush that failed
    // stands: the stick reads well from the computer's memory then.
    const bool flushStands = options.earlierFailedFlush && !options.earlierFailedFlush->unplugged;
    progress.afterACut = options.earlierFailedFlush && !flushStands;
    progress.onlyThePlace = progress.afterACut && options.earlierFailedFlush->onlyThePlace;
    const bool checkUnchanged = options.checkEveryFile || options.readErrorsSeen || plan.targetStatFailed || progress.afterACut;
    bar.toRead = plan.totalBytes - plan.bytesToWrite;
    const bool writesAfter = plan.bytesToWrite > 0;
    const bool comparedAll = !checkUnchanged || compareContent(
        plan, *opened.reader, *opened.manifest, options,
        [&](const PlannedEntry &file, std::size_t files, std::uint64_t bytes) {
            progress.currentFile = file.name;
            progress.filesDone = files;
            progress.bytesDone = bar.reading(bytes);
            progress.bytesMoved = bytes;
            progress.bytesLeft = writesAfter ? std::nullopt : std::optional<std::uint64_t>(bar.toRead - bytes);
            report(RestoreProgress::Phase::Comparing);
        });
    bar.toWrite = plan.bytesToWrite;
    const auto goneUntouched = [&summary, &options, &forRun] {
        summary.stickUntouched = true;
        summary.stillPartlyRestored = options.targetPartlyRestored;
        summary.driveRemoved = true;
        summary.message = options.targetPartlyRestored
                              ? "The drive went before anything more was written. It is still only partly "
                                "restored from the restore that stopped earlier: reconnect it and carry on, or "
                                "restore again."
                              : forRun("The drive went before anything was written. Reconnect it and restore again.",
                                       "The drive went before anything was written. Reconnect it and clone again.");
        return summary;
    };
    if (!comparedAll) {
        summary.stickUntouched = true;
        summary.stillPartlyRestored = options.targetPartlyRestored;
        if (options.cancel.cancelled()) {
            summary.status = RestoreSummary::Status::Cancelled;
            summary.message = options.targetPartlyRestored
                                  ? "cancelled before anything more was written; the stick is still only partly "
                                    "restored from the restore that stopped earlier. Restore again to finish it"
                                  : "cancelled; nothing was changed";
        } else {
            return goneUntouched();
        }
        return summary;
    }
    summary.rejected = plan.rejected;
    summary.filesUnchanged = plan.unchanged;
    // The exact mode's walk also finds what an earlier, stopped restore
    // left; an overlay walks for those after its writes (below).
    std::vector<std::string> leftoversOnTarget;
    std::vector<std::string> undecidedOnTarget;
    std::set<std::string> keptSpellings = plan.keptSpellings;
    std::vector<std::string> shmFiles;
    std::vector<std::string> extras =
        options.exact ? extrasOnTarget(options.targetRoot, plan, &leftoversOnTarget, &undecidedOnTarget, &keptSpellings, &shmFiles)
                      : std::vector<std::string>{};
    // A backup that did not read the whole stick leaves out what it could
    // not read, and the stick may well hold it: nothing is extra then, in
    // a Carry On of such a restore as well (extrasFound stays empty).
    std::string notAllRead = extrasStayReason(*opened.manifest);
    if (options.isCopy && !notAllRead.empty()) {
        notAllRead = "not all of the source stick could be read";
    }
    if (options.exact && !notAllRead.empty()) {
        if (!extras.empty()) {
            summary.warnings.push_back("Nothing was removed from the drive, because " + notAllRead
                                       + ", so Seabass cannot tell which files are extra.");
        }
        extras.clear();
        shmFiles.clear();
        undecidedOnTarget.clear();
    }
    summary.targetIsStick = options.targetIsStick;
    summary.flushFailedEarlier = options.earlierFailedFlush && !options.earlierFailedFlush->unplugged;
    summary.flushFailedAgain = summary.flushFailedEarlier && options.earlierFailedFlush->again;
    if (summary.flushFailedEarlier) {
        // Every file reads well from the computer's memory, and the flush
        // that lost some of them has been reported (#532).
        summary.warnings.push_back(std::string("not everything an earlier restore or copy wrote reached this USB Stick")
                                   + (extras.empty() ? "" : ", so nothing was removed from it"));
        extras.clear();
        shmFiles.clear();
        undecidedOnTarget.clear();
    }

    const auto freeBytesAtTarget = [&options]() -> std::optional<std::uint64_t> {
        return options.freeBytesForTesting ? options.freeBytesForTesting(options.targetRoot)
                                           : availableBytes(options.targetRoot);
    };
    const std::optional<std::uint64_t> freeBytes = freeBytesAtTarget();
    if (!freeBytes) {
        return untouched("the free space on the target could not be measured");
    }
    if (*freeBytes < plan.bytesToWrite + options.freeSpaceMarginBytes) {
        return untouched("not enough free space on the target: needs "
                         + std::to_string(plan.bytesToWrite + options.freeSpaceMarginBytes) + " bytes, "
                         + std::to_string(*freeBytes) + " available");
    }

    // The folders of what is restored are made only while the target is there (execute() refused one that
    // was not, above): a target pulled during the restore (a stick, or a folder that went with it) must not be
    // made again at its place, with the rest of the files written there, on the computer's own disk, and the
    // restore reported as done (#308). A target that is a stick must also still be a stick root
    // (infrastructure::paths::isStickRoot): a mount point that stays after the stick went is not.
    const auto makeTargetFolder = [&](const fs::path &folder, std::error_code &madeEc) {
        if (!fs::is_directory(longPathSafe(options.targetRoot), madeEc)) {
            madeEc = madeEc ? madeEc : std::make_error_code(std::errc::no_such_device);
            return false;
        }
        // Not beside a folder this Mac lists and cannot open (#487).
        return infrastructure::paths::makeFolderOnStick(longPathSafe(folder),
                                                        options.targetIsStick ? options.targetRoot : fs::path(), madeEc);
    };

    // Whether the very folder this began on went, also where a mount point
    // or another stick is in its place.
    const infrastructure::paths::FolderIdentity targetAtStart = infrastructure::paths::folderIdentityOf(options.targetRoot);
    const auto targetGone = [&] {
        std::error_code goneEc;
        return targetAtStart.known ? !(infrastructure::paths::folderIdentityOf(options.targetRoot) == targetAtStart)
                                   : !fs::is_directory(longPathSafe(options.targetRoot), goneEc);
    };

    std::map<std::string, const ManifestRow *> rowsByPath;
    for (const ManifestRow &row : opened.manifest->rows) {
        rowsByPath.emplace(row.path, &row);
    }

    // A database set is restored whole or not at all, and that includes
    // a set the backup holds only part of. When the target already has a
    // whole copy of a member the backup could only salvage in part, the
    // good copy stays -- see below -- and so must its siblings: a -wal
    // written from the backup beside the target's own main file is a
    // database made of two different moments.
    std::set<std::string> setsHeldOnTarget;
    for (const PlannedEntry &file : plan.files) {
        auto rowIt = rowsByPath.find(file.name);
        if (!file.databaseMember || file.unchanged || rowIt == rowsByPath.end() || rowIt->second->salvagedFromSize == 0) {
            continue;
        }
        std::error_code existsEc;
        const std::uint64_t onTarget = fs::file_size(longPathSafe(options.targetRoot / file.relative), existsEc);
        if (!existsEc && onTarget >= rowIt->second->salvagedFromSize) {
            setsHeldOnTarget.insert(file.setMainPath);
        }
    }
    // Neither written nor taken apart: with the sets held above, those whose
    // log the backup may just not have read, and those the backup has only
    // the log of.
    std::set<std::string> setsKept = setsLeftAlone(plan);
    setsKept.insert(setsHeldOnTarget.begin(), setsHeldOnTarget.end());
    for (const auto &[main, logs] : plan.setsLeftWithLog) {
        summary.warnings.push_back(main + ": left as it is on this drive, with " + logs + " beside it. "
                                   + forRun("The log is not in the backup, but ", "No such log was copied from the source stick, but ")
                                   + notAllRead
                                   + forRun(", so Seabass cannot tell whether the database needs it. To get the backup's database, "
                                            "restore onto another, empty drive. If you only have this one, back it up first, then "
                                            "empty it and restore again.",
                                            ", so Seabass cannot tell whether the database needs it. To get the source stick's "
                                            "database, clone onto another, empty drive. If you only have this one, back it up "
                                            "first, then empty it and clone again."));
    }
    // Only what the person was asked about is removed (#631): with more on the
    // target by now, it is for them to say so again. Before anything is
    // written, so that a no leaves the target as it was.
    std::size_t notConfirmed = 0;
    if (options.exact && options.confirmedExtras) {
        std::vector<std::string> toRemove = extras;
        dropSetsFromExtras(toRemove, setsKept);
        dropSetsFromExtras(toRemove, setsWritten(plan, setsKept));
        notConfirmed = extrasNotSeen(options.targetRoot, toRemove, *options.confirmedExtras);
        if (restoreAfterExtrasCheckHookForTesting) {
            restoreAfterExtrasCheckHookForTesting();
        }
    }
    // Nothing is written before this, the record's removal included: a
    // restore cancelled by now leaves the stick as it was.
    if (options.cancel.cancelled()) {
        summary.status = RestoreSummary::Status::Cancelled;
        return untouched("cancelled");
    }
    std::string refusal;
    const TargetToLookAt asPicked{options.targetRefusal, options.targetRoot, options.targetIsStick, options.cancel};
    const TargetLook beforeWriting = lookAtTarget(asPicked, refusal);
    if (beforeWriting == TargetLook::Cancelled) {
        summary.status = RestoreSummary::Status::Cancelled;
        return untouched("cancelled");
    }
    if (beforeWriting == TargetLook::Gone) {
        return goneUntouched();
    }
    if (beforeWriting == TargetLook::Silent) {
        refusal = targetIsSilent(options.targetLabel, options.targetIsStick)
            + (options.targetPartlyRestored ? "Nothing more was written to it, so it is still only partly restored from the "
                                              "restore that stopped earlier. "
                                            : "Nothing was written to it. ")
            + whatToDoWithASilentTarget(options.targetIsStick);
    }
    if (beforeWriting == TargetLook::Another || beforeWriting == TargetLook::Silent) {
        summary.notTheTarget = true;
        summary.stickUntouched = true;
        summary.stillPartlyRestored = options.targetPartlyRestored;
        summary.message = refusal;
        return summary;
    }
    // Asked again only about the stick that was confirmed: after the look, so
    // that files of another one are never called new files of this one (#631).
    if (notConfirmed > 0) {
        summary.extrasNotConfirmed = notConfirmed;
        return untouched("files that are not in the backup were added to the drive, or changed on it, after they "
                         "were counted. Look at the new number and restore again");
    }
    removeRecordTheBackupLacks(options.targetRoot, plan, setsHeldOnTarget, summary);

    for (const PlannedEntry &dir : plan.directories) {
        fs::path target = options.targetRoot / dir.relative;
        if (!fs::is_directory(target, ec)) {
            if (makeTargetFolder(target, ec) && !ec) {
                ++summary.directoriesCreated;
            } else if (ec) {
                summary.writeErrors.push_back(dir.name + ": " + ec.message());
                ec.clear();
            }
        }
    }

    // And an exact restore must not then remove the set's other members
    // from the target as extras. The backup may hold only the main file
    // -- a -wal the failing stick would not open is simply not in it --
    // and the target's own -wal or -journal is part of the copy being
    // kept: removed, the kept database loses the commits in it, or is
    // left mid-transaction.
    dropSetsFromExtras(extras, setsKept);

    const auto stampOf = [&](const std::string &extra) { return extraStampOf(options.targetRoot, extra); };
    if (options.exact) {
        summary.extrasFound = extras;
        // As they were confirmed, where they were: one that changed since the
        // check above is not taken for the one on the list, by the look before
        // the removal or by a run that carries on.
        const SeenStamps confirmed(options.confirmedExtras ? options.confirmedExtras->stamps
                                                           : std::map<std::string, RestoreExtraStamp>{});
        for (const std::string &extra : extras) {
            if (const RestoreExtraStamp *asConfirmed = confirmed.of(extra)) {
                summary.extraStamps[extra] = *asConfirmed;
            } else if (const auto stamp = stampOf(extra)) {
                summary.extraStamps[extra] = *stamp;
            }
        }
    }
    // The old log of a database this run writes goes with the old database
    // (writeEntry()): it is no extra, and is never named as kept.
    dropSetsFromExtras(extras, setsWritten(plan, setsKept));
    if (options.exact && options.removableExtras) {
        // Only what was on the stick when the earlier run stopped goes;
        // what was put on it since stays, and so does a folder that holds
        // any of it.
        std::set<std::string> removableKeys;
        for (const std::string &path : *options.removableExtras) {
            removableKeys.insert(normalizedPathKey(path));
        }
        // A file that was there at the stop but looks different now was
        // changed since (a player wrote its library, a computer its
        // music): it is kept as well, and named apart.
        const SeenStamps stampAtStop(options.removableExtraStamps);
        std::vector<std::string> kept;
        std::set<std::string> changed;
        std::vector<std::string> removable;
        for (const std::string &extra : extras) {
            const std::string key = normalizedPathKey(extra);
            if (removableKeys.count(key) == 0) {
                kept.push_back(extra);
                continue;
            }
            if (const RestoreExtraStamp *before = stampAtStop.of(extra)) {
                const auto now = stampOf(extra);
                if (!now || !(*now == *before)) {
                    kept.push_back(extra);
                    changed.insert(extra);
                    continue;
                }
            }
            removable.push_back(extra);
        }
        // A database and its -wal and -journal are one: a player's
        // new cues may sit in a log beside an unchanged database, and
        // either half alone is useless. One of them kept keeps them all,
        // named apart (follow-up review of fef9f452e).
        std::set<std::string> keptWithDatabase;
        {
            const auto databaseOf = [](const std::string &key) {
                for (const char *suffix : {"-wal", "-shm", "-journal"}) {
                    const std::size_t n = std::char_traits<char>::length(suffix);
                    if (key.size() > n && key.compare(key.size() - n, n, suffix) == 0) {
                        return key.substr(0, key.size() - n);
                    }
                }
                return key;
            };
            std::set<std::string> databasesKept;
            for (const std::string &path : kept) {
                databasesKept.insert(databaseOf(normalizedPathKey(path)));
            }
            std::vector<std::string> stillRemovable;
            for (const std::string &path : removable) {
                if (databasesKept.count(databaseOf(normalizedPathKey(path))) != 0) {
                    kept.push_back(path);
                    keptWithDatabase.insert(path);
                } else {
                    stillRemovable.push_back(path);
                }
            }
            removable = std::move(stillRemovable);
        }
        // Every folder that holds a kept path, found by walking each kept
        // path's parents once: a set lookup per folder afterwards.
        std::set<std::string> foldersHoldingKept;
        for (const std::string &path : kept) {
            std::string key = normalizedPathKey(path);
            for (std::size_t slash = key.rfind('/'); slash != std::string::npos && slash > 0;  // path-ok: a file path
                 slash = key.rfind('/', slash - 1)) {  // path-ok: a file path
                if (!foldersHoldingKept.insert(key.substr(0, slash)).second) {
                    break;
                }
            }
        }
        const auto holdsAKeptPath = [&foldersHoldingKept](const std::string &folder) {
            return foldersHoldingKept.count(normalizedPathKey(folder)) != 0;
        };
        removable.erase(std::remove_if(removable.begin(), removable.end(), holdsAKeptPath), removable.end());
        for (const std::string &path : kept) {
            if (holdsAKeptPath(path)) {
                continue;
            }
            if (keptWithDatabase.count(path) != 0) {
                summary.keptWithChangedDatabase.push_back(path);
                continue;
            }
            (changed.count(path) != 0 ? summary.keptChangedAfterStop : summary.keptAddedAfterStop).push_back(path);
        }
        std::sort(summary.keptWithChangedDatabase.begin(), summary.keptWithChangedDatabase.end());
        std::sort(summary.keptAddedAfterStop.begin(), summary.keptAddedAfterStop.end());
        std::sort(summary.keptChangedAfterStop.begin(), summary.keptChangedAfterStop.end());
        extras = std::move(removable);
    }

    // Every file this run wrote, flushed together once it is done
    // (flushWrittenFiles()): what it reports as restored is on the drive,
    // the cancel and drive-gone paths included, and a restore of ten
    // thousand files in thousands of folders pays a few flushes, not one
    // per file and folder (#386). In the order written, so folder by
    // folder. UTF-8, by the rule in utf8_path.hpp.
    std::vector<std::string> written;
    // Temporary copies a "could not replace" kept: the one copy left of a file, so the sweep leaves them.
    std::vector<std::string> keptTemps;
    std::set<std::string> marksNamedInErrors;  // logs kept apart under their temporary name, said in an error (#511)
    // Logs kept aside and named in a write error (#511): the sweep does not
    // name them again, nor as left by an earlier restore when this run moved
    // them.
    std::vector<fs::path> keptAsides;
    // How much of `written` is on the drive already, and how much is not: the
    // data goes out in groups while the restore runs (by default about 64 MB or
    // 2000 files), so the bar counts what has reached the drive, and the flush at
    // the end has only the last group to wait for, not the whole restore.
    std::size_t flushedFiles = 0;
    std::uint64_t unflushedBytes = 0;
    // The files are closed later, by other threads: each flush waits for
    // them, and fails for one that could not be closed.
    const infrastructure::LateCloses closes(pathToUtf8(options.targetRoot));
    const auto flushWritten = [&]() -> std::string {
        std::string error;
        const std::vector<std::string> rest(written.begin() + static_cast<std::ptrdiff_t>(flushedFiles), written.end());
        if (!infrastructure::flushWrittenFiles(pathToUtf8(options.targetRoot), rest, error, &closes)) {
            return forRun("the restored files could not all be written out to the drive: ",
                          "the copied files could not all be written out to the drive: ") + error;
        }
        written.clear();
        flushedFiles = 0;
        unflushedBytes = 0;
        summary.writesUnconfirmed = summary.flushFailed;  // a lost write is reported once
        return {};
    };

    // Measured against the whole backup (see RestoreProgress): what is
    // already on the target counts as done from the start, so a restore
    // run again after an interruption picks the bar up where it was.
    progress.filesAlreadyPresent = plan.unchanged;
    std::uint64_t highestWritten = 0;
    const auto wrote = [&](std::uint64_t bytes) {
        bytes = std::max(bytes, highestWritten);  // the bar never goes back
        highestWritten = bytes;
        progress.bytesDone = bar.writing(bytes);
        progress.bytesMoved = bytes;
        progress.bytesLeft = bar.toWrite - std::min(bytes, bar.toWrite);
    };
    wrote(0);
    progress.bytesAlreadyPresent = progress.bytesDone;
    // The comparing counted every file it read; one that is written again
    // does not take the count back.
    progress.filesDone = std::max(progress.filesDone, progress.filesAlreadyPresent);
    // Every file this run deals with moves the bar, whatever became of
    // it: one written, one that failed, and one deliberately left alone
    // are each a file the restore is past. Counting only the written ones
    // left the bar short of its total on any run with a problem in it.
    // Database sets this run did not put on the target whole: a member
    // held back, only partly restored, or not written. What is there is
    // not known to be the backup's, so it is never recorded as such.
    std::set<std::string> setsNotPlaced;
    // The main files among them that failed: the drive has the old one.
    std::set<std::string> mainsNotWritten;
    std::set<std::string> mainsPlaced;  // databases this run put in place
    std::set<std::string> setsSalvaged;  // sets of which the backup holds a member only in part
    std::map<std::string, PlacedMain> placedMains;  // the same, as placed
    // Those that were written, but not confirmed by the drive: the old logs
    // stay aside for the next restore.
    std::set<std::string> mainsNotConfirmed;
    for (const auto &[main, logs] : plan.setsLeftWithLog) {
        setsNotPlaced.insert(main);
    }
    std::string setUnderWay;  // the database the last file belongs to
    std::size_t filesPassed = progress.filesAlreadyPresent;
    std::uint64_t bytesPassed = 0;
    auto passFile = [&](const PlannedEntry &file) {
        ++filesPassed;
        bytesPassed += file.size;
        progress.filesDone = std::max(progress.filesDone, filesPassed);
        wrote(bytesPassed - std::min(bytesPassed, unflushedBytes));  // what is still on its way is not counted
        const std::size_t onItsWay = written.size() - flushedFiles;
        reporter.tick(progress.filesDone - std::min(progress.filesDone, onItsWay));
        report(RestoreProgress::Phase::Writing);
    };
    report(RestoreProgress::Phase::Writing);
    reporter.start(forRun("Restoring files", "Copying files"), progress.filesTotal);
    bool targetLost = false;  // the target went during the restore: no file after that is written
    // A write that failed, and not because the backup could not be read or
    // the drive is full: what a stick whose mount still answers after the
    // pull gives (#232).
    const auto noteTargetWriteFailed = [&](std::uint64_t bytes) {
        if (failures.archiveRead->load()) {
            return;
        }
        // Room for the file and a little more: not a full disk.
        const std::optional<std::uint64_t> free = freeBytesAtTarget();
        if (!free || *free > bytes + (std::uint64_t{1} << 20)) {
            failures.targetWrite = true;
        }
    };
    bool firstWriteTold = false;
    bool pulledTold = false;
    const auto tellPulled = [&] {
        if (options.onPulledWhileWriting && !std::exchange(pulledTold, true)) {
            options.onPulledWhileWriting();
        }
    };
    // `unconfirmed`: files written whose flush did not come back, so they are not told as complete.
    const auto driveGone = [&](std::size_t unconfirmed) {
        tellPulled();
        summary.writesUnconfirmed = true;
        summary.status = RestoreSummary::Status::Failed;
        summary.driveRemoved = true;
        const std::size_t complete = summary.filesWritten - std::min(summary.filesWritten, unconfirmed);
        // Read under the popup's title "The drive was removed", and
        // on its own as the page's status line, so it names the drive.
        summary.message = std::to_string(complete) + (complete == 1 ? " file was" : " files were")
                          + forRun(" restored before the drive went; ", " copied before the drive went; ") + (complete == 1 ? "that one is" : "those are") + " complete."
                          + (unconfirmed > 0 ? " " + std::to_string(unconfirmed) + (unconfirmed == 1 ? " more was" : " more were")
                                                   + " written but not confirmed on the drive."
                                             : std::string())
                          + forRun(" Reconnect it and restore again to continue where this left off.",
                                   " Reconnect it and clone again to continue where this left off.");
    };
    // Told at once: a crash after it must not lose it.
    const auto noteFlushFailed = [&] {
        summary.writesUnconfirmed = true;  // also with no file of this run on its way
        std::error_code thereEc;
        if (targetLost || !fs::is_directory(longPathSafe(options.targetRoot), thereEc)) {
            tellPulled();  // gone, and nothing of it is in the computer's memory any more
            return;
        }
        summary.flushFailed = true;
        summary.flushFailedAgain = options.earlierFailedFlush
                                   && ((options.earlierFailedFlush->unplugged && !options.earlierFailedFlush->onlyPulled)
                                       || options.earlierFailedFlush->again);
        if (options.onFlushFailed) {
            options.onFlushFailed();
        }
    };
    const auto stoppedByCancel = [&]() -> RestoreSummary & {
        reporter.finish();
        summary.status = RestoreSummary::Status::Cancelled;
        summary.message = summary.writeErrors.empty()
                              ? forRun("cancelled; files already restored are complete, nothing half-written was left behind",
                                       "cancelled; files already copied are complete, nothing half-written was left behind")
                              : forRun("cancelled; the files already restored could not all be written out to the drive",
                                       "cancelled; the files already copied could not all be written out to the drive");
        if (const std::string advice = failedFlushSentence(summary); !advice.empty()) {
            summary.message += ". " + advice;
        }
        return summary;
    };
    for (const PlannedEntry &file : plan.files) {
        // Not between a database and its own log: the one without the other
        // is an older database, or a damaged one.
        const bool sameSet = file.databaseMember && file.setMainPath == setUnderWay;
        setUnderWay = file.databaseMember ? file.setMainPath : std::string();
        if (!sameSet && options.cancel.cancelled()) {
            if (std::string flushError = flushWritten(); !flushError.empty()) {
                noteFlushFailed();
                summary.writeErrors.push_back(std::move(flushError));
            }
            return stoppedByCancel();
        }
        if (file.unchanged) {
            if (isHeldBack(plan, file)) {
                ++summary.filesHeldBack;
                ++filesPassed;
            }
            continue;
        }
        if (targetLost) {
            passFile(file);
            continue;
        }
        progress.currentFile = file.name;
        fs::path destination = options.targetRoot / file.relative;
        // The target is still a folder but no longer the stick (a mount point that stays leaves an empty
        // folder, which a file could still be written into): said once, and no file after it is written. A
        // target that is not a folder any more is the drive removed, which the write below finds out and
        // stops on (#84).
        if (std::error_code folderEc, dirEc;
            !makeTargetFolder(destination.parent_path(), folderEc) && folderEc == std::errc::no_such_device
            && fs::is_directory(longPathSafe(options.targetRoot), dirEc)) {
            targetLost = true;
            summary.writeErrors.push_back(file.name
                                          + forRun(": the target is no longer there, so this and the files after it were not restored",
                                                   ": the target is no longer there, so this and the files after it were not copied"));
            passFile(file);
            continue;
        }
        ec.clear();
        auto rowIt = rowsByPath.find(file.name);
        const ManifestRow *row = rowIt == rowsByPath.end() ? nullptr : rowIt->second;
        // A file the backup only holds part of, because the stick it came
        // off had stopped giving bytes. Writing it is usually right --
        // on a fresh stick it is all there is, and part of a track beats
        // none of it -- but not over a copy that is whole. Four megabytes
        // of a nine megabyte track written silently over the nine is the
        // one outcome a salvage backup must never cause, and a restore
        // that says "Restored" afterwards is how it would happen.
        if (file.databaseMember && setsHeldOnTarget.count(file.setMainPath) != 0) {
            if (row != nullptr && row->salvagedFromSize != 0) {
                summary.partial.push_back({file.name, row->size, row->salvagedFromSize, false});
            } else {
                // A member the backup holds WHOLE, kept off the drive
                // anyway because a sibling of it is only a part and the
                // drive's own copy of that sibling is whole. Holding the
                // set is right, staying quiet about it is not: the file
                // is not in `partial` (nothing about it is partial), so
                // without this the run reported the set's main database
                // only inside filesUnchanged, and a restore that did not
                // write the database said "Restored".
                summary.warnings.push_back(file.name
                                           + ": not written, because only part of this database's "
                                             "other files could be read off the failing drive and the copy already "
                                             "here is whole. The database on this drive was left exactly as it is.");
            }
            // Neither arm wrote anything, and neither is "unchanged":
            // one is a part the drive already beats, the other a whole
            // file withheld to keep the set from being assembled out of
            // two moments. Counted apart from filesUnchanged so the
            // number the page reads aloud as "already up to date" is
            // only ever about files that really are.
            ++summary.filesHeldBack;
            setsNotPlaced.insert(file.setMainPath);
            passFile(file);
            continue;
        }
        const bool mainFailed = file.databaseMember && file.setMainPath != file.name && mainsNotWritten.count(file.setMainPath) != 0;
        if (mainFailed || isHeldBack(plan, file)) {
            summary.warnings.push_back(file.name
                                       + (mainFailed
                                              ? forRun(": not restored, because its database could not be restored.",
                                                       ": not copied, because its database could not be copied.")
                                              : forRun(": not restored, because the backup has no database to go with this log. "
                                                       "Seabass left the database on this drive as it is. If the original stick "
                                                       "has the database, a new backup of it brings both.",
                                                       ": not copied, because no database to go with this log came from the source "
                                                       "stick. Seabass left the database on this drive as it is. If the source stick "
                                                       "has the database, cloning it again brings both.")));
            ++summary.filesHeldBack;
            passFile(file);
            continue;
        }
        if (row != nullptr && row->salvagedFromSize != 0) {
            std::error_code existsEc;
            const std::uint64_t onTarget = fs::file_size(longPathSafe(destination), existsEc);
            const bool wholeCopyIsThere = !existsEc && onTarget >= row->salvagedFromSize;
            summary.partial.push_back({file.name, row->size, row->salvagedFromSize, !wholeCopyIsThere});
            if (file.databaseMember) {
                setsNotPlaced.insert(file.setMainPath);
                setsSalvaged.insert(file.setMainPath);
            }
            if (wholeCopyIsThere) {
                // Counted as unchanged rather than written: nothing was
                // put on the target for this entry, and the file that is
                // there is the better one.
                ++summary.filesUnchanged;
                passFile(file);
                continue;
            }
        }
        // A database main file replaces the target's -wal, -journal and
        // -shm with it (see writeEntry), overlay mode included: an overlay
        // keeps files the backup does not hold, never a log of another
        // database. The set's own -wal or -journal from the backup, if it
        // has one, is written right after the main file.
        const bool replaceSidecars = file.databaseMember && file.setMainPath == file.name;
        const auto wroteSoFar = [&](std::uint64_t bytes) {
            wrote(bytesPassed - std::min(bytesPassed, unflushedBytes) + bytes);
            report(RestoreProgress::Phase::Writing);
        };
        // Until each of the set's own logs is written, a file under the name
        // that log is written through marks the placed database as without
        // it: a restore stopped in between leaves that mark, and the next
        // backup knows the database stands without a log (#481). writeEntry()
        // makes them right before placing the database; writing a log takes
        // its name over.
        std::vector<fs::path> logMarks;
        std::vector<fs::path> marksMade;
        if (replaceSidecars) {
            for (const PlannedEntry &member : plan.files) {
                if (member.databaseMember && member.setMainPath == file.name && member.name != file.name) {
                    logMarks.push_back(options.targetRoot / member.relative);
                    logMarks.back() += std::string(TempSuffix);
                }
            }
        }
        if (options.onFirstWrite && !std::exchange(firstWriteTold, true)) {
            options.onFirstWrite();
        }
        summary.writesUnconfirmed = true;
        bool logsKeptAside = false;
        const auto placedIt = file.databaseMember && !replaceSidecars ? placedMains.find(file.setMainPath) : placedMains.end();
        const PlacedMain *placedMain = placedIt == placedMains.end() ? nullptr : &placedIt->second;
        bool logKeptApart = false;
        std::string error = file.databaseMember
                                ? writeEntry(forRun, *opened.reader, file, row, destination, options.chunkSize, wroteSoFar,
                                             replaceSidecars, &summary.warnings, &logsKeptAside, logMarks, &marksMade,
                                             &keptAsides, placedMain, &logKeptApart)
                                : writeInPlace(forRun, *opened.reader, file, row, destination, options.chunkSize, wroteSoFar,
                                               &keptTemps);
        if (logsKeptAside) {
            mainsNotConfirmed.insert(normalizedPathKey(file.name));
            ++summary.databasesNotConfirmed;
        }
        if (!error.empty()) {
            summary.writeErrors.push_back(error);
            noteTargetWriteFailed(file.size);
            summary.filesFoundBadNotWritten +=
                file.content == OnTarget::Differs || file.content == OnTarget::Unreadable ? 1 : 0;
            if (file.databaseMember) {
                setsNotPlaced.insert(file.setMainPath);
                if (replaceSidecars) {
                    mainsNotWritten.insert(file.name);
                }
            }
            for (const fs::path &logMark : logMarks) {
                std::error_code markEc;
                if (std::find(marksMade.begin(), marksMade.end(), logMark) != marksMade.end()) {
                    // The old set is as it was: nothing to mark.
                    std::string markFailure;
                    infrastructure::removeEntry(logMark, markFailure);
                } else if (fs::exists(fs::symlink_status(longPathSafe(logMark), markEc))) {
                    // An earlier restore's: its database still stands without the log.
                    keptTemps.push_back(normalizedPathKey(pathToGenericUtf8(logMark)));
                }
            }
            if (file.databaseMember && !replaceSidecars && mainsPlaced.count(file.setMainPath) != 0) {
                // The database went in and its log did not: writing the log
                // took the mark away with its own temp file, so it is made
                // again, and the sweep leaves it (#481). One still there is
                // the backup's log kept apart (#511): it stays as it is.
                fs::path mark = destination;
                mark += std::string(TempSuffix);
                std::error_code markEc;
                if (!fs::exists(fs::symlink_status(longPathSafe(mark), markEc))) {
                    std::ofstream(longPathSafe(mark), std::ios::binary | std::ios::trunc);
                }
                if (fs::exists(fs::symlink_status(longPathSafe(mark), markEc))) {
                    infrastructure::fsyncDirectoryContaining(pathToUtf8(mark));
                    keptTemps.push_back(normalizedPathKey(pathToGenericUtf8(mark)));
                    if (logKeptApart) {
                        marksNamedInErrors.insert(normalizedPathKey(pathToGenericUtf8(mark)));
                    }
                }
            }
            // A yanked stick would otherwise produce one error per
            // remaining file: stop at the first error whose target is gone.
            if (!fs::is_directory(options.targetRoot, ec)) {
                ec.clear();
                reporter.finish();
                const std::size_t onItsWay = written.size() - flushedFiles;
                // What got there before the drive went, if it is still there to take it.
                driveGone(flushWritten().empty() ? 0 : onItsWay);
                return summary;
            }
        } else {
            if (placedIt != placedMains.end()) {
                placedIt->second.logsPlaced.insert(destination);
            }
            if (replaceSidecars) {
                mainsPlaced.insert(file.name);
                if (row != nullptr) {
                    placedMains[file.name] = {destination, lookAtMain(destination), row->sha256};
                }
            }
            ++summary.filesWritten;
            summary.filesUnderStickSpelling += plan.respelledPaths.count(pathToGenericUtf8(file.relative)) != 0 ? 1 : 0;
            written.push_back(pathToUtf8(destination));
            summary.filesRepaired += file.content == OnTarget::Differs ? 1 : 0;
            summary.filesUnreadable += file.content == OnTarget::Unreadable ? 1 : 0;
            summary.bytesWritten += opened.reader->entries()[file.index].size;
            unflushedBytes += opened.reader->entries()[file.index].size;
        }
        passFile(file);
        if (&file != &plan.files.back()  // the last group is the end's flush
            && (unflushedBytes >= options.flushGroupBytes || written.size() - flushedFiles >= options.flushGroupFiles)) {
            // A group landed: the bar moves by it.
            std::string groupError;
            const std::vector<std::string> group(written.begin() + static_cast<std::ptrdiff_t>(flushedFiles), written.end());
            if (infrastructure::flushWrittenFiles(pathToUtf8(options.targetRoot), group, groupError, &closes)) {
                flushedFiles = written.size();
                unflushedBytes = 0;
                summary.writesUnconfirmed = summary.flushFailed;
                wrote(bytesPassed);
                reporter.tick(progress.filesDone);
                report(RestoreProgress::Phase::Writing);
            } else {
                // What was written did not reach the drive: the restore stops
                // here, before it removes anything for being an extra. (The
                // system reports a failed write once per file handle, so the
                // flush at the end would not see it again.)
                reporter.finish();
                noteFlushFailed();
                summary.writeErrors.push_back(forRun("the restored files could not all be written out to the drive: ",
                                                     "the copied files could not all be written out to the drive: ")
                                              + groupError);
                noteTargetWriteFailed(0);
                if (!fs::is_directory(options.targetRoot, ec)) {
                    ec.clear();
                    driveGone(written.size() - flushedFiles);
                } else {
                    summary.status = RestoreSummary::Status::Failed;
                    summary.message = forRun("the restore was stopped (", "the copy was stopped (") + groupError + "), and nothing was removed. "
                                      + failedFlushSentence(summary);
                }
                return summary;
            }
        }
    }
    // The reporter finishes after the last flush (below): a bar at its end
    // while the drive still takes data would hang there.

    // What is not flushed yet; false when the drive is gone. A failure is
    // said once: the flush at the end can meet the same one again.
    bool flushFailed = false;
    const auto flushTheRest = [&]() -> bool {
        const std::size_t onItsWay = written.size() - flushedFiles;
        std::string flushError = flushWritten();
        if (flushError.empty()) {
            return true;
        }
        noteFlushFailed();
        if (!std::exchange(flushFailed, true)) {
            summary.writeErrors.push_back(std::move(flushError));
        }
        noteTargetWriteFailed(0);
        if (!fs::is_directory(options.targetRoot, ec)) {
            // The drive went before the last files reached it: that is the drive being gone, not a restore with problems.
            ec.clear();
            reporter.finish();
            driveGone(onItsWay);
            return false;
        }
        return true;
    };
    // Before an exact restore removes what the backup does not hold, the last
    // files have to be on the drive, as those of every group before them are.
    // Also when this run wrote none: a run stopped before its flush leaves
    // files that read well from the computer's memory and are not on the
    // drive yet. Not on Windows, which has no flush of a whole drive for a
    // normal user: only the files this run wrote are flushed there, and
    // opening every file of the backup to flush it would take too long.
    if (options.exact && !extras.empty() && summary.writeErrors.empty() && summary.rejected.empty()) {
        progress.currentFile.clear();
        report(RestoreProgress::Phase::Writing);
        if (!flushTheRest()) {
            return summary;
        }
        // It can take a while, and a cancel meanwhile keeps them.
        if (options.cancel.cancelled()) {
            stoppedByCancel();
            summary.message += forRun(". Files that are not in the backup were left in place.",
                                      ". Files that are not on the source stick were left in place.");
            return summary;
        }
        if (!flushFailed) {
            wrote(bytesPassed);
        }
    }

    // What an earlier restore that stopped part-way left behind: a
    // partly written file (it can be most of a track), a database's old
    // sidecars moved aside, and their records. No backup stores them and
    // no stick view shows them, so this is where they are dealt with, in
    // both modes and whatever else went wrong. This run's own asides are
    // here only when it could not remove or put them back (writeEntry
    // said so), and the rules below never delete one of an unplaced set.
    //
    // A partly written file, an -shm aside and a record's own temporary
    // file go: nothing in them is the library. A -wal or -journal aside
    // can be the only copy of a database's latest commits, or the only way
    // to roll a torn main file back: it goes only beside a main file that
    // is the backup's now (placed by this run, or held unchanged). It goes
    // back under its own name only when the main file beside it is the one
    // its record names (the restore that moved it stopped before placing a
    // new one), which is how the stick was before; put back beside any
    // other main file, its frames would be replayed over a different
    // database. A second aside is the newer of two and is looked at
    // first. Otherwise, and beside a live log of the same name, it stays,
    // and is named. The aside of a main file an exact restore is about to
    // remove as an extra is left to that removal (below), which takes it
    // only once the main file is really gone. A record whose aside is gone
    // goes too.
    //
    // Not while the drive may lack what it was given (#532): the log set
    // aside is then perhaps all there is.
    if (!flushFailed && !summary.flushFailedEarlier) {
        std::set<std::string> settledMains;
        for (const PlannedEntry &file : plan.files) {
            if (file.databaseMember && file.setMainPath == file.name && setsNotPlaced.count(file.name) == 0) {
                settledMains.insert(normalizedPathKey(file.name));
            }
        }
        std::set<std::string> leftToExtrasRemoval;
        if (options.exact && summary.writeErrors.empty() && summary.rejected.empty()) {
            for (const std::string &extra : extras) {
                leftToExtrasRemoval.insert(normalizedPathKey(extra));
            }
        }
        std::vector<std::string> leftovers;
        if (options.exact) {
            for (const std::string &leftover : leftoversOnTarget) {
                std::error_code existsEc;
                if (fs::exists(fs::symlink_status(longPathSafe(options.targetRoot / seabass::pathFromUtf8(leftover)), existsEc))) {
                    leftovers.push_back(leftover);
                }
            }
        } else {
            leftovers = walkStickTree(options.targetRoot, CancellationToken::none()).restoreLeftovers;
        }
        // What a leftover's name says it is.
        enum class Kind
        {
            Temp,
            SecondAside,
            Aside,
            Record,
            Other,  // a record's temporary file, or a name a restore never makes
        };
        struct Leftover
        {
            std::string path;
            Kind kind = Kind::Other;
            std::string sidePath;  // the log's own name, for an aside or a record
        };
        std::vector<std::pair<std::string, std::string>> keptMarks;  // a log's temporary name, its database
        std::vector<Leftover> sorted;
        for (const std::string &leftover : leftovers) {
            Leftover item{leftover, Kind::Other, {}};
            const std::size_t slash = leftover.rfind('/');  // path-ok: a file path
            const std::size_t at = leftover.rfind(SidecarAsideSuffix);
            if (engine::endsWith(leftover, TempSuffix)) {
                item.kind = Kind::Temp;
            } else if (at != std::string::npos && (slash == std::string::npos || at > slash)) {
                item.sidePath = leftover.substr(0, at);
                const std::string_view rest = std::string_view(leftover).substr(at + SidecarAsideSuffix.size());
                item.kind = rest.empty() ? Kind::Aside
                    : rest == ".2"       ? Kind::SecondAside
                    : (rest == ".main" || rest == ".2.main") ? Kind::Record
                                                              : Kind::Other;
            }
            sorted.push_back(std::move(item));
        }
        // Second asides before first ones, records last: a record goes
        // only once what its aside became is known.
        std::stable_sort(sorted.begin(), sorted.end(), [](const Leftover &l, const Leftover &r) {
            return static_cast<int>(l.kind == Kind::Record) * 2 + static_cast<int>(l.kind == Kind::Aside)
                 < static_cast<int>(r.kind == Kind::Record) * 2 + static_cast<int>(r.kind == Kind::Aside);
        });
        for (const Leftover &item : sorted) {
            const std::string &leftover = item.path;
            const fs::path path = options.targetRoot / seabass::pathFromUtf8(leftover);
            std::string failure;
            auto couldNotRemove = [&]() {
                summary.warnings.push_back(leftover
                                           + forRun(", left by an earlier restore, could not be removed: ",
                                                    ", left by an earlier restore or copy, could not be removed: ")
                                           + failure);
            };
            // A log's temporary name marks its database as standing without
            // it: it goes only once that database is settled, or gone (an
            // exact restore's removal takes it with it). One that stays is
            // named, below.
            std::string markOf;
            if (item.kind == Kind::Temp) {
                const std::string side = leftover.substr(0, leftover.size() - TempSuffix.size());
                for (const std::string_view log : {std::string_view("-wal"), std::string_view("-journal")}) {
                    std::error_code mainEc;
                    if (engine::endsWith(side, log)
                        && fs::exists(fs::symlink_status(
                            longPathSafe(options.targetRoot / seabass::pathFromUtf8(side.substr(0, side.size() - log.size()))),
                            mainEc))) {
                        markOf = side.substr(0, side.size() - log.size());
                    }
                }
            }
            if (item.kind == Kind::Temp
                && std::find(keptTemps.begin(), keptTemps.end(), normalizedPathKey(pathToGenericUtf8(path))) != keptTemps.end()) {
                if (!markOf.empty()) {
                    keptMarks.emplace_back(leftover, markOf);
                }
                continue;  // this run's own "could not replace": the one copy of that file
            }
            if (!markOf.empty()
                && (leftToExtrasRemoval.count(normalizedPathKey(markOf)) != 0 || settledMains.count(normalizedPathKey(markOf)) == 0)) {
                if (leftToExtrasRemoval.count(normalizedPathKey(markOf)) == 0) {
                    keptMarks.emplace_back(leftover, markOf);
                }
                continue;
            }
            if (item.kind == Kind::Temp || item.kind == Kind::Other) {
                // A record caught being written goes; any other name is
                // none a restore makes, and not ours to judge.
                if (item.kind == Kind::Other && !engine::endsWith(leftover, ".tmp-seabass-write")) {
                    continue;
                }
                if (!infrastructure::removeEntry(path, failure)) {
                    couldNotRemove();
                }
                continue;
            }
            if (item.kind == Kind::Record) {
                const std::string asideName = leftover.substr(0, leftover.size() - (AsideMainSuffix.size() - SidecarAsideSuffix.size()));
                std::error_code existsEc;
                if (!fs::exists(fs::symlink_status(longPathSafe(path), existsEc))
                    || fs::exists(fs::symlink_status(longPathSafe(options.targetRoot / seabass::pathFromUtf8(asideName)), existsEc))) {
                    continue;
                }
                if (!infrastructure::removeEntry(path, failure)) {
                    couldNotRemove();
                }
                continue;
            }
            const std::string &sidePath = item.sidePath;
            std::string logSuffix;
            for (const char *suffix : {"-wal", "-journal", "-shm"}) {
                if (engine::endsWith(sidePath, suffix)) {
                    logSuffix = suffix;
                }
            }
            if (logSuffix.empty()) {
                continue;  // not a name a restore moves aside: not ours to judge
            }
            const std::string mainPath = sidePath.substr(0, sidePath.size() - logSuffix.size());
            if (mainsNotConfirmed.count(normalizedPathKey(mainPath)) != 0) {
                continue;  // said where it was kept
            }
            if (std::any_of(keptAsides.begin(), keptAsides.end(), [&](const fs::path &kept) {
                    return normalizedPathKey(pathToGenericUtf8(kept)) == normalizedPathKey(pathToGenericUtf8(path));
                })) {
                continue;  // said in the error of its database
            }
            if (logSuffix != "-shm" && leftToExtrasRemoval.count(normalizedPathKey(mainPath)) != 0) {
                continue;
            }
            if (logSuffix == "-shm" || settledMains.count(normalizedPathKey(mainPath)) != 0) {
                if (!removeAsideAndRecord(path, failure)) {
                    couldNotRemove();
                }
                continue;
            }
            const fs::path side = options.targetRoot / seabass::pathFromUtf8(sidePath);
            const fs::path main = options.targetRoot / seabass::pathFromUtf8(mainPath);
            std::error_code sideEc;
            const std::string taken = leftover
                                      + forRun(" was kept: an earlier restore that stopped moved it aside, and ",
                                               " was kept: an earlier restore or copy that stopped moved it aside, and ")
                                      + sidePath + " is there now, so it cannot go back under that name, and it "
                                                   "may hold the latest changes of " + mainPath;
            if (fs::symlink_status(longPathSafe(side), sideEc).type() != fs::file_type::not_found) {
                summary.warnings.push_back(taken);
                continue;
            }
            // Size and time first, the whole content only when they match.
            if (compareWithAsideRecord(main, path) != AsideRecordAnswer::Same) {
                std::error_code recordEc;
                const bool hasRecord = fs::exists(fs::symlink_status(longPathSafe(asideRecordPath(path)), recordEc));
                summary.warnings.push_back(leftover
                                      + forRun(" was kept: an earlier restore that stopped moved it aside, and ",
                                               " was kept: an earlier restore or copy that stopped moved it aside, and ")
                                           + (hasRecord ? mainPath + " is not the database it was moved from"
                                                        : "it has no record of its database")
                                           + ", so it cannot go back beside " + mainPath
                                           + "; it may hold changes of an older database");
                continue;
            }
            if (restorePutBackHookForTesting) {
                restorePutBackHookForTesting(side);
            }
            // Never over a log another program made while the database was
            // read: no look and then a rename (#511).
            const NoReplaceRename back = renameNoReplace(path, side);
            if (back.status == NoReplaceRename::Status::TargetExists) {
                summary.warnings.push_back(taken);
                continue;
            }
            if (back.status != NoReplaceRename::Status::Renamed) {
                summary.warnings.push_back(leftover + " could not be put back as " + sidePath + ": " + back.error
                                           + ". It may hold the latest changes of " + mainPath);
                continue;
            }
            if (back.oldNameRemains && !infrastructure::removeEntry(path, failure)) {
                summary.warnings.push_back(leftover + " is a second name of " + sidePath + " now and could not be removed: "
                                           + failure);
            }
            infrastructure::fsyncDirectoryContaining(pathToUtf8(side));
            std::string recordFailure;
            infrastructure::removeEntry(asideRecordPath(path), recordFailure);
            summary.warnings.push_back(sidePath + " was put back under its own name from " + leftover
                                       + forRun(", where an earlier restore that stopped had moved it; ",
                                                ", where an earlier restore or copy that stopped had moved it; ")
                                       + mainPath + forRun(" is as it was before that restore", " is as it was before that"));
            // The log is back beside its database: nothing stands without it.
            fs::path mark = side;
            mark += std::string(TempSuffix);
            std::error_code markEc;
            if (fs::exists(fs::symlink_status(longPathSafe(mark), markEc))) {
                std::string markFailure;
                infrastructure::removeEntry(mark, markFailure);
            }
        }
        for (const auto &[mark, mainPath] : keptMarks) {
            std::error_code markEc;
            const fs::path markPath = options.targetRoot / seabass::pathFromUtf8(mark);
            if (marksNamedInErrors.count(normalizedPathKey(pathToGenericUtf8(markPath))) == 0
                && fs::exists(fs::symlink_status(longPathSafe(markPath), markEc))) {
                summary.warnings.push_back(mark + " was kept: it marks " + mainPath
                                           + forRun(" as placed by a restore that did not write its log. Restore a backup that holds "
                                                    "that database to finish it",
                                                    " as placed by a restore or copy that did not write its log. Clone a stick "
                                                    "that has that database onto this one to finish it"));
            }
        }
    }

    // Said once the restore has written, not in one it refused before that.
    for (const std::string &kept : undecidedOnTarget) {
        summary.warnings.push_back(kept
                                   + forRun(" was kept: Seabass could not tell whether it is a file of the backup",
                                            " was kept: Seabass could not tell whether it is a file of the source stick"));
    }
    if (const std::string kept = keptSpellingsWarning(keptSpellings); !kept.empty()) {
        summary.warnings.push_back(kept);
    }
    if (options.exact && !extras.empty() && (!summary.writeErrors.empty() || !summary.rejected.empty())) {
        // Removal is only safe once everything the backup holds has arrived.
        // An extra can be the stick's own copy of a file whose backup copy
        // just failed to write -- under a spelling of its name nothing here
        // recognises -- and removing it would leave the stick with neither.
        summary.warnings.push_back(std::to_string(extras.size())
                                   + forRun(" file(s) or folder(s) not in the backup were left in place, because not everything in "
                                            "the backup could be restored",
                                            " file(s) or folder(s) not on the source stick were left in place, because not "
                                            "everything on it could be copied"));
    } else if (options.exact && summary.writeErrors.empty() && summary.rejected.empty()
               && (!extras.empty() || !shmFiles.empty())) {
        // The writing took a while: these are the files of the stick that was
        // there before it.
        const TargetLook beforeRemoving = lookAtTarget(asPicked, refusal);
        if (beforeRemoving == TargetLook::Cancelled) {
            stoppedByCancel();
            summary.message += forRun(". Files that are not in the backup were left in place.",
                                      ". Files that are not on the source stick were left in place.");
            return summary;
        }
        if (beforeRemoving == TargetLook::Silent) {
            reporter.finish();
            summary.status = RestoreSummary::Status::Failed;
            summary.message = targetIsSilent(options.targetLabel, options.targetIsStick)
                + "Nothing was removed from it, and what was written may not be complete. "
                + whatToDoWithASilentTarget(options.targetIsStick);
            return summary;
        }
        if (beforeRemoving == TargetLook::Gone) {
            reporter.finish();
            driveGone(0);
            return summary;
        }
        if (beforeRemoving == TargetLook::Another) {
            reporter.finish();
            summary.status = RestoreSummary::Status::Failed;
            summary.message = "Nothing was removed, as Seabass could not make sure that the stick that is there now is still "
                              "the one you picked. The copy on that one may not be complete. Put it back in and start again.";
            return summary;
        }
        report(RestoreProgress::Phase::Removing);
        // Their folders stay without a warning of their own.
        std::vector<std::string> keptUnsure = undecidedOnTarget;
        keptUnsure.insert(keptUnsure.end(), keptSpellings.begin(), keptSpellings.end());
        // The restore can take an hour: a file that is another one by now was
        // not on the list (#631). A database stays with its log.
        {
            std::set<std::string> changed;
            std::set<std::string> databases;
            for (const std::string &extra : extras) {
                const auto listed = summary.extraStamps.find(extra);
                const auto now = listed == summary.extraStamps.end() ? std::nullopt : stampOf(extra);
                if (now && !(*now == listed->second)) {
                    changed.insert(extra);
                    std::string database = extra;
                    for (const std::string_view log : {"-wal", "-journal"}) {
                        if (database.ends_with(log)) {
                            database.resize(database.size() - log.size());
                        }
                    }
                    databases.insert(database);
                    summary.warnings.push_back(keptAsChanged(extra, options.isCopy));
                }
            }
            for (const std::string &log : newLogsBeside(options.targetRoot, extras)) {
                databases.insert(log.substr(0, log.rfind('-')));
                summary.warnings.push_back(keptAsChanged(log, options.isCopy));
            }
            if (!databases.empty()) {
                const std::vector<std::string> before = extras;
                std::erase_if(extras, [&changed](const std::string &extra) { return changed.count(extra) != 0; });
                dropSetsFromExtras(extras, databases);
                const std::set<std::string> left(extras.begin(), extras.end());
                std::copy_if(before.begin(), before.end(), std::back_inserter(keptUnsure),
                             [&left](const std::string &extra) { return left.count(extra) == 0; });
            }
        }
        // Files first, then directories deepest-first so they are empty.
        std::vector<std::string> toRemove = extras;
        toRemove.insert(toRemove.end(), shmFiles.begin(), shmFiles.end());
        sortForRemoval(toRemove);
        for (const std::string &extra : toRemove) {
            fs::path target = options.targetRoot / seabass::pathFromUtf8(extra);
            const bool isDirectory = fs::is_directory(longPathSafe(target), ec);
            ec.clear();
            if (!isDirectory && engine::isSqliteShmFile(extra)) {
                std::string shmFailure;
                if (!targetGone() && shmIsAlone(options.targetRoot, extra)
                    && !infrastructure::removeEntry(target, shmFailure) && !targetGone()) {
                    summary.warnings.push_back(extra + " could not be removed: " + shmFailure
                                               + ". It is left over from a database that is gone. Remove it by hand");
                }
                continue;
            }
            if (isDirectory && std::any_of(keptUnsure.begin(), keptUnsure.end(), [&extra](const std::string &kept) {
                    return kept.size() > extra.size() && kept.compare(0, extra.size() + 1, extra + "/") == 0;
                })) {
                continue;
            }
            if (!isDirectory) {
                const std::optional<bool> backupFile = extraIsBackupFile(options.targetRoot, target, plan);
                if (!backupFile) {
                    summary.warnings.push_back(extra
                                               + forRun(" was kept: Seabass could not tell whether it is a file of the backup",
                                                        " was kept: Seabass could not tell whether it is a file of the source stick"));
                    keptUnsure.push_back(extra);
                    continue;
                }
                if (*backupFile) {
                    continue;  // the restored file itself, under a spelling of its name
                }
            }
            // A directory goes only if it is empty by now, which the
            // deepest-first order above has seen to.
            // removeEntry() says yes to a name that is not there, which is
            // every name once the drive went: only what was there and goes
            // while the drive stays was removed (#631).
            std::error_code thereEc;
            const bool wasThere = fs::symlink_status(longPathSafe(target), thereEc).type() != fs::file_type::not_found;
            if (restoreBeforeRemovingExtraHookForTesting) {
                restoreBeforeRemovingExtraHookForTesting(target);
            }
            std::string failure;
            const bool removed = !targetGone() && infrastructure::removeEntry(target, failure);
            if (targetGone()) {
                reporter.finish();
                driveGone(0);  // the files were flushed before anything was removed
                return summary;
            }
            if (removed) {
                summary.extrasRemoved += wasThere ? 1 : 0;
            } else {
                summary.warnings.push_back(extra + ": could not remove: " + failure);
            }
            // A log an earlier, stopped restore moved aside from this
            // file (the sweep above left it here): it goes with its
            // database, and only once that is really gone.
            for (const char *log : {"-wal", "-journal"}) {
                for (const std::string_view asideSuffix :
                     {SidecarAsideSuffix, infrastructure::stick_backup::RestoreSecondAsideSuffix, TempSuffix}) {
                    fs::path aside = target;
                    aside += std::string(log) + std::string(asideSuffix);
                    std::error_code asideEc;
                    if (!fs::exists(fs::symlink_status(longPathSafe(aside), asideEc))) {
                        continue;
                    }
                    std::string asideFailure;
                    if (!removed) {
                        summary.warnings.push_back(extra + std::string(log) + std::string(asideSuffix)
                                                   + " was kept, as " + extra + " beside it could not be removed");
                    } else if (!removeAsideAndRecord(aside, asideFailure)) {
                        summary.warnings.push_back(extra + std::string(log) + std::string(asideSuffix)
                                                   + forRun(", left by an earlier restore, could not be removed: ",
                                                            ", left by an earlier restore or copy, could not be removed: ")
                                                   + asideFailure);
                    }
                }
            }
        }
        if (targetGone()) {
            reporter.finish();
            driveGone(0);
            return summary;
        }
    }

    // The last write of all: the Engine library's player links made
    // label-proof, when the target is a stick called something else than
    // the stick the backup was taken off, or a stick with no label at
    // all. Every link to a name that is not the target's is meant, not
    // only the ones to the backup's label: a library that came to the
    // backed-up stick from yet another one still names that one. After
    // the database set is in place and its directory flushed, and after
    // the extras are gone, so an exact restore never counts its own work
    // as one. Run whether or not this run wrote the database: a target
    // that already holds the backup's library unchanged (an earlier
    // restore, or one interrupted before getting here) still has the
    // other names' links in it. A target where it already ran holds the
    // backup's database as this left it, which the record written below
    // says: the set is not written again, and this finds nothing to do.
    //
    // A restore onto a stick with the backup's own label leaves every
    // link as the backup has it, the ones to a third name too: that is
    // the stick getting back what it had.
    const fs::path targetDatabase = engine::engineMainDatabasePath(options.targetRoot);
    const PlannedEntry *engineMain = nullptr;
    for (const PlannedEntry &file : plan.files) {
        if ((options.targetRoot / file.relative).lexically_normal() == targetDatabase.lexically_normal()) {
            engineMain = &file;
            break;
        }
    }
    for (const auto &[main, library] : {std::pair{"PIONEER/rekordbox/export.pdb", "DeviceLibrary"},
                                        std::pair{"PIONEER/rekordbox/exportLibrary.db", "OneLibrary"}}) {
        bool there = false;
        bool allKept = true;
        for (const PlannedEntry &file : plan.files) {
            const bool log = file.name == std::string(main) + "-wal" || file.name == std::string(main) + "-journal";
            there = there || file.name == main;
            allKept = allKept && ((file.name != main && !log) || file.unchanged);
        }
        if (there && allKept) {
            summary.librariesKept.push_back(library);
        }
    }
    const bool engineKept = engineMain != nullptr && engineMain->unchanged && setsNotPlaced.count(engineMain->name) == 0
        && mainsPlaced.count(engineMain->name) == 0;
    if (engineKept) {
        summary.librariesKept.emplace_back(domain::product_names::kEngineDjLibrary);
    }
    std::vector<std::string> coverFiles;  // stick-relative, what the covers copied below are kept in
    bool coverStepFailed = false;
    // Not into a database this run could not place: the restore left it as
    // it is, another program's perhaps, or standing without its log (#511).
    // Said only for a database this run wrote and did not make whole: a
    // salvaged part, or one whose log did not go in. One left as it is, the
    // stick's own or another program's, gets no word: nobody looked at its
    // covers. As a possibility, with what helps in each case.
    const bool engineSetNotPlaced = engineMain != nullptr && setsNotPlaced.count(engineMain->setMainPath) != 0;
    if (makesCoversLabelProof(options, *opened.manifest) && engineSetNotPlaced
        && mainsPlaced.count(engineMain->setMainPath) != 0) {
        const std::string library(domain::product_names::kEngineDjLibrary);
        summary.warnings.push_back(
            setsSalvaged.count(engineMain->setMainPath) != 0
                ? "Some covers may not show on players, because only part of the " + library
                      + forRun(" could be read from the original stick. If that stick can still be read, make a new backup of it "
                               "and restore that",
                               " could be read from the source stick. If that stick can still be read, clone it again")
                : "Some covers may not show on players until the " + library
                      + forRun(" is restored whole. Restore again", " is copied whole. Clone again"));
    }
    if (restoreCoverStepHookForTesting) {
        restoreCoverStepHookForTesting(targetDatabase, CoverStep::Before);
    }
    // What the database and its logs have to hold for this step to write
    // into it, or note it as the restore's work (#518): another program may
    // have written it since. The backup's contents, for one this run placed
    // or found unchanged. For one an earlier restore left, what it holds
    // now, if the record still vouches for that.
    std::optional<DbSetContents> asItShouldStand;
    bool notReadBack = false;
    if (engineMain != nullptr && !engineSetNotPlaced) {
        if (plan.setsAsRestored.count(engineMain->name) != 0) {
            const std::optional<DbSetContents> now = readDbSetContents(targetDatabase);
            const auto earlier = plan.restoredRecord.find(engineMain->name);
            const bool vouched = now && earlier != plan.restoredRecord.end()
                && infrastructure::stick_backup::recordVouchesFor(options.targetRoot, options.targetLabel, engineMain->name,
                                                                  earlier->second);
            notReadBack = !now;
            // Otherwise contents no database has: nothing is written into it.
            asItShouldStand = vouched ? *now : DbSetContents{};
        } else if (const auto row = rowsByPath.find(engineMain->name); row != rowsByPath.end()) {
            asItShouldStand = DbSetContents{row->second->sha256, std::nullopt, std::nullopt};
            for (const auto &[suffix, log] : {std::pair{"-wal", &asItShouldStand->wal}, std::pair{"-journal", &asItShouldStand->journal}}) {
                const auto logRow = rowsByPath.find(engineMain->name + suffix);
                if (logRow != rowsByPath.end() && logRow->second->size != 0) {
                    *log = logRow->second->sha256;
                }
            }
        }
    }
    // The backup's own pictures, looked up by name and size: on a drive
    // that had a rekordbox library of its own, one the backup does not
    // hold is that library's (#641). Without case, as FAT has names.
    const auto lowered = [](std::string name) {
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return name;
    };
    std::map<std::string, std::uint64_t> pictures;
    for (const ManifestRow &row : opened.manifest->rows) {
        if (std::string name = lowered(row.path); row.kind == ManifestRow::Kind::File && name.starts_with("pioneer/artwork/")) {
            pictures.emplace(std::move(name), row.size);
        }
    }
    // rekordbox's list on this drive. It may not have been written, or the
    // drive kept its own, whose numbers mean other pictures than the ones
    // the backup just put under them. A backup without pictures changes
    // nothing about the drive's own.
    const auto list = std::find_if(opened.manifest->rows.begin(), opened.manifest->rows.end(), [&](const ManifestRow &row) {
        return row.kind == ManifestRow::Kind::File && lowered(row.path) == "pioneer/rekordbox/export.pdb";
    });
    const bool backupMissedList = list == opened.manifest->rows.end() && mayLackRekordboxsList(*opened.reader, *opened.manifest);
    auto listOnDrive = RestoreSummary::RekordboxList::Read;
    if (!pictures.empty() && fs::is_regular_file(longPathSafe(targetDatabase), ec)) {
        listOnDrive = rekordboxListOn(options.targetRoot, list == opened.manifest->rows.end() ? nullptr : &*list, backupMissedList);
    }
    ec.clear();
    // Under any name, and also when no cover was left on a link: Cover Art
    // goes by that list for every cover that is missing. The links with the
    // drive's own name it leaves alone when the list disagrees.
    if (listOnDrive == RestoreSummary::RekordboxList::DrivesOwn) {
        summary.warnings.push_back(
            std::string("Do not fill in missing covers with Cover Art on this drive yet: rekordbox's list here belongs to other "
                        "pictures, so a song could get the cover of another. The covers that players show now stay as they are. ")
            + (list != opened.manifest->rows.end() && list->salvagedFromSize == 0
                   ? forRun("Restore again, or export the songs to this drive again in rekordbox.",
                            "Clone again, or export the songs to this drive again in rekordbox.")
                   : "Export the songs to this drive again in rekordbox first."));
    }
    // The database as this restore left it, when it still stands so: what
    // may be noted as the restore's work.
    std::optional<DbSetFingerprint> ourFingerprint;
    std::optional<infrastructure::hashing::Sha256Digest> ourContent;
    const auto noteLibraryNotRead = [&] {
        coverStepFailed = true;
        summary.warnings.push_back(
            "Some covers may not show on players. The " + std::string(domain::product_names::kEngineDjLibrary)
            + forRun(" could not be read again after it was restored, so Seabass did not prepare its covers. Close other "
                     "programs that use the stick, then restore again. If this happens again, the stick may be failing.",
                     " could not be read again after it was copied, so Seabass did not prepare its covers. Close other "
                     "programs that use the stick, then clone again. If this happens again, the stick may be failing."));
    };
    if (notReadBack) {
        noteLibraryNotRead();
        std::erase(summary.librariesKept, domain::product_names::kEngineDjLibrary);
    } else if (makesCoversLabelProof(options, *opened.manifest) && engineMain != nullptr && !engineSetNotPlaced
        // Only the backup's library: one the stick has and the backup does
        // not is no part of the restore.
        && fs::is_regular_file(longPathSafe(targetDatabase), ec)) {
        // Still writing, as far as the steps a page shows go: a write,
        // and one that only some restores make.
        report(RestoreProgress::Phase::Writing);
        engine::LinksSource source{opened.manifest->stickLabel, [&](const std::string &name, std::uint64_t size) {
                                       const auto picture = pictures.find(lowered(name));
                                       return picture != pictures.end() && picture->second == size;
                                   }};
        source.again = plan.setsAsRestored.count(engineMain->name) != 0;
        // Its rekordbox library, when the backup has one, says which picture
        // belongs to which song. Only while the list on this drive is the
        // backup's, see above. One the backup did not get says nothing, and
        // that is no reason to take the pictures for right.
        auto listWas = listOnDrive;
        if (list != opened.manifest->rows.end() || backupMissedList) {
            source.rekordboxPictures = [&] {
                engine::RekordboxCovers covers;
                if (listOnDrive != RestoreSummary::RekordboxList::Read || list == opened.manifest->rows.end()) {
                    covers.whole = false;
                    return covers;
                }
                covers = rekordboxCoversOn(options.targetRoot);
                // Part of a list says nothing of the songs in the rest.
                covers.whole = covers.whole && list->salvagedFromSize == 0;
                if (!covers.whole) {
                    listWas = RestoreSummary::RekordboxList::PartlyRead;
                }
                return covers;
            };
        }
        const engine::LabelProofArtwork proof = [&] {
            // The restore or the copy this is part of holds the target.
            const infrastructure::StickJobGate::OwnWrites ownWrites(options.targetRoot);
            return engine::makeArtworkLinksLabelProof(
                seabass::pathToUtf8(targetDatabase.parent_path().parent_path()), source, options.targetLabel,
                freeBytesAtTarget().value_or(0), options.freeSpaceMarginBytes,  // 0: unknown, not checked there
                asItShouldStand);
        }();
        if (restoreCoverStepHookForTesting) {
            restoreCoverStepHookForTesting(targetDatabase, CoverStep::After);
        }
        // A log of the backup's that this step took into the database, which
        // SQLite wrote to the drive by then, is not there to be flushed.
        for (const char *suffix : {"-wal", "-journal"}) {
            fs::path log = targetDatabase;
            log += suffix;
            if (!infrastructure::stick_backup::databaseLogMayBeThere(log)) {
                written.erase(std::remove_if(written.begin() + static_cast<std::ptrdiff_t>(flushedFiles), written.end(),
                                             [&](const std::string &file) {
                                                 return seabass::pathFromUtf8(file).lexically_normal() == log.lexically_normal();
                                             }),
                              written.end());
            }
        }
        const auto stillAsWeLeftIt = [&] {
            return proof.written && readDbSetContents(targetDatabase) == proof.written;
        };
        if (proof.notAsExpected) {
            coverStepFailed = true;
            summary.warnings.push_back(
                "Some covers may not show on players. The " + std::string(domain::product_names::kEngineDjLibrary)
                + forRun(" was written after it was restored, by another program perhaps, so Seabass left it as it is. Close "
                         "other programs that use the stick, then restore again. That puts back the library from the backup; "
                         "the changes the other program made are lost.",
                         " was written after it was copied, by another program perhaps, so Seabass left it as it is. Close "
                         "other programs that use the stick, then clone again. That puts back the library from the source "
                         "stick; the changes the other program made are lost."));
        } else if (proof.notCompared) {
            noteLibraryNotRead();
        } else if (proof.inUse) {
            coverStepFailed = true;
            summary.warnings.push_back(
                "Some covers may not show on players. Another program is using the "
                + std::string(domain::product_names::kEngineDjLibrary)
                + forRun(", so Seabass could not prepare its covers. Close that program, then restore again.",
                         ", so Seabass could not prepare its covers. Close that program, then clone again."));
        } else if (!proof.error.empty()) {
            // Not recorded below: the next run writes the database again
            // and tries again, rather than taking this for its result.
            coverStepFailed = true;
            summary.warnings.push_back("the " + std::string(domain::product_names::kEngineDjLibrary) + "'s covers still depend on another drive's name: "
                                       + proof.error);
        }
        if (coverStepFailed) {
            std::erase(summary.librariesKept, domain::product_names::kEngineDjLibrary);
        }
        if (proof.error.empty() && !proof.notAsExpected && engineMain != nullptr && stillAsWeLeftIt()) {
            // The database keeps the backup's mtime, as everything a
            // restore writes does: the stick list calls the copy with the
            // later catalog the newer library, and a few rewritten cover
            // rows must not make the target look newer than its source
            // and offer to copy it back over it. Never the time of a
            // database another program has written since: that would make
            // its newer library look as old as the backup.
            fs::last_write_time(longPathSafe(targetDatabase),
                                fromUnixSeconds(opened.reader->entries()[engineMain->index].mtimeUnix), ec);
            ec.clear();
            ourContent = infrastructure::stick_backup::hashDbSet(targetDatabase);
            ourFingerprint = fingerprintDbSet(longPathSafe(targetDatabase));
            if (!ourContent || !ourFingerprint || !stillAsWeLeftIt()) {
                // Written just as its time was set back.
                ourContent.reset();
                ourFingerprint.reset();
                fs::last_write_time(longPathSafe(targetDatabase), fs::file_time_type::clock::now(), ec);
                ec.clear();
            } else {
                // What the restore itself made of the database: not a player's.
                const std::string relative = pathToGenericUtf8(targetDatabase.lexically_relative(options.targetRoot));
                for (RestoreFileStamp &stamp : summary.libraryStamps) {
                    if (stamp.database && stamp.relative == relative) {
                        stamp.finishedFingerprint = ourFingerprint->toHex();
                    }
                }
            }
        }
        if (proof.error.empty() && !proof.notAsExpected) {
            summary.coverLinksUnknown = proof.otherSticks;
            summary.coverLinksOtherPicture = proof.otherPicture;
            summary.coverLinksNamedThis = proof.namesThisStick;
            summary.coverLinksNotCompared = proof.couldNotCompare;
            summary.rekordboxList = listWas;
        }
        if (proof.error.empty() && !proof.notAsExpected && proof.linkedTracks > 0) {
            for (const std::string &file : proof.artworkFiles) {
                coverFiles.push_back(
                    seabass::pathToGenericUtf8(seabass::pathFromUtf8(file).lexically_relative(options.targetRoot)));
            }
            std::erase(summary.librariesKept, domain::product_names::kEngineDjLibrary);  // the covers went into it
            summary.coversCopied = proof.copied;
            summary.coverLinksRenamed = proof.renamed;
            summary.coverLinksLeft = proof.left;
            summary.coverLinksLabel = options.targetLabel;
            if (proof.noRoom && proof.left > 0) {
                summary.warnings.push_back(
                    "not enough room on this drive to copy " + std::to_string(proof.linkedTracks)
                    + " covers (" + std::to_string(proof.bytesNeeded) + " bytes) into the " + std::string(domain::product_names::kEngineDjLibrary) + ", and the "
                    "drive has no name their links could be renamed to: a player will not show them");
            } else if (proof.noRoom) {
                summary.warnings.push_back(
                    "not enough room on this drive to copy " + std::to_string(proof.linkedTracks)
                    + " covers (" + std::to_string(proof.bytesNeeded) + " bytes) into the " + std::string(domain::product_names::kEngineDjLibrary) + "; their "
                    "links were renamed to " + options.targetLabel + " instead, so a player shows them only while "
                    "the drive keeps that name");
            } else if (proof.left > 0) {
                summary.warnings.push_back(
                    std::to_string(proof.left) + " covers could not be copied into the " + std::string(domain::product_names::kEngineDjLibrary) + " and still "
                    "name another drive; this drive has no name their links could be renamed to, so a player "
                    "will not show them");
            }
        }
    }
    ec.clear();

    // What this restore left of the backup's Engine database, for the
    // next look at this stick (restored_databases.hpp): when it is no
    // longer the backup's byte for byte, which fingerprint and content it
    // has now, and the label it was made label-proof for. Without this a
    // clone read as behind its own backup a second after it finished, and
    // every run wrote the database again.
    const auto noteRestoredDatabases = [&] {
        // Validated as it was read (restored_databases.cpp): every string in
        // it is UTF-8 and every file a plain path under the library's
        // Artwork folder, so nothing below can throw on one. The plan's
        // vouched copy, the one setsAsRestored was decided on: reading the record
        // again could fail and drop the earlier covers while the set
        // stays as restored, and the next exact restore would remove them.
        const infrastructure::stick_backup::RestoredDatabases &before = plan.restoredRecord;
        const fs::path recordFile =
            options.targetRoot / seabass::pathFromUtf8(std::string(infrastructure::stick_backup::RestoredDatabasesPath));
        const bool recordFileThere = fs::exists(longPathSafe(recordFile), ec);
        ec.clear();
        infrastructure::stick_backup::RestoredDatabases record;
        if (engineMain != nullptr && setsNotPlaced.count(engineMain->setMainPath) == 0 && !coverStepFailed
            && !flushFailed && !summary.flushFailedEarlier) {
            // Only what this run knows to be a restore's work. Anything
            // else that is not the backup's any more, another program wrote
            // (#518). Also when no cover was written: the fingerprint is
            // another one than the backup's all the same for a database the
            // backup keeps vacuumed (its row has the stick's fingerprint),
            // and for one that uses a -wal, since only looking for covers
            // leaves an empty one beside it.
            const auto row = rowsByPath.find(engineMain->name);
            const auto earlier = before.find(engineMain->name);
            const bool asEarlier = plan.setsAsRestored.count(engineMain->name) != 0 && earlier != before.end();
            const bool named = row != rowsByPath.end() && !row->second->extra.empty();
            if (named && !ourFingerprint) {
                const std::optional<DbSetFingerprint> live = fingerprintDbSet(longPathSafe(targetDatabase));
                if (live && (asEarlier || live->toHex() != row->second->extra)) {
                    ourContent = infrastructure::stick_backup::hashDbSet(targetDatabase);
                    if (ourContent && asItShouldStand
                        && infrastructure::stick_backup::readDbSetContents(targetDatabase) == asItShouldStand) {
                        ourFingerprint = live;
                    }
                }
            }
            if (named && ourFingerprint && ourContent && (asEarlier || ourFingerprint->toHex() != row->second->extra)) {
                infrastructure::stick_backup::RestoredDatabase &restored = record[engineMain->name];
                restored.archiveFingerprint = row->second->extra;
                restored.writtenFingerprint = ourFingerprint->toHex();
                restored.contentHash = infrastructure::hashing::toHex(*ourContent);
                restored.targetLabel = options.targetLabel;
                // Left as it was: the content noted then is still the one.
                restored.archiveContent = asEarlier && !earlier->second.archiveContent.empty()
                    ? earlier->second.archiveContent
                    : contentOnStick(*opened.manifest, engineMain->name).value_or("");
                // The covers an earlier run copied, when this run found the
                // database as that run left it and so copied none itself.
                if (asEarlier) {
                    for (const std::string &file : earlier->second.files) {
                        std::error_code exists;
                        if (fs::is_regular_file(longPathSafe(options.targetRoot / seabass::pathFromUtf8(file)), exists)) {
                            restored.files.push_back(file);
                        }
                    }
                }
                restored.files.insert(restored.files.end(), coverFiles.begin(), coverFiles.end());
                std::sort(restored.files.begin(), restored.files.end());
                restored.files.erase(std::unique(restored.files.begin(), restored.files.end()), restored.files.end());
            }
        }
        // A record on the stick that did not read (another version, a bad
        // line) is replaced, or taken away when there is nothing to say.
        const bool rewrite = record != before || (record.empty() && recordFileThere);
        if (rewrite && !infrastructure::stick_backup::writeRestoredDatabases(options.targetRoot, record, options.targetIsStick)) {
            summary.warnings.push_back(
                forRun("could not note on this drive what the restore wrote into its ",
                       "could not note on this drive what the copy wrote into its ")
                + std::string(domain::product_names::kEngineDjLibrary)
                + forRun(", so it may read as behind its backup and be offered the same update again",
                         ", so it may read as behind the source stick and be offered the same update again"));
        }
        // A record taken away leaves no empty folder of its own behind:
        // the backup does not hold it, so it would be an extra the next
        // exact restore removes.
        if (record.empty() && recordFileThere) {
            const fs::path folder = recordFile.parent_path();
            const std::string folderName = pathToGenericUtf8(folder.lexically_relative(options.targetRoot));
            if (plan.backupDirectories.count(folderName) == 0 && fs::is_empty(longPathSafe(folder), ec)) {
                fs::remove(longPathSafe(folder), ec);
            }
            ec.clear();
        }
    };
    noteRestoredDatabases();

    // The last flush of the restore: everything above, the removals and
    // the records too, on the drive before it says it is done.
    progress.currentFile.clear();
    report(RestoreProgress::Phase::Flushing);
    const bool recordStands = !flushFailed && !summary.flushFailedEarlier;
    if (!flushTheRest()) {
        return summary;
    }
    if (recordStands && flushFailed) {
        // Then it vouches for nothing: taken away again.
        noteRestoredDatabases();
    }
    wrote(bytesPassed);
    report(RestoreProgress::Phase::Flushing);
    reporter.finish();

    if (options.libraryCheck) {
        report(RestoreProgress::Phase::Checking);
        try {
            summary.missingTrackPaths = options.libraryCheck(options.targetRoot);
        } catch (const LibraryCheckMessage &e) {
            summary.warnings.push_back(e.what());
        } catch (const std::exception &e) {
            summary.warnings.push_back(forRun("the restored database could not be checked: ", "the copied database could not be checked: ") + e.what());
        }
    }

    // A restore that put back files the backup only holds part of has
    // not restored the library, whatever the counts say. It is the one
    // thing the page must not report as a clean Restored.
    bool problems = !summary.rejected.empty() || !summary.writeErrors.empty() || !summary.partial.empty()
                    || (summary.missingTrackPaths && !summary.missingTrackPaths->empty()) || !summary.warnings.empty();
    summary.status = problems ? RestoreSummary::Status::RestoredWithProblems : RestoreSummary::Status::Restored;
    // What stays without being the backup's is a warning, or in one of these.
    summary.onlyTheBackupThere = options.exact && !problems && summary.keptAddedAfterStop.empty()
        && summary.keptChangedAfterStop.empty() && summary.keptWithChangedDatabase.empty();
    return summary;
}
}  // namespace

std::string restoreAsideMainRecord(const fs::path &main)
{
    return mainFileRecord(main);
}

}  // namespace seabass::application
