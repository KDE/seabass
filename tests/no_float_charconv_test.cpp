// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// No double goes through std::to_chars, std::from_chars or std::format in
// what the application is built from.
//
// Apple's libc++ has std::to_chars for a floating-point value only since
// macOS 13.3 and std::from_chars for one only since macOS 26, and
// std::format instantiates the first for a chrono value as well as for a
// number. The macOS package is built for macOS 12
// (tools/macos-monterey-dmg.sh), where the compiler refuses all three.
// Nothing says so on Linux or Windows: a restore's kept positions were
// written with them on 27 November and the macOS package did not build
// for two days before anyone saw it. What to use instead is in
// src/infrastructure/exact_double_text.hpp.
//
// A guard on the source, like no_narrow_path_conversions_test: what it
// prevents cannot be provoked on the platforms that run this suite. It
// is deliberately blunt, and it errs towards failing:
//
//   - std::to_chars, and std::format with its relatives (format_to,
//     format_to_n, vformat, vformat_to, formatted_size, print, println):
//     every call, since an integer has std::to_string and nothing here
//     needs any of them;
//   - std::from_chars: every call whose value argument is not plainly an
//     integer, that is, a name declared earlier in the same file with an
//     integer type, or with the type of a template parameter that the
//     file constrains with std::integral (which the compiler then holds
//     on every platform). A member, an expression, an unconstrained
//     template's type: the test cannot tell, so it fails.
//
// A call that is right where it stands carries a "charconv-ok:" comment
// with the reason, on its line or the line before, and is skipped.
//
// What it reads: src/, lib/ and tools/ (three of the tools are built with
// the application, tests or no tests). What it cannot see: a double
// written through a stream of a chrono value, which libc++ formats with
// std::format underneath; a call reached through a using-declaration or
// an alias; third_party/. The macOS package's own build is what catches
// those.

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{

struct Hit
{
    std::string file;
    int line = 0;
    std::string why;
    std::string text;
};

std::string trimmed(const std::string &line)
{
    const std::size_t first = line.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return {};
    }
    const std::size_t last = line.find_last_not_of(" \t\r");
    return line.substr(first, last - first + 1);
}

// The code of a line: what stands before a // comment. Good enough for a
// source tree that writes no "//" inside the string literals of such calls.
std::string codeOf(const std::string &line)
{
    const std::size_t comment = line.find("//");
    return comment == std::string::npos ? line : line.substr(0, comment);
}

bool marked(const std::vector<std::string> &lines, std::size_t index)
{
    const auto has = [](const std::string &line) { return line.find("charconv-ok:") != std::string::npos; };
    return has(lines[index]) || (index > 0 && has(lines[index - 1]));
}

// The arguments of the call whose opening parenthesis is at `open` in
// `text`, split at the commas of its own level. Empty when the call does
// not close within `text`.
std::vector<std::string> argumentsAt(const std::string &text, std::size_t open)
{
    std::vector<std::string> arguments;
    std::string current;
    int depth = 0;
    for (std::size_t i = open; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '(' || c == '[' || c == '{') {
            if (depth > 0) {
                current += c;
            }
            ++depth;
        } else if (c == ')' || c == ']' || c == '}') {
            --depth;
            if (depth == 0) {
                arguments.push_back(trimmed(current));
                return arguments;
            }
            current += c;
        } else if (c == ',' && depth == 1) {
            arguments.push_back(trimmed(current));
            current.clear();
        } else {
            current += c;
        }
    }
    return {};
}

// Where the function a line is in begins, near enough: the line after the
// nearest closing brace in the first column above it, which in this
// tree's layout (nothing at namespace level is indented) ends the
// function or type before. A template's own header sits inside that span.
std::size_t functionStart(const std::vector<std::string> &lines, std::size_t index)
{
    for (std::size_t i = index; i-- > 0;) {
        if (!lines[i].empty() && lines[i][0] == '}') {
            return i + 1;
        }
    }
    return 0;
}

