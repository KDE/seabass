// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "application/path_key.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/little_endian.hpp"
#include "infrastructure/work_counters.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace seabass::infrastructure::rekordbox
{

using Pdb = rekordbox_pdb_t;

// export.pdb stores strings in fixed-length fields and right-pads them
// with spaces (see rekordbox_library_anonymizer.cpp, which has always
// trimmed for exactly this reason). Trimming here rather than at each
// call site because every string in the catalog comes through this one
// function, and the padding is not data: it is the format's filler, and
// a field cannot distinguish a trailing space it was given from one it
// was padded with.
//
// Left untrimmed, this was destructive rather than cosmetic. Every
// track's filePath arrived padded, so normalizedPathKey() said a
// catalog's own file and the same file on disk were different files --
// which is what findUnreferencedFiles and resolvePendingDeletions use to
// decide that a file can be deleted.
std::string sqlText(Pdb::device_sql_string_t *s)
{
    auto trimmed = [](std::string value) {
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\0')) {
            value.pop_back();
        }
        return value;
    };
    if (!s) {
        return "";
    }
    auto *body = s->body();
    if (auto *a = dynamic_cast<Pdb::device_sql_short_ascii_t *>(body)) {
        return trimmed(a->text());
    }
    if (auto *a = dynamic_cast<Pdb::device_sql_long_ascii_t *>(body)) {
        return trimmed(a->text());
    }
    if (auto *a = dynamic_cast<Pdb::device_sql_long_utf16le_t *>(body)) {
        return trimmed(a->text());
    }
    return "";
}

bool pageBelongsTo(const Pdb::table_t &table, Pdb::page_t &page, std::uint32_t index)
{
    // exportExt.pdb numbers its tables on its own (specs/rekordbox_pdb.ksy).
    const bool sameType = table._root()->is_ext() ? page.type_ext() == table.type_ext() : page.type() == table.type();
    constexpr std::uint16_t IndexPageMark = 0x03ec;
    const bool rowsOrIndex = page.is_data_page() || page._unnamed14() == IndexPageMark;
    return sameType && page.page_index() == index && rowsOrIndex;
}

void refuseForeignPage(const Pdb::table_t &table, std::uint32_t index)
{
    const bool ext = table._root()->is_ext();
    const int type = ext ? static_cast<int>(table.type_ext()) : static_cast<int>(table.type());
    std::cerr << "warning: " << (ext ? "exportExt.pdb" : "export.pdb") << ": page " << index
              << " is listed as one of table " << type << " but is not\n";
    throw ForeignPage("Part of the rekordbox library on this stick is damaged, so nothing was changed in it. Export to "
                      "the stick again from rekordbox.");
}

std::optional<std::int64_t> pageRowsEnd(Pdb::page_t &page)
{
    // specs/rekordbox_pdb.ksy: a page starts with 40 bytes about itself. The
    // index runs back from its end: two bytes for every row, and four for
    // every sixteen rows begun.
    constexpr std::int64_t PageHeaderSize = 40;
    const auto rows = static_cast<std::int64_t>(page.num_row_offsets());
    const std::int64_t end = static_cast<std::int64_t>(page._root()->len_page()) - 2 * rows - 4 * ((rows + 15) / 16);
    return end < PageHeaderSize ? std::nullopt : std::optional<std::int64_t>(end);
}

bool sqlTextEndsBefore(kaitai::kstream &io, std::int64_t at, std::int64_t end)
{
    if (at < 0 || at >= end) {
        return false;
    }
    io.seek(static_cast<std::uint64_t>(at));
    const std::uint8_t kind = io.read_u1();
    // specs/rekordbox_pdb.ksy, device_sql_string: a long text says its whole
    // size after the kind, a short one in the kind itself.
    if (kind == 0x40 || kind == 0x90) {
        constexpr std::int64_t LongHeaderSize = 4;
        if (at + LongHeaderSize > end) {
            return false;
        }
        const std::int64_t size = io.read_u2le();
        return size >= LongHeaderSize && at + size <= end;
    }
    const std::int64_t size = kind >> 1;
    return size >= 1 && at + size <= end;
}

void requireTextEndsBefore(Pdb::row_ref_t &row, std::int64_t place, std::int64_t rowsEnd)
{
    if (!sqlTextEndsBefore(*row._io(), std::int64_t{row.row_base()} + place, rowsEnd)) {
        throw std::runtime_error("the length of the text is not one it can have");
    }
}

