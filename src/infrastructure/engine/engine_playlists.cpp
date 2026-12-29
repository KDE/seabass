// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_open_for_reading.hpp"
#include "infrastructure/engine/engine_tag_tree.hpp"
#include "infrastructure/database_read_copy.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <variant>
#include <vector>

#include <djinterop/djinterop.hpp>
#include <sqlite3.h>

#include "application/path_key.hpp"
#include "domain/playlist_tree_order.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/engine/require_lookable_database.hpp"
#include "infrastructure/local/engine_folder_marks.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/utc_timestamp.hpp"

namespace seabass::infrastructure::engine
{

namespace
{

constexpr const char *DanglingWhere =
    "FROM PlaylistEntity e JOIN Playlist p ON p.id = e.listId "
    "LEFT JOIN Track t ON t.id = e.trackId WHERE t.id IS NULL AND e.trackId > 0";

}  // namespace

std::vector<DanglingPlaylistEntries> danglingPlaylistEntries(const std::string &engineLibraryPath)
{
    std::vector<DanglingPlaylistEntries> out;
    // From a copy when a read would write beside m.db (#110).
    std::optional<StickDatabaseRead> read;
    try {
        read.emplace(StickDatabaseRead::engine(engineLibraryPath));
    } catch (const std::exception &) {
        return out;  // as a database that does not open
    }
    sqlite3 *handle = nullptr;
    if (sqlite3_open_v2(read->pathUtf8().c_str(), &handle, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        sqlite3_close(handle);
        return out;
    }
    sqlite3_busy_timeout(handle, 5000);
    sqlite3_stmt *stmt = nullptr;
    const std::string sql = std::string("SELECT p.title, count(*) ") + DanglingWhere + " GROUP BY p.id ORDER BY p.title;";
    if (sqlite3_prepare_v2(handle, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const auto *title = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
            out.push_back({title ? title : "", sqlite3_column_int(stmt, 1)});
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(handle);
    return out;
}

int removeDanglingPlaylistEntries(const std::string &databaseFile)
{
    sqlite3 *handle = nullptr;
    if (sqlite3_open_v2(databaseFile.c_str(), &handle, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        const std::string why = handle ? sqlite3_errmsg(handle) : "out of memory";
        sqlite3_close(handle);
        throw std::runtime_error("engine: could not open " + databaseFile + ": " + why);
    }
    sqlite3_busy_timeout(handle, 5000);
    const std::string sql = std::string("DELETE FROM PlaylistEntity WHERE id IN (SELECT e.id ") + DanglingWhere + ");";
    char *error = nullptr;
    if (sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
        const std::string why = error ? error : "unknown error";
        sqlite3_free(error);
        sqlite3_close(handle);
        throw std::runtime_error("engine: could not remove dangling playlist entries: " + why);
    }
    const int removed = sqlite3_changes(handle);
    sqlite3_close(handle);
    return removed;
}

bool addToEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId, std::int64_t trackId)
{
    return insertIntoEnginePlaylistById(engineLibraryPath, playlistId, trackId, std::nullopt);
}

namespace
{

// The Track rows for `filePath`, a path the Engine reader made by joining
// the library folder and a row's path lexically.
//
// First by that row's own spelling, undoing the join lexically. Asking
// the filesystem instead, as fs::relative() does, answers on a disk that
// does not tell case apart (APFS on macOS, FAT and exFAT through macOS
// and Windows) with the disk's spelling of every folder that exists: a
// row spelling "../contents/x.mp3" for a folder the disk calls "Contents"
// was looked up as "../Contents/x.mp3" and not found (#103).
//
// Then, when that finds no row, by the spelling fs::relative() gives, as
// every lookup did before: a row Seabass wrote itself was spelled that way
// (createEngineTrack keeps the disk's spelling), and callers hand over a
// path in another catalog's spelling, or under a root spelled otherwise,
// expecting it found. So no lookup finds fewer rows than it did.
//
// Both by exact bytes. When the row's own spelling finds rows, they are
// the answer even if the disk's spelling would find others: two rows that
// differ only in case are two rows, and the path passed is this one's.
std::vector<djinterop::track> tracksForFile(const djinterop::database &db, const std::string &filePath,
                                            const std::string &realLibraryPath)
{
    const auto lexical = pathFromUtf8(filePath).lexically_normal().lexically_relative(
        pathFromUtf8(paths::normalStickRoot(realLibraryPath)));
    const std::string own = pathToGenericUtf8(lexical);
    if (!own.empty() && own != ".") {
        auto found = db.tracks_by_relative_path(own);
        if (!found.empty()) {
            return found;
        }
    }
    std::error_code ec;
    const auto resolved = std::filesystem::relative(pathFromUtf8(filePath), pathFromUtf8(realLibraryPath), ec);
    const std::string disk = pathToGenericUtf8(resolved);
    if (ec || resolved.empty() || disk == own) {
        return {};
    }
    return db.tracks_by_relative_path(disk);
}

}  // namespace

namespace
{
std::vector<EngineTrackRow> trackRows(const std::string &databaseRoot, bool withoutPathToo)
{
    const std::string file = pathToUtf8(pathFromUtf8(databaseRoot) / "Database2" / "m.db");
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        const std::string why = db ? sqlite3_errmsg(db) : "out of memory";
        sqlite3_close(db);
        throw std::runtime_error("engine: could not open " + file + ": " + why);
    }
    sqlite3_busy_timeout(db, 5000);
    std::vector<EngineTrackRow> rows;
    sqlite3_stmt *stmt = nullptr;
    std::string failure;
    const auto hasColumn = [&](const char *name) {
        bool has = false;
        const std::string probe = std::string("SELECT count(*) FROM pragma_table_info('Track') WHERE name = '") + name + "'";
        if (sqlite3_prepare_v2(db, probe.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
            has = sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int64(stmt, 0) > 0;
        }
        sqlite3_finalize(stmt);
        stmt = nullptr;
        return has;
    };
    const bool hasComment = hasColumn("comment");
    const bool hasRating = hasColumn("rating");
    const bool hasGenre = hasColumn("genre");
    const std::string query = std::string("SELECT id, path, ") + (hasComment ? "comment" : "NULL") + ", "
                              + (hasRating ? "rating" : "NULL") + ", " + (hasGenre ? "genre" : "NULL")
                              + " FROM Track" + (withoutPathToo ? "" : " WHERE path IS NOT NULL AND path <> ''");
    if (sqlite3_prepare_v2(db, query.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        failure = sqlite3_errmsg(db);
    } else {
        int rc = SQLITE_ROW;
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            const auto text = [&](int column) {
                const auto *t = reinterpret_cast<const char *>(sqlite3_column_text(stmt, column));
                return t ? std::string(t) : std::string();
            };
            EngineTrackRow row{sqlite3_column_int64(stmt, 0), text(1), text(2), std::nullopt};
            // storedAnnotation()'s rule: above 0 is rating / 20 stars.
            if (sqlite3_column_type(stmt, 3) != SQLITE_NULL && sqlite3_column_int64(stmt, 3) > 0) {
                row.rating = static_cast<int>(sqlite3_column_int64(stmt, 3) / 20);
            }
            row.genre = text(4);
            rows.push_back(std::move(row));
        }
        if (rc != SQLITE_DONE) {
            failure = sqlite3_errmsg(db);
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    if (!failure.empty()) {
        throw std::runtime_error("engine: could not read the tracks' paths in " + file + ": " + failure);
    }
    return rows;
}

std::vector<std::pair<std::int64_t, std::string>> pathsOf(std::vector<EngineTrackRow> rows)
{
    std::vector<std::pair<std::int64_t, std::string>> paths;
    for (auto &row : rows) {
        paths.emplace_back(row.id, std::move(row.path));
    }
    return paths;
}
}  // namespace

std::vector<EngineTrackRow> engineTrackRows(const std::string &databaseRoot)
{
    return trackRows(databaseRoot, false);
}

std::vector<std::pair<std::int64_t, std::string>> engineTrackPathsOfEveryRow(const std::string &databaseRoot)
{
    return pathsOf(trackRows(databaseRoot, true));
}

std::vector<std::pair<std::int64_t, std::string>> engineTrackPaths(const std::string &databaseRoot)
{
    return pathsOf(engineTrackRows(databaseRoot));
}

std::vector<std::int64_t> engineTrackIdsForFile(const std::string &databaseRoot, const std::string &realLibraryPath,
                                                const std::string &filePath, ReadFor purpose)
{
    // Live for a save, else from the shared read copy when a read would
    // write beside m.db (#110).
    const StickDatabaseRead read = StickDatabaseRead::engine(databaseRoot, StickDatabaseRead::IfNoCopy::Make, purpose);
    auto db = openEngineForReading(read, purpose);
    std::vector<std::int64_t> ids;
    for (const auto &t : tracksForFile(db, filePath, realLibraryPath)) {
        ids.push_back(t.id());
    }
    return ids;
}

namespace
{

// The path the Engine reader makes of a row's stored path: joined to the
// library folder and normalised lexically. Empty when it cannot be made
// (bytes that are not UTF-8, which the reader could not list either).
std::string readersPath(const std::filesystem::path &library, const std::string &stored)
{
    try {
        return pathToUtf8((library / pathFromUtf8(stored)).lexically_normal());
    } catch (const std::exception &) {
        return {};
    }
}

// normalizedPathKey of `path`, empty when it cannot be made.
std::string keyOf(const std::string &path)
{
    try {
        return path.empty() ? std::string() : application::normalizedPathKey(path);
    } catch (const std::exception &) {
        return {};
    }
}

std::string readersKey(const std::filesystem::path &library, const std::string &stored)
{
    return keyOf(readersPath(library, stored));
}

// A read-only connection to one m.db, closed with this.
class ReadOnlyDb
{
public:
    explicit ReadOnlyDb(const std::string &file)
        : m_file(file)
    {
        if (sqlite3_open_v2(file.c_str(), &m_db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            const std::string why = m_db ? sqlite3_errmsg(m_db) : "out of memory";
            sqlite3_close(m_db);
            throw std::runtime_error("engine: could not open " + file + ": " + why);
        }
        sqlite3_busy_timeout(m_db, 5000);
    }
    ~ReadOnlyDb() { sqlite3_close(m_db); }
    ReadOnlyDb(const ReadOnlyDb &) = delete;
    ReadOnlyDb &operator=(const ReadOnlyDb &) = delete;

    // Runs `sql` with `bind` binding its parameters, `row` called for
    // each row. False when it cannot be prepared (a table that is not
    // there); throws when a step fails.
    bool each(const char *sql, const std::function<void(sqlite3_stmt *)> &bind,
              const std::function<void(sqlite3_stmt *)> &row)
    {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            sqlite3_finalize(stmt);
            return false;
        }
        bind(stmt);
        int rc = SQLITE_ROW;
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            row(stmt);
        }
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) {
            throw std::runtime_error("engine: could not read the tracks' paths in " + m_file + ": "
                                     + sqlite3_errmsg(m_db));
        }
        return true;
    }

private:
    std::string m_file;
    sqlite3 *m_db = nullptr;
};

std::string columnText(sqlite3_stmt *stmt, int column)
{
    const auto *t = reinterpret_cast<const char *>(sqlite3_column_text(stmt, column));
    return t ? std::string(t) : std::string();
}

}  // namespace

EngineTrackFileIndex::EngineTrackFileIndex(std::string databaseRoot, std::string realLibraryPath, ReadFor purpose)
    : m_databaseRoot(std::move(databaseRoot)), m_realLibraryPath(std::move(realLibraryPath)), m_purpose(purpose)
{
}

std::vector<std::int64_t> EngineTrackFileIndex::idsForFile(const std::string &filePath)
{
    Spellings spellings;
    return idsForFile(filePath, spellings);
}

std::vector<std::int64_t> EngineTrackFileIndex::idsForFile(const std::string &filePath, Spellings &spellings,
                                                          paths::AskWhoseRow *ask)
{
    spellings = {};
    // Live for a save, else from the shared read copy when a read would
    // write beside m.db (#110).
    const StickDatabaseRead read = StickDatabaseRead::engine(m_databaseRoot, StickDatabaseRead::IfNoCopy::Make, m_purpose);
    const std::string file = pathToUtf8(pathFromUtf8(read.rootUtf8()) / "Database2" / "m.db");
    std::error_code ec;
    if (!std::filesystem::is_regular_file(pathFromUtf8(file), ec)) {
        auto db = openEngineForReading(read, m_purpose);
        std::vector<std::int64_t> ids;
        for (const auto &t : tracksForFile(db, filePath, m_realLibraryPath)) {
            ids.push_back(t.id());
        }
        std::sort(ids.begin(), ids.end());
        // The exact lookup: every row it finds is spelled as the file.
        spellings.spelledAlike = ids;
        return ids;
    }

    ReadOnlyDb db(file);
    const auto none = [](sqlite3_stmt *) {};
    std::optional<std::int64_t> sequence;
    db.each("SELECT seq FROM sqlite_sequence WHERE name = 'Track'", none,
            [&](sqlite3_stmt *stmt) { sequence = sqlite3_column_int64(stmt, 0); });
    const std::filesystem::path library = pathFromUtf8(m_realLibraryPath);
    // Only the rows added since when the counter moved on: AUTOINCREMENT
    // gives every new row an id above every id the table has had, so the
    // rows read before are still the ones below it. Everything again when
    // the counter went back (a library put back) or was not there.
    const bool onlyNew = m_read && m_readFrom == file && m_sequence && sequence && *sequence > *m_sequence;
    if (!m_read || m_readFrom != file || m_sequence != sequence) {
        std::map<std::string, std::vector<std::int64_t>> byKey = onlyNew ? std::move(m_idsByKey)
                                                                         : std::map<std::string, std::vector<std::int64_t>>();
        m_read = false;
        if (!db.each(
                "SELECT id, path FROM Track WHERE path IS NOT NULL AND path <> '' AND id > ?1 ORDER BY id",
                [&](sqlite3_stmt *stmt) { sqlite3_bind_int64(stmt, 1, onlyNew ? *m_sequence : INT64_MIN); },
                [&](sqlite3_stmt *stmt) {
                    if (const std::string key = readersKey(library, columnText(stmt, 1)); !key.empty()) {
                        byKey[key].push_back(sqlite3_column_int64(stmt, 0));
                    }
                })) {
            throw std::runtime_error("engine: " + file + " has no Track table to read");
        }
        m_idsByKey = std::move(byKey);
        m_readFrom = file;
        m_sequence = sequence;
        m_read = true;
    }

    std::set<std::int64_t> ids;
    std::set<std::int64_t> alike;
    std::set<std::int64_t> elsewhere;
    std::set<std::int64_t> leftOut;  // with `ask`: not the file's, or not told
    std::vector<std::pair<std::int64_t, std::string>> otherwise;  // with `ask`: taken in another spelling
    const std::string wanted = keyOf(filePath);
    if (!wanted.empty()) {
        if (const auto kept = m_idsByKey.find(wanted); kept != m_idsByKey.end()) {
            for (const std::int64_t id : kept->second) {
                db.each(
                    "SELECT path FROM Track WHERE id = ?1", [&](sqlite3_stmt *stmt) { sqlite3_bind_int64(stmt, 1, id); },
                    [&](sqlite3_stmt *stmt) {
                        const std::string joined = readersPath(library, columnText(stmt, 0));
                        if (keyOf(joined) != wanted) {
                            return;
                        }
                        if (paths::spelledAlike(joined, filePath)) {
                            ids.insert(id);
                            alike.insert(id);
                            return;
                        }
                        // Another spelling: not the file's where the stick's
                        // folders say it is another file, both there.
                        const std::optional<bool> same = ask ? paths::isRowOfFile(joined, filePath, ask->folders)
                                                             : paths::sameFileOnStick(joined, filePath, m_folders);
                        if (ask && same != std::optional<bool>(true)) {
                            ask->unsure = ask->unsure || !same;
                            leftOut.insert(id);
                            return;
                        }
                        if (ask) {
                            otherwise.emplace_back(id, joined);
                        }
                        if (same != std::optional<bool>(false)) {
                            ids.insert(id);
                        }
                        if (same == std::optional<bool>(true)) {
                            elsewhere.insert(id);
                        }
                    });
            }
        }
    }

    if (!otherwise.empty()) {
        std::vector<std::string> spelled;
        for (const auto &[id, path] : otherwise) {
            spelled.push_back(path);
        }
        const std::vector<bool> anothers = paths::mayBeAnotherTracks(spelled, filePath, !alike.empty(), *ask);
        for (std::size_t i = 0; i < otherwise.size(); ++i) {
            if (anothers[i]) {
                const std::int64_t id = otherwise[i].first;
                ask->unsure = true;
                ids.erase(id);
                elsewhere.erase(id);
                leftOut.insert(id);
            }
        }
    }

    // The exact lookup, as tracksForFile() makes it: by the row's own
    // spelling, and by the disk's only when that finds none.
    const auto byPath = [&](const std::string &path) {
        bool any = false;
        db.each(
            "SELECT id FROM Track WHERE path = ?1",
            [&](sqlite3_stmt *stmt) { sqlite3_bind_text(stmt, 1, path.c_str(), -1, SQLITE_TRANSIENT); },
            [&](sqlite3_stmt *stmt) {
                // The disk's spelling may be that of a row left out above.
                if (const std::int64_t id = sqlite3_column_int64(stmt, 0); !leftOut.contains(id)) {
                    ids.insert(id);
                }
                any = true;
            });
        return any;
    };
    const auto lexical =
        pathFromUtf8(filePath).lexically_normal().lexically_relative(pathFromUtf8(paths::normalStickRoot(m_realLibraryPath)));
    const std::string own = pathToGenericUtf8(lexical);
    if (own.empty() || own == "." || !byPath(own)) {
        const auto resolved = std::filesystem::relative(pathFromUtf8(filePath), library, ec);
        const std::string disk = pathToGenericUtf8(resolved);
        if (!ec && !resolved.empty() && disk != own) {
            byPath(disk);
        }
    }
    spellings.spelledAlike.assign(alike.begin(), alike.end());
    spellings.sameFileElsewhere.assign(elsewhere.begin(), elsewhere.end());
    return std::vector<std::int64_t>(ids.begin(), ids.end());
}

int setEngineTrackPath(const std::string &databaseRoot, const std::string &realLibraryPath,
                       const std::string &filePath, const std::string &newFilePath)
{
    std::error_code ec;
    const auto newRelative = std::filesystem::relative(pathFromUtf8(newFilePath), pathFromUtf8(realLibraryPath), ec);
    if (ec || newRelative.empty()) {
        throw std::runtime_error("engine: " + newFilePath + " cannot be spelled relative to " + realLibraryPath);
    }
    const std::string newPath = pathToGenericUtf8(newRelative);
    const std::string newName = pathToUtf8(newRelative.filename());
    std::vector<std::int64_t> ids;
    {
        requireLookableDatabase(databaseRoot);
        auto db = djinterop::engine::load_database(databaseRoot);
        for (auto t : tracksForFile(db, filePath, realLibraryPath)) {
            t.set_relative_path(newPath);
            ids.push_back(t.id());
        }
    }
    if (ids.empty()) {
        return 0;
    }
    // The filename column, once libdjinterop has closed its connection:
    // it derives filename() from the path and never writes the column, so
    // a row pointed elsewhere would keep the old name there, and Engine
    // DJ reads it.
    sqlite3 *db = nullptr;
    const std::string file = pathToUtf8(pathFromUtf8(databaseRoot) / "Database2" / "m.db");
    if (sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        const std::string why = db ? sqlite3_errmsg(db) : "out of memory";
        sqlite3_close(db);
        throw std::runtime_error("engine: could not open " + file + ": " + why);
    }
    sqlite3_busy_timeout(db, 5000);
    sqlite3_stmt *stmt = nullptr;
    std::string failure;
    if (sqlite3_prepare_v2(db, "UPDATE Track SET filename = ?1 WHERE id = ?2;", -1, &stmt, nullptr) != SQLITE_OK) {
        failure = sqlite3_errmsg(db);
    }
    for (size_t i = 0; failure.empty() && i < ids.size(); ++i) {
        sqlite3_reset(stmt);
        sqlite3_bind_text(stmt, 1, newName.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, ids[i]);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            failure = sqlite3_errmsg(db);
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    if (!failure.empty()) {
        throw std::runtime_error("engine: could not write the filename of the relinked track: " + failure);
    }
    return static_cast<int>(ids.size());
}

namespace
{

void countSpelled(const djinterop::playlist &pl, const std::string &prefix, const std::string &wanted, int &count)
{
    const std::string spelled = prefix.empty() ? pl.name() : prefix + "/" + pl.name();
    if (spelled == wanted) {
        ++count;
    }
    for (const auto &child : pl.children()) {
        countSpelled(child, spelled, wanted, count);
    }
}

void tracksSpelled(const djinterop::playlist &pl, const std::string &prefix, const std::string &wanted, int &count)
{
    const std::string spelled = prefix.empty() ? pl.name() : prefix + "/" + pl.name();
    if (spelled == wanted) {
        count += static_cast<int>(pl.tracks().size());
    }
    for (const auto &child : pl.children()) {
        tracksSpelled(child, spelled, wanted, count);
    }
}

}  // namespace

int enginePlaylistTracksAtPath(const std::string &engineLibraryPath, const std::string &playlistPath, ReadFor purpose)
{
    // Opened as enginePlaylistCountAtPath() opens it (#110).
    const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath, StickDatabaseRead::IfNoCopy::Make, purpose);
    auto db = openEngineForReading(read, purpose);
    int count = 0;
    for (const auto &root : db.root_playlists()) {
        tracksSpelled(root, "", playlistPath, count);
    }
    return count;
}

int enginePlaylistCountAtPath(const std::string &engineLibraryPath, const std::string &playlistPath, ReadFor purpose)
{
    // Live for a save, else from the shared read copy when a read would
    // write beside m.db (#110).
    const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath, StickDatabaseRead::IfNoCopy::Make, purpose);
    auto db = openEngineForReading(read, purpose);
    int count = 0;
    for (const auto &root : db.root_playlists()) {
        countSpelled(root, "", playlistPath, count);
    }
    return count;
}


namespace
{

using PlaylistIdByParentAndTitle = std::map<std::pair<std::int64_t, std::string>, std::int64_t>;

// One read-only open of the library's m.db, on the read copy's path when
// there is one, so a listing opens the database once however many things
// it asks of it. `flat` out: an Engine 1.x library, whose Playlist table
// has no parentListId (m.db at the top, not under Database2). Null when
// the open fails.
sqlite3 *openEngineDbReadOnly(const StickDatabaseRead &read, bool &flat)
{
    std::error_code existsError;
    const std::filesystem::path root = pathFromUtf8(read.rootUtf8());
    flat = !std::filesystem::exists(root / "Database2" / "m.db", existsError);
    // An Engine 1.x library keeps its m.db at the top of its folder, while
    // the read's path is always Database2/m.db: name that file here then.
    const std::filesystem::path file = flat ? root / "m.db" : pathFromUtf8(read.pathUtf8());
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(pathToUtf8(file).c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return nullptr;
    }
    sqlite3_busy_timeout(db, 5000);
    return db;
}

// Playlist.id by (parentListId, title) from the one open `db`; m.db allows
// one title once under one parent. libdjinterop's playlist has no id to
// ask for. Empty when the table cannot be read: every id is then 0,
// "not known".
PlaylistIdByParentAndTitle readPlaylistIdsOf(sqlite3 *db, bool flat)
{
    PlaylistIdByParentAndTitle ids;
    if (db == nullptr) {
        return ids;
    }
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, flat ? "SELECT id, 0, title FROM Playlist;" : "SELECT id, parentListId, title FROM Playlist;",
                           -1, &stmt, nullptr)
        == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const auto *title = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 2));
            ids.emplace(std::pair{sqlite3_column_int64(stmt, 1), std::string(title ? title : "")},
                        sqlite3_column_int64(stmt, 0));
        }
        sqlite3_finalize(stmt);
    }
    return ids;
}

