// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/rekordbox/anlz_cue_codec.hpp"

#include <algorithm>
#include <cstdio>
#include <stdexcept>

#include "infrastructure/rekordbox/big_endian.hpp"

namespace seabass::infrastructure::rekordbox
{

namespace
{

// See the confidence-level notes in anlz_cue_codec.hpp.
constexpr unsigned char Pad3Template[3] = {0x00, 0x03, 0xE8};
constexpr uint32_t NotALoopSentinel = 0xFFFFFFFFu;
constexpr unsigned char Pad7FirstByte = 0x01;

constexpr const char *EntryMagic = "PCP2";
constexpr size_t FixedEntrySize = 40;  // magic..loop_denominator, before len_comment
constexpr size_t ColourIdAt = 28;
constexpr size_t NoCommentEntrySize = FixedEntrySize + 4;  // + len_comment(=0)
constexpr size_t WithColorEntrySize = NoCommentEntrySize + 4;  // + color_code/r/g/b

// decodeHotCues(), or with `readableOnly` readableHotCues().
std::vector<RawHotCueEntry> entriesOf(const std::string &pco2SectionBytes, uint32_t listType, bool readableOnly)
{
    std::vector<RawHotCueEntry> result;
    if (pco2SectionBytes.size() < 20) {
        return result;
    }

    uint32_t type = readU32BE(pco2SectionBytes, 12);
    uint16_t numCues = readU16BE(pco2SectionBytes, 16);
    if (type != listType) {
        return result;
    }

    size_t offset = 20;
    for (uint16_t i = 0; i < numCues; ++i) {
        // NoCommentEntrySize (44), not FixedEntrySize (40): lenComment is
        // read from offset+40..+43, so the bounds check must cover through
        // that field, not stop one field short of it.
        // By subtraction: offset accumulates a file-supplied lenEntry
        // below, so `offset + 44` wraps where size_t is 32 bits and this
        // guard lets the reads underneath it run past the end -- where
        // they throw std::out_of_range from at(), not the runtime_error
        // this parser's callers are written around.
        if (offset > pco2SectionBytes.size() || pco2SectionBytes.size() - offset < NoCommentEntrySize) {
            if (readableOnly) {
                break;
            }
            throw std::runtime_error("PCO2 section truncated while decoding hot cue entries");
        }
        uint32_t lenEntry = readU32BE(pco2SectionBytes, offset + 8);
        // Refused, as the legacy codec beside this one refuses it: an
        // entry claiming no length at all leaves offset where it is, and
        // the same entry comes back num_cues times -- up to 65535 copies
        // of one hot cue -- instead of the file being called malformed.
        if (lenEntry < NoCommentEntrySize) {
            if (readableOnly) {
                break;
            }
            throw std::runtime_error("PCO2 cue entry declares a length smaller than one entry");
        }
        // Checked, as the legacy codec checks PCPT: carried over by its
        // slot and time, a damaged entry went back onto the stick (#259).
        if (pco2SectionBytes.compare(offset, 4, EntryMagic) != 0) {
            if (readableOnly) {
                offset += std::min<std::size_t>(lenEntry, pco2SectionBytes.size() - offset);
                continue;
            }
            throw std::runtime_error("PCO2 cue entry does not start with PCP2");
        }
        // Nor one whose comment runs past it: its name and colour are not
        // where it says.
        if (std::uint64_t{NoCommentEntrySize} + readU32BE(pco2SectionBytes, offset + 40) > lenEntry) {
            if (readableOnly) {
                offset += std::min<std::size_t>(lenEntry, pco2SectionBytes.size() - offset);
                continue;
            }
            throw std::runtime_error("PCO2 cue entry is shorter than its comment");
        }
        uint32_t hotCue = readU32BE(pco2SectionBytes, offset + 12);
        const unsigned char entryType = static_cast<unsigned char>(pco2SectionBytes[offset + 16]);
        uint32_t time = readU32BE(pco2SectionBytes, offset + 20);
        uint32_t loopTime = readU32BE(pco2SectionBytes, offset + 24);
        uint32_t lenComment = readU32BE(pco2SectionBytes, offset + 40);

        RawHotCueEntry entry;
        entry.hotCueNumber = hotCue;
        entry.timeMs = time;
        entry.isLoop = entryType == 2;  // cue_entry_type::loop, per the spec
        entry.loopEndMs = entry.isLoop ? loopTime : 0;
        // Widened before adding: both come out of the file, and size_t
        // is 32 bits on a 32-bit build, where the sum wraps and a check
        // written to stop that passes. Same shape as 768e7378's.
        if (lenEntry >= NoCommentEntrySize
            && static_cast<std::uint64_t>(offset) + lenEntry <= pco2SectionBytes.size()) {
            entry.rawBytes = pco2SectionBytes.substr(offset, lenEntry);
        }

        // Widened, and the companion guard cannot be relied on: lenEntry
        // and lenComment are both file-supplied and unsigned, so
        // (lenEntry - lenComment) wraps to a huge value whenever the
        // comment claims to be longer than the entry, and sails past
        // "> 44". The position itself is an offset plus a file-supplied
        // length, which is the same wrap the rest of this sweep is
        // about.
        const std::uint64_t colorPos =
            static_cast<std::uint64_t>(offset) + FixedEntrySize + 4 + lenComment;
        if (lenEntry > lenComment && (lenEntry - lenComment) > 44
            && colorPos + 4 <= pco2SectionBytes.size()) {
            const size_t at = static_cast<size_t>(colorPos);
            unsigned char r = static_cast<unsigned char>(pco2SectionBytes[at + 1]);
            unsigned char g = static_cast<unsigned char>(pco2SectionBytes[at + 2]);
            unsigned char b = static_cast<unsigned char>(pco2SectionBytes[at + 3]);
            entry.color = std::make_tuple(r, g, b);
        }

        // Within a hot-cues list, an entry with hot_cue==0 is a non-hot
        // marker (per the read-side kaitai classification) and excluded;
        // within a memory-cues list every entry legitimately has
        // hot_cue==0, so none are filtered out.
        if ((listType != CueListTypeHot || hotCue != 0) && (!readableOnly || !entry.rawBytes.empty())) {
            result.push_back(entry);
        }
        offset += lenEntry;
    }

    return result;
}

}  // namespace

std::vector<RawHotCueEntry> AnlzCueCodec::decodeHotCues(const std::string &pco2SectionBytes, uint32_t listType)
{
    return entriesOf(pco2SectionBytes, listType, false);
}

std::vector<RawHotCueEntry> AnlzCueCodec::readableHotCues(const std::string &pco2SectionBytes, uint32_t listType)
{
    return entriesOf(pco2SectionBytes, listType, true);
}

std::string anlzCommentBytes(const std::string &utf8)
{
    if (utf8.empty()) {
        return {};
    }
    std::string out;
    const auto unit = [&out](uint32_t u) {
        out.push_back(static_cast<char>((u >> 8) & 0xff));
        out.push_back(static_cast<char>(u & 0xff));
    };
    for (std::size_t i = 0; i < utf8.size();) {
        const auto c = static_cast<unsigned char>(utf8[i]);
        uint32_t code = 0xFFFD;
        std::size_t len = 1;
        if (c < 0x80) {
            code = c;
        } else if ((c & 0xE0) == 0xC0) {
            len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
        }
        if (len > 1) {
            if (i + len > utf8.size()) {
                len = utf8.size() - i;
            } else {
                code = c & (0x7F >> len);
                for (std::size_t k = 1; k < len; ++k) {
                    const auto cc = static_cast<unsigned char>(utf8[i + k]);
                    if ((cc & 0xC0) != 0x80) {
                        code = 0xFFFD;
                        len = k;
                        break;
                    }
                    code = (code << 6) | (cc & 0x3F);
                }
            }
        }
        i += len;
        if (code >= 0x10000 && code <= 0x10FFFF) {
            code -= 0x10000;
            unit(0xD800 + (code >> 10));
            unit(0xDC00 + (code & 0x3FF));
        } else {
            unit(code > 0x10FFFF ? 0xFFFD : code);
        }
    }
    unit(0);
    return out;
}

RawHotCueEntry withComment(RawHotCueEntry entry, const std::string &utf8)
{
    if (entry.rawBytes.empty()) {
        entry.comment = utf8;
        return entry;
    }
    const std::string &raw = entry.rawBytes;
    if (raw.size() < NoCommentEntrySize) {
        throw std::runtime_error("AnlzCueCodec: a cue entry too short to hold a comment");
    }
    const uint32_t oldLength = readU32BE(raw, FixedEntrySize);
    if (oldLength > raw.size() - NoCommentEntrySize) {
        throw std::runtime_error("AnlzCueCodec: a cue entry whose comment runs past its end");
    }
    const std::string comment = anlzCommentBytes(utf8);
    std::string out = raw.substr(0, FixedEntrySize);
    appendU32BE(out, static_cast<uint32_t>(comment.size()));
    out += comment;
    out += raw.substr(NoCommentEntrySize + oldLength);
    const uint32_t length = static_cast<uint32_t>(out.size());
    for (int i = 0; i < 4; ++i) {
        out[8 + static_cast<std::size_t>(i)] = static_cast<char>((length >> (24 - 8 * i)) & 0xff);
    }
    entry.rawBytes = std::move(out);
    entry.comment = utf8;
    return entry;
}

bool hasComment(const RawHotCueEntry &entry, const std::string &utf8)
{
    if (entry.rawBytes.empty()) {
        return entry.comment == utf8;
    }
    const std::string &raw = entry.rawBytes;
    if (raw.size() < NoCommentEntrySize) {
        return utf8.empty();
    }
    const uint32_t length = readU32BE(raw, FixedEntrySize);
    if (length > raw.size() - NoCommentEntrySize) {
        return false;
    }
    return raw.compare(NoCommentEntrySize, length, anlzCommentBytes(utf8)) == 0;
}

namespace
{

// Whether a stored loop that becomes `newLengthMs` long is still the
// length in beats its bytes say (loop_numerator and loop_denominator, at
// 36 and 38). One millisecond is both ends rounded. Beyond that, under a
// sixteenth of one of its beats: an end set by hand and put on its beat.
// Of a loop shorter than a beat, a sixteenth of the loop, as a few
// milliseconds are a lot of a 1/32. Measured on the longer of the two
// lengths, so that a loop put back is judged as it was when it moved.
bool sameLengthInBeats(const RawHotCueEntry &entry, std::int64_t newLengthMs)
{
    const std::int64_t lengthMs = static_cast<std::int64_t>(entry.loopEndMs) - entry.timeMs;
    const std::int64_t change = newLengthMs > lengthMs ? newLengthMs - lengthMs : lengthMs - newLengthMs;
    if (change <= 1) {
        return true;
    }
    const double numerator = readU16BE(entry.rawBytes, 36);
    const double denominator = readU16BE(entry.rawBytes, 38);
    if (numerator == 0.0 || denominator == 0.0) {
        return false;
    }
    const double length = static_cast<double>(std::max(lengthMs, newLengthMs));
    return static_cast<double>(change) < std::min(length, length * denominator / numerator) / 16.0;
}

}  // namespace

RawHotCueEntry movedTo(RawHotCueEntry entry, uint32_t timeMs, uint32_t loopEndMs)
{
    const auto put = [&entry](std::size_t at, uint32_t value) {
        for (int i = 0; i < 4; ++i) {
            entry.rawBytes[at + static_cast<std::size_t>(i)] = static_cast<char>((value >> (24 - 8 * i)) & 0xff);
        }
    };
    // A loop that is no longer the length in beats its bytes say has them
    // go to 0, as on an entry encoded fresh, rather than say three
    // quarters of a beat over a loop that is now a whole one.
    const bool moves = entry.timeMs != timeMs || (entry.isLoop && entry.loopEndMs != loopEndMs);
    const bool lengthChanged = entry.isLoop && entry.rawBytes.size() >= NoCommentEntrySize
        && !sameLengthInBeats(entry, static_cast<std::int64_t>(loopEndMs) - timeMs);
    entry.timeMs = timeMs;
    if (entry.isLoop) {
        entry.loopEndMs = loopEndMs;
    }
    // time at 20, loop_time at 24, as decodeHotCues() reads them.
    if (entry.rawBytes.size() >= 44) {
        put(20, timeMs);
        if (entry.isLoop) {
            put(24, loopEndMs);
        }
        if (lengthChanged) {
            put(36, 0);
        }
        // For a FLAC the forty bytes after the colour say the place again:
        // its sample number, an offset into the file, the block size
        // (testshark_t73, P078/0001A792). Only rekordbox can work those
        // out, and a player may seek by them, so they go to 0 as MP3 and
        // WAV cues have them. A FLAC cue moved and put back differs from
        // what rekordbox wrote in these bytes.
        const std::size_t after = NoCommentEntrySize + std::size_t{readU32BE(entry.rawBytes, FixedEntrySize)} + 4;
        if (moves && after < entry.rawBytes.size()) {
            entry.rawBytes.replace(after, std::string::npos, entry.rawBytes.size() - after, '\0');
        }
    }
    return entry;
}

std::string inUpperCase(std::string colour)
{
    std::transform(colour.begin(), colour.end(), colour.begin(),
                   [](char c) { return c >= 'a' && c <= 'f' ? static_cast<char>(c - 'a' + 'A') : c; });
    return colour;
}

std::string commentOf(const RawHotCueEntry &entry)
{
    const std::string &raw = entry.rawBytes;
    if (raw.size() < NoCommentEntrySize) {
        return entry.comment;
    }
    const std::size_t length = std::min<std::size_t>(readU32BE(raw, FixedEntrySize), raw.size() - NoCommentEntrySize);
    std::string out;
    for (std::size_t i = 0; i + 1 < length; i += 2) {
        uint32_t code = readU16BE(raw, NoCommentEntrySize + i);
        if (code >= 0xD800 && code < 0xDC00 && i + 3 < length) {
            const uint32_t low = readU16BE(raw, NoCommentEntrySize + i + 2);
            if (low >= 0xDC00 && low < 0xE000) {
                code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                i += 2;
            }
        }
        if (code < 0x80) {
            out.push_back(static_cast<char>(code));
        } else if (code < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (code >> 6)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else if (code < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (code >> 12)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (code >> 18)));
            out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        }
    }
    while (!out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return out;
}

std::string colourOf(const RawHotCueEntry &entry)
{
    const std::string &raw = entry.rawBytes;
    const int id = raw.size() > ColourIdAt ? static_cast<unsigned char>(raw[ColourIdAt]) : 0;
    if (entry.color) {
        const auto [r, g, b] = *entry.color;
        const bool longHot = entry.hotCueNumber != 0 && raw.size() >= WithColorEntrySize
            && raw.size() - WithColorEntrySize > readU32BE(raw, FixedEntrySize);
        if (r != 0 || g != 0 || b != 0 || (id == 0 && !longHot)) {
            char text[8];
            std::snprintf(text, sizeof(text), "#%02X%02X%02X", r, g, b);
            return text;
        }
    }
    return id == 0 ? std::string() : std::to_string(id);
}

namespace
{

// rekordbox's black is its "no colour".
std::string noneForBlack(std::string colour)
{
    return colour == "#000000" ? std::string() : colour;
}

}  // namespace

RawHotCueEntry withColour(RawHotCueEntry entry, const std::string &wanted)
{
    const std::string colour = noneForBlack(inUpperCase(wanted));
    std::string &raw = entry.rawBytes;
    const bool id = !colour.empty() && colour.find_first_not_of("0123456789") == std::string::npos && colour.size() <= 3;
    if (raw.empty()) {
        // Encoded with the rest; an RGB is in `color` already.
        entry.colourId = static_cast<uint8_t>(id ? std::stoi(colour) : 0);
        return entry;
    }
    if (colour == noneForBlack(colourOf(entry)) || raw.size() < NoCommentEntrySize) {
        return entry;
    }
    const std::size_t at = NoCommentEntrySize + std::min<std::size_t>(readU32BE(raw, FixedEntrySize), raw.size() - NoCommentEntrySize);
    const bool rgb = colour.size() == 7 && colour[0] == '#';
    // The four colour bytes: the palette code, which no longer names this
    // colour (0, as on a fresh entry), and the RGB. What rekordbox 6 and 7
    // write after them is no part of the colour and stays: of a FLAC cue it
    // says the place again (movedTo()). So "none" is zeros there, and an
    // entry that ends with its colour ends before it, as older rekordboxes
    // write a cue without one.
    if (rgb || raw.size() - at > 4) {
        const auto value = rgb ? static_cast<uint32_t>(std::stoul(colour.substr(1), nullptr, 16)) : 0;
        std::string bytes;
        appendU32BE(bytes, value);
        raw.replace(at, std::min<std::size_t>(4, raw.size() - at), bytes);
        entry.color = std::make_tuple(static_cast<uint8_t>(value >> 16), static_cast<uint8_t>(value >> 8),
                                      static_cast<uint8_t>(value));
    } else {
        raw.resize(at);
        entry.color.reset();
    }
    raw[ColourIdAt] = static_cast<char>(id ? std::stoi(colour) : 0);
    std::string length;
    appendU32BE(length, static_cast<uint32_t>(raw.size()));
    raw.replace(8, length.size(), length);
    return entry;
}

bool isBareSeabassEntry(const std::string &raw)
{
    if (raw.size() != NoCommentEntrySize && raw.size() != WithColorEntrySize) {
        return false;
    }
    const uint16_t order = readU16BE(raw, 30);
    if (raw[ColourIdAt] != 0 || (raw.size() == WithColorEntrySize && raw[NoCommentEntrySize] != 0)) {
        return false;
    }
    return static_cast<unsigned char>(raw[29]) == Pad7FirstByte && order != 0 && order < 100
        && readU32BE(raw, 32) == 0 && readU32BE(raw, 36) == 0 && readU32BE(raw, FixedEntrySize) == 0;
}

std::string AnlzCueCodec::encodeHotCues(const std::vector<RawHotCueEntry> &cues, uint32_t listType)
{
    std::string body;
    appendU32BE(body, listType);
    appendU16BE(body, static_cast<uint16_t>(cues.size()));
    body += std::string(2, '\0');  // padding

    uint16_t orderCounter = 0;
    for (const auto &cue : cues) {
        if (!cue.rawBytes.empty()) {
            // An entry read from the file and not changed: back as it
            // was, comment, colour id and loop included. The size field
            // and the magic are checked so a torn raw entry cannot corrupt
            // the section.
            if (cue.rawBytes.size() < NoCommentEntrySize || cue.rawBytes.compare(0, 4, EntryMagic) != 0
                || readU32BE(cue.rawBytes, 8) != cue.rawBytes.size()) {
                throw std::runtime_error("AnlzCueCodec: a carried-over cue entry is not self-consistent");
            }
            // Verbatim, the 2-byte field at 30..31 included: real entries
            // carry values there (0x01a8 in the captured coloured entry)
            // that are not a 1-based sequence, so this codec's counter is
            // a shape match for fresh entries, not a rule the file keeps.
            // Rewriting a captured value to fit the guess would be the
            // one edit here made without real data behind it.
            ++orderCounter;
            body += cue.rawBytes;
            continue;
        }
        bool hasColor = cue.color.has_value();
        const std::string comment = anlzCommentBytes(cue.comment);
        uint32_t lenEntry =
            static_cast<uint32_t>((hasColor ? WithColorEntrySize : NoCommentEntrySize) + comment.size());

        std::string entry;
        entry += EntryMagic;
        appendU32BE(entry, 16);  // len_header, matches real data
        appendU32BE(entry, lenEntry);
        appendU32BE(entry, cue.hotCueNumber);
        entry.push_back(static_cast<char>(cue.isLoop ? 2 : 1));  // cue_entry_type: loop (2) or cue point (1)
        entry += std::string(reinterpret_cast<const char *>(Pad3Template), 3);
        appendU32BE(entry, cue.timeMs);
        appendU32BE(entry, cue.isLoop ? cue.loopEndMs : NotALoopSentinel);
        entry.push_back(static_cast<char>(cue.colourId));  // 0 with an RGB below, which is authoritative
        entry.push_back(static_cast<char>(Pad7FirstByte));
        appendU16BE(entry, ++orderCounter);  // see confidence notes: shape-matched, not confirmed semantics
        entry += std::string(4, '\0');
        appendU16BE(entry, 0);  // loop_numerator
        appendU16BE(entry, 0);  // loop_denominator
        appendU32BE(entry, static_cast<uint32_t>(comment.size()));  // len_comment: none unless named
        entry += comment;
        if (hasColor) {
            auto [r, g, b] = *cue.color;
            entry.push_back(static_cast<char>(0));  // color_code: unknown required semantics, RGB is authoritative
            entry.push_back(static_cast<char>(r));
            entry.push_back(static_cast<char>(g));
            entry.push_back(static_cast<char>(b));
        }

        if (entry.size() != lenEntry) {
            throw std::logic_error("AnlzCueCodec: encoded entry size mismatch (internal bug)");
        }
        body += entry;
    }

    std::string section;
    section += "PCO2";
    appendU32BE(section, 20);  // len_header: fourcc+len_header+len_tag+type+num_cues+pad, matches real data
    appendU32BE(section, static_cast<uint32_t>(12 + body.size()));  // len_tag
    section += body;
    return section;
}

}  // namespace seabass::infrastructure::rekordbox