// The places: specs/rekordbox_pdb.ksy. An artist or album says where its
// name is, in one byte or, with that bit of its subtype set, in two.
std::string lookupTextOf(Pdb::row_ref_t &row, Pdb::artist_row_t &artist, std::int64_t rowsEnd)
{
    requireTextEndsBefore(row, (artist.subtype() & 4) == 4 ? artist.ofs_name_far() : artist.ofs_name_near(), rowsEnd);
    return sqlText(artist.name());
}

std::string lookupTextOf(Pdb::row_ref_t &row, Pdb::album_row_t &album, std::int64_t rowsEnd)
{
    requireTextEndsBefore(row, (album.subtype() & 4) == 4 ? album.ofs_name_far() : album.ofs_name_near(), rowsEnd);
    return sqlText(album.name());
}

std::string lookupTextOf(Pdb::row_ref_t &row, Pdb::genre_row_t &genre, std::int64_t rowsEnd)
{
    requireTextEndsBefore(row, 4, rowsEnd);
    return sqlText(genre.name());
}

std::string lookupTextOf(Pdb::row_ref_t &row, Pdb::key_row_t &key, std::int64_t rowsEnd)
{
    requireTextEndsBefore(row, 8, rowsEnd);
    return sqlText(key.name());
}

std::string lookupTextOf(Pdb::row_ref_t &row, Pdb::artwork_row_t &artwork, std::int64_t rowsEnd)
{
    requireTextEndsBefore(row, 4, rowsEnd);
    return sqlText(artwork.path());
}

std::string extAnlzPath(const std::string &pioneerRoot, const std::string &analyzePath)
{
    std::string rel = analyzePath;
    size_t pos = rel.find("/PIONEER/");
    if (pos != std::string::npos) {
        rel = rel.substr(pos + std::string("/PIONEER/").size());
    }
    size_t dot = rel.rfind(".DAT");
    if (dot != std::string::npos) {
        rel = rel.substr(0, dot) + ".EXT";
    }
    return pioneerRoot + "/" + rel;
}

std::string datAnlzPath(const std::string &pioneerRoot, const std::string &analyzePath)
{
    std::string rel = analyzePath;
    size_t pos = rel.find("/PIONEER/");
    if (pos != std::string::npos) {
        rel = rel.substr(pos + std::string("/PIONEER/").size());
    }
    return pioneerRoot + "/" + rel;
}

namespace
{

// The name of the key with this id, "" for an id no row has or a row that
// does not read, as the reader gives it.
std::string keyNameOf(Pdb &pdb, uint32_t keyId)
{
    std::string name;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_KEYS) {
            continue;
        }
        const auto keysOf = [&](Pdb::page_t *page) {
            // A damaged key row is skipped, as the reader skips it (#506):
            // it costs another track's key nothing.
            forEachRowOnPage(
                *page,
                [&](Pdb::row_ref_t &row, std::int64_t rowsEnd) {
                    auto *rowKey = row.present() ? dynamic_cast<Pdb::key_row_t *>(row.body()) : nullptr;
                    if (rowKey && rowKey->id() == keyId) {
                        name = lookupTextOf(row, *rowKey, rowsEnd);
                    }
                },
                [](const std::exception &) {});
        };
        forEachDataPage(*table, keysOf, [](std::uint32_t) {});  // as a damaged row
    }
    return name;
}

}  // namespace

std::optional<TrackFiles> findTrackFiles(const std::string &pioneerRoot, uint32_t trackId, bool tempoAndKey)
{
    const std::filesystem::path pdbPath = pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb";
    std::ifstream ifs(pdbPath, std::ifstream::binary);
    if (!ifs.is_open()) {
        throw std::runtime_error("could not open " + pathToUtf8(pdbPath));
    }

    WorkCounters::instance().noteTrackDatabaseParse();
    kaitai::kstream ks(&ifs);
    Pdb pdb(false, &ks);

    std::optional<TrackFiles> result;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_TRACKS || result) {
            continue;
        }
        const auto lookOn = [&](Pdb::page_t *page) {
            if (result) {
                return;
            }
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    auto *rowTrack = dynamic_cast<Pdb::track_row_t *>(row->body());
                    if (!rowTrack || rowTrack->id() != trackId) {
                        continue;
                    }
                    std::string analyzePath = sqlText(rowTrack->analyze_path());
                    if (!analyzePath.empty()) {
                        // Undecodable bytes in the one path must not cost
                        // the other, as in the reader.
                        std::string filePath;
                        try {
                            filePath = sqlText(rowTrack->file_path());
                            if (!filePath.empty()) {
                                filePath = trackFilePathOnStick(paths::normalStickRootForCatalogPath(pioneerRoot), filePath);
                            }
                        } catch (const std::exception &) {
                            filePath.clear();
                        }
                        result = TrackFiles{std::move(analyzePath), std::move(filePath)};
                        if (tempoAndKey) {
                            try {
                                result->bpm = rowTrack->tempo() / 100.0;
                                result->key = keyNameOf(pdb, rowTrack->key_id());
                            } catch (const std::exception &) {
                                // The files were asked for first.
                            }
                        }
                    }
                    return;
                }
            }
        };
        // A track on a page that is not the table's own is not found, as
        // the list does not have it (#568).
        forEachDataPage(*table, lookOn, [](std::uint32_t) {});
    }
    return result;
}

