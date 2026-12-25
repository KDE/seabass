// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <atomic>
#include <cstdint>
#include <string>

namespace seabass::infrastructure
{

// How many times the expensive-per-item operations actually happened.
//
// Every performance problem this project has found in its own write paths
// had the same shape: something that should happen once per save happening
// once per item instead. Wall-clock cannot catch that in a test, because
// timing is a property of the medium -- the same Engine write costs 151 ms
// on a USB stick and 0.8 ms on a ramdisk (docs/write-path-performance.md).
// A count is the same number on every machine, on every platform, in a
// fraction of a second.
//
// So these are the portable half of performance testing: a test drives a
// realistic batch of work and asserts how many database opens and file
// parses it took. Cheap enough to leave compiled in always (four relaxed
// atomic increments on paths that are already doing disk I/O), which
// matters because a counter behind a build flag is a counter nobody reads.
struct WorkCountersSnapshot
{
    std::uint64_t engineDatabaseOpens = 0;
    std::uint64_t encryptedDatabaseOpens = 0;
    std::uint64_t encryptedKeyDerivations = 0;
    std::uint64_t trackDatabaseParses = 0;
    std::uint64_t durableFileWrites = 0;
    std::uint64_t directorySyncs = 0;
    std::uint64_t pdbWriterOpens = 0;
    std::uint64_t pdbWriterCommits = 0;
    std::uint64_t backupManifestWrites = 0;
    std::uint64_t failedDeferredCloses = 0;
    std::uint64_t sqliteSyncs = 0;
    std::uint64_t filesystemFlushes = 0;
    std::uint64_t fileFlushes = 0;
    std::uint64_t analysisFileReads = 0;

    std::string describe() const;
};

class WorkCounters
{
public:
    static WorkCounters &instance();

    // Opening an Engine library: a full SQLite open plus schema
    // detection, ~151 ms per call against a stick.
    void noteEngineDatabaseOpen() { m_engineDatabaseOpens.fetch_add(1, std::memory_order_relaxed); }
    // Opening a SQLCipher database. Cheap since its key is handed over
    // ready made (onelibrary::oneLibraryKeyPragma()): what is left is the
    // open itself and the page reads. A save opens exportLibrary.db twice
    // on purpose, one connection to write and one to read every write
    // back (#161), and neither derives the key again.
    void noteEncryptedDatabaseOpen() { m_encryptedDatabaseOpens.fetch_add(1, std::memory_order_relaxed); }
    // Deriving a SQLCipher key from the passphrase and a database's salt:
    // 256,000 rounds of PBKDF2-HMAC-SHA512, ~115 ms of CPU that no faster
    // medium helps with. Once per database for the life of the process; a
    // second one for the same salt is the regression to look for.
    void noteEncryptedKeyDerivation() { m_encryptedKeyDerivations.fetch_add(1, std::memory_order_relaxed); }
    // Parsing export.pdb end to end, ~8 ms, historically done twice per
    // item where one pass per save indexes every track in 0.03 s.
    void noteTrackDatabaseParse() { m_trackDatabaseParses.fetch_add(1, std::memory_order_relaxed); }
    // A whole-file durable replacement: write, flush, rename, flush.
    void noteDurableFileWrite() { m_durableFileWrites.fetch_add(1, std::memory_order_relaxed); }
    // A directory flushed so the renames in it survive a pull: the last
    // step of most durable writes, one more fsync on the stick each.
    // Counted on Windows too, where the flush itself is not needed, so a
    // test pins the same number on every platform.
    void noteDirectorySync() { m_directorySyncs.fetch_add(1, std::memory_order_relaxed); }
    // export.pdb or exportExt.pdb read whole into a PdbRowWriter, and one
    // written back whole by its commit(): once each per save, however
    // many tracks the save imports.
    void notePdbWriterOpen() { m_pdbWriterOpens.fetch_add(1, std::memory_order_relaxed); }
    void notePdbWriterCommit() { m_pdbWriterCommits.fetch_add(1, std::memory_order_relaxed); }
    // A backup record's manifest written on the stick: a durable whole-file
    // replacement of its own (temp, flush, rename, folder flush), and on a
    // FAT32 stick mounted with `flush` a tenth of a second of waiting at
    // its close. Once per record and once per call that adds to it, so a
    // save that notes created files one by one pays it per file.
    void noteBackupManifestWrite() { m_backupManifestWrites.fetch_add(1, std::memory_order_relaxed); }
    // A close handed to the pool behind closeLater() that failed. The
    // file was flushed and checked before, so its bytes are not in doubt,
    // but a close that fails is never passed over in silence either: the
    // pool says so on stderr and counts it here.
    void noteFailedDeferredClose() { m_failedDeferredCloses.fetch_add(1, std::memory_order_relaxed); }
    // A flush SQLite asked for and got: a commit, a journal, a folder. Only
    // counted once the scratch database VFS is installed
    // (installScratchDatabaseVfs()), which every scratch copy does; a flush
    // it leaves out for a scratch copy is not one.
    void noteSqliteSync() { m_sqliteSyncs.fetch_add(1, std::memory_order_relaxed); }
    // A whole filesystem flushed (flushFilesystemOfChecked()): once for a
    // batch of files written without a flush apiece, never once per file.
    void noteFilesystemFlush() { m_filesystemFlushes.fetch_add(1, std::memory_order_relaxed); }
    // A file of a DeferredDurableWrites batch flushed on its own: the one
    // per filesystem that takes the device's write cache with it, or each
    // file where the filesystem could not be flushed as a whole.
    void noteFileFlush() { m_fileFlushes.fetch_add(1, std::memory_order_relaxed); }

    // An analysis file read whole by rekordbox::AnlzFile::readRaw(), ~170 KB
    // for an .EXT.
    void noteAnalysisFileRead() { m_analysisFileReads.fetch_add(1, std::memory_order_relaxed); }

    WorkCountersSnapshot snapshot() const;
    void reset();

private:
    std::atomic<std::uint64_t> m_engineDatabaseOpens{0};
    std::atomic<std::uint64_t> m_encryptedDatabaseOpens{0};
    std::atomic<std::uint64_t> m_encryptedKeyDerivations{0};
    std::atomic<std::uint64_t> m_trackDatabaseParses{0};
    std::atomic<std::uint64_t> m_durableFileWrites{0};
    std::atomic<std::uint64_t> m_directorySyncs{0};
    std::atomic<std::uint64_t> m_pdbWriterOpens{0};
    std::atomic<std::uint64_t> m_pdbWriterCommits{0};
    std::atomic<std::uint64_t> m_backupManifestWrites{0};
    std::atomic<std::uint64_t> m_failedDeferredCloses{0};
    std::atomic<std::uint64_t> m_sqliteSyncs{0};
    std::atomic<std::uint64_t> m_filesystemFlushes{0};
    std::atomic<std::uint64_t> m_fileFlushes{0};
    std::atomic<std::uint64_t> m_analysisFileReads{0};
};

}  // namespace seabass::infrastructure
