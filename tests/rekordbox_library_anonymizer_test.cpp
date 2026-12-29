// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#include "infrastructure/anonymization_text_columns.hpp"
#include "infrastructure/anonymization_export_layout.hpp"
#include "infrastructure/anonymization_placeholder.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/anlz_section_texts.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"
#include "infrastructure/rekordbox/generated/rekordbox_anlz.h"
#include "infrastructure/rekordbox/generated/rekordbox_pdb.h"
#include "infrastructure/rekordbox/little_endian.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_library_anonymizer.hpp"

#include "infrastructure/paths/utf8_path.hpp"
#include "folder_link.hpp"
#include "names_path.hpp"
#include "scratch_path.hpp"

using namespace seabass::infrastructure::rekordbox;
namespace fs = std::filesystem;
using Pdb = rekordbox_pdb_t;
using Anlz = rekordbox_anlz_t;

namespace
{

constexpr uint32_t LenPage = 1024;  // large enough to hold 3 real string-bearing track rows in one page

enum class StringKind { ShortAscii };

void appendDeviceSqlString(std::string &buf, const std::string &text)
{
    auto lengthAndKind = static_cast<uint8_t>(((text.size() + 1) << 1) | 1);
    buf.push_back(static_cast<char>(lengthAndKind));
    buf += text;
}

// A minimal, structurally real export.pdb with 3 track rows (two
// sharing one artist), 1 playlist with entries for all 3 tracks, and 2
// artist rows -- enough to exercise shared-artist renaming (once, not
// once per track) and a playlist, all in one fixture.
// narrowStrings: every text field one or two bytes wide, which is what a
// real export's short fields look like next to a placeholder. Used by
// the truncation case; every other case wants the ordinary widths.
std::string buildSyntheticPdb(bool narrowStrings = false)
{
    std::string buf(static_cast<size_t>(LenPage) * 5, '\0');

    writeU32LE(buf, 4, LenPage);
    writeU32LE(buf, 8, 4);   // num_tables
    writeU32LE(buf, 20, 5);  // sequence
    writeU32LE(buf, 28, static_cast<uint32_t>(Pdb::PAGE_TYPE_TRACKS));
    writeU32LE(buf, 36, 1);
    writeU32LE(buf, 40, 1);
    writeU32LE(buf, 44, static_cast<uint32_t>(Pdb::PAGE_TYPE_ARTISTS));
    writeU32LE(buf, 52, 2);
    writeU32LE(buf, 56, 2);
    writeU32LE(buf, 60, static_cast<uint32_t>(Pdb::PAGE_TYPE_PLAYLIST_TREE));
    writeU32LE(buf, 68, 3);
    writeU32LE(buf, 72, 3);
    writeU32LE(buf, 76, static_cast<uint32_t>(Pdb::PAGE_TYPE_PLAYLIST_ENTRIES));
    writeU32LE(buf, 84, 4);
    writeU32LE(buf, 88, 4);

    auto packRowCounts = [](std::string &b, size_t pageStart, uint16_t n) {
        uint32_t packed = (static_cast<uint32_t>(n) & 0x1FFF) | ((static_cast<uint32_t>(n) & 0x7FF) << 13);
        b[pageStart + 24] = static_cast<char>(packed & 0xFF);
        b[pageStart + 25] = static_cast<char>((packed >> 8) & 0xFF);
        b[pageStart + 26] = static_cast<char>((packed >> 16) & 0xFF);
    };
    auto writePageHeader = [&](size_t pageStart, uint32_t pageIndex, Pdb::page_type_t type, uint16_t numRows) {
        writeU32LE(buf, pageStart + 4, pageIndex);
        writeU32LE(buf, pageStart + 8, static_cast<uint32_t>(type));
        writeU32LE(buf, pageStart + 12, pageIndex);
        writeU32LE(buf, pageStart + 16, 5);
        buf[pageStart + 27] = static_cast<char>(0x24);
        packRowCounts(buf, pageStart, numRows);
    };
    auto setRowPresent = [&](size_t pageStart, uint16_t presentMask) {
        writeU16LE(buf, pageStart + LenPage - 4, presentMask);
    };
    auto setRowOfs = [&](size_t pageStart, int rowIndex, uint16_t ofsFromHeap) {
        writeU16LE(buf, pageStart + LenPage - (6 + 2 * static_cast<size_t>(rowIndex)), ofsFromHeap);
    };

    constexpr size_t HeapStart = 40;
    constexpr size_t TrackFixedSize = 136;
    constexpr size_t TrackIdFieldOffset = 72;
    constexpr size_t TrackArtistIdFieldOffset = 68;
    constexpr size_t TrackOfsStringsOffset = 94;

    // --- Page 1: 3 track rows, ids 100/101/102 (100,101 share artist 5; 102 is artist 6) ---
    size_t page1 = LenPage * 1;
    writePageHeader(page1, 1, Pdb::PAGE_TYPE_TRACKS, 3);
    setRowPresent(page1, 0b111);

    auto writeTrackRow = [&](size_t rowStart, uint32_t id, uint32_t artistId, const std::string &analyzePath) {
        writeU32LE(buf, rowStart + TrackIdFieldOffset, id);
        writeU32LE(buf, rowStart + TrackArtistIdFieldOffset, artistId);

        std::string titleBytes, commentBytes, filenameBytes, filePathBytes, analyzePathBytes;
        appendDeviceSqlString(titleBytes, narrowStrings ? "T" : "Real Title " + std::to_string(id));
        appendDeviceSqlString(commentBytes, narrowStrings ? "C" : "Real Comment " + std::to_string(id));
        appendDeviceSqlString(filenameBytes, narrowStrings ? "r.mp3" : "real" + std::to_string(id) + ".mp3");
        appendDeviceSqlString(filePathBytes,
                              narrowStrings ? "/r.mp3" : "/Contents/real" + std::to_string(id) + ".mp3");
        appendDeviceSqlString(analyzePathBytes, analyzePath);

        size_t ofsAnalyze = TrackFixedSize;
        size_t ofsComment = ofsAnalyze + analyzePathBytes.size();
        size_t ofsTitle = ofsComment + commentBytes.size();
        size_t ofsFilename = ofsTitle + titleBytes.size();
        size_t ofsFilePath = ofsFilename + filenameBytes.size();

        auto writeOfs = [&](int index, uint16_t offset) {
            writeU16LE(buf, rowStart + TrackOfsStringsOffset + static_cast<size_t>(index) * 2, offset);
        };
        writeOfs(14, static_cast<uint16_t>(ofsAnalyze));  // analyze_path
        writeOfs(16, static_cast<uint16_t>(ofsComment));  // comment
        writeOfs(17, static_cast<uint16_t>(ofsTitle));    // title
        writeOfs(19, static_cast<uint16_t>(ofsFilename)); // filename
        writeOfs(20, static_cast<uint16_t>(ofsFilePath)); // file_path

        buf.replace(rowStart + ofsAnalyze, analyzePathBytes.size(), analyzePathBytes);
        buf.replace(rowStart + ofsComment, commentBytes.size(), commentBytes);
        buf.replace(rowStart + ofsTitle, titleBytes.size(), titleBytes);
        buf.replace(rowStart + ofsFilename, filenameBytes.size(), filenameBytes);
        buf.replace(rowStart + ofsFilePath, filePathBytes.size(), filePathBytes);
    };

    constexpr size_t TrackRowStride = 300;  // generous -- real string data varies per row
    writeTrackRow(page1 + HeapStart + 0 * TrackRowStride, 100, 5, "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT");
    writeTrackRow(page1 + HeapStart + 1 * TrackRowStride, 101, 5, "/PIONEER/USBANLZ/P001/00000002/ANLZ0000.DAT");
    writeTrackRow(page1 + HeapStart + 2 * TrackRowStride, 102, 6, "/PIONEER/USBANLZ/P001/00000003/ANLZ0000.DAT");
    setRowOfs(page1, 0, 0);
    setRowOfs(page1, 1, static_cast<uint16_t>(1 * TrackRowStride));
    setRowOfs(page1, 2, static_cast<uint16_t>(2 * TrackRowStride));

    // --- Page 2: 2 artist rows, ids 5 and 6 ---
    size_t page2 = LenPage * 2;
    writePageHeader(page2, 2, Pdb::PAGE_TYPE_ARTISTS, 2);
    setRowPresent(page2, 0b11);
    setRowOfs(page2, 0, 0);
    setRowOfs(page2, 1, 40);

    auto writeArtistRow = [&](size_t rowStart, uint32_t id, const std::string &name) {
        writeU16LE(buf, rowStart + 0, 0x0060);
        writeU32LE(buf, rowStart + 4, id);
        buf[rowStart + 8] = static_cast<char>(0x03);
        buf[rowStart + 9] = static_cast<char>(10);
        std::string nameBytes;
        appendDeviceSqlString(nameBytes, name);
        buf.replace(rowStart + 10, nameBytes.size(), nameBytes);
    };
    writeArtistRow(page2 + HeapStart + 0, 5, "Real Artist A");
    writeArtistRow(page2 + HeapStart + 40, 6, "Real Artist B");

    // --- Page 3: 1 playlist_tree row, id=9 ---
    size_t page3 = LenPage * 3;
    writePageHeader(page3, 3, Pdb::PAGE_TYPE_PLAYLIST_TREE, 1);
    setRowPresent(page3, 0b1);
    setRowOfs(page3, 0, 0);
    size_t playlistRowStart = page3 + HeapStart;
    writeU32LE(buf, playlistRowStart + 12, 9);  // id
    std::string playlistNameBytes;
    appendDeviceSqlString(playlistNameBytes, "Real Playlist");
    buf.replace(playlistRowStart + 20, playlistNameBytes.size(), playlistNameBytes);

    // --- Page 4: 3 playlist_entry rows: (9,100) (9,101) (9,102) ---
    size_t page4 = LenPage * 4;
    writePageHeader(page4, 4, Pdb::PAGE_TYPE_PLAYLIST_ENTRIES, 3);
    setRowPresent(page4, 0b111);
    setRowOfs(page4, 0, 0);
    setRowOfs(page4, 1, 12);
    setRowOfs(page4, 2, 24);
    auto writeEntryRow = [&](size_t rowStart, uint32_t entryIndex, uint32_t trackId, uint32_t playlistId) {
        writeU32LE(buf, rowStart + 0, entryIndex);
        writeU32LE(buf, rowStart + 4, trackId);
        writeU32LE(buf, rowStart + 8, playlistId);
    };
    writeEntryRow(page4 + HeapStart + 0, 0, 100, 9);
    writeEntryRow(page4 + HeapStart + 12, 1, 101, 9);
    writeEntryRow(page4 + HeapStart + 24, 2, 102, 9);

    return buf;
}

void writeFile(const fs::path &path, const std::string &content)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

void appendU32BE(std::string &out, uint32_t v)
{
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>(v & 0xFF));
}

