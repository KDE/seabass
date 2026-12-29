// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/anonymization_text_columns.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/pdb_row_encoding.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

#include <algorithm>

#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <vector>

#include "application/path_key.hpp"
#include "domain/import_field_checks.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/work_counters.hpp"
#include "infrastructure/rekordbox/generated/rekordbox_pdb.h"
#include "infrastructure/rekordbox/little_endian.hpp"
#include "infrastructure/anonymization_placeholder.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"

namespace seabass::infrastructure::rekordbox
{

using Pdb = rekordbox_pdb_t;
namespace fs = std::filesystem;

namespace
{

// Byte offsets within the root header / a page header, derived directly
// from specs/rekordbox_pdb.ksy's seq field layout (not from a generated
// accessor -- these two fields have no dedicated "position" instance,
// only a value accessor, unlike the row/group offsets below which are
// read straight off the trusted parser).
//   root: u4(unknown) + u4(len_page) + u4(num_tables) + u4(next_unused_page)
//         + u4(unknown) + u4(sequence) -> sequence at byte 20.
constexpr size_t HeaderSequenceOffset = 20;
constexpr size_t HeaderLenPageOffset = 4;
constexpr size_t HeaderNumTablesOffset = 8;
//   page: [4]gap + u4(page_index) + u4(type/type_ext) + page_ref(u4 next_page)
//         + u4(sequence) -> sequence at byte 16, relative to page start.
constexpr size_t PageSequenceOffset = 16;
// playlist_entry_row: u4(entry_index) + u4(track_id) + u4(playlist_id) --
// track_id starts right after entry_index.
constexpr size_t PlaylistEntryTrackIdOffset = 4;

// The file header's next_unused_page, and the table list after it: one
// 16-byte entry per table (type, empty_candidate, first_page, last_page).
constexpr size_t HeaderNextUnusedPageOffset = 12;
constexpr size_t TablesOffset = 28;
constexpr size_t TableEntrySize = 16;
constexpr uint32_t PlaylistEntriesTableType = 8;
constexpr uint32_t PlaylistTreeTableType = 7;
constexpr size_t PageHeaderSize = 40;

// exportExt.pdb's table saying which track has which My Tag. A row is four
// u4: 0, the track's id in export.pdb, the tag's id, 3.
constexpr uint32_t TagTracksTableType = 4;
constexpr size_t TagTrackRowSize = 16;
constexpr size_t TagTrackTrackIdOffset = 4;
constexpr size_t TagTrackTagIdOffset = 8;
// The low three bits of an index entry whose page had rows taken out by the
// last edit (tests/fixtures/mytags, export1 to export2).
constexpr uint32_t IndexEntryRowsDeleted = 3;

// An index page (page_flags 0x40, a table's first page), past its 32-byte
// page header: how many entries it can hold, the next slot, the entry
// count, the first freed slot (0x1fff: none), then the entries, unused
// ones 0x1ffffff8.
constexpr size_t IndexCapacityOffset = 36;
// The index page's own next_page: the table's first data page, 0x3ffffff
// while the table has none.
constexpr size_t IndexFirstDataPageOffset = 44;
constexpr size_t IndexNextOffsetOffset = 38;
constexpr size_t IndexNumEntriesOffset = 56;
constexpr size_t IndexFirstEmptyOffset = 58;
constexpr size_t IndexEntriesOffset = 60;
constexpr uint16_t IndexNoFreeSlot = 0x1FFF;
constexpr uint32_t IndexEmptySlot = 0x1FFFFFF8;
// track_row: derived from specs/rekordbox_pdb.ksy's seq field layout,
// confirmed against the generated parser's own _read() order (rekordbox_
// pdb.cpp) -- subtype(u2)+index_shift(u2)+bitmask(u4)+sample_rate(u4)+
// composer_id(u4)+file_size(u4)+unnamed(u4)+unnamed(u2)+unnamed(u2) = 28
// bytes before artwork_id, then key_id right after it, then
// original_artist_id/label_id/remixer_id/bitrate/track_number (5 x u4 =
// 20 bytes) before tempo. All three are plain fixed-size u4 fields (no
// variable-length data anywhere before them in the row), so -- like
// PlaylistEntryTrackIdOffset above -- they're safe to overwrite in place
// without touching the row's length or anything after it.
constexpr size_t TrackArtworkIdOffset = 28;
constexpr size_t TrackKeyIdOffset = 32;
constexpr size_t TrackTempoOffset = 56;
// track_row.genre_id, the u4 right after tempo in the count below.
constexpr size_t TrackGenreIdOffset = 60;
// track_row.rating, a u1 counted straight off specs/rekordbox_pdb.ksy's
// seq: subtype(2) index_shift(2) bitmask(4) sample_rate(4)
// composer_id(4) file_size(4) +4 +2 +2 artwork_id(4) key_id(4)
// original_artist_id(4) label_id(4) remixer_id(4) bitrate(4)
// track_number(4) tempo(4) genre_id(4) album_id(4) artist_id(4) id(4)
// disc_number(2) play_count(2) year(2) sample_depth(2) duration(2) +2
// color_id(1) -> 89. The count is checked by the three offsets above and
// ofs_strings below, which land on 28, 32, 56 and 94 exactly as this
// file already had them.
constexpr size_t TrackRatingOffset = 89;
// track_row.play_count, a u2, from the same count: id(4) ends at 76 and
// disc_number(2) takes 76 and 77.
constexpr size_t TrackPlayCountOffset = 78;

// track_row's ofs_strings array: 21 x u2, each the byte offset (relative
// to row_base) of one device_sql_string field. Continuing the same
// cumulative layout documented above from tempo (56): genre_id/album_id/
// artist_id/id (4 x u4 = 16 bytes) + disc_number/play_count/year/
// sample_depth/duration/unnamed (6 x u2 = 12 bytes) + color_id/rating (2
// x u1 = 2 bytes) + two unnamed u2 fields (4 bytes) = 34 more bytes ->
// 56 + 34 = 90, then tempo's own 4 bytes were already counted above (56
// is tempo's *offset*, so add tempo's 4 bytes too) -> ofs_strings starts
// at 60 + 34 = 94. Cross-checked directly against specs/rekordbox_pdb.
// ksy's track_row seq, which is the authoritative source here.
constexpr size_t TrackOfsStringsOffset = 94;
// Indices into ofs_strings -- see specs/rekordbox_pdb.ksy's track_row
// `instances`, which names each of the 21 entries in this exact order.
// The other free-text slots on a track row, per specs/rekordbox_pdb.ksy.
// isrc names the exact commercial recording; texter and message are free
// text; mix_name is "Extended Mix" and friends. None were ever scrubbed.
constexpr int TrackStringIndexIsrc = 0;
constexpr int TrackStringIndexTexter = 1;
constexpr int TrackStringIndexMessage = 5;
constexpr int TrackStringIndexMixName = 12;
constexpr int TrackStringIndexAnalyzePath = 14;
constexpr int TrackStringIndexComment = 16;
constexpr int TrackStringIndexTitle = 17;
constexpr int TrackStringIndexFilename = 19;
constexpr int TrackStringIndexFilePath = 20;

// artist_row: subtype(u2) + index_shift(u2) + id(u4) + unnamed(u1) +
// ofs_name_near(u1) = name's near offset lives at byte 9; ofs_name_far
// (u2), used instead when subtype's 0x04 bit is set, lives at byte 10
// -- see specs/rekordbox_pdb.ksy's artist_row.
// tag_row's own layout, from specs/rekordbox_pdb.ksy, relative to
// row_base. Named here rather than inlined because the name is reached
// through one of two offsets depending on a flag in the first field, and
// that indirection is the whole trick of the row.
constexpr size_t TagRowSubtypeOffset = 0;       // u2
constexpr size_t TagRowOfsNameNearOffset = 29;     // u1
constexpr size_t TagRowOfsUnknownNearOffset = 30;  // u1, a second string, normally empty
constexpr size_t TagRowOfsNameFarOffset = 30;      // u2 at 0x1e, read when subtype & 0x04
constexpr uint16_t TagRowFarNameFlag = 0x04;

constexpr size_t ArtistSubtypeOffset = 0;
constexpr size_t ArtistNameOffsetNear = 9;
constexpr size_t ArtistNameOffsetFar = 10;
constexpr uint16_t ArtistSubtypeFarNameFlag = 0x04;

// album_row has the same near/far name indirection artist_row does, at
// different offsets: subtype(u2) at 0, ofs_name_near(u1) at 0x15, and
// ofs_name_far(u2) at 0x16 when subtype's 0x04 bit is set -- see
// specs/rekordbox_pdb.ksy's album_row.
constexpr size_t AlbumSubtypeOffset = 0;
constexpr size_t AlbumNameOffsetNear = 0x15;
constexpr size_t AlbumNameOffsetFar = 0x16;
constexpr uint16_t AlbumSubtypeFarNameFlag = 0x04;

// One row-index group is sixteen 2-byte row offsets plus the present
// and transaction flag words: 0x24 bytes, built backwards from the end
// of the page -- see specs/rekordbox_pdb.ksy's row_group.
constexpr size_t RowGroupSizeBytes = 0x24;

// track_row carries twenty-one string offsets, and the strings they
// point at are the tail of the row -- so the furthest of them is where
// the row really ends.
constexpr int TrackStringCount = 21;

// genre_row and label_row are the simple case: id(u4) and then the name
// immediately after it, no indirection at all.
constexpr size_t SimpleNameRowNameOffset = 4;
// key_row: id u4, id2 u4. color_row: five bytes, id u2, one byte.
constexpr size_t KeyOrColourRowNameOffset = 8;

// playlist_tree_row: parent_id(u4) + unnamed(u4) + sort_order(u4) +
// id(u4) + raw_is_folder(u4) = name starts right at byte 20, no
// indirection -- see specs/rekordbox_pdb.ksy's playlist_tree_row.
constexpr size_t PlaylistTreeNameOffset = 20;

// One device_sql_string value's on-disk shape at some absolute buffer
// offset: its total byte span (header + text, matching
// specs/rekordbox_pdb.ksy's device_sql_string/device_sql_short_ascii/
// device_sql_long_ascii/device_sql_long_utf16le) and how many text bytes
// are actually available within it. Never includes the header itself --
// overwriteDeviceSqlStringInPlace() below only ever touches text bytes,
// so a value's length/kind framing is never disturbed.
struct DeviceSqlStringSpan
{
    size_t totalBytes = 0;
    size_t textCapacityBytes = 0;  // for UTF-16LE, a *byte* capacity (2 bytes/code unit), not a code-unit count
    bool isUtf16 = false;
};

DeviceSqlStringSpan readDeviceSqlStringSpan(const std::string &buffer, size_t absOffset)
{
    auto lengthAndKind = static_cast<uint8_t>(buffer.at(absOffset));
    DeviceSqlStringSpan span;
    if (lengthAndKind == 0x40 || lengthAndKind == 0x90) {
        // device_sql_long_ascii / device_sql_long_utf16le: 4-byte header
        // (kind u1 + length u2 + one unused byte), length includes the
        // header itself.
        uint16_t length = readU16LE(buffer, absOffset + 1);
        span.totalBytes = length;
        span.textCapacityBytes = length >= 4 ? static_cast<size_t>(length) - 4 : 0;
        span.isUtf16 = (lengthAndKind == 0x90);
    } else {
        // device_sql_short_ascii: length_and_kind is odd; the whole
        // field (1 header byte + text) is length_and_kind >> 1 bytes.
        size_t total = static_cast<size_t>(lengthAndKind) >> 1;
        span.totalBytes = total;
        span.textCapacityBytes = total >= 1 ? total - 1 : 0;
    }
    return span;
}

// Whether the DeviceSQL string at `nameAt` lies wholly inside the page
// that holds the row starting at `rowBodyOffset` -- where it begins AND
// where it ends.
//
// Every in-place text write needs this, because both numbers it checks
// come out of the file: where a name starts is a u1 or u2 offset in the
// row, and how long it is is the string's own header, a u2 for a long
// one. A page is 4096 bytes and those reach 65535, so a wrong or hostile
// value writes into another table's page. buffer.at() only objects once
// the write leaves the FILE, and landing in a neighbouring page is
// inside it.
//
// One definition, because the bound was written three times and was
// missing from two more writers that needed it: the tag names had it,
// overwriteAllNames() gained it later (issue #46), and overwriteArtistName()
// and the track strings -- the per-id passes the anonymizer runs before
// either -- never did. Each was a hardening applied to one of the places
// that needed it.
bool stringStaysInRowPage(const std::string &buffer, size_t rowBodyOffset, size_t nameAt)
{
    const size_t lenPage = readU32LE(buffer, HeaderLenPageOffset);
    if (lenPage == 0) {
        return false;
    }
    const size_t pageEnd = (rowBodyOffset / lenPage + 1) * lenPage;
    if (nameAt < rowBodyOffset || nameAt >= pageEnd || pageEnd > buffer.size()) {
        return false;
    }
    const DeviceSqlStringSpan span = readDeviceSqlStringSpan(buffer, nameAt);
    return span.totalBytes != 0 && nameAt + span.totalBytes <= pageEnd;
}

// Whether every byte of `text` is representable by the writers below,
// which is exactly: plain ASCII.
//
// Both branches of overwriteDeviceSqlStringInPlace() write bytes. The
// ASCII branch copies them straight in, and the UTF-16 branch writes
// each BYTE as the low half of a code unit with a zero high byte. So a
// UTF-8 sequence arriving there is transliterated as Latin-1: "Cé"
// (43 c3 a9) is stored as "CÃ" (43 00 c3 00), two valid code units, in
// a field that then reparses cleanly with every length correct. On top
// of that, capacity is counted in code units while the input is counted
// in bytes, so the tail is dropped as well -- the a9 in that example.
//
// Nothing downstream can see either. See docs/write-path-rules.md,
// "Refuse, do not transliterate", which this is the live example for.
//
// Deliberately narrow. This refuses what the field cannot represent and
// nothing else: ASCII arriving through a UTF-16 field is the ordinary
// case and stays fine. The same document records a refusal that was
// itself the bug, failing 635 of 1118 tracks on an everyday situation,
// which is what over-refusing costs here.
bool isPlainAscii(const std::string &text)
{
    return std::all_of(text.begin(), text.end(),
                       [](unsigned char c) { return c < 0x80; });
}

// Fits `text` into exactly `capacityBytes`: truncated if too long,
// right-padded with ASCII spaces if shorter.
//
// Byte-level truncation and padding are safe here only because callers
// have already refused anything that is not plain ASCII (isPlainAscii
// above). That used to be a comment stating a precondition nothing
// checked, which is what docs/write-path-rules.md's corollary is about:
// a comment saying "callers always pass X" is a note, not a guarantee.
std::string fitAsciiToCapacity(const std::string &text, size_t capacityBytes, bool *truncated = nullptr)
{
    if (truncated != nullptr && text.size() > capacityBytes) {
        *truncated = true;
    }
    std::string fitted = text.substr(0, capacityBytes);
    fitted.resize(capacityBytes, ' ');
    return fitted;
}

// Re-encodes newText into the device_sql_string value already sitting
// at absOffset, filling exactly its existing text capacity (never its
// header) -- see DeviceSqlStringSpan's own comment for why this never
// resizes or reflows anything.
// Returns false, having written nothing, when `newText` is not
// representable in the field.
// truncated (optional): set to true when the text did not fit and the
// tail was dropped. Never reset, so one flag can be handed to a run of
// calls. Truncation is correct behaviour here -- a row cannot grow
// without reflowing its page, so preserving the byte length is the
// contract, and anonymizationPlaceholder() puts its hash in front of
// the readable word precisely because the tail gets eaten. What was
// missing is that a finished export could not say how many of its
// fields were too small to carry a whole placeholder.
bool overwriteDeviceSqlStringInPlace(std::string &buffer, size_t absOffset, const std::string &newText,
                                     bool *truncated = nullptr)
{
    if (!isPlainAscii(newText)) {
        return false;
    }
    DeviceSqlStringSpan span = readDeviceSqlStringSpan(buffer, absOffset);
    size_t headerBytes = span.totalBytes - span.textCapacityBytes;
    // A field with no capacity at all held nothing and takes nothing:
    // an empty comment is the ordinary case on a real track, and
    // counting those would report one cut per track for text that was
    // never there. overwriteAllTagNames() skips such a field entirely
    // for the mirror-image reason.
    bool *report = span.textCapacityBytes > 0 ? truncated : nullptr;
    if (span.isUtf16) {
        size_t capacityUnits = span.textCapacityBytes / 2;
        std::string fitted = fitAsciiToCapacity(newText, capacityUnits, report);
        for (size_t i = 0; i < capacityUnits; ++i) {
            size_t textOffset = absOffset + headerBytes + i * 2;
            buffer.at(textOffset) = fitted[i];
            buffer.at(textOffset + 1) = '\0';
        }
    } else {
        std::string fitted = fitAsciiToCapacity(newText, span.textCapacityBytes, report);
        for (size_t i = 0; i < fitted.size(); ++i) {
            buffer.at(absOffset + headerBytes + i) = fitted[i];
        }
    }
    return true;
}

size_t trackStringAbsOffset(const std::string &buffer, size_t rowBodyOffset, int stringIndex)
{
    size_t ofsFieldOffset = rowBodyOffset + TrackOfsStringsOffset + static_cast<size_t>(stringIndex) * 2;
    uint16_t relOffset = readU16LE(buffer, ofsFieldOffset);
    return rowBodyOffset + relOffset;
}

size_t albumNameAbsOffset(const std::string &buffer, size_t rowBodyOffset)
{
    uint16_t subtype = readU16LE(buffer, rowBodyOffset + AlbumSubtypeOffset);
    uint16_t relOffset = (subtype & AlbumSubtypeFarNameFlag)
                              ? readU16LE(buffer, rowBodyOffset + AlbumNameOffsetFar)
                              : static_cast<uint8_t>(buffer.at(rowBodyOffset + AlbumNameOffsetNear));
    return rowBodyOffset + relOffset;
}

size_t artistNameAbsOffset(const std::string &buffer, size_t rowBodyOffset)
{
    uint16_t subtype = readU16LE(buffer, rowBodyOffset + ArtistSubtypeOffset);
    uint16_t relOffset = (subtype & ArtistSubtypeFarNameFlag)
                              ? readU16LE(buffer, rowBodyOffset + ArtistNameOffsetFar)
                              : static_cast<uint8_t>(buffer.at(rowBodyOffset + ArtistNameOffsetNear));
    return rowBodyOffset + relOffset;
}

// Loose but real sanity bounds -- real rekordbox exports use len_page
// 4096; this just rejects an obviously-wrong-format file (wrong file
// entirely, truncated header, garbage) before any offset math trusts
// it, not a strict format validator.
constexpr uint32_t MinPlausibleLenPage = 256;
constexpr uint32_t MaxPlausibleLenPage = 1u << 20;  // 1 MiB
constexpr uint32_t MaxPlausibleNumTables = 64;       // real files have ~20

std::string readWholeFile(const std::string &path)
{
    std::ifstream ifs(pathFromUtf8(path), std::ifstream::binary);
    if (!ifs.is_open()) {
        throw std::runtime_error("could not open " + path);
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string bytes = oss.str();
    // A read that stops halfway ends the copy as the end of the file does:
    // part of a file must not pass for all of it.
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(pathFromUtf8(path), ec);
    // An empty file sets only failbit: it is told by its size below.
    if (ec) {
        throw std::runtime_error("could not read all of " + path + ": its size is not known (" + ec.message()
                                 + "); check the stick and save again");
    }
    if (oss.bad() || ifs.bad() || bytes.size() != size) {
        throw std::runtime_error("could not read all of " + path + ": " + std::to_string(bytes.size())
                                 + " bytes came, its size is " + std::to_string(size)
                                 + "; check the stick and save again");
    }
    return bytes;
}

// Rejects a file too small/implausible to even hold a real root header,
// or whose len_page/num_tables are outside any sane real-world range --
// catches "this isn't really an export.pdb" (or a truncated/corrupt
// one) before any byte offset computed from those values is trusted.
void validateLooksLikeRealPdb(const std::string &buffer)
{
    constexpr size_t MinRootHeaderSize = 28;  // through the end of `gap`, before any table entries
    if (buffer.size() < MinRootHeaderSize) {
        throw std::runtime_error("not a valid export.pdb: file too small to hold a root header");
    }
    uint32_t lenPage = readU32LE(buffer, HeaderLenPageOffset);
    if (lenPage < MinPlausibleLenPage || lenPage > MaxPlausibleLenPage) {
        throw std::runtime_error("not a valid export.pdb: implausible len_page in header");
    }
    uint32_t numTables = readU32LE(buffer, HeaderNumTablesOffset);
    if (numTables == 0 || numTables > MaxPlausibleNumTables) {
        throw std::runtime_error("not a valid export.pdb: implausible num_tables in header");
    }
    if (buffer.size() < static_cast<size_t>(lenPage)) {
        throw std::runtime_error("not a valid export.pdb: file smaller than its own declared page size");
    }
}

// Re-parses the fully edited buffer with the real generated parser --
// a structural sanity check that a bug in this class produced something
// still readable, run before the result is ever written to disk. Only
// walks the tables this class can edit; a full library scan isn't
// needed to catch a broken row/page/header.
//
// Deliberately only forces row->body() (a row's fixed seq fields), not
// the device_sql_string `instances` overwriteTrackText()/
// overwriteArtistName()/overwritePlaylistName() write into (title/
// comment/filename/file_path/name) -- those are validated far more
// precisely by pdb_row_writer_string_test.cpp actually reading the
// written text back through the real accessors, and forcing them here
// unconditionally would trip on any row whose *other*, untouched string
// fields simply happen not to be pointing at another real
// device_sql_string (as in this file's own synthetic test fixture).
//
// `cameDamaged` is set for a page that is not its table's own (#568): no
// edit makes one, so the file came with it. What to do, in its own words.
bool reparsesCleanly(const std::string &buffer, bool isExt, std::string &cameDamaged)
{
    try {
        std::istringstream iss(buffer);
        kaitai::kstream ks(&iss);
        Pdb pdb(isExt, &ks);
        if (isExt) {
            // An ext file has none of the table types checked below, so
            // the loop would skip every table and return true having
            // parsed nothing -- a verification that cannot fail, which
            // is worse than none because commit() trusts it. The rows
            // are reached through body_ext(), not body().
            // EVERY ext table, not only the tags one. zeroUnusedSpace()
            // clears the free space between rows on tag_tracks pages too
            // (Shape::ExtOther), so a bad heap_pos or row-start there
            // would destroy tag-to-track assignments -- and a check that
            // walked only the tags tables would wave it through. The
            // point of this function is that a bug in this class never
            // reaches disk; it cannot do that for pages it does not read.
            bool sawARow = false;
            for (const auto &table : *pdb.tables()) {
                forEachDataPage(*table, [&](Pdb::page_t *page) {
                    for (const auto &group : *page->row_groups()) {
                        for (const auto &row : *group->rows()) {
                            if (row->present()) {
                                (void)row->body_ext();  // force the row to actually parse
                                sawARow = true;
                            }
                        }
                    }
                });
            }
            // An ext file that parsed to no rows at all is how a bad
            // edit presents itself, so it is a failure rather than a
            // quiet pass.
            return sawARow;
        }
        for (const auto &table : *pdb.tables()) {
            if (table->type() != Pdb::PAGE_TYPE_TRACKS && table->type() != Pdb::PAGE_TYPE_PLAYLIST_ENTRIES &&
                table->type() != Pdb::PAGE_TYPE_ARTISTS && table->type() != Pdb::PAGE_TYPE_PLAYLIST_TREE) {
                continue;
            }
            forEachDataPage(*table, [&](Pdb::page_t *page) {
                for (const auto &group : *page->row_groups()) {
                    for (const auto &row : *group->rows()) {
                        if (row->present()) {
                            (void)row->body();  // force the row to actually parse
                        }
                    }
                }
            });
        }
        return true;
    } catch (const ForeignPage &e) {
        cameDamaged = e.what();
        return false;
    } catch (const std::exception &) {
        return false;
    }
}

// The work this thread's writers have done (PdbRowWriter::
// workCountsForTesting()).
thread_local PdbRowWriter::WorkCounts workDone;

void countWalk()
{
    ++workDone.tableWalks;
}

void countRow()
{
    ++workDone.rowsVisited;
}

// The buffer as a stream the parser reads where it lies: an
// std::istringstream would copy all of it, which for one row read back
// costs as much as the whole file.
class BufferStreamBuf : public std::streambuf
{
public:
    explicit BufferStreamBuf(const std::string &buffer)
    {
        char *begin = const_cast<char *>(buffer.data());
        setg(begin, begin, begin + buffer.size());
    }

protected:
    pos_type seekoff(off_type offset, std::ios_base::seekdir from, std::ios_base::openmode) override
    {
        const off_type start = from == std::ios_base::beg ? 0 : from == std::ios_base::cur ? gptr() - eback() : egptr() - eback();
        const off_type at = start + offset;
        if (at < 0 || at > egptr() - eback()) {
            return pos_type(off_type(-1));
        }
        setg(eback(), eback() + at, egptr());
        return pos_type(at);
    }
    pos_type seekpos(pos_type position, std::ios_base::openmode which) override
    {
        return seekoff(off_type(position), std::ios_base::beg, which);
    }
};

// The app's parser over the buffer, without a copy of it. The buffer must
// not change while this lives.
struct ParsedBuffer
{
    ParsedBuffer(const std::string &buffer, bool isExt)
        : view(buffer), in(&view), ks(&in), pdb(isExt, &ks)
    {
    }
    BufferStreamBuf view;
    std::istream in;
    kaitai::kstream ks;
    Pdb pdb;
};

// Single rows of the buffer read with the app's parser: one page parsed
// for each, not a table walked.
class PageReader
{
public:
    explicit PageReader(const std::string &buffer)
        : m_parsed(buffer, false)
    {
    }

    // The body of row `row` of page `page` when the page is a data page
    // and the row is present there; nullptr otherwise.
    kaitai::kstruct *presentRow(uint32_t page, uint32_t row)
    {
        Page &held = m_pages[page];
        if (!held.ref) {
            std::string index(4, '\0');
            writeU32LE(index, 0, page);
            held.stream = std::make_unique<kaitai::kstream>(index);
            held.ref = std::make_unique<Pdb::page_ref_t>(held.stream.get(), nullptr, &m_parsed.pdb);
        }
        Pdb::page_t *body = held.ref->body();
        if (!body->is_data_page()) {
            return nullptr;
        }
        auto *groups = body->row_groups();
        if (groups == nullptr || row / 16 >= groups->size()) {
            return nullptr;
        }
        const auto &ref = (*(*groups)[row / 16]->rows())[row % 16];
        return ref->present() ? ref->body() : nullptr;
    }

private:
    struct Page
    {
        std::unique_ptr<kaitai::kstream> stream;
        std::unique_ptr<Pdb::page_ref_t> ref;
    };
    ParsedBuffer m_parsed;
    std::map<uint32_t, Page> m_pages;
};

// Calls visit(body, page, row) for every present row of the table of
// `type`, in table order, the row counted as visited.
void forEachPresentRowAt(const std::string &buffer, Pdb::page_type_t type,
                         const std::function<void(kaitai::kstruct *, uint32_t page, uint32_t row)> &visit)
{
    ParsedBuffer parsed(buffer, false);
    for (const auto &table : *parsed.pdb.tables()) {
        if (table->type() != type) {
            continue;
        }
        countWalk();
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    countRow();
                    if (row->present()) {
                        visit(row->body(), page->page_index(), group->group_index() * 16u + row->row_index());
                    }
                }
            }
        });
    }
}

// The id and the name of a lookup row (artist, genre, label, key,
// artwork); id 0 for a row of another kind.
std::pair<uint32_t, std::string> lookupRowName(kaitai::kstruct *body)
{
    if (auto *artist = dynamic_cast<Pdb::artist_row_t *>(body)) {
        return {artist->id(), sqlText(artist->name())};
    }
    if (auto *genre = dynamic_cast<Pdb::genre_row_t *>(body)) {
        return {genre->id(), sqlText(genre->name())};
    }
    if (auto *label = dynamic_cast<Pdb::label_row_t *>(body)) {
        return {label->id(), sqlText(label->name())};
    }
    if (auto *key = dynamic_cast<Pdb::key_row_t *>(body)) {
        return {key->id(), sqlText(key->name())};
    }
    if (auto *artwork = dynamic_cast<Pdb::artwork_row_t *>(body)) {
        return {artwork->id(), sqlText(artwork->path())};
    }
    return {0, {}};
}

