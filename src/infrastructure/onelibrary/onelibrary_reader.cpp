// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/paths/track_path_hook.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/sqlite_pending_journal.hpp"

namespace seabass::infrastructure::onelibrary
{

namespace fs = std::filesystem;
using domain::CuePoint;
using domain::PlaylistMembership;
using domain::Track;

namespace
{

struct PlaylistInfo
{
    std::string name;
    int64_t parentId = 0;
};

// Mirrors KaitaiRekordboxReader's playlistTitles() exactly -- same "walk
// parent links up to the root, guard against a cyclic chain" shape, just
// against exportLibrary.db's own playlist/playlist_id_parent columns
// instead of export.pdb's PLAYLIST_TREE. Top level first.
std::vector<std::string> playlistTitles(int64_t id, const std::unordered_map<int64_t, PlaylistInfo> &tree)
{
    std::vector<std::string> parts;
    int64_t current = id;
    for (int guard = 0; current != 0 && guard < 64; ++guard) {
        auto it = tree.find(current);
        if (it == tree.end()) {
            break;
        }
        parts.push_back(it->second.name);
        current = it->second.parentId;
    }
    std::reverse(parts.begin(), parts.end());
    return parts;
}

// The titles joined with "/", for display ("Techno/Peak Time").
std::string joinedTitles(const std::vector<std::string> &titles)
{
    std::string path;
    for (const auto &title : titles) {
        if (!path.empty()) {
            path += "/";
        }
        path += title;
    }
    return path;
}

// Every content row's playlist memberships by content_id. The playlist
// tree is built once up front -- same shape as every other reader in this
// codebase (id -> {name, parent}, then a second pass resolves each
// track's memberships to full paths, the position from playlist_content's
// own sequenceNo). `checkCancel` runs per membership row.
std::unordered_map<int64_t, std::vector<PlaylistMembership>> playlistMembershipsIn(
    SqlCipherDb &db, const std::function<void()> &checkCancel)
{
    std::unordered_map<int64_t, PlaylistInfo> playlistTree;
    {
        SqlCipherStatement stmt(db, "SELECT playlist_id, name, playlist_id_parent FROM playlist");
        while (stmt.step()) {
            playlistTree[stmt.columnInt64(0)] = PlaylistInfo{stmt.columnText(1), stmt.columnInt64(2)};
        }
    }
    std::unordered_map<int64_t, std::vector<PlaylistMembership>> playlistsByContentId;
    SqlCipherStatement stmt(db, "SELECT content_id, playlist_id, sequenceNo FROM playlist_content");
    while (stmt.step()) {
        checkCancel();
        int64_t contentId = stmt.columnInt64(0);
        std::vector<std::string> titles = playlistTitles(stmt.columnInt64(1), playlistTree);
        std::string path = joinedTitles(titles);
        if (path.empty()) {
            continue;
        }
        playlistsByContentId[contentId].push_back(
            PlaylistMembership{path, static_cast<int>(stmt.columnInt64(2)), static_cast<std::uint32_t>(stmt.columnInt64(1)), std::move(titles)});
    }
    return playlistsByContentId;
}

// The My Tags (#369), by content_id. A database without the two tables
// carries none; one that has them and does not give them up has every
// track's tags unread, and the rest of the library reads on.
domain::MyTagCatalog myTagsIn(SqlCipherDb &db, const std::unordered_set<int64_t> &contentIds)
{
    const auto isId = [](int64_t id) { return id > 0 && id <= std::numeric_limits<std::uint32_t>::max(); };
    try {
        int64_t tables = 0;
        {
            SqlCipherStatement count(db, "SELECT count(*) FROM sqlite_master WHERE type='table' "
                                         "AND name IN ('myTag', 'myTag_content')");
            if (count.step()) {
                tables = count.columnInt64(0);
            }
        }
        if (tables == 0) {
            return {};
        }
        std::vector<domain::MyTagCatalog::Row> rows;
        std::size_t rowsLost = 0;
        {
            // A category is a row in no other: attribute 1 and parent 0 in
            // every database seen.
            SqlCipherStatement tag(db, "SELECT myTag_id, sequenceNo, name, myTag_id_parent FROM myTag");
            while (tag.step()) {
                const int64_t id = tag.columnInt64(0);
                const int64_t position = tag.columnInt64(1);
                const int64_t parent = tag.columnInt64(3);
                if (!isId(id) || (parent != 0 && !isId(parent))) {
                    ++rowsLost;
                    continue;
                }
                rows.push_back({static_cast<std::uint32_t>(id), parent == 0, static_cast<std::uint32_t>(parent),
                                position >= 0 && position <= std::numeric_limits<std::uint32_t>::max()
                                    ? static_cast<std::uint32_t>(position)
                                    : 0,
                                tag.columnText(2)});
            }
        }
        std::vector<domain::MyTagCatalog::Link> links;
        SqlCipherStatement link(db, "SELECT content_id, myTag_id FROM myTag_content");
        while (link.step()) {
            const int64_t track = link.columnInt64(0);
            const int64_t tag = link.columnInt64(1);
            // 0 is no track's and no tag's id: said, or unread, below.
            links.push_back({isId(track) ? static_cast<std::uint32_t>(track) : 0,
                             isId(tag) ? static_cast<std::uint32_t>(tag) : 0});
        }
        return domain::MyTagCatalog(rows, rowsLost, links,
                                    [&contentIds](std::uint32_t id) { return contentIds.count(id) > 0; });
    } catch (const std::exception &e) {
        return domain::MyTagCatalog::unreadable(e.what());
    }
}

}  // namespace

OneLibraryReader::OneLibraryReader(std::string pioneerRoot, ReadFor purpose)
    : m_pioneerRoot(std::move(pioneerRoot))
    , m_purpose(purpose)
{
}

std::optional<size_t> OneLibraryReader::countTracks()
{
    if (!OneLibraryCueWriter::existsFor(m_pioneerRoot)) {
        return std::nullopt;
    }
    try {
        const StickDatabaseRead read = oneLibraryDatabaseRead(m_pioneerRoot, m_purpose);
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, read.pathUtf8(), /*readOnly=*/true);
        db.exec(oneLibraryKeyPragma(read.pathUtf8()));
        SqlCipherStatement count(db, "SELECT count(*) FROM content");
        if (count.step()) {
            return static_cast<size_t>(count.columnInt64(0));
        }
    } catch (const std::exception &) {
    }
    return std::nullopt;
}

