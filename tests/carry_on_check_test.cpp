// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The look before a save carries on: a file or folder that cannot be
// looked at is a finding, not "nothing there", and Carry On stays offered.
// The same before a save after one that did not finish (#418).

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <sqlite3.h>

#include "application/path_key.hpp"
#include "gui/edit/carry_on_check.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "read_stops.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        ++failures;
    }
}

struct Stick
{
    fs::path root = seabass::testing::scratchRoot() / "seabass_carry_on_check_test";
    fs::path pioneer = root / "PIONEER";
    fs::path engine = root / "Engine Library";

    Stick()
    {
        fs::remove_all(root);
        fs::create_directories(pioneer / "rekordbox");
        fs::create_directories(engine / "Database2");
    }

    std::vector<std::string> problems() const
    {
        return seabass::gui::stickProblemsBeforeCarryingOn(seabass::pathToUtf8(pioneer),
                                                           seabass::pathToUtf8(engine));
    }
};

// The one thing at `path` cannot be looked at: `says` is found, and no
// finding stops a restore from going on.
void cannotLookAt(const fs::path &relative, const std::string &says)
{
    const Stick stick;
    if (!seabass::testing::makeUnlookable(stick.root / relative)) {
        return;
    }
    const std::vector<std::string> found = stick.problems();
    bool said = false;
    std::string all;
    for (const std::string &problem : found) {
        said = said || problem.rfind(says, 0) == 0;
        all += "[" + problem + "]";
        check(!seabass::gui::problemBlocksAnyWrite(problem), "Carry On stays offered past: " + problem);
    }
    check(said, seabass::pathToGenericUtf8(relative) + " is said as \"" + says + "\": " + all);
}

// An m.db made here, held by another program until `release()`.
struct LockedDb
{
    sqlite3 *db = nullptr;

    explicit LockedDb(const fs::path &path)
    {
        check(sqlite3_open(seabass::pathToUtf8(path).c_str(), &db) == SQLITE_OK
                  && sqlite3_exec(db, "CREATE TABLE t (x TEXT); BEGIN EXCLUSIVE", nullptr, nullptr, nullptr) == SQLITE_OK,
              "m.db made and locked");
    }
    LockedDb(const LockedDb &) = delete;
    LockedDb &operator=(const LockedDb &) = delete;
    ~LockedDb() { release(); }
    void release()
    {
        sqlite3_close(db);
        db = nullptr;
    }
};

seabass::gui::AfterUnfinishedSave afterUnfinished(const Stick &stick)
{
    return seabass::gui::damagedByUnfinishedSave(seabass::pathToUtf8(stick.pioneer), seabass::pathToUtf8(stick.engine));
}

void writeJunk(const fs::path &path)
{
    std::ofstream(path, std::ios::binary) << std::string(8192, 'x');
}

// Nor does a save go on past a database that cannot be looked at, which is
// not called damaged.
void notWhole(const fs::path &relative, const std::string &says)
{
    const Stick stick;
    if (!seabass::testing::makeUnlookable(stick.root / relative)) {
        return;
    }
    const auto found = afterUnfinished(stick);
    check(found.notChecked.rfind(says, 0) == 0,
          seabass::pathToGenericUtf8(relative) + " is said as \"" + says + "\": " + found.notChecked);
    check(found.damaged.empty(), seabass::pathToGenericUtf8(relative) + " is not called damaged: " + found.damaged);
}

// What does not read, for restOfStickReads() and the save's check: the files
// named so, while it lives.
seabass::testing::ReadStops stopsAt(std::vector<fs::path> files)
{
    return seabass::testing::ReadStops([files = std::move(files)](const fs::path &asked) -> std::optional<std::size_t> {
        for (const fs::path &file : files) {
            if (asked == file) {
                return 0;
            }
        }
        return std::nullopt;
    });
}

}  // namespace