void collectPlaylists(const djinterop::playlist &pl, const std::string &prefix, std::vector<std::string> titles,
                      std::int64_t parentId, const PlaylistIdByParentAndTitle &ids,
                      std::vector<domain::EnginePlaylistInfo> &out)
{
    const std::string spelled = prefix.empty() ? pl.name() : prefix + "/" + pl.name();
    const auto children = pl.children();
    titles.push_back(pl.name());
    const auto found = ids.find({parentId, pl.name()});
    const std::int64_t id = found != ids.end() ? found->second : 0;
    out.push_back(domain::EnginePlaylistInfo{spelled, !children.empty(), 1, titles, id});
    for (const auto &child : children) {
        collectPlaylists(child, spelled, titles, id, ids, out);
    }
}

}  // namespace

namespace
{

// The library's Information.uuid from the one open `db`; empty when there
// is none or it cannot be read.
std::string libraryUuidOf(sqlite3 *db)
{
    std::string uuid;
    if (db == nullptr) {
        return uuid;
    }
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT uuid FROM Information LIMIT 1;", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const auto *u = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
            if (u != nullptr) {
                uuid = u;
            }
        }
        sqlite3_finalize(stmt);
    }
    return uuid;
}

// The ids of the Engine playlist rows Seabass marked as folders in its
// side store on the stick, where the mark still matches its row: the row
// is there, holds the title and parentListId the mark was written with,
// and holds no entries since -- the player put tracks into a marked
// folder, so it is a playlist now, simply not treated as a folder when
// read. Reading never writes to the stick: the store is taken as it is
// (one that cannot be read gives no marks here), and a mark is dropped
// only inside a save, under the stick lock (createEnginePlaylistMarkingFolders).
std::set<std::int64_t> markedFolderIds(sqlite3 *db, bool flat, const std::string &stickRoot, const std::string &uuid)
{
    std::set<std::int64_t> out;
    if (db == nullptr || uuid.empty() || stickRoot.empty()) {
        return out;
    }
    const std::set<local::EngineFolderMark> marks =
        local::readEngineFolderMarksOrEmpty(pathFromUtf8(stickRoot), uuid);
    std::set<local::EngineFolderMark> own;
    for (const auto &mark : marks) {
        if (mark.libraryUuid == uuid) {
            own.insert(mark);
        }
    }
    if (own.empty()) {
        return out;
    }
    // One query: every marked row's (parentListId, title) as stored, and
    // how many entries it holds. A 1.x library keeps its entries in
    // ListTrackList, seen as PlaylistTrackList; PlaylistEntity is 2.x up.
    std::string sql = flat
        ? "SELECT p.id, 0, p.title, (SELECT count(*) FROM PlaylistTrackList e WHERE e.playlistId = p.id) "
          "FROM Playlist p WHERE p.id IN ("
        : "SELECT p.id, p.parentListId, p.title, (SELECT count(*) FROM PlaylistEntity e WHERE e.listId = p.id) "
          "FROM Playlist p WHERE p.id IN (";
    for (std::size_t i = 0; i < own.size(); ++i) {
        sql += (i ? ",?" : "?");
    }
    sql += ");";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return out;
    }
    int at = 1;
    for (const auto &mark : own) {
        sqlite3_bind_int64(stmt, at++, mark.playlistId);
    }
    std::map<std::int64_t, std::tuple<std::int64_t, std::string, std::int64_t>> rows;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto *title = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 2));
        rows.emplace(sqlite3_column_int64(stmt, 0),
                     std::make_tuple(sqlite3_column_int64(stmt, 1), title ? title : "",
                                     sqlite3_column_int64(stmt, 3)));
    }
    sqlite3_finalize(stmt);
    for (const auto &mark : own) {
        const auto found = rows.find(mark.playlistId);
        if (found == rows.end()) {
            continue;  // the row is gone: an Undo or a restored backup went back past it
        }
        if (std::get<0>(found->second) != mark.parentListId || std::get<1>(found->second) != mark.title) {
            continue;  // another row took the id over: a reused id is not a folder
        }
        if (std::get<2>(found->second) > 0) {
            continue;  // tracks in it since: a playlist now
        }
        out.insert(mark.playlistId);
    }
    return out;
}

}  // namespace

std::string engineLibraryUuid(const std::string &engineLibraryPath)
{
    try {
        const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath);
        bool flat = false;
        sqlite3 *raw = openEngineDbReadOnly(read, flat);
        const std::string uuid = libraryUuidOf(raw);
        sqlite3_close(raw);
        return uuid;
    } catch (const std::exception &) {
        return {};
    }
}

