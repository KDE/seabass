// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// No QAudioDecoder in what the application is built from, outside the
// Qt Multimedia fallbacks that a build without Seabass's own decoder
// reads files through.
//
// Qt Multimedia's QAudioDecoder has a race at the start of a decode
// (ticket 154): with FFmpeg 6 a decode now and then gives nothing, with a
// newer FFmpeg it crashes in libswresample. Seabass ships Qt 6.8.3 for
// older Macs for a long time, so a fix in Qt will not reach it. Every
// class that decodes a file reads it through the decoder on FFmpeg's
// libraries (analysis_pcm_source.hpp: openAnalysisPcmSource(),
// ownDecoderInUse()) where the build has it, which every published build
// does, and keeps its QAudioDecoder path only for a build without it and
// for the tests that hold the two to the same samples.
//
// A guard on the source, like no_float_charconv_test: a new
// QAudioDecoder would pass every test on a machine where the race does
// not show, which is most of them. The code is read with its comments and
// string literals taken out (block comments too, wherever they stand on a
// line), and then three rules hold:
//
//   - a file in src/ whose code names QAudioDecoder is one of the
//     fallback files below;
//   - each fallback file but the PCM source has, in its code, an
//     #ifdef SEABASS_HAVE_FFMPEG_DECODER and a call of ownDecoderInUse():
//     the switch to the own decoder that comes before its Qt path;
//   - QtMultimediaPcmSource, the analysis fallback, is named in code only
//     by its own files and by openAnalysisPcmSource()
//     (analysis_pcm_source.cpp), which asks ownDecoderInUse() before it
//     makes one. Named at all, not only made with make_unique or new: a
//     variable on the stack is a decoder too.
//
// Before it reads the tree it reads a few planted lines (plantedCases()),
// so a reader that stops seeing what it is for fails here first.
//
// What it reads: src/. Not tests/ (they measure Qt's decoder against the
// own one on purpose) and not tools/ (analysis_benchmark and
// mp3-seek-preroll-probe compare the two on request). What it cannot see:
// a QAudioDecoder reached through an alias or a macro built from pieces.

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;