std::set<uint32_t> trackIdsFromRekordboxCollection(const std::string &pioneerRoot)
{
    const std::filesystem::path pdbPath = pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb";
    std::ifstream ifs(pdbPath, std::ifstream::binary);
    if (!ifs.is_open()) {
        throw std::runtime_error("could not open " + pathToUtf8(pdbPath));
    }
    WorkCounters::instance().noteTrackDatabaseParse();
    kaitai::kstream ks(&ifs);
    Pdb pdb(false, &ks);
    std::set<uint32_t> ids;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
            continue;
        }
        forEachDataPage(
            *table,
            [&](Pdb::page_t *page) {
                for (const auto &group : *page->row_groups()) {
                    for (const auto &row : *group->rows()) {
                        if (!row->present()) {
                            continue;
                        }
                        // The fields after file_size: master_content_id (u4),
                        // then master_db_id as two u2, the low half first.
                        if (auto *track = dynamic_cast<Pdb::track_row_t *>(row->body());
                            track && (track->_unnamed6() != 0 || track->_unnamed7() != 0 || track->_unnamed8() != 0)) {
                            ids.insert(track->id());
                        }
                    }
                }
            },
            [](std::uint32_t) {});
    }
    return ids;
}

std::optional<std::string> findAnlzPathForTrackId(const std::string &pioneerRoot, uint32_t trackId)
{
    std::optional<TrackFiles> files = findTrackFiles(pioneerRoot, trackId);
    return files ? std::optional<std::string>(std::move(files->analysisFile)) : std::nullopt;
}

std::vector<std::string> analysisFileSetKeys(const std::string &analyzePath)
{
    std::string key = application::normalizedPathKey(analyzePath);
    // A path stored with another prefix (a drive letter, no leading slash)
    // names the same file below the stick's PIONEER folder, which is where
    // extAnlzPath() and datAnlzPath() cut it too.
    if (const std::size_t at = key.find("/pioneer/"); at != std::string::npos) {
        key = key.substr(at);
    } else if (key.rfind("pioneer/", 0) == 0) {
        key = "/" + key;
    }
    for (const std::string tail : {".dat", ".ext", ".2ex"}) {
        if (key.size() > tail.size() && key.compare(key.size() - tail.size(), tail.size(), tail) == 0) {
            const std::string stem = key.substr(0, key.size() - tail.size());
            return {stem + ".dat", stem + ".ext", stem + ".2ex"};
        }
    }
    return key.empty() ? std::vector<std::string>{} : std::vector<std::string>{key};
}

std::string trackFilePathOnStick(const std::string &stickRoot, std::string storedPath)
{
    // The stored path carries its own leading separator and stickRoot
    // usually ends in one: joined by operator/ after stripping ours, and
    // normalized so it compares equal to the Engine reader's spelling of
    // the same file: a stick at a drive root handed over as
    // "D:/" + "/PIONEER" has the parent_path() "D://", and the join kept
    // both separators -- D:\\Contents\... beside Engine's D:\Contents\...,
    // which matchTracks() compares exactly, so Sync on that stick matched
    // nothing (Windows Round 11, catalog_root_spelling_test).
    //
    // Every leading separator, not one: of "//Contents/x.mp3" one strip
    // left "/Contents/x.mp3", which operator/ takes as absolute, and on
    // Linux and macOS the stick root was gone (#89).
    storedPath.erase(0, storedPath.find_first_not_of("/\\"));
    return pathToUtf8((pathFromUtf8(stickRoot) / pathFromUtf8(storedPath)).lexically_normal().make_preferred());
}