std::set<std::int64_t> engineMarkedFolderIds(const std::string &engineLibraryPath)
{
    try {
        const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath);
        bool flat = false;
        sqlite3 *raw = openEngineDbReadOnly(read, flat);
        if (raw == nullptr) {
            return {};
        }
        const std::string uuid = libraryUuidOf(raw);
        const std::string stickRoot = paths::stickRootForCatalogPath(engineLibraryPath);
        const std::set<std::int64_t> out = markedFolderIds(raw, flat, stickRoot, uuid);
        sqlite3_close(raw);
        return out;
    } catch (const std::exception &) {
        return {};
    }
}

std::map<std::int64_t, EnginePlaylistRowInfo> enginePlaylistRowsInfoById(const std::string &databaseRoot,
                                                                      const std::vector<std::int64_t> &ids)
{
    std::map<std::int64_t, EnginePlaylistRowInfo> out;
    if (ids.empty()) {
        return out;
    }
    // A write root is read live, never through a copy: a save asks of the
    // scratch copy it is writing.
    const StickDatabaseRead read =
        StickDatabaseRead::engine(databaseRoot, StickDatabaseRead::IfNoCopy::Make, ReadFor::Writing);
    bool flat = false;
    sqlite3 *db = openEngineDbReadOnly(read, flat);
    if (db == nullptr) {
        return out;
    }
    // A 1.x library's entries are in PlaylistTrackList, not PlaylistEntity.
    std::string sql = flat
        ? "SELECT p.id, 0, p.title, (SELECT count(*) FROM PlaylistTrackList e WHERE e.playlistId = p.id) "
          "FROM Playlist p WHERE p.id IN ("
        : "SELECT p.id, p.parentListId, p.title, (SELECT count(*) FROM PlaylistEntity e WHERE e.listId = p.id) "
          "FROM Playlist p WHERE p.id IN (";
    for (std::size_t i = 0; i < ids.size(); ++i) {
        sql += (i ? ",?" : "?");
    }
    sql += ");";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        int at = 1;
        for (const std::int64_t id : ids) {
            sqlite3_bind_int64(stmt, at++, id);
        }
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const auto *title = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 2));
            EnginePlaylistRowInfo info;
            info.parentListId = sqlite3_column_int64(stmt, 1);
            info.title = title ? title : "";
            info.entries = sqlite3_column_int64(stmt, 3);
            out.emplace(sqlite3_column_int64(stmt, 0), std::move(info));
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return out;
}

std::vector<domain::EnginePlaylistInfo> listEnginePlaylists(const std::string &engineLibraryPath)
{
    // From a copy when a read would write beside m.db (#110).
    const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath);
    auto db = openEngineForReading(read);
    // One read-only open of m.db for everything asked of it below.
    bool flat = false;
    sqlite3 *raw = openEngineDbReadOnly(read, flat);
    const std::string uuid = libraryUuidOf(raw);
    const PlaylistIdByParentAndTitle ids = readPlaylistIdsOf(raw, flat);
    std::vector<domain::EnginePlaylistInfo> out;
    for (const auto &root : db.root_playlists()) {
        collectPlaylists(root, "", {}, 0, ids, out);
    }
    // A folder Seabass made reads as a folder through its mark, until a
    // child or a track arrives (#360). The read never writes: a row that
    // holds tracks is simply not among the marked.
    const std::string stickRoot = paths::stickRootForCatalogPath(engineLibraryPath);
    const std::set<std::int64_t> marked = markedFolderIds(raw, flat, stickRoot, uuid);
    sqlite3_close(raw);
    const std::set<std::int64_t> tagLists = engineTagLists(engineLibraryPath, read.rootUtf8()).hidden;
    for (auto &info : out) {
        info.myTags = tagLists.contains(info.id);
        info.hasChildren = info.folder;
        if (!info.folder && marked.count(info.id) > 0) {
            info.folder = true;
        }
    }
    std::map<std::string, int> spellings;
    for (const auto &playlist : out) {
        ++spellings[playlist.path];
    }
    for (auto &playlist : out) {
        playlist.countAtPath = spellings[playlist.path];
    }
    return out;
}

namespace
{

struct EnginePlaylistRawRow
{
    std::int64_t id = 0;
    std::int64_t parentId = 0;
    std::int64_t nextId = 0;
    std::string title;
};

// Every Playlist row of the one open `db`, as stored. An Engine 1.x
// library has (id, title) only, every playlist at the top level.
std::vector<EnginePlaylistRawRow> readEnginePlaylistRows(sqlite3 *db, bool flat)
{
    std::vector<EnginePlaylistRawRow> rows;
    if (db == nullptr) {
        return rows;
    }
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db,
                           flat ? "SELECT id, 0, 0, title FROM Playlist;"
                                : "SELECT id, parentListId, nextListId, title FROM Playlist;",
                           -1, &stmt, nullptr)
        == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const auto *title = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3));
            rows.push_back({sqlite3_column_int64(stmt, 0), sqlite3_column_int64(stmt, 1),
                            sqlite3_column_int64(stmt, 2), title ? title : ""});
        }
        sqlite3_finalize(stmt);
    }
    return rows;
}

}  // namespace

std::vector<std::string> enginePioneerPathStrings(const std::string &engineLibraryPath)
{
    const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath);
    bool flat = false;
    sqlite3 *raw = openEngineDbReadOnly(read, flat);
    if (raw == nullptr) {
        throw std::runtime_error("m.db could not be opened");
    }
    std::vector<std::string> found;
    try {
        const auto rows = [&](const std::string &sql, const std::function<void(sqlite3_stmt *)> &each) {
            sqlite3_stmt *stmt = nullptr;
            if (sqlite3_prepare_v2(raw, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
                const std::string why = sqlite3_errmsg(raw);
                sqlite3_finalize(stmt);
                throw std::runtime_error("m.db could not be read: " + why);
            }
            int step = SQLITE_ROW;
            while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
                each(stmt);
            }
            sqlite3_finalize(stmt);
            if (step != SQLITE_DONE) {
                throw std::runtime_error(std::string("m.db could not be read: ") + sqlite3_errmsg(raw));
            }
        };
        const auto text = [](sqlite3_stmt *stmt, int column) {
            const unsigned char *value = sqlite3_column_text(stmt, column);
            return value ? std::string(reinterpret_cast<const char *>(value)) : std::string();
        };
        // A value as its bytes, whatever it is stored as: Seabass itself expects image:// values as BLOBs.
        const auto bytes = [](sqlite3_stmt *stmt, int column) {
            const void *value = sqlite3_column_blob(stmt, column);
            const int size = sqlite3_column_bytes(stmt, column);
            return value ? std::string(static_cast<const char *>(value), static_cast<std::size_t>(size)) : std::string();
        };
        std::vector<std::string> tables;
        rows("SELECT name FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%'",
             [&](sqlite3_stmt *stmt) { tables.push_back(text(stmt, 0)); });
        for (const std::string &table : tables) {
            std::vector<std::string> columns;
            rows("PRAGMA table_info(\"" + table + "\")", [&](sqlite3_stmt *stmt) { columns.push_back(text(stmt, 1)); });
            for (const std::string &column : columns) {
                rows("SELECT \"" + column + "\" FROM \"" + table + "\" WHERE typeof(\"" + column + "\") = 'text' AND \""
                         + column + "\" LIKE '%/pioneer/%'",
                     [&](sqlite3_stmt *stmt) { found.push_back(text(stmt, 0)); });
                // A path stored as a BLOB (a short one: the analysis blobs are large and hold none).
                rows("SELECT \"" + column + "\" FROM \"" + table + "\" WHERE typeof(\"" + column
                         + "\") = 'blob' AND length(\"" + column + "\") <= 4096",
                     [&](sqlite3_stmt *stmt) { found.push_back(bytes(stmt, 0)); });
            }
        }
    } catch (...) {
        sqlite3_close(raw);
        throw;
    }
    sqlite3_close(raw);
    return found;
}

std::vector<domain::EnginePlaylistInfo> listEnginePlaylistsInPlayerOrder(const std::string &engineLibraryPath)
{
    // The same open as listEnginePlaylists, so an unreadable library
    // fails the same way.
    const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath);
    [[maybe_unused]] auto db = openEngineForReading(read);
    // One read-only open of m.db for the rows and the marks alike.
    bool flat = false;
    sqlite3 *raw = openEngineDbReadOnly(read, flat);
    const std::vector<EnginePlaylistRawRow> rows = readEnginePlaylistRows(raw, flat);

    std::vector<domain::EngineChainRow> chain;
    chain.reserve(rows.size());
    for (const auto &row : rows) {
        chain.push_back({row.id, row.parentId, row.nextId});
    }
    const std::map<std::int64_t, std::int64_t> position = domain::engineSiblingOrder(chain);
    std::vector<domain::PlaylistOrderRow> order;
    order.reserve(rows.size());
    for (const auto &row : rows) {
        const auto found = position.find(row.id);
        order.push_back({row.id, row.parentId, found != position.end() ? found->second : 0});
    }

    std::map<std::int64_t, std::size_t> byId;
    std::set<std::int64_t> hasChildren;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        byId.emplace(rows[i].id, i);
        hasChildren.insert(rows[i].parentId);
    }

    std::vector<domain::EnginePlaylistInfo> out;
    out.reserve(rows.size());
    for (const domain::PlaylistOrderSlot &slot : domain::flattenPlaylistTree(order)) {
        const EnginePlaylistRawRow &row = rows[slot.index];
        std::vector<std::string> titles{row.title};
        int guard = 0;
        for (auto p = row.parentId; p != 0 && byId.count(p) && guard < 64; p = rows[byId.at(p)].parentId, ++guard) {
            titles.insert(titles.begin(), rows[byId.at(p)].title);
        }
        std::string spelled;
        for (std::size_t i = 0; i < titles.size(); ++i) {
            spelled += (i ? "/" : "") + titles[i];
        }
        out.push_back(domain::EnginePlaylistInfo{spelled, hasChildren.count(row.id) > 0, 1, titles, row.id});
        out.back().hasChildren = hasChildren.count(row.id) > 0;
    }
    // A folder Seabass made reads as a folder through its mark, until a
    // child or a track arrives (#360). The read never writes.
    const std::string stickRoot = paths::stickRootForCatalogPath(engineLibraryPath);
    const std::string uuid = libraryUuidOf(raw);
    const std::set<std::int64_t> marked = markedFolderIds(raw, flat, stickRoot, uuid);
    sqlite3_close(raw);
    const std::set<std::int64_t> tagLists = engineTagLists(engineLibraryPath, read.rootUtf8()).hidden;
    for (auto &info : out) {
        info.myTags = tagLists.contains(info.id);
        if (!info.hasChildren && marked.count(info.id) > 0) {
            info.folder = true;
        }
    }
    std::map<std::string, int> spellings;
    for (const auto &playlist : out) {
        ++spellings[playlist.path];
    }
    for (auto &playlist : out) {
        playlist.countAtPath = spellings[playlist.path];
    }
    return out;
}

namespace
{

void collectPlaylistTracks(const djinterop::playlist &pl, std::set<std::int64_t> &ids)
{
    for (const auto &t : pl.tracks()) {
        ids.insert(t.id());
    }
    for (const auto &child : pl.children()) {
        collectPlaylistTracks(child, ids);
    }
}

// `except`: playlists that do not count, by id, which libdjinterop's own
// playlists do not have.
std::set<std::int64_t> tracksInPlaylists(djinterop::database &db, const std::string &engineLibraryPath,
                                         const std::set<std::int64_t> &except)
{
    std::set<std::int64_t> ids;
    if (!except.empty()) {
        ReadOnlyDb rows(pathToUtf8(pathFromUtf8(engineLibraryPath) / "Database2" / "m.db"));
        const bool read = rows.each(
            "SELECT e.listId, e.trackId FROM PlaylistEntity e JOIN Playlist p ON p.id = e.listId "
            "JOIN Track t ON t.id = e.trackId;",
            [](sqlite3_stmt *) {},
            [&](sqlite3_stmt *row) {
                if (!except.contains(sqlite3_column_int64(row, 0))) {
                    ids.insert(sqlite3_column_int64(row, 1));
                }
            });
        if (!read) {
            throw std::runtime_error("engine: the playlists' tracks could not be read");
        }
        return ids;
    }
    for (const auto &root : db.root_playlists()) {
        collectPlaylistTracks(root, ids);
    }
    return ids;
}

}  // namespace

std::vector<std::int64_t> engineTracksInAnyPlaylist(const std::string &engineLibraryPath,
                                                    const std::set<std::int64_t> &except)
{
    requireLookableDatabase(engineLibraryPath);
    auto db = djinterop::engine::load_database(engineLibraryPath);
    const auto ids = tracksInPlaylists(db, engineLibraryPath, except);
    return {ids.begin(), ids.end()};
}

int removeEngineTracks(const std::string &engineLibraryPath, const std::vector<std::int64_t> &trackIds,
                       const std::set<std::int64_t> &except)
{
    std::vector<std::int64_t> present;
    {
        requireLookableDatabase(engineLibraryPath);
        auto db = djinterop::engine::load_database(engineLibraryPath);
        const auto listed = tracksInPlaylists(db, engineLibraryPath, except);
        // Every id checked before anything is written: Delete Tracks
        // leaves a listed track alone, and this guard backs that rule even
        // for a caller that did not apply it. removeEngineTrackRows itself
        // would take the playlist entries along.
        for (const std::int64_t id : trackIds) {
            if (listed.count(id)) {
                throw std::runtime_error("engine: track id=" + std::to_string(id) + " is in a playlist; not removing it");
            }
        }
        for (const std::int64_t id : trackIds) {
            if (db.track_by_id(id)) {
                present.push_back(id);
            }
        }
    }
    if (present.empty()) {
        return 0;
    }
    std::string error;
    const int removed =
        removeEngineTrackRows(pathToUtf8(pathFromUtf8(engineLibraryPath) / "Database2" / "m.db"), present, &error);
    if (removed < 0) {
        throw std::runtime_error("engine: could not remove tracks: " + error);
    }
    return removed;
}


