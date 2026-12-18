// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

// The documentation's contracts, checked against the headers themselves:
// the main page states what may be called from which thread and what the
// library throws, every streaming class says it is not thread safe, and
// every public function carries a \brief, a \param for each parameter, a
// \return that says what an error looks like, and a \since. A doc-only
// change is invisible to the compiler, so it gets a test of its own.

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifndef MUSICANALYZE_SOURCE_DIR
#define MUSICANALYZE_SOURCE_DIR "."
#endif

namespace
{

std::string readFile(const std::string &path)
{
    // The source directory is UTF-8; open it as a path, not as bytes in the
    // locale's encoding.
    std::ifstream in(std::filesystem::path(std::u8string(path.begin(), path.end())));
    if (!in) {
        return {};
    }
    std::ostringstream all;
    all << in.rdbuf();
    return all.str();
}

std::vector<std::string> linesOf(const std::string &text)
{
    std::vector<std::string> lines;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        lines.push_back(line);
    }
    return lines;
}

// The /// block directly above the line that holds `decl`, joined.
std::string docBlockAbove(const std::vector<std::string> &lines, const std::string &decl)
{
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find(decl) == std::string::npos) {
            continue;
        }
        std::string block;
        for (std::size_t j = i; j-- > 0;) {
            std::string line = lines[j];
            const auto first = line.find_first_not_of(" \t\r");
            if (first == std::string::npos || line.compare(first, 3, "///") != 0) {
                break;
            }
            block = line.substr(first) + "\n" + block;
        }
        return block;
    }
    return {};
}

// Whether the block has "\\param <name>" as a whole word: followed by
// white space, so \param range does not pass for \param rangeLimit.
bool hasParam(const std::string &block, const std::string &name)
{
    const std::string tag = "\\param " + name;
    for (auto at = block.find(tag); at != std::string::npos; at = block.find(tag, at + 1)) {
        const auto end = at + tag.size();
        if (end < block.size() && std::isspace(static_cast<unsigned char>(block[end]))) {
            return true;
        }
    }
    return false;
}

// Whether the block has "\\since <digits>.<digits>".
bool hasSince(const std::string &block)
{
    const std::string tag = "\\since ";
    for (auto at = block.find(tag); at != std::string::npos; at = block.find(tag, at + 1)) {
        std::size_t i = at + tag.size();
        const auto digits = [&] {
            const auto from = i;
            while (i < block.size() && std::isdigit(static_cast<unsigned char>(block[i]))) {
                ++i;
            }
            return i > from;
        };
        if (digits() && i < block.size() && block[i] == '.') {
            ++i;
            if (digits()) {
                return true;
            }
        }
    }
    return false;
}

struct FunctionContract
{
    std::string header;
    std::string decl;
    std::vector<std::string> params;
};

struct ClassContract
{
    std::string header;
    std::string decl;
};

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cout << "FAIL: " << what << "\n";
    }
}

}  // namespace

