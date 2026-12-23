// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The look before a save carries on: a file or folder that cannot be
// looked at is a finding, not "nothing there", and Carry On stays offered.

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "gui/edit/carry_on_check.hpp"
#include "infrastructure/paths/utf8_path.hpp"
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

}  // namespace

int main()
{
    check(Stick().problems().empty(), "a stick with nothing on it has no findings");

    cannotLookAt("PIONEER/rekordbox/export.pdb", "export.pdb could not be looked at (");
    cannotLookAt("Engine Library/Database2/m.db", "m.db could not be looked at (");
    cannotLookAt("PIONEER/rekordbox/exportLibrary.db-journal", "exportLibrary.db-journal could not be looked at (");
    cannotLookAt("PIONEER/rekordbox", "the folder rekordbox could not be looked at (");
    cannotLookAt("Engine Library/Database2", "the folder Database2 could not be looked at (");

    if (failures != 0) {
        return EXIT_FAILURE;
    }
    std::cout << "OK\n";
    return EXIT_SUCCESS;
}
