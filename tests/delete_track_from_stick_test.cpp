// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Browse's "Delete from Stick..." at Save (DeleteTracksChange::forTrack):
// one track, in playlists, out of every library that lists it, on copies of
// a real stick (tests/fixtures/anonymized_library) through the real save
// loop. Each stick gets four tracks of its own in all three libraries and
// two playlists holding them in different orders; the second track goes.

#include "twin_files_fixture.hpp"

#include <QDate>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "gui/cleanup_controller.hpp"
#include "gui/edit/changes/delete_tracks_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/edit/track_delete_plan.hpp"
#include "gui/library_catalog_cache.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/cleanup/unused_files_scan.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/local/deleted_tracks_record.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/gzip_text.hpp"
#include "infrastructure/local/rekordbox_baseline_more_file.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/track_path_hook.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/work_counters.hpp"
#include "engine_change_fixture.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "rekordbox_baseline_fixture.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;
using infrastructure::onelibrary::OneLibraryCueWriter;
using infrastructure::rekordbox::PdbRowWriter;

namespace
{

const std::string Alpha = "Delete Alpha";
const std::string Beta = "Delete Beta";
const QStringList AllLibraries{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};

[[noreturn]] void fail(const std::string &why)
{
    std::cerr << "delete_track_from_stick_test: " << why << "\n";
    std::exit(1);
}

void require(bool ok, const std::string &why)
{
    if (!ok) {
        fail(why);
    }
}

template<typename Id>
std::string text(const std::vector<Id> &ids)
{
    std::string out = "[";
    for (const Id id : ids) {
        out += " " + std::to_string(id);
    }
    return out + " ]";
}

template<typename Id>
void requireSame(const std::vector<Id> &got, const std::vector<Id> &expected, const std::string &what)
{
    require(got == expected, what + ": " + text(got) + ", expected " + text(expected));
}

struct Stick
{
    testing::EngineChangeStick at;
    std::string pdbFile;
    std::string oneLibraryFile;
    // Tracks 0 to 3, by their ids in each library.
    std::vector<std::string> files;
    std::vector<std::uint32_t> pdb;
    std::vector<std::int64_t> oneLibrary;
    std::vector<std::int64_t> engine;

    std::string pioneerUtf8() const { return pathToUtf8(at.pioneer); }
};

std::string file(const Stick &stick, const std::string &name)
{
    return pathToUtf8(stick.at.root / "Contents" / "Delete" / name);
}

void sql(const Stick &stick, const std::string &statement)
{
    require(testing::sqlExec(stick.at.db, statement), statement);
}

std::uint32_t pdbPlaylistId(const PdbRowWriter &rows, const std::string &name)
{
    for (const auto &node : rows.playlistTree()) {
        if (node.name == name && node.parentId == 0) {
            return node.id;
        }
    }
    return 0;
}

// `tracks` (indexes) at the end of the top-level playlist `name`, made
// where it is not there, in the libraries named.
void list(const Stick &stick, const std::string &name, const std::vector<std::size_t> &tracks,
          const QStringList &libraries = AllLibraries)
{
    if (libraries.contains(QStringLiteral("rekordbox"))) {
        PdbRowWriter rows(stick.pdbFile);
        std::uint32_t id = pdbPlaylistId(rows, name);
        id = id != 0 ? id : rows.createPlaylist(0, name, false);
        std::vector<std::uint32_t> ids;
        for (const std::size_t t : tracks) {
            ids.push_back(stick.pdb.at(t));
        }
        rows.appendPlaylistEntries(id, ids);
        require(rows.commit(), "export.pdb written");
    }
    if (libraries.contains(QStringLiteral("onelibrary"))) {
        OneLibraryCueWriter writer(stick.pioneerUtf8());
        const std::int64_t id = writer.createPlaylist("", name, false);
        for (const std::size_t t : tracks) {
            require(writer.addToPlaylistById(id, stick.files.at(t)), "added in OneLibrary");
        }
    }
    if (libraries.contains(QStringLiteral("engine"))) {
        auto db = djinterop::engine::load_database(stick.at.engineUtf8());
        auto playlist = db.create_root_playlist(name);
        for (const std::size_t t : tracks) {
            playlist.add_track_back(*db.track_by_id(stick.engine.at(t)));
        }
    }
}

// A track in the libraries named, 0 as its id in the others. `analysis` and
// `cover` as DeviceLibrary and OneLibrary name them, "" for none.
void plantTrack(Stick &stick, const std::string &name, const QStringList &libraries = AllLibraries,
                const std::string &analysis = {}, const std::string &cover = {})
{
    const std::string path = file(stick, name);
    fs::create_directories(pathFromUtf8(path).parent_path());
    std::ofstream(pathFromUtf8(path), std::ios::binary) << "not really audio";
    std::uint32_t pdbId = 0;
    std::int64_t oneLibraryId = 0;
    std::int64_t engineId = 0;
    if (libraries.contains(QStringLiteral("rekordbox"))) {
        PdbRowWriter rows(stick.pdbFile);
        PdbRowWriter::NewTrack track;
        track.pathOnStick = "/Contents/Delete/" + name;
        track.analyzePath = analysis;
        track.artworkPath = cover;
        track.title = "Title " + name;
        track.date = "2026-12-25";
        track.durationSeconds = 201;
        pdbId = rows.addTrack(track);
        require(rows.commit(), "export.pdb written");
    }
    if (libraries.contains(QStringLiteral("onelibrary"))) {
        OneLibraryCueWriter::NewTrack track;
        track.filePath = path;
        track.analysisDataFilePath = analysis;
        track.imagePath = cover;
        track.title = "Title " + name;
        track.date = "2026-12-25";
        track.lengthSeconds = 201;
        oneLibraryId = OneLibraryCueWriter(stick.pioneerUtf8()).addTrack(track);
    }
    if (libraries.contains(QStringLiteral("engine"))) {
        auto db = djinterop::engine::load_database(stick.at.engineUtf8());
        djinterop::track_snapshot snapshot;
        snapshot.relative_path = "../Contents/Delete/" + name;
        snapshot.title = "Title " + name;
        engineId = db.create_track(snapshot).id();
    }
    stick.files.push_back(path);
    stick.pdb.push_back(pdbId);
    stick.oneLibrary.push_back(oneLibraryId);
    stick.engine.push_back(engineId);
}

Stick freshStick(const fs::path &fixture, const std::string &name)
{
    Stick stick;
    stick.at = testing::makeEngineChangeStick(fixture, "delete_track_" + name);
    stick.pdbFile = pathToUtf8(stick.at.pioneer / "rekordbox" / "export.pdb");
    stick.oneLibraryFile = OneLibraryCueWriter::dbPathFor(stick.pioneerUtf8());
    for (const char *track : {"d0.mp3", "d1.mp3", "d2.mp3", "d3.mp3"}) {
        plantTrack(stick, track);
    }
    list(stick, Alpha, {0, 1, 2, 3});
    list(stick, Beta, {3, 1, 0});
    // Engine's import counter level with export.pdb, as any earlier save
    // leaves it (levelImportCounter(), for the fixture before planting).
    const auto state = infrastructure::engine::readRekordboxImportState(stick.at.engineUtf8(), stick.pioneerUtf8());
    std::string error;
    require(state.error.empty()
                && infrastructure::engine::markRekordboxLibraryImported(stick.at.engineUtf8(), state.librarySequence, &error),
            "the import counter is level: " + state.error + error);
    return stick;
}

// What Browse reads before it asks, and hands over when the answer is yes.
TrackDeletePlan choose(const Stick &stick, const std::string &path)
{
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.at.root));
    TrackDeletePlan chosen = planTrackDelete(stick.at.pioneerPath(), stick.at.enginePath(), QString::fromStdString(path));
    const QString refusal = trackDeleteRefusal(chosen, QString::fromStdString(path));
    require(refusal.isEmpty(), "Browse lets it go: " + refusal.toStdString());
    return chosen;
}

std::shared_ptr<PendingChange> deleteOne(const Stick &stick, const TrackDeletePlan &chosen)
{
    return std::shared_ptr<PendingChange>(
        DeleteTracksChange::forTrack(stick.at.pioneerPath(), stick.at.enginePath(), chosen.entry, chosen.playlists));
}

SaveLoopResult save(const Stick &stick, const std::vector<std::shared_ptr<PendingChange>> &changes)
{
    return testing::saveChanges(changes, stick.at.pioneerPath(), stick.at.enginePath());
}

void requireLanded(const SaveLoopResult &result, const std::string &what)
{
    require(result.error.isEmpty(), what + ": the save failed: " + result.error.toStdString());
    require(result.skippedIds.isEmpty(), what + ": something was skipped");
}

bool onPendingDeletions(const Stick &stick, const std::string &path)
{
    const infrastructure::cleanup::PendingDeletionManifest manifest(
        pathToUtf8(infrastructure::paths::stickPendingDeletions(stick.at.root)));
    const auto listed = manifest.list();
    return std::any_of(listed.begin(), listed.end(), [&](const auto &entry) { return application::samePath(entry.filePath, path); });
}

// The playlist `name` holds exactly `tracks` (indexes), in that order, in
// the libraries named, and OneLibrary numbers them 1, 2, 3.
void requirePlaylist(const Stick &stick, const std::string &name, const std::vector<std::size_t> &tracks, const std::string &what,
                     const QStringList &libraries = AllLibraries)
{
    std::vector<std::uint32_t> pdb;
    std::vector<std::int64_t> oneLibrary;
    std::vector<std::int64_t> engine;
    for (const std::size_t t : tracks) {
        pdb.push_back(stick.pdb.at(t));
        oneLibrary.push_back(stick.oneLibrary.at(t));
        engine.push_back(stick.engine.at(t));
    }
    const PdbRowWriter rows(stick.pdbFile);
    requireSame(rows.playlistTrackIds(pdbPlaylistId(rows, name)), pdb, what + ": " + name + " in export.pdb");
    std::vector<std::int64_t> got;
    std::vector<std::int64_t> numbers;
    std::vector<std::int64_t> counted;
    OneLibraryCueWriter writer(stick.pioneerUtf8());
    for (const auto &[id, sequence] : writer.playlistContent(name)) {
        got.push_back(id);
        numbers.push_back(sequence);
        counted.push_back(static_cast<std::int64_t>(counted.size()) + 1);
    }
    requireSame(got, oneLibrary, what + ": " + name + " in OneLibrary");
    requireSame(numbers, counted, what + ": " + name + "'s numbers in OneLibrary");
    if (libraries.contains(QStringLiteral("engine"))) {
        requireSame(testing::rootPlaylistTracks(stick.at.db, name), engine, what + ": " + name + " in Engine");
    }
}

// `path` is on the stick, and not one of Seabass's backups there.
bool isStickFile(const Stick &stick, const std::string &path)
{
    const std::string root = pathToGenericUtf8(stick.at.root) + "/";
    const std::string file = pathToGenericUtf8(pathFromUtf8(path));
    return file.rfind(root, 0) == 0 && file.rfind(root + "Seabass/backups/", 0) != 0;
}

template<typename Id>
std::vector<Id> without(const std::vector<Id> &ids, const std::set<Id> &gone)
{
    std::vector<Id> left;
    std::copy_if(ids.begin(), ids.end(), std::back_inserter(left), [&](Id id) { return gone.count(id) == 0; });
    return left;
}

// Every playlist of the player's two libraries with its tracks in order,
// and export.pdb's tracks, less those named.
struct PlayerLists
{
    std::vector<std::uint32_t> tracks;
    std::map<std::uint32_t, std::vector<std::uint32_t>> pdb;
    std::map<std::int64_t, std::vector<std::int64_t>> oneLibrary;
};
PlayerLists playerLists(const Stick &stick, const std::set<std::uint32_t> &pdbGone, const std::set<std::int64_t> &oneLibraryGone)
{
    PlayerLists lists;
    const PdbRowWriter rows(stick.pdbFile);
    for (const auto &[id, path] : rows.trackFilePaths()) {
        lists.tracks.push_back(id);
    }
    std::sort(lists.tracks.begin(), lists.tracks.end());
    lists.tracks = without(lists.tracks, pdbGone);
    for (const auto &node : rows.playlistTree()) {
        lists.pdb[node.id] = without(rows.playlistTrackIds(node.id), pdbGone);
    }
    OneLibraryCueWriter writer(stick.pioneerUtf8());
    for (const auto &node : writer.playlistTree()) {
        std::vector<std::int64_t> ids;
        for (const auto &[id, sequence] : writer.playlistContentById(node.id)) {
            ids.push_back(id);
        }
        lists.oneLibrary[node.id] = without(ids, oneLibraryGone);
    }
    return lists;
}

// Which libraries still have a row of track `t`.
QStringList having(const Stick &stick, std::size_t t)
{
    QStringList libraries;
    if (PdbRowWriter(stick.pdbFile).trackExists(stick.pdb.at(t))) {
        libraries << QStringLiteral("rekordbox");
    }
    for (const auto &[id, path] : OneLibraryCueWriter(stick.pioneerUtf8()).contentPaths()) {
        if (id == stick.oneLibrary.at(t)) {
            libraries << QStringLiteral("onelibrary");
        }
    }
    if (testing::sqlScalar(stick.at.db, "SELECT count(*) FROM Track WHERE id = " + std::to_string(stick.engine.at(t))) > 0) {
        libraries << QStringLiteral("engine");
    }
    return libraries;
}

