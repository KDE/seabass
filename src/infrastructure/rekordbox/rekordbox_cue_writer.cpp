// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <system_error>
#include <stdexcept>
#include <utility>

#include "domain/cue_tolerance.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_legacy_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"

namespace seabass::infrastructure::rekordbox
{

namespace
{

constexpr uint32_t Pco2Fourcc = 0x50434f32;  // "PCO2"

// This writer keeps THREE lists in step, because a real export has
// three and rekordbox maintains all of them:
//
//   PCO2 in ANLZ0000.EXT   the modern list, every hot cue plus colour
//                          and comment, read by Nexus2 and later
//   PCOB in ANLZ0000.DAT   the legacy list, hot cues 1-3
//   PCOB in ANLZ0000.EXT   the legacy list, hot cues 4-8
//
// It used to write PCO2 alone, on the reasoning that PCO2 is a strict
// superset and well-behaved readers prefer it. That reasoning was
// wrong about real hardware, and this file used to say so as a known
// gap -- "everywhere except pre-Nexus2 hardware, which would see a
// stale PCOB". An XDJ-RX2 then showed exactly that: three pads lit from
// the untouched legacy lists while the two cues a sync had just written
// into PCO2 were invisible (issue #33). The .DAT file had not been
// opened since 2017.
//
// What stopped it being implemented before was that no real PCOB write
// had been captured to check against, and this project does not write a
// format it has only read about. That is now answered by the survey in
// anlz_legacy_cue_codec.hpp: 7968 real PCOB sections, 119 real entries,
// every field fixed or explained. The split above is the part that
// cannot be guessed from the spec -- .DAT holds 1-3 and .EXT holds 4-8,
// never both -- and putting every cue in both lists would give an older
// player pads that should not be lit.

bool isCueListSection(const AnlzRawSection &section, uint32_t listType)
{
    return section.fourcc == Pco2Fourcc && section.rawBytes.size() >= 16 &&
           readU32BE(section.rawBytes, 12) == listType;
}

std::optional<std::tuple<uint8_t, uint8_t, uint8_t>> parseColor(const std::string &color)
{
    if (color.size() == 7 && color[0] == '#') {
        auto hexByte = [&](size_t pos) {
            return static_cast<uint8_t>(std::stoi(color.substr(pos, 2), nullptr, 16));
        };
        return std::make_tuple(hexByte(1), hexByte(3), hexByte(5));
    }
    return std::nullopt;
}

// Overwrites the existing PCO2 section of `listType` with `entries`, or
// appends a freshly encoded one if the file doesn't have one yet (a track
// with no memory cues at all may genuinely have no memory-cues PCO2
// section on disk -- see anlz_cue_codec.hpp's confidence notes for the
// real empty-section example this shape is confirmed against). Does
// nothing if there's no existing section AND nothing to write, so a
// track that has and needs neither list is left byte-for-byte untouched.
void writeCueList(AnlzFile &file, uint32_t listType, const std::vector<RawHotCueEntry> &entries)
{
    auto sectionIt = std::find_if(file.sections.begin(), file.sections.end(),
                                   [listType](const AnlzRawSection &s) { return isCueListSection(s, listType); });
    if (sectionIt == file.sections.end() && entries.empty()) {
        return;
    }
    std::string encoded = AnlzCueCodec::encodeHotCues(entries, listType);
    if (sectionIt != file.sections.end()) {
        sectionIt->rawBytes = encoded;
    } else {
        file.sections.push_back({Pco2Fourcc, encoded});
    }
}

constexpr uint32_t PcobFourcc = 0x50434f42;  // "PCOB"

bool isLegacyCueListSection(const AnlzRawSection &section, uint32_t listType)
{
    return section.fourcc == PcobFourcc && section.rawBytes.size() >= 20 &&
           readU32BE(section.rawBytes, 12) == listType;
}

uint32_t storedMs(double ms)
{
    return static_cast<uint32_t>(domain::storedCueMs(ms));
}

// `cues`, a legacy memory list in the order its cues came in, as the file
// would have it. A list that ran by time, earliest or latest first
// (rekordbox writes both), still does. One in no such order keeps it
// (`from`: each cue's index in `times`, the file's list), new cues last. A
// file with fewer than two has no order to go by: as they came.
std::vector<LegacyCueEntry> inStoredOrder(const std::vector<LegacyCueEntry> &cues,
                                          const std::vector<std::optional<std::size_t>> &from,
                                          const std::vector<uint32_t> &times)
{
    if (times.size() < 2) {
        return cues;
    }
    std::vector<LegacyCueEntry> out;
    for (std::size_t h = 0; h < times.size(); ++h) {
        for (std::size_t k = 0; k < cues.size(); ++k) {
            if (from[k] == h) {
                out.push_back(cues[k]);
            }
        }
    }
    for (std::size_t k = 0; k < cues.size(); ++k) {
        if (!from[k]) {
            out.push_back(cues[k]);
        }
    }
    const auto earlier = [](const LegacyCueEntry &a, const LegacyCueEntry &b) { return a.timeMs < b.timeMs; };
    if (std::is_sorted(times.begin(), times.end())) {
        std::stable_sort(out.begin(), out.end(), earlier);
    } else if (std::is_sorted(times.rbegin(), times.rend())) {
        std::stable_sort(out.begin(), out.end(), [&](const auto &a, const auto &b) { return earlier(b, a); });
    }
    return out;
}

// The legacy list of `listType` as the file holds it now, entry bytes
// and all. Empty when the file has no such section, which is normal.
std::vector<LegacyCueEntry> existingLegacyCues(const AnlzFile &file, uint32_t listType)
{
    for (const auto &section : file.sections) {
        if (!isLegacyCueListSection(section, listType)) {
            continue;
        }
        try {
            return AnlzLegacyCueCodec::decodeCues(section.rawBytes);
        } catch (const std::exception &) {
            // Damaged on the stick: the rewrite below replaces the
            // section wholesale, which is how such damage gets repaired.
            return {};
        }
    }
    return {};
}

// Same rule writeCueList() follows for PCO2: replace the section if the
// file has one, append one if it does not and there is something to
// write, and leave a file that has neither and needs neither untouched.
//
// `path` is the file's, for the message when the codec refuses the list:
// every list is built before anything is written, so that message can
// say nothing was.
void writeLegacyCueList(AnlzFile &file, uint32_t listType, const std::vector<LegacyCueEntry> &entries,
                        const std::string &path)
try {
    auto sectionIt = std::find_if(file.sections.begin(), file.sections.end(),
                                   [listType](const AnlzRawSection &s) {
                                       return isLegacyCueListSection(s, listType);
                                   });
    if (sectionIt == file.sections.end() && entries.empty()) {
        return;
    }
    if (sectionIt != file.sections.end()) {
        // Replacing: a hot list's memory_count goes back with it (a
        // memory list's is the codec's to set), unless the section is
        // damaged. Then its header is no witness
        // to anything (WHALESHARK's read 0000ffff), and the section is
        // written as a new one would be.
        std::optional<uint32_t> memoryCount;
        if (listType == CueListTypeHot) {
            try {
                AnlzLegacyCueCodec::checkSection(sectionIt->rawBytes);
                memoryCount = AnlzLegacyCueCodec::memoryCountOf(sectionIt->rawBytes);
            } catch (const std::exception &) {
            }
        }
        sectionIt->rawBytes = AnlzLegacyCueCodec::encodeCues(entries, listType, memoryCount);
    } else {
        file.sections.push_back({PcobFourcc, AnlzLegacyCueCodec::encodeCues(entries, listType)});
    }
} catch (const std::exception &e) {
    throw std::runtime_error(path + ": " + e.what() + "; nothing was written for this track");
}

// The entry the file has at the place of `wanted`. Matched on slot and position,
// the only two fields a legacy entry carries that the domain model also
// has, and each raw entry is handed out once.
std::optional<LegacyCueEntry> carryOverLegacy(const LegacyCueEntry &wanted, std::vector<LegacyCueEntry> &from)
{
    for (auto &have : from) {
        if (have.rawBytes.empty() || have.hotCueNumber != wanted.hotCueNumber || have.timeMs != wanted.timeMs
            || have.isLoop != wanted.isLoop || (have.isLoop && have.loopEndMs != wanted.loopEndMs)) {
            continue;
        }
        LegacyCueEntry taken = have;
        have.rawBytes.clear();  // consumed
        return taken;
    }
    return std::nullopt;
}

// Which entry of `have` each cue of `wanted` (cues[ofList[k]]) is, by
// index: writeCuesToAnalysisFile()'s rule, each entry given out once. The
// surest match first, so that a cue moved onto another's old place does
// not take that one's name: at the same place and saying the same; named
// in `moved`; saying the same with something to say; with the same name in
// any colour; at the same place; within the tolerance, the nearest, one
// that says the same before any other (a deleted cue's neighbour does not
// take its name); saying the same nothing.
std::vector<std::optional<std::size_t>> entriesKept(const std::vector<domain::CuePoint> &cues,
                                                    const std::vector<std::size_t> &ofList,
                                                    const std::vector<RawHotCueEntry> &wanted,
                                                    const std::vector<RawHotCueEntry> &have, bool hot,
                                                    const std::vector<MovedCue> &moved)
{
    std::vector<std::optional<std::size_t>> kept(wanted.size());
    std::vector<bool> given(have.size(), false);
    const auto apart = [](uint32_t a, uint32_t b) { return a > b ? a - b : b - a; };
    const auto startsApart = [&](std::size_t k, std::size_t h) { return apart(wanted[k].timeMs, have[h].timeMs); };
    const auto endsApart = [&](std::size_t k, std::size_t h) {
        return wanted[k].isLoop ? apart(wanted[k].loopEndMs, have[h].loopEndMs) : 0;
    };
    const auto samePlace = [&](std::size_t k, std::size_t h) { return startsApart(k, h) == 0 && endsApart(k, h) == 0; };
    std::vector<std::pair<std::string, std::string>> says;
    for (const RawHotCueEntry &entry : have) {
        says.emplace_back(commentOf(entry), colourOf(entry));
    }
    const auto sameName = [&](std::size_t k, std::size_t h) {
        return says[h].first == domain::withoutTrailingNuls(cues[ofList[k]].comment);
    };
    const auto saysTheSame = [&](std::size_t k, std::size_t h) {
        return sameName(k, h) && says[h].second == inUpperCase(cues[ofList[k]].color);
    };
    const auto near = [&](std::size_t k, std::size_t h) {
        return startsApart(k, h) < domain::CueFallbackToleranceMs && endsApart(k, h) < domain::CueFallbackToleranceMs;
    };
    // Several entries match: the nearest, or the first, so that cues that
    // say the same and all moved one way stay in their order.
    const auto give = [&](const auto &matches, bool first = false) {
        for (std::size_t k = 0; k < wanted.size(); ++k) {
            std::optional<std::size_t> nearest;
            for (std::size_t h = 0; h < have.size() && !kept[k]; ++h) {
                if (!given[h] && !have[h].rawBytes.empty() && have[h].hotCueNumber == wanted[k].hotCueNumber
                    && have[h].isLoop == wanted[k].isLoop && matches(k, h)
                    && (!nearest || (!first && startsApart(k, h) < startsApart(k, *nearest)))) {
                    nearest = h;
                }
            }
            if (nearest) {
                kept[k] = nearest;
                given[*nearest] = true;
            }
        }
    };
    give([&](std::size_t k, std::size_t h) { return samePlace(k, h) && saysTheSame(k, h); });
    give([&](std::size_t k, std::size_t h) {
        return std::any_of(moved.begin(), moved.end(), [&](const MovedCue &move) {
            return move.hot == hot && move.hotCueNumber == wanted[k].hotCueNumber && move.isLoop == wanted[k].isLoop
                && move.toMs == wanted[k].timeMs && move.fromMs == have[h].timeMs
                && (!move.isLoop || (move.toLoopEndMs == wanted[k].loopEndMs && move.fromLoopEndMs == have[h].loopEndMs));
        });
    });
    give([&](std::size_t k, std::size_t h) {
        return saysTheSame(k, h) && !(says[h].first.empty() && says[h].second.empty());
    }, true);
    give([&](std::size_t k, std::size_t h) { return sameName(k, h) && !says[h].first.empty(); }, true);
    give(samePlace);
    give([&](std::size_t k, std::size_t h) { return near(k, h) && saysTheSame(k, h); });
    give(near);
    give(saysTheSame, true);
    return kept;
}

// Called after each file is written and before it is read back, so a
// test can stand in for whatever corrupts a file between the two.
std::function<void(const std::string &)> &afterWriteHook()
{
    static std::function<void(const std::string &)> hook;
    return hook;
}

}  // namespace

std::optional<std::string> analysisFileReadBackProblem(const std::string &path, const std::string &intended)
{
    if (afterWriteHook()) {
        afterWriteHook()(path);
    }
    std::ifstream in(pathFromUtf8(path), std::ios::binary);
    if (!in.is_open()) {
        return std::string("it could not be opened again");
    }
    const std::string onDisk((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (onDisk != intended) {
        return "it reads back as " + std::to_string(onDisk.size()) + " bytes that differ from the "
            + std::to_string(intended.size()) + " written";
    }
    size_t pos = onDisk.size() >= 8 ? readU32BE(onDisk, 4) : onDisk.size();
    while (pos + 12 <= onDisk.size()) {
        const uint32_t lenTag = readU32BE(onDisk, pos + 8);
        if (lenTag < 12 || pos + lenTag > onDisk.size()) {
            return "its section at offset " + std::to_string(pos) + " has an impossible length";
        }
        if (readU32BE(onDisk, pos) == PcobFourcc) {
            try {
                AnlzLegacyCueCodec::checkSection(onDisk.substr(pos, lenTag));
            } catch (const std::exception &e) {
                return "its legacy cue list at offset " + std::to_string(pos) + " is malformed: " + e.what();
            }
        }
        pos += lenTag;
    }
    return std::nullopt;
}

namespace
{

// Puts each file back as it was read and says what happened, for the
// exception that fails the track.
std::string restoreAfterFailedReadBack(const std::vector<std::pair<std::string, std::string>> &originals,
                                       const std::string &failedPath, const std::string &problem)
{
    std::string message = failedPath + " failed its check after writing (" + problem + ")";
    for (const auto &[path, bytes] : originals) {
        if (infrastructure::writeFileDurablyAtomic(path, bytes)) {
            message += "; " + path + " was put back as it was";
        } else {
            message += "; " + path + " could NOT be put back and needs restoring from the backup";
        }
    }
    return message;
}

// Whether `ms` is a time the files can hold: every position in them is
// an unsigned 32-bit count of milliseconds. A negative one used to be
// cast straight in and wrapped (Sanctum on WHALESHARK carried hot cue 1
// at 0xffff667c, Engine's -39300 ms), putting a cue some 49 days into
// the track. NaN fails too.
bool fitsAnlzMs(double ms)
{
    return ms >= 0.0 && ms <= double(UINT32_MAX);
}

}  // namespace

namespace
{

enum class NoPlace { BeforeStart, NotATime, PastTheField };

// Why the files cannot hold a time, or nothing when they can.
std::optional<NoPlace> noPlaceFor(double ms)
{
    if (fitsAnlzMs(ms)) {
        return std::nullopt;
    }
    if (!std::isfinite(ms)) {
        return NoPlace::NotATime;
    }
    return ms < 0.0 ? NoPlace::BeforeStart : NoPlace::PastTheField;
}

// Why the files cannot hold a cue (its position first, then a loop's
// end), or nothing when they can.
std::optional<NoPlace> noPlaceFor(const domain::CuePoint &cue)
{
    if (const auto position = noPlaceFor(cue.positionMs)) {
        return position;
    }
    return cue.isLoop ? noPlaceFor(cue.loopEndMs) : std::nullopt;
}

}  // namespace

// A cue before the start of the track is not one of the cues the files
// can hold: domain::isJunkCue calls a negative position junk
// whatever the user prefers, a "no cue set" sentinel read as a position
// that points nowhere, and there is no way to write it that a player
// would read as that. So it is left off the rekordbox side, as Clean Up
// would take it off, and so is a loop whose end is not a time either.
std::vector<domain::CuePoint> writableCues(const std::vector<domain::CuePoint> &cues)
{
    std::vector<domain::CuePoint> out;
    for (const auto &cue : cues) {
        if (!noPlaceFor(cue)) {
            out.push_back(cue);
        }
    }
    return out;
}

CuesWithNoPlace cuesWithNoPlace(const std::vector<domain::CuePoint> &cues)
{
    CuesWithNoPlace counted;
    for (const auto &cue : cues) {
        if (const auto why = noPlaceFor(cue)) {
            switch (*why) {
                case NoPlace::BeforeStart:
                    ++counted.beforeStart;
                    break;
                case NoPlace::NotATime:
                    ++counted.notATime;
                    break;
                case NoPlace::PastTheField:
                    ++counted.pastTheField;
                    break;
            }
        }
    }
    return counted;
}

std::vector<std::string> rekordboxCueFilesFor(const std::string &pioneerRoot, const std::string &analyzePath)
{
    std::vector<std::string> files{extAnlzPath(pioneerRoot, analyzePath)};
    const std::string dat = datAnlzPath(pioneerRoot, analyzePath);
    // A .DAT that cannot be looked at (a loop of links, a folder that does
    // not open) is listed as though it were there: whoever reads or backs
    // it up then says it cannot, where leaving it out would let a writer
    // go ahead without its backup, and a throw here took the save down.
    std::error_code ec;
    if (std::filesystem::exists(pathFromUtf8(dat), ec) || ec) {
        files.push_back(dat);
    }
    return files;
}

bool canWriteCueFiles(const std::string &pioneerRoot, const std::string &analyzePath)
{
    try {
        for (const std::string &file : rekordboxCueFilesFor(pioneerRoot, analyzePath)) {
            AnlzFile::readRaw(file);
        }
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

CueFileState cueFilesState(const std::vector<std::string> &files)
{
    bool damaged = false;
    for (const std::string &file : files) {
        std::ifstream ifs(pathFromUtf8(file), std::ifstream::binary);
        if (!ifs.is_open()) {
            return CueFileState::Unreadable;
        }
        std::string data;
        try {
            data.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        } catch (const std::exception &) {
            // libstdc++ throws on a read error; the result is the same as
            // a file that does not open.
            return CueFileState::Unreadable;
        }
        // istreambuf_iterator does not set bad() on every standard library:
        // with libc++ a read error looks like the end of the file. Compare
        // what was read with the file's size: a short read is a read error.
        std::error_code ec;
        const std::uintmax_t size = std::filesystem::file_size(pathFromUtf8(file), ec);
        if (ec || ifs.bad() || data.size() != size) {
            return CueFileState::Unreadable;
        }
        try {
            AnlzFile::fromBytes(data, file);
        } catch (const std::exception &) {
            damaged = true;
        }
    }
    return damaged ? CueFileState::Damaged : CueFileState::Writable;
}

RekordboxCueWriter::RekordboxCueWriter(std::string pioneerRoot) : m_pioneerRoot(std::move(pioneerRoot)) {}

RekordboxCueWriter::RekordboxCueWriter(std::string pioneerRoot, const AnlzPathIndex *pathIndex)
    : m_pioneerRoot(std::move(pioneerRoot)), m_pathIndex(pathIndex)
{
}

std::optional<std::string> RekordboxCueWriter::analyzePathFor(uint32_t trackId) const
{
    return m_pathIndex ? m_pathIndex->pathFor(trackId) : findAnlzPathForTrackId(m_pioneerRoot, trackId);
}

void RekordboxCueWriter::writeHotCues(const std::string &trackSourceId, const std::vector<domain::CuePoint> &requested)
{
    writeHotCuesMoved(trackSourceId, requested, {});
}

void RekordboxCueWriter::writeHotCuesMoved(const std::string &trackSourceId, const std::vector<domain::CuePoint> &requested,
                                           const std::vector<MovedCue> &moved)
{
    uint32_t trackId = static_cast<uint32_t>(std::stoul(trackSourceId));

    auto analyzePath = analyzePathFor(trackId);
    if (!analyzePath) {
        throw std::runtime_error("no rekordbox track with id=" + trackSourceId + " (or it has no analysis file)");
    }
    writeCuesToAnalysisFile(*analyzePath, requested, Rewrite::Always, {}, moved);
}

std::vector<MovedCue> movedCues(const std::vector<domain::CuePoint> &before, const std::vector<domain::CuePoint> &after)
{
    std::vector<MovedCue> moved;
    for (std::size_t i = 0; i < before.size() && i < after.size(); ++i) {
        const domain::CuePoint &was = before[i];
        const domain::CuePoint &is = after[i];
        if (was.kind != is.kind || was.hotCueNumber != is.hotCueNumber || was.isLoop != is.isLoop
            || was.positionMs < 0.0 || is.positionMs < 0.0) {
            continue;
        }
        MovedCue cue;
        cue.hot = is.kind == domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = cue.hot ? static_cast<uint32_t>(is.hotCueNumber) : 0;
        cue.isLoop = is.isLoop;
        cue.fromMs = storedMs(was.positionMs);
        cue.toMs = storedMs(is.positionMs);
        cue.fromLoopEndMs = was.isLoop ? storedMs(std::max(0.0, was.loopEndMs)) : 0;
        cue.toLoopEndMs = is.isLoop ? storedMs(std::max(0.0, is.loopEndMs)) : 0;
        if (cue.fromMs != cue.toMs || cue.fromLoopEndMs != cue.toLoopEndMs) {
            moved.push_back(cue);
        }
    }
    return moved;
}

namespace
{

// `cues` as a legacy list: the hot cues of slots `lowSlot` to `highSlot`,
// or the memory cues. `have` is the file's list, whose bytes a cue it has
// keeps; `was` says for each cue which PCO2 entry it was (nothing: new, or
// where it was).
std::vector<LegacyCueEntry> legacyCueList(const std::vector<domain::CuePoint> &cues,
                                          const std::vector<std::optional<RawHotCueEntry>> &was, bool wantHot,
                                          uint32_t lowSlot, uint32_t highSlot, std::vector<LegacyCueEntry> have)
{
    std::vector<LegacyCueEntry> out;
    std::vector<std::size_t> sources;  // into cues
    for (std::size_t i = 0; i < cues.size(); ++i) {
        const domain::CuePoint &cue = cues[i];
        const bool isHot = cue.kind == domain::CuePoint::Kind::Hot;
        if (isHot != wantHot) {
            continue;
        }
        const uint32_t slot = isHot ? static_cast<uint32_t>(cue.hotCueNumber) : 0;
        if (isHot && (slot < lowSlot || slot > highSlot)) {
            continue;
        }
        LegacyCueEntry entry;
        entry.hotCueNumber = slot;
        entry.timeMs = storedMs(cue.positionMs);
        entry.isLoop = cue.isLoop;
        entry.loopEndMs = cue.isLoop ? storedMs(cue.loopEndMs) : 0;
        out.push_back(std::move(entry));
        sources.push_back(i);
    }
    std::vector<uint32_t> times;
    for (const LegacyCueEntry &entry : have) {
        times.push_back(entry.timeMs);
    }
    // Which entry of the file each is: the one whose bytes it took.
    std::vector<std::optional<std::size_t>> index(out.size());
    std::vector<bool> taken(have.size(), false);
    const auto noteTaken = [&](std::size_t k) {
        for (std::size_t h = 0; h < have.size(); ++h) {
            if (have[h].rawBytes.empty() && !taken[h]) {
                taken[h] = true;
                index[k] = h;
            }
        }
    };
    // Entries the file has, moved or not, with their bytes: the older
    // writer generation's fields are not ours to change.
    for (std::size_t k = 0; k < out.size(); ++k) {
        if (auto kept = carryOverLegacy(out[k], have)) {
            out[k] = *kept;
            noteTaken(k);
        }
    }
    for (std::size_t k = 0; k < out.size(); ++k) {
        const auto &from = was[sources[k]];
        if (!out[k].rawBytes.empty() || !from) {
            continue;
        }
        for (LegacyCueEntry &entry : have) {
            if (!entry.rawBytes.empty() && entry.hotCueNumber == out[k].hotCueNumber && entry.isLoop == out[k].isLoop
                && (wantHot || entry.timeMs == from->timeMs)) {
                const LegacyCueEntry stored = entry;
                entry.rawBytes.clear();  // consumed
                out[k] = movedTo(stored, out[k].timeMs, out[k].loopEndMs);
                noteTaken(k);
                break;
            }
        }
    }
    if (!wantHot) {
        return inStoredOrder(out, index, times);
    }
    // The order the file has its pads in, where it has the same pads;
    // otherwise descending, which is how real hot lists written by the
    // current rekordbox generation are ordered (45 of 51 real
    // sections; see anlz_legacy_cue_codec.hpp).
    std::stable_sort(out.begin(), out.end(), [](const LegacyCueEntry &a, const LegacyCueEntry &b) {
        return a.hotCueNumber > b.hotCueNumber;
    });
    std::vector<LegacyCueEntry> asStored;
    for (const LegacyCueEntry &stored : have) {
        const auto it = std::find_if(out.begin(), out.end(), [&](const LegacyCueEntry &entry) {
            return entry.hotCueNumber == stored.hotCueNumber;
        });
        if (it != out.end()) {
            asStored.push_back(*it);
            out.erase(it);
        }
    }
    if (out.empty() && asStored.size() == have.size()) {
        return asStored;
    }
    out.insert(out.end(), asStored.begin(), asStored.end());
    std::stable_sort(out.begin(), out.end(), [](const LegacyCueEntry &a, const LegacyCueEntry &b) {
        return a.hotCueNumber > b.hotCueNumber;
    });
    return out;
}

}  // namespace

std::string withLegacyCues(const std::string &dat, const std::vector<domain::CuePoint> &requested)
{
    const std::vector<domain::CuePoint> cues = writableCues(requested);
    const std::vector<std::optional<RawHotCueEntry>> was(cues.size());
    AnlzFile file = AnlzFile::fromBytes(dat, "a .DAT");
    writeLegacyCueList(file, CueListTypeHot, legacyCueList(cues, was, true, 1, 3, existingLegacyCues(file, CueListTypeHot)),
                       "a .DAT");
    writeLegacyCueList(file, CueListTypeMemory,
                       legacyCueList(cues, was, false, 0, 0, existingLegacyCues(file, CueListTypeMemory)), "a .DAT");
    return file.toBytes();
}

namespace
{

// The fields of an entry every one has, in either generation.
constexpr std::size_t ShortestEntry = 44;

// One entry of a cue list section of either generation.
struct EntryAt
{
    std::size_t at = 0;
    std::size_t length = 0;
    uint32_t pad = 0;
};

std::size_t entriesStart(const AnlzRawSection &section)
{
    return section.fourcc == PcobFourcc ? 24 : 20;
}
std::size_t countAt(const AnlzRawSection &section)
{
    return section.fourcc == PcobFourcc ? 18 : 16;
}

// A section's entries as they lie in it. Throws where the list is damaged.
std::vector<EntryAt> entriesAt(const AnlzRawSection &section)
{
    const std::string &bytes = section.rawBytes;
    if (section.fourcc == PcobFourcc) {
        AnlzLegacyCueCodec::checkSection(bytes);
    } else if (bytes.size() < entriesStart(section)) {
        throw std::runtime_error("a cue list is cut short");
    } else {
        (void)AnlzCueCodec::decodeHotCues(bytes, readU32BE(bytes, 12));
    }
    std::vector<EntryAt> out;
    std::size_t at = entriesStart(section);
    for (uint16_t left = readU16BE(bytes, countAt(section)); left > 0; --left) {
        if (bytes.size() - at < ShortestEntry) {
            throw std::runtime_error("a cue list ends before its last entry");
        }
        // Length and pad are at one place in both generations.
        const EntryAt entry{at, readU32BE(bytes, at + 8), readU32BE(bytes, at + 12)};
        if (entry.length < ShortestEntry || entry.length > bytes.size() - at) {
            throw std::runtime_error("a cue entry runs past its list");
        }
        out.push_back(entry);
        at += entry.length;
    }
    return out;
}

// `length` bytes of the list at `at`, an entry or none, become `entry`,
// which can be empty. The header's length and count follow; every other
// byte stays.
void putEntry(AnlzRawSection &section, std::size_t at, std::size_t length, const std::string &entry)
{
    std::string &bytes = section.rawBytes;
    const int entries = readU16BE(bytes, countAt(section)) + (entry.empty() ? 0 : 1) - (length == 0 ? 0 : 1);
    bytes.replace(at, length, entry);
    writeU32BE(bytes, 8, static_cast<uint32_t>(bytes.size()));
    std::string count;
    appendU16BE(count, static_cast<uint16_t>(entries));
    bytes.replace(countAt(section), count.size(), count);
}

// `stored`, an entry of the newer list, in the name and colour `label` has.
std::string labelled(const std::string &stored, const domain::CueLabel &label)
{
    if (!label.any()) {
        return stored;
    }
    RawHotCueEntry entry;
    entry.rawBytes = stored;
    // As the reader has it, its colour among it.
    entry = AnlzCueCodec::decodeHotCues(AnlzCueCodec::encodeHotCues({entry}, CueListTypeHot), CueListTypeHot).at(0);
    if (label.name && !hasComment(entry, *label.name)) {
        entry = withComment(std::move(entry), *label.name);
    }
    if (label.color) {
        entry = withColour(std::move(entry), *label.color);
    }
    return entry.rawBytes;
}

void refuseLoopEntry(uint32_t fourcc, const std::string &stored)
{
    if (!stored.empty() && stored.at(fourcc == PcobFourcc ? 28 : 16) == 2) {
        throw std::runtime_error("the pad holds a loop, which this does not change");
    }
}

// `cue` as the entry number `index` of a hot list: the bytes of `stored` at
// its place, with `label`, or a new entry when there are none.
std::string padEntry(uint32_t fourcc, const domain::CuePoint &cue, const std::string &stored, std::size_t index,
                     const domain::CueLabel &label = {})
{
    const uint32_t ms = storedMs(cue.positionMs);
    const bool legacy = fourcc == PcobFourcc;
    refuseLoopEntry(fourcc, stored);
    if (legacy) {
        LegacyCueEntry entry;
        entry.hotCueNumber = static_cast<uint32_t>(cue.hotCueNumber);
        entry.timeMs = stored.empty() ? ms : readU32BE(stored, 32);
        entry.rawBytes = stored;
        return AnlzLegacyCueCodec::encodeCues({movedTo(entry, ms, 0)}, CueListTypeHot).substr(24);
    }
    RawHotCueEntry entry;
    entry.hotCueNumber = static_cast<uint32_t>(cue.hotCueNumber);
    if (!stored.empty()) {
        entry.timeMs = readU32BE(stored, 20);
        entry.rawBytes = stored;
        return labelled(movedTo(entry, ms, 0).rawBytes, label);
    }
    entry.timeMs = ms;
    entry.color = parseColor(cue.color);
    entry.comment = cue.comment;
    std::string bytes = AnlzCueCodec::encodeHotCues({withColour(entry, cue.color)}, CueListTypeHot).substr(20);
    std::string order;  // the entry's number in its list, as encodeHotCues() counts
    appendU16BE(order, static_cast<uint16_t>(index + 1));
    return bytes.replace(30, order.size(), order);
}

// What becomes of an entry, `stored`, the number `index` of its list:
// nothing for it to go.
using EditedEntry = std::function<std::string(const std::string &stored, std::size_t index)>;

// The pad's entries in the hot lists of `file` of one generation, counted;
// the first becomes `edited`.
std::size_t editPad(AnlzFile &file, uint32_t fourcc, int pad, const EditedEntry &edited)
{
    std::size_t found = 0;
    for (AnlzRawSection &section : file.sections) {
        if (section.fourcc != fourcc) {
            continue;
        }
        // Read when it is another list too: a damaged one stops the write.
        const std::vector<EntryAt> entries = entriesAt(section);
        if (readU32BE(section.rawBytes, 12) != CueListTypeHot) {
            continue;
        }
        const auto on = [&](const EntryAt &entry) { return entry.pad == static_cast<uint32_t>(pad); };
        const auto entry = std::find_if(entries.begin(), entries.end(), on);
        if (entry != entries.end() && found == 0) {
            putEntry(section, entry->at, entry->length,
                     edited(section.rawBytes.substr(entry->at, entry->length),
                            static_cast<std::size_t>(entry - entries.begin())));
        }
        found += static_cast<std::size_t>(std::count_if(entries.begin(), entries.end(), on));
    }
    return found;
}

// A new entry for pad `pad` in the hot list of `file` of one generation:
// what `entry` gives for its number in the list.
void addEntry(AnlzFile &file, uint32_t fourcc, uint32_t pad, const std::function<std::string(std::size_t index)> &make);

// A new entry for `cue` in the hot list of `file` of one generation.
void addPad(AnlzFile &file, uint32_t fourcc, const domain::CuePoint &cue)
{
    addEntry(file, fourcc, static_cast<uint32_t>(cue.hotCueNumber),
             [&](std::size_t index) { return padEntry(fourcc, cue, {}, index); });
}

void addEntry(AnlzFile &file, uint32_t fourcc, uint32_t pad, const std::function<std::string(std::size_t index)> &make)
{
    auto list = std::find_if(file.sections.begin(), file.sections.end(), [&](const AnlzRawSection &section) {
        return section.fourcc == fourcc && readU32BE(section.rawBytes, 12) == CueListTypeHot;
    });
    if (list == file.sections.end()) {
        file.sections.push_back({fourcc, fourcc == PcobFourcc ? AnlzLegacyCueCodec::encodeCues({}, CueListTypeHot)
                                                              : AnlzCueCodec::encodeHotCues({}, CueListTypeHot)});
        list = std::prev(file.sections.end());
    }
    const std::vector<EntryAt> entries = entriesAt(*list);
    auto before = entries.end();
    if (fourcc == PcobFourcc) {
        // Real lists descend by pad, an older rekordbox's ascend.
        const auto byPad = [](const EntryAt &a, const EntryAt &b) { return a.pad < b.pad; };
        const bool ascends = entries.size() > 1 && std::is_sorted(entries.begin(), entries.end(), byPad);
        before = std::find_if(entries.begin(), entries.end(),
                              [&](const EntryAt &entry) { return ascends ? entry.pad > pad : entry.pad < pad; });
    }
    const std::size_t at = before != entries.end() ? before->at
        : entries.empty()                          ? entriesStart(*list)
                                                   : entries.back().at + entries.back().length;
    putEntry(*list, at, 0, make(static_cast<std::size_t>(before - entries.begin())));
}

bool writeCueFiles(const std::string &extPath, const AnlzFile &file, const std::string &extBefore,
                   RekordboxCueWriter::Rewrite rewrite, const std::string &datPath, const std::optional<AnlzFile> &datFile,
                   const std::string &datBefore, const RekordboxCueWriter::BeforeWrite &beforeWrite);

}  // namespace

std::optional<PadInLists> hotCuePadOf(const std::string &pioneerRoot, const std::string &analyzePath, int pad)
{
    const std::optional<PadsInLists> pads = hotCuePadsOf(pioneerRoot, analyzePath);
    if (!pads) {
        return std::nullopt;
    }
    return pad >= 1 && pad <= static_cast<int>(pads->size()) ? (*pads)[static_cast<std::size_t>(pad - 1)] : PadInLists{};
}

std::optional<PadsInLists> hotCuePadsOf(const std::string &pioneerRoot, const std::string &analyzePath)
{
    const AnlzFile ext = AnlzFile::readRaw(extAnlzPath(pioneerRoot, analyzePath));
    const AnlzFile dat = AnlzFile::readRaw(datAnlzPath(pioneerRoot, analyzePath));
    PadsInLists pads;
    // The cue in the pad's list `which`; none for an entry on no pad.
    const auto note = [&](std::optional<domain::CuePoint> PadInLists::*which, std::optional<domain::CuePoint> PadInLists::*loop,
                          const auto &entry) -> domain::CuePoint * {
        if (entry.hotCueNumber < 1 || entry.hotCueNumber > pads.size()) {
            return nullptr;
        }
        PadInLists &lists = pads[entry.hotCueNumber - 1];
        std::optional<domain::CuePoint> *slot = &(lists.*which);
        if (*slot) {
            lists.twice = true;
            // A hot cue and a loop (#516): the hot cue is the pad's, the loop
            // beside it. Anything more is two of a kind.
            if ((*slot)->isLoop != entry.isLoop && !(lists.*loop) && !lists.twiceOfAKind) {
                if (entry.isLoop) {
                    slot = &(lists.*loop);
                } else {
                    lists.*loop = std::move(*slot);
                }
            } else {
                lists.twiceOfAKind = true;
            }
        }
        domain::CuePoint &cue = slot->emplace();
        cue.kind = domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = static_cast<int>(entry.hotCueNumber);
        cue.positionMs = entry.timeMs;
        cue.isLoop = entry.isLoop;
        cue.loopEndMs = entry.loopEndMs;
        return &cue;
    };
    try {
        for (const AnlzFile *file : {&ext, &dat}) {
            for (const AnlzRawSection &section : file->sections) {
                if (section.fourcc != PcobFourcc && (section.fourcc != Pco2Fourcc || file != &ext)) {
                    continue;
                }
                (void)entriesAt(section);
                if (readU32BE(section.rawBytes, 12) != CueListTypeHot) {
                    continue;
                }
                if (section.fourcc == PcobFourcc) {
                    for (const LegacyCueEntry &entry : AnlzLegacyCueCodec::decodeCues(section.rawBytes)) {
                        note(&PadInLists::older, &PadInLists::olderLoop, entry);
                    }
                    continue;
                }
                for (const RawHotCueEntry &entry : AnlzCueCodec::decodeHotCues(section.rawBytes, CueListTypeHot)) {
                    if (domain::CuePoint *cue = note(&PadInLists::newer, &PadInLists::newerLoop, entry)) {
                        cue->comment = commentOf(entry);
                        cue->color = colourOf(entry);
                    }
                }
            }
        }
    } catch (const std::exception &) {
        return std::nullopt;
    }
    return pads;
}

bool RekordboxCueWriter::writeHotCuePad(const std::string &analyzePath, int pad, const std::optional<domain::CuePoint> &cue,
                                        bool moves, const domain::CueLabel &label, const BeforeWrite &beforeWrite)
{
    if (pad < 1 || pad > 8
        || (cue ? cue->isLoop || cue->kind != domain::CuePoint::Kind::Hot || cue->hotCueNumber != pad || noPlaceFor(*cue)
                : moves)) {
        throw std::invalid_argument("writeHotCuePad: not a hot cue on pads 1 to 8");
    }
    const std::string extPath = extAnlzPath(m_pioneerRoot, analyzePath);
    const std::string datPath = datAnlzPath(m_pioneerRoot, analyzePath);
    AnlzFile ext = AnlzFile::readRaw(extPath);
    std::optional<AnlzFile> dat = AnlzFile::readRaw(datPath);
    const std::string extBefore = ext.toBytes();
    const std::string datBefore = dat->toBytes();
    const auto editIn = [&](AnlzFile &file, uint32_t fourcc) {
        return editPad(file, fourcc, pad, [&](const std::string &stored, std::size_t index) {
            return cue ? padEntry(fourcc, *cue, moves ? stored : std::string(), index, label) : std::string();
        });
    };
    const std::size_t inNewer = editIn(ext, Pco2Fourcc);
    const std::size_t inOlder = editIn(ext, PcobFourcc) + editIn(*dat, PcobFourcc);
    if (inNewer > 1 || inOlder > 1) {
        throw std::runtime_error("hot cue " + std::to_string(pad) + " is in a cue list of " + extPath + " or " + datPath
                                 + " more than once");
    }
    if (cue && inNewer == 0) {
        addPad(ext, Pco2Fourcc, *cue);
    }
    if (cue && inOlder == 0) {
        addPad(pad <= 3 ? *dat : ext, PcobFourcc, *cue);
    }
    if (dat->toBytes() == datBefore) {
        dat.reset();
    }
    return writeCueFiles(extPath, ext, extBefore, Rewrite::OnlyIfChanged, datPath, dat, datBefore, beforeWrite);
}

bool RekordboxCueWriter::labelHotCuePad(const std::string &analyzePath, int pad, const domain::CueLabel &label,
                                        const BeforeWrite &beforeWrite)
{
    if (pad < 1 || pad > 8) {
        throw std::invalid_argument("labelHotCuePad: not a hot cue on pads 1 to 8");
    }
    const std::string extPath = extAnlzPath(m_pioneerRoot, analyzePath);
    const std::string datPath = datAnlzPath(m_pioneerRoot, analyzePath);
    AnlzFile ext = AnlzFile::readRaw(extPath);
    AnlzFile dat = AnlzFile::readRaw(datPath);
    const std::string extBefore = ext.toBytes();
    const std::size_t inNewer = editPad(ext, Pco2Fourcc, pad, [&](const std::string &stored, std::size_t) {
        refuseLoopEntry(Pco2Fourcc, stored);
        return labelled(stored, label);
    });
    // Read as writeHotCuePad() reads them, for one that is damaged or has
    // the pad twice, and left as they are.
    const auto asItIs = [](const std::string &stored, std::size_t) { return stored; };
    const std::size_t inOlder = editPad(ext, PcobFourcc, pad, asItIs) + editPad(dat, PcobFourcc, pad, asItIs);
    if (inNewer != 1 || inOlder > 1) {
        throw std::runtime_error("hot cue " + std::to_string(pad) + " is not once in the cue lists of " + extPath + " and "
                                 + datPath);
    }
    return writeCueFiles(extPath, ext, extBefore, Rewrite::OnlyIfChanged, datPath, std::optional<AnlzFile>(), std::string(),
                         beforeWrite);
}

namespace
{

bool isLoopEntryAt(const AnlzRawSection &section, const EntryAt &entry)
{
    return section.rawBytes.at(entry.at + (section.fourcc == PcobFourcc ? 28 : 16)) == 2;
}

// The hot list entries of one generation, of the files given, on `pad`.
struct PadEntries
{
    std::size_t hot = 0;
    std::size_t loops = 0;
};
PadEntries padEntriesOf(std::initializer_list<AnlzFile *> files, uint32_t fourcc, int pad)
{
    PadEntries out;
    for (AnlzFile *file : files) {
        for (const AnlzRawSection &section : file->sections) {
            if (section.fourcc != fourcc) {
                continue;
            }
            // Read when it is another list too: a damaged one stops the write.
            const std::vector<EntryAt> entries = entriesAt(section);
            if (readU32BE(section.rawBytes, 12) != CueListTypeHot) {
                continue;
            }
            for (const EntryAt &entry : entries) {
                if (entry.pad == static_cast<uint32_t>(pad)) {
                    ++(isLoopEntryAt(section, entry) ? out.loops : out.hot);
                }
            }
        }
    }
    return out;
}

// Takes the entry of `file`'s hot lists of one generation on `pad` that is a
// loop, or that is not: its bytes, or nothing where there is none.
std::optional<std::string> takeEntry(AnlzFile &file, uint32_t fourcc, int pad, bool loop)
{
    for (AnlzRawSection &section : file.sections) {
        if (section.fourcc != fourcc || readU32BE(section.rawBytes, 12) != CueListTypeHot) {
            continue;
        }
        for (const EntryAt &entry : entriesAt(section)) {
            if (entry.pad == static_cast<uint32_t>(pad) && isLoopEntryAt(section, entry) == loop) {
                std::string bytes = section.rawBytes.substr(entry.at, entry.length);
                putEntry(section, entry.at, entry.length, std::string());
                return bytes;
            }
        }
    }
    return std::nullopt;
}

}  // namespace

bool RekordboxCueWriter::splitHotCuePad(const std::string &analyzePath, int pad, PadSplit split, int toPad,
                                        const BeforeWrite &beforeWrite)
{
    if (pad < 1 || pad > 8 || (split == PadSplit::MoveLoop && (toPad < 1 || toPad > 8 || toPad == pad))) {
        throw std::invalid_argument("splitHotCuePad: not a pad 1 to 8, or not another one to move the loop to");
    }
    const std::string extPath = extAnlzPath(m_pioneerRoot, analyzePath);
    const std::string datPath = datAnlzPath(m_pioneerRoot, analyzePath);
    AnlzFile ext = AnlzFile::readRaw(extPath);
    std::optional<AnlzFile> dat = AnlzFile::readRaw(datPath);
    const std::string extBefore = ext.toBytes();
    const std::string datBefore = dat->toBytes();

    // Everything is looked at before anything changes: a list with two hot
    // cues or two loops on the pad, one generation with only one of the two,
    // or a pad to move to that is not free, and nothing is written.
    const PadEntries newer = padEntriesOf({&ext}, Pco2Fourcc, pad);
    const PadEntries older = padEntriesOf({&ext, &*dat}, PcobFourcc, pad);
    const std::string where = " in the cue lists of " + extPath + " and " + datPath;
    // DeviceLibrary and OneLibrary can name one analysis file: the second
    // finds it split already, as asked, and leaves it as it is.
    const auto splitAsAsked = [&] {
        const PadEntries newerThere = toPad ? padEntriesOf({&ext}, Pco2Fourcc, toPad) : PadEntries{};
        const PadEntries olderThere = toPad ? padEntriesOf({&ext, &*dat}, PcobFourcc, toPad) : PadEntries{};
        const auto keeps = [&](const PadEntries &here, const PadEntries &there) {
            switch (split) {
            case PadSplit::KeepHot:
                return here.loops == 0 && here.hot <= 1;
            case PadSplit::KeepLoop:
                return here.hot == 0 && here.loops <= 1;
            case PadSplit::MoveLoop:
                return here.loops == 0 && here.hot <= 1 && there.hot == 0 && there.loops == here.hot;
            }
            return false;
        };
        const std::size_t kept = split == PadSplit::KeepLoop ? newer.loops + older.loops : newer.hot + older.hot;
        return kept > 0 && keeps(newer, newerThere) && keeps(older, olderThere);
    };
    if (splitAsAsked()) {
        return false;
    }
    for (const PadEntries &lists : {newer, older}) {
        if (lists.hot > 1 || lists.loops > 1 || lists.hot != lists.loops) {
            throw std::runtime_error("hot cue " + std::to_string(pad) + " is not one hot cue and one loop" + where);
        }
    }
    if (newer.hot == 0 && older.hot == 0) {
        throw std::runtime_error("hot cue " + std::to_string(pad) + " holds no hot cue and loop" + where);
    }
    if (split == PadSplit::MoveLoop) {
        const PadEntries newerThere = padEntriesOf({&ext}, Pco2Fourcc, toPad);
        const PadEntries olderThere = padEntriesOf({&ext, &*dat}, PcobFourcc, toPad);
        if (newerThere.hot + newerThere.loops + olderThere.hot + olderThere.loops != 0) {
            throw std::runtime_error("hot cue " + std::to_string(toPad) + " is not free" + where);
        }
    }

    if (split != PadSplit::MoveLoop) {
        // The one that goes, in each list that has it.
        const bool loop = split == PadSplit::KeepHot;
        (void)takeEntry(ext, Pco2Fourcc, pad, loop);
        if (!takeEntry(ext, PcobFourcc, pad, loop)) {
            (void)takeEntry(*dat, PcobFourcc, pad, loop);
        }
    } else {
        // Newer players' list: the entry stays where it is, on the other pad.
        for (AnlzRawSection &section : ext.sections) {
            if (section.fourcc != Pco2Fourcc || readU32BE(section.rawBytes, 12) != CueListTypeHot) {
                continue;
            }
            for (const EntryAt &entry : entriesAt(section)) {
                if (entry.pad == static_cast<uint32_t>(pad) && isLoopEntryAt(section, entry)) {
                    writeU32BE(section.rawBytes, entry.at + 12, static_cast<uint32_t>(toPad));
                }
            }
        }
        // Older players': its bytes, on the other pad, where rekordbox keeps
        // that pad: 1 to 3 in the .DAT, 4 to 8 in the .EXT, in the list's
        // order. The memory list is not touched, nor its end marker.
        std::optional<std::string> loop = takeEntry(ext, PcobFourcc, pad, true);
        if (!loop) {
            loop = takeEntry(*dat, PcobFourcc, pad, true);
        }
        if (loop) {
            writeU32BE(*loop, 12, static_cast<uint32_t>(toPad));
            addEntry(toPad <= 3 ? *dat : ext, PcobFourcc, static_cast<uint32_t>(toPad),
                     [&](std::size_t) { return *loop; });
        }
    }
    if (dat->toBytes() == datBefore) {
        dat.reset();
    }
    return writeCueFiles(extPath, ext, extBefore, Rewrite::OnlyIfChanged, datPath, dat, datBefore, beforeWrite);
}

bool RekordboxCueWriter::writeCuesToAnalysisFile(const std::string &analyzePath,
                                                 const std::vector<domain::CuePoint> &requested, Rewrite rewrite,
                                                 const BeforeWrite &beforeWrite, const std::vector<MovedCue> &moved)
{
    const std::vector<domain::CuePoint> cues = writableCues(requested);
    std::string extPath = extAnlzPath(m_pioneerRoot, analyzePath);

    auto file = AnlzFile::readRaw(extPath);
    const std::string extBefore = file.toBytes();

    auto existing = [&](uint32_t listType) {
        std::vector<RawHotCueEntry> entries;
        for (const auto &section : file.sections) {
            if (isCueListSection(section, listType)) {
                try {
                    entries = AnlzCueCodec::decodeHotCues(section.rawBytes, listType);
                } catch (const std::exception &) {
                    // A damaged list on the stick: the rewrite below
                    // replaces the section, which is how such damage gets
                    // repaired. The entries that can be read are carried
                    // over, so their cues keep their names and colours.
                    entries = AnlzCueCodec::readableHotCues(section.rawBytes, listType);
                }
                break;
            }
        }
        return entries;
    };
    std::vector<RawHotCueEntry> existingHot = existing(CueListTypeHot);
    std::vector<RawHotCueEntry> existingMemory = existing(CueListTypeMemory);
    std::vector<RawHotCueEntry> hotEntries;
    std::vector<RawHotCueEntry> memoryEntries;
    // Where each cue of `cues` was: the entry it keeps, as the file has it.
    std::vector<std::optional<RawHotCueEntry>> was(cues.size());
    for (const bool hot : {true, false}) {
        std::vector<std::size_t> ofList;
        std::vector<RawHotCueEntry> wanted;
        for (std::size_t i = 0; i < cues.size(); ++i) {
            const domain::CuePoint &cue = cues[i];
            if ((cue.kind == domain::CuePoint::Kind::Hot) != hot) {
                continue;
            }
            RawHotCueEntry entry;
            entry.hotCueNumber = hot ? static_cast<uint32_t>(cue.hotCueNumber) : 0;  // memory cues carry no slot
            entry.timeMs = storedMs(cue.positionMs);
            entry.color = parseColor(cue.color);
            entry.isLoop = cue.isLoop;
            entry.loopEndMs = cue.isLoop ? storedMs(cue.loopEndMs) : 0;
            ofList.push_back(i);
            wanted.push_back(std::move(entry));
        }
        const std::vector<RawHotCueEntry> &have = hot ? existingHot : existingMemory;
        const auto kept = entriesKept(cues, ofList, wanted, have, hot, moved);
        for (std::size_t k = 0; k < wanted.size(); ++k) {
            const domain::CuePoint &cue = cues[ofList[k]];
            RawHotCueEntry entry = wanted[k];
            if (kept[k]) {
                was[ofList[k]] = have[*kept[k]];
                entry = movedTo(have[*kept[k]], wanted[k].timeMs, wanted[k].loopEndMs);
                if (wanted[k].color) {
                    entry = withColour(std::move(entry), cue.color);
                }
                if ((m_givesLostNamesBack || m_namesNewCues) && isBareSeabassEntry(entry.rawBytes)) {
                    if (colourOf(entry).empty()) {
                        entry = withColour(std::move(entry), cue.color);
                    }
                    if (!cue.comment.empty()) {
                        entry = withComment(std::move(entry), cue.comment);
                    }
                } else if (m_keepsTypedNames) {
                    domain::CuePoint had = cue;
                    had.comment = commentOf(entry);
                    const std::string name = domain::keptCueName(had, cue);
                    if (!hasComment(entry, name)) {
                        entry = withComment(std::move(entry), name);
                    }
                }
            }
            if (m_writesCueNames || (m_namesNewCues && !kept[k])) {
                if (!hasComment(entry, cue.comment)) {
                    entry = withComment(std::move(entry), cue.comment);
                }
                entry = withColour(std::move(entry), cue.color);
            }
            (hot ? hotEntries : memoryEntries).push_back(std::move(entry));
        }
    }

    writeCueList(file, CueListTypeHot, hotEntries);
    writeCueList(file, CueListTypeMemory, memoryEntries);

    // The legacy lists, from the same cues, so the three never disagree.
    // Built from `cues` rather than from the PCO2 entries above, because
    // those may carry raw PCO2 bytes that must never reach a PCOB.
    auto legacyOf = [&](bool wantHot, uint32_t lowSlot, uint32_t highSlot, std::vector<LegacyCueEntry> have) {
        return legacyCueList(cues, was, wantHot, lowSlot, highSlot, std::move(have));
    };

    // Hot cues 4-8 and nothing else go in the .EXT file's own PCOB.
    writeLegacyCueList(file, CueListTypeHot,
                        legacyOf(true, 4, 8, existingLegacyCues(file, CueListTypeHot)), extPath);

    // Hot cues 1-3 and the memory cues go in the .DAT file's. A track
    // whose .DAT is missing keeps working: the .EXT is written all the
    // same, and a player that reads only .DAT had nothing to read for
    // this track in the first place.
    //
    // Both files are built before either is written, so a list the codec
    // refuses to encode stops the track with nothing on the stick
    // changed, instead of leaving an .EXT that disagrees with its .DAT.
    const std::string datPath = datAnlzPath(m_pioneerRoot, analyzePath);
    std::optional<AnlzFile> datFile;
    std::string datBefore;
    if (std::filesystem::exists(pathFromUtf8(datPath))) {
        datFile = AnlzFile::readRaw(datPath);
        datBefore = datFile->toBytes();
        auto legacySectionBytes = [&datFile]() {
            std::string joined;
            for (const auto &section : datFile->sections) {
                if (section.fourcc == PcobFourcc) {
                    joined += section.rawBytes;
                }
            }
            return joined;
        };
        const std::string before = legacySectionBytes();
        writeLegacyCueList(*datFile, CueListTypeHot,
                            legacyOf(true, 1, 3, existingLegacyCues(*datFile, CueListTypeHot)), datPath);
        writeLegacyCueList(*datFile, CueListTypeMemory,
                            legacyOf(false, 0, 0, existingLegacyCues(*datFile, CueListTypeMemory)),
                            datPath);
        // Only when something actually moved. Most saves change hot cues
        // in slots this file does not hold, and rewriting it anyway would
        // cost a durable write per track and put every .DAT on the stick
        // into the next incremental backup for nothing.
        if (legacySectionBytes() == before) {
            datFile.reset();
        }
    }
    return writeCueFiles(extPath, file, extBefore, rewrite, datPath, datFile, datBefore, beforeWrite);
}

namespace
{

// The .EXT, and the .DAT when `datFile` is set, written: true when any was.
bool writeCueFiles(const std::string &extPath, const AnlzFile &file, const std::string &extBefore,
                   RekordboxCueWriter::Rewrite rewrite, const std::string &datPath, const std::optional<AnlzFile> &datFile,
                   const std::string &datBefore, const RekordboxCueWriter::BeforeWrite &beforeWrite)
{
    // Each file is written and read back. The read-back is the
    // discipline the OneLibrary writer keeps with its m_verifyDb: what
    // is on disk now must be byte for byte what was meant, and every
    // legacy list in it must pass the codec's strict check. A file that
    // fails is put back as it was read, and so is the .EXT when it is
    // the .DAT that failed, so the two never disagree; then the track
    // fails with the file named. A write that fails outright is not
    // restored: writeRaw() leaves the old file in place when it throws,
    // and when its staleness check is what threw, the file on disk is
    // someone else's and not ours to put back. The .EXT already written
    // is ours, though, and goes back when the .DAT write throws.
    //
    // What this cannot see: the read comes through the page cache, so it
    // proves the bytes the kernel holds, not the bytes the medium does.
    //
    // When both files are written, the .EXT's directory is flushed by the
    // .DAT's write (they sit side by side): one fsync on the stick fewer
    // per track, and both files are on the medium before this returns,
    // as before. Until then a pull can lose the .EXT's rename and keep
    // the .DAT's; that is a track half written, which a pull between the
    // two writes always could leave, the other way round. Any way out
    // before the .DAT's write has returned flushes the directory itself.
    const std::string extAfter = file.toBytes();
    // OnlyIfChanged: each file is written only when its bytes change, so
    // a .DAT-only change leaves the 167 KB .EXT alone too.
    const bool writeExt = rewrite == RekordboxCueWriter::Rewrite::Always || extAfter != extBefore;
    if (!writeExt && !datFile) {
        return false;
    }
    if (beforeWrite) {
        std::vector<std::string> files;
        if (writeExt) {
            files.push_back(extPath);
        }
        if (datFile) {
            files.push_back(datPath);
        }
        beforeWrite(files);
    }
    std::optional<infrastructure::PendingDirectorySync> extDirectory;
    if (writeExt && datFile) {
        extDirectory.emplace(extPath);
        file.writeRawDirectoryLater(extPath);
    } else if (writeExt) {
        file.writeRaw(extPath);
    }
    if (writeExt) {
        if (auto problem = analysisFileReadBackProblem(extPath, extAfter)) {
            throw std::runtime_error(restoreAfterFailedReadBack({{extPath, extBefore}}, extPath, *problem));
        }
    }
    if (datFile) {
        const std::string datAfter = datFile->toBytes();
        try {
            datFile->writeRaw(datPath);
            if (extDirectory) {
                extDirectory->coveredBy(datPath);
            }
        } catch (const std::exception &e) {
            if (!writeExt) {
                throw;
            }
            // The .DAT is untouched (or someone else's); the .EXT is ours,
            // and put back so the two lists do not disagree.
            const bool restored = infrastructure::writeFileDurablyAtomic(extPath, extBefore);
            throw std::runtime_error(std::string(e.what()) + "; " + extPath
                                     + (restored ? " was put back as it was"
                                                 : " could NOT be put back and needs restoring from the backup"));
        }
        if (auto problem = analysisFileReadBackProblem(datPath, datAfter)) {
            std::vector<std::pair<std::string, std::string>> originals{{datPath, datBefore}};
            if (writeExt) {
                originals.push_back({extPath, extBefore});
            }
            throw std::runtime_error(restoreAfterFailedReadBack(originals, datPath, *problem));
        }
    }
    return true;
}

}  // namespace

void RekordboxCueWriter::setAfterWriteForTesting(std::function<void(const std::string &path)> hook)
{
    afterWriteHook() = std::move(hook);
}

}  // namespace seabass::infrastructure::rekordbox