// Whether `name` is declared before line `index`, in the same function,
// with a type that is plainly an integer: the nearest declaration above
// decides. A name the function does not declare (a member, a global)
// cannot be told.
bool declaredAnInteger(const std::vector<std::string> &lines, std::size_t index, const std::string &name)
{
    const std::size_t first = functionStart(lines, index);
    static const std::regex identifier(R"(^[A-Za-z_][A-Za-z0-9_]*$)");
    if (!std::regex_match(name, identifier)) {
        return false;
    }
    // A type, then the name, then what ends a declarator.
    const std::regex declaration(R"(([A-Za-z_][A-Za-z0-9_:]*(\s+(long|int|short|char))*)\s*[&*]?\s*\b)" + name
                                 + R"(\b\s*(=|;|,|\)|\{))");
    static const std::regex integerType(
        R"(^(std::)?(u?int(8|16|32|64)_t|size_t|ptrdiff_t|uintmax_t|intmax_t)$|^q(u?int(8|16|32|64)|size(type)?|ulonglong|longlong)$|^(unsigned|signed|int|long|short|char)(\s+(long|int|short|char))*$)");
    for (std::size_t i = index + 1; i-- > first;) {
        const std::string code = codeOf(lines[i]);
        std::smatch match;
        std::string rest = code;
        // The last declaration of the name on the line is the nearest.
        std::string type;
        while (std::regex_search(rest, match, declaration)) {
            type = match[1].str();
            rest = match.suffix().str();
        }
        if (type.empty() || type == "return" || type == "delete" || type == "new") {
            continue;
        }
        if (std::regex_match(type, integerType)) {
            return true;
        }
        // A template parameter the file constrains to integers.
        const std::regex constrained(R"(\bstd::integral\s+)" + type + R"(\b)");
        for (std::size_t above = i + 1; above-- > first;) {
            if (std::regex_search(codeOf(lines[above]), constrained)) {
                return true;
            }
        }
        return false;
    }
    return false;
}

void scan(const fs::path &file, const std::string &relative, std::vector<Hit> &hits)
{
    std::ifstream in(file);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        lines.push_back(line);
    }
    static const std::regex call(
        R"(\b(to_chars|from_chars|format|format_to|format_to_n|vformat|vformat_to|formatted_size|print|println)\s*\()");
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::string code = codeOf(lines[i]);
        // Every call on the line, not the first alone.
        for (std::sregex_iterator found(code.begin(), code.end(), call), none; found != none; ++found) {
            const std::string which = (*found)[1].str();
            const std::size_t at = static_cast<std::size_t>(found->position(0));
            // to_chars and from_chars however they are reached; the rest
            // only as the standard library's (Qt and others have a format()).
            const bool qualifiedStd = at >= 5 && code.compare(at - 5, 5, "std::") == 0;
            const bool charconv = which == "to_chars" || which == "from_chars";
            if (!charconv && !qualifiedStd) {
                continue;
            }
            if (marked(lines, i)) {
                continue;
            }
            if (which == "to_chars") {
                hits.push_back({relative, static_cast<int>(i + 1),
                                "std::to_chars: for a double macOS 12 does not have it; an integer has std::to_string",
                                trimmed(lines[i])});
                continue;
            }
            if (!charconv) {
                hits.push_back({relative, static_cast<int>(i + 1),
                                "std::" + which
                                    + ": it instantiates std::to_chars for a double, which macOS 12 does not have",
                                trimmed(lines[i])});
                continue;
            }
            // from_chars: the call may run over several lines.
            std::string text = code.substr(at);
            for (std::size_t more = i + 1; more < lines.size() && more < i + 6; ++more) {
                text += " " + codeOf(lines[more]);
            }
            const std::vector<std::string> arguments = argumentsAt(text, text.find('('));
            if (arguments.size() >= 3 && declaredAnInteger(lines, i, arguments[2])) {
                continue;
            }
            hits.push_back({relative, static_cast<int>(i + 1),
                            "std::from_chars into something this test cannot see to be an integer: for a double "
                            "macOS 12 does not have it",
                            trimmed(lines[i])});
        }
    }
}

}  // namespace

int main()
{
    const fs::path sourceDir = fs::path(SEABASS_SOURCE_DIR);
    std::vector<Hit> hits;
    std::size_t filesScanned = 0;
    for (const char *rootName : {"src", "lib", "tools"}) {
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
            ++filesScanned;
            // As UTF-8, never through the code page (no_narrow_path_conversions_test).
            const std::u8string relative = entry.path().lexically_relative(sourceDir).generic_u8string();
            scan(entry.path(), std::string(relative.begin(), relative.end()), hits);
        }
    }
    if (filesScanned < 500) {
        std::cerr << "FAIL: only " << filesScanned << " source files found under " << sourceDir
                  << "; this test is not looking at the tree.\n";
        return 1;
    }
    if (!hits.empty()) {
        for (const Hit &hit : hits) {
            std::cerr << hit.file << ":" << hit.line << ": " << hit.why << "\n    " << hit.text << "\n";
        }
        std::cerr << "FAIL: " << hits.size() << " call(s) the macOS 12 build may refuse. Use "
                  << "src/infrastructure/exact_double_text.hpp for a double, or mark an integer call the test "
                  << "cannot read with a \"charconv-ok:\" comment saying why.\n";
        return 1;
    }
    std::cout << "no floating-point std::to_chars, std::from_chars or std::format in " << filesScanned
              << " source files OK\n";
    return 0;
}
