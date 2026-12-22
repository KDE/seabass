// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #232 S6b: what a restore cut off by a pull saw of the library files, and
// which of them a player changed before the person carries on. A file is
// fine as it was before the restore or as the backup has it; a database by
// its fingerprint, since size and mtime cannot tell it from itself one
// commit later, and by its time too, since a checkpointed commit can leave
// the fingerprint as it was.

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "application/use_cases/restore_library_stamps.hpp"
#include "infrastructure/stick_backup/sqlite_db_set.hpp"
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

std::string fingerprintOf(const fs::path &db)
{
    const auto fp = seabass::infrastructure::stick_backup::fingerprintDbSet(db);
    return fp ? fp->toHex() : std::string();
}

}  // namespace

int main()
{
    expect(isPlayerWrittenPath("PIONEER/rekordbox/export.pdb"), "PIONEER is a player's");
    expect(isPlayerWrittenPath("pioneer/USBANLZ/P000/ANLZ0000.DAT"), "PIONEER without case is a player's");
    expect(isPlayerWrittenPath("Engine Library/Database2/m.db"), "Engine Library is a player's");
    expect(!isPlayerWrittenPath("Contents/a.mp3"), "the music is not");
    expect(!isPlayerWrittenPath("PIONEER"), "a file named like the folder is not");
    expect(!isPlayerWrittenPath("PIONEERS/x"), "a folder that only starts like it is not");

    const fs::path root = seabass::testing::scratchRoot() / "restore_library_stamps_test";
    fs::remove_all(root);
    const std::int64_t start = 1'700'000'000;
    const std::int64_t backup = 1'700'100'000;

    const auto stampFor = [&](const std::string &relative, bool present) {
        RestoreFileStamp stamp;
        stamp.relative = relative;
        stamp.presentAtStart = present;
        stamp.startSize = present ? 100 : 0;
        stamp.startMtimeUnix = present ? start : 0;
        stamp.backupSize = 200;
        stamp.backupMtimeUnix = backup;
        return stamp;
    };

    std::vector<RestoreFileStamp> stamps;
    writeFile(root / "PIONEER" / "asBefore.dat", std::string(100, 'a'), start);
    stamps.push_back(stampFor("PIONEER/asBefore.dat", true));
    writeFile(root / "PIONEER" / "asBackup.dat", std::string(200, 'b'), backup);
    stamps.push_back(stampFor("PIONEER/asBackup.dat", true));
    writeFile(root / "PIONEER" / "newFromBackup.dat", std::string(200, 'b'), backup);
    stamps.push_back(stampFor("PIONEER/newFromBackup.dat", false));
    stamps.push_back(stampFor("PIONEER/gone.dat", true));
    writeFile(root / "PIONEER" / "grown.dat", std::string(300, 'c'), backup);
    stamps.push_back(stampFor("PIONEER/grown.dat", true));
    writeFile(root / "PIONEER" / "touched.dat", std::string(100, 'a'), start + 3600);
    stamps.push_back(stampFor("PIONEER/touched.dat", true));
    // Not there before: only the backup's version is fine, not one the size the start would have had.
    writeFile(root / "PIONEER" / "madeByAPlayer.dat", std::string(100, 'a'), start);
    stamps.push_back(stampFor("PIONEER/madeByAPlayer.dat", false));

    const fs::path db = root / "Engine Library" / "Database2" / "m.db";
    createEngineDb(db);
    // The database's time matters too (follow-up review of fef9f452e): the
    // restore keeps the backup's time, so the start's state goes with the
    // start's time and the backup's state with the backup's.
    const auto setDbTime = [&](std::int64_t when) {
        fs::last_write_time(db, seabass::infrastructure::stick_backup::fromUnixSeconds(when));
    };
    setDbTime(start);
    RestoreFileStamp dbStamp;
    dbStamp.relative = "Engine Library/Database2/m.db";
    dbStamp.presentAtStart = true;
    dbStamp.database = true;
    dbStamp.startFingerprint = fingerprintOf(db);
    dbStamp.backupFingerprint = "not-this-one";
    dbStamp.startMtimeUnix = start;
    dbStamp.backupMtimeUnix = backup;
    stamps.push_back(dbStamp);
    expect(!dbStamp.startFingerprint.empty(), "the fixture database has a fingerprint");

    std::vector<std::string> changed = filesChangedSinceRestore(root, stamps);
    const std::vector<std::string> expected = {"PIONEER/grown.dat", "PIONEER/touched.dat", "PIONEER/madeByAPlayer.dat"};
    std::string got;
    for (const std::string &name : changed) {
        got += name + " ";
    }
    expect(changed == expected, "as before, as the backup, or gone is fine; anything else is named (got: " + got + ")");

    // A player's write checkpointed into the main file and its log
    // removed can leave the fingerprint as it was; the time then differs.
    // Any other time counts, earlier ones too: an XDJ-RX2 stamps its files
    // 2017-01-01.
    for (const std::int64_t other : {start + 3600, std::int64_t(1'483'228'800), backup}) {
        setDbTime(other);
        changed = filesChangedSinceRestore(root, stamps);
        expect(changed.size() == 4 && changed.back() == "Engine Library/Database2/m.db",
               "the start's database with another time is named (" + std::to_string(other) + ")");
    }
    setDbTime(start);

    appendEngineDbRow(db, "Contents/written-by-a-player.mp3");
    setDbTime(backup);
    changed = filesChangedSinceRestore(root, stamps);
    expect(changed.size() == 4 && changed.back() == "Engine Library/Database2/m.db",
           "a database a player wrote to is named");

    stamps.back().finishedFingerprint = fingerprintOf(db);
    changed = filesChangedSinceRestore(root, stamps);
    expect(changed == expected, "a database as the restore itself left it is not");
    setDbTime(start);
    changed = filesChangedSinceRestore(root, stamps);
    expect(changed.size() == 4 && changed.back() == "Engine Library/Database2/m.db",
           "a database as the restore left it but with another time is named");

    // Cut while the restore placed the database (review SHOULD): the
    // main file as before, or as in the backup, with its -wal set aside
    // or not yet placed. The stamps knew the set with a log.
    const auto fp = seabass::infrastructure::stick_backup::fingerprintDbSet(db);
    expect(fp && !fp->hasWal && !fp->hasJournal, "the fixture database has no log beside it");
    auto withLog = *fp;
    withLog.hasWal = true;
    withLog.walSize = 4152;
    withLog.walSalt1 = 7;
    withLog.walSalt2 = 9;
    stamps.back().finishedFingerprint.clear();
    stamps.back().startFingerprint = withLog.toHex();
    setDbTime(start);
    changed = filesChangedSinceRestore(root, stamps);
    expect(changed == expected, "the main file as before, its -wal set aside, is not a player's change");
    stamps.back().startFingerprint = "not-this-one";
    stamps.back().backupFingerprint = withLog.toHex();
    setDbTime(backup);
    changed = filesChangedSinceRestore(root, stamps);
    expect(changed == expected, "the backup's main file placed, its -wal not yet, is not a player's change");
    auto otherCounter = withLog;
    otherCounter.changeCounter += 1;
    stamps.back().backupFingerprint = otherCounter.toHex();
    changed = filesChangedSinceRestore(root, stamps);
    expect(changed.size() == 4 && changed.back() == "Engine Library/Database2/m.db",
           "a main file neither as before nor as the backup is still named");

    fs::remove_all(root);
    std::cout << (failures == 0 ? "restore_library_stamps: all cases pass" : "restore_library_stamps: FAILED") << std::endl;
    return failures == 0 ? 0 : 1;
}