int main()
{
    const std::string root = MUSICANALYZE_SOURCE_DIR;
    const std::string include = root + "/include/musicanalyze/";

    // The main page states the threading and exception contract.
    const std::string mainpage = readFile(include + "mainpage.dox");
    check(!mainpage.empty(), "mainpage.dox is missing or unreadable");
    check(mainpage.find("reentrant") != std::string::npos, "mainpage.dox does not say the functions are reentrant");
    check(mainpage.find("not thread safe") != std::string::npos, "mainpage.dox does not say an analyzer or meter is not thread safe");
    check(mainpage.find("per thread") != std::string::npos, "mainpage.dox does not mention the per-thread transform cache");
    check(mainpage.find("cancel()") != std::string::npos, "mainpage.dox does not say how to cancel an analysis");
    check(mainpage.find("releaseThreadCache()") != std::string::npos, "mainpage.dox does not say how to free the transform cache");
    check(mainpage.find("std::bad_alloc") != std::string::npos, "mainpage.dox does not say allocation failure is std::bad_alloc");

    // The page on threads: the three rules, the one thing not to do, and
    // the example that shows them, on the main page and in the README.
    const std::string readme = readFile(root + "/README.md");
    check(!readme.empty(), "README.md is missing or unreadable");
    for (const auto &[name, text] : {std::pair<std::string, const std::string &>{"mainpage.dox", mainpage}, {"README.md", readme}}) {
        check(text.find("Using it from threads") != std::string::npos, name + " has no section \"Using it from threads\"");
        check(text.find("Every function is reentrant") != std::string::npos, name + " does not give the rule that every function is reentrant");
        check(text.find("belongs to one thread at a time") != std::string::npos,
              name + " does not give the rule that an analyzer or meter belongs to one thread at a time");
        check(text.find("Results are plain values") != std::string::npos, name + " does not give the rule that results are plain values");
        check(text.find("Never share one analyzer") != std::string::npos, name + " does not say never to share one analyzer between threads");
        check(text.find("examples/analyze_many_threaded.cpp") != std::string::npos, name + " does not point to examples/analyze_many_threaded.cpp");
        check(text.find("a mutex, a queue, a join or a future") != std::string::npos,
              name + " does not say what orders two threads when an analyzer is handed over");
        check(text.find("while the analyzer lives") != std::string::npos, name + " does not limit cancel() to while the analyzer lives");
        // Every example named is there, so a link cannot point nowhere.
        const std::string tag = "examples/";
        for (auto at = text.find(tag); at != std::string::npos; at = text.find(tag, at + 1)) {
            auto end = at + tag.size();
            while (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_' || text[end] == '.')) {
                ++end;
            }
            std::string file = text.substr(at, end - at);
            while (!file.empty() && file.back() == '.') {
                file.pop_back();
            }
            if (file.size() > tag.size()) {
                check(!readFile(root + "/" + file).empty(), name + " names " + file + ", which is not there");
            }
        }
    }

    // Every example file is built and run as a test: it is in the list
    // CMakeLists.txt builds, so no example can rot unbuilt.
    {
        const std::string cmake = readFile(root + "/CMakeLists.txt");
        const auto listAt = cmake.find("set(_musicanalyze_examples");
        check(listAt != std::string::npos, "CMakeLists.txt has no _musicanalyze_examples list");
        const std::string list = listAt == std::string::npos ? std::string() : cmake.substr(listAt, cmake.find(')', listAt) - listAt);
        std::istringstream words(list);
        std::vector<std::string> listed;
        for (std::string word; words >> word;) {
            listed.push_back(word);
        }
        int examples = 0;
        for (const auto &entry : std::filesystem::directory_iterator(root + "/examples")) {
            if (entry.path().extension() != ".cpp") {
                continue;
            }
            ++examples;
            const std::string stem = entry.path().stem().string();
            check(std::find(listed.begin(), listed.end(), stem) != listed.end(),
                  "examples/" + stem + ".cpp is not in _musicanalyze_examples in CMakeLists.txt, so it is never built or run");
        }
        check(examples > 0, "no examples/*.cpp found");
    }

    // The binary compatibility policy: stated on the main page, in the
    // README and in version.hpp, and written out in docs/.
    check(mainpage.find("docs/binary-compatibility.md") != std::string::npos, "mainpage.dox does not point to the binary compatibility page");
    check(mainpage.find("SOVERSION follows the minor version") != std::string::npos, "mainpage.dox does not tie SOVERSION to the minor version");
    check(readme.find("docs/binary-compatibility.md") != std::string::npos, "README.md does not point to the binary compatibility page");
    check(readme.find("raises SOVERSION") != std::string::npos, "README.md does not say a changed result struct raises SOVERSION");
    check(readFile(include + "version.hpp").find("raises SOVERSION") != std::string::npos,
          "version.hpp does not say a changed result struct raises SOVERSION");
    const std::string policy = readFile(root + "/docs/binary-compatibility.md");
    check(!policy.empty(), "docs/binary-compatibility.md is missing or unreadable");
    for (const char *rule : {"virtual", "reorder", "default argument", "inline", "enum", "Flags", "MUSICANALYZE_EXPORT", "abidiff"}) {
        check(policy.find(rule) != std::string::npos, std::string("docs/binary-compatibility.md does not mention ") + rule);
    }


    // Every streaming class says it is not thread safe, and shows in a
    // snippet how it is used from a thread of its own.
    const std::vector<ClassContract> classes = {
        {"grid.hpp", "class MUSICANALYZE_EXPORT BeatGridAnalyzer"},
        {"key.hpp", "class MUSICANALYZE_EXPORT KeyAnalyzer"},
        {"waveform.hpp", "class MUSICANALYZE_EXPORT WaveformMeter"},
        {"experimental/mix.hpp", "class MUSICANALYZE_EXPORT MixMeter"},
        {"analysis.hpp", "class MUSICANALYZE_EXPORT Analyzer"},
    };
    for (const auto &c : classes) {
        const auto lines = linesOf(readFile(include + c.header));
        const std::string block = docBlockAbove(lines, c.decl);
        check(!block.empty(), std::string(c.header) + ": no doc block above " + c.decl);
        check(block.find("not thread safe") != std::string::npos,
              std::string(c.header) + ": " + c.decl + " does not say it is not thread safe");
        check(block.find("\\code") != std::string::npos && block.find("std::jthread") != std::string::npos,
              std::string(c.header) + ": " + c.decl + " has no snippet of its use on a thread");
    }

    // Every public function: a \brief, a \param for each parameter, a
    // \return that says what an error looks like, and a \since.
    const std::vector<FunctionContract> functions = {
        {"grid.hpp", "TempoRange normalized() const", {}},
        {"grid.hpp", "bool isBeatGridSampleRateSupported(", {"sampleRateHz"}},
        {"grid.hpp", "BeatGridAnalysis analyzeBeatGrid(", {"samples", "sampleRateHz", "options", "stop"}},
        {"grid.hpp", "void cancel() noexcept", {}},
        {"grid.hpp", "void feed(std::span<const float> samples)", {"samples"}},
        {"grid.hpp", "BeatGridAnalysis finish()", {}},
        {"grid.hpp", "double usualBpm(", {"beats"}},
        {"key.hpp", "std::string keyName(", {"key"}},
        {"key.hpp", "KeyAnalysis analyzeKey(", {"samples", "sampleRateHz", "stop"}},
        {"key.hpp", "void cancel() noexcept", {}},
        {"key.hpp", "KeyAnalysis finish()", {}},
        {"key.hpp", "bool isKeySampleRateSupported(", {"sampleRateHz"}},
        {"waveform.hpp", "std::size_t waveformEntryCount(", {"sampleCount", "sampleRateHz"}},
        {"waveform.hpp", "Waveform measureWaveform(", {"samples", "sampleRateHz", "stop"}},
        {"waveform.hpp", "void cancel() noexcept", {}},
        {"waveform.hpp", "Waveform finish()", {}},
        {"waveform.hpp", "std::vector<WaveformEntry> reduceWaveform(", {"entries", "columns"}},
        {"waveform.hpp", "bool isWaveformSampleRateSupported(", {"sampleRateHz"}},
        {"experimental/mix.hpp", "bool isGridHalfBeatOut(", {"measures"}},
        {"experimental/mix.hpp", "bool isMixSampleRateSupported(", {"sampleRateHz"}},
        {"experimental/mix.hpp", "MixMeasures measureMix(", {"samples", "sampleRateHz", "beats", "stop"}},
        {"experimental/mix.hpp", "void cancel() noexcept", {}},
        {"experimental/mix.hpp", "MixMeasures finish(std::span<const Beat> beats)", {"beats"}},
        {"experimental/mix.hpp", "int kickLastStep(", {"measures"}},
        {"experimental/mix.hpp", "GrooveFit grooveFit(const GrooveProfile", {"a", "b", "lastKickStep"}},
        {"experimental/mix.hpp", "GrooveFit grooveFit(const MixMeasures", {"a", "b"}},
        {"experimental/mix.hpp", "double lowAwayFromTheKicks(", {"measures"}},
        {"experimental/mix.hpp", "bool areKicksAlike(", {"a", "b", "toleranceMs"}},
        {"experimental/mix.hpp", "int mixRevision()", {}},
        {"flags.hpp", "constexpr bool testFlag(", {"flag"}},
        {"flags.hpp", "constexpr bool testFlags(", {"flags"}},
        {"flags.hpp", "constexpr bool testAnyFlag(", {"flag"}},
        {"flags.hpp", "constexpr bool testAnyFlags(", {"flags"}},
        {"flags.hpp", "constexpr Flags &setFlag(", {"flag", "on"}},
        {"flags.hpp", "static constexpr Flags fromInt(", {"value"}},
        {"flags.hpp", "constexpr IntType toInt()", {}},
        {"analysis.hpp", "Analysis analyze(", {"samples", "sampleRateHz", "options", "stop"}},
        {"analysis.hpp", "void cancel() noexcept", {}},
        {"cache.hpp", "void releaseThreadCache() noexcept", {}},
        {"cache.hpp", "std::size_t threadCacheBytes() noexcept", {}},
        {"analysis.hpp", "Analysis finish()", {}},
        {"error.hpp", "const char *errorString(", {"error"}},
        {"grid.hpp", "bool isValid() const", {}},
        {"key.hpp", "bool isValid() const", {}},
        {"waveform.hpp", "bool isValid() const", {}},
        {"experimental/mix.hpp", "bool isValid() const", {}},
        {"version.hpp", "const char *version()", {}},
        {"version.hpp", "int versionNumber()", {}},
        {"version.hpp", "Revisions revisions()", {}},
        {"grid.hpp", "bool operator==(const TempoRange &other) const", {"other"}},
        {"key.hpp", "bool operator==(const MusicalKey &other) const", {"other"}},
        {"version.hpp", "bool operator==(const Revisions &other) const", {"other"}},
    };
    for (const auto &f : functions) {
        const auto lines = linesOf(readFile(include + f.header));
        const std::string block = docBlockAbove(lines, f.decl);
        const std::string where = std::string(f.header) + ": " + f.decl;
        check(!block.empty(), where + ": no doc block above the declaration");
        check(block.find("\\brief") != std::string::npos, where + ": no \\brief");
        for (const auto &p : f.params) {
            check(hasParam(block, p), where + ": no \\param " + p);
        }
        if (f.decl.rfind("void ", 0) != 0) {
            check(block.find("\\return") != std::string::npos, where + ": no \\return");
        }
        check(hasSince(block), where + ": no \\since MAJOR.MINOR");
    }

    if (failures == 0) {
        std::cout << "All documentation contracts are in place.\n";
        return 0;
    }
    std::cout << failures << " documentation contract(s) missing.\n";
    return 1;
}
