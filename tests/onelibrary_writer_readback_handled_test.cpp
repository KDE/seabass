// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Every OneLibraryCueWriter that writes has someone listening for
// "written, could not be checked".
//
// Since #161 a OneLibrary write whose post-commit read-back could not be
// made (the verify connection locked or unreadable) no longer throws: the
// write had committed, so the writer records the reason in
// unmadeReadBacks(), calls its unmade-read-back handler, and returns
// normally. That is right only if somebody reads it. A writer nobody asks
// turns "written, could not be checked" into "written", silently -- the
// very report #161 exists to give. The save's shared writer
// (sharedOneLibraryWriter() in src/gui/edit/changes/change_helpers.cpp)
// wires the handler into SaveContext; every other writer has to do the
// same or read the list itself.
//
// A guard on the source, like no_narrow_path_conversions_test. Every
// place in src/ that makes a OneLibraryCueWriter -- a variable, a
// temporary, std::optional, make_unique/make_shared, new, or a
// SaveContext::shared<OneLibraryCueWriter>() -- must call
// setUnmadeReadBackHandler() or unmadeReadBacks() in the block that makes
// it. A lambda that only builds the writer for its caller (the factory
// handed to ctx.shared()) is looked through to the block around it. A
// writer that only reads (playlist trees, row lookups) never makes a
// read-back and is listed below with its reason.
//
// The adapters that put a OneLibraryCueWriter behind the application's
// CueWriter/LibraryCleanupWriter ports build a private writer when no
// shared one is given, so every adapter made in src/ must be given the
// save's writer (useSharedWriter()) in the block that makes it.

#include <algorithm>
#include <cctype>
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

// Writers that are made without a listener, by file and a piece of the
// line that makes them, each with why that is safe.
struct Allowed
{
    const char *file;
    const char *line;
    const char *why;
};

const std::vector<Allowed> &allowed()
{
    static const std::vector<Allowed> all = {
        {"src/cli/main.cpp", "OneLibraryCueWriter files(",
         "read only: asks cueFilesForPath() which analysis files to back up before the sync writes"},
        {"src/gui/cleanup_controller.cpp", "std::optional<infrastructure::onelibrary::OneLibraryCueWriter> plus;",
         "read only: asks keptRowFor() whether OneLibrary lists the copy a group would keep (#444), at the scan and "
         "for a pair picked by hand"},
        {"src/gui/library_consistency_controller.cpp",
         "std::optional<infrastructure::onelibrary::OneLibraryCueWriter> plus;",
         "read only: asks keptRowFor()/keptRowForId() whether OneLibrary lists the copy a repair would keep (#444)"},
        {"src/gui/edit/changes/playlist_edit_changes.cpp", "OneLibraryCueWriter writer(pioneer)",
         "read only: counts the playlists at a path and reads the playlist tree"},
        {"src/gui/edit/changes/playlist_edit_changes.cpp", "OneLibraryCueWriter(pioneer).contentIdsForFile(",
         "read only: asks whether a file has a row"},
        {"src/gui/onelibrary_cue_writer_adapter.hpp", "std::make_unique<infrastructure::onelibrary::OneLibraryCueWriter>(",
         "the adapter's fallback when no shared writer was given; the adapter rule below makes every src/ caller "
         "give it one, so only tests reach it"},
    };
    return all;
}

// The text with comments and string and character literals blanked to
// spaces, newlines kept, so offsets and line numbers still match the file
// and a comment that mentions unmadeReadBacks() satisfies nothing.
std::string codeOnly(const std::string &text)
{
    std::string out = text;
    enum class State { Code, LineComment, BlockComment, String, Char, RawString } state = State::Code;
    std::string rawEnd;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const char next = i + 1 < text.size() ? text[i + 1] : '\0';
        switch (state) {
        case State::Code:
            if (c == '/' && next == '/') {
                state = State::LineComment;
                out[i] = ' ';
            } else if (c == '/' && next == '*') {
                state = State::BlockComment;
                out[i] = ' ';
            } else if (c == 'R' && next == '"' && (i == 0 || !(std::isalnum(static_cast<unsigned char>(text[i - 1])) || text[i - 1] == '_'))) {
                const std::size_t open = text.find('(', i + 2);
                if (open != std::string::npos) {
                    rawEnd = ")" + text.substr(i + 2, open - i - 2) + "\"";
                    state = State::RawString;
                    for (std::size_t k = i + 1; k <= open; ++k) {
                        out[k] = ' ';
                    }
                    i = open;
                }
            } else if (c == '"') {
                state = State::String;
            } else if (c == '\'' && !(i > 0 && std::isxdigit(static_cast<unsigned char>(text[i - 1])) && std::isxdigit(static_cast<unsigned char>(next)))) {
                // Not a digit separator (1'000'000).
                state = State::Char;
            }
            break;
        case State::LineComment:
            if (c == '\n') {
                state = State::Code;
            } else {
                out[i] = ' ';
            }
            break;
        case State::BlockComment:
            if (c == '*' && next == '/') {
                out[i] = ' ';
                out[i + 1] = ' ';
                ++i;
                state = State::Code;
            } else if (c != '\n') {
                out[i] = ' ';
            }
            break;
        case State::String:
        case State::Char:
            if (c == '\\') {
                out[i] = ' ';
                if (i + 1 < text.size() && text[i + 1] != '\n') {
                    out[i + 1] = ' ';
                }
                ++i;
            } else if ((state == State::String && c == '"') || (state == State::Char && c == '\'')) {
                state = State::Code;
            } else if (c != '\n') {
                out[i] = ' ';
            }
            break;
        case State::RawString:
            if (text.compare(i, rawEnd.size(), rawEnd) == 0) {
                for (std::size_t k = i; k + 1 < i + rawEnd.size(); ++k) {
                    out[k] = ' ';
                }
                i += rawEnd.size() - 1;
                state = State::Code;
            } else if (c != '\n') {
                out[i] = ' ';
            }
            break;
        }
    }
    return out;
}

