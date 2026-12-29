// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/advise_stick_backup.hpp"

#include <algorithm>
#include <iterator>
#include <set>
#include <string>
#include <utility>

#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/media/volume_label.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/sqlite_db_set.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"
#include "infrastructure/stick_backup/library_catalog_mtime.hpp"

namespace seabass::application
{

using domain::FingerprintSimilarity;
using domain::LibraryFingerprint;
using PeerStick = StickBackupAdviceInput::PeerStick;
using SourceRef = StickBackupAdvice::SourceRef;
using infrastructure::stick_backup::RestoredDatabases;

namespace
{

// FAT stores mtimes at 2 s resolution, and two sticks were written by
// the same clock only in the best case: closer than this is "the same
// time", never an ordering.
constexpr std::int64_t MtimeToleranceSeconds = 2;
// Matches RestoreOptions::freeSpaceMarginBytes: a copy has to fit with
// that much to spare.
constexpr std::uint64_t CloneSpaceMarginBytes = 64u << 20;

bool newerThan(std::int64_t a, std::int64_t b)
{
    return a > 0 && b > 0 && a > b + MtimeToleranceSeconds;
}

// The same between a backup and a stick, which were read at different times.
bool newerThanReadBefore(std::int64_t a, std::int64_t b)
{
    return newerThan(a, b) && !infrastructure::stick_backup::canBeClockShift(a - b);
}

// One that was cancelled and kept, or lacks files, was written last without
// holding the newest library: never up to date, and never newer than a stick.
bool isComplete(const StickBackupDescription &backup)
{
    return backup.status == infrastructure::stick_backup::BackupStatus::Complete;
}

// When the library in it was the stick's. After an unfinished update that is
// the last complete run, whatever was written since. 0: not known.
std::int64_t libraryDate(const StickBackupDescription &backup)
{
    return isComplete(backup) ? backup.createdAtUnix : backup.wholeLibraryFrom.value_or(0);
}

// The library in it is newer than the stick's. When the backup was made does
// not say that: a clone's is made any time after the source changed, and holds
// the older library (#526). So the time of its library files has to be later
// too. Not known, or the same time: not newer.
bool holdsNewerLibrary(const StickBackupAdviceInput &input, const StickBackupDescription &backup)
{
    return newerThan(libraryDate(backup), input.catalogModifiedAtUnix)
        && newerThanReadBefore(backup.catalogModifiedAtUnix, input.catalogModifiedAtUnix);
}

const StickBackupDescription *firstByIdentifier(const StickBackupAdviceInput &input,
                                                const std::vector<const StickBackupDescription *> &readable)
{
    if (input.stickIdentifier.empty()) {
        return nullptr;
    }
    for (const StickBackupDescription *backup : readable) {
        if (backup->stickIdentifier == input.stickIdentifier) {
            return backup;
        }
    }
    if (input.legacyStickIdentifier.empty()) {
        return nullptr;
    }
    for (const StickBackupDescription *backup : readable) {
        if (backup->stickIdentifier == input.legacyStickIdentifier) {
            return backup;
        }
    }
    return nullptr;
}

// A backup recorded under the label-and-size identifier (or the legacy one that was the same) is not
// certainly this stick's: a look-alike stick has it too (#243, #294).
bool identifierIsOnlyLabelAndSize(const StickBackupAdviceInput &input, const StickBackupDescription &backup)
{
    return infrastructure::system::isFallbackStickIdentifier(backup.stickIdentifier, input.stickLabel);
}

const StickBackupDescription *firstByLabel(const StickBackupAdviceInput &input,
                                           const std::vector<const StickBackupDescription *> &readable)
{
    if (input.stickLabel.empty()) {
        return nullptr;
    }
    for (const StickBackupDescription *backup : readable) {
        if (backup->stickLabel == input.stickLabel) {
            return backup;
        }
    }
    // One made before #660, with "_" for a space.
    for (const StickBackupDescription *backup : readable) {
        if (infrastructure::media::recordedLabelMayBe(backup->stickLabel, input.stickLabel)) {
            return backup;
        }
    }
    return nullptr;
}

// Whether `backup` holds the database a restore left on this stick, as it left
// it: a clone's own backup, and not the one of the database the clone was made
// of. An equal fingerprint does not show that by itself (backupDatabaseOf()),
// so the content decides: the record has the hash of it, and the backup's
// manifest too.
bool holdsRestoredDatabase(const RestoredDatabases &restoredDatabases, const std::string &path, const std::string &live,
                           const std::string &hex, const StickBackupDescription &backup)
{
    const auto restored = restoredDatabases.find(path);
    if (restored == restoredDatabases.end() || restored->second.writtenFingerprint != live || hex != live) {
        return false;
    }
    const auto content = backup.databaseContents.find(path);
    if (content != backup.databaseContents.end()) {
        return content->second == restored->second.contentHash;
    }
    // Its hash on the stick is not known (a vacuum rewrote it). The equal
    // fingerprint counts then for a backup of a stick with this one's name. The
    // source had another name when the clone was made (else there is no
    // record); one that has got this name since is taken for it here.
    return infrastructure::engine::sameStickLabel(backup.stickLabel, restored->second.targetLabel)
        || infrastructure::media::recordedLabelMayBe(backup.stickLabel, restored->second.targetLabel, true);
}

// Exact when the backup captured databases: every one of them must still
// be on the stick with the same DbSetFingerprint, AND -- when the backup
// also recorded a content fingerprint -- that has to be identical too.
// Both checks matter for the same reason as peerInSync() below: a
// database set the backup captured can stay byte-identical while a
// different part of the same catalog (a rekordbox-only cue edit that
// never reached one of the captured database sets) moves on without it.
// An old backup that recorded database fingerprints but no content
// fingerprint at all has only the one signal, and is trusted on that
// alone, same as before this got stricter. Without any database
// fingerprint captured at all (rekordbox-only stick), the content
// fingerprint is the only signal there is. Shared between "is the backup
// current for this stick" and "is it current for that peer".
//
// A database a restore of this backup wrote and then changed (the covers
// a clone onto another label copies into the Engine library) is the
// backup's while the record vouches for it: `restoredDatabases` holds
// only what vouchedRestoredDatabases() kept (the stick's label the one
// recorded, the fingerprint and then the content still what the restore
// left), and this compares the fingerprints those entries name.
// The stick's own backup, taken after, matches by holdsRestoredDatabase().
bool backupMatchesCopy(const std::map<std::string, std::string> &databaseFingerprints,
                       const RestoredDatabases &restoredDatabases, const std::optional<LibraryFingerprint> &fingerprint,
                       const StickBackupDescription &backup)
{
    bool databasesChecked = false;
    if (!backup.databaseFingerprints.empty()) {
        databasesChecked = true;
        for (const auto &[path, hex] : backup.databaseFingerprints) {
            const auto live = databaseFingerprints.find(path);
            const auto content = backup.databaseContents.find(path);
            if (live == databaseFingerprints.end()
                || (!infrastructure::stick_backup::holdsBackupDatabase(
                        restoredDatabases, path, hex, live->second,
                        content == backup.databaseContents.end() ? std::string() : content->second)
                    && !holdsRestoredDatabase(restoredDatabases, path, live->second, hex, backup))) {
                return false;
            }
        }
    }
    const std::optional<LibraryFingerprint> stored = LibraryFingerprint::parse(backup.libraryFingerprint);
    if (!stored) {
        return databasesChecked;
    }
    // Not ==: while a side's cues are still being read, equal tracks and
    // playlists are the best answer there is, and "outdated" for every
    // rekordbox stick until its cue pass lands would be the wrong one.
    return fingerprint && domain::matchFingerprints(*stored, *fingerprint) != domain::FingerprintMatch::Different;
}

bool holdsThisLibrary(const StickBackupAdviceInput &input, const StickBackupDescription &backup)
{
    return backupMatchesCopy(input.liveDatabaseFingerprints, input.restoredDatabases, input.liveFingerprint, backup);
}

struct Candidate
{
    const StickBackupDescription *backup = nullptr;
    StickBackupAdvice::MatchedBy matchedBy = StickBackupAdvice::MatchedBy::None;
    FingerprintSimilarity similarity;
};

bool verdictIsSame(FingerprintSimilarity::Verdict verdict)
{
    return domain::isSameCollection(verdict);
}

// Which of two backups that match the library equally well comes first. Their
// tracks, cues and playlists do not tell a clone's backup, made after the
// source's own, from one of a library that moved on. So first a complete
// one whose library files are newer than the stick's, then one the stick
// holds, then any other (#526). Not newer, whatever the times of the files
// say: one of the same stick made before a backup in `held`, those the stick
// holds. The clock of the player that wrote the library was wrong then.
int rankAmongEquals(const StickBackupAdviceInput &input, const std::vector<const StickBackupDescription *> &held,
                    const StickBackupDescription &backup)
{
    if (std::find(held.begin(), held.end(), &backup) != held.end()) {
        return 1;
    }
    if (!isComplete(backup) || !newerThanReadBefore(backup.catalogModifiedAtUnix, input.catalogModifiedAtUnix)) {
        return 0;
    }
    const bool beforeOneHeld = std::any_of(held.begin(), held.end(), [&backup](const StickBackupDescription *other) {
        return !backup.stickIdentifier.empty() && backup.stickIdentifier == other->stickIdentifier
            && backup.createdAtUnix <= other->createdAtUnix;
    });
    return beforeOneHeld ? 0 : 2;
}

// The backup whose content matches best: a plain "same" beats "same
// tracks, different cues", then the higher track overlap, then
// rankAmongEquals(), then a complete one, then the newest.
Candidate bestByFingerprint(const StickBackupAdviceInput &input, const std::vector<const StickBackupDescription *> &readable)
{
    Candidate best;
    if (!input.liveFingerprint) {
        return best;
    }
    std::vector<const StickBackupDescription *> held;
    std::copy_if(readable.begin(), readable.end(), std::back_inserter(held),
                 [&input](const StickBackupDescription *backup) { return holdsThisLibrary(input, *backup); });
    for (const StickBackupDescription *backup : readable) {
        const std::optional<LibraryFingerprint> stored = LibraryFingerprint::parse(backup->libraryFingerprint);
        if (!stored) {
            continue;
        }
        const FingerprintSimilarity similarity = domain::compareFingerprints(*input.liveFingerprint, *stored);
        if (!verdictIsSame(similarity.verdict)) {
            continue;
        }
        const bool better = best.backup == nullptr
                            || (similarity.verdict == FingerprintSimilarity::Verdict::Same
                                && best.similarity.verdict != FingerprintSimilarity::Verdict::Same)
                            || (similarity.verdict == best.similarity.verdict
                                && (similarity.trackOverlap > best.similarity.trackOverlap
                                    || (similarity.trackOverlap == best.similarity.trackOverlap
                                        && std::pair(rankAmongEquals(input, held, *backup), isComplete(*backup))
                                            > std::pair(rankAmongEquals(input, held, *best.backup), isComplete(*best.backup)))));
        if (better) {
            best = {backup, StickBackupAdvice::MatchedBy::Fingerprint, similarity};
        }
    }
    return best;
}

bool backupIsCurrent(const StickBackupAdviceInput &input, const StickBackupDescription &backup)
{
    return isComplete(backup) && holdsThisLibrary(input, backup);
}

// Two sticks hold the same copy when their database sets carry the same
// fingerprints (Engine) AND their content fingerprints are identical.
// Both checks matter on a stick that carries both an Engine and a
// rekordbox catalog: an edit made through rekordbox alone never touches
// Engine's own database files, so matching Engine fingerprints are not
// enough by themselves to prove nothing changed. Without any database
// fingerprint on either side (rekordbox only), the content fingerprint
// is the only signal there is.
//
// One side may be a clone of the other whose Engine database a restore
// changed after writing it (its covers made label-proof): the same
// database when that side's record says its fingerprint is what the
// restore made of the other side's. Two clones are the same when both
// records name the same database. A database a record names is never
// compared by its own fingerprint (backupDatabaseOf()).
//
// One gap stays: a clone written since has no record that vouches for it,
// so its fingerprint counts again, and can meet that of a source written
// often enough. The clone then reads as changed, but the source's update is
// not offered. A clone run writes the library all the same: the planner
// also goes by the time of the file, which is another one then.
//
// A clone of a clone names the database the first clone has now, and the
// first names the one it was made of: not the same here, although nothing
// differs. The fingerprints alone cannot tell that from a clone of the
// source after as many writes, and the records say no more. It shows only
// where the files' times differ: an update is offered that brings nothing
// new, rather than one that is there kept quiet.
bool sameDatabases(const std::map<std::string, std::string> &a, const RestoredDatabases &aRestored,
                   const std::map<std::string, std::string> &b, const RestoredDatabases &bRestored)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (const auto &[path, hex] : a) {
        const auto other = b.find(path);
        if (other == b.end()) {
            return false;
        }
        if (infrastructure::stick_backup::backupDatabaseOf(aRestored, path, hex)
                != infrastructure::stick_backup::backupDatabaseOf(bRestored, path, other->second)
            || !infrastructure::stick_backup::canBeSameContent(
                infrastructure::stick_backup::backupContentOf(aRestored, path, hex),
                infrastructure::stick_backup::backupContentOf(bRestored, path, other->second))) {
            return false;
        }
    }
    return true;
}

bool peerInSync(const StickBackupAdviceInput &input, const PeerStick &peer)
{
    if (input.liveDatabaseFingerprints.empty() != peer.databaseFingerprints.empty()) {
        return false;
    }
    if (!input.liveDatabaseFingerprints.empty()
        && !sameDatabases(input.liveDatabaseFingerprints, input.restoredDatabases, peer.databaseFingerprints,
                          peer.restoredDatabases)) {
        return false;
    }
    return input.liveFingerprint && peer.fingerprint
        && domain::matchFingerprints(*input.liveFingerprint, *peer.fingerprint) != domain::FingerprintMatch::Different;
}

bool peerHasSameLibrary(const StickBackupAdviceInput &input, const PeerStick &peer)
{
    if (!input.liveFingerprint || !peer.fingerprint) {
        return false;
    }
    return verdictIsSame(domain::compareFingerprints(*input.liveFingerprint, *peer.fingerprint).verdict);
}

// Best effort: unknown sizes never block; the clone page measures again
// before writing.
bool fitsOn(std::uint64_t availableBytes, std::uint64_t neededBytes)
{
    return availableBytes == 0 || neededBytes == 0 || availableBytes >= neededBytes + CloneSpaceMarginBytes;
}

SourceRef peerSource(const PeerStick &peer, bool enoughSpace)
{
    SourceRef source;
    source.kind = SourceRef::Kind::Stick;
    source.label = peer.label;
    source.mountPoint = peer.mountPoint;
    source.modifiedAtUnix = peer.catalogModifiedAtUnix;
    source.enoughSpace = enoughSpace;
    source.usedBytes = peer.usedBytes;
    return source;
}

SourceRef diskSource(const StickBackupDescription &backup, bool enoughSpace)
{
    SourceRef source;
    source.kind = SourceRef::Kind::DiskBackup;
    source.label = backup.stickLabel;
    source.backupPath = backup.archivePath;
    source.modifiedAtUnix = libraryDate(backup);
    source.enoughSpace = enoughSpace;
    return source;
}

void fillBackup(StickBackupAdvice &advice, const StickBackupDescription &backup)
{
    advice.backupPath = backup.archivePath;
    advice.backupLabel = backup.stickLabel;
    advice.backupCreatedAtUnix = backup.createdAtUnix;
    advice.backupLacksCatalog = backup.lacksCatalog;
}

// The stick against the disk backups only: the original advice.
StickBackupAdvice adviseDiskBackup(const StickBackupAdviceInput &input, const StickBackupDescription **matched)
{
    StickBackupAdvice advice;
    *matched = nullptr;
    std::vector<const StickBackupDescription *> readable;
    for (const StickBackupDescription &backup : input.backups) {
        if (backup.error.empty()) {
            readable.push_back(&backup);
        }
    }
    if (readable.empty()) {
        advice.state = StickBackupAdvice::State::NoBackups;
        advice.detail = input.hasLibrary ? "No backup of this library yet." : "No backups to restore yet.";
        return advice;
    }

    if (!input.hasLibrary) {
        // Not "complete first": one from yesterday without one track is
        // better than one from last year. But one without its catalog is no
        // library, so it comes after the others.
        std::stable_partition(readable.begin(), readable.end(),
                              [](const StickBackupDescription *backup) { return !backup->lacksCatalog; });
        advice.state = StickBackupAdvice::State::Restore;
        if (const StickBackupDescription *backup = firstByIdentifier(input, readable)) {
            fillBackup(advice, *backup);
            advice.matchedBy = StickBackupAdvice::MatchedBy::Identifier;
            if (identifierIsOnlyLabelAndSize(input, *backup)) {
                advice.detail = backup->lacksCatalog
                    ? "The backup with this stick's name and size has its music, but not its whole library."
                    : "A backup with this stick's name and size can be restored onto it.";
            } else {
                advice.detail = backup->lacksCatalog ? "This stick's own backup has its music, but not its whole library."
                                                     : "This stick's own backup can be restored onto it.";
            }
        } else if (const StickBackupDescription *byLabel = firstByLabel(input, readable)) {
            fillBackup(advice, *byLabel);
            advice.matchedBy = StickBackupAdvice::MatchedBy::Label;
            advice.detail = byLabel->lacksCatalog
                ? "The backup with this stick's name has its music, but not its whole library."
                : "A backup with this stick's name can be restored onto it.";
        } else {
            fillBackup(advice, *readable.front());
            advice.matchedBy = StickBackupAdvice::MatchedBy::Newest;
            advice.detail = readable.front()->lacksCatalog
                ? "The newest backup has its stick's music, but not its whole library."
                : "The newest backup can be restored onto this empty stick.";
        }
        return advice;
    }

    Candidate candidate = bestByFingerprint(input, readable);
    const StickBackupDescription *byIdentifier = firstByIdentifier(input, readable);
    if (candidate.backup == nullptr && byIdentifier != nullptr) {
        candidate.backup = byIdentifier;
        candidate.matchedBy = StickBackupAdvice::MatchedBy::Identifier;
        const std::optional<LibraryFingerprint> stored = LibraryFingerprint::parse(byIdentifier->libraryFingerprint);
        if (stored && input.liveFingerprint) {
            candidate.similarity = domain::compareFingerprints(*input.liveFingerprint, *stored);
            if (candidate.similarity.verdict == FingerprintSimilarity::Verdict::Different) {
                fillBackup(advice, *byIdentifier);
                advice.state = StickBackupAdvice::State::DifferentLibrary;
                advice.matchedBy = StickBackupAdvice::MatchedBy::Identifier;
                advice.trackOverlap = candidate.similarity.trackOverlap;
                advice.cueOverlap = candidate.similarity.cueOverlap;
                advice.detail = "This stick's previous backup holds a different library.";
                return advice;
            }
        }
        // The library could not settle it (under five tracks, or unreadable). A label-and-size identifier is
        // the same on a look-alike stick, so alone it does not make this backup this stick's: no "the backup is
        // newer", no update offer (#294). Where the databases show this stick holds the backup, it is its own.
        // A volume's own identifier is certain.
        if (identifierIsOnlyLabelAndSize(input, *byIdentifier) && !holdsThisLibrary(input, *byIdentifier)) {
            candidate = {};
        }
    }
    if (candidate.backup == nullptr) {
        advice.state = StickBackupAdvice::State::BackUpNew;
        advice.detail = "No backup of this library yet.";
        return advice;
    }

    *matched = candidate.backup;
    fillBackup(advice, *candidate.backup);
    advice.matchedBy = candidate.matchedBy;
    advice.trackOverlap = candidate.similarity.trackOverlap;
    advice.cueOverlap = candidate.similarity.cueOverlap;
    if (backupIsCurrent(input, *candidate.backup)) {
        advice.state = StickBackupAdvice::State::Current;
        advice.detail = "Backup is up to date.";
    } else if (!holdsThisLibrary(input, *candidate.backup) && holdsNewerLibrary(input, *candidate.backup)) {
        advice.state = StickBackupAdvice::State::BehindBackup;
        advice.detail = "The backup holds a newer copy of this library than the stick.";
    } else if (!isComplete(*candidate.backup)
               && (holdsThisLibrary(input, *candidate.backup)
                   || input.catalogModifiedAtUnix == 0
                   || newerThan(candidate.backup->createdAtUnix, input.catalogModifiedAtUnix))) {
        advice.state = StickBackupAdvice::State::Outdated;
        advice.detail = candidate.backup->wholeLibraryFrom ? "The last update of this backup was not finished."
                                                           : "The last backup of this library is not complete.";
    } else if (!holdsThisLibrary(input, *candidate.backup)
               && (input.catalogModifiedAtUnix == 0
                   || (newerThan(libraryDate(*candidate.backup), input.catalogModifiedAtUnix)
                       && !newerThanReadBefore(input.catalogModifiedAtUnix, candidate.backup->catalogModifiedAtUnix)))) {
        // When the stick's library was last written is not known, or it was
        // before the backup was made, and the times of the library files do
        // not say which of the two came later.
        advice.state = StickBackupAdvice::State::Outdated;
        advice.newerUnknown = true;
        advice.detail = "The library is not the one in its last backup, and Seabass cannot tell which is newer. "
                        "Backing up can replace the one in the backup. To keep both, give the new backup a new name.";
    } else {
        advice.state = StickBackupAdvice::State::Outdated;
        advice.detail = candidate.similarity.verdict == FingerprintSimilarity::Verdict::SameCollectionDifferentState
                            ? "Same tracks as the backup, but the cues differ: update it to keep them."
                            : "The library has changed since its last backup.";
    }
    return advice;
}

// Empty stick: the newest peer library is what a backup stick would be
// created from.
void adviseClone(const StickBackupAdviceInput &input, StickBackupAdvice &advice)
{
    // Every peer, newest first, each with its own room check: the first is
    // the one-line offer, the whole list is what the stick list lets the
    // DJ pick from when there are two or more. The newest is not always
    // the wanted one: with a live stick and a test stick both plugged in,
    // the test stick is often the one written last.
    std::vector<const PeerStick *> peers;
    for (const PeerStick &peer : input.peers) {
        peers.push_back(&peer);
    }
    std::stable_sort(peers.begin(), peers.end(), [](const PeerStick *a, const PeerStick *b) {
        return a->catalogModifiedAtUnix > b->catalogModifiedAtUnix;
    });
    for (const PeerStick *peer : peers) {
        const bool enoughSpace = fitsOn(input.freeBytes, peer->usedBytes);
        SourceRef source = peerSource(*peer, enoughSpace);
        source.detail = enoughSpace ? "Copy " + peer->label + "'s library onto this stick."
                                    : "Not enough space on this stick for " + peer->label + "'s library.";
        advice.cloneSources.push_back(std::move(source));
    }
    if (!advice.cloneSources.empty()) {
        advice.cloneSource = advice.cloneSources.front();
    }
}

// Library stick: among the copies of the same library that are newer
// than this one, the newest. A peer wins a tie against the disk backup:
// it is live, the backup is a snapshot.
void adviseUpdate(const StickBackupAdviceInput &input, const StickBackupDescription *matched, StickBackupAdvice &advice)
{
    const std::uint64_t capacityBytes = input.usedBytes + input.freeBytes;
    const PeerStick *newestPeer = nullptr;
    for (const PeerStick &peer : input.peers) {
        if (!peerHasSameLibrary(input, peer) || peerInSync(input, peer)
            || !newerThan(peer.catalogModifiedAtUnix, input.catalogModifiedAtUnix)) {
            continue;
        }
        if (newestPeer == nullptr || peer.catalogModifiedAtUnix > newestPeer->catalogModifiedAtUnix) {
            newestPeer = &peer;
        }
    }
    const bool diskIsNewer = advice.state == StickBackupAdvice::State::BehindBackup && matched != nullptr;
    // The time of the library itself, on the drive and in the backup: a
    // backup made last may hold the older one of the two.
    const std::int64_t matchedLibraryAt = matched == nullptr ? 0
        : matched->catalogModifiedAtUnix > 0                 ? matched->catalogModifiedAtUnix
                                                             : matched->createdAtUnix;

    if (newestPeer != nullptr && (!diskIsNewer || !newerThan(matchedLibraryAt, newestPeer->catalogModifiedAtUnix))) {
        advice.updateSource = peerSource(*newestPeer, fitsOn(capacityBytes, newestPeer->usedBytes));
        // Diverged: the disk backup is the common ancestor, and both
        // copies moved away from it. The date of one that is not complete
        // says nothing about the library in it, so there the content decides.
        if (matched != nullptr && !holdsThisLibrary(input, *matched)
            && !backupMatchesCopy(newestPeer->databaseFingerprints, newestPeer->restoredDatabases,
                                  newestPeer->fingerprint, *matched)
            && (!isComplete(*matched)
                || (newerThan(input.catalogModifiedAtUnix, matchedLibraryAt)
                    && newerThan(newestPeer->catalogModifiedAtUnix, matchedLibraryAt)))) {
            advice.diverged = true;
        }
        advice.updateSource.detail =
            advice.diverged ? "Both this stick and " + newestPeer->label + " changed since the last backup: updating from "
                                  + newestPeer->label + " discards this stick's own changes."
                            : newestPeer->label + " holds a newer copy of this library.";
    } else if (diskIsNewer) {
        advice.updateSource = diskSource(*matched, fitsOn(capacityBytes, matched->archiveBytes));
        advice.updateSource.detail = "The backup holds a newer copy of this library than this stick.";
    }
    if (!advice.updateSource.enoughSpace) {
        advice.updateSource.detail = "Not enough space on this stick for " + advice.updateSource.label + "'s library.";
    }
}

}  // namespace

