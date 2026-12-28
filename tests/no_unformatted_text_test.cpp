// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Every Text, Label, TextEdit and TextArea in the QML says its textFormat.
//
// A text without one is AutoText: if it looks like markup, Qt draws it as
// HTML. Track titles, artists, playlist names and folder names come from
// tags, libraries and sticks, so a title such as `Song <b>Mix</b>` would be
// drawn bold with its brackets gone, and one with an <img src="http://...">
// could make Seabass fetch a picture from the internet (#533). The rule is
// the same everywhere: Text.PlainText, unless the text is markup of ours on
// purpose. Those few files are listed below; a name that goes into their
// markup has to be escaped first.
//
// A second check keeps the list honest: StyledText, RichText, MarkdownText
// and AutoText may only appear in the listed files.

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;

namespace {

// Files whose markup is ours on purpose (links and colours in our own
// sentences). Anything from outside that is put into them is escaped.
const std::set<std::string> kMarkupFiles = {
    "AboutPage.qml",
    "BeatGridsWaveformsPage.qml",
    "DonationPage.qml",
    "MetadataBackupPage.qml",
    "RekordboxExportSyncPage.qml",
    "StickListPage.qml",
    "SyncPage.qml",
    "game/GameView.qml",
    "common/InfoButton.qml",
};

const std::set<std::string> kTextTypes = {"Text", "Label", "TextEdit", "TextArea"};

struct Block {
    std::string type;
    std::size_t open;
    std::size_t close;
};

// Element blocks of a QML source, skipping strings and comments.
std::vector<Block> blocks(const std::string &src, std::string &direct)
{
    std::vector<Block> out;
    struct Open {
        std::string type;
        std::size_t at;
    };
    std::vector<Open> stack;
    const std::size_t n = src.size();
    // `clean` is the source with strings and comments blanked, same length.
    std::string clean = src;
    for (std::size_t i = 0; i < n;) {
        const char c = src[i];
        if (c == '/' && i + 1 < n && src[i + 1] == '/') {
            while (i < n && src[i] != '\n') {
                clean[i++] = ' ';
            }
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            const std::size_t end = src.find("*/", i + 2);
            const std::size_t stop = end == std::string::npos ? n : end + 2;
            for (; i < stop; ++i) {
                if (src[i] != '\n') {
                    clean[i] = ' ';
                }
            }
            continue;
        }
        if (c == '"' || c == '\'' || c == '`') {
            const char q = c;
            ++i;
            while (i < n && src[i] != q) {
                if (src[i] == '\\') {
                    clean[i++] = ' ';
                }
                if (i < n && src[i] != '\n') {
                    clean[i] = ' ';
                }
                ++i;
            }
            ++i;
            continue;
        }
        ++i;
    }
    static const std::regex nameBefore(R"(([A-Za-z_][\w.]*)\s*$)");
    for (std::size_t i = 0; i < n; ++i) {
        if (clean[i] == '{') {
            const std::size_t from = i > 80 ? i - 80 : 0;
            const std::string before = clean.substr(from, i - from);
            std::smatch m;
            std::string type;
            if (std::regex_search(before, m, nameBefore)) {
                type = m[1];
                const auto dot = type.rfind('.');
                if (dot != std::string::npos) {
                    type = type.substr(dot + 1);
                }
            }
            stack.push_back({type, i});
        } else if (clean[i] == '}' && !stack.empty()) {
            out.push_back({stack.back().type, stack.back().at, i});
            stack.pop_back();
        }
    }
    direct = clean;
    return out;
}

// The body of a block with nested blocks removed.
std::string ownBody(const std::string &clean, const Block &b)
{
    std::string body;
    int depth = 0;
    for (std::size_t i = b.open + 1; i < b.close; ++i) {
        if (clean[i] == '{') {
            ++depth;
        } else if (clean[i] == '}') {
            --depth;
        } else if (depth == 0) {
            body.push_back(clean[i]);
        }
    }
    return body;
}

int lineOf(const std::string &src, std::size_t at)
{
    return 1 + static_cast<int>(std::count(src.begin(), src.begin() + static_cast<std::ptrdiff_t>(at), '\n'));
}

} // namespace

int main()
{
    const fs::path sourceDir = seabass::pathFromUtf8(SEABASS_SOURCE_DIR);
    const fs::path qmlRoot = sourceDir / "src" / "gui" / "qml";
    if (!fs::is_directory(qmlRoot)) {
        std::cerr << "FAIL: " << qmlRoot << " is not a directory; this test cannot check anything.\n";
        return 1;
    }

    const std::regex hasFormat(R"((^|[;\s])textFormat\s*:)");
    const std::regex markupFormat(R"(\b(Text|TextEdit|TextArea)\.(StyledText|RichText|MarkdownText|AutoText)\b)");

    std::vector<std::string> missing;
    std::vector<std::string> strayMarkup;
    std::size_t filesScanned = 0;
    std::size_t textsSeen = 0;
    std::size_t markupSeen = 0;
    for (const auto &entry : fs::recursive_directory_iterator(qmlRoot)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".qml") {
            continue;
        }
        std::ifstream in(entry.path(), std::ios::binary);
        if (!in) {
            continue;
        }
        const std::string src((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        ++filesScanned;
        const std::string rel = seabass::pathToGenericUtf8(fs::relative(entry.path(), qmlRoot));
        const std::string relFromRoot = seabass::pathToGenericUtf8(fs::relative(entry.path(), sourceDir));

        std::string clean;
        for (const Block &b : blocks(src, clean)) {
            if (kTextTypes.count(b.type) == 0) {
                continue;
            }
            ++textsSeen;
            if (!std::regex_search(ownBody(clean, b), hasFormat)) {
                missing.push_back(relFromRoot + ":" + std::to_string(lineOf(src, b.open)) + ": " + b.type);
            }
        }
        // Markup formats, in the code (comments and strings are blanked).
        std::size_t uses = std::distance(std::sregex_iterator(clean.begin(), clean.end(), markupFormat),
                                         std::sregex_iterator());
        markupSeen += uses;
        if (uses > 0 && kMarkupFiles.count(rel) == 0) {
            strayMarkup.push_back(relFromRoot + " (" + std::to_string(uses) + ")");
        }
    }

    // It has to be able to fail: the scan has to have found Texts, and
    // the listed markup files have to still use markup, or the list is stale.
    if (filesScanned == 0 || textsSeen == 0 || markupSeen == 0) {
        std::cerr << "FAIL: scanned " << filesScanned << " QML file(s), " << textsSeen << " text element(s), "
                  << markupSeen << " markup format(s); this test proved nothing.\n";
        return 1;
    }
    int failed = 0;
    if (!missing.empty()) {
        std::cerr << "FAIL: " << missing.size() << " text element(s) without textFormat; add "
                  << "`textFormat: Text.PlainText` (names from files, tags, libraries and sticks are not markup):\n";
        for (const auto &hit : missing) {
            std::cerr << "  " << hit << "\n";
        }
        failed = 1;
    }
    if (!strayMarkup.empty()) {
        std::cerr << "FAIL: markup text format outside the listed files (kMarkupFiles in this test); "
                  << "if the markup is on purpose, list the file and escape every name put into it:\n";
        for (const auto &hit : strayMarkup) {
            std::cerr << "  " << hit << "\n";
        }
        failed = 1;
    }
    if (failed != 0) {
        return 1;
    }
    std::cout << textsSeen << " text element(s) in " << filesScanned << " QML file(s), all with a textFormat; "
              << markupSeen << " markup format(s), all in listed files\n";
    return 0;
}
