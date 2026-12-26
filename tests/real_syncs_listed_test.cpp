// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Source guard for tests/real_syncs.txt: a test that names a sync, counts
// them or measures a stick's writing is in that list, or says beside it why
// it needs no real ones:
//
//     // syncs may do nothing: <reason>
//
// Without this such a test would pass on a fsync() that does nothing. And
// every line of the list names a test that is there, with a reason.

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;

namespace
{

std::string readAll(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Names a test that checks a sync, counts them or times a stick would use.
const char *const AboutSyncs[] = {"fsync",           "fsyncs",        "fdatasync",         "syncfs",
                                  "sync_file_range", "fileFlushes",   "directorySyncs",    "sqliteSyncs",
                                  "filesystemFlushes", "StickWriteProbe", "slowWriteWarningFor", "stickSpeedAnswerFor",
                                  "setFileFlushObserverForTests", "archiveBarrierHookForTesting"};

bool inWord(char c)
{
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

bool namesWord(const std::string &source, const std::string &word)
{
    for (auto at = source.find(word); at != std::string::npos; at = source.find(word, at + 1)) {
        const auto end = at + word.size();
        if ((at == 0 || !inWord(source[at - 1])) && (end == source.size() || !inWord(source[end]))) {
            return true;
        }
    }
    return false;
}

bool excused(const std::string &source)
{
    const std::string words = "// syncs may do nothing: ";
    const auto at = source.find(words);
    return at != std::string::npos && at + words.size() < source.size()
        && !std::isspace(static_cast<unsigned char>(source[at + words.size()]));
}

bool needsListing(const std::string &source)
{
    return !excused(source)
        && std::any_of(std::begin(AboutSyncs), std::end(AboutSyncs), [&](const char *word) { return namesWord(source, word); });
}

}  // namespace

int main()
{
    int bad = 0;
    // The check itself, on what it must and must not catch.
    if (!needsListing("assert(::fsync(fd) == 0);") || !needsListing("counts.directorySyncs == 1")
        || needsListing("sync the playlists; my_fsync()") || needsListing("// fsync\n// syncs may do nothing: only printed\n")
        || !needsListing("// fsync\n// syncs may do nothing: \n")) {
        std::cerr << "FAIL: the guard's own pattern is wrong\n";
        return 1;
    }

    const fs::path tests = fs::path(SEABASS_SOURCE_DIR) / "tests";
    std::set<std::string> listed;
    std::istringstream list(readAll(tests / "real_syncs.txt"));
    for (std::string line; std::getline(list, line);) {
        if (line.empty() || line.front() == '#') {
            continue;
        }
        std::istringstream words(line);
        std::string name, reason;
        words >> name >> reason;
        if (reason.empty()) {
            std::cerr << "FAIL: tests/real_syncs.txt gives no reason for " << name << "\n";
            ++bad;
        }
        if (!fs::exists(tests / (name + ".cpp"))) {
            std::cerr << "FAIL: tests/real_syncs.txt names " << name << ", and there is no tests/" << name << ".cpp\n";
            ++bad;
        }
        listed.insert(name);
    }

    int scanned = 0;
    for (const auto &entry : fs::directory_iterator(tests)) {
        const std::string name = seabass::pathToUtf8(entry.path().stem());
        if (entry.path().extension() != ".cpp" || name == "real_syncs_listed_test" || name == "no_syncs_test") {
            continue;
        }
        ++scanned;
        if (!listed.contains(name) && needsListing(readAll(entry.path()))) {
            std::cerr << "FAIL: tests/" << name << ".cpp names a sync. If it checks one, or the order or the time of "
                      << "writing, list it in tests/real_syncs.txt; ctest makes syncs do nothing otherwise. If not, "
                      << "say so in it: // syncs may do nothing: <reason>\n";
            ++bad;
        }
    }
    if (scanned < 100 || listed.empty()) {
        std::cerr << "FAIL: read " << scanned << " tests and " << listed.size() << " lines, too few to be right\n";
        ++bad;
    }
    std::cout << scanned << " tests read, " << listed.size() << " listed\n";
    return bad ? 1 : 0;
}