StickBackupAdvice adviseStickBackup(const StickBackupAdviceInput &input)
{
    const StickBackupDescription *matched = nullptr;
    StickBackupAdvice advice = adviseDiskBackup(input, &matched);
    if (input.hasLibrary) {
        adviseUpdate(input, matched, advice);
    } else {
        adviseClone(input, advice);
    }
    return advice;
}

StickDatabaseState readStickDatabaseState(const std::filesystem::path &stickRoot,
                                          const std::vector<StickBackupDescription> &backups, bool hasLibrary,
                                          const std::string &stickLabel)
{
    namespace sb = infrastructure::stick_backup;
    StickDatabaseState state;
    std::set<std::string> paths;
    for (const StickBackupDescription &backup : backups) {
        for (const auto &[path, hex] : backup.databaseFingerprints) {
            paths.insert(path);
        }
    }
    if (hasLibrary) {
        paths.insert(sb::archiveNameOf(infrastructure::engine::engineMainDatabasePath(std::filesystem::path())));
    }
    for (const std::string &path : paths) {
        if (const auto fingerprint = sb::fingerprintDbSet(stickRoot / pathFromUtf8(path))) {
            state.fingerprints[path] = fingerprint->toHex();
        }
    }
    state.restoredDatabases = sb::vouchedRestoredDatabases(stickRoot, stickLabel);
    return state;
}

