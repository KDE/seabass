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

// UTF-16BE units as UTF-8, a closing NUL left off. Nothing for a lone
// surrogate: written as UTF-8 it is no path pathFromUtf8() takes.
std::optional<std::string> utf8OfUtf16BigEndian(const std::string &bytes)
{
    std::string out;
    for (std::size_t i = 0; i + 1 < bytes.size(); i += 2) {
        char32_t c = (static_cast<unsigned char>(bytes[i]) << 8) | static_cast<unsigned char>(bytes[i + 1]);
        if (c >= 0xDC00 && c < 0xE000) {
            return std::nullopt;
        }
        if (c >= 0xD800 && c < 0xDC00) {
            if (i + 3 >= bytes.size()) {
                return std::nullopt;
            }
            const char32_t low = (static_cast<unsigned char>(bytes[i + 2]) << 8) | static_cast<unsigned char>(bytes[i + 3]);
            if (low < 0xDC00 || low >= 0xE000) {
                return std::nullopt;
            }
            c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
            i += 2;
        }
        if (c == 0) {
            break;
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

// A path a PPTH may name for a file below the stick's root: "/" and one
// name at least, no ".." step, no second slash to start it (on Windows
// "//server/x" goes out to the network) and no ":" (a drive or a stream).
bool plainStickPath(const std::string &path)
{
    if (path.size() < 2 || path[0] != '/' || path[1] == '/' || path[1] == '\\' || path.find(':') != std::string::npos) {
        return false;
    }
    std::size_t start = 1;
    while (start <= path.size()) {
        std::size_t end = path.find_first_of("/\\", start);
        if (end == std::string::npos) {
            end = path.size();
        }
        if (path.compare(start, end - start, "..") == 0 && end - start == 2) {
            return false;
        }
        start = end + 1;
    }
    return true;
}

// Whether a PQTZ section holds beats: empty in a player's file until a
// grid is set on the player, full in rekordbox's own .DAT. Unreadable
// counts as beats: not known to be empty.
bool holdsBeats(const std::string &section)
{
    return section.size() < 24 || readU32BE(section, 20) != 0;
}

}  // namespace

PlayerDat playerDatOf(const std::string &datBytes)
{
    PlayerDat result;
    AnlzFile file;
    try {
        file = AnlzFile::fromBytes(datBytes, "an analysis file");
    } catch (const std::exception &) {
        return result;
    }
    std::optional<std::string> path;
    bool named = false;
    bool kept = false;
    for (const AnlzRawSection &section : file.sections) {
        if (section.fourcc == fourcc("PPTH") && !named) {
            named = true;
            path = utf8OfUtf16BigEndian(pathBytesOf(section.rawBytes));
        } else if (section.fourcc == fourcc("PQTZ")) {
            kept = kept || holdsBeats(section.rawBytes);
        } else if (section.fourcc == fourcc("PCOB") && !kept) {
            try {
                kept = !AnlzLegacyCueCodec::decodeCues(section.rawBytes).empty();
            } catch (const std::exception &) {
                kept = true;
            }
        }
    }
    if (!kept) {
        return result;
    }
    if (!path || !plainStickPath(*path)) {
        result.kind = PlayerDat::Kind::CannotTell;
        return result;
    }
    result.kind = PlayerDat::Kind::ForTrack;
    result.trackPath = *path;
    return result;
}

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
    bool gridded = false;
    std::vector<const AnlzRawSection *> lists;
    for (const AnlzRawSection &section : file.sections) {
        if (section.fourcc == fourcc("PPTH")) {
            if (named || ours.empty() || pathBytesOf(section.rawBytes) != ours) {
                return result;
            }
            named = true;
        } else if (section.fourcc == fourcc("PCOB")) {
            lists.push_back(&section);
        } else if (section.fourcc == fourcc("PQTZ")) {
            // Empty in a player's file. rekordbox's own .DAT has the same
            // sections with its beats here, and a grid set on a player is
            // kept there too: neither is written over.
            gridded = gridded || holdsBeats(section.rawBytes);
        } else if (section.fourcc != fourcc("PVBR") && section.fourcc != fourcc("PWAV") && section.fourcc != fourcc("PWV2")) {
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
        result.kind = gridded ? PlayerAnlzStub::Kind::KeptWithGrid : PlayerAnlzStub::Kind::StubCuesUnreadable;
        result.cues.clear();
        return result;
    }
    if (gridded) {
        // A grid of its own and no cues: another file of this track,
        // rekordbox's, which nothing here writes over. With cues: the
        // DJ's, kept as for a clash.
        result.kind = result.cues.empty() ? PlayerAnlzStub::Kind::NotTheTrack : PlayerAnlzStub::Kind::KeptWithGrid;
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