// What findRow() needs to hand back to a caller so it can overwrite
// either the row's presence bit or a fixed-size field inside its body --
// every offset is absolute within the file/buffer.
struct FoundRow
{
    uint32_t pageIndex = 0;
    size_t presentFlagsOffset = 0;
    uint16_t rowIndexBit = 0;
    size_t rowBodyOffset = 0;
};

// Locates the first present row of `wantedType` for which `matches`
// returns true, using the exact same trusted, already-tested parser and
// page-walking helper (forEachDataPage(), pdb_lookup.hpp) the read path
// uses -- against `buffer` (this session's in-memory, possibly
// already-edited copy) rather than a fresh file handle, so a caller
// always sees its own prior edits within the same session.
std::optional<FoundRow> findRow(const std::string &buffer, Pdb::page_type_t wantedType,
                                 const std::function<bool(kaitai::kstruct *)> &matches)
{
    std::optional<FoundRow> found;
    std::istringstream iss(buffer);
    kaitai::kstream ks(&iss);
    Pdb pdb(false, &ks);  // both callers are export.pdb concepts

    for (const auto &table : *pdb.tables()) {
        if (found || table->type() != wantedType) {
            continue;
        }
        countWalk();
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            if (found) {
                return;
            }
            for (const auto &group : *page->row_groups()) {
                if (found) {
                    return;
                }
                for (const auto &row : *group->rows()) {
                    countRow();
                    if (!row->present() || !matches(row->body())) {
                        continue;
                    }
                    FoundRow f;
                    f.pageIndex = page->page_index();
                    f.presentFlagsOffset =
                        static_cast<size_t>(pdb.len_page()) * page->page_index() + static_cast<size_t>(group->base()) - 4;
                    f.rowIndexBit = row->row_index();
                    f.rowBodyOffset = static_cast<size_t>(pdb.len_page()) * page->page_index() + static_cast<size_t>(row->row_base());
                    found = f;
                    return;
                }
            }
        });
    }
    return found;
}

// One playlist_entry row matching a given track id, plus which
// playlist it's in -- what reassignPlaylistMemberships() needs to
// decide repoint-vs-remove per row. Unlike findRow(), collects every
// match in one page-walk rather than stopping at the first.
struct PlaylistEntryMatch
{
    uint32_t playlistId = 0;
    FoundRow row;
};

std::vector<PlaylistEntryMatch> findAllPlaylistEntriesForTrack(const std::string &buffer, uint32_t trackId)
{
    std::vector<PlaylistEntryMatch> matches;
    std::istringstream iss(buffer);
    kaitai::kstream ks(&iss);
    Pdb pdb(false, &ks);  // both callers are export.pdb concepts

    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_PLAYLIST_ENTRIES) {
            continue;
        }
        countWalk();
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    countRow();
                    if (!row->present()) {
                        continue;
                    }
                    auto *e = dynamic_cast<Pdb::playlist_entry_row_t *>(row->body());
                    if (!e || e->track_id() != trackId) {
                        continue;
                    }
                    PlaylistEntryMatch m;
                    m.playlistId = e->playlist_id();
                    m.row.pageIndex = page->page_index();
                    m.row.presentFlagsOffset =
                        static_cast<size_t>(pdb.len_page()) * page->page_index() + static_cast<size_t>(group->base()) - 4;
                    m.row.rowIndexBit = row->row_index();
                    m.row.rowBodyOffset =
                        static_cast<size_t>(pdb.len_page()) * page->page_index() + static_cast<size_t>(row->row_base());
                    matches.push_back(m);
                }
            }
        });
    }
    return matches;
}

// Every present entry of one playlist, in entry_index order, with where
// each row is.
struct PlaylistEntryRow
{
    uint32_t entryIndex = 0;
    uint32_t trackId = 0;
    FoundRow row;
};

std::vector<PlaylistEntryRow> playlistEntriesOf(const std::string &buffer, uint32_t playlistId)
{
    std::vector<PlaylistEntryRow> rows;
    std::istringstream iss(buffer);
    kaitai::kstream ks(&iss);
    Pdb pdb(false, &ks);

    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_PLAYLIST_ENTRIES) {
            continue;
        }
        countWalk();
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    countRow();
                    if (!row->present()) {
                        continue;
                    }
                    auto *e = dynamic_cast<Pdb::playlist_entry_row_t *>(row->body());
                    if (!e || e->playlist_id() != playlistId) {
                        continue;
                    }
                    PlaylistEntryRow r;
                    r.entryIndex = e->entry_index();
                    r.trackId = e->track_id();
                    r.row.pageIndex = page->page_index();
                    r.row.presentFlagsOffset =
                        static_cast<size_t>(pdb.len_page()) * page->page_index() + static_cast<size_t>(group->base()) - 4;
                    r.row.rowIndexBit = row->row_index();
                    r.row.rowBodyOffset =
                        static_cast<size_t>(pdb.len_page()) * page->page_index() + static_cast<size_t>(row->row_base());
                    rows.push_back(r);
                }
            }
        });
    }
    std::stable_sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.entryIndex < b.entryIndex; });
    return rows;
}

// Rows take whole multiples of four bytes of a page's heap: a 23-byte
// playlist-tree row is followed by one byte of padding (#62's reference
// export).
size_t paddedRowSize(size_t bytes)
{
    return (bytes + 3) & ~size_t(3);
}

void appendU32(std::string &out, uint32_t v)
{
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
    }
}

std::string playlistEntryRowBytes(uint32_t entryIndex, uint32_t trackId, uint32_t playlistId)
{
    std::string row;
    appendU32(row, entryIndex);
    appendU32(row, trackId);
    appendU32(row, playlistId);
    return row;
}

// One present playlist_tree row, its fields and its encoded name as they
// are on the page, and where it is.
struct TreeRow
{
    uint32_t parentId = 0;
    uint32_t sortOrder = 0;
    uint32_t id = 0;
    bool isFolder = false;
    std::string name;
    std::string nameBytes;
    FoundRow row;
};

constexpr size_t TreeRowNameOffset = 20;

std::vector<TreeRow> treeRowsOf(const std::string &buffer)
{
    std::vector<TreeRow> rows;
    std::istringstream iss(buffer);
    kaitai::kstream ks(&iss);
    Pdb pdb(false, &ks);
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_PLAYLIST_TREE) {
            continue;
        }
        countWalk();
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    countRow();
                    if (!row->present()) {
                        continue;
                    }
                    auto *t = dynamic_cast<Pdb::playlist_tree_row_t *>(row->body());
                    if (!t) {
                        continue;
                    }
                    TreeRow r;
                    r.parentId = t->parent_id();
                    r.sortOrder = t->sort_order();
                    r.id = t->id();
                    r.isFolder = t->is_folder();
                    r.name = sqlText(t->name());
                    r.row.pageIndex = page->page_index();
                    r.row.presentFlagsOffset =
                        static_cast<size_t>(pdb.len_page()) * page->page_index() + static_cast<size_t>(group->base()) - 4;
                    r.row.rowIndexBit = row->row_index();
                    r.row.rowBodyOffset =
                        static_cast<size_t>(pdb.len_page()) * page->page_index() + static_cast<size_t>(row->row_base());
                    const size_t nameAt = r.row.rowBodyOffset + TreeRowNameOffset;
                    r.nameBytes = buffer.substr(nameAt, readDeviceSqlStringSpan(buffer, nameAt).totalBytes);
                    rows.push_back(r);
                }
            }
        });
    }
    return rows;
}

// The highest id any playlist_tree row has had, deleted rows included, so
// a new playlist never takes the id of one removed earlier.
uint32_t highestPlaylistTreeId(const std::string &buffer)
{
    uint32_t highest = 0;
    const size_t lenPage = readU32LE(buffer, HeaderLenPageOffset);
    const uint32_t numTables = readU32LE(buffer, HeaderNumTablesOffset);
    for (uint32_t t = 0; t < numTables; ++t) {
        const size_t entry = TablesOffset + TableEntrySize * t;
        if (readU32LE(buffer, entry) != PlaylistTreeTableType) {
            continue;
        }
        countWalk();
        const uint32_t lastPage = readU32LE(buffer, entry + 12);
        uint32_t page = readU32LE(buffer, entry + 8);
        std::set<uint32_t> passed;
        while (true) {
            // As forEachDataPage() refuses a chain that comes back.
            if (!passed.insert(page).second) {
                throw std::runtime_error("export.pdb: the pages of table " + std::to_string(PlaylistTreeTableType) + " lead back to page "
                                         + std::to_string(page) + " and never reach the table's last page, "
                                         + std::to_string(lastPage));
            }
            const size_t base = lenPage * page;
            if (base + lenPage > buffer.size()) {
                break;
            }
            if ((static_cast<unsigned char>(buffer[base + 27]) & 0x40) == 0) {
                const uint32_t numRowOffsets = readU32LE(buffer, base + 24) & 0x1FFFu;
                for (uint32_t i = 0; i < numRowOffsets; ++i) {
                    countRow();
                    const size_t groupBase = base + lenPage - (i / 16) * RowGroupSizeBytes;
                    const size_t heap = readU16LE(buffer, groupBase - 6 - 2 * (i % 16));
                    highest = std::max(highest, readU32LE(buffer, base + PageHeaderSize + heap + 12));
                }
            }
            if (page == lastPage) {
                break;
            }
            page = readU32LE(buffer, base + 12);
        }
    }
    return highest;
}

// The byte ranges a row actually uses: its fixed header, and each
// string it points at. Everything else between this row and the next is
// space the format has forgotten about.
//
// A single "the row runs to here" answer is not enough. rekordbox leaves
// a row the space it was first given and moves the name around inside
// it, so an old value can sit *before* the current one as easily as
// after -- 15 real artist names and 2 playlist names survived a pass
// that cleared only the tail of each row.
//
// Every case returns the whole extent, clearing nothing, the moment
// anything fails to add up. Measuring a row short clears bytes it still
// needs: reading key_row's name at genre_row's offset once left the
// catalog unparseable. Erring towards keeping is the only safe
// direction, and the caller's own reparse check is the backstop.
// The live bytes of a tag_row: its fixed header, the device_sql_string
// its name lives in, and the second string ofs_unknown_near points at.
//
// The fixed header is 31 bytes, through ofs_unknown_near at offset 30 --
// NOT 30, which was the first attempt and cost two live bytes per row:
// the ofs_unknown_near byte itself, and the 0x03 empty string it points
// to. 28 rows, 56 bytes, and the names still read back correctly
// afterwards, so no name-level check could have seen it. Found by
// diffing the bytes the pass cleared against the raw file.
//
// When subtype has 0x04 the name offset is a u2 at 0x1e, which occupies
// bytes 30 and 31 and so subsumes ofs_unknown_near; the header is 32
// bytes then and there is no separate unknown string to keep.
std::vector<std::pair<size_t, size_t>> tagRowKeepRanges(const std::string &buffer, size_t rowBase, size_t bound)
{
    const std::vector<std::pair<size_t, size_t>> wholeExtent{{rowBase, bound}};
    if (rowBase + TagRowOfsNameFarOffset + 2 > bound) {
        return wholeExtent;
    }
    const uint16_t subtype = readU16LE(buffer, rowBase + TagRowSubtypeOffset);
    const bool far = (subtype & TagRowFarNameFlag) != 0;
    const size_t header = rowBase + (far ? TagRowOfsNameFarOffset + 2 : TagRowOfsUnknownNearOffset + 1);
    if (header > bound) {
        return wholeExtent;
    }

    std::vector<std::pair<size_t, size_t>> keep{{rowBase, header}};
    // Every string this row owns. A string the row points at but this
    // function forgets is a live byte that gets cleared, so a miss here
    // is silent corruption rather than a missed scrub.
    auto keepStringAt = [&](size_t absOffset) {
        if (absOffset < header || absOffset >= bound) {
            return false;
        }
        const DeviceSqlStringSpan span = readDeviceSqlStringSpan(buffer, absOffset);
        if (span.totalBytes == 0 || absOffset + span.totalBytes > bound) {
            return false;
        }
        keep.emplace_back(absOffset, absOffset + span.totalBytes);
        return true;
    };

    const size_t nameOffset = far ? readU16LE(buffer, rowBase + TagRowOfsNameFarOffset)
                                  : static_cast<size_t>(static_cast<unsigned char>(buffer[rowBase + TagRowOfsNameNearOffset]));
    if (!keepStringAt(rowBase + nameOffset)) {
        return wholeExtent;
    }
    if (!far) {
        const size_t unknownOffset =
            static_cast<size_t>(static_cast<unsigned char>(buffer[rowBase + TagRowOfsUnknownNearOffset]));
        // Absent or unreadable is not a failure: keep the whole row
        // rather than clear a byte this cannot account for.
        if (!keepStringAt(rowBase + unknownOffset)) {
            return wholeExtent;
        }
    }
    return keep;
}

std::vector<std::pair<size_t, size_t>> rowKeepRanges(const std::string &buffer, Pdb::page_type_t pageType,
                                                      size_t rowBase, size_t bound)
{
    std::vector<std::pair<size_t, size_t>> keep;
    const std::vector<std::pair<size_t, size_t>> wholeExtent{{rowBase, bound}};

    auto addString = [&](size_t absOffset, size_t minOffset) {
        // An unused slot points back into the fixed header rather than
        // at a string; there is nothing there to keep.
        if (absOffset < minOffset || absOffset >= bound) {
            return false;
        }
        const DeviceSqlStringSpan span = readDeviceSqlStringSpan(buffer, absOffset);
        if (span.totalBytes == 0 || absOffset + span.totalBytes > bound) {
            return false;
        }
        keep.emplace_back(absOffset, absOffset + span.totalBytes);
        return true;
    };

    try {
        switch (pageType) {
        case Pdb::PAGE_TYPE_TRACKS: {
            const size_t header = rowBase + TrackOfsStringsOffset + TrackStringCount * 2;
            if (header > bound) {
                return wholeExtent;
            }
            keep.emplace_back(rowBase, header);
            for (int i = 0; i < TrackStringCount; ++i) {
                addString(trackStringAbsOffset(buffer, rowBase, i), header);
            }
            break;
        }
        case Pdb::PAGE_TYPE_ARTISTS: {
            const uint16_t subtype = readU16LE(buffer, rowBase + ArtistSubtypeOffset);
            const size_t header =
                rowBase + ((subtype & ArtistSubtypeFarNameFlag) ? ArtistNameOffsetFar + 2 : ArtistNameOffsetNear + 1);
            if (header > bound || !addString(artistNameAbsOffset(buffer, rowBase), header)) {
                return wholeExtent;
            }
            keep.emplace_back(rowBase, header);
            break;
        }
        case Pdb::PAGE_TYPE_ALBUMS: {
            const uint16_t subtype = readU16LE(buffer, rowBase + AlbumSubtypeOffset);
            const size_t header =
                rowBase + ((subtype & AlbumSubtypeFarNameFlag) ? AlbumNameOffsetFar + 2 : AlbumNameOffsetNear + 1);
            if (header > bound || !addString(albumNameAbsOffset(buffer, rowBase), header)) {
                return wholeExtent;
            }
            keep.emplace_back(rowBase, header);
            break;
        }
        case Pdb::PAGE_TYPE_GENRES:
        case Pdb::PAGE_TYPE_LABELS:
        case Pdb::PAGE_TYPE_HISTORY_PLAYLISTS: {
            const size_t header = rowBase + SimpleNameRowNameOffset;
            if (header > bound || !addString(header, header)) {
                return wholeExtent;
            }
            keep.emplace_back(rowBase, header);
            break;
        }
        case Pdb::PAGE_TYPE_PLAYLIST_TREE: {
            const size_t header = rowBase + PlaylistTreeNameOffset;
            if (header > bound || !addString(header, header)) {
                return wholeExtent;
            }
            keep.emplace_back(rowBase, header);
            break;
        }
        case Pdb::PAGE_TYPE_KEYS:
        case Pdb::PAGE_TYPE_COLORS: {
            const size_t header = rowBase + KeyOrColourRowNameOffset;
            if (header > bound || !addString(header, header)) {
                return wholeExtent;
            }
            keep.emplace_back(rowBase, header);
            break;
        }
        default:
            return wholeExtent;
        }
    } catch (const std::exception &) {
        return wholeExtent;
    }
    return keep.empty() ? wholeExtent : keep;
}

}  // namespace

PdbRowWriter::PdbRowWriter(std::string pdbPath, Format format)
    : m_format(format), m_pdbPath(std::move(pdbPath)), m_buffer(readWholeFile(m_pdbPath))
{
    validateLooksLikeRealPdb(m_buffer);
    // Hashed here, before any edit method mutates m_buffer in
    // place -- this is the pristine baseline commit() re-derives a fresh
    // on-disk read against, never m_buffer's later (edited) state.
    m_originalDigest = infrastructure::hashing::Sha256::of(m_buffer);
    WorkCounters::instance().notePdbWriterOpen();
}

bool PdbRowWriter::trackExists(uint32_t trackId) const
{
    return findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
               auto *t = dynamic_cast<Pdb::track_row_t *>(body);
               return t != nullptr && t->id() == trackId;
           }).has_value();
}

bool PdbRowWriter::removeTrack(uint32_t trackId)
{
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!found) {
        return false;
    }
    deleteRowAt(found->pageIndex, found->presentFlagsOffset, found->rowIndexBit);
    return true;
}

std::set<uint32_t> PdbRowWriter::removeTracks(const std::set<uint32_t> &trackIds)
{
    // The first row of each id, as findRow() takes it.
    std::map<uint32_t, FoundRow> rows;
    if (!trackIds.empty()) {
        ParsedBuffer parsed(m_buffer, false);
        for (const auto &table : *parsed.pdb.tables()) {
            if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
                continue;
            }
            countWalk();
            forEachDataPage(*table, [&](Pdb::page_t *page) {
                for (const auto &group : *page->row_groups()) {
                    for (const auto &row : *group->rows()) {
                        countRow();
                        if (!row->present()) {
                            continue;
                        }
                        auto *track = dynamic_cast<Pdb::track_row_t *>(row->body());
                        if (!track || trackIds.count(track->id()) == 0) {
                            continue;
                        }
                        const size_t base = static_cast<size_t>(parsed.pdb.len_page()) * page->page_index();
                        FoundRow found;
                        found.pageIndex = page->page_index();
                        found.presentFlagsOffset = base + static_cast<size_t>(group->base()) - 4;
                        found.rowIndexBit = row->row_index();
                        found.rowBodyOffset = base + static_cast<size_t>(row->row_base());
                        rows.emplace(track->id(), found);
                    }
                }
            });
        }
    }
    std::set<uint32_t> removed;
    for (const auto &[id, row] : rows) {
        deleteRowAt(row.pageIndex, row.presentFlagsOffset, row.rowIndexBit);
        removed.insert(id);
    }
    return removed;
}

size_t PdbRowWriter::copyTrackFieldsIfMissing(uint32_t donorTrackId, uint32_t targetTrackId, bool copyKey,
                                               bool copyTempo, bool copyArtwork)
{
    if (!copyKey && !copyTempo && !copyArtwork) {
        return 0;
    }
    auto donor = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == donorTrackId;
    });
    if (!donor) {
        throw std::runtime_error("no rekordbox track with id=" + std::to_string(donorTrackId));
    }
    auto target = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == targetTrackId;
    });
    if (!target) {
        throw std::runtime_error("no rekordbox track with id=" + std::to_string(targetTrackId));
    }

    // Copies the donor's own already-valid field value/reference
    // directly (e.g. key_id -> the same keys-table row the donor
    // already points at) rather than re-deriving one from a parsed
    // string/double -- simpler and exact, no risk of picking a
    // different keys-table row for an enharmonically-equivalent
    // spelling the way a fresh string parse could.
    // Each field only where the target has none at this moment (0) and the
    // donor has one: an earlier edit in the same save, or the DJ, may
    // have given the kept row its own since the plan was made.
    size_t affected = 0;
    const auto fill = [&](bool wanted, size_t offset) {
        if (!wanted) {
            return;
        }
        const uint32_t value = readU32LE(m_buffer, donor->rowBodyOffset + offset);
        if (value == 0 || readU32LE(m_buffer, target->rowBodyOffset + offset) != 0) {
            return;
        }
        writeU32LE(m_buffer, target->rowBodyOffset + offset, value);
        ++affected;
    };
    fill(copyKey, TrackKeyIdOffset);
    fill(copyTempo, TrackTempoOffset);
    fill(copyArtwork, TrackArtworkIdOffset);
    if (affected > 0) {
        m_editedPageIndices.insert(target->pageIndex);
    }
    return affected;
}

bool PdbRowWriter::setTrackRating(uint32_t trackId, int rating)
{
    // The format documents 0 to 5 stars in one byte. Anything else is a
    // caller bug, and writing it would put a number in the file that no
    // player has a way to render.
    if (rating < 0 || rating > 5) {
        throw std::runtime_error("rekordbox rating must be 0 to 5, got " + std::to_string(rating));
    }
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!found) {
        return false;
    }
    // One byte, already there, in a row that is neither resized nor
    // moved -- the same shape as every other edit in this class.
    m_buffer.at(found->rowBodyOffset + TrackRatingOffset) = static_cast<char>(rating);
    m_editedPageIndices.insert(found->pageIndex);
    return true;
}

std::optional<int> PdbRowWriter::trackRating(uint32_t trackId) const
{
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!found) {
        return std::nullopt;
    }
    return static_cast<int>(static_cast<unsigned char>(m_buffer.at(found->rowBodyOffset + TrackRatingOffset)));
}

bool PdbRowWriter::setTrackPlayCount(uint32_t trackId, int playCount)
{
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!found) {
        return false;
    }
    const int clamped = std::clamp(playCount, 0, 65535);
    writeU16LE(m_buffer, found->rowBodyOffset + TrackPlayCountOffset, static_cast<uint16_t>(clamped));
    m_editedPageIndices.insert(found->pageIndex);
    return true;
}

namespace
{

// Overwrite one of a track row's strings in place -- but only if the slot
// really points at a string. An unused slot points back into the row's
// fixed header (rowKeepRanges above relies on exactly that), and writing
// "a string" there fills header bytes with spaces: sample rate, file size,
// the artist and album ids. The page still parses, so commit()'s reparse
// check passes and the kept track ships with corrupted metadata. ISRC,
// texter, message and mix name -- the slots the anonymizer blanks -- are
// the ones most often unused.
bool overwriteTrackStringIfUsed(std::string &buffer, size_t rowBodyOffset, auto stringIndex, const std::string &text,
                                bool *truncated = nullptr)
{
    const size_t header = rowBodyOffset + TrackOfsStringsOffset + TrackStringCount * 2;
    const size_t absOffset = trackStringAbsOffset(buffer, rowBodyOffset, stringIndex);
    if (absOffset < header || !stringStaysInRowPage(buffer, rowBodyOffset, absOffset)) {
        return false;
    }
    return overwriteDeviceSqlStringInPlace(buffer, absOffset, text, truncated);
}

// A string slot whose offset points past the row header but whose string
// does not stay inside the row's page: one the writer above would refuse.
// Asked of every field before any is written, so a row is changed whole
// or not at all.
bool trackStringLeavesItsPage(const std::string &buffer, size_t rowBodyOffset, auto stringIndex)
{
    const size_t header = rowBodyOffset + TrackOfsStringsOffset + TrackStringCount * 2;
    const size_t absOffset = trackStringAbsOffset(buffer, rowBodyOffset, stringIndex);
    return absOffset >= header && !stringStaysInRowPage(buffer, rowBodyOffset, absOffset);
}

}  // namespace

bool PdbRowWriter::overwriteTrackText(uint32_t trackId, const TrackTextOverride &text)
{
    // The row's path may change.
    dropIndex(Pdb::PAGE_TYPE_TRACKS);
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!found) {
        return false;
    }
    // Every field checked before any of them is written. A row with the
    // title replaced and the comment refused is a row this call has
    // half-changed, and its caller would be told nothing either way,
    // since the return says only whether the row was found.
    if (!isPlainAscii(text.title) || !isPlainAscii(text.comment) || !isPlainAscii(text.filename)
        || !isPlainAscii(text.filePath)) {
        return false;
    }
    // And every field's LOCATION, for the same reason. A slot whose
    // string leaves the page is refused by the write below, and that
    // refusal used to be dropped on the floor: the other fields were
    // written, this returned true, and the anonymizer reported the track
    // scrubbed with its real title still in it.
    for (const auto index : {TrackStringIndexTitle, TrackStringIndexComment, TrackStringIndexFilename,
                             TrackStringIndexFilePath}) {
        if (trackStringLeavesItsPage(m_buffer, found->rowBodyOffset, index)) {
            return false;
        }
    }
    // One count per field that did not fit, so a finished export can say
    // how many of them were too small to carry a whole placeholder.
    // Truncation itself is the contract here (a row cannot grow without
    // reflowing its page), not a fault.
    for (const auto &[index, value] : {std::pair{TrackStringIndexTitle, text.title},
                                       std::pair{TrackStringIndexComment, text.comment},
                                       std::pair{TrackStringIndexFilename, text.filename},
                                       std::pair{TrackStringIndexFilePath, text.filePath}}) {
        bool truncated = false;
        overwriteTrackStringIfUsed(m_buffer, found->rowBodyOffset, index, value, &truncated);
        if (truncated) {
            ++m_truncatedTextFields;
        }
    }
    m_editedPageIndices.insert(found->pageIndex);
    return true;
}

namespace
{

// The ASCII characters a track string slot can take, or nullopt when the
// slot cannot be written: unused (it points back into the row header, see
// overwriteTrackStringIfUsed), or its string leaves the page.
std::optional<size_t> trackStringCapacity(const std::string &buffer, size_t rowBodyOffset, int stringIndex)
{
    const size_t header = rowBodyOffset + TrackOfsStringsOffset + TrackStringCount * 2;
    const size_t absOffset = trackStringAbsOffset(buffer, rowBodyOffset, stringIndex);
    if (absOffset < header || !stringStaysInRowPage(buffer, rowBodyOffset, absOffset)) {
        return std::nullopt;
    }
    const DeviceSqlStringSpan span = readDeviceSqlStringSpan(buffer, absOffset);
    return span.isUtf16 ? span.textCapacityBytes / 2 : span.textCapacityBytes;
}

}  // namespace

std::string trackPathLengthRefusal(const std::string &what, size_t length, size_t capacity)
{
    return "the new " + what + " is " + std::to_string(length) + " characters, and export.pdb stores this track's "
           + what + " in exactly " + std::to_string(capacity)
           + "; it can be pointed at a file only when the new " + what + " has that same length";
}

std::optional<PdbRowWriter::TrackPathCapacity> PdbRowWriter::trackPathCapacity(uint32_t trackId) const
{
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!found) {
        return std::nullopt;
    }
    const auto filename = trackStringCapacity(m_buffer, found->rowBodyOffset, TrackStringIndexFilename);
    const auto filePath = trackStringCapacity(m_buffer, found->rowBodyOffset, TrackStringIndexFilePath);
    if (!filename || !filePath) {
        return std::nullopt;
    }
    return TrackPathCapacity{*filename, *filePath};
}

bool PdbRowWriter::setTrackFilePath(uint32_t trackId, const std::string &filename, const std::string &filePath,
                                    std::string *refusal)
{
    dropIndex(Pdb::PAGE_TYPE_TRACKS);
    const auto refuse = [&](const std::string &why) {
        if (refusal != nullptr) {
            *refusal = why;
        }
        return false;
    };
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!found) {
        return false;
    }
    // Both checked before either is written, like overwriteTrackText():
    // a row with its path replaced and its filename refused names a file
    // under two names.
    if (!isPlainAscii(filename) || !isPlainAscii(filePath)) {
        return refuse("export.pdb takes only plain ASCII in a track's path, and this path is not");
    }
    const auto capacity = trackPathCapacity(trackId);
    if (!capacity) {
        return refuse("this track's path fields in export.pdb cannot be written in place");
    }
    // Exactly the length the field holds, never shorter as well as never
    // longer: the in-place write pads a shorter value with spaces to fill
    // the span (fitAsciiToCapacity), and a path or a file name stored
    // with trailing spaces names another file. The format has no way to
    // store a shorter string in the span it leaves: its length is in its
    // own header, and the bytes after it would be a gap inside the row
    // that nothing documents a player accepting.
    if (filePath.size() != capacity->filePath) {
        return refuse(trackPathLengthRefusal("path", filePath.size(), capacity->filePath));
    }
    if (filename.size() != capacity->filename) {
        return refuse(trackPathLengthRefusal("file name", filename.size(), capacity->filename));
    }
    overwriteTrackStringIfUsed(m_buffer, found->rowBodyOffset, TrackStringIndexFilename, filename);
    overwriteTrackStringIfUsed(m_buffer, found->rowBodyOffset, TrackStringIndexFilePath, filePath);
    m_editedPageIndices.insert(found->pageIndex);
    return true;
}

