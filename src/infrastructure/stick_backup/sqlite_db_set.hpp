// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"

struct sqlite3;

namespace seabass::infrastructure::stick_backup
{

// Cheap "did this database move" fingerprint, read from ~100 bytes of
// headers, no page reads: the SQLite header's change counter (bytes
// 24-27, bumped on every commit in rollback-journal mode), the schema
// cookie, the main file size, and the WAL's size and salts (the WAL grows
// on every commit in WAL mode and its salts change on every reset --
// together they move whenever a transaction landed, even when the FAT
// mtime, at 2 s resolution, did not).
//
// Likely, not certain: a WAL commit that was checkpointed and its WAL
// removed, into a main file of the same page count, by a writer that
// does not bump the change counter in WAL mode, leaves every field as it
// was. Where "unchanged" must be known, hash the set (hashDbSet).
struct DbSetFingerprint
{
    std::uint32_t changeCounter = 0;
    std::uint32_t schemaCookie = 0;
    std::uint64_t mainSize = 0;
    bool hasWal = false;
    std::uint64_t walSize = 0;
    std::uint32_t walSalt1 = 0;
    std::uint32_t walSalt2 = 0;
    bool hasJournal = false;
    std::uint64_t journalSize = 0;

    std::string toHex() const;
    bool operator==(const DbSetFingerprint &) const = default;
};

// The main file plus whichever of `-wal` / `-journal` currently exist.
//
// `presenceKnown`, when given, is set false if a sidecar's presence
// could not be determined -- a stat that failed for any reason other
// than "not there". That is not the same as the sidecar being absent,
// and the difference decides whether a database can be captured at all:
// a set enumerated without its WAL is captured as a main file alone,
// fingerprinted as hasWal=false, and agrees with itself on the second
// pass, while the tree walk may have copied that WAL separately. What
// comes back from such a restore is a database and a WAL whose salts do
// not match.
std::vector<std::filesystem::path> dbSetMembers(const std::filesystem::path &mainDb,
                                                bool *presenceKnown = nullptr);

// True for a SQLite database (a whole header, the right magic) one of
// whose sidecars answers "access denied" and neither of whose sidecars
// fails any other way. On Windows that is a journal a commit has
// deleted while somebody else still has it open: a database being
// written, for which fingerprintDbSet() has nothing to give. False for
// every other reason it has nothing to give.
bool dbSetSidecarRefused(const std::filesystem::path &mainDb);

// Whether a -wal or -journal is at `log`, or its absence could not be made
// sure of.
bool databaseLogMayBeThere(const std::filesystem::path &log);

// nullopt when `mainDb` is not a SQLite file (wrong magic, or shorter
// than its header) or cannot be read or measured -- callers then treat
// it as an ordinary file. Also nullopt for a database whose -wal or
// -journal could not be looked at: ask dbSetSidecarRefused() before
// calling such a file ordinary.
std::optional<DbSetFingerprint> fingerprintDbSet(const std::filesystem::path &mainDb);

// A SHA-256 over the whole set as it is on disk: each member's name
// suffix ("", "-wal", "-journal") and its bytes' own SHA-256, in
// dbSetMembers() order. Reads every byte, so it is the test of last
// resort behind fingerprintDbSet(), for when "unchanged" has to be known
// rather than likely. nullopt when the set's members cannot be told or a
// member cannot be read to its end. Read once: beside a program that writes,
// the hash can be of a -wal or -journal that never was, one half old and one
// new (#515). It equals no hash of a whole set, so compare it with one, and
// take a difference for a changed set.
std::optional<hashing::Sha256Digest> hashDbSet(const std::filesystem::path &mainDb);

// hashDbSet() of a set whose members' own SHA-256 are known already, as a
// backup's manifest knows them: suffix and hash, in dbSetMembers() order.
hashing::Sha256Digest hashOfDbSet(const std::vector<std::pair<std::string, hashing::Sha256Digest>> &members);

// What a database set holds, member by member: the main file, and each log
// that is there with something in it (an empty one has nothing to play).
struct DbSetContents
{
    hashing::Sha256Digest main{};
    std::optional<hashing::Sha256Digest> wal;
    std::optional<hashing::Sha256Digest> journal;
    bool operator==(const DbSetContents &) const = default;
};

// The set's contents as they are on disk now, every byte read; nullopt when
// a member cannot be told or read to its end. Read once, as hashDbSet() is.
// `openedHere`, a connection of
// this process to that database, is what the main file is then read
// through: closing any other handle on it would drop the locks the
// connection holds (POSIX drops a process's locks on a file with the first
// handle it closes), so another program could write under them.
std::optional<DbSetContents> readDbSetContents(const std::filesystem::path &mainDb, sqlite3 *openedHere = nullptr);

// SQLite's byte-range locks sit at offset 0x40000000; on Windows a raw
// read of that page fails while a connection holds a lock. Rather than
// reason about it, databases at or beyond that size are refused (see
// docs/stick-backup-plan.md).
constexpr std::uint64_t MaxCapturableDbBytes = std::uint64_t{1} << 30;

struct DbSetCapture
{
    enum class Status
    {
        Captured,
        TooLarge,   // a member is >= MaxCapturableDbBytes; nothing was read
        Unstable,   // still changing after every retry; nothing is listed
        // The main file vanished or a member could not be read. Not a
        // -wal or -journal that vanished: that is a commit, and the set
        // is read again.
        ReadError,
        // Salvage runs only. The set could not be read consistently and
        // the last attempt was KEPT rather than thrown away: the entries
        // are listed and the caller should store them, knowing they may
        // not agree with one another.
        //
        // Off a read-only stick "still changing" cannot mean a writer --
        // the kernel has already refused writes -- so it means the
        // device is handing back different bytes on different reads.
        // Retrying will not fix that, and an Engine or rekordbox
        // database that is probably readable beats none at all: it is
        // the cues, the playlists and the edits, which is most of what
        // anyone wants the stick back for.
        //
        // Also a set with a member the stick stopped giving part-way:
        // that member is kept in part and marked in
        // memberSalvagedFromSizes.
        Salvaged,
    };
    Status status = Status::Captured;
    std::vector<ArchiveUpdater::AppendedEntry> entries;  // one per member, in dbSetMembers() order
    std::vector<std::string> memberRelativePaths;
    std::vector<std::int64_t> memberMtimes;
    // Salvaged only: the size a member had on the stick when the archive
    // holds less of it, because the device stopped part-way. Zero for a
    // member that is here whole, which is every member of every other
    // status. Becomes ManifestRow::salvagedFromSize.
    std::vector<std::uint64_t> memberSalvagedFromSizes;
    DbSetFingerprint fingerprint;  // as of the successful pass
    std::uint64_t bytesRead = 0;
    std::string detail;
};

// Byte-exact copy of the whole set with hash-before/after: every member
// is streamed into the archive (hash in flight), then re-hashed on the
// stick; any difference means something wrote during the window, the
// appended entries are forgotten (dead space) and the set is tried again,
// up to `retries` times. Members must be read as one set -- committed
// transactions may sit in the WAL, a leftover journal means the main file
// is mid-transaction -- so a mismatch on any member restarts all of them.
// `salvage`: the stick is already damaged (BackupStickOptions::
// sourceReadOnly), so a set that will not read cleanly is kept as it
// came rather than refused. Never pass true for a healthy stick: there,
// an inconsistent set means something IS writing it, and half a
// transaction is a database that will not open.
//
// `readLimitForTesting`: BackupStickOptions::readLimitForTesting, for the
// members of a set -- a device that stops giving bytes at that offset,
// which no test can arrange otherwise. Unset in every real run.
DbSetCapture captureDbSet(const std::filesystem::path &stickRoot, const std::string &relativeMainDb, ArchiveUpdater &updater,
                          int retries = 3, const std::function<void(std::uint64_t)> &progress = {},
                          bool salvage = false,
                          const std::function<std::optional<std::uint64_t>(const std::string &relativePath)>
                              &readLimitForTesting = {});

}  // namespace seabass::infrastructure::stick_backup
