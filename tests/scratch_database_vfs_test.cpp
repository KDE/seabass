// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Which files the scratch database VFS takes for scratch copies, whose
// flushes it leaves out. A file it takes wrongly is a database of the
// stick's that is never flushed; one it misses costs only time. So the
// edges: a folder beside a registered one whose name starts the same, the
// folder itself, a registration with a trailing separator, one through a
// symbolic link, and two sessions sharing one folder.

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>

#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/scratch_database_vfs.hpp"

namespace fs = std::filesystem;
using seabass::infrastructure::isInScratchDatabaseFolder;
using seabass::infrastructure::ScratchDatabaseFolder;

namespace
{

int g_failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        ++g_failures;
    }
}

}  // namespace

int main()
{
    std::error_code ec;
    const fs::path root = fs::temp_directory_path() / ("scratch_database_vfs_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::remove_all(root, ec);
    const fs::path scratch = root / "scratch";
    const fs::path sibling = root / "scratch2";
    fs::create_directories(scratch);
    fs::create_directories(sibling);
    fs::create_directories(scratch / "sub");

    // Nothing is registered yet.
    check(!isInScratchDatabaseFolder(scratch / "m.db"), "an unregistered folder is not scratch");

    {
        const ScratchDatabaseFolder registered(scratch);
        check(isInScratchDatabaseFolder(scratch / "m.db"), "a database in the folder is scratch");
        check(isInScratchDatabaseFolder(scratch / "m.db-journal"), "its journal is scratch");
        check(isInScratchDatabaseFolder(scratch / "sub" / "m.db"), "a folder inside it is scratch too");
        check(!isInScratchDatabaseFolder(sibling / "m.db"), "a sibling whose name starts the same is not scratch");
        check(!isInScratchDatabaseFolder(root / "scratchm.db"), "a file beside the folder whose name starts the same is not");
        check(!isInScratchDatabaseFolder(scratch), "the folder itself is not a file in it");
        check(!isInScratchDatabaseFolder(seabass::pathFromUtf8(seabass::pathToUtf8(scratch) + "/")),
              "nor is the folder with a separator after it");
        check(!isInScratchDatabaseFolder(root / "m.db"), "the folder above it is not scratch");
    }
    check(!isInScratchDatabaseFolder(scratch / "m.db"), "unregistered once the session is gone");

    // Registered with a trailing separator: the same folder, no wider.
    {
        const ScratchDatabaseFolder registered(seabass::pathFromUtf8(seabass::pathToUtf8(scratch) + "/"));
        check(isInScratchDatabaseFolder(scratch / "m.db"), "a trailing separator registers the same folder");
        check(!isInScratchDatabaseFolder(sibling / "m.db"), "and not its sibling");
    }
    check(!isInScratchDatabaseFolder(scratch / "m.db"), "the trailing separator registration is gone with it");

    // Registered through a symbolic link: SQLite may spell the file either
    // way (its unix xFullPathname resolves links).
    const fs::path link = root / "link";
    fs::create_directory_symlink(scratch, link, ec);
    if (ec) {
        std::cerr << "no symbolic link here (" << ec.message() << "), that part not checked\n";
    } else {
        {
            const ScratchDatabaseFolder registered(link);
            check(isInScratchDatabaseFolder(link / "m.db"), "through the link it is scratch");
            check(isInScratchDatabaseFolder(scratch / "m.db"), "and by its real path");
            check(!isInScratchDatabaseFolder(sibling / "m.db"), "and its real path's sibling is not");
        }
        check(!isInScratchDatabaseFolder(link / "m.db"), "the link's registration goes with the session");
        check(!isInScratchDatabaseFolder(scratch / "m.db"), "and so does the real path's");
    }

    // Two sessions on one folder: the first to go leaves it registered for
    // the other.
    {
        auto first = std::make_unique<ScratchDatabaseFolder>(scratch);
        auto second = std::make_unique<ScratchDatabaseFolder>(scratch);
        first.reset();
        check(isInScratchDatabaseFolder(scratch / "m.db"), "still scratch while the other session lives");
        second.reset();
        check(!isInScratchDatabaseFolder(scratch / "m.db"), "not once both are gone");
    }

    fs::remove_all(root, ec);
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "scratch_database_vfs_test: all checks passed\n";
    return 0;
}
