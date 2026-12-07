// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/restore_stick_backup.hpp"

#include "application/prefetch_registry.hpp"

#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/fs_remove.hpp"

#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <string>
#include <fstream>
#include <chrono>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <system_error>

#include "application/path_key.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/stick_catalog_stamps.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/archive_recovery.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/restore_path_sanitizer.hpp"
#include "infrastructure/stick_backup/restored_databases.hpp"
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

constexpr std::string_view TempSuffix = ".seabass-restore-tmp";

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

// A read-only view of an archive's first `length` bytes: the generation an
// unfinished update started from, which is exactly what rolling that update
// back will leave. Lets a preview read it without truncating anything.
class SettledArchiveView final : public ArchiveFile
{
public:
    SettledArchiveView(const ArchiveFile &file, std::uint64_t length) : m_file(file), m_length(length) {}
    std::uint64_t size() const override { return m_length; }
    void readAt(std::uint64_t offset, std::span<std::byte> out) const override
    {
        if (offset > m_length || out.size() > m_length - offset) {
            throw ArchiveIoError("read past the settled end of the backup");
        }
        m_file.readAt(offset, out);
    }
    void append(std::span<const std::byte>) override { throw ArchiveIoError("a settled view of a backup is read-only"); }
    void truncate(std::uint64_t) override { throw ArchiveIoError("a settled view of a backup is read-only"); }
    void barrier() override { throw ArchiveIoError("a settled view of a backup is read-only"); }

private:
    const ArchiveFile &m_file;
    std::uint64_t m_length;
};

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
};

