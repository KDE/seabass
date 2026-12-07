// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "infrastructure/stick_backup/archive_file.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"

namespace seabass::infrastructure::stick_backup
{

// The parts of a SQLite database's 100-byte header that say how much of
// the file is free space: the page size (bytes 16-17, big-endian, where
// the value 1 means 65536) and the freelist page count (bytes 36-39,
// big-endian). Their product is what VACUUM reclaims; the header alone
// answers it, so measuring a backup needs no page reads.
struct SqliteHeaderStats
{
    bool isSqlite = false;
    std::uint64_t pageSize = 0;
    std::uint32_t freelistPages = 0;
    std::uint64_t freeBytes = 0;  // freelistPages * pageSize
};

// `header` is the first bytes of a file; fewer than 100 bytes, or anything
// without the "SQLite format 3\0" magic (an encrypted database, a track),
// yields isSqlite=false.
SqliteHeaderStats sqliteHeaderStats(std::span<const std::byte> header);

struct VacuumSpaceReport
{
    std::uint64_t archiveBytes = 0;
    std::uint64_t deadBytes = 0;        // zip dead space, reclaimed by the same rewrite
    std::uint64_t sqliteFreeBytes = 0;  // freelist pages across every database in the archive
    std::uint64_t reclaimableBytes = 0; // deadBytes + sqliteFreeBytes
    bool suggested = false;             // reclaimableBytes > 0: vacuuming gains something
    // Archive entry name -> free bytes, one per database with free pages.
    std::vector<std::pair<std::string, std::uint64_t>> databases;
};

// Reads one 100-byte header per `.db` entry and no entry data, so it is
// cheap enough to run on every backup while listing a folder. A database
// set with any member row marked salvaged (read short off a damaged
// stick: the main file, its -wal or its -journal) is skipped, exactly as
// vacuumArchive() skips it: counting its free pages
// would promise a gain the vacuum never makes.
VacuumSpaceReport vacuumableSpace(const Zip64Reader &reader, const BackupManifest &manifest);

struct VacuumResult
{
    std::uint64_t bytesBefore = 0;
    std::uint64_t bytesAfter = 0;
    std::size_t entries = 0;  // excluding the manifest
    std::size_t databasesVacuumed = 0;
    std::uint64_t sqliteBytesReclaimed = 0;
    bool cancelled = false;
};

// Rewrites `source` into `destination` (a fresh, empty ArchiveFile) the
// way compaction does -- every entry verified and copied, the manifest
// written last -- except that each SQLite database main file is unpacked
// to `workDir` together with any `-wal` / `-journal` sidecar entries the
// archive holds, compacted with SQLite's VACUUM INTO, and stored
// compacted. The vacuumed main file is self-contained, so the sidecar
// entries are dropped and their manifest rows with them; every other
// entry comes through byte-identical. A database whose row is marked
// salvaged (read short off a damaged stick) is copied as it stands, not
// vacuumed: its content is already not whole. The same holds for a set
// with any salvaged member (a -wal or -journal read short): folding it in
// would drop the salvage marker the restore relies on. So is a database with no
// free pages and no sidecar entry: VACUUM would gain nothing, and its row
// (an earlier vacuum's stick-side stat included) stays as it is. A WAL
// database is stored in WAL mode again after VACUUM INTO. Every member of
// a vacuumed set is checked against its central directory record and its
// manifest SHA-256 while it is unpacked, the packed bytes must match the
// size and SHA-256 of the file that was verified, and each set's working
// folder is removed as soon as its entry is packed, so `workDir` never
// holds more than one unpacked set and its output. The touched manifest rows
// are updated to the new size, crc32 and sha256, and record the stick-side
// size and mtime (`stickSize`, `stickMtimeUnix`) they had when captured;
// the row's database fingerprint (`extra`) is kept as the stick-side
// value too, because VACUUM preserves the content, and the next
// incremental backup should still see the library as unchanged. Throws
// ArchiveFormatError on the first entry that fails verification -- the
// source bytes against the manifest, or the vacuumed copy against SQLite
// itself; the destination is then garbage and the caller discards it, and
// the old archive is left alone. Never touches the stick. `progress`
// receives bytes copied so far.
VacuumResult vacuumArchive(const Zip64Reader &source, const BackupManifest &manifest, ArchiveFile &destination,
                           const std::filesystem::path &workDir,
                           application::CancellationToken cancel = application::CancellationToken::none(),
                           const std::function<void(std::uint64_t, std::uint64_t)> &progress = {});

// Test hook: called with the VACUUM INTO output's path right after the
// vacuum and before the output is verified. A test corrupts the file
// there to prove a broken vacuumed copy never replaces the archive.
inline std::function<void(const std::filesystem::path &)> vacuumOutputHookForTesting;

// Test hook: called with the vacuumed file's path after it was verified
// and hashed, right before it is packed. A test changes the file there to
// prove that bytes other than the verified ones are never packed.
inline std::function<void(const std::filesystem::path &)> vacuumBeforePackHookForTesting;

// Test hook: called with the unpacked main file's path right after the
// connection that vacuumed it closed. A test checks the file is still the
// archive's bytes: the source is read, never written.
inline std::function<void(const std::filesystem::path &)> vacuumSourceClosedHookForTesting;

// Test hooks: called with the vacuumed copy's path as its verification
// starts (its connection open and interruptible), and once its integrity
// check has answered. A test cancels in the first and checks the second
// is never reached: the check itself stops.
inline std::function<void(const std::filesystem::path &)> vacuumVerifyHookForTesting;
inline std::function<void(const std::filesystem::path &)> vacuumIntegrityCheckedHookForTesting;

}  // namespace seabass::infrastructure::stick_backup
