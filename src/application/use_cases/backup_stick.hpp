// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"

namespace seabass::application
{

// Rich progress for a GUI (byte counts overflow the int-based
// ProgressReporter for real sticks). Optional; the ProgressReporter
// still receives per-phase start/tick/finish for the CLI.
struct BackupProgress
{
    enum class Phase
    {
        Scanning,   // stat-only walk of the stick
        Reading,    // streaming changed/added files
        Database,   // capturing the Engine database set(s)
        Writing,    // manifest + central directory
        Verifying,  // reopen-and-verify
    };
    Phase phase = Phase::Scanning;
    std::size_t filesDone = 0;
    std::size_t filesTotal = 0;
    std::uint64_t bytesDone = 0;
    std::uint64_t bytesTotal = 0;
    std::string currentFile;
};

// Tests: stands in for each short sleep while a run waits to ask again
// which stick is there. Unset in the app.
extern std::function<void()> stickWaitForTesting;
// For tests: called when a preview has opened the archive, before its journal.
extern std::function<void()> archiveOpenedForTesting;

// For tests: called before each file and database is written to the archive.
extern std::function<void()> archiveWriteForTesting;
// For tests: called before every operation on the archive ("archive") or its
// journal ("journal"): open, size, append, readAt, truncate, barrier, and
// "write" for archiveWriteForTesting. Throwing ArchiveIoError fails it.
extern std::function<void(std::string_view file, std::string_view op)> archiveFileOpForTesting;

struct BackupStickOptions
{
    std::filesystem::path stickRoot;
    std::filesystem::path archivePath;  // the journal lives at archivePath + ".journal"
    bool archiveHeldByCaller = false;   // preview(): by a PendingBackup of its own, so not "in use"
    std::string stickIdentifier;
    // StickHardwareInfo::legacyStickIdentifier: an archive recorded under
    // it may be this stick's; the library decides (identifiersDecide).
    std::string legacyStickIdentifier;
    // Whether the stick at stickRoot is still the one stickIdentifier was
    // read from, asked after the walk and again after the reading. A
    // pulled stick can go on listing folders for a moment, and FAT leaves
    // out what it can no longer read without an error. Unset: not asked.
    std::function<bool()> stickStillThere;
    // With that answer "no": whether another stick is certainly there, not
    // one that is gone or cannot be identified. Unset: never.
    std::function<bool()> anotherStickThere;
    // The archive is not the plain "<label>.zip" but "<label> (2).zip" and
    // on, or one found under another name. There, when neither identifiers
    // nor fingerprints can tell, equal identifiers (or none at all) and the
    // same files make it this stick's, or every run would start another.
    bool laterName = false;
    std::string stickLabel;
    // How to read the library's content identity, as
    // domain::LibraryFingerprint::serialize(). Called by the backup ITSELF
    // once every file has been captured, and only for a backup that
    // completed; an empty result keeps the previous backup's.
    //
    // A callback rather than a plain string, and called late rather than
    // supplied early, because the header has to describe the library this
    // archive HOLDS. A caller that reads the catalogs at some earlier
    // moment is describing whatever it saw then, and nothing afterwards
    // ever checks the two against each other. That is not hypothetical:
    // TESTRIG_ABC.zip records 143 tracks in its header while the catalogs
    // stored beside it in the same archive fingerprint as 156, so a stick
    // restored from that archive compares as a DIFFERENT library from the
    // archive it came out of. Both sides say "v1", so nothing notices.
    //
    // Callers must read fresh here. Reading through a cache reintroduces
    // exactly the gap this closes: the cache answers for the catalogs as
    // they were, the archive holds them as they are.
    std::function<std::string()> readLibraryFingerprint;
    // The same, read before anything is written, to decide whose backup the
    // archive is when the identifiers cannot. May answer from what it read
    // earlier in the same run. Unset: readLibraryFingerprint is asked.
    std::function<std::string()> readLibraryIdentity;
    // The stick is mounted read-only, i.e. damaged: the run still reads
    // everything it can, and the archive is marked as an emergency copy.
    bool sourceReadOnly = false;
    // How far into a file the stick will let this run read, per
    // stick-relative path; nullopt (and an unset hook) means "all of
    // it", which is every real backup.
    //
    // This exists because the salvage path cannot otherwise be
    // exercised. A read that stops part-way WITHOUT the file changing is
    // a device refusing, and no test and no rig can arrange one on a
    // healthy filesystem: truncating the file changes its size, which is
    // a different branch and the one that says "changed while it was
    // being read". The rig's own fault injection
    // (tools/rig_file_failure.cpp) can make an OPEN fail, which is a
    // third branch again, and its header explains why even that took a
    // directory to arrange.
    //
    // So: the one thing a damaged stick does that nothing here can
    // imitate is handed in. It is read only by the loop that copies
    // files, and an unset hook costs nothing.
    std::function<std::optional<std::uint64_t>(const std::string &relativePath)> readLimitForTesting;
    // What the person called this backup, stored in the manifest header.
    //
    // Deliberately optional rather than a plain string, because "leave the
    // name alone" and "clear the name" are different instructions and an
    // empty string cannot say both. nullopt keeps whatever the previous
    // generation had, which is what every caller that does not care about
    // names wants; a value replaces it, including an empty one.
    std::optional<std::string> userName;
    CancellationToken cancel = CancellationToken::none();
    // Polled between files/chunks, at most every `probeInterval`: true
    // means Engine DJ / rekordbox appeared and the database must not be
    // read. Empty = never checked.
    std::function<bool()> conflictingProcessProbe;
    std::chrono::milliseconds probeInterval{2500};
    std::function<void(const BackupProgress &)> onProgress;
    std::size_t chunkSize = 1u << 20;
    std::uint64_t freeSpaceMarginBytes = 64u << 20;
};

// Whether a backup recorded with this identifier and label is the stick's:
// true or false only when both have a volume identifier of their own.
// Label and size (fallbackIdentifier) are shared by any two sticks of one
// kind, so they decide nothing: nullopt, and the libraries do (#243).
std::optional<bool> identifiersDecide(const BackupStickOptions &options, const std::string &storedIdentifier,
                                      const std::string &storedLabel);

// What a backup run would do, computed from a stat-only walk -- the
// "since last backup" line in the UI. Reads no file contents, except the
// catalogs when the identifiers do not decide whose backup it is.
struct BackupPreview
{
    bool archiveExists = false;
    std::optional<infrastructure::stick_backup::BackupStatus> previousStatus;
    std::optional<std::int64_t> previousWholeLibraryFrom;  // BackupManifest::wholeLibraryFrom()
    std::vector<std::string> previousLibrariesHeld;        // BackupManifest::librariesHeld()
    std::int64_t previousCreatedAtUnix = 0;
    std::string previousIdentifier;
    std::string previousLabel;
    // The name the existing backup carries, so a page can show it and
    // offer to change it without opening the archive a second time.
    std::string previousUserName;
    // The stick could not be read (`error` says so), so which stick it is
    // is not known either: never an identifierMismatch.
    bool stickNotRead = false;
    bool identifierMismatch = false;  // same archive name, different stick
    std::string anotherSticksMessage;  // with identifierMismatch: what execute() would say

