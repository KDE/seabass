// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// buildAnlzFiles(): a track's .DAT, .EXT and .2EX built from nothing.
//
// Read back with the app's own readers (AnlzFile's validation, the Kaitai
// parser with no tolerance, the beat grid and waveform readers, the cue
// codecs), and held against the real files of testshark_t73, a stick as
// rekordbox 7.2 wrote it: the same sections in the same order, the same
// header lengths, the same sizes where a section's size is fixed. The
// fixture has no .2EX; that file's order is held against the one every
// measured .2EX without the unknown PVDI has (see anlz_builder.hpp).
//
// The audio is generated: a kick, a bass line and hats, synthetic, no
// real track anywhere.

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <numbers>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

#include <kaitai/kaitaistream.h>

#include "anlz_strict_check.hpp"
#include "domain/waveform_from_audio.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_builder.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/anlz_legacy_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_player_stub.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"
#include "infrastructure/rekordbox/generated/rekordbox_anlz.h"
#include "infrastructure/rekordbox/rekordbox_waveform_reader.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
namespace rekordbox = seabass::infrastructure::rekordbox;
namespace domain = seabass::domain;
using Anlz = rekordbox_anlz_t;

namespace
{

// UTF-16 units (PPTH's spelling of a path) as UTF-8.
std::string utf8Of(const std::u16string &units)
{
    std::string out;
    for (std::size_t i = 0; i < units.size(); ++i) {
        char32_t c = units[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < units.size()) {
            c = 0x10000 + ((c - 0xD800) << 10) + (units[++i] - 0xDC00);
        }
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += static_cast<char>(0xE0 | (c >> 12));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (c >> 18));
            out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return out;
}


constexpr int Rate = 44100;
const std::string AnalyzePath = "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT";
// Non-ASCII and outside the BMP on purpose: PPTH is UTF-16BE, and a
// character above U+FFFF takes a surrogate pair there.
const std::string TrackPath = "/Contents/Synthetic Artist/Test Album \xC3\x98/01 Kick \xF0\x9F\x8E\xB5 Bass.wav";

fs::path fixture(const std::string &relative)
{
    return seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / seabass::pathFromUtf8(relative);
}

std::string readFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::uint32_t be32(const std::string &s, std::size_t at)
{
    return anlz_strict::be32(s, at);
}

std::uint16_t be16(const std::string &s, std::size_t at)
{
    return anlz_strict::be16(s, at);
}

class MapSource : public rekordbox::AnlzByteSource
{
public:
    std::map<std::string, std::string> files;
    std::optional<std::string> read(const std::string &relativePath, bool *damaged = nullptr) override
    {
        auto it = files.find(relativePath);
        if (it == files.end()) {
            return std::nullopt;
        }
        return it->second;
    }
};

MapSource sourceOf(const rekordbox::NewAnlzFiles &files)
{
    MapSource source;
    source.files[rekordbox::anlzRelativePath(AnalyzePath, false)] = files.dat;
    source.files[rekordbox::anlzSiblingRelativePath(AnalyzePath, ".EXT")] = files.ext;
    source.files[rekordbox::anlzSiblingRelativePath(AnalyzePath, ".2EX")] = files.twoEx;
    return source;
}

std::vector<std::string> fourccs(const std::string &file)
{
    std::vector<std::string> out;
    for (const auto &s : anlz_strict::sectionsOf(file)) {
        out.push_back(s.fourcc);
    }
    return out;
}

std::optional<std::string> sectionBytes(const std::string &file, const std::string &fourcc, int nth = 0)
{
    for (const auto &s : anlz_strict::sectionsOf(file)) {
        if (s.fourcc == fourcc && nth-- == 0) {
            return s.bytes;
        }
    }
    return std::nullopt;
}

std::string join(const std::vector<std::string> &v)
{
    std::string out;
    for (const auto &s : v) {
        out += (out.empty() ? "" : " ") + s;
    }
    return out;
}

// A synthetic track: a four-on-the-floor kick at 125 BPM, a bass note
// under each kick, hats on the offbeats.
std::vector<float> syntheticTrack(double seconds)
{
    std::vector<float> out(static_cast<std::size_t>(seconds * Rate), 0.0f);
    const double beat = 0.48;
    for (std::size_t i = 0; i < out.size(); ++i) {
        const double t = static_cast<double>(i) / Rate;
        const double inBeat = std::fmod(t, beat);
        const double kick = 0.6 * std::exp(-inBeat * 25.0) * std::sin(2.0 * std::numbers::pi * 55.0 * inBeat);
        const double bass = 0.2 * std::sin(2.0 * std::numbers::pi * 110.0 * t) * (inBeat < 0.2 ? 1.0 : 0.3);
        const double offbeat = std::fmod(t + beat / 2.0, beat);
        // A short burst of a high tone stands in for a hat.
        const double hat = 0.15 * std::exp(-offbeat * 60.0) * std::sin(2.0 * std::numbers::pi * 7919.0 * t);
        out[i] = static_cast<float>(kick + bass + hat);
    }
    return out;
}

// 125 BPM from 52.925 ms for 32 beats, then 10 beats at 126 BPM: a grid
// whose spacing changes, with fractions of a millisecond.
std::vector<domain::Beat> syntheticBeats()
{
    std::vector<domain::Beat> beats;
    double t = 52.925;
    for (int i = 0; i < 42; ++i) {
        beats.push_back({t, i % 4 + 1});
        t += i < 32 ? 480.0 : 60000.0 / 126.0;
    }
    return beats;
}

rekordbox::NewAnlzInput syntheticInput()
{
    rekordbox::NewAnlzInput input;
    input.trackPath = TrackPath;
    input.beats = syntheticBeats();
    input.waveform = domain::measureWaveform(syntheticTrack(21.0), Rate);
    input.durationMs = 21000.0;
    input.sampleRateHz = Rate;
    return input;
}

template<typename F>
bool throwsInvalid(F &&f)
{
    try {
        f();
    } catch (const std::invalid_argument &) {
        return true;
    }
    return false;
}

// Every .DAT and .EXT of testshark_t73, read.
std::vector<std::pair<fs::path, std::string>> fixtureFiles(const std::string &extension)
{
    std::vector<std::pair<fs::path, std::string>> out;
    for (const auto &entry : fs::recursive_directory_iterator(fixture("testshark_t73/stick/PIONEER/USBANLZ"))) {
        if (entry.is_regular_file() && entry.path().extension() == seabass::pathFromUtf8(extension)) {
            out.emplace_back(entry.path(), readFile(entry.path()));
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace

int main()
{
    const rekordbox::NewAnlzInput input = syntheticInput();
    const rekordbox::NewAnlzFiles files = rekordbox::buildAnlzFiles(input);
    const fs::path scratch = seabass::testing::scratchRoot() / "anlz_builder_test";
    fs::create_directories(scratch);

    // ---- the files parse: AnlzFile's validation and strict Kaitai -----------
    {
        for (const auto &[name, bytes] : std::vector<std::pair<std::string, std::string>>{
                 {"ANLZ0000.DAT", files.dat}, {"ANLZ0000.EXT", files.ext}, {"ANLZ0000.2EX", files.twoEx}}) {
            const fs::path path = scratch / name;
            {
                std::ofstream out(path, std::ios::binary);
                out << bytes;
            }
            const auto raw = rekordbox::AnlzFile::readRaw(seabass::pathToUtf8(path));
            assert(raw.toBytes() == bytes);
            assert(raw.headerBytes.size() == 28);
            const auto problems = anlz_strict::strictProblems(path);
            for (const auto &p : problems) {
                std::cerr << p << "\n";
            }
            assert(problems.empty());

            // Every section Kaitai knows comes out as its own type, not
            // as an unknown body, and the path reads back as given.
            std::istringstream in(bytes, std::ios::binary);
            kaitai::kstream ks(&in);
            Anlz anlz(&ks);
            std::size_t unknown = 0;
            for (const auto &section : *anlz.sections()) {
                if (dynamic_cast<Anlz::unknown_tag_t *>(section->body()) != nullptr) {
                    ++unknown;
                }
                if (auto *p = dynamic_cast<Anlz::path_tag_t *>(section->body())) {
                    assert(p->path() == TrackPath);
                }
            }
            // PQT2 and PWVC are not in the vendored spec; nothing else
            // may fall through to unknown.
            const std::size_t expectedUnknown = name == "ANLZ0000.EXT" ? 1 : (name == "ANLZ0000.2EX" ? 1 : 0);
            assert(unknown == expectedUnknown);
        }
        std::cout << "case 1 (all three files pass AnlzFile::readRaw and the strict Kaitai check; path reads back) OK\n";
    }

    // ---- section order and layout against rekordbox's own files ------------
    {
        const auto dats = fixtureFiles(".DAT");
        const auto exts = fixtureFiles(".EXT");
        assert(!dats.empty() && !exts.empty());
        for (const auto &[path, bytes] : dats) {
            if (fourccs(bytes) != fourccs(files.dat)) {
                std::cerr << seabass::pathToUtf8(path) << ": " << join(fourccs(bytes)) << "\nbuilt: "
                          << join(fourccs(files.dat)) << "\n";
                assert(false && "the .DAT's sections differ from rekordbox's");
            }
        }
        // PSSI and PVB2 are left out on purpose (anlz_builder.hpp); with
        // them taken away, every real .EXT has the built one's order.
        for (const auto &[path, bytes] : exts) {
            auto real = fourccs(bytes);
            std::erase_if(real, [](const std::string &f) { return f == "PSSI" || f == "PVB2"; });
            if (real != fourccs(files.ext)) {
                std::cerr << seabass::pathToUtf8(path) << ": " << join(real) << "\nbuilt: " << join(fourccs(files.ext))
                          << "\n";
                assert(false && "the .EXT's sections differ from rekordbox's");
            }
        }
        assert(fourccs(files.twoEx) == (std::vector<std::string>{"PPTH", "PWV7", "PWV6", "PWVC"}));

        // Header lengths: every section the built files share with a real
        // one has the real one's len_header.
        std::map<std::string, std::uint32_t> realHeader;
        for (const auto *set : {&dats, &exts}) {
            for (const auto &[path, bytes] : *set) {
                for (const auto &s : anlz_strict::sectionsOf(bytes)) {
                    const auto lenHeader = be32(s.bytes, 4);
                    auto [it, fresh] = realHeader.emplace(s.fourcc, lenHeader);
                    assert(it->second == lenHeader);  // the fixture agrees with itself
                }
            }
        }
        std::size_t compared = 0;
        for (const auto *file : {&files.dat, &files.ext}) {
            for (const auto &s : anlz_strict::sectionsOf(*file)) {
                assert(realHeader.count(s.fourcc) == 1);
                assert(be32(s.bytes, 4) == realHeader[s.fourcc]);
                ++compared;
            }
        }
        // The .2EX's, as measured (no committed fixture has one).
        const std::map<std::string, std::uint32_t> twoExHeader{{"PPTH", 16}, {"PWV7", 24}, {"PWV6", 20}, {"PWVC", 14}};
        for (const auto &s : anlz_strict::sectionsOf(files.twoEx)) {
            assert(be32(s.bytes, 4) == twoExHeader.at(s.fourcc));
        }

        // The file header after len_file, and the fixed-size sections
        // byte for byte in their headers and in size.
        const std::string &realDat = dats.front().second;
        const std::string &realExt = exts.front().second;
        assert(files.dat.substr(12, 16) == realDat.substr(12, 16));
        assert(files.ext.substr(12, 16) == realExt.substr(12, 16));
        assert(files.twoEx.substr(12, 16) == realDat.substr(12, 16));
        for (const char *fixed : {"PVBR", "PWAV", "PWV2"}) {
            const auto built = *sectionBytes(files.dat, fixed);
            const auto real = *sectionBytes(realDat, fixed);
            assert(built.size() == real.size());
            assert(built.substr(0, be32(real, 4)) == real.substr(0, be32(real, 4)));
        }
        {
            const auto built = *sectionBytes(files.ext, "PWV4");
            const auto real = *sectionBytes(realExt, "PWV4");
            assert(built.size() == real.size() && built.substr(0, 24) == real.substr(0, 24));
        }
        // The empty cue lists of the real .EXT, byte for byte (the .DAT's
        // hot lists hold cues on this stick, its memory lists do not).
        for (int nth : {0, 1}) {
            assert(*sectionBytes(files.ext, "PCOB", nth) == *sectionBytes(realExt, "PCOB", nth));
        }
        assert(*sectionBytes(files.dat, "PCOB", 1) == *sectionBytes(realDat, "PCOB", 1));
        assert(*sectionBytes(files.ext, "PCO2", 1) == *sectionBytes(realExt, "PCO2", 1));
        // Scroll headers: the same fields after the entry count.
        for (const char *scroll : {"PWV3", "PWV5"}) {
            const auto built = *sectionBytes(files.ext, scroll);
            const auto real = *sectionBytes(realExt, scroll);
            assert(built.substr(12, 4) == real.substr(12, 4));   // entry size
            assert(built.substr(20, 4) == real.substr(20, 4));   // 0x0096 and the last field
        }
        {
            const auto real = *sectionBytes(realExt, "PQT2");
            const auto built = *sectionBytes(files.ext, "PQT2");
            assert(built.substr(12, 12) == real.substr(12, 12));
            assert(built.substr(48, 8) == real.substr(48, 8));
        }
        std::cout << "case 2 (section order of all " << dats.size() << " .DAT and " << exts.size()
                  << " .EXT of testshark_t73; " << compared
                  << " header lengths; fixed sections and empty cue lists byte for byte) OK\n";
    }

    // ---- PPTH spelled the way rekordbox spells it ---------------------------
    //
    // Each real file's own path, built again, gives its PPTH byte for byte.
    {
        std::size_t checked = 0;
        for (const auto &[path, bytes] : fixtureFiles(".DAT")) {
            const std::string real = *sectionBytes(bytes, "PPTH");
            std::istringstream in(bytes, std::ios::binary);
            kaitai::kstream ks(&in);
            Anlz anlz(&ks);
            std::string trackPath;
            for (const auto &section : *anlz.sections()) {
                if (auto *p = dynamic_cast<Anlz::path_tag_t *>(section->body())) {
                    trackPath = p->path();
                }
            }
            assert(!trackPath.empty());
            rekordbox::NewAnlzInput again;
            again.trackPath = trackPath;
            again.durationMs = 1000.0;
            again.sampleRateHz = Rate;
            const auto built = rekordbox::buildAnlzFiles(again);
            assert(*sectionBytes(built.dat, "PPTH") == real);
            assert(*sectionBytes(built.ext, "PPTH") == real);
            ++checked;
        }
        // And the surrogate pair: U+1F3B5 is D83C DFB5.
        const auto ppth = *sectionBytes(files.dat, "PPTH");
        assert(ppth.find(std::string("\xD8\x3C\xDF\xB5", 4)) != std::string::npos);
        assert(be32(ppth, 12) == ppth.size() - 16);
        assert(ppth.substr(ppth.size() - 2) == std::string(2, '\0'));
        std::cout << "case 3 (PPTH of " << checked << " real files rebuilt byte for byte; surrogate pair) OK\n";
    }

    // ---- the beat grid reads back ---------------------------------------------
    {
        MapSource source = sourceOf(files);
        const auto analysis = rekordbox::readTrackAnalysis(source, AnalyzePath);
        assert(analysis.beats.size() == input.beats.size());
        for (std::size_t i = 0; i < input.beats.size(); ++i) {
            assert(analysis.beats[i].timeMs == std::floor(input.beats[i].timeMs));
            assert(analysis.beats[i].beatInBar == input.beats[i].beatInBar);
        }
        assert(analysis.waveform.size() == 400);

        // Tempo per beat, from the gap to the next (the last from the gap
        // before): 125 BPM, then 126.
        const std::string pqtz = *sectionBytes(files.dat, "PQTZ");
        assert(be32(pqtz, 20) == input.beats.size());
        for (std::size_t i = 0; i < input.beats.size(); ++i) {
            const std::uint16_t tempo = be16(pqtz, 24 + 8 * i + 2);
            assert(tempo == (i < 32 ? 12500 : 12600));
        }

        // PQT2: the first and last beat, the count, the sum of every PQTZ
        // field, and each beat's microseconds.
        const std::string pqt2 = *sectionBytes(files.ext, "PQT2");
        assert(be32(pqt2, 4) == 56 && pqt2.size() == 56 + 2 * input.beats.size());
        assert(pqt2.substr(24, 8) == pqtz.substr(24, 8));
        assert(pqt2.substr(32, 8) == pqtz.substr(24 + 8 * (input.beats.size() - 1), 8));
        assert(be32(pqt2, 40) == input.beats.size());
        std::uint32_t sum = 0;
        for (std::size_t i = 0; i < input.beats.size(); ++i) {
            sum += be16(pqtz, 24 + 8 * i) + be16(pqtz, 24 + 8 * i + 2) + be32(pqtz, 24 + 8 * i + 4);
        }
        assert(be32(pqt2, 44) == sum);
        for (std::size_t i = 0; i < input.beats.size(); ++i) {
            const double t = input.beats[i].timeMs;
            const auto micro = static_cast<std::uint16_t>(std::lround((t - std::floor(t)) * 1000.0));
            assert(be16(pqt2, 56 + 2 * i) == micro);
        }
        assert(be16(pqt2, 56) == 925);  // 52.925 ms

        // No beats: an empty PQTZ, and no PQT2 at all.
        rekordbox::NewAnlzInput noGrid = input;
        noGrid.beats.clear();
        const auto plain = rekordbox::buildAnlzFiles(noGrid);
        assert(be32(*sectionBytes(plain.dat, "PQTZ"), 20) == 0 && sectionBytes(plain.dat, "PQTZ")->size() == 24);
        assert(!sectionBytes(plain.ext, "PQT2"));
        MapSource plainSource = sourceOf(plain);
        assert(rekordbox::readTrackAnalysis(plainSource, AnalyzePath).beats.empty());

        // Beats without their place in the bar count on from the one before.
        rekordbox::NewAnlzInput counted = input;
        for (auto &b : counted.beats) {
            b.beatInBar = 0;
        }
        counted.beats[2].beatInBar = 4;
        const auto countedPqtz = *sectionBytes(rekordbox::buildAnlzFiles(counted).dat, "PQTZ");
        assert(be16(countedPqtz, 24) == 1 && be16(countedPqtz, 32) == 2 && be16(countedPqtz, 40) == 4 &&
               be16(countedPqtz, 48) == 1);
        std::cout << "case 4 (" << analysis.beats.size()
                  << " beats back to the ms, tempo per beat, PQT2 sum and microseconds; no grid, no PQT2) OK\n";
    }

    // ---- the waveforms read back ---------------------------------------------
    {
        MapSource source = sourceOf(files);
        const auto sections = rekordbox::readWaveformSections(source, AnalyzePath);
        assert(sections.threeBandPreview && *sections.threeBandPreview == files.threeBandPreview);
        assert(sections.colourPreview && *sections.colourPreview == files.colourPreview);
        assert(files.threeBandPreview.size() == 1200 * 3 && files.colourPreview.size() == 1200 * 6);
        assert(sections.scrollEntries && *sections.scrollEntries == files.scrollEntries);
        assert(files.scrollEntries == input.waveform.entries.size());
        assert(files.scrollEntries == domain::waveformEntryCount(21 * Rate, Rate));

        const auto detail = rekordbox::readDetailWaveform(source, AnalyzePath);
        assert(detail.columns.size() == files.scrollEntries);
        assert(std::fabs(detail.msPerColumn - 1000.0 / 150.0) < 1e-9);

        // Sizes of the scrolling sections follow the count.
        assert(sectionBytes(files.ext, "PWV3")->size() == 24 + files.scrollEntries);
        assert(sectionBytes(files.ext, "PWV5")->size() == 24 + 2 * files.scrollEntries);
        assert(sectionBytes(files.twoEx, "PWV7")->size() == 24 + 3 * files.scrollEntries);

        // The synthetic track is all kick and bass with quieter hats: the
        // low band is the tallest on average, in PWV7 and in PWV6.
        double low = 0, mid = 0, high = 0;
        for (const auto &c : detail.columns) {
            low += c.low;
            mid += c.mid;
            high += c.high;
        }
        assert(low > mid && low > high && high > 0.0);
        double previewLow = 0, previewMid = 0;
        for (std::size_t j = 0; j < 1200; ++j) {
            previewLow += static_cast<unsigned char>(files.threeBandPreview[3 * j]);
            previewMid += static_cast<unsigned char>(files.threeBandPreview[3 * j + 1]);
        }
        assert(previewLow > previewMid);

        // PWAV scaled to its loudest column, 25, as rekordbox's are.
        const std::string pwav = *sectionBytes(files.dat, "PWAV");
        int tallest = 0;
        for (std::size_t j = 20; j < pwav.size(); ++j) {
            tallest = std::max(tallest, static_cast<unsigned char>(pwav[j]) & 0x1F);
        }
        assert(tallest == 25);
        const std::string pwv2 = *sectionBytes(files.dat, "PWV2");
        int tallestTiny = 0;
        for (std::size_t j = 20; j < pwv2.size(); ++j) {
            assert((static_cast<unsigned char>(pwv2[j]) & 0xF0) == 0);
            tallestTiny = std::max(tallestTiny, static_cast<int>(static_cast<unsigned char>(pwv2[j])));
        }
        assert(tallestTiny == 15);

        // No audio, only a length: flat waveforms of the right length.
        rekordbox::NewAnlzInput flat;
        flat.trackPath = TrackPath;
        flat.durationMs = 2000.0;
        flat.sampleRateHz = Rate;
        const auto flatFiles = rekordbox::buildAnlzFiles(flat);
        assert(flatFiles.scrollEntries == 300);
        assert(std::all_of(flatFiles.threeBandPreview.begin(), flatFiles.threeBandPreview.end(),
                           [](char c) { return c == 0; }));
        std::cout << "case 5 (PWV6, PWV4, scroll count and PWV7 read back; sizes; bands in the right places) OK\n";
    }

    // ---- the scrolling sections, entry by entry ------------------------------------
    //
    // Four entries made by hand, so every bit written is known: PWV3 is
    // the whiteness (the share that is not bass, in eighths) above a
    // 5-bit height; PWV5 a 16-bit word, red (low) in bits 13 to 15, green
    // (mid) 10 to 12, blue (high) 7 to 9, the height in 2 to 6; PWV7 low,
    // mid, high. Height: 23.65 times the peak less 7.
    {
        rekordbox::NewAnlzInput hand;
        hand.trackPath = TrackPath;
        hand.sampleRateHz = Rate;
        hand.waveform.sampleRateHz = Rate;
        hand.waveform.sampleCount = 4 * 294;
        hand.waveform.entries = {{1.0f, 0.0f, 0.0f, 1.0f},    // all bass, full height
                                 {0.0f, 0.5f, 0.5f, 0.5f},    // no bass, mid and high alike
                                 {0.0f, 0.0f, 0.0f, 0.0f},    // silence
                                 {0.25f, 0.5f, 0.0f, 1.0f}};  // mid over bass
        const auto made = rekordbox::buildAnlzFiles(hand);
        const std::string pwv3 = *sectionBytes(made.ext, "PWV3");
        const std::string pwv5 = *sectionBytes(made.ext, "PWV5");
        const std::string pwv7 = *sectionBytes(made.twoEx, "PWV7");
        assert(pwv3.size() == 24 + 4 && pwv5.size() == 24 + 8 && pwv7.size() == 24 + 12);
        const auto u8 = [](const std::string &s, std::size_t at) { return static_cast<unsigned char>(s[at]); };
        const unsigned mono[4] = {17, (7u << 5) | 5u, 0, (5u << 5) | 17u};
        const unsigned colour[4] = {(7u << 13) | (17u << 2), (7u << 10) | (7u << 7) | (5u << 2), 0,
                                    (4u << 13) | (7u << 10) | (17u << 2)};
        const unsigned bands[4][3] = {{96, 0, 0}, {0, 72, 80}, {0, 0, 0}, {24, 72, 0}};
        for (std::size_t i = 0; i < 4; ++i) {
            assert(u8(pwv3, 24 + i) == mono[i]);
            assert(be16(pwv5, 24 + 2 * i) == colour[i]);
            for (std::size_t b = 0; b < 3; ++b) {
                assert(u8(pwv7, 24 + 3 * i + b) == bands[i][b]);
            }
        }

        // A beat a hair under the next millisecond: PQT2's thousandths
        // would be 1000, which is the next millisecond and none.
        rekordbox::NewAnlzInput carried = hand;
        carried.beats = {{1000.9996, 1}, {1481.0, 2}, {1961.0, 3}};
        const auto carriedFiles = rekordbox::buildAnlzFiles(carried);
        const std::string pqtz = *sectionBytes(carriedFiles.dat, "PQTZ");
        const std::string pqt2 = *sectionBytes(carriedFiles.ext, "PQT2");
        assert(be32(pqtz, 24 + 4) == 1001 && be16(pqt2, 56) == 0);
        assert(be32(pqtz, 24 + 8 + 4) == 1481 && be16(pqt2, 56 + 2) == 0);
        std::cout << "case 5b (PWV3, PWV5 and PWV7 of four hand-made entries, bit for bit; a beat carried to the next ms) OK\n";
    }

    // ---- the empty cue lists ----------------------------------------------------
    {
        for (const std::string *file : {&files.dat, &files.ext}) {
            const auto hot = *sectionBytes(*file, "PCOB", 0);
            const auto memory = *sectionBytes(*file, "PCOB", 1);
            rekordbox::AnlzLegacyCueCodec::checkSection(hot);
            rekordbox::AnlzLegacyCueCodec::checkSection(memory);
            assert(be32(hot, 12) == rekordbox::CueListTypeHot);
            assert(be32(memory, 12) == rekordbox::CueListTypeMemory);
            assert(rekordbox::AnlzLegacyCueCodec::decodeCues(hot).empty());
            assert(rekordbox::AnlzLegacyCueCodec::decodeCues(memory).empty());
            // The memory list's end marker: "no last entry".
            assert(rekordbox::AnlzLegacyCueCodec::memoryCountOf(memory) == 0xFFFFFFFFu);
            assert(rekordbox::AnlzLegacyCueCodec::memoryCountOf(hot) == 0xFFFFFFFFu);
        }
        const auto hot2 = *sectionBytes(files.ext, "PCO2", 0);
        const auto memory2 = *sectionBytes(files.ext, "PCO2", 1);
        assert(be32(hot2, 12) == rekordbox::CueListTypeHot && be32(memory2, 12) == rekordbox::CueListTypeMemory);
        assert(rekordbox::AnlzCueCodec::decodeHotCues(hot2, rekordbox::CueListTypeHot).empty());
        assert(rekordbox::AnlzCueCodec::decodeHotCues(memory2, rekordbox::CueListTypeMemory).empty());
        std::cout << "case 6 (empty PCOB pairs with the memory end marker, empty PCO2 pair) OK\n";
    }

    // ---- PVBR -----------------------------------------------------------------
    {
        const auto pvbr = *sectionBytes(files.dat, "PVBR");
        assert(pvbr.size() == 1620 && pvbr.find_first_not_of('\0', 16) == std::string::npos);
        rekordbox::NewAnlzInput mp3 = input;
        mp3.mp3SampleCount = 11869 * 1152;
        const auto cbr = *sectionBytes(rekordbox::buildAnlzFiles(mp3).dat, "PVBR");
        assert(be32(cbr, 16 + 4 * 400) == 11869u * 1152u);
        assert(cbr.find_first_not_of('\0', 16) >= 16 + 4 * 400);
        mp3.mp3SeekOffsets.resize(400);
        for (std::uint32_t i = 0; i < 400; ++i) {
            mp3.mp3SeekOffsets[i] = 1954 + i * 1000;
        }
        const auto vbr = *sectionBytes(rekordbox::buildAnlzFiles(mp3).dat, "PVBR");
        assert(be32(vbr, 16) == 1954 && be32(vbr, 16 + 4 * 399) == 1954 + 399000);
        mp3.mp3SeekOffsets.resize(399);
        assert(throwsInvalid([&] { rekordbox::buildAnlzFiles(mp3); }));
        std::cout << "case 7 (PVBR: zeros, the MP3 sample count last, a 400-entry seek table) OK\n";
    }

    // ---- inputs that cannot make a file ------------------------------------------
    {
        auto with = [&](auto change) {
            rekordbox::NewAnlzInput bad = input;
            change(bad);
            return throwsInvalid([&] { rekordbox::buildAnlzFiles(bad); });
        };
        assert(with([](auto &b) { b.trackPath = ""; }));
        assert(with([](auto &b) { b.trackPath = "Contents/a.wav"; }));
        assert(with([](auto &b) { b.trackPath = "/Contents/\xC3("; }));
        assert(with([](auto &b) { b.trackPath = "/Contents/\xED\xA0\x80.wav"; }));  // a surrogate in UTF-8
        assert(with([](auto &b) { std::swap(b.beats[3], b.beats[4]); }));
        assert(with([](auto &b) { b.beats[0].timeMs = -1.0; }));
        assert(with([](auto &b) { b.beats[5].timeMs = std::nan(""); }));
        assert(with([](auto &b) { b.beats[6].timeMs = b.beats[5].timeMs + 0.05; }));
        assert(with([](auto &b) {
            b.waveform = {};
            b.durationMs = 0.0;
        }));
        assert(with([](auto &b) { b.sampleRateHz = 48000; }));
        // A NUL would end the path for whoever reads it back.
        assert(with([](auto &b) { b.trackPath = std::string("/Contents/a\0b.wav", 17); }));
        // A length of over a day is a duration read wrongly, not a track.
        for (const double tooLong : {25.0 * 3600.0 * 1000.0, 1e12, 1e20}) {
            assert(with([tooLong](auto &b) {
                b.waveform = {};
                b.durationMs = tooLong;
            }));
        }
        assert(!with([](auto &b) {
            b.waveform = {};
            b.beats.clear();
            b.durationMs = 2.0 * 3600.0 * 1000.0;
        }));
        std::cout << "case 8 (bad path, unordered or impossible beats, no length, rate mismatch: refused) OK\n";
    }

    // ---- where the files go -------------------------------------------------------
    // The players' folder, from the track's path (#550): every analysis file
    // rekordbox wrote in testshark_t73 lies in the folder its own PPTH gives.
    {
        const fs::path usbanlz = fs::path(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "testshark_t73" / "stick" / "PIONEER" / "USBANLZ";
        int files = 0;
        for (const auto &entry : fs::recursive_directory_iterator(usbanlz)) {
            if (entry.path().extension() != ".DAT") {
                continue;
            }
            const rekordbox::AnlzFile file = rekordbox::AnlzFile::readRaw(seabass::pathToUtf8(entry.path()));
            std::string path;
            for (const auto &section : file.sections) {
                if (section.fourcc == 0x50505448) {  // PPTH
                    const std::uint32_t header = seabass::infrastructure::rekordbox::readU32BE(section.rawBytes, 4);
                    const std::uint32_t length = seabass::infrastructure::rekordbox::readU32BE(section.rawBytes, 12);
                    std::u16string units;
                    for (std::uint32_t i = 0; i + 1 < length; i += 2) {
                        const auto unit = static_cast<char16_t>((static_cast<unsigned char>(section.rawBytes[header + i]) << 8)
                                                                | static_cast<unsigned char>(section.rawBytes[header + i + 1]));
                        if (unit != 0) {
                            units.push_back(unit);
                        }
                    }
                    path = utf8Of(units);
                }
            }
            const std::string folder = "/PIONEER/USBANLZ/" + seabass::pathToGenericUtf8(entry.path().parent_path().lexically_relative(usbanlz));
            if (rekordbox::anlzFolderFor(path) != folder) {
                std::cerr << path << ": " << rekordbox::anlzFolderFor(path) << ", rekordbox put it in " << folder << "\n";
            }
            assert(rekordbox::anlzFolderFor(path) == folder);
            ++files;
        }
        assert(files == 11);

        // Pinned: ASCII, and a path with accents, a dash and a character
        // outside the BMP (two UTF-16 units).
        assert(rekordbox::anlzFolderFor("/Contents/a.mp3") == "/PIONEER/USBANLZ/P068/000124BA");
        assert(rekordbox::anlzFolderFor("/Contents/Caf\u00e9 \u00dcn\u00efcode/\u00c6r\u00f8 \U0001D11E \u2013 \u65e5\u672c.mp3")
               == "/PIONEER/USBANLZ/P009/00025981");
        bool refused = false;
        try {
            (void)rekordbox::anlzFolderFor("Contents/a.mp3");
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused);

        // In the folder, the lowest number nothing of is in use, however
        // cased; files of other folders don't count.
        const std::string folder = rekordbox::anlzFolderFor(TrackPath);
        assert(rekordbox::newAnlzPathFor(TrackPath, {}) == folder + "/ANLZ0000.DAT");
        std::string lower = folder + "/ANLZ0000.ext";
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
        assert(rekordbox::newAnlzPathFor(TrackPath, {lower}) == folder + "/ANLZ0001.DAT");
        assert(rekordbox::newAnlzPathFor(TrackPath, {folder + "/ANLZ0000.DAT", folder + "/ANLZ0001.2EX"}) == folder + "/ANLZ0002.DAT");
        assert(rekordbox::newAnlzPathFor(TrackPath, {folder + "/ANLZ0001.DAT"}) == folder + "/ANLZ0000.DAT");
        assert(rekordbox::newAnlzPathFor(TrackPath, {"/PIONEER/USBANLZ/P000/00000000/ANLZ0000.DAT"}) == folder + "/ANLZ0000.DAT");

        // Tracks whose paths give one folder share it, numbered.
        std::unordered_set<std::string> used;
        for (int i = 0; i < 200; ++i) {
            const std::string path = "/Contents/A/" + std::to_string(i % 5) + ".wav";
            const std::string p = rekordbox::newAnlzPathFor(path, used);
            assert(p.substr(0, p.rfind('/')) == rekordbox::anlzFolderFor(path));
            assert(used.insert(p).second);
        }
        std::cout << "case 9 (the players' folder from the path, the lowest free number in it) OK\n";
    }

    // ---- a player's own file in the folder ------------------------------------------
    {
        const fs::path stubs = fs::path(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "player_anlz_stubs";
        const std::string one = "/Contents/Seabass Test/Invented Artist/Stub One.mp3";
        const std::string two = "/Contents/Seabass Test/Invented Artist/Stub Two.mp3";
        const auto bytesOf = [&](const std::string &path) {
            std::ifstream in(stubs / seabass::pathFromUtf8(rekordbox::anlzFolderFor(path).substr(17)) / "ANLZ0000.DAT", std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), {});
        };
        using Kind = rekordbox::PlayerAnlzStub::Kind;
        for (const std::string &path : {one, two}) {
            const std::string bytes = bytesOf(path);
            assert(!bytes.empty());
            const auto stub = rekordbox::playerAnlzStubFor(bytes, path);
            assert(stub.kind == Kind::Stub && stub.cues.empty());
            assert(rekordbox::playerAnlzStubFor(bytes, path == one ? two : one).kind == Kind::NotTheTrack);
        }
        // With a hot cue and a memory cue the DJ set on the player.
        rekordbox::AnlzFile file = rekordbox::AnlzFile::fromBytes(bytesOf(one), "stub one");
        for (auto &section : file.sections) {
            if (section.fourcc == 0x50434F42) {
                const std::uint32_t type = seabass::infrastructure::rekordbox::readU32BE(section.rawBytes, 12);
                rekordbox::LegacyCueEntry entry;
                entry.hotCueNumber = type == rekordbox::CueListTypeHot ? 2 : 0;
                entry.timeMs = type == rekordbox::CueListTypeHot ? 5000 : 9000;
                section.rawBytes = rekordbox::AnlzLegacyCueCodec::encodeCues({entry}, type);
            }
        }
        const std::string withCues = file.toBytes();
        const auto cued = rekordbox::playerAnlzStubFor(withCues, one);
        assert(cued.kind == Kind::Stub && cued.cues.size() == 2);
        std::size_t hot = 0;
        for (const domain::CuePoint &cue : cued.cues) {
            hot += cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == 2 && cue.positionMs == 5000.0 ? 1 : 0;
        }
        assert(hot == 1);
        // A cue list that does not decode.
        {
            rekordbox::AnlzFile damaged = rekordbox::AnlzFile::fromBytes(withCues, "stub one");
            for (auto &section : damaged.sections) {
                if (section.fourcc == 0x50434F42 && seabass::infrastructure::rekordbox::readU32BE(section.rawBytes, 12) == rekordbox::CueListTypeHot) {
                    const std::size_t entry = section.rawBytes.find("PCPT");
                    assert(entry != std::string::npos);
                    section.rawBytes[entry + 1] = 'X';
                }
            }
            assert(rekordbox::playerAnlzStubFor(damaged.toBytes(), one).kind == Kind::StubCuesUnreadable);
        }
        // A section a player's file does not have: not taken for one.
        {
            rekordbox::AnlzFile more = rekordbox::AnlzFile::fromBytes(bytesOf(one), "stub one");
            rekordbox::AnlzRawSection extra = more.sections.back();
            extra.fourcc = 0x50515432;  // PQT2
            extra.rawBytes.replace(0, 4, "PQT2");
            more.sections.push_back(extra);
            assert(rekordbox::playerAnlzStubFor(more.toBytes(), one).kind == Kind::NotTheTrack);
        }
        assert(rekordbox::playerAnlzStubFor("not an analysis file", one).kind == Kind::NotTheTrack);
        // rekordbox's own .DAT has the very sections of a player's file;
        // its beats tell it apart. Every one of testshark_t73's, asked for
        // the path its own PPTH names.
        {
            const fs::path usbanlz = fs::path(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "testshark_t73" / "stick" / "PIONEER" / "USBANLZ";
            int asked = 0;
            for (const auto &entry : fs::recursive_directory_iterator(usbanlz)) {
                if (entry.path().extension() != ".DAT") {
                    continue;
                }
                std::ifstream in(entry.path(), std::ios::binary);
                const std::string bytes((std::istreambuf_iterator<char>(in)), {});
                const rekordbox::AnlzFile file = rekordbox::AnlzFile::fromBytes(bytes, "testshark_t73");
                std::string ppth;
                for (const auto &section : file.sections) {
                    if (section.fourcc == 0x50505448) {
                        const std::uint32_t header = seabass::infrastructure::rekordbox::readU32BE(section.rawBytes, 4);
                        const std::uint32_t length = seabass::infrastructure::rekordbox::readU32BE(section.rawBytes, 12);
                        std::u16string units;
                        for (std::uint32_t i = 0; i + 1 < length; i += 2) {
                            const auto unit = static_cast<char16_t>((static_cast<unsigned char>(section.rawBytes[header + i]) << 8)
                                                                    | static_cast<unsigned char>(section.rawBytes[header + i + 1]));
                            if (unit != 0) {
                                units.push_back(unit);
                            }
                        }
                        ppth = utf8Of(units);
                    }
                }
                assert(!ppth.empty());
                // Never written over: not a player's file, or one with a
                // grid and cues of its own, kept as for a clash.
                const Kind kind = rekordbox::playerAnlzStubFor(bytes, ppth).kind;
                assert(kind == Kind::NotTheTrack || kind == Kind::KeptWithGrid);
                ++asked;
            }
            assert(asked == 11);
        }
        // A player's file with a grid set on the player: not written over.
        {
            rekordbox::AnlzFile gridded = rekordbox::AnlzFile::fromBytes(bytesOf(one), "stub one");
            for (auto &section : gridded.sections) {
                if (section.fourcc == 0x5051545A) {  // PQTZ
                    std::string beat(16, '\0');
                    beat[1] = 1;  // beat 1 of the bar
                    beat[2] = 0x2E;  // 120.00 BPM: 12000 = 0x2EE0
                    beat[3] = static_cast<char>(0xE0);
                    beat[7] = 100;  // at 100 ms
                    section.rawBytes = section.rawBytes.substr(0, 20) + std::string("\0\0\0\1", 4) + beat;
                    section.rawBytes.replace(8, 4, std::string("\0\0\0\x28", 4));
                }
            }
            const std::string griddedBytes = gridded.toBytes();
            assert(rekordbox::playerAnlzStubFor(griddedBytes, one).kind == Kind::NotTheTrack);
            // Its grid is kept off Free Up Space's list while the track is there.
            assert(rekordbox::playerDatOf(griddedBytes).trackPath == one);
            // A grid and cues: the DJ's, kept as for a clash.
            rekordbox::AnlzFile both = rekordbox::AnlzFile::fromBytes(withCues, "stub one");
            for (auto &section : both.sections) {
                if (section.fourcc == 0x5051545A) {
                    for (const auto &g : gridded.sections) {
                        if (g.fourcc == 0x5051545A) {
                            section.rawBytes = g.rawBytes;
                        }
                    }
                }
            }
            const auto kept = rekordbox::playerAnlzStubFor(both.toBytes(), one);
            assert(kept.kind == Kind::KeptWithGrid && kept.cues.empty());
        }
        // The track a .DAT with cues is for: none without cues.
        assert(rekordbox::playerDatOf(bytesOf(one)).kind == rekordbox::PlayerDat::Kind::NotAPlayers);
        assert(rekordbox::playerDatOf(withCues).kind == rekordbox::PlayerDat::Kind::ForTrack && rekordbox::playerDatOf(withCues).trackPath == one);
        // A PPTH that is no path below the stick, or no UTF-16, names nothing.
        {
            const auto withPath = [&](const std::u16string &units) {
                std::string text;
                for (const char16_t unit : units) {
                    text += static_cast<char>(unit >> 8);
                    text += static_cast<char>(unit & 0xFF);
                }
                text += std::string(2, '\0');
                std::string section = "PPTH";
                const auto u32 = [](std::uint32_t v) {
                    return std::string{static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8),
                                       static_cast<char>(v)};
                };
                section += u32(16) + u32(16 + static_cast<std::uint32_t>(text.size())) + u32(static_cast<std::uint32_t>(text.size()));
                section += text;
                rekordbox::AnlzFile odd = rekordbox::AnlzFile::fromBytes(withCues, "stub one");
                for (auto &s : odd.sections) {
                    if (s.fourcc == 0x50505448) {
                        s.rawBytes = section;
                    }
                }
                return odd.toBytes();
            };
            assert(rekordbox::playerDatOf(withPath(u"/Contents/a.mp3")).trackPath == "/Contents/a.mp3");
            assert(rekordbox::playerDatOf(withPath(u"/Contents/\U0001F3B5.mp3")).trackPath == "/Contents/\xF0\x9F\x8E\xB5.mp3");
            for (const std::u16string &bad : {std::u16string(u"/"), std::u16string(u"/Contents/../x.mp3"),
                                              std::u16string(u"/.."), std::u16string(u"//server/x.mp3"),
                                              std::u16string(u"/C:/x.mp3"), std::u16string(u"Contents/x.mp3"),
                                              std::u16string(u"/Contents/\xD83C.mp3"), std::u16string(u"/Contents/\xDFB5.mp3")}) {
                // A player's file whose track cannot be told: kept.
                assert(rekordbox::playerDatOf(withPath(bad)).kind == rekordbox::PlayerDat::Kind::CannotTell);
            }
        }

        // Two lists clash on a pad, or at a place.
        domain::CuePoint pad2{domain::CuePoint::Kind::Hot, 2, 5000.0, "", ""};
        domain::CuePoint pad3far{domain::CuePoint::Kind::Hot, 3, 60000.0, "", ""};
        domain::CuePoint pad2far{domain::CuePoint::Kind::Hot, 2, 90000.0, "", ""};
        domain::CuePoint memoryNear{domain::CuePoint::Kind::Memory, 0, 5010.0, "", ""};
        assert(!rekordbox::cuesClash({}, {pad2}));
        assert(!rekordbox::cuesClash({pad3far}, {pad2}));
        assert(rekordbox::cuesClash({pad2far}, {pad2}));
        assert(rekordbox::cuesClash({memoryNear}, {pad2}));
        std::cout << "case 10 (a player's own file: this track's, its cues; another's, or more, is not) OK\n";
    }

    std::cout << "anlz_builder_test: all cases passed\n";
    return 0;
}
