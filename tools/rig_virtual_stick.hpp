// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// The virtual stick of tools/rig_analysis.cpp: a folder laid out as a
// stick, from tests/fixtures/testshark_t73 (rekordbox 7's own export 128,
// Engine's m.db as a Prime 4 and a Prime Go+ left it), with audio Analyse
// again can read and cues a DJ would have set.
//
// Nothing here goes through Seabass's cue or analysis writers, so a bug in
// one of them cannot hide itself: the analysis files' cue lists are put
// together byte by byte in the shape of rekordbox's own entries in that
// fixture, OneLibrary's cue table is written with SQL, and Engine's pads
// with libdjinterop. What the checks read the lists back with is here too
// (cueEntries()), for the same reason.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "infrastructure/paths/utf8_path.hpp"

namespace rig
{

namespace fs = std::filesystem;

inline std::string readFile(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot read " + seabass::pathToUtf8(file));
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

inline void writeFile(const fs::path &file, const std::string &bytes)
{
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (!out) {
        throw std::runtime_error("cannot write " + seabass::pathToUtf8(file));
    }
}

inline std::uint32_t getBE(const std::string &bytes, std::size_t at, int size = 4)
{
    std::uint32_t value = 0;
    for (int i = 0; i < size; ++i) {
        value = (value << 8) | static_cast<std::uint8_t>(bytes.at(at + static_cast<std::size_t>(i)));
    }
    return value;
}

inline void addBE(std::string &bytes, std::uint32_t value, int size = 4)
{
    for (int i = size - 1; i >= 0; --i) {
        bytes += static_cast<char>((value >> (8 * i)) & 0xff);
    }
}

// ---- audio ---------------------------------------------------------------

// A FLAC file of exactly `fileBytes` bytes (the size the libraries record,
// or Analyse again leaves the track alone): a 10 ms click on every beat,
// the first at `firstMs`, or at the moments `clicksMs` where there are
// any, 16 bit stereo. Silence is CONSTANT subframes and
// a click 4 bits a sample (12 wasted ones), so it is smaller than the
// original and filled up with padding.
inline void writeClickFlac(const fs::path &file, int rate, int seconds, double bpm, double firstMs, std::size_t fileBytes,
                           const std::vector<double> &clicksMs = {})
{
    constexpr std::uint32_t Block = 576;
    const std::uint32_t total = static_cast<std::uint32_t>(rate) * static_cast<std::uint32_t>(seconds);
    std::vector<std::int8_t> levels(total, 0);  // the sample over 4096
    const std::uint32_t clickLength = static_cast<std::uint32_t>(rate) / 100;
    for (std::size_t beat = 0; clicksMs.empty() || beat < clicksMs.size(); ++beat) {
        const double ms = clicksMs.empty() ? firstMs + static_cast<double>(beat) * 60000.0 / bpm : clicksMs[beat];
        const auto at = static_cast<std::uint32_t>(std::llround(ms / 1000.0 * rate));
        if (at + clickLength >= total) {
            break;
        }
        for (std::uint32_t i = 0; i < clickLength; ++i) {
            const double t = static_cast<double>(i) / rate;
            levels[at + i] = static_cast<std::int8_t>(
                std::lround(7.0 * std::exp(-t * 200.0) * std::cos(2.0 * 3.14159265358979 * 1000.0 * t)));
        }
    }
    const auto crc = [](const std::string &bytes, std::size_t from, std::uint32_t polynomial, int bits) {
        std::uint32_t value = 0;
        const std::uint32_t top = 1u << (bits - 1);
        for (std::size_t i = from; i < bytes.size(); ++i) {
            value ^= static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[i])) << (bits - 8);
            for (int b = 0; b < 8; ++b) {
                value = (value & top) ? (value << 1) ^ polynomial : value << 1;
            }
        }
        return value & ((top << 1) - 1);
    };
    std::string frames;
    for (std::uint32_t from = 0, number = 0; from < total; from += Block, ++number) {
        const std::uint32_t length = std::min(Block, total - from);
        std::string frame("\xff\xf8", 2);
        // 576 samples, or the last block's length in a byte of its own.
        frame += static_cast<char>((length == Block ? 0x20 : 0x60) | (rate == 48000 ? 0x0a : 0x09));
        frame += static_cast<char>(0x88);  // left and side, 16 bit
        if (number < 0x80) {
            frame += static_cast<char>(number);
        } else if (number < 0x800) {
            frame += static_cast<char>(0xc0 | (number >> 6));
            frame += static_cast<char>(0x80 | (number & 0x3f));
        } else {
            frame += static_cast<char>(0xe0 | (number >> 12));
            frame += static_cast<char>(0x80 | ((number >> 6) & 0x3f));
            frame += static_cast<char>(0x80 | (number & 0x3f));
        }
        if (length != Block) {
            if (length > 256) {
                throw std::runtime_error("the last block is too long for its header");
            }
            frame += static_cast<char>(length - 1);
        }
        frame += static_cast<char>(crc(frame, 0, 0x07, 8));
        std::uint32_t held = 0;
        int heldBits = 0;
        const auto put = [&](std::uint32_t value, int bits) {
            for (int b = bits - 1; b >= 0; --b) {
                held = (held << 1) | ((value >> b) & 1);
                if (++heldBits == 8) {
                    frame += static_cast<char>(held);
                    held = 0;
                    heldBits = 0;
                }
            }
        };
        if (std::all_of(levels.begin() + from, levels.begin() + from + length, [](std::int8_t v) { return v == 0; })) {
            put(0x00, 8);
            put(0, 16);
        } else {
            put(0x03, 8);  // VERBATIM with wasted bits
            put(1, 12);    // twelve of them
            for (std::uint32_t i = 0; i < length; ++i) {
                put(static_cast<std::uint32_t>(levels[from + i]) & 0xf, 4);
            }
        }
        put(0x00, 8);  // the side channel: nothing
        put(0, 17);
        if (heldBits) {
            put(0, 8 - heldBits);
        }
        addBE(frame, crc(frame, 0, 0x8005, 16), 2);
        frames += frame;
    }
    std::string out("fLaC", 4);
    out += '\0';
    addBE(out, 34, 3);
    addBE(out, Block, 2);
    addBE(out, Block, 2);
    addBE(out, 0, 3);
    addBE(out, 0, 3);
    addBE(out, (static_cast<std::uint32_t>(rate) << 12) | (1u << 9) | (15u << 4));
    addBE(out, total);
    out.append(16, '\0');  // no MD5
    if (out.size() + 4 + frames.size() > fileBytes) {
        throw std::runtime_error("the clicks take " + std::to_string(frames.size()) + " bytes, more than "
                                 + std::to_string(fileBytes));
    }
    const std::size_t padding = fileBytes - out.size() - 4 - frames.size();
    out += static_cast<char>(0x81);
    addBE(out, static_cast<std::uint32_t>(padding), 3);
    out.append(padding, '\0');
    writeFile(file, out + frames);
}