std::vector<Track> OneLibraryReader::readAll()
{
    // The catalog pass is a fraction of the analysis-file pass, so the
    // one bar a caller of readAll() sees follows the files, under the
    // label this reader always had. The catalog pass still checks the
    // cancellation token per track.
    auto tracks = readCatalog(application::NullProgressReporter::instance());
    readAnalysis(tracks, *m_progress, "Reading OneLibrary");
    return tracks;
}

std::vector<Track> OneLibraryReader::readTracks()
{
    return readCatalog(*m_progress);
}

void OneLibraryReader::fillCues(std::vector<Track> &tracks)
{
    readAnalysis(tracks, *m_progress, "Reading OneLibrary cues");
}

void OneLibraryReader::readAnalysis(std::vector<Track> &tracks, application::ProgressReporter &progress,
                                    const std::string &label)
{
    // A browsed stick backup serves its analysis files out of the
    // archive; the same resolution the DeviceLibrary reader makes.
    const auto source = rekordbox::anlzSourceForPioneerRoot(m_pioneerRoot);
    progress.start(label, tracks.size());
    size_t done = 0;
    for (auto &track : tracks) {
        if (track.format == "onelibrary" && !track.analysisFile.empty()) {
            // A track's cues are its analysis file's, never the cue table's:
            // see the class comment. A file that is not there (nothing
            // analysed the track) means no cues, which is also what a
            // player has to go on.
            try {
                auto cues = rekordbox::readAnalysisFileCues(*source, track.analysisFile, &track.cueLists,
                                                            &track.cuesDamaged, &track.datCues);
                if (track.datCues) {
                    track.datCuesFile = track.analysisFile;
                }
                if (!cues && !track.cuesDamaged) {
                    track.cueFileMissing = true;
                    // Said, not passed over: the row names a file that is
                    // not there, so no player has its cues either. A file
                    // that is there but unreadable is damage, not missing.
                    m_progress->warn("content_id=" + track.sourceId + ": analysis file " + track.analysisFile
                                     + " is not on the stick, so the track has no cues a player reads");
                }
                track.cues = cues ? std::move(*cues) : std::vector<CuePoint>{};
            } catch (const rekordbox::AnalysisFileUnreadable &e) {
                track.cues.clear();
                m_progress->warn("content_id=" + track.sourceId + ": analysis file " + track.analysisFile
                              + " unreadable, its cues were not read (" + e.what() + ")");
            }
            if (auto modified = rekordbox::analysisFileModifiedAt(m_pioneerRoot, track.analysisFile)) {
                track.metadataModifiedAt = *modified;
            }
        }
        progress.tick(++done);
        m_cancel.throwIfCancelled();
    }
    progress.finish();
}

