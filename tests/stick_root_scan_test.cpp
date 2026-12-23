// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// scanMountedRoot()'s peek at a drive's top level: a root that cannot be
// listed says so, so the Format page never calls such a drive empty.

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>

#include "infrastructure/media/stick_root_scan.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using seabass::application::DetectedStick;
using seabass::infrastructure::media::scanMountedRoot;

int main()
{
    const fs::path scratch = seabass::testing::scratchRoot();

    fs::create_directories(scratch / "empty");
    DetectedStick empty;
    scanMountedRoot(seabass::pathToUtf8(scratch / "empty"), empty);
    assert(!empty.rootUnlisted && empty.rootEntries.empty());

    fs::create_directories(scratch / "used" / "Contents");
    DetectedStick used;
    scanMountedRoot(seabass::pathToUtf8(scratch / "used"), used);
    assert(!used.rootUnlisted && used.rootEntries.size() == 1 && used.rootEntries[0] == "Contents/");

    // A file where the root should be: nothing can be listed.
    std::ofstream(scratch / "not-a-folder") << "x";
    DetectedStick unlisted;
    scanMountedRoot(seabass::pathToUtf8(scratch / "not-a-folder"), unlisted);
    assert(unlisted.rootUnlisted && unlisted.rootEntries.empty());

    std::cout << "stick_root_scan_test: all checks passed\n";
    return 0;
}