namespace
{

std::string joinPlaylistPath(const std::vector<std::string> &parts, size_t count)
{
    std::string out;
    for (size_t i = 0; i < count; ++i) {
        out += (i ? "/" : "") + parts[i];
    }
    return out;
}

void refuseUnwritableTitle(const std::string &title, const std::string &path)
{
    // libdjinterop's playlist_table refuses the same: Engine joins titles
    // with ';' in its PlaylistPath view.
    if (title.find(';') != std::string::npos) {
        throw std::runtime_error("engine: \"" + path + "\": Engine does not take a ';' in a playlist title");
    }
}

// One read-write connection to a library's m.db, with one transaction
// that rolls back unless committed.
class PlaylistWriter
{
public:
    explicit PlaylistWriter(const std::string &engineLibraryPath)
        : m_file(pathToUtf8(pathFromUtf8(engineLibraryPath) / "Database2" / "m.db"))
    {
        if (!std::filesystem::is_regular_file(pathFromUtf8(m_file))) {
            throw std::runtime_error("engine: no Engine library at " + engineLibraryPath);
        }
        if (sqlite3_open_v2(m_file.c_str(), &m_handle, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            const std::string why = m_handle ? sqlite3_errmsg(m_handle) : "out of memory";
            sqlite3_close(m_handle);
            m_handle = nullptr;
            throw std::runtime_error("engine: could not open " + m_file + ": " + why);
        }
        sqlite3_busy_timeout(m_handle, 5000);
        exec("BEGIN IMMEDIATE;");
        m_open = true;
    }
    ~PlaylistWriter()
    {
        if (m_open) {
            sqlite3_exec(m_handle, "ROLLBACK;", nullptr, nullptr, nullptr);
        }
        sqlite3_close(m_handle);
    }
    PlaylistWriter(const PlaylistWriter &) = delete;
    PlaylistWriter &operator=(const PlaylistWriter &) = delete;

    void commit()
    {
        exec("COMMIT;");
        m_open = false;
    }

    void exec(const std::string &sql)
    {
        char *error = nullptr;
        if (sqlite3_exec(m_handle, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
            const std::string why = error ? error : sqlite3_errmsg(m_handle);
            sqlite3_free(error);
            throw std::runtime_error("engine: " + why);
        }
    }

    // Runs `sql` with `binds` (each an integer or a text), calling `row`
    // for every result row. Returns how many rows the statement changed.
    using Bind = std::variant<std::int64_t, std::string>;
    int run(const std::string &sql, const std::vector<Bind> &binds,
            const std::function<void(sqlite3_stmt *)> &row = nullptr)
    {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_handle, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            const std::string why = sqlite3_errmsg(m_handle);
            sqlite3_finalize(stmt);
            throw std::runtime_error("engine: " + why);
        }
        for (size_t i = 0; i < binds.size(); ++i) {
            const int at = static_cast<int>(i + 1);
            if (const auto *n = std::get_if<std::int64_t>(&binds[i])) {
                sqlite3_bind_int64(stmt, at, *n);
            } else {
                const auto &s = std::get<std::string>(binds[i]);
                sqlite3_bind_text(stmt, at, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT);
            }
        }
        int step = SQLITE_ROW;
        while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
            if (row) {
                row(stmt);
            }
        }
        const std::string why = sqlite3_errmsg(m_handle);
        sqlite3_finalize(stmt);
        if (step != SQLITE_DONE) {
            throw std::runtime_error("engine: " + why);
        }
        return sqlite3_changes(m_handle);
    }

    std::int64_t lastInsertId() const { return sqlite3_last_insert_rowid(m_handle); }

private:
    std::string m_file;
    sqlite3 *m_handle = nullptr;
    bool m_open = false;
};

struct PlaylistRow
{
    std::string title;
    std::int64_t parent = 0;
    std::int64_t next = 0;
};

// Every Playlist row with the path the reader spells for it.
struct PlaylistTree
{
    std::map<std::int64_t, PlaylistRow> rows;
    std::map<std::int64_t, std::string> spelled;

    std::vector<std::int64_t> at(const std::string &path) const
    {
        std::vector<std::int64_t> ids;
        for (const auto &[id, s] : spelled) {
            if (s == path) {
                ids.push_back(id);
            }
        }
        return ids;
    }

    // Whether `id` is `ancestor` or lies below it.
    bool within(std::int64_t id, std::int64_t ancestor) const
    {
        for (size_t steps = 0; id != 0 && steps <= rows.size(); ++steps) {
            if (id == ancestor) {
                return true;
            }
            const auto it = rows.find(id);
            if (it == rows.end()) {
                return false;
            }
            id = it->second.parent;
        }
        return false;
    }
};

PlaylistTree readPlaylistTree(PlaylistWriter &db)
{
    PlaylistTree tree;
    db.run("SELECT id, title, parentListId, nextListId FROM Playlist;", {}, [&](sqlite3_stmt *s) {
        const auto *title = reinterpret_cast<const char *>(sqlite3_column_text(s, 1));
        tree.rows[sqlite3_column_int64(s, 0)] =
            PlaylistRow{title ? title : "", sqlite3_column_int64(s, 2), sqlite3_column_int64(s, 3)};
    });
    for (const auto &[id, row] : tree.rows) {
        std::string path = row.title;
        std::int64_t parent = row.parent;
        for (size_t steps = 0; parent != 0; ++steps) {
            const auto it = tree.rows.find(parent);
            if (it == tree.rows.end() || steps > tree.rows.size()) {
                throw std::runtime_error("engine: playlist id=" + std::to_string(id)
                                         + " has a parent that does not exist or loops");
            }
            path = it->second.title + "/" + path;
            parent = it->second.parent;
        }
        tree.spelled.emplace(id, path);
    }
    return tree;
}

// The playlist row `id` of `tree`, with the path it spells (for messages),
// or a throw saying it is gone.
std::string spelledPathOfId(const PlaylistTree &tree, std::int64_t id)
{
    const auto it = tree.spelled.find(id);
    if (it == tree.spelled.end()) {
        throw std::runtime_error("engine: no playlist with id=" + std::to_string(id)
                                 + " any more (it was removed since it was looked up); open this page again and retry");
    }
    return it->second;
}

// The titles of `id` and of every playlist above it, top level first;
// empty for 0, the top level itself.
std::vector<std::string> titlesOf(const PlaylistTree &tree, std::int64_t id)
{
    std::vector<std::string> titles;
    for (size_t steps = 0; id != 0 && steps <= tree.rows.size(); ++steps) {
        const auto it = tree.rows.find(id);
        if (it == tree.rows.end()) {
            break;
        }
        titles.insert(titles.begin(), it->second.title);
        id = it->second.parent;
    }
    return titles;
}

// The playlists `titles` name, each level found among the children of
// the one above by its own title, never by cutting a spelling at its
// slashes: a title may hold a "/" (#324). Empty when a level is missing,
// more than one when two siblings share a title. {0} for no titles.
std::vector<std::int64_t> playlistsByTitles(const PlaylistTree &tree, const std::vector<std::string> &titles)
{
    std::vector<std::int64_t> level{0};
    for (const auto &title : titles) {
        std::vector<std::int64_t> next;
        for (const auto &[id, row] : tree.rows) {
            if (row.title == title && std::find(level.begin(), level.end(), row.parent) != level.end()) {
                next.push_back(id);
            }
        }
        level = std::move(next);
        if (level.empty()) {
            break;
        }
    }
    return level;
}

// Where renameEnginePlaylistById puts the playlist `subject` for `toTitles`:
// its own parent when the new place only swaps the last title, else the
// new parent the titles name. `parents` is what the titles find for a
// move (empty: missing, more than one: ambiguous, also when the parent's
// spelling names more than one playlist); for a rename in place it holds
// the old parent alone.
struct RenameTarget
{
    std::int64_t oldParent = 0;
    bool inPlace = true;
    std::vector<std::int64_t> parents;
    std::string parentPath;
    // How the titles were matched where they name no playlist themselves:
    // inPlace by the old parent's spelling only (#331), or the new parent
    // found by its spelling alone, an Engine folder chain A, B where the
    // titles say one folder "A/B" (a library made before #327).
    bool inPlaceBySpelling = false;
    bool parentBySpelling = false;
};

// `byTitlesOnly`: no spelling decides, and none makes a parent ambiguous.
RenameTarget renameTarget(const PlaylistTree &tree, std::int64_t subject, const std::vector<std::string> &toTitles,
                          bool byTitlesOnly = false)
{
    RenameTarget target;
    target.oldParent = tree.rows.at(subject).parent;
    const std::vector<std::string> parentTitles(
        toTitles.empty() ? std::vector<std::string>()
                          : std::vector<std::string>(toTitles.begin(), toTitles.end() - 1));
    target.parentPath = joinPlaylistPath(parentTitles, parentTitles.size());
    // The same parent by its titles, or (#331) by its spelling: a move to
    // a parent spelled like the old one is taken as staying in place, not
    // thrown at, since a caller with only a spelling cannot say which was
    // meant.
    const auto oldParentSpelled = tree.spelled.find(target.oldParent);
    const std::string oldParentPath = target.oldParent == 0                ? std::string()
                                      : oldParentSpelled == tree.spelled.end() ? std::string("\n")
                                                                               : oldParentSpelled->second;
    const bool sameTitles = titlesOf(tree, target.oldParent) == parentTitles;
    target.inPlace = sameTitles || (!byTitlesOnly && oldParentPath == target.parentPath);
    if (target.inPlace) {
        target.inPlaceBySpelling = !sameTitles;
        target.parents = {target.oldParent};
        return target;
    }
    target.parents = playlistsByTitles(tree, parentTitles);
    if (!parentTitles.empty() && !byTitlesOnly) {
        const std::vector<std::int64_t> spelled = tree.at(target.parentPath);
        if (target.parents.size() == 1 && spelled.size() > 1) {
            target.parents = spelled;
        } else if (target.parents.empty() && !spelled.empty()) {
            // Moved by its spelling before #324: the one folder spelled
            // so is the one meant, with titles cut differently. Two
            // spelled so are refused as ambiguous, not as missing.
            target.parents = spelled;
            target.parentBySpelling = spelled.size() == 1;
        }
    }
    return target;
}

// A linked list as Engine keeps one: each row's id and the id of the row
// after it, 0 after the last. The ids from the head in order when the
// walk is whole (one head, no loop, no pointer outside the list, every
// row reached), nullopt when it is not.
std::optional<std::vector<std::int64_t>> walkChain(const std::map<std::int64_t, std::int64_t> &nextOf)
{
    std::vector<std::int64_t> order;
    if (nextOf.empty()) {
        return order;
    }
    std::set<std::int64_t> pointedAt;
    for (const auto &[id, next] : nextOf) {
        pointedAt.insert(next);
    }
    std::optional<std::int64_t> head;
    for (const auto &[id, next] : nextOf) {
        if (!pointedAt.count(id)) {
            if (head) {
                return std::nullopt;
            }
            head = id;
        }
    }
    if (!head) {
        return std::nullopt;
    }
    std::set<std::int64_t> seen;
    for (std::int64_t at = *head; at != 0;) {
        const auto it = nextOf.find(at);
        if (it == nextOf.end() || !seen.insert(at).second) {
            return std::nullopt;
        }
        order.push_back(at);
        at = it->second;
    }
    if (order.size() != nextOf.size()) {
        return std::nullopt;
    }
    return order;
}

// The children of `parentId` (0: the root playlists) in their order.
// Throws when their nextListId chain does not walk.
std::vector<std::int64_t> siblingsInOrder(const PlaylistTree &tree, std::int64_t parentId)
{
    std::map<std::int64_t, std::int64_t> nextOf;
    for (const auto &[id, row] : tree.rows) {
        if (row.parent == parentId) {
            nextOf[id] = row.next;
        }
    }
    auto order = walkChain(nextOf);
    if (!order) {
        throw std::runtime_error("engine: the playlists under parent id=" + std::to_string(parentId)
                                 + " do not form one chain");
    }
    return *order;
}

struct ListEntry
{
    std::int64_t trackId;
    std::int64_t next;
};

std::map<std::int64_t, ListEntry> listEntries(PlaylistWriter &db, std::int64_t listId)
{
    std::map<std::int64_t, ListEntry> out;
    db.run("SELECT id, trackId, nextEntityId FROM PlaylistEntity WHERE listId = ?;", {listId}, [&](sqlite3_stmt *s) {
        out[sqlite3_column_int64(s, 0)] = ListEntry{sqlite3_column_int64(s, 1), sqlite3_column_int64(s, 2)};
    });
    return out;
}

// A list's track ids in chain order, or nullopt when the chain is broken.
std::optional<std::vector<std::int64_t>> listInOrder(const std::map<std::int64_t, ListEntry> &entries)
{
    std::map<std::int64_t, std::int64_t> nextOf;
    for (const auto &[id, e] : entries) {
        nextOf[id] = e.next;
    }
    const auto order = walkChain(nextOf);
    if (!order) {
        return std::nullopt;
    }
    std::vector<std::int64_t> tracks;
    tracks.reserve(order->size());
    for (const std::int64_t id : *order) {
        tracks.push_back(entries.at(id).trackId);
    }
    return tracks;
}

// lastEditTime as libdjinterop writes it (date::format("%F %T") of a
// system_clock time: UTC, nanoseconds).
std::string engineEditTime()
{
    const auto now = std::chrono::system_clock::now();
    const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           now - std::chrono::floor<std::chrono::seconds>(now))
                           .count();
    std::string fraction = std::to_string(nanos);
    fraction.insert(0, 9 - std::min<size_t>(9, fraction.size()), '0');
    return utcTimestamp(now, "%Y-%m-%d %H:%M:%S") + "." + fraction;
}

}  // namespace

std::vector<std::int64_t> enginePlaylistIdsAtPath(const std::string &engineLibraryPath, const std::string &playlistPath)
{
    PlaylistWriter db(engineLibraryPath);
    return readPlaylistTree(db).at(playlistPath);
}

std::vector<std::string> enginePlaylistTitlesOfId(const std::string &engineLibraryPath, std::int64_t playlistId)
{
    PlaylistWriter db(engineLibraryPath);
    const PlaylistTree tree = readPlaylistTree(db);
    spelledPathOfId(tree, playlistId);  // throws when the id is gone
    return titlesOf(tree, playlistId);
}

