// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/restore_stick_backup.hpp"

#include "application/target_look.hpp"

#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/fs_remove.hpp"

#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <string>
#include <fstream>
#include <iterator>
#include <chrono>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <system_error>
#include <vector>

#include "application/path_key.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/archive_recovery.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/library_catalog_mtime.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/restore_path_sanitizer.hpp"
#include "infrastructure/stick_backup/sqlite_db_set.hpp"
#include "infrastructure/stick_backup/stat_diff.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"

namespace seabass::application
{

namespace fs = std::filesystem;
using namespace infrastructure::stick_backup;
namespace engine = infrastructure::engine;

namespace
{

// Both left out of every stick walk (stick_tree_walker.hpp): the next
// backup never stores one a stopped restore left behind.
constexpr std::string_view TempSuffix = infrastructure::stick_backup::RestoreTempSuffix;
// What a database's old -wal, -journal or -shm is renamed to while the
// restored main file is put in its place: a name SQLite never opens.
constexpr std::string_view SidecarAsideSuffix = infrastructure::stick_backup::RestoreAsideSuffix;
constexpr std::string_view AsideMainSuffix = infrastructure::stick_backup::RestoreAsideMainSuffix;

// The record kept beside a -wal or -journal moved aside (`aside`).
fs::path asideRecordPath(const fs::path &aside)
{
    fs::path record = aside;
    record += std::string(AsideMainSuffix.substr(SidecarAsideSuffix.size()));
    return record;
}

// What a main file is, as far as its log is concerned: size, mtime and
// the SHA-256 of the whole file. Not only the header: in WAL mode page 1
// does not change on a commit, and FAT keeps mtimes to 2 seconds, so a
// header and a time can match a different main file. Read once, and only
// when a log is there. Empty when it cannot be read. A log is put back only
// beside a main file that still answers the same: put back beside any
// other, SQLite would replay its frames, or roll its pages back, over a
// different database.
std::string mainFileRecord(const fs::path &main)
{
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(longPathSafe(main), ec);
    if (ec) {
        return {};
    }
    const fs::file_time_type mtime = fs::last_write_time(longPathSafe(main), ec);
    if (ec) {
        return {};
    }
    std::ifstream in(longPathSafe(main), std::ios::binary);
    if (!in) {
        return {};
    }
    infrastructure::hashing::Sha256 hasher;
    std::string chunk(1u << 20, '\0');
    std::uintmax_t read = 0;
    while (in) {
        in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        const std::size_t got = static_cast<std::size_t>(in.gcount());
        hasher.update(std::string_view(chunk.data(), got));
        read += got;
    }
    if (in.bad() || read != size) {
        return {};
    }
    // The mtime as Unix seconds, not the file clock's raw count: the
    // record is a file on the stick, and each standard library counts
    // file times from an epoch of its own (2174 with libstdc++, on Linux
    // as well as MinGW, 1601 with MSVC, 1970 only with libc++ on macOS),
    // so the raw count never matches across systems.
    return "seabass-restore-aside-main\t2\n" + std::to_string(size) + "\n"
           + std::to_string(toUnixSeconds(mtime)) + "\n"
           + infrastructure::hashing::toHex(hasher.finish()) + "\n";
}

// Whether `aside` has its record and `main` is still the file it names.
bool mainMatchesAsideRecord(const fs::path &main, const fs::path &aside)
{
    const std::string now = mainFileRecord(main);
    if (now.empty()) {
        return false;
    }
    std::ifstream in(longPathSafe(asideRecordPath(aside)), std::ios::binary);
    if (!in) {
        return false;
    }
    const std::string recorded((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return recorded == now;
}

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

struct Opened
{
    std::unique_ptr<PosixArchiveFile> archive;
    std::unique_ptr<PosixArchiveFile> journal;
    // Preview of an unfinished update: what the rollback will leave. Declared
    // before `reader`, which reads through it and must go first.
    std::unique_ptr<ArchiveFile> settled;
    bool rollsBackUnfinishedUpdate = false;
    std::optional<Zip64Reader> reader;
    std::optional<BackupManifest> manifest;
    std::string error;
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

    const ArchiveFile &readable() const { return settled ? *settled : *archive; }

    // The journal record of an update that did not finish, if there is one.
    // Read-only: looks at the journal, never clears it. `thorough` checks the
    // bytes an update appended the way the rollback does -- an archive can
    // open from its end and still be unfinished, when an update wrote its
    // central directory and then failed its own verification.
    std::optional<JournalRecord> unfinishedUpdate(const fs::path &archivePath, bool thorough) const
    {
        const fs::path journalPath = journal::journalPathFor(archivePath);
        std::error_code ec;
        if (!fs::exists(journalPath, ec) || fs::file_size(journalPath, ec) == 0) {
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
        const bool finished = thorough ? verifyArchiveTail(*archive, state.record.preLength)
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
        settled = std::make_unique<SettledArchiveView>(*archive, record.preLength);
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
            const bool journalPresent = fs::exists(journalPath, ec) && fs::file_size(journalPath, ec) > 0;
            bool recovered = false;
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
                    recoverOnOpen(*archive, *journal);
                    recovered = true;
                }
            }
            if (!recovered && journalPresent) {
                if (std::optional<JournalRecord> record = unfinishedUpdate(archivePath, mode != Journal::List)) {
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
            manifest = BackupManifest::parse(reader->readEntryToString(*manifestIndex), &manifestError);
        }
        if (!manifest) {
            error = "the backup's manifest is missing or damaged: " + manifestError;
            return false;
        }
        unreadableEntries = countUnreadableEntries(*reader);
        return true;
    }
};

struct PlannedEntry
{
    std::size_t index = 0;        // in reader.entries()
    std::string name;             // archive name
    fs::path relative;            // sanitized
    bool isDirectory = false;
    std::uint64_t size = 0;
    bool unchanged = false;       // file already on the target with the same size and mtime (and, for a database set, the same fingerprint)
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
    // Database sets the backup holds a log of, without the database itself,
    // while the target has one: the log stays out of its way.
    std::set<std::string> setsWithoutMain;
    // Database sets left as they are on the target, with a log the backup
    // lacks: the backup did not read the whole stick, so it cannot say
    // that there was none. By main file, the names of the logs.
    std::map<std::string, std::string> setsLeftWithLog;
    std::size_t heldBack = 0;  // files neither written nor known to be the target's: see isHeldBack()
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

// The names of the -wal and -journal beside `member`, a database's main
// file, on the target that the backup does not hold; empty: none. The main
// file may then be the backup's to the byte, and the database is another one
// all the same: SQLite plays the log into it. A fingerprint knows, but Device
// Library Plus's database is encrypted and has none. An empty log holds
// nothing to play.
std::string logsTheBackupLacks(const fs::path &targetRoot, const PlannedEntry &member, const std::set<std::string> &backupPaths)
{
    std::string names;
    if (member.setMainPath != member.name) {
        return names;
    }
    for (const char *suffix : {"-wal", "-journal"}) {
        fs::path log = member.relative;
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

// The names a backup holds in two spellings, one of them decomposed, by
// normalizedPathKey(): upper and lower case alike, as a stick does not tell
// them apart.
std::set<std::string> heldTwice(const Zip64Reader &reader)
{
    std::map<std::string, std::string> seen;
    std::set<std::string> twice;
    for (const CentralEntry &entry : reader.entries()) {
        std::string name = entry.name;
        while (name.ends_with('/')) {
            name.pop_back();
        }
        const auto [first, fresh] = seen.emplace(normalizedPathKey(name), name);
        if (!fresh && first->second != name
            && (composedPathSpelling(name) != name || composedPathSpelling(first->second) != first->second)) {
            twice.insert(first->first);
        }
    }
    return twice;
}

// Two files of the backup a Mac would keep as one (#478), by entry index:
// `refused` where their content differs, by size or SHA-256, as the second
// would be written over the first; `skipped` where it is the same song
// twice, as a restore by Seabass 1.0 of a Mac's backup left it, and written
// once. Folders are never a conflict: each file below one is judged by its
// own whole name, normalizedPathKey() of it.
struct KeptAsOne
{
    std::set<std::size_t> refused;
    std::set<std::size_t> skipped;
};

KeptAsOne namesKeptAsOne(const Zip64Reader &reader, const std::map<std::string, const ManifestRow *> &rowsByPath)
{
    KeptAsOne kept;
    std::map<std::string, std::vector<std::size_t>> files;
    for (std::size_t i = 0; i < reader.entries().size(); ++i) {
        const CentralEntry &entry = reader.entries()[i];
        if (!entry.isDirectory && !entry.name.ends_with('/')) {
            files[normalizedPathKey(entry.name)].push_back(i);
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
// stick has it composed (#489). Where the target has a part of such a name
// composed, and not as the backup has it, the name goes under the target's
// spelling. Not below a name the backup holds in two spellings (`twice`):
// those are two files, each restored as it is.
std::map<std::size_t, std::string> stickSpellings(const Zip64Reader &reader, const fs::path &targetRoot,
                                                  const std::set<std::string> &twice)
{
    std::map<std::size_t, std::string> spelled;
    for (std::size_t i = 0; i < reader.entries().size(); ++i) {
        std::string reason;
        const std::optional<fs::path> relative = sanitizeEntryName(reader.entries()[i].name, hostTargetOs(), &reason);
        const std::string asStored = relative ? pathToGenericUtf8(*relative) : std::string();
        if (composedPathSpelling(asStored) == asStored) {
            continue;
        }
        std::string onTarget;
        for (std::size_t start = 0;;) {
            const std::size_t slash = asStored.find('/', start);  // path-ok: a stick-relative path
            const std::string part = asStored.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
            const std::string composed = composedPathSpelling(part);
            if (twice.count(normalizedPathKey(asStored.substr(0, slash))) != 0) {
                break;
            }
            std::error_code ec;
            const fs::path folder = targetRoot / seabass::pathFromUtf8(onTarget);
            const bool takeComposed = composed != part && fs::exists(longPathSafe(folder / seabass::pathFromUtf8(composed)), ec) && !ec
                                      && !fs::exists(longPathSafe(folder / seabass::pathFromUtf8(part)), ec) && !ec;
            onTarget += takeComposed ? composed : part;
            if (slash == std::string::npos) {
                if (onTarget != asStored) {
                    spelled.emplace(i, onTarget);
                }
                break;
            }
            onTarget += '/';
            start = slash + 1;
        }
    }
    return spelled;
}

RestorePlan planRestore(const Zip64Reader &reader, const BackupManifest &manifest, const fs::path &targetRoot)
{
    RestorePlan plan;
    std::vector<PlannedEntry> databaseFiles;
    std::map<std::string, const ManifestRow *> rowsByPath;
    for (const ManifestRow &row : manifest.rows) {
        rowsByPath.emplace(row.path, &row);
    }
    const std::set<std::string> twice = heldTwice(reader);
    const std::map<std::size_t, std::string> spelled = stickSpellings(reader, targetRoot, twice);
#if defined(__APPLE__)
    const KeptAsOne keptAsOne = namesKeptAsOne(reader, rowsByPath);
#else
    const KeptAsOne keptAsOne = keepsTwoSpellingsAsOneForTesting ? namesKeptAsOne(reader, rowsByPath) : KeptAsOne{};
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
        // Two files of the backup a Mac would write into one (#478). In the
        // backup either way, so neither is an extra.
        if (keptAsOne.skipped.count(i) != 0) {
            plan.backupPaths.insert(pathToGenericUtf8(*relative));
            continue;
        }
        if (keptAsOne.refused.count(i) != 0) {
            plan.backupPaths.insert(pathToGenericUtf8(*relative));
            plan.rejected.emplace_back(entry.name, "the backup holds two names here that differ only in how an accent is "
                                                   "stored, and this Mac can keep only one. Restore on a Windows or Linux "
                                                   "computer");
            continue;
        }
        if (const auto onStick = spelled.find(i); onStick != spelled.end()) {
            relative = seabass::pathFromUtf8(onStick->second);
        }
        PlannedEntry planned;
        planned.index = i;
        planned.name = entry.name;
        planned.relative = *relative;
        planned.isDirectory = isDirectory || entry.isDirectory;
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
        if (fs::is_regular_file(target, ec)) {
            std::uint64_t size = fs::file_size(target, ec);
            std::int64_t mtime = ec ? 0 : toUnixSeconds(fs::last_write_time(target, ec));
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
            if (planned.unchanged && planned.setMainPath == entry.name) {
                auto row = rowsByPath.find(entry.name);
                if (row != rowsByPath.end() && !row->second->extra.empty()) {
                    const std::optional<DbSetFingerprint> live = fingerprintDbSet(target);
                    planned.unchanged = live && live->toHex() == row->second->extra;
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
    for (const PlannedEntry &member : databaseFiles) {
        if (member.setMainPath == member.name) {
            mainsInBackup.insert(member.name);
        }
        if (!member.unchanged) {
            setsToWrite.insert(member.setMainPath);
        }
    }
    const bool backupReadAll = extrasStayReason(manifest).empty();
    for (const PlannedEntry &member : databaseFiles) {
        if (setsToWrite.count(member.setMainPath) != 0) {
            continue;
        }
        if (const std::string logs = logsTheBackupLacks(targetRoot, member, plan.backupPaths); !logs.empty()) {
            // The database looks like the backup's, and its log may be the
            // one the backup could not read, which this database needs.
            if (backupReadAll) {
                setsToWrite.insert(member.setMainPath);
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
    for (const PlannedEntry &file : plan.files) {
        if (isHeldBack(plan, file)) {
            ++plan.heldBack;
        } else if (file.unchanged) {
            ++plan.unchanged;
        } else {
            plan.bytesToWrite += file.size;
        }
    }
    return plan;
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
//
// Nor is a name that differs from one of the backup in how its accents are
// stored, and perhaps in case (#489): the stick's own spelling of a backup
// file, or a second file. It goes into `keptSpellings`.
std::vector<std::string> extrasOnTarget(const fs::path &targetRoot, const RestorePlan &plan,
                                        std::set<std::string> *keptSpellings = nullptr)
{
    // Key -> the backup's own spelling, so a match that is only a match
    // after folding can be put to the filesystem (below).
    std::map<std::string, std::string> fileKeys;
    std::map<std::string, std::string> directoryKeys;
    for (const std::string &path : plan.backupPaths) {
        (plan.backupDirectories.count(path) != 0 ? directoryKeys : fileKeys).emplace(normalizedPathKey(path), path);
    }
    const std::string lockPath = "Seabass/backups/.write.lock";
    std::vector<std::string> extras;
    TreeWalk walk = walkStickTree(targetRoot, CancellationToken::none());
    for (const TreeEntry &entry : walk.entries) {
        const std::string &path = entry.relativePath;
        const std::map<std::string, std::string> &keys = entry.isDirectory ? directoryKeys : fileKeys;
        if (const auto match = keys.find(normalizedPathKey(path)); match != keys.end()) {
            // The backup's spelling, or another the filesystem resolves to
            // the same file: on exFAT "CONTENTS/B.MP3" is the backup's
            // "Contents/b.mp3". On a case-sensitive filesystem the two are
            // separate files and the variant is a stale extra; skipping it
            // on the key alone made an exact restore there not exact.
            std::error_code ec;
            if (match->second == path
                || (fs::equivalent(longPathSafe(targetRoot / seabass::pathFromUtf8(path)),
                                   longPathSafe(targetRoot / seabass::pathFromUtf8(match->second)), ec)
                    && !ec)) {
                continue;
            }
            if (composedPathSpelling(path) != path || composedPathSpelling(match->second) != match->second) {
                if (keptSpellings != nullptr) {
                    keptSpellings->insert(path);
                }
                continue;
            }
        }
        if (entry.isDirectory && lockPath.compare(0, path.size() + 1, path + "/") == 0) {
            continue;
        }
        extras.push_back(path);
    }
    return extras;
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
// written: removing it would remove the restored file.
bool extraIsBackupFile(const fs::path &targetRoot, const fs::path &extraPath, const RestorePlan &plan)
{
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(longPathSafe(extraPath), ec);
    if (ec) {
        return false;
    }
    const auto [first, last] = plan.backupFilesBySize.equal_range(static_cast<std::uint64_t>(size));
    for (auto it = first; it != last; ++it) {
        if (fs::equivalent(longPathSafe(extraPath), longPathSafe(targetRoot / it->second), ec) && !ec) {
            return true;
        }
        ec.clear();
    }
    return false;
}

using infrastructure::backup::availableBytes;

// Streams one entry to `destination` via a temporary sibling, verifying
// both the CRC from the central directory and the SHA-256 from the
// manifest on what was read, flushing, then renaming into place and
// restoring the mtime. `logsKeptAside` is set when a database's old logs
// were left aside because the drive did not confirm the new file. Returns
// an error message or empty.
std::string writeEntry(const Zip64Reader &reader, const PlannedEntry &planned, const ManifestRow *row,
                       const fs::path &destination, std::size_t chunkSize,
                       const std::function<void(std::uint64_t)> &progress, std::set<fs::path> *placedIn,
                       bool replaceSidecars, std::vector<std::string> *warnings, bool *logsKeptAside = nullptr)
{
    const CentralEntry &entry = reader.entries()[planned.index];
    if (row == nullptr) {
        return entry.name + " is not described by the backup's manifest; not restored";
    }
    if (const std::error_code doubt = infrastructure::doubtAboutName(destination)) {
        return "could not write " + entry.name + ": " + doubt.message();
    }
    fs::path temp = destination;
    temp += std::string(TempSuffix);
    std::error_code ec;
    fs::remove(longPathSafe(temp), ec);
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
            std::uint32_t crc = 0;
            infrastructure::hashing::Sha256 hasher;
            std::uint64_t written = 0;
            reader.readEntry(
                planned.index,
                [&](std::span<const std::byte> piece) {
                    out.append(piece);
                    crc = static_cast<std::uint32_t>(
                        ::crc32(crc, reinterpret_cast<const Bytef *>(piece.data()), static_cast<uInt>(piece.size())));
                    hasher.update(piece);
                    written += piece.size();
                    if (progress) {
                        progress(written);
                    }
                },
                chunkSize);
            if (crc != entry.crc32 || written != entry.size || hasher.finish() != row->sha256) {
                fs::remove(longPathSafe(temp), ec);
                return "backup data for " + entry.name + " is damaged (checksum mismatch); not restored";
            }
            out.barrier();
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
        };
        std::vector<MovedAside> movedAside;
        // Puts back what may go back: this run's own first, then one an
        // earlier run left whose record names the main file here, the
        // second aside (the newer) before the first, and never over a
        // name already taken. Names in `kept` the ones that stay aside.
        auto putBack = [&](std::string *kept) {
            bool allBack = true;
            for (const bool now : {true, false}) {
                for (const MovedAside &moved : movedAside) {
                    if (moved.movedNow != now) {
                        continue;
                    }
                    std::error_code backEc;
                    const bool taken = fs::exists(fs::symlink_status(longPathSafe(moved.side), backEc));
                    if (moved.mayPutBack && !taken) {
                        fs::rename(longPathSafe(moved.aside), longPathSafe(moved.side), backEc);
                        if (!backEc) {
                            std::string recordFailure;
                            infrastructure::removeEntry(asideRecordPath(moved.aside), recordFailure);
                            continue;
                        }
                    }
                    if (now) {
                        allBack = false;
                    }
                    if (kept != nullptr) {
                        // Each with its own reason: a log whose record
                        // matched is kept only because its name is taken.
                        const std::string why = !moved.mayPutBack ? "nothing says it belongs to the database here"
                                                : taken           ? pathToUtf8(moved.side.filename()) + " is there again"
                                                                  : "it could not be renamed back (" + backEc.message() + ")";
                        *kept += (kept->empty() ? "" : ", ") + pathToUtf8(moved.aside.filename()) + " (" + why + ")";
                    }
                }
            }
            if (!movedAside.empty()) {
                infrastructure::fsyncDirectoryContaining(pathToUtf8(destination));
            }
            return allBack;
        };
        auto sidecarNames = [&]() {
            std::string names;
            for (const MovedAside &moved : movedAside) {
                if (moved.movedNow) {
                    names += (names.empty() ? "" : ", ") + pathToUtf8(moved.side.filename());
                }
            }
            return names;
        };
        auto refuse = [&](const std::string &why) {
            const bool back = putBack(nullptr);
            fs::remove(longPathSafe(temp), ec);
            return "could not restore " + entry.name + ": " + why + "; not restored"
                   + (back ? std::string() : ", and the files moved aside could not all be put back");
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
                                                + ", left by an earlier restore, could not be removed: " + staleFailure);
                        }
                    }
                } else {
                    if (asideThere && secondThere && sideThere) {
                        // Three logs of one database: a live one and two an
                        // earlier restore left. There is no free name to
                        // move the live one to.
                        return refuse(pathToUtf8(side.filename()) + ", " + pathToUtf8(aside.filename()) + " and "
                                      + pathToUtf8(secondAside.filename())
                                      + " are beside it, left by earlier restores that stopped, and any could hold "
                                        "the database's latest changes; all kept");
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
                            return refuse(pathToUtf8(secondAside.filename()) + ", left by an earlier restore that stopped, "
                                          "could not be renamed to make room for " + pathToUtf8(side.filename())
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
                                  + (isLog ? ", and its contents would be replayed over the restored database" : ""));
                }
                movedAside.push_back({side, to, true, true});
                step();
            }
            if (std::error_code flushEc;
                !movedAside.empty() && !infrastructure::fsyncDirectoryContaining(pathToUtf8(destination), &flushEc)) {
                // The drive may still have the old log under its own name.
                return refuse("the drive did not confirm that the files beside it were moved aside (" + flushEc.message() + ")");
            }
        }
        if (replaceSidecars && restoreBeforePlacingMainHookForTesting) {
            restoreBeforePlacingMainHookForTesting(destination);
        }
        fs::last_write_time(longPathSafe(temp), fromUnixSeconds(entry.mtimeUnix), ec);
        fs::rename(longPathSafe(temp), longPathSafe(destination), ec);
        if (ec) {
            const std::string message = ec.message();
            fs::remove(longPathSafe(temp), ec);
            if (movedAside.empty()) {
                return "could not place " + entry.name + ": " + message;
            }
            const std::string names = sidecarNames();
            std::string kept;
            const bool back = putBack(&kept);
            std::string result = "could not place " + entry.name + ": " + message;
            if (!names.empty()) {
                result += back ? "; " + names + " beside it put back" : "; " + names + " beside it could not all be put back";
            }
            if (!kept.empty()) {
                result += "; kept aside: " + kept;
            }
            return result;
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
                warnings->push_back(entry.name + ": the drive did not confirm the restored file (" + flushEc.message()
                                    + "), so what was beside the old one is kept as " + names
                                    + ". Restore again to finish it");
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
        if (placedIn != nullptr) {
            placedIn->insert(destination.parent_path());
        }
    } catch (const std::exception &e) {
        fs::remove(longPathSafe(temp), ec);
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

}  // namespace

std::string coverLinksSentence(const RestoreSummary &summary)
{
    if (summary.coverLinksLabel.empty()) {
        return {};
    }
    return std::to_string(summary.coversCopied) + " covers copied into the Engine library, "
           + std::to_string(summary.coverLinksRenamed) + " renamed to " + summary.coverLinksLabel + "."
           + (summary.coverLinksUnknown == 0 ? std::string()
              : summary.coverLinksUnknown == 1
                  ? std::string(" 1 cover still names another stick, because this drive has another picture under its number. "
                                "Open Library Health > Cover Art: it looks for the right one.")
                  : " " + std::to_string(summary.coverLinksUnknown)
                      + " covers still name another stick, because this drive has other pictures under their numbers. Open "
                        "Library Health > Cover Art: it looks for the right ones.");
}

std::string extrasStayReason(const BackupManifest &manifest)
{
    using infrastructure::stick_backup::BackupStatus;
    switch (manifest.status) {
    case BackupStatus::Complete: return {};
    case BackupStatus::PartialCancelled: return "the backup was stopped before it had read the whole stick";
    case BackupStatus::PartialConflict:
        // DJ software started, the database kept changing, or reading it
        // failed: the status does not tell them apart.
        return "the backup could not read every library";
    case BackupStatus::PartialDbTooLarge: return "the backup left out a library that was too large";
    case BackupStatus::PartialSkipped: break;
    }
    return "the backup could not read the whole stick";
}

StickBackupDescription RestoreStickBackup::describe(const fs::path &archivePath)
{
    StickBackupDescription description;
    description.archivePath = archivePath;
    Opened opened;
    // Listing only: read-only, and an unfinished update is listed as the
    // backup it will roll back to rather than as unreadable -- otherwise the
    // Restore page could not offer it. Safe to run against a folder someone
    // is backing up into right now.
    if (!opened.open(archivePath, Opened::Journal::List)) {
        description.error = opened.error;
        return description;
    }
    description.stickLabel = opened.manifest->stickLabel;
    description.stickIdentifier = opened.manifest->stickIdentifier;
    description.status = opened.manifest->status;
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
        }
    }
    description.libraryChangedAtUnix = infrastructure::stick_backup::libraryChangedAt(
        [&opened](const fs::path &file) -> std::optional<std::int64_t> {
            const ManifestRow *row = opened.manifest->findRow(pathToGenericUtf8(file));
            return row == nullptr ? std::nullopt : std::optional<std::int64_t>(row->mtimeUnix);
        },
        description.createdAtUnix);
    return description;
}

std::vector<StickBackupDescription> RestoreStickBackup::describeAll(const fs::path &directory)
{
    std::vector<StickBackupDescription> descriptions;
    std::error_code ec;
    for (const fs::directory_entry &entry : fs::directory_iterator(directory, ec)) {
        if (!entry.is_regular_file(ec) || entry.path().extension() != ".zip") {
            continue;
        }
        descriptions.push_back(describe(entry.path()));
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

namespace {
// The size and time of a regular file among the extras, or nothing.
std::optional<RestoreExtras::Stamp> extraStampOf(const fs::path &targetRoot, const std::string &extra)
{
    std::error_code ec;
    const fs::path onStick = longPathSafe(targetRoot / seabass::pathFromUtf8(extra));
    if (!fs::is_regular_file(fs::symlink_status(onStick, ec)) || ec) {
        return std::nullopt;
    }
    RestoreExtras::Stamp stamp;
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
    explicit SeenStamps(const std::map<std::string, RestoreExtras::Stamp> &stamps) : m_exact(stamps)
    {
        for (const auto &[path, stamp] : stamps) {
            m_bySpelling[normalizedPathKey(path)] = stamp;
        }
    }
    const RestoreExtras::Stamp *of(const std::string &path) const
    {
        if (const auto exact = m_exact.find(path); exact != m_exact.end()) {
            return &exact->second;
        }
        const auto other = m_bySpelling.find(normalizedPathKey(path));
        return other == m_bySpelling.end() ? nullptr : &other->second;
    }

private:
    std::map<std::string, RestoreExtras::Stamp> m_exact;
    std::map<std::string, RestoreExtras::Stamp> m_bySpelling;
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

// A counted file that is another one by the time it would go.
std::string keptAsChanged(const std::string &extra)
{
    for (const std::string_view log : {"-wal", "-journal"}) {
        if (extra.ends_with(log)) {
            return extra.substr(0, extra.size() - log.size()) + " and " + extra
                   + " were kept: a program wrote to them while the restore ran. Remove both by hand if they should go";
        }
    }
    return extra + " was kept: it changed while the restore ran. Remove it by hand if it should go";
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

// Takes out of `extras` the files the person did not see when they confirmed
// (one that came since, or whose size or time is another now), with the
// database they belong to and the folders they are in, and returns those
// files. A folder is not one of them, only what is in it, and a file that
// went since is no loss.
std::vector<std::string> takeUnconfirmed(const fs::path &targetRoot, std::vector<std::string> &extras,
                                         const RestoreExtras &confirmed)
{
    const SeenStamps seen(confirmed.stamps);
    std::vector<std::string> unseen;
    std::set<std::string> databases;
    for (const std::string &extra : extras) {
        std::error_code ec;
        const fs::file_status status = fs::symlink_status(longPathSafe(targetRoot / seabass::pathFromUtf8(extra)), ec);
        if (fs::is_directory(status) || status.type() == fs::file_type::not_found) {
            continue;
        }
        const RestoreExtras::Stamp *before = seen.of(extra);
        const auto now = extraStampOf(targetRoot, extra);
        if (before && now && *now == *before) {
            continue;
        }
        unseen.push_back(extra);
        std::string database = extra;
        for (const std::string_view log : {"-wal", "-journal"}) {
            if (database.ends_with(log)) {
                database.resize(database.size() - log.size());
            }
        }
        databases.insert(database);
    }
    for (std::string &log : newLogsBeside(targetRoot, extras)) {
        databases.insert(log.substr(0, log.rfind('-')));
        unseen.push_back(std::move(log));
    }
    if (unseen.empty()) {
        return unseen;
    }
    const std::vector<std::string> before = extras;
    const std::set<std::string> unseenPaths(unseen.begin(), unseen.end());
    dropSetsFromExtras(extras, databases);
    std::erase_if(extras, [&unseenPaths](const std::string &extra) { return unseenPaths.count(extra) != 0; });
    // The folders of what stays, by walking the parents of each once: there
    // can be tens of thousands of extras.
    const std::set<std::string> left(extras.begin(), extras.end());
    std::set<std::string> foldersKept;
    for (const std::string &path : before) {
        if (left.count(path) != 0) {
            continue;
        }
        for (std::size_t slash = path.rfind('/'); slash != std::string::npos && slash > 0;  // path-ok: a file path
             slash = path.rfind('/', slash - 1)) {  // path-ok: a file path
            if (!foldersKept.insert(path.substr(0, slash)).second) {
                break;
            }
        }
    }
    std::erase_if(extras, [&foldersKept](const std::string &extra) { return foldersKept.count(extra) != 0; });
    return unseen;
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
    preview.sourceReadOnly = opened.manifest->sourceReadOnly;
    preview.createdAtUnix = opened.manifest->createdAtUnix;
    preview.unreadableEntries = opened.unreadableEntries;
    preview.rollsBackUnfinishedUpdate = opened.rollsBackUnfinishedUpdate;

    RestorePlan plan = planRestore(*opened.reader, *opened.manifest, options.targetRoot);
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
        dropSetsFromExtras(extras, setsLeftAlone(plan));
        preview.extras = extras.size();
        preview.extrasSeen = extrasAsSeen(options.targetRoot, extras);
        preview.extrasStay = extrasStayReason(*opened.manifest);
        preview.targetHasEngineLibrary = fs::exists(engine::engineMainDatabasePath(options.targetRoot), ec);
        preview.freeBytesAtTarget = availableBytes(options.targetRoot);
        preview.enoughFreeSpace = preview.freeBytesAtTarget >= plan.bytesToWrite + options.freeSpaceMarginBytes;
    }
    return preview;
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
void removeRecordTheBackupLacks(const fs::path &targetRoot, const RestorePlan &plan,
                                const std::set<std::string> &setsHeldOnTarget, RestoreSummary &summary)
{
    const fs::path record = infrastructure::paths::stickRekordboxBaseline(targetRoot);
    const std::string recordKey = normalizedPathKey(pathToGenericUtf8(record.lexically_relative(targetRoot)));
    std::set<std::string> databases;
    for (const char *database : {"PIONEER/rekordbox/export.pdb", "PIONEER/rekordbox/exportLibrary.db"}) {
        databases.insert(normalizedPathKey(database));
    }
    databases.insert(normalizedPathKey(pathToGenericUtf8(engine::engineMainDatabasePath(targetRoot).lexically_relative(targetRoot))));
    // rekordbox's cues live in its analysis files: a backup may hold those
    // without a database.
    const std::string analysis = normalizedPathKey("PIONEER/USBANLZ") + "/";
    bool writesLibrary = false;
    const PlannedEntry *backupRecord = nullptr;
    for (const PlannedEntry &file : plan.files) {
        const std::string key = normalizedPathKey(pathToGenericUtf8(file.relative));
        if (key == recordKey) {
            backupRecord = &file;
            continue;
        }
        const bool written = !file.unchanged && !isHeldBack(plan, file) && !(file.databaseMember && setsHeldOnTarget.count(file.setMainPath) != 0);
        const std::string library = file.databaseMember ? normalizedPathKey(file.setMainPath) : key;
        writesLibrary = writesLibrary || (written && (databases.count(library) != 0 || library.rfind(analysis, 0) == 0));
    }
    // The backup's own record is restored with its libraries. When it is
    // not the stick's, the stick's goes first all the same: a write of the
    // backup's that fails must not leave the later one over the older
    // libraries.
    const bool removes = backupRecord != nullptr ? !backupRecord->unchanged : writesLibrary;
    if (!removes) {
        return;
    }
    const std::string name = pathToGenericUtf8(record.lexically_relative(targetRoot));
    const std::string what = ", the record of the last Sync after Rekordbox Export, does not describe the libraries "
                             "this backup brings back and could not be ";
    const std::string advice = ". Sync may take the restored rekordbox values for changes made in rekordbox; remove "
                               "the file before you sync.";
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(longPathSafe(record), ec);
    if (status.type() == fs::file_type::not_found) {
        return;
    }
    if (ec) {
        summary.warnings.push_back(name + what + "looked at: " + ec.message() + advice);
        return;
    }
    std::string failure;
    if (!infrastructure::removeEntry(record, failure)) {
        summary.warnings.push_back(name + what + "removed: " + failure + advice);
        return;
    }
    // On the drive before the libraries are.
    infrastructure::fsyncDirectoryContaining(seabass::pathToUtf8(record));
}
}  // namespace

RestoreSummary RestoreStickBackup::execute(const RestoreOptions &options, ProgressReporter &reporter)
{
    RestoreSummary summary;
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
        summary.message = e.what();
        return summary;
    } catch (const std::exception &e) {
        // Only a folder nobody can write to (a read-only share, a
        // write-protected folder) may do without the lock: nothing can be
        // writing the archive there either. Any other failure -- a full
        // disk, a lock file another account owns -- is reported, not
        // quietly run unlocked beside a backup that may hold the lock.
        if (folderIsWritable(options.archivePath.parent_path())) {
            summary.message = std::string("could not lock the backup: ") + e.what();
            return summary;
        }
        opened.canWrite = false;
    }
    if (!opened.open(options.archivePath, Opened::Journal::Recover)) {
        summary.message = opened.error;
        return summary;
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
        summary.message = std::to_string(opened.unreadableEntries) + " of " + std::to_string(total)
                          + " entries in this backup have no readable data: the archive appears to be damaged; nothing was restored";
        return summary;
    }
    std::error_code ec;
    if (!fs::is_directory(options.targetRoot, ec)) {
        summary.message = "the restore target is not a directory: " + seabass::pathToUtf8(options.targetRoot);
        return summary;
    }

    // The very folder this began on. A stick pulled on the way can leave its
    // mount point as an empty folder, or another stick can come there: what
    // is written from then on is on the computer's own disk, or on that
    // stick (#308).
    const infrastructure::paths::FolderIdentity targetAtStart = infrastructure::paths::folderIdentityOf(options.targetRoot);
    const auto targetGone = [&]() {
        return targetAtStart.known && !(infrastructure::paths::folderIdentityOf(options.targetRoot) == targetAtStart);
    };
    const auto endWithTargetGone = [&summary]() {
        summary.status = RestoreSummary::Status::Failed;
        summary.message = "the drive disappeared after " + std::to_string(summary.filesWritten)
                          + " files were restored; the files already restored are complete. Reconnect it and "
                            "restore again to continue where this left off.";
        return summary;
    };

    RestoreProgress progress;
    auto report = [&](RestoreProgress::Phase phase) {
        progress.phase = phase;
        if (options.onProgress) {
            options.onProgress(progress);
        }
    };
    report(RestoreProgress::Phase::Analyzing);
    RestorePlan plan = planRestore(*opened.reader, *opened.manifest, options.targetRoot);
    summary.rejected = plan.rejected;
    summary.filesUnchanged = plan.unchanged;
    std::set<std::string> keptSpellings;
    std::vector<std::string> extras =
        options.exact ? extrasOnTarget(options.targetRoot, plan, &keptSpellings) : std::vector<std::string>{};
    // A backup that did not read the whole stick leaves out what it could
    // not read, and the stick may well hold it: nothing is extra then.
    if (const std::string reason = extrasStayReason(*opened.manifest); !extras.empty() && !reason.empty()) {
        summary.warnings.push_back("Nothing was removed from the drive, because " + reason
                                   + ", so Seabass cannot tell which files are extra.");
        extras.clear();
    }

    const auto freeBytesAtTarget = [&options]() {
        return options.freeBytesForTesting ? options.freeBytesForTesting(options.targetRoot)
                                           : availableBytes(options.targetRoot);
    };
    std::uint64_t freeBytes = freeBytesAtTarget();
    if (freeBytes < plan.bytesToWrite + options.freeSpaceMarginBytes) {
        summary.message = "not enough free space on the target: needs " + std::to_string(plan.bytesToWrite + options.freeSpaceMarginBytes)
                          + " bytes, " + std::to_string(freeBytes) + " available";
        return summary;
    }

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
        summary.warnings.push_back(main + ": left as it is on this drive, with " + logs + " beside it. The log is not in "
                                   "the backup, but " + extrasStayReason(*opened.manifest) + ", so Seabass cannot tell whether the "
                                   "database needs it. To get the backup's database, restore onto another, empty drive. If you only "
                                   "have this one, back it up first, then empty it and restore again.");
    }
    // Only what the person was asked about is removed (#631): with more on the
    // target by now, it is for them to say so again. Before anything is
    // written, so that a no leaves the target as it was.
    std::size_t notConfirmed = 0;
    if (options.exact && options.confirmedExtras) {
        dropSetsFromExtras(extras, setsKept);
        // The old log of a database this run writes goes with the old
        // database (writeEntry()): it is no extra.
        dropSetsFromExtras(extras, setsWritten(plan, setsKept));
        std::vector<std::string> unseen = takeUnconfirmed(options.targetRoot, extras, *options.confirmedExtras);
        if (options.keepUnconfirmedExtras) {
            summary.extrasKept = std::move(unseen);
        } else {
            notConfirmed = unseen.size();
        }
    }
    // Nothing is written before this, the record's removal included: a
    // restore cancelled by now leaves the stick as it was.
    if (options.cancel.cancelled()) {
        summary.status = RestoreSummary::Status::Cancelled;
        summary.message = "cancelled; nothing was changed";
        return summary;
    }
    std::string refusal;
    const TargetToLookAt asPicked{options.targetRefusal, options.targetRoot, options.cancel};
    const TargetLook beforeWriting = lookAtTarget(asPicked, refusal);
    if (beforeWriting == TargetLook::Cancelled) {
        summary.status = RestoreSummary::Status::Cancelled;
        summary.stickUntouched = true;
        summary.message = "cancelled; nothing was changed";
        return summary;
    }
    if (beforeWriting == TargetLook::Silent) {
        refusal = targetIsSilent(options.targetLabel) + "Nothing was written to it. " + WhatToDoWithASilentTarget;
    }
    if (beforeWriting == TargetLook::Another || beforeWriting == TargetLook::Silent) {
        summary.notTheTarget = true;
        summary.message = refusal;
        return summary;
    }
    // The mount point can stay as an empty folder.
    if (beforeWriting == TargetLook::Gone || targetGone()) {
        summary.message = "The drive went before anything was written. Reconnect it and restore again.";
        return summary;
    }
    // Asked again only about the stick that was confirmed: after the look, so
    // that files of another one are never called new files of this one (#631).
    if (notConfirmed > 0) {
        summary.extrasNotConfirmed = notConfirmed;
        summary.message = "files that are not in the backup were added to the drive, or changed on it, after they "
                          "were counted; nothing was changed. Look at the new number and restore again";
        return summary;
    }
    removeRecordTheBackupLacks(options.targetRoot, plan, setsHeldOnTarget, summary);

    for (const PlannedEntry &dir : plan.directories) {
        if (targetGone()) {
            return endWithTargetGone();
        }
        fs::path target = options.targetRoot / dir.relative;
        if (!fs::is_directory(target, ec)) {
            if (fs::create_directories(longPathSafe(target), ec) && !ec) {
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

    // Every directory a file was renamed into, fsynced once before this
    // reports anything as complete.
    //
    // writeEntry() does its own rename, and fsyncDirectoryContaining() is
    // the second half of that pattern -- its header says so and names
    // callers that do their own rename as the reason it is exposed.
    // Without it the directory entry can sit in write-back on POSIX, so
    // a stick pulled straight after a restore comes back with files
    // missing or zero length, while the cancel and drive-gone paths both
    // tell the user the files already restored are complete.
    //
    // Once per directory rather than once per file: the guarantee is the
    // same and a restore of ten thousand tracks does not pay ten
    // thousand fsyncs.
    // Paths, not strings: path::string() narrows through the ANSI code
    // page on Windows and throws for a folder name outside it.
    std::set<fs::path> placedIn;
    auto flushDirectories = [&placedIn]() {
        for (const fs::path &dir : placedIn) {
            infrastructure::fsyncDirectoryContaining(seabass::pathToUtf8(dir / "x"));
        }
        placedIn.clear();
    };

    // Measured against the whole backup (see RestoreProgress): what is
    // already on the target counts as done from the start, so a restore
    // run again after an interruption picks the bar up where it was.
    progress.filesTotal = plan.files.size();
    progress.bytesTotal = plan.totalBytes;
    progress.filesAlreadyPresent = plan.unchanged;
    progress.bytesAlreadyPresent = plan.totalBytes - plan.bytesToWrite;
    progress.filesDone = progress.filesAlreadyPresent;
    progress.bytesDone = progress.bytesAlreadyPresent;
    // Every file this run deals with moves the bar, whatever became of
    // it: one written, one that failed, and one deliberately left alone
    // are each a file the restore is past. Counting only the written ones
    // left the bar short of its total on any run with a problem in it.
    // Database sets this run did not put on the target: a member held
    // back or not written.
    std::set<std::string> setsNotPlaced;
    // The main files among them that failed: the drive has the old one.
    std::set<std::string> mainsNotWritten;
    // Those that were written, but not confirmed by the drive: the old logs
    // stay aside for the next restore.
    std::set<std::string> mainsNotConfirmed;
    for (const auto &[main, logs] : plan.setsLeftWithLog) {
        setsNotPlaced.insert(main);
    }
    std::string setUnderWay;  // the database the last file belongs to
    std::size_t filesPassed = progress.filesAlreadyPresent;
    std::uint64_t bytesPassed = progress.bytesAlreadyPresent;
    auto passFile = [&](const PlannedEntry &file) {
        ++filesPassed;
        bytesPassed += file.size;
        progress.filesDone = filesPassed;
        progress.bytesDone = bytesPassed;
        reporter.tick(progress.filesDone);
        report(RestoreProgress::Phase::Writing);
    };
    report(RestoreProgress::Phase::Writing);
    reporter.start("Restoring files", progress.filesTotal);
    for (const PlannedEntry &file : plan.files) {
        // Not between a database and its own log: the one without the other
        // is an older database, or a damaged one.
        const bool sameSet = file.databaseMember && file.setMainPath == setUnderWay;
        setUnderWay = file.databaseMember ? file.setMainPath : std::string();
        if (!sameSet && options.cancel.cancelled()) {
            reporter.finish();
            flushDirectories();
            summary.status = RestoreSummary::Status::Cancelled;
            summary.message = "cancelled; files already restored are complete, nothing half-written was left behind";
            return summary;
        }
        if (file.unchanged) {
            if (isHeldBack(plan, file)) {
                ++summary.filesHeldBack;
                progress.filesDone = ++filesPassed;
            }
            continue;
        }
        if (targetGone()) {
            reporter.finish();
            return endWithTargetGone();
        }
        progress.currentFile = file.name;
        fs::path destination = options.targetRoot / file.relative;
        fs::create_directories(longPathSafe(destination.parent_path()), ec);
        ec.clear();
        std::uint64_t bytesBefore = progress.bytesDone;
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
                                       + (mainFailed ? ": not restored, because its database could not be restored."
                                                     : ": not restored, because the backup has no database to go with this log. "
                                                       "Seabass left the database on this drive as it is. If the original stick "
                                                       "has the database, a new backup of it brings both."));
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
        bool logsKeptAside = false;
        std::string error = writeEntry(
            *opened.reader, file, row, destination, options.chunkSize,
            [&](std::uint64_t bytes) {
                progress.bytesDone = bytesBefore + bytes;
                report(RestoreProgress::Phase::Writing);
            },
            &placedIn, replaceSidecars, &summary.warnings, &logsKeptAside);
        if (logsKeptAside) {
            mainsNotConfirmed.insert(normalizedPathKey(file.name));
        }
        if (!error.empty()) {
            summary.writeErrors.push_back(error);
            progress.bytesDone = bytesBefore;
            if (file.databaseMember) {
                setsNotPlaced.insert(file.setMainPath);
                if (replaceSidecars) {
                    mainsNotWritten.insert(file.name);
                }
            }
            // A yanked stick would otherwise produce one error per
            // remaining file: stop at the first error whose target is gone.
            if (targetGone() || !fs::is_directory(options.targetRoot, ec)) {
                ec.clear();
                reporter.finish();
                flushDirectories();
                return endWithTargetGone();
            }
        } else {
            ++summary.filesWritten;
            summary.bytesWritten += opened.reader->entries()[file.index].size;
        }
        passFile(file);
    }
    reporter.finish();
    if (targetGone()) {
        return endWithTargetGone();
    }
    // Before anything below can remove an extra or report a result: the
    // renames above are not durable until their directories are.
    flushDirectories();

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
    {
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
        const std::vector<std::string> leftovers = walkStickTree(options.targetRoot, CancellationToken::none()).restoreLeftovers;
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
                summary.warnings.push_back(leftover + ", left by an earlier restore, could not be removed: " + failure);
            };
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
            if (fs::exists(fs::symlink_status(longPathSafe(side), sideEc))) {
                summary.warnings.push_back(leftover + " was kept: an earlier restore that stopped moved it aside, and "
                                           + sidePath + " is there now, so it cannot go back under that name, and it "
                                             "may hold the latest changes of " + mainPath);
                continue;
            }
            if (!mainMatchesAsideRecord(main, path)) {
                std::error_code recordEc;
                const bool hasRecord = fs::exists(fs::symlink_status(longPathSafe(asideRecordPath(path)), recordEc));
                summary.warnings.push_back(leftover + " was kept: an earlier restore that stopped moved it aside, and "
                                           + (hasRecord ? mainPath + " is not the database it was moved from"
                                                        : "it has no record of its database")
                                           + ", so it cannot go back beside " + mainPath
                                           + "; it may hold changes of an older database");
                continue;
            }
            std::error_code backEc;
            fs::rename(longPathSafe(path), longPathSafe(side), backEc);
            if (backEc) {
                summary.warnings.push_back(leftover + " could not be put back as " + sidePath + ": " + backEc.message()
                                           + ". It may hold the latest changes of " + mainPath);
                continue;
            }
            infrastructure::fsyncDirectoryContaining(pathToUtf8(side));
            std::string recordFailure;
            infrastructure::removeEntry(asideRecordPath(path), recordFailure);
            summary.warnings.push_back(sidePath + " was put back under its own name from " + leftover
                                       + ", where an earlier restore that stopped had moved it; " + mainPath
                                       + " is as it was before that restore");
        }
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
                                   + " file(s) or folder(s) not in the backup were left in place, because not "
                                     "everything in the backup could be restored");
    } else if (options.exact && !extras.empty()) {
        // The writing took a while: these are the files of the stick that was
        // there before it.
        const TargetLook beforeRemoving = lookAtTarget(asPicked, refusal);
        if (beforeRemoving == TargetLook::Cancelled) {
            reporter.finish();
            summary.status = RestoreSummary::Status::Cancelled;
            summary.message = "cancelled; the files of the backup were restored, and files that are not in it were left in place";
            return summary;
        }
        if (beforeRemoving == TargetLook::Silent) {
            reporter.finish();
            summary.status = RestoreSummary::Status::Failed;
            summary.message = targetIsSilent(options.targetLabel)
                + "Nothing was removed from it, and what was written may not be complete. " + WhatToDoWithASilentTarget;
            return summary;
        }
        if (beforeRemoving == TargetLook::Gone) {
            reporter.finish();
            summary.status = RestoreSummary::Status::Failed;
            summary.message = "the drive disappeared after " + std::to_string(summary.filesWritten)
                              + " files were restored; the files already restored are complete. Reconnect it and "
                                "restore again to continue where this left off.";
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
        // The restore can take an hour: a file that is another one by now was
        // not on the list (#631).
        if (options.confirmedExtras) {
            for (std::string &extra : takeUnconfirmed(options.targetRoot, extras, *options.confirmedExtras)) {
                if (!options.keepUnconfirmedExtras) {
                    summary.warnings.push_back(keptAsChanged(extra));
                }
                summary.extrasKept.push_back(std::move(extra));
            }
        }
        // Files first, then directories deepest-first so they are empty.
        std::sort(extras.begin(), extras.end(), [](const std::string &a, const std::string &b) { return a.size() > b.size(); });
        for (const std::string &extra : extras) {
            fs::path target = options.targetRoot / seabass::pathFromUtf8(extra);
            const bool isDirectory = fs::is_directory(longPathSafe(target), ec);
            ec.clear();
            if (!isDirectory && extraIsBackupFile(options.targetRoot, target, plan)) {
                continue;  // the restored file itself, under a spelling of its name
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
                return endWithTargetGone();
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
                     {SidecarAsideSuffix, infrastructure::stick_backup::RestoreSecondAsideSuffix}) {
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
                                                   + ", left by an earlier restore, could not be removed: " + asideFailure);
                    }
                }
            }
        }
    }

    // The last write of all: the Engine library's player links made
    // label-proof, when the target is called something else than the
    // stick the backup was taken off. After the database set is in place
    // and its directory flushed, and after the extras are gone, so an
    // exact restore never counts its own work as one. Run whether or not
    // this run wrote the database: a target that already holds the
    // backup's library unchanged (an earlier restore, or one interrupted
    // before getting here) still has the old label's links in it. A
    // target where it already ran no longer matches the backup's
    // database, so the set is written again and this runs again on it.
    const fs::path targetDatabase = engine::engineMainDatabasePath(options.targetRoot);
    if (!options.targetLabel.empty() && !opened.manifest->stickLabel.empty()
        && !infrastructure::engine::sameStickLabel(options.targetLabel, opened.manifest->stickLabel)
        && fs::is_regular_file(longPathSafe(targetDatabase), ec)
        && setsNotPlaced.count(pathToGenericUtf8(targetDatabase.lexically_relative(options.targetRoot))) == 0) {
        // Still writing, as far as the steps a page shows go: a write,
        // and one that only some restores make.
        report(RestoreProgress::Phase::Writing);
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
        const auto backupHas = [&](const std::string &name, std::uint64_t size) {
            const auto picture = pictures.find(lowered(name));
            return picture != pictures.end() && picture->second == size;
        };
        const engine::LabelProofArtwork proof = engine::makeArtworkLinksLabelProof(
            seabass::pathToUtf8(targetDatabase.parent_path().parent_path()), opened.manifest->stickLabel,
            options.targetLabel, freeBytesAtTarget(), options.freeSpaceMarginBytes, backupHas);
        if (!proof.error.empty()) {
            summary.warnings.push_back("the Engine library's covers still depend on the name "
                                       + opened.manifest->stickLabel + ": " + proof.error);
        } else if (proof.linkedTracks > 0) {
            // The database keeps the backup's mtime, as everything a
            // restore writes does: the stick list calls the copy with the
            // later catalog the newer library, and a few rewritten cover
            // rows must not make the target look newer than its source
            // and offer to copy it back over it.
            for (const PlannedEntry &file : plan.files) {
                if ((options.targetRoot / file.relative).lexically_normal() == targetDatabase.lexically_normal()) {
                    fs::last_write_time(longPathSafe(targetDatabase),
                                        fromUnixSeconds(opened.reader->entries()[file.index].mtimeUnix), ec);
                    ec.clear();
                    break;
                }
            }
            summary.coversCopied = proof.copied;
            summary.coverLinksRenamed = proof.renamed;
            summary.coverLinksUnknown = proof.otherPicture;
            summary.coverLinksLabel = options.targetLabel;
            if (proof.noRoom) {
                summary.warnings.push_back(
                    "not enough room on this drive to copy " + std::to_string(proof.linkedTracks)
                    + " covers (" + std::to_string(proof.bytesNeeded) + " bytes) into the Engine library; their "
                    "links were renamed to " + options.targetLabel + " instead, so a player shows them only while "
                    "the drive keeps that name");
            }
        }
    }
    ec.clear();

    if (targetGone()) {
        return endWithTargetGone();
    }
    if (options.libraryCheck) {
        report(RestoreProgress::Phase::Checking);
        try {
            summary.missingTrackPaths = options.libraryCheck(options.targetRoot);
        } catch (const std::exception &e) {
            summary.warnings.push_back(std::string("the restored database could not be checked: ") + e.what());
        }
    }

    // Never "Restored" about a stick that is not there.
    if (targetGone()) {
        return endWithTargetGone();
    }
    // A restore that put back files the backup only holds part of has
    // not restored the library, whatever the counts say. It is the one
    // thing the page must not report as a clean Restored.
    bool problems = !summary.rejected.empty() || !summary.writeErrors.empty() || !summary.partial.empty()
                    || (summary.missingTrackPaths && !summary.missingTrackPaths->empty()) || !summary.warnings.empty();
    summary.status = problems ? RestoreSummary::Status::RestoredWithProblems : RestoreSummary::Status::Restored;
    return summary;
}

}  // namespace seabass::application