// A section with `body` as its exact content.
AnlzRawSection makeSectionWithBody(Anlz::section_tags_t tag, const std::string &body)
{
    std::string bytes(4, '\0');
    uint32_t fourcc = static_cast<uint32_t>(tag);
    bytes[0] = static_cast<char>((fourcc >> 24) & 0xFF);
    bytes[1] = static_cast<char>((fourcc >> 16) & 0xFF);
    bytes[2] = static_cast<char>((fourcc >> 8) & 0xFF);
    bytes[3] = static_cast<char>(fourcc & 0xFF);
    appendU32BE(bytes, 12);                                       // len_header
    appendU32BE(bytes, 12 + static_cast<uint32_t>(body.size()));  // len_tag
    bytes += body;
    return AnlzRawSection{fourcc, bytes};
}

// A waveform section with `entries` entries of filler, every length in it
// right: behind the two lengths the size of an entry, their number and four
// more bytes, 24 in all, as rekordbox writes PWV3 (entries of 1 byte) and PWV4
// (6 bytes).
AnlzRawSection makeWaveform(Anlz::section_tags_t tag, uint32_t entries)
{
    const uint32_t entryBytes = tag == Anlz::SECTION_TAGS_WAVE_COLOR_PREVIEW ? 6 : 1;
    std::string body;
    appendU32BE(body, entryBytes);
    appendU32BE(body, entries);
    appendU32BE(body, 0);
    AnlzRawSection section = makeSectionWithBody(tag, body + std::string(std::size_t{entryBytes} * entries, 'x'));
    writeU32BE(section.rawBytes, 4, 24);
    return section;
}

// A PCOB section: `count` cues of the older kind, which have no text.
AnlzRawSection makeCueList(std::size_t count)
{
    std::string body(12 + 56 * count, '\0');
    body[7] = static_cast<char>(count);
    return makeSectionWithBody(Anlz::SECTION_TAGS_CUES, body);
}

// A path section for `path`, every length in it right.
AnlzRawSection makePath(const std::string &path)
{
    std::string body(4, '\0');
    writeU32BE(body, 0, static_cast<uint32_t>(path.size() * 2 + 2));
    for (const char c : path) {
        body.push_back('\0');
        body.push_back(c);
    }
    AnlzRawSection section = makeSectionWithBody(Anlz::SECTION_TAGS_PATH, body + std::string(2, '\0'));
    writeU32BE(section.rawBytes, 4, 16);
    return section;
}

AnlzFile blankAnlzFile()
{
    AnlzFile file;
    std::string header(28, '\0');
    header[0] = 'P';
    header[1] = 'M';
    header[2] = 'A';
    header[3] = 'I';
    header[7] = 28;  // len_header (BE u32, low byte only needed for value 28)
    file.headerBytes = header;
    return file;
}

void writeSyntheticAnlz(const fs::path &path)
{
    fs::create_directories(path.parent_path());
    AnlzFile file = blankAnlzFile();
    file.sections.push_back(makePath("/Contents/Real Artist/Real Title.mp3"));
    file.sections.push_back(makeCueList(1));
    file.sections.push_back(makeWaveform(Anlz::SECTION_TAGS_WAVE_COLOR_PREVIEW, 1200));
    file.sections.push_back(makeWaveform(Anlz::SECTION_TAGS_WAVE_SCROLL, 2000));
    file.writeRaw(seabass::pathToUtf8(path));
}

// One real CUES_2 (extended cue list) section holding a single memory
// cue with a real UTF-16BE comment -- the field kaitai_rekordbox_
// reader.cpp's readCues() actually surfaces from real files (real DJ
// free text, not just position/color), which this test needs to prove
// anonymizeRekordboxLibrary() obfuscates. Byte layout matches
// specs/rekordbox_anlz.ksy's cue_extended_tag/cue_extended_entry
// exactly; see rekordbox_library_anonymizer.cpp's own
// obfuscateCueComments() for the inverse (write-side) logic this
// verifies.
AnlzRawSection makeCueExtendedSectionWithComment(const std::string &commentText)
{
    std::string commentUtf16Be;
    for (char c : commentText) {
        commentUtf16Be.push_back('\0');
        commentUtf16Be.push_back(c);
    }
    commentUtf16Be += std::string(2, '\0');  // trailing NUL terminator
    uint32_t lenComment = static_cast<uint32_t>(commentUtf16Be.size());
    uint32_t lenEntry = 40 + 4 + lenComment;  // fixed prefix + len_comment field + comment text

    std::string entry = "PCP2";
    appendU32BE(entry, 28);         // len_header (not read by the code under test)
    appendU32BE(entry, lenEntry);   // len_entry
    appendU32BE(entry, 0);          // hot_cue (0 = memory cue)
    entry.push_back(static_cast<char>(0));  // type
    entry += std::string(3, '\0');          // pad
    appendU32BE(entry, 5000);       // time (ms)
    appendU32BE(entry, 0xFFFFFFFF); // loop_time (not a loop)
    entry.push_back(static_cast<char>(0));  // color_id
    entry += std::string(7, '\0');          // pad
    entry += std::string(4, '\0');          // loop_numerator + loop_denominator
    appendU32BE(entry, lenComment);
    entry += commentUtf16Be;

    std::string body(4, '\0');    // type (BE u32) = 0 (memory list)
    body.push_back(static_cast<char>(0));
    body.push_back(static_cast<char>(1));  // num_cues (BE u16) = 1
    body += std::string(2, '\0');          // pad
    body += entry;

    return makeSectionWithBody(Anlz::SECTION_TAGS_CUES_2, body);
}

std::string readCueCommentUtf8(const fs::path &anlzPath)
{
    AnlzFile file = AnlzFile::readRaw(seabass::pathToUtf8(anlzPath));
    for (const auto &section : file.sections) {
        if (section.fourcc != static_cast<uint32_t>(Anlz::SECTION_TAGS_CUES_2)) {
            continue;
        }
        const std::string &b = section.rawBytes;
        if (b.size() < 20 + 44) {
            return {};
        }
        size_t commentOffset = 20 + 44;
        uint32_t storedLenComment = readU32BE(b, 20 + 40);
        std::string utf8;
        for (size_t i = 0; i + 1 < storedLenComment && commentOffset + i + 1 < b.size(); i += 2) {
            char c = b[commentOffset + i + 1];
            if (c == '\0') {
                break;
            }
            utf8.push_back(c);
        }
        return utf8;
    }
    return {};
}

std::vector<uint32_t> presentTrackIds(const fs::path &pdbPath)
{
    std::ifstream ifs(pdbPath, std::ifstream::binary);
    kaitai::kstream ks(&ifs);
    Pdb pdb(false, &ks);
    std::vector<uint32_t> ids;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (row->present()) {
                        if (auto *t = dynamic_cast<Pdb::track_row_t *>(row->body())) {
                            ids.push_back(t->id());
                        }
                    }
                }
            }
        });
    }
    return ids;
}

std::string trackFieldByIndex(const fs::path &pdbPath, uint32_t trackId, int fieldIndex)
{
    // fieldIndex: 16=comment, 17=title
    std::ifstream ifs(pdbPath, std::ifstream::binary);
    kaitai::kstream ks(&ifs);
    Pdb pdb(false, &ks);
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
            continue;
        }
        std::string result;
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    auto *t = dynamic_cast<Pdb::track_row_t *>(row->body());
                    if (t && t->id() == trackId) {
                        result = fieldIndex == 17 ? sqlText(t->title()) : sqlText(t->comment());
                    }
                }
            }
        });
        return result;
    }
    return {};
}

std::string artistNameById(const fs::path &pdbPath, uint32_t artistId)
{
    std::ifstream ifs(pdbPath, std::ifstream::binary);
    kaitai::kstream ks(&ifs);
    Pdb pdb(false, &ks);
    std::string result;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_ARTISTS) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    auto *a = dynamic_cast<Pdb::artist_row_t *>(row->body());
                    if (a && a->id() == artistId) {
                        result = sqlText(a->name());
                    }
                }
            }
        });
    }
    return result;
}

std::vector<std::pair<uint32_t, uint32_t>> presentPlaylistEntries(const fs::path &pdbPath)
{
    std::ifstream ifs(pdbPath, std::ifstream::binary);
    kaitai::kstream ks(&ifs);
    Pdb pdb(false, &ks);
    std::vector<std::pair<uint32_t, uint32_t>> entries;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_PLAYLIST_ENTRIES) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    if (auto *e = dynamic_cast<Pdb::playlist_entry_row_t *>(row->body())) {
                        entries.emplace_back(e->playlist_id(), e->track_id());
                    }
                }
            }
        });
    }
    return entries;
}

bool hasFourcc(const AnlzFile &f, Anlz::section_tags_t tag)
{
    uint32_t want = static_cast<uint32_t>(tag);
    return std::any_of(f.sections.begin(), f.sections.end(), [&](const AnlzRawSection &s) { return s.fourcc == want; });
}

}  // namespace

