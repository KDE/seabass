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
// not show, which is most of them. Three rules:
//
//   - a line of code (not a comment) in src/ that names QAudioDecoder is
//     in one of the fallback files below;
//   - each fallback file but the PCM source also names ownDecoderInUse()
//     and SEABASS_HAVE_FFMPEG_DECODER, the switch to the own decoder that
//     comes before its Qt path;
//   - QtMultimediaPcmSource, the analysis fallback, is made only by
//     openAnalysisPcmSource() (analysis_pcm_source.cpp), which asks
//     ownDecoderInUse() first.
//
// What it reads: src/. Not tests/ (they measure Qt's decoder against the
// own one on purpose) and not tools/ (analysis_benchmark and
// mp3-seek-preroll-probe compare the two on request). What it cannot see:
// a QAudioDecoder reached through an alias or a macro.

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

struct Hit
{
    std::string file;
    int line = 0;
    std::string text;
};

std::string trimmed(const std::string &line)
{
    const std::size_t first = line.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return {};
    }
    const std::size_t last = line.find_last_not_of(" \t\r");
    std::string out = line.substr(first, last - first + 1);
    if (out.size() > 96) {
        out = out.substr(0, 93) + "...";
    }
    return out;
}

// The code of a line: what stands before a // comment, nothing for a line
// inside or opening a block comment. Good enough for a tree that writes
// its block comments with a leading '*' and puts no "//" in the string
// literals that would name a decoder.
std::string codeOf(const std::string &line)
{
    const std::size_t first = line.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return {};
    }
    const std::string rest = line.substr(first);
    if (rest.rfind("/*", 0) == 0 || rest.rfind("*", 0) == 0) {
        return {};
    }
    const std::size_t comment = line.find("//");
    return comment == std::string::npos ? line : line.substr(0, comment);
}

bool isSource(const fs::path &path)
{
    const fs::path ext = path.extension();
    return ext == ".cpp" || ext == ".hpp" || ext == ".h" || ext == ".mm";
}

std::string readAll(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

}  // namespace

int main()
{
    const fs::path sourceDir = seabass::pathFromUtf8(SEABASS_SOURCE_DIR);
    const fs::path srcRoot = sourceDir / "src";
    if (!fs::is_directory(srcRoot)) {
        std::cerr << "FAIL: " << srcRoot << " is not a directory; this test cannot check anything.\n";
        return 1;
    }
    const std::set<std::string> fallbacks(fallbackFiles().begin(), fallbackFiles().end());

    std::vector<Hit> outside;
    std::vector<Hit> pcmSourceMade;
    std::set<std::string> fallbacksNaming;
    std::size_t filesScanned = 0;
    for (const auto &entry : fs::recursive_directory_iterator(srcRoot)) {
        if (!entry.is_regular_file() || !isSource(entry.path())) {
            continue;
        }
        std::ifstream in(entry.path());
        if (!in) {
            continue;
        }
        ++filesScanned;
        const std::string relative = seabass::pathToGenericUtf8(fs::relative(entry.path(), srcRoot));
        std::string line;
        int lineNumber = 0;
        while (std::getline(in, line)) {
            ++lineNumber;
            const std::string code = codeOf(line);
            if (code.find("QAudioDecoder") != std::string::npos) {
                if (fallbacks.count(relative) != 0) {
                    fallbacksNaming.insert(relative);
                } else {
                    outside.push_back({"src/" + relative, lineNumber, trimmed(line)});
                }
            }
            if (relative != PcmSourceFile && relative != PcmSourceHeader && relative != AnalysisOpener
                && (code.find("QtMultimediaPcmSource>") != std::string::npos
                    || code.find("QtMultimediaPcmSource(") != std::string::npos)) {
                pcmSourceMade.push_back({"src/" + relative, lineNumber, trimmed(line)});
            }
        }
    }

    // The scan has to be able to fail: no files is no proof.
    if (filesScanned == 0) {
        std::cerr << "FAIL: scanned no files under " << srcRoot << ", so this test proved nothing.\n";
        return 1;
    }

    int failures = 0;
    if (!outside.empty()) {
        ++failures;
        std::cerr << "FAIL: " << outside.size() << " line(s) name QAudioDecoder outside the Qt Multimedia fallbacks:\n";
        for (const Hit &hit : outside) {
            std::cerr << "  " << hit.file << ":" << hit.line << ": " << hit.text << "\n";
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
        if (file == PcmSourceFile) {
            continue;
        }
        const std::string text = readAll(path);
        if (text.find("SEABASS_HAVE_FFMPEG_DECODER") == std::string::npos
            || text.find("ownDecoderInUse()") == std::string::npos) {
            ++failures;
            std::cerr << "FAIL: src/" << file
                      << " decodes through QAudioDecoder without asking ownDecoderInUse() under\n"
                         "SEABASS_HAVE_FFMPEG_DECODER first: a build with the own decoder must read through it.\n";
        }
    }

    const std::string opener = readAll(srcRoot / seabass::pathFromUtf8(AnalysisOpener));
    const std::size_t asked = opener.find("ownDecoderInUse()) {");
    const std::size_t made = opener.find("make_unique<QtMultimediaPcmSource>");
    if (asked == std::string::npos || made == std::string::npos || made < asked) {
        ++failures;
        std::cerr << "FAIL: src/" << AnalysisOpener
                  << " no longer asks ownDecoderInUse() before it makes a QtMultimediaPcmSource.\n";
    }
    if (!pcmSourceMade.empty()) {
        ++failures;
        std::cerr << "FAIL: QtMultimediaPcmSource made outside openAnalysisPcmSource():\n";
        for (const Hit &hit : pcmSourceMade) {
            std::cerr << "  " << hit.file << ":" << hit.line << ": " << hit.text << "\n";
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