std::optional<std::size_t> PdbRowWriter::trackAnalyzePathCapacity(uint32_t trackId)
{
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!found) {
        return std::nullopt;
    }
    const auto capacity = trackStringCapacity(m_buffer, found->rowBodyOffset, TrackStringIndexAnalyzePath);
    if (!capacity) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(*capacity);
}

bool PdbRowWriter::setTrackAnalyzePath(uint32_t trackId, const std::string &analyzePath, std::string *refusal)
{
    dropIndex(Pdb::PAGE_TYPE_TRACKS);
    const auto refuse = [&](const std::string &why) {
        if (refusal != nullptr) {
            *refusal = why;
        }
        return false;
    };
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!found) {
        return false;
    }
    if (!isPlainAscii(analyzePath)) {
        return refuse("export.pdb takes only plain ASCII in a track's analysis path, and this one is not");
    }
    const auto capacity = trackStringCapacity(m_buffer, found->rowBodyOffset, TrackStringIndexAnalyzePath);
    if (!capacity) {
        return refuse("this track's analysis path in export.pdb cannot be written in place");
    }
    // Exactly the length the field holds, as setTrackFilePath() writes a
    // path: padded, it would name another file.
    if (analyzePath.size() != *capacity) {
        return refuse(trackPathLengthRefusal("analysis path", analyzePath.size(), *capacity));
    }
    overwriteTrackStringIfUsed(m_buffer, found->rowBodyOffset, TrackStringIndexAnalyzePath, analyzePath);
    m_editedPageIndices.insert(found->pageIndex);
    return true;
}

namespace
{

// UTF-8 to UTF-16 code units, nullopt for bytes that are not valid UTF-8.
// Strict, unlike encodeDeviceSqlString()'s own conversion, which a name of Seabass's own making
// goes through: a comment is the DJ's text (an overlong form, a surrogate, a truncated sequence): refused rather
// than guessed at, see docs/write-path-rules.md.
std::optional<std::u16string> strictUtf16Of(const std::string &utf8)
{
    std::u16string out;
    size_t i = 0;
    while (i < utf8.size()) {
        const auto c = static_cast<unsigned char>(utf8[i]);
        uint32_t cp = 0;
        size_t extra = 0;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            extra = 2;
        } else if ((c & 0xF8) == 0xF0) {
            cp = c & 0x07;
            extra = 3;
        } else {
            return std::nullopt;
        }
        if (i + extra >= utf8.size() && extra > 0) {
            return std::nullopt;  // a sequence cut short by the end
        }
        for (size_t k = 1; k <= extra; ++k) {
            const auto next = static_cast<unsigned char>(utf8[i + k]);
            if ((next & 0xC0) != 0x80) {
                return std::nullopt;
            }
            cp = (cp << 6) | (next & 0x3F);
        }
        const uint32_t minimum[] = {0, 0x80, 0x800, 0x10000};
        if (cp < minimum[extra] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            return std::nullopt;
        }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
        i += extra + 1;
    }
    return out;
}

}  // namespace

namespace
{

constexpr uint32_t TracksTableType = 0;
// Why a comment is refused when the row is not one this writer rebuilds:
// not "no room", which would say a shorter comment fits (#108).
constexpr const char *trackCommentUnwritable =
    "this track's row in export.pdb is not laid out the way rekordbox lays out a track row, so Seabass does not "
    "rewrite it and its comment cannot be written here";
// The fixed part of a track row: everything up to and including its
// twenty-one string offsets. The strings follow it.
constexpr size_t TrackRowHeaderSize = TrackOfsStringsOffset + TrackStringCount * 2;
// track_row.index_shift, the row's index on its page times 0x20.
constexpr size_t TrackIndexShiftOffset = 2;
// What rekordbox leaves after a track row before the next one: 44 to 54
// bytes on the rows of the four exports in tests/fixtures, mostly 48 to
// 52. A row Seabass moves is given the same.
constexpr size_t TrackRowRoom = 48;
// The most a rebuilt row can differ in alignment padding from what was
// measured for it: up to three bytes before each long string, and a row
// has at most the comment, title, file name and path long (#108).
constexpr size_t TrackRowAlignmentSlack = 12;

bool isLongDeviceSqlString(unsigned char lengthAndKind)
{
    return lengthAndKind == 0x40 || lengthAndKind == 0x90;
}

// The track row at `rowBodyOffset` built again with `comment` (an
// encoded DeviceSQL string) as its comment, every other byte of it as it
// was: the 136-byte header with its offsets moved, then each of the
// twenty-one strings in slot order, a long one (long ASCII or UTF-16) on
// a four-byte boundary of the row with zeros before it. That is how
// rekordbox lays out every track row of the four exports in
// tests/fixtures (2,479 rows): strings in slot order, none shared, none
// pointing back into the header, and the 1 to 3 bytes before a long
// string the only gaps.
//
// nullopt when the row is not laid out like that, so that rebuilding it
// could lose or move something nothing here knows about: a slot pointing
// into the header or at a string another slot also names, strings out of
// order or overlapping, or one that leaves the row's page.
std::optional<std::string> trackRowWithComment(const std::string &buffer, size_t rowBodyOffset, const std::string &comment)
{
    if (rowBodyOffset + TrackRowHeaderSize > buffer.size()) {
        return std::nullopt;
    }
    std::string row = buffer.substr(rowBodyOffset, TrackRowHeaderSize);
    size_t previousEnd = TrackRowHeaderSize;
    for (int k = 0; k < TrackStringCount; ++k) {
        const size_t rel = readU16LE(buffer, rowBodyOffset + TrackOfsStringsOffset + static_cast<size_t>(k) * 2);
        const size_t at = rowBodyOffset + rel;
        if (rel < previousEnd || !stringStaysInRowPage(buffer, rowBodyOffset, at)) {
            return std::nullopt;
        }
        previousEnd = rel + readDeviceSqlStringSpan(buffer, at).totalBytes;
        const std::string bytes = k == TrackStringIndexComment ? comment : buffer.substr(at, previousEnd - rel);
        if (isLongDeviceSqlString(static_cast<unsigned char>(bytes.at(0)))) {
            row.resize(paddedRowSize(row.size()), '\0');
        }
        if (row.size() + bytes.size() > 0xFFFF) {
            return std::nullopt;
        }
        writeU16LE(row, TrackOfsStringsOffset + static_cast<size_t>(k) * 2, static_cast<uint16_t>(row.size()));
        row += bytes;
    }
    return row;
}

// Where the row starting at heap offset `heapOffset` of the page at
// `base` must end: at the next row's start, deleted rows included (their
// bytes are free, but nothing here has measured writing into them), or at
// the end of the heap's used part.
size_t rowExtent(const std::string &buffer, size_t base, size_t lenPage, size_t heapOffset)
{
    const uint32_t numRowOffsets = readU32LE(buffer, base + 24) & 0x1FFFu;
    size_t end = readU16LE(buffer, base + 30);
    for (uint32_t i = 0; i < numRowOffsets; ++i) {
        const size_t groupBase = base + lenPage - (i / 16) * RowGroupSizeBytes;
        const size_t other = readU16LE(buffer, groupBase - 6 - 2 * (i % 16));
        if (other > heapOffset && other < end) {
            end = other;
        }
    }
    return end > heapOffset ? end - heapOffset : 0;
}

// Whether the page's own count of its free and used bytes is what its row
// offsets say: every page of rekordbox's adds up (free = heap size - used
// - 2 per row offset - 4 per group of sixteen), and a page that does not
// is one where a new row could be written over a live one.
bool pageAddsUp(const std::string &buffer, size_t base, size_t lenPage)
{
    const uint32_t numRowOffsets = readU32LE(buffer, base + 24) & 0x1FFFu;
    const size_t freeSize = readU16LE(buffer, base + 28);
    const size_t usedSize = readU16LE(buffer, base + 30);
    const size_t groups = numRowOffsets == 0 ? 0 : (numRowOffsets - 1) / 16 + 1;
    if (freeSize + usedSize + 2 * numRowOffsets + 4 * groups != lenPage - PageHeaderSize) {
        return false;
    }
    for (uint32_t i = 0; i < numRowOffsets; ++i) {
        const size_t groupBase = base + lenPage - (i / 16) * RowGroupSizeBytes;
        if (readU16LE(buffer, groupBase - 6 - 2 * (i % 16)) >= usedSize) {
            return false;
        }
    }
    return true;
}

// How many bytes a new row may take on the page at `base`, its row offset
// and a new group's flags paid for: 0 when the page takes no row.
size_t roomForOneRow(const std::string &buffer, size_t base, size_t lenPage)
{
    if (!pageAddsUp(buffer, base, lenPage)) {
        return 0;
    }
    const uint32_t numRowOffsets = readU32LE(buffer, base + 24) & 0x1FFFu;
    if (numRowOffsets + 1 >= 0x7FFu) {
        return 0;
    }
    const size_t cost = 2 + (numRowOffsets % 16 == 0 ? 4 : 0);
    const size_t freeSize = readU16LE(buffer, base + 28);
    return freeSize > cost ? (freeSize - cost) & ~size_t(3) : 0;
}

// Every string of the track row as text, read through the parser the app
// reads a stick with: what a moved row is checked against.
std::optional<std::vector<std::string>> trackStringsOf(const std::string &buffer, uint32_t trackId, size_t *presentRows)
{
    std::istringstream iss(buffer);
    kaitai::kstream ks(&iss);
    Pdb pdb(false, &ks);
    std::optional<std::vector<std::string>> strings;
    *presentRows = 0;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    auto *t = row->present() ? dynamic_cast<Pdb::track_row_t *>(row->body()) : nullptr;
                    if (t == nullptr || t->id() != trackId) {
                        continue;
                    }
                    ++*presentRows;
                    std::vector<std::string> texts;
                    for (auto *s : {t->isrc(), t->texter(), t->unknown_string_2(), t->unknown_string_3(),
                                    t->unknown_string_4(), t->message(), t->kuvo_public(), t->autoload_hot_cues(),
                                    t->unknown_string_5(), t->unknown_string_6(), t->date_added(), t->release_date(),
                                    t->mix_name(), t->unknown_string_7(), t->analyze_path(), t->analyze_date(),
                                    t->comment(), t->title(), t->unknown_string_8(), t->filename(), t->file_path()}) {
                        texts.push_back(sqlText(s));
                    }
                    strings = std::move(texts);
                }
            }
        });
    }
    return strings;
}

}  // namespace

std::optional<PdbRowWriter::TrackCommentCapacity> PdbRowWriter::trackCommentCapacity(uint32_t trackId) const
{
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!found) {
        return std::nullopt;
    }
    return commentCapacityOfRow(found->rowBodyOffset, canStartPage(TracksTableType));
}

std::optional<PdbRowWriter::TrackCommentCapacity> PdbRowWriter::commentCapacityOfRow(size_t rowBodyOffset,
                                                                                     bool newPagePossible) const
{
    // The row without a comment, and so what the comment string may take
    // wherever the row can go: where it is, up to the next row; elsewhere
    // on its page; or on a new page of the track table (#108).
    const auto bare = trackRowWithComment(m_buffer, rowBodyOffset, std::string(1, '\x03'));
    if (!bare) {
        return std::nullopt;
    }
    const size_t lenPage = readU32LE(m_buffer, HeaderLenPageOffset);
    const size_t base = rowBodyOffset / lenPage * lenPage;
    const size_t without = bare->size() - 1 + TrackRowAlignmentSlack;
    size_t room = 0;
    const auto consider = [&](size_t rowBytes, size_t room_after) {
        if (rowBytes >= without + room_after) {
            room = std::max(room, rowBytes - without - room_after);
        }
    };
    consider(rowExtent(m_buffer, base, lenPage, rowBodyOffset - base - PageHeaderSize), 0);
    consider(roomForOneRow(m_buffer, base, lenPage), TrackRowRoom);
    if (newPagePossible) {
        consider((lenPage - PageHeaderSize - 6) & ~size_t(3), TrackRowRoom);
    }
    // Counted as UTF-16, two bytes a character after a four-byte header:
    // the most any comment takes, so plain ASCII fits in it too.
    return TrackCommentCapacity{room >= 4 ? (room - 4) / 2 : 0, true};
}

std::string PdbRowWriter::trackCommentRefusal(const std::string &comment, const TrackCommentCapacity &capacity)
{
    const auto units = strictUtf16Of(comment);
    if (!units) {
        return "the comment is not valid UTF-8 text";
    }
    if (!capacity.utf16 && !isPlainAscii(comment)) {
        return "export.pdb stores this track's comment as plain ASCII, so it cannot hold accented letters or "
               "other characters outside ASCII";
    }
    const size_t length = capacity.utf16 ? units->size() : comment.size();
    if (length > capacity.units) {
        return "export.pdb has room for " + std::to_string(capacity.units) + " characters in this track's comment, "
               + "and the comment is " + std::to_string(length);
    }
    return {};
}

bool PdbRowWriter::canStartPage(uint32_t tableType) const
{
    try {
        // A row too large for the last page is placed on a new one, so
        // placeRows() answers with the checks a new page has to pass.
        const size_t lenPage = readU32LE(m_buffer, HeaderLenPageOffset);
        return !placeRows(tableType, {std::string(lenPage - PageHeaderSize - 8, '\0')}).perNewPage.empty();
    } catch (const std::exception &) {
        return false;
    }
}

bool PdbRowWriter::setTrackComment(uint32_t trackId, const std::string &comment, std::string *refusal)
{
    const auto refuse = [&](const std::string &why) {
        if (refusal != nullptr) {
            *refusal = why;
        }
        return false;
    };
    if (m_format != Format::Export) {
        throw std::logic_error("tracks live in export.pdb");
    }
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!found) {
        return false;
    }
    const auto capacity = trackCommentCapacity(trackId);
    if (!capacity) {
        return refuse(trackCommentUnwritable);
    }
    if (const std::string why = trackCommentRefusal(comment, *capacity); !why.empty()) {
        return refuse(why);
    }
    size_t rowsBefore = 0;
    auto expected = trackStringsOf(m_buffer, trackId, &rowsBefore);
    auto rebuilt = trackRowWithComment(m_buffer, found->rowBodyOffset, encodeDeviceSqlString(comment));
    if (!expected || !rebuilt) {
        return refuse(trackCommentUnwritable);
    }
    if (rowsBefore > 1) {
        // Two present rows carry this id: findRow edits the first, the
        // read-back below compares the last, and a player would show
        // either. Refused with a reason rather than failing the save on
        // the read-back.
        return refuse("export.pdb lists this track in " + std::to_string(rowsBefore)
                      + " rows under one id, so Seabass does not know which one to change");
    }
    // As the readers give it back: they trim what ends a string in blanks.
    std::string readable = comment;
    while (!readable.empty() && (readable.back() == ' ' || readable.back() == '\t' || readable.back() == '\0')) {
        readable.pop_back();
    }
    (*expected)[TrackStringIndexComment] = readable;

    // All of it or none, checked by reading the row back below.
    const std::string bufferBefore = m_buffer;
    const auto editedBefore = m_editedPageIndices;
    const auto appendedBefore = m_appendedPages;
    const auto deletedBefore = m_deletedRowsByPage;
    const auto rowsAddedBefore = m_rowsAdded;
    const auto undo = [&] {
        m_buffer = bufferBefore;
        m_editedPageIndices = editedBefore;
        m_appendedPages = appendedBefore;
        m_deletedRowsByPage = deletedBefore;
        // The moved row is not one commit() is to look for, and what the
        // index learnt of the move (the old row gone, the new one added)
        // is read afresh when next asked.
        m_rowsAdded = rowsAddedBefore;
        dropIndex(TracksTableType);
    };

    const size_t lenPage = readU32LE(m_buffer, HeaderLenPageOffset);
    const size_t base = lenPage * found->pageIndex;
    const size_t heapOffset = found->rowBodyOffset - base - PageHeaderSize;
    if (!pageAddsUp(m_buffer, base, lenPage)) {
        // Its used size is what bounds the row's span below: on a page
        // whose sizes do not add up, a row written over itself could run
        // into the row index or the next page.
        return refuse("export.pdb's page with this track does not add up (its free and used sizes against "
                      "its rows), so Seabass does not change its row");
    }
    const size_t extent = rowExtent(m_buffer, base, lenPage, heapOffset);
    try {
        if (rebuilt->size() <= extent) {
            // It fits where it is (#108): written over itself, the rest of
            // its span up to the next row zeroed, so no byte of the old
            // comment stays behind and nothing else on the page moves.
            std::copy(rebuilt->begin(), rebuilt->end(),
                      m_buffer.begin() + static_cast<std::ptrdiff_t>(found->rowBodyOffset));
            std::fill_n(m_buffer.begin() + static_cast<std::ptrdiff_t>(found->rowBodyOffset + rebuilt->size()),
                        extent - rebuilt->size(), '\0');
            m_editedPageIndices.insert(found->pageIndex);
        } else {
            // Moved, as rekordbox moves a row it rewrites: the old one
            // marked deleted, the new one written with rekordbox's room
            // after it, on the same page when that has the room, otherwise
            // where placeRows() puts a new row of the track table (its last
            // page, or a new page). Rows are found by id, never by where
            // they are, so nothing outside the track table names a place.
            std::string row = *rebuilt;
            row.resize(paddedRowSize(row.size() + TrackRowRoom), '\0');
            const bool samePage = row.size() <= roomForOneRow(m_buffer, base, lenPage);
            const RowPlacement placement = samePage ? RowPlacement{} : placeRows(TracksTableType, {row});
            uint32_t rowIndex = 0;
            if (samePage) {
                rowIndex = readU32LE(m_buffer, base + 24) & 0x1FFFu;
            } else if (placement.onLastPage > 0) {
                const size_t lastBase = lenPage * placement.lastPage;
                if (!pageAddsUp(m_buffer, lastBase, lenPage)) {
                    return refuse("export.pdb's last page of tracks does not add up (its free and used sizes against "
                                  "its rows), so the comment's row cannot be moved there");
                }
                rowIndex = readU32LE(m_buffer, lastBase + 24) & 0x1FFFu;
            }
            writeU16LE(row, TrackIndexShiftOffset, static_cast<uint16_t>(rowIndex * 0x20));
            deleteRowAt(found->pageIndex, found->presentFlagsOffset, found->rowIndexBit);
            if (samePage) {
                size_t next = 0;
                appendRowsToPage(found->pageIndex, {row}, next, 1);
            } else {
                writeRows(placement, {row});
            }
        }
    } catch (const PdbPageFull &e) {
        undo();
        return refuse(std::string("export.pdb has no room to move this track's row: ") + e.what());
    } catch (...) {
        undo();
        throw;
    }
    size_t rowsAfter = 0;
    const auto readBack = trackStringsOf(m_buffer, trackId, &rowsAfter);
    if (!readBack || *readBack != *expected || rowsAfter != rowsBefore) {
        undo();
        throw std::logic_error("export.pdb: the row of track " + std::to_string(trackId)
                               + " did not read back as written with its new comment; nothing was changed");
    }
    return true;
}

bool PdbRowWriter::overwriteTrackExtraText(uint32_t trackId, const TrackExtraTextOverride &text)
{
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!found) {
        return false;
    }
    if (!isPlainAscii(text.isrc) || !isPlainAscii(text.texter) || !isPlainAscii(text.message)
        || !isPlainAscii(text.mixName)) {
        return false;  // all four, before any of them: see overwriteTrackText()
    }
    for (const auto index : {TrackStringIndexIsrc, TrackStringIndexTexter, TrackStringIndexMessage,
                             TrackStringIndexMixName}) {
        if (trackStringLeavesItsPage(m_buffer, found->rowBodyOffset, index)) {
            return false;  // and their locations: see overwriteTrackText()
        }
    }
    // Not counted: these four exist to be emptied, and empty never
    // truncates. Counting them would mean nothing.
    overwriteTrackStringIfUsed(m_buffer, found->rowBodyOffset, TrackStringIndexIsrc, text.isrc);
    overwriteTrackStringIfUsed(m_buffer, found->rowBodyOffset, TrackStringIndexTexter, text.texter);
    overwriteTrackStringIfUsed(m_buffer, found->rowBodyOffset, TrackStringIndexMessage, text.message);
    overwriteTrackStringIfUsed(m_buffer, found->rowBodyOffset, TrackStringIndexMixName, text.mixName);
    m_editedPageIndices.insert(found->pageIndex);
    return true;
}

int PdbRowWriter::overwriteOtherTrackTexts(int *rowsLeftAlone)
{
    *rowsLeftAlone = 0;
    if (m_format != Format::Export) {
        return 0;
    }
    dropIndex(Pdb::PAGE_TYPE_TRACKS);
    int changed = 0;
    for (const TrackText &found : trackTexts(m_buffer)) {
        const bool analysis = found.place == TrackText::AnalysisPath;
        if (found.place == TrackText::FilePath
            || (found.text
                && (analysis ? infrastructure::isUsualAnalysisPath(*found.text)
                             : infrastructure::isUsualTrackText(*found.text)))) {
            continue;
        }
        if (!found.text
            || !overwriteTrackStringIfUsed(m_buffer, found.rowAt, found.place,
                                           analysis ? infrastructure::RemovedAnalysisPath : "")) {
            ++*rowsLeftAlone;
            continue;
        }
        m_editedPageIndices.insert(static_cast<uint32_t>(found.rowAt / readU32LE(m_buffer, HeaderLenPageOffset)));
        ++changed;
    }
    return changed;
}

bool PdbRowWriter::overwriteArtistName(uint32_t artistId, const std::string &text)
{
    dropIndex(Pdb::PAGE_TYPE_ARTISTS);
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_ARTISTS, [&](kaitai::kstruct *body) {
        auto *a = dynamic_cast<Pdb::artist_row_t *>(body);
        return a != nullptr && a->id() == artistId;
    });
    if (!found) {
        return false;
    }
    // Bounded: the name offset is read out of the row, and this is the
    // per-artist pass the anonymizer runs BEFORE the wholesale one that
    // was bounded first. See stringStaysInRowPage().
    const size_t nameAt = artistNameAbsOffset(m_buffer, found->rowBodyOffset);
    if (!stringStaysInRowPage(m_buffer, found->rowBodyOffset, nameAt)) {
        return false;
    }
    bool artistTruncated = false;
    if (!overwriteDeviceSqlStringInPlace(m_buffer, nameAt, text, &artistTruncated)) {
        return false;  // nothing written, so this page is not marked edited
    }
    if (artistTruncated) {
        ++m_truncatedTextFields;
    }
    m_editedPageIndices.insert(found->pageIndex);
    return true;
}

bool PdbRowWriter::overwritePlaylistName(uint32_t playlistId, const std::string &text)
{
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_PLAYLIST_TREE, [&](kaitai::kstruct *body) {
        auto *p = dynamic_cast<Pdb::playlist_tree_row_t *>(body);
        return p != nullptr && p->id() == playlistId;
    });
    if (!found) {
        return false;
    }
    bool playlistTruncated = false;
    if (!overwriteDeviceSqlStringInPlace(m_buffer, found->rowBodyOffset + PlaylistTreeNameOffset, text,
                                         &playlistTruncated)) {
        return false;
    }
    if (playlistTruncated) {
        ++m_truncatedTextFields;
    }
    m_editedPageIndices.insert(found->pageIndex);
    return true;
}

int PdbRowWriter::overwriteAllTagNames(const std::function<std::string(size_t)> &placeholder, int *rowsLeftAlone)
{
    // Counted from the row list below, so every `continue` in the write
    // loop is accounted for without each one having to remember to say
    // so. There are five of them and a sixth is one edit away.
    *rowsLeftAlone = 0;
    if (m_format != Format::ExportExt) {
        return 0;
    }
    std::vector<size_t> rowBodyOffsets;
    {
        std::istringstream iss(m_buffer);
        kaitai::kstream ks(&iss);
        Pdb pdb(true, &ks);
        for (const auto &t : *pdb.tables()) {
            if (t->type_ext() != Pdb::PAGE_TYPE_EXT_TAGS) {
                continue;
            }
            forEachDataPage(*t, [&](Pdb::page_t *page) {
                for (const auto &group : *page->row_groups()) {
                    for (const auto &row : *group->rows()) {
                        if (!row->present()) {
                            continue;
                        }
                        rowBodyOffsets.push_back(static_cast<size_t>(pdb.len_page()) * page->page_index()
                                                 + static_cast<size_t>(row->row_base()));
                    }
                }
            });
        }
    }

    int replaced = 0;
    for (size_t i = 0; i < rowBodyOffsets.size(); ++i) {
        const size_t base = rowBodyOffsets[i];
        if (base + TagRowOfsNameFarOffset + 2 > m_buffer.size()) {
            continue;
        }
        const uint16_t subtype = readU16LE(m_buffer, base + TagRowSubtypeOffset);
        const size_t nameOffset = (subtype & TagRowFarNameFlag) != 0
            ? readU16LE(m_buffer, base + TagRowOfsNameFarOffset)
            : static_cast<size_t>(static_cast<unsigned char>(m_buffer[base + TagRowOfsNameNearOffset]));
        // Bounded to the row's own page, start AND end: nameOffset is a
        // u2 read out of the file and reaches 65535 while a page is 4096
        // bytes, and the string's length is another file-supplied u2.
        // reparsesCleanly() walks only the tags tables, so damage to a
        // neighbouring tag_tracks page would be committed without
        // anything noticing. See stringStaysInRowPage().
        const size_t nameAt = base + nameOffset;
        if (!stringStaysInRowPage(m_buffer, base, nameAt)) {
            continue;
        }
        const DeviceSqlStringSpan span = readDeviceSqlStringSpan(m_buffer, nameAt);
        // Counted only when there was somewhere to write. A
        // device_sql_string with no text capacity takes the overwrite
        // and keeps its bytes, so counting the visit rather than the
        // change would let the anonymizer's `renamed > 0` guard pass,
        // and tools/anonymize_export_ext report "rewrote N tag name(s)",
        // with every real name still in the file.
        if (span.textCapacityBytes == 0) {
            continue;
        }
        // A placeholder this cannot represent is not written and not
        // counted. Every placeholder today is ASCII by construction, so
        // this changes nothing now; what it stops is a future caller
        // handing over a real name and being told it was rewritten.
        bool truncated = false;
        if (!overwriteDeviceSqlStringInPlace(m_buffer, nameAt, placeholder(i), &truncated)) {
            continue;
        }
        // Recorded HERE, beside the write, not in the scan loop above.
        // commit() refuses when this set is empty and its comment relies
        // on "empty means nothing was edited"; filling it while merely
        // looking at rows broke that, so a run where every row was
        // skipped still presented itself as having edited pages. Both
        // callers happen to short-circuit on a zero return today, which
        // is the only reason it did not matter.
        if (truncated) {
            ++m_truncatedTextFields;
        }
        // stringStaysInRowPage() has already refused a zero len_page.
        m_editedPageIndices.insert(static_cast<uint32_t>(base / readU32LE(m_buffer, HeaderLenPageOffset)));
        ++replaced;
    }
    *rowsLeftAlone = static_cast<int>(rowBodyOffsets.size()) - replaced;
    return replaced;
}

int PdbRowWriter::overwriteAllNames(NameTable table, const std::function<std::string(size_t)> &placeholder,
                                    int *rowsLeftAlone)
{
    return overwriteOtherNames(table, nullptr, placeholder, rowsLeftAlone);
}

int PdbRowWriter::emptyExportRecordTexts(int *rowsLeftAlone)
{
    constexpr char EmptyShortText = '\x03';
    *rowsLeftAlone = 0;
    if (m_format != Format::Export) {
        return 0;
    }
    int emptied = 0;
    for (const ExportRecordText &text : exportRecordTexts(m_buffer)) {
        if (!text.at) {
            ++*rowsLeftAlone;
            continue;
        }
        if (text.empty) {
            continue;
        }
        std::fill_n(m_buffer.begin() + static_cast<std::ptrdiff_t>(*text.at), text.length, '\0');
        m_buffer[*text.at] = EmptyShortText;
        m_editedPageIndices.insert(static_cast<uint32_t>(*text.at / readU32LE(m_buffer, HeaderLenPageOffset)));
        ++emptied;
    }
    return emptied;
}