std::string_view toString(StickBackupAdvice::State state)
{
    switch (state) {
    case StickBackupAdvice::State::NoBackups: return "no-backups";
    case StickBackupAdvice::State::Restore: return "restore";
    case StickBackupAdvice::State::BackUpNew: return "back-up-new";
    case StickBackupAdvice::State::Current: return "current";
    case StickBackupAdvice::State::Outdated: return "outdated";
    case StickBackupAdvice::State::BehindBackup: return "behind-backup";
    case StickBackupAdvice::State::DifferentLibrary: return "different-library";
    }
    return "no-backups";
}

std::string_view toString(StickBackupAdvice::MatchedBy matchedBy)
{
    switch (matchedBy) {
    case StickBackupAdvice::MatchedBy::None: return "none";
    case StickBackupAdvice::MatchedBy::Fingerprint: return "fingerprint";
    case StickBackupAdvice::MatchedBy::Identifier: return "identifier";
    case StickBackupAdvice::MatchedBy::Label: return "label";
    case StickBackupAdvice::MatchedBy::Newest: return "newest";
    }
    return "none";
}

std::string_view toString(StickBackupAdvice::SourceRef::Kind kind)
{
    switch (kind) {
    case StickBackupAdvice::SourceRef::Kind::None: return "none";
    case StickBackupAdvice::SourceRef::Kind::DiskBackup: return "disk-backup";
    case StickBackupAdvice::SourceRef::Kind::Stick: return "stick";
    }
    return "none";
}

}  // namespace seabass::application
