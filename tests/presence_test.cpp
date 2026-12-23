// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// infrastructure::lookAt: only a clean "not found" is "not there".

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "infrastructure/paths/presence.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

namespace fs = std::filesystem;
using seabass::infrastructure::lookAt;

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

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_presence_test";
    fs::remove_all(root);
    fs::create_directories(root / "folder");
    std::ofstream(root / "file") << "x";

    check(lookAt(root / "file").isFile(), "a file is there, and a file");
    check(lookAt(root / "folder").isFolder(), "a folder is there, and a folder");
    check(lookAt(root / "missing").notThere(), "a missing entry is not there");
    check(lookAt(root / "missing" / "below").notThere(), "nothing is below a missing folder");
    check(lookAt(root / "file" / "below").notThere(), "nothing is below a file");

    if (seabass::testing::makeUnlookable(root / "loop")) {
        check(lookAt(root / "loop").cannotTell(), "a path that cannot be looked at is not called missing");
        check(static_cast<bool>(lookAt(root / "loop").error), "and says why");
        check(lookAt(root / "loop" / "below").cannotTell(), "nor is what is below it");
    }

    fs::remove_all(root);
    if (failures != 0) {
        return EXIT_FAILURE;
    }
    std::cout << "OK\n";
    return EXIT_SUCCESS;
}
