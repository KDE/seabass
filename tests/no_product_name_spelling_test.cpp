// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// One spelling of each product name, and no old ones, in anything a
// person reads on screen (#358).
//
// The app names the same products in several ways: "Engine OS" and
// "Engine Prime" beside "Engine DJ OS", a capital "Rekordbox" beside
// "rekordbox". The one spelling of each lives in
// src/domain/product_names.hpp (Engine DJ, Engine DJ library,
// Engine DJ OS, Engine DJ Desktop, rekordbox) and every string that
// names a product takes it from there, so this guard refuses the old
// spellings outright wherever they appear as text on screen:
//
// - "Engine OS" and "Engine Prime" without the "DJ" are never the
//   right name: the players' system is "Engine DJ OS" (a firmware
//   version is meant), the product and its format "Engine DJ".
// - "Rekordbox" with a capital R is never right: AlphaTheta's software
//   and format are "rekordbox", lowercase always, also at the start of
//   a sentence and in titles.
//
// Only string literals under src/ are checked, not comments and not
// identifiers: internal format strings ("engine", "rekordbox",
// "onelibrary"), property and role names ("hasRekordbox",
// "restoresToRekordbox"), object names, file names and log keys that
// other code parses stay as they are, and the allowlist below names
// each literal that carries such an identifier. The constants header
// itself is allowlisted as a whole: it is where the one spelling is
// defined.
//
// Like no_em_dashes_test, this scans the source rather than the running
// app on purpose: a rendered screen only shows the strings whatever the
// test drove happened to display.
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;