int main()
{
    fs::path root = seabass::testing::scratchRoot() / "seabass_rekordbox_library_anonymizer_test";
    fs::remove_all(root);
    fs::create_directories(root);

    fs::path sourceRoot = root / "source";
    fs::path destRoot = root / "dest";

    writeFile(sourceRoot / "rekordbox" / "export.pdb", buildSyntheticPdb());

    fs::path track100Anlz = sourceRoot / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT";
    fs::create_directories(track100Anlz.parent_path());
    AnlzFile track100File = blankAnlzFile();
    track100File.sections.push_back(makePath("/Contents/Real Artist/Real Title.mp3"));
    track100File.sections.push_back(makeCueList(1));
    track100File.sections.push_back(makeWaveform(Anlz::SECTION_TAGS_WAVE_COLOR_PREVIEW, 1200));
    track100File.sections.push_back(makeCueExtendedSectionWithComment("Real DJ Note"));
    track100File.writeRaw(seabass::pathToUtf8(track100Anlz));

    writeSyntheticAnlz(sourceRoot / "USBANLZ" / "P001" / "00000002" / "ANLZ0000.DAT");
    writeSyntheticAnlz(sourceRoot / "USBANLZ" / "P001" / "00000003" / "ANLZ0000.DAT");
    writeSyntheticAnlz(sourceRoot / "USBANLZ" / "P001" / "00000003" / "ANLZ0000.DAT.unreadable");
    writeSyntheticAnlz(sourceRoot / "USBANLZ" / "P001" / "00000003" / "ANLZ0000.EXT.unreadable-2");
    writeSyntheticAnlz(sourceRoot / "USBANLZ" / "P001" / "x.unreadable" / "ANLZ0000.DAT");

    assert(readCueCommentUtf8(track100Anlz) == "Real DJ Note");  // fixture self-check

    auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(sourceRoot), seabass::pathToUtf8(destRoot));

    assert(result.errorMessage.empty());
    assert(result.tracksAnonymized == 3);
    // Both artists: one shared by two tracks, one by the third.
    assert(result.artistsRenamed == 2);
    assert(result.playlistsRenamed == 1);
    std::cout << "case 1 (anonymizeRekordboxLibrary: rename counts correct) OK\n";

    fs::path destPdb = destRoot / "rekordbox" / "export.pdb";
    auto ids = presentTrackIds(destPdb);
    std::sort(ids.begin(), ids.end());
    assert((ids == std::vector<uint32_t>{100, 101, 102}));
    std::cout << "case 2 (every track is kept) OK\n";

    std::string title100 = trackFieldByIndex(destPdb, 100, 17);
    std::string title101 = trackFieldByIndex(destPdb, 101, 17);
    assert(title100 != "Real Title 100");
    assert(title101 != "Real Title 101");
    assert(title100 != title101);  // distinct per-track placeholders
    std::string comment100 = trackFieldByIndex(destPdb, 100, 16);
    assert(comment100 != "Real Comment 100");
    // The last track too, and against what the source really holds, so
    // a pass that stopped short of the end could not pass this.
    const fs::path sourcePdb = sourceRoot / "rekordbox" / "export.pdb";
    assert(trackFieldByIndex(sourcePdb, 102, 17) == "Real Title 102");  // fixture self-check
    assert(trackFieldByIndex(destPdb, 102, 17) != "Real Title 102");
    assert(trackFieldByIndex(destPdb, 102, 17) != title101);
    assert(artistNameById(destPdb, 6) != artistNameById(sourcePdb, 6));
    std::cout << "case 3 (title/comment obfuscated and distinct per track) OK\n";

    assert(artistNameById(destPdb, 5) != "Real Artist A");  // shared by tracks 100 and 101 -- renamed
    std::cout << "case 4 (shared artist renamed once) OK\n";

    auto entries = presentPlaylistEntries(destPdb);
    bool has100 = false, has101 = false, has102 = false;
    for (const auto &e : entries) {
        if (e.second == 100) has100 = true;
        if (e.second == 101) has101 = true;
        if (e.second == 102) has102 = true;
    }
    assert(has100 && has101 && has102);
    std::cout << "case 5 (every playlist entry is kept) OK\n";

    AnlzFile kept1 = AnlzFile::readRaw(seabass::pathToUtf8(destRoot / "USBANLZ" / "P001" / "00000002" / "ANLZ0000.DAT"));
    assert(hasFourcc(kept1, Anlz::SECTION_TAGS_CUES));                 // preserved
    assert(!hasFourcc(kept1, Anlz::SECTION_TAGS_WAVE_COLOR_PREVIEW));  // stripped
    assert(!hasFourcc(kept1, Anlz::SECTION_TAGS_WAVE_SCROLL));  // stripped too -- large and unused by this app's reader
    std::cout << "case 6 (a track's ANLZ: large unused waveform sections stripped, cues preserved) OK\n";

    std::string destComment = readCueCommentUtf8(destRoot / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT");
    assert(destComment != "Real DJ Note");   // obfuscated, not left as real DJ free text
    assert(!destComment.empty());            // and not just blanked -- see BRAINSTORM.md discussion
    std::cout << "case 6b (a track's real cue comment is obfuscated, not left verbatim or blanked) OK\n";

    std::error_code ec;
    assert(!fs::exists(destRoot / "USBANLZ" / "P001" / "x.unreadable", ec) && "no folder of rekordbox's");
    // One set aside as unreadable (#362) holds its track's real path, if
    // it reads after all: it stays out of the export.
    for (const char *name : {"ANLZ0000.DAT.unreadable", "ANLZ0000.EXT.unreadable-2"}) {
        assert(fs::exists(sourceRoot / "USBANLZ" / "P001" / "00000003" / name, ec));
        if (fs::exists(destRoot / "USBANLZ" / "P001" / "00000003" / name, ec)) {
            std::cerr << "FAILED: " << name << " went into the export" << std::endl;
            return 1;
        }
    }
    assert(fs::exists(destRoot / "USBANLZ" / "P001" / "00000003" / "ANLZ0000.DAT", ec));
    std::cout << "case 7 (every track's analysis file is kept) OK\n";

    // Source untouched -- every edit happens on the destination copy.
    AnlzFile sourceStill = AnlzFile::readRaw(seabass::pathToUtf8(sourceRoot / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT"));
    assert(hasFourcc(sourceStill, Anlz::SECTION_TAGS_WAVE_COLOR_PREVIEW));
    assert(readCueCommentUtf8(track100Anlz) == "Real DJ Note");
    std::cout << "case 8 (source library untouched) OK\n";

    // A pdb with no track rows and no playlist rows, only artists. Every
    // per-track and per-playlist pass has nothing to do, but the wholesale
    // artist rename still renames both rows in memory -- and the commit
    // used to be decided without counting that pass, so the file was
    // never written and "Real Artist A" went out as it came in.
    {
        std::string noTracks = buildSyntheticPdb();
        writeU16LE(noTracks, static_cast<size_t>(LenPage) * 1 + LenPage - 4, 0);  // tracks: none present
        writeU16LE(noTracks, static_cast<size_t>(LenPage) * 3 + LenPage - 4, 0);  // playlist tree: none
        writeU16LE(noTracks, static_cast<size_t>(LenPage) * 4 + LenPage - 4, 0);  // playlist entries: none
        const fs::path source2 = root / "no-tracks-source";
        const fs::path dest2 = root / "no-tracks-dest";
        writeFile(source2 / "rekordbox" / "export.pdb", noTracks);
        assert(artistNameById(source2 / "rekordbox" / "export.pdb", 5) == "Real Artist A");  // fixture self-check

        auto noTrackResult = anonymizeRekordboxLibrary(seabass::pathToUtf8(source2), seabass::pathToUtf8(dest2));
        assert(noTrackResult.errorMessage.empty());
        assert(noTrackResult.tracksAnonymized == 0);
        assert(noTrackResult.artistsRenamed == 2);
        const fs::path dest2Pdb = dest2 / "rekordbox" / "export.pdb";
        assert(artistNameById(dest2Pdb, 5) != "Real Artist A");
        assert(artistNameById(dest2Pdb, 6) != "Real Artist B");
        std::cout << "case 9 (a pdb with only artist names is still written) OK\n";
    }

    // exportExt.pdb: kept when the scrub lands, removed when it does not.
    //
    // The anonymizer's own block had no test at all. Its comment calls
    // the failure path "the whole point" -- a file present in an export
    // is one that was scrubbed -- and that path had never run, so a
    // change making the scrub silently no-op would have shipped a real
    // My Tag vocabulary with nothing complaining.
    //
    // Two libraries, because one of them proves nothing on its own: a
    // scrub that never works keeps the file out of both, and a scrub
    // that never fails keeps it in both.
    {
        const fs::path realExt = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "exportExt.pdb";
        assert(fs::is_regular_file(realExt) && "the anonymized exportExt.pdb fixture is missing");

        // A real one: kept, and every name in it a placeholder.
        const fs::path src = root / "ext-source";
        const fs::path dst = root / "ext-dest";
        writeFile(src / "rekordbox" / "export.pdb", buildSyntheticPdb());
        fs::create_directories(src / "rekordbox");
        fs::copy_file(realExt, src / "rekordbox" / "exportExt.pdb");
        // With the number of a rekordbox database, as every real one has
        // (#563): the same in all exports of one library.
        const std::string number("\x5A\x3C\x96\x71", 4);
        const auto bytesOf = [](const fs::path &file) {
            std::ifstream in(file, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), {});
        };
        const auto numberAt = [&](const fs::path &file) {
            int unknown = 0;
            const auto places = tagDatabaseNumberPlaces(bytesOf(file), &unknown);
            assert(places.size() == 1 && unknown == 0 && "rekordbox writes one such row");
            return places.front();
        };
        const auto plant = [](const fs::path &file, std::size_t at, const std::string &bytes) {
            std::fstream out(file, std::ios::binary | std::ios::in | std::ios::out);
            out.seekp(static_cast<std::streamoff>(at));
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            assert(out.good());
        };
        plant(src / "rekordbox" / "exportExt.pdb", numberAt(src / "rekordbox" / "exportExt.pdb"), number);
        assert(bytesOf(src / "rekordbox" / "exportExt.pdb").find(number) != std::string::npos);

        auto kept = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        assert(kept.errorMessage.empty());
        const fs::path keptExt = dst / "rekordbox" / "exportExt.pdb";
        assert(fs::is_regular_file(keptExt) && "a scrubbable exportExt.pdb must survive the export");
        assert(kept.tagsRenamed > 1 && "and its tag names must have been rewritten");
        const std::string keptBytes = bytesOf(keptExt);
        assert(readU32LE(keptBytes, numberAt(keptExt)) == seabass::infrastructure::NeutralDatabaseNumber);
        assert(keptBytes.find(number) == std::string::npos && "nor is the number anywhere else in it");
        assert(std::find(kept.removedUnanonymizableFiles.begin(), kept.removedUnanonymizableFiles.end(),
                         std::string("exportExt.pdb")) == kept.removedUnanonymizableFiles.end());
        std::cout << "case 10 (a real exportExt.pdb is scrubbed and kept: " << kept.tagsRenamed
                  << " tag name(s)) OK\n";

        // One the writer cannot read: removed, reported as removed, and
        // NOT left sitting in the export for the verifier to find.
        const fs::path badSrc = root / "ext-bad-source";
        const fs::path badDst = root / "ext-bad-dest";
        writeFile(badSrc / "rekordbox" / "export.pdb", buildSyntheticPdb());
        // Same size as a real one so nothing rejects it on length alone,
        // but not a pdb: PdbRowWriter's construction throws on it.
        writeFile(badSrc / "rekordbox" / "exportExt.pdb", std::string(73728, '\x7f'));

        auto dropped = anonymizeRekordboxLibrary(seabass::pathToUtf8(badSrc), seabass::pathToUtf8(badDst));
        assert(dropped.errorMessage.empty() && "an unscrubbable exportExt.pdb must not fail the whole export");
        assert(!fs::exists(badDst / "rekordbox" / "exportExt.pdb")
               && "an exportExt.pdb that could not be scrubbed must not be in the export");
        assert(dropped.tagsRenamed == 0);
        assert(std::find(dropped.removedUnanonymizableFiles.begin(), dropped.removedUnanonymizableFiles.end(),
                         std::string("exportExt.pdb")) != dropped.removedUnanonymizableFiles.end()
               && "and the manifest has to say it was removed");
        std::cout << "case 11 (an exportExt.pdb that cannot be scrubbed is removed and reported) OK\n";

        // Nor one whose row with the number is of a kind not known: where
        // the number is in it cannot be told.
        const fs::path oddSrc = root / "ext-odd-source";
        const fs::path oddDst = root / "ext-odd-dest";
        writeFile(oddSrc / "rekordbox" / "export.pdb", buildSyntheticPdb());
        fs::copy_file(realExt, oddSrc / "rekordbox" / "exportExt.pdb");
        plant(oddSrc / "rekordbox" / "exportExt.pdb", numberAt(realExt) - 0x18, std::string("\x01\x09", 2));
        const auto odd = anonymizeRekordboxLibrary(seabass::pathToUtf8(oddSrc), seabass::pathToUtf8(oddDst));
        assert(odd.errorMessage.empty() && !fs::exists(oddDst / "rekordbox" / "exportExt.pdb"));
        assert(std::find(odd.removedUnanonymizableFiles.begin(), odd.removedUnanonymizableFiles.end(),
                         std::string("exportExt.pdb")) != odd.removedUnanonymizableFiles.end());
        std::cout << "case 11b (nor is one kept whose database number cannot be found) OK\n";
    }

    // An analysis file that cannot be scrubbed is named, not swallowed.
    // Its PATH section holds the audio file's real path -- artist, album
    // and title on a typical library -- and MANIFEST.txt promises a
    // contributor that those are gone. The verifier refuses such an
    // export, but from a check that cannot say which file went wrong;
    // this is the one that can.
    {
        const fs::path badSrc = root / "anlz-bad-source";
        const fs::path badDst = root / "anlz-bad-dest";
        writeFile(badSrc / "rekordbox" / "export.pdb", buildSyntheticPdb());
        // Track 100's analysis file, the right name in the right place
        // and not an ANLZ file at all: readRaw() throws on it.
        writeFile(badSrc / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT", std::string(512, '\x7f'));
        writeSyntheticAnlz(badSrc / "USBANLZ" / "P001" / "00000002" / "ANLZ0000.DAT");
        writeSyntheticAnlz(badSrc / "USBANLZ" / "P001" / "00000003" / "ANLZ0000.DAT");

        auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(badSrc), seabass::pathToUtf8(badDst));
        // Dropped, not left behind: an analysis file is derived data,
        // and AnonymizeLibrary produces no export at all when anything
        // is still in it, so listing this without removing it would let
        // one truncated file destroy the whole export.
        assert(result.errorMessage.empty() && "one unscrubbable analysis file must not refuse the export");
        assert(!fs::exists(badDst / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT")
               && "a file that could not be scrubbed must not be in the export");
        assert(result.unremovedUnanonymizableFiles.empty());

        // Exactly one line, and it names the file by where it sits in
        // the export: rekordbox calls every one of them ANLZ0000.DAT, so
        // the directory is the only identifying part. One line, because
        // three reported failures would pass a "does it mention the
        // name" check just as well.
        if (result.removedUnanonymizableFiles.size() != 1) {
            std::cerr << "expected exactly one dropped analysis file, got "
                      << result.removedUnanonymizableFiles.size() << "\n";
            for (const auto &line : result.removedUnanonymizableFiles) {
                std::cerr << "  " << line << "\n";
            }
        }
        assert(result.removedUnanonymizableFiles.size() == 1);
        const std::string &line = result.removedUnanonymizableFiles.front();
        assert(line.find("USBANLZ/P001/00000001/ANLZ0000.DAT") != std::string::npos
               && "the line has to say WHICH analysis file, and they are all called ANLZ0000.DAT");
        assert(line.find("could not be scrubbed") != std::string::npos);
        assert(seabass::testing::namesPath("in " + seabass::pathToUtf8(badDst) + "/x", badDst)
               && seabass::testing::namesPath("in " + seabass::pathToGenericUtf8(badDst) + "/x", badDst)
               && "the path is found in either spelling");
        assert(!seabass::testing::namesPath(line, badDst)
               && "and not carry the machine's own path into MANIFEST.txt");
        std::cout << "case 12 (an analysis file that cannot be scrubbed is dropped and named) OK\n";
    }

    // The same below a folder with an accent in its name (#609): on Windows
    // the file was looked for under another name, counted as removed and
    // left in the export. One file of a track and one no track names, both
    // cut short, as a stick that was pulled leaves them.
    {
        const fs::path src = root / "anlz-accent-source";
        const fs::path dst = root / fs::path(u8"Beyonc\u00e9 export") / "rekordbox";
        const std::string inPath = "Real Artist - Real Title";
        std::string inPathUtf16Be;
        for (const char c : inPath) {
            inPathUtf16Be.push_back('\0');
            inPathUtf16Be.push_back(c);
        }
        writeFile(src / "rekordbox" / "export.pdb", buildSyntheticPdb());
        const std::vector<fs::path> cutShort{fs::path("USBANLZ") / "P001" / "00000001" / "ANLZ0000.DAT",
                                             fs::path("USBANLZ") / "P002" / "00000009" / "ANLZ0000.DAT"};
        for (const fs::path &file : cutShort) {
            fs::create_directories((src / file).parent_path());
            AnlzFile whole = blankAnlzFile();
            whole.sections.push_back(makeSectionWithBody(Anlz::SECTION_TAGS_PATH, inPathUtf16Be));
            whole.sections.push_back(makeWaveform(Anlz::SECTION_TAGS_WAVE_SCROLL, 2000));
            whole.writeRaw(seabass::pathToUtf8(src / file));
            fs::resize_file(src / file, fs::file_size(src / file) - 1000);
        }
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000002" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000003" / "ANLZ0000.DAT");

        const auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        assert(result.errorMessage.empty());
        assert(result.unremovedUnanonymizableFiles.empty());
        // What the list says is gone is gone, and each is on it once.
        assert(result.removedUnanonymizableFiles.size() == cutShort.size());
        for (const fs::path &file : cutShort) {
            const std::string named = seabass::pathToGenericUtf8(file);
            assert(std::count_if(result.removedUnanonymizableFiles.begin(), result.removedUnanonymizableFiles.end(),
                                 [&](const std::string &line) {
                                     std::string shown = line;
                                     std::replace(shown.begin(), shown.end(), '\\', '/');
                                     return shown.find(named) != std::string::npos;
                                 })
                   == 1);
            assert(!fs::exists(dst / file) && "a file on the list of removed files must not be in the export");
        }
        int filesRead = 0;
        for (const auto &entry : fs::recursive_directory_iterator(dst)) {
            if (!entry.is_regular_file()) {
                continue;
            }
            std::ifstream in(entry.path(), std::ios::binary);
            std::stringstream whole;
            whole << in.rdbuf();
            assert(in.is_open() && whole.str().find(inPathUtf16Be) == std::string::npos
                   && "nor is the path that was in it anywhere else");
            ++filesRead;
        }
        assert(filesRead == 3 && "export.pdb and the two whole analysis files");
        std::cout << "case 12b (the same in an export folder with an accent: gone, and the list is true) OK\n";
    }

    // The count reaches the result, and the default fixture shows why
    // that is worth a case of its own: with ordinary field widths
    // nothing is cut and the number is a truthful zero, so a run on it
    // cannot tell a working counter from a disconnected one. This
    // fixture's fields are one and two bytes wide, which is what the
    // short fields of a real export look like beside a placeholder.
    {
        const fs::path src = root / "trunc-source";
        const fs::path dst = root / "trunc-dest";
        writeFile(src / "rekordbox" / "export.pdb", buildSyntheticPdb(/*narrowStrings=*/true));
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000002" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000003" / "ANLZ0000.DAT");

        auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        assert(result.errorMessage.empty());
        if (result.placeholdersTruncated <= 0) {
            std::cerr << "nothing was reported as cut short, on a fixture whose fields are one and two bytes "
                         "wide\n";
        }
        assert(result.placeholdersTruncated > 0
               && "the writer's count has to reach the result, or the manifest says nothing");
        std::cout << "case 13 (placeholders cut to fit are counted and reported: "
                  << result.placeholdersTruncated << ") OK\n";
    }

    // A name row the writer refuses keeps its real name, and the export
    // has to say so. Artist A's name offset is damaged to point off its
    // page: both artist passes refuse it -- the per-id one and the
    // wholesale one -- which is right, since the alternative is writing
    // into whatever the offset reaches. But the wholesale pass counted
    // only what it rewrote, so the refusal went nowhere, and an export
    // with a real artist name in it reported a clean scrub.
    {
        const fs::path src = root / "damaged-name-source";
        const fs::path dst = root / "damaged-name-dest";
        std::string pdbBytes = buildSyntheticPdb();
        const size_t artistA = LenPage * 2 + 40;  // buildSyntheticPdb(): page 2, first row at its HeapStart
        writeU16LE(pdbBytes, artistA + 0, static_cast<uint16_t>(readU16LE(pdbBytes, artistA) | 0x04));  // far form
        writeU16LE(pdbBytes, artistA + 10, 0xFFFF);  // and far past the page
        writeFile(src / "rekordbox" / "export.pdb", pdbBytes);
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000002" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000003" / "ANLZ0000.DAT");

        auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        const bool named = std::any_of(result.rowsNotAnonymized.begin(), result.rowsNotAnonymized.end(),
                                       [](const std::string &r) { return r.find("artist row") != std::string::npos; });
        if (!named) {
            std::cerr << "rowsNotAnonymized:";
            for (const auto &r : result.rowsNotAnonymized) {
                std::cerr << " [" << r << "]";
            }
            std::cerr << " errorMessage: " << result.errorMessage << "\n";
        }
        assert(named && "an artist row that kept its real name is reported, which fails the export");
        std::cout << "case 13b (a name row the writer refuses is reported, not shipped silently) OK\n";
    }

    // The orphan sweep scrubs what no track points at, and only that.
    // Three analysis files a track references and one nothing does: the
    // count is exactly one. It was four on Windows -- the sweep compared
    // the per-track pass's "root/relative" strings with the directory
    // iterator's native backslash paths, so every file already scrubbed
    // looked unvisited and was scrubbed a second time, placeholder hashed
    // from placeholder. On POSIX the two spellings agree and this cannot
    // go red; on Windows it is the check. The orphan is here so that a
    // sweep which never runs cannot pass as zero double-scrubs.
    {
        const fs::path src = root / "orphan-source";
        const fs::path dst = root / "orphan-dest";
        writeFile(src / "rekordbox" / "export.pdb", buildSyntheticPdb());
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000002" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000003" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P002" / "00000009" / "ANLZ0000.DAT");  // no track's

        auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        assert(result.errorMessage.empty());
        if (result.orphanedAnalysisFilesScrubbed != 1) {
            std::cerr << "orphanedAnalysisFilesScrubbed = " << result.orphanedAnalysisFilesScrubbed << "\n";
        }
        assert(result.orphanedAnalysisFilesScrubbed == 1
               && "the one orphan is scrubbed, and the three a track owns are not scrubbed again");
        std::cout << "case 13c (the orphan sweep scrubs the orphan and nothing already scrubbed) OK\n";
    }

    // An analysis file with a wrong length or tag, so that its path or a cue
    // comment is not where it should be (#613): the text is in it, but not where the lengths say, so it
    // can't be replaced for certain. The file stays out of the export and is on
    // the list, and nothing of the text is in either. The names are single
    // words, which the sweep for readable text does not take for one.
    //
    // The first is also the one that crashed once: len_header 0xFFFFFFF8 and
    // len_path 0x10 add up to 8 in 32 bits. A crash here IS the failure.
    {
        const std::string inPath = "/Contents/Velding/Harbour/Glasstides.mp3";
        const auto utf16Be = [](const std::string &text) {
            std::string out;
            for (const char c : text) {
                out.push_back('\0');
                out.push_back(c);
            }
            return out;
        };
        const std::string pathText = utf16Be(inPath) + std::string(2, '\0');
        const auto exact = static_cast<uint32_t>(pathText.size());
        const auto path = [&](uint32_t lenHeader, uint32_t lenPath, const std::string &text) {
            std::string body(4, '\0');
            writeU32BE(body, 0, lenPath);
            AnlzRawSection section = makeSectionWithBody(Anlz::SECTION_TAGS_PATH, body + text);
            writeU32BE(section.rawBytes, 4, lenHeader);
            return section;
        };
        // One cue with the comment "Glasstides", one field of it changed:
        // counted from the section's start, where the entry is at 20.
        const auto comment = [&](std::size_t field, uint32_t value, std::size_t more = 0) {
            AnlzRawSection section = makeCueExtendedSectionWithComment("Glasstides");
            section.rawBytes += std::string(more, '\0');
            writeU32BE(section.rawBytes, 8, static_cast<uint32_t>(section.rawBytes.size()));
            writeU32BE(section.rawBytes, 20 + 8, static_cast<uint32_t>(section.rawBytes.size() - 20));
            if (field != 0) {
                writeU32BE(section.rawBytes, field, value);
            }
            return section;
        };
        constexpr std::size_t EntryLength = 20 + 8;
        constexpr std::size_t CommentLength = 20 + 40;
        AnlzRawSection noCues = makeCueExtendedSectionWithComment("Glasstides");
        noCues.rawBytes[17] = 0;

        using Sections = std::vector<AnlzRawSection>;
        const AnlzRawSection wholePath = path(16, exact, pathText);
        AnlzRawSection otherTag = wholePath;
        otherTag.rawBytes[3] = 'X';
        otherTag.fourcc = readU32BE(otherTag.rawBytes, 0);
        // The older cue list, its length running over the comments behind it.
        AnlzRawSection swallows = makeCueList(1);
        swallows.rawBytes += comment(0, 0).rawBytes;
        writeU32BE(swallows.rawBytes, 8, static_cast<uint32_t>(swallows.rawBytes.size()));
        AnlzRawSection noNul = comment(0, 0);
        noNul.rawBytes.resize(noNul.rawBytes.size() - 2);
        writeU32BE(noNul.rawBytes, 8, static_cast<uint32_t>(noNul.rawBytes.size()));
        writeU32BE(noNul.rawBytes, EntryLength, static_cast<uint32_t>(noNul.rawBytes.size() - 20));
        writeU32BE(noNul.rawBytes, CommentLength, 20);

        struct Damaged
        {
            const char *what;
            Sections sections;
            // In the file's header too, whose length then runs over it.
            std::string inHeader;
        };
        const std::vector<Damaged> damaged{
            {"len_header 0xFFFFFFF8, and the sum wraps", {path(0xFFFFFFF8u, 0x10u, pathText)}, {}},
            {"len_header behind the start of the path", {path(40, exact - 24, pathText)}, {}},
            {"len_path 0xFFFFFFF0", {path(16, 0xFFFFFFF0u, pathText)}, {}},
            {"len_path 32, the rest of the path behind it", {path(16, 32, pathText)}, {}},
            {"len_path 0 with a path behind it", {path(16, 0, pathText)}, {}},
            {"len_path odd", {path(16, exact + 1, pathText + "s")}, {}},
            {"a cue entry of length 0", {wholePath, comment(EntryLength, 0)}, {}},
            {"a cue entry longer than the section", {wholePath, comment(EntryLength, 0xFFFFFFF0u)}, {}},
            {"a cue entry that ends in its comment", {wholePath, comment(EntryLength, 50)}, {}},
            {"a comment longer than its entry", {wholePath, comment(CommentLength, 0xFFFFFFF0u)}, {}},
            {"a comment longer than it says", {wholePath, comment(CommentLength, 4, 44)}, {}},
            {"a comment of an odd length", {wholePath, comment(CommentLength, 21)}, {}},
            {"a cue the section does not count", {wholePath, noCues}, {}},
            {"no length for the comment", {wholePath, comment(CommentLength, 0)}, {}},
            {"the length ends in the comment", {wholePath, comment(CommentLength, 4)}, {}},
            {"no length for the comment, and a colour", {wholePath, comment(CommentLength, 0, 4)}, {}},
            {"no length for the comment, and what follows a colour", {wholePath, comment(CommentLength, 0, 44)}, {}},
            {"a comment without its closing NUL", {wholePath, noNul}, {}},
            {"another tag for the path", {otherTag}, {}},
            {"no path", {makeCueList(1)}, {}},
            {"two paths", {wholePath, wholePath}, {}},
            {"the file's header runs over the path", {makeCueList(1)}, wholePath.rawBytes},
            {"the older cue list runs over the comments", {wholePath, swallows}, {}},
        };
        const std::vector<std::string> traces{utf16Be("Glasstides"), utf16Be("Harbour"), utf16Be("tides"), "Glasstides",
                                              "Harbour", "Velding", "tides"};
        const std::string relative = "USBANLZ/P001/00000001/ANLZ0000.DAT";
        const std::string wholeOne = "USBANLZ/P001/00000002/ANLZ0000.DAT";
        int bad = 0;
        const auto runWith = [&](const Sections &sections, const std::string &inHeader, const std::string &name) {
            const fs::path src = root / ("lengths-" + name) / "source";
            const fs::path dst = root / ("lengths-" + name) / "dest";
            writeFile(src / "rekordbox" / "export.pdb", buildSyntheticPdb());
            AnlzFile file = blankAnlzFile();
            file.headerBytes += inHeader;
            writeU32BE(file.headerBytes, 4, static_cast<uint32_t>(file.headerBytes.size()));
            file.sections = sections;
            fs::create_directories((src / relative).parent_path());
            file.writeRaw(seabass::pathToUtf8(src / relative));
            AnlzFile whole = blankAnlzFile();
            whole.sections.push_back(wholePath);
            whole.sections.push_back(comment(0, 0, 44));
            fs::create_directories((src / wholeOne).parent_path());
            whole.writeRaw(seabass::pathToUtf8(src / wholeOne));
            auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
            assert(result.errorMessage.empty() && "one damaged file does not stop the export");
            assert(result.unremovedUnanonymizableFiles.empty());
            assert(fs::is_regular_file(dst / wholeOne) && "the undamaged file is exported");
            for (const auto &entry : fs::recursive_directory_iterator(dst)) {
                if (!entry.is_regular_file()) {
                    continue;
                }
                std::ifstream in(entry.path(), std::ios::binary);
                const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                for (const std::string &trace : traces) {
                    if (bytes.find(trace) != std::string::npos) {
                        std::cerr << name << ": a made-up name is still in " << entry.path().filename() << "\n";
                        ++bad;  // nothing of the text may be in the export
                        break;
                    }
                }
            }
            const auto unknown = std::count_if(sections.begin(), sections.end(), [](const AnlzRawSection &section) {
                return !isKnownAnlzSection(section.fourcc);
            });
            assert(result.unknownSectionsRemoved == (fs::exists(dst / relative) ? unknown : 0));
            return std::make_pair(result.removedUnanonymizableFiles, fs::exists(dst / relative));
        };
        int number = 0;
        for (const Damaged &one : damaged) {
            std::cout << "  " << one.what << "\n";
            const auto [dropped, there] = runWith(one.sections, one.inHeader, std::to_string(++number));
            if (there || dropped.size() != 1) {
                std::cerr << number << ": the damaged file has to stay out and be on the list\n";
                ++bad;
                continue;
            }
            std::string line = dropped.front();
            std::replace(line.begin(), line.end(), '\\', '/');
            assert(line.find(relative) != std::string::npos && line.find("could not be scrubbed: ") != std::string::npos);
            for (const std::string &trace : traces) {
                assert(line.find(trace) == std::string::npos && "the list says which file, not what was in it");
            }
        }
        // Whole ones go through, so it is the damage that counts. A comment of
        // 21 letters without its length looks like what follows a colour, which
        // is blanked. A section nobody knows is left out, the rest stays.
        AnlzRawSection looksEmpty = makeCueExtendedSectionWithComment("HarbourGlasstidesOnly");
        writeU32BE(looksEmpty.rawBytes, CommentLength, 0);
        AnlzRawSection unknown = makeSectionWithBody(Anlz::SECTION_TAGS_CUES, pathText);
        unknown.rawBytes[3] = 'Z';
        unknown.fourcc = readU32BE(unknown.rawBytes, 0);
        for (const Sections &sections :
             {Sections{wholePath}, Sections{wholePath, comment(0, 0)}, Sections{wholePath, comment(0, 0, 4)},
              Sections{wholePath, comment(0, 0, 44)}, Sections{wholePath, looksEmpty}, Sections{unknown, wholePath}}) {
            const auto [dropped, there] = runWith(sections, {}, std::to_string(++number));
            if (!there || !dropped.empty()) {
                std::cerr << number << ": a file like this has to be exported\n";
                ++bad;
            }
        }
        // A waveform is checked too where it stays: one with a wrong length
        // hides the comments behind it.
        const auto waveform = [](const std::string &more) {
            AnlzRawSection section;
            section.rawBytes = std::string("PWV3\0\0\0\x18\0\0\0\0\0\0\0\x01\0\0\0\x04\0\x96\0\0", 24)
                + std::string(4, '\x10') + more;
            writeU32BE(section.rawBytes, 8, static_cast<uint32_t>(section.rawBytes.size()));
            section.fourcc = readU32BE(section.rawBytes, 0);
            return section;
        };
        const AnlzRawSection hides = waveform(makeCueExtendedSectionWithComment("HarbourGlasstides").rawBytes);
        AnlzFile waves = blankAnlzFile();
        waves.sections = {wholePath, waveform({})};
        assert(!whyAnlzTextsAreUncertain(waves));
        waves.sections = {wholePath, hides};
        assert(whyAnlzTextsAreUncertain(waves));
        {
            const fs::path src = root / "waves-source";
            const fs::path dst = root / "waves-dest";
            writeFile(src / "rekordbox" / "export.pdb", buildSyntheticPdb());
            fs::create_directories((src / relative).parent_path());
            waves.writeRaw(seabass::pathToUtf8(src / relative));
            const auto kept = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst), false, true);
            assert(kept.errorMessage.empty() && kept.removedUnanonymizableFiles.size() == 1 && !fs::exists(dst / relative));
        }
        assert(bad == 0);
        std::cout << "case 14 (an analysis file whose path or cue comments can't be told for certain is dropped and named) OK\n";
    }

    // And no whole file is dropped by that: every analysis file in
    // tests/fixtures passes, and two libraries of them go through complete.
    {
        const fs::path fixtures = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures";
        const auto isAnalysis = [](const fs::path &file) {
            const std::string name = seabass::pathToUtf8(file.filename());
            return name == "ANLZ0000.DAT" || name == "ANLZ0000.EXT" || name == "ANLZ0000.2EX";
        };
        int paths = 0;
        int cueSections = 0;
        std::size_t comments = 0;
        int refused = 0;
        for (const auto &entry : fs::recursive_directory_iterator(fixtures)) {
            if (!entry.is_regular_file() || !isAnalysis(entry.path())) {
                continue;
            }
            const AnlzFile file = AnlzFile::readRaw(seabass::pathToUtf8(entry.path()));
            if (const char *why = whyAnlzTextsAreUncertain(file)) {
                ++refused;
                std::cerr << "refused: " << fs::relative(entry.path(), fixtures) << ": " << why << "\n";
            }
            for (const auto &section : file.sections) {
                if (section.fourcc == static_cast<uint32_t>(Anlz::SECTION_TAGS_PATH)) {
                    ++paths;
                } else if (section.fourcc == static_cast<uint32_t>(Anlz::SECTION_TAGS_CUES_2)) {
                    ++cueSections;
                    const auto texts = cueCommentTextsOf(section.rawBytes);
                    comments += texts ? texts->comments.size() : 0;
                }
            }
        }
        assert(refused == 0);
        assert(paths > 1000 && cueSections > 1000 && comments > 50);
        for (const char *library : {"anonymized_library", "one_stick_two_catalogs"}) {
            const fs::path src = fixtures / library / "rekordbox";
            const fs::path dst = root / (std::string("whole-") + library);
            const auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
            assert(result.errorMessage.empty());
            int files = 0;
            for (const auto &entry : fs::recursive_directory_iterator(src / "USBANLZ")) {
                if (entry.is_regular_file() && isAnalysis(entry.path())) {
                    ++files;
                    assert(fs::is_regular_file(dst / "USBANLZ" / fs::relative(entry.path(), src / "USBANLZ")));
                }
            }
            assert(files > 0);
            std::cout << "  " << library << ": all " << files << " analysis files exported\n";
        }
        std::cout << "case 14b (whole analysis files are never dropped: " << paths << " paths, " << cueSections
                  << " cue lists with " << comments << " comments) OK\n";
    }

    // What is behind the last dot of a file's name stays only when it is the
    // ending of an audio file (#613): "Mr.Veldings" has none, the rest of it is
    // a name.
    {
        using seabass::infrastructure::anonymizationFilenamePlaceholder;
        const auto endingOf = [](const std::string &name) {
            const std::string placeholder = anonymizationFilenamePlaceholder(name);
            return placeholder.substr(placeholder.find('.'));
        };
        for (const char *kept : {".mp3", ".MP3", ".Flac", ".m4a", ".wav", ".aiff", ".ogg"}) {
            assert(endingOf(std::string("Glasstides") + kept) == kept);
        }
        for (const char *name : {"Mr.Veldings", "Glasstides.", "Glasstides", "01. Glasstides", "Glasstides.mp3 ", "a.Mara"}) {
            if (endingOf(name) != ".mp3") {
                std::cerr << "the ending of \"" << name << "\" is kept\n";
            }
            assert(endingOf(name) == ".mp3");
        }
        // In export.pdb, for its name and its path, and in an analysis file.
        const fs::path src = root / "ending-source";
        const fs::path dst = root / "ending-dest";
        std::string pdb = buildSyntheticPdb();
        const std::string usual = "real100.mp3";
        const std::string own = "Mr.Veldings";
        int renamed = 0;
        for (std::size_t at = pdb.find(usual); at != std::string::npos; at = pdb.find(usual, at)) {
            pdb.replace(at, own.size(), own);
            ++renamed;
        }
        assert(renamed == 2 && usual.size() == own.size());
        writeFile(src / "rekordbox" / "export.pdb", pdb);
        const std::string relative = "USBANLZ/P001/00000001/ANLZ0000.DAT";
        AnlzFile file = blankAnlzFile();
        file.sections.push_back(makePath("/Contents/" + own));
        fs::create_directories((src / relative).parent_path());
        file.writeRaw(seabass::pathToUtf8(src / relative));
        const auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        assert(result.errorMessage.empty() && fs::is_regular_file(dst / relative));
        for (const fs::path &exported : {dst / "rekordbox" / "export.pdb", dst / relative}) {
            std::ifstream in(exported, std::ios::binary);
            std::string letters;
            for (std::istreambuf_iterator<char> it(in), end; it != end; ++it) {
                if (*it != '\0') {
                    letters.push_back(*it);
                }
            }
            assert(!letters.empty() && letters.find("Veldi") == std::string::npos);
        }
        std::cout << "case 14c (only an audio file's ending stays of a file's name) OK\n";
    }

    // keepWaveforms: the same source, and every waveform section comes
    // through byte for byte, while everything identifying is replaced
    // exactly as without it. Case 6 above is the same file without the
    // switch, with both sections gone.
    {
        const fs::path keptDest = root / "dest-keep-waveforms";
        auto kept = anonymizeRekordboxLibrary(seabass::pathToUtf8(sourceRoot), seabass::pathToUtf8(keptDest),
                                              /*slimForTesting=*/false, /*keepWaveforms=*/true);
        assert(kept.errorMessage.empty());
        assert(kept.tracksAnonymized == 3);
        const auto sectionBytes = [](const AnlzFile &file, Anlz::section_tags_t tag) {
            for (const auto &section : file.sections) {
                if (section.fourcc == static_cast<uint32_t>(tag)) {
                    return section.rawBytes;
                }
            }
            return std::string();
        };
        const std::string relative = "USBANLZ/P001/00000002/ANLZ0000.DAT";
        const AnlzFile before = AnlzFile::readRaw(seabass::pathToUtf8(sourceRoot / relative));
        const AnlzFile after = AnlzFile::readRaw(seabass::pathToUtf8(keptDest / relative));
        for (const auto tag : {Anlz::SECTION_TAGS_WAVE_COLOR_PREVIEW, Anlz::SECTION_TAGS_WAVE_SCROLL,
                               Anlz::SECTION_TAGS_CUES}) {
            assert(!sectionBytes(before, tag).empty());  // fixture self-check
            assert(sectionBytes(after, tag) == sectionBytes(before, tag));
        }
        assert(after.sections.size() == before.sections.size());
        // The colour preview of the file with the cue comment too, and the
        // comment is replaced all the same.
        const std::string first = "USBANLZ/P001/00000001/ANLZ0000.DAT";
        assert(sectionBytes(AnlzFile::readRaw(seabass::pathToUtf8(keptDest / first)),
                            Anlz::SECTION_TAGS_WAVE_COLOR_PREVIEW)
               == sectionBytes(AnlzFile::readRaw(seabass::pathToUtf8(sourceRoot / first)),
                               Anlz::SECTION_TAGS_WAVE_COLOR_PREVIEW));
        const std::string keptComment = readCueCommentUtf8(keptDest / first);
        assert(keptComment != "Real DJ Note" && !keptComment.empty());
        // And the catalog is scrubbed exactly as it is without the switch.
        const fs::path keptPdb = keptDest / "rekordbox" / "export.pdb";
        assert(trackFieldByIndex(keptPdb, 100, 17) == trackFieldByIndex(destPdb, 100, 17));
        assert(trackFieldByIndex(keptPdb, 102, 17) != "Real Title 102");
        assert(artistNameById(keptPdb, 5) == artistNameById(destPdb, 5));
        std::cout << "case 15 (keepWaveforms: every waveform section kept byte for byte, the rest scrubbed as "
                     "without it) OK\n";
    }

    // On a disk that holds no links (FAT32, exFAT) the cases that need one
    // are left out, and say so.
    const bool noLinks = seabass::testing::diskHoldsNoLinks(root);
    // A link to a folder outside the library, left inside USBANLZ: the
    // recursive copy must not follow it, or the other folder's files end
    // up in the export that is sent to other people. linkFolder() makes
    // a junction on Windows, where a symbolic link needs a right CI
    // cannot count on; a skip counts as failed, so there is no #ifdef.
    if (noLinks) {
        std::cout << "case 16 (a linked folder inside the library) NOT CHECKED here: this disk holds no links\n";
    } else {
        const fs::path src = root / "link-source";
        const fs::path dst = root / "link-dest";
        writeFile(src / "rekordbox" / "export.pdb", buildSyntheticPdb());
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000002" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000003" / "ANLZ0000.DAT");
        const fs::path outside = root / "outside-the-library";
        writeFile(outside / "outside-marker.txt", "not part of this library");
        writeSyntheticAnlz(outside / "00000009" / "ANLZ0000.DAT");
        const fs::path link = src / "USBANLZ" / "P001" / "linked";
        const std::string linkError = seabass::testing::linkFolder(outside, link);
        assert(linkError.empty());

        auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        assert(result.errorMessage.empty());

        bool markerSeen = false;
        for (const auto &entry : fs::recursive_directory_iterator(dst)) {
            if (entry.path().filename() == "outside-marker.txt") {
                markerSeen = true;
            }
        }
        assert(!markerSeen);
        std::error_code existsEc;
        assert(!fs::exists(dst / "USBANLZ" / "P001" / "linked", existsEc));
        // The three real analysis files are still copied.
        for (const char *n : {"00000001", "00000002", "00000003"}) {
            assert(fs::exists(dst / "USBANLZ" / "P001" / n / "ANLZ0000.DAT"));
        }
        assert(seabass::testing::unlinkFolder(link).empty());
        std::cout << "case 16 (a linked folder inside the library is not copied into the export) OK\n";
    }

    // USBANLZ itself a link to a folder elsewhere: the top folder is the
    // user's own library, so it is followed, and the analysis files land
    // in the export.
    if (noLinks) {
        std::cout << "case 17 (USBANLZ itself a link) NOT CHECKED here: this disk holds no links\n";
    } else {
        const fs::path src = root / "top-link-source";
        const fs::path dst = root / "top-link-dest";
        writeFile(src / "rekordbox" / "export.pdb", buildSyntheticPdb());
        const fs::path realUsbanlz = root / "real-USBANLZ";
        writeSyntheticAnlz(realUsbanlz / "P001" / "00000001" / "ANLZ0000.DAT");
        writeSyntheticAnlz(realUsbanlz / "P001" / "00000002" / "ANLZ0000.DAT");
        writeSyntheticAnlz(realUsbanlz / "P001" / "00000003" / "ANLZ0000.DAT");
        const fs::path link = src / "USBANLZ";
        const std::string linkError = seabass::testing::linkFolder(realUsbanlz, link);
        assert(linkError.empty());

        auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        assert(result.errorMessage.empty());
        // The three analysis files are in the export.
        for (const char *n : {"00000001", "00000002", "00000003"}) {
            assert(fs::exists(dst / "USBANLZ" / "P001" / n / "ANLZ0000.DAT"));
        }
        assert(seabass::testing::unlinkFolder(link).empty());
        std::cout << "case 17 (USBANLZ itself a link is followed and its analysis files exported) OK\n";
    }

    // rekordbox itself a link: followed, so the export still works.
    if (noLinks) {
        std::cout << "case 18 (rekordbox itself a link) NOT CHECKED here: this disk holds no links\n";
    } else {
        const fs::path src = root / "pdb-link-source";
        const fs::path dst = root / "pdb-link-dest";
        const fs::path realRekordbox = root / "real-rekordbox";
        writeFile(realRekordbox / "export.pdb", buildSyntheticPdb());
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000002" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000003" / "ANLZ0000.DAT");
        const fs::path link = src / "rekordbox";
        const std::string linkError = seabass::testing::linkFolder(realRekordbox, link);
        assert(linkError.empty());

        auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        assert(result.errorMessage.empty());
        assert(result.tracksAnonymized == 3);
        assert(fs::exists(dst / "rekordbox" / "export.pdb"));
        assert(seabass::testing::unlinkFolder(link).empty());
        std::cout << "case 18 (rekordbox itself a link is followed and the export works) OK\n";
    }

    // An entry whose kind cannot be told must fail the export, not be
    // skipped silently: with `continue` the export below reported success
    // with this entry missing. The arrangement is a plain one: a file
    // whose full path is longer than the system's path limit, so lstat
    // (what folderKind() calls on POSIX) fails on it while its folder can
    // still be opened and listed. The chain is grown until a child's path
    // is that long, so the limit itself is never hardcoded. On Windows
    // folderKind() reads the attributes through the \\?\ prefix, which
    // reaches past MAX_PATH, so no plain arrangement makes it fail there;
    // this case runs where the lstat limit applies.
