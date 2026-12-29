// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/engine/libdjinterop_engine_anonymizer.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/engine/engine_sqlite.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include "infrastructure/anonymization_export_layout.hpp"
#include "infrastructure/anonymization_text_columns.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/long_paths.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <memory>

#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "infrastructure/anonymization_placeholder.hpp"

namespace seabass::infrastructure::engine
{

namespace
{

// libdjinterop derives track::filename() from the relative path, so it
// never writes the Track.filename column and set_relative_path() leaves
// it holding the original real filename. Nothing in this app reads that
// column -- but Engine DJ does, and so does anyone who opens the file, so
// an export that left it alone was still shipping every real filename.
//
// Done in SQL, after libdjinterop has closed its own connection, because
// there is no setter to do it through.
// Empties the waveform blob and reclaims what that frees.
//
// PerformanceData holds the cues (quickCues, loops) and the waveform
// (overviewWaveFormData) in the same row, so this clears one column
// rather than dropping the table. Vacuuming afterwards is the point of
// doing it at all: without it SQLite keeps the pages as free space and
// the file does not shrink, which is the whole reason this exists.
int emptyEngineWaveformColumn(const std::string &dbPath)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbPath.c_str(), &db) != SQLITE_OK) {
        sqlite3_close(db);
        return 0;
    }
    int changed = 0;
    char *error = nullptr;
    if (sqlite3_exec(db, "UPDATE PerformanceData SET overviewWaveFormData = NULL "
                         "WHERE overviewWaveFormData IS NOT NULL;",
                     nullptr, nullptr, &error)
        == SQLITE_OK) {
        changed = sqlite3_changes(db);
    }
    sqlite3_free(error);
    error = nullptr;
    sqlite3_exec(db, "VACUUM;", nullptr, nullptr, &error);
    sqlite3_free(error);
    sqlite3_close(db);
    return changed;
}


int scrubFilenameColumn(const std::string &destinationRoot)
{
    const std::string dbPath = pathToUtf8(pathFromUtf8(destinationRoot) / "Database2" / "m.db");
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbPath.c_str(), &db) != SQLITE_OK) {
        sqlite3_close(db);
        return 0;
    }
    // The scrubbed path is "Contents/<hash>.<ext>", so the filename is
    // everything after the last separator. rtrim(path, <path without
    // slashes>) leaves just the leading "Contents/", which replace() then
    // strips -- one statement, and correct for a path with no separator.
    const char *sql =
        "UPDATE Track SET filename = "
        "  CASE WHEN instr(path, '/') > 0 "
        "       THEN replace(path, rtrim(path, replace(path, '/', '')), '') "
        "       ELSE path END "
        "WHERE path IS NOT NULL;";
    char *error = nullptr;
    int changed = 0;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &error) == SQLITE_OK) {
        changed = sqlite3_changes(db);
    }
    sqlite3_free(error);
    sqlite3_close(db);
    return changed;
}


// Replaces the service's id in every streaming track's link with the
// row's own id: "streaming://TIDAL/Track/123456789" names one recording
// on the service as surely as a title does, and the title is already
// gone. The service and the shape stay, so the row still reads as a
// streaming track. Same rtrim() idiom as scrubFilenameColumn(): it
// strips the last path component. Returns how many rows changed, or -1.
//
// OfflineStreamingMetadata (schema 3.0.3, Engine DJ 5.4 on) goes whole:
// each row is a track saved for offline play, with the service's product
// id and a licence token for it.
int scrubStreamingLinks(const std::string &destinationRoot)
{
    const std::string dbPath = pathToUtf8(pathFromUtf8(destinationRoot) / "Database2" / "m.db");
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbPath.c_str(), &db) != SQLITE_OK) {
        sqlite3_close(db);
        return -1;
    }
    try {
        if (!hasColumn(db, "Track", "uri")) {
            sqlite3_close(db);
            return 0;
        }
    } catch (const std::exception &) {
        sqlite3_close(db);
        return -1;
    }
    const char *sql =
        "UPDATE Track SET uri = rtrim(uri, replace(uri, '/', '')) || id "
        "WHERE uri LIKE 'streaming://%/%' AND uri <> rtrim(uri, replace(uri, '/', '')) || id;";
    char *error = nullptr;
    int changed = -1;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &error) == SQLITE_OK) {
        changed = sqlite3_changes(db);
    }
    sqlite3_free(error);
    error = nullptr;
    try {
        if (changed >= 0 && hasColumn(db, "OfflineStreamingMetadata", "trackId")) {
            if (sqlite3_exec(db, "DELETE FROM OfflineStreamingMetadata;", nullptr, nullptr, &error) == SQLITE_OK) {
                changed += sqlite3_changes(db);
            } else {
                changed = -1;
            }
        }
    } catch (const std::exception &) {
        changed = -1;
    }
    sqlite3_free(error);
    sqlite3_close(db);
    return changed;
}

