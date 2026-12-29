// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"

namespace seabass::application
{

struct RestoreProgress
{
    enum class Phase
    {
        Analyzing,
        Writing,
        Removing,  // exact mode: files not in the backup
        Checking,  // opening the restored database
    };
    Phase phase = Phase::Analyzing;
    // Against the whole backup, not against what is left to write: a
    // restore run again onto a drive that already holds part of the
    // backup starts its bar where the last run got to, not at zero.
    // filesDone/bytesDone start at the *AlreadyPresent figures below and
    // advance past every file this run deals with (written, failed, or
    // deliberately left alone), so they reach the totals.
    std::size_t filesDone = 0;
    std::size_t filesTotal = 0;
    std::uint64_t bytesDone = 0;
    std::uint64_t bytesTotal = 0;
    // The part of the totals that was already on the target, unchanged,
    // when this run started. A rate or an ETA is about the work this run
    // does, so it measures from here: counted as transferred, these bytes
    // would make the first second of a resumed restore look like
    // gigabytes a second.
    std::size_t filesAlreadyPresent = 0;
    std::uint64_t bytesAlreadyPresent = 0;
    std::string currentFile;
};

// Runs after the files are in place and reports every track the restored
// Engine database references that does not exist -- the domain-level
// "did it work". Injected because the concrete implementation lives with
// the Engine reader (libdjinterop); see infrastructure/engine/
// engine_restore_check.hpp. Returns nullopt when there is no database to
// open.
using RestoredLibraryCheck = std::function<std::optional<std::vector<std::string>>(const std::filesystem::path &targetRoot)>;

// What on a target is not in the backup, as a look at it found it: every
// path (stick-relative, files and folders), and the size and time of each
// file. A preview's is what the person is shown the number of (#631).
struct RestoreExtras
{
    struct Stamp
    {
        std::uint64_t size = 0;
        std::int64_t mtimeUnix = 0;
        bool operator==(const Stamp &) const = default;
    };
    std::set<std::string> paths;
    std::map<std::string, Stamp> stamps;
};

struct RestoreOptions
{
    std::filesystem::path archivePath;
    std::filesystem::path targetRoot;  // a mounted, formatted volume (or any directory)
    // Overlay (default): files on the target that are not in the backup
    // stay. Exact: they are removed after the restore.
    bool exact = false;
    // Why the stick at targetRoot is not, or can't be told to be, the one that
    // was picked (#626); empty: it is. Asked right before the first write, and
    // again before an exact restore removes anything. On a thread that is left
    // behind when no answer comes (lookWithin()): it holds what it uses.
    std::function<std::string()> targetRefusal;
    // Exact only. Set: what the person confirmed the removal of
    // (RestorePreview::extrasSeen). When the target holds a file that is not
    // in the backup and not in this, or that changed since, nothing is
    // written and RestoreSummary::extrasNotConfirmed says how many (#631).
    std::optional<RestoreExtras> confirmedExtras;
    // Those stay instead, named in RestoreSummary::extrasKept: a clone,
    // whose first half took too long to ask again.
    bool keepUnconfirmedExtras = false;
    // Preview only. Set: what counts as extra is what this stick does not
    // have, not what the backup lacks. A clone's backup is brought up to
    // this stick before anything is removed (#631).
    std::filesystem::path extrasMissingFrom;
    CancellationToken cancel = CancellationToken::none();
    std::function<void(const RestoreProgress &)> onProgress;
    RestoredLibraryCheck libraryCheck;
    // The label the target stick carries. A Denon player mounts a stick
    // at /media/<label>, and the covers its rekordbox import wrote are
    // links to that path, so on a stick with another label they lead
    // nowhere. When this is not the label the backup was taken under
    // (compared without case), the restored Engine library is made
    // label-proof as the last thing written: see
    // makeArtworkLinksLabelProof() in engine_artwork.hpp. Empty: not
    // known (a folder, not a stick), and nothing is done.
    std::string targetLabel;
    std::size_t chunkSize = 1u << 20;
    std::uint64_t freeSpaceMarginBytes = 64u << 20;
    // Stands in for asking the target's volume how much room it has.
    std::function<std::uint64_t(const std::filesystem::path &)> freeBytesForTesting;
};

struct RestorePreview
{
    std::string error;
    std::string stickLabel;
    std::string stickIdentifier;
    infrastructure::stick_backup::BackupStatus status = infrastructure::stick_backup::BackupStatus::Complete;
    std::int64_t createdAtUnix = 0;
    std::size_t entries = 0;   // files + directories in the backup
    std::uint64_t bytes = 0;   // total file bytes in the backup
    // See StickBackupDescription::sourceReadOnly: an emergency copy read
    // off a damaged stick. The restore page leads with it.
    bool sourceReadOnly = false;
    std::size_t filesToWrite = 0;   // missing on the target or different size/mtime
    std::size_t filesUnchanged = 0; // present with the same size and mtime: skipped
    std::size_t filesHeldBack = 0;  // left out on purpose: see RestoreSummary::filesHeldBack
    std::uint64_t bytesToWrite = 0;
    // On the target, not in the backup (removed only in exact mode). Without
    // the databases that are held back, which no restore removes.
    std::size_t extras = 0;
    RestoreExtras extrasSeen;  // those `extras`: RestoreOptions::confirmedExtras
    std::vector<std::pair<std::string, std::string>> rejected;  // entry name, reason
    bool targetHasEngineLibrary = false;
    std::uint64_t freeBytesAtTarget = 0;
    bool enoughFreeSpace = true;
    // How many of the archive's entries do not have their bytes where the
    // central directory says they are. The central directory itself can
    // still parse fine -- names, sizes and mtimes are metadata, written
    // once, up front -- so this is the only warning available before an
    // actual restore attempt starts finding out file by file. Zero on a
    // healthy archive; see RestoreSummary::Status::Failed for what a large
    // count here does to execute().
    std::size_t unreadableEntries = 0;
    // The last update of this backup did not finish (or is still running).
    // The figures above describe the generation before it: what the restore
    // writes, rolling the update back first where it can write the backup,
    // and reading past it where it cannot.
    bool rollsBackUnfinishedUpdate = false;
    // Non-empty: what the backup could not do (extrasStayReason()), so an
    // exact restore removes nothing; `extras` still counts what it keeps.
    std::string extrasStay;
};

// What a backup file is, without planning a restore from it: enough to
// list a folder of backups and let a person pick one.
struct StickBackupDescription
{
    std::filesystem::path archivePath;
    std::string error;  // non-empty: unreadable, the other fields are unset
    std::string stickLabel;
    std::string stickIdentifier;
    infrastructure::stick_backup::BackupStatus status = infrastructure::stick_backup::BackupStatus::Complete;
    std::int64_t createdAtUnix = 0;
    std::int64_t libraryChangedAtUnix = 0;  // of the library in it, stick_backup::libraryChangedAt(); 0: not known
    std::size_t entries = 0;      // files + directories in the backup
    std::uint64_t archiveBytes = 0;  // size of the .zip on disk
    std::string libraryFingerprint;  // domain::LibraryFingerprint::serialize(), empty for older backups
    // Taken off a stick the kernel had already made read-only: an
    // emergency copy of a damaged filesystem. Everything that offers this
    // backup says so, because restoring one is a last resort.
    bool sourceReadOnly = false;
    // What the person called this backup, empty when they never named
    // one. Display only: the archive is still identified by its path and
    // its stick, never by this.
    std::string userName;
    // Archive-relative path of each captured database's main file and the
    // DbSetFingerprint hex it had: the exact "has the library changed
    // since" test against the same database on a stick.
    std::vector<std::pair<std::string, std::string>> databaseFingerprints;
};

// An entry the backup holds only part of, because it was taken off a
// damaged stick (see BackupStickOptions::sourceReadOnly and
// ManifestRow::salvagedFromSize). A restore must say so rather than
// producing a shorter file that looks like every other file it wrote.
struct PartiallyRestored
{
    std::string path;
    std::uint64_t bytesAvailable = 0;  // what the backup holds
    std::uint64_t originalSize = 0;    // what the file was before the stick failed
    // false when a whole copy already sat on the target and was left
    // alone rather than overwritten with this.
    bool written = false;
};

struct RestoreSummary
{
    enum class Status
    {
        Restored,
        RestoredWithProblems,  // rejected entries, missing tracks, or write errors -- see the lists
        Cancelled,
        Failed,                // nothing usable happened (archive unreadable, target unwritable)
    };
    Status status = Status::Failed;
    std::string message;
    // Failed with nothing written: `message` is what targetRefusal said, or
    // that the target did not answer.
    bool notTheTarget = false;
    // Cancelled while the target did not answer, before the first write.
    bool stickUntouched = false;
    std::size_t filesWritten = 0;
    std::size_t filesUnchanged = 0;
    // Files this restore deliberately did not write because their
    // database set was held back: a sibling could only be read in part
    // and the drive's own copy of that sibling is whole, so writing any
    // of the set would assemble one database out of two moments. Or a log
    // has no database in the backup, or the drive has a log the backup may
    // have missed.
    //
    // Its own count because it is not "unchanged". filesUnchanged means
    // "present with the same size and mtime", and the UI reads it aloud
    // as "already up to date" -- which of a database that was withheld
    // is not merely imprecise, it is the reassurance the user must not
    // be given. The warning naming each one carries the detail; this is
    // so the number beside it does not contradict it.
    std::size_t filesHeldBack = 0;
    std::size_t directoriesCreated = 0;
    std::size_t extrasRemoved = 0;
    // See RestoreOptions::confirmedExtras and keepUnconfirmedExtras.
    std::size_t extrasNotConfirmed = 0;
    std::vector<std::string> extrasKept;
    std::uint64_t bytesWritten = 0;
    std::vector<std::pair<std::string, std::string>> rejected;
    std::vector<std::string> writeErrors;
    std::optional<std::vector<std::string>> missingTrackPaths;  // nullopt: no database / no check
    std::vector<std::string> warnings;
    // Empty for every backup taken off a healthy stick.
    std::vector<PartiallyRestored> partial;
    // Restored onto a stick called something else (RestoreOptions::
    // targetLabel): of the tracks whose cover was a player's link to the
    // backup's label, how many now keep it in the Engine library, and how
    // many are still links, renamed to coverLinksLabel because their image
    // could not be copied. coverLinksLabel is empty when nothing was done.
    int coversCopied = 0;
    int coverLinksRenamed = 0;
    // And the ones left as they are, because this drive has a picture under
    // their number that is not the backup's (#641).
    int coverLinksUnknown = 0;
    std::string coverLinksLabel;
};

// "1361 covers copied into the Engine library, 0 renamed to WS_NEW.",
// or empty when the restore had no player links to deal with.
std::string coverLinksSentence(const RestoreSummary &summary);

// Why an exact restore from this backup removes nothing, as the end of a
// sentence ("the backup could not read the whole stick"); empty when it may
// remove what the backup does not hold. Only a backup that read the whole
// stick says, by leaving a file out, that the stick did not have it.
std::string extrasStayReason(const infrastructure::stick_backup::BackupManifest &manifest);

// Streams entries out of the archive onto the target -- one seek and one
// read per file, never an "extract everything first" step. Each file is
// written to a temporary name next to its destination, flushed, then
// renamed over it, and its mtime restored so the next incremental backup
// sees zero changes. Database sets are written together and last.
class RestoreStickBackup
{
public:
    // Reads only the manifest. Every `.zip` directly inside `directory`
    // is described, newest first, unreadable ones last.
    static StickBackupDescription describe(const std::filesystem::path &archivePath);
    static std::vector<StickBackupDescription> describeAll(const std::filesystem::path &directory);

