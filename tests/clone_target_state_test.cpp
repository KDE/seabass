// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What the stick list says about a clone's target, end to end: a real
// clone onto a stick with another label (whose covers are made
// label-proof after the copy, #101), then the same advice the stick list
// computes, read off both sticks with the app's own reader.
//
// Round 12 of the rig (C1, C2): right after a clone the target read as
// behind its own backup ("1 file to write", "update from disk-backup"),
// because the cover step changed the m.db the backup's fingerprint names,
// and every further clone wrote the backup's m.db back and copied the
// covers again.

#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "application/use_cases/advise_stick_backup.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/clone_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "application/use_cases/vacuum_stick_backup.hpp"
#include "domain/library_fingerprint.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/stick_backup/library_catalog_mtime.hpp"
#include "infrastructure/stick_backup/restored_databases.hpp"
#include "infrastructure/stick_backup/sqlite_db_set.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "scratch_path.hpp"
#include "stick_fixture.hpp"

using namespace seabass::application;
using namespace seabass::test_fixture;
namespace fs = std::filesystem;
namespace sb = seabass::infrastructure::stick_backup;
using State = StickBackupAdvice::State;
using Kind = StickBackupAdvice::SourceRef::Kind;

namespace
{

// The library's content fingerprint, the same on both sticks: tracks and
// cues are not what this is about, the Engine database's bytes are.
std::string libraryFingerprint()
{
    std::vector<seabass::domain::Track> tracks;
    for (int i = 0; i < 5; ++i) {
        seabass::domain::Track track;
        track.title = "Track " + std::to_string(i);
        track.artist = "Artist";
        track.durationSeconds = 200.0 + i;
        tracks.push_back(track);
    }
    return seabass::domain::fingerprintLibrary(tracks).serialize();
}

std::int64_t now()
{
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

void setMtime(const fs::path &file, std::int64_t unix)
{
    fs::last_write_time(file, sb::fromUnixSeconds(unix));
}

struct Fixture
{
    fs::path root;
    fs::path source;
    fs::path backups;
    fs::path target;
    CloneStickOptions options;
    std::vector<std::int64_t> linkedTracks;

    explicit Fixture(const std::string &name)
        : root(seabass::testing::scratchRoot() / ("seabass_clone_target_state_test_" + name)), source(root / "SOURCE"),
          backups(root / "Seabass Backups"), target(root / "TARGET")
    {
        fs::remove_all(root);
        writeFile(source / "Contents" / "a.mp3", pseudoRandom(90'000, 1), 1'700'000'000);
        writeFile(source / "PIONEER" / "rekordbox" / "export.pdb", pseudoRandom(4096, 4), 1'700'000'003);
        createEngineDb(mdb(source));
        // Four covers on a player's links to the source's name, three
        // with their image on the stick.
        linkedTracks = plantPlayerCoverLinks(source, "SOURCE", 4, 3);
        setMtime(mdb(source), 1'700'000'300);
        fs::create_directories(target);
        fs::create_directories(backups);
        options.backup.stickRoot = source;
        options.backup.archivePath = backups / "SOURCE.zip";
        options.backup.stickIdentifier = "uuid-SOURCE";
        options.backup.stickLabel = "SOURCE";
        const std::string fingerprint = libraryFingerprint();
        options.backup.readLibraryFingerprint = [fingerprint] { return fingerprint; };
        options.targetRoot = target;
        options.targetLabel = "TARGET";
    }
    ~Fixture()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    static fs::path mdb(const fs::path &stick) { return stick / "Engine Library" / "Database2" / "m.db"; }

    CloneStickOutcome clone()
    {
        const CloneStickOutcome outcome = CloneStick::execute(options);
        if (outcome.status != CloneStickOutcome::Status::Cloned) {
            std::cerr << "clone: " << toString(outcome.status) << ": " << outcome.message << "\n";
            for (const std::string &warning : outcome.restore.warnings) {
                std::cerr << "  " << warning << "\n";
            }
        }
        return outcome;
    }

    // The source written this many times, a minute from now: the last row.
    std::string writeSource(int writes) const
    {
        std::string last;
        for (int i = 0; i < writes; ++i) {
            last = "Contents/more" + std::to_string(i) + ".mp3";
            appendEngineDbRow(mdb(source), last);
        }
        setMtime(mdb(source), now() + 60);
        return last;
    }

    bool targetHolds(const std::string &track) const { return readFile(mdb(target)).find(track) != std::string::npos; }

    // What the stick list says about `stick`, with `other` plugged in
    // beside it: the inputs read exactly as BackupAdvisorController and
    // rig_advise read them.
    StickBackupAdvice advise(const fs::path &stick, const fs::path &other, const std::string &label = {}) const
    {
        const std::vector<StickBackupDescription> described = RestoreStickBackup::describeAll(backups);
        const auto fingerprint = seabass::domain::LibraryFingerprint::parse(libraryFingerprint());
        StickBackupAdviceInput input;
        input.hasLibrary = true;
        input.stickLabel = label.empty() ? seabass::pathToUtf8(stick.filename()) : label;
        input.stickIdentifier = "uuid-" + input.stickLabel;
        input.liveFingerprint = fingerprint;
        StickDatabaseState mine = readStickDatabaseState(stick, described, true, input.stickLabel);
        input.liveDatabaseFingerprints = mine.fingerprints;
        input.restoredDatabases = mine.restoredDatabases;
        input.catalogModifiedAtUnix = sb::libraryCatalogModifiedAt(stick);
        input.backups = described;
        StickBackupAdviceInput::PeerStick peer;
        peer.mountPoint = seabass::pathToUtf8(other);
        peer.label = seabass::pathToUtf8(other.filename());
        peer.stickIdentifier = "uuid-" + peer.label;
        peer.fingerprint = fingerprint;
        StickDatabaseState theirs = readStickDatabaseState(other, described, true, peer.label);
        peer.databaseFingerprints = theirs.fingerprints;
        peer.restoredDatabases = theirs.restoredDatabases;
        peer.catalogModifiedAtUnix = sb::libraryCatalogModifiedAt(other);
        input.peers.push_back(peer);
        return adviseStickBackup(input);
    }

    bool reads(const fs::path &stick, const fs::path &other, State state, Kind update, bool diverged,
               const std::string &what, const std::string &label = {}) const
    {
        const StickBackupAdvice advice = advise(stick, other, label);
        const bool ok = advice.state == state && advice.updateSource.kind == update && advice.diverged == diverged;
        if (!ok) {
            std::cerr << what << ": " << seabass::pathToUtf8(stick.filename()) << " reads " << toString(advice.state)
                      << ", update from " << toString(advice.updateSource.kind) << " "
                      << advice.updateSource.label << (advice.diverged ? ", diverged" : ", not diverged") << " ("
                      << advice.detail << ")\n";
        }
        return ok;
    }

    void expect(const fs::path &stick, const fs::path &other, State state, Kind update, bool diverged,
                const char *what, const std::string &label = {}) const
    {
        const bool ok = reads(stick, other, state, update, diverged, what, label);
        assert(ok);
    }

    // `from` cloned onto a new stick `name`, through `from`'s own backup.
    fs::path cloneOnto(const fs::path &from, const std::string &name) const
    {
        const fs::path to = root / name;
        fs::create_directories(to);
        CloneStickOptions onto = options;
        const std::string label = seabass::pathToUtf8(from.filename());
        onto.backup.stickRoot = from;
        onto.backup.archivePath = backups / (label + ".zip");
        onto.backup.stickIdentifier = "uuid-" + label;
        onto.backup.stickLabel = label;
        onto.targetRoot = to;
        onto.targetLabel = name;
        assert(CloneStick::execute(onto).status == CloneStickOutcome::Status::Cloned);
        return to;
    }

    void vacuum(const std::string &name) const
    {
        VacuumStickBackupOptions vacuumed;
        vacuumed.archivePath = backups / name;
        const VacuumOutcome outcome = VacuumStickBackup::execute(vacuumed);
        assert(outcome.status == VacuumOutcome::Status::Vacuumed && outcome.databasesVacuumed == 1);
    }

    // Pages a vacuum can take out of the source's database.
    void leaveFreePages() const
    {
        execute(mdb(source), "CREATE TABLE Filler(bytes BLOB); INSERT INTO Filler VALUES(zeroblob(400000)); DROP TABLE Filler;");
        setMtime(mdb(source), 1'700'000'300);
    }

    static void execute(const fs::path &db, const char *sql)
    {
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(db).c_str(), &handle) == SQLITE_OK);
        assert(sqlite3_exec(handle, sql, nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(handle);
    }

    void expectCoversStored() const
    {
        for (int i = 0; i < 3; ++i) {
            assert(isStoredCoverFile(target, coverOf(target, linkedTracks[i])) && "a stored cover, file present");
        }
        assert(coverOf(target, linkedTracks[3]).hash == "image://fileart//media/TARGET/PIONEER/Artwork/00001/cover3.jpg");
    }
};

}  // namespace

int main()
{
    seabass::testing::everyScratchFolderIsAStick();  // the fake sticks are bare scratch folders
    // The record of what a restore wrote stays on its stick: never in a
    // backup, never an extra.
    assert(sb::isExcludedFromBackup(sb::RestoredDatabasesPath, false));

    // ---- A clone reads as current at once, and a second run writes nothing ----
    {
        Fixture f("current");
        CloneStickOutcome outcome = f.clone();
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.restore.coversCopied == 3 && outcome.restore.coverLinksRenamed == 1);
        f.expectCoversStored();
        // The covers made the target's m.db differ from the backup's: the
        // reason this test exists.
        assert(readFile(Fixture::mdb(f.target)) != readFile(Fixture::mdb(f.source)));

        f.expect(f.target, f.source, State::Current, Kind::None, false, "right after the clone");
        f.expect(f.source, f.target, State::Current, Kind::None, false, "the source right after the clone");

        CloneStickPreview preview = CloneStick::preview(f.options);
        assert(preview.error.empty());
        assert(preview.archiveCurrent);
        assert(preview.restore.has_value());
        if (preview.restore->filesToWrite != 0) {
            std::cerr << "a clone run again would write " << preview.restore->filesToWrite << " file(s)\n";
        }
        assert(preview.restore->filesToWrite == 0);
        assert(preview.bytesToTarget == 0);

        const std::string written = readFile(Fixture::mdb(f.target));
        outcome = f.clone();
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.backupStatus == BackupOutcomeStatus::NothingToDo);
        assert(outcome.restore.filesWritten == 0);
        assert(outcome.restore.coversCopied == 0 && outcome.restore.coverLinksRenamed == 0);
        assert(readFile(Fixture::mdb(f.target)) == written && "the second run left the database alone");
        f.expectCoversStored();
        f.expect(f.target, f.source, State::Current, Kind::None, false, "after a second run");
        assert(libraryKeptSentence(outcome.restore)
               == "Already on the drive as on the source stick, so not written: Engine DJ library.");
        std::cout << "case 1 (clone reads current, a second run writes nothing) OK\n";

        // ---- The source really changes: the update is offered, applied, and current again ----
        appendEngineDbRow(Fixture::mdb(f.source), "Contents/b.mp3");
        setMtime(Fixture::mdb(f.source), now() + 60);
        f.expect(f.target, f.source, State::Current, Kind::Stick, false, "after the source changed");
        preview = CloneStick::preview(f.options);
        assert(!preview.archiveCurrent);

        outcome = f.clone();
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.backupStatus == BackupOutcomeStatus::Complete);
        assert(outcome.restore.filesWritten >= 1);
        assert(libraryKeptSentence(outcome.restore).empty() && "the database was written");
        assert(outcome.restore.coversCopied == 3 && outcome.restore.coverLinksRenamed == 1);
        f.expectCoversStored();
        f.expect(f.target, f.source, State::Current, Kind::None, false, "after the update");
        f.expect(f.source, f.target, State::Current, Kind::None, false, "the source after the update");
        preview = CloneStick::preview(f.options);
        assert(preview.archiveCurrent && preview.restore && preview.restore->filesToWrite == 0);
        std::cout << "case 2 (source changed: update offered, applied, current again) OK\n";

        // ---- Something else writes the target's m.db: changed, as before ----
        appendEngineDbRow(Fixture::mdb(f.target), "Contents/by-hand.mp3");
        setMtime(Fixture::mdb(f.target), now() + 120);
        f.expect(f.target, f.source, State::Outdated, Kind::None, false, "after a change on the target");
        preview = CloneStick::preview(f.options);
        assert(preview.restore && preview.restore->filesToWrite >= 1 && "an update would write the database again");

        // And with the source changed since the backup too: both moved away
        // from it, and updating the target would discard its own change.
        appendEngineDbRow(Fixture::mdb(f.source), "Contents/c.mp3");
        setMtime(Fixture::mdb(f.source), now() + 180);
        f.expect(f.target, f.source, State::Outdated, Kind::Stick, true, "both changed");
        std::cout << "case 3 (target's m.db changed by hand: changed, and diverged once the source moved too) OK\n";
    }

    // ---- However often the source was written since: the update is offered, and brings it ----
    // Preparing the covers is a write or two of the restore's own, and the
    // fingerprint counts writes: the target's can be the one the source has
    // after as many.
    int notOffered = 0;
    int notBrought = 0;
    for (int writes = 1; writes <= 4; ++writes) {
        Fixture f("writes" + std::to_string(writes));
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        const std::string last = f.writeSource(writes);
        if (const StickBackupAdvice advice = f.advise(f.target, f.source); advice.updateSource.kind != Kind::Stick) {
            ++notOffered;
            std::cerr << writes << " write(s) on the source: no update is offered (" << advice.detail << ")\n";
        }
        const CloneStickOutcome outcome = f.clone();
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        if (!f.targetHolds(last)) {
            ++notBrought;
            std::cerr << writes << " write(s) on the source: the clone run again reports success with "
                      << outcome.restore.filesWritten << " file(s) written, and the target has the old library\n";
        }
    }
    assert(notOffered == 0 && notBrought == 0);
    std::cout << "case 3b (any number of writes on the source is offered and brought) OK\n";

    // ---- The clone was written too: its own change shows, and a clone run again is never skipped ----
    for (int writes = 0; writes <= 4; ++writes) {
        Fixture f("bothwritten" + std::to_string(writes));
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        appendEngineDbRow(Fixture::mdb(f.target), "Contents/by-hand.mp3");
        setMtime(Fixture::mdb(f.target), now() + 120);
        const std::string last = writes == 0 ? std::string("Contents/a.mp3") : f.writeSource(writes);
        assert(f.advise(f.target, f.source).state == State::Outdated && "the clone's own change shows");
        const CloneStickOutcome outcome = f.clone();
        assert(outcome.status == CloneStickOutcome::Status::Cloned && outcome.restore.filesWritten >= 1);
        assert(f.targetHolds(last) && !f.targetHolds("Contents/by-hand.mp3"));
    }
    std::cout << "case 3c (written since the clone: never read as current, never skipped) OK\n";

    // ---- Without a record that can be read, the library is written ----
    for (const std::string how : {"gone", "damaged", "of an older version"}) {
        for (int writes = 1; writes <= 4; ++writes) {
            Fixture f("norecord");
            assert(f.clone().status == CloneStickOutcome::Status::Cloned);
            const fs::path file = f.target / seabass::pathFromUtf8(std::string(sb::RestoredDatabasesPath));
            const std::string record = readFile(file);
            fs::remove(file);
            if (how == "damaged") {
                writeFile(file, record.substr(0, record.size() / 2), 1'700'000'400);
            } else if (how != "gone") {
                writeFile(file, "an older header" + record.substr(record.find('\n')), 1'700'000'400);
            }
            assert(sb::readRestoredDatabases(f.target).empty());
            const std::string last = f.writeSource(writes);
            const CloneStickOutcome outcome = f.clone();
            assert(outcome.status == CloneStickOutcome::Status::Cloned && outcome.restore.filesWritten >= 1);
            assert(f.targetHolds(last));
            assert(sb::vouchedRestoredDatabases(f.target, "TARGET").size() == 1 && "and noted again");
        }
    }
    std::cout << "case 3d (no record, a damaged or an older one: never skipped) OK\n";

    // ---- Two clones of one backup: the same, until one of them is written ----
    {
        Fixture f("twoclones");
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        const fs::path second = f.root / "SECOND";
        fs::create_directories(second);
        CloneStickOptions options = f.options;
        options.targetRoot = second;
        options.targetLabel = "SECOND";
        assert(CloneStick::execute(options).status == CloneStickOutcome::Status::Cloned);
        f.expect(f.target, second, State::Current, Kind::None, false, "two clones of one backup");
        f.expect(second, f.target, State::Current, Kind::None, false, "two clones of one backup, the other way");
        appendEngineDbRow(Fixture::mdb(second), "Contents/by-hand.mp3");
        setMtime(Fixture::mdb(second), now() + 120);
        f.expect(f.target, second, State::Current, Kind::Stick, false, "the other clone was written");
        f.expect(second, f.target, State::Outdated, Kind::None, false, "this clone was written");
        std::cout << "case 3e (two clones are the same until one is written) OK\n";
    }

    // ---- A clone with a backup of its own, and a clone of that clone ----
    {
        int wrong = 0;
        const auto check = [&wrong](bool ok) { wrong += ok ? 0 : 1; };
        Fixture f("ownbackup");
        f.leaveFreePages();
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        const fs::path third = f.cloneOnto(f.target, "THIRD");
        check(f.reads(f.target, f.source, State::Current, Kind::None, false, "the clone, both backups there"));
        check(f.reads(f.target, third, State::Current, Kind::None, false, "the clone beside its own clone"));
        const fs::path sourceBackup = f.backups / "SOURCE.zip";
        fs::rename(sourceBackup, f.root / "SOURCE.zip");
        check(f.reads(f.target, f.source, State::Current, Kind::None, false, "the clone, only its own backup there"));
        check(f.reads(third, f.target, State::Current, Kind::None, false, "a clone of the clone"));
        // A vacuum rewrites the database in the backup: its content is no
        // longer the stick's, byte for byte, and the library is the same.
        f.vacuum("TARGET.zip");
        check(f.reads(f.target, f.source, State::Current, Kind::None, false, "the clone, its own backup vacuumed"));
        check(f.reads(third, f.target, State::Current, Kind::None, false, "a clone of the clone, that backup vacuumed"));
        appendEngineDbRow(Fixture::mdb(f.target), "Contents/by-hand.mp3");
        setMtime(Fixture::mdb(f.target), now() + 120);
        check(f.reads(f.target, f.source, State::Outdated, Kind::None, false, "the clone was written since its own backup"));
        assert(wrong == 0);
        std::cout << "case 3f (a clone's own backup is its own, a clone of the clone is current) OK\n";
    }

    // ---- The source's newer backup with the clone's fingerprint: by accident, and never the clone's ----
    {
        int wrong = 0;
        const auto check = [&wrong](bool ok) { wrong += ok ? 0 : 1; };
        Fixture f("accident");
        f.leaveFreePages();
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        const auto sameFingerprint = [&f] {
            return sb::fingerprintDbSet(Fixture::mdb(f.source)) == sb::fingerprintDbSet(Fixture::mdb(f.target));
        };
        for (int writes = 0; writes < 4 && !sameFingerprint(); ++writes) {
            appendEngineDbRow(Fixture::mdb(f.source), "Contents/b.mp3");
        }
        assert(sameFingerprint() && "what this case is about");
        setMtime(Fixture::mdb(f.source), now() + 60);
        const fs::path newer = f.cloneOnto(f.source, "NEWER");
        check(f.reads(f.target, f.source, State::BehindBackup, Kind::Stick, false, "the older clone beside the source"));
        check(f.reads(f.target, newer, State::BehindBackup, Kind::Stick, false, "the older clone beside a newer one"));
        f.vacuum("SOURCE.zip");
        check(f.reads(f.target, newer, State::BehindBackup, Kind::Stick, false, "the older clone, that backup vacuumed"));
        assert(wrong == 0);
        std::cout << "case 3g (another database with the clone's fingerprint is not the clone's) OK\n";
    }

    // ---- The covers fail after some of them went in: none stay, and it is not called a library left ----
    {
        Fixture f("halfway");
        Fixture::execute(Fixture::mdb(f.source), "CREATE TRIGGER no_rename BEFORE UPDATE OF hash ON AlbumArt "
                                                 "BEGIN SELECT RAISE(ABORT, 'no rename'); END;");
        setMtime(Fixture::mdb(f.source), 1'700'000'300);
        f.options.targetLabel = "SOURCE";
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        const std::string before = readFile(Fixture::mdb(f.target));
        f.options.targetLabel = "TARGET";
        const CloneStickOutcome outcome = f.clone();
        assert(outcome.status == CloneStickOutcome::Status::ClonedWithProblems);
        assert(outcome.restore.filesWritten == 0 && readFile(Fixture::mdb(f.target)) == before);
        const std::string sentence = libraryKeptSentence(outcome.restore);
        std::cout << "covers failed halfway: " << sentence << "\n";
        assert(sentence.empty());
        std::cout << "case 3h (covers failed halfway: the library is not called unwritten) OK\n";
    }

    // ---- Each library left as it is gets named, rekordbox's too ----
    // The fixture's cover links go without rekordbox's list; with the
    // source's own name on the target the links stay, and nothing reads it.
    {
        Fixture f("kept");
        writeFile(f.source / "PIONEER" / "rekordbox" / "export.pdb", pseudoRandom(4096, 4), 1'700'000'003);
        f.options.targetLabel = "SOURCE";
        CloneStickOutcome outcome = f.clone();
        assert(outcome.status == CloneStickOutcome::Status::Cloned && libraryKeptSentence(outcome.restore).empty());
        outcome = f.clone();
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        std::cout << "a second run: " << libraryKeptSentence(outcome.restore) << "\n";
        assert(libraryKeptSentence(outcome.restore)
               == "Already on the drive as on the source stick, so not written: DeviceLibrary, Engine DJ library.");
        appendEngineDbRow(Fixture::mdb(f.source), "Contents/b.mp3");
        setMtime(Fixture::mdb(f.source), now() + 60);
        outcome = f.clone();
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        std::cout << "Engine's changed: " << libraryKeptSentence(outcome.restore) << "\n";
        assert(libraryKeptSentence(outcome.restore) == "Already on the drive as on the source stick, so not written: DeviceLibrary.");
        std::cout << "case 3h2 (each library left as it is gets named) OK\n";
    }

    // ---- The clone's backup is the newest, and the source is not behind it; a newer library is still offered ----
    {
        int wrong = 0;
        const auto check = [&wrong](bool ok) { wrong += ok ? 0 : 1; };
        // Backups are told apart by the second they were made in.
        const auto nextSecond = [] { std::this_thread::sleep_for(std::chrono::milliseconds(1100)); };
        Fixture f("newestbackup");
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        nextSecond();
        const fs::path third = f.cloneOnto(f.target, "THIRD");
        check(f.reads(f.source, f.target, State::Current, Kind::None, false, "the source, its clone backed up after it"));
        check(f.advise(f.source, f.target).backupLabel == "SOURCE");
        check(f.reads(f.target, f.source, State::Current, Kind::None, false, "the clone, backed up last"));
        nextSecond();
        // The source moved on, and its backup with it; an older copy of that
        // backup, which the clone holds, is still there. Two writes: after one
        // the source has the fingerprint of the backup the clone's clone was
        // made of, and that is all its record keeps of that backup.
        fs::copy_file(f.backups / "SOURCE.zip", f.backups / "SOURCE before.zip");
        f.writeSource(2);
        f.cloneOnto(f.source, "NEWER");
        check(f.reads(f.target, third, State::BehindBackup, Kind::DiskBackup, false, "the clone, the source's backup is newer"));
        check(f.reads(third, f.target, State::BehindBackup, Kind::DiskBackup, false, "the clone's clone, likewise"));
        assert(wrong == 0);
        std::cout << "case 3j (a clone's backup is not newer than the source; a newer library is) OK\n";
    }

    // ---- The source was edited after its backup, and its clone backed up after that: the older library ----
    {
        Fixture f("editedbefore");
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        f.writeSource(2);
        setMtime(Fixture::mdb(f.source), now() - 600);
        f.cloneOnto(f.target, "THIRD");
        f.expect(f.source, f.target, State::Outdated, Kind::None, false, "the source, edited before its clone was backed up");
        std::cout << "case 3k (a clone's later backup does not go over the source's edits) OK\n";
    }

    // ---- The source written once since: its backup has the fingerprint of the one a clone's clone was made of ----
    // Also with a player whose clock was never set: every time is 1 January 1980 then.
    int wrongAboutTheClonesClone = 0;
    for (const bool clockSet : {true, false}) {
        const auto check = [&wrongAboutTheClonesClone](bool ok, const char *what) {
            if (!ok) {
                std::cerr << "FAILED: " << what << "\n";
                ++wrongAboutTheClonesClone;
            }
        };
        Fixture f(clockSet ? "clonesclone" : "clonesclone1980");
        const auto written = [&](std::int64_t at) { setMtime(Fixture::mdb(f.source), clockSet ? at : 315'532'800); };
        written(1'700'000'300);
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        const fs::path third = f.cloneOnto(f.target, "THIRD");
        check(f.reads(third, f.target, State::Current, Kind::None, false, "the clone's clone, just made"), "Current at first");
        const std::string added = f.writeSource(1);
        written(now() + 60);
        const auto databaseOf = [&f](const char *backup) {
            const auto described = RestoreStickBackup::describe(f.backups / backup);
            assert(described.databaseFingerprints.size() == 1);
            return described.databaseFingerprints[0].second;
        };
        const fs::path newer = f.cloneOnto(f.source, "NEWER");
        assert(databaseOf("SOURCE.zip") == databaseOf("TARGET.zip") && "two databases with one fingerprint");
        // Only the source's backup: the clone's own holds what is on the clone's clone.
        fs::rename(f.backups / "TARGET.zip", f.root / "TARGET.zip");
        const StickBackupAdvice advice = f.advise(third, newer);
        std::cout << "the clone's clone: " << advice.detail << "\n";
        check(advice.state == (clockSet ? State::BehindBackup : State::Outdated), "the clone's clone is not up to date");
        check(clockSet || advice.newerUnknown, "without a clock nothing says which is newer");
        check(!clockSet || advice.updateSource.kind == Kind::Stick, "a clone of the newer library is an update for it");
        f.cloneOnto(f.source, "THIRD");
        check(readFile(Fixture::mdb(third)).find(added) != std::string::npos, "the newer library goes onto the clone's clone");
        check(f.reads(third, newer, State::Current, Kind::None, false, "written"), "and it is up to date then");
        const std::string before = readFile(Fixture::mdb(third));
        f.cloneOnto(f.source, "THIRD");
        check(readFile(Fixture::mdb(third)) == before, "nothing to write the second time");
    }
    assert(wrongAboutTheClonesClone == 0);
    std::cout << "case 3l (another backup's library is not taken for this one's) OK\n";

    // ---- What a backup says its database's content was is what the stick has, its log with it ----
    {
        Fixture f("contents");
        const fs::path db = Fixture::mdb(f.source);
        const fs::path writer = f.root / "writer.db";
        fs::copy_file(db, writer);
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(writer).c_str(), &handle) == SQLITE_OK);
        assert(sqlite3_exec(handle, "PRAGMA journal_mode=WAL; INSERT INTO Track(path) VALUES('Contents/in-the-log.mp3');",
                            nullptr, nullptr, nullptr)
               == SQLITE_OK);
        // As a player that was pulled out leaves them: copied while open.
        writeFile(db, readFile(writer), 1'700'000'300);
        writeFile(fs::path(db) += "-wal", readFile(fs::path(writer) += "-wal"), 1'700'000'300);
        sqlite3_close(handle);
        const std::optional<seabass::infrastructure::hashing::Sha256Digest> onStick = sb::hashDbSet(db);
        assert(onStick && fs::file_size(fs::path(db) += "-wal") > 0);
        BackupStickOptions backup = f.options.backup;
        assert(BackupStick::execute(backup).status == BackupOutcomeStatus::Complete);
        const StickBackupDescription described = RestoreStickBackup::describe(backup.archivePath);
        assert(described.databaseContents
               == (std::map<std::string, std::string>{
                   {"Engine Library/Database2/m.db", seabass::infrastructure::hashing::toHex(*onStick)}}));
        std::cout << "case 3i (a backup knows its database's content, log and all) OK\n";
    }

    // ---- Exact mode: the record is not an extra, and a rerun is clean ----
    {
        Fixture f("exact");
        f.options.exact = true;
        writeFile(f.target / "holiday-photos.txt", "not in the backup", 1'700'000'100);
        CloneStickOutcome outcome = f.clone();
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.restore.extrasRemoved == 1);
        assert(fs::exists(f.target / seabass::pathFromUtf8(std::string(sb::RestoredDatabasesPath))));
        const CloneStickPreview preview = CloneStick::preview(f.options);
        assert(preview.restore.has_value());
        if (preview.restore->filesToWrite != 0 || preview.restore->extras != 0) {
            std::cerr << "an exact clone run again would write " << preview.restore->filesToWrite << " and remove "
                      << preview.restore->extras << "\n";
        }
        assert(preview.restore->filesToWrite == 0 && preview.restore->extras == 0);
        outcome = f.clone();
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.restore.filesWritten == 0 && outcome.restore.extrasRemoved == 0);
        assert(outcome.restore.warnings.empty());
        f.expectCoversStored();
        f.expect(f.target, f.source, State::Current, Kind::None, false, "after an exact clone");

        // An exact update after the source changed: the covers are copied
        // again and stay, and the target is current again.
        appendEngineDbRow(Fixture::mdb(f.source), "Contents/b.mp3");
        setMtime(Fixture::mdb(f.source), now() + 60);
        outcome = f.clone();
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.restore.coversCopied == 3);
        f.expectCoversStored();
        f.expect(f.target, f.source, State::Current, Kind::None, false, "after an exact update");
        outcome = f.clone();
        assert(outcome.restore.filesWritten == 0 && outcome.restore.extrasRemoved == 0);
        f.expectCoversStored();
        std::cout << "case 4 (exact: the record is no extra, a rerun writes and removes nothing) OK\n";
    }

    // ---- Onto a stick with the source's own label: no covers, no record ----
    {
        Fixture f("samelabel");
        f.options.targetLabel = "SOURCE";
        const CloneStickOutcome outcome = f.clone();
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(libraryKeptSentence(outcome.restore).empty());
        assert(!libraryKeptSentence(f.clone().restore).empty() && "a second run leaves the library, and says so");
        assert(readFile(Fixture::mdb(f.target)) == readFile(Fixture::mdb(f.source)));
        assert(!fs::exists(f.target / seabass::pathFromUtf8(std::string(sb::RestoredDatabasesPath))));
        assert(sb::readRestoredDatabases(f.target).empty());
        std::cout << "case 5 (same label: the database as backed up, nothing recorded) OK\n";
    }

    // ---- The backup restored onto the clone under the source's own name: the record goes, folder and all ----
    {
        Fixture f("recordgoes");
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        const fs::path record = f.target / seabass::pathFromUtf8(std::string(sb::RestoredDatabasesPath));
        assert(fs::exists(record));
        RestoreOptions restore;
        restore.archivePath = f.options.backup.archivePath;
        restore.targetRoot = f.target;
        restore.exact = true;
        restore.targetLabel = "SOURCE";
        const RestoreSummary summary = RestoreStickBackup::execute(restore);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(readFile(Fixture::mdb(f.target)) == readFile(Fixture::mdb(f.source)));
        assert(!fs::exists(record) && !fs::exists(record.parent_path()));
        const RestorePreview after = RestoreStickBackup::preview(restore);
        assert(after.filesToWrite == 0 && after.extras == 0);
        std::cout << "case 6 (restored as backed up: no record, no folder left for it) OK\n";
    }

    // ---- m.db changed in place, same size, header as it was: not the clone's any more ----
    // The fingerprint reads the header's change counter and schema cookie,
    // the sizes and the WAL's salts. A commit checkpointed back into a main
    // file of the same page count can leave all of them as they were, so
    // the record vouches only when the content's hash matches as well.
    {
        Fixture f("samesize");
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        f.expect(f.target, f.source, State::Current, Kind::None, false, "right after the clone");
        const fs::path db = Fixture::mdb(f.target);
        const std::optional<sb::DbSetFingerprint> before = sb::fingerprintDbSet(db);
        const std::string bytesBefore = readFile(db);
        const fs::file_time_type mtimeBefore = seabass::infrastructure::lastWriteTime(db);
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(db).c_str(), &handle) == SQLITE_OK);
        assert(sqlite3_exec(handle, "UPDATE Track SET path = 'Contents/A.mp3' WHERE path = 'Contents/a.mp3'", nullptr,
                            nullptr, nullptr)
               == SQLITE_OK);
        assert(sqlite3_changes(handle) == 1);
        sqlite3_close(handle);
        std::string bytes = readFile(db);
        assert(bytes.size() == bytesBefore.size() && bytes != bytesBefore);
        bytes.replace(0, 100, bytesBefore, 0, 100);  // the header as it was
        {
            std::ofstream out(db, std::ios::binary | std::ios::trunc);
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }
        seabass::infrastructure::setLastWriteTime(db, mtimeBefore);
        assert(seabass::infrastructure::lastWriteTime(db) == mtimeBefore && "the time is put back exactly");
        assert(sb::fingerprintDbSet(db) == before && "the fingerprint cannot see this change");
        // Changed, with the time of the backup's library: not known which is newer.
        f.expect(f.target, f.source, State::Outdated, Kind::None, false, "after a same-size change in place");
        const CloneStickPreview preview = CloneStick::preview(f.options);
        assert(preview.restore && preview.restore->filesToWrite >= 1 && "an update writes the database again");
        std::cout << "case 7 (same-size change in place, header restored: not current) OK\n";
    }

    // ---- A record vouches only for the stick under the label it was written for ----
    {
        Fixture f("relabelled");
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        RestoreOptions restore;
        restore.archivePath = f.options.backup.archivePath;
        restore.targetRoot = f.target;
        restore.targetLabel = "TARGET";
        assert(RestoreStickBackup::preview(restore).filesToWrite == 0);
        // Relabelled to the source's own name, and to a third one: the
        // links are TARGET's, so neither the stick list nor the planner
        // takes the database for the backup's.
        for (const std::string label : {"SOURCE", "THIRD"}) {
            f.expect(f.target, f.source, State::Outdated, Kind::None, false, "relabelled", label);
            restore.targetLabel = label;
            const RestorePreview preview = RestoreStickBackup::preview(restore);
            assert(preview.filesToWrite >= 1 && "and a restore under that label writes m.db");
        }
        // Copied file by file onto another stick, record and all: its links
        // name TARGET, not COPY.
        const fs::path copy = f.root / "COPY";
        fs::copy(f.target, copy, fs::copy_options::recursive);
        assert(fs::exists(copy / seabass::pathFromUtf8(std::string(sb::RestoredDatabasesPath))));
        // Whether a copy keeps the files' mtimes depends on the tool and the
        // platform (std::filesystem::copy keeps them on Windows, not on
        // Linux; Dolphin and Explorer keep them, cp does not), so both are
        // set here rather than left to the copy. Either way the record is
        // TARGET's and vouches for nothing: never current.
        // Its own mtimes, newer than the backup: changed since.
        const fs::path copiedDb = Fixture::mdb(copy);
        const fs::file_time_type clonedAt = fs::last_write_time(Fixture::mdb(f.target));
        setMtime(copiedDb, now() + 60);
        f.expect(copy, f.source, State::Outdated, Kind::None, false, "a file manager copy, new mtimes");
        // The clone's mtimes kept, every file's: the time of the backup's
        // library, so neither is known to be newer.
        for (const auto &entry : fs::recursive_directory_iterator(f.target)) {
            if (entry.is_regular_file()) {
                fs::last_write_time(copy / fs::relative(entry.path(), f.target), fs::last_write_time(entry.path()));
            }
        }
        assert(fs::last_write_time(copiedDb) == clonedAt);
        f.expect(copy, f.source, State::Outdated, Kind::None, false, "a file manager copy, mtimes kept");
        restore.targetRoot = copy;
        restore.targetLabel = "COPY";
        assert(RestoreStickBackup::preview(restore).filesToWrite >= 1);
        // The clone itself, under its own name, is still the backup's.
        f.expect(f.target, f.source, State::Current, Kind::None, false, "the clone under its own name");
        std::cout << "case 8 (relabelled, or copied with its record: not vouched for, by either) OK\n";
    }

    // ---- A record naming files outside the Artwork folder is not trusted at all ----
    {
        Fixture f("foreignfile");
        f.options.exact = true;
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        RestoreOptions restore;
        restore.archivePath = f.options.backup.archivePath;
        restore.targetRoot = f.target;
        restore.targetLabel = "TARGET";
        restore.exact = true;
        RestorePreview preview = RestoreStickBackup::preview(restore);
        assert(preview.filesToWrite == 0 && preview.extras == 0);
        const fs::path recordFile = f.target / seabass::pathFromUtf8(std::string(sb::RestoredDatabasesPath));
        const std::string record = readFile(recordFile);
        for (const std::string foreign :
             {"Contents/old.mp3", "Engine Library/Artwork/../../Contents/old.mp3", "Engine Library/Artwork/./x.jpg",
              "/Contents/old.mp3", "engine library/database2/m.db"}) {
            std::ofstream(recordFile, std::ios::binary | std::ios::trunc)
                << record << "file\tEngine Library/Database2/m.db\t" << foreign << "\n";
            assert(sb::readRestoredDatabases(f.target).empty() && "one foreign line and the record says nothing");
        }
        // Contents/old.mp3 is an extra like any other, not kept.
        std::ofstream(recordFile, std::ios::binary | std::ios::trunc)
            << record << "file\tEngine Library/Database2/m.db\tContents/old.mp3\n";
        const RestorePreview without = RestoreStickBackup::preview(restore);
        assert(without.filesToWrite >= 1 && "the database is written again");
        writeFile(f.target / "Contents" / "old.mp3", "not in the backup", 1'700'000'100);
        preview = RestoreStickBackup::preview(restore);
        if (preview.extras != without.extras + 1) {
            std::cerr << "extras with Contents/old.mp3 on the stick: " << preview.extras << ", without: " << without.extras
                      << "\n";
        }
        assert(preview.extras == without.extras + 1);
        const RestoreSummary summary = RestoreStickBackup::execute(restore);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(!fs::exists(f.target / "Contents" / "old.mp3"));
        f.expectCoversStored();
        f.expect(f.target, f.source, State::Current, Kind::None, false, "after the exact restore");
        std::cout << "case 9 (a record listing Contents/old.mp3: untrusted, the file an extra) OK\n";
    }

    // ---- Bytes that are not UTF-8 in the record: ignored, and nothing throws ----
    {
        Fixture f("badutf8");
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        const fs::path recordFile = f.target / seabass::pathFromUtf8(std::string(sb::RestoredDatabasesPath));
        const std::string record = readFile(recordFile);
        assert(!sb::readRestoredDatabases(f.target).empty());
        for (const std::string bad : {std::string("Engine Library/Artwork/\xff\xfe.jpg"),
                                      std::string("Engine Library/Artwork/\xc0\xaf.jpg"),
                                      std::string("Engine Library/Artwork/\xed\xa0\x80.jpg")}) {
            std::ofstream(recordFile, std::ios::binary | std::ios::trunc)
                << record << "file\tEngine Library/Database2/m.db\t" << bad << "\n";
            assert(sb::readRestoredDatabases(f.target).empty());
        }
        RestoreOptions restore;
        restore.archivePath = f.options.backup.archivePath;
        restore.targetRoot = f.target;
        restore.targetLabel = "TARGET";
        const RestoreSummary summary = RestoreStickBackup::execute(restore);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(sb::readRestoredDatabases(f.target).size() == 1 && "the run wrote a record that reads");
        f.expect(f.target, f.source, State::Current, Kind::None, false, "after a restore over the bad record");
        std::cout << "case 10 (a record with bytes that are not UTF-8: ignored, replaced) OK\n";
    }

    // ---- The backup's own content in the record: as the backup has it, or not known; anything else is no record ----
    {
        Fixture f("recordcontent");
        f.leaveFreePages();
        assert(f.clone().status == CloneStickOutcome::Status::Cloned);
        const std::string path = "Engine Library/Database2/m.db";
        const auto noted = [&] {
            const sb::RestoredDatabases record = sb::readRestoredDatabases(f.target);
            assert(record.size() == 1);
            return record.at(path).archiveContent;
        };
        const std::string content = RestoreStickBackup::describe(f.options.backup.archivePath).databaseContents.at(path);
        assert(noted() == content && content != sb::readRestoredDatabases(f.target).at(path).contentHash);

        const fs::path recordFile = f.target / seabass::pathFromUtf8(std::string(sb::RestoredDatabasesPath));
        const std::string record = readFile(recordFile);
        const auto with = [&](const std::string &old, const std::string &now) {
            std::string changed = record;
            const std::size_t at = changed.find(old);
            assert(at != std::string::npos);
            std::ofstream(recordFile, std::ios::binary | std::ios::trunc) << changed.replace(at, old.size(), now);
            return sb::readRestoredDatabases(f.target).size();
        };
        assert(with("\t" + content, "\t") == 1 && noted().empty() && "not known");
        assert(with("\t" + content, "\tnot a hash") == 0);
        assert(with("\t" + content, "") == 0);
        assert(with("databases\t3", "databases\t2") == 0 && "a record of before");
        assert(with(record, record) == 1);

        // The backup is compacted, and no longer knows it: the clone still
        // holds it, and what was noted stays.
        f.vacuum("SOURCE.zip");
        assert(RestoreStickBackup::describe(f.options.backup.archivePath).databaseContents.empty());
        f.expect(f.target, f.source, State::Current, Kind::None, false, "the clone, its backup compacted");
        const CloneStickOutcome again = f.clone();
        assert(again.status == CloneStickOutcome::Status::Cloned && again.restore.filesWritten == 0 && noted() == content);
        // A clone made of the compacted one does not know it either.
        const fs::path other = f.cloneOnto(f.source, "OTHER");
        assert(sb::readRestoredDatabases(other).at(path).archiveContent.empty());
        f.expect(f.target, other, State::Current, Kind::None, false, "two clones, one that does not know");
        std::cout << "case 11 (the backup's content in the record) OK\n";
    }

    std::cout << "All clone_target_state tests passed." << std::endl;
    return 0;
}