// The label every rewritten link names instead of the stick's own.
constexpr const char *ArtworkLinkStickLabel = "STICK";

// Rewrites every cover link in AlbumArt.hash so it names nothing real.
//
// Engine's rekordbox import keeps no image and no digest for these rows,
// only "image://fileart//<path>": a player writes the stick as it mounts
// it, "/media/<label>/PIONEER/Artwork/00002/a27_m.jpg", and a computer
// writes wherever it saw the stick or the music, which can be a home
// directory with the user's name and their artist and album folders in
// it. The rest of the export never carried the label or such a path, and
// the hash column did, in every link.
//
// What stays is what makes it a link: the part from PIONEER/ on is
// rekordbox's own numbering and is kept behind a placeholder label, so the
// row still reads as a player's link to an artwork file. Any other path
// becomes a placeholder file name. Rows are rewritten as blobs, the way
// Engine stores them. Returns how many rows changed, or -1 when that
// could not be done and the export still holds the paths.
int scrubArtworkLinks(const std::string &destinationRoot)
{
    const std::string dbPath = pathToUtf8(pathFromUtf8(destinationRoot) / "Database2" / "m.db");
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbPath.c_str(), &db) != SQLITE_OK) {
        sqlite3_close(db);
        return -1;
    }
    try {
        if (!hasColumn(db, "AlbumArt", "hash")) {
            sqlite3_close(db);
            return 0;
        }
    } catch (const std::exception &) {
        sqlite3_close(db);
        return -1;
    }
    const std::string prefix = "image://fileart//";
    std::vector<std::pair<sqlite3_int64, std::string>> rewrites;
    sqlite3_stmt *select = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id, CAST(hash AS BLOB) FROM AlbumArt WHERE hash IS NOT NULL;", -1, &select,
                           nullptr)
        != SQLITE_OK) {
        sqlite3_close(db);
        return -1;
    }
    int stepped = SQLITE_ROW;
    while ((stepped = sqlite3_step(select)) == SQLITE_ROW) {
        const auto *bytes = static_cast<const char *>(sqlite3_column_blob(select, 1));
        const std::string hash(bytes ? bytes : "", static_cast<std::size_t>(sqlite3_column_bytes(select, 1)));
        if (hash.compare(0, prefix.size(), prefix) != 0) {
            continue;
        }
        const std::string path = hash.substr(prefix.size());
        const std::size_t pioneer = path.find("/PIONEER/");
        std::string replacement;
        if (pioneer != std::string::npos) {
            replacement = prefix + "media/" + ArtworkLinkStickLabel + path.substr(pioneer);
        } else {
            const std::size_t slash = path.find_last_of("/\\");
            replacement = prefix + "Contents/"
                + anonymizationFilenamePlaceholder(slash == std::string::npos ? path : path.substr(slash + 1));
        }
        if (replacement != hash) {
            rewrites.emplace_back(sqlite3_column_int64(select, 0), replacement);
        }
    }
    sqlite3_finalize(select);
    if (stepped != SQLITE_DONE) {
        sqlite3_close(db);
        return -1;
    }
    // Overwritten as they are replaced, like the covers, and the file is
    // compacted after this anyway.
    bool ok = sqlite3_exec(db, "PRAGMA secure_delete = ON; BEGIN;", nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_stmt *update = nullptr;
    ok = ok && sqlite3_prepare_v2(db, "UPDATE AlbumArt SET hash = ? WHERE id = ?;", -1, &update, nullptr) == SQLITE_OK;
    for (const auto &[id, replacement] : rewrites) {
        if (!ok) {
            break;
        }
        sqlite3_bind_blob(update, 1, replacement.data(), static_cast<int>(replacement.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(update, 2, id);
        ok = sqlite3_step(update) == SQLITE_DONE;
        sqlite3_reset(update);
    }
    sqlite3_finalize(update);
    ok = ok && sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK;
    if (!ok) {
        sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
    sqlite3_close(db);
    return ok ? static_cast<int>(rewrites.size()) : -1;
}

using DatabaseHandle = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;

DatabaseHandle openEngineDatabase(const std::string &engineLibraryPath)
{
    sqlite3 *db = nullptr;
    const int opened =
        sqlite3_open_v2(pathToUtf8(pathFromUtf8(engineLibraryPath) / "Database2" / "m.db").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
    DatabaseHandle handle(db, &sqlite3_close);
    if (opened != SQLITE_OK) {
        throw std::runtime_error(db != nullptr ? sqlite3_errmsg(db) : "out of memory");
    }
    return handle;
}

LibraryDatabaseAccess accessTo(sqlite3 *db)
{
    LibraryDatabaseAccess access;
    access.rows = [db](const std::string &sql, int columns) {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        std::vector<std::vector<std::string>> rows;
        int stepped = SQLITE_ROW;
        while ((stepped = sqlite3_step(stmt)) == SQLITE_ROW) {
            std::vector<std::string> row;
            for (int i = 0; i < columns; ++i) {
                const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(stmt, i));
                row.emplace_back(text != nullptr ? text : "");
            }
            rows.push_back(std::move(row));
        }
        const std::string why = sqlite3_errmsg(db);
        sqlite3_finalize(stmt);
        if (stepped != SQLITE_DONE) {
            throw std::runtime_error(why);
        }
        return rows;
    };
    access.run = [db](const std::string &sql) {
        if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
    };
    return access;
}

// The names of the folders in Database2/OverviewData. None when it is not
// there.
std::vector<std::string> overviewFolders(const std::filesystem::path &overviewData)
{
    std::vector<std::string> names;
    std::error_code ec;
    std::filesystem::directory_iterator entry(overviewData, ec);
    if (ec == std::errc::no_such_file_or_directory) {
        return names;
    }
    for (const std::filesystem::directory_iterator end; !ec && entry != end; entry.increment(ec)) {
        names.push_back(pathToUtf8(entry->path().filename()));
    }
    if (ec) {
        throw std::runtime_error("OverviewData could not be listed: " + ec.message());
    }
    std::sort(names.begin(), names.end());
    return names;
}

// The overview files sit in a folder named after the library's id, or after
// that of the library their tracks came from, so the folders go with the ids.
void renameOverviewFolders(const std::string &engineLibraryPath, std::vector<std::string> ids)
{
    const std::filesystem::path overviewData = pathFromUtf8(engineLibraryPath) / "Database2" / "OverviewData";
    for (const std::string &name : overviewFolders(overviewData)) {
        auto id = std::find(ids.begin(), ids.end(), name);
        if (id == ids.end()) {
            if (!isRealLibraryId(name)) {
                continue;
            }
            // Of a library no track names any more.
            id = ids.insert(ids.end(), name);
        }
        const std::string neutral = neutralLibraryId(static_cast<std::size_t>(id - ids.begin()));
        if (neutral == name) {
            continue;
        }
        std::error_code ec;
        std::filesystem::rename(overviewData / pathFromUtf8(name), overviewData / pathFromUtf8(neutral), ec);
        if (ec) {
            throw std::runtime_error("a folder in OverviewData could not be renamed: " + ec.message());
        }
    }
}

// Everything no step above knows: see anonymization_text_columns.hpp.
// Returns why the export must not be shared, empty when all of it is out.
std::string takeOutOtherTexts(const std::string &engineLibraryPath)
{
    try {
        std::vector<std::string> ids;
        {
            const DatabaseHandle db = openEngineDatabase(engineLibraryPath);
            const LibraryDatabaseAccess access = accessTo(db.get());
            access.run("PRAGMA secure_delete = ON");
            access.run("BEGIN");
            // What is left of tracks that are gone: no track leads to these
            // rows, so nothing above replaced the names of their cues.
            if (!access.rows("SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'PerformanceData'", 1).empty()) {
                access.run("DELETE FROM PerformanceData WHERE trackId NOT IN (SELECT id FROM Track)");
            }
            clearOtherTexts(LibraryDatabase::Engine, access);
            ids = replaceLibraryIds(access);
            access.run("COMMIT");
        }
        renameOverviewFolders(engineLibraryPath, std::move(ids));
    } catch (const std::exception &e) {
        return "some texts in the Engine database are not known to be harmless and could not be taken out: "
            + std::string(e.what()) + ". This export must not be shared. Please report this.";
    }
    return {};
}

}  // namespace

std::vector<std::string> engineColumnsWithOtherTexts(const std::string &engineLibraryPath)
{
    const DatabaseHandle db = openEngineDatabase(engineLibraryPath);
    std::vector<std::string> found = columnsWithOtherTexts(LibraryDatabase::Engine, accessTo(db.get()));
    const auto folders = overviewFolders(pathFromUtf8(engineLibraryPath) / "Database2" / "OverviewData");
    if (std::any_of(folders.begin(), folders.end(), isRealLibraryId)) {
        found.push_back("OverviewData");
    }
    return found;
}

// Compacts the database so that no value any earlier step overwrote is
// still legible in the file.
//
// SQLite overwrites a row by writing the new cell and leaving the old
// bytes where they were, in a freeblock or on a page the freelist has
// released. Every scrub in this file works by UPDATE, so until the file
// is rebuilt every original title, artist, album and filename is still
// sitting in it -- invisible to any reader, perfectly visible to strings.
//
// This has to run after the LAST writer. It used to happen inside
// emptyEngineWaveformColumn(), which runs before libdjinterop's own
// updates and before scrubFilenameColumn(), so the file was compacted and
// then refilled with the very values the compaction was meant to remove.
// A regenerated export still carried 317 real strings, and the reader
// checks could not see any of them because the live rows were correct.
bool compactDatabase(const std::string &dbPath)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbPath.c_str(), &db) != SQLITE_OK) {
        sqlite3_close(db);
        return false;
    }
    char *error = nullptr;
    const bool compacted = sqlite3_exec(db, "VACUUM;", nullptr, nullptr, &error) == SQLITE_OK;
    sqlite3_free(error);
    sqlite3_close(db);
    return compacted;
}

