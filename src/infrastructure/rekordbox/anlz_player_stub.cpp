// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/rekordbox/anlz_player_stub.hpp"

#include <cmath>
#include <exception>

#include "domain/cue_tolerance.hpp"
#include "infrastructure/rekordbox/anlz_builder.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/anlz_legacy_cue_codec.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"

namespace seabass::infrastructure::rekordbox
{

namespace
{

constexpr std::uint32_t fourcc(const char (&tag)[5])
{
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(tag[0])) << 24)
           | (static_cast<std::uint32_t>(static_cast<unsigned char>(tag[1])) << 16)
           | (static_cast<std::uint32_t>(static_cast<unsigned char>(tag[2])) << 8)
           | static_cast<std::uint32_t>(static_cast<unsigned char>(tag[3]));
}

// The path a PPTH section holds, as UTF-16BE with its closing NUL, from
// its own header length on: the header is 16 bytes in every file seen,
// but it says so itself.
std::string pathBytesOf(const std::string &section)
{
    if (section.size() < 16) {
        return {};
    }
    const std::uint32_t header = readU32BE(section, 4);
    const std::uint32_t length = readU32BE(section, 12);
    if (header < 16 || header > section.size() || length > section.size() - header) {
        return {};
    }
    return section.substr(header, length);
}

}  // namespace

PlayerAnlzStub playerAnlzStubFor(const std::string &datBytes, const std::string &trackPath)
{
    PlayerAnlzStub result;
    std::string ours;
    try {
        ours = pathBytesOf(anlzPathSection(trackPath));
    } catch (const std::exception &) {
        return result;
    }
    AnlzFile file;
    try {
        file = AnlzFile::fromBytes(datBytes, "a player's analysis file");
    } catch (const std::exception &) {
        return result;
    }
    bool named = false;
    std::vector<const AnlzRawSection *> lists;
    for (const AnlzRawSection &section : file.sections) {
        if (section.fourcc == fourcc("PPTH")) {
            if (named || ours.empty() || pathBytesOf(section.rawBytes) != ours) {
                return result;
            }
            named = true;
        } else if (section.fourcc == fourcc("PCOB")) {
            lists.push_back(&section);
        } else if (section.fourcc != fourcc("PVBR") && section.fourcc != fourcc("PQTZ") && section.fourcc != fourcc("PWAV")
                   && section.fourcc != fourcc("PWV2")) {
            return result;
        }
    }
    if (!named) {
        return result;
    }
    try {
        for (const AnlzRawSection *list : lists) {
            for (const LegacyCueEntry &entry : AnlzLegacyCueCodec::decodeCues(list->rawBytes)) {
                domain::CuePoint cue;
                cue.kind = entry.hotCueNumber > 0 ? domain::CuePoint::Kind::Hot : domain::CuePoint::Kind::Memory;
                cue.hotCueNumber = static_cast<int>(entry.hotCueNumber);
                cue.positionMs = entry.timeMs;
                cue.isLoop = entry.isLoop;
                cue.loopEndMs = entry.loopEndMs;
                result.cues.push_back(cue);
            }
        }
    } catch (const std::exception &) {
        result.kind = PlayerAnlzStub::Kind::StubCuesUnreadable;
        result.cues.clear();
        return result;
    }
    result.kind = PlayerAnlzStub::Kind::Stub;
    return result;
}

bool cuesClash(const std::vector<domain::CuePoint> &ours, const std::vector<domain::CuePoint> &theirs)
{
    for (const domain::CuePoint &a : ours) {
        for (const domain::CuePoint &b : theirs) {
            if (a.kind == domain::CuePoint::Kind::Hot && b.kind == domain::CuePoint::Kind::Hot && a.hotCueNumber == b.hotCueNumber) {
                return true;
            }
            if (std::abs(a.positionMs - b.positionMs) < domain::CueFallbackToleranceMs) {
                return true;
            }
        }
    }
    return false;
}

}  // namespace seabass::infrastructure::rekordbox
