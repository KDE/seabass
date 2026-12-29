// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>
#include <tuple>
#include <vector>

#include "application/use_cases/advise_stick_backup.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/stick_backup/library_catalog_mtime.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "scratch_path.hpp"

using namespace seabass::application;
using namespace seabass::domain;

namespace
{

std::vector<Track> makeLibrary(std::size_t count, int seed)
{
    std::vector<Track> tracks;
    for (std::size_t i = 0; i < count; ++i) {
        Track track;
        track.title = "Track " + std::to_string(i + seed * 100000);
        track.artist = "Artist " + std::to_string((i + seed) % 7);
        track.durationSeconds = 180.0 + static_cast<double>(i % 200);
        CuePoint cue;
        cue.positionMs = 1000.0 * static_cast<double>(1 + i % 5);
        track.cues.push_back(cue);
        tracks.push_back(track);
    }
    return tracks;
}

StickBackupDescription makeBackup(const std::string &path, const std::string &identifier, const std::string &label,
                                  std::int64_t createdAt, const std::vector<Track> &library)
{
    StickBackupDescription backup;
    backup.archivePath = path;
    backup.stickIdentifier = identifier;
    backup.stickLabel = label;
    backup.createdAtUnix = createdAt;
    backup.catalogModifiedAtUnix = createdAt;  // made right after the library was written
    backup.libraryFingerprint = fingerprintLibrary(library).serialize();
    backup.databaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-" + path}};
    return backup;
}

using Peer = StickBackupAdviceInput::PeerStick;
using Kind = StickBackupAdvice::SourceRef::Kind;

Peer makePeer(const std::string &mount, const std::string &label, const std::vector<Track> &library,
              const std::string &dbHex, std::int64_t modifiedAt, std::uint64_t usedBytes)
{
    Peer peer;
    peer.mountPoint = mount;
    peer.label = label;
    peer.stickIdentifier = "uuid-" + label;
    peer.fingerprint = fingerprintLibrary(library);
    peer.databaseFingerprints = {{"PIONEER/rekordbox/export.pdb", dbHex}};
    peer.catalogModifiedAtUnix = modifiedAt;
    peer.usedBytes = usedBytes;
    return peer;
}

constexpr std::uint64_t GiB = 1024ull * 1024 * 1024;

// A backup, and then a change on a player: nothing offers to put the backup,
// or an older stick, over it.
void theNewestWorkIsNotWrittenOver()
{
    namespace fs = std::filesystem;
    namespace stick_backup = seabass::infrastructure::stick_backup;
    const fs::path root = seabass::testing::scratchRoot() / "advise-stick-player";
    fs::remove_all(root);
    const fs::path pdb = root / "stick" / "PIONEER" / "rekordbox" / "export.pdb";
    const std::int64_t now = static_cast<std::int64_t>(std::time(nullptr));
    const auto writtenAt = [&pdb](std::int64_t at) {
        fs::create_directories(pdb.parent_path());
        std::ofstream(pdb, std::ios::binary) << std::string(4096, 'o');
        fs::last_write_time(pdb, stick_backup::fromUnixSeconds(at));
    };
    const std::vector<Track> library = makeLibrary(300, 1);
    std::vector<Track> played = library;
    played.front().cues.front().positionMs += 500.0;

    writtenAt(now - 3600);
    BackupStickOptions options;
    options.stickRoot = root / "stick";
    options.archivePath = root / "backups" / "STICK.zip";
    options.stickIdentifier = "uuid-stick";
    options.stickLabel = "STICK";
    options.readLibraryFingerprint = [&library] { return fingerprintLibrary(library).serialize(); };
    assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete);

    StickBackupAdviceInput input;
    input.hasLibrary = true;
    input.stickIdentifier = "uuid-stick";
    input.liveFingerprint = fingerprintLibrary(played);
    input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-played"}};
    input.backups = {RestoreStickBackup::describe(options.archivePath)};
    assert(input.backups[0].catalogModifiedAtUnix == now - 3600 || input.backups[0].catalogModifiedAtUnix == now - 3601);
    const std::vector<Peer> second = {makePeer("/m/second", "SECOND", library, "db-second", now - 7200, GiB)};