struct Block
{
    std::size_t open = 0;
    std::size_t close = 0;
};

// Every brace pair, outermost first among those opening at the same depth.
std::vector<Block> blocksOf(const std::string &code)
{
    std::vector<Block> blocks;
    std::vector<std::size_t> stack;
    for (std::size_t i = 0; i < code.size(); ++i) {
        if (code[i] == '{') {
            stack.push_back(i);
        } else if (code[i] == '}' && !stack.empty()) {
            blocks.push_back({stack.back(), i});
            stack.pop_back();
        }
    }
    return blocks;
}

// A lambda's body: the text before its brace, back to the statement's
// start, ends in a capture list and parameters.
bool isLambdaBody(const std::string &code, std::size_t open)
{
    const std::size_t start = code.find_last_of(";{}", open == 0 ? 0 : open - 1);
    const std::string before = code.substr(start == std::string::npos ? 0 : start + 1,
                                           open - (start == std::string::npos ? 0 : start + 1));
    static const std::regex lambdaHead(R"(\]\s*(\([^()]*\))?\s*(mutable\s*)?(->[^{]*)?\s*$)");
    return std::regex_search(before, lambdaHead);
}

// The block a construction at `at` is judged in: the innermost one around
// it, or the one around a lambda that only builds it.
Block scopeOf(const std::string &code, const std::vector<Block> &blocks, std::size_t at)
{
    std::size_t position = at;
    for (;;) {
        const Block *innermost = nullptr;
        for (const Block &block : blocks) {
            if (block.open < position && position < block.close
                && (innermost == nullptr || block.open > innermost->open)) {
                innermost = &block;
            }
        }
        if (innermost == nullptr) {
            return {0, code.size()};
        }
        if (!isLambdaBody(code, innermost->open)) {
            return *innermost;
        }
        position = innermost->open;
    }
}

struct Site
{
    const char *what;
    std::regex pattern;
    std::regex satisfiedBy;
    const char *fix;
};

const std::vector<Site> &sites()
{
    static const std::regex listens(R"(\b(setUnmadeReadBackHandler|unmadeReadBacks)\s*\()");
    static const std::regex shares(R"(\buseSharedWriter\s*\()");
    static const char *listenFix =
        "set setUnmadeReadBackHandler() or read unmadeReadBacks() in this block, or get the save's writer "
        "through sharedOneLibraryWriter()";
    static const std::vector<Site> all = {
        {"OneLibraryCueWriter variable", std::regex(R"(\bOneLibraryCueWriter\s+\w+\s*[({;])"), listens, listenFix},
        {"OneLibraryCueWriter temporary", std::regex(R"(\bOneLibraryCueWriter\s*[({])"), listens, listenFix},
        {"std::optional<OneLibraryCueWriter>", std::regex(R"(\boptional\s*<\s*[\w:]*\bOneLibraryCueWriter\s*>)"),
         listens, listenFix},
        {"make_unique/make_shared<OneLibraryCueWriter>",
         std::regex(R"(\bmake_(unique|shared)\s*<\s*[\w:]*\bOneLibraryCueWriter\s*>)"), listens, listenFix},
        {"new OneLibraryCueWriter", std::regex(R"(\bnew\s+[\w:]*\bOneLibraryCueWriter\b)"), listens, listenFix},
        {"SaveContext::shared<OneLibraryCueWriter>()", std::regex(R"(\bshared\s*<\s*[\w:]*\bOneLibraryCueWriter\s*>\s*\()"),
         listens, listenFix},
        {"OneLibrary adapter", std::regex(R"(\b(make_(unique|shared)\s*<\s*[\w:]*\b|new\s+[\w:]*\b)OneLibrary(Cue|Cleanup)WriterAdapter\b|\bOneLibrary(Cue|Cleanup)WriterAdapter\s+\w+\s*[({])"),
         shares, "give it the save's writer with useSharedWriter(sharedOneLibraryWriter(...)) in this block"},
    };
    return all;
}

int lineOf(const std::string &text, std::size_t offset)
{
    int line = 1;
    for (std::size_t i = 0; i < offset && i < text.size(); ++i) {
        if (text[i] == '\n') {
            ++line;
        }
    }
    return line;
}

