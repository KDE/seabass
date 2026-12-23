// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// infrastructure::lookAt: only a clean "not found" is "not there".

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "infrastructure/paths/log_bytes.hpp"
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

    // #415: a -wal SQLite has just deleted, held by a virus scanner, answers
    // "access denied" on Windows for a moment. It is asked again.
    {
        const auto refusedTimes = [](int times, std::errc why) {
            int asked = 0;
            std::error_code ec;
            seabass::infrastructure::askAgainWhileRefused(ec, [&](std::error_code &out) {
                out = asked++ < times ? std::make_error_code(why) : std::error_code();
                return 0;
            });
            return std::pair(asked, !ec);
        };
        check(refusedTimes(3, std::errc::permission_denied) == std::pair(4, true), "asked until it answers");
        check(refusedTimes(100, std::errc::permission_denied) == std::pair(7, false), "but not for ever");
        check(refusedTimes(100, std::errc::io_error) == std::pair(1, false), "and another failure is asked once");

        const fs::path wal = root / "size-wal";
        using seabass::infrastructure::logBytes;
        check(logBytes(wal) == std::optional<std::uintmax_t>(0), "no log is a log of nothing");
        std::ofstream(wal, std::ios::binary) << "12345";
        check(logBytes(wal) == std::optional<std::uintmax_t>(5), "a log has its size");
        fs::remove(wal);
        fs::create_directories(wal);
        check(!logBytes(wal).has_value(), "a folder there is not a log that can be measured");
    }

    fs::remove_all(root);
    if (failures != 0) {
        return EXIT_FAILURE;
    }
    std::cout << "OK\n";
    return EXIT_SUCCESS;
}