namespace
{

// The fallbacks, relative to src/, and why each may name it.
const std::vector<std::string> &fallbackFiles()
{
    static const std::vector<std::string> files = {
        // openAnalysisPcmSource() picks it only without the own decoder.
        "infrastructure/audio/qt_multimedia_pcm_source.cpp",
        // Each of these four asks ownDecoderInUse() before its Qt path.
        "infrastructure/audio/qt_multimedia_alignment_probe.cpp",
        "infrastructure/audio/qt_multimedia_detail_waveform.cpp",
        "infrastructure/audio/qt_multimedia_silence_probe.cpp",
        "infrastructure/audio/qt_flac_recording_encoder.cpp",
    };
    return files;
}

const std::string PcmSourceFile = "infrastructure/audio/qt_multimedia_pcm_source.cpp";
const std::string PcmSourceHeader = "infrastructure/audio/qt_multimedia_pcm_source.hpp";
const std::string AnalysisOpener = "infrastructure/audio/analysis_pcm_source.cpp";

bool isIdentifierChar(char c)
{
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

// `text` with every comment and every string and character literal turned
// into spaces, line breaks kept, so that a line number in the result is
// the line number in the file. Raw strings (R"delim(...)delim", with any
// prefix) are read as such; a ' between digits is a digit separator.
std::string codeOnly(const std::string &text)
{
    std::string out = text;
    const std::size_t n = text.size();
    const auto blank = [&out](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to && i < out.size(); ++i) {
            if (out[i] != '\n') {
                out[i] = ' ';
            }
        }
    };
    std::size_t i = 0;
    while (i < n) {
        const char c = text[i];
        const char next = i + 1 < n ? text[i + 1] : '\0';
        if (c == '/' && next == '/') {
            std::size_t end = text.find('\n', i);
            // A backslash at the end continues the comment on the next line.
            while (end != std::string::npos && end > 0 && text[end - 1] == '\\') {
                end = text.find('\n', end + 1);
            }
            end = end == std::string::npos ? n : end;
            blank(i, end);
            i = end;
        } else if (c == '/' && next == '*') {
            const std::size_t close = text.find("*/", i + 2);
            const std::size_t end = close == std::string::npos ? n : close + 2;
            blank(i, end);
            i = end;
        } else if (c == '"' && i > 0 && text[i - 1] == 'R' && (i < 2 || !isIdentifierChar(text[i - 2])
                                                                 || text.compare(i - 2, 1, "u") == 0
                                                                 || text.compare(i - 2, 1, "U") == 0
                                                                 || text.compare(i - 2, 1, "L") == 0
                                                                 || text.compare(i - 2, 1, "8") == 0)) {
            const std::size_t open = text.find('(', i + 1);
            if (open == std::string::npos) {
                blank(i, n);
                break;
            }
            const std::string closing = ")" + text.substr(i + 1, open - i - 1) + "\"";
            const std::size_t close = text.find(closing, open + 1);
            const std::size_t end = close == std::string::npos ? n : close + closing.size();
            blank(i, end);
            i = end;
        } else if (c == '"' || (c == '\'' && !(i > 0 && std::isxdigit(static_cast<unsigned char>(text[i - 1])) != 0
                                               && i + 1 < n
                                               && std::isxdigit(static_cast<unsigned char>(text[i + 1])) != 0))) {
            std::size_t j = i + 1;
            while (j < n && text[j] != c && text[j] != '\n') {
                j += text[j] == '\\' ? 2 : 1;
            }
            const std::size_t end = j < n ? j + 1 : n;
            blank(i, end);
            i = end;
        } else {
            ++i;
        }
    }
    return out;
}

// Where `word` stands in `code` as a whole identifier, from `from` on;
// npos for nowhere.
std::size_t findWord(const std::string &code, const std::string &word, std::size_t from = 0)
{
    for (std::size_t at = code.find(word, from); at != std::string::npos; at = code.find(word, at + 1)) {
        const bool startOk = at == 0 || !isIdentifierChar(code[at - 1]);
        const std::size_t after = at + word.size();
        const bool endOk = after >= code.size() || !isIdentifierChar(code[after]);
        if (startOk && endOk) {
            return at;
        }
    }
    return std::string::npos;
}

int lineAt(const std::string &code, std::size_t at)
{
    int line = 1;
    for (std::size_t i = 0; i < at && i < code.size(); ++i) {
        line += code[i] == '\n' ? 1 : 0;
    }
    return line;
}

// The file's guard: an #ifdef SEABASS_HAVE_FFMPEG_DECODER and a call of
// ownDecoderInUse(), both in code.
bool hasGuard(const std::string &code)
{
    std::istringstream lines(code);
    std::string line;
    bool ifdef = false;
    while (std::getline(lines, line)) {
        std::string squeezed;
        for (const char c : line) {
            if (c != ' ' && c != '\t') {
                squeezed += c;
            }
        }
        if (squeezed == "#ifdefSEABASS_HAVE_FFMPEG_DECODER" || squeezed == "#ifdefined(SEABASS_HAVE_FFMPEG_DECODER)") {
            ifdef = true;
        }
    }
    const std::size_t call = findWord(code, "ownDecoderInUse");
    return ifdef && call != std::string::npos && code.find('(', call) != std::string::npos;
}

// openAnalysisPcmSource()'s order, in code: the switch is asked before a
// QtMultimediaPcmSource is made.
bool openerAsksFirst(const std::string &code)
{
    const std::size_t asked = findWord(code, "ownDecoderInUse");
    const std::size_t made = findWord(code, "QtMultimediaPcmSource");
    return asked != std::string::npos && made != std::string::npos && asked < made;
}

// The reader on lines planted to be seen and lines planted to be passed
// over: what the review of the first version found it blind to, each kept
// here so that it stays seen.
int plantedCases()
{
    int failures = 0;
    const auto expect = [&failures](bool ok, const std::string &what) {
        if (!ok) {
            ++failures;
            std::cerr << "FAIL (planted case): " << what << "\n";
        }
    };
    const auto names = [](const std::string &text, const std::string &word) {
        return findWord(codeOnly(text), word) != std::string::npos;
    };
    expect(names("/* x */ QAudioDecoder d;\n", "QAudioDecoder"), "a decoder after a block comment on its line is seen");
    expect(names("QtMultimediaPcmSource src{p};\n", "QtMultimediaPcmSource"), "a PCM source on the stack is seen");
    expect(names("auto s = std::make_unique<QtMultimediaPcmSource>(p);\n", "QtMultimediaPcmSource"),
           "a PCM source made with make_unique is seen");
    expect(names("int a = 1'000; QAudioDecoder d;\n", "QAudioDecoder"), "a decoder after a digit separator is seen");
    expect(names("const char *s = \"a \\\" b\"; QAudioDecoder d;\n", "QAudioDecoder"),
           "a decoder after a string with an escaped quote is seen");
    expect(!names("// QAudioDecoder d;\n", "QAudioDecoder"), "a decoder in a line comment is passed over");
    expect(!names("/* one\n   QAudioDecoder d;\n*/\n", "QAudioDecoder"), "a decoder in a block comment is passed over");
    expect(!names("const char *s = \"QAudioDecoder\";\n", "QAudioDecoder"), "a decoder in a string is passed over");
    expect(!names("auto s = R\"x(\" QAudioDecoder )\")x\";\n", "QAudioDecoder"),
           "a decoder in a raw string is passed over");
    expect(!names("MyQAudioDecoderish d;\n", "QAudioDecoder"), "a longer name is not the decoder");
    expect(!hasGuard("// #ifdef SEABASS_HAVE_FFMPEG_DECODER\n// if (ownDecoderInUse()) {}\n"),
           "a guard written only in comments is no guard");
    expect(hasGuard("#ifdef SEABASS_HAVE_FFMPEG_DECODER\n    if (ownDecoderInUse()) {\n#endif\n"),
           "a guard in code is a guard");
    expect(!openerAsksFirst(codeOnly("// ownDecoderInUse()\nreturn std::make_unique<QtMultimediaPcmSource>(p);\n")),
           "an opener whose switch is only in a comment does not ask first");
    return failures;
}

std::string readAll(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

bool isSource(const fs::path &path)
{
    const fs::path ext = path.extension();
    return ext == ".cpp" || ext == ".hpp" || ext == ".h" || ext == ".mm";
}

struct Hit
{
    std::string file;
    int line = 0;
};

}  // namespace

int main()
{
    int failures = plantedCases();
    if (failures != 0) {
        std::cerr << "The reader is blind to a planted case; the tree is not read.\n";
        return 1;
    }

    const fs::path sourceDir = seabass::pathFromUtf8(SEABASS_SOURCE_DIR);
    const fs::path srcRoot = sourceDir / "src";
    if (!fs::is_directory(srcRoot)) {
        std::cerr << "FAIL: " << srcRoot << " is not a directory; this test cannot check anything.\n";
        return 1;
    }
    const std::set<std::string> fallbacks(fallbackFiles().begin(), fallbackFiles().end());

    std::vector<Hit> outside;
    std::vector<Hit> pcmSourceNamed;
    std::set<std::string> fallbacksNaming;
    std::size_t filesScanned = 0;
    for (const auto &entry : fs::recursive_directory_iterator(srcRoot)) {
        if (!entry.is_regular_file() || !isSource(entry.path())) {
            continue;
        }
        ++filesScanned;
        const std::string relative = seabass::pathToGenericUtf8(fs::relative(entry.path(), srcRoot));
        const std::string code = codeOnly(readAll(entry.path()));
        const std::size_t decoder = findWord(code, "QAudioDecoder");
        if (decoder != std::string::npos) {
            if (fallbacks.count(relative) != 0) {
                fallbacksNaming.insert(relative);
            } else {
                outside.push_back({"src/" + relative, lineAt(code, decoder)});
            }
        }
        if (relative != PcmSourceFile && relative != PcmSourceHeader && relative != AnalysisOpener) {
            const std::size_t source = findWord(code, "QtMultimediaPcmSource");
            if (source != std::string::npos) {
                pcmSourceNamed.push_back({"src/" + relative, lineAt(code, source)});
            }
        }
    }

    // The scan has to be able to fail: no files is no proof.
    if (filesScanned == 0) {
        std::cerr << "FAIL: scanned no files under " << srcRoot << ", so this test proved nothing.\n";
        return 1;
    }

    if (!outside.empty()) {
        ++failures;
        std::cerr << "FAIL: " << outside.size() << " file(s) name QAudioDecoder outside the Qt Multimedia fallbacks:\n";
        for (const Hit &hit : outside) {
            std::cerr << "  " << hit.file << ":" << hit.line << "\n";
        }
        std::cerr << "QAudioDecoder races at the start of a decode and crashes on a newer FFmpeg (ticket 154).\n"
                     "Read a file through openAnalysisPcmSource() or FfmpegAudioReader\n"
                     "(src/infrastructure/audio/analysis_pcm_source.hpp, ffmpeg_audio_reader.hpp).\n";
    }

    // A fallback that no longer names it is a list gone stale, and one that
    // no longer switches to the own decoder first is the fault itself.
    for (const std::string &file : fallbackFiles()) {
        const fs::path path = srcRoot / seabass::pathFromUtf8(file);
        if (!fs::is_regular_file(path)) {
            ++failures;
            std::cerr << "FAIL: src/" << file << " is in this test's list of fallbacks and does not exist.\n";
            continue;
        }
        if (fallbacksNaming.count(file) == 0) {
            ++failures;
            std::cerr << "FAIL: src/" << file << " names QAudioDecoder no more; take it off this test's list.\n";
        }
        if (file != PcmSourceFile && !hasGuard(codeOnly(readAll(path)))) {
            ++failures;
            std::cerr << "FAIL: src/" << file
                      << " decodes through QAudioDecoder without an #ifdef SEABASS_HAVE_FFMPEG_DECODER\n"
                         "and a call of ownDecoderInUse() in its code: a build with the own decoder must read "
                         "through it.\n";
        }
    }

    if (!openerAsksFirst(codeOnly(readAll(srcRoot / seabass::pathFromUtf8(AnalysisOpener))))) {
        ++failures;
        std::cerr << "FAIL: src/" << AnalysisOpener
                  << " no longer asks ownDecoderInUse() before it makes a QtMultimediaPcmSource.\n";
    }
    if (!pcmSourceNamed.empty()) {
        ++failures;
        std::cerr << "FAIL: QtMultimediaPcmSource named outside openAnalysisPcmSource():\n";
        for (const Hit &hit : pcmSourceNamed) {
            std::cerr << "  " << hit.file << ":" << hit.line << "\n";
        }
        std::cerr << "Open a file for analysis through openAnalysisPcmSource(), which picks the own decoder.\n";
    }

    if (failures != 0) {
        return 1;
    }
    std::cout << "QAudioDecoder only in the " << fallbackFiles().size() << " Qt Multimedia fallbacks, each behind\n"
              << "ownDecoderInUse(), in " << filesScanned << " source file(s) under src/\n";
    return 0;
}
