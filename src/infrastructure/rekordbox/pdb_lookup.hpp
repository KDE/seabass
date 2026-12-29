// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "infrastructure/rekordbox/generated/rekordbox_pdb.h"
#include "infrastructure/rekordbox/track_files.hpp"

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

// Whether the page says it is page `index` and one of this table's. The
// rows of one that says another type parse as nothing at all. One that says
// it is an index page, which holds no rows, has to look like one (#568):
// bytes 36 and 37 are EC 03 on every index page rekordbox writes.
bool pageBelongsTo(const rekordbox_pdb_t::table_t &table, rekordbox_pdb_t::page_t &page, std::uint32_t index);

// Walks every page of a table, invoking visitDataPage(page) for each page
// that actually holds row data. A chain that comes back to a page it has
// passed never reaches the table's last page: refused with
// std::runtime_error rather than walked for ever. A page that is not the
// table's own (#568) is not visited: foreignPage(index) is called for it,
// and the walk goes on where it leads.
template<typename Visitor, typename Foreign>
void forEachDataPage(rekordbox_pdb_t::table_t &table, Visitor visitDataPage, Foreign foreignPage)
{
    uint32_t lastIndex = table.last_page()->index();
    rekordbox_pdb_t::page_ref_t *pageRef = table.first_page();
    std::set<uint32_t> passed;
    while (true) {
        if (!passed.insert(pageRef->index()).second) {
            throw std::runtime_error("export.pdb: the pages of table " + std::to_string(static_cast<int>(table.type()))
                                     + " lead back to page " + std::to_string(pageRef->index())
                                     + " and never reach the table's last page, " + std::to_string(lastIndex));
        }
        rekordbox_pdb_t::page_t *page = pageRef->body();
        if (!pageBelongsTo(table, *page, pageRef->index())) {
            foreignPage(pageRef->index());
        } else if (page->is_data_page()) {
            visitDataPage(page);
        }
        if (pageRef->index() == lastIndex) {
            break;
        }
        pageRef = page->next_page();
    }
}

// A page listed as one of a table's is not. Its message is for the DJ: what
// happened and what to do. Which page of which table goes to stderr.
class ForeignPage : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};
[[noreturn]] void refuseForeignPage(const rekordbox_pdb_t::table_t &table, std::uint32_t index);

// The same, for whoever needs every row: a page that is not the table's own
// is refused with ForeignPage, since its rows would be missing
// without a word. Every writer walks this way.
template<typename Visitor>
void forEachDataPage(rekordbox_pdb_t::table_t &table, Visitor visitDataPage)
{
    forEachDataPage(table, visitDataPage, [&table](std::uint32_t index) { refuseForeignPage(table, index); });
}

// Where in an exportExt.pdb with these bytes the number of the rekordbox
// database its tags are of stands, four bytes little-endian each: at 0x18 of
// the one row of table 7, in all of the five exports looked at. It is
// property.myTagMasterDBID of exportLibrary.db. `unknownRows` receives how
// many present rows of that table are of another kind, where nothing says
// what they hold. Throws on bytes that do not parse.
std::vector<std::size_t> tagDatabaseNumberPlaces(const std::string &exportExtBytes, int *unknownRows);

// Where the rows of a data page end and the index of its rows begins,
// counted from the start of the page. Nothing for a page that says it has
// more rows than fit on it.
std::optional<std::int64_t> pageRowsEnd(rekordbox_pdb_t::page_t &page);

// Whether all of the text at `at` lies before `end`, by the length it says
// it has. Asked before the text is read: reading one that runs past its page
// leaves the page's stream failed for everything read from it afterwards.
bool sqlTextEndsBefore(kaitai::kstream &io, std::int64_t at, std::int64_t end);

// Throws unless the row's text `place` bytes into it ends before `rowsEnd`,
// where the index of the page's rows begins: one that runs into the index
// is damaged, whatever its bytes read as.
void requireTextEndsBefore(rekordbox_pdb_t::row_ref_t &row, std::int64_t place, std::int64_t rowsEnd);

// The one text of a row of a lookup table. Throws for a damaged one.
std::string lookupTextOf(rekordbox_pdb_t::row_ref_t &row, rekordbox_pdb_t::artist_row_t &artist, std::int64_t rowsEnd);
std::string lookupTextOf(rekordbox_pdb_t::row_ref_t &row, rekordbox_pdb_t::album_row_t &album, std::int64_t rowsEnd);
std::string lookupTextOf(rekordbox_pdb_t::row_ref_t &row, rekordbox_pdb_t::genre_row_t &genre, std::int64_t rowsEnd);
std::string lookupTextOf(rekordbox_pdb_t::row_ref_t &row, rekordbox_pdb_t::key_row_t &key, std::int64_t rowsEnd);
std::string lookupTextOf(rekordbox_pdb_t::row_ref_t &row, rekordbox_pdb_t::artwork_row_t &artwork, std::int64_t rowsEnd);