int PdbRowWriter::overwriteTrackLibraryNumbers()
{
    if (m_format != Format::Export) {
        return 0;
    }
    int changed = 0;
    for (const TrackLibraryNumber &track : trackLibraryNumbers(m_buffer)) {
        const bool number = track.number != 0 && track.number != track.trackId;
        const bool database = !infrastructure::isNeutralDatabaseNumber(track.database);
        if (!number && !database) {
            continue;
        }
        if (number) {
            writeU32LE(m_buffer, track.at, track.trackId);
        }
        if (database) {
            writeU32LE(m_buffer, track.databaseAt, infrastructure::NeutralDatabaseNumber);
        }
        m_editedPageIndices.insert(static_cast<uint32_t>(track.at / readU32LE(m_buffer, HeaderLenPageOffset)));
        ++changed;
    }
    return changed;
}

int PdbRowWriter::overwriteOtherNames(NameTable table, const std::function<bool(const std::string &)> &keep,
                                      const std::function<std::string(size_t)> &placeholder, int *rowsLeftAlone)
{
    *rowsLeftAlone = 0;
    // None of these tables exist in an exportExt.pdb, and the check that
    // would rule them out cannot be trusted there: `type` and `type_ext`
    // are the same u4 declared twice under opposite `if:` guards, so on
    // an ext parse `type()` is an absent field reading back as its
    // default rather than as anything this file says. Comparing against
    // it would be comparing against nothing. Refused at the door, the
    // way overwriteAllTagNames() refuses a Format::Export writer.
    if (m_format == Format::ExportExt) {
        return 0;
    }

    Pdb::page_type_t pageType = Pdb::PAGE_TYPE_GENRES;
    switch (table) {
    case NameTable::Genres:
        pageType = Pdb::PAGE_TYPE_GENRES;
        break;
    case NameTable::Albums:
        pageType = Pdb::PAGE_TYPE_ALBUMS;
        break;
    case NameTable::Labels:
        pageType = Pdb::PAGE_TYPE_LABELS;
        break;
    case NameTable::Artists:
        pageType = Pdb::PAGE_TYPE_ARTISTS;
        break;
    case NameTable::Playlists:
        pageType = Pdb::PAGE_TYPE_PLAYLIST_TREE;
        break;
    case NameTable::Keys:
        pageType = Pdb::PAGE_TYPE_KEYS;
        break;
    case NameTable::Colours:
        pageType = Pdb::PAGE_TYPE_COLORS;
        break;
    case NameTable::Histories:
        pageType = Pdb::PAGE_TYPE_HISTORY_PLAYLISTS;
        break;
    case NameTable::Artworks:
        pageType = Pdb::PAGE_TYPE_ARTWORK;
        break;
    }
    dropIndex(pageType);

    // Collect every row first and only then write. Overwriting mutates
    // m_buffer, which is the very thing the parser below is reading, and
    // a name whose replacement shifts nothing still invalidates the
    // kaitai objects holding offsets into it.
    std::vector<FoundRow> rows;
    {
        std::istringstream iss(m_buffer);
        kaitai::kstream ks(&iss);
        Pdb pdb(m_format == Format::ExportExt, &ks);
        for (const auto &t : *pdb.tables()) {
            if (t->type() != pageType) {
                continue;
            }
            forEachDataPage(*t, [&](Pdb::page_t *page) {
                for (const auto &group : *page->row_groups()) {
                    for (const auto &row : *group->rows()) {
                        if (!row->present()) {
                            continue;
                        }
                        FoundRow found;
                        found.pageIndex = page->page_index();
                        found.rowBodyOffset = static_cast<size_t>(pdb.len_page()) * page->page_index()
                            + static_cast<size_t>(row->row_base());
                        rows.push_back(found);
                    }
                }
            });
        }
    }

    int unread = 0;
    if (keep) {
        const UsualName::Kind kind = table == NameTable::Keys ? UsualName::Kind::Key
            : table == NameTable::Colours                     ? UsualName::Kind::Colour
            : table == NameTable::Artworks                    ? UsualName::Kind::Artwork
                                                              : UsualName::Kind::History;
        std::set<size_t> kept;
        for (const UsualName &row : usualNames(m_buffer)) {
            if (row.kind == kind && (!row.name || keep(*row.name))) {
                kept.insert(row.rowAt);
                unread += row.name ? 0 : 1;
            }
        }
        rows.erase(std::remove_if(rows.begin(), rows.end(),
                                  [&kept](const FoundRow &row) { return kept.count(row.rowBodyOffset) > 0; }),
                   rows.end());
    }

    int replaced = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        size_t nameAt = rows[i].rowBodyOffset + SimpleNameRowNameOffset;
        if (table == NameTable::Albums) {
            nameAt = albumNameAbsOffset(m_buffer, rows[i].rowBodyOffset);
        } else if (table == NameTable::Artists) {
            nameAt = artistNameAbsOffset(m_buffer, rows[i].rowBodyOffset);
        } else if (table == NameTable::Playlists) {
            nameAt = rows[i].rowBodyOffset + PlaylistTreeNameOffset;
        } else if (table == NameTable::Keys || table == NameTable::Colours) {
            nameAt = rows[i].rowBodyOffset + KeyOrColourRowNameOffset;
        }
        // Bounded to the row's own page, before anything is written:
        // every one of those offsets is read out of the file. See
        // stringStaysInRowPage().
        if (!stringStaysInRowPage(m_buffer, rows[i].rowBodyOffset, nameAt)) {
            continue;
        }
        // A placeholder this cannot represent is not written, and is
        // counted as left alone rather than as rewritten. Every
        // placeholder today is ASCII by construction, so this changes
        // nothing now; what it stops is a future caller handing over a
        // real name and being told it was rewritten.
        bool truncated = false;
        if (!overwriteDeviceSqlStringInPlace(m_buffer, nameAt, placeholder(i), &truncated)) {
            continue;
        }
        if (truncated) {
            ++m_truncatedTextFields;
        }
        m_editedPageIndices.insert(rows[i].pageIndex);
        ++replaced;
    }
    // Every present row that was not rewritten, whichever check stopped
    // it -- derived rather than incremented at each `continue`, the way
    // overwriteAllTagNames() does it, so a skip added later is counted
    // without anyone remembering to.
    *rowsLeftAlone = static_cast<int>(rows.size()) - replaced + unread;
    return replaced;
}

bool PdbRowWriter::overwriteTagDatabaseNumber(std::uint32_t number)
{
    if (m_format != Format::ExportExt) {
        return false;
    }
    int unknownRows = 0;
    for (const std::size_t at : tagDatabaseNumberPlaces(m_buffer, &unknownRows)) {
        writeU32LE(m_buffer, at, number);
        m_editedPageIndices.insert(static_cast<uint32_t>(at / readU32LE(m_buffer, HeaderLenPageOffset)));
    }
    return unknownRows == 0;
}

int PdbRowWriter::zeroUnusedSpace()
{
    // The ids of deleted rows are among what goes, and with them what the
    // index holds as each table's highest.
    dropIndex();
    struct PageWork
    {
        uint32_t pageIndex = 0;
        // What shape the rows on this page are, decided where the parse
        // flag is still in hand. NOT page->type(): the generated parser
        // assigns m_type only under `if (!is_ext)` and _init() does not
        // initialise it, so reading type() on an ext parse is reading an
        // indeterminate value. PAGE_TYPE_TRACKS is 0, so the likeliest
        // garbage dispatches a tag_row down the track_row branch and
        // computes keep-ranges from 21 offsets that are not there.
        enum class Shape
        {
            Regular,  // an export.pdb page; pageType says which kind
            ExtTags,  // an exportExt.pdb tags page: tag_row
            ExtOther, // any other exportExt.pdb page: shape unknown here
        };
        Shape shape = Shape::Regular;
        Pdb::page_type_t pageType = Pdb::PAGE_TYPE_TRACKS;  // Shape::Regular only
        size_t numRows = 0;
        size_t rowOffsets = 0;  // num_row_offsets: slots ever allocated, valid or not
        size_t groups = 0;
        size_t pageStart = 0;
        size_t lenPage = 0;
        size_t heapStart = 0;   // absolute, first byte a row can occupy
        size_t indexEnd = 0;    // absolute, first byte of the row-index groups
        std::vector<std::pair<size_t, bool>> rows;  // absolute row_base, present
    };
    std::vector<PageWork> work;

    {
        std::istringstream iss(m_buffer);
        kaitai::kstream ks(&iss);
        const bool ext = m_format == Format::ExportExt;
        Pdb pdb(ext, &ks);
        const size_t lenPage = pdb.len_page();
        for (const auto &table : *pdb.tables()) {
            forEachDataPage(*table, [&](Pdb::page_t *page) {
                PageWork w;
                w.pageIndex = page->page_index();
                if (ext) {
                    w.shape = table->type_ext() == Pdb::PAGE_TYPE_EXT_TAGS ? PageWork::Shape::ExtTags
                                                                          : PageWork::Shape::ExtOther;
                } else {
                    w.shape = PageWork::Shape::Regular;
                    w.pageType = page->type();
                }
                const size_t pageStart = lenPage * static_cast<size_t>(w.pageIndex);
                w.heapStart = pageStart + static_cast<size_t>(page->heap_pos());
                const size_t groups = static_cast<size_t>(page->num_row_groups());
                if (groups * RowGroupSizeBytes >= lenPage) {
                    return;  // nonsense geometry: leave the page alone
                }
                // Only the slots the page has allocated take room: every
                // group but the last is a full 0x24 bytes, and the last
                // holds its two flag words and one offset per allocated
                // slot. rekordbox fills the heap right up to that: with
                // the last group counted as full, the end of a live row
                // would pass for index slack and be cleared.
                const size_t lastGroupSlots =
                    std::min<size_t>(16, static_cast<size_t>(page->num_row_offsets()) - (groups - 1) * 16);
                w.indexEnd = pageStart + lenPage - ((groups - 1) * RowGroupSizeBytes + 4 + 2 * lastGroupSlots);
                w.numRows = static_cast<size_t>(page->num_rows());
                w.rowOffsets = static_cast<size_t>(page->num_row_offsets());
                w.groups = groups;
                w.pageStart = pageStart;
                w.lenPage = lenPage;
                // Only the slots the page says it has allocated. The
                // generated parser materialises all 16 row_refs per
                // group whatever num_row_offsets says, so the tail of
                // them hold whatever u2 was left in the index from an
                // earlier, larger page. A leftover value that happens to
                // land inside a live row's heap range becomes a bogus
                // "row start" below, which truncates that row's
                // keep-range -- and everything from there to the next
                // real row, fixed fields, the whole ofs_strings array
                // and every string, is then zeroed as free space.
                //
                // reparsesCleanly() would not catch it: it forces
                // body(), and an all-zero track row still parses. The
                // index-slack loop further down already applies exactly
                // this bound (g * 16 + r < rowOffsets); this loop did
                // not.
                size_t slot = 0;
                for (const auto &group : *page->row_groups()) {
                    for (const auto &row : *group->rows()) {
                        if (slot++ >= w.rowOffsets) {
                            continue;
                        }
                        w.rows.emplace_back(pageStart + static_cast<size_t>(row->row_base()), row->present());
                    }
                }
                work.push_back(std::move(w));
            });
        }
    }

    int zeroed = 0;
    for (auto &page : work) {
        if (page.indexEnd <= page.heapStart || page.indexEnd > m_buffer.size()) {
            continue;
        }
        // A page with no rows left is not a page to skip -- it is a page
        // whose heap is entirely free, still sitting in its table's chain
        // holding the text of everything it used to have. One such
        // playlist page kept a real playlist name through every other
        // pass here.

        // Every row start on the page, live or dead: a row runs until
        // the next one begins, whichever row that is.
        std::vector<size_t> starts;
        starts.reserve(page.rows.size());
        for (const auto &row : page.rows) {
            if (row.first >= page.heapStart && row.first < page.indexEnd) {
                starts.push_back(row.first);
            }
        }
        std::sort(starts.begin(), starts.end());
        starts.erase(std::unique(starts.begin(), starts.end()), starts.end());

        // What the live rows occupy, and therefore what must survive.
        std::vector<std::pair<size_t, size_t>> keep;
        for (const auto &row : page.rows) {
            if (!row.second || row.first < page.heapStart || row.first >= page.indexEnd) {
                continue;
            }
            auto next = std::upper_bound(starts.begin(), starts.end(), row.first);
            const size_t bound = next == starts.end() ? page.indexEnd : *next;
            // An ext page whose row shape this function does not know
            // keeps its whole extent: the free space BETWEEN rows is
            // still cleared, and nothing guesses at bytes inside a row
            // it cannot parse.
            const std::vector<std::pair<size_t, size_t>> spans =
                page.shape == PageWork::Shape::ExtTags  ? tagRowKeepRanges(m_buffer, row.first, bound)
                : page.shape == PageWork::Shape::ExtOther ? std::vector<std::pair<size_t, size_t>>{{row.first, bound}}
                                                          : rowKeepRanges(m_buffer, page.pageType, row.first, bound);
            for (const auto &span : spans) {
                if (span.second > span.first) {
                    keep.emplace_back(span.first, std::min(span.second, bound));
                }
            }
        }
        std::sort(keep.begin(), keep.end());

        // Clear the complement of that, inside the heap only. The page
        // header and the row-index groups are never touched: the index
        // still has to describe which rows are absent.
        size_t cursor = page.heapStart;
        bool touched = false;
        auto clear = [&](size_t from, size_t to) {
            if (to <= from) {
                return;
            }
            std::fill(m_buffer.begin() + static_cast<std::ptrdiff_t>(from),
                      m_buffer.begin() + static_cast<std::ptrdiff_t>(to), '\0');
            zeroed += static_cast<int>(to - from);
            touched = true;
        };
        for (const auto &span : keep) {
            clear(cursor, std::min(span.first, page.indexEnd));
            cursor = std::max(cursor, span.second);
        }
        clear(cursor, page.indexEnd);

        // The row index itself has slack too. Each group has sixteen
        // 2-byte offset slots and the last group is almost never full,
        // so the slots past the end of the index hold whatever was
        // written over them last. A real playlist name survived every
        // pass above by sitting in exactly those bytes, on a page whose
        // last group had four rows in sixteen slots.
        //
        // The end of the index is num_row_offsets, NOT num_rows. The
        // format's own words: num_row_offsets is "the number of row
        // offsets that have ever been allocated, including those that
        // are no longer valid", num_rows is "the number of valid rows
        // currently present". Delete a row from the middle of a page and
        // the two diverge, and every slot between them is a LIVE row's
        // offset. Zeroing those pointed present rows at the start of the
        // heap: the catalog stopped parsing, commit()'s reparse check
        // refused to write it, and the anonymizer reported "failed to
        // commit anonymized export.pdb" -- so on the first real stick
        // this met, every rekordbox title, filename and path came out of
        // the anonymizer completely unscrubbed, and only the byte sweep
        // at the end stopped that export being handed to anybody.
        //
        // Two bounds now, because one of them was wrong for a year: a
        // slot is cleared only when it is past num_row_offsets AND its
        // present bit is clear. Nothing reads such a slot; the used
        // ones, the present flags and the transaction flags are left
        // exactly as they are.
        for (size_t g = 0; g < page.groups; ++g) {
            const size_t groupBase = page.pageStart + page.lenPage - g * RowGroupSizeBytes;
            const size_t presentFlagsOffset = groupBase - 4;
            const uint16_t presentFlags = presentFlagsOffset + 2 <= m_buffer.size()
                                              ? readU16LE(m_buffer, presentFlagsOffset)
                                              : 0xffff;  // unreadable: treat every slot as in use
            for (size_t r = 0; r < 16; ++r) {
                if (g * 16 + r < page.rowOffsets) {
                    continue;
                }
                if ((presentFlags >> r) & 1) {
                    continue;
                }
                const size_t slot = groupBase - 6 - r * 2;
                if (slot < page.indexEnd || slot + 2 > page.pageStart + page.lenPage) {
                    continue;
                }
                if (m_buffer[slot] != '\0' || m_buffer[slot + 1] != '\0') {
                    m_buffer[slot] = '\0';
                    m_buffer[slot + 1] = '\0';
                    zeroed += 2;
                    touched = true;
                }
            }
        }

        if (touched) {
            m_editedPageIndices.insert(page.pageIndex);
        }
    }
    return zeroed;
}

bool PdbRowWriter::repointPlaylistEntry(uint32_t playlistId, uint32_t oldTrackId, uint32_t newTrackId)
{
    dropIndex(Pdb::PAGE_TYPE_PLAYLIST_ENTRIES);
    auto found = findRow(m_buffer, Pdb::PAGE_TYPE_PLAYLIST_ENTRIES, [&](kaitai::kstruct *body) {
        auto *e = dynamic_cast<Pdb::playlist_entry_row_t *>(body);
        return e != nullptr && e->playlist_id() == playlistId && e->track_id() == oldTrackId;
    });
    if (!found) {
        return false;
    }
    writeU32LE(m_buffer, found->rowBodyOffset + PlaylistEntryTrackIdOffset, newTrackId);
    m_editedPageIndices.insert(found->pageIndex);
    return true;
}

size_t PdbRowWriter::reassignPlaylistMemberships(uint32_t oldTrackId, uint32_t newTrackId)
{
    dropIndex(Pdb::PAGE_TYPE_PLAYLIST_ENTRIES);
    auto oldEntries = findAllPlaylistEntriesForTrack(m_buffer, oldTrackId);
    if (oldEntries.empty()) {
        return 0;
    }

    std::set<uint32_t> newTrackAlreadyIn;
    for (const auto &m : findAllPlaylistEntriesForTrack(m_buffer, newTrackId)) {
        newTrackAlreadyIn.insert(m.playlistId);
    }

    size_t affected = 0;
    for (const auto &m : oldEntries) {
        if (newTrackAlreadyIn.count(m.playlistId)) {
            // newTrackId is already in this playlist -- just drop the
            // oldTrackId entry rather than create a duplicate.
            deleteRowAt(m.row.pageIndex, m.row.presentFlagsOffset, m.row.rowIndexBit);
        } else {
            writeU32LE(m_buffer, m.row.rowBodyOffset + PlaylistEntryTrackIdOffset, newTrackId);
            // If oldTrackId somehow had more than one entry in the same
            // playlist, don't repoint the second one too -- one is
            // enough to preserve membership, the rest would be dupes.
            newTrackAlreadyIn.insert(m.playlistId);
        }
        m_editedPageIndices.insert(m.row.pageIndex);
        ++affected;
    }
    return affected;
}

namespace
{

struct TagLink
{
    uint32_t page = 0;
    size_t presentFlagsOffset = 0;
    uint16_t bit = 0;
    size_t row = 0;
    uint32_t trackId = 0;
    uint32_t tagId = 0;
    bool present = true;
};

// Every present row of the table of tagged tracks, from the bytes: the parser
// asks nothing of a page it is led to, and a write in the wrong place is
// worse than none. Throws TagLinksUnknown for whatever differs from the
// exports seen.
std::vector<TagLink> tagLinksOf(const std::string &buffer)
{
    const auto unknown = [](const std::string &what) { return TagLinksUnknown("the table of tagged tracks: " + what); };
    const size_t lenPage = readU32LE(buffer, HeaderLenPageOffset);
    const uint32_t numTables = readU32LE(buffer, HeaderNumTablesOffset);
    if (TablesOffset + TableEntrySize * static_cast<size_t>(numTables) > lenPage) {
        throw unknown("more tables than the first page holds");
    }
    std::optional<size_t> table;
    for (uint32_t t = 0; t < numTables; ++t) {
        const size_t entry = TablesOffset + TableEntrySize * t;
        if (readU32LE(buffer, entry) == TagTracksTableType) {
            if (table) {
                throw unknown("listed twice");
            }
            table = entry;
        }
    }
    if (!table) {
        throw unknown("not in the file");
    }
    const uint32_t last = readU32LE(buffer, *table + 12);
    const size_t pages = buffer.size() / lenPage;
    std::vector<TagLink> links;
    std::set<uint32_t> passed;
    std::set<size_t> rowsSeen;
    for (uint32_t page = readU32LE(buffer, *table + 8);;) {
        const std::string at = "page " + std::to_string(page);
        if (page == 0 || page >= pages) {
            throw unknown(at + " is not in the file");
        }
        if (!passed.insert(page).second) {
            throw unknown(at + " comes twice");
        }
        const size_t base = lenPage * page;
        if (readU32LE(buffer, base + 4) != page || readU32LE(buffer, base + 8) != TagTracksTableType) {
            throw unknown(at + " is a page of something else");
        }
        const uint32_t counts = readU32LE(buffer, base + 24);
        if ((counts >> 24 & 0x40) != 0) {
            // Only a table's first page holds no rows.
            if (passed.size() > 1) {
                throw unknown(at + " holds no rows");
            }
        } else {
            const uint32_t places = counts & 0x1FFFu;
            const size_t rowIndexSize = 2 * static_cast<size_t>(places) + 4 * ((static_cast<size_t>(places) + 15) / 16);
            const size_t rowsEnd = PageHeaderSize + readU16LE(buffer, base + 30);
            if (rowsEnd + rowIndexSize > lenPage) {
                throw unknown(at + " says it has more rows than fit on it");
            }
            uint32_t present = 0;
            for (uint32_t place = 0; place < places; ++place) {
                const size_t groupEnd = base + lenPage - static_cast<size_t>(place / 16) * RowGroupSizeBytes;
                const auto bit = static_cast<uint16_t>(place % 16);
                if ((readU16LE(buffer, groupEnd - 4) >> bit & 1) == 0) {
                    continue;
                }
                ++present;
                const size_t inPage = PageHeaderSize + readU16LE(buffer, groupEnd - 6 - 2 * static_cast<size_t>(bit));
                const size_t row = base + inPage;
                if (inPage + TagTrackRowSize > rowsEnd || !rowsSeen.insert(row).second || readU32LE(buffer, row) != 0
                    || readU32LE(buffer, row + 12) != 3) {
                    throw unknown("row " + std::to_string(place) + " of " + at + " does not read");
                }
                links.push_back({page, groupEnd - 4, bit, row, readU32LE(buffer, row + TagTrackTrackIdOffset),
                                 readU32LE(buffer, row + TagTrackTagIdOffset)});
            }
            if (present != (counts >> 13 & 0x7FFu)) {
                throw unknown(at + " counts other rows than it has");
            }
        }
        if (page == last) {
            return links;
        }
        page = readU32LE(buffer, base + 12);
    }
}

}  // namespace

std::set<uint32_t> PdbRowWriter::taggedTracks() const
{
    std::set<uint32_t> tracks;
    if (m_format == Format::ExportExt) {
        for (const TagLink &link : tagLinksOf(m_buffer)) {
            tracks.insert(link.trackId);
        }
    }
    return tracks;
}

size_t PdbRowWriter::moveTagLinks(const std::vector<std::pair<uint32_t, std::optional<uint32_t>>> &moves)
{
    if (m_format != Format::ExportExt) {
        return 0;
    }
    std::vector<TagLink> links = tagLinksOf(m_buffer);
    size_t changed = 0;
    for (const auto &[from, to] : moves) {
        if (from == to) {
            continue;
        }
        std::set<uint32_t> has;
        for (const TagLink &link : links) {
            if (to && link.present && link.trackId == *to) {
                has.insert(link.tagId);
            }
        }
        for (TagLink &link : links) {
            if (!link.present || link.trackId != from) {
                continue;
            }
            if (to && has.insert(link.tagId).second) {
                writeU32LE(m_buffer, link.row + TagTrackTrackIdOffset, *to);
                m_editedPageIndices.insert(link.page);
                link.trackId = *to;
            } else {
                deleteRowAt(link.page, link.presentFlagsOffset, link.bit);
                link.present = false;
            }
            ++changed;
        }
    }
    return changed;
}

PdbRowWriter::RowAt PdbRowWriter::rowAt(uint32_t pageIndex, size_t presentFlagsOffset, uint16_t bit) const
{
    // The row's index: its group (counted from the page end, 0x24 bytes
    // each, flags 4 bytes before the group's base) times sixteen plus bit.
    const size_t pageEnd = static_cast<size_t>(readU32LE(m_buffer, HeaderLenPageOffset)) * (static_cast<size_t>(pageIndex) + 1);
    return {pageIndex, static_cast<uint32_t>((pageEnd - (presentFlagsOffset + 4)) / RowGroupSizeBytes) * 16 + bit};
}

void PdbRowWriter::deleteRowAt(uint32_t pageIndex, size_t presentFlagsOffset, uint16_t bit)
{
    const size_t lenPage = readU32LE(m_buffer, HeaderLenPageOffset);
    const size_t base = lenPage * pageIndex;
    uint16_t present = readU16LE(m_buffer, presentFlagsOffset);
    const uint16_t mask = static_cast<uint16_t>(1u << bit);
    m_editedPageIndices.insert(pageIndex);
    if ((present & mask) == 0) {
        return;
    }
    writeU16LE(m_buffer, presentFlagsOffset, static_cast<uint16_t>(present & ~mask));
    // A row that was present no longer is: whatever the index said of it
    // goes, and is read afresh when next asked.
    dropIndex(readU32LE(m_buffer, base + 8));
    // num_rows is the 11 bits above num_row_offsets' 13; the fourth byte
    // is page_flags.
    uint32_t word = readU32LE(m_buffer, base + 24);
    const uint32_t numRows = (word >> 13) & 0x7FFu;
    if (numRows > 0) {
        word = (word & ~(0x7FFu << 13)) | ((numRows - 1) << 13);
    }
    word |= 0x10u << 24;
    writeU32LE(m_buffer, base + 24, word);
    const RowAt at = rowAt(pageIndex, presentFlagsOffset, bit);
    m_deletedRowsByPage[pageIndex].insert(at.row);
    // A row this writer added and now deleted is not one commit() looks for.
    if (const auto added = m_rowsAdded.find(readU32LE(m_buffer, base + 8)); added != m_rowsAdded.end()) {
        added->second.erase(at);
    }
}

size_t PdbRowWriter::removePlaylistEntry(uint32_t playlistId, uint32_t trackId)
{
    size_t removed = 0;
    for (const auto &m : findAllPlaylistEntriesForTrack(m_buffer, trackId)) {
        if (m.playlistId != playlistId) {
            continue;
        }
        deleteRowAt(m.row.pageIndex, m.row.presentFlagsOffset, m.row.rowIndexBit);
        ++removed;
    }
    return removed;
}

size_t PdbRowWriter::removePlaylistEntries(uint32_t playlistId, const std::set<uint32_t> &trackIds)
{
    const auto rows = playlistEntriesOf(m_buffer, playlistId);
    std::vector<uint32_t> keep;
    size_t removed = 0;
    for (const auto &e : rows) {
        if (trackIds.count(e.trackId)) {
            ++removed;
        } else {
            keep.push_back(e.trackId);
        }
    }
    if (removed == 0) {
        return 0;
    }
    rewritePlaylistEntries(playlistId, keep);
    return removed;
}

size_t PdbRowWriter::appendPlaylistEntries(uint32_t playlistId, const std::vector<uint32_t> &trackIds)
{
    uint32_t highestIndex = 0;
    std::set<uint32_t> already;
    const std::multiset<uint32_t> *entered = nullptr;
    if (m_indexed && m_format == Format::Export) {
        const EntryTableIndex &entries = entryIndex();
        if (const auto found = entries.byPlaylist.find(playlistId); found != entries.byPlaylist.end()) {
            highestIndex = found->second.highestEntryIndex;
            entered = &found->second.trackIds;
        }
    } else {
        for (const auto &e : playlistEntriesOf(m_buffer, playlistId)) {
            highestIndex = std::max(highestIndex, e.entryIndex);
            already.insert(e.trackId);
        }
    }
    std::vector<uint32_t> adding;
    for (const uint32_t id : trackIds) {
        if ((entered == nullptr || !entered->contains(id)) && already.insert(id).second) {
            adding.push_back(id);
        }
    }
    if (adding.empty()) {
        return 0;
    }
    std::vector<std::string> rows;
    for (size_t i = 0; i < adding.size(); ++i) {
        rows.push_back(playlistEntryRowBytes(highestIndex + 1 + static_cast<uint32_t>(i), adding[i], playlistId));
    }
    writeRows(placeRows(PlaylistEntriesTableType, rows), rows);
    return adding.size();
}