#if !defined(_WIN32)
    {
        const fs::path src = root / std::string(200, 's') / std::string(200, 's') / "kind-src";
        const fs::path dst = root / "kind-dst";
        writeFile(src / "rekordbox" / "export.pdb", buildSyntheticPdb());
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000002" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000003" / "ANLZ0000.DAT");

        const std::string longName(255, 'f');
        fs::path deep = src / "USBANLZ";
        for (;;) {
            std::error_code probeEc;
            const fs::file_status probeStatus = fs::symlink_status(deep / longName, probeEc);
            if (probeEc && probeStatus.type() != fs::file_type::not_found) {
                break;  // a child of `deep` is too long to stat: folderKind() fails on it
            }
            const fs::path next = deep / std::string(200, 'd');
            std::error_code mkEc;
            fs::create_directory(next, mkEc);
            assert(!mkEc);
            deep = next;
        }
        // The failing entry is a real file, made through its own folder,
        // so only its full path is too long, never its own name.
        const fs::path oldCwd = fs::current_path();
        fs::current_path(deep);
        {
            std::ofstream out(longName, std::ios::binary | std::ios::trunc);
            out << "deep-file-bytes";
            assert(out.good());
        }
        fs::current_path(oldCwd);
        // Preconditions: the entry's kind cannot be told, and the copy can
        // still reach the destination side of the chain (dst is shorter
        // than src by more than a name's length).
        std::error_code kindProbeEc;
        const fs::file_status kindProbeStatus = fs::symlink_status(deep / longName, kindProbeEc);
        assert(kindProbeEc && kindProbeStatus.type() != fs::file_type::not_found);
        const fs::path dstDeep = dst / "USBANLZ" / deep.lexically_relative(src / "USBANLZ");
        std::error_code dstProbeEc;
        const fs::file_status dstProbeStatus = fs::symlink_status(dstDeep, dstProbeEc);
        // Only "not there" is fine for a path that does not exist yet.
        assert(!dstProbeEc || dstProbeStatus.type() == fs::file_type::not_found);

        auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        // Before the fix this was empty: the entry was skipped and the
        // export reported success with it missing.
        assert(!result.errorMessage.empty());
        assert(result.errorMessage.find("failed to copy") != std::string::npos);

        // Take the deep tree away while its names can still be used.
        fs::current_path(deep);
        std::error_code rmEc;
        fs::remove(fs::path(longName), rmEc);
        assert(!rmEc);
        for (fs::path p = deep; p != src / "USBANLZ"; p = p.parent_path()) {
            fs::current_path(p.parent_path());
            fs::remove(p.filename(), rmEc);
            assert(!rmEc);
        }
        fs::current_path(oldCwd);
        std::cout << "case 19 (an entry whose kind cannot be told fails the export, not skipped) OK\n";
    }