std::vector<std::string> enginePlaylistPathsBelowId(const std::string &engineLibraryPath, std::int64_t playlistId)
{
    PlaylistWriter db(engineLibraryPath);
    const PlaylistTree tree = readPlaylistTree(db);
    spelledPathOfId(tree, playlistId);  // throws when the id is gone
    std::vector<std::string> below;
    for (const auto &[id, spelled] : tree.spelled) {
        if (id != playlistId && tree.within(id, playlistId)) {
            below.push_back(spelled);
        }
    }
    return below;
}

std::vector<std::int64_t> enginePlaylistIdsByTitles(const std::string &engineLibraryPath, const std::vector<std::string> &titles)
{
    if (titles.empty()) {
        return {};
    }
    PlaylistWriter db(engineLibraryPath);
    return playlistsByTitles(readPlaylistTree(db), titles);
}

std::int64_t resolveEnginePlaylistId(const std::string &engineLibraryPath, const std::vector<std::string> &titles)
{
    const std::string spelled = joinPlaylistPath(titles, titles.size());
    if (titles.empty()) {
        throw std::runtime_error("engine: no titles to find a playlist by; name the playlist by at least one title");
    }
    PlaylistWriter db(engineLibraryPath);
    const auto ids = playlistsByTitles(readPlaylistTree(db), titles);
    if (ids.empty()) {
        throw std::runtime_error("engine: no playlist \"" + spelled
                                 + "\" (it may have been renamed or removed since it was read); open this page again "
                                   "and retry");
    }
    if (ids.size() > 1) {
        throw std::runtime_error("engine: " + std::to_string(ids.size()) + " playlists are titled \"" + spelled
                                 + "\" in one folder; refusing to pick one. Rename one of them in Engine DJ, then "
                                   "open this page again");
    }
    return ids.front();
}

int deleteEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId)
{
    requireLookableDatabase(engineLibraryPath);
    auto db = djinterop::engine::load_database(engineLibraryPath);
    // The playlist by its id: its titles from the top, each level found by
    // title among the children of the one above (m.db keeps titles unique
    // within a parent), never by cutting a spelled path at its slashes.
    std::vector<std::string> titles;
    {
        PlaylistWriter reader(engineLibraryPath);
        const PlaylistTree tree = readPlaylistTree(reader);
        spelledPathOfId(tree, playlistId);
        titles = titlesOf(tree, playlistId);
    }
    // m.db keeps (title, parentListId) unique (UNIQUE(title, parentListId)),
    // so each level's title names one playlist and the walk lands on the row.
    std::optional<djinterop::playlist> top;
    {
        std::vector<djinterop::playlist> level = db.root_playlists();
        for (size_t depth = 0; depth < titles.size(); ++depth) {
            std::optional<djinterop::playlist> match;
            for (const auto &pl : level) {
                if (pl.name() == titles[depth]) {
                    match = pl;
                    break;
                }
            }
            if (!match) {
                throw std::runtime_error("engine: playlist id=" + std::to_string(playlistId)
                                         + " is not where its titles say; open this page again and retry");
            }
            top = match;
            level = match->children();
        }
    }
    if (!top) {
        throw std::runtime_error("engine: no playlist id=" + std::to_string(playlistId) + " to delete");
    }
    // Children before parents, so each playlist is removed after
    // everything below it.
    std::vector<djinterop::playlist> order;
    std::vector<djinterop::playlist> pending{*top};
    while (!pending.empty()) {
        djinterop::playlist pl = pending.back();
        pending.pop_back();
        order.push_back(pl);
        for (const auto &child : pl.children()) {
            pending.push_back(child);
        }
    }
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        it->clear_tracks();
        db.remove_playlist(*it);
    }
    {
        PlaylistWriter reader(engineLibraryPath);
        if (readPlaylistTree(reader).rows.count(playlistId)) {
            throw std::runtime_error("engine: playlist id=" + std::to_string(playlistId)
                                     + " is still there after deleting it");
        }
    }
    // No entry may be left naming a playlist that is gone.
    const std::string file = pathToUtf8(pathFromUtf8(engineLibraryPath) / "Database2" / "m.db");
    sqlite3 *handle = nullptr;
    if (sqlite3_open_v2(file.c_str(), &handle, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_busy_timeout(handle, 5000);
        sqlite3_stmt *stmt = nullptr;
        int orphans = 0;
        if (sqlite3_prepare_v2(handle, "SELECT count(*) FROM PlaylistEntity WHERE listId NOT IN (SELECT id FROM Playlist);", -1,
                               &stmt, nullptr)
                == SQLITE_OK
            && sqlite3_step(stmt) == SQLITE_ROW) {
            orphans = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
        sqlite3_close(handle);
        if (orphans > 0) {
            throw std::runtime_error("engine: " + std::to_string(orphans) + " playlist entries left without a playlist");
        }
    } else {
        sqlite3_close(handle);
    }
    return static_cast<int>(order.size());
}

std::int64_t createEnginePlaylist(const std::string &engineLibraryPath, const std::vector<std::string> &parts,
                                  bool spellingMayRepeat)
{
    const std::string playlistPath = joinPlaylistPath(parts, parts.size());
    if (parts.empty()) {
        throw std::runtime_error("engine: no playlist titles to create");
    }
    for (const auto &title : parts) {
        if (title.empty()) {
            throw std::runtime_error("engine: \"" + playlistPath + "\" is not a playlist path (an empty title)");
        }
        refuseUnwritableTitle(title, playlistPath);
    }
    PlaylistWriter db(engineLibraryPath);
    const PlaylistTree tree = readPlaylistTree(db);

    // Everything checked before the first row is written. Each level is
    // found by its parent and its own title, never by cutting a spelling
    // at its slashes: a title may hold a "/" (#327). The spelling still
    // has to stay unique, since every other edit finds playlists by it.
    std::int64_t parent = 0;
    size_t firstMissing = parts.size();
    for (size_t i = 0; i < parts.size(); ++i) {
        const std::string prefix = joinPlaylistPath(parts, i + 1);
        // A caller that finds every playlist by its titles (#347) may
        // create beside a different playlist that spells the same: only
        // the same title in the same folder counts then.
        const auto spelled = spellingMayRepeat ? std::vector<std::int64_t>{} : tree.at(prefix);
        if (i + 1 == parts.size() && !spelled.empty()) {
            throw std::runtime_error("engine: \"" + playlistPath + "\" already exists");
        }
        if (firstMissing < parts.size()) {
            // An ancestor is about to be created, yet something already
            // reads as this prefix (a title with a "/" in it): afterwards
            // two playlists would spell it.
            if (!spelled.empty()) {
                throw std::runtime_error("engine: creating \"" + playlistPath + "\" would make \"" + prefix
                                         + "\" name two playlists");
            }
            continue;
        }
        // A node with this title that also holds tracks is reused as the
        // parent, as before: Engine allows a playlist to be both.
        std::vector<std::int64_t> ids;
        for (const auto &[id, row] : tree.rows) {
            if (row.parent == parent && row.title == parts[i]) {
                ids.push_back(id);
            }
        }
        if (ids.size() > 1 || spelled.size() > 1) {
            throw std::runtime_error("engine: " + std::to_string(std::max(ids.size(), spelled.size()))
                                     + " playlists spell \"" + prefix + "\"; refusing to create below it");
        }
        if (ids.empty() && !spelled.empty()) {
            throw std::runtime_error("engine: creating \"" + playlistPath + "\" would make \"" + prefix
                                     + "\" name two playlists");
        }
        if (spellingMayRepeat && i + 1 == parts.size() && !ids.empty()) {
            throw std::runtime_error("engine: \"" + playlistPath + "\" already exists");
        }
        if (ids.empty()) {
            firstMissing = i;
        } else {
            parent = ids.front();
        }
    }

    // The row create_root_playlist and create_sub_playlist insert:
    // nextListId 0 makes it the last of its siblings, and Engine's insert
    // triggers point the previous last one at it.
    const std::string editTime = engineEditTime();
    std::vector<std::int64_t> created;
    for (size_t i = firstMissing; i < parts.size(); ++i) {
        db.run("INSERT INTO Playlist (title, parentListId, isPersisted, nextListId, lastEditTime, "
               "isExplicitlyExported) VALUES (?, ?, 1, 0, ?, 1);",
               {parts[i], parent, editTime});
        parent = db.lastInsertId();
        created.push_back(parent);
    }

    const PlaylistTree after = readPlaylistTree(db);
    for (size_t i = firstMissing; i < parts.size(); ++i) {
        const std::string prefix = joinPlaylistPath(parts, i + 1);
        const auto ids = spellingMayRepeat
                             ? playlistsByTitles(after, std::vector<std::string>(parts.begin(), parts.begin() + static_cast<std::ptrdiff_t>(i + 1)))
                             : after.at(prefix);
        if (ids.size() != 1 || ids.front() != created[i - firstMissing]) {
            throw std::runtime_error("engine: \"" + prefix + "\" does not read back as the playlist just created");
        }
        const auto siblings = siblingsInOrder(after, after.rows.at(ids.front()).parent);
        if (siblings.empty() || siblings.back() != ids.front()) {
            throw std::runtime_error("engine: \"" + prefix + "\" is not last among its siblings after creating it");
        }
    }
    db.commit();
    return created.back();
}

bool renameEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId,
                              const std::vector<std::string> &toTitles, std::vector<std::string> *notes,
                              bool spellingMayRepeat)
{
    if (toTitles.empty()) {
        throw std::runtime_error("engine: no titles to rename playlist id=" + std::to_string(playlistId) + " to");
    }
    const std::string toPath = joinPlaylistPath(toTitles, toTitles.size());
    for (const auto &title : toTitles) {
        if (title.empty()) {
            throw std::runtime_error("engine: \"" + toPath + "\" is not a playlist path (an empty title)");
        }
    }
    refuseUnwritableTitle(toTitles.back(), toPath);
    PlaylistWriter db(engineLibraryPath);
    const PlaylistTree tree = readPlaylistTree(db);

    const std::int64_t subject = playlistId;
    const std::string fromPath = spelledPathOfId(tree, subject);
    // By the row, not by spelling: another playlist may spell the same path
    // (a root "A/B" beside the folder chain A, B).
    if (titlesOf(tree, subject) == toTitles) {
        return false;
    }
    // Another row already spelling the new path is refused too, though by
    // id it could be told apart: the GUI and Sync still find playlists by
    // their spelled path, and would then refuse to edit either as
    // ambiguous. Until #324 has moved them to ids, do not make that state.
    for (const std::int64_t other : tree.at(toPath)) {
        if (other != subject && !spellingMayRepeat) {
            throw std::runtime_error("engine: cannot rename \"" + fromPath + "\" to \"" + toPath
                                     + "\": another playlist already spells that path, and Seabass would then find two "
                                       "of them by it. Choose another name, or rename or move the other one first");
        }
    }
    // A new place that only swaps the last title keeps the playlist in its
    // own parent, found by the row's parent link. Resolving that parent
    // again by its path would throw where another playlist spells the
    // same path, a root playlist titled "P/Q" beside the folder chain
    // P, Q (#331); renaming in place keeps the parent, so it has no need to.
    // A move: the new parent is the one playlist its titles name, found
    // level by level, and its spelling must name it alone (#324).
    const RenameTarget target = renameTarget(tree, subject, toTitles, spellingMayRepeat);
    const std::int64_t oldParent = target.oldParent;
    if (target.parents.empty()) {
        throw std::runtime_error("engine: no playlist \"" + target.parentPath + "\" to move \"" + fromPath
                                 + "\" into; create that folder first");
    }
    if (target.parents.size() > 1) {
        throw std::runtime_error("engine: " + std::to_string(target.parents.size()) + " playlists spell \""
                                 + target.parentPath + "\"; refusing to pick one");
    }
    const std::int64_t newParent = target.parents.front();
    if (newParent == tree.rows.at(subject).parent && tree.rows.at(subject).title == toTitles.back()) {
        return false;
    }
    for (const auto &[id, row] : tree.rows) {
        if (id != subject && row.parent == newParent && row.title == toTitles.back()) {
            throw std::runtime_error("engine: cannot rename \"" + fromPath + "\": \"" + toPath
                                     + "\" already exists");
        }
    }
    const auto note = [notes](const std::string &line) {
        if (notes) {
            notes->push_back(line);
        } else {
            std::cerr << "note: engine: " << line << "\n";
        }
    };
    if (target.inPlaceBySpelling) {
        note("\"" + toPath + "\" keeps the parent of \"" + fromPath
             + "\", spelled the same with its titles cut differently; renamed in place");
    }
    if (target.parentBySpelling) {
        note("Engine spells the folder \"" + target.parentPath + "\" with different titles than asked; moved \""
             + fromPath + "\" into the one folder spelled so");
    }
    if (!target.inPlace && tree.within(newParent, subject)) {
        throw std::runtime_error("engine: cannot move \"" + fromPath + "\" into itself (\"" + toPath + "\")");
    }
    // Its children are respelled under the new path; none of those
    // spellings may already belong to a playlist outside it.
    for (const auto &[id, spelled] : tree.spelled) {
        if (spellingMayRepeat || id == subject || !tree.within(id, subject)) {
            continue;
        }
        const std::string respelled = toPath + spelled.substr(fromPath.size());
        for (const std::int64_t other : tree.at(respelled)) {
            if (!tree.within(other, subject)) {
                throw std::runtime_error("engine: renaming \"" + fromPath + "\" to \"" + toPath + "\" would make \""
                                         + respelled + "\" name two playlists");
            }
        }
    }

    const auto entriesBefore = listInOrder(listEntries(db, subject));
    const std::int64_t oldNext = tree.rows.at(subject).next;
    const std::string editTime = engineEditTime();
    if (newParent == oldParent) {
        db.run("UPDATE Playlist SET title = ?, lastEditTime = ? WHERE id = ?;", {toTitles.back(), editTime, subject});
    } else {
        // libdjinterop's playlist_table::update for a changed parent, with
        // nextListId 0 (Engine has no UPDATE trigger for this): detach the
        // row (its nextListId made negative, clear of the unique
        // (parentListId, nextListId)), point its old predecessor at its
        // old successor, point the new parent's last child at it, then
        // move it with nextListId 0.
        db.run("UPDATE Playlist SET nextListId = -(1 + nextListId) WHERE id = ?;", {subject});
        db.run("UPDATE Playlist SET nextListId = ? WHERE nextListId = ? AND parentListId = ?;",
               {oldNext, subject, oldParent});
        db.run("UPDATE Playlist SET nextListId = ? WHERE nextListId = 0 AND parentListId = ?;", {subject, newParent});
        db.run("UPDATE Playlist SET title = ?, parentListId = ?, nextListId = 0, lastEditTime = ? WHERE id = ?;",
               {toTitles.back(), newParent, editTime, subject});
    }

    const PlaylistTree after = readPlaylistTree(db);
    const auto readBack = after.rows.find(subject);
    if (readBack == after.rows.end() || readBack->second.title != toTitles.back() || readBack->second.parent != newParent) {
        throw std::runtime_error("engine: \"" + fromPath + "\" does not read back as \"" + toPath + "\" after renaming it");
    }
    const auto newSiblings = siblingsInOrder(after, newParent);
    siblingsInOrder(after, oldParent);
    if (newParent != oldParent && (newSiblings.empty() || newSiblings.back() != subject)) {
        throw std::runtime_error("engine: \"" + toPath + "\" is not last in its new folder after moving it");
    }
    if (listInOrder(listEntries(db, subject)) != entriesBefore) {
        throw std::runtime_error("engine: the entries of \"" + toPath + "\" changed while renaming it");
    }
    db.commit();
    return true;
}

