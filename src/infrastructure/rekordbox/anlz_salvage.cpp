// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/rekordbox/anlz_salvage.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <exception>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "domain/cue_tolerance.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_legacy_cue_codec.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"
#include "infrastructure/rekordbox/cue_list_check.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"

namespace seabass::infrastructure::rekordbox
{

namespace
{

constexpr std::uint32_t Pmai = 0x504d4149;
constexpr std::uint32_t Ppth = 0x50505448;
constexpr std::uint32_t Pcob = 0x50434f42;
constexpr std::uint32_t Pco2 = 0x50434f32;
// rekordbox's file header, where the damaged file's own does not say.
constexpr std::size_t UsualHeader = 28;
constexpr std::size_t SectionStart = 12;

// The section that starts at `at`, if one can: a name as rekordbox gives
// them ("P" and three capitals or digits) and lengths that fit.
std::optional<AnlzRawSection> sectionAt(const std::string &bytes, std::size_t at)
{
    if (at > bytes.size() || bytes.size() - at < SectionStart || bytes[at] != 'P') {
        return std::nullopt;
    }
    for (std::size_t i = 1; i < 4; ++i) {
        const char c = bytes[at + i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
            return std::nullopt;
        }
    }
    const std::uint32_t lenHeader = readU32BE(bytes, at + 4);
    const std::uint32_t lenTag = readU32BE(bytes, at + 8);
    if (lenHeader < SectionStart || lenHeader > lenTag || lenTag > bytes.size() - at) {
        return std::nullopt;
    }
    return AnlzRawSection{readU32BE(bytes, at), bytes.substr(at, lenTag)};
}

// Hot or memory: the field both kinds of cue list have after the lengths.
std::uint32_t listTypeOf(const AnlzRawSection &section)
{
    return section.rawBytes.size() >= 16 ? readU32BE(section.rawBytes, 12) : 0xFFFFFFFFu;
}

bool cueListIsWhole(const AnlzRawSection &section)
{
    const std::string &bytes = section.rawBytes;
    const std::uint32_t type = listTypeOf(section);
    if (type != CueListTypeHot && type != CueListTypeMemory) {
        return false;
    }
    try {
        if (section.fourcc == Pcob) {
            // The list an older Seabass or a player left with a wrong
            // header or links (#33) holds all its cues.
            if (type == CueListTypeMemory && auditLegacyMemoryList(bytes).repairable()) {
                return true;
            }
            AnlzLegacyCueCodec::checkSection(bytes);
            return true;
        }
        // decodeHotCues() answers a list it cannot make out with an empty
        // one: the count and the length are held against what it read.
        constexpr std::size_t ListHeader = 20;
        if (bytes.size() < ListHeader
            || AnlzCueCodec::decodeHotCues(bytes, type).size() != readU16BE(bytes, 16)) {
            return false;
        }
        std::size_t end = ListHeader;
        for (std::uint16_t i = 0; i < readU16BE(bytes, 16); ++i) {
            end += readU32BE(bytes, end + 8);
        }
        return end == bytes.size();
    } catch (const std::exception &) {
        return false;
    }
}

using domain::CuePoint;

// A mended pair, for the cue reader.
class PairInMemory : public AnlzByteSource
{
public:
    PairInMemory(std::string dat, std::optional<std::string> ext) : m_dat(std::move(dat)), m_ext(std::move(ext)) {}
    std::optional<std::string> read(const std::string &relativePath, bool *) override
    {
        return relativePath.ends_with(".EXT") ? m_ext : std::optional(m_dat);
    }

private:
    std::string m_dat;
    std::optional<std::string> m_ext;
};

bool isLowPad(const CuePoint &cue)
{
    return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber >= 1 && cue.hotCueNumber <= 3;
}

bool isHighPad(const CuePoint &cue)
{
    return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber >= 4 && cue.hotCueNumber <= 8;
}

bool isLost(const MendedTrackAnlz &set, const CuePoint &cue)
{
    return cue.kind == CuePoint::Kind::Memory ? set.memoryLost
        : isLowPad(cue)                       ? set.lowPadsLost
                                              : isHighPad(cue) && set.highPadsLost;
}

}  // namespace

bool isUsualAnalysisPath(const std::string &datPath)
{
    std::string path = datPath;
    std::transform(path.begin(), path.end(), path.begin(), [](unsigned char c) { return std::tolower(c); });
    return path.starts_with("/pioneer/usbanlz/") && path.ends_with(".dat") && path.find("/../") == std::string::npos
        && path.find('\\') == std::string::npos;
}

FoundAnlz foundAnlz(std::string bytes)
{
    try {
        AnlzFile file = AnlzFile::fromBytes(bytes, "an analysis file");
        if (cueListsAreWhole(file)) {
            return {std::move(file), std::nullopt};
        }
    } catch (const std::exception &) {
        // Damaged.
    }
    return {std::nullopt, std::move(bytes)};
}

MendedTrackAnlz mendTrackAnlzFiles(const FoundAnlz &dat, const FoundAnlz &ext, const FoundAnlz &twoEx,
                                   const std::string &builtDat, const std::string &builtExt,
                                   const std::string &builtTwoEx)
{
    MendedTrackAnlz set;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> datLost;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> extLost;
    const auto mend = [](const FoundAnlz &found, const std::string &built, bool makeMissing, bool &made,
                         std::vector<std::pair<std::uint32_t, std::uint32_t>> *lost) -> std::optional<AnlzFile> {
        if (found.sound || (!found.damaged && !makeMissing)) {
            return found.sound;
        }
        made = true;
        SalvagedAnlz salvaged =
            salvageAnlz(found.damaged.value_or(std::string()), AnlzFile::fromBytes(built, "the new analysis file"));
        if (lost) {
            *lost = std::move(salvaged.listsLost);
        }
        return std::move(salvaged.file);
    };
    set.files.dat = mend(dat, builtDat, true, set.datMade, &datLost);
    set.files.ext = mend(ext, builtExt, set.datMade, set.extMade, &extLost);
    set.files.twoEx = mend(twoEx, builtTwoEx, set.datMade, set.twoExMade, nullptr);

    const auto lostIn = [](const auto &lists, std::uint32_t fourcc, std::uint32_t type) {
        return std::find(lists.begin(), lists.end(), std::pair(fourcc, type)) != lists.end();
    };
    set.listsToFill = !datLost.empty() || !extLost.empty();
    // The .EXT's newer lists hold every cue; the older ones pads 1 to 3 and
    // the memory cues in the .DAT, pads 4 to 8 in the .EXT. A cue is lost
    // only where neither speaks for it. Without an .EXT there is only the
    // .DAT's word.
    const bool noNewerHot = !set.files.ext || lostIn(extLost, Pco2, CueListTypeHot);
    const bool noNewerMemory = !set.files.ext || lostIn(extLost, Pco2, CueListTypeMemory);
    set.lowPadsLost = noNewerHot && lostIn(datLost, Pcob, CueListTypeHot);
    set.memoryLost = noNewerMemory && lostIn(datLost, Pcob, CueListTypeMemory);
    set.highPadsLost = noNewerHot && lostIn(extLost, Pcob, CueListTypeHot);
    if (set.listsToFill) {
        PairInMemory pair(set.files.dat->toBytes(),
                          set.files.ext ? std::optional(set.files.ext->toBytes()) : std::nullopt);
        set.cues = readAnalysisFileCues(pair, "/PIONEER/USBANLZ/P000/00000000/ANLZ0000.DAT")
                       .value_or(std::vector<CuePoint>{});
    }
    return set;
}

namespace
{

// As rekordbox lists them: the pads, then the memory cues by their place.
void inOrder(std::vector<CuePoint> &cues)
{
    std::stable_sort(cues.begin(), cues.end(), [](const CuePoint &a, const CuePoint &b) {
        const auto rank = [](const CuePoint &cue) {
            return cue.kind == CuePoint::Kind::Hot ? std::tuple(0, cue.hotCueNumber, 0.0) : std::tuple(1, 0, cue.positionMs);
        };
        return rank(a) < rank(b);
    });
}

RescuedCues rescue(const MendedTrackAnlz &set, const std::vector<std::vector<CuePoint>> &rekordbox,
                       const std::vector<CuePoint> &engine)
{
    RescuedCues rescued;
    rescued.cues = set.cues;
    const auto sameCue = [](const CuePoint &a, const CuePoint &b) {
        return a.kind == b.kind && a.isLoop == b.isLoop
            && (a.kind == CuePoint::Kind::Memory || a.hotCueNumber == b.hotCueNumber)
            && std::abs(a.positionMs - b.positionMs) < domain::CueFallbackToleranceMs;
    };
    std::vector<std::vector<CuePoint>> all = rekordbox;
    all.push_back(engine);
    for (CuePoint &cue : rescued.cues) {
        for (const auto &source : all) {
            const auto named = std::find_if(source.begin(), source.end(), [&](const CuePoint &other) {
                return cue.comment.empty() && !other.comment.empty() && sameCue(cue, other);
            });
            if (named != source.end()) {
                cue.comment = named->comment;
                cue.color = named->color.empty() ? cue.color : named->color;
                break;
            }
        }
    }
    if (!set.cuesLost()) {
        return rescued;
    }
    const auto take = [&](const CuePoint &cue) {
        const bool padTaken = cue.kind == CuePoint::Kind::Hot
            && std::any_of(rescued.cues.begin(), rescued.cues.end(), [&](const CuePoint &own) {
                   return own.kind == CuePoint::Kind::Hot && own.hotCueNumber == cue.hotCueNumber;
               });
        if (isLost(set, cue) && !padTaken) {
            rescued.cues.push_back(cue);
        }
    };
    if (!rekordbox.empty()) {
        // One that has cues to give before one that has none.
        const auto gives = std::find_if(rekordbox.begin(), rekordbox.end(), [&](const auto &source) {
            return std::any_of(source.begin(), source.end(), [&](const CuePoint &cue) { return isLost(set, cue); });
        });
        if (gives != rekordbox.end()) {
            std::for_each(gives->begin(), gives->end(), take);
            return rescued;
        }
    }
    // Engine keeps its loops on pads of their own: a hot cue goes first.
    for (const bool loops : {false, true}) {
        for (const CuePoint &cue : engine) {
            if (cue.kind == CuePoint::Kind::Hot && cue.isLoop == loops) {
                take(cue);
            }
        }
    }
    rescued.mayBeMissing = rekordbox.empty() || rescued.cues.size() > set.cues.size();
    return rescued;
}

}  // namespace

RescuedCues rescueCues(const MendedTrackAnlz &set, const std::vector<std::vector<CuePoint>> &rekordbox,
                       const std::vector<CuePoint> &engine)
{
    RescuedCues rescued = rescue(set, rekordbox, engine);
    inOrder(rescued.cues);
    return rescued;
}

bool cueListsAreWhole(const AnlzFile &file)
{
    return std::all_of(file.sections.begin(), file.sections.end(), [](const AnlzRawSection &section) {
        return !isCueListSection(section.fourcc) || cueListIsWhole(section);
    });
}

SalvagedAnlz salvageAnlz(const std::string &damaged, const AnlzFile &built)
{
    std::size_t at = UsualHeader;
    if (damaged.size() >= SectionStart && readU32BE(damaged, 0) == Pmai) {
        const std::size_t own = readU32BE(damaged, 4);
        if (sectionAt(damaged, own)) {
            at = own;
        }
    }
    std::vector<AnlzRawSection> found;
    while (at < damaged.size()) {
        if (auto section = sectionAt(damaged, at)) {
            // A cue list that does not parse may have a wrong length: what
            // lies inside it is looked at too.
            if (!isCueListSection(section->fourcc) || cueListIsWhole(*section)) {
                at += section->rawBytes.size();
                found.push_back(std::move(*section));
                continue;
            }
        }
        at = damaged.find('P', at + 1);
        if (at == std::string::npos) {
            break;
        }
    }

    SalvagedAnlz salvaged;
    salvaged.file = built;
    std::erase_if(salvaged.file.sections,
                  [](const AnlzRawSection &section) { return isReplacedAnalysisSection(section.fourcc); });
    // Every cue list in its place in the new file, by kind and by hot or
    // memory; the first found, as a second would be a leftover.
    for (AnlzRawSection &section : salvaged.file.sections) {
        if (!isCueListSection(section.fourcc)) {
            continue;
        }
        const auto same = std::find_if(found.begin(), found.end(), [&](const AnlzRawSection &one) {
            return one.fourcc == section.fourcc && listTypeOf(one) == listTypeOf(section);
        });
        if (same == found.end()) {
            salvaged.cuesMayBeMissing = true;
            salvaged.listsLost.emplace_back(section.fourcc, listTypeOf(section));
        } else {
            section.rawBytes = same->rawBytes;
        }
    }
    // The old grid and waveforms, the phrases, and sections nobody knows.
    for (AnlzRawSection &section : found) {
        const bool there = std::any_of(salvaged.file.sections.begin(), salvaged.file.sections.end(),
                                       [&](const AnlzRawSection &one) { return one.fourcc == section.fourcc; });
        if (!there && section.fourcc != Ppth && !isCueListSection(section.fourcc)) {
            salvaged.file.sections.push_back(std::move(section));
        }
    }
    return salvaged;
}

}  // namespace seabass::infrastructure::rekordbox
