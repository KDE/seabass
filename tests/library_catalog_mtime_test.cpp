// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>

#include "infrastructure/stick_backup/library_catalog_mtime.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"

#include "scratch_path.hpp"

using namespace seabass::infrastructure::stick_backup;
namespace fs = std::filesystem;

namespace
{

void writeFile(const fs::path &p, std::int64_t mtime)
{
    fs::create_directories(p.parent_path());
    {
        std::ofstream out(p, std::ios::binary);
        out << "x";
    }
    fs::last_write_time(p, fromUnixSeconds(mtime));
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_library_catalog_mtime_test";
    fs::remove_all(root);
    fs::create_directories(root);

    // Nothing there: unknown.
    assert(libraryCatalogModifiedAt(root) == 0);
    assert(libraryCatalogModifiedAt(root / "missing") == 0);

    // Audio does not count; the catalog does.
    writeFile(root / "Contents" / "a.mp3", 1'800'000'000);
    assert(libraryCatalogModifiedAt(root) == 0);
    writeFile(root / "PIONEER" / "rekordbox" / "export.pdb", 1'700'000'000);
    assert(libraryCatalogModifiedAt(root) == 1'700'000'000);

    // OneLibrary is a catalog too. A cue edit on a rekordbox stick writes the
    // analysis files and exportLibrary.db and leaves export.pdb at the date
    // of the last rekordbox export; ignoring it made an edited stick look
    // older than its backup, and the stick list offered to put the backup
    // back over the edit (found by the release rig).
    writeFile(root / "PIONEER" / "rekordbox" / "exportLibrary.db", 1'700'000'050);
    assert(libraryCatalogModifiedAt(root) == 1'700'000'050);
    writeFile(root / "PIONEER" / "rekordbox" / "exportLibrary.db-wal", 1'700'000'060);
    assert(libraryCatalogModifiedAt(root) == 1'700'000'060);

    // The newest of the databases wins, WAL included.
    writeFile(root / "Engine Library" / "Database2" / "m.db", 1'700'000'100);
    assert(libraryCatalogModifiedAt(root) == 1'700'000'100);
    writeFile(root / "Engine Library" / "Database2" / "m.db-wal", 1'700'000'200);
    assert(libraryCatalogModifiedAt(root) == 1'700'000'200);
    writeFile(root / "Engine Library" / "Database2" / "hm.db", 1'700'000'300);
    assert(libraryCatalogModifiedAt(root) == 1'700'000'300);
    // -shm is scratch and never consulted.
    writeFile(root / "Engine Library" / "Database2" / "m.db-shm", 1'900'000'000);
    assert(libraryCatalogModifiedAt(root) == 1'700'000'300);

    // As the time of a change: the same, while each of them can be right.
    constexpr std::int64_t Now = 1'700'100'000;  // November 2023
    assert(libraryChangedAt(root, Now) == 1'700'000'300);
    // Beside a database only what can be right counts.
    writeFile(root / "Engine Library" / "Database2" / "hm.db", 2'000'000'000);
    assert(libraryChangedAt(root, Now) == 1'700'000'200);
    // One database with the time of a player without a clock: not known. The
    // last New Year's Day is a day like any other.
    const fs::path pdb = root / "PIONEER" / "rekordbox" / "export.pdb";
    for (const std::int64_t noClock : {1'483'228'800, 1'483'232'700, 1'483'196'400, 315'532'800}) {
        writeFile(pdb, noClock);
        assert(libraryChangedAt(root, Now) == 0);
    }
    writeFile(pdb, 1'672'531'200);  // 1 January 2023
    assert(libraryChangedAt(root, Now) == 1'700'000'200);
    writeFile(pdb, 2'000'000'000);
    assert(libraryChangedAt(root, Now) == 0);

    for (const std::int64_t shift : {0, 2, 898, 3600, -3602, 20'700, 50'402, 61'200, -93'602}) {
        assert(canBeClockShift(shift));
    }
    for (const std::int64_t change : {3, 897, 3000, -3597, 97'200}) {
        assert(!canBeClockShift(change));
    }

    fs::remove_all(root);
    std::cout << "All library_catalog_mtime tests passed." << std::endl;
    return 0;
}