    // An XDJ-RX2, which has no clock: 1 January 2017, 01:05.
    writtenAt(1'483'232'700);
    input.catalogModifiedAtUnix = stick_backup::libraryChangedAt(options.stickRoot, now);
    StickBackupAdvice advice = adviseStickBackup(input);
    std::cout << "changed on an RX2: " << toString(advice.state) << ": " << advice.detail << std::endl;
    assert(advice.state == StickBackupAdvice::State::Outdated && advice.updateSource.kind == Kind::None);
    assert(advice.newerUnknown && advice.detail.find("cannot tell which is newer") != std::string::npos);
    input.peers = second;
    assert(adviseStickBackup(input).updateSource.kind == Kind::None && "nor from a second stick");

    // A cue that leaves the date of the database as it was.
    input.peers.clear();
    writtenAt(now - 3600);
    input.catalogModifiedAtUnix = stick_backup::libraryChangedAt(options.stickRoot, now);
    advice = adviseStickBackup(input);
    assert(advice.state == StickBackupAdvice::State::Outdated && advice.updateSource.kind == Kind::None);

    // The older library of the two, with a time that can be right: offered.
    writtenAt(now - 2 * 86400);
    input.catalogModifiedAtUnix = stick_backup::libraryChangedAt(options.stickRoot, now);
    advice = adviseStickBackup(input);
    assert(advice.state == StickBackupAdvice::State::BehindBackup && advice.updateSource.kind == Kind::DiskBackup);
    input.backups.clear();
    input.peers = second;
    assert(adviseStickBackup(input).updateSource.kind == Kind::Stick);

    // The same file, read an hour, five and three quarters of it or a trip to
    // Tokyo earlier.
    input.backups = {RestoreStickBackup::describe(options.archivePath)};
    input.peers.clear();
    for (const std::int64_t shift : {3600, 3602, 3598, 20'700, 61'200}) {
        input.catalogModifiedAtUnix = input.backups[0].catalogModifiedAtUnix - shift;
        advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::Outdated && advice.updateSource.kind == Kind::None && advice.newerUnknown);
    }
    for (const std::int64_t later : {3000, 97'200}) {
        input.catalogModifiedAtUnix = input.backups[0].catalogModifiedAtUnix - later;
        assert(adviseStickBackup(input).state == StickBackupAdvice::State::BehindBackup);
    }
    fs::remove_all(root);
}

// A library stick with a changed catalog, whose backup was cancelled before
// the catalog was read, and kept: what the stick list says about it.
void cancelledAndKeptIsNotNewer()
{
    int failed = 0;
    const auto check = [&failed](bool ok, const char *what) {
        std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
        failed += ok ? 0 : 1;
    };
    namespace fs = std::filesystem;
    using seabass::infrastructure::stick_backup::BackupStatus;
    const fs::path root = seabass::testing::scratchRoot() / "advise-stick-backup";
    fs::remove_all(root);
    const auto write = [&root](const char *path, const std::string &content) {
        const fs::path file = root / "stick" / path;
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << content;
        // Last written a minute ago, before any backup here.
        fs::last_write_time(file, fs::last_write_time(file) - std::chrono::seconds(60));
    };
    write("Contents/a.mp3", "a");
    write("PIONEER/rekordbox/export.pdb", std::string(4096, 'o'));

    BackupStickOptions options;
    options.stickRoot = root / "stick";
    options.archivePath = root / "backups" / "STICK.zip";
    options.stickIdentifier = "uuid-stick";
    options.stickLabel = "STICK";
    options.readLibraryFingerprint = [] { return fingerprintLibrary(makeLibrary(300, 1)).serialize(); };
    const BackupStickOutcome whole = BackupStick::execute(options);
    assert(whole.status == BackupOutcomeStatus::Complete);

    StickBackupAdviceInput input;
    input.hasLibrary = true;
    input.stickIdentifier = "uuid-stick";
    input.catalogModifiedAtUnix = static_cast<std::int64_t>(std::time(nullptr)) - 120;
    input.liveFingerprint = fingerprintLibrary(makeLibrary(320, 1));
    input.backups = {RestoreStickBackup::describe(options.archivePath)};
    assert(input.backups[0].status == BackupStatus::Complete);
    // A complete backup written after the stick's library is a newer copy.
    assert(adviseStickBackup(input).state == StickBackupAdvice::State::BehindBackup);
    assert(adviseStickBackup(input).updateSource.kind == Kind::DiskBackup);

    write("Contents/b.mp3", "b");
    write("PIONEER/rekordbox/export.pdb", std::string(8192, 'n'));
    CancellationToken cancel;
    options.cancel = cancel;
    options.onProgress = [&cancel](const BackupProgress &progress) {
        if (progress.phase == BackupProgress::Phase::Reading && progress.filesDone == 1) {
            cancel.cancel();
        }
    };
    BackupStickOutcome cancelled = BackupStick::execute(options);
    assert(cancelled.pending);
    const BackupStickOutcome kept = cancelled.pending->keep();
    assert(kept.status == BackupOutcomeStatus::KeptPartial);
    cancelled.pending.reset();

    input.backups = {RestoreStickBackup::describe(options.archivePath)};
    assert(input.backups[0].status != BackupStatus::Complete);
    // The library changed after the first backup, and this one came a minute later.
    input.catalogModifiedAtUnix = static_cast<std::int64_t>(std::time(nullptr));
    input.backups[0].createdAtUnix += 60;
    StickBackupAdvice advice = adviseStickBackup(input);
    std::cout << "cancelled and kept: " << toString(advice.state) << ", update from " << toString(advice.updateSource.kind)
              << ": " << advice.detail << std::endl;
    assert(advice.updateSource.kind == Kind::None && "the stick has the newest library: never updated from this backup");
    assert(advice.state == StickBackupAdvice::State::Outdated);
    check(advice.detail == "The last update of this backup was not finished.", "right after it, the text is about the backup");

    // An unfinished update is as old as the library that is whole in it: not
    // newer than this stick, but newer than one last changed before that.
    const std::optional<std::int64_t> wholeFrom = input.backups[0].wholeLibraryFrom;
    assert(wholeFrom && *wholeFrom <= input.catalogModifiedAtUnix);
    const std::int64_t catalogModifiedAt = std::exchange(input.catalogModifiedAtUnix, *wholeFrom - 1000);
    check(adviseStickBackup(input).state == StickBackupAdvice::State::BehindBackup
              && adviseStickBackup(input).updateSource.modifiedAtUnix == *wholeFrom,
          "a stick from before that library is offered it, with its date");
    input.backups[0].wholeLibraryFrom = 0;
    check(adviseStickBackup(input).updateSource.kind == Kind::None, "its date not known: not offered");
    input.backups[0].wholeLibraryFrom = wholeFrom;
    input.catalogModifiedAtUnix = catalogModifiedAt;

    // Another stick with a newer copy, changed before that Keep as well: the
    // warning about this stick's own changes stays.
    input.peers = {makePeer("/media/peer", "PEER", makeLibrary(330, 1), "db-peer", input.catalogModifiedAtUnix + 30, GiB)};
    advice = adviseStickBackup(input);
    assert(advice.updateSource.kind == Kind::Stick);
    check(advice.diverged, "both sticks changed, then Keep: warned");
    input.liveFingerprint = fingerprintLibrary(makeLibrary(300, 1));
    advice = adviseStickBackup(input);
    assert(advice.updateSource.kind == Kind::Stick);
    check(!advice.diverged, "only the other stick changed: no warning");
    input.peers.clear();

    // A complete backup that matches as well is the one to go by.
    StickBackupDescription complete = input.backups[0];
    complete.archivePath = "/b/complete.zip";
    complete.status = BackupStatus::Complete;
    complete.createdAtUnix = 1000;
    input.backups.push_back(complete);
    advice = adviseStickBackup(input);
    check(advice.backupPath == "/b/complete.zip" && advice.state == StickBackupAdvice::State::Current,
          "incomplete beside complete: the complete one");
    input.backups.pop_back();
    assert(failed == 0);

    // Nor is it up to date when the stick's library is the one it recorded.
    input.liveFingerprint = fingerprintLibrary(makeLibrary(300, 1));
    advice = adviseStickBackup(input);
    assert(advice.state == StickBackupAdvice::State::Outdated);
    assert(advice.detail == "The last update of this backup was not finished.");
    input.backups[0].wholeLibraryFrom.reset();
    advice = adviseStickBackup(input);
    assert(advice.state == StickBackupAdvice::State::Outdated);
    assert(advice.detail == "The last backup of this library is not complete.");
    assert(advice.updateSource.kind == Kind::None);
    fs::remove_all(root);
}

}  // namespace