// Drops the cover images an older library keeps in AlbumArt.albumArt. A
// cover is as identifying as a title, and the export already leaves out
// the Artwork/ directory that newer libraries keep theirs in. The rows
// stay, so every track still points where it did.
// Returns how many rows lost their image, or -1 when that could not be
// done and the export still holds them.
int stripAlbumArtImages(const std::string &destinationRoot)
{
    const std::string dbPath = pathToUtf8(pathFromUtf8(destinationRoot) / "Database2" / "m.db");
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbPath.c_str(), &db) != SQLITE_OK) {
        sqlite3_close(db);
        return -1;
    }
    // A schema without the image column keeps no images in the database.
    try {
        if (!hasColumn(db, "AlbumArt", "albumArt")) {
            sqlite3_close(db);
            return 0;
        }
    } catch (const std::exception &) {
        sqlite3_close(db);
        return -1;
    }
    // The pages the images sat on are overwritten as they are freed, so
    // they are gone from the file even before it is compacted.
    if (sqlite3_exec(db, "PRAGMA secure_delete = ON;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return -1;
    }
    char *error = nullptr;
    int changed = -1;
    // The hash goes with the image: a text hash names the image in its own
    // row, and without it the row reads as Engine's empty "no cover" row
    // rather than a cover the export lost.
    // Only rows that hold bytes: an empty value beside a file hash keeps
    // that hash, which names a file and no image of its own.
    const std::string sql = "UPDATE AlbumArt SET albumArt = NULL, hash = '' WHERE " + byteLengthSql("albumArt") + " > 0;";
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error)
        == SQLITE_OK) {
        changed = sqlite3_changes(db);
    }
    sqlite3_free(error);
    sqlite3_close(db);
    return changed;
}

