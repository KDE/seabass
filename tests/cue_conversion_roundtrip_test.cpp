// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Property-style round-trip tests for cue conversion (issue #52), the
// way dj-data-converter's converter tests work: random cue sets generated
// from a seed, written in one format, read back, converted to the other
// format and back, asserting nothing is lost or moved.
//
// The two properties, both on the rekordbox <-> Engine path that runs on
// every save:
//
//   1. rekordbox alone: a generated cue set written as ANLZ PCO2 lists
//      (AnlzCueCodec, the same encoder RekordboxCueWriter uses for fresh
//      entries) and read back with the real kaitai reader (readCues()).
//      Positions, pads, kinds, loops, loop ends and colours must come
//      back exactly. (Names are not asserted here: the codec's fresh
//      entries carry no comment, "v1: no comment support" in
//      anlz_cue_codec.hpp; names are covered by property 2, where
//      Engine holds them as labels.)
//
//   2. the sync round trip: the generated set translated with
//      translateCuesForEngine(), written into a real (scratch) Engine
//      library through LibdjinteropEngineCueWriter, read back, and read
//      in rekordbox's terms again with cuesInTermsOf(). The set must be
//      the same afterwards: same hot cues on the same pads, same memory
//      cues, same loop ends, same colours, same names (a name longer
//      than Engine's one-byte label length comes back as its longest
//      storable prefix).
//
// The generator only makes cue sets both formats can hold: hot cues on
// distinct pads 1-8, at most eight pad users in all, memory cues past
// 0:00 (Engine reads a main cue at 0 as none), and no two cues of the
// same loop-ness within the 60 ms fallback tolerance of each other (the
// planner counts those as one cue). Positions are whole milliseconds in
// [0, 3:00], loops may be zero length and reach the track end, colours
// are "#RRGGBB" or none, and names are random bytes including UTF-8 and
// lengths past 255, which Engine's label length byte cannot hold.
//
// Usage: cue_conversion_roundtrip_test [seed] [iterations]. The seed is
// printed with every failure so the case can be replayed.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <optional>
#include <random>
#include <string>
#include <tuple>
#include <vector>

#include <djinterop/djinterop.hpp>
#include <djinterop/engine/engine.hpp>

#include "domain/cue_tolerance.hpp"
#include "domain/engine_cue_translation.hpp"
#include "domain/track.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"

#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass::domain;
using namespace seabass::infrastructure::rekordbox;
using seabass::infrastructure::engine::LibdjinteropEngineCueWriter;
using seabass::infrastructure::engine::LibdjinteropEngineReader;