bool moveEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId, std::int64_t newParentId,
                            std::optional<std::int64_t> beforeId)
{
    PlaylistWriter db(engineLibraryPath);
    const PlaylistTree tree = readPlaylistTree(db);
    const std::int64_t subject = playlistId;
    const auto self = tree.rows.find(subject);
    if (self == tree.rows.end()) {
        throw std::invalid_argument("engine: no playlist with id " + std::to_string(subject) + " to move");
    }
    const std::string fromPath = spelledPathOfId(tree, subject);
    const std::int64_t oldParent = self->second.parent;
    std::string parentPath;
    if (newParentId != 0) {
        if (!tree.rows.contains(newParentId)) {
            throw std::invalid_argument("engine: no folder with id " + std::to_string(newParentId) + " to move \""
                                        + fromPath + "\" into");
        }
        parentPath = spelledPathOfId(tree, newParentId);
        if (tree.within(newParentId, subject)) {
            throw std::invalid_argument("engine: cannot move \"" + fromPath + "\" into itself (\"" + parentPath + "\")");
        }
        // Engine has no folder type: a folder is a playlist with children.
        // A playlist with no children that holds tracks is a playlist; one
        // that holds nothing may be a folder made empty, or new.
        bool hasChildren = false;
        for (const auto &[id, row] : tree.rows) {
            hasChildren = hasChildren || row.parent == newParentId;
        }
        if (!hasChildren && !listEntries(db, newParentId).empty()) {
            throw std::invalid_argument("engine: \"" + parentPath + "\" is a playlist, not a folder");
        }
    }
    if (beforeId && *beforeId == subject) {
        throw std::invalid_argument("engine: \"" + fromPath + "\" cannot go before itself");
    }
    const std::string title = self->second.title;
    if (newParentId != oldParent) {
        for (const auto &[id, row] : tree.rows) {
            if (id != subject && row.parent == newParentId && row.title == title) {
                throw std::invalid_argument("engine: \"" + title + "\" is already in \""
                                            + (newParentId == 0 ? std::string("the top level") : parentPath) + "\"");
            }
        }
    }
    std::vector<std::int64_t> wanted;
    for (const std::int64_t id : siblingsInOrder(tree, newParentId)) {
        if (id != subject) {
            wanted.push_back(id);
        }
    }
    auto at = wanted.end();
    if (beforeId) {
        at = std::find(wanted.begin(), wanted.end(), *beforeId);
        if (at == wanted.end()) {
            throw std::invalid_argument("engine: the playlist to place \"" + fromPath
                                        + "\" before is not in that folder");
        }
    }
    wanted.insert(at, subject);
    if (newParentId == oldParent && siblingsInOrder(tree, oldParent) == wanted) {
        return false;
    }
    const std::string toPath = newParentId == 0 ? title : joinPlaylistPath({parentPath, title}, 2);
    if (newParentId != oldParent) {
        // The playlist and its children are respelled under the new path;
        // none of those spellings may already belong to another playlist.
        for (const auto &[id, spelled] : tree.spelled) {
            if (!tree.within(id, subject)) {
                continue;
            }
            const std::string respelled = toPath + spelled.substr(fromPath.size());
            for (const std::int64_t other : tree.at(respelled)) {
                if (!tree.within(other, subject)) {
                    throw std::invalid_argument("engine: moving \"" + fromPath + "\" would make \"" + respelled
                                                + "\" name two playlists");
                }
            }
        }
    }

    std::vector<std::int64_t> leftBehind;
    if (newParentId != oldParent) {
        for (const std::int64_t id : siblingsInOrder(tree, oldParent)) {
            if (id != subject) {
                leftBehind.push_back(id);
            }
        }
    }
    const auto entriesBefore = listInOrder(listEntries(db, subject));
    const std::int64_t oldNext = self->second.next;
    const std::int64_t newNext = beforeId ? *beforeId : 0;
    // As renameEnginePlaylistById, with a place in the chain: detach the
    // row (its nextListId made negative, clear of the unique
    // (parentListId, nextListId)), point its old predecessor at its old
    // successor, point the row before the new place at it, then set its
    // parent and successor. Engine has no UPDATE trigger for this.
    db.run("UPDATE Playlist SET nextListId = -(1 + nextListId) WHERE id = ?;", {subject});
    db.run("UPDATE Playlist SET nextListId = ? WHERE nextListId = ? AND parentListId = ?;", {oldNext, subject, oldParent});
    db.run("UPDATE Playlist SET nextListId = ? WHERE nextListId = ? AND parentListId = ? AND id <> ?;",
           {subject, newNext, newParentId, subject});
    db.run("UPDATE Playlist SET parentListId = ?, nextListId = ?, lastEditTime = ? WHERE id = ?;",
           {newParentId, newNext, engineEditTime(), subject});

    const PlaylistTree after = readPlaylistTree(db);
    if (siblingsInOrder(after, newParentId) != wanted
        || (newParentId != oldParent && siblingsInOrder(after, oldParent) != leftBehind)) {
        throw std::runtime_error("engine: \"" + fromPath + "\" does not read back in its new place after moving it");
    }
    if (listInOrder(listEntries(db, subject)) != entriesBefore) {
        throw std::runtime_error("engine: the entries of \"" + fromPath + "\" changed while moving it");
    }
    db.commit();
    return true;
}

std::optional<std::vector<EngineSibling>> engineChildrenInOrder(const std::string &engineLibraryPath,
                                                                std::int64_t parentId)
{
    PlaylistWriter db(engineLibraryPath);
    const PlaylistTree tree = readPlaylistTree(db);
    std::map<std::int64_t, std::int64_t> nextOf;
    for (const auto &[id, row] : tree.rows) {
        if (row.parent == parentId) {
            nextOf[id] = row.next;
        }
    }
    const auto order = walkChain(nextOf);
    if (!order) {
        return std::nullopt;
    }
    std::vector<EngineSibling> out;
    out.reserve(order->size());
    for (const std::int64_t id : *order) {
        out.push_back({id, tree.rows.at(id).title});
    }
    return out;
}

bool reorderEnginePlaylistSiblings(const std::string &engineLibraryPath, std::int64_t parentId,
                                   const std::vector<std::int64_t> &orderedIds)
{
    PlaylistWriter db(engineLibraryPath);
    const PlaylistTree tree = readPlaylistTree(db);
    // Throws on a chain that does not walk, before anything is written.
    const std::vector<std::int64_t> now = siblingsInOrder(tree, parentId);
    std::vector<std::int64_t> sortedNow = now;
    std::vector<std::int64_t> sortedWanted = orderedIds;
    std::sort(sortedNow.begin(), sortedNow.end());
    std::sort(sortedWanted.begin(), sortedWanted.end());
    if (sortedNow != sortedWanted) {
        throw std::invalid_argument("engine: a new order must hold every playlist under parent id="
                                    + std::to_string(parentId) + " once, and nothing else");
    }
    if (now == orderedIds) {
        return false;
    }
    std::map<std::int64_t, std::optional<std::vector<std::int64_t>>> entriesBefore;
    for (const std::int64_t id : now) {
        entriesBefore[id] = listInOrder(listEntries(db, id));
    }
    int step = 0;
    const auto stepDone = [&step] {
        ++step;
        if (const auto &hook = engineRelinkStepForTesting()) {
            hook(step);
        }
    };
    // Every link of the level detached first: -(1 + next) keeps them
    // apart from each other (0 becomes -1, an id -(1 + id)) and from every
    // link set below, so the UNIQUE (parentListId, nextListId) holds at
    // each statement.
    db.run("UPDATE Playlist SET nextListId = -(1 + nextListId) WHERE parentListId = ?;", {parentId});
    stepDone();
    const std::string editTime = engineEditTime();
    for (std::size_t i = 0; i < orderedIds.size(); ++i) {
        const std::int64_t id = orderedIds[i];
        const std::int64_t next = i + 1 < orderedIds.size() ? orderedIds[i + 1] : 0;
        if (tree.rows.at(id).next == next) {
            db.run("UPDATE Playlist SET nextListId = ? WHERE id = ?;", {next, id});
        } else {
            db.run("UPDATE Playlist SET nextListId = ?, lastEditTime = ? WHERE id = ?;", {next, editTime, id});
        }
        stepDone();
    }
    const PlaylistTree after = readPlaylistTree(db);
    if (siblingsInOrder(after, parentId) != orderedIds) {
        throw std::runtime_error("engine: the playlists under parent id=" + std::to_string(parentId)
                                 + " do not read back in their new order");
    }
    for (const std::int64_t id : orderedIds) {
        if (after.rows.at(id).parent != parentId || after.rows.at(id).title != tree.rows.at(id).title
            || listInOrder(listEntries(db, id)) != entriesBefore.at(id)) {
            throw std::runtime_error("engine: \"" + spelledPathOfId(after, id)
                                     + "\" changed beyond its place while reordering its folder");
        }
    }
    db.commit();
    return true;
}

namespace
{

// The databaseUuid a playlist entry for `trackId` carries: the track's
// originDatabaseUuid when it has one, else the library's own (the one
// Information row's). The player resolves an entry by (databaseUuid,
// trackId) against the tracks' (originDatabaseUuid, originTrackId), and
// the two uuids need not be the same. WHALESHARK3 is a Seabass restore of
// WHALESHARK: its tracks carry WHALESHARK's library uuid (fb65ee77...) as
// their origin, the restore kept Information.uuid as well, and something
// since (most likely the Prime 4, meeting a second stick with a library
// uuid it already knew) renewed the stick's Information.uuid to another
// (52f6b8cd...) while the tracks' origin stayed. An entry written with the
// stick's uuid was then invisible on the player: "50th Opening" showed
// empty, its 8 entries and the 112 others Seabass had written carrying
// 52f6b8cd, against 1570 entries the player and Engine DJ wrote with the
// tracks' fb65ee77. In a library made on the stick the two are the same.
//
// Engine's own triggers fill an empty origin with the library's uuid and
// the row's id (trigger_after_insert_Track_fix_origin and its update
// twin), so a track naming no origin is only met in a library without
// them; the fallback is for that.
//
// trackId stays the Track row's id, as libdjinterop and Engine DJ write
// it. Whether the player matches it against id or originTrackId the data
// cannot tell: on WHALESHARK3 the two are equal for all 1359 tracks.
std::string entityUuidFor(PlaylistWriter &db, std::int64_t trackId)
{
    bool hasOrigin = false;
    db.run("PRAGMA table_info(Track);", {}, [&](sqlite3_stmt *s) {
        const auto *name = reinterpret_cast<const char *>(sqlite3_column_text(s, 1));
        hasOrigin = hasOrigin || (name != nullptr && std::string(name) == "originDatabaseUuid");
    });
    if (hasOrigin) {
        std::string origin;
        db.run("SELECT originDatabaseUuid FROM Track WHERE id = ?;", {trackId}, [&](sqlite3_stmt *s) {
            const auto *u = reinterpret_cast<const char *>(sqlite3_column_text(s, 0));
            origin = u ? u : "";
        });
        if (!origin.empty()) {
            return origin;
        }
    }
    std::vector<std::string> uuids;
    db.run("SELECT uuid FROM Information;", {}, [&](sqlite3_stmt *s) {
        const auto *u = reinterpret_cast<const char *>(sqlite3_column_text(s, 0));
        uuids.emplace_back(u ? u : "");
    });
    if (uuids.size() != 1 || uuids.front().empty()) {
        throw std::runtime_error("engine: the library has " + std::to_string(uuids.size())
                                 + " Information rows, not one with a uuid, and track id=" + std::to_string(trackId)
                                 + " names no origin; refusing to add playlist entries");
    }
    return uuids.front();
}

// Where insertEntry puts a track: after an anchor (appended when there is
// none or it is not a member), or first.
enum class Placement { AfterAnchor, AtStart };

bool insertEntry(const std::string &engineLibraryPath, std::int64_t listId, std::int64_t trackId, Placement placement,
                 std::optional<std::int64_t> afterTrackId)
{
    PlaylistWriter db(engineLibraryPath);
    const std::string playlistPath = spelledPathOfId(readPlaylistTree(db), listId);
    bool trackExists = false;
    db.run("SELECT 1 FROM Track WHERE id = ?;", {trackId}, [&](sqlite3_stmt *) { trackExists = true; });
    if (!trackExists) {
        throw std::runtime_error("engine: no track id=" + std::to_string(trackId));
    }
    const std::string entryUuid = entityUuidFor(db, trackId);

    const auto entries = listEntries(db, listId);
    const auto before = listInOrder(entries);
    if (!before) {
        throw std::runtime_error("engine: the entries of \"" + playlistPath
                                 + "\" do not form one chain; refusing to insert into it");
    }
    for (const auto &[id, e] : entries) {
        if (e.trackId == trackId) {
            return false;
        }
    }
    // The anchor's entry when the anchor is in the list; otherwise the
    // track is appended.
    std::optional<ListEntry> anchor;
    if (placement == Placement::AfterAnchor && afterTrackId) {
        for (const auto &[id, e] : entries) {
            if (e.trackId == *afterTrackId) {
                anchor = e;
                break;
            }
        }
    }
    // First: the new entry points at the head, the entry no other entry
    // points at (0 in an empty list, which is an append). Nothing pointed
    // at the head, so the UPDATE below finds no row, which is right: the
    // new entry is the head now.
    std::int64_t head = 0;
    if (placement == Placement::AtStart) {
        std::set<std::int64_t> pointedAt;
        for (const auto &[id, e] : entries) {
            pointedAt.insert(e.next);
        }
        for (const auto &[id, e] : entries) {
            if (!pointedAt.count(id)) {
                head = id;
                break;
            }
        }
    }
    // playlist_entity_table::add's two statements: the new entry takes
    // the anchor's old next (0 to append, the head to go first), and the
    // one entry that pointed there (the anchor, or the last entry; none
    // for the head) now points at the new one.
    const std::int64_t next = placement == Placement::AtStart ? head : anchor ? anchor->next : 0;
    db.run("INSERT INTO PlaylistEntity (listId, trackId, databaseUuid, nextEntityId, membershipReference) "
           "VALUES (?, ?, ?, ?, 0);",
           {listId, trackId, entryUuid, next});
    const std::int64_t added = db.lastInsertId();
    db.run("UPDATE PlaylistEntity SET nextEntityId = ? WHERE listId = ? AND nextEntityId = ? AND id <> ?;",
           {added, listId, next, added});

    std::vector<std::int64_t> expected = *before;
    if (placement == Placement::AtStart) {
        expected.insert(expected.begin(), trackId);
    } else if (anchor) {
        expected.insert(std::find(expected.begin(), expected.end(), *afterTrackId) + 1, trackId);
    } else {
        expected.push_back(trackId);
    }
    if (listInOrder(listEntries(db, listId)) != expected) {
        throw std::runtime_error("engine: \"" + playlistPath
                                 + "\" does not read back in the order asked after adding track id="
                                 + std::to_string(trackId));
    }
    db.commit();
    return true;
}

}  // namespace