struct Bytes
{
    std::string pdb;
    std::string oneLibrary;
    std::string engine;
};

Bytes databases(const Stick &stick)
{
    return {testing::fileBytes(pathFromUtf8(stick.pdbFile)), testing::fileBytes(pathFromUtf8(stick.oneLibraryFile)),
            testing::fileBytes(pathFromUtf8(stick.at.db))};
}

void requireSameBytes(const Bytes &now, const Bytes &before, const std::string &what)
{
    require(now.pdb == before.pdb, what + ": export.pdb is as it was");
    require(now.oneLibrary == before.oneLibrary, what + ": exportLibrary.db is as it was");
    require(now.engine == before.engine, what + ": m.db is as it was");
}

// Every column of OneLibrary's rows in `table` that `where` picks, as SQL
// spells it.
std::vector<std::string> oneLibraryRows(const Stick &stick, const std::string &table, const std::string &where)
{
    namespace ol = infrastructure::onelibrary;
    const auto read = ol::oneLibraryDatabaseRead(stick.pioneerUtf8());
    ol::SqlCipherLibrary lib;
    ol::SqlCipherDb db(lib, read.pathUtf8(), /*readOnly=*/true);
    db.exec(ol::oneLibraryKeyPragma(read.pathUtf8()));
    std::string columns;
    {
        ol::SqlCipherStatement names(db, "SELECT name FROM pragma_table_info('" + table + "')");
        while (names.step()) {
            columns += (columns.empty() ? "quote(\"" : " || ' ' || quote(\"") + names.columnText(0) + "\")";
        }
    }
    require(!columns.empty(), "OneLibrary has a table " + table);
    std::vector<std::string> rows;
    ol::SqlCipherStatement select(db, "SELECT " + columns + " FROM " + table + " WHERE " + where + " ORDER BY rowid");
    while (select.step()) {
        rows.push_back(select.columnText(0));
    }
    return rows;
}

// What must be as it was once track `t` is gone: every other track's row
// with all it holds, its cues, and every playlist but Alpha and Beta.
std::map<std::string, std::vector<std::string>> allBut(const Stick &stick, std::size_t t)
{
    std::map<std::string, std::vector<std::string>> rows;
    const std::string changed = "('" + Alpha + "', '" + Beta + "')";

    std::vector<std::string> &pdb = rows["export.pdb's tracks"];
    for (const domain::Track &row : infrastructure::rekordbox::KaitaiRekordboxReader(stick.pioneerUtf8()).readTracks()) {
        if (row.sourceId == std::to_string(stick.pdb.at(t))) {
            continue;
        }
        std::string line;
        for (const std::string &value :
             {row.sourceId, row.title, row.artist, row.album, row.filePath, row.artworkPath, row.analysisFile, row.key, row.comment,
              std::to_string(row.bpm), std::to_string(row.durationSeconds), std::to_string(row.bitrate), std::to_string(row.rating.value_or(-1)),
              std::to_string(row.playCount.value_or(-1)), std::to_string(row.catalogFileBytes)}) {
            line += value + "\x1f";
        }
        for (const auto &membership : row.playlists) {
            if (membership.name != Alpha && membership.name != Beta) {
                line += membership.name + " " + std::to_string(membership.position) + "\x1f";
            }
        }
        pdb.push_back(line);
    }

    const std::string other = "content_id <> " + std::to_string(stick.oneLibrary.at(t));
    rows["OneLibrary's content"] = oneLibraryRows(stick, "content", other);
    rows["OneLibrary's cue"] = oneLibraryRows(stick, "cue", other);
    rows["OneLibrary's playlist"] = oneLibraryRows(stick, "playlist", "1");
    rows["OneLibrary's playlist_content"] =
        oneLibraryRows(stick, "playlist_content", "playlist_id NOT IN (SELECT playlist_id FROM playlist WHERE name IN " + changed + ")");

    const auto engine = [&](const std::string &table, const std::string &where) {
        std::vector<std::string> &lines = rows["Engine's " + table];
        for (const auto &row : testing::sqlRows(stick.at.db, "SELECT * FROM " + table + " WHERE " + where + " ORDER BY rowid")) {
            std::string line;
            for (const std::string &value : row) {
                line += value + "\x1f";
            }
            lines.push_back(line);
        }
    };
    engine("Track", "id <> " + std::to_string(stick.engine.at(t)));
    engine("PerformanceData", "trackId <> " + std::to_string(stick.engine.at(t)));
    engine("Playlist", "title NOT IN " + changed);
    engine("PlaylistEntity", "listId NOT IN (SELECT id FROM Playlist WHERE title IN " + changed + ")");
    return rows;
}

void requireSameRows(const std::map<std::string, std::vector<std::string>> &now,
                     const std::map<std::string, std::vector<std::string>> &before, const std::string &what)
{
    for (const auto &[table, was] : before) {
        const std::vector<std::string> &is = now.at(table);
        require(is.size() == was.size(), what + ": " + table + " has " + std::to_string(is.size()) + " rows, expected "
                                             + std::to_string(was.size()));
        for (std::size_t i = 0; i < was.size(); ++i) {
            require(is[i] == was[i], what + ": " + table + ": " + is[i].substr(0, 400) + ", expected " + was[i].substr(0, 400));
        }
    }
}

// The record Sync keeps on the stick, level with export.pdb as it is now.
void plantSyncRecord(const Stick &stick)
{
    const std::string root = testing::stickRootOf(stick.at);
    domain::RekordboxBaseline record = domain::baselineFrom(
        infrastructure::rekordbox::KaitaiRekordboxReader(stick.pioneerUtf8()).readAll(), {}, testing::pdbSequence(stick.at),
        [&](const std::string &path) { return baselineStickRelativePath(root, path); },
        [](const std::string &path) { return baselinePathKey(path); });
    record.engineUuid = "uuid-delete";
    testing::plantBaseline(stick.at, record);
}

// Every file but Seabass's own and SQLite's side files.
std::set<std::string> filesOn(const Stick &stick)
{
    std::set<std::string> files;
    for (const auto &entry : fs::recursive_directory_iterator(stick.at.root)) {
        const std::string relative = pathToGenericUtf8(entry.path().lexically_relative(stick.at.root));
        const std::string extension = relative.size() > 4 ? relative.substr(relative.size() - 4) : std::string();
        if (entry.is_regular_file() && relative.rfind("Seabass/", 0) != 0 && extension != "-wal" && extension != "-shm") {
            files.insert(relative);
        }
    }
    return files;
}

void put32(std::string &bytes, std::size_t at, std::uint32_t value)
{
    for (int i = 0; i < 4; ++i) {
        bytes[at + static_cast<std::size_t>(i)] = static_cast<char>((value >> (8 * i)) & 0xff);
    }
}

std::uint32_t u32(const std::string &bytes, std::size_t at)
{
    std::uint32_t value = 0;
    for (int i = 3; i >= 0; --i) {
        value = (value << 8) | static_cast<unsigned char>(bytes[at + static_cast<std::size_t>(i)]);
    }
    return value;
}

// The playlist entries' last page led away from the table's empty page:
// entries that need a page of their own find none (PdbPageFull).
void takeRoomFromPlaylistEntries(const Stick &stick)
{
    std::string bytes = testing::fileBytes(pathFromUtf8(stick.pdbFile));
    const std::uint32_t lenPage = u32(bytes, 4);
    const std::uint32_t tables = u32(bytes, 8);
    bool bent = false;
    for (std::uint32_t t = 0; t < tables; ++t) {
        const std::size_t entry = 28 + 16 * static_cast<std::size_t>(t);
        if (u32(bytes, entry) == 8) {
            const std::size_t next = static_cast<std::size_t>(u32(bytes, entry + 12)) * lenPage + 12;
            put32(bytes, next, u32(bytes, next) + 12345);
            bent = true;
        }
    }
    require(bent, "export.pdb has a playlist entries table");
    std::ofstream(pathFromUtf8(stick.pdbFile), std::ios::binary | std::ios::trunc) << bytes;
}