std::vector<std::string> deletedTrackFilePaths(const std::string &pioneerRoot)
{
    const std::filesystem::path pdbPath = pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb";
    std::ifstream ifs(pdbPath, std::ifstream::binary);
    if (!ifs.is_open()) {
        throw std::runtime_error("could not open " + pathToUtf8(pdbPath));
    }
    kaitai::kstream ks(&ifs);
    Pdb pdb(false, &ks);
    // The readers' root, so a deleted row and a live one compare (#87).
    const std::string stickRoot = paths::normalStickRootForCatalogPath(pioneerRoot);

    std::set<std::string> live;
    std::set<std::string> deleted;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            const unsigned allocated = page->num_row_offsets();
            unsigned seen = 0;
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (seen++ >= allocated) {
                        return;
                    }
                    if (row->present()) {
                        auto *track = static_cast<Pdb::track_row_t *>(row->body());
                        live.insert(sqlText(track->file_path()));
                        continue;
                    }
                    // body() parses only present rows, so the dead one is
                    // read by hand from where its row offset points.
                    try {
                        auto *io = row->_io();
                        io->seek(row->row_base());
                        Pdb::track_row_t track(io, row.get(), &pdb);
                        const std::string path = sqlText(track.file_path());
                        if (!path.empty() && path.front() == '/') {
                            deleted.insert(path);
                        }
                    } catch (const std::exception &) {
                        // Reused space: not a row any more.
                    }
                }
            }
        });
    }
    std::vector<std::string> result;
    for (const std::string &path : deleted) {
        if (!live.count(path)) {
            result.push_back(trackFilePathOnStick(stickRoot, path));
        }
    }
    return result;
}

namespace
{

// Every present row of the tables `wanted` takes: visit(table, row, where the
// row begins in the file, how many bytes its page has from there on).
template<typename Wanted, typename Visit>
void forEachPresentRow(const std::string &exportPdbBytes, Wanted wanted, Visit visit)
{
    std::istringstream bytes(exportPdbBytes);
    kaitai::kstream ks(&bytes);
    Pdb pdb(false, &ks);
    const std::size_t lenPage = pdb.len_page();
    for (const auto &table : *pdb.tables()) {
        if (!wanted(table->type())) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            const std::size_t pageStart = lenPage * static_cast<std::size_t>(page->page_index());
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    const auto inPage = static_cast<std::size_t>(row->row_base());
                    if (row->present()) {
                        visit(table->type(), *row, pageStart + inPage, inPage < lenPage ? lenPage - inPage : 0);
                    }
                }
            }
        });
    }
}

// Not sqlText() alone: it says "" for a kind of text it does not know. The
// parser takes every kind but two for a short text, whose kind is odd.
std::optional<std::string> textIfReadable(Pdb::device_sql_string_t *text)
{
    auto *body = text ? text->body() : nullptr;
    const bool isShort = dynamic_cast<Pdb::device_sql_short_ascii_t *>(body) && (text->length_and_kind() & 1) != 0;
    if (isShort || dynamic_cast<Pdb::device_sql_long_ascii_t *>(body)
        || dynamic_cast<Pdb::device_sql_long_utf16le_t *>(body)) {
        return sqlText(text);
    }
    return std::nullopt;
}

}  // namespace

std::vector<ListedName> listedNames(const std::string &exportPdbBytes)
{
    const auto listOf = [](Pdb::page_type_t type) -> std::optional<ListedName::List> {
        switch (type) {
        case Pdb::PAGE_TYPE_ARTISTS:
            return ListedName::List::Artist;
        case Pdb::PAGE_TYPE_ALBUMS:
            return ListedName::List::Album;
        case Pdb::PAGE_TYPE_GENRES:
            return ListedName::List::Genre;
        case Pdb::PAGE_TYPE_LABELS:
            return ListedName::List::Label;
        case Pdb::PAGE_TYPE_PLAYLIST_TREE:
            return ListedName::List::Playlist;
        default:
            return std::nullopt;
        }
    };
    std::vector<ListedName> names;
    forEachPresentRow(
        exportPdbBytes, [&](Pdb::page_type_t type) { return listOf(type).has_value(); },
        [&](Pdb::page_type_t type, Pdb::row_ref_t &row, std::size_t, std::size_t) {
            ListedName found;
            found.list = *listOf(type);
            try {
                if (auto *artist = dynamic_cast<Pdb::artist_row_t *>(row.body())) {
                    found.name = textIfReadable(artist->name());
                } else if (auto *album = dynamic_cast<Pdb::album_row_t *>(row.body())) {
                    found.name = textIfReadable(album->name());
                } else if (auto *genre = dynamic_cast<Pdb::genre_row_t *>(row.body())) {
                    found.name = textIfReadable(genre->name());
                } else if (auto *label = dynamic_cast<Pdb::label_row_t *>(row.body())) {
                    found.name = textIfReadable(label->name());
                } else if (auto *playlist = dynamic_cast<Pdb::playlist_tree_row_t *>(row.body())) {
                    found.name = textIfReadable(playlist->name());
                }
            } catch (const std::exception &) {
                found.name.reset();
            }
            names.push_back(found);
        });
    return names;
}