bool insertIntoEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId, std::int64_t trackId,
                                  std::optional<std::int64_t> afterTrackId)
{
    return insertEntry(engineLibraryPath, playlistId, trackId, Placement::AfterAnchor, afterTrackId);
}

bool insertAtStartOfEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t playlistId,
                                       std::int64_t trackId)
{
    return insertEntry(engineLibraryPath, playlistId, trackId, Placement::AtStart, std::nullopt);
}

bool removeFromEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t listId,
                              std::int64_t trackId)
{
    PlaylistWriter db(engineLibraryPath);
    const std::string playlistPath = spelledPathOfId(readPlaylistTree(db), listId);
    bool trackExists = false;
    db.run("SELECT 1 FROM Track WHERE id = ?;", {trackId}, [&](sqlite3_stmt *) { trackExists = true; });
    if (!trackExists) {
        throw std::runtime_error("engine: no track id=" + std::to_string(trackId));
    }

    const auto before = listInOrder(listEntries(db, listId));
    if (!before) {
        throw std::runtime_error("engine: the entries of \"" + playlistPath
                                 + "\" do not form one chain; refusing to remove from it");
    }
    std::vector<std::int64_t> expected = *before;
    std::erase(expected, trackId);
    if (expected.size() == before->size()) {
        return false;
    }
    // By the entry's track, not its own id (see the header). Engine's
    // trigger_before_delete_PlaylistEntity points the entry before each
    // deleted one at the entry after it.
    db.run("DELETE FROM PlaylistEntity WHERE listId = ? AND trackId = ?;", {listId, trackId});

    const auto after = listInOrder(listEntries(db, listId));
    if (!after) {
        throw std::runtime_error("engine: the entries of \"" + playlistPath
                                 + "\" do not form one chain after removing track id=" + std::to_string(trackId));
    }
    if (std::find(after->begin(), after->end(), trackId) != after->end()) {
        throw std::runtime_error("engine: track id=" + std::to_string(trackId) + " is still in \"" + playlistPath
                                 + "\" after removing it");
    }
    if (*after != expected) {
        throw std::runtime_error("engine: \"" + playlistPath
                                 + "\" does not read back in its old order after removing track id="
                                 + std::to_string(trackId));
    }
    db.commit();
    return true;
}

std::vector<std::int64_t> engineTrackIdsInPlaylistById(const std::string &engineLibraryPath, std::int64_t listId)
{
    PlaylistWriter db(engineLibraryPath);
    const std::string playlistPath = spelledPathOfId(readPlaylistTree(db), listId);
    const auto order = listInOrder(listEntries(db, listId));
    if (!order) {
        throw std::runtime_error("engine: the entries of \"" + playlistPath + "\" do not form one chain");
    }
    return *order;
}

std::vector<std::int64_t> engineTrackIdsInPlaylistById(const std::string &engineLibraryPath, std::int64_t listId,
                                                       ReadFor purpose)
{
    if (purpose == ReadFor::Writing) {
        return engineTrackIdsInPlaylistById(engineLibraryPath, listId);
    }
    // From the shared read copy when a read would write beside m.db (#110).
    const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath, StickDatabaseRead::IfNoCopy::Make, purpose);
    bool flat = false;
    sqlite3 *db = openEngineDbReadOnly(read, flat);
    if (db == nullptr) {
        throw std::runtime_error("engine: could not read the playlists of " + engineLibraryPath);
    }
    // A 1.x library's entries are in PlaylistTrackList, not PlaylistEntity.
    const char *sql = flat ? "SELECT trackId FROM PlaylistTrackList WHERE playlistId = ?;"
                           : "SELECT trackId FROM PlaylistEntity WHERE listId = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        const std::string why = sqlite3_errmsg(db);
        sqlite3_close(db);
        throw std::runtime_error("engine: could not read the playlist entries of " + engineLibraryPath + ": " + why);
    }
    sqlite3_bind_int64(stmt, 1, listId);
    std::vector<std::int64_t> ids;
    int step = SQLITE_ROW;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        ids.push_back(sqlite3_column_int64(stmt, 0));
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    if (step != SQLITE_DONE) {
        throw std::runtime_error("engine: the playlist entries of " + engineLibraryPath + " did not read to the end");
    }
    return ids;
}

bool moveInEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t listId, std::int64_t trackId,
                          std::optional<std::int64_t> afterTrackId)
{
    PlaylistWriter db(engineLibraryPath);
    const std::string playlistPath = spelledPathOfId(readPlaylistTree(db), listId);
    const auto entries = listEntries(db, listId);
    const auto before = listInOrder(entries);
    if (!before) {
        throw std::runtime_error("engine: the entries of \"" + playlistPath
                                 + "\" do not form one chain; refusing to move within it");
    }
    std::optional<std::int64_t> subject;
    int held = 0;
    for (const auto &[id, e] : entries) {
        if (e.trackId == trackId) {
            subject = id;
            ++held;
        }
    }
    if (held != 1) {
        throw std::runtime_error("engine: \"" + playlistPath + "\" holds track id=" + std::to_string(trackId) + " "
                                 + std::to_string(held) + " times, not once; refusing to move it");
    }
    if (afterTrackId && (*afterTrackId == trackId || std::count(before->begin(), before->end(), *afterTrackId) != 1)) {
        throw std::runtime_error("engine: track id=" + std::to_string(*afterTrackId) + " is no anchor in \""
                                 + playlistPath + "\" to move track id=" + std::to_string(trackId) + " after");
    }

    std::vector<std::int64_t> expected = *before;
    std::erase(expected, trackId);
    expected.insert(afterTrackId ? std::find(expected.begin(), expected.end(), *afterTrackId) + 1 : expected.begin(),
                    trackId);
    if (expected == *before) {
        return false;
    }

    // Unlinked as trigger_before_delete_PlaylistEntity unlinks a deleted
    // entry: the one pointing at it takes its next.
    const std::int64_t entry = *subject;
    db.run("UPDATE PlaylistEntity SET nextEntityId = ? WHERE listId = ? AND nextEntityId = ? AND id <> ?;",
           {entries.at(entry).next, listId, entry, entry});
    // Linked in again as playlist_entity_table::add links a new one: it
    // takes the anchor's next (the head, to go first), and the entry that
    // pointed there (the anchor; none for the head) points at it.
    std::int64_t next = 0;
    const auto now = listEntries(db, listId);
    if (afterTrackId) {
        for (const auto &[id, e] : now) {
            if (e.trackId == *afterTrackId) {
                next = e.next;
                db.run("UPDATE PlaylistEntity SET nextEntityId = ? WHERE id = ?;", {entry, id});
                break;
            }
        }
    } else {
        // The head of the list without the entry: the one nothing but the
        // entry itself points at.
        std::set<std::int64_t> pointedAt;
        for (const auto &[id, e] : now) {
            if (id != entry) {
                pointedAt.insert(e.next);
            }
        }
        for (const auto &[id, e] : now) {
            if (id != entry && !pointedAt.count(id)) {
                next = id;
                break;
            }
        }
    }
    db.run("UPDATE PlaylistEntity SET nextEntityId = ? WHERE id = ?;", {next, entry});

    if (listInOrder(listEntries(db, listId)) != expected) {
        throw std::runtime_error("engine: \"" + playlistPath + "\" does not read back in the order asked after moving track id="
                                 + std::to_string(trackId));
    }
    db.commit();
    return true;
}

bool reorderEnginePlaylistById(const std::string &engineLibraryPath, std::int64_t listId, const std::vector<std::int64_t> &order)
{
    PlaylistWriter db(engineLibraryPath);
    const std::string playlistPath = spelledPathOfId(readPlaylistTree(db), listId);
    const auto entries = listEntries(db, listId);
    const auto before = listInOrder(entries);
    if (!before) {
        throw std::runtime_error("engine: the entries of \"" + playlistPath
                                 + "\" do not form one chain; refusing to reorder it");
    }
    if (*before == order) {
        return false;
    }
    std::map<std::int64_t, std::int64_t> entryOf;
    for (const auto &[id, e] : entries) {
        if (!entryOf.emplace(e.trackId, id).second) {
            throw std::runtime_error("engine: \"" + playlistPath + "\" holds track id=" + std::to_string(e.trackId)
                                     + " more than once; refusing to reorder it");
        }
    }
    const std::set<std::int64_t> asked(order.begin(), order.end());
    if (asked.size() != order.size() || order.size() != entries.size()
        || !std::all_of(order.begin(), order.end(), [&](std::int64_t track) { return entryOf.count(track) > 0; })) {
        throw std::runtime_error("engine: the order asked for \"" + playlistPath + "\" is not of the tracks it holds");
    }
    for (std::size_t i = 0; i < order.size(); ++i) {
        const std::int64_t entry = entryOf.at(order[i]);
        const std::int64_t next = i + 1 < order.size() ? entryOf.at(order[i + 1]) : 0;
        if (entries.at(entry).next != next) {
            db.run("UPDATE PlaylistEntity SET nextEntityId = ? WHERE id = ?;", {next, entry});
        }
    }
    if (listInOrder(listEntries(db, listId)) != order) {
        throw std::runtime_error("engine: \"" + playlistPath + "\" does not read back in the order asked");
    }
    db.commit();
    return true;
}

namespace
{

// How many Smartlist rows are filed at or below the playlist whose key is
// given. Engine files a smart playlist by its parent's and its next
// sibling's paths, titles joined by ";" with one after the last, so the key
// is built from the titles and never from a "/"-joined spelling. instr()
// rather than substr(): it counts characters, not the bytes a UTF-8 title
// takes.
constexpr const char *SmartlistsUnderSql =
    "SELECT count(*) FROM Smartlist WHERE instr(parentPlaylistPath, ?1) = 1 OR instr(nextPlaylistPath, ?1) = 1;";

int smartlistsFiledUnderKey(PlaylistWriter &db, const std::string &key)
{
    bool hasTable = false;
    db.run("SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'Smartlist';", {},
           [&](sqlite3_stmt *) { hasTable = true; });
    if (!hasTable) {
        return 0;
    }
    int n = 0;
    db.run(SmartlistsUnderSql, {key}, [&](sqlite3_stmt *s) { n = sqlite3_column_int(s, 0); });
    return n;
}

std::string smartlistKeyOf(const std::vector<std::string> &titles)
{
    std::string key;
    for (const auto &title : titles) {
        key += title + ";";
    }
    return key;
}

}  // namespace

int engineSmartlistsFiledUnder(const std::string &engineLibraryPath, std::int64_t playlistId)
{
    PlaylistWriter db(engineLibraryPath);
    const PlaylistTree tree = readPlaylistTree(db);
    spelledPathOfId(tree, playlistId);  // throws when the id is gone
    return smartlistsFiledUnderKey(db, smartlistKeyOf(titlesOf(tree, playlistId)));
}

int engineSmartlistsFiledUnderTitles(const std::string &engineLibraryPath, const std::vector<std::string> &titles)
{
    // From a copy when a read would write beside m.db (#110).
    const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath);
    ReadOnlyDb db(read.pathUtf8());
    const std::string key = smartlistKeyOf(titles);
    int n = 0;
    // Without the table (Engine 2) it cannot be prepared: none.
    (void)db.each(SmartlistsUnderSql,
                  [&](sqlite3_stmt *s) { sqlite3_bind_text(s, 1, key.c_str(), static_cast<int>(key.size()), SQLITE_TRANSIENT); },
                  [&](sqlite3_stmt *s) { n = sqlite3_column_int(s, 0); });
    return n;
}

