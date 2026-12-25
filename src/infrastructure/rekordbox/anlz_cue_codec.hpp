// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace seabass::infrastructure::rekordbox
{

// One cue entry in the shape ANLZ's PCO2 (cue_extended_entry) format
// actually stores it -- used for both hot cues (hotCueNumber 1-8) and
// memory cues (hotCueNumber == 0, per the kaitai spec's own
// classification: a cue_extended_entry_t is only "hot" when its
// hot_cue field is nonzero, regardless of which list/section it's in).
// Freshly encoded entries carry no comment (the byte shape validated
// against real rekordbox-written entries has an empty one). Entries read
// from a file keep their exact bytes in rawBytes, and the encoder writes
// those back verbatim: a rewrite that replaces the whole list must not
// flatten the comment, legacy colour id or loop of a cue it did not
// touch, which is what every save used to do.
struct RawHotCueEntry
{
    uint32_t hotCueNumber = 0;  // 1-8 for a hot cue; 0 for a memory cue
    uint32_t timeMs = 0;
    std::optional<std::tuple<uint8_t, uint8_t, uint8_t>> color;  // (r, g, b), if any
    // A loop: the player repeats between timeMs and loopEndMs. Encoded
    // as the spec's cue_entry_type loop (2) with loop_time set, the same
    // fields the reader takes them from.
    bool isLoop = false;
    uint32_t loopEndMs = 0;
    // The entry exactly as it sat in the file, set by the decoder. When
    // present, encodeHotCues() appends it unchanged instead of encoding
    // the fields above.
    std::string rawBytes;
    // The cue's name for a freshly encoded entry (UTF-8), written as the
    // entry's comment; empty, none. An entry with stored bytes takes a
    // name through withComment().
    std::string comment;
    // And its colour id, for one with no RGB; 0, none.
    uint8_t colourId = 0;
};

// A cue name as an entry's comment stores it: UTF-16BE with one NUL
// character after it, as rekordbox writes it; nothing for an empty name.
std::string anlzCommentBytes(const std::string &utf8);

// `entry` named `utf8` (its comment): an entry with stored bytes keeps
// every byte but the comment and the two lengths it changes (len_entry,
// len_comment), so the colour and whatever follows the comment are as
// they were; one without takes the name for its fresh encoding. Throws
// when the stored bytes do not hold together (a comment longer than the
// entry).
RawHotCueEntry withComment(RawHotCueEntry entry, const std::string &utf8);

// Whether an entry's comment is `utf8` (as anlzCommentBytes() writes
// it). An entry without stored bytes compares its `comment`.
bool hasComment(const RawHotCueEntry &entry, const std::string &utf8);

// `entry`, read from a file, at another place: its stored bytes kept
// (comment, colour, colour id, the loop's length in beats) with only the
// time, and a loop's end, set anew. For a cue that was moved and is
// otherwise the cue it was. A loop whose length changes by a sixteenth of
// a beat or more (of itself, where it is shorter than a beat) loses its
// length in beats (set to 0, as a fresh entry has it). An entry without
// stored bytes just takes the times.
RawHotCueEntry movedTo(RawHotCueEntry entry, uint32_t timeMs, uint32_t loopEndMs);

// A colour as colourOf() spells it ("#ffcc00" is "#FFCC00").
std::string inUpperCase(std::string colour);

// An entry's name as text, and its colour as the reader spells one:
// "#RRGGBB", a memory cue's colour id ("3"), or "" for none. An RGB of
// zeros beside a colour id is that id. Without one it is "" on a hot cue
// with more after its colour (rekordbox 6 and 7: the bytes are always
// there, and no hot cue of theirs is black), else "#000000", which is no
// colour either (domain::hasColour()).
std::string commentOf(const RawHotCueEntry &entry);
std::string colourOf(const RawHotCueEntry &entry);

// `entry` in `colour` (spelled as colourOf() gives it; black is none),
// every other byte kept: the name, the loop's length in beats, what follows
// the colour. One that has it already, or has none when none is wanted,
// keeps every byte. One without stored bytes takes a colour id for its
// fresh encoding.
RawHotCueEntry withColour(RawHotCueEntry entry, const std::string &colour);

// Whether an entry's stored bytes are the ones encodeHotCues() gives a
// nameless cue it encodes afresh. rekordbox's never are: 6 and 7 write
// forty bytes after the colour, older ones another byte at 29 (every
// entry of the fixtures and of the rig's stick, 2026-12-07). Such a cue
// has no name because Seabass wrote it without one, not because the DJ
// took the name away.
bool isBareSeabassEntry(const std::string &rawBytes);

// cue_list_type values for the PCO2 section's `type` field -- which of
// the two independent cue lists (hot cues vs memory cues) a given PCO2
// section holds. Matches Anlz::CUE_LIST_TYPE_HOT_CUES/_MEMORY_CUES in
// the vendored kaitai spec used for reading.
constexpr uint32_t CueListTypeMemory = 0;
constexpr uint32_t CueListTypeHot = 1;

// Encodes/decodes a PCO2 (cue_extended_tag) section of an ANLZ file --
// either the hot-cues list or the memory-cues list, selected by
// `listType` (a track's ANLZ file has up to one PCO2 section of each
// type, at most).
//
// Confidence levels, from real-data validation against seven hot-cue
// entries across four different real rekordbox-written files, plus one
// real (empty) memory-cues section:
//  - the section-level container (fourcc/len_header/len_tag/type/
//    num_cues/padding) is the same shape for both list types: HIGH --
//    confirmed against a real empty CueListTypeMemory section
//    (`50434f32 00000014 00000014 00000000 0000 0000`), which matches
//    this same layout with type=0 and num_cues=0.
//  - the per-entry layout (magic/lengths/type/hot_cue/time/color_id/
//    loop_numerator/denominator/len_comment/color fields): HIGH for hot
//    cues (see above); for memory cues, no real *populated* memory-cue
//    entry has been captured to verify against yet, so this reuses the
//    hot-cue entry layout on the (spec-supported, but not
//    independently confirmed for a real populated case) assumption that
//    entries are shaped identically regardless of which list they're
//    in -- true of the read-side kaitai spec, which parses both list
//    types' entries with the exact same `cue_extended_entry_t` type.
//  - the 3-byte field after `type` (called "pad3" here): HIGH that it's a
//    fixed constant -- 0x0003E8 in all seven real hot-cue examples checked.
//  - loop_time: HIGH that 0xFFFFFFFF means "not a loop" -- true in six of
//    seven examples (one real cue had 0 instead; either value appears to
//    be accepted, we use the more common one).
//  - the 7-byte field after `color_id` (called "pad7" here): LOW
//    confidence. The Kaitai spec this project vendors treats it as opaque
//    padding, but real data shows its first byte is always 0x01, while
//    the next two bytes vary per cue in a way we could not correlate with
//    time, hot cue number, or color. It may be an undocumented per-cue
//    ordering/sequence field. We default new entries to byte 0 = 0x01
//    (well-evidenced) plus an incrementing counter for the next two bytes
//    (matches the *shape* of real data -- distinct, nonzero, varying per
//    cue -- without claiming to know its real meaning). This is the one
//    place in the writer where hardware/rekordbox verification genuinely
//    matters before trusting it for a gig -- doubly so for memory cues,
//    given the unconfirmed-populated-entry caveat above.
class AnlzCueCodec
{
public:
    // Throws where an entry is cut short, says an impossible length or does
    // not start with PCP2: a damaged list, of which no entry is carried
    // over as it stands.
    static std::vector<RawHotCueEntry> decodeHotCues(const std::string &pco2SectionBytes,
                                                       uint32_t listType = CueListTypeHot);
    // The whole entries of a list, a damaged one too: one that does not
    // start with PCP2 is passed over, and the list ends at a length that
    // cannot be. For a writer that rebuilds such a list and keeps the
    // names and colours that can still be read.
    static std::vector<RawHotCueEntry> readableHotCues(const std::string &pco2SectionBytes,
                                                         uint32_t listType = CueListTypeHot);
    static std::string encodeHotCues(const std::vector<RawHotCueEntry> &cues, uint32_t listType = CueListTypeHot);
};

}  // namespace seabass::infrastructure::rekordbox