std::vector<ExportRecordText> exportRecordTexts(const std::string &exportPdbBytes)
{
    constexpr std::uint16_t RowSubtype = 0x0280;
    constexpr std::size_t DayAt = 0x0c;
    constexpr std::size_t BetweenDayAndNumber = 2;
    // How long the text at `at` is with the bytes before it, nothing for a
    // kind nobody knows or one that ends past `end`.
    const auto lengthOf = [&](std::size_t at, std::size_t end) -> std::optional<std::size_t> {
        if (at >= end) {
            return std::nullopt;
        }
        const auto kind = static_cast<std::uint8_t>(exportPdbBytes[at]);
        std::size_t length = kind >> 1;
        std::size_t least = 1;
        if (kind == 0x40 || kind == 0x90) {
            least = 4;
            length = at + 3 <= end ? readU16LE(exportPdbBytes, at + 1) : 0;
        } else if ((kind & 1) == 0) {
            return std::nullopt;
        }
        if (length < least || length > end - at) {
            return std::nullopt;
        }
        return length;
    };
    std::vector<ExportRecordText> texts;
    forEachPresentRow(
        exportPdbBytes, [](Pdb::page_type_t type) { return type == Pdb::PAGE_TYPE_HISTORY; },
        [&](Pdb::page_type_t, Pdb::row_ref_t &, std::size_t rowAt, std::size_t room) {
            ExportRecordText found;
            found.rowAt = rowAt;
            const std::size_t end = std::min(rowAt + room, exportPdbBytes.size());
            if (rowAt + DayAt < end && readU16LE(exportPdbBytes, rowAt) == RowSubtype) {
                const std::size_t day = rowAt + DayAt;
                if (const auto dayLength = lengthOf(day, end)) {
                    const std::size_t number = day + *dayLength + BetweenDayAndNumber;
                    if (const auto numberLength = lengthOf(number, end)) {
                        const std::size_t third = number + *numberLength;
                        if (const auto length = lengthOf(third, end)) {
                            found.at = third;
                            found.length = *length;
                            found.empty = *length == 1;
                        }
                    }
                }
            }
            texts.push_back(found);
        });
    return texts;
}

std::vector<UsualName> usualNames(const std::string &exportPdbBytes)
{
    std::vector<UsualName> names;
    forEachPresentRow(
        exportPdbBytes,
        [](Pdb::page_type_t type) {
            return type == Pdb::PAGE_TYPE_KEYS || type == Pdb::PAGE_TYPE_COLORS
                || type == Pdb::PAGE_TYPE_HISTORY_PLAYLISTS || type == Pdb::PAGE_TYPE_ARTWORK;
        },
        [&names](Pdb::page_type_t type, Pdb::row_ref_t &row, std::size_t rowAt, std::size_t) {
            UsualName found;
            found.kind = type == Pdb::PAGE_TYPE_KEYS ? UsualName::Kind::Key
                : type == Pdb::PAGE_TYPE_COLORS      ? UsualName::Kind::Colour
                : type == Pdb::PAGE_TYPE_ARTWORK     ? UsualName::Kind::Artwork
                                                     : UsualName::Kind::History;
            found.rowAt = rowAt;
            try {
                if (auto *key = dynamic_cast<Pdb::key_row_t *>(row.body())) {
                    found.name = textIfReadable(key->name());
                } else if (auto *colour = dynamic_cast<Pdb::color_row_t *>(row.body())) {
                    found.name = textIfReadable(colour->name());
                } else if (auto *history = dynamic_cast<Pdb::history_playlist_row_t *>(row.body())) {
                    found.name = textIfReadable(history->name());
                } else if (auto *artwork = dynamic_cast<Pdb::artwork_row_t *>(row.body())) {
                    found.name = textIfReadable(artwork->path());
                }
            } catch (const std::exception &) {
                found.name.reset();
            }
            names.push_back(found);
        });
    return names;
}

