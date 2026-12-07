// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// makeOwnFolder(): a folder nobody else has, whatever the clock says (#244).

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "infrastructure/own_folder.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using seabass::infrastructure::makeOwnFolder;
namespace fs = std::filesystem;

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "own_folder_test";
    fs::create_directories(root);

    // 1. Two threads, as fast as they go, with the same prefix: no name
    //    holds a time, so this is the clock standing still.
    {
        constexpr int Each = 500;
        std::vector<fs::path> made[2];
        const auto make = [&root](std::vector<fs::path> &into) {
            for (int i = 0; i < Each; ++i) {
                into.push_back(makeOwnFolder(root, "a-"));
            }
        };
        std::thread other(make, std::ref(made[1]));
        make(made[0]);
        other.join();
        std::set<fs::path> all(made[0].begin(), made[0].end());
        all.insert(made[1].begin(), made[1].end());
        assert(all.size() == 2 * Each && "no two calls gave the same folder");
        for (const fs::path &folder : all) {
            assert(fs::is_directory(folder));
        }
        std::cout << "case 1 (two threads, a different folder each time) OK\n";
    }

    // 2. The next names taken, by a folder with something in it and by a
    //    file: passed over, both left as they were.
    {
        const std::string last = seabass::pathToUtf8(makeOwnFolder(root, "b-").filename());
        const std::size_t dash = last.rfind('-') + 1;
        const unsigned long long serial = std::stoull(last.substr(dash));
        const auto next = [&](int ahead) { return root / (last.substr(0, dash) + std::to_string(serial + ahead)); };
        fs::create_directories(next(1));
        std::ofstream(next(1) / "0") << "another save's copy";
        std::ofstream(next(2)) << "a file";
        assert(makeOwnFolder(root, "b-") == next(3));
        assert(fs::exists(next(1) / "0") && fs::is_regular_file(next(2)));
        std::cout << "case 2 (a name already taken is passed over) OK\n";
    }

    // 3. A parent that is not there, or is a file, is an error and no
    //    endless search for a free name.
    {
        std::ofstream(root / "file") << "in the way";
        for (const char *parent : {"missing", "file"}) {
            bool refused = false;
            try {
                makeOwnFolder(root / parent, "c-");
            } catch (const fs::filesystem_error &) {
                refused = true;
            }
            assert(refused);
        }
        std::cout << "case 3 (a folder that cannot be made is an error) OK\n";
    }

    fs::remove_all(root);
    std::cout << "own_folder_test: all cases passed\n";
    return 0;
}