PdbRowWriter::RowPlacement PdbRowWriter::placeRows(uint32_t tableType, const std::vector<std::string> &rows) const
{
    const size_t lenPage = readU32LE(m_buffer, HeaderLenPageOffset);
    const uint32_t numTables = readU32LE(m_buffer, HeaderNumTablesOffset);
    std::optional<size_t> tableEntry;
    for (uint32_t t = 0; t < numTables; ++t) {
        const size_t entry = TablesOffset + TableEntrySize * t;
        if (readU32LE(m_buffer, entry) == tableType) {
            tableEntry = entry;
        }
    }
    if (!tableEntry) {
        throw std::runtime_error("export.pdb has no table of type " + std::to_string(tableType));
    }
    RowPlacement placement;
    placement.tableEntry = *tableEntry;
    placement.tableType = tableType;
    placement.lastPage = readU32LE(m_buffer, *tableEntry + 12);
    const size_t base = lenPage * placement.lastPage;
    if (base + lenPage > m_buffer.size() || readU32LE(m_buffer, base + 8) != tableType) {
        throw std::runtime_error("export.pdb's last page of table " + std::to_string(tableType) + " is not a page of that table");
    }
    if (rows.empty()) {
        return placement;
    }
    // A table holding no rows yet ends at its index page, which takes none.
    const bool lastIsDataPage = (static_cast<unsigned char>(m_buffer[base + 27]) & 0x40) == 0;
    if (lastIsDataPage) {
        const uint32_t numRowOffsets = readU32LE(m_buffer, base + 24) & 0x1FFFu;
        const uint16_t freeSize = readU16LE(m_buffer, base + 28);
        if (rowsFitting(numRowOffsets, freeSize, rows, 0) == rows.size()) {
            placement.onLastPage = rows.size();
            return placement;
        }
    }
    // rekordbox starts a new page for rows that do not all fit on the
    // last one, even when some would: given 34 entries and a last page
    // with room for 12, it put all 34 on a new page (#62's reference
    // export). Each new page is filled before the next is started.
    const uint16_t freshFree = static_cast<uint16_t>(lenPage - PageHeaderSize);
    for (size_t next = 0; next < rows.size();) {
        const size_t fit = rowsFitting(0, freshFree, rows, next);
        if (fit == 0) {
            throw PdbPageFull("export.pdb: a row of " + std::to_string(rows[next].size()) + " bytes does not fit on a page");
        }
        placement.perNewPage.push_back(fit);
        next += fit;
    }
    const uint32_t candidate = readU32LE(m_buffer, *tableEntry + 4);
    if (readU32LE(m_buffer, base + 12) != candidate) {
        throw PdbPageFull("export.pdb's last page of table " + std::to_string(tableType)
                          + " does not lead to the table's empty candidate page ("
                          + std::to_string(readU32LE(m_buffer, base + 12)) + " vs " + std::to_string(candidate)
                          + "); not starting a new page there");
    }
    // The candidate is a page nothing uses yet: past the end of the file
    // on the sticks surveyed, a page of zeros inside it on a fresh export.
    const size_t candidateBase = lenPage * candidate;
    if (candidateBase < m_buffer.size()) {
        const auto first = m_buffer.begin() + static_cast<std::ptrdiff_t>(candidateBase);
        const auto last = m_buffer.begin() + static_cast<std::ptrdiff_t>(std::min(candidateBase + lenPage, m_buffer.size()));
        if (std::any_of(first, last, [](char c) { return c != '\0'; })) {
            throw PdbPageFull("export.pdb's empty candidate page " + std::to_string(candidate)
                              + " is not empty; not starting a new page there");
        }
    }
    return placement;
}

size_t PdbRowWriter::rowsFitting(uint32_t numRowOffsets, uint16_t freeSize, const std::vector<std::string> &rows, size_t from)
{
    size_t fit = 0;
    size_t used = 0;
    while (from + fit < rows.size() && numRowOffsets + fit < 0x7FFu) {
        const size_t cost = paddedRowSize(rows[from + fit].size()) + 2 + ((numRowOffsets + fit) % 16 == 0 ? 4 : 0);
        if (used + cost > freeSize) {
            break;
        }
        used += cost;
        ++fit;
    }
    return fit;
}

void PdbRowWriter::writeRows(const RowPlacement &placement, const std::vector<std::string> &rows)
{
    size_t next = 0;
    if (placement.onLastPage > 0) {
        appendRowsToPage(placement.lastPage, rows, next, placement.onLastPage);
    }
    for (const size_t count : placement.perNewPage) {
        appendRowsToPage(startPage(placement.tableEntry, placement.tableType), rows, next, count);
    }
}

uint32_t PdbRowWriter::startPage(size_t tableEntry, uint32_t tableType)
{
    // As rekordbox started page 54 in #62's reference export: the table's
    // empty candidate becomes its last page, pointing at the file's next
    // unused page, which becomes the new candidate; next_unused_page moves
    // one on. The old last page already points at the candidate. When the
    // old last page is the table's index page (a table with no rows yet),
    // the index page also names the new page as its first data page.
    const size_t lenPage = readU32LE(m_buffer, HeaderLenPageOffset);
    const uint32_t oldLast = readU32LE(m_buffer, tableEntry + 12);
    const uint32_t page = readU32LE(m_buffer, tableEntry + 4);
    const uint32_t nextUnused = readU32LE(m_buffer, HeaderNextUnusedPageOffset);
    const size_t base = lenPage * page;
    keepPageForUndo(page);
    keepBytesForUndo(tableEntry, TableEntrySize);
    keepBytesForUndo(HeaderNextUnusedPageOffset, 4);
    keepPageForUndo(oldLast);
    if (m_buffer.size() < base + lenPage) {
        // A page past the end grows the file; any page in between stays
        // zeros, as a write past the end of a file leaves it.
        m_buffer.resize(base + lenPage, '\0');
    }
    writeU32LE(m_buffer, base + 4, page);
    writeU32LE(m_buffer, base + 8, tableType);
    writeU32LE(m_buffer, base + 12, nextUnused);
    writeU32LE(m_buffer, base + 24, 0x24u << 24);
    writeU16LE(m_buffer, base + 28, static_cast<uint16_t>(lenPage - PageHeaderSize));
    writeU16LE(m_buffer, base + 30, 0);
    writeU32LE(m_buffer, tableEntry + 4, nextUnused);
    writeU32LE(m_buffer, tableEntry + 12, page);
    writeU32LE(m_buffer, HeaderNextUnusedPageOffset, nextUnused + 1);
    const size_t oldBase = lenPage * oldLast;
    if ((static_cast<unsigned char>(m_buffer[oldBase + 27]) & 0x40) != 0) {
        writeU32LE(m_buffer, oldBase + IndexFirstDataPageOffset, page);
    }
    markEdited(page);
    return page;
}

void PdbRowWriter::appendRowsToPage(uint32_t pageIndex, const std::vector<std::string> &rows, size_t &next, size_t count)
{
    const size_t lenPage = readU32LE(m_buffer, HeaderLenPageOffset);
    const size_t base = lenPage * pageIndex;
    keepPageForUndo(pageIndex);
    uint32_t numRowOffsets = readU32LE(m_buffer, base + 24) & 0x1FFFu;
    const uint32_t firstRow = numRowOffsets;
    const size_t firstOfRows = next;
    uint32_t numRows = (readU32LE(m_buffer, base + 24) >> 13) & 0x7FFu;
    uint16_t freeSize = readU16LE(m_buffer, base + 28);
    uint16_t usedSize = readU16LE(m_buffer, base + 30);
    const uint32_t tableType = readU32LE(m_buffer, base + 8);
    // A slot at or past num_row_offsets in the last group can have its
    // present bit set: the parser reads every slot of a group whose bit is
    // set, and so did the index when it was built. The rows written here
    // take such slots, and whatever the index learnt of the row a slot
    // held before is then wrong, as is its idea of the order the rows come
    // in; that part of the index is read afresh when next asked.
    if (numRowOffsets % 16 != 0) {
        const uint16_t present = readU16LE(m_buffer, base + lenPage - (numRowOffsets / 16) * RowGroupSizeBytes - 4);
        if ((present >> (numRowOffsets % 16)) != 0) {
            if (m_undo) {
                m_undo->tablesIndexed.insert(tableType);
            }
            dropIndex(tableType);
        }
    }

    // rekordbox adds entries one transaction each, so after a batch the
    // page names only the last row: transaction (1, that row) and its
    // transaction flag alone, every other group's cleared (34 rows added
    // in #62's reference export, one row on the fixture's pages).
    const size_t groupsBefore = numRowOffsets == 0 ? 0 : (numRowOffsets - 1) / 16 + 1;
    for (size_t g = 0; g < groupsBefore; ++g) {
        writeU16LE(m_buffer, base + lenPage - g * RowGroupSizeBytes - 2, 0);
    }
    for (size_t k = 0; k < count; ++k, ++next) {
        const uint32_t i = numRowOffsets;
        const size_t r = i % 16;
        const size_t groupBase = base + lenPage - (i / 16) * RowGroupSizeBytes;
        if (r == 0) {
            writeU16LE(m_buffer, groupBase - 4, 0);
            writeU16LE(m_buffer, groupBase - 2, 0);
        }
        const size_t heapOffset = usedSize;
        const std::string &row = rows[next];
        const size_t size = paddedRowSize(row.size());
        std::copy(row.begin(), row.end(), m_buffer.begin() + static_cast<std::ptrdiff_t>(base + PageHeaderSize + heapOffset));
        std::fill_n(m_buffer.begin() + static_cast<std::ptrdiff_t>(base + PageHeaderSize + heapOffset + row.size()),
                    size - row.size(), '\0');
        writeU16LE(m_buffer, groupBase - 6 - 2 * r, static_cast<uint16_t>(heapOffset));
        writeU16LE(m_buffer, groupBase - 4, static_cast<uint16_t>(readU16LE(m_buffer, groupBase - 4) | (1u << r)));
        freeSize = static_cast<uint16_t>(freeSize - (size + 2 + (r == 0 ? 4 : 0)));
        usedSize = static_cast<uint16_t>(usedSize + size);
        ++numRowOffsets;
        ++numRows;
    }
    const uint32_t last = numRowOffsets - 1;
    const size_t lastFlags = base + lenPage - (last / 16) * RowGroupSizeBytes - 2;
    writeU16LE(m_buffer, lastFlags, static_cast<uint16_t>(1u << (last % 16)));
    // num_row_offsets (13 bits) and num_rows (11 bits) share three bytes
    // with page_flags as the fourth, which is kept.
    const uint32_t flagsByte = readU32LE(m_buffer, base + 24) & 0xFF000000u;
    writeU32LE(m_buffer, base + 24, flagsByte | (numRows << 13) | numRowOffsets);
    writeU16LE(m_buffer, base + 28, freeSize);
    writeU16LE(m_buffer, base + 30, usedSize);
    writeU16LE(m_buffer, base + 32, 1);
    writeU16LE(m_buffer, base + 34, static_cast<uint16_t>(last));
    markEdited(pageIndex);
    markAppended(pageIndex);
    for (size_t k = 0; k < count; ++k) {
        const RowAt at{pageIndex, firstRow + static_cast<uint32_t>(k)};
        if (m_rowsAdded[tableType].insert(at).second && m_undo) {
            m_undo->rowsAdded.emplace_back(tableType, at);
        }
    }
    indexRowsAdded(pageIndex, tableType, firstRow, rows, firstOfRows, count);
}

std::vector<PdbRowWriter::TreeRowSlot> PdbRowWriter::siblingsOf(const std::string &buffer, uint32_t parentId)
{
    std::vector<TreeRow> level;
    for (const auto &r : treeRowsOf(buffer)) {
        if (r.parentId == parentId) {
            level.push_back(r);
        }
    }
    std::stable_sort(level.begin(), level.end(), [](const auto &a, const auto &b) { return a.sortOrder < b.sortOrder; });
    std::vector<TreeRowSlot> slots;
    for (const auto &r : level) {
        slots.push_back({r.id, r.parentId, r.isFolder, r.nameBytes});
    }
    return slots;
}

std::string PdbRowWriter::treeRowBytes(const TreeRowSlot &slot, uint32_t sortOrder)
{
    // parent_id, a field rekordbox always leaves 0, sort_order, id,
    // is_folder, then the name.
    std::string row;
    appendU32(row, slot.parentId);
    appendU32(row, 0);
    appendU32(row, sortOrder);
    appendU32(row, slot.id);
    appendU32(row, slot.isFolder ? 1 : 0);
    return row + slot.nameBytes;
}

bool PdbRowWriter::trackInAnyPlaylist(uint32_t trackId) const
{
    return !findAllPlaylistEntriesForTrack(m_buffer, trackId).empty();
}

std::set<uint32_t> PdbRowWriter::playlistsHolding(uint32_t trackId) const
{
    std::set<uint32_t> playlists;
    for (const auto &m : findAllPlaylistEntriesForTrack(m_buffer, trackId)) {
        playlists.insert(m.playlistId);
    }
    return playlists;
}

std::map<uint32_t, std::set<uint32_t>> PdbRowWriter::playlistsHoldingAnyOf(const std::set<uint32_t> &trackIds) const
{
    std::map<uint32_t, std::set<uint32_t>> playlists;
    if (trackIds.empty()) {
        return playlists;
    }
    forEachPresentRowAt(m_buffer, Pdb::PAGE_TYPE_PLAYLIST_ENTRIES, [&](kaitai::kstruct *body, uint32_t, uint32_t) {
        const auto *entry = dynamic_cast<Pdb::playlist_entry_row_t *>(body);
        if (entry && trackIds.count(entry->track_id()) > 0) {
            playlists[entry->playlist_id()].insert(entry->track_id());
        }
    });
    return playlists;
}

std::vector<PdbRowWriter::TrackPathRow> PdbRowWriter::trackPathRows() const
{
    std::vector<TrackPathRow> rows;
    std::vector<uint32_t> genreIds;  // each row's genre_id, named once the genres are read
    std::map<uint32_t, std::string> genres;
    // A damaged genres table makes every row's genre unreadable, nothing
    // else: the paths, comments and ratings are read as ever (#370). Every
    // row's, on purpose, not only the damaged one's: a genre_id of 0 is not
    // known to be "none" for an edit either, since writing a genre needs the
    // whole table, and a per-row skip would let an edit over a damaged
    // table fail its save, and every save after it.
    bool genresRead = true;
    const bool newPagePossible = m_format == Format::Export && canStartPage(TracksTableType);
    std::istringstream iss(m_buffer);
    kaitai::kstream ks(&iss);
    Pdb pdb(false, &ks);
    for (const auto &table : *pdb.tables()) {
        if (table->type() == Pdb::PAGE_TYPE_GENRES) {
            countWalk();
            try {
                forEachDataPage(*table, [&](Pdb::page_t *page) {
                    for (const auto &group : *page->row_groups()) {
                        for (const auto &row : *group->rows()) {
                            countRow();
                            if (auto *g = row->present() ? dynamic_cast<Pdb::genre_row_t *>(row->body()) : nullptr) {
                                genres.emplace(g->id(), sqlText(g->name()));
                            }
                        }
                    }
                });
            } catch (const std::exception &) {
                genresRead = false;
                genres.clear();
            }
            continue;
        }
        if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
            continue;
        }
        countWalk();
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    countRow();
                    if (!row->present()) {
                        continue;
                    }
                    if (auto *t = dynamic_cast<Pdb::track_row_t *>(row->body())) {
                        const size_t body = static_cast<size_t>(pdb.len_page()) * page->page_index()
                                            + static_cast<size_t>(row->row_base());
                        rows.push_back({t->id(), sqlText(t->file_path()), commentCapacityOfRow(body, newPagePossible),
                                        sqlText(t->comment()),
                                        static_cast<int>(static_cast<unsigned char>(m_buffer.at(body + TrackRatingOffset)))});
                        genreIds.push_back(t->genre_id());
                    }
                }
            }
        });
    }
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (!genresRead) {
            rows[i].genreReadable = false;
            continue;
        }
        if (genreIds[i] == 0) {
            continue;
        }
        const auto named = genres.find(genreIds[i]);
        rows[i].genreReadable = genresRead && named != genres.end();
        rows[i].genre = rows[i].genreReadable ? named->second : std::string();
    }
    return rows;
}

namespace
{

constexpr uint32_t GenresTableType = 1;
constexpr uint32_t ArtistsTableType = 2;
constexpr uint32_t AlbumsTableType = 3;
constexpr uint32_t LabelsTableType = 4;
constexpr uint32_t KeysTableType = 5;
constexpr uint32_t HistoryEntriesTableType = 12;
constexpr uint32_t ArtworkTableType = 13;
// Where a row keeps its id (or, for the two entry tables, the track's).
constexpr size_t TrackIdOffset = 72;
constexpr size_t ArtistIdOffset = 4;
constexpr size_t AlbumIdOffset = 12;

// The highest u32 at `idOffset` of any row the table of `tableType` has a
// row offset for, present or marked deleted: an id is never given out
// twice, as rekordbox does not (a deleted row's id may still be named
// elsewhere, in exportExt.pdb's tags for one). 0 for a table without
// rows or one the file does not have.
uint32_t highestIdEverIn(const std::string &buffer, uint32_t tableType, size_t idOffset)
{
    uint32_t highest = 0;
    const size_t lenPage = readU32LE(buffer, HeaderLenPageOffset);
    const uint32_t numTables = readU32LE(buffer, HeaderNumTablesOffset);
    for (uint32_t t = 0; t < numTables; ++t) {
        const size_t entry = TablesOffset + TableEntrySize * t;
        if (readU32LE(buffer, entry) != tableType) {
            continue;
        }
        countWalk();
        const uint32_t lastPage = readU32LE(buffer, entry + 12);
        uint32_t page = readU32LE(buffer, entry + 8);
        std::set<uint32_t> passed;
        while (true) {
            // As forEachDataPage() refuses a chain that comes back.
            if (!passed.insert(page).second) {
                throw std::runtime_error("export.pdb: the pages of table " + std::to_string(tableType) + " lead back to page "
                                         + std::to_string(page) + " and never reach the table's last page, "
                                         + std::to_string(lastPage));
            }
            const size_t base = lenPage * page;
            if (base + lenPage > buffer.size()) {
                break;
            }
            if ((static_cast<unsigned char>(buffer[base + 27]) & 0x40) == 0) {
                const uint32_t numRowOffsets = readU32LE(buffer, base + 24) & 0x1FFFu;
                for (uint32_t i = 0; i < numRowOffsets; ++i) {
                    countRow();
                    const size_t groupBase = base + lenPage - (i / 16) * RowGroupSizeBytes;
                    const size_t at = base + PageHeaderSize + readU16LE(buffer, groupBase - 6 - 2 * (i % 16)) + idOffset;
                    if (at + 4 <= base + lenPage) {
                        highest = std::max(highest, readU32LE(buffer, at));
                    }
                }
            }
            if (page == lastPage) {
                break;
            }
            page = readU32LE(buffer, base + 12);
        }
    }
    return highest;
}

// Calls visit(body) for every present row of the table of `type`.
void forEachPresentRow(const std::string &buffer, Pdb::page_type_t type, const std::function<void(kaitai::kstruct *)> &visit)
{
    std::istringstream iss(buffer);
    kaitai::kstream ks(&iss);
    Pdb pdb(false, &ks);
    for (const auto &table : *pdb.tables()) {
        if (table->type() != type) {
            continue;
        }
        countWalk();
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    countRow();
                    if (row->present()) {
                        visit(row->body());
                    }
                }
            }
        });
    }
}

// rekordbox's number for a file's type, by its extension; 0 for one it
// has no number for here. As OneLibrary's fileType column: the two hold
// the same number for the same track (contentFileType() there says which
// are measured; wav's 11 is the published one, an .mp4 has none).
uint16_t pdbFileType(const std::string &path)
{
    // After the last dot, whatever it is: a dot in a folder's name leaves
    // an "extension" with a '/' in it, which is none of the ones below.
    const size_t dot = path.rfind('.');
    if (dot == std::string::npos) {
        return 0;
    }
    std::string extension = path.substr(dot + 1);
    for (char &ch : extension) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    if (extension == "mp3") {
        return 1;
    }
    if (extension == "m4a") {
        return 4;
    }
    if (extension == "flac") {
        return 5;
    }
    if (extension == "wav") {
        return 11;
    }
    if (extension == "aif" || extension == "aiff") {
        return 12;
    }
    return 0;
}

// One above `highest`, for a new row's id. Throws rather than wrap: an
// id read out of a deleted row can be anything, and 0xFFFFFFFF plus one
// is 0, which in a track row's fields means "none".
uint32_t idAfter(uint32_t highest, const char *what)
{
    if (highest >= 0xFFFFFFF0u) {
        throw std::runtime_error(std::string("export.pdb: the highest ") + what + " id it holds is "
                                 + std::to_string(highest) + "; not making a row after that");
    }
    return highest + 1;
}

// Whether the page's own count of its free and used bytes is what its
// row offsets say: every page of rekordbox's adds up (free = heap size -
// used - 2 per row offset - 4 per group of sixteen), and a page that
// does not is one where a new row would be written over a live one.
bool pageAddsUp(const std::string &buffer, uint32_t page)
{
    const size_t lenPage = readU32LE(buffer, HeaderLenPageOffset);
    const size_t base = lenPage * page;
    const uint32_t numRowOffsets = readU32LE(buffer, base + 24) & 0x1FFFu;
    const size_t freeSize = readU16LE(buffer, base + 28);
    const size_t usedSize = readU16LE(buffer, base + 30);
    const size_t groups = numRowOffsets == 0 ? 0 : (numRowOffsets - 1) / 16 + 1;
    if (freeSize + usedSize + 2 * numRowOffsets + 4 * groups != lenPage - PageHeaderSize) {
        return false;
    }
    for (uint32_t i = 0; i < numRowOffsets; ++i) {
        const size_t groupBase = base + lenPage - (i / 16) * RowGroupSizeBytes;
        if (readU16LE(buffer, groupBase - 6 - 2 * (i % 16)) >= usedSize) {
            return false;
        }
    }
    return true;
}

}  // namespace

namespace
{

// Where a row of the table of `tableType` keeps its id (for the two
// entry tables, the track's): what highestIdEverIn() reads there.
size_t idOffsetOf(uint32_t tableType)
{
    switch (tableType) {
    case TracksTableType:
        return TrackIdOffset;
    case ArtistsTableType:
        return ArtistIdOffset;
    case AlbumsTableType:
        return AlbumIdOffset;
    case PlaylistEntriesTableType:
        return PlaylistEntryTrackIdOffset;
    default:
        return 0;
    }
}

bool isNameTable(uint32_t tableType)
{
    return tableType == GenresTableType || tableType == ArtistsTableType || tableType == LabelsTableType
           || tableType == KeysTableType || tableType == ArtworkTableType;
}

// file_path as trackIdsWithFilePath() compares it: the padding trimmed.
std::string trimmedPath(std::string path)
{
    while (!path.empty() && (path.back() == ' ' || path.back() == '\t')) {
        path.pop_back();
    }
    return path;
}

// `storedPath`, a row's file_path, joined to the stick at `stickRoot` as
// the readers join it (trackFilePathOnStick()), and the
// normalizedPathKey the readers list the row's file under. Both empty
// when there is no path, or it cannot be made (bytes that are not UTF-8,
// which the readers could not list either).
std::pair<std::string, std::string> readersFile(const std::string &stickRoot, const std::string &storedPath)
{
    const std::string trimmed = trimmedPath(storedPath);
    if (trimmed.empty()) {
        return {};
    }
    try {
        std::string joined = trackFilePathOnStick(stickRoot, trimmed);
        std::string key = application::normalizedPathKey(joined);
        return {std::move(joined), std::move(key)};
    } catch (const std::exception &) {
        return {};
    }
}

void noteFileKey(std::map<std::string, std::vector<std::pair<uint32_t, std::string>>> &rows,
                 const std::string &stickRoot, uint32_t id, const std::string &storedPath)
{
    if (auto [joined, key] = readersFile(stickRoot, storedPath); !key.empty()) {
        rows[key].emplace_back(id, std::move(joined));
    }
}

}  // namespace

PdbRowWriter::WorkCounts PdbRowWriter::workCountsForTesting()
{
    return workDone;
}

void PdbRowWriter::noteTrackRow(TrackTableIndex &index, uint32_t id, const std::function<std::string()> &filePath,
                                const std::function<std::string()> &analyzePath)
{
    const std::uint64_t order = index.nextOrder++;
    std::string path;
    try {
        path = filePath();
    } catch (const std::exception &e) {
        // Nothing else of the row is known: the walks this replaced threw
        // here before they read anything more of it.
        index.rowsInOrder[order] = {id, std::string()};
        index.unreadablePath[order] = {e.what(), std::current_exception()};
        return;
    }
    index.rowsInOrder[order] = {id, path};
    index.byPathKey[application::normalizedPathKey(path)].insert(order);
    index.idsByPath[trimmedPath(path)].push_back(id);
    if (index.byFileKey.stickRoot) {
        noteFileKey(index.byFileKey.rows, *index.byFileKey.stickRoot, id, path);
    }
    try {
        index.byAnalysisKey[application::normalizedPathKey(analyzePath())].insert(order);
    } catch (const std::exception &e) {
        index.unreadableAnalysis[order] = {e.what(), std::current_exception()};
    }
}

void PdbRowWriter::noteNameRow(NameTableIndex &index, uint32_t id, const std::string &name, RowAt at)
{
    if (id == 0) {
        return;
    }
    const auto [found, made] = index.idByName.emplace(name, id);
    if (!made && id < found->second) {
        found->second = id;
    }
    index.rowById[id] = at;
}

void PdbRowWriter::noteAlbumRow(AlbumTableIndex &index, uint32_t id, uint32_t artistId, const std::string &name, RowAt at)
{
    // The walk's rule, row by row in table order (AlbumTableIndex): a row
    // of id 0 included, which takes the place of what was found.
    const auto [found, made] = index.idByArtistAndName.emplace(std::make_pair(artistId, name), id);
    if (!made && (found->second == 0 || id < found->second)) {
        found->second = id;
    }
    if (id != 0) {
        index.rowById[id] = at;
    }
}

void PdbRowWriter::noteEntryRow(EntryTableIndex &index, uint32_t playlistId, uint32_t trackId, uint32_t entryIndex)
{
    EntryTableIndex::Playlist &playlist = index.byPlaylist[playlistId];
    playlist.highestEntryIndex = std::max(playlist.highestEntryIndex, entryIndex);
    playlist.trackIds.insert(trackId);
}

void PdbRowWriter::fileKeysFor(TrackTableIndex &index, const std::string &stickRoot)
{
    if (index.byFileKey.stickRoot == stickRoot) {
        return;
    }
    index.byFileKey = {};
    index.byFileKey.stickRoot = stickRoot;
    for (const auto &[order, row] : index.rowsInOrder) {
        noteFileKey(index.byFileKey.rows, stickRoot, row.first, row.second);
    }
}

PdbRowWriter::TrackTableIndex &PdbRowWriter::trackIndex() const
{
    if (!m_index.tracks) {
        TrackTableIndex index;
        index.highestId = highestIdEverIn(m_buffer, TracksTableType, TrackIdOffset);
        forEachPresentRowAt(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body, uint32_t, uint32_t) {
            if (auto *row = dynamic_cast<Pdb::track_row_t *>(body)) {
                noteTrackRow(
                    index, row->id(), [&] { return sqlText(row->file_path()); }, [&] { return sqlText(row->analyze_path()); });
            }
        });
        m_index.tracks = std::move(index);
    }
    return *m_index.tracks;
}

namespace
{

std::string tableName(uint32_t tableType);

// A row of the table of `tableType` did not read while an index was made.
// Where it does not read in the file on the stick either, export.pdb came
// damaged (#506): that is said, with what to do, in place of the parser's
// own words. Otherwise this returns and the caller throws what it caught,
// unless the file cannot be read: then that read error is thrown.
void throwIfDamagedBefore(const std::string &pdbPath, uint32_t tableType,
                          const std::function<void(kaitai::kstruct *)> &readRow)
{
    // Read first: a file that cannot be read again just then (pulled, a
    // read error) says so in its own words, and is not called damaged.
    const std::string onStick = readWholeFile(pdbPath);
    try {
        forEachPresentRowAt(onStick, static_cast<Pdb::page_type_t>(tableType),
                            [&](kaitai::kstruct *body, uint32_t, uint32_t) { readRow(body); });
    } catch (const std::exception &) {
        throw std::runtime_error("export.pdb was damaged before Seabass changed anything in it: a row of its "
                                 + tableName(tableType)
                                 + " table does not read, so Seabass cannot add to that table. Export your library from "
                                   "rekordbox again, then make the change again");
    }
}

}  // namespace