// ---- analysis files --------------------------------------------------------

struct AnlzSection
{
    std::string tag;
    std::size_t at = 0;
    std::size_t size = 0;
};

inline std::vector<AnlzSection> sectionsOf(const std::string &bytes)
{
    std::vector<AnlzSection> out;
    for (std::size_t at = getBE(bytes, 4); at + 12 <= bytes.size();) {
        const std::size_t size = getBE(bytes, at + 8);
        if (size < 12 || at + size > bytes.size()) {
            throw std::runtime_error("a section of an analysis file has an impossible length");
        }
        out.push_back({bytes.substr(at, 4), at, size});
        at += size;
    }
    return out;
}

// Everything in an analysis file after its header but the cue lists.
inline std::string withoutCueLists(const std::string &bytes)
{
    std::string out;
    for (const AnlzSection &section : sectionsOf(bytes)) {
        if (section.tag != "PCOB" && section.tag != "PCO2") {
            out += bytes.substr(section.at, section.size);
        }
    }
    return out;
}

// The beats of a .DAT's PQTZ, in ms.
inline std::vector<std::uint32_t> beatsOf(const std::string &dat)
{
    std::vector<std::uint32_t> out;
    for (const AnlzSection &section : sectionsOf(dat)) {
        if (section.tag == "PQTZ") {
            for (std::size_t at = section.at + getBE(dat, section.at + 4); at < section.at + section.size; at += 8) {
                out.push_back(getBE(dat, at + 4));
            }
        }
    }
    return out;
}

