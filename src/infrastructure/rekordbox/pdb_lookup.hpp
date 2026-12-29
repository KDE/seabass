// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "infrastructure/rekordbox/generated/rekordbox_pdb.h"

namespace seabass::infrastructure::rekordbox
{

// Shared helpers for working with export.pdb, used by both the reader and
// the cue writer.

// Extracts the text from a device_sql_string_t regardless of which of the
// three on-disk string encodings it happens to use.
std::string sqlText(rekordbox_pdb_t::device_sql_string_t *s);

// Path from track_row::analyze_path() is like
// "/PIONEER/USBANLZ/P05D/000117F3/ANLZ0000.DAT"; extended hot-cue data
// (colors/comments, tag "PCO2") lives in the sibling .EXT file, not .DAT.
std::string extAnlzPath(const std::string &pioneerRoot, const std::string &analyzePath);

// Same resolution as extAnlzPath(), but keeps the ".DAT" extension -- for
// tags (like the waveform preview) that live in the base file rather than
// the ".EXT" sibling.
std::string datAnlzPath(const std::string &pioneerRoot, const std::string &analyzePath);

// Walks every page of a table, invoking visitDataPage(page) for each page
// that actually holds row data. Throws at a page that isn't the table's own
// (#568): the rows of one that says another type parse as nothing at all,
// and a library read without them has files nothing seems to need. A page
// that says it is an index page, which holds no rows, has EC 03 at bytes 36
// and 37 in every file rekordbox writes.
template<typename Visitor>
void forEachDataPage(rekordbox_pdb_t::table_t &table, Visitor visitDataPage)
{
    uint32_t lastIndex = table.last_page()->index();
    rekordbox_pdb_t::page_ref_t *pageRef = table.first_page();
    while (true) {
        rekordbox_pdb_t::page_t *page = pageRef->body();
        const bool sameType =
            table._root()->is_ext() ? page->type_ext() == table.type_ext() : page->type() == table.type();
        if (!sameType || page->page_index() != pageRef->index()
            || (!page->is_data_page() && page->_unnamed14() != 0x03ec)) {
            throw std::runtime_error("Part of the rekordbox library on this stick is damaged. Export to the stick again "
                                     "from rekordbox.");
        }
        if (page->is_data_page()) {
            visitDataPage(page);
        }
        if (page->page_index() == lastIndex) {
            break;
        }
        pageRef = page->next_page();
    }
}

// A track row's file_path (stick-relative, "/Contents/...", rekordbox's
// forward slashes) as the absolute path Track::filePath carries. One
// definition, because deleted rows are compared against live ones and
// OneLibrary's by string: a second spelling of the same join is how a
// cross-catalog match once found nothing on Windows (see the reader).
// Artwork paths, stick-relative the same way, take it too (#88).
std::string trackFilePathOnStick(const std::string &stickRoot, std::string storedPath);

// The files export.pdb has a DELETED track row for and no live one: rows
// whose presence bit is clear, read back from the body the format leaves
// in place. Absolute, spelled like Track::filePath.
//
// Evidence, not a catalog: a path here says the rekordbox half once
// listed the file and something removed it (rekordbox itself, or
// Seabass's own Clean Up -- which is how 284 of WHALESHARK2's 290
// OneLibrary-only rows came about, see
// docs/library-health-format-divergence.md).
//
// Only slots below num_row_offsets are rows. The row index always shows
// sixteen per group, and the ones past that parse cleanly into plausible
// duplicate paths: 2103 "deleted rows" on WHALESHARK2 instead of 546. A
// body that no longer parses, or whose path is not stick-relative, is
// skipped rather than guessed at -- the space may have been reused.
//
// Anonymized fixtures carry none of this: the anonymizer zeroes the heap
// these bodies live in. Throws if export.pdb cannot be read.
std::vector<std::string> deletedTrackFilePaths(const std::string &pioneerRoot);

// One present row of export.pdb's keys, colours or history playlists: names
// that are the same for everybody unless someone changed them. `name` is not
// there when it could not be read.
struct UsualName
{
    enum class Kind { Key, Colour, History, Artwork };
    Kind kind = Kind::Key;
    std::size_t rowAt = 0;  // where the row begins in the file
    std::optional<std::string> name;
};
std::vector<UsualName> usualNames(const std::string &exportPdbBytes);

// The name in each present row of export.pdb's artists, albums, genres, labels
// and playlists, all somebody's own (#598). `name` is not there when it could
// not be read.
struct ListedName
{
    enum class List { Artist, Album, Genre, Label, Playlist };
    List list = List::Artist;
    std::optional<std::string> name;
};
std::vector<ListedName> listedNames(const std::string &exportPdbBytes);

// The texts of each present track row that the anonymizer does not write
// anew, by their place in the row (#613): where a track's analysis file is,
// where the track is, and those no person writes. `text` is not there when it
// could not be read. A place the row does not use is not listed.
struct TrackText
{
    static constexpr int AnalysisPath = 14;
    static constexpr int FilePath = 20;
    std::size_t rowAt = 0;
    int place = 0;
    std::optional<std::string> text;
};
std::vector<TrackText> trackTexts(const std::string &exportPdbBytes);

// The number each present track of export.pdb has in rekordbox's own
// database (masterContentId), and the number of that database (masterDbId,
// #596), both 0 for one Seabass added: where they stand, and the id of the
// track. Both functions throw on bytes that do not parse.
struct TrackLibraryNumber
{
    std::size_t at = 0;
    std::uint32_t number = 0;
    std::size_t databaseAt = 0;
    std::uint32_t database = 0;
    std::uint32_t trackId = 0;
};
std::vector<TrackLibraryNumber> trackLibraryNumbers(const std::string &exportPdbBytes);

// The third text of each present row of the table of exports (19), after the
// day and "1000". Empty in every export looked at (15 files), so nobody knows
// what it is for; a name of the stick would fit there. `at` is nothing when
// the row is not of the known shape. Throws on bytes that do not parse.
struct ExportRecordText
{
    std::size_t rowAt = 0;
    std::optional<std::size_t> at;
    std::size_t length = 0;  // with the bytes that say its kind
    bool empty = false;
};
std::vector<ExportRecordText> exportRecordTexts(const std::string &exportPdbBytes);

// Looks up a single track's ANLZ .EXT path by its export.pdb track id.
// Returns nullopt if no track with that id exists, or it has no
// analyze_path recorded.
std::optional<std::string> findAnlzPathForTrackId(const std::string &pioneerRoot, uint32_t trackId);

// Where in an exportExt.pdb with these bytes the number of the rekordbox
// database its tags are of stands, four bytes little-endian each: at 0x18 of
// the one row of table 7, in all of the five exports looked at. It is
// property.myTagMasterDBID of exportLibrary.db. `unknownRows` receives how
// many present rows of that table are of another kind, where nothing says
// what they hold. Throws on bytes that do not parse.
std::vector<std::size_t> tagDatabaseNumberPlaces(const std::string &exportExtBytes, int *unknownRows);

}  // namespace seabass::infrastructure::rekordbox