PdbRowWriter::NameTableIndex &PdbRowWriter::nameIndex(uint32_t tableType) const
{
    if (!isNameTable(tableType)) {
        throw std::logic_error("export.pdb: table " + std::to_string(tableType) + " is no table of names");
    }
    auto found = m_index.names.find(tableType);
    if (found == m_index.names.end()) {
        NameTableIndex index;
        index.highestId = highestIdEverIn(m_buffer, tableType, idOffsetOf(tableType));
        try {
            forEachPresentRowAt(m_buffer, static_cast<Pdb::page_type_t>(tableType),
                                [&](kaitai::kstruct *body, uint32_t page, uint32_t row) {
                                    const auto [id, name] = lookupRowName(body);
                                    noteNameRow(index, id, name, {page, row});
                                });
        } catch (const ForeignPage &) {
            throw;  // says what to do itself
        } catch (const std::exception &) {
            throwIfDamagedBefore(m_pdbPath, tableType, [](kaitai::kstruct *body) { (void)lookupRowName(body); });
            throw;
        }
        found = m_index.names.emplace(tableType, std::move(index)).first;
    }
    return found->second;
}

PdbRowWriter::AlbumTableIndex &PdbRowWriter::albumIndex() const
{
    if (!m_index.albums) {
        AlbumTableIndex index;
        index.highestId = highestIdEverIn(m_buffer, AlbumsTableType, AlbumIdOffset);
        try {
            forEachPresentRowAt(m_buffer, Pdb::PAGE_TYPE_ALBUMS, [&](kaitai::kstruct *body, uint32_t page, uint32_t row) {
                if (auto *album = dynamic_cast<Pdb::album_row_t *>(body)) {
                    noteAlbumRow(index, album->id(), album->artist_id(), sqlText(album->name()), {page, row});
                }
            });
        } catch (const ForeignPage &) {
            throw;  // says what to do itself
        } catch (const std::exception &) {
            throwIfDamagedBefore(m_pdbPath, AlbumsTableType, [](kaitai::kstruct *body) {
                if (auto *album = dynamic_cast<Pdb::album_row_t *>(body)) {
                    (void)sqlText(album->name());
                }
            });
            throw;
        }
        m_index.albums = std::move(index);
    }
    return *m_index.albums;
}

PdbRowWriter::EntryTableIndex &PdbRowWriter::entryIndex() const
{
    if (!m_index.entries) {
        EntryTableIndex index;
        index.highestTrackId = highestIdEverIn(m_buffer, PlaylistEntriesTableType, PlaylistEntryTrackIdOffset);
        forEachPresentRowAt(m_buffer, Pdb::PAGE_TYPE_PLAYLIST_ENTRIES, [&](kaitai::kstruct *body, uint32_t, uint32_t) {
            if (auto *entry = dynamic_cast<Pdb::playlist_entry_row_t *>(body)) {
                noteEntryRow(index, entry->playlist_id(), entry->track_id(), entry->entry_index());
            }
        });
        m_index.entries = std::move(index);
    }
    return *m_index.entries;
}

uint32_t PdbRowWriter::historyHighestTrackId() const
{
    if (!m_index.historyHighestTrackId) {
        m_index.historyHighestTrackId = highestIdEverIn(m_buffer, HistoryEntriesTableType, 0);
    }
    return *m_index.historyHighestTrackId;
}

void PdbRowWriter::dropIndex(std::optional<uint32_t> tableType)
{
    if (!tableType) {
        m_index = {};
        return;
    }
    switch (*tableType) {
    case TracksTableType:
        m_index.tracks.reset();
        break;
    case AlbumsTableType:
        m_index.albums.reset();
        break;
    case PlaylistEntriesTableType:
        m_index.entries.reset();
        break;
    case HistoryEntriesTableType:
        m_index.historyHighestTrackId.reset();
        break;
    default:
        m_index.names.erase(*tableType);
        break;
    }
}

void PdbRowWriter::indexRowsAdded(uint32_t pageIndex, uint32_t tableType, uint32_t firstRow,
                                  const std::vector<std::string> &rows, size_t from, size_t count)
{
    if (m_format != Format::Export || count == 0) {
        return;
    }
    const bool built = (tableType == TracksTableType && m_index.tracks) || (tableType == AlbumsTableType && m_index.albums)
                       || (tableType == PlaylistEntriesTableType && m_index.entries)
                       || (tableType == HistoryEntriesTableType && m_index.historyHighestTrackId)
                       || (isNameTable(tableType) && m_index.names.contains(tableType));
    if (!built) {
        return;
    }
    if (m_undo) {
        m_undo->tablesIndexed.insert(tableType);
    }
    // The highest id: read from the row's bytes where highestIdEverIn()
    // reads it, so the two cannot disagree.
    const size_t idOffset = idOffsetOf(tableType);
    uint32_t highest = 0;
    for (size_t k = 0; k < count; ++k) {
        const std::string &bytes = rows[from + k];
        if (idOffset + 4 <= bytes.size()) {
            highest = std::max(highest, readU32LE(bytes, idOffset));
        }
    }
    if (tableType == PlaylistEntriesTableType) {
        EntryTableIndex &index = *m_index.entries;
        index.highestTrackId = std::max(index.highestTrackId, highest);
        for (size_t k = 0; k < count; ++k) {
            const std::string &bytes = rows[from + k];
            noteEntryRow(index, readU32LE(bytes, 8), readU32LE(bytes, 4), readU32LE(bytes, 0));
        }
        return;
    }
    if (tableType == HistoryEntriesTableType) {
        m_index.historyHighestTrackId = std::max(*m_index.historyHighestTrackId, highest);
        return;
    }
    // The names as the app's parser reads them from where they now are.
    PageReader reader(m_buffer);
    for (size_t k = 0; k < count; ++k) {
        const RowAt at{pageIndex, firstRow + static_cast<uint32_t>(k)};
        kaitai::kstruct *body = reader.presentRow(at.page, at.row);
        if (tableType == TracksTableType) {
            TrackTableIndex &index = *m_index.tracks;
            index.highestId = std::max(index.highestId, highest);
            if (auto *row = dynamic_cast<Pdb::track_row_t *>(body)) {
                noteTrackRow(
                    index, row->id(), [&] { return sqlText(row->file_path()); }, [&] { return sqlText(row->analyze_path()); });
            }
        } else if (tableType == AlbumsTableType) {
            AlbumTableIndex &index = *m_index.albums;
            index.highestId = std::max(index.highestId, highest);
            if (auto *album = dynamic_cast<Pdb::album_row_t *>(body)) {
                noteAlbumRow(index, album->id(), album->artist_id(), sqlText(album->name()), at);
            }
        } else {
            NameTableIndex &index = m_index.names.at(tableType);
            index.highestId = std::max(index.highestId, highest);
            const auto [id, name] = lookupRowName(body);
            noteNameRow(index, id, name, at);
        }
    }
}

void PdbRowWriter::buildIndexForTesting()
{
    if (m_format != Format::Export) {
        return;
    }
    (void)trackIndex();
    for (const uint32_t table : {GenresTableType, ArtistsTableType, LabelsTableType, KeysTableType, ArtworkTableType}) {
        (void)nameIndex(table);
    }
    (void)albumIndex();
    (void)entryIndex();
    (void)historyHighestTrackId();
}

std::string PdbRowWriter::indexMismatchForTesting() const
{
    PdbRowWriter fresh = *this;
    fresh.m_index = {};
    fresh.buildIndexForTesting();
    // The rows by file for the stick root this index has them for, so
    // the two are compared.
    if (m_index.tracks && m_index.tracks->byFileKey.stickRoot && fresh.m_index.tracks) {
        fileKeysFor(*fresh.m_index.tracks, *m_index.tracks->byFileKey.stickRoot);
    }
    std::string mismatch;
    const auto differs = [&](const std::string &part) { mismatch += (mismatch.empty() ? "" : ", ") + part; };
    if (m_index.tracks && !(*m_index.tracks == *fresh.m_index.tracks)) {
        differs("tracks");
    }
    for (const auto &[table, index] : m_index.names) {
        if (!(index == fresh.m_index.names.at(table))) {
            differs("table " + std::to_string(table));
        }
    }
    if (m_index.albums && !(*m_index.albums == *fresh.m_index.albums)) {
        differs("albums");
    }
    if (m_index.entries && !(*m_index.entries == *fresh.m_index.entries)) {
        differs("playlist entries");
    }
    if (m_index.historyHighestTrackId && *m_index.historyHighestTrackId != *fresh.m_index.historyHighestTrackId) {
        differs("history entries");
    }
    return mismatch;
}

void PdbRowWriter::beginUndo()
{
    if (m_undo) {
        throw std::logic_error("export.pdb: an edit that can be undone is under way already");
    }
    m_undo.emplace();
    m_undo->sizeBefore = m_buffer.size();
}

void PdbRowWriter::endUndo()
{
    m_undo.reset();
}

void PdbRowWriter::undo()
{
    if (!m_undo) {
        return;
    }
    Undo undone = std::move(*m_undo);
    m_undo.reset();
    const size_t lenPage = readU32LE(m_buffer, HeaderLenPageOffset);
    m_buffer.resize(std::max(m_buffer.size(), undone.sizeBefore), '\0');
    for (const auto &[page, bytes] : undone.pages) {
        std::copy(bytes.begin(), bytes.end(), m_buffer.begin() + static_cast<std::ptrdiff_t>(lenPage * page));
    }
    m_buffer.resize(undone.sizeBefore);
    for (const uint32_t page : undone.newlyEdited) {
        m_editedPageIndices.erase(page);
    }
    for (const uint32_t page : undone.newlyAppended) {
        m_appendedPages.erase(page);
    }
    for (const auto &[table, at] : undone.rowsAdded) {
        m_rowsAdded[table].erase(at);
    }
    // What the index learnt of rows that are gone again: those parts are
    // read afresh when next asked.
    for (const uint32_t table : undone.tablesIndexed) {
        dropIndex(table);
    }
}

void PdbRowWriter::keepPageForUndo(uint32_t pageIndex)
{
    if (!m_undo || m_undo->pages.contains(pageIndex)) {
        return;
    }
    const size_t lenPage = readU32LE(m_buffer, HeaderLenPageOffset);
    const size_t base = lenPage * pageIndex;
    // A page past the buffer as it was is new: undo cuts it off.
    if (base >= m_undo->sizeBefore) {
        return;
    }
    const size_t end = std::min(base + lenPage, m_undo->sizeBefore);
    m_undo->pages.emplace(pageIndex, m_buffer.substr(base, end - base));
    workDone.bytesCopied += end - base;
}

void PdbRowWriter::keepBytesForUndo(size_t offset, size_t length)
{
    const size_t lenPage = readU32LE(m_buffer, HeaderLenPageOffset);
    for (size_t page = offset / lenPage; page <= (offset + length - 1) / lenPage; ++page) {
        keepPageForUndo(static_cast<uint32_t>(page));
    }
}

void PdbRowWriter::markEdited(uint32_t pageIndex)
{
    if (m_editedPageIndices.insert(pageIndex).second && m_undo) {
        m_undo->newlyEdited.push_back(pageIndex);
    }
}

void PdbRowWriter::markAppended(uint32_t pageIndex)
{
    if (m_appendedPages.insert(pageIndex).second && m_undo) {
        m_undo->newlyAppended.push_back(pageIndex);
    }
}

PdbRowWriter::RowAt PdbRowWriter::addRow(uint32_t tableType, const std::function<std::string(uint32_t)> &rowAt)
{
    // Placed twice: the first time to learn the page, and with it the
    // row's number there, which does not change the row's length.
    const RowPlacement probe = placeRows(tableType, {rowAt(0)});
    uint32_t rowIndex = 0;
    if (probe.onLastPage > 0 && !pageAddsUp(m_buffer, probe.lastPage)) {
        throw PdbPageFull("export.pdb's page " + std::to_string(probe.lastPage)
                          + " does not add up (its free and used sizes against its rows); not adding a row to it");
    }
    if (probe.onLastPage > 0) {
        const size_t lenPage = readU32LE(m_buffer, HeaderLenPageOffset);
        rowIndex = readU32LE(m_buffer, lenPage * probe.lastPage + 24) & 0x1FFFu;
    }
    const std::vector<std::string> rows = {rowAt(rowIndex)};
    const RowPlacement placement = placeRows(tableType, rows);
    writeRows(placement, rows);
    // One row: on the last page, or first on the one page started for it.
    const size_t lenPage = readU32LE(m_buffer, HeaderLenPageOffset);
    const uint32_t page = placement.onLastPage > 0 ? placement.lastPage : readU32LE(m_buffer, placement.tableEntry + 12);
    return {page, (readU32LE(m_buffer, lenPage * page + 24) & 0x1FFFu) - 1};
}

std::string PdbRowWriter::newTrackRefusal(const NewTrack &track)
{
    const std::string &path = track.pathOnStick;
    if (track.title.empty()) {
        return "export.pdb: a track row needs a title";
    }
    if (!domain::isCalendarDate(track.date)) {
        return "export.pdb: \"" + track.date + "\" is not a date as YYYY-MM-DD";
    }
    for (const std::string *text : {&track.title, &track.artist, &track.album, &track.albumArtist, &track.genre, &track.label,
                                    &track.remixer, &track.composer, &track.key, &track.comment, &track.pathOnStick,
                                    &track.analyzePath, &track.artworkPath}) {
        if (!domain::isStorableText(*text)) {
            return "export.pdb: a text of " + path + " is not UTF-8, or ends in a blank; the caller trims what a tag holds";
        }
    }
    if (!domain::isPlainStickPath(path)) {
        return "export.pdb: " + path + " is not a path from the stick's root";
    }
    if (pdbFileType(path) == 0) {
        return "export.pdb: no file type known for " + path;
    }
    // Not clamped: a number its field cannot hold would be another
    // number in the row.
    if (!(track.bpm >= 0.0) || track.bpm >= 1000.0) {
        return "export.pdb: not a tempo a track row holds";
    }
    const auto fits = [](int value, int most) { return value >= 0 && value <= most; };
    if (!fits(track.durationSeconds, 0xFFFF) || !fits(track.discNumber, 0xFFFF) || !fits(track.year, 0xFFFF)
        || !fits(track.sampleDepth, 0xFFFF) || !fits(track.trackNumber, std::numeric_limits<int>::max())
        || !fits(track.bitrate, std::numeric_limits<int>::max())
        || !fits(track.sampleRateHz, std::numeric_limits<int>::max())) {
        return "export.pdb: a number of " + path + " does not fit its field";
    }
    if (track.fileSizeBytes > 0xFFFFFFFFull) {
        return "export.pdb: " + path + " is too large for a track row's file size";
    }
    for (const std::string *onStick : {&track.analyzePath, &track.artworkPath}) {
        if (!onStick->empty() && onStick->rfind("/PIONEER/", 0) != 0) {
            return "export.pdb: " + *onStick + " is not a path under the stick's /PIONEER/";
        }
    }
    // The row with its room has to fit an empty page: a comment holding a
    // whole tracklist does not.
    try {
        PdbTrackRowFields row;
        row.dateAdded = track.date;
        row.analyzePath = track.analyzePath;
        row.analyzeDate = track.date;
        row.comment = track.comment;
        row.title = track.title;
        row.filename = path.substr(path.rfind('/') + 1);  // path-ok: the track's file name, from its file path
        row.filePath = path;
        const size_t bytes = paddedRowSize(encodePdbTrackRow(row).size() + TrackRowRoom);
        if (bytes + 2 + 4 > 4096 - PageHeaderSize) {
            return "export.pdb: the texts of " + path + " (" + std::to_string(bytes)
                   + " bytes as a row) do not fit a page; a shorter comment or title would";
        }
    } catch (const std::exception &e) {
        return std::string("export.pdb: ") + e.what();
    }
    return {};
}

bool PdbRowWriter::setTrackTempoAndKey(uint32_t trackId, double bpm, const std::string &key, bool *keyWritten)
{
    if (keyWritten) {
        *keyWritten = false;
    }
    if (m_format != Format::Export) {
        throw std::logic_error("tracks live in export.pdb");
    }
    // Not clamped, as for a new row: a number its field cannot hold would
    // be another number in the row.
    if (!(bpm >= 0.0) || bpm >= 1000.0) {
        throw std::invalid_argument("export.pdb: not a tempo a track row holds");
    }
    if (!domain::isStorableText(key)) {
        throw std::invalid_argument("export.pdb: the key \"" + key + "\" is not UTF-8, or ends in a blank");
    }
    if (!m_indexed) {
        return setTrackTempoAndKeyUnindexed(trackId, bpm, key, keyWritten);
    }
    const auto before = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!before) {
        return false;
    }
    const bool rowHasKey = readU32LE(m_buffer, before->rowBodyOffset + TrackKeyIdOffset) != 0;
    beginUndo();
    try {
        std::optional<uint32_t> keyId;
        if (!key.empty() && !rowHasKey) {
            const NameTableIndex &keys = nameIndex(KeysTableType);
            const auto named = keys.idByName.find(key);
            uint32_t found = named == keys.idByName.end() ? 0 : named->second;
            if (found == 0) {
                found = idAfter(keys.highestId, "lookup");
                addRow(KeysTableType, [&](uint32_t) { return encodePdbKeyRow(found, key); });
            }
            keyId = found;
        }
        // Found after the key row is placed: addRow() may grow the
        // buffer by a page, and an offset taken before is not trusted.
        auto row = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
            auto *t = dynamic_cast<Pdb::track_row_t *>(body);
            return t != nullptr && t->id() == trackId;
        });
        if (!row) {
            throw std::logic_error("export.pdb: the track row went while its key was added");
        }
        keepPageForUndo(row->pageIndex);
        writeU32LE(m_buffer, row->rowBodyOffset + TrackTempoOffset, static_cast<uint32_t>(bpm * 100.0 + 0.5));
        if (keyId) {
            writeU32LE(m_buffer, row->rowBodyOffset + TrackKeyIdOffset, *keyId);
            if (keyWritten) {
                *keyWritten = true;
            }
        }
        markEdited(row->pageIndex);
    } catch (...) {
        undo();
        if (keyWritten) {
            *keyWritten = false;
        }
        throw;
    }
    endUndo();
    return true;
}

std::optional<PdbRowWriter::TrackTempoAndKeyId> PdbRowWriter::trackTempoAndKeyId(uint32_t trackId) const
{
    if (m_format != Format::Export) {
        throw std::logic_error("tracks live in export.pdb");
    }
    const auto row = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!row) {
        return std::nullopt;
    }
    TrackTempoAndKeyId values{readU32LE(m_buffer, row->rowBodyOffset + TrackTempoOffset),
                              readU32LE(m_buffer, row->rowBodyOffset + TrackKeyIdOffset), std::nullopt};
    if (values.keyId != 0) {
        forEachPresentRow(m_buffer, Pdb::PAGE_TYPE_KEYS, [&](kaitai::kstruct *body) {
            if (auto *key = dynamic_cast<Pdb::key_row_t *>(body); key != nullptr && key->id() == values.keyId
                                                                   && !values.keyName) {
                values.keyName = sqlText(key->name());
            }
        });
    }
    return values;
}

void PdbRowWriter::checkTrackTempoAndKeyPutBack(const TrackTempoAndKeyPutBack &values) const
{
    if (m_format != Format::Export) {
        throw std::logic_error("tracks live in export.pdb");
    }
    if (values.key == TrackTempoAndKeyPutBack::Key::Named) {
        if (!m_indexed) {
            throw std::logic_error("export.pdb: a key put back by its name needs the row index");
        }
        if (values.keyName.empty() || !domain::isStorableText(values.keyName)) {
            throw std::invalid_argument("export.pdb: the key \"" + values.keyName
                                        + "\" is empty, not UTF-8, or ends in a blank");
        }
    }
}

bool PdbRowWriter::putBackTrackTempoAndKey(uint32_t trackId, const TrackTempoAndKeyPutBack &values)
{
    checkTrackTempoAndKeyPutBack(values);
    const auto before = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!before) {
        return false;
    }
    if (!m_indexed) {
        // Only Leave and None reach here: neither makes a keys row.
        writeU32LE(m_buffer, before->rowBodyOffset + TrackTempoOffset, values.tempo);
        if (values.key == TrackTempoAndKeyPutBack::Key::None) {
            writeU32LE(m_buffer, before->rowBodyOffset + TrackKeyIdOffset, 0);
        }
        m_editedPageIndices.insert(before->pageIndex);
        return true;
    }
    beginUndo();
    try {
        std::optional<uint32_t> keyId;
        if (values.key == TrackTempoAndKeyPutBack::Key::None) {
            keyId = 0;
        } else if (values.key == TrackTempoAndKeyPutBack::Key::Named) {
            // The keys row of that name, made where there is none, as
            // setTrackTempoAndKey() makes one: an id from another export
            // would name another key in this one.
            const NameTableIndex &keys = nameIndex(KeysTableType);
            const auto named = keys.idByName.find(values.keyName);
            uint32_t found = named == keys.idByName.end() ? 0 : named->second;
            if (found == 0) {
                found = idAfter(keys.highestId, "lookup");
                addRow(KeysTableType, [&](uint32_t) { return encodePdbKeyRow(found, values.keyName); });
            }
            keyId = found;
        }
        // Found after the key row is placed: addRow() may grow the buffer.
        auto row = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
            auto *t = dynamic_cast<Pdb::track_row_t *>(body);
            return t != nullptr && t->id() == trackId;
        });
        if (!row) {
            throw std::logic_error("export.pdb: the track row went while its key was added");
        }
        keepPageForUndo(row->pageIndex);
        writeU32LE(m_buffer, row->rowBodyOffset + TrackTempoOffset, values.tempo);
        if (keyId) {
            writeU32LE(m_buffer, row->rowBodyOffset + TrackKeyIdOffset, *keyId);
        }
        markEdited(row->pageIndex);
    } catch (...) {
        undo();
        throw;
    }
    endUndo();
    return true;
}

bool PdbRowWriter::setTrackGenre(uint32_t trackId, const std::string &genre)
{
    if (m_format != Format::Export) {
        throw std::logic_error("tracks live in export.pdb");
    }
    if (!domain::isStorableText(genre)) {
        throw std::invalid_argument("export.pdb: the genre \"" + genre + "\" is not UTF-8, or ends in a blank");
    }
    if (!m_indexed) {
        return setTrackGenreUnindexed(trackId, genre);
    }
    const auto findTrack = [&] {
        return findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
            auto *t = dynamic_cast<Pdb::track_row_t *>(body);
            return t != nullptr && t->id() == trackId;
        });
    };
    if (!findTrack()) {
        return false;
    }
    beginUndo();
    try {
        uint32_t genreId = 0;
        if (!genre.empty()) {
            const NameTableIndex &genres = nameIndex(GenresTableType);
            const auto named = genres.idByName.find(genre);
            genreId = named == genres.idByName.end() ? 0 : named->second;
            if (genreId == 0) {
                genreId = idAfter(genres.highestId, "lookup");
                addRow(GenresTableType, [&](uint32_t) { return encodePdbNameRow(genreId, genre); });
            }
        }
        // Found after the genres row is placed: addRow() may grow the
        // buffer by a page, and an offset taken before is not trusted.
        const auto row = findTrack();
        if (!row) {
            throw std::logic_error("export.pdb: the track row went while its genre was added");
        }
        keepPageForUndo(row->pageIndex);
        writeU32LE(m_buffer, row->rowBodyOffset + TrackGenreIdOffset, genreId);
        markEdited(row->pageIndex);
    } catch (...) {
        undo();
        throw;
    }
    endUndo();
    return true;
}

// setTrackGenre() without the row index, the way
// setTrackTempoAndKeyUnindexed() is kept: the genres table walked for the
// name, the whole buffer copied to undo a refusal. For the tests that hold
// the indexed answers against it; the checks of its arguments are the
// caller's.
bool PdbRowWriter::setTrackGenreUnindexed(uint32_t trackId, const std::string &genre)
{
    const auto findTrack = [&] {
        return findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
            auto *t = dynamic_cast<Pdb::track_row_t *>(body);
            return t != nullptr && t->id() == trackId;
        });
    };
    if (!findTrack()) {
        return false;
    }
    const std::string bufferBefore = m_buffer;
    workDone.bytesCopied += m_buffer.size();
    const std::set<uint32_t> editedBefore = m_editedPageIndices;
    const std::set<uint32_t> appendedBefore = m_appendedPages;
    const auto rowsAddedBefore = m_rowsAdded;
    try {
        uint32_t genreId = 0;
        if (!genre.empty()) {
            forEachPresentRow(m_buffer, Pdb::PAGE_TYPE_GENRES, [&](kaitai::kstruct *body) {
                auto *row = dynamic_cast<Pdb::genre_row_t *>(body);
                if (row && row->id() != 0 && sqlText(row->name()) == genre && (genreId == 0 || row->id() < genreId)) {
                    genreId = row->id();
                }
            });
            if (genreId == 0) {
                genreId = idAfter(highestIdEverIn(m_buffer, GenresTableType, 0), "lookup");
                addRow(GenresTableType, [&](uint32_t) { return encodePdbNameRow(genreId, genre); });
            }
        }
        const auto row = findTrack();
        if (!row) {
            throw std::logic_error("export.pdb: the track row went while its genre was added");
        }
        writeU32LE(m_buffer, row->rowBodyOffset + TrackGenreIdOffset, genreId);
        m_editedPageIndices.insert(row->pageIndex);
    } catch (...) {
        m_buffer = bufferBefore;
        m_editedPageIndices = editedBefore;
        m_appendedPages = appendedBefore;
        m_rowsAdded = rowsAddedBefore;
        throw;
    }
    return true;
}

// setTrackTempoAndKey() as it was before the row index (commit
// f4362099): the keys table walked for the key, the whole buffer copied
// to undo a refusal. Kept for the tests that hold the indexed answers
// against it (setIndexedForTesting()); the checks of its arguments are
// the caller's.
bool PdbRowWriter::setTrackTempoAndKeyUnindexed(uint32_t trackId, double bpm, const std::string &key, bool *keyWritten)
{
    const auto before = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
        auto *t = dynamic_cast<Pdb::track_row_t *>(body);
        return t != nullptr && t->id() == trackId;
    });
    if (!before) {
        return false;
    }
    const bool rowHasKey = readU32LE(m_buffer, before->rowBodyOffset + TrackKeyIdOffset) != 0;
    const std::string bufferBefore = m_buffer;
    workDone.bytesCopied += m_buffer.size();
    const std::set<uint32_t> editedBefore = m_editedPageIndices;
    const std::set<uint32_t> appendedBefore = m_appendedPages;
    const auto rowsAddedBefore = m_rowsAdded;
    try {
        std::optional<uint32_t> keyId;
        if (!key.empty() && !rowHasKey) {
            uint32_t found = 0;
            forEachPresentRow(m_buffer, Pdb::PAGE_TYPE_KEYS, [&](kaitai::kstruct *body) {
                auto *row = dynamic_cast<Pdb::key_row_t *>(body);
                if (row && row->id() != 0 && sqlText(row->name()) == key && (found == 0 || row->id() < found)) {
                    found = row->id();
                }
            });
            if (found == 0) {
                found = idAfter(highestIdEverIn(m_buffer, KeysTableType, 0), "lookup");
                addRow(KeysTableType, [&](uint32_t) { return encodePdbKeyRow(found, key); });
            }
            keyId = found;
        }
        auto row = findRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
            auto *t = dynamic_cast<Pdb::track_row_t *>(body);
            return t != nullptr && t->id() == trackId;
        });
        if (!row) {
            throw std::logic_error("export.pdb: the track row went while its key was added");
        }
        writeU32LE(m_buffer, row->rowBodyOffset + TrackTempoOffset, static_cast<uint32_t>(bpm * 100.0 + 0.5));
        if (keyId) {
            writeU32LE(m_buffer, row->rowBodyOffset + TrackKeyIdOffset, *keyId);
            if (keyWritten) {
                *keyWritten = true;
            }
        }
        m_editedPageIndices.insert(row->pageIndex);
    } catch (...) {
        m_buffer = bufferBefore;
        m_editedPageIndices = editedBefore;
        m_appendedPages = appendedBefore;
        m_rowsAdded = rowsAddedBefore;
        if (keyWritten) {
            *keyWritten = false;
        }
        throw;
    }
    return true;
}

