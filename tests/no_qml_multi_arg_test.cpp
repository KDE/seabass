// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// No String.arg() with more than one argument in the QML (#382): the multi-argument form throws "String.arg():
// Invalid arguments" in Qt 6.8.3, silently inside a binding, which then evaluates to nothing: the "Not in every
// library" dialog of ScanPage showed no text at all when the Engine DJ library lacked the track. Chain them
// (.arg(a).arg(b)): one argument each, in every Qt. Scans the .qml and the .js files they import, leaving out
// comments and the inside of strings.

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;

// The index of the first top-level comma of the argument list that starts at `from` (just after "(") up to its
// closing parenthesis, or npos when there is none. Strings and brackets are skipped.
static std::size_t topLevelComma(const std::string &text, std::size_t from)
{
    int depth = 1;
    for (std::size_t i = from; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '"' || c == '\'') {
            for (++i; i < text.size() && text[i] != c; ++i) {
                i += text[i] == '\\' ? 1 : 0;
            }
        } else if (c == '(' || c == '[' || c == '{') {
            ++depth;
        } else if (c == ')' || c == ']' || c == '}') {
            if (--depth == 0) {
                return std::string::npos;
            }
        } else if (c == ',' && depth == 1) {
            return i;
        }
    }
    return std::string::npos;
}

// The text with comments blanked and the inside of strings blanked (quotes kept, newlines kept so line numbers hold):
// a ".arg(a, b)" in a comment or in a string is not a call.
static std::string withoutCommentsAndStrings(const std::string &text)
{
    std::string out = text;
    for (std::size_t i = 0; i < out.size(); ++i) {
        const char c = out[i];
        if (c == '/' && i + 1 < out.size() && out[i + 1] == '/') {
            for (; i < out.size() && out[i] != '\n'; ++i) {
                out[i] = ' ';
            }
        } else if (c == '/' && i + 1 < out.size() && out[i + 1] == '*') {
            const std::size_t end = out.find("*/", i + 2);
            const std::size_t stop = end == std::string::npos ? out.size() : end + 2;
            for (; i < stop; ++i) {
                out[i] = out[i] == '\n' ? '\n' : ' ';
            }
            --i;
        } else if (c == '"' || c == '\'' || c == '`') {
            for (++i; i < out.size() && out[i] != c && (c == '`' || out[i] != '\n'); ++i) {
                if (out[i] == '\\' && i + 1 < out.size()) {
                    out[i++] = ' ';
                }
                out[i] = out[i] == '\n' ? '\n' : ' ';
            }
        }
    }
    return out;
}

int main()
{
    const fs::path sourceDir = seabass::pathFromUtf8(SEABASS_SOURCE_DIR);
    const fs::path qmlRoot = sourceDir / "src" / "gui" / "qml";
    if (!fs::is_directory(qmlRoot)) {
        std::cerr << "FAIL: " << qmlRoot << " is not a directory; this test cannot check anything.\n";
        return 1;
    }

    std::vector<std::string> hits;
    std::size_t filesScanned = 0;
    std::size_t argCalls = 0;
    for (const auto &entry : fs::recursive_directory_iterator(qmlRoot)) {
        if (!entry.is_regular_file() || (entry.path().extension() != ".qml" && entry.path().extension() != ".js")) {
            continue;
        }
        std::ifstream in(entry.path(), std::ios::binary);
        std::stringstream buffer;
        buffer << in.rdbuf();
        const std::string text = withoutCommentsAndStrings(buffer.str());
        ++filesScanned;
        for (std::size_t at = text.find(".arg("); at != std::string::npos; at = text.find(".arg(", at + 1)) {
            ++argCalls;
            if (topLevelComma(text, at + 5) != std::string::npos) {
                int line = 1;
                for (std::size_t i = 0; i < at; ++i) {
                    line += text[i] == '\n' ? 1 : 0;
                }
                hits.push_back(seabass::pathToGenericUtf8(fs::relative(entry.path(), sourceDir)) + ":" + std::to_string(line));
            }
        }
    }

    // It has to be able to fail: no files, or no .arg() at all, means the scan looked in the wrong place.
    if (filesScanned == 0 || argCalls < 50) {
        std::cerr << "FAIL: scanned " << filesScanned << " QML/JS files with " << argCalls << " .arg() calls; the scan looked in the wrong place.\n";
        return 1;
    }
    if (!hits.empty()) {
        std::cerr << "FAIL: " << hits.size() << " .arg() call(s) with more than one argument (it throws in Qt 6.8.3, and the binding it is in is empty); chain .arg(a).arg(b):\n";
        for (const auto &hit : hits) {
            std::cerr << "  " << hit << "\n";
        }
        return 1;
    }
    std::cout << "no_qml_multi_arg_test: " << argCalls << " .arg() calls in " << filesScanned << " QML/JS files, every one with one argument\n";
    return 0;
}