namespace
{

struct Hit
{
    std::string file;
    int line = 0;
    std::string text;
};

// One banned spelling, spelled here in two halves so that this file
// does not report itself if the scan is ever widened to tests/.
struct Banned
{
    const char *first;
    const char *second;
    const char *joined;  // what a hit reports
};

const Banned kBanned[] = {
    {"Engine", " OS", "Engine OS"},
    {"Engine", " Prime", "Engine Prime"},
    {"Rek", "ordbox", "Rekordbox"},
};

// Literals that carry an identifier other code parses, not text for a
// person: a hit of a banned token inside one of these is excused. The
// second half names the identifier as it appears in the literal.
const std::pair<const char *, const char *> kIdentifierAllowlist[] = {
    // Process names of the running software, matched against
    // /proc and the process list, not shown to anyone.
    {"src/infrastructure/system/rekordbox_process_detector.cpp", "Engine Prime"},
    {"src/infrastructure/system/rekordbox_process_detector.cpp", "Engine OS"},
    // Invariant messages quoting the function name.
    {"src/infrastructure/local/rekordbox_baseline_file.cpp", "RekordboxBaseline"},
    // A QML role name, read back by property name.
    {"src/gui/media_controller.cpp", "hasRekordbox"},
    {"src/gui/qml/StickListPage.qml", "hasRekordbox"},
    // QML_UNCREATABLE reason naming the populating class.
    {"src/gui/rekordbox_export_sync_list_model.hpp", "RekordboxExportSyncController"},
    // Role names of the sync list model ("restoresToRekordbox" & co).
    {"src/gui/rekordbox_export_sync_list_model.hpp", "OntoRekordbox"},
    {"src/gui/rekordbox_export_sync_list_model.cpp", "ToRekordbox"},
    {"src/gui/rekordbox_export_sync_list_model.cpp", "OntoRekordbox"},
    {"src/gui/qml/RekordboxExportSyncPage.qml", "ToRekordbox"},
    // An objectName tests find the row by.
    {"src/gui/qml/BeatGridsWaveformsPage.qml", "comparisonRekordbox"},
};

// Whole files the rule does not apply to: the header that defines the
// one spelling.
const char *const kFileAllowlist[] = {
    "src/domain/product_names.hpp",
};

bool fileAllowlisted(const std::string &file)
{
    for (const char *allowed : kFileAllowlist) {
        if (file == allowed) {
            return true;
        }
    }
    return false;
}

bool identifierAllowlisted(const std::string &file, const std::string &body, const std::string &banned)
{
    for (const auto &[f, ident] : kIdentifierAllowlist) {
        if (file == f && body.find(ident) != std::string::npos && body.find(banned) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// Pulls the bodies of the string literals out of one line of source,
// leaving comments, raw strings and character literals behind. Not a
// parser, just enough of one: the same line-at-a-time walk
// no_em_dashes_test uses, so SQL written as R"sql(...)sql" and a
// quoted phrase in a /* */ comment are never mistaken for text on
// screen.
class LiteralScanner
{
public:
    explicit LiteralScanner(bool cxx)
        : m_cxx(cxx)
    {
    }

    std::vector<std::string> literalsOn(const std::string &line)
    {
        std::vector<std::string> bodies;
        std::size_t i = 0;
        const std::size_t n = line.size();
        while (i < n) {
            if (!m_rawStringEnd.empty()) {
                const auto end = line.find(m_rawStringEnd, i);
                if (end == std::string::npos) {
                    return bodies;
                }
                i = end + m_rawStringEnd.size();
                m_rawStringEnd.clear();
                continue;
            }
            if (m_inBlockComment) {
                const auto end = line.find("*/", i);
                if (end == std::string::npos) {
                    return bodies;
                }
                i = end + 2;
                m_inBlockComment = false;
                continue;
            }
            const char c = line[i];
            if (c == '/' && i + 1 < n && line[i + 1] == '/') {
                return bodies;
            }
            if (c == '/' && i + 1 < n && line[i + 1] == '*') {
                m_inBlockComment = true;
                i += 2;
                continue;
            }
            if (m_cxx && c == '"' && i > 0 && line[i - 1] == 'R') {
                // R"delim( ... )delim", possibly spanning lines.
                const auto open = line.find('(', i);
                if (open == std::string::npos) {
                    return bodies;
                }
                m_rawStringEnd = ")" + line.substr(i + 1, open - i - 1) + "\"";
                i = open + 1;
                continue;
            }
            if (m_cxx && c == '\'') {
                // A character literal: 'x' or '\n' or '\''. Anything else
                // (a digit separator, an apostrophe in prose) is left alone.
                if (i + 2 < n && line[i + 1] != '\\' && line[i + 2] == '\'') {
                    i += 3;
                    continue;
                }
                if (i + 3 < n && line[i + 1] == '\\' && line[i + 3] == '\'') {
                    i += 4;
                    continue;
                }
                ++i;
                continue;
            }
            const bool opensLiteral = c == '"' || (!m_cxx && (c == '\'' || c == '`'));
            if (!opensLiteral) {
                ++i;
                continue;
            }
            std::string body;
            std::size_t j = i + 1;
            while (j < n && line[j] != c) {
                if (line[j] == '\\' && j + 1 < n) {
                    body += line.substr(j, 2);
                    j += 2;
                    continue;
                }
                body += line[j];
                ++j;
            }
            bodies.push_back(body);
            i = j + 1;
        }
        return bodies;
    }

private:
    bool m_cxx = false;
    bool m_inBlockComment = false;
    std::string m_rawStringEnd;
};

std::string trimmed(const std::string &line)
{
    const auto first = line.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return line;
    }
    std::string out = line.substr(first);
    if (out.size() > 96) {
        out = out.substr(0, 93) + "...";
    }
    return out;
}

}  // namespace

int main()
{
    const fs::path sourceDir = seabass::pathFromUtf8(SEABASS_SOURCE_DIR);
    // Only src/: the issue's rule is about the app's own text. The GUI
    // and the CLI under src/ carry every string a user sees.
    const fs::path root = sourceDir / "src";
    // The generated rekordbox parser is vendored output, not prose
    // anyone wrote here.
    const fs::path generated = sourceDir / "src" / "infrastructure" / "rekordbox" / "generated";
    if (!fs::is_directory(root)) {
        std::cerr << "FAIL: " << root << " is not a directory; this test cannot check anything.\n";
        return 1;
    }

    std::vector<Hit> hits;
    std::size_t filesScanned = 0;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const fs::path ext = entry.path().extension();
        // .qml carries almost every string a user sees; .cpp/.hpp
        // carry the rest (status messages, descriptions, tooltips
        // built controller-side, and everything the CLI prints);
        // .js is what QML pages import.
        if (ext != ".qml" && ext != ".cpp" && ext != ".hpp" && ext != ".js") {
            continue;
        }
        if (seabass::pathToGenericUtf8(entry.path()).rfind(seabass::pathToGenericUtf8(generated), 0) == 0) {
            continue;
        }
        std::ifstream in(entry.path());
        if (!in) {
            continue;
        }
        ++filesScanned;
        const std::string file = seabass::pathToGenericUtf8(fs::relative(entry.path(), sourceDir));
        if (fileAllowlisted(file)) {
            continue;
        }
        LiteralScanner scanner(ext == ".cpp" || ext == ".hpp");
        std::string line;
        int lineNumber = 0;
        while (std::getline(in, line)) {
            ++lineNumber;
            for (const std::string &body : scanner.literalsOn(line)) {
                for (const Banned &banned : kBanned) {
                    const std::string joined = std::string(banned.first) + banned.second;
                    if (body.find(joined) != std::string::npos
                        && !identifierAllowlisted(file, body, joined)) {
                        hits.push_back({file, lineNumber, trimmed(line)});
                        break;
                    }
                }
            }
        }
    }

    // The scan itself has to be able to fail. Finding no files would
    // report success while checking nothing, which is the failure mode
    // this whole suite keeps running into.
    if (filesScanned == 0) {
        std::cerr << "FAIL: scanned no files under " << root << ", so this test proved nothing.\n";
        return 1;
    }

    if (!hits.empty()) {
        std::cerr << "FAIL: " << hits.size() << " string literal(s) with an old product spelling under src/:\n";
        for (const auto &hit : hits) {
            std::cerr << "  " << hit.file << ":" << hit.line << ": " << hit.text << "\n";
        }
        std::cerr << "The one spelling of each product name is defined in src/domain/product_names.hpp: "
                     "\"Engine DJ\" (the product, and the format in a list or combo), \"Engine DJ library\" "
                     "(the data on the stick), \"Engine DJ OS\" (the players' system, a firmware version), "
                     "\"Engine DJ Desktop\" (the desktop software) and \"rekordbox\" (lowercase always).\n";
        return 1;
    }

    std::cout << "no \"Engine OS\", \"Engine Prime\" or capital \"Rekordbox\" in " << filesScanned
              << " source file(s) under src/\n";
    return 0;
}
