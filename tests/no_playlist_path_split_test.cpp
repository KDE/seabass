// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A playlist is never taken apart on a slash.
//
// A playlist is addressed by (library, playlist id) or by a list of
// names (PlaylistPath). A string with the names joined by "/" is for
// display only: it breaks on a name that contains "/" and cannot tell
// two playlists with the same path apart (issue #324).
//
// This scans every C++ and QML/JS file under src/ that mentions
// "playlist" for the spellings that split or prefix-match such a string:
// rfind, lastIndexOf, split, indexOf, find, find_first_of, find_last_of
// and section on a slash; startsWith(x + '/') and its % and rfind(x, 0)
// forms; and s[n] == '/' or c == '/' in a hand-written splitting loop. A line that carries "// path-ok: <reason>" on the same line as the code
// is exempt; the reason is required.
//
// Files that already had hits when the test was written are on the
// allowlist below, with their number of hits. The list may only shrink:
// more hits than listed fails, and so do fewer, so that the entry is
// lowered and a fixed file cannot regress unnoticed. Most listed hits are
// file paths in files that also talk about playlists; they get a
// "path-ok:" marker, or are removed, file by file.

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <regex>
#include <string>
#include <vector>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;

namespace
{

struct Hit
{
    int line = 0;
    std::string text;
};

// Hits per file that existed before the test. Never add an entry or raise
// a number; lower it when the test asks for it.
const std::map<std::string, int> &allowlist()
{
    static const std::map<std::string, int> all = {
        {"src/cli/main.cpp", 1},
        {"src/domain/engine_update_planning.cpp", 5},
        {"src/domain/playlist_tracks_deletion.cpp", 1},
        {"src/domain/rekordbox_baseline.cpp", 1},
        {"src/domain/rekordbox_xml.cpp", 1},
        {"src/gui/cleanup_controller.cpp", 1},
        {"src/gui/edit/changes/engine_playlist_changes.cpp", 1},
        {"src/gui/edit/changes/import_track_change.cpp", 1},
        {"src/gui/edit/changes/kept_analysis_save.cpp", 2},
        {"src/gui/edit/changes/playlist_edit_changes.cpp", 2},
        {"src/gui/edit/track_import_prepare.cpp", 2},
        {"src/gui/edit/track_import_staging.cpp", 1},
        {"src/gui/playlist_edit_controller.cpp", 1},
        {"src/gui/qml/AnonymizeLibraryPage.qml", 1},
        {"src/gui/qml/DuplicatesPage.qml", 1},
        {"src/gui/qml/LibraryHealthHubPage.qml", 1},
        {"src/gui/scan_controller.cpp", 4},
        {"src/infrastructure/engine/engine_artwork.cpp", 2},
        {"src/infrastructure/engine/engine_playlists.cpp", 2},
        {"src/infrastructure/engine/libdjinterop_engine_reader.cpp", 1},
        {"src/infrastructure/onelibrary/onelibrary_cue_writer.cpp", 7},
        {"src/infrastructure/rekordbox/pdb_row_writer.cpp", 5},
        {"src/infrastructure/rekordbox/rekordbox_library_anonymizer.cpp", 1},
        {"src/infrastructure/rekordbox/rekordbox_xml_writer.cpp", 1},
    };
    return all;
}

bool isCommentLine(const std::string &line)
{
    const auto first = line.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return true;
    }
    const std::string rest = line.substr(first);
    return rest.rfind("//", 0) == 0 || rest.rfind("/*", 0) == 0 || rest.rfind("*/", 0) == 0 || rest == "*"
        || rest.rfind("* ", 0) == 0;
}

std::string trimmed(const std::string &line)
{
    const auto first = line.find_first_not_of(" \t");
    std::string out = first == std::string::npos ? line : line.substr(first);
    if (out.size() > 110) {
        out = out.substr(0, 107) + "...";
    }
    return out;
}

std::string lower(std::string s)
{
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

// A slash as a character or string literal, in the spellings C++, Qt and
// JS use for one (with the u, U, L and u8 prefixes too).
#define LIT R"((?:u8|[uUL])?)"
#define SLASH R"((?:)" LIT R"(['"]/['"]|QLatin1Char\(\s*'/'\s*\)|QChar\(\s*)" LIT R"('/'\s*\)|QLatin1String\(\s*"/"\s*\)|QStringLiteral\(\s*"/"\s*\)|/\\//))"

const std::vector<std::regex> &patterns()
{
    static const std::vector<std::regex> all = {
        // Looking for or cutting at a slash.
        std::regex(R"((rfind|lastIndexOf|split|splitRef|indexOf|find_last_of|find_first_of|find|section)\(\s*)" SLASH),
        // startsWith(x + '/'), rfind(x + "/", 0), starts_with(x % '/')
        std::regex(R"((startsWith|starts_with|rfind)\((?:[^;()]|\([^()]*\))*[+%]\s*)" SLASH),
        // s[n] == '/' and c == '/' in a hand-written splitting loop.
        std::regex(R"((\]|\b\w+)\s*[!=]=\s*)" LIT R"('/')"),
    };
    return all;
}

// "// path-ok: reason" on the same line, after the last "//" of the line;
// a reason is required.
bool hasMarker(const std::string &line)
{
    const auto lastComment = line.rfind("//");
    if (lastComment == std::string::npos) {
        return false;
    }
    static const std::regex marker(R"(^//\s*path-ok:\s*\S)");
    return std::regex_search(line.substr(lastComment), marker);
}

}  // namespace