// Calls visit(row, rowsEnd) for every place in the row index of a data
// page, present or not. One that throws costs that row alone (#566): lost(e)
// is called for it, and the rest of the page is read from the page opened
// anew, since the stream of this one may be failed. What lost() throws ends
// the walk, and so does a cancel.
template<typename Visit, typename Lost>
void forEachRowOnPage(rekordbox_pdb_t::page_t &page, Visit visit, Lost lost)
{
    constexpr unsigned RowsInGroup = 16;
    const std::optional<std::int64_t> rowsEnd = pageRowsEnd(page);
    if (!rowsEnd) {
        throw std::runtime_error("page " + std::to_string(page.page_index()) + " says it has more rows than fit on it");
    }
    std::unique_ptr<kaitai::kstream> stream;
    std::unique_ptr<rekordbox_pdb_t::page_t> openedAnew;
    rekordbox_pdb_t::page_t *reading = &page;
    unsigned next = 0;  // the first place not visited yet
    while (true) {
        bool failed = false;
        for (const auto &group : *reading->row_groups()) {
            const unsigned first = group->group_index() * RowsInGroup;
            if (first + RowsInGroup <= next) {
                continue;
            }
            for (const auto &row : *group->rows()) {
                if (first + row->row_index() < next) {
                    continue;
                }
                ++next;
                try {
                    visit(*row, *rowsEnd);
                } catch (const application::OperationCancelled &) {
                    throw;
                } catch (const std::exception &e) {
                    lost(e);
                    failed = true;
                    break;
                }
            }
            if (failed) {
                break;
            }
        }
        if (!failed) {
            return;
        }
        openedAnew.reset();
        stream = std::make_unique<kaitai::kstream>(page._parent()->_raw_body());
        openedAnew = std::make_unique<rekordbox_pdb_t::page_t>(stream.get(), page._parent(), page._root());
        reading = openedAnew.get();
    }
}

// A track row's file_path (stick-relative, "/Contents/...", rekordbox's
// forward slashes) as the absolute path Track::filePath carries. One
// definition, because deleted rows are compared against live ones and
// OneLibrary's by string: a second spelling of the same join is how a
// cross-catalog match once found nothing on Windows (see the reader).
// Artwork paths, stick-relative the same way, take it too (#88).
std::string trackFilePathOnStick(const std::string &stickRoot, std::string storedPath);

// The application::normalizedPathKey of an analysis file and of its
// siblings, the .DAT's first: rekordbox writes a track's analysis as up
// to three files that differ only in extension (.DAT, .EXT, .2EX:
// anlzSiblingRelativePath()), and a row names the .DAT for all three. A
// path of another extension is its one key; an empty path has none. The
// key starts at the PIONEER folder ("/pioneer/usbanlz/..."), whatever the
// path stored before it (a drive letter, no leading slash). One
// definition for every lookup of the rows naming an analysis file
// (PdbRowWriter::trackIdsNamingAnalysisFile(), OneLibraryCueWriter::
// contentIdsNamingAnalysisSet(), the prepares' rowsByAnalysisFile()).
// export.pdb's row index keeps each row's analyze_path key as stored, so
// a row there is found only when it is stored from "/PIONEER/" (as
// rekordbox and Seabass write every one); the prepares and OneLibrary's
// lookup also find one stored with another prefix.
std::vector<std::string> analysisFileSetKeys(const std::string &analyzePath);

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

// The ids of export.pdb's track rows that rekordbox's own collection holds:
// a master content id or master db id that is not 0 (#551). Rows Seabass
// made have both 0. Rows only, no analysis file read. Rows on a page that is
// not the table's own are not among them (#568). Throws if export.pdb
// cannot be read.
std::set<uint32_t> trackIdsFromRekordboxCollection(const std::string &pioneerRoot);

// Looks up a single track's ANLZ .EXT path by its export.pdb track id.
// Returns nullopt if no track with that id exists, or it has no
// analyze_path recorded.
std::optional<std::string> findAnlzPathForTrackId(const std::string &pioneerRoot, uint32_t trackId);

}  // namespace seabass::infrastructure::rekordbox
