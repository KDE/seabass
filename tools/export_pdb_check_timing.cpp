// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Times the look at export.pdb before a Save that follows one that did not
// finish (gui::damagedByUnfinishedSave(), #428), on a copy it makes:
//
//   export_pdb_check_timing <export.pdb> <work-dir> [rounds]
//
// The largest in the fixtures is
// tests/fixtures/anonymized_library/rekordbox/rekordbox/export.pdb. The copy
// is in the system's memory by then: a stick adds the time to read its size.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <vector>

#include "gui/edit/carry_on_check.hpp"
#include "infrastructure/paths/utf8_path.hpp"

int main(int argc, char **argv)
{
    if (argc < 3) {
        std::fprintf(stderr, "usage: export_pdb_check_timing <export.pdb> <work-dir> [rounds]\n");
        return 2;
    }
    namespace fs = std::filesystem;
    try {
        const fs::path from = argv[1];
        const fs::path pioneer = fs::path(argv[2]) / "export-pdb-check-timing" / "PIONEER";
        const int rounds = argc > 3 ? std::max(1, std::atoi(argv[3])) : 20;
        fs::create_directories(pioneer / "rekordbox");
        fs::copy_file(from, pioneer / "rekordbox" / "export.pdb", fs::copy_options::overwrite_existing);
        std::vector<double> ms;
        for (int i = 0; i < rounds; ++i) {
            const auto start = std::chrono::steady_clock::now();
            const auto found = seabass::gui::damagedByUnfinishedSave(seabass::pathToUtf8(pioneer), {});
            ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            if (!found.damaged.empty() || !found.notChecked.empty()) {
                std::fprintf(stderr, "not whole: %s%s\n", found.damaged.c_str(), found.notChecked.c_str());
                return 1;
            }
        }
        std::sort(ms.begin(), ms.end());
        std::printf("%llu bytes, %d rounds: median %.1f ms, worst %.1f ms\n",
                    static_cast<unsigned long long>(fs::file_size(from)), rounds, ms[ms.size() / 2], ms.back());
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
    return 0;
}