int main()
{
    const fs::path sourceDir = fs::path(SEABASS_SOURCE_DIR);
    const fs::path root = sourceDir / "src";
    if (!fs::is_directory(root)) {
        std::cerr << "FAIL: " << seabass::pathToUtf8(root) << " is not a directory; this test cannot check anything.\n";
        return 1;
    }
    std::map<std::string, std::vector<Hit>> hitsByFile;
    std::size_t filesScanned = 0;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string ext = seabass::pathToUtf8(entry.path().extension());
        if (ext != ".cpp" && ext != ".hpp" && ext != ".h" && ext != ".mm" && ext != ".qml" && ext != ".js") {
            continue;
        }
        std::ifstream in(entry.path());
        if (!in) {
            std::cerr << "FAIL: cannot open " << seabass::pathToUtf8(entry.path()) << "; the scan would silently skip it. Check that the file is readable.\n";
            return 1;
        }
        std::vector<std::string> lines;
        std::string line;
        bool mentionsPlaylist = false;
        while (std::getline(in, line)) {
            if (!mentionsPlaylist && lower(line).find("playlist") != std::string::npos) {
                mentionsPlaylist = true;
            }
            lines.push_back(line);
        }
        ++filesScanned;
        if (!mentionsPlaylist) {
            continue;
        }
        const std::string relative = seabass::pathToGenericUtf8(entry.path().lexically_relative(sourceDir));
        for (std::size_t i = 0; i < lines.size(); ++i) {
            if (isCommentLine(lines[i]) || hasMarker(lines[i])) {
                continue;
            }
            for (const std::regex &pattern : patterns()) {
                if (std::regex_search(lines[i], pattern)) {
                    hitsByFile[relative].push_back({static_cast<int>(i) + 1, trimmed(lines[i])});
                    break;
                }
            }
        }
    }
    if (filesScanned < 100) {
        std::cerr << "FAIL: scanned only " << filesScanned << " files; the tree layout has changed under this test.\n";
        return 1;
    }

    bool failed = false;
    for (const auto &[file, hits] : hitsByFile) {
        const auto allowed = allowlist().find(file);
        const int limit = allowed == allowlist().end() ? 0 : allowed->second;
        if (static_cast<int>(hits.size()) <= limit) {
            continue;
        }
        failed = true;
        std::cerr << "FAIL: " << file << " has " << hits.size() << " place(s) that split a path on \"/\" in a file about "
                  << "playlists (allowed: " << limit << "):\n";
        for (const Hit &hit : hits) {
            std::cerr << "  " << file << ":" << hit.line << ": " << hit.text << "\n";
        }
        std::cerr << "  Why: a playlist is addressed by (library, playlist id) or by a list of names. A joined \"/\" string "
                     "breaks on a name that contains \"/\" and cannot tell two playlists with the same path apart.\n"
                  << "  Next: use the playlist id or PlaylistPath. If the string is a file path or display only, "
                     "add \"// path-ok: <reason>\" on that line.\n";
    }
    for (const auto &[file, limit] : allowlist()) {
        if (!fs::exists(sourceDir / file)) {
            failed = true;
            std::cerr << "FAIL: " << file << " is on the allowlist but the file is gone; remove the entry in "
                         "tests/no_playlist_path_split_test.cpp.\n";
            continue;
        }
        const auto found = hitsByFile.find(file);
        const int count = found == hitsByFile.end() ? 0 : static_cast<int>(found->second.size());
        if (count < limit) {
            failed = true;
            std::cerr << "FAIL: " << file << " now has " << count << " hit(s), the allowlist says " << limit
                      << ". Good: lower the allowlist entry to " << count
                      << (count == 0 ? " (remove it)" : "") << " in tests/no_playlist_path_split_test.cpp so it cannot grow back.\n";
        }
    }
    if (failed) {
        return 1;
    }
    std::cout << "no_playlist_path_split_test passed (" << filesScanned << " files scanned)\n";
    return 0;
}
