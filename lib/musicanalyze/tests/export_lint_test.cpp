// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

// The binary interface is what the headers mark, and nothing else
// (docs/binary-compatibility.md). The library is compiled with every
// symbol hidden that does not carry MUSICANALYZE_EXPORT, so a public
// function that forgot the mark builds, links in a static build, and is
// missing only from a shared one: nothing the compiler says. This reads
// every header under include/musicanalyze and fails on
//
//   - a class or struct defined at namespace scope without
//     MUSICANALYZE_EXPORT after its keyword (a template excepted: it has
//     no symbols of its own);
//   - a function declared at namespace scope without MUSICANALYZE_EXPORT
//     in front (inline, constexpr and templates excepted: they are
//     compiled into the caller), and a variable that is neither inline
//     nor constexpr;
//   - a function body inside a class (an inline member: compiled into
//     the caller, so it can never change), and a member declared
//     `= default` there (the same, written shorter); templates excepted;
//   - a data member in the public part of a `class` (a `struct` is a
//     plain value struct, whose members are its interface);
//   - an enum without an explicit underlying type (its size is part of
//     every struct that holds it, and of every function that takes it).
//
// A guard on the source, as Seabass's no_* tests are. It reads C++ only
// as far as these headers write it: comments, preprocessor lines and
// braces, statements ended by `;`. A macro that declares something at
// namespace scope is invoked as MUSICANALYZE_DECLARE_...(...); and is
// skipped (the template it calls is held to the rules instead).

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifndef MUSICANALYZE_SOURCE_DIR
#define MUSICANALYZE_SOURCE_DIR "."
#endif

namespace fs = std::filesystem;

namespace
{

int failures = 0;

void fail(const std::string &file, int line, const std::string &why, const std::string &text)
{
    ++failures;
    std::cout << "FAIL: " << file << ":" << line << ": " << why << "\n    " << text << "\n";
}

std::string readFile(const fs::path &path)
{
    std::ifstream in(path);
    std::ostringstream all;
    all << in.rdbuf();
    return all.str();
}

std::string trimmed(const std::string &text)
{
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

// Runs of white space as one space, for the message and the matching.
std::string squeezed(const std::string &text)
{
    std::string out;
    bool space = false;
    for (const char c : trimmed(text)) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            space = true;
            continue;
        }
        if (space && !out.empty()) {
            out += ' ';
        }
        space = false;
        out += c;
    }
    return out;
}

bool startsWith(const std::string &text, const std::string &prefix)
{
    return text.rfind(prefix, 0) == 0;
}

// Whether `word` stands in `text` as a word of its own.
bool hasWord(const std::string &text, const std::string &word)
{
    for (auto at = text.find(word); at != std::string::npos; at = text.find(word, at + 1)) {
        const bool before = at == 0 || !(std::isalnum(static_cast<unsigned char>(text[at - 1])) || text[at - 1] == '_');
        const auto end = at + word.size();
        const bool after = end >= text.size() || !(std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_');
        if (before && after) {
            return true;
        }
    }
    return false;
}

// The text without comments, string literals and preprocessor lines, the
// newlines kept so that a position still has its line number.
std::string codeOnly(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    bool lineStart = true;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (lineStart && c == '#') {
            // A preprocessor line, with its continuations.
            while (i < text.size() && !(text[i] == '\n' && text[i - 1] != '\\')) {
                if (text[i] == '\n') {
                    out += '\n';
                }
                ++i;
            }
            out += '\n';
            continue;
        }
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            while (i < text.size() && text[i] != '\n') {
                ++i;
            }
            out += '\n';
            lineStart = true;
            continue;
        }
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            i += 2;
            while (i + 1 < text.size() && !(text[i] == '*' && text[i + 1] == '/')) {
                if (text[i] == '\n') {
                    out += '\n';
                }
                ++i;
            }
            ++i;
            out += ' ';
            continue;
        }
        if (c == '"' || c == '\'') {
            out += c;
            for (++i; i < text.size() && text[i] != c; ++i) {
                if (text[i] == '\\') {
                    ++i;
                }
            }
            out += c;
            continue;
        }
        out += c;
        if (c == '\n') {
            lineStart = true;
        } else if (!std::isspace(static_cast<unsigned char>(c))) {
            lineStart = false;
        }
    }
    return out;
}

enum class Scope {
    Namespace,
    Class,
    Struct,
    Template, // a class template: its members are compiled into the caller
    Enum,
    Body,        // a function body: not looked into
    Initializer, // braces inside a statement: part of the statement
};

struct Frame
{
    Scope scope;
    bool isPublic = true;
};

bool isClassScope(Scope scope)
{
    return scope == Scope::Class || scope == Scope::Struct || scope == Scope::Template;
}