// A cue as an analysis file holds it, in either generation's list.
struct CueEntry
{
    std::size_t at = 0;  // in the file
    std::string list;  // "PCO2 hot", "PCOB memory", ...
    std::uint32_t pad = 0;
    bool loop = false;
    std::uint32_t timeMs = 0;
    std::uint32_t endMs = 0;
    std::string bytes;    // the entry, a legacy one without its links to its neighbours in the list
    std::string dressed;  // the entry with its place blanked out
};

inline std::vector<CueEntry> cueEntries(const std::string &file)
{
    std::vector<CueEntry> out;
    for (const AnlzSection &section : sectionsOf(file)) {
        const bool modern = section.tag == "PCO2";
        if (!modern && section.tag != "PCOB") {
            continue;
        }
        const std::string list = section.tag + (getBE(file, section.at + 12) == 1 ? " hot" : " memory");
        for (std::size_t at = section.at + getBE(file, section.at + 4); at < section.at + section.size;) {
            CueEntry entry;
            entry.at = at;
            entry.list = list;
            entry.bytes = file.substr(at, getBE(file, at + 8));
            entry.pad = getBE(entry.bytes, 12);
            entry.loop = entry.bytes.at(modern ? 16 : 28) == 2;
            entry.timeMs = getBE(entry.bytes, modern ? 20 : 32);
            entry.endMs = entry.loop ? getBE(entry.bytes, modern ? 24 : 36) : 0;
            if (!modern) {
                entry.bytes.replace(24, 4, 4, '.');
            }
            entry.dressed = entry.bytes;
            if (modern) {
                // The place: start and end, and the microseconds of both.
                entry.dressed.replace(20, 8, 8, '.');
                entry.dressed.replace(30, 4, 4, '.');
            } else {
                entry.dressed.replace(32, 8, 8, '.');
            }
            at += entry.bytes.size();
            out.push_back(std::move(entry));
        }
    }
    return out;
}

// `ext` with the seek data of the hot cues that `moved` says have moved as
// zeros: the 40 bytes after a PCO2 entry's colour.
inline std::string withoutSeekData(std::string ext, const std::function<bool(const CueEntry &)> &moved)
{
    for (const CueEntry &cue : cueEntries(ext)) {
        const std::size_t seek = 44 + (cue.list == "PCO2 hot" ? getBE(cue.bytes, 40) : 0) + 4;
        if (cue.list == "PCO2 hot" && cue.bytes.size() == seek + 40 && moved(cue)) {
            ext.replace(cue.at + seek, 40, 40, '\0');
        }
    }
    return ext;
}

// ---- the DJ's cues ----------------------------------------------------------

struct DjCue
{
    std::uint32_t pad = 0;  // 0: a memory cue
    double ms = 0.0;        // microseconds kept in PCO2, whole ms elsewhere
    std::uint32_t endMs = 0;
    std::uint32_t loopBeats = 0;
    std::u16string name;
    std::string nameUtf8;
    std::uint8_t colourId = 0;  // a memory cue's
    std::uint8_t colourCode = 0;
    std::uint32_t rgb = 0;
    bool noColour = false;  // the entry ends with the name
};