// The entry of track `from` in export.pdb's playlist `name` made one of
// track `to`, as rekordbox lists a track twice: the writer adds none twice.
void pointPdbEntryAt(const Stick &stick, const std::string &name, std::size_t from, std::size_t to)
{
    const std::uint32_t playlist = pdbPlaylistId(PdbRowWriter(stick.pdbFile), name);
    std::string bytes = testing::fileBytes(pathFromUtf8(stick.pdbFile));
    std::string entry(8, '\0');  // the track, then the playlist
    put32(entry, 0, stick.pdb.at(from));
    put32(entry, 4, playlist);
    const std::size_t at = bytes.find(entry);
    require(playlist != 0 && at != std::string::npos && bytes.find(entry, at + 1) == std::string::npos, "one entry of " + name + " to change");
    put32(bytes, at, stick.pdb.at(to));
    std::ofstream(pathFromUtf8(stick.pdbFile), std::ios::binary | std::ios::trunc) << bytes;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: delete_track_from_stick_test <anonymized_library dir>\n";
        return 2;
    }
    testing::everyScratchFolderIsAStick();
    tests::assumeNothingElseRunning();
    const fs::path fixture = pathFromUtf8(argv[1]);
    testing::sandboxSeabassHome(testing::scratchRoot() / "delete_track_from_stick_home");
    testing::sandboxSettings(testing::scratchRoot() / "delete_track_from_stick_config");
    QCoreApplication app(argc, argv);
    {
        // Room to save, whatever the machine's scratch disk has left.
        infrastructure::backup::StickSpace roomy;
        roomy.capacityBytes = std::uint64_t{32} << 30;
        roomy.freeBytes = std::uint64_t{30} << 30;
        roomy.worstCaseBackupBytes = std::uint64_t{64} << 20;
        LibraryEditSession::setStickSpaceMeasureForTesting([roomy](const fs::path &) { return roomy; });
        SaveContext::setDefaultMeasuredSpaceForTesting(roomy);
    }
    const std::set<std::string> both{Alpha, Beta};

    // 1. In all three libraries and two playlists: gone from all of them,
    //    every other entry in its order; the file stays and is listed for
    //    Free Up Space. In Engine's Alpha it is there twice, the second time
    //    under another library's uuid, as m.db allows. Every other row is
    //    as it was. Undo Last Save brings back every byte, with what the
    //    stick had before of Sync's record and of the files waiting for
    //    Free Up Space.
    {
        Stick stick = freshStick(fixture, "everywhere");
        const std::string alphaId = testing::sqlRows(stick.at.db, "SELECT id FROM Playlist WHERE title = '" + Alpha + "'")[0][0];
        sql(stick, "INSERT INTO PlaylistEntity (listId, trackId, databaseUuid, nextEntityId, membershipReference) VALUES (" + alphaId
                       + ", " + std::to_string(stick.engine[1]) + ", 'another-library', 0, 0)");
        sql(stick, "UPDATE PlaylistEntity SET nextEntityId = (SELECT max(id) FROM PlaylistEntity) WHERE listId = " + alphaId
                       + " AND nextEntityId = 0 AND id <> (SELECT max(id) FROM PlaylistEntity)");
        requireSame(testing::rootPlaylistTracks(stick.at.db, Alpha),
                    {stick.engine[0], stick.engine[1], stick.engine[2], stick.engine[3], stick.engine[1]},
                    "precondition: twice in Engine's Alpha");
        const TrackDeletePlan chosen = choose(stick, stick.files[1]);
        require(chosen.entry.standIns.empty() && chosen.playlists == both, "precondition: in all three libraries and both playlists");
        require(having(stick, 1) == AllLibraries, "precondition: a row in each");
        const fs::path waiting = infrastructure::paths::stickPendingDeletions(stick.at.root);
        const std::vector<std::string> waitedBefore{file(stick, "old one.mp3"), file(stick, "old two.mp3")};
        for (const std::string &old : waitedBefore) {
            std::ofstream(pathFromUtf8(old), std::ios::binary) << "old";
            infrastructure::cleanup::PendingDeletion entry;
            entry.format = "rekordbox";
            entry.filePath = old;
            entry.title = "Old";
            infrastructure::cleanup::PendingDeletionManifest(pathToUtf8(waiting), pathToUtf8(stick.at.root)).append(entry);
        }
        plantSyncRecord(stick);
        const std::string waitingBefore = testing::fileBytes(waiting);
        const std::string recordBefore = testing::fileBytes(testing::baselineFileOf(stick.at));
        require(!waitingBefore.empty() && !recordBefore.empty(), "precondition: Sync's record and a list");
        const auto rowsBefore = allBut(stick, 1);
        for (const auto &[table, rows] : rowsBefore) {
            require(!rows.empty(), "precondition: rows to compare in " + table);
        }
        const Bytes before = databases(stick);
        const std::set<std::string> filesBefore = filesOn(stick);

        const auto change = deleteOne(stick, chosen);
        require(change->owner() == QStringLiteral("addcue") && change->appliesLast(), "Browse's, and written after its other edits");
        const SaveLoopResult result = save(stick, {change});
        requireLanded(result, "one track");
        require(having(stick, 1).isEmpty(), "its rows are gone: " + having(stick, 1).join(QLatin1Char(' ')).toStdString());
        requirePlaylist(stick, Alpha, {0, 2, 3}, "one track");
        requirePlaylist(stick, Beta, {3, 0}, "one track");
        for (const std::size_t other : {0, 2, 3}) {
            require(having(stick, other) == AllLibraries, "track " + std::to_string(other) + " stays in every library");
        }
        requireSameRows(allBut(stick, 1), rowsBefore, "one track");
        require(testing::sqlScalar(stick.at.db, "SELECT count(*) FROM PlaylistEntity WHERE trackId = " + std::to_string(stick.engine[1])) == 0,
                "no Engine entry names it");
        require(filesOn(stick) == filesBefore, "every file stays: the track's own, analysis files and covers");
        require(onPendingDeletions(stick, stick.files[1]), "the file is listed for Free Up Space");
        for (const std::string &old : waitedBefore) {
            require(onPendingDeletions(stick, old), "a file listed before still is");
        }
        require(testing::readBaseline(stick.at) && testing::fileBytes(testing::baselineFileOf(stick.at)) != recordBefore,
                "Sync's record moves on with export.pdb");
        require(result.notes.isEmpty(), "nothing to be told: " + result.notes.join(QLatin1Char(' ')).toStdString());
        require(result.info.join(QLatin1Char(' ')).contains(QStringLiteral("Free Up Space")), "the summary says the file stays");

        const SaveLoopResult undone = testing::undoSave(result, stick.at.pioneerPath(), stick.at.enginePath());
        require(undone.error.isEmpty(), "the undo: " + undone.error.toStdString());
        requireSameBytes(databases(stick), before, "undone");
        require(testing::fileBytes(waiting) == waitingBefore, "undone: the list for Free Up Space is as it was");
        require(testing::fileBytes(testing::baselineFileOf(stick.at)) == recordBefore, "undone: Sync's record is as it was");
        requirePlaylist(stick, Beta, {3, 1, 0}, "undone");
    }
    std::cout << "case 1 (a track in two playlists out of all three libraries, and back) OK\n";

    // 1b. Several in one save, as Browse stages them (#564): each gone, the
    //     others as they were, and one Undo Last Save brings all back.
    {
        const Stick stick = freshStick(fixture, "several");
        const TrackDeletePlan first = choose(stick, stick.files[1]);
        const TrackDeletePlan second = choose(stick, stick.files[2]);
        const Bytes before = databases(stick);
        const SaveLoopResult result = save(stick, {deleteOne(stick, first), deleteOne(stick, second)});
        requireLanded(result, "two tracks");
        require(having(stick, 1).isEmpty() && having(stick, 2).isEmpty(), "both are gone");
        require(having(stick, 0) == AllLibraries && having(stick, 3) == AllLibraries, "the other two stay");
        requirePlaylist(stick, Alpha, {0, 3}, "two tracks");
        requirePlaylist(stick, Beta, {3, 0}, "two tracks");
        require(onPendingDeletions(stick, stick.files[1]) && onPendingDeletions(stick, stick.files[2]),
                "both files are listed for Free Up Space");
        require(result.info == QStringList{QStringLiteral("The files of the deleted tracks stay on the stick until you run Free Up Space.")},
                "two tracks: the summary speaks for both, once: " + result.info.join(QLatin1Char(' ')).toStdString());
        const SaveLoopResult undone = testing::undoSave(result, stick.at.pioneerPath(), stick.at.enginePath());
        require(undone.error.isEmpty(), "the undo of two: " + undone.error.toStdString());
        requireSameBytes(databases(stick), before, "two undone");
        requirePlaylist(stick, Alpha, {0, 1, 2, 3}, "two undone");
    }
    std::cout << "case 1b (two tracks in one save, and back) OK\n";

    // 2. In one or two libraries only: gone from those, the others untouched.
    {
        Stick stick = freshStick(fixture, "some");
        plantTrack(stick, "engineonly.mp3", {QStringLiteral("engine")});
        plantTrack(stick, "two.mp3", {QStringLiteral("rekordbox"), QStringLiteral("engine")});
        list(stick, "Delete Engine", {4, 5}, {QStringLiteral("engine")});
        list(stick, "Delete Pdb", {5, 0}, {QStringLiteral("rekordbox")});
        Bytes before = databases(stick);
        const TrackDeletePlan engineOnly = choose(stick, stick.files[4]);
        require(engineOnly.entry.standIns == std::vector<std::string>{"rekordbox", "onelibrary"}, "precondition: Engine alone has it");
        requireLanded(save(stick, {deleteOne(stick, engineOnly)}), "Engine alone");
        requireSame(testing::rootPlaylistTracks(stick.at.db, "Delete Engine"), {stick.engine[5]}, "Engine alone");
        require(databases(stick).pdb == before.pdb, "export.pdb is not written");
        require(onPendingDeletions(stick, stick.files[4]), "the file is listed");

        const TrackDeletePlan two = choose(stick, stick.files[5]);
        require(two.entry.standIns == std::vector<std::string>{"onelibrary"}, "precondition: OneLibrary has not got it");
        requireLanded(save(stick, {deleteOne(stick, two)}), "two libraries");
        const PdbRowWriter rows(stick.pdbFile);
        requireSame(rows.playlistTrackIds(pdbPlaylistId(rows, "Delete Pdb")), {stick.pdb[0]}, "two libraries, export.pdb");
        requireSame(testing::rootPlaylistTracks(stick.at.db, "Delete Engine"), {}, "two libraries, Engine");
        requirePlaylist(stick, Alpha, {0, 1, 2, 3}, "the other tracks");
    }
    std::cout << "case 2 (in one or two libraries only) OK\n";

    // 3. The stick changed since the user was told: in a playlist not
    //    named by then, it goes from there too and the summary says so; gone
    //    from one library already, it goes from the others; gone from all,
    //    nothing is done and the summary says that.
    {
        Stick stick = freshStick(fixture, "changed");
        const TrackDeletePlan chosen = choose(stick, stick.files[1]);
        list(stick, "Delete Late", {2, 1}, {QStringLiteral("rekordbox")});
        const SaveLoopResult result = save(stick, {deleteOne(stick, chosen)});
        requireLanded(result, "a playlist not named");
        require(having(stick, 1).isEmpty(), "it goes all the same");
        const PdbRowWriter rows(stick.pdbFile);
        requireSame(rows.playlistTrackIds(pdbPlaylistId(rows, "Delete Late")), {stick.pdb[2]}, "a playlist not named");
        const QString notes = result.notes.join(QLatin1Char(' '));
        require(notes.contains(QStringLiteral("\"Delete Late\"")) && !notes.contains(QString::fromStdString(Alpha)),
                "the summary names that playlist alone: " + notes.toStdString());

        const TrackDeletePlan second = choose(stick, stick.files[2]);
        {
            PdbRowWriter gone(stick.pdbFile);
            for (const std::uint32_t playlist : gone.playlistsHolding(stick.pdb[2])) {
                gone.removePlaylistEntries(playlist, {stick.pdb[2]});
            }
            require(gone.removeTrack(stick.pdb[2]) && gone.commit(), "gone from export.pdb meanwhile");
        }
        requireLanded(save(stick, {deleteOne(stick, second)}), "gone from one library");
        require(having(stick, 2).isEmpty(), "gone from one library: it goes from the others");
        require(onPendingDeletions(stick, stick.files[2]), "gone from one library: the file is listed");

        const SaveLoopResult again = save(stick, {deleteOne(stick, second)});
        require(again.error.isEmpty() && again.skippedIds.size() == 1, "gone from all: a skip");
        require(again.notes.join(QLatin1Char(' ')).contains(QStringLiteral("already gone")), "gone from all: said");
    }
    std::cout << "case 3 (the stick changed since the confirmation) OK\n";

    // 4. With other edits of the track in the same save: a rating and an
    //    add to a playlist land first and go with it, nothing fails and no
    //    playlist is said to be a surprise. And the same file deleted with a
    //    playlist's tracks as well: done once, no error.
    {
        Stick stick = freshStick(fixture, "edited");
        list(stick, "Delete Gamma", {0});
        const TrackDeletePlan chosen = choose(stick, stick.files[1]);
        const auto rows = findTrackRows(stick.at.pioneerPath(), stick.at.enginePath(), stick.files[1]);
        require(rows.refusal().empty(), "precondition: the track can be rated: " + rows.refusal());
        const auto result = save(stick, {std::make_shared<TrackFieldEditChange>(stick.at.pioneerPath(), stick.at.enginePath(), stick.files[1], "d1",
                                                                                TrackFieldValue{TrackField::Rating, 4, {}}, rows),
                                         std::make_shared<AddToPlaylistChange>(stick.at.pioneerPath(), stick.at.enginePath(), "Delete Gamma",
                                                                               stick.files[1], QStringLiteral("d1"), AllLibraries),
                                         deleteOne(stick, chosen)});
        requireLanded(result, "with other edits");
        require(result.leftAloneIds.isEmpty() && result.notes.isEmpty(),
                "with other edits: nothing left alone, no surprise: " + result.notes.join(QLatin1Char(' ')).toStdString());
        require(having(stick, 1).isEmpty(), "with other edits: gone");
        requirePlaylist(stick, "Delete Gamma", {0}, "with other edits");

        const TrackDeletePlan second = choose(stick, stick.files[2]);
        const auto twice = save(stick, {deleteOne(stick, second),
                                        std::shared_ptr<PendingChange>(DeleteTracksChange::forPlaylist(
                                            stick.at.pioneerPath(), stick.at.enginePath(), Alpha, {second.entry}))});
        requireLanded(twice, "the same file twice in one save");
        require(having(stick, 2).isEmpty(), "the same file twice: gone");
    }
    std::cout << "case 4 (with other edits of the track in one save) OK\n";

    // 5. The delete fails in the last library, after the other two were
    //    written: everything is as it was, the list for Free Up Space too.
    {
        Stick stick = freshStick(fixture, "halfway");
        sql(stick, "CREATE TABLE SomethingNew (trackId INTEGER)");
        sql(stick, "INSERT INTO SomethingNew VALUES (" + std::to_string(stick.engine[1]) + ")");
        const TrackDeletePlan chosen = choose(stick, stick.files[1]);
        const Bytes before = databases(stick);
        const SaveLoopResult result = save(stick, {deleteOne(stick, chosen)});
        require(result.error.contains(QStringLiteral("SomethingNew")), "Engine refuses: " + result.error.toStdString());
        require(result.rolledBack && result.appliedIds.isEmpty(), "the save went back");
        requireSameBytes(databases(stick), before, "failed halfway");
        require(!onPendingDeletions(stick, stick.files[1]), "failed halfway: the file is not listed");
    }
    // The first of two deletes is written and its file listed, then the
    // second fails: the list goes back too, to none and to the line an
    // earlier delete left on it.
    {
        Stick stick = freshStick(fixture, "secondfails");
        sql(stick, "CREATE TABLE SomethingNew (trackId INTEGER)");
        sql(stick, "INSERT INTO SomethingNew VALUES (" + std::to_string(stick.engine[2]) + ")");
        const fs::path waiting = infrastructure::paths::stickPendingDeletions(stick.at.root);
        for (const bool listedBefore : {false, true}) {
            const std::string what = listedBefore ? "the second fails, one listed before" : "the second fails";
            if (listedBefore) {
                requireLanded(save(stick, {deleteOne(stick, choose(stick, stick.files[3]))}), "an earlier delete");
                require(onPendingDeletions(stick, stick.files[3]), "precondition: the earlier delete's file is listed");
            }
            require(fs::exists(waiting) == listedBefore, "precondition: the list is there only after a delete");
            const std::string listBefore = listedBefore ? testing::fileBytes(waiting) : std::string();
            const Bytes before = databases(stick);
            const SaveLoopResult result = save(stick, {deleteOne(stick, choose(stick, stick.files[1])),
                                                       deleteOne(stick, choose(stick, stick.files[2]))});
            require(result.error.contains(QStringLiteral("SomethingNew")), what + ": Engine refuses: " + result.error.toStdString());
            require(result.rolledBack && result.appliedIds.isEmpty(), what + ": the save went back");
            requireSameBytes(databases(stick), before, what);
            require(!onPendingDeletions(stick, stick.files[1]), what + ": the first one's file is not listed");
            require(fs::exists(waiting) == listedBefore, what + ": the list is there as before");
            require(!listedBefore || testing::fileBytes(waiting) == listBefore, what + ": the list is as it was");
        }
    }
    std::cout << "case 5 (a failure in the last library puts all three back, and the list) OK\n";

    // 6. No room in export.pdb for the playlist's other entries: nothing is
    //    written anywhere, and the message says which playlist and what next.
    {
        Stick stick = freshStick(fixture, "noroom");
        {
            PdbRowWriter rows(stick.pdbFile);
            std::vector<std::uint32_t> many{stick.pdb[1]};
            for (const auto &[id, path] : rows.trackFilePaths()) {
                if (id != stick.pdb[1]) {
                    many.push_back(id);
                }
            }
            // One page takes fewer than 300 entries.
            require(many.size() > 300, "precondition: more tracks than one page has room for");
            rows.appendPlaylistEntries(rows.createPlaylist(0, "Delete Long", false), many);
            require(rows.commit(), "export.pdb written");
        }
        takeRoomFromPlaylistEntries(stick);
        const TrackDeletePlan chosen = choose(stick, stick.files[1]);
        const Bytes before = databases(stick);
        const SaveLoopResult result = save(stick, {deleteOne(stick, chosen)});
        require(result.error.contains(QStringLiteral("\"Delete Long\"")) && result.error.contains(QStringLiteral("Keep on Stick")),
                "the message: " + result.error.toStdString());
        require(result.appliedIds.isEmpty(), "nothing landed");
        requireSameBytes(databases(stick), before, "no room");
        require(!onPendingDeletions(stick, stick.files[1]), "no room: the file is not listed");

        // Two of them: the number is said, not the one it stopped at.
        const SaveLoopResult two = save(stick, {deleteOne(stick, choose(stick, stick.files[1])),
                                                deleteOne(stick, choose(stick, stick.files[2]))});
        require(two.error.startsWith(QStringLiteral("None of the 2 tracks was deleted: "))
                    && two.error.contains(QStringLiteral("\"Delete Long\"")) && two.error.contains(QStringLiteral("choose Keep in their menu")),
                "the message for two: " + two.error.toStdString());
        require(two.appliedIds.isEmpty(), "two: nothing landed");
        requireSameBytes(databases(stick), before, "no room for two");
    }
    std::cout << "case 6 (no room for the playlist's other entries) OK\n";

    // 7. The other two callers still leave a track in a playlist alone.
    {
        Stick stick = freshStick(fixture, "others");
        const TrackDeletePlan chosen = choose(stick, stick.files[1]);
        const Bytes before = databases(stick);
        const std::vector<std::shared_ptr<PendingChange>> callers{
            std::make_shared<DeleteTracksChange>(stick.at.pioneerPath(), stick.at.enginePath(), std::vector{chosen.entry}),
            std::shared_ptr<PendingChange>(
                DeleteTracksChange::forPlaylist(stick.at.pioneerPath(), stick.at.enginePath(), "Gone", {chosen.entry}))};
        for (const auto &change : callers) {
            const SaveLoopResult result = save(stick, {change});
            require(result.error.isEmpty() && result.skippedIds.contains(change->id()), change->id().toStdString() + " is a skip");
            requirePlaylist(stick, Alpha, {0, 1, 2, 3}, change->id().toStdString());
        }
        require(databases(stick).pdb == before.pdb, "export.pdb is as it was");
    }
    std::cout << "case 7 (Library Health and a playlist's delete leave a listed track alone) OK\n";

    // 7b. Chosen elsewhere, saved on a Mac that cannot open the file or
    //     cannot tell it from another (#477): left alone, and said.
    for (const auto trouble : {infrastructure::NameTrouble::Unopenable, infrastructure::NameTrouble::Twins}) {
        Stick stick = freshStick(fixture, "name_in_doubt");
        const TrackDeletePlan chosen = choose(stick, stick.files[1]);
        const Bytes before = databases(stick);
        infrastructure::doubtAboutNameForTesting = [&](const fs::path &path) {
            return pathToUtf8(path) == stick.files[1] ? infrastructure::nameTroubleCode(trouble) : std::error_code();
        };
        const auto change = deleteOne(stick, chosen);
        const SaveLoopResult result = save(stick, {change});
        infrastructure::doubtAboutNameForTesting = nullptr;
        require(result.error.isEmpty() && result.skippedIds.contains(change->id()), "a name in doubt is a skip");
        require(result.notes.join(QLatin1Char('\n')).contains(
                    QString::fromStdString(infrastructure::nameTroubleCode(trouble).message())),
                "the summary says why");
        require(databases(stick).pdb == before.pdb && !onPendingDeletions(stick, stick.files[1]), "a name in doubt: nothing went");
    }
    std::cout << "case 7b (a name a Mac cannot open, or takes for another's: left alone at Save) OK\n";

    // 8. A second Engine row for the same file, spelt another way and in a
    //    playlist of its own: both go.
    {
        Stick stick = freshStick(fixture, "twin");
        std::int64_t twin = 0;
        {
            auto db = djinterop::engine::load_database(stick.at.engineUtf8());
            djinterop::track_snapshot snapshot;
            snapshot.relative_path = "../Contents//Delete/d1.mp3";
            snapshot.title = "Twin";
            auto track = db.create_track(snapshot);
            twin = track.id();
            db.create_root_playlist("Delete Twin").add_track_back(track);
        }
        const TrackDeletePlan chosen = choose(stick, stick.files[1]);
        require(chosen.playlists.count("Delete Twin") == 1, "precondition: the other row is read as the same file");
        requireLanded(save(stick, {deleteOne(stick, chosen)}), "two rows for one file");
        require(having(stick, 1).isEmpty(), "two rows for one file: the first is gone");
        require(testing::sqlScalar(stick.at.db, "SELECT count(*) FROM Track WHERE id = " + std::to_string(twin)) == 0,
                "two rows for one file: the second is gone");
        requireSame(testing::rootPlaylistTracks(stick.at.db, "Delete Twin"), {}, "two rows for one file");
        requirePlaylist(stick, Beta, {3, 0}, "two rows for one file");
    }
    std::cout << "case 8 (two rows for one file) OK\n";

    // 9. Edits staged after the delete, through the stick's own session: a
    //    rating and an add to a playlist. Both are written before the
    //    delete, so nothing fails and the track is in no playlist. An
    //    import is not staged beside other edits at all
    //    (track_import_controller_test).
    {
        Stick stick = freshStick(fixture, "after");
        list(stick, "Delete Gamma", {0});
        const TrackDeletePlan chosen = choose(stick, stick.files[1]);
        const auto rows = findTrackRows(stick.at.pioneerPath(), stick.at.enginePath(), stick.files[1]);
        require(rows.refusal().empty(), "precondition: the track can be rated: " + rows.refusal());
        EditSessionRegistry registry(std::make_unique<infrastructure::local::FileLibraryEditLockStore>(
            testing::scratchRoot() / "delete_track_from_stick_locks"));
        LibraryEditSession *session = registry.openSession(QStringLiteral("lib"), QStringLiteral("S"));
        session->setLibraryPaths(stick.at.pioneerPath(), stick.at.enginePath());
        const QString going = DeleteTracksChange::idForTrack(stick.files[1]);
        require(session->stage(DeleteTracksChange::forTrack(stick.at.pioneerPath(), stick.at.enginePath(), chosen.entry, chosen.playlists)),
                "the delete is staged");
        // In a batch, as pages with many edits stage theirs.
        std::vector<std::unique_ptr<PendingChange>> batch;
        batch.push_back(std::make_unique<TrackFieldEditChange>(stick.at.pioneerPath(), stick.at.enginePath(), stick.files[1], "d1",
                                                               TrackFieldValue{TrackField::Rating, 4, {}}, rows));
        require(session->stageAll(std::move(batch)), "a rating is staged after it");
        require(session->pendingIds().size() == 2 && session->pendingIds().last() == going, "a batch goes before the delete");
        require(session->stage(std::make_unique<AddToPlaylistChange>(stick.at.pioneerPath(), stick.at.enginePath(), "Delete Gamma",
                                                                     stick.files[1], QStringLiteral("d1"), AllLibraries)),
                "an add is staged after it");
        const QStringList order = session->pendingIds();
        require(order.size() == 3 && order.last() == going, "the delete is the last of the save: " + order.join(QLatin1Char(' ')).toStdString());

        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        require(tests::waitUntil([&] { return !finished.isEmpty(); }), "the save ended");
        const QString error = session->lastSummary().value(QStringLiteral("error")).toString();
        require(error.isEmpty(), "edits staged after the delete: " + error.toStdString());
        require(having(stick, 1).isEmpty(), "edits staged after the delete: the track is gone");
        requirePlaylist(stick, "Delete Gamma", {0}, "an add staged after the delete");
        requirePlaylist(stick, Alpha, {0, 2, 3}, "edits staged after the delete");
        require(onPendingDeletions(stick, stick.files[1]), "edits staged after the delete: the file is listed");
    }
    std::cout << "case 9 (edits staged after the delete are written before it) OK\n";

    // 10. The small files. One another track names as well, in another
    //     library, stays and is not offered as unused; one of a track that
    //     was in OneLibrary alone is offered. What export.pdb or an image
    //     row still names is kept: a deleted row's bytes stay in
    //     export.pdb, which the scan reads whole, and no delete takes a
    //     cover's row.
    {
        Stick stick = freshStick(fixture, "smallfiles");
        const auto analysisFile = [](const std::string &folder) { return "PIONEER/USBANLZ/P0ZZ/" + folder + "/ANLZ0000.DAT"; };
        const std::string shared = analysisFile("5EABA551");
        const std::string own = analysisFile("5EABA552");
        const std::string pdbOwn = analysisFile("5EABA553");
        const std::string sharedCover = "PIONEER/Artwork/00099/a1981.jpg";
        const std::string ownCover = "PIONEER/Artwork/00099/b1982.jpg";
        for (const std::string &name : {shared, own, pdbOwn, sharedCover, ownCover}) {
            const fs::path at = stick.at.root / pathFromUtf8(name);
            fs::create_directories(at.parent_path());
            std::ofstream(at, std::ios::binary) << "small";
        }
        const QStringList deviceLibrary{QStringLiteral("rekordbox")};
        const QStringList oneLibrary{QStringLiteral("onelibrary")};
        plantTrack(stick, "stays.mp3", deviceLibrary, "/" + shared, "/" + sharedCover);
        plantTrack(stick, "sharing.mp3", oneLibrary, "/" + shared, "/" + sharedCover);
        plantTrack(stick, "own.mp3", oneLibrary, "/" + own, "/" + ownCover);
        plantTrack(stick, "pdbown.mp3", deviceLibrary, "/" + pdbOwn);
        const auto offered = [&]() {
            const auto scan = infrastructure::cleanup::scanUnusedFiles(pathToUtf8(stick.at.root), {}, application::CancellationToken::none(), 0);
            require(scan.usable, "the unused files are known: " + scan.refusal);
            std::set<std::string> names;
            for (const auto &unused : scan.files) {
                names.insert(unused.relativePath);
            }
            return names;
        };
        const std::set<std::string> before = offered();
        for (const std::string &name : {shared, own, pdbOwn, sharedCover, ownCover}) {
            require(before.count(name) == 0, "precondition: in use: " + name);
        }
        const std::set<std::string> filesBefore = filesOn(stick);
        for (const std::size_t t : {5, 6, 7}) {
            requireLanded(save(stick, {deleteOne(stick, choose(stick, stick.files[t]))}), "track " + std::to_string(t));
            require(having(stick, t).isEmpty(), "track " + std::to_string(t) + " is gone");
        }
        require(filesOn(stick) == filesBefore, "no delete takes a small file itself");
        const std::set<std::string> after = offered();
        require(after.count(shared) == 0, "an analysis file another track names is kept");
        require(after.count(sharedCover) == 0, "a cover another track names is kept");
        require(after.count(own) == 1, "the deleted track's own analysis file is offered");
        require(after.count(pdbOwn) == 0, "one export.pdb's bytes still name is kept");
        require(after.count(ownCover) == 0, "a cover its image row still names is kept");
    }
    std::cout << "case 10 (analysis files and covers, shared and its own) OK\n";

    // 11. The file itself, through the Free Up Space page's controller. The
    //     delete undone: nothing is listed. Deleted again: the file is
    //     listed, and that page's save deletes it, with no word of a library
    //     that needs it. A second one, which Engine has a row for again by
    //     then, stays.
    {
        Stick stick = freshStick(fixture, "freeup");
        const QString pioneer = stick.at.pioneerPath();
        const QString engine = stick.at.enginePath();
        auto *registry = EditSessionRegistry::instance();
        const QString libraryId = registry->libraryIdForPath(pioneer);
        LibraryEditSession *session = registry->openSession(libraryId, QStringLiteral("STICK"), pioneer, engine);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        // Its notes; `run` starts a save or an undo.
        const auto saved = [&](const std::string &what, const std::function<void()> &run) {
            run();
            require(tests::waitUntil([&] { return !finished.isEmpty(); }), what + ": the save ended");
            const QVariantMap summary = finished.takeFirst().at(0).toMap();
            const QString error = summary.value(QStringLiteral("error")).toString();
            require(error.isEmpty(), what + ": " + error.toStdString());
            return summary.value(QStringLiteral("notes")).toString();
        };
        const auto stageDelete = [&](std::size_t t) {
            const TrackDeletePlan chosen = choose(stick, stick.files[t]);
            // Engine's rows name the stick's own files here, unlike the
            // fixture's: without that the check for a row would prove nothing.
            require(chosen.entry.standIns.empty() && chosen.playlists.count(Alpha) == 1,
                    "precondition: listed in all three libraries and a playlist");
            require(session->stage(DeleteTracksChange::forTrack(pioneer, engine, chosen.entry, chosen.playlists)), "the delete is staged");
        };
        const auto present = [&](std::size_t t) { return fs::is_regular_file(pathFromUtf8(stick.files[t])); };
        CleanupController page;
        // The row of track `t` in what the page lists as it is opened, -1 for none.
        const auto rowOf = [&](std::size_t t) {
            page.loadPendingDeletionsOnly(QStringLiteral("rekordbox"), pioneer);
            require(page.errorMessage().isEmpty(), "the page: " + page.errorMessage().toStdString());
            const PendingDeletionListModel *model = page.pendingDeletionsModel();
            for (int row = 0; row < model->rowCount(); ++row) {
                const QString listed = model->data(model->index(row), PendingDeletionListModel::FilePathRole).toString();
                if (application::samePath(listed.toStdString(), stick.files[t])) {
                    return row;
                }
            }
            return -1;
        };
        const auto rowCount = [&] { return page.pendingDeletionsModel()->rowCount(); };
        const auto tick = [&](std::size_t t) {
            require(page.setPendingDeletionIncluded(rowOf(t), true), "ticked: " + page.errorMessage().toStdString());
        };
        const std::set<std::string> filesBefore = filesOn(stick);

        stageDelete(1);
        saved("the delete", [&] { session->save(); });
        require(rowOf(1) >= 0 && rowCount() == 1, "the page lists the deleted track's file alone");
        saved("the undo", [&] { session->undoLastSave(); });
        require(having(stick, 1) == AllLibraries, "undone: back in every library");
        require(rowOf(1) < 0 && rowCount() == 0, "undone: the page does not list it any more");

        stageDelete(1);
        stageDelete(2);
        saved("both deletes", [&] { session->save(); });
        require(having(stick, 1).isEmpty() && having(stick, 2).isEmpty(), "both are gone from every library");
        require(rowOf(1) >= 0 && rowOf(2) >= 0 && rowCount() == 2, "the page lists both files");
        require(present(1) && present(2), "both files are still there");

        tick(1);
        const QString freed = saved("Free Up Space", [&] { session->save(); });
        require(!present(1), "the file is deleted: " + freed.toStdString());
        require(!freed.contains(QStringLiteral("in use again")) && !freed.contains(QStringLiteral("left alone")),
                "no library is said to need it: " + freed.toStdString());
        require(rowOf(1) < 0 && rowOf(2) >= 0, "the other one alone is still listed");

        {
            auto db = djinterop::engine::load_database(stick.at.engineUtf8());
            djinterop::track_snapshot snapshot;
            snapshot.relative_path = "../Contents/Delete/d2.mp3";
            snapshot.title = "Back again";
            db.create_track(snapshot);
        }
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.at.root));
        tick(2);
        const QString kept = saved("Free Up Space, a file in use", [&] { session->save(); });
        require(present(2), "a file Engine names again stays: " + kept.toStdString());
        require(kept.contains(QStringLiteral("1 file is in use again")), "and that is said: " + kept.toStdString());

        std::set<std::string> expected = filesBefore;
        expected.erase("Contents/Delete/d1.mp3");
        require(filesOn(stick) == expected, "every other file is still there");
        registry->closeSession(libraryId);
    }
    std::cout << "case 11 (Free Up Space deletes the file, and keeps one a library names) OK\n";

    // 12. In a playlist inside a folder, in all three libraries; and twice
    //     in one playlist, which export.pdb and OneLibrary can hold, with
    //     gaps in OneLibrary's numbers.
    {
        Stick stick = freshStick(fixture, "folder");
        const QStringList pioneers{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")};
        std::uint32_t pdbInside = 0;
        {
            PdbRowWriter rows(stick.pdbFile);
            pdbInside = rows.createPlaylist(rows.createPlaylist(0, "Delete Folder", true), "Inside", false);
            rows.appendPlaylistEntries(pdbInside, {stick.pdb[2], stick.pdb[1], stick.pdb[0]});
            require(rows.commit(), "export.pdb written");
        }
        std::int64_t oneLibraryInside = 0;
        {
            OneLibraryCueWriter writer(stick.pioneerUtf8());
            writer.createPlaylist("", "Delete Folder", true);
            oneLibraryInside = writer.createPlaylist("Delete Folder", "Inside", false);
            for (const std::size_t t : {2, 1, 0}) {
                require(writer.addToPlaylistById(oneLibraryInside, stick.files[t]), "added in OneLibrary");
            }
        }
        const std::string engineLibrary = stick.at.engineUtf8();
        infrastructure::engine::createEnginePlaylist(engineLibrary, {"Delete Folder"});
        const std::int64_t engineInside = infrastructure::engine::createEnginePlaylist(engineLibrary, {"Delete Folder", "Inside"});
        for (const std::size_t t : {2, 1, 0}) {
            require(infrastructure::engine::addToEnginePlaylistById(engineLibrary, engineInside, stick.engine[t]), "added in Engine");
        }
        const auto engineEntries = [&] {
            std::vector<std::int64_t> tracks;
            // Each entry was made before the one behind it.
            for (const auto &row : testing::sqlRows(stick.at.db, "SELECT trackId FROM PlaylistEntity WHERE listId = "
                                                                     + std::to_string(engineInside) + " ORDER BY id")) {
                tracks.push_back(std::stoll(row[0]));
            }
            return tracks;
        };
        requireSame(engineEntries(), {stick.engine[2], stick.engine[1], stick.engine[0]}, "precondition: in Engine's folder");

        list(stick, "Delete Repeat", {0, 1, 2, 3}, pioneers);
        pointPdbEntryAt(stick, "Delete Repeat", 3, 1);
        const std::string repeat = "playlist_id = (SELECT playlist_id FROM playlist WHERE name = 'Delete Repeat')";
        testing::execOnOneLibrary(pathToUtf8(stick.at.root), "UPDATE playlist_content SET content_id = " + std::to_string(stick.oneLibrary[1])
                                                                 + " WHERE content_id = " + std::to_string(stick.oneLibrary[3]) + " AND " + repeat);
        testing::execOnOneLibrary(pathToUtf8(stick.at.root), "UPDATE playlist_content SET sequenceNo = sequenceNo * 3 WHERE " + repeat);
        {
            const PdbRowWriter rows(stick.pdbFile);
            requireSame(rows.playlistTrackIds(pdbPlaylistId(rows, "Delete Repeat")),
                        {stick.pdb[0], stick.pdb[1], stick.pdb[2], stick.pdb[1]}, "precondition: twice in export.pdb");
        }
        require(oneLibraryRows(stick, "playlist_content", repeat + " AND content_id = " + std::to_string(stick.oneLibrary[1])).size() == 2,
                "precondition: twice in OneLibrary");

        const TrackDeletePlan chosen = choose(stick, stick.files[1]);
        require(chosen.playlists == std::set<std::string>{Alpha, Beta, "Delete Folder/Inside", "Delete Repeat"},
                "every playlist is named, the one in the folder by its whole path");
        const SaveLoopResult result = save(stick, {deleteOne(stick, chosen)});
        requireLanded(result, "in a folder and twice");
        require(result.notes.isEmpty(), "no playlist is a surprise: " + result.notes.join(QLatin1Char(' ')).toStdString());
        require(having(stick, 1).isEmpty(), "in a folder and twice: gone");
        requireSame(PdbRowWriter(stick.pdbFile).playlistTrackIds(pdbInside), {stick.pdb[2], stick.pdb[0]}, "the folder's, export.pdb");
        const std::vector<std::pair<std::int64_t, std::int64_t>> left{{stick.oneLibrary[2], 1}, {stick.oneLibrary[0], 2}};
        require(OneLibraryCueWriter(stick.pioneerUtf8()).playlistContentById(oneLibraryInside) == left, "the folder's, OneLibrary");
        requireSame(engineEntries(), {stick.engine[2], stick.engine[0]}, "the folder's, Engine");
        requirePlaylist(stick, "Delete Repeat", {0, 2}, "twice in one playlist", pioneers);
        requirePlaylist(stick, Alpha, {0, 2, 3}, "in a folder and twice");
    }
    std::cout << "case 12 (in a folder's playlist, and twice in one) OK\n";

    // 13. Two files whose names differ only in how the accent is written,
    //     each in every library and in a playlist of its own. In doubt at
    //     Save, because the other file is gone by then: left alone, and
    //     named. Both there: the chosen one's rows go, and no row or
    //     playlist entry of the other. Both chosen: two changes, and both go.
    {
        Stick stick = freshStick(fixture, "twins");
        if (const auto twins = testing::makeTwinFiles(stick.at.root, "both")) {
            const auto plant = [&](const std::string &relative, const std::string &title, const std::string &playlist) {
                testing::plantRekordboxRow(stick.at, relative, title, playlist);
                testing::plantOneLibraryRow(stick.at, relative, title);
                testing::plantEngineRowFor(stick.at, relative, title, playlist);
            };
            plant(twins->composed, "Composed", "Twin One");
            plant(twins->decomposed, "Decomposed", "Twin Two");
            const std::string composed = pathToUtf8(stick.at.root / pathFromUtf8(twins->composed));
            const std::string decomposed = pathToUtf8(stick.at.root / pathFromUtf8(twins->decomposed));
            const auto listed = [&](const std::string &path) {
                const infrastructure::cleanup::PendingDeletionManifest manifest(
                    pathToUtf8(infrastructure::paths::stickPendingDeletions(stick.at.root)));
                const auto entries = manifest.list();
                return std::count_if(entries.begin(), entries.end(), [&](const auto &entry) { return entry.filePath == path; });
            };
            const auto rows = testing::rowsOnStick(stick.at);
            const fs::path aside = stick.at.root / "aside.mp3";
            const std::int64_t others = testing::rootPlaylistTracks(stick.at.db, "Twin Two").front();

            // Both read before either file is moved.
            const TrackDeletePlan one = choose(stick, composed);
            const TrackDeletePlan two = choose(stick, decomposed);
            fs::rename(pathFromUtf8(decomposed), aside);
            const SaveLoopResult doubt = save(stick, {deleteOne(stick, one)});
            require(doubt.error.isEmpty() && doubt.skippedIds.size() == 1, "in doubt: a skip: " + doubt.error.toStdString());
            require(doubt.notes.join(QLatin1Char(' ')).contains(QStringLiteral("\"Composed\" was not deleted")), "in doubt: said");
            require(testing::rowsOnStick(stick.at) == rows && listed(composed) == 0, "in doubt: nothing is gone");
            fs::rename(aside, pathFromUtf8(decomposed));

            const SaveLoopResult result = save(stick, {deleteOne(stick, one)});
            requireLanded(result, "one of two");
            require(result.info.join(QLatin1Char(' ')).contains(QStringLiteral("stays on the stick for now")),
                    "one of two: Free Up Space keeps its file beside the other");
            const auto left = testing::rowsOnStick(stick.at);
            require(left == testing::withoutTitle(rows, "Composed") && left.size() + 3 == rows.size(),
                    "one of two: its three rows go, and no other");
            requireSame(testing::rootPlaylistTracks(stick.at.db, "Twin Two"), {others}, "one of two: the other's playlist");
            requireSame(testing::rootPlaylistTracks(stick.at.db, "Twin One"), {}, "one of two: its own playlist");
            require(listed(composed) == 1 && listed(decomposed) == 0, "one of two: its file alone waits for Free Up Space");
            const SaveLoopResult undone = testing::undoSave(result, stick.at.pioneerPath(), stick.at.enginePath());
            require(undone.error.isEmpty() && testing::rowsOnStick(stick.at) == rows, "one of two, undone: " + undone.error.toStdString());

            // One of the two beside a track of another name.
            {
                const SaveLoopResult mixed = save(stick, {deleteOne(stick, one), deleteOne(stick, choose(stick, stick.files[1]))});
                requireLanded(mixed, "one of two and another");
                require(mixed.info.size() == 2 && mixed.info[0].startsWith(QStringLiteral("The files of the deleted tracks stay"))
                            && mixed.info[1].startsWith(QStringLiteral("Free Up Space keeps a file for now")),
                        "one of two and another: " + mixed.info.join(QLatin1Char(' ')).toStdString());
                const SaveLoopResult back = testing::undoSave(mixed, stick.at.pioneerPath(), stick.at.enginePath());
                require(back.error.isEmpty() && testing::rowsOnStick(stick.at) == rows, "one of two and another, undone: "
                                                                                            + back.error.toStdString());
            }

            const std::vector<std::shared_ptr<PendingChange>> changes{deleteOne(stick, one), deleteOne(stick, two)};
            require(changes[0]->id() != changes[1]->id(), "two files are two changes");
            const SaveLoopResult both = save(stick, changes);
            requireLanded(both, "both");
            require(both.info == QStringList{QStringLiteral("The files of the deleted tracks stay on the stick until you run Free Up Space.")},
                    "both: neither keeps the other's file: " + both.info.join(QLatin1Char(' ')).toStdString());
            require(testing::rowsOnStick(stick.at) == testing::withoutTitle(testing::withoutTitle(rows, "Composed"), "Decomposed"),
                    "both: the rows of each go");
            require(listed(composed) == 1 && listed(decomposed) == 1, "both: both files wait for Free Up Space");
            std::cout << "case 13 (two files under one path key) OK\n";
        }
    }

    // 14. Another row whose path cannot be read, which may be the same
    //     track: it stays, and the summary names it once. Not said when
    //     every path was read.
    {
        Stick stick = freshStick(fixture, "unread");
        infrastructure::pathUnreadableForTesting = [&](std::string_view format, std::string_view id) {
            return format == "onelibrary" && id == std::to_string(stick.oneLibrary[3]);
        };
        const TrackDeletePlan chosen = choose(stick, stick.files[1]);
        const SaveLoopResult result = save(stick, {deleteOne(stick, chosen)});
        infrastructure::pathUnreadableForTesting = nullptr;
        requireLanded(result, "a path unread");
        require(having(stick, 1).isEmpty() && having(stick, 3) == AllLibraries, "a path unread: the chosen track goes, that one stays");
        const QString notes = result.notes.join(QLatin1Char('\n'));
        require(result.notes.size() == 1 && notes.contains(QStringLiteral("\"Title d3.mp3\""))
                    && notes.contains(QStringLiteral("could not be read")) && notes.contains(QStringLiteral("rekordbox")),
                "a path unread: said: " + notes.toStdString());

        const SaveLoopResult plain = save(stick, {deleteOne(stick, choose(stick, stick.files[2]))});
        requireLanded(plain, "every path read");
        require(plain.notes.isEmpty(), "every path read: nothing to say: " + plain.notes.join(QLatin1Char(' ')).toStdString());
    }
    std::cout << "case 14 (a row whose path cannot be read) OK\n";

    // 15. One file when the track was chosen, a second under its key made
    //     before Save, and a row in a third spelling, here capitals, that
    //     may mean either: left alone and named, with its playlist. Chosen
    //     again, it is refused before anything is staged.
    {
        Stick stick = freshStick(fixture, "third");
        if (const auto twins = testing::makeTwinFiles(stick.at.root, "third")) {
            const std::string composed = pathToUtf8(stick.at.root / pathFromUtf8(twins->composed));
            const fs::path second = stick.at.root / pathFromUtf8(twins->decomposed);
            const fs::path aside = stick.at.root / "aside.mp3";
            fs::rename(second, aside);
            testing::plantRekordboxRow(stick.at, twins->composed, "Composed", "Third One");
            testing::plantEngineRowFor(stick.at, twins->composed, "Composed", "Third One");
            const TrackDeletePlan chosen = choose(stick, composed);
            fs::rename(aside, second);
            testing::plantOneLibraryRow(stick.at, "Contents/Twins/THIRD\xC3\xA9.mp3", "Third");
            const auto rows = testing::rowsOnStick(stick.at);
            const auto entries = testing::rootPlaylistTracks(stick.at.db, "Third One");

            const SaveLoopResult doubt = save(stick, {deleteOne(stick, chosen)});
            require(doubt.error.isEmpty() && doubt.skippedIds.size() == 1, "a third spelling: a skip: " + doubt.error.toStdString());
            require(doubt.notes.join(QLatin1Char(' ')).contains(QStringLiteral("\"Composed\" was not deleted")), "a third spelling: said");
            require(testing::rowsOnStick(stick.at) == rows && !onPendingDeletions(stick, composed), "a third spelling: nothing is gone");
            requireSame(testing::rootPlaylistTracks(stick.at.db, "Third One"), entries, "a third spelling: its playlist");

            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.at.root));
            const QString refusal = trackDeleteRefusal(
                planTrackDelete(stick.at.pioneerPath(), stick.at.enginePath(), QString::fromStdString(composed)), QStringLiteral("Composed"));
            require(refusal.contains(QStringLiteral("more than one file of this name")),
                    "a third spelling, chosen again: refused, not: " + refusal.toStdString());
            std::cout << "case 15 (a third spelling beside a file made before Save) OK\n";
        }
    }

    // 16. A track whose file is missing, and one of almost the same name
    //     that got into one of the libraries before Save: not deleted, in
    //     each library in turn, and nothing of either is gone. Where only
    //     another library has it, it is the same file, and both rows go.
    for (const std::string library : {"rekordbox", "onelibrary", "engine", "another"}) {
        Stick stick = freshStick(fixture, "lost-" + library);
        if (const auto twins = testing::makeTwinFiles(stick.at.root, "lost")) {
            const auto plant = [&](const std::string &format, const std::string &relative, const std::string &title) {
                if (format == "rekordbox") {
                    testing::plantRekordboxRow(stick.at, relative, title);
                } else if (format == "onelibrary") {
                    testing::plantOneLibraryRow(stick.at, relative, title);
                } else {
                    testing::plantEngineRowFor(stick.at, relative, title);
                }
            };
            const bool another = library == "another";
            const std::string composed = pathToUtf8(stick.at.root / pathFromUtf8(twins->composed));
            fs::remove(pathFromUtf8(composed));
            plant(another ? "rekordbox" : library, twins->composed, "Lost");
            const TrackDeletePlan chosen = choose(stick, composed);
            plant(another ? "engine" : library, twins->decomposed, "There");
            const auto rows = testing::rowsOnStick(stick.at);

            const SaveLoopResult result = save(stick, {deleteOne(stick, chosen)});
            if (another) {
                requireLanded(result, "one file, two libraries");
                require(testing::rowsOnStick(stick.at) == testing::withoutTitle(testing::withoutTitle(rows, "Lost"), "There"),
                        "one file, two libraries: both rows go");
                continue;
            }
            require(result.error.isEmpty() && result.skippedIds.size() == 1, library + ": a skip: " + result.error.toStdString());
            require(result.notes.join(QLatin1Char(' ')).contains(QStringLiteral("\"Lost\" was not deleted")), library + ": said");
            require(testing::rowsOnStick(stick.at) == rows && !onPendingDeletions(stick, composed), library + ": nothing is gone");
        }
    }
    std::cout << "case 16 (a track whose file is missing, beside one of almost its name) OK\n";

    // 17. The record's companion (#368): the deleted track's genre goes with
    //     it, the other track's stays and so does the note
    //     of a track deleted earlier; the deleted one gets its own. Undo
    //     Last Save puts back the record and the companion, every byte. The
    //     planted tracks have no genre in any library, so "" (recorded: no
    //     genre) is what the libraries agree on.
    {
        Stick stick = freshStick(fixture, "companion");
        plantSyncRecord(stick);
        const fs::path root = stick.at.root;
        const std::string relative0 = baselineStickRelativePath(pathToUtf8(root), stick.files[0]);
        const std::string relative1 = baselineStickRelativePath(pathToUtf8(root), stick.files[1]);
        const infrastructure::local::GenreTrack kept{baselinePathKey(relative0), relative0};
        const infrastructure::local::GenreTrack gone{baselinePathKey(relative1), relative1};
        std::string error;
        require(infrastructure::local::writeRekordboxBaselineMoreKind(
                    root, infrastructure::local::DeletedKind,
                    {{"d", false, "contents/earlier.mp3", {"2026-12-24", "Artist", "Earlier", "1000"}, {}}},
                    [](const std::string &) {}, &error),
                "a d line is planted: " + error);
        require(infrastructure::local::writeRekordboxBaselineGenres(root, {{kept, ""}, {gone, ""}},
                                                                    [](const std::string &) {}, &error),
                "the genres are planted: " + error);
        const auto genres = [&] {
            return infrastructure::local::recordedGenres(infrastructure::local::readRekordboxBaselineMore(root));
        };
        require(genres().genreOf(gone.first, gone.second) == std::optional<std::string>("")
                    && genres().genreOf(kept.first, kept.second) == std::optional<std::string>(""),
                "precondition: both genres recorded");
        const fs::path companion = infrastructure::paths::stickRekordboxBaselineMore(root);
        const std::string recordBefore = testing::fileBytes(testing::baselineFileOf(stick.at));
        const std::string companionBefore = testing::fileBytes(companion);
        domain::Track rekordboxRow;
        for (const domain::Track &row : infrastructure::rekordbox::KaitaiRekordboxReader(stick.pioneerUtf8()).readTracks()) {
            if (row.sourceId == std::to_string(stick.pdb.at(1))) {
                rekordboxRow = row;
            }
        }
        require(!rekordboxRow.title.empty(), "precondition: rekordbox's row of the track");

        const SaveLoopResult result = save(stick, {deleteOne(stick, choose(stick, stick.files[1]))});
        requireLanded(result, "with a companion");
        const auto record = testing::readBaseline(stick.at);
        require(record && !record->findTrack(gone.first) && record->findTrack(kept.first),
                "the record moves on without the deleted track");
        require(!genres().genreOf(gone.first, gone.second), "the deleted track's genre goes with it");
        require(genres().genreOf(kept.first, kept.second) == std::optional<std::string>(""),
                "the other track's genre stays recorded");
        const auto after = infrastructure::local::readRekordboxBaselineMore(root);
        const auto deleted = after.countedLines(infrastructure::local::DeletedKind);
        require(deleted.size() == 2 && deleted[0].pathKey == "contents/earlier.mp3", "the earlier d line is kept");
        const auto notes = infrastructure::local::deletedTracks(root);
        require(notes.size() == 1 && notes[0].stickRelativePath == relative1, "the deleted track is noted, by its path");
        const std::string today = QDate::currentDate().toString(Qt::ISODate).toStdString();
        require(notes[0].date == today || QDate::currentDate().addDays(-1).toString(Qt::ISODate).toStdString() == notes[0].date,
                "with the day: " + notes[0].date);
        require(notes[0].title == rekordboxRow.title && notes[0].artist == rekordboxRow.artist,
                "and with rekordbox's title and artist: " + notes[0].artist + ", " + notes[0].title);
        require(std::abs(notes[0].lengthSeconds - rekordboxRow.durationSeconds) <= 0.5, "and its length");

        const SaveLoopResult undone = testing::undoSave(result, stick.at.pioneerPath(), stick.at.enginePath());
        require(undone.error.isEmpty(), "the undo: " + undone.error.toStdString());
        require(testing::fileBytes(testing::baselineFileOf(stick.at)) == recordBefore, "undone: the record, every byte");
        require(testing::fileBytes(companion) == companionBefore, "undone: the companion, every byte (d and g)");
        require(genres().genreOf(gone.first, gone.second) == std::optional<std::string>(""),
                "undone: the deleted track's genre is recorded again");
    }
    std::cout << "case 17 (the record's companion: the deleted track's genre goes, Undo brings both files back) OK\n";

    // 18. No companion and no record on the stick: the note makes the file,
    //     and Undo Last Save takes it away again.
    {
        Stick stick = freshStick(fixture, "note");
        const fs::path companion = infrastructure::paths::stickRekordboxBaselineMore(stick.at.root);
        require(!fs::exists(companion), "precondition: no companion");
        const SaveLoopResult result = save(stick, {deleteOne(stick, choose(stick, stick.files[1]))});
        requireLanded(result, "without a companion");
        require(infrastructure::local::deletedTracks(stick.at.root).size() == 1, "the deleted track is noted");
        const SaveLoopResult undone = testing::undoSave(result, stick.at.pioneerPath(), stick.at.enginePath());
        require(undone.error.isEmpty(), "the undo: " + undone.error.toStdString());
        require(!fs::exists(companion), "undone: no companion again");
    }
    std::cout << "case 18 (the note of a deleted track makes the companion, Undo takes it away) OK\n";

    // 19. A companion that a newer Seabass wrote: the track is deleted all
    //     the same, the file stays as it is, and the summary says what to
    //     look out for.
    {
        Stick stick = freshStick(fixture, "newer");
        const fs::path companion = infrastructure::paths::stickRekordboxBaselineMore(stick.at.root);
        fs::create_directories(companion.parent_path());
        std::string problem;
        const std::string body = "seabass-rekordbox-baseline-more\t2\t\tSeabass 9\n";
        const std::string sum = infrastructure::hashing::toHex(infrastructure::hashing::Sha256::of(body));
        std::ofstream(companion, std::ios::binary)
            << infrastructure::local::gzipBytes(body + "#sha256\t" + sum + "\n", &problem).value();
        const std::string before = testing::fileBytes(companion);
        const std::string exported = testing::fileBytes(pathFromUtf8(stick.pdbFile));
        const SaveLoopResult result = save(stick, {deleteOne(stick, choose(stick, stick.files[1]))});
        requireLanded(result, "with a newer companion");
        require(testing::fileBytes(companion) == before, "the newer companion is as it was");
        const QString notes = result.notes.join(QLatin1Char(' '));
        require(notes.contains(QStringLiteral("could not note on the stick what you deleted")),
                "the summary says so: " + notes.toStdString());
        // Exported again, nothing can tell that it was deleted: unticked,
        // as everything new is.
        {
            std::ofstream out(pathFromUtf8(stick.pdbFile), std::ios::binary | std::ios::trunc);
            out << exported;
        }
        const std::string engineRoot = stick.at.enginePath().toStdString();
        const auto proposal = domain::EngineUpdatePlanner::plan(application::buildEngineUpdateInput(
            infrastructure::rekordbox::KaitaiRekordboxReader(stick.pioneerUtf8()).readAll(),
            infrastructure::engine::LibdjinteropEngineReader(engineRoot).readAll(),
            infrastructure::local::readEngineUpdateStickFacts(stick.pioneerUtf8(), engineRoot)));
        require(proposal.deletionNotes == domain::DeletionNotes::NewerSeabass, "Sync knows that it cannot tell");
        require(!proposal.tracksToAdd.empty(), "the track is listed");
        for (const auto &add : proposal.tracksToAdd) {
            require(!add.header.checkedByDefault && add.header.reason == domain::EngineUpdateReason::DeletionsUnread,
                    "unticked, and why: " + add.header.reasonText);
        }
    }
    std::cout << "case 19 (a newer Seabass's companion: deleted all the same, and said) OK\n";

    // 20. rekordbox exports the stick again, with the deleted track: Sync
    //     lists it unticked, with why. export.pdb from before the delete
    //     stands for that export.
    {
        Stick stick = freshStick(fixture, "exported-again");
        const std::string exported = testing::fileBytes(pathFromUtf8(stick.pdbFile));
        requireLanded(save(stick, {deleteOne(stick, choose(stick, stick.files[1]))}), "before the next export");
        {
            std::ofstream out(pathFromUtf8(stick.pdbFile), std::ios::binary | std::ios::trunc);
            out << exported;
        }
        const std::string engineRoot = stick.at.enginePath().toStdString();
        const auto proposal = domain::EngineUpdatePlanner::plan(application::buildEngineUpdateInput(
            infrastructure::rekordbox::KaitaiRekordboxReader(stick.pioneerUtf8()).readAll(),
            infrastructure::engine::LibdjinteropEngineReader(engineRoot).readAll(),
            infrastructure::local::readEngineUpdateStickFacts(stick.pioneerUtf8(), engineRoot)));
        const std::string relative = baselineStickRelativePath(pathToUtf8(stick.at.root), stick.files[1]);
        int listed = 0;
        for (const auto &add : proposal.tracksToAdd) {
            if (add.stickRelativePath != relative) {
                require(add.header.reason != domain::EngineUpdateReason::DeletedBefore, "no other track was deleted");
                continue;
            }
            ++listed;
            require(!add.header.checkedByDefault && add.header.reasonText.starts_with("You deleted this track on ")
                        && add.header.reasonText.ends_with(". rekordbox has exported it again. Tick it to have it in Engine DJ."),
                    "the deleted track is unticked, and why: " + add.header.reasonText);
        }
        require(listed == 1, "the deleted track is listed");
        int places = 0;
        for (const auto &member : proposal.membership) {
            if (member.pathKey == baselinePathKey(relative)) {
                ++places;
                require(!member.header.checkedByDefault, "its place in " + member.playlistPath + " is unticked");
            }
        }
        require(places > 0, "its places in playlists are listed");
    }
    std::cout << "case 20 (rekordbox exports the deleted track again: Sync lists it unticked, and says why) OK\n";

    // 21. A damaged companion: the note begins a new one, and the summary
    //     says that the earlier notes are gone.
    {
        Stick stick = freshStick(fixture, "damaged");
        const fs::path companion = infrastructure::paths::stickRekordboxBaselineMore(stick.at.root);
        fs::create_directories(companion.parent_path());
        std::ofstream(companion, std::ios::binary) << "damaged";
        const SaveLoopResult result = save(stick, {deleteOne(stick, choose(stick, stick.files[1]))});
        requireLanded(result, "with a damaged companion");
        require(infrastructure::local::deletedTracks(stick.at.root).size() == 1, "the deleted track is noted");
        const QString notes = result.notes.join(QLatin1Char(' '));
        require(notes.contains(QStringLiteral("was damaged, so Seabass began a new one")),
                "the summary says so: " + notes.toStdString());
    }
    std::cout << "case 21 (a damaged companion: begun again, and said) OK\n";

    // 22. The companion is damaged after the delete, and the next save,
    //     which deletes nothing, replaces it with a good one. rekordbox
    //     exports the deleted track again: nothing on the stick says any
    //     more that it was deleted, so Sync leaves it unticked and says why.
    {
        Stick stick = freshStick(fixture, "damaged-later");
        plantSyncRecord(stick);
        const std::string exported = testing::fileBytes(pathFromUtf8(stick.pdbFile));
        requireLanded(save(stick, {deleteOne(stick, choose(stick, stick.files[1]))}), "before the damage");
        const fs::path companion = infrastructure::paths::stickRekordboxBaselineMore(stick.at.root);
        std::ofstream(companion, std::ios::binary | std::ios::trunc) << "damaged";
        const auto rows = findTrackRows(stick.at.pioneerPath(), stick.at.enginePath(), stick.files[0]);
        require(rows.refusal().empty(), "precondition: the other track can be rated: " + rows.refusal());
        requireLanded(save(stick, {std::make_shared<TrackFieldEditChange>(stick.at.pioneerPath(), stick.at.enginePath(),
                                                                          stick.files[0], "r1",
                                                                          TrackFieldValue{TrackField::Rating, 4, {}}, rows)}),
                      "a rating, with a damaged companion");
        require(infrastructure::local::readRekordboxBaselineMore(stick.at.root).companion
                    == infrastructure::local::BaselineMoreReading::File::Read,
                "precondition: that save replaced the damaged companion");
        {
            std::ofstream out(pathFromUtf8(stick.pdbFile), std::ios::binary | std::ios::trunc);
            out << exported;
        }
        const std::string engineRoot = stick.at.enginePath().toStdString();
        const auto proposal = domain::EngineUpdatePlanner::plan(application::buildEngineUpdateInput(
            infrastructure::rekordbox::KaitaiRekordboxReader(stick.pioneerUtf8()).readAll(),
            infrastructure::engine::LibdjinteropEngineReader(engineRoot).readAll(),
            infrastructure::local::readEngineUpdateStickFacts(stick.pioneerUtf8(), engineRoot)));
        const std::string relative = baselineStickRelativePath(pathToUtf8(stick.at.root), stick.files[1]);
        int listed = 0;
        for (const auto &add : proposal.tracksToAdd) {
            listed += add.stickRelativePath == relative ? 1 : 0;
            require(!add.header.checkedByDefault && add.header.reason == domain::EngineUpdateReason::DeletionsUnread,
                    "unticked, and why: " + add.header.reasonText);
        }
        require(listed == 1, "the deleted track is listed");
        const std::string intro = application::engineUpdateIntroText(proposal);
        require(intro.find("could not read which tracks you deleted") != std::string::npos, "and the page says it: " + intro);
    }
    std::cout << "case 22 (a damaged companion replaced by another save: no new track is ticked, and why) OK\n";

    // 23. 300 of the fixture's own tracks in one save (#564), out of
    //     export.pdb, OneLibrary and Engine: no other row goes. How long it
    //     took, and what it made of export.pdb, is printed for whoever
    //     reads this.
    {
        const Stick stick = freshStick(fixture, "many");
        QStringList files;
        for (const auto &[id, path] : PdbRowWriter(stick.pdbFile).trackFilePaths()) {
            if (!path.empty()) {
                files << QString::fromStdString(pathToUtf8(stick.at.root / pathFromUtf8(path.substr(path.front() == '/' ? 1 : 0))));
            }
        }
        std::vector<std::shared_ptr<PendingChange>> changes;
        std::set<QString> ids;
        std::size_t playlists = 0;
        std::size_t rowsGoing = 0;
        std::set<std::uint32_t> pdbIds;
        std::set<std::int64_t> oneLibraryIds;
        for (const TrackDeletePlan &plan : planTrackDeletes(stick.at.pioneerPath(), stick.at.enginePath(), files)) {
            if (changes.size() == 300) {
                break;
            }
            const bool planted = std::find(stick.files.begin(), stick.files.end(), plan.entry.filePath) != stick.files.end();
            if (!planted && trackDeleteReason(plan).isEmpty()
                && plan.having.contains(QStringLiteral("rekordbox")) && plan.having.contains(QStringLiteral("onelibrary"))) {
                const auto change = deleteOne(stick, plan);
                if (ids.insert(change->id()).second) {
                    changes.push_back(change);
                    playlists += plan.playlists.size();
                    for (const domain::Track &row : plan.entry.rows) {
                        if (row.format == "rekordbox") {
                            ++rowsGoing;
                            pdbIds.insert(static_cast<std::uint32_t>(std::stoul(row.sourceId)));
                        } else if (row.format == "onelibrary") {
                            oneLibraryIds.insert(std::stoll(row.sourceId));
                        }
                    }
                }
            }
        }
        require(changes.size() == 300, "300: that many tracks are in both of the player's libraries, not " + std::to_string(changes.size()));
        const std::size_t rowsBefore = PdbRowWriter(stick.pdbFile).trackFilePaths().size();
        const auto bytesBefore = fs::file_size(pathFromUtf8(stick.pdbFile));
        // Each playlist that loses any is written again once, on pages of
        // its own at worst; one holds more than 200 entries. An estimate:
        // on another fixture it may be the bound that is wrong.
        std::size_t newPages = 0;
        {
            const PdbRowWriter rows(stick.pdbFile);
            for (const auto &node : rows.playlistTree()) {
                const auto held = rows.playlistTrackIds(node.id);
                if (std::any_of(held.begin(), held.end(), [&](std::uint32_t id) { return pdbIds.count(id) > 0; })) {
                    newPages += 1 + held.size() / 200;
                }
            }
        }
        const PlayerLists expected = playerLists(stick, pdbIds, oneLibraryIds);
        require(expected.pdb.size() > 2 && expected.oneLibrary.size() > 2 && !oneLibraryIds.empty(),
                "300: precondition: the fixture's own playlists are compared");
        const Bytes before = databases(stick);
        infrastructure::WorkCounters::instance().reset();
        QElapsedTimer clock;
        clock.start();
        const SaveLoopResult result = save(stick, changes);
        const qint64 took = clock.elapsed();
        const auto commits = infrastructure::WorkCounters::instance().snapshot().pdbWriterCommits;
        requireLanded(result, "300");
        std::cout << "case 23: 300 of " << rowsBefore << " tracks, with " << playlists << " playlist memberships, deleted at Save in " << took
                  << " ms; export.pdb " << bytesBefore << " bytes, now " << fs::file_size(pathFromUtf8(stick.pdbFile)) << std::endl;
        require(PdbRowWriter(stick.pdbFile).trackFilePaths().size() == rowsBefore - rowsGoing, "300: that many rows are gone from export.pdb");
        requirePlaylist(stick, Beta, {3, 1, 0}, "300: a playlist of others");
        {
            const PlayerLists now = playerLists(stick, {}, {});
            requireSame(now.tracks, expected.tracks, "300: export.pdb's tracks are the old ones less the 300");
            require(now.pdb.size() == expected.pdb.size() && now.oneLibrary.size() == expected.oneLibrary.size(),
                    "300: no playlist came or went");
            for (const auto &[id, tracks] : expected.pdb) {
                require(now.pdb.count(id) == 1, "300: export.pdb still has playlist " + std::to_string(id));
                requireSame(now.pdb.at(id), tracks, "300: export.pdb's playlist " + std::to_string(id));
            }
            for (const auto &[id, tracks] : expected.oneLibrary) {
                require(now.oneLibrary.count(id) == 1, "300: OneLibrary still has playlist " + std::to_string(id));
                requireSame(now.oneLibrary.at(id), tracks, "300: OneLibrary's playlist " + std::to_string(id));
            }
        }
        require(commits == 1, "300: export.pdb is written once, not " + std::to_string(commits) + " times");
        require(fs::file_size(pathFromUtf8(stick.pdbFile)) <= bytesBefore + newPages * 4096,
                "300: export.pdb grows by one copy of each playlist at most (" + std::to_string(newPages) + " pages)");
        const SaveLoopResult undone = testing::undoSave(result, stick.at.pioneerPath(), stick.at.enginePath());
        require(undone.error.isEmpty(), "300: the undo: " + undone.error.toStdString());
        requireSameBytes(databases(stick), before, "300, undone");
    }
    std::cout << "case 23 (300 tracks in one save) OK\n";

    // 24. One of three cannot go: it alone stays, in its playlists, and is
    //     named; the other two go. The first of the save as well, which is
    //     the one the others go with.
    for (const std::size_t stays : {std::size_t{1}, std::size_t{3}}) {
        const std::string what = "track " + std::to_string(stays) + " of three stays";
        Stick stick = freshStick(fixture, "one_stays");
        std::vector<std::shared_ptr<PendingChange>> changes;
        for (const std::size_t t : {1, 2, 3}) {
            changes.push_back(deleteOne(stick, choose(stick, stick.files[t])));
        }
        const Bytes before = databases(stick);
        infrastructure::doubtAboutNameForTesting = [&](const fs::path &path) {
            return pathToUtf8(path) == stick.files[stays] ? infrastructure::nameTroubleCode(infrastructure::NameTrouble::Twins)
                                                          : std::error_code();
        };
        const SaveLoopResult result = save(stick, changes);
        infrastructure::doubtAboutNameForTesting = nullptr;
        require(result.error.isEmpty(), what + ": " + result.error.toStdString());
        require(result.appliedIds.size() == 3 && result.skippedIds == QStringList{changes[stays - 1]->id()}, what + ": it alone is a skip");
        const QString notes = result.notes.join(QLatin1Char('\n'));
        require(notes.contains(QStringLiteral("\"Title d%1.mp3\" was not deleted: ").arg(stays)), what + ": named: " + notes.toStdString());
        for (const std::size_t t : {1, 2, 3}) {
            require(having(stick, t) == (t == stays ? AllLibraries : QStringList()), what + ": the rows of track " + std::to_string(t));
            require(onPendingDeletions(stick, stick.files[t]) == (t != stays), what + ": the file of track " + std::to_string(t));
        }
        requirePlaylist(stick, Alpha, {0, stays}, what);
        requirePlaylist(stick, Beta, stays == 1 ? std::vector<std::size_t>{1, 0} : std::vector<std::size_t>{3, 0}, what);
        const SaveLoopResult undone = testing::undoSave(result, stick.at.pioneerPath(), stick.at.enginePath());
        require(undone.error.isEmpty(), what + ": the undo: " + undone.error.toStdString());
        requireSameBytes(databases(stick), before, what + ", undone");
    }
    std::cout << "case 24 (one of three left alone and named, the others deleted) OK\n";

    // 25. Engine's cues of one of them do not read: no reason to keep it,
    //     nor the other. And one track chosen twice is deleted once.
    {
        Stick stick = freshStick(fixture, "damaged_cues");
        const auto first = deleteOne(stick, choose(stick, stick.files[1]));
        const TrackDeletePlan second = choose(stick, stick.files[2]);
        const std::string row = "FROM PerformanceData WHERE trackId = " + std::to_string(stick.engine[1]);
        require(testing::sqlScalar(stick.at.db, "SELECT count(*) " + row) == 1, "precondition: Engine has a place for its cues");
        sql(stick, "UPDATE PerformanceData SET quickCues = x'0000001078' WHERE trackId = " + std::to_string(stick.engine[1]));
        requireLanded(save(stick, {first, deleteOne(stick, second), deleteOne(stick, second)}), "damaged cues");
        require(having(stick, 1).isEmpty() && having(stick, 2).isEmpty(), "damaged cues: both are gone");
        require(testing::sqlScalar(stick.at.db, "SELECT count(*) " + row) == 0, "damaged cues: they went too");
        requirePlaylist(stick, Alpha, {0, 3}, "damaged cues");
        requirePlaylist(stick, Beta, {3, 0}, "damaged cues");
    }
    std::cout << "case 25 (a damaged Engine row of one, and one chosen twice) OK\n";

    // 26. Cancel keeps all of them or none: pressed once the first is
    //     deleted all three are, pressed as they are looked up none is.
    for (const bool looking : {false, true}) {
        const std::string what = looking ? "cancelled while they are looked up" : "cancelled after the first";
        Stick stick = freshStick(fixture, "cancelled");
        std::vector<std::shared_ptr<PendingChange>> changes;
        for (const std::size_t t : {1, 2, 3}) {
            changes.push_back(deleteOne(stick, choose(stick, stick.files[t])));
        }
        const Bytes before = databases(stick);
        application::CancellationToken token;
        bool asked = false;
        QStringList labels;
        if (looking) {
            infrastructure::doubtAboutNameForTesting = [&](const fs::path &path) {
                if (pathToUtf8(path) == stick.files[2]) {
                    asked = true;
                    token.cancel();
                }
                return std::error_code();
            };
        } else {
            setChangeAppliedHookForTesting([&](const QString &, SaveContext &) {
                asked = true;
                token.cancel();
            });
        }
        SaveLoopResult result;
        {
            SaveContext ctx(token, application::NullProgressReporter::instance(), [&](const QString &label) { labels << label; },
                            stick.at.pioneerPath(), stick.at.enginePath());
            result = runSaveLoop(changes, ctx);
        }
        infrastructure::doubtAboutNameForTesting = nullptr;
        setChangeAppliedHookForTesting({});
        // "Deleting" is said once a cancel keeps none of them, not before.
        require(labels.contains(QStringLiteral("Looking up 3 tracks")), what + ": the label as they are looked up");
        require(labels.contains(QStringLiteral("Deleting 3 tracks")) == !looking, what + ": the label as they are deleted");
        require(asked, what + ": precondition: the cancel was pressed");
        require(result.error.isEmpty(), what + ": " + result.error.toStdString());
        require(result.cancelled, what + ": the save says it was cancelled");
        require(result.appliedIds.size() == (looking ? 0 : 3), what + ": " + std::to_string(result.appliedIds.size()) + " landed");
        for (const std::size_t t : {1, 2, 3}) {
            require(having(stick, t) == (looking ? AllLibraries : QStringList()), what + ": the rows of track " + std::to_string(t));
            require(onPendingDeletions(stick, stick.files[t]) != looking, what + ": the file of track " + std::to_string(t));
        }
        requirePlaylist(stick, Alpha, looking ? std::vector<std::size_t>{0, 1, 2, 3} : std::vector<std::size_t>{0}, what);
        require(!looking || databases(stick).pdb == before.pdb, what + ": export.pdb is as it was");
    }
    std::cout << "case 26 (a cancel keeps all of them or none) OK\n";

    // 27. The stick pulled at every durable step of a save of two deletes:
    //     every write from there on fails, or the stick's folder is gone.
    //     Then either both are deleted everywhere, or the records noted on
    //     the stick bring back every byte.
    {
        const Stick stick = freshStick(fixture, "pulled");
        const std::vector<TrackDeletePlan> plans{choose(stick, stick.files[1]), choose(stick, stick.files[2])};
        const fs::path asMade = fs::path(stick.at.root) += ".as-made";
        const fs::path away = fs::path(stick.at.root) += ".away";
        fs::remove_all(asMade);
        fs::remove_all(away);
        fs::copy(stick.at.root, asMade, fs::copy_options::recursive);
        const Bytes before = databases(stick);
        const auto again = [&] {
            fs::remove_all(stick.at.root);
            fs::copy(asMade, stick.at.root, fs::copy_options::recursive);
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.at.root));
        };
        const std::string root = pathToGenericUtf8(stick.at.root) + "/";
        const auto onStick = [&](const std::string &path) { return pathToGenericUtf8(pathFromUtf8(path)).rfind(root, 0) == 0; };
        const auto saveBoth = [&] { return save(stick, {deleteOne(stick, plans[0]), deleteOne(stick, plans[1])}); };
        std::size_t steps = 0;
        infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep) {
            steps += onStick(path) ? 1 : 0;
            return 0;
        });
        requireLanded(saveBoth(), "with no pull");
        require(steps >= 4, "precondition: the save has durable steps on the stick, not " + std::to_string(steps));
        for (const bool folderGone : {false, true}) {
#if defined(_WIN32)
            // Windows does not rename a folder with a file open in it.
            if (folderGone) {
                continue;
            }
#endif
            std::size_t cutOff = 0;
            for (std::size_t pullAt = 0; pullAt <= steps; ++pullAt) {
                const std::string what = std::string(folderGone ? "the folder gone" : "no write") + " from step " + std::to_string(pullAt);
                again();
                std::size_t seen = 0;
                bool taken = false;
                infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep) {
                    if (!onStick(path) || seen++ < pullAt) {
                        return 0;
                    }
                    if (folderGone && !taken) {
                        taken = true;
                        fs::rename(stick.at.root, away);
                    }
                    return EIO;
                });
                const SaveLoopResult result = saveBoth();
                infrastructure::setDurableStepFailureForTests({});
                if (taken) {
                    require(!fs::exists(stick.at.root), what + ": the save makes nothing where the stick was");
                    fs::rename(away, stick.at.root);
                }
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.at.root));
                if (result.error.isEmpty()) {
                    require(having(stick, 1).isEmpty() && having(stick, 2).isEmpty(), what + ": saved, so both are gone everywhere");
                    requirePlaylist(stick, Alpha, {0, 3}, what);
                    continue;
                }
                ++cutOff;
                const std::string backupDir = pathToUtf8(stick.at.root / "Seabass" / "backups");
                std::vector<UndoableBackup> noted;
                for (const std::string &id : infrastructure::backup::interruptedSaveRecords(backupDir)) {
                    noted.push_back({QString::fromStdString(backupDir), QString::fromStdString(id), {}, {}});
                }
                if (!noted.empty()) {
                    const SaveLoopResult undone = save(stick, {std::make_shared<RestoreBackupsChange>(noted)});
                    require(undone.error.isEmpty(), what + ": the undo: " + undone.error.toStdString());
                }
                requireSameBytes(databases(stick), before, what + (noted.empty() ? ", nothing noted" : ", undone"));
                require(!onPendingDeletions(stick, stick.files[1]) && !onPendingDeletions(stick, stick.files[2]),
                        what + ": no file is listed");
            }
            require(cutOff > 0, "precondition: a pull cut the save off");
            std::cout << "case 27: " << cutOff << " of " << steps + 1 << " pulls cut the save off, "
                      << (folderGone ? "the folder gone" : "no write going through") << "\n";
        }
        fs::remove_all(asMade);
    }
    std::cout << "case 27 (pulled at every durable step) OK\n";

    // 28. Pulled in the middle of the two deletes, the stick back, Carry On:
    //     both are deleted, and Undo Last Save goes back to before both
    //     saves. As export.pdb is written, with OneLibrary done, and as the
    //     files are listed, with all three done.
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [](const QString &) { return EditSessionRegistry::ProbedIdentity{QStringLiteral("uuid-delete"), true}; });
    LibraryEditSession::setCarryOnCheckForTesting([](const std::string &, const std::string &) { return std::vector<std::string>(); });
    for (const std::string &cutAt : {std::string("export.pdb"), std::string("pending-deletions")}) {
        const std::string what = "carried on from " + cutAt;
        Stick stick = freshStick(fixture, "carry_on");
        const std::vector<TrackDeletePlan> plans{choose(stick, stick.files[1]), choose(stick, stick.files[2])};
        const Bytes before = databases(stick);
        EditSessionRegistry registry(std::make_unique<infrastructure::local::FileLibraryEditLockStore>(
            testing::scratchRoot() / "delete_track_from_stick_locks"));
        LibraryEditSession *session = registry.openSession(QStringLiteral("carry-on-") + QString::fromStdString(cutAt), QStringLiteral("S"),
                                                           stick.at.pioneerPath(), stick.at.enginePath());
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        const auto errorOf = [&](const std::function<void()> &run) {
            run();
            require(tests::waitUntil([&] { return !finished.isEmpty(); }), what + ": it ends");
            return finished.takeFirst().at(0).toMap().value(QStringLiteral("error")).toString();
        };
        for (const TrackDeletePlan &plan : plans) {
            require(session->stage(DeleteTracksChange::forTrack(stick.at.pioneerPath(), stick.at.enginePath(), plan.entry, plan.playlists)),
                    what + ": staged");
        }
        std::atomic<bool> pulled{false};
        infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep) {
            if (!pulled && isStickFile(stick, path) && path.find(cutAt) != std::string::npos) {
                pulled = true;
            }
            return pulled ? EIO : 0;
        });
        const QString cut = errorOf([&] { session->save(); });
        infrastructure::setDurableStepFailureForTests({});
        session->setStickPresent(false, QStringLiteral("hardware"));
        require(pulled && !cut.isEmpty(), what + ": precondition: the pull cut the save off");
        require(session->interruptedSave() && session->pendingCount() == 2, what + ": both still wait, with a save to carry on");
        session->setStickPresent(true, QStringLiteral("hardware"));
        const QString carried = errorOf([&] {
            session->confirmCarryOn();
            session->save();
        });
        require(carried.isEmpty(), what + ": " + carried.toStdString());
        require(having(stick, 1).isEmpty() && having(stick, 2).isEmpty() && session->pendingCount() == 0, what + ": both are gone");
        requirePlaylist(stick, Alpha, {0, 3}, what);
        requirePlaylist(stick, Beta, {3, 0}, what);
        require(onPendingDeletions(stick, stick.files[1]) && onPendingDeletions(stick, stick.files[2]), what + ": both files are listed");
        const QString undone = errorOf([&] { session->undoLastSave(); });
        require(undone.isEmpty(), what + ": the undo: " + undone.toStdString());
        requireSameBytes(databases(stick), before, what + ", undone");
    }
    std::cout << "case 28 (Carry On after a pull between the libraries) OK\n";

    std::cout << "delete_track_from_stick_test: all cases passed\n";
    return 0;
}
