// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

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

// Walks every page of a table, invoking visitDataPage(page) for each page
// that actually holds row data. A chain that comes back to a page it has
// passed never reaches the table's last page: refused with
// std::runtime_error rather than walked for ever.
template<typename Visitor>
void forEachDataPage(rekordbox_pdb_t::table_t &table, Visitor visitDataPage)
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

// Looks up a single track's ANLZ .EXT path by its export.pdb track id.
// Returns nullopt if no track with that id exists, or it has no
// analyze_path recorded.
std::optional<std::string> findAnlzPathForTrackId(const std::string &pioneerRoot, uint32_t trackId);

}  // namespace seabass::infrastructure::rekordbox
