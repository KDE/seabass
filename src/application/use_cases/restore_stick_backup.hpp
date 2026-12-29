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
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/restore_library_stamps.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"

namespace seabass::application
{

struct RestoreProgress
{
    enum class Phase
    {
        Analyzing,
        Comparing,  // reading the files that look unchanged on the target
        Writing,
        Removing,  // exact mode: files not in the backup
        Flushing,  // the last files going out to the drive; the bar is at what has reached it
        Checking,  // opening the restored database
    };
    Phase phase = Phase::Analyzing;
    // Against the whole backup, not against what is left to write: a
    // restore run again onto a drive that already holds part of the
    // backup starts its bar where the last run got to, not at zero.
    // filesDone/bytesDone start at the *AlreadyPresent figures below and
    // advance past every file this run deals with (written, failed, or
    // deliberately left alone), so they reach the totals. In Comparing
    // they climb from zero as the files already there are read, and
    // Writing goes on from where that ended: one bar, never backwards.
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
    // What this phase has read (Comparing) or written (Writing) so far, for
    // a rate: bytesDone is the bar's place, not always a count of bytes
    // moved (see RestoreBar in the .cpp). And what is left to move until
    // the files are done, none while that cannot be told: Comparing with
    // files to write after it, which go at another speed.
    std::uint64_t bytesMoved = 0;
    std::optional<std::uint64_t> bytesLeft;
    std::string currentFile;
    // Comparing because an earlier restore or clone onto this target was cut
    // short: every file that looks unchanged is read.
    bool afterACut = false;
    bool onlyThePlace = false;  // that was a stick at this place, perhaps another one
};

// Runs after the files are in place and reports every track the restored
// Engine database references that does not exist -- the domain-level
// "did it work". Injected because the concrete implementation lives with
// the Engine reader (libdjinterop); see infrastructure/engine/
// engine_restore_check.hpp. Returns nullopt when there is no database to
// open.
// Thrown by a library check whose message is already a whole sentence
// for the user: the restore reports it as it is, without adding its own
// words in front.
struct LibraryCheckMessage : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

using RestoredLibraryCheck = std::function<std::optional<std::vector<std::string>>(const std::filesystem::path &targetRoot)>;

// What a file on the target looked like: enough to tell it was changed.
struct RestoreExtraStamp {
    std::uint64_t size = 0;
    std::int64_t mtimeUnix = 0;
    bool operator==(const RestoreExtraStamp &) const = default;
};

// What on a target is not in the backup, as a look at it found it: every
// path (stick-relative, files and folders), and the size and time of each
// file. A preview's is what the person is shown the number of (#631).
struct RestoreExtras {
    std::set<std::string> paths;
    std::map<std::string, RestoreExtraStamp> stamps;
};

// What is known of a flush that failed on this stick before (#532). The
// system reports a lost write once and keeps the files in its memory, where
// they read well until the stick is unplugged: only then can anybody tell
// what is on it.
struct EarlierFailedFlush
{
    bool unplugged = false;  // since then: what is read now is the stick's
    bool again = false;      // it had failed before that, and was unplugged in between
    // No flush failed: it was pulled before the last files were confirmed
    // (#604). A flush that fails after that is the first one.
    bool onlyPulled = false;
    // The stick has no identity: it was one at this place, perhaps another.
    bool onlyThePlace = false;
};

struct RestoreOptions
{
    std::filesystem::path archivePath;
    std::filesystem::path targetRoot;  // a mounted, formatted volume (or any directory)
    // Overlay (default): files on the target that are not in the backup
    // stay. Exact: they are removed after the restore.
    bool exact = false;
    // The restore half of a clone: what it says of itself calls it a copy.
    bool isCopy = false;
    // A file already on the target with the backup's size and mtime is
    // taken as the backup's, and not read, unless there is a reason to
    // doubt the drive (#407): the person asked to check every file, or the
    // drive was seen failing to read (in this restore's planning, or noted
    // in an earlier backup or restore of it). Then every such file is read
    // and compared with the backup's checksum, and one that differs is
    // written again (#373: a bad sector or a stick pulled mid-write keeps
    // size and mtime).
    bool checkEveryFile = false;
    bool readErrorsSeen = false;
    // A flush of an earlier restore or clone failed on this stick. Not
    // unplugged since, nothing is removed from it and the restore ends with
    // problems. Unplugged since, every file that looks unchanged is compared:
    // the size and time of one can have arrived without its content.
    std::optional<EarlierFailedFlush> earlierFailedFlush;
    // Told as soon as a flush fails with the target still there, from the
    // thread of the restore.
    std::function<void()> onFlushFailed;
    // Told once, right before the first file is written (#604): a run that is
    // never heard of again, the computer off, can leave what a pull leaves.
    std::function<void()> onFirstWrite;
    // Told once when the target goes while files are written to it: one of
    // them can be there with its size and time but not its content (#604).
    std::function<void()> onPulledWhileWriting;
    // The target is already partly restored by an earlier restore that
    // did not finish (#232): a Carry On, or a restore onto a stick noted
    // as half restored. A run stopped before it writes leaves it so, and
    // says that rather than "nothing was changed".
    bool targetPartlyRestored = false;
    CancellationToken cancel = CancellationToken::none();
    // The strong identity of the target stick when the restore was asked
    // for (EditSessionRegistry::strongStickIdentityAt), empty when it has
    // none: a target pulled while the restore waits for the background
    // reads on it is restored onto only when this very stick comes back
    // to its place (#229).
    std::string targetIdentity;
    // Its USB serial, empty when not known: tells it from an exact copy (#626).
    std::string targetSerial;
    // Why the stick at targetRoot is not, or can't be told to be, the one that
    // was picked (#626); empty: it is. Asked right before the first write, and
    // again before an exact restore removes anything. On a thread that is left
    // behind when no answer comes (lookWithin()): it holds what it uses.
    std::function<std::string()> targetRefusal;
    // Exact only. Set: of the files and folders on the target that are not
    // in the backup, only these may be removed (stick-relative, as an
    // earlier run's RestoreSummary::extrasFound gave them). Carrying on
    // after a pull passes what was on the stick when the restore stopped:
    // whatever was put on it since is not the restore's to remove, and is
    // kept and listed in RestoreSummary::keptAddedAfterStop. Unset: every
    // extra goes, as Exact says.
    std::optional<std::set<std::string>> removableExtras;
    // Exact, with removableExtras: the size and time each of those files
    // had when the earlier run stopped (RestoreSummary::extraStamps). One
    // that differs now was changed since, by a player or a computer, and
    // is kept and named in RestoreSummary::keptChangedAfterStop.
    std::map<std::string, RestoreExtraStamp> removableExtraStamps;
    // Exact only. Set: what the person confirmed the removal of
    // (RestorePreview::extrasSeen). When the target holds a file that is not
    // in the backup and not in this, or that changed since, nothing is
    // written and RestoreSummary::extrasNotConfirmed says how many, so that
    // the number can be shown and asked about again (#631).
    std::optional<RestoreExtras> confirmedExtras;
    // Preview only. Set: what counts as extra is what this stick does not
    // have, not what the backup lacks. A clone's backup is brought up to
    // this stick before anything is removed (#631).
    std::filesystem::path extrasMissingFrom;
    std::function<void(const RestoreProgress &)> onProgress;
    RestoredLibraryCheck libraryCheck;
    // The label the target stick carries. A Denon player mounts a stick
    // at /media/<label>, and the covers its rekordbox import wrote are
    // links to that path, so on a stick with another label they lead
    // nowhere. When this is not the label the backup was taken under
    // (compared without case), the restored Engine library is made
    // label-proof as the last thing written: every link to the
    // backup's stick. One the library carried from a stick before it is
    // left (#641). See makeArtworkLinksLabelProof() in
    // engine_artwork.hpp. Empty with targetIsStick unset: not known (a
    // folder, not a stick), and nothing is done.
    std::string targetLabel;
    // The target is a stick, whether or not it has a label. A stick
    // without one still gets its covers copied into the Engine library;
    // the links that cannot be copied have no name to be renamed to and
    // are reported.
    bool targetIsStick = false;
    // Every name as the backup holds it, never respelled to match the
    // target (#489): Clone, whose backup was read from the source a moment
    // ago, so its names are as the source stores them.
    bool namesAsStored = false;
    std::size_t chunkSize = 1u << 20;
    // The written files go out to the drive in groups of this many bytes or files while the restore runs (the
    // bar counts what has reached it); the rest at the end (#386).
    std::uint64_t flushGroupBytes = 64ull << 20;
    std::size_t flushGroupFiles = 2000;
    std::uint64_t freeSpaceMarginBytes = 64u << 20;
    // Stands in for asking the target's volume how much room it has.
    std::function<std::uint64_t(const std::filesystem::path &)> freeBytesForTesting;
    // For tests: a file already on the target whose reading fails part way,
    // as a bad sector makes it (EIO).
    std::function<bool(const std::filesystem::path &)> targetReadFailsForTesting;
};

// A library on the target with a -wal or -journal beside it that the backup
// does not have: the stick was not ejected properly, and the last changes to
// that library were not finished (#499). Only Engine DJ's and rekordbox's
// libraries, and only a log with something in it.
struct RestoreLogNote
{
    enum class Fate
    {
        Replaced,     // the backup's database is written over it; the log goes with the old one
        LeftUnread,   // left as it is: the backup may lack the log only because it could not read it
        NotInBackup,  // the backup does not hold this database
    };
    std::string database;  // stick-relative, as the target spells it
    std::string logs;      // "m.db-wal", or "m.db-wal and m.db-journal"
    Fate fate = Fate::Replaced;
    // LeftUnread: why the backup may lack the log (extrasStayReason()).
    std::string reason;
    // NotInBackup: an exact restore removes the database with its log.
    bool exactRemoves = false;
};

// What the page says about one RestoreLogNote, before the restore starts:
// which library, which file, and what the restore does with them. `exact`:
// as an exact restore does it.
std::string logNoteSentence(const RestoreLogNote &note, bool exact);

struct RestorePreview
{
    std::string error;
    std::string stickLabel;
    std::string stickIdentifier;
    infrastructure::stick_backup::BackupStatus status = infrastructure::stick_backup::BackupStatus::Complete;
    std::optional<std::int64_t> wholeLibraryFrom;  // BackupManifest::wholeLibraryFrom()
    std::vector<std::string> librariesHeld;        // BackupManifest::librariesHeld()
    std::int64_t createdAtUnix = 0;
    std::size_t entries = 0;   // files + directories in the backup
    std::uint64_t bytes = 0;   // total file bytes in the backup
    // See StickBackupDescription::sourceReadOnly: an emergency copy read
    // off a damaged stick. The restore page leads with it.
    bool sourceReadOnly = false;
    // By size and mtime (and a database's fingerprint) alone, so a preview
    // stays quick. execute() reads what looks unchanged and may write more.
    std::size_t filesToWrite = 0;   // missing on the target or different size/mtime
    std::size_t filesUnchanged = 0; // present with the same size and mtime
    std::size_t filesHeldBack = 0;  // left out on purpose: see RestoreSummary::filesHeldBack
    std::uint64_t bytesToWrite = 0;
    // On the target, not in the backup (removed only in exact mode). Without
    // the databases that are held back, which no restore removes.
    std::size_t extras = 0;
    RestoreExtras extrasSeen;  // those `extras`: RestoreOptions::confirmedExtras
    std::vector<std::pair<std::string, std::string>> rejected;  // entry name, reason
    bool targetHasEngineLibrary = false;
    std::optional<std::uint64_t> freeBytesAtTarget;  // none: could not be measured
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
    // By database path. Empty when the stick was ejected properly.
    std::vector<RestoreLogNote> logNotes;
};

// What a backup file is, without planning a restore from it: enough to
// list a folder of backups and let a person pick one.
struct StickBackupDescription
{
    std::filesystem::path archivePath;
    std::string fileStamp;  // RestoreStickBackup::fileStamp(), taken before anything was read
    std::string error;  // non-empty: unreadable, the other fields are unset
    // With `error`: the backup is whole but was written by a newer
    // Seabass (its manifest's format version is unknown here), and
    // `error` is the sentence that says so, not a description of damage.
    bool newerVersion = false;
    std::string stickLabel;
    std::string stickIdentifier;
    infrastructure::stick_backup::BackupStatus status = infrastructure::stick_backup::BackupStatus::Complete;
    std::optional<std::int64_t> wholeLibraryFrom;  // BackupManifest::wholeLibraryFrom()
    std::vector<std::string> librariesHeld;        // BackupManifest::librariesHeld()
    std::int64_t createdAtUnix = 0;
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
    // The same databases by what is in them: hashDbSet() hex of the set as
    // it was on the stick. A database that is not in here is held in part,
    // or was rewritten by a vacuum, and its hash on the stick is not known.
    std::map<std::string, std::string> databaseContents;
    // When the library in it was last written, as libraryChangedAt()
    // says it of a stick, by the times its files had there. Not when the
    // backup was made: a clone's has the source's times. 0: unknown.
    std::int64_t catalogModifiedAtUnix = 0;
    // Not complete, and a catalog (export.pdb or m.db) is missing from it.
    bool lacksCatalog = false;
    // What vacuuming this backup would reclaim (SQLite freelist pages plus
    // zip dead space; see vacuumableSpace()), measured only when describe()
    // is asked to, from the very archive view the rest was read from: an
    // unfinished update's settled generation, not the bytes it appended.
    std::uint64_t vacuumReclaimableBytes = 0;
    bool vacuumSuggested = false;
    // Measured, there was something to reclaim, but this backup is never
    // vacuumed (refusalFor in archive_refusal.hpp): the sentence why. The two
    // fields above are zero then.
    std::string vacuumRefusal;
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
    bool isCopy = false;  // RestoreOptions::isCopy, for what the sentences below call it
    // Failed because the target went away part way (a stick pulled
    // mid-restore): a known situation with its own way forward, which
    // the message says, rather than a failure of the restore itself.
    bool driveRemoved = false;
    // Failed with nothing written: `message` is what targetRefusal said, or
    // that the target did not answer.
    bool notTheTarget = false;
    // A read of the backup failed part way (its drive went, #232), and a
    // write onto the target failed for a reason other than a full disk
    // (a stick whose mount still answers after the pull). Neither is a
    // pull by itself; a pull heard just after the run ended counts when
    // one of them is set.
    bool archiveReadFailed = false;
    bool targetWriteFailed = false;
    // A flush of this run failed, the target still there; and one of an
    // earlier run had, the stick not unplugged since (RestoreOptions::
    // earlierFailedFlush). failedFlushSentence() says what to do.
    bool flushFailed = false;
    bool flushFailedEarlier = false;
    // Also after the stick was unplugged and plugged in again.
    bool flushFailedAgain = false;
    // Files were written that the target did not confirm, by this run or,
    // when a flush found nothing of its own to write, by one before it.
    bool writesUnconfirmed = false;
    // An exact run that kept nothing: no file is there but the backup's.
    bool onlyTheBackupThere = false;
    bool targetIsStick = false;
    // Ended before the restore touched the stick's library (refused,
    // locked, no room, cancelled or stopped while comparing): no file
    // written, none removed, no folder made
    // (the archive's own lock and journal, when it is kept on the stick,
    // may have been written before). Only then is the library known to
    // be as it was (#342); filesWritten == 0 is not that (a pull during
    // the first file, extras removed before a failed flush).
    bool stickUntouched = false;
    // With stickUntouched: this run wrote nothing, but the stick was
    // already partly restored before it (RestoreOptions::
    // targetPartlyRestored), so it is not "as it was" in the sense the
    // user would read: it is still half restored.
    bool stillPartlyRestored = false;
    // The target's library files (PIONEER, Engine Library) as this run
    // found them and as the backup has them, filled once the plan is made.
    // Carrying on after a pull compares them again
    // (filesChangedSinceRestore) to see what a player wrote in between.
    std::vector<RestoreFileStamp> libraryStamps;
    std::size_t filesWritten = 0;
    std::size_t filesUnchanged = 0;  // on the target with the backup's bytes
    // Of filesWritten: files that had the backup's size and mtime on the
    // target but not its content (#373), and those that could not be read
    // there, which says something about the drive.
    std::size_t filesRepaired = 0;
    std::size_t filesUnreadable = 0;
    // Of the files this restore wrote: accented names the backup holds
    // decomposed, as a Mac makes it, written composed, the spelling a stick
    // normally stores (#489).
    std::size_t filesUnderStickSpelling = 0;
    // Files found damaged or unreadable on the target whose rewrite then
    // failed: not in filesWritten, but just as much a sign of the drive.
    std::size_t filesFoundBadNotWritten = 0;
    // Files this restore deliberately did not write because their
    // database set was held back: a sibling could only be read in part
    // and the drive's own copy of that sibling is whole, so writing any
    // of the set would assemble one database out of two moments. Or a log
    // has no database in the backup, or the drive has a log the backup may
    // have missed.
    //
    // Its own count because it is not "unchanged". filesUnchanged means
    // "present with the backup's content", and the UI reads it aloud
    // as "already up to date" -- which of a database that was withheld
    // is not merely imprecise, it is the reassurance the user must not
    // be given. The warning naming each one carries the detail; this is
    // so the number beside it does not contradict it.
    std::size_t filesHeldBack = 0;
    // Of filesWritten: databases the drive did not confirm. Their old logs
    // wait beside them for the next restore, so this one is not finished.
    std::size_t databasesNotConfirmed = 0;
    std::size_t directoriesCreated = 0;
    std::size_t extrasRemoved = 0;
    // Exact: the files and folders on the target that are not in the
    // backup, as this run found them before writing anything. Unset when
    // the run stopped before it looked, or in Overlay.
    std::optional<std::vector<std::string>> extrasFound;
    // Exact with RestoreOptions::confirmedExtras: so many files on the target
    // that are not in the backup were not confirmed. Nothing was written.
    std::size_t extrasNotConfirmed = 0;
    // Exact with RestoreOptions::removableExtras: what was kept because it
    // was not on the target when the earlier run stopped. A folder that
    // holds a kept file is named by that file, not by itself. Not a
    // warning: keeping them is what the person would want.
    std::vector<std::string> keptAddedAfterStop;
    // Exact: size and time of each regular file in extrasFound, keyed as
    // extrasFound names it, for a later Carry On to see what changed.
    std::map<std::string, RestoreExtraStamp> extraStamps;
    // Exact with removableExtraStamps: files that were there when the
    // earlier run stopped but have changed since. Kept, never removed.
    std::vector<std::string> keptChangedAfterStop;
    // Exact with removableExtras: files of a database (the file and its
    // -wal, -shm, -journal) that would have gone but are kept because
    // another file of the same database is kept as new or changed.
    std::vector<std::string> keptWithChangedDatabase;
    std::uint64_t bytesWritten = 0;
    std::vector<std::pair<std::string, std::string>> rejected;
    std::vector<std::string> writeErrors;
    std::optional<std::vector<std::string>> missingTrackPaths;  // nullopt: no database / no check
    std::vector<std::string> warnings;
    // Empty for every backup taken off a healthy stick.
    std::vector<PartiallyRestored> partial;
    // Restored onto a stick called something else (RestoreOptions::
    // targetLabel): of the tracks whose cover was a player's link to the
    // backup's stick, how many now keep it in the Engine library,
    // and how many are still links, renamed to coverLinksLabel because
    // their image could not be copied. On a stick without a label nothing
    // can be renamed: coverLinksLabel stays empty and coverLinksLeft
    // counts the links that still name another stick. All zero and empty
    // when nothing was done.
    int coversCopied = 0;
    int coverLinksRenamed = 0;
    int coverLinksLeft = 0;
    // Tracks whose cover is a link this restore cannot tell the picture of
    // (#641): it names a drive that is neither the backup's nor this one;
    // this drive has a picture under its number that is not the backup's; or
    // it named this drive already in the backup, where that was another one.
    // Left as they are, and no reason to call the restore less than whole:
    // they were so on the backed-up stick too.
    int coverLinksUnknown = 0;
    int coverLinksOtherPicture = 0;
    int coverLinksNamedThis = 0;
    // Of the links renamed or left, the ones whose picture could not be compared
    // with rekordbox's list, so it was not copied for good, and how the list
    // was found. They show what they showed before.
    enum class RekordboxList {
        Read,         // the backup's, or there is none on either side
        PartlyRead,   // the backup's, and not all of it reads
        DrivesOwn,    // another one than the backup's: its numbers mean other pictures
        NotOnDrive,   // the backup has one, and the drive has none
        NotCompared,  // the one on the drive did not read to tell whose it is
        NotInBackup,  // the backup did not get it, and the drive has none
    };
    int coverLinksNotCompared = 0;
    RekordboxList rekordboxList = RekordboxList::Read;
    std::string coverLinksLabel;
    // The libraries this run did not write, by the names a DJ knows: the
    // target had the backup's by size and time, m.db by its fingerprint too,
    // or for Engine what an earlier restore made of the backup's. Their bytes
    // were compared only where the run read every file (checkEveryFile, or a
    // reason to doubt the drive).
    std::vector<std::string> librariesKept;
};

// "Already on the drive from this backup, so not written: ..." with
// librariesKept, or empty: a run that leaves a library alone says so (#518).
std::string libraryKeptSentence(const RestoreSummary &summary);

// "1361 covers copied into the Engine library, 0 renamed to WS_NEW.",
// or empty when the restore had no player links to deal with.
std::string coverLinksSentence(const RestoreSummary &summary);

// Why an exact restore from this backup removes nothing, as the end of a
// sentence ("the backup could not read the whole stick"); empty when it may
// remove what the backup does not hold. Only a backup that read the whole
// stick says, by leaving a file out, that the stick did not have it.
std::string extrasStayReason(const infrastructure::stick_backup::BackupManifest &manifest);

// Whether every file of the backup is on the target after this run: problems
// of another kind (a finding of the library check, a file the backup holds only
// in part, one it refuses to place) do not make it half restored, and restoring
// again would not change them.
bool everyFileIsThere(const RestoreSummary &summary);

// What to do about a stick that did not take everything (flushFailed,
// flushFailedEarlier); empty when it did.
std::string failedFlushSentence(const RestoreSummary &summary);

// "2 files already on the drive did not match the backup and were
// replaced.", and for filesUnreadable that the drive may be failing; empty
// when both are 0.
std::string repairedSentence(const RestoreSummary &summary);

// "4 files have accents in the name. Their names are kept the way a stick
// normally stores them; there is nothing to do.", or empty when
// filesUnderStickSpelling is 0.
std::string spellingSentence(const RestoreSummary &summary);

// Streams entries out of the archive onto the target -- one seek and one
// read per file, never an "extract everything first" step. Each file is
// written to a temporary name next to its destination, flushed, then
// renamed over it, and its mtime restored so the next incremental backup
// sees zero changes. Database sets are written together and last.
class RestoreStickBackup
{
public:
    // Reads only the manifest. Every `.zip` directly inside `directory`
    // is described, newest first, unreadable ones last. With
    // `measureVacuum`, each description also carries what vacuuming would
    // reclaim, read from the archive it already has open (one 100-byte
    // header per database, no entry data), so a listing that shows the
    // figure does not open and parse every archive a second time.
    static StickBackupDescription describe(const std::filesystem::path &archivePath, bool measureVacuum = false);
    // Size and time of the file at `archivePath`: another one once the
    // backup was written again. Empty when it cannot be looked at.
    static std::string fileStamp(const std::filesystem::path &archivePath);
    static std::vector<StickBackupDescription> describeAll(const std::filesystem::path &directory,
                                                           bool measureVacuum = false);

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

// The record a restore writes beside a -wal or -journal before moving it
// aside (<log>.seabass-restore-aside.main): what `main` is now, by size,
// mtime and the SHA-256 of its first 4096 bytes. The log goes back under
// its own name only beside a main file that still gives the same record.
// Empty when `main` cannot be read.
std::string restoreAsideMainRecord(const std::filesystem::path &main);

// Test hook: called with a database main file's destination right before
// the restored main file is renamed into place, its old logs moved aside
// and their records written. A test copies the folder there: what a
// stick pulled at that moment holds.
inline std::function<void(const std::filesystem::path &)> restoreBeforePlacingMainHookForTesting;

// Test hook: the same at every step of putting a database file in place:
// before it, before and after each old log is moved, once the file is
// there, and after each old log is removed.
inline std::function<void(const std::filesystem::path &)> restoreDatabaseStepHookForTesting;

// Test hook: called with the Engine library's main database right before
// the covers' step looks at it, and right after the step, whether or not
// there is anything to do. A test writes the library there, as another
// program could just then (#518).
enum class CoverStep { Before, After };
inline std::function<void(const std::filesystem::path &, CoverStep)> restoreCoverStepHookForTesting;

// Test hook: called with a log's own name right before a log moved aside
// is renamed back to it, once it is known that it may go back: by a restore
// whose database could not be placed, and by the end-of-restore sweep. A
// test makes a new log there, as another program could just then (#511).
inline std::function<void(const std::filesystem::path &)> restorePutBackHookForTesting;

// Test hook: called before every read of the backup during a restore; a
// test throws ArchiveIoError from it to stand for the backup's drive gone.
inline std::function<void()> restoreArchiveReadForTesting;

// Test hook: called once an exact restore has compared the extras with what
// was confirmed, before it writes anything. A test changes one there.
inline std::function<void()> restoreAfterExtrasCheckHookForTesting;

// Test hook: called with each file or folder an exact restore is about to
// remove. A test takes the target away there, as a pulled stick does.
inline std::function<void(const std::filesystem::path &)> restoreBeforeRemovingExtraHookForTesting;

// Test seam: restore as on a Mac, whose FAT32 and exFAT keep two names that
// differ only in how an accent is stored as one (#478). Off a Mac only.
inline bool keepsTwoSpellingsAsOneForTesting = false;

// Test hook: true for a path on the target makes the exact restore's look
// at it (is it a file of the backup?) fail, as on a failing drive.
inline std::function<bool(const std::filesystem::path &)> restoreLookFailsForTesting;

}  // namespace seabass::application