namespace
{

// By its id when it is known, else by the path.
std::string renameRefusal(const std::string &engineLibraryPath, std::optional<std::int64_t> playlistId, std::string fromPath,
                          const std::vector<std::string> &toTitles)
{
    if (toTitles.empty() || std::find(toTitles.begin(), toTitles.end(), std::string()) != toTitles.end()) {
        return "does not take a playlist or folder without a name; give every playlist and folder in the path a name and try again";
    }
    if (toTitles.back().find(';') != std::string::npos) {
        return "does not take a ';' in a playlist name";
    }
    const std::string toPath = joinPlaylistPath(toTitles, toTitles.size());
    PlaylistWriter db(engineLibraryPath);
    const PlaylistTree tree = readPlaylistTree(db);
    if (playlistId) {
        fromPath = spelledPathOfId(tree, *playlistId);
    }
    // renameEnginePlaylistById throws on this while writing; said now instead.
    if (fromPath != toPath && !tree.at(toPath).empty()) {
        return "already has a playlist named \"" + toPath + "\"; rename or move that one first";
    }
    if (!playlistId && tree.at(fromPath).size() != 1) {
        return {};
    }
    const std::int64_t subject = playlistId ? *playlistId : tree.at(fromPath).front();
    // A move, as renameEnginePlaylistById takes it: the new parent's titles
    // must name exactly one playlist, and not the playlist itself or one
    // in it. Said now rather than thrown while writing, after the other
    // libraries were written.
    const RenameTarget target = renameTarget(tree, subject, toTitles);
    if (fromPath != toPath && !target.inPlace) {
        if (target.parents.empty()) {
            return "has no playlist or folder \"" + target.parentPath + "\" to move it into; create that folder first";
        }
        if (target.parents.size() > 1) {
            return "has more than one playlist or folder spelled \"" + target.parentPath
                   + "\", so it cannot tell which to move it into; rename one of them first";
        }
        if (tree.within(target.parents.front(), subject)) {
            return "has no way to move a playlist into itself (\"" + toPath + "\"); choose a parent outside it";
        }
    }
    // The same walk renameEnginePlaylistById makes: each child's new spelling
    // may not already belong to a playlist outside the renamed one.
    for (const auto &[id, spelled] : tree.spelled) {
        if (id == subject || !tree.within(id, subject)) {
            continue;
        }
        const std::string respelled = toPath + spelled.substr(fromPath.size());
        for (const std::int64_t other : tree.at(respelled)) {
            if (!tree.within(other, subject)) {
                return "would then have two playlists named \"" + respelled + "\"; rename or move the other one first";
            }
        }
    }
    return {};
}

}  // namespace

std::string engineRenameRefusal(const std::string &engineLibraryPath, const std::string &fromPath,
                                const std::vector<std::string> &toTitles)
{
    return renameRefusal(engineLibraryPath, std::nullopt, fromPath, toTitles);
}

std::string engineRenameRefusalById(const std::string &engineLibraryPath, std::int64_t playlistId,
                                    const std::vector<std::string> &toTitles)
{
    return renameRefusal(engineLibraryPath, playlistId, {}, toTitles);
}

int reassignEnginePlaylistEntries(const std::string &engineLibraryPath, std::int64_t doomedTrackId,
                                  std::int64_t survivorTrackId)
{
    PlaylistWriter db(engineLibraryPath);
    const std::string survivorUuid = entityUuidFor(db, survivorTrackId);
    std::set<std::int64_t> lists;
    db.run("SELECT DISTINCT listId FROM PlaylistEntity WHERE trackId = ?;", {doomedTrackId},
           [&](sqlite3_stmt *s) { lists.insert(sqlite3_column_int64(s, 0)); });
    int changed = 0;
    for (const std::int64_t listId : lists) {
        const auto entries = listEntries(db, listId);
        const auto before = listInOrder(entries);
        if (!before) {
            throw std::runtime_error("engine: the entries of list id=" + std::to_string(listId)
                                     + " do not form one chain; refusing to repoint them");
        }
        std::vector<std::int64_t> expected;
        bool survivorThere = std::find(before->begin(), before->end(), survivorTrackId) != before->end();
        for (const std::int64_t track : *before) {
            if (track == doomedTrackId) {
                if (!survivorThere) {
                    expected.push_back(survivorTrackId);
                    survivorThere = true;
                }
            } else {
                expected.push_back(track);
            }
        }
        // The first of the doomed track's entries takes the survivor
        // where the list has none; the rest go.
        std::map<std::int64_t, std::int64_t> nextOf;
        for (const auto &[id, e] : entries) {
            nextOf[id] = e.next;
        }
        // Named: a range-for over *walkChain(...) would read the optional
        // after it is gone (GCC 13 has not got C++23's P2718).
        const std::vector<std::int64_t> chain = *walkChain(nextOf);
        bool repointed = std::find(before->begin(), before->end(), survivorTrackId) != before->end();
        for (const std::int64_t id : chain) {
            if (entries.at(id).trackId != doomedTrackId) {
                continue;
            }
            if (!repointed) {
                db.run("UPDATE PlaylistEntity SET trackId = ?, databaseUuid = ? WHERE id = ?;",
                       {survivorTrackId, survivorUuid, id});
                repointed = true;
            } else {
                db.run("DELETE FROM PlaylistEntity WHERE id = ?;", {id});
            }
            ++changed;
        }
        if (listInOrder(listEntries(db, listId)) != expected) {
            throw std::runtime_error("engine: list id=" + std::to_string(listId)
                                     + " does not read back in its order after repointing track id="
                                     + std::to_string(doomedTrackId));
        }
    }
    db.commit();
    return changed;
}

namespace
{

// The entries the player cannot resolve (unresolvedPlaylistEntries), with
// the list they are in and the title of that list.
struct UnresolvedEntry
{
    std::int64_t id = 0;
    std::int64_t listId = 0;
    std::int64_t trackId = 0;
    std::string title;
};
// An entry resolves through a track whose (originDatabaseUuid,
// originTrackId) is its (databaseUuid, trackId), or, for a track naming
// no origin, through (the library's uuid, the track's id).
constexpr const char *UnresolvedEntriesSql =
    "SELECT e.id, e.listId, e.trackId, p.title FROM PlaylistEntity e "
    "JOIN Playlist p ON p.id = e.listId JOIN Track t ON t.id = e.trackId "
    "WHERE e.trackId > 0 "
    "AND NOT EXISTS (SELECT 1 FROM Track o WHERE o.originDatabaseUuid = e.databaseUuid AND o.originTrackId = e.trackId) "
    "AND NOT (e.databaseUuid = (SELECT uuid FROM Information LIMIT 1) "
    "         AND (t.originDatabaseUuid IS NULL OR t.originDatabaseUuid = '')) "
    "ORDER BY e.listId, e.id;";

std::vector<UnresolvedEntry> unresolvedEntries(PlaylistWriter &db)
{
    std::vector<UnresolvedEntry> found;
    db.run(UnresolvedEntriesSql, {}, [&](sqlite3_stmt *s) {
        const auto *title = reinterpret_cast<const char *>(sqlite3_column_text(s, 3));
        found.push_back({sqlite3_column_int64(s, 0), sqlite3_column_int64(s, 1), sqlite3_column_int64(s, 2),
                         title ? title : ""});
    });
    return found;
}

}  // namespace

std::vector<UnresolvedPlaylistEntries> unresolvedPlaylistEntries(const std::string &engineLibraryPath)
{
    std::vector<UnresolvedPlaylistEntries> perList;
    const std::string file = pathToUtf8(pathFromUtf8(engineLibraryPath) / "Database2" / "m.db");
    if (!std::filesystem::is_regular_file(pathFromUtf8(file))) {
        return perList;  // no Engine 2.x or 3.x library: none to resolve
    }
    // Read only, unlike the repair: a browsed backup is a read-only file.
    // From a copy when a read would write beside m.db (#110).
    const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath);
    sqlite3 *handle = nullptr;
    if (sqlite3_open_v2(read.pathUtf8().c_str(), &handle, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        const std::string why = handle ? sqlite3_errmsg(handle) : "out of memory";
        sqlite3_close(handle);
        throw std::runtime_error("engine: could not open " + file + ": " + why);
    }
    sqlite3_busy_timeout(handle, 5000);
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(handle, UnresolvedEntriesSql, -1, &stmt, nullptr) != SQLITE_OK) {
        const std::string why = sqlite3_errmsg(handle);
        sqlite3_close(handle);
        throw std::runtime_error("engine: could not look for playlist entries the player cannot see: " + why);
    }
    std::int64_t lastList = -1;
    int step = SQLITE_ROW;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        const std::int64_t listId = sqlite3_column_int64(stmt, 1);
        if (listId != lastList) {
            const auto *title = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3));
            perList.push_back({title ? title : "", 0});
            lastList = listId;
        }
        ++perList.back().entries;
    }
    const std::string why = sqlite3_errmsg(handle);
    sqlite3_finalize(stmt);
    sqlite3_close(handle);
    if (step != SQLITE_DONE) {
        throw std::runtime_error("engine: stopped looking for playlist entries the player cannot see: " + why);
    }
    return perList;
}

RepointedPlaylistEntries repointUnresolvedPlaylistEntries(const std::string &engineLibraryPath)
{
    PlaylistWriter db(engineLibraryPath);
    RepointedPlaylistEntries done;
    const auto found = unresolvedEntries(db);
    // Each list touched as it was: its entries, and their ids in chain order.
    std::map<std::int64_t, std::pair<std::map<std::int64_t, ListEntry>, std::vector<std::int64_t>>> lists;
    for (const auto &e : found) {
        if (lists.count(e.listId)) {
            continue;
        }
        auto entries = listEntries(db, e.listId);
        std::map<std::int64_t, std::int64_t> nextOf;
        for (const auto &[id, entry] : entries) {
            nextOf[id] = entry.next;
        }
        const auto chain = walkChain(nextOf);
        if (!chain) {
            throw std::runtime_error("engine: the entries of \"" + e.title
                                     + "\" do not form one chain; refusing to repoint them");
        }
        lists[e.listId] = {std::move(entries), *chain};
    }
    std::set<std::int64_t> deleted;
    for (const auto &e : found) {
        std::int64_t originTrackId = e.trackId;
        db.run("SELECT originTrackId FROM Track WHERE id = ?;", {e.trackId}, [&](sqlite3_stmt *s) {
            if (sqlite3_column_type(s, 0) != SQLITE_NULL) {
                originTrackId = sqlite3_column_int64(s, 0);
            }
        });
        if (originTrackId != e.trackId) {
            // Repointing the uuid would not make it resolve: which track
            // the player would find instead is not ours to guess.
            ++done.leftAlone;
            continue;
        }
        const std::string uuid = entityUuidFor(db, e.trackId);
        bool twin = false;
        db.run("SELECT 1 FROM PlaylistEntity WHERE listId = ? AND trackId = ? AND databaseUuid = ? AND id <> ?;",
               {e.listId, e.trackId, uuid, e.id}, [&](sqlite3_stmt *) { twin = true; });
        if (twin) {
            // The list holds the track already, visibly: this copy of it
            // never showed. Engine's trigger relinks round it.
            db.run("DELETE FROM PlaylistEntity WHERE id = ?;", {e.id});
            deleted.insert(e.id);
            ++done.removed;
        } else {
            db.run("UPDATE PlaylistEntity SET databaseUuid = ? WHERE id = ?;", {uuid, e.id});
            ++done.repointed;
        }
    }
    for (const auto &[listId, list] : lists) {
        std::vector<std::int64_t> expected;
        for (const std::int64_t id : list.second) {
            if (!deleted.count(id)) {
                expected.push_back(list.first.at(id).trackId);
            }
        }
        if (listInOrder(listEntries(db, listId)) != expected) {
            throw std::runtime_error("engine: list id=" + std::to_string(listId)
                                     + " does not read back in its order after repointing its entries");
        }
    }
    db.commit();
    return done;
}

int setEnginePlaylistTracks(const std::string &engineLibraryPath, const std::vector<EnginePlaylistTracks> &lists)
{
    if (lists.empty()) {
        return 0;
    }
    PlaylistWriter db(engineLibraryPath);
    const PlaylistTree tree = readPlaylistTree(db);
    int changed = 0;
    for (const EnginePlaylistTracks &list : lists) {
        const std::string playlistPath = spelledPathOfId(tree, list.playlistId);
        const auto before = listEntries(db, list.playlistId);
        if (!listInOrder(before)) {
            throw std::runtime_error("engine: the entries of \"" + playlistPath
                                     + "\" do not form one chain; refusing to write it");
        }
        const std::set<std::int64_t> wanted(list.tracks.begin(), list.tracks.end());
        if (wanted.size() != list.tracks.size()) {
            throw std::runtime_error("engine: a track is asked for twice in \"" + playlistPath + "\"");
        }
        bool wrote = false;
        std::set<std::int64_t> held;
        for (const auto &[id, entry] : before) {
            if (wanted.contains(entry.trackId)) {
                held.insert(entry.trackId);
                continue;
            }
            db.run("DELETE FROM PlaylistEntity WHERE id = ?;", {id});
            wrote = true;
        }
        for (const std::int64_t trackId : list.tracks) {
            if (held.contains(trackId)) {
                continue;
            }
            bool trackExists = false;
            db.run("SELECT 1 FROM Track WHERE id = ?;", {trackId}, [&](sqlite3_stmt *) { trackExists = true; });
            if (!trackExists) {
                throw std::runtime_error("engine: no track id=" + std::to_string(trackId));
            }
            db.run("INSERT INTO PlaylistEntity (listId, trackId, databaseUuid, nextEntityId, membershipReference) "
                   "VALUES (?, ?, ?, 0, 0);",
                   {list.playlistId, trackId, entityUuidFor(db, trackId)});
            wrote = true;
        }
        // The chain in the order asked. m.db may hold a track once per
        // databaseUuid: all its entries follow each other.
        const auto entries = listEntries(db, list.playlistId);
        std::map<std::int64_t, std::vector<std::int64_t>> entriesOf;
        for (const auto &[id, entry] : entries) {
            entriesOf[entry.trackId].push_back(id);
        }
        std::vector<std::int64_t> order;
        std::vector<std::int64_t> expected;
        for (const std::int64_t trackId : list.tracks) {
            for (const std::int64_t id : entriesOf[trackId]) {
                order.push_back(id);
                expected.push_back(trackId);
            }
        }
        for (std::size_t i = 0; i < order.size(); ++i) {
            const std::int64_t next = i + 1 < order.size() ? order[i + 1] : 0;
            if (entries.at(order[i]).next != next) {
                db.run("UPDATE PlaylistEntity SET nextEntityId = ? WHERE id = ?;", {next, order[i]});
                wrote = true;
            }
        }
        if (listInOrder(listEntries(db, list.playlistId)) != expected) {
            throw std::runtime_error("engine: \"" + playlistPath + "\" does not read back with the tracks asked for");
        }
        changed += wrote ? 1 : 0;
    }
    db.commit();
    return changed;
}

}  // namespace seabass::infrastructure::engine