    // How many archives `directory` holds, without opening any of them.
    //
    // describeAll() reads every manifest, which is right when the answer
    // is a list to show and far too much when it is only "is there
    // anything here?" -- a question a button asks to decide whether to
    // grey itself out, on the UI thread, every time the first page comes
    // back into view. Same rule for what counts as an archive: a regular
    // file directly inside the directory, named .zip.
    static int countArchives(const std::filesystem::path &directory);
    static RestorePreview preview(const RestoreOptions &options);
    // What the target has that the stick at `stickRoot` has not, without a
    // backup to plan from: a first clone. Empty when that stick cannot be
    // read.
    static RestoreExtras extrasMissingFrom(const std::filesystem::path &stickRoot, const std::filesystem::path &targetRoot,
                                           const CancellationToken &cancel);
    static RestoreSummary execute(const RestoreOptions &options, ProgressReporter &reporter = NullProgressReporter::instance());
};

// Test hook: called with a database main file's destination right before
// the restored main file is renamed into place, its old logs moved aside
// and their records written. A test copies the folder there: what a
// stick pulled at that moment holds.
inline std::function<void(const std::filesystem::path &)> restoreBeforePlacingMainHookForTesting;

// Test hook: the same at every step of putting a database file in place:
// before it, before and after each old log is moved, once the file is
// there, and after each old log is removed.
inline std::function<void(const std::filesystem::path &)> restoreDatabaseStepHookForTesting;

// Test hook: called with each file or folder an exact restore is about to
// remove. A test takes the target away there, as a pulled stick does.
inline std::function<void(const std::filesystem::path &)> restoreBeforeRemovingExtraHookForTesting;

// Test seam: restore as on a Mac, whose FAT32 and exFAT keep two names that
// differ only in how an accent is stored as one (#478). Off a Mac only.
inline bool keepsTwoSpellingsAsOneForTesting = false;

}  // namespace seabass::application