namespace fs = std::filesystem;

namespace
{

std::string placeholder(const std::string &kind, size_t index)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%03zu", index);
    return kind + " " + buf;
}

// Renames every playlist/folder in the tree rooted at `pl`, depth-first.
int renamePlaylistTree(djinterop::playlist pl, size_t &nextIndex)
{
    pl.set_name(placeholder("Playlist", nextIndex++));
    int renamed = 1;
    for (auto &child : pl.children()) {
        renamed += renamePlaylistTree(child, nextIndex);
    }
    return renamed;
}

// The leading "../" (or "..\\") segments of a relative path, and nothing
// else. Engine writes a track's path relative to the Engine Library
// directory, so the hops are what make it resolve to the stick root; see
// where this is used.
std::string parentHops(const std::string &relativePath)
{
    std::string hops;
    std::size_t at = 0;
    while (relativePath.compare(at, 3, "../") == 0 || relativePath.compare(at, 3, "..\\") == 0) {
        hops += "../";
        at += 3;
    }
    return hops;
}

void copyTreeIfPresent(const fs::path &from, const fs::path &to)
{
    std::error_code ec;
    if (!fs::exists(from, ec)) {
        return;
    }
    fs::copy(from, to, fs::copy_options::recursive, ec);
    if (ec) {
        throw std::runtime_error("failed to copy " + pathToUtf8(from) + " to " + pathToUtf8(to) + ": " + ec.message());
    }
}

}  // namespace