// Between two beats, where no grid takes it: Analyse again leaves it.
inline constexpr std::uint32_t OffBeatPad = 8;

// Names as a DJ types them: an umlaut, a kanji and an emoji (a surrogate
// pair), accents, rekordbox's own automatic name, none at all. On the
// beat, between two beats, a loop of 4 beats on a pad, one of 8 in the
// memory list.
inline std::vector<DjCue> djCues(const std::vector<std::uint32_t> &beats)
{
    return {{1, beats.at(8) + 0.507, 0, 0, u"Abfahrt ü 夜 \U0001F3B5",
             "Abfahrt \xc3\xbc \xe5\xa4\x9c \xf0\x9f\x8e\xb5", 0, 42, 0x305AFF},
            {2, double(beats.at(16)), beats.at(20), 4, u"Schleife é", "Schleife \xc3\xa9", 0, 22, 0x24FF8C},
            {3, double(beats.at(24)), 0, 0, u"1.1Bars", "1.1Bars", 0, 0, 0xEAC532},
            {5, double(beats.at(32)), 0, 0, u"", "", 0, 9, 0xE0641B},
            {OffBeatPad, beats.at(40) + 131.0, 0, 0, u"Drop 2", "Drop 2", 0, 49, 0xFF127B},
            {0, double(beats.at(48)), 0, 0, u"Pause ß", "Pause \xc3\x9f", 3, 0, 0},
            {0, double(beats.at(56)), beats.at(64), 8, u"Ende é", "Ende \xc3\xa9", 5, 0, 0}};
}

// The same cues set by hand, a little off their beats: by 6 to 15 ms, each
// by another amount, which Align Cue Points takes for misplaced cues and
// not for a shifted grid. Pad 5 is on its beat, pad 8 between two. The
// memory loop's end is off with its start, pad 2's is on its beat.
inline std::vector<DjCue> handSetCues(const std::vector<std::uint32_t> &beats)
{
    std::vector<DjCue> cues = djCues(beats);
    const std::vector<double> off{12.0, -7.0, -9.0, 0.0, 0.0, 15.0, 6.0};
    for (std::size_t i = 0; i < cues.size(); ++i) {
        cues[i].ms += off[i];
    }
    cues.back().endMs += 6;
    return cues;
}

inline std::string modernEntry(const DjCue &cue)
{
    const double whole = std::floor(cue.ms);
    std::string body;
    addBE(body, cue.pad);
    body += static_cast<char>(cue.endMs ? 2 : 1);
    addBE(body, 1000, 3);
    addBE(body, static_cast<std::uint32_t>(whole));
    addBE(body, cue.endMs ? cue.endMs : 0xffffffffu);
    body += static_cast<char>(cue.colourId);
    body += '\x01';
    addBE(body, static_cast<std::uint32_t>(std::lround((cue.ms - whole) * 1000.0)), 2);
    addBE(body, 0);
    addBE(body, cue.loopBeats, 2);
    addBE(body, cue.loopBeats ? 1 : 0, 2);
    const std::size_t nameBytes = cue.name.empty() ? 0 : 2 * (cue.name.size() + 1);
    addBE(body, static_cast<std::uint32_t>(nameBytes));
    if (nameBytes) {
        for (const char16_t unit : cue.name) {
            addBE(body, unit, 2);
        }
        addBE(body, 0, 2);
    }
    if (cue.pad && !cue.noColour) {
        addBE(body, (std::uint32_t{cue.colourCode} << 24) | cue.rgb);
        // Where the cue is in the file, as rekordbox has it for a FLAC
        // (sample, file offset, block size). It stays with a cue that
        // stays, and is zeros once the cue has moved (#239).
        for (std::uint32_t i = 1; i <= 10; ++i) {
            addBE(body, i * 0x01010000u + cue.pad);
        }
    }
    std::string out("PCP2", 4);
    addBE(out, 16);
    addBE(out, static_cast<std::uint32_t>(12 + body.size()));
    return out + body;
}

