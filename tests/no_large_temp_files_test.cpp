// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Nothing large goes into the system temporary folder.
//
// On most Linux desktops /tmp is a tmpfs: what is written there is RAM,
// and on a machine with no swap a few copies of a track, a database or an
// archive's contents put the process (or the browser next to it) in the
// OOM killer's way. fs::space() on a tmpfs reports the mount's size
// limit, typically half the RAM, not what is free, so a space check
// before the copy does not protect against that either. Track audio,
// database copies and archive extracts belong next to what they are
// copied from or in the app's own data location, never in
// temp_directory_path(), QDir::tempPath() or QStandardPaths::TempLocation.
//
// A guard on the source, like no_narrow_path_conversions_test: a scan
// cannot tell what size a file will be, so every use of the temporary
// folder in src/ is listed below with what it holds, and a new one fails
// until someone has looked at it and added it here with its reason. Each
// entry pins how many uses its file has: one more is a new use nobody
// has looked at, one fewer means the entry is stale and should shrink.
//
// Two lists. smallFiles() is what belongs in temp: kilobytes, short-lived.
// knownLargeFiles() is what was already in temp when this test was
// written and is a database copy or an archive extract all the same:
// deliberate, measured in tens of megabytes on the collections tested,
// but exactly the class of thing this test exists to stop. They are listed
// so the guard can start green and are printed on every run so they stay
// in sight; they are not precedent for a new entry.

#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <regex>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{

struct Allowed
{
    const char *file;
    int uses;
    const char *why;
};

// Small files: kilobytes, gone when the operation ends.
const std::vector<Allowed> &smallFiles()
{
    static const std::vector<Allowed> all = {
        {"src/gui/backup_changelog_text.cpp", 1,
         "a plain-text history of one backup's manifest, written for the user to open: kilobytes"},
        {"src/infrastructure/local/empty_libraries.cpp", 1,
         "the empty libraries of Create Libraries, built before they go to the stick: no music, no size that grows"},
        {"src/gui/edit/changes/import_track_change.cpp", 1,
         "one cover JPEG handed to Engine for an imported track, a QTemporaryFile gone at the end of its block"},
        {"src/infrastructure/media/windows_usb_formatter.cpp", 1,
         "a PowerShell script and its one-line result file; Windows only, where %TEMP% is on disk"},
        {"src/infrastructure/file_holders.cpp", 1,
         "one empty file, made and deleted once per run to see whether asking Windows who has a file open counts the "
         "question's own open; Windows only, where %TEMP% is on disk"},
    };
    return all;
}

// Already in temp on master when this test was written, and large by
// this test's rule. Each is an open question, not an approval.
const std::vector<Allowed> &knownLargeFiles()
{
    static const std::vector<Allowed> all = {
        {"src/infrastructure/database_read_copy.hpp", 3,
         "DATABASE COPY: the read snapshot of a stick's m.db/exportLibrary.db and -wal (#105), kept while the stick "
         "is in; the other two uses sweep stale copies and name temp in an error"},
        {"src/gui/edit/format_write_session.cpp", 1,
         "DATABASE COPY: whole-file scratch copy of the catalog database for a large save, copied back at the end"},
        {"src/gui/edit/save_context.cpp", 2,
         "the checkpoints of every file a change writes go to the cache folder (#401); temp is only the fallback "
         "when that folder cannot be made, and the place the sweep of earlier versions' leftovers looks"},
        {"src/infrastructure/engine/libdjinterop_engine_library_creator.cpp", 1,
         "DATABASE BUILD: Create Engine Library builds the whole new m.db in temp, then copies it to the stick"},
    };
    return all;
}

struct Rule
{
    const char *why;
    std::regex pattern;
};

