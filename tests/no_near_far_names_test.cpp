// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Nothing is named near or far where windows.h can be in scope.
//
// windows.h defines both words as nothing, so "const bool near = true;"
// becomes "const bool = true;" there: an error on Windows only. The tests
// get windows.h through tests/scratch_path.hpp and others, so none of them
// uses the names, in src only the files that include it themselves do not.
// Comments and strings may say what they like.

#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;

namespace
{

bool inWord(char c)
{
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

// The source with its comments, strings and characters blanked, line breaks
// kept so that lines count the same.
std::string codeOnly(const std::string &source)
{
    std::string out = source;
    const auto blank = [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to && i < out.size(); ++i) {
            if (out[i] != '\n') {
                out[i] = ' ';
            }
        }
    };
    const auto after = [&](const std::string &what, std::size_t from) {
        const auto at = source.find(what, from);
        return at == std::string::npos ? source.size() : at + what.size();
    };
    for (std::size_t i = 0; i < source.size();) {
        std::size_t end = i + 1;
        const char c = source[i];
        if (source.compare(i, 2, "//") == 0) {
            end = source.find('\n', i);
            end = end == std::string::npos ? source.size() : end;
            blank(i, end);
        } else if (source.compare(i, 2, "/*") == 0) {
            end = after("*/", i + 2);
            blank(i, end);
        } else if (c == '"' && i > 0 && source[i - 1] == 'R') {
            const auto open = source.find('(', i);
            end = open == std::string::npos ? source.size() : after(")" + source.substr(i + 1, open - i - 1) + "\"", open);
            blank(i, end);
        } else if (c == '"' || c == '\'') {
            while (end < source.size() && source[end] != c && source[end] != '\n') {
                end += source[end] == '\\' ? 2 : 1;
            }
            ++end;
            blank(i, end);
        } else if (inWord(c)) {
            // A whole word or number, so that the ' in 10'000 opens nothing.
            const bool number = std::isdigit(static_cast<unsigned char>(c));
            while (end < source.size()
                   && (inWord(source[end])
                       || (number && source[end] == '\'' && end + 1 < source.size() && inWord(source[end + 1])))) {
                ++end;
            }
        }
        i = end;
    }
    return out;
}

// The lines on which the code uses either word.
std::vector<int> namesIn(const std::string &source)
{
    const std::string code = codeOnly(source);
    std::vector<int> lines;
    int line = 1;
    for (std::size_t i = 0; i < code.size();) {
        if (!inWord(code[i])) {
            line += code[i] == '\n';
            ++i;
            continue;
        }
        const std::size_t start = i;
        while (i < code.size() && inWord(code[i])) {
            ++i;
        }
        const std::string word = code.substr(start, i - start);
        if (word == "near" || word == "far") {
            lines.push_back(line);
        }
    }
    return lines;
}

// Whether the file itself includes windows.h, however it is spelled.
bool includesWindows(const std::string &source)
{
    std::string packed;
    for (const char c : source) {
        if (c == '\n' || !std::isspace(static_cast<unsigned char>(c))) {
            packed += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    return ("\n" + packed).find("\n#include<windows.h>") != std::string::npos;
}

int scan(const fs::path &folder, const fs::path &root, bool onlyWithWindows, int &read)
{
    int hits = 0;
    for (const auto &entry : fs::recursive_directory_iterator(folder)) {
        const fs::path ext = entry.path().extension();
        if (!entry.is_regular_file() || (ext != ".cpp" && ext != ".hpp" && ext != ".h")) {
            continue;
        }
        std::ifstream in(entry.path(), std::ios::binary);
        const std::string source{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        if (onlyWithWindows && !includesWindows(source)) {
            continue;
        }
        ++read;
        for (const int line : namesIn(source)) {
            std::cerr << "FAIL: " << seabass::pathToGenericUtf8(fs::relative(entry.path(), root)) << ":" << line
                      << " uses the name near or far, which windows.h defines away. Name it something else.\n";
            ++hits;
        }
    }
    return hits;
}

}  // namespace

int main()
{
    // The check itself, on what it must and must not catch.
    const std::vector<std::string> caught = {"const bool near = true;", "int n = 10'000; int far;", "f(\"a\\\"\", near);",
                                             "R\"x(\")x\"; far();", "/* a */ near", "'\"'; near; '\"'"};
    const std::vector<std::string> fine = {"// near", "/* far\n near */", "\"near\"", "R\"(\" near)\"", "nearest(far_off);",
                                           "\"\\\" far\""};
    int bad = 0;
    for (const auto &code : caught) {
        if (namesIn(code).size() != 1) {
            std::cerr << "FAIL: does not see the name in: " << code << "\n";
            ++bad;
        }
    }
    for (const auto &code : fine) {
        if (!namesIn(code).empty()) {
            std::cerr << "FAIL: sees a name in: " << code << "\n";
            ++bad;
        }
    }
    if (!includesWindows("#  include <Windows.h>\n") || includesWindows("// #include <windows.h>\n")) {
        std::cerr << "FAIL: does not tell which file includes windows.h\n";
        ++bad;
    }

    const fs::path root = seabass::pathFromUtf8(SEABASS_SOURCE_DIR);
    int tests = 0;
    int sources = 0;
    bad += scan(root / "tests", root, false, tests);
    bad += scan(root / "src", root, true, sources);
    std::cout << tests << " files of tests read, " << sources << " of src that include windows.h\n";
    if (tests < 100 || sources < 10) {
        std::cerr << "FAIL: too few files read for this to mean anything\n";
        ++bad;
    }
    return bad ? 1 : 0;
}