    std::size_t entriesOnStick = 0;
    std::uint64_t stickBytes = 0;
    std::size_t added = 0;
    std::size_t changed = 0;
    std::size_t removed = 0;
    std::size_t unchanged = 0;
    bool databaseChanged = false;
    std::uint64_t bytesToRead = 0;
    std::int64_t uniformShiftSeconds = 0;

    std::uint64_t archiveBytes = 0;
    std::uint64_t deadBytes = 0;
    std::uint64_t freeBytesAtDestination = 0;
    bool enoughFreeSpace = true;

    std::vector<std::string> skipped;
    // Non-empty: this archive is not updated (see archive_refusal.hpp), and
    // the sentence says why. Everything else is filled in all the same.
    std::string updateRefused;
    std::string error;  // non-empty: could not preview (unreadable archive, stick gone, ...)
};

enum class BackupOutcomeStatus
{
    Complete,
    NothingToDo,      // stick matches the archive; nothing written
    Cancelled,        // stopped; `pending` (if set) awaits keep()/discard()
    KeptPartial,      // PendingBackup::keep() committed the partial run, or the stick went during a first backup
    Discarded,        // PendingBackup::discard() rolled it back
    ConflictAborted,  // Engine DJ / rekordbox appeared; files committed, DB set skipped
    DbTooLarge,       // committed without the DB set (>= 1 GiB)
    DbUnstable,       // committed without the DB set (kept changing)
    Failed,
};

class PendingBackup;

// One file the run could not read in full off a damaged stick. What was
// readable is in the archive; this says how much of it that was, and
// why the rest is not there.
struct SalvagedFile
{
    std::string path;                 // stick-relative
    std::uint64_t bytesSalvaged = 0;  // what reached the archive
    std::uint64_t expectedSize = 0;   // what the stick said the file was
    std::string reason;
};

// "Contents/Album and 2 more", for a message about what could not be read;
// empty for no places.
std::string namedPlaces(const std::vector<std::string> &places);

struct BackupStickOutcome
{
    BackupOutcomeStatus status = BackupOutcomeStatus::Failed;
    std::string message;
    // Failed because the archive is, or may be, another stick's. What to do
    // about it differs per caller, so `message` does not say.
    bool anotherSticksBackup = false;
    std::size_t added = 0;
    std::size_t changed = 0;
    std::size_t removed = 0;
    std::size_t carried = 0;
    // Of carried: in the backup, and where the stick could not be read
    // this time, so not known to be deleted.
    std::size_t keptUnseen = 0;
    // Changed files and databases a run that finished could not read: their
    // copies from the last backup stay.
    std::size_t keptOld = 0;
    // There was a backup before this run, and it still holds what it did.
    bool updatedBackup = false;
    // That, or a root that listed only in part, or a folder or entry that
    // could not be looked at.
    bool partOfStickNotRead = false;
    // The folders and entries behind that, stick-relative, for the message.
    std::vector<std::string> placesNotRead;
    // Every one of them is a name this Mac cannot read, on a stick it
    // otherwise read through: another computer can, the stick is not at fault.
    bool onlyNamesNotRead = false;
    // A file could not be read, or changed while it was.
    bool filesNotRead = false;
    // Non-empty: a restore of this stick did not finish, and a database
    // stands without its log, so it was not read (#481). What to do, and
    // what the backup has of it. Also among `warnings`.
    std::string unfinishedRestore;
    // The databases that sentence is about: the ones this backup keeps as
    // its last copy had them, and the ones it has none of.
    std::vector<std::string> unfinishedRestoreKept;
    std::vector<std::string> unfinishedRestoreLeftOut;
    // Off a read-only stick, where nothing can finish that restore: what the
    // backup did with each such database instead, for the headline. Also
    // among `warnings`; `unfinishedRestore` stays empty.
    std::string unfinishedRestoreReadOnly;
    // Something on the stick is not in this backup as it is now: either of
    // those.
    bool notAllRead = false;
    // The stick went while the run read it (pulled, or unmounted): a
    // KeptPartial kept what was copied, a Failed left the backup as it was.
    bool stickGone = false;
    // Writing the archive failed for a reason other than a full disk (a
    // read or write error, a drive gone): a Failed that a pulled drive with
    // the archive on it ends in, though it does not say so itself.
    bool archiveWriteFailed = false;
    std::uint64_t bytesRead = 0;
    std::uint64_t archiveBytes = 0;
    std::uint64_t deadBytes = 0;
    bool databaseCaptured = false;
    std::vector<std::string> warnings;
    // Files kept in part rather than dropped, which only a salvage run
    // (sourceReadOnly) produces. Empty on every healthy-stick backup.
    std::vector<SalvagedFile> salvaged;
    std::unique_ptr<PendingBackup> pending;
};

// The headline of a backup that completed but did not read all of the
// stick: what was not read, what the backup did about it, and what to do.
// Empty when it read everything.
std::string notReadHeadline(const BackupStickOutcome &outcome);

// A cancelled run, frozen in the "orphan bytes + journal" state. Exactly
// one of keep()/discard() must be called; if neither is (the app dies),
// the journal makes the next open discard -- the safe default.
class PendingBackup
{
public:
    ~PendingBackup();
    PendingBackup(const PendingBackup &) = delete;
    PendingBackup &operator=(const PendingBackup &) = delete;