inline std::string legacyEntry(const DjCue &cue, std::uint32_t links)
{
    std::string out("PCPT", 4);
    addBE(out, 28);
    addBE(out, 56);
    addBE(out, cue.pad);
    addBE(out, 0);
    addBE(out, 0x00010000);
    addBE(out, links);
    out += static_cast<char>(cue.endMs ? 2 : 1);
    addBE(out, 1000, 3);
    addBE(out, static_cast<std::uint32_t>(std::floor(cue.ms)));
    addBE(out, cue.endMs ? cue.endMs : 0xffffffffu);
    out.append(16, '\0');
    return out;
}

// The analysis file's cue lists replaced, each where it was. The order is
// rekordbox 7's: pads from the highest down, PCO2's memory cues in time,
// PCOB's the other way round and linked by index.
inline std::string withCues(const std::string &file, const std::vector<DjCue> &cues, bool ext)
{
    const auto listOf = [&](bool modern, bool hot) {
        std::vector<DjCue> wanted;
        for (const DjCue &cue : cues) {
            const bool here = modern ? (cue.pad != 0) == hot
                : hot                ? cue.pad != 0 && (cue.pad > 3) == ext
                                     : cue.pad == 0 && !ext;
            if (here) {
                wanted.push_back(cue);
            }
        }
        if (hot || !modern) {
            std::reverse(wanted.begin(), wanted.end());
        }
        const auto count = static_cast<std::uint32_t>(wanted.size());
        std::string entries;
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint32_t previous = i == 0 ? 0xffff : i - 1;
            const std::uint32_t next = i + 1 == count ? 0xffff : i + 1;
            entries += modern ? modernEntry(wanted[i]) : legacyEntry(wanted[i], hot ? 0xffffffffu : (previous << 16) | next);
        }
        std::string out(modern ? "PCO2" : "PCOB", 4);
        addBE(out, modern ? 20 : 24);
        addBE(out, static_cast<std::uint32_t>((modern ? 20 : 24) + entries.size()));
        addBE(out, hot ? 1 : 0);
        if (modern) {
            addBE(out, count << 16);
        } else {
            addBE(out, count);
            addBE(out, hot || count == 0 ? 0xffffffffu : count - 1);
        }
        return out + entries;
    };
    std::string out = file.substr(0, getBE(file, 4));
    for (const AnlzSection &section : sectionsOf(file)) {
        if (section.tag == "PCOB" || section.tag == "PCO2") {
            out += listOf(section.tag == "PCO2", getBE(file, section.at + 12) == 1);
        } else {
            out += file.substr(section.at, section.size);
        }
    }
    out.replace(8, 4, [&] {
        std::string size;
        addBE(size, static_cast<std::uint32_t>(out.size()));
        return size;
    }());
    return out;
}

// A .2EX with the waveforms of a CDJ-3000, which the fixture leaves out:
// the path of the .DAT, then PWV7, PWV6 and PWVC.
inline std::string twoExFor(const std::string &dat, int seconds)
{
    std::string body;
    for (const AnlzSection &section : sectionsOf(dat)) {
        if (section.tag == "PPTH") {
            body += dat.substr(section.at, section.size);
        }
    }
    const auto waveform = [&](const char *tag, std::uint32_t entries, std::uint32_t header) {
        body.append(tag, 4);
        addBE(body, header);
        addBE(body, header + entries * 3);
        addBE(body, 3);
        addBE(body, entries);
        if (header == 24) {
            addBE(body, 0x00960000);
        }
        for (std::uint32_t i = 0; i < entries * 3; ++i) {
            body += static_cast<char>((i * 7) % 96);
        }
    };
    waveform("PWV7", static_cast<std::uint32_t>(seconds) * 150, 24);
    waveform("PWV6", 1200, 20);
    body += "PWVC";
    addBE(body, 14);
    addBE(body, 20);
    addBE(body, 0, 2);
    addBE(body, 0x00640068);
    addBE(body, 0x00c5, 2);
    std::string out = dat.substr(0, getBE(dat, 4));
    out += body;
    std::string size;
    addBE(size, static_cast<std::uint32_t>(out.size()));
    return out.replace(8, 4, size);
}