std::string lineText(const std::string &text, std::size_t offset)
{
    const std::size_t begin = text.rfind('\n', offset);
    const std::size_t from = begin == std::string::npos ? 0 : begin + 1;
    const std::size_t end = text.find('\n', offset);
    return text.substr(from, (end == std::string::npos ? text.size() : end) - from);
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

}  // namespace

int main()
{
    const fs::path sourceDir = fs::path(SEABASS_SOURCE_DIR);
    const fs::path root = sourceDir / "src";
    if (!fs::is_directory(root)) {
        std::cerr << "FAIL: " << root << " is not a directory; this test cannot check anything.\n";
        return 1;
    }
    // The writer itself makes no writer of its own to listen to.
    const std::vector<std::string> excluded = {
        "src/infrastructure/onelibrary/onelibrary_cue_writer.hpp",
        "src/infrastructure/onelibrary/onelibrary_cue_writer.cpp",
    };

    std::vector<bool> allowedUsed(allowed().size(), false);
    std::vector<std::string> failures;
    std::size_t filesScanned = 0;
    std::size_t sitesChecked = 0;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const fs::path ext = entry.path().extension();
        if (ext != ".cpp" && ext != ".hpp" && ext != ".h" && ext != ".mm") {
            continue;
        }
        const std::string relative = entry.path().lexically_relative(sourceDir).generic_string();  // narrow-ok: src/ names are ASCII
        if (std::find(excluded.begin(), excluded.end(), relative) != excluded.end()) {
            continue;
        }
        std::ifstream in(entry.path(), std::ios::binary);
        if (!in) {
            continue;
        }
        std::stringstream buffer;
        buffer << in.rdbuf();
        const std::string text = buffer.str();
        ++filesScanned;
        if (text.find("OneLibrary") == std::string::npos) {
            continue;
        }
        const std::string code = codeOnly(text);
        const std::vector<Block> blocks = blocksOf(code);
        std::vector<std::size_t> seen;
        // Line by line, and only the lines that name one: std::regex
        // over a whole file is slow.
        std::vector<std::pair<std::size_t, std::size_t>> named;  // offset, length
        for (std::size_t from = 0; from < code.size();) {
            const std::size_t end = std::min(code.find('\n', from), code.size());
            if (code.substr(from, end - from).find("OneLibrary") != std::string::npos) {
                named.emplace_back(from, end - from);
            }
            from = end + 1;
        }
        for (const Site &site : sites()) {
            for (const auto &[from, length] : named) {
                const std::string codeLine = code.substr(from, length);
                std::smatch match;
                if (!std::regex_search(codeLine, match, site.pattern)) {
                    continue;
                }
                const std::size_t at = from + static_cast<std::size_t>(match.position());
                // One construction can match two spellings (a temporary
                // inside make_unique's parentheses does not, but a
                // variable is also "OneLibraryCueWriter ("-shaped).
                const int line = lineOf(text, at);
                if (std::find(seen.begin(), seen.end(), static_cast<std::size_t>(line)) != seen.end()) {
                    continue;
                }
                seen.push_back(static_cast<std::size_t>(line));
                ++sitesChecked;
                const std::string source = lineText(text, at);
                bool isAllowed = false;
                for (std::size_t a = 0; a < allowed().size(); ++a) {
                    if (relative == allowed()[a].file && source.find(allowed()[a].line) != std::string::npos) {
                        allowedUsed[a] = true;
                        isAllowed = true;
                    }
                }
                if (isAllowed) {
                    continue;
                }
                const Block scope = scopeOf(code, blocks, at);
                const std::string body = code.substr(scope.open, scope.close - scope.open + 1);
                if (std::regex_search(body, site.satisfiedBy)) {
                    continue;
                }
                failures.push_back(relative + ":" + std::to_string(line) + ": " + trimmed(source) + "\n      "
                                   + site.what + ": " + site.fix);
            }
        }
    }

    if (filesScanned < 100) {
        std::cerr << "FAIL: scanned only " << filesScanned << " files; the tree layout has changed under this test.\n";
        return 1;
    }
    if (sitesChecked < 5) {
        std::cerr << "FAIL: found only " << sitesChecked << " places that make a OneLibraryCueWriter; the patterns "
                  << "no longer see how src/ spells it.\n";
        return 1;
    }
    for (std::size_t a = 0; a < allowed().size(); ++a) {
        if (!allowedUsed[a]) {
            failures.push_back(std::string("stale allowlist entry: no ") + allowed()[a].line + " in "
                               + allowed()[a].file + "; remove it");
        }
    }
    if (!failures.empty()) {
        std::cerr << "FAIL: " << failures.size() << " OneLibraryCueWriter(s) nobody asks for \"written, could not be "
                  << "checked\" (#161): an unmade read-back on them is dropped and the write reads as checked.\n";
        for (const std::string &failure : failures) {
            std::cerr << "  " << failure << "\n";
        }
        return 1;
    }
    std::cout << "onelibrary_writer_readback_handled_test passed (" << sitesChecked << " places checked in "
              << filesScanned << " files)\n";
    return 0;
}