// Whether this restore makes the Engine library's player links
// label-proof after writing it (see the end of execute()): onto a stick,
// labelled or not, whose label is not the backup's.
bool makesCoversLabelProof(const RestoreOptions &options, const BackupManifest &manifest)
{
    const bool targetIsStick = options.targetIsStick || !options.targetLabel.empty();
    return targetIsStick && !infrastructure::engine::sameStickLabel(options.targetLabel, manifest.stickLabel);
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
    const infrastructure::stick_backup::RestoredDatabases restored =
        makesCoversLabelProof(options, manifest)
            ? infrastructure::stick_backup::vouchedRestoredDatabases(targetRoot, options.targetLabel)
            : infrastructure::stick_backup::RestoredDatabases{};
    std::vector<PlannedEntry> databaseFiles;
    std::map<std::string, const ManifestRow *> rowsByPath;
    for (const ManifestRow &row : manifest.rows) {
        rowsByPath.emplace(row.path, &row);
    }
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
                    const auto recorded = restored.find(entry.name);
                    if (!planned.unchanged && live && recorded != restored.end()
                        && infrastructure::stick_backup::holdsBackupDatabase(restored, entry.name, row->second->extra,
                                                                             live->toHex())) {
                        plan.setsAsRestored.insert(entry.name);
                        for (const std::string &file : recorded->second.files) {
                            plan.filesAsRestored.insert(normalizedPathKey(file));
                            for (std::size_t slash = file.rfind('/'); slash != std::string::npos && slash > 0;
                                 slash = file.rfind('/', slash - 1)) {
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
    for (PlannedEntry &member : databaseFiles) {
        if (plan.setsAsRestored.count(member.setMainPath) != 0) {
            member.unchanged = true;
        } else if (!member.unchanged) {
            setsToWrite.insert(member.setMainPath);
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
        if (file.unchanged) {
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
std::vector<std::string> extrasOnTarget(const fs::path &targetRoot, const RestorePlan &plan)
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
            const std::size_t slash = path.rfind('/');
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
// restoring the mtime. Returns an error message or empty.
std::string writeEntry(const Zip64Reader &reader, const PlannedEntry &planned, const ManifestRow *row,
                       const fs::path &destination, std::size_t chunkSize,
                       const std::function<void(std::uint64_t)> &progress, std::set<fs::path> *placedIn)
{
    const CentralEntry &entry = reader.entries()[planned.index];
    if (row == nullptr) {
        return entry.name + " is not described by the backup's manifest; not restored";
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
        fs::last_write_time(longPathSafe(temp), fromUnixSeconds(entry.mtimeUnix), ec);
        fs::rename(longPathSafe(temp), longPathSafe(destination), ec);
        if (ec) {
            fs::remove(longPathSafe(temp), ec);
            return "could not place " + entry.name + ": " + ec.message();
        }
        // Placed by rename, not through writeFileDurablyAtomic(), and with
        // the time the backup recorded: an analysis kept on the computer
        // could not tell it from the file it replaces.
        if (infrastructure::isAnalysisFilePath(pathToUtf8(destination))) {
            infrastructure::noteAnalysisFileWritten(pathToUtf8(destination));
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
        if (summary.coversCopied == 0 && summary.coverLinksLeft == 0) {
            return {};
        }
        // A stick without a label: nothing could be renamed.
        return std::to_string(summary.coversCopied) + " covers copied into the Engine library, "
               + std::to_string(summary.coverLinksLeft) + " left naming another drive.";
    }
    return std::to_string(summary.coversCopied) + " covers copied into the Engine library, "
           + std::to_string(summary.coverLinksRenamed) + " renamed to " + summary.coverLinksLabel + ".";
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

    RestorePlan plan = planRestore(*opened.reader, *opened.manifest, options);
    preview.entries = plan.directories.size() + plan.files.size();
    preview.bytes = plan.totalBytes;
    preview.filesUnchanged = plan.unchanged;
    preview.filesToWrite = plan.files.size() - plan.unchanged;
    preview.bytesToWrite = plan.bytesToWrite;
    preview.rejected = plan.rejected;
    std::error_code ec;
    if (fs::is_directory(options.targetRoot, ec)) {
        preview.extras = extrasOnTarget(options.targetRoot, plan).size();
        preview.targetHasEngineLibrary = fs::exists(engine::engineMainDatabasePath(options.targetRoot), ec);
        preview.freeBytesAtTarget = availableBytes(options.targetRoot);
        preview.enoughFreeSpace = preview.freeBytesAtTarget >= plan.bytesToWrite + options.freeSpaceMarginBytes;
    }
    return preview;
}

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
    // The background prefetches reading the target stop, and nothing is
    // replaced until they have let go of its files (#229): Windows refuses
    // to replace a file that is open. Held to the end of the restore, so
    // none starts on a half restored stick.
    PrefetchRegistry::WaitOptions wait;
    wait.cancel = options.cancel;
    wait.stickIdentity = options.targetIdentity;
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
        summary.message = "cancelled; nothing was changed";
        return summary;
    case PrefetchRegistry::Entered::StickGone:
        summary.message = "the stick was removed, and what came back could not be verified as the same stick; nothing was changed";
        return summary;
    case PrefetchRegistry::Entered::StickElsewhere:
        summary.message = "the stick was removed and came back at another place; nothing was changed";
        return summary;
    case PrefetchRegistry::Entered::LibraryClosed:
        summary.message = "the target folder was closed; nothing was changed";
        return summary;
    case PrefetchRegistry::Entered::Clear:
        break;
    }
    if (reads.stickCameBack()
        && !infrastructure::stickCatalogsChangedSince(catalogsBefore, targetPioneer, targetEngine).empty()) {
        summary.message = "the stick was changed elsewhere while Seabass waited for it to come back; nothing was changed";
        return summary;
    }
    // A backup kept on the target itself was open on the filesystem that
    // went away: nothing more can be read from it.
    if (reads.stickCameBack() && pathIsAtOrUnder(seabass::pathToUtf8(options.archivePath), targetRoot)) {
        summary.message = "the stick was removed while the restore waited, and the backup on it with it; nothing was changed. Start the restore again";
        return summary;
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
    summary.rejected = plan.rejected;
    summary.filesUnchanged = plan.unchanged;
    std::vector<std::string> extras = options.exact ? extrasOnTarget(options.targetRoot, plan) : std::vector<std::string>{};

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

    for (const PlannedEntry &dir : plan.directories) {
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

    // And an exact restore must not then remove the set's other members
    // from the target as extras. The backup may hold only the main file
    // -- a -wal the failing stick would not open is simply not in it --
    // and the target's own -wal or -journal is part of the copy being
    // kept: removed, the kept database loses the commits in it, or is
    // left mid-transaction.
    if (!setsHeldOnTarget.empty()) {
        std::set<std::string> heldKeys;
        for (const std::string &main : setsHeldOnTarget) {
            heldKeys.insert(normalizedPathKey(main));
        }
        extras.erase(std::remove_if(extras.begin(), extras.end(),
                                    [&](const std::string &extra) {
                                        // Stick-relative, forward slashes, UTF-8: split
                                        // as a string, not through fs::path.
                                        const std::size_t slash = extra.rfind('/');
                                        const std::string dir =
                                            slash == std::string::npos ? std::string() : extra.substr(0, slash + 1);
                                        const auto main = engine::dbSetMainFile(
                                            seabass::pathFromUtf8(extra.substr(dir.size())));
                                        if (!main) {
                                            return false;
                                        }
                                        const std::string mainPath = dir + pathToGenericUtf8(*main);
                                        return heldKeys.count(normalizedPathKey(mainPath)) != 0;
                                    }),
                     extras.end());
    }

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
    // Database sets this run did not put on the target whole: a member
    // held back, only partly restored, or not written. What is there is
    // not known to be the backup's, so it is never recorded as such.
    std::set<std::string> setsNotPlaced;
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
        if (options.cancel.cancelled()) {
            reporter.finish();
            flushDirectories();
            summary.status = RestoreSummary::Status::Cancelled;
            summary.message = "cancelled; files already restored are complete, nothing half-written was left behind";
            return summary;
        }
        if (file.unchanged) {
            continue;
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
        std::string error = writeEntry(
            *opened.reader, file, row, destination, options.chunkSize,
            [&](std::uint64_t bytes) {
                progress.bytesDone = bytesBefore + bytes;
                report(RestoreProgress::Phase::Writing);
            },
            &placedIn);
        if (!error.empty()) {
            summary.writeErrors.push_back(error);
            if (file.databaseMember) {
                setsNotPlaced.insert(file.setMainPath);
            }
            progress.bytesDone = bytesBefore;
            // A yanked stick would otherwise produce one error per
            // remaining file: stop at the first error whose target is gone.
            if (!fs::is_directory(options.targetRoot, ec)) {
                ec.clear();
                reporter.finish();
                flushDirectories();
                summary.status = RestoreSummary::Status::Failed;
                summary.driveRemoved = true;
                // Read under the popup's title "The drive was removed", and
                // on its own as the page's status line, so it names the drive.
                summary.message = std::to_string(summary.filesWritten)
                                  + (summary.filesWritten == 1 ? " file was" : " files were")
                                  + " restored before the drive went; "
                                  + (summary.filesWritten == 1 ? "that one is" : "those are")
                                  + " complete. Reconnect it and restore again to continue where this left off.";
                return summary;
            }
        } else {
            ++summary.filesWritten;
            summary.bytesWritten += opened.reader->entries()[file.index].size;
        }
        passFile(file);
    }
    reporter.finish();
    // Before anything below can remove an extra or report a result: the
    // renames above are not durable until their directories are.
    flushDirectories();

    if (options.exact && !extras.empty() && (!summary.writeErrors.empty() || !summary.rejected.empty())) {
        // Removal is only safe once everything the backup holds has arrived.
        // An extra can be the stick's own copy of a file whose backup copy
        // just failed to write -- under a spelling of its name nothing here
        // recognises -- and removing it would leave the stick with neither.
        summary.warnings.push_back(std::to_string(extras.size())
                                   + " file(s) or folder(s) not in the backup were left in place, because not "
                                     "everything in the backup could be restored");
    } else if (options.exact && !extras.empty()) {
        report(RestoreProgress::Phase::Removing);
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
            std::string failure;
            if (infrastructure::removeEntry(target, failure)) {
                ++summary.extrasRemoved;
            } else {
                summary.warnings.push_back(extra + ": could not remove: " + failure);
            }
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
    std::vector<std::string> coverFiles;  // stick-relative, what the covers copied below are kept in
    bool coverStepFailed = false;
    if (makesCoversLabelProof(options, *opened.manifest) && fs::is_regular_file(longPathSafe(targetDatabase), ec)) {
        // Still writing, as far as the steps a page shows go: a write,
        // and one that only some restores make.
        report(RestoreProgress::Phase::Writing);
        const engine::LabelProofArtwork proof = engine::makeArtworkLinksLabelProof(
            seabass::pathToUtf8(targetDatabase.parent_path().parent_path()), options.targetLabel,
            freeBytesAtTarget(), options.freeSpaceMarginBytes);
        if (!proof.error.empty()) {
            // Not recorded below: the next run writes the database again
            // and tries again, rather than taking this for its result.
            coverStepFailed = true;
            summary.warnings.push_back("the Engine library's covers still depend on another drive's name: "
                                       + proof.error);
        } else if (proof.linkedTracks > 0) {
            // The database keeps the backup's mtime, as everything a
            // restore writes does: the stick list calls the copy with the
            // later catalog the newer library, and a few rewritten cover
            // rows must not make the target look newer than its source
            // and offer to copy it back over it.
            if (engineMain != nullptr) {
                fs::last_write_time(longPathSafe(targetDatabase),
                                    fromUnixSeconds(opened.reader->entries()[engineMain->index].mtimeUnix), ec);
                ec.clear();
            }
            for (const std::string &file : proof.artworkFiles) {
                coverFiles.push_back(
                    seabass::pathToGenericUtf8(seabass::pathFromUtf8(file).lexically_relative(options.targetRoot)));
            }
            summary.coversCopied = proof.copied;
            summary.coverLinksRenamed = proof.renamed;
            summary.coverLinksLeft = proof.left;
            summary.coverLinksLabel = options.targetLabel;
            if (proof.noRoom && options.targetLabel.empty()) {
                summary.warnings.push_back(
                    "not enough room on this drive to copy " + std::to_string(proof.linkedTracks)
                    + " covers (" + std::to_string(proof.bytesNeeded) + " bytes) into the Engine library, and the "
                    "drive has no name their links could be renamed to: a player will not show them");
            } else if (proof.noRoom) {
                summary.warnings.push_back(
                    "not enough room on this drive to copy " + std::to_string(proof.linkedTracks)
                    + " covers (" + std::to_string(proof.bytesNeeded) + " bytes) into the Engine library; their "
                    "links were renamed to " + options.targetLabel + " instead, so a player shows them only while "
                    "the drive keeps that name");
            } else if (proof.left > 0) {
                summary.warnings.push_back(
                    std::to_string(proof.left) + " covers could not be copied into the Engine library and still "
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
    {
        // Validated as it is read (restored_databases.cpp): every string in
        // it is UTF-8 and every file a plain path under the library's
        // Artwork folder, so nothing below can throw on one.
        const infrastructure::stick_backup::RestoredDatabases before =
            infrastructure::stick_backup::readRestoredDatabases(options.targetRoot);
        const fs::path recordFile =
            options.targetRoot / seabass::pathFromUtf8(std::string(infrastructure::stick_backup::RestoredDatabasesPath));
        const bool recordFileThere = fs::exists(longPathSafe(recordFile), ec);
        ec.clear();
        infrastructure::stick_backup::RestoredDatabases record;
        if (engineMain != nullptr && setsNotPlaced.count(engineMain->setMainPath) == 0 && !coverStepFailed) {
            const auto row = rowsByPath.find(engineMain->name);
            const std::optional<DbSetFingerprint> live = fingerprintDbSet(targetDatabase);
            const std::optional<infrastructure::hashing::Sha256Digest> content =
                infrastructure::stick_backup::hashDbSet(targetDatabase);
            if (row != rowsByPath.end() && !row->second->extra.empty() && live && content
                && live->toHex() != row->second->extra) {
                infrastructure::stick_backup::RestoredDatabase &restored = record[engineMain->name];
                restored.archiveFingerprint = row->second->extra;
                restored.writtenFingerprint = live->toHex();
                restored.contentHash = infrastructure::hashing::toHex(*content);
                restored.targetLabel = options.targetLabel;
                // The covers an earlier run copied, when this run found the
                // database as that run left it and so copied none itself.
                const auto earlier = before.find(engineMain->name);
                if (plan.setsAsRestored.count(engineMain->name) != 0 && earlier != before.end()) {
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
        if (rewrite && !infrastructure::stick_backup::writeRestoredDatabases(options.targetRoot, record)) {
            summary.warnings.push_back(
                "could not note on this drive what the restore wrote into its Engine library, so it may read as "
                "behind its backup and be offered the same update again");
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
    }

    if (options.libraryCheck) {
        report(RestoreProgress::Phase::Checking);
        try {
            summary.missingTrackPaths = options.libraryCheck(options.targetRoot);
        } catch (const std::exception &e) {
            summary.warnings.push_back(std::string("the restored database could not be checked: ") + e.what());
        }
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
