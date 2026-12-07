// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// No file clock time is converted to or from the system clock anywhere
// but src/infrastructure/file_clock.hpp.
//
// No one spelling builds everywhere: MSVC's file_clock has no to_sys()
// or from_sys(), and Apple's libc++ has no std::chrono::clock_cast. The
// header picks per platform; toSystemClock() and toFileClock() are what
// to call. A Metadata Backup stamp called file_clock::to_sys on
// 7 December, and nothing on Linux said so (#149).
//
// A guard on the source, like no_float_charconv_test: what it prevents
// cannot be provoked on the platforms that run this suite. Every
// to_sys(, from_sys( and clock_cast< outside the header fails, in src/,
// lib/, tools/ and tests/, whatever clock it is called on (none of the
// others needs it here). Comments are not read. A call that is right
// where it stands (built for one standard library only) carries a
// "file-clock-ok:" comment with the reason on its own line, and only that
// line is skipped. What it cannot see: a call through an alias or
// a macro; third_party/.

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{

struct Hit
{
    std::string file;
    int line = 0;
    std::string text;
};

std::string codeOf(const std::string &line)
{
    const std::size_t comment = line.find("//");
    return comment == std::string::npos ? line : line.substr(0, comment);
}

void scan(const fs::path &file, const std::string &relative, std::vector<Hit> &hits)
{
    std::ifstream in(file);
    std::string line;
    int number = 0;
    static const std::regex call(R"(\b(to_sys|from_sys)\s*\(|\bclock_cast\s*<)");
    while (std::getline(in, line)) {
        ++number;
        // A plain search first: the regex on every line of the tree takes
        // tens of seconds.
        if (line.find("_sys") == std::string::npos && line.find("clock_cast") == std::string::npos) {
            continue;
        }
        if (line.find("file-clock-ok:") == std::string::npos && std::regex_search(codeOf(line), call)) {
            hits.push_back({relative, number, line});
        }
    }
}

}  // namespace

int main()
{
    const fs::path sourceDir = fs::path(SEABASS_SOURCE_DIR);
    std::vector<Hit> hits;
    std::size_t filesScanned = 0;
    for (const char *rootName : {"src", "lib", "tools", "tests"}) {
        const fs::path root = sourceDir / rootName;
        if (!fs::is_directory(root)) {
            std::cerr << "FAIL: " << root << " is not a directory; this test cannot check anything.\n";
            return 1;
        }
        for (const auto &entry : fs::recursive_directory_iterator(root)) {
            if (!entry.is_regular_file()) {
                continue;
            }
            const fs::path ext = entry.path().extension();
            if (ext != ".cpp" && ext != ".hpp" && ext != ".h" && ext != ".mm" && ext != ".cc" && ext != ".inc"
                && ext != ".inl" && ext != ".ipp") {
                continue;
            }
            const std::u8string relative = entry.path().lexically_relative(sourceDir).generic_u8string();
            const std::string text(relative.begin(), relative.end());
            if (text == "src/infrastructure/file_clock.hpp" || text == "tests/no_file_clock_conversions_test.cpp") {
                continue;
            }
            ++filesScanned;
            scan(entry.path(), text, hits);
        }
    }
    if (filesScanned < 500) {
        std::cerr << "FAIL: only " << filesScanned << " source files found under " << sourceDir
                  << "; this test is not looking at the tree.\n";
        return 1;
    }
    if (!hits.empty()) {
        for (const Hit &hit : hits) {
            std::cerr << hit.file << ":" << hit.line << ":\n    " << hit.text << "\n";
        }
        std::cerr << "FAIL: " << hits.size() << " clock conversion(s) MSVC or Apple's libc++ refuses. Use "
                  << "toSystemClock() or toFileClock() from src/infrastructure/file_clock.hpp.\n";
        return 1;
    }
    std::cout << "no file clock conversion outside file_clock.hpp in " << filesScanned << " source files OK\n";
    return 0;
}