std::vector<TrackText> trackTexts(const std::string &exportPdbBytes)
{
    using Row = Pdb::track_row_t;
    constexpr std::size_t PlacesAt = 0x5e;
    constexpr std::size_t HeaderSize = PlacesAt + 21 * 2;
    struct Place
    {
        int number;
        Pdb::device_sql_string_t *(Row::*text)();
    };
    static constexpr Place Places[] = {
        {2, &Row::unknown_string_2},   {3, &Row::unknown_string_3},   {4, &Row::unknown_string_4},
        {6, &Row::kuvo_public},        {7, &Row::autoload_hot_cues},  {8, &Row::unknown_string_5},
        {9, &Row::unknown_string_6},   {10, &Row::date_added},        {11, &Row::release_date},
        {13, &Row::unknown_string_7},  {TrackText::AnalysisPath, &Row::analyze_path},
        {15, &Row::analyze_date},      {18, &Row::unknown_string_8},  {TrackText::FilePath, &Row::file_path},
    };
    std::vector<TrackText> texts;
    forEachPresentRow(
        exportPdbBytes, [](Pdb::page_type_t type) { return type == Pdb::PAGE_TYPE_TRACKS; },
        [&](Pdb::page_type_t, Pdb::row_ref_t &row, std::size_t rowAt, std::size_t bytesOnPage) {
            if (bytesOnPage < HeaderSize || rowAt + HeaderSize > exportPdbBytes.size()) {
                throw std::runtime_error("a track's row runs past the end of its page");
            }
            for (const Place &place : Places) {
                // Into the row's own numbers: a place that is not used.
                if (readU16LE(exportPdbBytes, rowAt + PlacesAt + static_cast<std::size_t>(place.number) * 2) < HeaderSize) {
                    continue;
                }
                TrackText found;
                found.rowAt = rowAt;
                found.place = place.number;
                try {
                    if (auto *track = dynamic_cast<Row *>(row.body())) {
                        found.text = textIfReadable((track->*place.text)());
                    }
                } catch (const std::exception &) {
                    found.text.reset();
                }
                texts.push_back(std::move(found));
            }
        });
    return texts;
}

std::vector<TrackLibraryNumber> trackLibraryNumbers(const std::string &exportPdbBytes)
{
    constexpr std::size_t NumberAt = 0x14;
    constexpr std::size_t DatabaseAt = 0x18;
    constexpr std::size_t TrackIdAt = 0x48;
    std::vector<TrackLibraryNumber> numbers;
    forEachPresentRow(
        exportPdbBytes, [](Pdb::page_type_t type) { return type == Pdb::PAGE_TYPE_TRACKS; },
        [&](Pdb::page_type_t, Pdb::row_ref_t &, std::size_t rowAt, std::size_t bytesOnPage) {
            if (bytesOnPage < TrackIdAt + 4 || rowAt + TrackIdAt + 4 > exportPdbBytes.size()) {
                throw std::runtime_error("a track's row runs past the end of its page");
            }
            numbers.push_back({rowAt + NumberAt, readU32LE(exportPdbBytes, rowAt + NumberAt),
                               rowAt + DatabaseAt, readU32LE(exportPdbBytes, rowAt + DatabaseAt),
                               readU32LE(exportPdbBytes, rowAt + TrackIdAt)});
        });
    return numbers;
}

std::vector<std::size_t> tagDatabaseNumberPlaces(const std::string &exportExtBytes, int *unknownRows)
{
    constexpr std::uint16_t RowSubtype = 0x0700;
    constexpr std::size_t NumberAt = 0x18;
    *unknownRows = 0;
    std::vector<std::size_t> places;
    std::istringstream bytes(exportExtBytes);
    kaitai::kstream ks(&bytes);
    Pdb pdb(true, &ks);
    const std::size_t lenPage = pdb.len_page();
    for (const auto &table : *pdb.tables()) {
        if (table->type_ext() != Pdb::PAGE_TYPE_EXT_UNKNOWN_7) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    const std::size_t inPage = static_cast<std::size_t>(row->row_base());
                    const std::size_t at = lenPage * static_cast<std::size_t>(page->page_index()) + inPage;
                    if (inPage + NumberAt + 4 > lenPage || at + NumberAt + 4 > exportExtBytes.size()
                        || readU16LE(exportExtBytes, at) != RowSubtype) {
                        ++*unknownRows;
                        continue;
                    }
                    places.push_back(at + NumberAt);
                }
            }
        });
    }
    return places;
}

}  // namespace seabass::infrastructure::rekordbox