uint32_t PdbRowWriter::nextArtworkId() const
{
    if (!m_indexed || m_format != Format::Export) {
        return idAfter(highestIdEverIn(m_buffer, ArtworkTableType, 0), "lookup");
    }
    return idAfter(nameIndex(ArtworkTableType).highestId, "lookup");
}

std::string PdbRowWriter::artworkPathFor(char letter, std::uint64_t id)
{
    std::string folder = std::to_string(id / 20 + 1);
    folder.insert(0, folder.size() < 5 ? 5 - folder.size() : 0, '0');
    return "/PIONEER/Artwork/" + folder + "/" + letter + std::to_string(id) + ".jpg";
}

// addTrack() as it was before the row index: every table walked for
// every track, the whole buffer copied to undo a refused one. Kept for
// the tests that hold the indexed answers against it
// (setIndexedForTesting()).
uint32_t PdbRowWriter::addTrackUnindexed(const NewTrack &track)
{
    if (m_format != Format::Export) {
        throw std::logic_error("tracks live in export.pdb");
    }
    if (const std::string refusal = newTrackRefusal(track); !refusal.empty()) {
        throw std::invalid_argument(refusal);
    }
    const std::string &path = track.pathOnStick;
    const uint16_t fileType = pdbFileType(path);
    {
        const std::string wanted = application::normalizedPathKey(path);
        const std::string wantedAnalysis = application::normalizedPathKey(track.analyzePath);
        std::string refusal;
        forEachPresentRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
            auto *row = dynamic_cast<Pdb::track_row_t *>(body);
            if (!row || !refusal.empty()) {
                return;
            }
            const std::string existing = sqlText(row->file_path());
            if (existing == path || application::normalizedPathKey(existing) == wanted) {
                refusal = "export.pdb: track " + std::to_string(row->id()) + " already names " + existing;
            } else if (!track.analyzePath.empty()
                       && application::normalizedPathKey(sqlText(row->analyze_path())) == wantedAnalysis) {
                // Two rows on one analysis file share its cues.
                refusal = "export.pdb: track " + std::to_string(row->id()) + " already names the analysis file "
                          + track.analyzePath;
            }
        });
        if (!refusal.empty()) {
            throw std::invalid_argument(refusal);
        }
    }

    // All of it or none: a row that cannot be placed after its artist
    // was leaves the buffer as it was.
    const std::string bufferBefore = m_buffer;
    workDone.bytesCopied += m_buffer.size();
    const std::set<uint32_t> editedBefore = m_editedPageIndices;
    const std::set<uint32_t> appendedBefore = m_appendedPages;
    const auto rowsAddedBefore = m_rowsAdded;
    try {
        // A one-name lookup row (genre, label, key, artwork, artist): the
        // id of the present row spelled exactly `name`, made when there
        // is none; 0, "none", for an empty name.
        const auto named = [&](Pdb::page_type_t type, uint32_t tableType, size_t idOffset, const std::string &name) -> uint32_t {
            if (name.empty()) {
                return 0;
            }
            uint32_t found = 0;
            forEachPresentRow(m_buffer, type, [&](kaitai::kstruct *body) {
                uint32_t id = 0;
                std::string text;
                if (auto *artist = dynamic_cast<Pdb::artist_row_t *>(body)) {
                    id = artist->id();
                    text = sqlText(artist->name());
                } else if (auto *genre = dynamic_cast<Pdb::genre_row_t *>(body)) {
                    id = genre->id();
                    text = sqlText(genre->name());
                } else if (auto *label = dynamic_cast<Pdb::label_row_t *>(body)) {
                    id = label->id();
                    text = sqlText(label->name());
                } else if (auto *key = dynamic_cast<Pdb::key_row_t *>(body)) {
                    id = key->id();
                    text = sqlText(key->name());
                } else if (auto *artwork = dynamic_cast<Pdb::artwork_row_t *>(body)) {
                    id = artwork->id();
                    text = sqlText(artwork->path());
                }
                if (id != 0 && text == name && (found == 0 || id < found)) {
                    found = id;
                }
            });
            if (found != 0) {
                return found;
            }
            const uint32_t id = idAfter(highestIdEverIn(m_buffer, tableType, idOffset), "lookup");
            addRow(tableType, [&](uint32_t rowIndex) {
                if (tableType == ArtistsTableType) {
                    return encodePdbArtistRow(rowIndex, id, name);
                }
                return tableType == KeysTableType ? encodePdbKeyRow(id, name) : encodePdbNameRow(id, name);
            });
            return id;
        };

        PdbTrackRowFields row;
        row.artistId = named(Pdb::PAGE_TYPE_ARTISTS, ArtistsTableType, ArtistIdOffset, track.artist);
        row.remixerId = named(Pdb::PAGE_TYPE_ARTISTS, ArtistsTableType, ArtistIdOffset, track.remixer);
        row.composerId = named(Pdb::PAGE_TYPE_ARTISTS, ArtistsTableType, ArtistIdOffset, track.composer);
        const uint32_t albumArtistId = named(Pdb::PAGE_TYPE_ARTISTS, ArtistsTableType, ArtistIdOffset, track.albumArtist);
        if (!track.album.empty()) {
            forEachPresentRow(m_buffer, Pdb::PAGE_TYPE_ALBUMS, [&](kaitai::kstruct *body) {
                auto *album = dynamic_cast<Pdb::album_row_t *>(body);
                if (album && album->artist_id() == albumArtistId && sqlText(album->name()) == track.album
                    && (row.albumId == 0 || album->id() < row.albumId)) {
                    row.albumId = album->id();
                }
            });
            if (row.albumId == 0) {
                row.albumId = idAfter(highestIdEverIn(m_buffer, AlbumsTableType, AlbumIdOffset), "album");
                addRow(AlbumsTableType, [&](uint32_t rowIndex) {
                    return encodePdbAlbumRow(rowIndex, row.albumId, albumArtistId, track.album);
                });
            }
        }
        row.genreId = named(Pdb::PAGE_TYPE_GENRES, GenresTableType, 0, track.genre);
        row.labelId = named(Pdb::PAGE_TYPE_LABELS, LabelsTableType, 0, track.label);
        row.keyId = named(Pdb::PAGE_TYPE_KEYS, KeysTableType, 0, track.key);
        row.artworkId = named(Pdb::PAGE_TYPE_ARTWORK, ArtworkTableType, 0, track.artworkPath);

        row.id = idAfter(std::max({highestIdEverIn(m_buffer, TracksTableType, TrackIdOffset),
                                   highestIdEverIn(m_buffer, PlaylistEntriesTableType, PlaylistEntryTrackIdOffset),
                                   highestIdEverIn(m_buffer, HistoryEntriesTableType, 0)}),
                         "track");
        row.sampleRate = static_cast<uint32_t>(track.sampleRateHz);
        row.fileSize = static_cast<uint32_t>(track.fileSizeBytes);
        row.bitrate = static_cast<uint32_t>(track.bitrate);
        row.trackNumber = static_cast<uint32_t>(track.trackNumber);
        row.tempo = static_cast<uint32_t>(track.bpm * 100.0 + 0.5);
        row.discNumber = static_cast<uint16_t>(track.discNumber);
        row.year = static_cast<uint16_t>(track.year);
        row.sampleDepth = static_cast<uint16_t>(track.sampleDepth);
        row.duration = static_cast<uint16_t>(track.durationSeconds);
        row.fileType = fileType;
        row.dateAdded = track.date;
        row.analyzePath = track.analyzePath;
        // rekordbox dates the analysis; a row without one has no date.
        row.analyzeDate = track.analyzePath.empty() ? std::string() : track.date;
        row.comment = track.comment;
        row.title = track.title;
        const size_t slash = path.rfind('/');  // path-ok: the track's file name, from its file path
        row.filename = path.substr(slash + 1);
        row.filePath = path;
        addRow(TracksTableType, [&](uint32_t rowIndex) {
            row.rowIndex = rowIndex;
            std::string bytes = encodePdbTrackRow(row);
            bytes.resize(paddedRowSize(bytes.size() + TrackRowRoom), '\0');
            return bytes;
        });

        // Read back before it is trusted, with the parser the app reads
        // a stick with: the row with every string it holds, and each id
        // it names leading to the name that was asked for. commit()'s own
        // check walks the track, artist and playlist tables without
        // their strings, and none of the other tables written here.
        std::map<uint32_t, std::string> artists;
        std::map<uint32_t, std::pair<uint32_t, std::string>> albums;
        std::map<uint32_t, std::string> genres;
        std::map<uint32_t, std::string> labels;
        std::map<uint32_t, std::string> keys;
        std::map<uint32_t, std::string> artwork;
        forEachPresentRow(m_buffer, Pdb::PAGE_TYPE_ARTISTS, [&](kaitai::kstruct *body) {
            if (auto *r = dynamic_cast<Pdb::artist_row_t *>(body)) {
                artists[r->id()] = sqlText(r->name());
            }
        });
        forEachPresentRow(m_buffer, Pdb::PAGE_TYPE_ALBUMS, [&](kaitai::kstruct *body) {
            if (auto *r = dynamic_cast<Pdb::album_row_t *>(body)) {
                albums[r->id()] = {r->artist_id(), sqlText(r->name())};
            }
        });
        forEachPresentRow(m_buffer, Pdb::PAGE_TYPE_GENRES, [&](kaitai::kstruct *body) {
            if (auto *r = dynamic_cast<Pdb::genre_row_t *>(body)) {
                genres[r->id()] = sqlText(r->name());
            }
        });
        forEachPresentRow(m_buffer, Pdb::PAGE_TYPE_LABELS, [&](kaitai::kstruct *body) {
            if (auto *r = dynamic_cast<Pdb::label_row_t *>(body)) {
                labels[r->id()] = sqlText(r->name());
            }
        });
        forEachPresentRow(m_buffer, Pdb::PAGE_TYPE_KEYS, [&](kaitai::kstruct *body) {
            if (auto *r = dynamic_cast<Pdb::key_row_t *>(body)) {
                keys[r->id()] = sqlText(r->name());
            }
        });
        forEachPresentRow(m_buffer, Pdb::PAGE_TYPE_ARTWORK, [&](kaitai::kstruct *body) {
            if (auto *r = dynamic_cast<Pdb::artwork_row_t *>(body)) {
                artwork[r->id()] = sqlText(r->path());
            }
        });
        const auto nameOf = [](const std::map<uint32_t, std::string> &names, uint32_t id) {
            const auto found = names.find(id);
            return id == 0 || found == names.end() ? std::string() : found->second;
        };
        int rowsWithTheId = 0;
        bool asWritten = false;
        forEachPresentRow(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body) {
            auto *r = dynamic_cast<Pdb::track_row_t *>(body);
            if (!r || r->id() != row.id) {
                return;
            }
            ++rowsWithTheId;
            const auto album = albums.find(r->album_id());
            asWritten = sqlText(r->title()) == track.title && sqlText(r->file_path()) == path
                        && sqlText(r->filename()) == row.filename && sqlText(r->comment()) == track.comment
                        && sqlText(r->analyze_path()) == track.analyzePath && sqlText(r->date_added()) == track.date
                        && r->tempo() == row.tempo && r->duration() == row.duration && r->file_size() == row.fileSize
                        && r->sample_rate() == row.sampleRate && r->bitrate() == row.bitrate
                        && nameOf(artists, r->artist_id()) == track.artist && nameOf(artists, r->remixer_id()) == track.remixer
                        && nameOf(artists, r->composer_id()) == track.composer
                        && (track.album.empty() ? r->album_id() == 0
                                                : album != albums.end() && album->second.second == track.album
                                                      && nameOf(artists, album->second.first) == track.albumArtist)
                        && nameOf(genres, r->genre_id()) == track.genre && nameOf(labels, r->label_id()) == track.label
                        && nameOf(keys, r->key_id()) == track.key && nameOf(artwork, r->artwork_id()) == track.artworkPath;
        });
        if (rowsWithTheId != 1 || !asWritten) {
            throw std::runtime_error("export.pdb: the row made for " + path + " does not read back as written; not kept");
        }
        return row.id;
    } catch (...) {
        m_buffer = bufferBefore;
        m_editedPageIndices = editedBefore;
        m_appendedPages = appendedBefore;
        m_rowsAdded = rowsAddedBefore;
        // What the index learnt of the rows taken back.
        dropIndex();
        throw;
    }
}

uint32_t PdbRowWriter::addTrack(const NewTrack &track)
{
    if (!m_indexed) {
        return addTrackUnindexed(track);
    }
    if (m_format != Format::Export) {
        throw std::logic_error("tracks live in export.pdb");
    }
    if (const std::string refusal = newTrackRefusal(track); !refusal.empty()) {
        throw std::invalid_argument(refusal);
    }
    const std::string &path = track.pathOnStick;
    const uint16_t fileType = pdbFileType(path);
    {
        // What the walk this replaced met first, row by row in table
        // order: a file_path it could not read (it threw), a row naming the
        // file, then, when the track has an analysis file, an analyze_path
        // it could not read (it threw) or a row naming the analysis file.
        // Of one row, in that order; a row whose file_path cannot be read
        // has nothing else in the index.
        const TrackTableIndex &tracks = trackIndex();
        const auto firstOf = [](const std::map<std::string, std::set<std::uint64_t>> &places,
                                const std::string &key) -> std::optional<std::uint64_t> {
            const auto found = places.find(key);
            if (found == places.end() || found->second.empty()) {
                return std::nullopt;
            }
            return *found->second.begin();
        };
        const auto firstUnreadable = [](const std::map<std::uint64_t, Unreadable> &rows) -> std::optional<std::uint64_t> {
            return rows.empty() ? std::nullopt : std::optional<std::uint64_t>(rows.begin()->first);
        };
        const bool analysed = !track.analyzePath.empty();
        enum Met { PathUnreadable, NamesFile, AnalysisUnreadable, NamesAnalysis };
        std::optional<std::pair<std::uint64_t, Met>> first;
        const auto consider = [&](std::optional<std::uint64_t> order, Met met) {
            if (order && (!first || std::make_pair(*order, met) < *first)) {
                first = std::make_pair(*order, met);
            }
        };
        consider(firstUnreadable(tracks.unreadablePath), PathUnreadable);
        consider(firstOf(tracks.byPathKey, application::normalizedPathKey(path)), NamesFile);
        if (analysed) {
            consider(firstUnreadable(tracks.unreadableAnalysis), AnalysisUnreadable);
            consider(firstOf(tracks.byAnalysisKey, application::normalizedPathKey(track.analyzePath)), NamesAnalysis);
        }
        if (first) {
            const auto &[order, met] = *first;
            switch (met) {
            case PathUnreadable:
                std::rethrow_exception(tracks.unreadablePath.at(order).error);
            case NamesFile: {
                const auto &[id, existing] = tracks.rowsInOrder.at(order);
                throw std::invalid_argument("export.pdb: track " + std::to_string(id) + " already names " + existing);
            }
            case AnalysisUnreadable:
                std::rethrow_exception(tracks.unreadableAnalysis.at(order).error);
            case NamesAnalysis:
                // Two rows on one analysis file share its cues.
                throw std::invalid_argument("export.pdb: track " + std::to_string(tracks.rowsInOrder.at(order).first)
                                            + " already names the analysis file " + track.analyzePath);
            }
        }
    }

    // All of it or none: a row that cannot be placed after its artist
    // was leaves the buffer, and the index, as they were.
    beginUndo();
    try {
        // A one-name lookup row (genre, label, key, artwork, artist): the
        // id of the present row spelled exactly `name`, made when there
        // is none; 0, "none", for an empty name.
        const auto named = [&](uint32_t tableType, const std::string &name) -> uint32_t {
            if (name.empty()) {
                return 0;
            }
            const NameTableIndex &index = nameIndex(tableType);
            if (const auto found = index.idByName.find(name); found != index.idByName.end()) {
                return found->second;
            }
            const uint32_t id = idAfter(index.highestId, "lookup");
            addRow(tableType, [&](uint32_t rowIndex) {
                if (tableType == ArtistsTableType) {
                    return encodePdbArtistRow(rowIndex, id, name);
                }
                return tableType == KeysTableType ? encodePdbKeyRow(id, name) : encodePdbNameRow(id, name);
            });
            return id;
        };

        PdbTrackRowFields row;
        row.artistId = named(ArtistsTableType, track.artist);
        row.remixerId = named(ArtistsTableType, track.remixer);
        row.composerId = named(ArtistsTableType, track.composer);
        const uint32_t albumArtistId = named(ArtistsTableType, track.albumArtist);
        if (!track.album.empty()) {
            const AlbumTableIndex &albums = albumIndex();
            if (const auto found = albums.idByArtistAndName.find({albumArtistId, track.album});
                found != albums.idByArtistAndName.end() && found->second != 0) {
                row.albumId = found->second;
            } else {
                row.albumId = idAfter(albums.highestId, "album");
                addRow(AlbumsTableType, [&](uint32_t rowIndex) {
                    return encodePdbAlbumRow(rowIndex, row.albumId, albumArtistId, track.album);
                });
            }
        }
        row.genreId = named(GenresTableType, track.genre);
        row.labelId = named(LabelsTableType, track.label);
        row.keyId = named(KeysTableType, track.key);
        row.artworkId = named(ArtworkTableType, track.artworkPath);

        row.id = idAfter(std::max({trackIndex().highestId, entryIndex().highestTrackId, historyHighestTrackId()}), "track");
        row.sampleRate = static_cast<uint32_t>(track.sampleRateHz);
        row.fileSize = static_cast<uint32_t>(track.fileSizeBytes);
        row.bitrate = static_cast<uint32_t>(track.bitrate);
        row.trackNumber = static_cast<uint32_t>(track.trackNumber);
        row.tempo = static_cast<uint32_t>(track.bpm * 100.0 + 0.5);
        row.discNumber = static_cast<uint16_t>(track.discNumber);
        row.year = static_cast<uint16_t>(track.year);
        row.sampleDepth = static_cast<uint16_t>(track.sampleDepth);
        row.duration = static_cast<uint16_t>(track.durationSeconds);
        row.fileType = fileType;
        row.dateAdded = track.date;
        row.analyzePath = track.analyzePath;
        // rekordbox dates the analysis; a row without one has no date.
        row.analyzeDate = track.analyzePath.empty() ? std::string() : track.date;
        row.comment = track.comment;
        row.title = track.title;
        const size_t slash = path.rfind('/');  // path-ok: the track's file name, from its file path
        row.filename = path.substr(slash + 1);
        row.filePath = path;
        const RowAt where = addRow(TracksTableType, [&](uint32_t rowIndex) {
            row.rowIndex = rowIndex;
            std::string bytes = encodePdbTrackRow(row);
            bytes.resize(paddedRowSize(bytes.size() + TrackRowRoom), '\0');
            return bytes;
        });

        // Read back before it is trusted, with the parser the app reads
        // a stick with: the row with every string it holds, and each id
        // it names leading to the name that was asked for. commit()'s own
        // check walks the track, artist and playlist tables without
        // their strings, and none of the other tables written here. The
        // row and the rows its ids lead to are read where they are, a page
        // each; the row's id is above every id the table has held, so no
        // other row has it.
        PageReader reader(m_buffer);
        const auto nameOf = [&](uint32_t tableType, uint32_t id) -> std::string {
            if (id == 0) {
                return {};
            }
            const NameTableIndex &index = nameIndex(tableType);
            const auto at = index.rowById.find(id);
            if (at == index.rowById.end()) {
                return {};
            }
            const auto [readId, name] = lookupRowName(reader.presentRow(at->second.page, at->second.row));
            return readId == id ? name : std::string();
        };
        const auto albumReads = [&](uint32_t albumId) {
            if (track.album.empty()) {
                return albumId == 0;
            }
            const AlbumTableIndex &albums = albumIndex();
            const auto at = albums.rowById.find(albumId);
            if (at == albums.rowById.end()) {
                return false;
            }
            auto *album = dynamic_cast<Pdb::album_row_t *>(reader.presentRow(at->second.page, at->second.row));
            return album != nullptr && album->id() == albumId && sqlText(album->name()) == track.album
                   && nameOf(ArtistsTableType, album->artist_id()) == track.albumArtist;
        };
        auto *r = dynamic_cast<Pdb::track_row_t *>(reader.presentRow(where.page, where.row));
        const bool asWritten =
            r != nullptr && r->id() == row.id && trackIndex().highestId == row.id && sqlText(r->title()) == track.title
            && sqlText(r->file_path()) == path && sqlText(r->filename()) == row.filename
            && sqlText(r->comment()) == track.comment && sqlText(r->analyze_path()) == track.analyzePath
            && sqlText(r->date_added()) == track.date && r->tempo() == row.tempo && r->duration() == row.duration
            && r->file_size() == row.fileSize && r->sample_rate() == row.sampleRate && r->bitrate() == row.bitrate
            && nameOf(ArtistsTableType, r->artist_id()) == track.artist
            && nameOf(ArtistsTableType, r->remixer_id()) == track.remixer
            && nameOf(ArtistsTableType, r->composer_id()) == track.composer && albumReads(r->album_id())
            && nameOf(GenresTableType, r->genre_id()) == track.genre && nameOf(LabelsTableType, r->label_id()) == track.label
            && nameOf(KeysTableType, r->key_id()) == track.key && nameOf(ArtworkTableType, r->artwork_id()) == track.artworkPath;
        if (!asWritten) {
            throw std::runtime_error("export.pdb: the row made for " + path + " does not read back as written; not kept");
        }
        endUndo();
        return row.id;
    } catch (...) {
        undo();
        throw;
    }
}

std::vector<uint32_t> PdbRowWriter::trackIdsWithFilePath(const std::string &pathOnStick) const
{
    if (m_indexed && m_format == Format::Export) {
        const TrackTableIndex &tracks = trackIndex();
        // The walk this replaced read every row's file_path, and threw at
        // the first it could not.
        if (!tracks.unreadablePath.empty()) {
            std::rethrow_exception(tracks.unreadablePath.begin()->second.error);
        }
        const auto found = tracks.idsByPath.find(pathOnStick);
        return found == tracks.idsByPath.end() ? std::vector<uint32_t>() : found->second;
    }
    std::vector<uint32_t> ids;
    std::istringstream iss(m_buffer);
    kaitai::kstream ks(&iss);
    Pdb pdb(false, &ks);
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
            continue;
        }
        countWalk();
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    countRow();
                    if (!row->present()) {
                        continue;
                    }
                    auto *t = dynamic_cast<Pdb::track_row_t *>(row->body());
                    if (!t) {
                        continue;
                    }
                    std::string path = sqlText(t->file_path());
                    while (!path.empty() && (path.back() == ' ' || path.back() == '\t')) {
                        path.pop_back();
                    }
                    if (path == pathOnStick) {
                        ids.push_back(t->id());
                    }
                }
            }
        });
    }
    return ids;
}

std::vector<uint32_t> PdbRowWriter::trackIdsForFile(const std::string &pioneerRoot, const std::string &file,
                                                    paths::AskWhoseRow *ask) const
{
    // The readers' spelling of the stick root, so a row joins to the
    // same path here as there.
    const std::string stickRoot = paths::normalStickRootForCatalogPath(pioneerRoot);
    // The exact lookup first: the file's own spelling below the stick
    // root, made from the strings alone (#180). Through the filesystem
    // (std::filesystem::relative()) it was the disk's letter case on
    // Windows under MSVC, and a link's target on every platform that
    // follows one, so where a file has rows in two spellings the row in
    // the disk's spelling came first rather than the one the caller named,
    // and which one depended on the toolchain. A file not below the root
    // as spelled (given through a link to it) has no exact spelling; the
    // key lookup below does not follow links either.
    std::vector<uint32_t> ids;
    if (const std::optional<std::string> exact = paths::spellingBelowStickRoot(stickRoot, file)) {
        ids = trackIdsWithFilePath(*exact);
    }

    std::string wanted;
    try {
        wanted = application::normalizedPathKey(file);
    } catch (const std::exception &) {
        return ids;
    }
    if (wanted.empty()) {
        return ids;
    }
    // A row found by its key, unless it is one of those already or the
    // filesystem says its spelling and the file's are two files.
    const bool listed = !ids.empty();
    std::vector<std::pair<uint32_t, std::string>> otherwise;  // with `ask`: taken in another spelling
    const auto take = [&](uint32_t id, const std::string &joined, paths::FolderNames &folders) {
        if (std::find(ids.begin(), ids.end(), id) != ids.end()) {
            return;
        }
        if (!paths::spelledAlike(joined, file)) {
            const std::optional<bool> same = ask ? paths::isRowOfFile(joined, file, ask->folders)
                                                 : paths::sameFileOnStick(joined, file, folders);
            if (ask && !same) {
                ask->unsure = true;
                return;
            }
            if (same && !*same) {
                return;
            }
            if (ask) {
                otherwise.emplace_back(id, joined);
            }
        }
        ids.push_back(id);
    };
    // Of those, the ones that may be another track's, which has lost its file.
    const auto leaveAnotherTracks = [&]() {
        if (otherwise.empty()) {
            return;
        }
        std::vector<std::string> spelled;
        for (const auto &[id, path] : otherwise) {
            spelled.push_back(path);
        }
        const std::vector<bool> anothers = paths::mayBeAnotherTracks(spelled, file, listed, *ask);
        for (std::size_t i = 0; i < otherwise.size(); ++i) {
            if (anothers[i]) {
                ask->unsure = true;
                std::erase(ids, otherwise[i].first);
            }
        }
    };
    if (m_indexed && m_format == Format::Export) {
        TrackTableIndex &tracks = trackIndex();
        if (!tracks.unreadablePath.empty()) {
            std::rethrow_exception(tracks.unreadablePath.begin()->second.error);
        }
        fileKeysFor(tracks, stickRoot);
        if (const auto found = tracks.byFileKey.rows.find(wanted); found != tracks.byFileKey.rows.end()) {
            for (const auto &[id, joined] : found->second) {
                take(id, joined, tracks.byFileKey.folders);
            }
        }
        leaveAnotherTracks();
        return ids;
    }
    for (const auto &[id, path] : trackFilePaths()) {
        if (const auto [joined, key] = readersFile(stickRoot, path); key == wanted) {
            take(id, joined, m_walkFolders);
        }
    }
    leaveAnotherTracks();
    return ids;
}

void PdbRowWriter::checkTrackStringsReadable() const
{
    if (m_format != Format::Export) {
        throw std::logic_error("tracks live in export.pdb");
    }
    if (m_indexed) {
        const TrackTableIndex &tracks = trackIndex();
        if (!tracks.unreadablePath.empty()) {
            std::rethrow_exception(tracks.unreadablePath.begin()->second.error);
        }
        if (!tracks.unreadableAnalysis.empty()) {
            std::rethrow_exception(tracks.unreadableAnalysis.begin()->second.error);
        }
        return;
    }
    std::exception_ptr pathError;
    std::exception_ptr analysisError;
    forEachPresentRowAt(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body, uint32_t, uint32_t) {
        auto *row = dynamic_cast<Pdb::track_row_t *>(body);
        if (!row) {
            return;
        }
        try {
            (void)sqlText(row->file_path());
        } catch (const std::exception &) {
            if (!pathError) {
                pathError = std::current_exception();
            }
            return;
        }
        try {
            (void)application::normalizedPathKey(sqlText(row->analyze_path()));
        } catch (const std::exception &) {
            if (!analysisError) {
                analysisError = std::current_exception();
            }
        }
    });
    if (pathError) {
        std::rethrow_exception(pathError);
    }
    if (analysisError) {
        std::rethrow_exception(analysisError);
    }
}