namespace
{

constexpr double TrackLengthMs = 180000.0;  // 3:00
constexpr double SampleRate = 44100.0;
// Engine's quick-cue and loop blobs store the label length in one byte.
constexpr size_t EngineLabelMaxBytes = 255;
// Positions are compared exactly where the format is exact (ANLZ keeps
// whole milliseconds) and within a rounding whisker where Engine's
// sample offsets are doubles.
constexpr double PositionEpsilonMs = 0.01;

struct Gen
{
    std::mt19937_64 rng;
    std::uint32_t next(std::uint32_t n) { return n == 0 ? 0 : static_cast<std::uint32_t>(rng() % n); }
    bool chance(double p) { return std::uniform_real_distribution<double>(0.0, 1.0)(rng) < p; }
};

// A colour as the readers spell it: "#RRGGBB", or none.
std::string hexColor(Gen &g, bool allowBlack)
{
    for (int attempt = 0; attempt < 16; ++attempt) {
        const std::uint8_t r = static_cast<std::uint8_t>(g.next(256));
        const std::uint8_t gg = static_cast<std::uint8_t>(g.next(256));
        const std::uint8_t b = static_cast<std::uint8_t>(g.next(256));
        if (!allowBlack && r == 0 && gg == 0 && b == 0) {
            continue;
        }
        char buf[8];
        std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", r, gg, b);
        return buf;
    }
    return "#010203";
}

// A name with odd characters in it: UTF-8, punctuation, quotes, spaces,
// and lengths from empty up past what one byte can count.
std::string randomName(Gen &g)
{
    static const char *pieces[] = {"a",   "Z",   "9",   " ",   "-",   "_",   ".",   ",",   "!",   "?",   "'",
                                   "\"",  "\\",  "/",   ";",   ":",   "#",   "%",   "&",   "(",   ")",   "[",
                                   "]",   "{",   "}",   "<",   ">",   "*",   "+",   "=",   "|",   "~",   "^",
                                   "$",   "@",   "é",  "ß",   "ü",   "ñ",   "Ω",   "音",  "し",  "  ",  "\t"};
    const std::uint32_t length = g.next(301);  // 0..300 bytes
    std::string name;
    name.reserve(length);
    while (name.size() < length) {
        name += pieces[g.next(sizeof(pieces) / sizeof(pieces[0]))];
    }
    return name.substr(0, length);
}

bool farEnough(double positionMs, bool isLoop, const std::vector<CuePoint> &cues)
{
    for (const auto &cue : cues) {
        if (cue.isLoop == isLoop && std::abs(cue.positionMs - positionMs) <= CueFallbackToleranceMs) {
            return false;
        }
    }
    return true;
}

// A random cue set both formats can hold in full.
std::vector<CuePoint> generateCueSet(Gen &g)
{
    std::vector<CuePoint> cues;
    const int hotCount = static_cast<int>(g.next(9));  // 0..8
    std::vector<int> pads{1, 2, 3, 4, 5, 6, 7, 8};
    std::shuffle(pads.begin(), pads.end(), g.rng);
    for (int i = 0; i < hotCount; ++i) {
        CuePoint cue;
        cue.kind = CuePoint::Kind::Hot;
        cue.hotCueNumber = pads[static_cast<size_t>(i)];
        cue.positionMs = static_cast<double>(g.next(static_cast<std::uint32_t>(TrackLengthMs) + 1));  // 0..track end
        cue.color = hexColor(g, false);
        cue.comment = randomName(g);
        if (g.chance(0.3)) {
            cue.isLoop = true;
            cue.loopEndMs = cue.positionMs
                + static_cast<double>(g.next(static_cast<std::uint32_t>(TrackLengthMs - cue.positionMs) + 1));
        }
        cues.push_back(cue);
    }
    const int memoryCount = static_cast<int>(g.next(9 - hotCount));  // every one still fits a pad
    for (int i = 0; i < memoryCount; ++i) {
        const bool isLoop = g.chance(0.25);
        double positionMs = 0.0;
        for (int attempt = 0; attempt < 64; ++attempt) {
            const double candidate = 1.0 + static_cast<double>(g.next(static_cast<std::uint32_t>(TrackLengthMs) - 1));
            if (farEnough(candidate, isLoop, cues)) {
                positionMs = candidate;
                break;
            }
        }
        if (positionMs == 0.0) {
            continue;  // no room far enough from the others; fewer cues this round
        }
        CuePoint cue;
        cue.kind = CuePoint::Kind::Memory;
        cue.positionMs = positionMs;
        cue.color = g.chance(0.5) ? std::string() : hexColor(g, true);
        cue.comment = randomName(g);
        cue.isLoop = isLoop;
        if (isLoop) {
            cue.loopEndMs = cue.positionMs
                + static_cast<double>(g.next(static_cast<std::uint32_t>(TrackLengthMs - cue.positionMs) + 1));
        }
        cues.push_back(cue);
    }
    return cues;
}

// The label Engine can hold for a name: trailing NULs off (every reader
// and writer of a cue comment does that), then cut at the one-byte length
// limit, on a UTF-8 code point boundary so the stored label stays text.
std::string engineLabelOf(std::string comment)
{
    while (!comment.empty() && comment.back() == '\0') {
        comment.pop_back();
    }
    if (comment.size() <= EngineLabelMaxBytes) {
        return comment;
    }
    size_t cut = EngineLabelMaxBytes;
    while (cut > 0 && (static_cast<std::uint8_t>(comment[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return comment.substr(0, cut);
}

std::optional<std::tuple<std::uint8_t, std::uint8_t, std::uint8_t>> parseHexColor(const std::string &color)
{
    if (color.size() == 7 && color[0] == '#') {
        const auto byte = [&color](size_t pos) {
            return static_cast<std::uint8_t>(std::stoi(color.substr(pos, 2), nullptr, 16));
        };
        return std::make_tuple(byte(1), byte(3), byte(5));
    }
    return std::nullopt;
}

// The generated set as ANLZ entries, the way RekordboxCueWriter maps a
// fresh cue (fresh entries carry no comment: the codec's "v1").
RawHotCueEntry entryOf(const CuePoint &cue)
{
    RawHotCueEntry entry;
    entry.hotCueNumber = cue.kind == CuePoint::Kind::Hot ? static_cast<std::uint32_t>(cue.hotCueNumber) : 0;
    entry.timeMs = static_cast<std::uint32_t>(cue.positionMs);
    entry.color = parseHexColor(cue.color);
    entry.isLoop = cue.isLoop;
    entry.loopEndMs = cue.isLoop ? static_cast<std::uint32_t>(cue.loopEndMs) : 0;
    return entry;
}

// A minimal ANLZ file holding the two PCO2 lists, the shape
// anlz_file_test.cpp's buildMinimalAnlz() builds.
std::string buildAnlz(const std::vector<CuePoint> &cues)
{
    std::vector<RawHotCueEntry> hotEntries;
    std::vector<RawHotCueEntry> memoryEntries;
    for (const auto &cue : cues) {
        if (cue.kind == CuePoint::Kind::Hot) {
            hotEntries.push_back(entryOf(cue));
        } else {
            memoryEntries.push_back(entryOf(cue));
        }
    }
    std::string data = "PMAI";
    appendU32BE(data, 12);  // len_header
    appendU32BE(data, 0);   // len_file, patched below
    data += AnlzCueCodec::encodeHotCues(hotEntries, CueListTypeHot);
    data += AnlzCueCodec::encodeHotCues(memoryEntries, CueListTypeMemory);
    writeU32BE(data, 8, static_cast<std::uint32_t>(data.size()));
    return data;
}

// Serves one .EXT (the bytes buildAnlz() made) and no .DAT, the way
// cue_comment_trailing_nul_test.cpp's OneExtSource does.
class OneExtSource : public AnlzByteSource
{
public:
    explicit OneExtSource(std::string extBytes) : m_ext(std::move(extBytes)) {}
    std::optional<std::string> read(const std::string &relativePath) override
    {
        if (relativePath.size() >= 4 && relativePath.compare(relativePath.size() - 4, 4, ".EXT") == 0) {
            return m_ext;
        }
        return std::nullopt;
    }

private:
    std::string m_ext;
};

const std::string AnalyzePath = "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT";

std::vector<CuePoint> sortedCues(std::vector<CuePoint> cues)
{
    std::sort(cues.begin(), cues.end(), [](const CuePoint &a, const CuePoint &b) {
        if (a.kind != b.kind) {
            return a.kind < b.kind;
        }
        if (a.hotCueNumber != b.hotCueNumber) {
            return a.hotCueNumber < b.hotCueNumber;
        }
        if (a.isLoop != b.isLoop) {
            return !a.isLoop;
        }
        if (a.positionMs != b.positionMs) {
            return a.positionMs < b.positionMs;
        }
        if (a.loopEndMs != b.loopEndMs) {
            return a.loopEndMs < b.loopEndMs;
        }
        if (a.color != b.color) {
            return a.color < b.color;
        }
        return a.comment < b.comment;
    });
    return cues;
}

std::string describe(const CuePoint &cue)
{
    std::string text = cue.kind == CuePoint::Kind::Hot ? "hot cue pad " + std::to_string(cue.hotCueNumber)
                                                        : "memory cue";
    text += " at " + std::to_string(cue.positionMs) + " ms";
    if (cue.isLoop) {
        text += ", loop to " + std::to_string(cue.loopEndMs) + " ms";
    }
    text += ", colour " + (cue.color.empty() ? std::string("none") : cue.color);
    text += ", name \"" + cue.comment + "\"";
    return text;
}

std::string describe(const std::vector<CuePoint> &cues)
{
    std::string text;
    for (const auto &cue : cues) {
        text += (text.empty() ? "" : "; ") + describe(cue);
    }
    return text.empty() ? std::string("(no cues)") : text;
}

// Same cue, positions within `posTol` (the ANLZ leg is exact, the Engine
// leg keeps doubles). `checkName` off for the ANLZ leg, whose fresh
// entries carry no comment.
bool sameCue(const CuePoint &a, const CuePoint &b, double posTol, bool checkName, std::string *why)
{
    if (a.kind != b.kind) {
        *why = "kind differs";
        return false;
    }
    if (a.hotCueNumber != b.hotCueNumber) {
        *why = "pad differs";
        return false;
    }
    if (a.isLoop != b.isLoop) {
        *why = "loop flag differs";
        return false;
    }
    if (std::abs(a.positionMs - b.positionMs) > posTol) {
        *why = "position moved";
        return false;
    }
    if (a.isLoop && std::abs(a.loopEndMs - b.loopEndMs) > posTol) {
        *why = "loop end moved";
        return false;
    }
    if (a.color != b.color) {
        *why = "colour differs";
        return false;
    }
    if (checkName && a.comment != b.comment) {
        *why = "name differs";
        return false;
    }
    return true;
}

bool sameSet(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b, double posTol, bool checkName,
             std::string *why)
{
    if (a.size() != b.size()) {
        *why = "count differs: " + std::to_string(a.size()) + " vs " + std::to_string(b.size());
        return false;
    }
    const auto sa = sortedCues(a);
    const auto sb = sortedCues(b);
    for (size_t i = 0; i < sa.size(); ++i) {
        if (!sameCue(sa[i], sb[i], posTol, checkName, why)) {
            *why += " (" + describe(sa[i]) + " vs " + describe(sb[i]) + ")";
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char **argv)
{
    const std::uint64_t seed = argc > 1 ? std::stoull(argv[1]) : 0x5EED52ull;
    const int iterations = argc > 2 ? std::stoi(argv[2]) : 200;
    std::cout << "cue_conversion_roundtrip_test seed=" << seed << " iterations=" << iterations << "\n";

    const fs::path root = seabass::testing::scratchRoot() / "cue_conversion_roundtrip" / "Engine Library";
    fs::remove_all(root.parent_path());
    fs::create_directories(root.parent_path());
    const std::string rootUtf8 = seabass::pathToUtf8(root);
    auto db = djinterop::engine::create_database(rootUtf8);
    LibdjinteropEngineCueWriter writer(rootUtf8);

    int trackNo = 0;
    std::string failure;

    // One generated cue set through both properties. Returns false and
    // sets `failure` on the first lost or moved cue.
    const auto runCase = [&](const std::vector<CuePoint> &cues, const std::string &label) {
        ++trackNo;

        // Property 1: write the set as rekordbox ANLZ, read it back with
        // the real reader. Everything but the name (the codec's fresh
        // entries carry none) must be exactly what was written.
        const std::string anlzBytes = buildAnlz(cues);
        std::vector<CuePoint> readBack;
        try {
            OneExtSource source(anlzBytes);
            const auto read = readAnalysisFileCues(source, AnalyzePath);
            if (!read) {
                failure = label + ": the ANLZ read found no .EXT";
                return false;
            }
            readBack = *read;
        } catch (const std::exception &e) {
            failure = label + ": the ANLZ read threw: " + e.what();
            return false;
        }
        std::string why;
        if (!sameSet(readBack, cues, 0.0, false, &why)) {
            failure = label + ": rekordbox round trip lost or moved a cue: " + why;
            return false;
        }

        // Property 2: convert to Engine the way a save does, write into a
        // real Engine library, read back, and read the result in
        // rekordbox's terms again.
        const EngineCueTranslation translated = translateCuesForEngine(cues, {}, CueFallbackToleranceMs, 0.0);
        if (!translated.leftOut.empty()) {
            failure = label + ": the generator's set did not fit Engine's pads (left out "
                + std::to_string(translated.leftOut.size()) + ")";
            return false;
        }
        djinterop::track_snapshot snapshot;
        snapshot.title = "track " + std::to_string(trackNo);
        snapshot.relative_path = "track" + std::to_string(trackNo) + ".wav";
        const auto track = db.create_track(snapshot);
        try {
            writer.writeHotCuesAtSampleRate(std::to_string(track.id()), translated.cues, SampleRate);
        } catch (const std::exception &e) {
            failure = label + ": the Engine write threw: " + e.what();
            return false;
        }
        std::vector<CuePoint> engineCues;
        try {
            // The rows name no file that is there and no rate, so the reader
            // takes 44.1 kHz, which is SampleRate.
            for (const Track &row : LibdjinteropEngineReader(rootUtf8).readTracks()) {
                if (row.sourceId == std::to_string(track.id())) {
                    engineCues = row.cues;
                }
            }
        } catch (const std::exception &e) {
            failure = label + ": the Engine read back threw (the written cues do not decode): " + e.what();
            return false;
        }
        if (engineCues.size() != translated.cues.size()) {
            failure = label + ": Engine holds " + std::to_string(engineCues.size()) + " cues where "
                + std::to_string(translated.cues.size()) + " were written";
            return false;
        }
        // Back in rekordbox's terms: hot cues come back with the label
        // Engine stored for them (a name past the one-byte limit as its
        // longest storable prefix), memory cues as the catalog knows
        // them, with their own name.
        std::vector<CuePoint> expected;
        expected.reserve(cues.size());
        for (const auto &cue : cues) {
            CuePoint e = cue;
            if (e.kind == CuePoint::Kind::Hot) {
                e.comment = engineLabelOf(e.comment);
            }
            expected.push_back(e);
        }
        const std::vector<CuePoint> back = cuesInTermsOf(engineCues, cues, CueFallbackToleranceMs);
        if (!sameSet(back, expected, PositionEpsilonMs, true, &why)) {
            failure = label + ": the rekordbox -> Engine -> rekordbox round trip lost or moved a cue: " + why;
            return false;
        }
        return true;
    };

    // A forced case first: names longer than the one byte Engine's blobs
    // give the label length, on a cue and on a loop, with a multi-byte
    // character straddling the cut.
    {
        std::vector<CuePoint> forced(2);
        forced[0].kind = CuePoint::Kind::Hot;
        forced[0].hotCueNumber = 1;
        forced[0].positionMs = 5000.0;
        forced[0].color = "#12AB34";
        forced[0].comment = std::string(300, 'x');
        forced[1].kind = CuePoint::Kind::Hot;
        forced[1].hotCueNumber = 2;
        forced[1].positionMs = 10000.0;
        forced[1].color = "#FF0017";
        forced[1].isLoop = true;
        forced[1].loopEndMs = 14000.0;
        forced[1].comment = std::string(250, 'y') + "é" + std::string(100, 'z');
        if (!runCase(forced, "forced long names")) {
            std::cout << "FAILED seed=" << seed << " case=0 (forced long names)\n"
                      << "cues: " << describe(forced) << "\n"
                      << failure << "\n";
            return 1;
        }
        std::cout << "case 0 (forced: names past Engine's label length, on a cue and a loop) OK\n";
    }

    Gen gen{std::mt19937_64(seed)};
    for (int i = 1; i <= iterations; ++i) {
        const std::vector<CuePoint> cues = generateCueSet(gen);
        if (!runCase(cues, "seeded case " + std::to_string(i))) {
            std::cout << "FAILED seed=" << seed << " case=" << i << "\n"
                      << "cues: " << describe(cues) << "\n"
                      << failure << "\n";
            return 1;
        }
    }

    std::cout << "all " << (iterations + 1) << " cases passed (seed=" << seed << ")\n";
    return 0;
}
