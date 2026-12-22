// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #232 S6b: a restore cut off by a pulled stick, carried on once the same
// stick is back, leaves the stick byte for byte as a restore that was never
// cut off would have, in Overlay and in Exact.
//
// The target starts as an older state of the stick: other bytes in a song
// and the rekordbox catalog, a song the backup does not have, and an Engine
// database with a live -wal beside it, so the restore moves a log aside
// before it replaces the main file. The restore is pulled at every progress
// report in turn (the folder renamed away and put back, as a pull and a
// replug do), then carried on the way the page's Carry On does: the same
// backup, the same mode, with every file read (checkEveryFile). What the
// cut run left (its temps, its asides) goes through the leftover pass
// first; with that pass switched off this test fails.

#include <sqlite3.h>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "scratch_path.hpp"
#include "stick_fixture.hpp"

using namespace seabass::application;
using namespace seabass::test_fixture;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void expect(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

const char *const StickMark = ".test-this-is-the-stick";

std::string readAll(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

std::map<std::string, std::string> filesUnder(const fs::path &root)
{
    std::map<std::string, std::string> files;
    std::error_code ec;
    for (const auto &entry : fs::recursive_directory_iterator(root, ec)) {
        if (entry.is_regular_file(ec) && entry.path().filename() != StickMark) {
            files[seabass::pathToGenericUtf8(fs::relative(entry.path(), root))] = readAll(entry.path());
        }
    }
    return files;
}

bool endsWith(const std::string &s, std::string_view tail)
{
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

// The older state of the stick the restore goes onto.
void makeStart(const fs::path &target, const fs::path &walSource)
{
    fs::remove_all(target);
    fs::create_directories(target);
    std::ofstream(target / StickMark) << "x";
    writeFile(target / "Contents" / "a.mp3", pseudoRandom(90'000, 11), 1'690'000'000);
    writeFile(target / "Contents" / "old.mp3", pseudoRandom(30'000, 12), 1'690'000'001);
    writeFile(target / "PIONEER" / "rekordbox" / "export.pdb", pseudoRandom(4096, 13), 1'690'000'002);
    fs::create_directories(target / "Engine Library" / "Database2");
    for (const char *name : {"m.db", "m.db-wal"}) {
        fs::copy_file(walSource / name, target / "Engine Library" / "Database2" / name);
    }
}

// An Engine database whose last commit is still in its -wal: the files are
// copied while the connection is open, as a pull leaves them.
void makeWalSource(const fs::path &dir)
{
    createEngineDb(dir / "m.db");
    sqlite3 *db = nullptr;
    assert(sqlite3_open(seabass::pathToUtf8(dir / "m.db").c_str(), &db) == SQLITE_OK);
    char *error = nullptr;
    assert(sqlite3_exec(db,
                        "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;"
                        "INSERT INTO Track(path) VALUES('Contents/old.mp3')",
                        nullptr, nullptr, &error)
           == SQLITE_OK);
    const fs::path copy = dir / "copy";
    fs::create_directories(copy);
    fs::copy_file(dir / "m.db", copy / "m.db");
    fs::copy_file(dir / "m.db-wal", copy / "m.db-wal");
    sqlite3_close(db);
    assert(fs::file_size(copy / "m.db-wal") > 0);
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "restore_stick_backup_pulled_test";
    fs::remove_all(root);
    const fs::path stick = root / "stick";
    const fs::path archive = root / "Seabass Backups" / "STICK.zip";
    const fs::path target = root / "target";
    const fs::path away = root / "target.gone";
    const fs::path wal = root / "wal";

    writeFile(stick / "Contents" / "a.mp3", pseudoRandom(90'000, 1), 1'700'000'000);
    writeFile(stick / "Contents" / "Sub" / "b.mp3", pseudoRandom(40'000, 2), 1'700'000'001);
    writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", pseudoRandom(4096, 4), 1'700'000'003);
    writeFile(stick / "notes.txt", "a few words", 1'700'000'004);
    createEngineDb(stick / "Engine Library" / "Database2" / "m.db");
    makeWalSource(wal);

    seabass::infrastructure::paths::setStickRootRuleForTesting(
        [](const fs::path &folder) { return fs::exists(folder / StickMark); });

    BackupStickOptions backup;
    backup.stickRoot = stick;
    backup.archivePath = archive;
    backup.stickIdentifier = "uuid";
    backup.stickLabel = "STICK";
    assert(BackupStick::execute(backup).status == BackupOutcomeStatus::Complete);

    const auto options = [&](bool exact) {
        RestoreOptions o;
        o.archivePath = archive;
        o.targetRoot = target;
        o.targetIsStick = true;
        o.exact = exact;
        return o;
    };

    for (const bool exact : {false, true}) {
        const std::string mode = exact ? "Exact" : "Overlay";

        // A restore never cut off, from the same start: what the carried-on one must match.
        makeStart(target, wal / "copy");
        std::size_t steps = 0;
        RestoreOptions whole = options(exact);
        whole.onProgress = [&](const RestoreProgress &) { ++steps; };
        const RestoreSummary wholeSummary = RestoreStickBackup::execute(whole);
        const auto expected = filesUnder(target);
        expect(wholeSummary.status != RestoreSummary::Status::Failed && wholeSummary.status != RestoreSummary::Status::Cancelled,
               mode + ": the restore with no pull finishes (" + wholeSummary.message + ")");
        expect(expected.count("Contents/old.mp3") == (exact ? 0u : 1u), mode + ": the song the backup lacks stays only in Overlay");
        expect(expected.count("Engine Library/Database2/m.db-wal") == 0, mode + ": the old log does not stay beside the backup's database");

        std::size_t cut = 0;
        std::size_t asidesSeen = 0;
        // One cut more than there are reports: at the moment the database's
        // logs are aside and its new main file is not yet in place, which
        // no progress report falls into.
        for (std::size_t pullAt = 0; pullAt <= steps + 1; ++pullAt) {
            makeStart(target, wal / "copy");
            fs::remove_all(away);
            std::size_t seen = 0;
            bool taken = false;
            const auto pullNow = [&] {
                std::error_code ec;
                fs::rename(target, away, ec);
                taken = !ec;
            };
            RestoreOptions first = options(exact);
            if (pullAt <= steps) {
                first.onProgress = [&](const RestoreProgress &) {
                    if (!taken && seen++ >= pullAt) {
                        pullNow();
                    }
                };
            } else {
                seabass::application::restoreBeforePlacingMainHookForTesting = [&](const fs::path &) {
                    if (!taken) {
                        pullNow();
                    }
                };
            }
            const RestoreSummary pulled = RestoreStickBackup::execute(first);
            seabass::application::restoreBeforePlacingMainHookForTesting = nullptr;
            std::error_code ec;
            if (!taken) {
                continue;
            }
            fs::remove_all(target, ec);
            fs::rename(away, target, ec);
            assert(!ec);
            if (pulled.status == RestoreSummary::Status::Restored) {
                continue;  // pulled after the last write: nothing to carry on
            }
            ++cut;
            for (const auto &[name, bytes] : filesUnder(target)) {
                asidesSeen += endsWith(name, seabass::infrastructure::stick_backup::RestoreAsideSuffix) ? 1 : 0;
            }

            RestoreOptions again = options(exact);
            again.checkEveryFile = true;
            const RestoreSummary carried = RestoreStickBackup::execute(again);
            const auto now = filesUnder(target);
            std::string leftovers;
            for (const auto &[name, bytes] : now) {
                const auto want = expected.find(name);
                if (want == expected.end() || want->second != bytes) {
                    leftovers += " " + name + (want == expected.end() ? " (extra)" : " (other bytes)");
                }
            }
            for (const auto &[name, bytes] : expected) {
                if (!now.count(name)) {
                    leftovers += " " + name + " (missing)";
                }
            }
            expect(carried.status != RestoreSummary::Status::Failed && leftovers.empty(),
                   mode + ", pulled at report " + std::to_string(pullAt) + ": carried on, the stick is byte for byte as an uncut restore"
                       + (leftovers.empty() ? std::string() : ":" + leftovers) + " (" + carried.message + ")");
        }
        expect(cut >= 4, mode + ": the sweep cut the restore at " + std::to_string(cut) + " points, at least first, middle, last and the database");
        expect(asidesSeen > 0, mode + ": some cut left a log aside, so putting it back is tested");
    }

    seabass::infrastructure::paths::setStickRootRuleForTesting({});
    fs::remove_all(root);
    std::cout << (failures == 0 ? "restore_stick_backup_pulled: all cases pass" : "restore_stick_backup_pulled: FAILED") << std::endl;
    return failures == 0 ? 0 : 1;
}
