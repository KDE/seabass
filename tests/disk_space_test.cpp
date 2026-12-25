// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Free space on a completely full disk (#470): the "all ones" Apple's
// std::filesystem::space answers is read as what statvfs counted, and no
// source under src/ asks std::filesystem::space itself.

#include "infrastructure/paths/utf8_path.hpp"
#include "storageprobe/disk_space.hpp"

#include "scratch_path.hpp"

#include <cstdint>
#include <fstream>
#include <iostream>
#include <regex>
#include <string>

namespace fs = std::filesystem;
using storageprobe::withCounted;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << "\n";
    failures += ok ? 0 : 1;
}

bool same(const fs::space_info &info, std::uintmax_t capacity, std::uintmax_t free, std::uintmax_t available)
{
    return info.capacity == capacity && info.free == free && info.available == available;
}

}  // namespace

int main()
{
    constexpr auto AllOnes = static_cast<std::uintmax_t>(-1);
    constexpr std::uintmax_t Capacity = 251559936;

    check(same(withCounted({Capacity, AllOnes, AllOnes}, {0, 0}), Capacity, 0, 0), "a full disk has nothing free");
    check(same(withCounted({Capacity, AllOnes, AllOnes}, {65536, 32768}), Capacity, 65536, 32768),
          "room made between the two looks is what statvfs counted");
    check(same(withCounted({Capacity, 65536, AllOnes}, {65536, 0}), Capacity, 65536, 0), "only the reserve is left");
    check(same(withCounted({Capacity, 65536, 32768}, {0, 0}), Capacity, 65536, 32768), "a plain answer is left alone");
    check(same(withCounted({0, AllOnes, AllOnes}, {0, 0}), 0, AllOnes, AllOnes), "without a capacity it stays unknown");
    check(same(withCounted({AllOnes, AllOnes, AllOnes}, {0, 0}), AllOnes, AllOnes, AllOnes),
          "with an unknown capacity it stays unknown");

    std::error_code ec;
    const fs::space_info here = storageprobe::diskSpace(fs::temp_directory_path(), ec);
    check(!ec && here.capacity > 0 && here.available <= here.capacity, "a disk with room reads as usual");
    storageprobe::diskSpace(seabass::testing::scratchRoot() / "not-there", ec);
    check(static_cast<bool>(ec), "a folder that is not there is an error");

    const std::regex plain(R"(\b(fs|std::filesystem)::space\s*\()");
    int scanned = 0;
    const fs::path src = fs::path(SEABASS_SOURCE_DIR) / "src";
    for (const auto &entry : fs::recursive_directory_iterator(src)) {
        const auto extension = entry.path().extension();
        if ((extension != ".cpp" && extension != ".hpp") || entry.path().filename() == "disk_space.hpp") {
            continue;
        }
        ++scanned;
        std::ifstream in(entry.path());
        std::string line;
        for (int number = 1; std::getline(in, line); ++number) {
            const auto first = line.find_first_not_of(" \t");
            if (first != std::string::npos && line.compare(first, 2, "//") != 0 && std::regex_search(line, plain)) {
                check(false, seabass::pathToUtf8(entry.path().filename()) + ":" + std::to_string(number)
                          + " asks std::filesystem::space; use storageprobe::diskSpace()");
            }
        }
    }
    check(scanned > 100, "the sources were scanned: " + std::to_string(scanned));
    return failures == 0 ? 0 : 1;
}