#endif

    // USBANLZ itself a link that leads nowhere: exists() follows a link,
    // so before the fix this counted as "not there" and the export
    // succeeded without any analysis files. Asked with symlink_status the
    // link is there, and resolving it fails, so the export says so.
    if (noLinks) {
        std::cout << "case 20 (a top folder that is a link to nothing) NOT CHECKED here: this disk holds no links\n";
    } else {
        const fs::path src = root / "dangling-top-source";
        const fs::path dst = root / "dangling-top-dest";
        writeFile(src / "rekordbox" / "export.pdb", buildSyntheticPdb());
        const fs::path link = src / "USBANLZ";
        const std::string linkError = seabass::testing::linkFolder(root / "no-such-folder-here", link);
        assert(linkError.empty());

        auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        // Before the fix this was empty: success without analysis files.
        assert(!result.errorMessage.empty());
        assert(seabass::testing::unlinkFolder(link).empty());
        std::cout << "case 20 (a top folder that is a link to nothing fails the export) OK\n";
    }

    // A link to a FILE below the top folder: not followed either, so the
    // outside file's bytes are not in the export that goes to other people.
    if (noLinks) {
        std::cout << "case 21 (a linked file inside the library) NOT CHECKED here: this disk holds no links\n";
    } else {
        const fs::path src = root / "file-link-source";
        const fs::path dst = root / "file-link-dest";
        writeFile(src / "rekordbox" / "export.pdb", buildSyntheticPdb());
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT");
        const fs::path outsideFile = root / "outside-the-library-file.txt";
        writeFile(outsideFile, "outside-file-bytes");
        const fs::path link = src / "USBANLZ" / "P001" / "linkedFile";
        const auto made = seabass::testing::linkFileOrFolder(outsideFile, root / "outside-folder", link);
        assert(made.error.empty());

        auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        assert(result.errorMessage.empty());
        assert(!fs::exists(dst / "USBANLZ" / "P001" / "linkedFile"));
        bool bytesSeen = false;
        for (const auto &entry : fs::recursive_directory_iterator(dst)) {
            if (!entry.is_regular_file()) {
                continue;
            }
            std::ifstream in(entry.path(), std::ios::binary);
            std::ostringstream contents;
            contents << in.rdbuf();
            if (contents.str().find("outside-file-bytes") != std::string::npos) {
                bytesSeen = true;
            }
        }
        assert(!bytesSeen);
        // The real analysis file is still copied.
        assert(fs::exists(dst / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT"));
        if (made.kind == "junction") {
            assert(seabass::testing::unlinkFolder(link).empty());
        } else {
            std::error_code rmEc;
            fs::remove(link, rmEc);
            assert(!rmEc);
        }
        std::cout << "case 21 (a linked file inside the library is not copied into the export) OK\n";
    }

    // A colour renamed in rekordbox and a word typed as a key are the
    // person's own too (#598), and what a removed key left behind its
    // table's last row. The usual names stay. The number each track has in
    // rekordbox's own database ties the exports of one library together: it
    // becomes the track's id, and a track that had none still has none.
    {
        using namespace seabass::infrastructure::rekordbox;
        const fs::path real = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library"
            / "rekordbox" / "rekordbox" / "export.pdb";
        std::string bytes;
        {
            std::ifstream in(real, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        const auto swap = [&bytes](const std::string &from, const std::string &to) {
            const std::size_t at = bytes.find(from);
            assert(from.size() == to.size() && at != std::string::npos && bytes.find(from, at + 1) == std::string::npos);
            bytes.replace(at, to.size(), to);
            return at;
        };
        swap("\x0f" "Orange", "\x0f" "Sunset");
        swap("\x09" "Red", "\x09" "Zoe");
        swap("\x09" "Abm", "\x09" "Zed");
        // A history the player recorded, renamed.
        swap("\x19" "HISTORY 003", "\x19" "Wintersport");
        // And the path of a picture, as no program names one (#613).
        swap("/PIONEER/Artwork/00001/a1.jpg", "/PIONEER/Artwork/Coverwordjpg");
        // The last colour with a long name, in two bytes a letter. Its table
        // has room behind it; what follows is a leftover, to be cleared.
        const std::string lastColour = "\x0f" "Purple";
        const std::size_t colourAt = bytes.find(lastColour);
        assert(colourAt != std::string::npos);
        const std::string longName = std::string("\x90\x14\0\0", 4) + std::string("M\0i\0n\0t\0g\0r\0u\0n\0", 16);
        assert(bytes.substr(colourAt + lastColour.size(), longName.size() + 8) == std::string(longName.size() + 8, '\0'));
        bytes.replace(colourAt, longName.size() + 8, longName + "Oldcolor");
        const std::size_t lastKey = swap("\x09" "10A", "\x09" "10A");
        const std::string leftover = "Leftoverword";
        assert(bytes.substr(lastKey + 40, leftover.size()) == std::string(leftover.size(), '\0'));
        bytes.replace(lastKey + 40, leftover.size(), leftover);

        const auto before = trackLibraryNumbers(bytes);
        assert(before.size() > 2);
        // And the number of that database itself (#596).
        for (std::size_t i = 0; i < before.size(); ++i) {
            writeU32LE(bytes, before[i].at, i == 1 ? 0 : 77000000 + before[i].trackId);
            writeU32LE(bytes, before[i].databaseAt, i == 1 ? 0 : 0x71963C5A);
        }
        // And a text about the export itself, where every export has none.
        const auto records = exportRecordTexts(bytes);
        assert(records.size() == 1 && records[0].at && records[0].empty);
        bytes.replace(*records[0].at, 12, "\x19" "Winterstick");

        const fs::path src = root / "own-words-source";
        const fs::path dst = root / "own-words-dest";
        writeFile(src / "rekordbox" / "export.pdb", bytes);
        const std::vector<std::string> planted = {"export.text", "key.name", "color.name", "history.name", "artwork.path", "track.masterContentId",
                                                  "track.masterDbId"};
        assert(exportPdbFieldsWithOtherTexts(seabass::pathToUtf8(src / "rekordbox" / "export.pdb")) == planted);

        const auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        assert(result.errorMessage.empty() && result.rowsNotAnonymized.empty());
        const fs::path exported = dst / "rekordbox" / "export.pdb";
        std::string after;
        {
            std::ifstream in(exported, std::ios::binary);
            after.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        for (const std::string &word : {std::string("Sunset"), std::string("\x09" "Zoe"), std::string("\x09" "Zed"), leftover,
                                        std::string("Wintersport"), std::string("Winterstick"), std::string("Coverword"), std::string("Oldcolor"), std::string("M\0i\0n\0t", 7)}) {
            assert(after.find(word) == std::string::npos && "a word of the person's own is gone");
        }
        int keys = 0;
        int colours = 0;
        int replaced = 0;
        int pictures = 0;
        int picturesReplaced = 0;
        for (const UsualName &row : usualNames(after)) {
            assert(row.name.has_value());
            if (row.kind == UsualName::Kind::History) {
                assert(*row.name == "History 000");
                continue;
            }
            if (row.kind == UsualName::Kind::Artwork) {
                ++pictures;
                picturesReplaced += *row.name == "Artwork/removed.jpg" ? 1 : 0;
                continue;
            }
            const bool isKey = row.kind == UsualName::Kind::Key;
            ++(isKey ? keys : colours);
            replaced += row.name->rfind(isKey ? "Key" : "Col", 0) == 0 ? 1 : 0;
        }
        assert(keys == 31 && colours == 8 && "no row is lost");
        assert(pictures > 1 && picturesReplaced == 1 && "a picture's usual path stays");
        assert(replaced == 4 && "the usual names stay as they are");
        const auto numbers = trackLibraryNumbers(after);
        assert(numbers.size() == before.size());
        for (std::size_t i = 0; i < numbers.size(); ++i) {
            assert(numbers[i].trackId == before[i].trackId);
            assert(numbers[i].number == (i == 1 ? 0 : numbers[i].trackId));
            assert(numbers[i].database == (i == 1 ? 0 : seabass::infrastructure::NeutralDatabaseNumber));
        }
        const auto recordsAfter = exportRecordTexts(after);
        assert(recordsAfter.size() == 1 && recordsAfter[0].at == records[0].at && recordsAfter[0].empty);
        assert(exportPdbFieldsWithOtherTexts(seabass::pathToUtf8(exported)).empty());

        // A name of a kind nobody knows is not written over: the export is
        // refused, and says so.
        std::string unknownKind = bytes;
        const std::size_t kindAt = unknownKind.find("\x19" "Wintersport");
        assert(kindAt != std::string::npos);
        unknownKind[kindAt] = '\x20';
        const fs::path oddSrc = root / "odd-name-source";
        writeFile(oddSrc / "rekordbox" / "export.pdb", unknownKind);
        const auto odd = anonymizeRekordboxLibrary(seabass::pathToUtf8(oddSrc), seabass::pathToUtf8(root / "odd-name-dest"));
        assert(std::any_of(odd.rowsNotAnonymized.begin(), odd.rowsNotAnonymized.end(),
                           [](const std::string &r) { return r.find("history row") != std::string::npos; }));
        // So is a row about the export of another shape.
        std::string unknownRecord = bytes;
        unknownRecord[records[0].rowAt] = '\x01';
        const fs::path recordSrc = root / "odd-record-source";
        writeFile(recordSrc / "rekordbox" / "export.pdb", unknownRecord);
        const auto oddRecord =
            anonymizeRekordboxLibrary(seabass::pathToUtf8(recordSrc), seabass::pathToUtf8(root / "odd-record-dest"));
        assert(oddRecord.rowsNotAnonymized.size() == 1
               && oddRecord.rowsNotAnonymized[0].find("about the export itself") != std::string::npos);
        std::cout << "case 22 (own key, colour and history names, and rekordbox's own track numbers, are replaced) OK\n";
    }

    // What nothing cleans stays out, and is said to have: a file somebody
    // put beside the analysis files, a folder beside the catalog, and an
    // exportLibrary.db that could not be cleaned.
    {
        const fs::path src = root / "strays-source";
        const fs::path dst = root / "strays-dest";
        writeFile(src / "rekordbox" / "export.pdb", buildSyntheticPdb());
        writeFile(src / "rekordbox" / "exportLibrary.db", std::string(8192, '\x01'));
        writeFile(src / "rekordbox" / "Wintertour" / "deep" / "list.txt", "Wintertour");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT");
        writeFile(src / "USBANLZ" / "P001" / "Winternotes.txt", "Winternotes");
        const auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        assert(result.errorMessage.empty());
        assert(!fs::exists(dst / "rekordbox" / "Wintertour") && !fs::exists(dst / "USBANLZ" / "P001" / "Winternotes.txt"));
        assert(!fs::exists(dst / "rekordbox" / "exportLibrary.db"));
        assert(fs::exists(dst / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT"));
        const auto &dropped = result.removedUnanonymizableFiles;
        assert(dropped.size() == 3);
        assert(std::find(dropped.begin(), dropped.end(), "exportLibrary.db") != dropped.end()
               && "the manifest has to say it is not there");
        assert(fs::exists(src / "rekordbox" / "Wintertour" / "deep" / "list.txt") && "the library keeps its own");
        std::cout << "case 23 (a stray file, an unknown folder and a OneLibrary not cleaned stay out, and it says so) OK\n";
    }

    // Names in USBANLZ that rekordbox did not give (#613): a copy made by hand
    // or by a program that syncs folders. What is in such a file is cleaned,
    // its name can't be, so it stays out, and is only counted.
    {
        const fs::path src = root / "names-source";
        const fs::path dst = root / "names-dest";
        writeFile(src / "rekordbox" / "export.pdb", buildSyntheticPdb());
        const fs::path own = fs::path("USBANLZ") / "P001" / "00000001";
        writeSyntheticAnlz(src / own / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / own / "ANLZ0000 (Velding's conflicted copy).EXT");
        writeSyntheticAnlz(src / own / "ANLZ0000.DAT (Velding)");
        writeSyntheticAnlz(src / "USBANLZ" / "Velding" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "P001" / "Velding" / "ANLZ0000.DAT");
        writeSyntheticAnlz(src / "USBANLZ" / "ANLZ0000.DAT");
        fs::create_directories(src / "USBANLZ" / "P002" / "Veldings");
        const auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        assert(result.errorMessage.empty() && result.unremovedUnanonymizableFiles.empty());
        int files = 0;
        for (const auto &entry : fs::recursive_directory_iterator(dst / "USBANLZ")) {
            files += entry.is_regular_file() ? 1 : 0;
            const std::string name = seabass::pathToUtf8(entry.path().filename());
            if (name.find("Velding") != std::string::npos) {
                std::cerr << "in the export: " << name << "\n";
            }
            assert(name.find("Velding") == std::string::npos);
        }
        assert(files == 1 && fs::exists(dst / own / "ANLZ0000.DAT"));
        assert(result.removedUnanonymizableFiles.size() == 6);
        for (const std::string &line : result.removedUnanonymizableFiles) {
            assert(line.find("Velding") == std::string::npos && !seabass::infrastructure::mayNameDroppedFile(line));
        }
        assert(fs::exists(src / "USBANLZ" / "Velding" / "ANLZ0000.DAT") && "the library keeps its own");
        std::cout << "case 24 (a file or folder in USBANLZ with a name of its own stays out, and is counted) OK\n";
    }

    // The texts of a track row that no person writes (#613): what is not of
    // rekordbox's form there is replaced, all others stay.
    {
        using namespace seabass::infrastructure::rekordbox;
        const fs::path real = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library"
            / "rekordbox" / "rekordbox" / "export.pdb";
        const auto bytesOf = [](const fs::path &file) {
            std::ifstream in(file, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        };
        std::string bytes = bytesOf(real);
        const auto textsOf = [](const std::string &pdb) {
            std::vector<std::string> texts;
            for (const TrackText &track : trackTexts(pdb)) {
                assert(track.text);
                if (track.place != TrackText::FilePath) {
                    texts.push_back(*track.text);
                }
            }
            return texts;
        };
        const std::vector<std::string> before = textsOf(bytes);
        // In a row that counts: the file has texts of removed ones too.
        const std::size_t row = trackTexts(bytes).front().rowAt;
        for (const auto &[from, to] : {std::pair<std::string, std::string>{"\x17" "20", "\x17" "Zo"},
                                       {"/PIONEER/USBANLZ/", "/PIONEER/Velding/"},
                                       {"/Contents/", "/Veldings/"}}) {
            const std::size_t at = bytes.find(from, row);
            assert(at < row + 1000 && from.size() == to.size());
            bytes.replace(at, to.size(), to);
        }
        const fs::path src = root / "track-texts-source";
        const fs::path dst = root / "track-texts-dest";
        writeFile(src / "rekordbox" / "export.pdb", bytes);
        const auto found = exportPdbFieldsWithOtherTexts(seabass::pathToUtf8(src / "rekordbox" / "export.pdb"));
        for (const char *field : {"track.analyze_path", "track.file_path", "track.text"}) {
            assert(std::find(found.begin(), found.end(), field) != found.end());
        }
        const auto result = anonymizeRekordboxLibrary(seabass::pathToUtf8(src), seabass::pathToUtf8(dst));
        assert(result.errorMessage.empty() && result.rowsNotAnonymized.empty());
        const std::string after = bytesOf(dst / "rekordbox" / "export.pdb");
        assert(after.find("Velding") == std::string::npos && after.find("\x17" "Zo") == std::string::npos);
        assert(exportPdbFieldsWithOtherTexts(seabass::pathToUtf8(dst / "rekordbox" / "export.pdb")).empty());
        const std::vector<std::string> now = textsOf(after);
        assert(now.size() == before.size() && before.size() > 1000);
        int changed = 0;
        for (std::size_t i = 0; i < now.size(); ++i) {
            changed += now[i] == before[i] ? 0 : 1;
        }
        assert(changed == 2 && "only what was planted");
        assert(std::count(now.begin(), now.end(), seabass::infrastructure::RemovedAnalysisPath) == 1);
        std::cout << "case 25 (a track row's texts are rekordbox's own or replaced) OK\n";
    }

    std::cout << "all cases passed\n";
    return 0;
}