std::vector<Track> OneLibraryReader::readCatalog(application::ProgressReporter &progress)
{
    if (!OneLibraryCueWriter::existsFor(m_pioneerRoot)) {
        throw std::runtime_error("no OneLibrary (exportLibrary.db) present for this stick");
    }
    std::string dbPath = OneLibraryCueWriter::dbPathFor(m_pioneerRoot);
    // The rekordbox reader's root, so the two spell one file alike (#87).
    const std::string stickRoot = paths::normalStickRootForCatalogPath(m_pioneerRoot);

    SqlCipherLibrary lib;
    // A stick pulled mid-save leaves OneLibrary with a pending journal,
    // which a read-only open cannot get past. Roll it back first, keeping
    // a copy on this computer; see sqlite_pending_journal.hpp (#48). One
    // still being written after the wait is left to the read-only open
    // below, which reports the lock itself.
    const auto readWith = [&lib, &dbPath](bool readOnly) {
        SqliteReadOutcome outcome;
        try {
            SqlCipherDb db(lib, dbPath, readOnly);
            // recoverPendingJournal() does the waiting here, trying again
            // every 25 ms until its own deadline: a read-only
            // connection's wait of its own would stretch each try.
            (void)lib.busyTimeout(db.handle(), 0);
            try {
                db.exec(oneLibraryKeyPragma(dbPath));
                SqlCipherStatement read(db, "SELECT count(*) FROM sqlite_master");
                read.step();
            } catch (const std::exception &e) {
                outcome.code = lib.extendedErrcode(db.handle());
                outcome.message = e.what();
            }
        } catch (const std::exception &e) {
            outcome.code = 1;  // SQLITE_ERROR: could not open
            outcome.message = e.what();
        }
        return outcome;
    };
    const PendingJournalRecovery recovery = recoverPendingJournal(
        pathFromUtf8(dbPath), paths::localRoot() / "recovered", [&readWith]() { return readWith(true); },
        [&readWith]() { return readWith(false); }, std::chrono::seconds(10));
    if (recovery.found && !recovery.recovered) {
        throw std::runtime_error("OneLibrary on this stick was left mid-save (was the stick pulled while saving?) "
                                 "and could not be put back: " + recovery.error
                                 + ". If the stick is mounted read-only, repair it in Library Health first.");
    }
    if (recovery.recovered) {
        std::cerr << "onelibrary: rolled back an unfinished save in " << dbPath << "; a copy of how it was is in "
                  << pathToUtf8(recovery.keptCopy) << "\n";
    }
    // From a copy (#110): a read-only open of the stick's own WAL-mode
    // database writes its -shm. The copy is taken after the recovery
    // above, so it holds what the stick holds now.
    const StickDatabaseRead read = oneLibraryDatabaseRead(m_pioneerRoot, m_purpose);
    SqlCipherDb db(lib, read.pathUtf8(), /*readOnly=*/true);
    db.exec(oneLibraryKeyPragma(read.pathUtf8()));

    // The memberships check the token too, once per playlist row: on a
    // library with many playlists that read is as long as the track loop,
    // and a stop must not wait it out. The playlist tree before it is one
    // small query and does not check.
    const std::unordered_map<int64_t, std::vector<PlaylistMembership>> playlistsByContentId =
        playlistMembershipsIn(db, [this] { m_cancel.throwIfCancelled(); });

    size_t total = 0;
    {
        SqlCipherStatement count(db, "SELECT count(*) FROM content");
        if (count.step()) {
            total = static_cast<size_t>(count.columnInt64(0));
        }
    }
    progress.start("Reading OneLibrary", total);

    // The album table is optional. rekordbox has shipped several
    // exportLibrary.db schema versions (see the OneLibrary issues), and
    // refusing to read a stick at all because one nice-to-have field's
    // table is absent is a bad trade: the album is one line in a details
    // panel, the catalog is the whole library. So the join is added only
    // when the table is there, and the field stays empty when it is not.
    //
    // Checked rather than caught: letting the prepare fail and retrying
    // would also swallow a genuine SQL error in the rest of the query.
    // Both halves, because they can differ: a schema was found with the
    // album table present and content.album_id absent, which passed a
    // table-only check and then failed to prepare the query.
    bool hasAlbums = false;
    bool hasAlbumArtists = false;
    bool hasGenres = false;
    bool hasAnalysisPath = false;
    bool hasRating = false;
    bool hasDjComment = false;
    {
        bool hasAlbumTable = false;
        SqlCipherStatement table(db, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='album'");
        if (table.step() && table.columnInt64(0) > 0) {
            hasAlbumTable = true;
        }
        bool hasGenreTable = false;
        SqlCipherStatement genreTable(db, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='genre'");
        if (genreTable.step() && genreTable.columnInt64(0) > 0) {
            hasGenreTable = true;
        }
        SqlCipherStatement columns(db, "PRAGMA table_info(content)");
        while (columns.step()) {
            const std::string column = columns.columnText(1);
            if (column == "album_id") {
                hasAlbums = hasAlbumTable;
            } else if (column == "genre_id") {
                hasGenres = hasGenreTable;
            } else if (column == "analysisDataFilePath") {
                hasAnalysisPath = true;
            } else if (column == "rating") {
                hasRating = true;
            } else if (column == "djComment") {
                hasDjComment = true;
            }
        }
        if (hasAlbums) {
            SqlCipherStatement albumColumns(db, "PRAGMA table_info(album)");
            while (albumColumns.step()) {
                hasAlbumArtists = hasAlbumArtists || albumColumns.columnText(1) == "artist_id";
            }
        }
    }

    std::vector<Track> tracks;
    size_t done = 0;
    // content.album_id, NOT album_id_album: the artist join uses the
    // doubled form, so this column name was worth checking against a real
    // database rather than inferring it. PRAGMA table_info(content) on a
    // real stick says album_id.
    const std::string albumColumn = hasAlbums ? "al.name" : "NULL";
    const std::string albumJoin = hasAlbums ? " LEFT JOIN album al ON al.album_id = c.album_id" : "";
    const std::string albumArtistColumn = hasAlbumArtists ? "aa.name" : "NULL";
    const std::string albumArtistJoin = hasAlbumArtists ? " LEFT JOIN artist aa ON aa.artist_id = al.artist_id" : "";
    // Every real exportLibrary.db seen has the column; a database without
    // it names no analysis files, so its tracks read with no cues.
    const std::string analysisColumn = hasAnalysisPath ? "c.analysisDataFilePath" : "NULL";
    // The rating (0 to 5 stars, the scale OneLibraryCueWriter writes) and
    // the DJ's comment (#105): what the Browse track details show and edit.
    const std::string ratingColumn = hasRating ? "c.rating" : "NULL";
    const std::string commentColumn = hasDjComment ? "c.djComment" : "NULL";
    // The genre (#368), optional like the album: a NULL or 0 genre_id and an
    // empty name read as no genre; a genre_id with no genre row reads as no
    // genre too, but unread (Track::genreUnread, column 17).
    const std::string genreColumn = hasGenres ? "g.name" : "NULL";
    const std::string genreLostColumn =
        hasGenres ? "(c.genre_id IS NOT NULL AND c.genre_id != 0 AND g.genre_id IS NULL)" : "0";
    const std::string genreJoin = hasGenres ? " LEFT JOIN genre g ON g.genre_id = c.genre_id" : "";
    SqlCipherStatement stmt(db,
                             "SELECT c.content_id, c.title, a.name, c.bpmx100, c.length, c.path, c.fileName, "
                             "c.bitrate, c.fileSize, k.name, c.djPlayCount, i.path, " + albumColumn
                                 + ", " + analysisColumn + ", " + ratingColumn + ", " + commentColumn + ", " + genreColumn + ", " + genreLostColumn + ", " + albumArtistColumn + " FROM content c "
                             "LEFT JOIN artist a ON a.artist_id = c.artist_id_artist "
                             "LEFT JOIN key k ON k.key_id = c.key_id "
                             "LEFT JOIN image i ON i.image_id = c.image_id" + albumJoin + albumArtistJoin + genreJoin);
    while (stmt.step()) {
        int64_t contentId = stmt.columnInt64(0);

        Track track;
        track.sourceId = std::to_string(contentId);
        track.format = "onelibrary";
        track.title = stmt.columnText(1);
        track.artist = stmt.columnText(2);
        // Column 12, not 11: i.path is 11. Counting the SELECT list by
        // eye put this one place early, and it read the artwork path as
        // the album -- caught by the reader test asserting the value
        // rather than merely that the query ran.
        track.album = stmt.columnText(12);
        track.albumArtist = stmt.columnText(18);
        track.bpm = static_cast<double>(stmt.columnInt64(3)) / 100.0;
        track.durationSeconds = static_cast<double>(stmt.columnInt64(4));
        std::string relPath = stmt.columnText(5);
        if (!relPath.empty()) {
            // The join is the rekordbox reader's, so a OneLibrary row and a
            // DeviceLibrary row for one file are one string
            // (catalog_root_spelling_test).
            //
            // relPath is a raw OneLibrary column, so it is exactly the
            // kind of foreign data normalizedPathKey() (path_key.cpp) is
            // documented never to trust: pathFromUtf8() decodes it as the
            // UTF-8 it is meant to be, and on Windows that decoding can
            // throw for bytes that are not valid UTF-8. One track with an
            // undecodable path must not take down the whole scan.
            try {
                if (pathUnreadableForTesting && pathUnreadableForTesting("onelibrary", track.sourceId)) {
                    throw std::runtime_error("made unreadable");
                }
                track.filePath = rekordbox::trackFilePathOnStick(stickRoot, relPath);
            } catch (const std::exception &e) {
                track.pathUnread = true;
                m_progress->warn("content_id=" + track.sourceId + ": file path unreadable (" + e.what() + ")");
            }
        }
        track.filename = stmt.columnText(6);
        track.bitrate = static_cast<int>(stmt.columnInt64(7));
        track.fileSizeBytes = static_cast<std::uint64_t>(stmt.columnInt64(8));
        track.key = stmt.columnText(9);
        if (!stmt.columnIsNull(10)) {
            track.playCount = static_cast<int>(stmt.columnInt64(10));
        }
        // 0 or NULL is "no stars", as the other readers read theirs: no
        // catalog tells unrated from zero stars (see Track::rating).
        if (!stmt.columnIsNull(14) && stmt.columnInt64(14) > 0 && stmt.columnInt64(14) <= 5) {
            track.rating = static_cast<int>(stmt.columnInt64(14));
        }
        track.comment = stmt.columnText(15);
        track.genre = stmt.columnText(16);
        track.genreUnread = stmt.columnInt64(17) != 0;
        std::string imageRelPath = stmt.columnText(11);
        if (!imageRelPath.empty()) {
            // Same stick-root-relative convention as content.path (e.g.
            // "/PIONEER/Artwork/00001/b1.jpg") -- confirmed against real
            // hardware-written data, and unlike Engine's own art (see
            // libdjinterop_engine_reader.cpp's much longer version of this
            // same fix), no URI-unwrapping needed here at all.
            // filePath's join, so the two are spelled alike however the
            // stick root was: a join of its own kept a "." or a doubled
            // separator from the root (#88), and before that mixed
            // separators on Windows.
            //
            // Same undecodable-bytes risk as filePath above, and the same
            // fix: one bad artwork path must not lose the whole track.
            //
            // Not checked for existence, as in the Engine reader: whether
            // the file is still there is for the consumer that draws or
            // audits it to find out, not a stat per track in every read.
            try {
                track.artworkPath = rekordbox::trackFilePathOnStick(stickRoot, imageRelPath);
            } catch (const std::exception &e) {
                m_progress->warn("content_id=" + track.sourceId + ": artwork path unreadable (" + e.what() + ")");
            }
        }

        // Column 13. Where the track's cues are: see readAnalysis().
        track.analysisFile = stmt.columnText(13);
        auto playlistsIt = playlistsByContentId.find(contentId);
        if (playlistsIt != playlistsByContentId.end()) {
            track.playlists = playlistsIt->second;
        }

        tracks.push_back(std::move(track));
        progress.tick(++done);
        m_cancel.throwIfCancelled();
    }
    progress.finish();

    std::unordered_set<int64_t> contentIds;
    for (const Track &track : tracks) {
        contentIds.insert(std::stoll(track.sourceId));
    }
    const domain::MyTagCatalog myTags = myTagsIn(db, contentIds);
    for (const std::string &note : myTags.notes()) {
        m_progress->warn("exportLibrary.db: " + note);
    }
    for (Track &track : tracks) {
        track.myTags = myTags.of(static_cast<std::uint32_t>(std::stoll(track.sourceId)));
    }
    return tracks;
}

std::unordered_map<int64_t, std::vector<domain::PlaylistMembership>> oneLibraryPlaylistMemberships(
    const std::string &pioneerRoot)
{
    // No rollback of a save a pulled stick left, unlike readCatalog(): this
    // runs only right after Seabass's own save of this stick finished, and
    // a stick pulled meanwhile has every catalog on it invalidated
    // (LibraryCatalogCache::invalidateEveryCatalogOn()), not refreshed.
    // From a copy (#110), as readCatalog() reads: a read-only open of the
    // stick's own WAL-mode database writes its -shm.
    const StickDatabaseRead read = oneLibraryDatabaseRead(pioneerRoot);
    SqlCipherLibrary lib;
    SqlCipherDb db(lib, read.pathUtf8(), /*readOnly=*/true);
    db.exec(oneLibraryKeyPragma(read.pathUtf8()));
    return playlistMembershipsIn(db, [] {});
}

std::optional<rekordbox::TrackFiles> oneLibraryTrackFiles(const std::string &pioneerRoot, int64_t contentId)
{
    // As the memberships above: after Seabass's own save, from a copy.
    const StickDatabaseRead read = oneLibraryDatabaseRead(pioneerRoot);
    SqlCipherLibrary lib;
    SqlCipherDb db(lib, read.pathUtf8(), /*readOnly=*/true);
    db.exec(oneLibraryKeyPragma(read.pathUtf8()));
    SqlCipherStatement stmt(db, "SELECT c.analysisDataFilePath, c.path, c.bpmx100, k.name FROM content c "
                                "LEFT JOIN key k ON k.key_id = c.key_id WHERE c.content_id = ?");
    stmt.bindInt64(1, contentId);
    if (!stmt.step()) {
        return std::nullopt;
    }
    rekordbox::TrackFiles files{stmt.columnText(0), stmt.columnText(1),
                                static_cast<double>(stmt.columnInt64(2)) / 100.0, stmt.columnText(3)};
    if (files.analysisFile.empty()) {
        return std::nullopt;
    }
    if (!files.filePath.empty()) {
        files.filePath = rekordbox::trackFilePathOnStick(paths::normalStickRootForCatalogPath(pioneerRoot), files.filePath);
    }
    return files;
}

}  // namespace seabass::infrastructure::onelibrary
