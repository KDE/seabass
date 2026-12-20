// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Every writer made for a stick is told the stick's root (#308).
//
// FilesystemBackupStore, FileOperationLog and PendingDeletionManifest make their folders only while the
// stick root they are given is a stick root now (paths::makeFolderOnStick); given none, they make them as
// ever, which at a pulled stick makes the root again at the mount point, on the computer's own disk. A
// writer that is built from a stick's own paths (stickBackupsDir(), stickOperationLog(),
// stickPendingDeletions(), backupDirForStickRoot(), ...) must therefore pass the root as its second
// argument. A guard on the source, as no_narrow_path_conversions_test is: it reads every construction of
// the three (a declaration, make_unique, emplace) in src/ and fails for one built from such a path that has
// no second argument. A writer that is not on a stick (a local store, a path of a test's own) is not caught.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "infrastructure/paths/utf8_path.hpp"

#ifndef SEABASS_SOURCE_DIR
#error "SEABASS_SOURCE_DIR must name the project's source folder"
#endif

namespace fs = std::filesystem;

namespace
{
// The argument list that starts at body[open] == '(' : its text and the number of top-level commas.
bool argumentsAt(const std::string &body, std::size_t open, std::string &text, int &commas)
{
    int depth = 0;
    commas = 0;
    for (std::size_t i = open; i < body.size(); ++i) {
        const char c = body[i];
        if (c == '(' || c == '{' || c == '[') {
            ++depth;
        } else if (c == ')' || c == '}' || c == ']') {
            if (--depth == 0) {
                text = body.substr(open + 1, i - open - 1);
                return true;
            }
        } else if (c == ',' && depth == 1) {
            ++commas;
        }
    }
    return false;
}
}  // namespace

int main()
{
    const fs::path source = fs::path(SEABASS_SOURCE_DIR);
    // A construction: the type, then a name and "(" (a declaration), or "<...>(" (make_unique), or the name of
    // a std::optional of it and ".emplace(".
    const std::regex construction(
        R"((FilesystemBackupStore|FileOperationLog|PendingDeletionManifest)\s+\w+\s*[({])"   // a declaration, also with braces
        R"(|(FilesystemBackupStore|FileOperationLog|PendingDeletionManifest)>\s*\()"           // make_unique, make_shared
        R"(|(FilesystemBackupStore|FileOperationLog|PendingDeletionManifest)\s*[({])"            // a temporary
        R"(|\w*(?:BackupStore|Log|Manifest)Opt\.emplace\()");                                  // an optional's emplace
    const std::regex stickPath(R"(stickBackupsDir|stickOperationLog|stickPendingDeletions|backupDirForStickRoot|operationLogForStickRoot|backupDirForCatalogPath|stickOrphanedDir)");
    int problems = 0;
    int seen = 0;
    for (const auto &entry : fs::recursive_directory_iterator(source / "src")) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const fs::path extension = entry.path().extension();
        if (extension != ".cpp" && extension != ".hpp") {
            continue;
        }
        std::ifstream in(entry.path());
        std::ostringstream text;
        text << in.rdbuf();
        const std::string body = text.str();
        // std::regex is very slow over a whole source file in a Debug build: look only where one of the names
        // (or an optional's emplace) is, in a window around it, and take each construction once.
        std::vector<std::size_t> hits;
        for (const char *word : {"FilesystemBackupStore", "FileOperationLog", "PendingDeletionManifest", "Opt.emplace("}) {
            for (std::size_t at = body.find(word); at != std::string::npos; at = body.find(word, at + 1)) {
                hits.push_back(at);
            }
        }
        std::set<std::size_t> opens;
        for (const std::size_t hit : hits) {
            const std::size_t start = hit > 40 ? hit - 40 : 0;
            const std::string window = body.substr(start, std::min<std::size_t>(200, body.size() - start));
            for (std::sregex_iterator it(window.begin(), window.end(), construction), end; it != end; ++it) {
                const std::size_t open = start + static_cast<std::size_t>(it->position() + it->length() - 1);
                if (!opens.insert(open).second) {
                    continue;
                }
            if (body[open] != '(' && body[open] != '{') {
                continue;
            }
            std::string arguments;
            int commas = 0;
            if (!argumentsAt(body, open, arguments, commas)) {
                continue;
            }
            ++seen;
            if (commas == 0 && std::regex_search(arguments, stickPath)) {
                ++problems;
                const int line = 1 + static_cast<int>(std::count(body.begin(), body.begin() + static_cast<std::ptrdiff_t>(open), '\n'));
                std::cerr << seabass::pathToGenericUtf8(fs::relative(entry.path(), source)) << ":" << line
                          << ": built from a stick's own path and not told the stick's root\n";
            }
        }
        }
    }
    if (seen < 15) {
        std::cerr << "FAIL: only " << seen << " constructions found; the guard no longer reads the source it was made for\n";
        return 1;
    }
    if (problems > 0) {
        std::cerr << "FAIL: pass the stick's root as the second argument (see this test)\n";
        return 1;
    }
    std::cout << "no_unrooted_stick_writers_test: " << seen << " constructions, every one on a stick is told its root\n";
    return 0;
}