// Every spelling of "the system temporary folder" in C++ and Qt. A
// QTemporaryFile or QTemporaryDir with no template (or only a parent)
// lands in QDir::tempPath(); one with a template is placed by it, and
// the template's directory is what the other rules see.
const std::vector<Rule> &rules()
{
    static const std::vector<Rule> all = {
        {"std::filesystem::temp_directory_path()", std::regex(R"(\btemp_directory_path\s*\()")},
        {"QDir::tempPath() / QDir::temp()", std::regex(R"(\bQDir::temp(Path)?\s*\()")},
        {"QStandardPaths::TempLocation", std::regex(R"(\bTempLocation\b)")},
        {"QTemporaryFile/QTemporaryDir without a template lands in QDir::tempPath()",
         std::regex(R"(\bQTemporary(File|Dir)\b\s*>?\s*(\w+\s*)?(;|\(\s*\)|\{\s*\}|\(\s*(this|parent|\w+Parent)\s*\)))")},
        {"the C library's temporary files", std::regex(R"(\b(std::)?(tmpfile|tmpnam|tempnam|mkstemp|mkdtemp)\s*\()")},
        {"a hard-coded /tmp", std::regex(R"("/tmp\b)")},
        {"the Win32 temporary folder", std::regex(R"(\bGetTempPath2?[AW]?\s*\()")},
        {"the temporary folder by environment variable", std::regex(R"re("(TMPDIR|TEMP|TMP)")re")},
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
    if (rest.rfind("//", 0) == 0 || rest.rfind("/*", 0) == 0 || rest.rfind("*/", 0) == 0) {
        return true;
    }
    return rest == "*" || rest.rfind("* ", 0) == 0;
}

// Every rule's spelling has one of these in it: std::regex is slow, and
// most lines need not go through eight of them.
bool mayNameTemp(const std::string &line)
{
    for (const char *needle : {"emp", "tmp", "TMP", "TEMP"}) {
        if (line.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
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

struct Hit
{
    int line = 0;
    std::string why;
    std::string text;
};

}  // namespace

int main()
{
    const fs::path sourceDir = fs::path(SEABASS_SOURCE_DIR);
    const fs::path root = sourceDir / "src";
    if (!fs::is_directory(root)) {
        std::cerr << "FAIL: " << root << " is not a directory; this test cannot check anything.\n";
        return 1;
    }

    std::map<std::string, const Allowed *> allowed;
    for (const auto *list : {&smallFiles(), &knownLargeFiles()}) {
        for (const Allowed &entry : *list) {
            if (std::string(entry.why).empty() || entry.uses < 1) {
                std::cerr << "FAIL: allowlist entry " << entry.file << " needs a reason and a use count.\n";
                return 1;
            }
            allowed[entry.file] = &entry;
        }
    }

    std::map<std::string, std::vector<Hit>> hitsByFile;
    std::size_t filesScanned = 0;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const fs::path ext = entry.path().extension();
        if (ext != ".cpp" && ext != ".hpp" && ext != ".h" && ext != ".mm") {
            continue;
        }
        const std::string relative = entry.path().lexically_relative(sourceDir).generic_string();  // narrow-ok: src/ names are ASCII
        // Generated by kaitai-struct from the .ksy; not hand-written.
        if (relative.rfind("src/infrastructure/rekordbox/generated/", 0) == 0) {
            continue;
        }
        std::ifstream in(entry.path());
        if (!in) {
            continue;
        }
        ++filesScanned;
        std::string line;
        int lineNumber = 0;
        while (std::getline(in, line)) {
            ++lineNumber;
            if (isCommentLine(line) || !mayNameTemp(line)) {
                continue;
            }
            for (const Rule &rule : rules()) {
                if (std::regex_search(line, rule.pattern)) {
                    hitsByFile[relative].push_back({lineNumber, rule.why, trimmed(line)});
                    break;
                }
            }
        }
    }

    if (filesScanned < 100) {
        std::cerr << "FAIL: scanned only " << filesScanned << " files; the tree layout has changed under this test.\n";
        return 1;
    }

    int failures = 0;
    for (const auto &[file, hits] : hitsByFile) {
        const auto found = allowed.find(file);
        const int expected = found == allowed.end() ? 0 : found->second->uses;
        if (static_cast<int>(hits.size()) <= expected) {
            continue;
        }
        ++failures;
        std::cerr << "FAIL: " << file << " uses the system temporary folder " << hits.size() << " time(s), "
                  << expected << " allowed. On Linux that folder is usually RAM: track audio, database copies "
                  << "and archive extracts do not go there. A small, short-lived file may; add it to this "
                  << "test's allowlist with its reason.\n";
        for (const Hit &hit : hits) {
            std::cerr << "  " << file << ":" << hit.line << ": " << hit.text << "\n      " << hit.why << "\n";
        }
    }
    for (const auto &[file, entry] : allowed) {
        const auto found = hitsByFile.find(file);
        const int actual = found == hitsByFile.end() ? 0 : static_cast<int>(found->second.size());
        if (actual < entry->uses) {
            ++failures;
            std::cerr << "FAIL: stale allowlist entry: " << file << " is allowed " << entry->uses
                      << " use(s) of the temporary folder and has " << actual << "; lower the count"
                      << (actual == 0 ? " (remove the entry)" : "") << ".\n";
        }
    }
    if (failures > 0) {
        return 1;
    }

    std::cout << "no_large_temp_files_test passed (" << filesScanned << " files scanned). Still in temp although "
              << "large, each an open question:\n";
    for (const Allowed &entry : knownLargeFiles()) {
        std::cout << "  " << entry.file << ": " << entry.why << "\n";
    }
    return 0;
}