    BackupStickOutcome keep();
    BackupStickOutcome discard();
    bool decided() const;

private:
    friend class BackupStick;
    struct Impl;
    explicit PendingBackup(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m_impl;
};

struct VerifyOutcome
{
    bool ok = false;
    std::string error;  // the archive could not be opened or is structurally broken
    // With `error`: the entries that were read and whose checksum is wrong,
    // or whose record in the archive is. A bad read looks the same. A drive
    // that refuses to read throws ArchiveIoError and names nothing here.
    std::vector<std::string> damagedEntries;
    std::size_t entriesChecked = 0;
    std::uint64_t bytesChecked = 0;
    std::vector<std::string> failures;  // entries whose bytes do not match the manifest
    infrastructure::stick_backup::BackupStatus status = infrastructure::stick_backup::BackupStatus::Complete;
};

class BackupStick
{
public:
    static std::filesystem::path journalPathFor(const std::filesystem::path &archivePath);

    // The user-facing "Verify backup": structure, every entry's CRC and
    // SHA-256 against the manifest. Reads the whole archive; never touches
    // the stick.
    static VerifyOutcome verify(const std::filesystem::path &archivePath,
                                CancellationToken cancel = CancellationToken::none(),
                                const std::function<void(std::uint64_t bytesDone, std::uint64_t bytesTotal)> &onProgress = {});

    // Whether the archive at options.archivePath is this stick's, as
    // execute() decides it. False as well when it cannot be read.
    static bool holdsThisStick(const BackupStickOptions &options);
    static BackupPreview preview(const BackupStickOptions &options,
                                 ProgressReporter &reporter = NullProgressReporter::instance());

    static BackupStickOutcome execute(const BackupStickOptions &options,
                                      ProgressReporter &reporter = NullProgressReporter::instance());

private:
    static BackupStickOutcome executeRun(const BackupStickOptions &options, ProgressReporter &reporter,
                                         const std::shared_ptr<std::atomic<bool>> &archiveIoFailed);
};

}  // namespace seabass::application