// ---- the stick ---------------------------------------------------------------

// One track of the fixture that has audio here.
struct StickTrack
{
    std::string name;       // "N1"
    std::string path;       // from the stick's root
    std::string anlz;       // its analysis folder, from PIONEER/USBANLZ
    std::int64_t engineId;  // its row in m.db
    int rate;
    int seconds;
    double bpm;
    double clicksAtMs;  // where Analyse again will find the first beat; rekordbox has it at 0
    // How far the cues on a beat go with the new grid: Seabass's first
    // beat less rekordbox's, for the same click. On N3 rekordbox's grid
    // starts on the second click (its beat 0 at 468 ms, the 468.75 of a
    // 128 BPM beat cut to whole ms) and Seabass's on the first, at 6 ms,
    // so the same click is beat k to rekordbox and k + 1 to Seabass, and
    // a cue on one moves by 6 + 468.75 (k + 1) - floor(468.75 (k + 1)):
    // 6.75 ms at every cue beat the rig uses (8, 16, 20, 24, 32, 48, 56,
    // 64, all of them a .75). Until #247 carry_cues_to_new_grid.cpp
    // counted the beats from each grid's start, found them a beat apart
    // and left the cues alone.
    double cuesMoveMs;
    std::size_t fileBytes;
    bool playerAnalysed;  // Engine has an analysis of its own
    bool twoEx;           // gets a .2EX
};

inline const std::vector<StickTrack> &stickTracks()
{
    static const std::vector<StickTrack> tracks{
        {"N1", "Contents/Seabass Test/T73/T73-N1-click-48k-120bpm.flac", "P078/0001A792", 13, 48000, 45, 120.0, 30.0,
         30.0, 738898, true, true},
        {"N3", "Contents/Seabass Test/T73/T73-N3-click-44k-128bpm.flac", "P013/00020F27", 14, 44100, 45, 128.0, 6.0,
         6.75, 832857, true, false},
        {"B07", "Contents/Seabass Test/T73 Base/T73-B07-click-44k-114bpm.flac", "P01E/00009ECC", 1, 44100, 45, 114.0,
         30.0, 30.0, 581513, false, true},
        {"B08", "Contents/Seabass Test/T73 Base/T73-B08-click-44k-116bpm.flac", "P05B/0001C78D", 2, 44100, 45, 116.0,
         6.0, 6.0, 589810, false, false},
        {"B12", "Contents/Seabass Test/T73 Base/T73-B12-click-44k-124bpm.flac", "P059/00010F93", 6, 44100, 45, 124.0,
         24.0, 24.0, 628423, false, false}};
    return tracks;
}

struct VirtualStick
{
    fs::path root;
    fs::path pioneer() const { return root / "PIONEER"; }
    fs::path engine() const { return root / "Engine Library"; }
    fs::path mdb() const { return engine() / "Database2" / "m.db"; }
    fs::path oneLibrary() const { return pioneer() / "rekordbox" / "exportLibrary.db"; }
    fs::path anlz(const StickTrack &track, const char *extension) const
    {
        return pioneer() / "USBANLZ" / seabass::pathFromUtf8(track.anlz) / (std::string("ANLZ0000.") + extension);
    }
};

