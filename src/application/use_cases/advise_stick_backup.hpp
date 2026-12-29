// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "application/use_cases/restore_stick_backup.hpp"
#include "domain/library_fingerprint.hpp"
#include "infrastructure/stick_backup/restored_databases.hpp"

namespace seabass::application
{

// What the stick list knows about one mounted stick, every backup in the
// backup folder, and every *other* mounted stick that carries a library.
// Pure input: the GUI gathers it on a worker thread.
struct StickBackupAdviceInput
{
    // Another mounted stick with a library on it: a candidate to copy
    // from (onto an empty stick) or to update this stick from.
    struct PeerStick
    {
        std::string mountPoint;  // identity, handed back in the advice
        std::string label;
        std::string stickIdentifier;
        std::optional<domain::LibraryFingerprint> fingerprint;
        std::map<std::string, std::string> databaseFingerprints;  // same keys as liveDatabaseFingerprints
        infrastructure::stick_backup::RestoredDatabases restoredDatabases;  // as for the stick itself
        std::int64_t catalogModifiedAtUnix = 0;  // 0: unknown
        std::uint64_t usedBytes = 0;             // 0: unknown
    };

    bool hasLibrary = false;
    std::string stickIdentifier;  // infrastructure::system::StickHardwareInfo::stickIdentifier
    // StickHardwareInfo::legacyStickIdentifier; a backup under it is this stick's, unless it is only the
    // label-and-size identifier (isFallbackStickIdentifier), which a look-alike stick has too (#294).
    std::string legacyStickIdentifier;
    std::string stickLabel;
    std::optional<domain::LibraryFingerprint> liveFingerprint;  // nullopt: no library, or unreadable
    // Archive-relative main-database path -> the DbSetFingerprint hex the
    // stick has right now (absent when that database is not on the stick).
    std::map<std::string, std::string> liveDatabaseFingerprints;
    // What the last restore or clone onto this stick wrote, where that is
    // not the backup's database byte for byte (a clone onto a stick with
    // another label copies the covers into the Engine library after it).
    // A database whose fingerprint is the one recorded holds the backup's.
    infrastructure::stick_backup::RestoredDatabases restoredDatabases;
    // When the catalog was last written: the newest mtime among the
    // library databases (export.pdb, m.db and its WAL, hm.db). The only
    // signal that orders two copies of the same library; fingerprints
    // say "same" or "different", never "newer". 0: unknown, also where a
    // player without a clock wrote it (stick_backup::libraryChangedAt()).
    std::int64_t catalogModifiedAtUnix = 0;
    std::uint64_t usedBytes = 0;  // of the whole volume; 0: unknown
    std::uint64_t freeBytes = 0;  // available; 0: unknown
    std::vector<StickBackupDescription> backups;  // unreadable ones (error set) are ignored
    std::vector<PeerStick> peers;
};

// Which backup this stick relates to, and what to offer for it. Decided
// by the library's content fingerprint first, the stick's hardware
// identifier when there is no fingerprint to go on (an older backup, an
// empty stick), then the label, then plain recency. Independently, which
// other copy of the library (a peer stick or the disk backup) this stick
// could be created from or brought up to date from.
struct StickBackupAdvice
{
    enum class State
    {
        NoBackups,         // the folder has no readable backup at all
        Restore,           // no library on the stick: offer to restore `backupPath`
        BackUpNew,         // a library, but no backup of it: offer a fresh backup
        Current,           // `backupPath` holds this library as it is now
        Outdated,          // `backupPath` holds this library, but the stick has changed since: offer to update the backup
        BehindBackup,      // `backupPath` holds a newer copy of this library than the stick: offer to update the stick
        DifferentLibrary,  // `backupPath` was taken from this stick, but holds a different library
    };
    enum class MatchedBy
    {
        None,
        Fingerprint,
        Identifier,
        Label,
        Newest,
    };

    // A copy of a library somewhere else: another mounted stick, or a
    // backup on disk.
    struct SourceRef
    {
        enum class Kind
        {
            None,
            DiskBackup,
            Stick,
        };
        Kind kind = Kind::None;
        std::string label;
        std::string mountPoint;           // Stick only
        std::filesystem::path backupPath;  // DiskBackup only
        std::int64_t modifiedAtUnix = 0;   // the copy's catalog mtime, or the backup's creation time
        bool enoughSpace = true;           // this stick can hold that copy (best effort; false only when known not to)
        std::uint64_t usedBytes = 0;       // Stick only: what the copy takes on its stick; 0: unknown
        std::string detail;                // one sentence for the stick list
    };

    State state = State::NoBackups;
    MatchedBy matchedBy = MatchedBy::None;
    std::filesystem::path backupPath;
    std::string backupLabel;
    std::int64_t backupCreatedAtUnix = 0;
    bool backupLacksCatalog = false;  // StickBackupDescription::lacksCatalog
    double trackOverlap = -1.0;  // from the fingerprint comparison, -1 when none was possible
    double cueOverlap = -1.0;
    std::string detail;  // one sentence for the stick list
    // Outdated, and not known whether the stick or the backup has the newer
    // library: an update of the backup may lose it, so none is urged.
    bool newerUnknown = false;

    // No library on this stick, and a peer stick has one: the newest peer
    // library, to create a backup stick from.
    SourceRef cloneSource;
    // Every peer stick with a library, newest first (cloneSource is the
    // first), each with its own room check: with two or more the stick
    // list asks which to copy, instead of deciding by age alone (Sebastian
    // 2026-10-17, with WHALESHARK3 and TESTSHARK both plugged in).
    std::vector<SourceRef> cloneSources;
    // A library on this stick, and a newer copy of the same library exists
    // (a peer stick, or the disk backup): the newest one, to update this
    // stick from. A stick that is itself the newest copy gets none.
    SourceRef updateSource;
    // Both this stick and the update source changed since they last
    // matched the disk backup (the only common ancestor there is): an
    // update would discard this stick's own changes.
    bool diverged = false;
};

StickBackupAdvice adviseStickBackup(const StickBackupAdviceInput &input);

// The stick's side of the exact "changed since" test, read off the stick
// at `stickRoot`: the DbSetFingerprint of every database `backups`
// captured, plus the stick's own Engine database when it has a library
// (so two sticks compare with each other when no backup captured
// either), and the record of what the last restore wrote there, as far
// as it vouches for the stick under `stickLabel`, its label now
// (vouchedRestoredDatabases: the test the restore planner goes by too).
// What the stick list and the rig tools fill StickBackupAdviceInput's
// liveDatabaseFingerprints and restoredDatabases (and a peer's) with.
// Hashes the Engine database when the record's fingerprint still matches:
// on a worker, never on the GUI thread.
struct StickDatabaseState
{
    std::map<std::string, std::string> fingerprints;
    infrastructure::stick_backup::RestoredDatabases restoredDatabases;
};
StickDatabaseState readStickDatabaseState(const std::filesystem::path &stickRoot,
                                          const std::vector<StickBackupDescription> &backups, bool hasLibrary,
                                          const std::string &stickLabel);

std::string_view toString(StickBackupAdvice::State state);
std::string_view toString(StickBackupAdvice::MatchedBy matchedBy);
std::string_view toString(StickBackupAdvice::SourceRef::Kind kind);

}  // namespace seabass::application