EngineAnonymizationResult anonymizeEngineLibrary(const std::string &sourceRoot, const std::string &destinationRoot,
                                                  bool slimForTesting, bool keepWaveforms,
                                                  application::ProgressReporter &reporter)
{
    EngineAnonymizationResult result;

    std::error_code ec;
    const fs::path destination = pathFromUtf8(destinationRoot);
    if (fs::exists(destination, ec) && !fs::is_empty(destination, ec)) {
        result.errorMessage = destinationRoot + " already exists and isn't empty: refusing to write into it";
        return result;
    }
    fs::create_directories(destination, ec);

    try {
        copyTreeIfPresent(pathFromUtf8(sourceRoot) / "Database2", destination / "Database2");
        // That copy takes the whole Database2 directory, which holds more
        // than the catalog. Only m.db is scrubbed below; everything else
        // at that level went out untouched, and hm.db is the play history
        // -- real titles, artists, albums and paths, plus which set each
        // track was played in.
        //
        // Allowlisted rather than removed by name, for the same reason
        // the rekordbox side is: a future Engine version adding a file
        // must not be able to ship it unexamined. Of the folders only
        // OverviewData is kept: it holds the low-resolution waveform
        // previews, which are derived numbers with no text in them.
        {
            const fs::path databaseDir = destination / "Database2";
            std::vector<fs::path> unknown;
            // The listing's own error used to go into an error_code
            // nothing read, and a directory_iterator that cannot open
            // returns end(): the loop ran zero times, `unknown` stayed
            // empty, and the run reported it had dropped everything it
            // needed to having examined no file at all. What stays
            // behind in that case is hm.db, the play history, with real
            // titles, artists, albums, paths and which set each track
            // was played in.
            std::error_code listEc;
            fs::directory_iterator entry(databaseDir, listEc);
            if (listEc) {
                result.errorMessage = "could not list " + pathToUtf8(databaseDir) + ": " + listEc.message()
                    + ", so the files that have no anonymizer could not be found, let alone dropped";
                return result;
            }
            for (const fs::directory_iterator end; entry != end;) {
                std::error_code kindEc;
                const bool isFile = entry->is_regular_file(kindEc);
                if (kindEc) {
                    result.errorMessage = "could not tell what " + pathInReport(pathToUtf8(entry->path().filename()))
                        + " in Database2 is: " + kindEc.message();
                    return result;
                }
                const std::string name = pathToUtf8(entry->path().filename());
                if (isFile ? !isKeptEngineDatabaseFile(name) : name != "OverviewData") {
                    unknown.push_back(entry->path());
                }
                entry.increment(listEc);
                if (listEc) {
                    result.errorMessage = "stopped listing " + pathToUtf8(databaseDir) + ": " + listEc.message()
                        + ", so the rest of it was never examined";
                    return result;
                }
            }
            for (const auto &path : unknown) {
                // Counted as dropped only once it is actually gone. hm.db
                // is in here -- the play history, with real titles,
                // artists and paths -- so a file this loop reports as
                // removed while it is still in Database2 ships the exact
                // content the anonymizer exists to keep out.
                std::string failure;
                std::error_code folderEc;
                bool gone = false;
                if (fs::is_directory(path, folderEc)) {
                    const auto removal = infrastructure::removeTree(path);
                    gone = removal.ok();
                    failure = removal.error.message();
                } else {
                    gone = infrastructure::removeEntry(path, failure);
                }
                if (gone) {
                    result.removedUnanonymizableFiles.push_back(pathToUtf8(path.filename()));
                } else {
                    std::error_code kindEc;
                    result.unremovedUnanonymizableFiles.push_back(
                        pathInReport(pathToUtf8(path.filename()), fs::is_directory(path, kindEc)) + ": " + failure);
                }
            }
        }

        // Asked to keep the waveforms, slim mode leaves this column and
        // the .rgb previews alone: they are what an analysis fixture is
        // for, and neither holds any text.
        if (slimForTesting && !keepWaveforms) {
            // The waveform, and only the waveform. Engine keeps its cues
            // in PerformanceData.quickCues and .loops, in the same table
            // and right beside this column, so the two have to be told
            // apart rather than the table dropped: on a real export the
            // waveform is 0.89 MB against 0.32 MB for every cue and loop
            // in the library.
            //
            // OverviewData is the same data again as .rgb files, 2.8 MB
            // of it, and nothing but a picture.
            std::error_code slimEc;
            fs::remove_all(destination / "Database2" / "OverviewData", slimEc);
            result.waveformRowsEmptied = emptyEngineWaveformColumn(pathToUtf8(destination / "Database2" / "m.db"));
        }

        if (!djinterop::engine::database_exists(destinationRoot)) {
            result.errorMessage = "no Engine Library found at " + sourceRoot;
            return result;
        }
        auto db = djinterop::engine::load_database(destinationRoot);

        std::vector<djinterop::track> allTracks = db.tracks();
        reporter.start("Anonymizing Engine library", allTracks.size());

        // Unlike rekordbox's normalized artist table, Engine stores
        // artist as a plain string per track -- map each distinct real
        // artist name to one placeholder (rather than one placeholder
        // per track) so tracks that really do share an artist still
        // group together after anonymization, matching real-world
        // "browse by artist" structure.
        std::unordered_map<std::string, std::string> artistPlaceholderByRealName;
        size_t nextArtistIndex = 0;
        size_t nextCueLabelIndex = 0;

        // Rows whose cue blobs are damaged (EngineBlobGuard): their labels
        // cannot be read safely, so such a row is refused like one
        // libdjinterop cannot decode, before anything of it is touched.
        // Unchecked when the check cannot run, as before it existed.
        std::unordered_map<std::int64_t, EngineBlobs> damagedRows;
        {
            std::string error;
            if (auto rows = EngineBlobGuard(destinationRoot).damagedRows(&error)) {
                damagedRows = std::move(*rows);
            }
        }

        size_t trackIndex = 0;
        for (auto &t : allTracks) {
          // Per track, not per run. libdjinterop throws on performance
          // data it cannot decode (real libraries have plenty), and a
          // single top-level catch meant the first such track aborted the
          // loop and left every track after it holding its real metadata
          // in an export that still got written and zipped. Refusing one
          // track has to cost one track.
          try {
            if (const auto damaged = damagedRows.find(t.id()); damaged != damagedRows.end()
                && (damaged->second & (engine_blobs_for::quickCues | engine_blobs_for::loops)) != 0) {
                throw std::runtime_error("track id=" + std::to_string(t.id()) + ": damaged "
                                         + engineBlobNames(damaged->second
                                                           & (engine_blobs_for::quickCues | engine_blobs_for::loops))
                                         + " blob");
            }
            std::string realArtist = t.artist().value_or("");
            auto artistIt = artistPlaceholderByRealName.find(realArtist);
            if (artistIt == artistPlaceholderByRealName.end()) {
                artistIt = artistPlaceholderByRealName
                               .emplace(realArtist, placeholder("Artist", nextArtistIndex++))
                               .first;
            }

            // Filename keyed off the real filename via
            // anonymizationFilenamePlaceholder() (not a per-run
            // sequential index) so the same real track gets the same
            // obfuscated filename here and in the independently-run
            // rekordbox anonymizer -- see that function's own comment
            // for why that's what domain::TrackMatcher's cross-catalog
            // sync matching actually needs to keep working against
            // anonymized data.
            std::string realFilename = t.filename();
            std::string obfuscatedFilename = anonymizationFilenamePlaceholder(realFilename);
            t.set_title(anonymizationPlaceholder("Track", realFilename));
            t.set_artist(artistIt->second);
            t.set_comment(anonymizationPlaceholder("Comment", realFilename));
            // The leading "../" hops are kept; everything after them is
            // replaced. Engine stores a track's path relative to the
            // Engine Library directory, so on a real stick it reads
            // "../Contents/<artist>/<album>/<file>.mp3" -- out of Engine
            // Library, then down into the stick's own Contents, the same
            // directory rekordbox's catalog names. Writing a bare
            // "Contents/..." here dropped those hops and pointed the
            // export's Engine catalog at a Contents INSIDE the Engine
            // tree, so the two catalogs of one stick came out describing
            // two disjoint sets of files (seabass#13): 1161 shared
            // filenames, zero shared paths, and cross-format collapse
            // impossible to exercise on anonymized data.
            //
            // The directory names between the hops and the file are real
            // -- artist and album folders -- so they go, as before. What
            // survives is only the shape that says where the audio lives
            // relative to the catalog.
            t.set_relative_path(parentHops(t.relative_path()) + "Contents/" + obfuscatedFilename);
            // Album, genre and record label are free text a person or a
            // tagging tool typed, exactly as identifying as the title, and
            // they were never scrubbed at all. Only set them when the real
            // track had one, so "no album" stays "no album" and the shape
            // of the library survives.
            if (t.album()) {
                t.set_album(anonymizationPlaceholder("Album", realFilename));
            }
            if (t.genre()) {
                t.set_genre(anonymizationPlaceholder("Genre", realFilename));
            }
            if (t.publisher()) {
                t.set_publisher(anonymizationPlaceholder("Label", realFilename));
            }

            // Hot cue/loop *labels* are the Engine-side equivalent of
            // rekordbox's cue comments -- real free text a DJ typed per
            // cue point, not just structural position/color data. Only
            // the label changes; position()/loop bounds/color etc. stay
            // exactly as read back from each present entry.
            auto hotCues = t.hot_cues();
            for (auto &cue : hotCues) {
                if (cue) {
                    cue->label = placeholder("Cue", nextCueLabelIndex++);
                }
            }
            t.set_hot_cues(hotCues);

            auto loops = t.loops();
            for (auto &l : loops) {
                if (l) {
                    l->label = placeholder("Cue", nextCueLabelIndex++);
                }
            }
            t.set_loops(loops);

          } catch (const std::exception &e) {
            ++result.tracksRefused;
            if (result.firstRefusalReason.empty()) {
                result.firstRefusalReason = e.what();
            }
          }
            ++trackIndex;
            reporter.tick(trackIndex);
        }

        size_t playlistIndex = 0;
        for (auto &root : db.root_playlists()) {
            result.playlistsRenamed += renamePlaylistTree(root, playlistIndex);
        }

        reporter.finish();
        result.tracksAnonymized = static_cast<int>(allTracks.size());
    } catch (const std::exception &e) {
        result.errorMessage = e.what();
    }
    // The scrub runs BEFORE the sentence below is written, and is gated
    // only on the exception above. A file that could not be removed
    // makes this export unshareable, but it must not also stop the
    // scrubbing of everything that CAN be scrubbed: gated on the final
    // errorMessage, one stray file nothing could unlink left every real
    // Track.filename in m.db and skipped the VACUUM as well, so the
    // failure path shipped MORE real data than the success path.
    if (result.errorMessage.empty()) {
        result.filenameColumnRows = scrubFilenameColumn(destinationRoot);
        result.albumArtImagesRemoved = stripAlbumArtImages(destinationRoot);
        if (result.albumArtImagesRemoved < 0) {
            result.errorMessage = "the cover images kept in the Engine database could not be removed. "
                                  "This export must not be shared.";
        }
        result.streamingLinksScrubbed = scrubStreamingLinks(destinationRoot);
        if (result.errorMessage.empty() && result.streamingLinksScrubbed < 0) {
            result.errorMessage = "the streaming links in the Engine database still name their recordings on the "
                                  "service, and could not be rewritten. This export must not be shared.";
        }
        result.artworkLinksScrubbed = scrubArtworkLinks(destinationRoot);
        if (result.errorMessage.empty() && result.artworkLinksScrubbed < 0) {
            result.errorMessage = "the cover links in the Engine database still name the stick or a computer's "
                                  "folders, and could not be rewritten. This export must not be shared.";
        }
        // After the steps above: they replace what a column may keep.
        if (result.errorMessage.empty()) {
            result.errorMessage = takeOutOtherTexts(destinationRoot);
        }
        // Last thing, after every writer above: see compactDatabase().
        if (result.errorMessage.empty() && !compactDatabase(pathToUtf8(destination / "Database2" / "m.db"))) {
            result.errorMessage = "the exported database could not be compacted, so values it replaced may still be "
                                  "in the file. This export must not be shared.";
        }
    }
    // Same contract as tracksRefused: a file nothing can scrub, still in
    // Database2, means this export must not be shared. Said in
    // errorMessage as well as in the list, because that is what callers
    // check.
    if (!result.unremovedUnanonymizableFiles.empty() && result.errorMessage.empty()) {
        result.errorMessage = std::to_string(result.unremovedUnanonymizableFiles.size())
            + " file(s) that cannot be anonymized are still in the export and could not be removed: "
            + result.unremovedUnanonymizableFiles.front()
            + (result.unremovedUnanonymizableFiles.size() > 1 ? " and others" : "")
            + ". This export must not be shared.";
    }
    return result;
}

}  // namespace seabass::infrastructure::engine