void lint(const std::string &file, const std::string &source)
{
    const std::string code = codeOnly(source);
    std::vector<Frame> stack{{Scope::Namespace}};
    std::string statement;
    int line = 1;
    int statementLine = 1;

    const auto here = [&] { return stack.back().scope; };
    const auto skipping = [&] {
        return std::any_of(stack.begin(), stack.end(), [](const Frame &f) { return f.scope == Scope::Body || f.scope == Scope::Enum; });
    };
    // An access label at the front of the statement sets the part it is in.
    const auto takeLabels = [&](std::string &text) {
        for (bool found = true; found;) {
            found = false;
            for (const char *label : {"public", "protected", "private"}) {
                const std::string t = trimmed(text);
                if (startsWith(t, label)) {
                    const std::string rest = trimmed(t.substr(std::string(label).size()));
                    if (startsWith(rest, ":") && !startsWith(rest, "::")) {
                        if (isClassScope(here())) {
                            stack.back().isPublic = std::string(label) == "public";
                        }
                        text = rest.substr(1);
                        found = true;
                    }
                }
            }
        }
    };

    for (std::size_t i = 0; i < code.size(); ++i) {
        const char c = code[i];
        if (c == '\n') {
            ++line;
        }
        if (skipping()) {
            if (c == '{') {
                stack.push_back({Scope::Body});
            } else if (c == '}') {
                stack.pop_back();
                if (!skipping()) {
                    // A function body or an enum ends its statement.
                    statement.clear();
                }
            }
            continue;
        }
        if (here() == Scope::Initializer) {
            statement += c;
            if (c == '{') {
                stack.push_back({Scope::Initializer});
            } else if (c == '}') {
                stack.pop_back();
            }
            continue;
        }
        if (trimmed(statement).empty() && !std::isspace(static_cast<unsigned char>(c))) {
            statementLine = line;
        }
        if (c == '{') {
            takeLabels(statement);
            const std::string s = squeezed(statement);
            const bool atNamespace = here() == Scope::Namespace;
            if (startsWith(s, "namespace") || startsWith(s, "extern")) {
                stack.push_back({Scope::Namespace});
                statement.clear();
            } else if (hasWord(s, "enum")) {
                if (s.find(':') == std::string::npos) {
                    fail(file, statementLine, "enum without an explicit underlying type", s);
                }
                stack.push_back({Scope::Enum});
            } else if ((startsWith(s, "class ") || startsWith(s, "struct ") || startsWith(s, "template")) && s.find('(') == std::string::npos
                       && (hasWord(s, "class") || hasWord(s, "struct"))) {
                const bool isTemplate = startsWith(s, "template") || here() == Scope::Template;
                const bool isStruct = startsWith(s, "struct ") || (isTemplate && hasWord(s, "struct") && !hasWord(s, "class"));
                if (!isTemplate && !hasWord(s, "MUSICANALYZE_EXPORT")) {
                    fail(file, statementLine, std::string(isStruct ? "struct" : "class") + " without MUSICANALYZE_EXPORT", s);
                }
                (void)atNamespace;
                stack.push_back({isTemplate ? Scope::Template : (isStruct ? Scope::Struct : Scope::Class), isStruct});
                statement.clear();
            } else if (s.find('(') != std::string::npos && s.back() != '=' && s.find("= {") == std::string::npos) {
                // A function with its body.
                if (here() == Scope::Class || here() == Scope::Struct) {
                    fail(file, statementLine, "member function defined in the class (out of line, in src/)", s);
                } else if (atNamespace && !(startsWith(s, "inline ") || startsWith(s, "constexpr ") || startsWith(s, "template")
                                            || hasWord(s, "friend"))) {
                    fail(file, statementLine, "function defined in a header without inline or constexpr", s);
                }
                stack.push_back({Scope::Body});
            } else {
                // A brace initializer inside a declaration.
                statement += c;
                stack.push_back({Scope::Initializer});
            }
            continue;
        }
        if (c == '}') {
            stack.pop_back();
            statement.clear();
            continue;
        }
        if (c == ';') {
            takeLabels(statement);
            const std::string s = squeezed(statement);
            statement.clear();
            if (s.empty()) {
                continue;
            }
            const Scope scope = here();
            if (scope == Scope::Namespace) {
                const bool compiledIntoCaller = startsWith(s, "inline ") || startsWith(s, "constexpr ") || startsWith(s, "template")
                                                || startsWith(s, "using ") || startsWith(s, "typedef ") || startsWith(s, "static_assert")
                                                || startsWith(s, "MUSICANALYZE_DECLARE_");
                const bool forward = (startsWith(s, "class ") || startsWith(s, "struct ")) && s.find(' ', s.find(' ') + 1) == std::string::npos;
                if (!compiledIntoCaller && !forward && !startsWith(s, "MUSICANALYZE_EXPORT ")) {
                    fail(file, statementLine,
                         s.find('(') != std::string::npos ? "function without MUSICANALYZE_EXPORT" : "variable neither inline nor constexpr", s);
                }
            } else if (scope == Scope::Class || scope == Scope::Struct) {
                if (startsWith(s, "friend ") || startsWith(s, "using ") || startsWith(s, "static_assert")) {
                    continue;
                }
                const auto equals = s.rfind('=');
                if (equals != std::string::npos && trimmed(s.substr(equals + 1)) == "default") {
                    fail(file, statementLine, "member defaulted in the class (`= default` out of line, in src/)", s);
                }
                if (scope == Scope::Class && stack.back().isPublic && s.find('(') == std::string::npos && !startsWith(s, "class ")
                    && !startsWith(s, "struct ")) {
                    fail(file, statementLine, "public data member in a class", s);
                }
            }
            continue;
        }
        statement += c;
    }
    if (stack.size() != 1) {
        fail(file, line, "braces do not balance as read", "");
    }
}

}  // namespace

int main()
{
    const fs::path include = fs::path(MUSICANALYZE_SOURCE_DIR) / "include" / "musicanalyze";
    std::vector<fs::path> headers;
    for (const auto &entry : fs::recursive_directory_iterator(include)) {
        if (entry.is_regular_file() && entry.path().extension() == ".hpp") {
            headers.push_back(entry.path());
        }
    }
    std::sort(headers.begin(), headers.end());
    if (headers.size() < 9) {
        std::cout << "FAIL: found only " << headers.size() << " headers under " << include.string() << "\n";
        return 1;
    }
    for (const auto &header : headers) {
        lint(fs::relative(header, include).generic_string(), readFile(header));
    }
    if (failures == 0) {
        std::cout << "Every public class and function in " << headers.size() << " headers carries MUSICANALYZE_EXPORT.\n";
        return 0;
    }
    std::cout << failures << " declaration(s) break the export rules.\n";
    return 1;
}