std::vector<uint32_t> PdbRowWriter::trackIdsNamingAnalysisFile(const std::string &analyzePath) const
{
    if (m_format != Format::Export) {
        throw std::logic_error("tracks live in export.pdb");
    }
    const std::vector<std::string> keys = analysisFileSetKeys(analyzePath);
    std::vector<uint32_t> ids;
    if (keys.empty()) {
        return ids;
    }
    if (m_indexed) {
        const TrackTableIndex &tracks = trackIndex();
        // A row whose strings cannot be read may name the file: no answer
        // is given without it. Its file_path first, as the index reads it
        // first (an unreadable one leaves the analyze_path unread).
        if (!tracks.unreadablePath.empty()) {
            std::rethrow_exception(tracks.unreadablePath.begin()->second.error);
        }
        if (!tracks.unreadableAnalysis.empty()) {
            std::rethrow_exception(tracks.unreadableAnalysis.begin()->second.error);
        }
        std::set<std::uint64_t> places;
        for (const std::string &key : keys) {
            if (const auto found = tracks.byAnalysisKey.find(key); found != tracks.byAnalysisKey.end()) {
                places.insert(found->second.begin(), found->second.end());
            }
        }
        for (const std::uint64_t order : places) {
            ids.push_back(tracks.rowsInOrder.at(order).first);
        }
        return ids;
    }
    // Without the index: every row read, for the test that holds the
    // indexed answer against this one. What it throws is what the index
    // keeps: the first row whose file_path cannot be read, else the first
    // whose analyze_path cannot.
    std::exception_ptr pathError;
    std::exception_ptr analysisError;
    forEachPresentRowAt(m_buffer, Pdb::PAGE_TYPE_TRACKS, [&](kaitai::kstruct *body, uint32_t, uint32_t) {
        auto *row = dynamic_cast<Pdb::track_row_t *>(body);
        if (!row) {
            return;
        }
        try {
            (void)sqlText(row->file_path());
        } catch (const std::exception &) {
            if (!pathError) {
                pathError = std::current_exception();
            }
            return;
        }
        std::string key;
        try {
            key = application::normalizedPathKey(sqlText(row->analyze_path()));
        } catch (const std::exception &) {
            if (!analysisError) {
                analysisError = std::current_exception();
            }
            return;
        }
        if (std::find(keys.begin(), keys.end(), key) != keys.end()) {
            ids.push_back(row->id());
        }
    });
    if (pathError) {
        std::rethrow_exception(pathError);
    }
    if (analysisError) {
        std::rethrow_exception(analysisError);
    }
    return ids;
}

std::vector<std::pair<uint32_t, std::string>> PdbRowWriter::trackFilePaths() const
{
    std::vector<std::pair<uint32_t, std::string>> rows;
    if (m_indexed && m_format == Format::Export) {
        const TrackTableIndex &tracks = trackIndex();
        if (!tracks.unreadablePath.empty()) {
            std::rethrow_exception(tracks.unreadablePath.begin()->second.error);
        }
        for (const auto &[order, row] : tracks.rowsInOrder) {
            rows.emplace_back(row.first, trimmedPath(row.second));
        }
        return rows;
    }
    std::istringstream iss(m_buffer);
    kaitai::kstream ks(&iss);
    Pdb pdb(false, &ks);
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
            continue;
        }
        countWalk();
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    countRow();
                    if (!row->present()) {
                        continue;
                    }
                    auto *t = dynamic_cast<Pdb::track_row_t *>(row->body());
                    if (t) {
                        rows.emplace_back(t->id(), trimmedPath(sqlText(t->file_path())));
                    }
                }
            }
        });
    }
    return rows;
}

std::vector<PdbRowWriter::PlaylistTreeNode> PdbRowWriter::playlistTree() const
{
    std::vector<PlaylistTreeNode> nodes;
    for (const auto &r : treeRowsOf(m_buffer)) {
        nodes.push_back({r.id, r.parentId, r.sortOrder, r.isFolder, r.name});
    }
    return nodes;
}

uint32_t PdbRowWriter::createPlaylist(uint32_t parentId, const std::string &name, bool isFolder, std::optional<size_t> position, bool titleMayHoldSlash)
{
    if (m_format != Format::Export) {
        throw std::logic_error("playlists live in export.pdb");
    }
    if (name.empty() || (!titleMayHoldSlash && name.find('/') != std::string::npos)) {  // path-ok: refuses a title with a slash, never cuts one
        throw std::invalid_argument("a playlist name must be non-empty and hold no '/'");
    }
    const auto tree = treeRowsOf(m_buffer);
    // Playlists are matched by path across the three libraries, so a level
    // holds a name once.
    for (const auto &r : tree) {
        if (r.parentId == parentId && r.name == name) {
            throw std::invalid_argument("\"" + name + "\" is already there");
        }
    }
    if (parentId != 0) {
        const auto parent = std::find_if(tree.begin(), tree.end(), [&](const auto &r) { return r.id == parentId; });
        if (parent == tree.end() || !parent->isFolder) {
            throw std::invalid_argument("export.pdb has no folder " + std::to_string(parentId));
        }
    }
    const uint32_t id = highestPlaylistTreeId(m_buffer) + 1;
    std::vector<TreeRowSlot> level = siblingsOf(m_buffer, parentId);
    TreeRowSlot added;
    added.id = id;
    added.parentId = parentId;
    added.isFolder = isFolder;
    added.nameBytes = encodeDeviceSqlString(name);
    const size_t at = std::min(position.value_or(level.size()), level.size());
    level.insert(level.begin() + static_cast<std::ptrdiff_t>(at), added);
    rewriteTreeLevel(parentId, level);
    return id;
}

bool PdbRowWriter::renamePlaylist(uint32_t id, const std::string &name, bool titleMayHoldSlash)
{
    if (m_format != Format::Export) {
        throw std::logic_error("playlists live in export.pdb");
    }
    if (name.empty() || (!titleMayHoldSlash && name.find('/') != std::string::npos)) {  // path-ok: refuses a title with a slash, never cuts one
        throw std::invalid_argument("a playlist name must be non-empty and hold no '/'");
    }
    const auto tree = treeRowsOf(m_buffer);
    const auto node = std::find_if(tree.begin(), tree.end(), [&](const auto &r) { return r.id == id; });
    if (node == tree.end()) {
        throw std::invalid_argument("export.pdb has no playlist " + std::to_string(id));
    }
    if (node->name == name) {
        return false;
    }
    for (const auto &r : tree) {
        if (r.parentId == node->parentId && r.id != id && r.name == name) {
            throw std::invalid_argument("\"" + name + "\" is already there");
        }
    }
    std::vector<TreeRowSlot> level = siblingsOf(m_buffer, node->parentId);
    for (auto &slot : level) {
        if (slot.id == id) {
            slot.nameBytes = encodeDeviceSqlString(name);
        }
    }
    rewriteTreeLevel(node->parentId, level);
    return true;
}

bool PdbRowWriter::movePlaylist(uint32_t id, uint32_t newParentId, std::optional<uint32_t> beforeId)
{
    if (m_format != Format::Export) {
        throw std::logic_error("playlists live in export.pdb");
    }
    const auto tree = treeRowsOf(m_buffer);
    const auto node = std::find_if(tree.begin(), tree.end(), [&](const auto &r) { return r.id == id; });
    if (node == tree.end()) {
        throw std::invalid_argument("export.pdb has no playlist " + std::to_string(id));
    }
    if (newParentId != 0) {
        const auto parent = std::find_if(tree.begin(), tree.end(), [&](const auto &r) { return r.id == newParentId; });
        if (parent == tree.end() || !parent->isFolder) {
            throw std::invalid_argument("export.pdb has no folder " + std::to_string(newParentId));
        }
        // Up from the new parent: meeting the node means it would hold
        // itself. The walk stops at a loop already in the file.
        std::set<uint32_t> seen;
        for (uint32_t at = newParentId; at != 0 && seen.insert(at).second;) {
            if (at == id) {
                throw std::invalid_argument("a folder cannot go inside itself");
            }
            const auto up = std::find_if(tree.begin(), tree.end(), [&](const auto &r) { return r.id == at; });
            at = up == tree.end() ? 0 : up->parentId;
        }
    }
    if (beforeId && *beforeId == id) {
        throw std::invalid_argument("a playlist cannot go before itself");
    }
    std::vector<TreeRowSlot> joined = siblingsOf(m_buffer, newParentId);
    TreeRowSlot moved;
    for (const auto &slot : siblingsOf(m_buffer, node->parentId)) {
        if (slot.id == id) {
            moved = slot;
        }
    }
    const std::vector<TreeRowSlot> before = joined;
    std::erase_if(joined, [&](const auto &slot) { return slot.id == id; });
    for (const auto &r : tree) {
        if (r.parentId == newParentId && r.id != id && r.name == node->name) {
            throw std::invalid_argument("\"" + node->name + "\" is already there");
        }
    }
    auto at = joined.end();
    if (beforeId) {
        at = std::find_if(joined.begin(), joined.end(), [&](const auto &slot) { return slot.id == *beforeId; });
        if (at == joined.end()) {
            throw std::invalid_argument("export.pdb has no " + std::to_string(*beforeId) + " in that folder");
        }
    }
    moved.parentId = newParentId;
    joined.insert(at, moved);
    if (node->parentId == newParentId) {
        const auto ids = [](const std::vector<TreeRowSlot> &level) {
            std::vector<uint32_t> out;
            for (const auto &slot : level) {
                out.push_back(slot.id);
            }
            return out;
        };
        if (ids(joined) == ids(before)) {
            return false;
        }
        rewriteTreeLevel(newParentId, joined);
        return true;
    }
    std::vector<TreeRowSlot> left = siblingsOf(m_buffer, node->parentId);
    std::erase_if(left, [&](const auto &slot) { return slot.id == id; });
    // Both levels' rows placed before anything goes, so a refusal changes
    // nothing; then both levels' old rows deleted and the new written.
    std::vector<std::string> rows;
    for (size_t i = 0; i < left.size(); ++i) {
        rows.push_back(treeRowBytes(left[i], static_cast<uint32_t>(i)));
    }
    for (size_t i = 0; i < joined.size(); ++i) {
        rows.push_back(treeRowBytes(joined[i], static_cast<uint32_t>(i)));
    }
    const auto placement = placeRows(PlaylistTreeTableType, rows);
    for (const auto &r : tree) {
        if (r.parentId == node->parentId || r.parentId == newParentId) {
            deleteRowAt(r.row.pageIndex, r.row.presentFlagsOffset, r.row.rowIndexBit);
        }
    }
    writeRows(placement, rows);
    return true;
}

bool PdbRowWriter::reorderPlaylistLevel(uint32_t parentId, const std::vector<uint32_t> &ids)
{
    if (m_format != Format::Export) {
        throw std::logic_error("playlists live in export.pdb");
    }
    const std::vector<TreeRowSlot> level = siblingsOf(m_buffer, parentId);
    std::vector<uint32_t> now;
    for (const auto &slot : level) {
        now.push_back(slot.id);
    }
    std::vector<uint32_t> a = now;
    std::vector<uint32_t> b = ids;
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    if (a != b) {
        throw std::invalid_argument("a new order must hold every playlist of the level once, and nothing else");
    }
    if (now == ids) {
        return false;
    }
    std::vector<TreeRowSlot> reordered;
    reordered.reserve(level.size());
    for (const uint32_t id : ids) {
        reordered.push_back(*std::find_if(level.begin(), level.end(), [&](const auto &slot) { return slot.id == id; }));
    }
    rewriteTreeLevel(parentId, reordered);
    return true;
}

size_t PdbRowWriter::deletePlaylist(uint32_t id)
{
    const auto tree = treeRowsOf(m_buffer);
    const auto node = std::find_if(tree.begin(), tree.end(), [&](const auto &r) { return r.id == id; });
    if (node == tree.end()) {
        return 0;
    }
    // The node and everything under it, folders included.
    std::set<uint32_t> doomed{id};
    for (bool grew = true; grew;) {
        grew = false;
        for (const auto &r : tree) {
            if (doomed.count(r.parentId) && doomed.insert(r.id).second) {
                grew = true;
            }
        }
    }
    std::vector<TreeRowSlot> level;
    for (auto &slot : siblingsOf(m_buffer, node->parentId)) {
        if (slot.id != id) {
            level.push_back(slot);
        }
    }
    // Room for the rewritten level first, so a refusal changes nothing.
    std::vector<std::string> rows;
    for (size_t i = 0; i < level.size(); ++i) {
        rows.push_back(treeRowBytes(level[i], static_cast<uint32_t>(i)));
    }
    const auto placement = placeRows(PlaylistTreeTableType, rows);
    for (const auto &r : tree) {
        if (doomed.count(r.id) && r.parentId != node->parentId) {
            deleteRowAt(r.row.pageIndex, r.row.presentFlagsOffset, r.row.rowIndexBit);
        }
        if (doomed.count(r.id) && !r.isFolder) {
            for (const auto &e : playlistEntriesOf(m_buffer, r.id)) {
                deleteRowAt(e.row.pageIndex, e.row.presentFlagsOffset, e.row.rowIndexBit);
            }
        }
    }
    for (const auto &r : tree) {
        if (r.parentId == node->parentId) {
            deleteRowAt(r.row.pageIndex, r.row.presentFlagsOffset, r.row.rowIndexBit);
        }
    }
    writeRows(placement, rows);
    return doomed.size();
}

bool PdbRowWriter::reorderPlaylist(uint32_t playlistId, const std::vector<uint32_t> &trackIds)
{
    const auto entries = playlistEntriesOf(m_buffer, playlistId);
    std::vector<uint32_t> now;
    for (const auto &e : entries) {
        now.push_back(e.trackId);
    }
    if (now == trackIds) {
        return false;
    }
    std::vector<uint32_t> a = now;
    std::vector<uint32_t> b = trackIds;
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    if (a != b) {
        throw std::invalid_argument("a new order must hold the playlist's tracks, each as often as now");
    }
    rewritePlaylistEntries(playlistId, trackIds);
    return true;
}

void PdbRowWriter::requireRoomForPlaylist(uint32_t playlistId) const
{
    const std::vector<std::string> rows(playlistEntriesOf(m_buffer, playlistId).size(), playlistEntryRowBytes(0, 0, playlistId));
    (void)placeRows(PlaylistEntriesTableType, rows);
}

std::vector<uint32_t> PdbRowWriter::playlistTrackIds(uint32_t playlistId) const
{
    std::vector<uint32_t> ids;
    for (const auto &e : playlistEntriesOf(m_buffer, playlistId)) {
        ids.push_back(e.trackId);
    }
    return ids;
}

void PdbRowWriter::rewritePlaylistEntries(uint32_t playlistId, const std::vector<uint32_t> &trackIds)
{
    // undo() has no page kept from before a row is deleted or changed here.
    if (m_undo) {
        throw std::logic_error("export.pdb: a playlist cannot be written anew inside an edit that can be undone");
    }
    const auto old = playlistEntriesOf(m_buffer, playlistId);
    std::vector<std::string> rows;
    for (size_t i = 0; i < trackIds.size(); ++i) {
        rows.push_back(playlistEntryRowBytes(static_cast<uint32_t>(i + 1), trackIds[i], playlistId));
    }
    // Written anew since the last commit already (#599): the rows are this
    // writer's own and on no stick yet, so they take the new list and those
    // left over go. A playlist changed a hundred times in one save is then
    // written anew once, not a hundred times with the rows before left as
    // gaps.
    const auto added = m_rowsAdded.find(PlaylistEntriesTableType);
    const auto addedHere = [&](const PlaylistEntryRow &e) {
        return added->second.contains(rowAt(e.row.pageIndex, e.row.presentFlagsOffset, e.row.rowIndexBit));
    };
    if (added != m_rowsAdded.end() && rows.size() <= old.size() && std::all_of(old.begin(), old.end(), addedHere)) {
        for (size_t i = 0; i < rows.size(); ++i) {
            std::copy(rows[i].begin(), rows[i].end(), m_buffer.begin() + static_cast<std::ptrdiff_t>(old[i].row.rowBodyOffset));
            markEdited(old[i].row.pageIndex);
        }
        for (size_t i = rows.size(); i < old.size(); ++i) {
            deleteRowAt(old[i].row.pageIndex, old[i].row.presentFlagsOffset, old[i].row.rowIndexBit);
        }
        dropIndex(PlaylistEntriesTableType);
        return;
    }
    const auto placement = placeRows(PlaylistEntriesTableType, rows);
    for (const auto &e : old) {
        deleteRowAt(e.row.pageIndex, e.row.presentFlagsOffset, e.row.rowIndexBit);
    }
    writeRows(placement, rows);
}

void PdbRowWriter::rewriteTreeLevel(uint32_t parentId, const std::vector<TreeRowSlot> &level)
{
    const auto tree = treeRowsOf(m_buffer);
    // rekordbox changes one level of the tree by deleting all of its rows
    // and adding them again, sort_order 0 on (#62's reference export:
    // creating, reordering and deleting each rewrote the top level).
    std::vector<std::string> rows;
    for (size_t i = 0; i < level.size(); ++i) {
        rows.push_back(treeRowBytes(level[i], static_cast<uint32_t>(i)));
    }
    const auto placement = placeRows(PlaylistTreeTableType, rows);
    for (const auto &r : tree) {
        if (r.parentId == parentId) {
            deleteRowAt(r.row.pageIndex, r.row.presentFlagsOffset, r.row.rowIndexBit);
        }
    }
    writeRows(placement, rows);
}

void PdbRowWriter::listDeletionInTableIndex(uint32_t pageIndex, uint16_t &tagPagesListed)
{
    // rekordbox lists a playlist or playlist-tree page it deleted rows
    // from on the table's index page (its first): the entry is the page
    // index shifted left by three, num_entries and next_offset one higher
    // (#62's reference exports: page 17 for entries, 16 and 65 for the
    // tree). Only the plain case is written, an index whose
    // entries are all in use with no free list (first_empty 0x1fff);
    // an index with freed slots is left as it is, as rekordbox itself
    // leaves some pages with deletions unlisted.
    //
    // For exportExt.pdb's tagged tracks it was seen to write the entry's low
    // bits, and the entries this edit made: how many, and the first.
    const size_t lenPage = readU32LE(m_buffer, HeaderLenPageOffset);
    const size_t pageBase = lenPage * pageIndex;
    const uint32_t tableType = readU32LE(m_buffer, pageBase + 8);
    const bool tagTracks = m_format == Format::ExportExt && tableType == TagTracksTableType;
    if (!tagTracks
        && (m_format != Format::Export || (tableType != PlaylistEntriesTableType && tableType != PlaylistTreeTableType))) {
        return;
    }
    const uint32_t numTables = readU32LE(m_buffer, HeaderNumTablesOffset);
    for (uint32_t t = 0; t < numTables; ++t) {
        const size_t entry = TablesOffset + TableEntrySize * t;
        if (readU32LE(m_buffer, entry) != tableType) {
            continue;
        }
        const uint32_t indexPage = readU32LE(m_buffer, entry + 8);
        const size_t base = lenPage * indexPage;
        if (base + lenPage > m_buffer.size() || (static_cast<unsigned char>(m_buffer[base + 27]) & 0x40) == 0) {
            return;
        }
        const uint16_t capacity = readU16LE(m_buffer, base + IndexCapacityOffset);
        const uint16_t nextOffset = readU16LE(m_buffer, base + IndexNextOffsetOffset);
        const uint16_t numEntries = readU16LE(m_buffer, base + IndexNumEntriesOffset);
        const uint16_t firstEmpty = readU16LE(m_buffer, base + IndexFirstEmptyOffset);
        const size_t entries = base + IndexEntriesOffset;
        if (firstEmpty != IndexNoFreeSlot || numEntries != nextOffset || nextOffset >= capacity
            || entries + 4u * (nextOffset + 1u) > base + lenPage) {
            return;
        }
        for (uint16_t i = 0; i < nextOffset; ++i) {
            if (readU32LE(m_buffer, entries + 4u * i) >> 3 == pageIndex) {
                return;
            }
        }
        if (readU32LE(m_buffer, entries + 4u * nextOffset) != IndexEmptySlot) {
            return;
        }
        writeU32LE(m_buffer, entries + 4u * nextOffset, pageIndex << 3 | (tagTracks ? IndexEntryRowsDeleted : 0u));
        if (tagTracks) {
            if (tagPagesListed == 0) {
                writeU16LE(m_buffer, base + 34, nextOffset);
            }
            writeU16LE(m_buffer, base + 32, ++tagPagesListed);
        }
        writeU16LE(m_buffer, base + IndexNextOffsetOffset, static_cast<uint16_t>(nextOffset + 1));
        writeU16LE(m_buffer, base + IndexNumEntriesOffset, static_cast<uint16_t>(numEntries + 1));
        m_editedPageIndices.insert(indexPage);
        return;
    }
}

void PdbRowWriter::closeEdit()
{
    if (m_editedPageIndices.empty()) {
        return;
    }
    const uint32_t lenPage = readU32LE(m_buffer, HeaderLenPageOffset);
    const uint32_t currentSequence = readU32LE(m_buffer, HeaderSequenceOffset);
    // A page this edit deleted rows from records them as its last
    // transaction, the way rekordbox does: the count, the first row, and
    // transaction flags marking exactly those rows.
    for (const auto &[pageIndex, rows] : m_deletedRowsByPage) {
        if (rows.empty() || m_appendedPages.contains(pageIndex)) {
            continue;
        }
        const size_t base = static_cast<size_t>(lenPage) * pageIndex;
        const uint32_t numRowOffsets = readU32LE(m_buffer, base + 24) & 0x1FFFu;
        const size_t groups = numRowOffsets == 0 ? 0 : (numRowOffsets - 1) / 16 + 1;
        for (size_t g = 0; g < groups; ++g) {
            writeU16LE(m_buffer, base + lenPage - g * 0x24 - 2, 0);
        }
        for (const uint32_t row : rows) {
            const size_t flagsAt = base + lenPage - (row / 16) * 0x24 - 2;
            writeU16LE(m_buffer, flagsAt, static_cast<uint16_t>(readU16LE(m_buffer, flagsAt) | (1u << (row % 16))));
        }
        writeU16LE(m_buffer, base + 32, static_cast<uint16_t>(rows.size()));
        writeU16LE(m_buffer, base + 34, static_cast<uint16_t>(*rows.begin()));
    }
    uint16_t tagPagesListed = 0;
    for (const auto &[pageIndex, rows] : m_deletedRowsByPage) {
        if (!rows.empty()) {
            listDeletionInTableIndex(pageIndex, tagPagesListed);
        }
    }
    for (uint32_t pageIndex : m_editedPageIndices) {
        size_t pageSequenceOffset = static_cast<size_t>(lenPage) * pageIndex + PageSequenceOffset;
        writeU32LE(m_buffer, pageSequenceOffset, currentSequence);
    }
    writeU32LE(m_buffer, HeaderSequenceOffset, currentSequence + 1);
    m_editedPageIndices.clear();
    m_deletedRowsByPage.clear();
    m_appendedPages.clear();
    m_editsClosed = true;
}

void PdbRowWriter::endEdit()
{
    if (m_undo) {
        throw std::logic_error("export.pdb: an edit cannot end inside one that can be undone");
    }
    closeEdit();
}

namespace
{

// A table's name in a sentence.
std::string tableName(uint32_t tableType)
{
    switch (tableType) {
    case 0:
        return "tracks";
    case 1:
        return "genres";
    case 2:
        return "artists";
    case 3:
        return "albums";
    case 4:
        return "labels";
    case 5:
        return "keys";
    case 7:
        return "playlist tree";
    case 8:
        return "playlist entries";
    case 12:
        return "history entries";
    case 13:
        return "artwork";
    default:
        return "type " + std::to_string(tableType);
    }
}

}  // namespace

std::string PdbRowWriter::addedRowsRefusal() const
{
    if (m_rowsAdded.empty() || m_format != Format::Export) {
        return {};
    }
    for (const auto &[tableType, added] : m_rowsAdded) {
        if (added.empty()) {
            continue;
        }
        std::set<RowAt> reached;
        try {
            ParsedBuffer parsed(m_buffer, false);
            for (const auto &table : *parsed.pdb.tables()) {
                if (static_cast<uint32_t>(table->type()) != tableType) {
                    continue;
                }
                forEachDataPage(*table, [&](Pdb::page_t *page) {
                    for (const auto &group : *page->row_groups()) {
                        for (const auto &row : *group->rows()) {
                            if (!row->present()) {
                                continue;
                            }
                            kaitai::kstruct *body = row->body();
                            // The names, where the table is one of names:
                            // what the app reads of every such row.
                            if (auto *album = dynamic_cast<Pdb::album_row_t *>(body)) {
                                (void)sqlText(album->name());
                            } else {
                                (void)lookupRowName(body);
                            }
                            reached.insert({page->page_index(), group->group_index() * 16u + row->row_index()});
                        }
                    }
                });
            }
        } catch (const std::exception &e) {
            return "export.pdb's " + tableName(tableType) + " table, which this save added rows to, does not read back ("
                   + e.what() + "); not written";
        }
        for (const RowAt &at : added) {
            if (!reached.contains(at)) {
                return "a row added to export.pdb's " + tableName(tableType) + " table (page " + std::to_string(at.page)
                       + ", row " + std::to_string(at.row)
                       + ") is not reached through the table's pages; not written";
            }
        }
    }
    return {};
}

std::string PdbRowWriter::notWrittenText(const std::string &forWhat) const
{
    std::string text = "Could not write " + pathToUtf8(pathFromUtf8(m_pdbPath).filename());
    text += (forWhat.empty() ? "" : " for " + forWhat) + ". ";
    text += m_commitRefusal;
    if (text.back() != '.') {
        text += '.';
    }
    return text;
}

bool PdbRowWriter::readsBackAsItCame()
{
    m_commitRefusal.clear();
    if (std::string cameDamaged; !reparsesCleanly(m_buffer, m_format == Format::ExportExt, cameDamaged)) {
        m_commitRefusal = !cameDamaged.empty()
            ? cameDamaged
            : "export.pdb does not read back with Seabass's own parser, so nothing is written into it";
        return false;
    }
    return true;
}

bool PdbRowWriter::commit()
{
    m_commitRefusal.clear();
    if (!hasEdits()) {
        m_commitRefusal = "nothing was changed in export.pdb, so there is nothing to write";
        return false;
    }

    // Staleness check: if the real file changed since we read it,
    // something else touched it in the meantime -- our in-memory copy is
    // no longer a safe base to overwrite it with. What it holds is the
    // signal, hashed from a real re-read. Not its time: that stays the same
    // on Windows for an in-process rewrite of identical length, and moves on
    // FAT without any change.
    // One that cannot be read whole is neither: nobody knows what it holds.
    const std::string name = pathToUtf8(pathFromUtf8(m_pdbPath).filename());
    const std::string closeIt = "; another program has it open, close that program and save again";
    bool unchanged = false;
    const bool readAgain = readWhileOpen(m_pdbPath, [&] {
        try {
            unchanged = infrastructure::hashing::Sha256::of(readWholeFile(m_pdbPath)) == m_originalDigest;
            return true;
        } catch (const std::exception &) {
            return false;
        }
    });
    // A wait in a save also sees a change by itself (SaveContext::WaitWatch).
    if (readAgain ? !unchanged : lastReplaceFoundFileChanged()) {
        m_commitRefusal = name + " changed on the stick after Seabass read it, so the edits made to the copy read "
                          "then were not written over it; open the stick again to see what is on it now";
        return false;
    }
    if (!readAgain) {
        m_commitRefusal = name + " could not be read again before writing it, so it was not written"
                          + (lastReplaceFoundFileOpen() ? closeIt : "; check the stick and save again");
        return false;
    }

    // The edit still open is closed as endEdit() closes one; the ones
    // before it are closed already.
    closeEdit();

    // A bug in this class producing a broken file must never reach
    // disk -- confirm the edited result is still structurally readable
    // before writing it anywhere.
    if (std::string cameDamaged; !reparsesCleanly(m_buffer, m_format == Format::ExportExt, cameDamaged)) {
        m_commitRefusal = !cameDamaged.empty()
            ? cameDamaged
            : "export.pdb as edited does not read back with Seabass's own parser, so it was not written";
        return false;
    }
    if (const std::string refusal = addedRowsRefusal(); !refusal.empty()) {
        m_commitRefusal = refusal;
        return false;
    }

    if (!writeFileDurablyAtomic(m_pdbPath, m_buffer)) {
        if (lastReplaceFoundFileChanged()) {
            m_commitRefusal = name + " could not be written to the stick" + lastReplaceNote()
                              + "; open the stick again to see what is on it now";
        } else if (lastReplaceFoundFileOpen()) {
            m_commitRefusal = name + " could not be written to the stick" + closeIt;
        } else {
            m_commitRefusal = name + " could not be written to the stick (writing the new copy beside it, or putting "
                              "it in the old one's place, failed); the file on the stick is as it was";
        }
        return false;
    }
    WorkCounters::instance().notePdbWriterCommit();

    m_editsClosed = false;
    m_rowsAdded.clear();
    return true;
}

}  // namespace seabass::infrastructure::rekordbox