int main()
{
    check(Stick().problems().empty(), "a stick with nothing on it has no findings");

    cannotLookAt("PIONEER/rekordbox/export.pdb", "export.pdb could not be looked at (");
    cannotLookAt("Engine Library/Database2/m.db", "m.db could not be looked at (");
    cannotLookAt("PIONEER/rekordbox/exportLibrary.db-journal", "exportLibrary.db-journal could not be looked at (");
    cannotLookAt("PIONEER/rekordbox", "the folder rekordbox could not be looked at (");
    cannotLookAt("Engine Library/Database2", "the folder Database2 could not be looked at (");

    {
        const Stick stick;
        const auto found = afterUnfinished(stick);
        check(found.damaged.empty() && found.notChecked.empty(), "a stick with no database has none that is damaged");
    }
    notWhole("Engine Library/Database2/m.db", "m.db could not be looked at (");
    notWhole("PIONEER/rekordbox/exportLibrary.db", "exportLibrary.db could not be checked (");
    {
        // Locked: neither the save's check nor Carry On's calls it damaged.
        const Stick stick;
        LockedDb held(stick.engine / "Database2" / "m.db");
        const auto found = afterUnfinished(stick);
        check(found.damaged.empty() && found.notChecked.rfind("m.db could not be checked (", 0) == 0
                  && found.notChecked.find("locked") != std::string::npos,
              "a locked m.db could not be checked: [" + found.damaged + "] [" + found.notChecked + "]");
        std::string all;
        for (const std::string &problem : stick.problems()) {
            all += "[" + problem + "]";
        }
        check(all.find("[m.db could not be checked (") != std::string::npos && all.find("failed") == std::string::npos,
              "nor does Carry On's check call it damaged: " + all);
        held.release();
        const auto free = afterUnfinished(stick);
        check(free.damaged.empty() && free.notChecked.empty(),
              "and whole once it is free: [" + free.damaged + "] [" + free.notChecked + "]");
    }
    {
        const Stick stick;
        writeJunk(stick.engine / "Database2" / "m.db");
        const auto found = afterUnfinished(stick);
        check(found.damaged == "m.db is damaged" && found.notChecked.empty(),
              "junk is damage: [" + found.damaged + "] [" + found.notChecked + "]");
    }
    {
        // Damage counts for more than what could not be checked.
        const Stick stick;
        writeJunk(stick.engine / "Database2" / "m.db");
        if (seabass::testing::makeUnlookable(stick.pioneer / "rekordbox" / "exportLibrary.db")) {
            const auto found = afterUnfinished(stick);
            check(found.damaged == "m.db is damaged", "damage is said first: [" + found.damaged + "] [" + found.notChecked + "]");
        }
    }
    {
        // Which files say that the stick reads (#428). 0 bytes come of the
        // ones that do not.
        const Stick stick;
        const fs::path archive = stick.root / "backup.zip";
        const fs::path pdb = stick.pioneer / "rekordbox" / "export.pdb";
        const fs::path oneLibrary = stick.pioneer / "rekordbox" / "exportLibrary.db";
        const fs::path engine = stick.engine / "Database2" / "m.db";
        writeJunk(archive);
        const auto reads = [&](const std::vector<fs::path> &damaged) {
            const auto stops = stopsAt(damaged);
            std::set<std::string> keys;
            for (const fs::path &file : damaged) {
                keys.insert(seabass::application::normalizedPathKey(seabass::pathToUtf8(file)));
            }
            return seabass::gui::restOfStickReads(seabass::pathToUtf8(archive), seabass::pathToUtf8(stick.pioneer),
                                                  seabass::pathToUtf8(stick.engine), keys);
        };
        writeJunk(engine);
        check(reads({engine}), "the only library is damaged: the backup decides");
        writeJunk(oneLibrary);
        check(reads({engine}), "one of two is damaged, the other reads");
        check(!reads({engine, oneLibrary}), "both are damaged: the stick");
        std::ofstream(pdb, std::ios::binary).flush();
        check(!reads({engine, oneLibrary}), "an empty export.pdb proves nothing");
        writeJunk(pdb);
        check(reads({engine, oneLibrary}), "both are damaged, export.pdb reads");
        std::ofstream(archive, std::ios::binary).flush();
        check(!reads({engine}), "nor does an empty backup");
    }
    {
        // Databases the check cannot copy, and whose files do not read (#428).
        const Stick stick;
        const fs::path archive = stick.root / "backup.zip";
        const fs::path oneLibrary = stick.pioneer / "rekordbox" / "exportLibrary.db";
        const fs::path engine = stick.engine / "Database2" / "m.db";
        writeJunk(archive);
        const auto looked = [&](const std::string &what, const std::vector<fs::path> &unreadable,
                                const std::string &damaged, const std::string &stickFails) {
            const auto stops = stopsAt(unreadable);
            const auto found = seabass::gui::damagedByUnfinishedSave(
                seabass::pathToUtf8(stick.pioneer), seabass::pathToUtf8(stick.engine), seabass::pathToUtf8(archive));
            check(found.damaged == damaged && found.stickFails == stickFails,
                  what + ": [" + found.damaged + "] [" + found.notChecked + "] [" + found.stickFails + "]");
        };
        writeJunk(engine);
        // A folder where its log would be: no copy of it can be made.
        fs::create_directories(stick.engine / "Database2" / "m.db-wal");
        looked("m.db reads", {}, "", "");
        looked("m.db does not", {engine}, "m.db is damaged", "");
        // A pull in a write leaves the rollback journal, which may be what
        // does not read: not "press Save again" for ever.
        const fs::path journal = stick.engine / "Database2" / "m.db-journal";
        writeJunk(journal);
        looked("its journal does not", {journal}, "m.db is damaged", "");
        // Two that do not read are the stick, as Undo has it, unless
        // something else reads.
        writeJunk(oneLibrary);
        fs::create_directories(stick.pioneer / "rekordbox" / "exportLibrary.db-wal");
        looked("both do not", {oneLibrary, engine}, "", "the rekordbox and Engine libraries");
        writeJunk(stick.pioneer / "rekordbox" / "export.pdb");
        // Bytes come of it, so the stick reads, but it is junk.
        looked("both do not, export.pdb does", {oneLibrary, engine}, "export.pdb is damaged", "");
        // Both are looked at, and only what that save backed up is mended.
        const auto keyOf = [](const fs::path &file) {
            return seabass::application::normalizedPathKey(seabass::pathToUtf8(file));
        };
        const auto stops = stopsAt({oneLibrary, journal});
        const auto mendedWith = [&](const std::set<std::string> &backedUp) {
            return seabass::gui::damagedByUnfinishedSave(seabass::pathToUtf8(stick.pioneer), seabass::pathToUtf8(stick.engine),
                                                         seabass::pathToUtf8(archive), backedUp);
        };
        const std::set<std::string> rekordbox{"the rekordbox library"};
        const std::set<std::string> engineOnly{"the Engine library"};
        const auto both = mendedWith({keyOf(oneLibrary), keyOf(stick.pioneer / "rekordbox" / "export.pdb"), keyOf(engine)});
        check(both.mended.size() == 2 && both.staysSo.empty(), "both are in the backup");
        const auto half = mendedWith({keyOf(oneLibrary), keyOf(engine)});
        check(half.mended == engineOnly && half.staysSo == rekordbox, "export.pdb is not: the rekordbox library stays damaged");
        const auto one = mendedWith({keyOf(engine)});
        check(one.mended == engineOnly && one.staysSo == rekordbox, "m.db is, its journal does not read: mended");
        const auto log = mendedWith({keyOf(journal)});
        check(log.mended == engineOnly && log.staysSo == rekordbox, "the journal itself is: mended");
        const auto none = mendedWith({});
        check(none.mended.empty() && none.staysSo.size() == 2, "neither is");
    }
    // export.pdb, after a save that did not finish (#428): whole, and cut
    // short, of zeros and junk; and one that does not read.
    notWhole("PIONEER/rekordbox/export.pdb", "export.pdb could not be looked at (");
    for (const std::string is : {"whole", "cut short", "zeros", "junk", "empty", "not read"}) {
        const Stick stick;
        const fs::path pdb = stick.pioneer / "rekordbox" / "export.pdb";
        const bool copied = is == "whole" || is == "cut short" || is == "not read";
        if (copied) {
            fs::copy_file(fs::path(SEABASS_SOURCE_DIR) / "tests/fixtures/testshark_t73/stick/PIONEER/rekordbox/export.pdb", pdb);
            if (is == "cut short") {
                fs::resize_file(pdb, 8192);
            }
        } else {
            std::ofstream(pdb, std::ios::binary) << std::string(is == "empty" ? 0 : 8192, is == "zeros" ? '\0' : 'x');
        }
        std::optional<seabass::testing::ReadStops> stops;
        if (is == "not read") {
            stops.emplace(pdb, 100);
        }
        const auto found = afterUnfinished(stick);
        const bool damaged = is != "whole" && is != "not read";
        check(found.damaged == (damaged ? "export.pdb is damaged" : "")
                  && (is == "not read" ? found.notChecked.rfind("export.pdb could not be checked (", 0) == 0
                                       : found.notChecked.empty())
                  && found.staysSo.size() == (damaged ? 1u : 0u),
              "export.pdb " + is + ": [" + found.damaged + "] [" + found.notChecked + "]");
    }
    // What integrity_check answers for a page it could not read, and for one
    // it could.
    check(seabass::gui::stoppedByAReadError("Tree 5 page 6: unable to get the page. error code=522"), "522 is a read error");
    check(!seabass::gui::stoppedByAReadError("Tree 2 page 2: btreeInitPage() returns error code 11"), "11 is damage");
    check(!seabass::gui::stoppedByAReadError("Tree 2 page 39 cell 82: Rowid 90 out of order"), "and so is this");

    if (failures != 0) {
        return EXIT_FAILURE;
    }
    std::cout << "OK\n";
    return EXIT_SUCCESS;
}