int main()
{
    theNewestWorkIsNotWrittenOver();
    cancelledAndKeptIsNotNewer();
    const std::vector<Track> libraryA = makeLibrary(300, 1);
    const std::vector<Track> libraryB = makeLibrary(300, 2);
    const StickBackupDescription backupA = makeBackup("/b/A.zip", "uuid-a", "STICKA", 200, libraryA);
    const StickBackupDescription backupB = makeBackup("/b/B.zip", "uuid-b", "STICKB", 100, libraryB);

    // Nothing in the folder.
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        assert(adviseStickBackup(input).state == StickBackupAdvice::State::NoBackups);
        StickBackupDescription broken;
        broken.error = "unreadable";
        input.backups = {broken};
        assert(adviseStickBackup(input).state == StickBackupAdvice::State::NoBackups);
    }

    // Empty stick: its own backup by identifier, else by label, else the newest.
    {
        StickBackupAdviceInput input;
        input.hasLibrary = false;
        input.backups = {backupA, backupB};
        input.stickIdentifier = "uuid-b";
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::Restore);
        assert(advice.matchedBy == StickBackupAdvice::MatchedBy::Identifier);
        assert(advice.backupPath == "/b/B.zip");

        input.stickIdentifier = "uuid-fresh-after-format";
        input.stickLabel = "STICKB";
        advice = adviseStickBackup(input);
        assert(advice.matchedBy == StickBackupAdvice::MatchedBy::Label);
        assert(advice.backupPath == "/b/B.zip");

        input.stickLabel = "NEW";
        advice = adviseStickBackup(input);
        assert(advice.matchedBy == StickBackupAdvice::MatchedBy::Newest);
        assert(advice.backupPath == "/b/A.zip");

        // Made before #660: "_" for the space. The real name goes first.
        input.stickLabel = "STICK B";
        input.backups[1].stickLabel = "STICK_B";
        advice = adviseStickBackup(input);
        assert(advice.matchedBy == StickBackupAdvice::MatchedBy::Label && advice.backupPath == "/b/B.zip");
        input.backups[0].stickLabel = "STICK_B";
        input.backups[1].stickLabel = "STICK B";
        assert(adviseStickBackup(input).backupPath == "/b/B.zip");
    }

    // Empty stick: one that lacks its catalog comes after the others, one
    // that is merely not complete does not.
    {
        StickBackupDescription newest = backupA;
        newest.status = seabass::infrastructure::stick_backup::BackupStatus::PartialSkipped;
        StickBackupAdviceInput input;
        input.hasLibrary = false;
        input.backups = {newest, backupB};
        assert(adviseStickBackup(input).backupPath == "/b/A.zip");
        input.backups[0].lacksCatalog = true;
        assert(adviseStickBackup(input).backupPath == "/b/B.zip");
        // This stick's own is still better than another stick's, and it is said.
        input.stickIdentifier = "uuid-a";
        assert(adviseStickBackup(input).backupPath == "/b/A.zip");
        assert(adviseStickBackup(input).detail == "This stick's own backup has its music, but not its whole library.");
        assert(adviseStickBackup(input).backupLacksCatalog);
        input.backups = {input.backups[0]};
        input.stickIdentifier = "uuid-fresh-after-format";
        input.stickLabel = "STICKA";
        assert(adviseStickBackup(input).backupPath == "/b/A.zip");
        assert(adviseStickBackup(input).detail == "The backup with this stick's name has its music, but not its whole library.");
        input.stickLabel = "NEW";
        assert(adviseStickBackup(input).backupPath == "/b/A.zip");
        assert(adviseStickBackup(input).detail == "The newest backup has its stick's music, but not its whole library.");
    }

    // A stick labelled with a space was identified as "<label>-<size>" on
    // Linux before the fix; its backup under that identifier is still its
    // own, and not the other "Stick 1" listed first.
    {
        const StickBackupDescription otherStick1 = makeBackup("/b/other.zip", "Stick 1-2000", "Stick 1", 300, libraryB);
        const StickBackupDescription ownOld = makeBackup("/b/mine.zip", "Stick 1-1000", "Stick 1", 100, libraryA);
        StickBackupAdviceInput input;
        input.hasLibrary = false;
        input.backups = {otherStick1, ownOld};
        input.stickIdentifier = "ABCD-1234";
        input.legacyStickIdentifier = "Stick 1-1000";
        input.stickLabel = "Stick 1";
        StickBackupAdvice advice = adviseStickBackup(input);
        std::cout << "legacy identifier: matched " << toString(advice.matchedBy) << ", " << advice.backupPath << "\n";
        assert(advice.matchedBy == StickBackupAdvice::MatchedBy::Identifier);
        assert(advice.backupPath == "/b/mine.zip");
    }

    // The same library on a different stick (re-imported, new UUID): found
    // by content, current when the database fingerprint still matches.
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.stickIdentifier = "uuid-other";
        input.liveFingerprint = fingerprintLibrary(libraryB);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-/b/B.zip"}};
        input.backups = {backupA, backupB};
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::Current);
        assert(advice.matchedBy == StickBackupAdvice::MatchedBy::Fingerprint);
        assert(advice.backupPath == "/b/B.zip");
        assert(advice.trackOverlap == 1.0);

        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-changed"}};
        advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::Outdated);
        assert(advice.backupPath == "/b/B.zip");
    }

    // A rekordbox-only edit that never touches the database the backup
    // captured must still make the backup read as outdated: the database
    // fingerprint alone is not proof of "unchanged" when the content
    // fingerprint disagrees.
    {
        std::vector<Track> libraryBEditedCue = libraryB;
        libraryBEditedCue.front().cues.front().positionMs += 500.0;

        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.stickIdentifier = "uuid-other";
        input.liveFingerprint = fingerprintLibrary(libraryBEditedCue);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-/b/B.zip"}};  // unchanged database
        input.backups = {backupA, backupB};
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.state != StickBackupAdvice::State::Current);
    }

    // Grown since the backup: still that backup, outdated.
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(makeLibrary(400, 2));
        input.backups = {backupA, backupB};
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::Outdated);
        assert(advice.matchedBy == StickBackupAdvice::MatchedBy::Fingerprint);
        assert(advice.backupPath == "/b/B.zip");
    }

    // A library nobody has backed up.
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(makeLibrary(300, 3));
        input.backups = {backupA, backupB};
        assert(adviseStickBackup(input).state == StickBackupAdvice::State::BackUpNew);
    }

    // The stick that backup A came from now carries library B: a different
    // library, but B's own backup wins over the identifier.
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.stickIdentifier = "uuid-a";
        input.liveFingerprint = fingerprintLibrary(libraryB);
        input.backups = {backupA, backupB};
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.matchedBy == StickBackupAdvice::MatchedBy::Fingerprint);
        assert(advice.backupPath == "/b/B.zip");

        input.liveFingerprint = fingerprintLibrary(makeLibrary(300, 4));
        advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::DifferentLibrary);
        assert(advice.backupPath == "/b/A.zip");
    }

    // An old backup without a content fingerprint: the identifier decides,
    // and the database fingerprint says whether it is current.
    {
        StickBackupDescription old = backupA;
        old.libraryFingerprint.clear();
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.stickIdentifier = "uuid-a";
        input.liveFingerprint = fingerprintLibrary(libraryA);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-/b/A.zip"}};
        input.backups = {old};
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::Current);
        assert(advice.matchedBy == StickBackupAdvice::MatchedBy::Identifier);
    }

    // Same tracks but the cues were lost: outdated with a cue-specific hint.
    {
        std::vector<Track> noCues = libraryA;
        for (Track &track : noCues) {
            track.cues.clear();
        }
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(noCues);
        input.catalogModifiedAtUnix = 500;
        input.backups = {backupA};
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::Outdated);
        assert(advice.detail.find("cues") != std::string::npos);
    }

    // ---- Peer sticks: creating a backup stick from another stick ----

    // An empty stick next to a stick with a library: clone from it, even
    // when the backup folder is empty. The newest peer wins; the clone
    // must fit.
    {
        StickBackupAdviceInput input;
        input.hasLibrary = false;
        input.freeBytes = 64 * GiB;
        input.peers = {makePeer("/m/old", "OLD", libraryA, "db-old", 100, 20 * GiB),
                       makePeer("/m/new", "NEW", libraryB, "db-new", 200, 20 * GiB)};
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::NoBackups);
        assert(advice.cloneSource.kind == Kind::Stick);
        assert(advice.cloneSource.label == "NEW");
        assert(advice.cloneSource.mountPoint == "/m/new");
        assert(advice.cloneSource.modifiedAtUnix == 200);
        assert(advice.cloneSource.enoughSpace);
        assert(advice.cloneSource.usedBytes == 20 * GiB);
        assert(advice.updateSource.kind == Kind::None);
        // Every peer is on offer, newest first, so the stick list can ask
        // which to copy (the newest is not always the wanted one).
        assert(advice.cloneSources.size() == 2);
        assert(advice.cloneSources[0].label == "NEW" && advice.cloneSources[1].label == "OLD");
        assert(advice.cloneSources[1].mountPoint == "/m/old" && advice.cloneSources[1].modifiedAtUnix == 100);
        assert(advice.cloneSources[1].detail == "Copy OLD's library onto this stick.");

        // Room is judged per candidate: the older stick's smaller library
        // still fits when the newest one does not.
        input.peers[0].usedBytes = 10 * GiB;
        input.freeBytes = 20 * GiB;  // no room for NEW's 20 GiB plus the 64 MiB margin
        advice = adviseStickBackup(input);
        assert(advice.cloneSource.kind == Kind::Stick);
        assert(!advice.cloneSource.enoughSpace);
        assert(advice.cloneSource.detail.find("Not enough space") != std::string::npos);
        assert(advice.cloneSources[0].label == "NEW" && !advice.cloneSources[0].enoughSpace);
        assert(advice.cloneSources[1].label == "OLD" && advice.cloneSources[1].enoughSpace);
        input.peers[0].usedBytes = 20 * GiB;

        input.freeBytes = 0;  // unknown never blocks
        advice = adviseStickBackup(input);
        assert(advice.cloneSource.enoughSpace);

        // With backups on disk too, the restore advice stays as it was.
        input.backups = {backupA, backupB};
        advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::Restore);
        assert(advice.cloneSource.label == "NEW");
    }

    // No peers: nothing to clone from.
    {
        StickBackupAdviceInput input;
        input.hasLibrary = false;
        assert(adviseStickBackup(input).cloneSource.kind == Kind::None);
    }

    // ---- Peer sticks: updating this stick from a newer copy ----

    // Same library on a peer, peer's catalog newer and its database
    // different: update from the peer. Older or equal (within the 2 s FAT
    // tolerance) or in sync: nothing.
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(libraryB);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-mine"}};
        input.catalogModifiedAtUnix = 500;
        input.usedBytes = 20 * GiB;
        input.freeBytes = 40 * GiB;
        input.peers = {makePeer("/m/peer", "PEER", libraryB, "db-peer", 1000, 20 * GiB)};
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::NoBackups);
        assert(advice.updateSource.kind == Kind::Stick);
        assert(advice.updateSource.label == "PEER");
        assert(advice.updateSource.mountPoint == "/m/peer");
        assert(advice.updateSource.enoughSpace);
        assert(!advice.diverged);
        assert(advice.cloneSource.kind == Kind::None);

        input.catalogModifiedAtUnix = 1500;  // this stick is the newest copy
        assert(adviseStickBackup(input).updateSource.kind == Kind::None);

        input.catalogModifiedAtUnix = 999;  // within tolerance: the same time
        assert(adviseStickBackup(input).updateSource.kind == Kind::None);

        input.catalogModifiedAtUnix = 500;
        input.peers[0].databaseFingerprints = input.liveDatabaseFingerprints;  // in sync despite the mtime
        assert(adviseStickBackup(input).updateSource.kind == Kind::None);

        // A clone of the peer whose database a restore changed after
        // writing it (covers made label-proof): in sync while this stick's
        // record says its database is what the restore made of the peer's,
        // and not once either side has been written since.
        input.peers[0].databaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-peer"}};
        input.restoredDatabases = {{"PIONEER/rekordbox/export.pdb", {"db-peer", "db-mine", {}}}};
        assert(adviseStickBackup(input).updateSource.kind == Kind::None);
        input.restoredDatabases = {{"PIONEER/rekordbox/export.pdb", {"db-older", "db-mine", {}}}};
        assert(adviseStickBackup(input).updateSource.kind == Kind::Stick);
        input.restoredDatabases = {{"PIONEER/rekordbox/export.pdb", {"db-peer", "db-mine-before", {}}}};
        assert(adviseStickBackup(input).updateSource.kind == Kind::Stick);
        // The record on the peer's side reads the same way round.
        input.restoredDatabases.clear();
        input.peers[0].restoredDatabases = {{"PIONEER/rekordbox/export.pdb", {"db-mine", "db-peer", {}}}};
        assert(adviseStickBackup(input).updateSource.kind == Kind::None);
        input.peers[0].restoredDatabases.clear();

        // The fingerprint is little more than a count of the writes: what a
        // restore made of an older database can have the one the peer's got
        // since. The record says which database it was made of.
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-peer"}};
        input.restoredDatabases = {{"PIONEER/rekordbox/export.pdb", {"db-older", "db-peer", {}}}};
        assert(adviseStickBackup(input).updateSource.kind == Kind::Stick);
        // Two clones of one database are the same, two of different ones not.
        input.peers[0].restoredDatabases = {{"PIONEER/rekordbox/export.pdb", {"db-older", "db-peer", {}}}};
        assert(adviseStickBackup(input).updateSource.kind == Kind::None);
        input.peers[0].restoredDatabases = {{"PIONEER/rekordbox/export.pdb", {"db-newer", "db-peer", {}}}};
        assert(adviseStickBackup(input).updateSource.kind == Kind::Stick);
        input.restoredDatabases.clear();
        input.peers[0].restoredDatabases.clear();
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-mine"}};

        input.catalogModifiedAtUnix = 0;  // unknown: no ordering, no offer
        assert(adviseStickBackup(input).updateSource.kind == Kind::None);
    }

    // Backups with the same tracks and cues, newest first (#526): the one the
    // stick holds, unless a complete one has newer library files.
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(libraryB);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-/b/own.zip"}};
        input.catalogModifiedAtUnix = 1000;
        StickBackupDescription clones = makeBackup("/b/clone.zip", "uuid-clone", "CLONE", 3000, libraryB);
        clones.catalogModifiedAtUnix = 1000;
        StickBackupDescription newer = makeBackup("/b/newer.zip", "uuid-newer", "NEWER", 2500, libraryB);
        newer.catalogModifiedAtUnix = 2400;
        StickBackupDescription own = makeBackup("/b/own.zip", "uuid-own", "OWN", 2000, libraryB);
        own.catalogModifiedAtUnix = 1000;
        const auto picks = [&input](std::vector<StickBackupDescription> backups, StickBackupAdvice::State state) {
            input.backups = std::move(backups);
            const StickBackupAdvice advice = adviseStickBackup(input);
            assert(advice.state == state);
            return advice.backupLabel;
        };
        assert(picks({clones, own}, StickBackupAdvice::State::Current) == "OWN");
        assert(picks({clones, newer, own}, StickBackupAdvice::State::BehindBackup) == "NEWER");
        assert(picks({newer, own}, StickBackupAdvice::State::BehindBackup) == "NEWER");
        // Two the stick holds: the newest.
        StickBackupDescription again = own;
        again.stickLabel = "AGAIN";
        assert(picks({again, own}, StickBackupAdvice::State::Current) == "AGAIN");
        // One that did not finish is never the newer library, and the stick's
        // own that did not finish is named before a clone's.
        newer.status = seabass::infrastructure::stick_backup::BackupStatus::PartialSkipped;
        assert(picks({newer, own}, StickBackupAdvice::State::Current) == "OWN");
        own.status = seabass::infrastructure::stick_backup::BackupStatus::PartialSkipped;
        assert(picks({clones, own}, StickBackupAdvice::State::Outdated) == "OWN");
    }

    // The stick was edited after its own backup, and an older clone of it was
    // backed up after that: the backup made last holds the older library, and
    // must not go over the edits (#526).
    for (const bool cuesDiffer : {false, true}) {
        std::vector<Track> edited = libraryB;
        if (cuesDiffer) {
            // Every cue: a few moved ones still read as the same state.
            for (Track &track : edited) {
                for (auto &cue : track.cues) {
                    cue.positionMs += 500.0;
                }
            }
        }
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(edited);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-edited"}};
        input.catalogModifiedAtUnix = 1400;
        StickBackupDescription clones = makeBackup("/b/clone.zip", "uuid-clone", "CLONE", 1500, libraryB);
        clones.catalogModifiedAtUnix = 800;
        StickBackupDescription own = makeBackup("/b/own.zip", "uuid-own", "OWN", 900, libraryB);
        own.catalogModifiedAtUnix = 800;
        input.backups = {clones, own};
        StickBackupAdvice advice = adviseStickBackup(input);
        std::cout << "edited, then its clone backed up" << (cuesDiffer ? ", other cues" : "") << ": "
                  << toString(advice.state) << ", " << advice.detail << std::endl;
        assert(advice.state == StickBackupAdvice::State::Outdated);
        assert(advice.updateSource.kind == Kind::None);
        assert(!advice.newerUnknown);
        assert(advice.detail.find(cuesDiffer ? "the cues differ" : "has changed since its last backup") != std::string::npos);

        // The same time to within what FAT keeps, or not known: no update
        // is offered, and that it cannot be told is said.
        for (const std::int64_t libraryAt : {1400, 1402, 1398, 0}) {
            input.backups[0].catalogModifiedAtUnix = libraryAt;
            advice = adviseStickBackup(input);
            assert(advice.state == StickBackupAdvice::State::Outdated);
            assert(advice.updateSource.kind == Kind::None);
            assert(advice.newerUnknown);
            assert(advice.detail
                   == "The library is not the one in its last backup, and Seabass cannot tell which is newer. "
                      "Backing up can replace the one in the backup. To keep both, give the new backup a new name.");
        }
        input.backups[0].catalogModifiedAtUnix = 1403;
        assert(adviseStickBackup(input).state == StickBackupAdvice::State::BehindBackup);
        assert(adviseStickBackup(input).updateSource.kind == Kind::DiskBackup);

        // Beside a stick with a newer library than that backup, which was
        // made after it: the stick.
        input.catalogModifiedAtUnix = 700;
        input.backups[0].catalogModifiedAtUnix = 800;
        input.peers = {makePeer("/m/peer", "PEER", libraryB, "db-peer", 1200, 0)};
        advice = adviseStickBackup(input);
        assert(advice.updateSource.kind == Kind::Stick);
        assert(!advice.diverged);
        // And with this stick edited since too, its changes would be lost:
        // warned, though the backup was made after both.
        input.catalogModifiedAtUnix = 1100;
        advice = adviseStickBackup(input);
        assert(advice.updateSource.kind == Kind::Stick);
        assert(advice.diverged);
    }

    // The stick holds its backup of today; its library was written while the
    // player's clock was wrong, and looks older than last week's.
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(libraryB);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-/b/today.zip"}};
        input.catalogModifiedAtUnix = 500;
        StickBackupDescription today = makeBackup("/b/today.zip", "uuid-own", "OWN", 3000, libraryB);
        today.catalogModifiedAtUnix = 500;
        StickBackupDescription lastWeek = makeBackup("/b/lastweek.zip", "uuid-own", "OWN", 2000, libraryB);
        lastWeek.catalogModifiedAtUnix = 1900;
        input.backups = {today, lastWeek};
        assert(adviseStickBackup(input).state == StickBackupAdvice::State::Current);
        assert(adviseStickBackup(input).backupPath == "/b/today.zip");
        // Another stick's from then can be the newer one all the same.
        input.backups[1].stickIdentifier = "uuid-clone";
        assert(adviseStickBackup(input).state == StickBackupAdvice::State::BehindBackup);
    }

    // A stick a clone wrote, whose database the clone changed after
    // writing it: current against the backup while the database is still
    // what the clone left, and outdated (exactly as without a record) once
    // anything has written it since. A record about another state of the
    // backup vouches for nothing.
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(libraryB);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-clone"}};
        input.catalogModifiedAtUnix = 1000;
        input.backups = {makeBackup("/b/B.zip", "uuid-source", "SOURCE", 1000, libraryB)};
        assert(adviseStickBackup(input).state == StickBackupAdvice::State::Outdated);
        input.restoredDatabases = {{"PIONEER/rekordbox/export.pdb", {"db-/b/B.zip", "db-clone", {}}}};
        assert(adviseStickBackup(input).state == StickBackupAdvice::State::Current);

        // The content decides between two backups of one fingerprint, where
        // both sides know it (#530).
        for (const auto &[noted, held, state] : std::vector<std::tuple<std::string, std::string, StickBackupAdvice::State>>{
                 {"content", "content", StickBackupAdvice::State::Current},
                 {"content", "other", StickBackupAdvice::State::Outdated},
                 {"", "other", StickBackupAdvice::State::Current},
                 {"content", "", StickBackupAdvice::State::Current}}) {
            StickBackupAdviceInput two = input;
            two.restoredDatabases = {{"PIONEER/rekordbox/export.pdb", {"db-/b/B.zip", "db-clone", {}, "clone", "CLONE", noted}}};
            if (!held.empty()) {
                two.backups[0].databaseContents = {{"PIONEER/rekordbox/export.pdb", held}};
            }
            assert(adviseStickBackup(two).state == state);
        }

        // Its own backup, taken after: the fingerprint the clone has now, and
        // its content. Without both it is another database, or not known.
        StickBackupAdviceInput own = input;
        own.stickLabel = "CLONE";
        own.backups = {makeBackup("/b/C.zip", "uuid-clone", "CLONE", 1000, libraryB)};
        own.backups[0].databaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-clone"}};
        own.restoredDatabases = {{"PIONEER/rekordbox/export.pdb", {"db-/b/B.zip", "db-clone", {}, "content", "CLONE"}}};
        const auto stateWith = [&own](const std::string &content, const std::string &label) {
            own.backups[0].stickLabel = label;
            own.backups[0].databaseContents.clear();
            if (!content.empty()) {
                own.backups[0].databaseContents = {{"PIONEER/rekordbox/export.pdb", content}};
            }
            return adviseStickBackup(own).state;
        };
        assert(stateWith("content", "CLONE") == StickBackupAdvice::State::Current);
        assert(stateWith("content", "RENAMED") == StickBackupAdvice::State::Current);
        assert(stateWith("other", "CLONE") == StickBackupAdvice::State::Outdated);
        assert(stateWith("", "CLONE") == StickBackupAdvice::State::Current);
        assert(stateWith("", "SOURCE") == StickBackupAdvice::State::Outdated);
        own.backups[0].databaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-clone-before"}};
        assert(stateWith("", "CLONE") == StickBackupAdvice::State::Outdated && "an older backup of its own");
        own.backups[0].databaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-clone"}};
        own.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-written-since"}};
        assert(stateWith("content", "CLONE") == StickBackupAdvice::State::Outdated);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-written-since"}};
        assert(adviseStickBackup(input).state == StickBackupAdvice::State::Outdated);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-clone"}};
        input.restoredDatabases = {{"PIONEER/rekordbox/export.pdb", {"db-/b/A.zip", "db-clone", {}}}};
        assert(adviseStickBackup(input).state == StickBackupAdvice::State::Outdated);
        std::cout << "a clone's record: current while the database is what the clone left" << std::endl;
    }

    // A stick with both an Engine and a rekordbox catalog: a rekordbox-only
    // cue edit never touches Engine's own database files, so matching
    // database fingerprints alone must not be read as "in sync" while the
    // overall content fingerprint has moved.
    {
        std::vector<Track> libraryBEditedCue = libraryB;
        libraryBEditedCue.front().cues.front().positionMs += 500.0;

        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(libraryB);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-mine"}};
        input.catalogModifiedAtUnix = 500;
        input.peers = {makePeer("/m/peer", "PEER", libraryBEditedCue, "db-mine", 1000, 20 * GiB)};
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.updateSource.kind == Kind::Stick);
        assert(advice.updateSource.label == "PEER");
    }

    // The library must fit on this stick's whole volume for an update.
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(libraryB);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-mine"}};
        input.catalogModifiedAtUnix = 500;
        input.usedBytes = 10 * GiB;
        input.freeBytes = 5 * GiB;
        input.peers = {makePeer("/m/peer", "PEER", libraryB, "db-peer", 1000, 20 * GiB)};
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.updateSource.kind == Kind::Stick);
        assert(!advice.updateSource.enoughSpace);
    }

    // A peer with a different library is never an update source (but an
    // empty stick would still clone it).
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(libraryB);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-mine"}};
        input.catalogModifiedAtUnix = 500;
        input.peers = {makePeer("/m/peer", "PEER", libraryA, "db-peer", 1000, 20 * GiB)};
        assert(adviseStickBackup(input).updateSource.kind == Kind::None);
    }

    // Rekordbox-only sticks carry no database fingerprint: the content
    // fingerprint decides "in sync".
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(libraryB);
        input.catalogModifiedAtUnix = 500;
        Peer peer = makePeer("/m/peer", "PEER", libraryB, "", 1000, 0);
        peer.databaseFingerprints.clear();
        input.peers = {peer};
        assert(adviseStickBackup(input).updateSource.kind == Kind::None);  // identical content

        input.peers[0].fingerprint = fingerprintLibrary(makeLibrary(310, 2));  // grown on the peer
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.updateSource.kind == Kind::Stick);
    }

    // ---- The disk backup as the newer copy ----

    // The backup was taken from another stick after this one was last
    // written: behind the backup, update the stick from it. Written
    // after the backup: outdated as before.
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(libraryB);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-mine"}};
        input.backups = {backupA, backupB};  // B.zip created at 100
        input.catalogModifiedAtUnix = 50;
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::BehindBackup);
        assert(advice.backupPath == "/b/B.zip");
        assert(advice.updateSource.kind == Kind::DiskBackup);
        assert(advice.updateSource.backupPath == "/b/B.zip");
        assert(advice.updateSource.label == "STICKB");
        assert(advice.updateSource.modifiedAtUnix == 100);
        assert(!advice.diverged);

        input.catalogModifiedAtUnix = 500;
        advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::Outdated);
        assert(advice.updateSource.kind == Kind::None);

        input.catalogModifiedAtUnix = 0;  // unknown: the old behaviour
        advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::Outdated);

        // In sync with the backup: current, whatever the clocks say.
        input.catalogModifiedAtUnix = 50;
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-/b/B.zip"}};
        advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::Current);
        assert(advice.updateSource.kind == Kind::None);
    }

    // ---- Newest copy wins between the backup and a peer; peers win ties ----
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(libraryB);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-mine"}};
        input.backups = {backupB};  // created at 100
        input.catalogModifiedAtUnix = 50;
        input.peers = {makePeer("/m/peer", "PEER", libraryB, "db-peer", 200, 0)};
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.updateSource.kind == Kind::Stick);
        assert(advice.state == StickBackupAdvice::State::BehindBackup);

        input.peers[0].catalogModifiedAtUnix = 100;  // tie
        assert(adviseStickBackup(input).updateSource.kind == Kind::Stick);

        input.peers[0].catalogModifiedAtUnix = 80;  // backup newer than the peer
        advice = adviseStickBackup(input);
        assert(advice.updateSource.kind == Kind::DiskBackup);
        assert(advice.updateSource.backupPath == "/b/B.zip");
    }

    // ---- Divergence: both copies moved away from the common backup ----
    {
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.liveFingerprint = fingerprintLibrary(libraryB);
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-mine"}};
        input.backups = {backupB};  // created at 100, db-/b/B.zip
        input.catalogModifiedAtUnix = 200;
        input.peers = {makePeer("/m/peer", "PEER", libraryB, "db-peer", 300, 0)};
        StickBackupAdvice advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::Outdated);
        assert(advice.updateSource.kind == Kind::Stick);
        assert(advice.diverged);
        assert(advice.updateSource.detail.find("discards") != std::string::npos);

        // This stick still matches the backup: a plain fast-forward.
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-/b/B.zip"}};
        advice = adviseStickBackup(input);
        assert(advice.state == StickBackupAdvice::State::Current);
        assert(advice.updateSource.kind == Kind::Stick);
        assert(!advice.diverged);

        // The peer still matches the backup, this stick moved on: the
        // peer is not newer, nothing to update from.
        input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-mine"}};
        input.peers[0].databaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-/b/B.zip"}};
        input.peers[0].catalogModifiedAtUnix = 100;
        advice = adviseStickBackup(input);
        assert(advice.updateSource.kind == Kind::None);
        assert(!advice.diverged);
    }

    // Two look-alike sticks (#294): the same label and size, so the same label-and-size identifier, and
    // libraries too small (or unreadable) for the fingerprints to tell them apart. The other stick's
    // backup is newer than this stick's catalog. Nothing may call it this stick's backup: no "the backup
    // is newer", no update offer. A volume's own identifier is certain, so there it is this stick's.
    {
        const std::vector<Track> otherStick = makeLibrary(3, 7);
        const StickBackupDescription lookAlike = makeBackup("/lookalike/STICK.zip", "STICK-8000000000", "STICK", 4000000000, otherStick);
        const StickBackupDescription byUuid = makeBackup("/uuid/STICK.zip", "uuid-STICK", "STICK", 4000000000, otherStick);
        const std::int64_t stickCatalog = 1000;

        for (const bool readable : {true, false}) {
            StickBackupAdviceInput input;
            input.hasLibrary = true;
            input.stickLabel = "STICK";
            input.catalogModifiedAtUnix = stickCatalog;
            if (readable) {
                input.liveFingerprint = fingerprintLibrary(makeLibrary(3, 8));  // under five tracks: Unknown
            }

            input.stickIdentifier = "uuid-STICK";  // the control: a volume's own identifier is this stick's own
            input.backups = {byUuid};
            const StickBackupAdvice certain = adviseStickBackup(input);
            assert(certain.state == StickBackupAdvice::State::BehindBackup);
            assert(certain.updateSource.kind == Kind::DiskBackup);

            input.stickIdentifier = "STICK-8000000000";
            input.backups = {lookAlike};
            const StickBackupAdvice weak = adviseStickBackup(input);
            assert(weak.state != StickBackupAdvice::State::BehindBackup);
            assert(weak.updateSource.kind == Kind::None);
            assert(weak.backupPath.empty());

            // The same look-alike backup found by the legacy identifier of a stick that has a UUID now.
            input.stickIdentifier = "uuid-STICK";
            input.legacyStickIdentifier = "STICK-8000000000";
            const StickBackupAdvice legacy = adviseStickBackup(input);
            assert(legacy.state != StickBackupAdvice::State::BehindBackup);
            assert(legacy.updateSource.kind == Kind::None);
        }

        // This stick's own backup under the label-and-size identifier, exactly up to date: the databases
        // show the stick holds it, so it is still found and still current.
        {
            StickBackupAdviceInput input;
            input.hasLibrary = true;
            input.stickIdentifier = "STICK-8000000000";
            input.stickLabel = "STICK";
            input.catalogModifiedAtUnix = 5000000000;
            input.liveFingerprint = fingerprintLibrary(otherStick);
            input.liveDatabaseFingerprints = {{"PIONEER/rekordbox/export.pdb", "db-/lookalike/STICK.zip"}};
            input.backups = {lookAlike};
            const StickBackupAdvice own = adviseStickBackup(input);
            assert(own.state == StickBackupAdvice::State::Current);
            assert(own.backupPath == "/lookalike/STICK.zip");
        }

        // An empty stick: the look-alike's backup may be offered, but not as "this stick's own".
        {
            StickBackupAdviceInput input;
            input.hasLibrary = false;
            input.stickIdentifier = "STICK-8000000000";
            input.stickLabel = "STICK";
            input.backups = {lookAlike};
            const StickBackupAdvice empty = adviseStickBackup(input);
            assert(empty.state == StickBackupAdvice::State::Restore);
            assert(empty.detail.find("own backup") == std::string::npos);
        }
    }

    // ---- toString round trips for the new values ----
    assert(toString(StickBackupAdvice::State::BehindBackup) == "behind-backup");
    assert(toString(Kind::None) == "none");
    assert(toString(Kind::DiskBackup) == "disk-backup");
    assert(toString(Kind::Stick) == "stick");

    std::cout << "All advise_stick_backup tests passed." << std::endl;
    return 0;
}
