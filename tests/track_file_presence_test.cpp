// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// application::trackFileIsPresent: only a file that is there is present.
// A directory where the file should be, which a half-finished copy or a
// filesystem repair leaves behind, is not.

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "application/track_file_presence.hpp"
#include "folder_link.hpp"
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

seabass::domain::Track trackAt(const fs::path &path)
{
    seabass::domain::Track track;
    track.filePath = seabass::pathToUtf8(path);
    return track;
}

bool present(const fs::path &path)
{
    return seabass::application::trackFileIsPresent(trackAt(path));
}

seabass::infrastructure::Presence presence(const fs::path &path, std::string *why = nullptr)
{
    return seabass::application::trackFilePresence(trackAt(path), why);
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_track_file_presence_test";
    fs::remove_all(root);
    fs::create_directories(root / "directory.mp3");
    std::ofstream(root / "regular.mp3") << "audio";

    check(present(root / "regular.mp3"), "a regular file is present");
    check(!present(root / "directory.mp3"), "a directory in the file's place is not present");
    check(!present(root / "missing.mp3"), "a missing file is not present");
    check(!present(fs::path()), "a row with no path has no file");

    // A link to a folder that has since gone: dangling.
    if (seabass::testing::diskHoldsNoLinks(root)) {
        std::cout << "a dangling link: NOT CHECKED here, this disk holds no links\n";
    } else {
        fs::create_directories(root / "target");
        const std::string error = seabass::testing::linkFolder(root / "target", root / "dangling.mp3");
        check(error.empty(), "the link could be made: " + error);
        fs::remove(root / "target");
        std::error_code ec;
        check(fs::symlink_status(root / "dangling.mp3", ec).type() != fs::file_type::not_found,
              "the dangling link is there to be judged");
        check(!present(root / "dangling.mp3"), "a dangling link is not present");
    }

    using seabass::infrastructure::Presence;
    check(presence(root / "regular.mp3") == Presence::There, "there");
    check(presence(root / "directory.mp3") == Presence::NotThere, "a folder is no track file");
    check(presence(root / "missing.mp3") == Presence::NotThere, "not there");
    check(presence(fs::path()) == Presence::NotThere, "a row with no path is not there");
    if (seabass::testing::makeUnlookable(root / "unlookable.mp3")) {
        std::string why;
        check(presence(root / "unlookable.mp3", &why) == Presence::CannotTell && !why.empty(),
              "a file that cannot be looked at is not said to be gone, and why is told");
        check(!present(root / "unlookable.mp3"), "nor is it present");
    }

    if (failures != 0) {
        return EXIT_FAILURE;
    }
    std::cout << "OK\n";
    return EXIT_SUCCESS;
}