// Engine's pads for `cues`: the cues on hot cue slots, a pad's loop in the
// loop slot, the first memory cue as the main cue. `shiftMs` moves a pad's
// place, `colours` gives one another colour, or none.
inline constexpr std::uint32_t NoColour = 0xffffffffu;
inline void setEnginePads(const VirtualStick &stick, const StickTrack &track, const std::vector<DjCue> &cues,
                          const std::map<std::uint32_t, double> &shiftMs = {},
                          const std::map<std::uint32_t, std::uint32_t> &colours = {})
{
    auto database = djinterop::engine::load_database(seabass::pathToUtf8(stick.engine()));
    auto row = database.track_by_id(track.engineId);
    if (!row) {
        throw std::runtime_error(track.name + " has no row in m.db");
    }
    const auto samples = [&](double ms) { return ms * track.rate / 1000.0; };
    std::vector<std::optional<djinterop::hot_cue>> hot(8);
    std::vector<std::optional<djinterop::loop>> loops(8);
    std::optional<double> main;
    for (const DjCue &cue : cues) {
        const double ms = cue.ms + (shiftMs.count(cue.pad) ? shiftMs.at(cue.pad) : 0.0);
        const std::uint32_t rgb = colours.count(cue.pad) ? colours.at(cue.pad) : cue.rgb;
        const djinterop::pad_color colour{static_cast<std::uint8_t>(rgb >> 16), static_cast<std::uint8_t>(rgb >> 8),
                                          static_cast<std::uint8_t>(rgb),
                                          static_cast<std::uint8_t>(rgb == NoColour ? 0 : 255)};
        if (cue.pad == 0) {
            main = main ? main : samples(ms);
        } else if (cue.endMs) {
            loops[cue.pad - 1] = djinterop::loop{cue.nameUtf8, samples(ms), samples(cue.endMs), colour};
        } else {
            hot[cue.pad - 1] = djinterop::hot_cue{cue.nameUtf8, samples(ms), colour};
        }
    }
    row->set_hot_cues(hot);
    row->set_loops(loops);
    row->set_main_cue(main);
}

// OneLibrary's cue table for `cues`, as a Seabass save leaves it: rekordbox
// leaves it empty. In rig_virtual_stick.cpp, as SQLCipher's header and
// sqlite3.h cannot be in one file.
void setCueTable(const VirtualStick &stick, const StickTrack &track, const std::vector<DjCue> &cues);
// An unencrypted copy of the stick's exportLibrary.db at `plain`, which
// must not exist. Opens the database for writing: for a copy of a stick.
void writePlainOneLibrary(const VirtualStick &stick, const fs::path &plain);

// The stick under `root` (emptied first): the fixture's files copied, the
// audio written, and the DJ's cues on every track that has audio: those
// `cuesOn` gives for its beats.
inline VirtualStick makeVirtualStick(const fs::path &fixture, const fs::path &root,
                                     std::vector<DjCue> (*cuesOn)(const std::vector<std::uint32_t> &) = djCues)
{
    VirtualStick stick{root};
    fs::remove_all(root);
    fs::create_directories(stick.mdb().parent_path());
    fs::copy(fixture / "stick", root, fs::copy_options::recursive);
    fs::copy_file(fixture / "engine" / "m-after-R1b.db", stick.mdb());
    for (const StickTrack &track : stickTracks()) {
        const fs::path audio = root / seabass::pathFromUtf8(track.path);
        writeClickFlac(audio, track.rate, track.seconds, track.bpm, track.clicksAtMs, track.fileBytes);
        const std::string dat = readFile(stick.anlz(track, "DAT"));
        const std::vector<DjCue> cues = cuesOn(beatsOf(dat));
        writeFile(stick.anlz(track, "DAT"), withCues(dat, cues, false));
        writeFile(stick.anlz(track, "EXT"), withCues(readFile(stick.anlz(track, "EXT")), cues, true));
        if (track.twoEx) {
            writeFile(stick.anlz(track, "2EX"), twoExFor(dat, track.seconds));
            setCueTable(stick, track, cues);
        }
        setEnginePads(stick, track, cues);
    }
    return stick;
}

}  // namespace rig
