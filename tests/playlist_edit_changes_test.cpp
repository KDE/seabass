// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Browse's playlist edits through the real save loop, on a stick holding
// the same playlists in all three libraries: rekordbox's own export.pdb
// (tests/fixtures/pdb_playlist_tree/3-folder.pdb: Q1 with a01..a05, folder
// F1 holding F1A with b01 and c01), the OneLibrary database rekordbox
// started from with the same playlists made in it, and an Engine library
// built to match. RemoveFromPlaylistChange takes a03 out of Q1 in all
// three, by path; DeletePlaylistChange deletes F1A from the folder F1 in
// all three, tracks kept, and never the folder.

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <iostream>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/playlist_order.hpp"
#include "domain/playlist_sync.hpp"
#include "gui/edit/changes/align_playlist_change.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/delete_tracks_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/local/engine_folder_marks.hpp"
#include "infrastructure/local/playlist_tracks_children_file.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "scratch_path.hpp"

// After the project's headers: sqlcipher_dyn.hpp (through the OneLibrary
// writer) declares names sqlite3.h defines as macros.
#include <sqlite3.h>

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

struct File
{
    const char *relative;  // under the stick's Contents/
    uint32_t pdbId;        // the row id in the fixture's export.pdb
};
const File A01{"Tone Artist 01/Tone Album 01/a01.mp3", 1};
const File A02{"Tone Artist 02/Tone Album 02/a02.mp3", 2};
const File A03{"Tone Artist 03/Tone Album 03/a03.mp3", 3};
const File A04{"Tone Artist 04/Tone Album 04/a04.mp3", 4};
const File A05{"Tone Artist 05/Tone Album 01/a05.mp3", 5};
const File B01{"Nouvel Artiste/Nouvel Album/b01.mp3", 13};
const File C01{"Tone Artist 01/Tone Album 01/c01.mp3", 14};
const File A10{"Tone Artist 05/Tone Album 02/a10.mp3", 0};  // in no playlist; pdb id looked up

std::vector<std::int64_t> engineMembers(const fs::path &library, const std::string &path)
{
    auto db = djinterop::engine::load_database(pathToUtf8(library));
    std::optional<djinterop::playlist> current;
    size_t start = 0;
    while (start <= path.size()) {
        const size_t slash = path.find('/', start);
        const std::string part = path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        current = current ? current->sub_playlist_by_name(part) : db.root_playlist_by_name(part);
        if (!current) {
            return {-1};
        }
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    std::vector<std::int64_t> ids;
    for (const auto &t : current->tracks()) {
        ids.push_back(t.id());
    }
    return ids;
}

// How many rows of the library's m.db name `trackId`: its Track row plus
// every PerformanceData, PlaylistEntity, PreparelistEntity row.
int engineRowsNaming(const fs::path &library, std::int64_t trackId)
{
    std::string error;
    const int rows = infrastructure::engine::engineRowsNamingTrack(pathToUtf8(library / "Database2" / "m.db"), trackId, &error);
    assert(rows >= 0 && error.empty());
    return rows;
}

}  // namespace

// Several moved by single moves (#564): made one after another they give
// the order orderWithRunAt() has, and one that needs none is told so.
static void severalBySingleMoves()
{
    const std::vector<int> five{0, 1, 2, 3, 4};
    assert(!placesForRunAt(five, {1, 7}, 0) && "one it does not hold");
    assert(!placesForRunAt(five, {1, 1}, 0) && "one named twice");
    assert(!placesForRunAt(five, {}, 0));
    assert(placesForRunAt(five, {1, 3}, 1) == std::vector<int>({-1, 2}));
    assert(placesForRunAt(five, {0, 1}, 3) == std::vector<int>({4, 4}));
    assert(placesForRunAt(five, {3, 1}, 0) == std::vector<int>({0, 1}));
    std::mt19937 random(564);
    for (int round = 0; round < 5000; ++round) {
        std::vector<int> order(1 + random() % 9);
        std::iota(order.begin(), order.end(), 0);
        std::shuffle(order.begin(), order.end(), random);
        std::vector<int> run = order;
        std::shuffle(run.begin(), run.end(), random);
        run.resize(1 + random() % order.size());
        const int toIndex = static_cast<int>(random() % (order.size() + 2));
        const auto places = placesForRunAt(order, run, toIndex);
        assert(places && places->size() == run.size());
        std::vector<int> moved = order;
        for (size_t i = 0; i < run.size(); ++i) {
            const int to = (*places)[i];
            if (to < 0) {
                continue;
            }
            const auto at = std::find(moved.begin(), moved.end(), run[i]);
            assert(at - moved.begin() != to && "a move that moves nothing");
            moved.erase(at);
            assert(to <= static_cast<int>(moved.size()));
            moved.insert(moved.begin() + to, run[i]);
        }
        assert(moved == orderWithRunAt(order, run, toIndex));
    }
    std::cout << "several by single moves OK\n";
}

// One edit staged in a playlist of numbered tracks.
struct ListEdit
{
    enum Kind { Remove, Add, Move } kind;
    int id = 0;
    int toIndex = -1;
};

// The places of `edits` as Browse has them. A track the playlist holds and
// no edit took out is not added again.
static std::vector<StagedPlace<int>> placesOf(const std::vector<ListEdit> &edits, const std::vector<int> &held)
{
    std::set<int> in(held.begin(), held.end());
    std::vector<StagedPlace<int>> places;
    for (const ListEdit &edit : edits) {
        if (edit.kind == ListEdit::Remove) {
            in.erase(edit.id);
        } else if (edit.kind == ListEdit::Move || in.insert(edit.id).second) {
            places.push_back({edit.id, edit.toIndex, edit.kind == ListEdit::Add});
        }
    }
    return places;
}

// What Save leaves of `held` after `edits`, counted as the changes count.
static std::vector<int> savedAfter(const std::vector<ListEdit> &edits, const std::vector<int> &before)
{
    std::vector<std::int64_t> held(before.begin(), before.end());
    std::vector<CountedRow> rows;
    for (const ListEdit &edit : edits) {
        const bool in = std::find(held.begin(), held.end(), edit.id) != held.end();
        if (edit.kind == ListEdit::Remove) {
            if (std::none_of(rows.begin(), rows.end(), [&](const CountedRow &row) { return row.id == edit.id; })) {
                rows = countedRows(rows, held);
            }
            for (CountedRow &row : rows) {
                row.out = row.out || row.id == edit.id;
            }
            std::erase(held, edit.id);
            continue;
        }
        if (edit.kind == ListEdit::Add) {
            if (in) {
                continue;
            }
            held.push_back(edit.id);
            if (edit.toIndex < 0) {
                continue;
            }
        }
        rows = countedRows(rows, held);
        placeCounted(rows, {edit.id}, edit.toIndex);
        held.clear();
        for (const CountedRow &row : rows) {
            if (!row.out) {
                held.push_back(row.id);
            }
        }
    }
    return std::vector<int>(held.begin(), held.end());
}

// `moves` staged: each replaces the move before it, -1 none in its place.
static void stageMoves(std::vector<ListEdit> &edits, const std::vector<StagedPlace<int>> &moves)
{
    for (const StagedPlace<int> &move : moves) {
        std::erase_if(edits, [&](const ListEdit &edit) { return edit.kind == ListEdit::Move && edit.id == move.id; });
    }
    for (const StagedPlace<int> &move : moves) {
        if (move.toIndex >= 0) {
            edits.push_back({ListEdit::Move, move.id, move.toIndex});
        }
    }
}

// Moves among other edits waiting (#564): every row stays where the list
// shows it, and Save leaves that order, less the tracks taken out.
static void movesAmongOtherEdits()
{
    const std::vector<int> six{0, 1, 2, 3, 4, 5};
    {
        // One to leave above the drop: it is counted, and still is when it
        // is kept after all.
        std::vector<ListEdit> edits{{ListEdit::Remove, 0}};
        stageMoves(edits, movesPutting<int>(six, placesOf(edits, six), {4, 5}, 2));
        assert(orderAfter(six, placesOf(edits, six)) == std::vector<int>({0, 1, 4, 5, 2, 3}));
        assert(savedAfter(edits, six) == std::vector<int>({1, 4, 5, 2, 3}));
        edits.erase(edits.begin());
        assert(savedAfter(edits, six) == std::vector<int>({0, 1, 4, 5, 2, 3}));
        edits = {{ListEdit::Remove, 0}};
        stageMoves(edits, movesPutting<int>(six, placesOf(edits, six), {5}, 2));
        assert(savedAfter(edits, six) == std::vector<int>({1, 5, 2, 3, 4}));
    }
    {
        // Dragged again, after another was moved past its new place.
        std::vector<ListEdit> edits{{ListEdit::Move, 0, 3}, {ListEdit::Move, 5, 1}};
        assert(orderAfter(six, placesOf(edits, six)) == std::vector<int>({1, 5, 2, 3, 0, 4}));
        std::vector<ListEdit> toEnd = edits;
        stageMoves(toEnd, movesPutting<int>(six, placesOf(edits, six), {0}, std::nullopt));
        assert(savedAfter(toEnd, six) == std::vector<int>({1, 5, 2, 3, 4, 0}));
        stageMoves(edits, movesPutting<int>(six, placesOf(edits, six), {0}, 5));
        assert(savedAfter(edits, six) == std::vector<int>({1, 0, 5, 2, 3, 4}));
    }
    // A track listed twice counts once, by its first row, as it is shown.
    {
        std::vector<CountedRow> rows = countedRows({}, {7, 8, 7, 9, 5});
        assert(placeCounted(rows, {5}, 2));
        std::vector<std::int64_t> order;
        for (const CountedRow &row : rows) {
            order.push_back(row.id);
        }
        assert(order == std::vector<std::int64_t>({7, 8, 7, 5, 9}));
    }

    constexpr unsigned Seed = 20261229;
    std::cout << "moves among other edits, seed " << Seed << std::endl;
    std::mt19937 random(Seed);
    const auto below = [&](std::size_t n) { return static_cast<int>(random() % n); };
    for (int round = 0; round < 20000; ++round) {
        std::vector<int> held(2 + below(6));
        std::iota(held.begin(), held.end(), 0);
        std::vector<ListEdit> edits;
        const auto last = [&](int id, ListEdit::Kind kind) {
            int at = -1;
            for (std::size_t i = 0; i < edits.size(); ++i) {
                at = edits[i].kind == kind && edits[i].id == id ? static_cast<int>(i) : at;
            }
            return at;
        };
        const auto leaves = [&](int id) {
            const int out = last(id, ListEdit::Remove);
            return out >= 0 && out > last(id, ListEdit::Add);
        };
        const int steps = 1 + below(9);
        for (int step = 0; step < steps; ++step) {
            const std::vector<int> shown = orderAfter(held, placesOf(edits, held));
            const int id = below(held.size() + 3);
            const bool listed = std::find(shown.begin(), shown.end(), id) != shown.end();
            switch (below(5)) {
            case 0:
                if (const int added = last(id, ListEdit::Add); added >= 0) {
                    edits.erase(edits.begin() + added);
                } else if (listed && !leaves(id)) {
                    edits.push_back({ListEdit::Remove, id});
                }
                break;
            case 1:
                if (!listed || leaves(id)) {
                    edits.push_back({ListEdit::Add, id, below(2) == 0 ? -1 : below(shown.size() + 1)});
                }
                break;
            case 2:
                if (!edits.empty()) {
                    edits.erase(edits.begin() + below(edits.size()));
                }
                break;
            default: {
                std::vector<int> run = shown;
                std::shuffle(run.begin(), run.end(), random);
                run.resize(1 + below(std::min<std::size_t>(shown.size(), 3)));
                std::optional<int> next;
                int before = 0;
                const int gap = below(shown.size() + 1);
                for (std::size_t i = 0; i < shown.size() && !next; ++i) {
                    if (std::find(run.begin(), run.end(), shown[i]) != run.end()) {
                        continue;
                    }
                    if (static_cast<int>(i) >= gap) {
                        next = shown[i];
                    } else {
                        ++before;
                    }
                }
                const auto wanted = orderWithRunAt(shown, run, before);
                stageMoves(edits, movesPutting(held, placesOf(edits, held), run, next));
                assert(wanted && orderAfter(held, placesOf(edits, held)) == *wanted);
                break;
            }
            }
        }
        std::vector<int> shown = orderAfter(held, placesOf(edits, held));
        std::erase_if(shown, leaves);
        assert(savedAfter(edits, held) == shown);
    }
    std::cout << "moves among other edits OK\n";
}

int main(int argc, char **argv)
{
    severalBySingleMoves();
    movesAmongOtherEdits();
    if (argc < 3) {
        std::cerr << "usage: playlist_edit_changes_test <pdb_playlist_tree dir> <onelibrary_playlist_tree dir>\n";
        return 2;
    }
    const fs::path pdbFixtures = pathFromUtf8(argv[1]);
    const fs::path olFixture = pathFromUtf8(argv[2]);
    const fs::path stick = testing::scratchRoot() / "seabass_playlist_edit_changes_test";
    fs::remove_all(stick);
    const fs::path pioneer = stick / "PIONEER";
    const fs::path library = stick / "Engine Library";
    fs::create_directories(pioneer / "rekordbox");
    fs::copy_file(pdbFixtures / "3-folder.pdb", pioneer / "rekordbox" / "export.pdb");
    for (const char *name : {"exportLibrary.db", "exportLibrary.db-wal"}) {
        fs::copy_file(olFixture / "0-base" / "PIONEER" / "rekordbox" / name, pioneer / "rekordbox" / name);
    }
    const auto file = [&](const File &f) { return pathToUtf8(stick / "Contents" / f.relative); };
    {
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
        w.createPlaylist("", "Q1", false);
        for (const File &f : {A01, A02, A03, A04, A05}) {
            w.addToPlaylist("Q1", file(f));
        }
        w.createPlaylist("", "F1", true);
        w.createPlaylist("F1", "F1A", false);
        w.addToPlaylist("F1/F1A", file(B01));
        w.addToPlaylist("F1/F1A", file(C01));
    }
    std::map<std::string, std::int64_t> engineId;
    {
        auto db = djinterop::engine::create_database(pathToUtf8(library));
        auto q1 = db.create_root_playlist("Q1");
        auto f1 = db.create_root_playlist("F1");
        auto f1a = f1.create_sub_playlist("F1A");
        for (const File &f : {A01, A02, A03, A04, A05, B01, C01, A10}) {
            djinterop::track_snapshot s;
            s.relative_path = std::string("../Contents/") + f.relative;
            auto t = db.create_track(s);
            engineId[f.relative] = t.id();
            if (f.pdbId == 0) {
                continue;  // a10: in no playlist
            }
            (f.pdbId <= 5 ? q1 : f1a).add_track_back(t);
        }
    }
    const QString pioneerQ = pathToQString(pioneer);
    const QString libraryQ = pathToQString(library);
    // The folder-marks side store on the stick, which a change that writes
    // Engine playlist rows backs up with them (declared removable, so an
    // Undo takes a store the save created back).
    const std::string marksFile = pathToUtf8(infrastructure::local::engineFolderMarksFile(
        stick, infrastructure::engine::engineLibraryUuid(pathToUtf8(library))));

    // 1. Which libraries have a playlist, read from the stick.
    const QStringList all{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};
    assert(playlistWhereabouts(pioneerQ, libraryQ, "Q1").having == all);
    assert(playlistWhereabouts(pioneerQ, libraryQ, "F1/F1A").having == all);
    assert(playlistWhereabouts(pioneerQ, libraryQ, "Nope").having.isEmpty());
    std::cout << "case 1 (the libraries holding a playlist) OK\n";

    // 2. a03 out of Q1, in all three, by path.
    application::CancellationToken token;
    // Deletes the playlist these titles name, as Browse stages it.
    const auto deleteOf = [&](const std::vector<std::string> &titles, const QStringList &libraries) {
        const auto path = domain::PlaylistPath::of(titles);
        auto change = std::make_shared<DeletePlaylistChange>(pioneerQ, libraryQ, path->shown(), libraries);
        change->onlyOf(path);
        return change;
    };
    const auto save = [&](std::shared_ptr<PendingChange> change) {
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
        const SaveLoopResult result = runSaveLoop({change}, ctx);
        if (!result.error.isEmpty()) {
            std::cerr << "save: " << result.error.toStdString() << "\n";
        }
        assert(result.error.isEmpty());
        return result;
    };
    {
        const auto result = save(std::make_shared<RemoveFromPlaylistChange>(pioneerQ, libraryQ, "Q1", file(A03),
                                                                            QStringLiteral("Tone A03"), all));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
    }
    {
        infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
        uint32_t q1 = 0;
        for (const auto &n : rows.playlistTree()) {
            q1 = n.name == "Q1" ? n.id : q1;
        }
        // The new order's check refuses anything but the playlist's tracks:
        // a01, a02, a04, a05 is accepted (and changes nothing), so that is
        // exactly what Q1 holds.
        assert(!rows.reorderPlaylist(q1, {1, 2, 4, 5}) && "export.pdb's Q1 is a01, a02, a04, a05");
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
        const auto content = w.playlistContent("Q1");
        assert(content.size() == 4 && content[2].second == 3 && "OneLibrary renumbered");
        assert((engineMembers(library, "Q1")
                == std::vector<std::int64_t>{engineId[A01.relative], engineId[A02.relative], engineId[A04.relative],
                                             engineId[A05.relative]}));
    }
    {
        const auto result = save(std::make_shared<RemoveFromPlaylistChange>(pioneerQ, libraryQ, "Q1", file(A03),
                                                                            QStringLiteral("Tone A03"), all));
        assert(result.skippedIds.size() == 1 && "a track no longer there is a skip");
    }
    std::cout << "case 2 (a track out of a playlist in all three libraries) OK\n";

    // 3. The folder F1 is not deleted, nor Engine's F1 while it holds
    //    F1A: a delete takes nothing below the playlist named. F1A is
    //    deleted from all three, then Engine's F1, empty by then; the
    //    tracks stay, and so do the folders.
    {
        const auto f1 = playlistWhereabouts(pioneerQ, libraryQ, "F1");
        assert(f1.having == all);
        assert((f1.folders == QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")}));
        assert(f1.holdingOthers == all && "each holds F1A");
        auto result = save(std::make_shared<DeletePlaylistChange>(pioneerQ, libraryQ, "F1", all));
        assert(result.skippedIds.size() == 1 && "left alone everywhere: a skip");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "F1/F1A").having == all && "F1A stays in all three");
        result = save(deleteOf({"F1", "F1A"}, all));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
        result = save(std::make_shared<DeletePlaylistChange>(pioneerQ, libraryQ, "F1", all));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty() && "Engine's F1, empty now, is deleted");
    }
    assert((playlistWhereabouts(pioneerQ, libraryQ, "F1").having
            == QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")})
           && "the folders stay");
    assert(playlistWhereabouts(pioneerQ, libraryQ, "F1/F1A").having.isEmpty());
    {
        infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
        assert(rows.trackExists(B01.pdbId) && rows.trackExists(C01.pdbId) && "export.pdb keeps the tracks");
        assert(!rows.trackIdsWithFilePath("/Contents/" + std::string(B01.relative)).empty());
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
        assert(w.playlistContentRowsWithoutPlaylist() == 0);
        auto db = djinterop::engine::load_database(pathToUtf8(library));
        assert(db.track_by_id(engineId[B01.relative]).has_value() && "Engine keeps the tracks");
        assert(!db.root_playlist_by_name("F1").has_value());
    }
    assert(playlistWhereabouts(pioneerQ, libraryQ, "Q1").having == all && "the other playlist is untouched");
    std::cout << "case 3 (a playlist in a folder deleted from all three libraries, tracks kept; no folder, and no "
                 "Engine playlist holding another, deleted) OK\n";

    // 4. Deleting tracks that are in no playlist: a10 is in none in any
    //    library, a01 is in Q1. Only a10 goes, from all three, and its file
    //    is put on the pending-deletions list; a01 is left alone.
    {
        const std::string pdbPath = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        // As the scan hands them over: every library's row with its own
        // path. The rekordbox row's id is deliberately stale (a01's), as
        // after a re-export: the change must go by the path.
        const auto rowsFor = [&](const File &f, const std::string &rekordboxId) {
            std::vector<domain::Track> rows;
            for (const char *format : {"rekordbox", "onelibrary", "engine"}) {
                domain::Track t;
                t.format = format;
                t.filePath = file(f);
                t.sourceId = std::string(format) == "engine" ? std::to_string(engineId[f.relative])
                             : std::string(format) == "rekordbox" ? rekordboxId : "x";
                rows.push_back(t);
            }
            return rows;
        };
        const std::string a01Id = std::to_string(infrastructure::rekordbox::PdbRowWriter(pdbPath)
                                                     .trackIdsWithFilePath("/Contents/" + std::string(A01.relative)).front());
        std::vector<DeleteTracksChange::Entry> entries = {{file(A10), "Tone A10", "Tone Artist 05", rowsFor(A10, a01Id)},
                                                          {file(A01), "Tone A01", "Tone Artist 01", rowsFor(A01, a01Id)}};
        // a10 is its Track row and the PerformanceData row Engine's insert
        // trigger gave it; Delete Tracks has to take both.
        assert(engineRowsNaming(library, engineId[A10.relative]) == 2 && "a10: Track and PerformanceData");
        const auto result = save(std::make_shared<DeleteTracksChange>(pioneerQ, libraryQ, entries));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());

        infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
        assert(rows.trackIdsWithFilePath("/Contents/" + std::string(A10.relative)).empty() && "a10 out of export.pdb");
        assert(!rows.trackIdsWithFilePath("/Contents/" + std::string(A01.relative)).empty() && "a01 kept");
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
        bool a10Gone = false;
        try {
            w.addToPlaylist("Q1", file(A10));
        } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
            a10Gone = true;
        }
        assert(a10Gone && "a10 out of OneLibrary");
        assert(w.isInAnyPlaylist(file(A01)) && "a01 still in OneLibrary's Q1");
        auto db = djinterop::engine::load_database(pathToUtf8(library));
        assert(!db.track_by_id(engineId[A10.relative]).has_value() && "a10 out of Engine");
        assert(db.track_by_id(engineId[A01.relative]).has_value() && "a01 kept in Engine");
        assert(engineRowsNaming(library, engineId[A10.relative]) == 0 && "no PerformanceData row left behind for a10");
        assert(engineRowsNaming(library, engineId[A01.relative]) == 3 && "a01 keeps its rows and its Q1 entry");
        std::ifstream manifest(stick / "Seabass" / "orphaned" / "pending-deletions.jsonl");
        std::stringstream lines;
        lines << manifest.rdbuf();
        assert(lines.str().find("a10.mp3") != std::string::npos && "a10's file waits on the list");
        assert(lines.str().find("a01.mp3") == std::string::npos && "a01's file does not");
    }
    std::cout << "case 4 (tracks in no playlist deleted from all three, the file queued, a listed one kept) OK\n";

    // 5. Engine tracks found by path from a copy of the library (as a save
    //    writing through a scratch copy sees them), relative to the
    //    stick's real library folder.
    {
        const fs::path copy = testing::scratchRoot() / "seabass_playlist_edit_changes_scratch" / "Engine Library";
        fs::remove_all(copy.parent_path());
        fs::create_directories(copy.parent_path());
        fs::copy(library, copy, fs::copy_options::recursive);
        const auto ids = infrastructure::engine::engineTrackIdsForFile(pathToUtf8(copy), pathToUtf8(library), file(A02));
        assert(ids.size() == 1 && ids[0] == engineId[A02.relative] && "found from the copy, by the real folder's path");
        assert(infrastructure::engine::engineTrackIdsForFile(pathToUtf8(copy), pathToUtf8(copy), file(A02)).empty()
               && "relative to the copy itself, nothing matches");
        fs::remove_all(copy.parent_path());
    }
    std::cout << "case 5 (Engine tracks by path from a scratch copy) OK\n";

    // 6. A playlist called "AC/DC" beside a folder "AC" holding "DC": the
    //    path names two, so Browse refuses and a staged change fails
    //    rather than guess.
    {
        {
            auto db = djinterop::engine::load_database(pathToUtf8(library));
            db.create_root_playlist("AC/DC");
            db.create_root_playlist("AC").create_sub_playlist("DC");
        }
        assert(infrastructure::engine::enginePlaylistCountAtPath(pathToUtf8(library), "AC/DC") == 2);
        assert(playlistWhereabouts(pioneerQ, libraryQ, "AC/DC").several == QStringList{QStringLiteral("engine")});
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
        const SaveLoopResult result =
            runSaveLoop({std::make_shared<DeletePlaylistChange>(pioneerQ, libraryQ, "AC/DC", QStringList{QStringLiteral("engine")})}, ctx);
        assert(!result.error.isEmpty() && "an ambiguous path fails, it does not pick one");
        assert(infrastructure::engine::enginePlaylistCountAtPath(pathToUtf8(library), "AC/DC") == 2 && "both still there");
    }
    std::cout << "case 6 (an ambiguous playlist path is refused) OK\n";

    // 7. A new playlist, "Fresh", made empty in all three, at the top
    //    level and last there; asked again, every library has it: a skip.
    {
        assert(playlistWhereabouts(pioneerQ, libraryQ, "").onStick == all);
        assert(playlistWhereabouts(pioneerQ, QString(), "").onStick == (QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")}));
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Fresh").having.isEmpty());
        const auto result = save(std::make_shared<CreatePlaylistChange>(pioneerQ, libraryQ, "Fresh", all));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Fresh").having == all);
        infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
        uint32_t lastOrder = 0;
        std::string last;
        for (const auto &n : rows.playlistTree()) {
            if (n.parentId == 0 && n.sortOrder >= lastOrder) {
                lastOrder = n.sortOrder;
                last = n.name;
            }
            assert(n.name != "Fresh" || (!n.isFolder && n.parentId == 0));
        }
        assert(last == "Fresh" && "export.pdb: last at the top level");
        // Each reader of the stick's database closes before the next save:
        // Windows does not let the save replace a file that is open.
        assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(pioneer)).playlistContent("Fresh").empty());
        assert(engineMembers(library, "Fresh").empty());
        const auto again = save(std::make_shared<CreatePlaylistChange>(pioneerQ, libraryQ, "Fresh", all));
        assert(again.skippedIds.size() == 1 && "every library has it: a skip");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Fresh").several.isEmpty() && "not made twice");
    }
    std::cout << "case 7 (a new playlist made in all three libraries, once) OK\n";

    // 8. a03 (taken out of Q1 in case 2) added back, at the end, in all
    //    three; asked again, a skip. Then a playlist created and filled in
    //    one save, the create staged first.
    {
        const auto change = std::make_shared<AddToPlaylistChange>(pioneerQ, libraryQ, "Q1", file(A03),
                                                                  QStringLiteral("Tone A03"), all);
        const auto result = save(change);
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
        assert(!change->foundDone() && "added: not found done");
        infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
        uint32_t q1 = 0;
        for (const auto &n : rows.playlistTree()) {
            q1 = n.name == "Q1" ? n.id : q1;
        }
        assert(!rows.reorderPlaylist(q1, {1, 2, 4, 5, 3}) && "export.pdb's Q1 is a01, a02, a04, a05, a03");
        const auto content = infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(pioneer)).playlistContent("Q1");
        assert(content.size() == 5 && content.back().second == 5 && "OneLibrary: last");
        assert((engineMembers(library, "Q1")
                == std::vector<std::int64_t>{engineId[A01.relative], engineId[A02.relative], engineId[A04.relative],
                                             engineId[A05.relative], engineId[A03.relative]}));
        // #410: already in Q1 in every library, so nothing is added, and
        // the change says so: the summary counts it as found done, not as
        // added and not as a skip for something that went wrong.
        const auto againChange = std::make_shared<AddToPlaylistChange>(pioneerQ, libraryQ, "Q1", file(A03),
                                                                       QStringLiteral("Tone A03"), all);
        const auto again = save(againChange);
        assert(again.skippedIds.size() == 1 && "already there: a skip");
        assert(againChange->foundDone() && "#410: already in the playlist everywhere, found done");
        assert(engineMembers(library, "Q1").size() == 5
               && infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(pioneer)).playlistContent("Q1").size() == 5);

        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
        const SaveLoopResult both = runSaveLoop(
            {std::make_shared<CreatePlaylistChange>(pioneerQ, libraryQ, "Fresher", all),
             std::make_shared<AddToPlaylistChange>(pioneerQ, libraryQ, "Fresher", file(A02), QStringLiteral("Tone A02"), all)},
            ctx);
        assert(both.error.isEmpty() && both.appliedIds.size() == 2 && both.skippedIds.isEmpty());
        assert(engineMembers(library, "Fresher") == std::vector<std::int64_t>{engineId[A02.relative]});
        infrastructure::onelibrary::OneLibraryCueWriter w2(pathToUtf8(pioneer));
        assert(w2.playlistContent("Fresher").size() == 1);
        infrastructure::rekordbox::PdbRowWriter rows2(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
        uint32_t fresher = 0;
        for (const auto &n : rows2.playlistTree()) {
            fresher = n.name == "Fresher" ? n.id : fresher;
        }
        assert(fresher != 0 && !rows2.reorderPlaylist(fresher, {2}) && "export.pdb's Fresher is a02");
    }
    std::cout << "case 8 (a track added to a playlist in all three, also to one made in the same save) OK\n";

    // 9. Moving a track within Q1 (a01, a02, a04, a05, a03 after case 8)
    //    in all three: to the start, to the end, to the middle; the same
    //    move again and a file Q1 does not hold are skips, each library
    //    saying why. The order is read back from each library itself.
    {
        const std::string pdbPath = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        const auto pdbIdOf = [&](const File &f) {
            return infrastructure::rekordbox::PdbRowWriter(pdbPath).trackIdsWithFilePath("/Contents/" + std::string(f.relative)).front();
        };
        const auto assertOrder = [&](const std::vector<File> &files, const char *what) {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            uint32_t q1 = 0;
            for (const auto &n : rows.playlistTree()) {
                q1 = n.name == "Q1" ? n.id : q1;
            }
            std::vector<uint32_t> pdbWanted;
            std::vector<int64_t> olWanted;
            std::vector<std::int64_t> engineWanted;
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            for (const File &f : files) {
                pdbWanted.push_back(pdbIdOf(f));
                olWanted.push_back(w.contentIdsForFile(file(f)).front());
                engineWanted.push_back(engineId[f.relative]);
            }
            if (rows.playlistTrackIds(q1) != pdbWanted) {
                std::cerr << what << ": export.pdb's Q1 is not in the order asked\n";
                assert(false);
            }
            std::vector<int64_t> olOrder;
            std::vector<int64_t> sequence;
            for (const auto &[content, seq] : w.playlistContent("Q1")) {
                olOrder.push_back(content);
                sequence.push_back(seq);
            }
            if (olOrder != olWanted) {
                std::cerr << what << ": OneLibrary's Q1 is not in the order asked\n";
                assert(false);
            }
            assert((sequence == std::vector<int64_t>{1, 2, 3, 4, 5}) && "OneLibrary numbered from 1 again");
            if (engineMembers(library, "Q1") != engineWanted) {
                std::cerr << what << ": Engine's Q1 is not in the order asked\n";
                assert(false);
            }
        };
        const std::string logFile = infrastructure::backup::operationLogForStickRoot(
            infrastructure::backup::stickRootForCatalogPath(pathToUtf8(library)));
        const auto logSince = [&](std::streamoff from) {
            std::ifstream in(pathFromUtf8(logFile));
            std::stringstream all;
            all << in.rdbuf();
            return all.str().substr(std::min<size_t>(static_cast<size_t>(from), all.str().size()));
        };
        const auto logSize = [&]() { return static_cast<std::streamoff>(logSince(0).size()); };
        const auto move = [&](const File &f, int toIndex) {
            return std::make_shared<MoveInPlaylistChange>(pioneerQ, libraryQ, "Q1", file(f), QStringLiteral("Tone"), toIndex, all);
        };

        assertOrder({A01, A02, A04, A05, A03}, "before");
        {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const auto targets = move(A03, 0)->filesToBackup(ctx);
            assert(targets.size() == 3 && "every library it writes is backed up; a move within a playlist "
                                          "writes no folder marks, so not their store (#360 review, SHOULD 3)");
#if defined(_WIN32)
            // One spelling per target: a root handed over with '/' and joined with
            // fs::path's '\' read C:/x/PIONEER\rekordbox\export.pdb.
            for (const auto &target : targets) {
                assert((target.file.find('/') == std::string::npos || target.file.find('\\') == std::string::npos)
                       && "a backup target is spelled with one kind of separator");
            }
#endif
            assert(targets[0].file == pdbPath && targets[0].label == "playlist-move");
            assert(targets[1].file == infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer)));
            assert(targets[2].file == pathToUtf8(library / "Database2" / "m.db") && targets[2].label == "playlist-move");
            assert(std::none_of(targets.begin(), targets.end(), [&](const auto &t) { return t.file == marksFile; })
                   && "a move within a playlist leaves the marks store alone");
            assert(move(A03, 0)->id() == QStringLiteral("addcue:move-in-playlist:Q1") + PlaylistFileSeparator + QString::fromStdString(file(A03)));
            assert(move(A03, 0)->id() == move(A03, 3)->id() && "a second move of the file replaces the first");
        }

        std::streamoff mark = logSize();
        auto result = save(move(A03, 0));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
        assertOrder({A03, A01, A02, A04, A05}, "to the start");
        assert(logSince(mark).find("playlist-move: moved \"" + file(A03) + "\" to position 1 in \"Q1\" in 3 libraries")
               != std::string::npos);

        result = save(move(A03, 4));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
        assertOrder({A01, A02, A04, A05, A03}, "to the end");

        result = save(move(A01, 2));
        assert(result.appliedIds.size() == 1);
        assertOrder({A02, A04, A01, A05, A03}, "to the middle");

        result = save(move(A05, 99));
        assert(result.appliedIds.size() == 1);
        assertOrder({A02, A04, A01, A03, A05}, "past the end: last");

        mark = logSize();
        result = save(move(A01, 2));
        const std::string noop = logSince(mark);
        assert(result.skippedIds.size() == 1 && "already there: a skip");
        assertOrder({A02, A04, A01, A03, A05}, "a move to where it is");
        for (const char *library : {"rekordbox", "OneLibrary", "Engine DJ"}) {
            assert(noop.find("not moved in \"Q1\" there: " + std::string(library) + " has it there already") != std::string::npos);
        }
        assert(noop.find("playlist-move: \"" + file(A01) + "\" moved in \"Q1\" nowhere, skipped") != std::string::npos);

        mark = logSize();
        result = save(move(B01, 0));
        assert(result.skippedIds.size() == 1 && "not in the playlist: a skip");
        assertOrder({A02, A04, A01, A03, A05}, "a file Q1 does not hold");
        const std::string absent = logSince(mark);
        for (const char *library : {"rekordbox", "OneLibrary", "Engine DJ"}) {
            assert(absent.find("\"" + file(B01) + "\" not moved in \"Q1\" there: " + std::string(library)
                               + "'s playlist does not hold the file")
                   != std::string::npos);
        }

        // Only the libraries named are written: Engine keeps its order.
        result = save(std::make_shared<MoveInPlaylistChange>(pioneerQ, libraryQ, "Q1", file(A05), QStringLiteral("Tone"), 0,
                                                            QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")}));
        assert(result.appliedIds.size() == 1);
        assert((engineMembers(library, "Q1")
                == std::vector<std::int64_t>{engineId[A02.relative], engineId[A04.relative], engineId[A01.relative],
                                             engineId[A03.relative], engineId[A05.relative]}));
        result = save(move(A05, 0));
        assertOrder({A05, A02, A04, A01, A03}, "level again");

        // 9b. An add at a place (a track dropped between two rows): one
        //     change, the entry added and put there in each library. a03
        //     is taken out first each time, then added back at the start,
        //     in the middle, and past the end (last).
        const auto placedAdd = [&](const File &f, int toIndex) {
            return std::make_shared<AddToPlaylistChange>(pioneerQ, libraryQ, "Q1", file(f), QStringLiteral("Tone"), all,
                                                         toIndex);
        };
        const auto takeOut = [&](const File &f) {
            const auto out = save(std::make_shared<RemoveFromPlaylistChange>(pioneerQ, libraryQ, "Q1", file(f),
                                                                             QStringLiteral("Tone"), all));
            assert(out.appliedIds.size() == 1);
        };
        assert(placedAdd(A03, 2)->id() == AddToPlaylistChange::idFor("Q1", file(A03))
               && "a placed add and a plain one for the file replace each other");
        assert(placedAdd(A03, 2)->description() == QStringLiteral("Add \"Tone\" to \"Q1\" at position 3"));
        assert(placedAdd(A03, 2)->unit() == QStringLiteral("playlist entries") && placedAdd(A03, 2)->verb() == "added");
        {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            assert(placedAdd(A03, 2)->filesToBackup(ctx).size() == 3
                   && "every library it writes is backed up, not the marks store (an add writes no folder marks, "
                      "#360 review SHOULD 3); Q1 is no folder anywhere, so no pairing file (#361)");
        }

        takeOut(A03);
        mark = logSize();
        result = save(placedAdd(A03, 0));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
        assertOrder({A03, A05, A02, A04, A01}, "added at the start");
        assert(logSince(mark).find("playlist-add: added \"" + file(A03) + "\" to \"Q1\" at position 1 in 3 libraries")
               != std::string::npos);

        takeOut(A03);
        result = save(placedAdd(A03, 2));
        assert(result.appliedIds.size() == 1);
        assertOrder({A05, A02, A03, A04, A01}, "added in the middle");

        takeOut(A03);
        result = save(placedAdd(A03, 99));
        assert(result.appliedIds.size() == 1);
        assertOrder({A05, A02, A04, A01, A03}, "added past the end: last");

        // A library already holding the file is left alone, place and all.
        result = save(placedAdd(A01, 0));
        assert(result.skippedIds.size() == 1 && "already there: a skip");
        assertOrder({A05, A02, A04, A01, A03}, "not moved by an add left alone");

        // 9c. Edited in one library, the playlist is in that one's order in
        //     all of them after it, also where they differed before
        //     (Sebastian, 20 Dec). Told no library, each keeps its own.
        const auto only = [&](const char *library, const File &f, int toIndex) {
            const auto one = save(std::make_shared<MoveInPlaylistChange>(pioneerQ, libraryQ, "Q1", file(f), QStringLiteral("Tone"),
                                                                         toIndex, QStringList{QLatin1String(library)}));
            assert(one.appliedIds.size() == 1 && one.skippedIds.isEmpty());
        };
        const auto shownMove = [&](const char *library, const File &f, int toIndex) {
            auto change = move(f, toIndex);
            change->shownIn(QLatin1String(library));
            return change;
        };
        const auto engineOrder = [&](const std::vector<File> &files) {
            std::vector<std::int64_t> ids;
            for (const File &f : files) {
                ids.push_back(engineId[f.relative]);
            }
            return ids;
        };
        only("engine", A05, 4);      // Engine:     a02 a04 a01 a03 a05
        only("onelibrary", A03, 0);  // OneLibrary: a03 a05 a02 a04 a01
        result = save(move(A01, 0));
        assert(result.appliedIds.size() == 1);
        assert(engineMembers(library, "Q1") == engineOrder({A01, A02, A04, A03, A05}) && "told no library: its own order");
        result = save(shownMove("engine", A01, 4));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty() && result.notes.isEmpty());
        assertOrder({A02, A04, A03, A05, A01}, "Engine's order in all three");

        only("rekordbox", A01, 0);
        only("engine", A02, 4);
        result = save(shownMove("onelibrary", A03, 0));
        assert(result.appliedIds.size() == 1);
        assertOrder({A03, A02, A04, A05, A01}, "OneLibrary's order in all three");

        // The track is there already in the library shown: no skip, the
        // others take the order.
        only("engine", A03, 4);
        result = save(shownMove("rekordbox", A03, 0));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
        assertOrder({A03, A02, A04, A05, A01}, "rekordbox's order in all three");
        result = save(shownMove("rekordbox", A03, 0));
        assert(result.skippedIds.size() == 1 && "all in that order already: a skip");

        // A track taken out or added brings the order along too.
        only("engine", A04, 0);
        {
            auto out = std::make_shared<RemoveFromPlaylistChange>(pioneerQ, libraryQ, "Q1", file(A03), QStringLiteral("Tone"), all);
            out->shownIn(QStringLiteral("rekordbox"));
            assert(save(out).appliedIds.size() == 1);
            assert(engineMembers(library, "Q1") == engineOrder({A02, A04, A05, A01}));
        }
        only("engine", A04, 0);
        {
            auto in = placedAdd(A03, 1);
            in->shownIn(QStringLiteral("rekordbox"));
            assert(save(in).appliedIds.size() == 1);
            assertOrder({A02, A03, A04, A05, A01}, "added, in the order shown");
        }

        // Engine lists a track twice (under another database's id): its
        // order is left, and the summary says so.
        const auto sql = [&](const std::string &statement) {
            sqlite3 *db = nullptr;
            assert(sqlite3_open(pathToUtf8(library / "Database2" / "m.db").c_str(), &db) == SQLITE_OK);
            char *error = nullptr;
            if (sqlite3_exec(db, statement.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
                std::cerr << statement << ": " << (error ? error : "?") << "\n";
                assert(false);
            }
            sqlite3_close(db);
        };
        const std::string list = "(SELECT id FROM Playlist WHERE title = 'Q1')";
        sql("INSERT INTO PlaylistEntity (listId, trackId, databaseUuid, nextEntityId, membershipReference) VALUES (" + list + ", "
            + std::to_string(engineId[A02.relative]) + ", 'another-database', 0, 0);");
        // After the last one: that one points at it.
        sql("UPDATE PlaylistEntity SET nextEntityId = (SELECT id FROM PlaylistEntity WHERE databaseUuid = 'another-database') "
            "WHERE listId = " + list + " AND nextEntityId = 0 AND databaseUuid <> 'another-database';");
        const auto twice = engineMembers(library, "Q1");
        assert(twice.size() == 6);
        result = save(shownMove("rekordbox", A01, 0));
        assert(result.appliedIds.size() == 1);
        assert(result.notes.size() == 1 && result.notes.front().contains(QStringLiteral("keeps its own order in Engine DJ")));
        sql("DELETE FROM PlaylistEntity WHERE databaseUuid = 'another-database';");
        result = save(shownMove("rekordbox", A05, 0));
        assert(result.notes.isEmpty());
        assertOrder({A05, A01, A02, A03, A04}, "once again, in the order shown");
        for (const auto &[f, at] : std::vector<std::pair<File, int>>{{A01, 4}, {A03, 4}}) {
            save(shownMove("rekordbox", f, at));
        }
        assertOrder({A05, A02, A04, A01, A03}, "as case 10 wants it");

        // A track rekordbox's copy lacks: it is not added there, and stays
        // after its neighbour in the others.
        const auto pdbOrder = [&] {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            for (const auto &n : rows.playlistTree()) {
                if (n.name == "Q1") {
                    return rows.playlistTrackIds(n.id);
                }
            }
            return std::vector<uint32_t>{};
        };
        const auto pdbIds = [&](const std::vector<File> &files) {
            std::vector<uint32_t> ids;
            for (const File &f : files) {
                ids.push_back(pdbIdOf(f));
            }
            return ids;
        };
        const QStringList onlyPdb{QStringLiteral("rekordbox")};
        assert(save(std::make_shared<RemoveFromPlaylistChange>(pioneerQ, libraryQ, "Q1", file(A04), QStringLiteral("Tone"), onlyPdb))
                   .appliedIds.size() == 1);
        only("rekordbox", A05, 3);
        save(shownMove("engine", A03, 0));
        assert(engineMembers(library, "Q1") == engineOrder({A03, A05, A02, A04, A01}));
        assert(pdbOrder() == pdbIds({A03, A05, A02, A01}) && "Engine's order, without the track rekordbox lacks");
        only("engine", A04, 0);
        save(shownMove("rekordbox", A01, 0));
        assert(pdbOrder() == pdbIds({A01, A03, A05, A02}));
        assert(engineMembers(library, "Q1") == engineOrder({A01, A04, A03, A05, A02}) && "after the one it followed");
        assert(save(std::make_shared<AddToPlaylistChange>(pioneerQ, libraryQ, "Q1", file(A04), QStringLiteral("Tone"), onlyPdb))
                   .appliedIds.size() == 1);

        // Engine's list is damaged, and Engine has no row for the file
        // added: the add stands, and the summary says what was not done.
        const std::string inList = " WHERE listId = " + list + " AND trackId = ";
        sql("CREATE TABLE test_kept AS SELECT id, nextEntityId AS next FROM PlaylistEntity WHERE listId = " + list + ";"
            "UPDATE PlaylistEntity SET nextEntityId = 0" + inList + std::to_string(engineId[A04.relative]) + ";"
            "UPDATE Track SET path = path || '.gone' WHERE id = " + std::to_string(engineId[B01.relative]) + ";");
        auto beside = std::make_shared<AddToPlaylistChange>(pioneerQ, libraryQ, "Q1", file(B01), QStringLiteral("Tone"), all);
        beside->shownIn(QStringLiteral("rekordbox"));
        result = save(beside);
        assert(result.error.isEmpty() && result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
        assert(result.notes.size() == 1 && result.notes.front().contains(QStringLiteral("its tracks in Engine DJ could not be read")));
        sql("UPDATE PlaylistEntity SET nextEntityId = (SELECT next FROM test_kept k WHERE k.id = PlaylistEntity.id) WHERE listId = "
            + list + "; DROP TABLE test_kept; UPDATE Track SET path = substr(path, 1, length(path) - 5) WHERE id = "
            + std::to_string(engineId[B01.relative]) + ";");
        assert(save(std::make_shared<RemoveFromPlaylistChange>(pioneerQ, libraryQ, "Q1", file(B01), QStringLiteral("Tone"), all))
                   .appliedIds.size() == 1);
        for (const auto &[f, at] : std::vector<std::pair<File, int>>{{A05, 0}, {A02, 1}, {A04, 2}, {A01, 3}}) {
            save(shownMove("engine", f, at));
        }
        assertOrder({A05, A02, A04, A01, A03}, "as case 10 wants it, again");

        // Edited in two views in one save: the last one's order, with
        // every edit made in it, as that view showed it.
        only("engine", A05, 4);  // Engine: a02 a04 a01 a03 a05
        {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult two = runSaveLoop({shownMove("rekordbox", A03, 0), shownMove("engine", A01, 1)}, ctx);
            assert(two.error.isEmpty() && two.appliedIds.size() == 2);
        }
        assertOrder({A03, A01, A02, A04, A05}, "the order of the view edited last");

        // Stopped between the two: the first stands, each library in its
        // own order, and saving the rest puts them all in the last view's.
        only("engine", A05, 0);  // Engine: a05 a03 a01 a02 a04
        {
            application::CancellationToken stop;
            struct Stopping : MoveInPlaylistChange
            {
                using MoveInPlaylistChange::MoveInPlaylistChange;
                application::CancellationToken *token = nullptr;
                ChangeOutcome apply(SaveContext &ctx) override
                {
                    const ChangeOutcome outcome = MoveInPlaylistChange::apply(ctx);
                    token->cancel();
                    return outcome;
                }
            };
            auto first = std::make_shared<Stopping>(pioneerQ, libraryQ, "Q1", file(A04), QStringLiteral("Tone"), 0, all);
            first->token = &stop;
            first->shownIn(QStringLiteral("rekordbox"));
            auto rest = shownMove("engine", A02, 1);
            SaveContext ctx(stop, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult stopped = runSaveLoop({first, rest}, ctx);
            assert(stopped.cancelled && stopped.error.isEmpty() && stopped.appliedIds == QStringList{first->id()});
            assert(pdbOrder() == pdbIds({A04, A03, A01, A02, A05}));
            assert(engineMembers(library, "Q1") == engineOrder({A04, A05, A03, A01, A02}));
            assert(save(rest).appliedIds.size() == 1);
        }
        assertOrder({A04, A02, A05, A03, A01}, "the rest saved: the order of the view edited last");
        for (const auto &[f, at] : std::vector<std::pair<File, int>>{{A05, 0}, {A02, 1}, {A04, 2}, {A01, 3}}) {
            save(shownMove("engine", f, at));
        }
        assertOrder({A05, A02, A04, A01, A03}, "as case 10 wants it, once more");

        // #410 review: a track Q1 holds everywhere, added in a view whose
        // order the others lack. Nothing is added, but the order is
        // written: said as that, never as "already there".
        only("engine", A05, 4);  // Engine: a02 a04 a01 a03 a05
        {
            auto held = std::make_shared<AddToPlaylistChange>(pioneerQ, libraryQ, "Q1", file(A01), QStringLiteral("Tone"), all);
            held->shownIn(QStringLiteral("rekordbox"));
            const auto reordered = save(held);
            assert(reordered.error.isEmpty() && reordered.appliedIds.size() == 1);
            assertOrder({A05, A02, A04, A01, A03}, "nothing added, rekordbox's order in all three");
            assert(held->foundDone() && "nothing added");
            assert(held->onlyReordered() && "#410 review: the order was written, so not merely already there");
            const auto again = save(held);
            assert(again.skippedIds.size() == 1 && held->foundDone() && !held->onlyReordered()
                   && "in that order already: already there");
        }
    }
    {
        // The rule itself: which places, in the shown order.
        using Keys = std::vector<std::string>;
        using Places = std::vector<std::size_t>;
        assert(domain::orderFollowing(Keys{"a", "b", "c"}, Keys{"c", "a", "b"}) == (Places{1, 2, 0}));
        assert(domain::orderFollowing(Keys{"a", "b", "c"}, Keys{"x", "c", "y", "a"}) == (Places{0, 3, 1, 2})
               && "what the shown one has none of stays first, or after the one it followed");
        assert(domain::orderFollowing(Keys{"a", "b", "a"}, Keys{"a", "a", "a", "b"}) == (Places{0, 3, 1, 2})
               && "repeats in turn, those beyond after the last");
        assert(domain::orderFollowing(Keys{}, Keys{"x", "y"}) == (Places{0, 1}) && domain::orderFollowing(Keys{"a"}, Keys{}).empty());
    }
    std::cout << "case 9 (a track moved within a playlist, and added at a place, in all three libraries) OK\n";
    {
        // #384: the same rule on a folder's children, by their own titles:
        // a title holding a "/" is one title, a child the order shown lacks
        // stays right after the one it followed.
        using Keys = std::vector<std::string>;
        using Places = std::vector<std::size_t>;
        assert(domain::orderFollowing(Keys{"AC/DC", "Peak", "Warmup"}, Keys{"Warmup", "Own", "AC/DC", "Peak"})
                   == (Places{2, 3, 0, 1})
               && "titles with a slash are whole; Own stays after Warmup");
        // ReorderPlaylistsChange: one per folder, named by titles; what it
        // relies on is the folder and each child; it reshapes the tree and
        // goes behind what was staged since when staged again.
        const ReorderPlaylistsChange top(QString(), QString(), {}, {"B", "A/1"}, "B", QStringLiteral("rekordbox"),
                                         {QStringLiteral("rekordbox")});
        const ReorderPlaylistsChange inner(QString(), QString(), {"F", "G/H"}, {"B", "A"}, "A",
                                           QStringLiteral("engine"), {QStringLiteral("engine")});
        assert(top.id() == QStringLiteral("addcue:order-playlists:"));
        assert(inner.id() == QStringLiteral("addcue:order-playlists:F") + PlaylistFileSeparator + QStringLiteral("G/H"));
        assert(inner.id() == ReorderPlaylistsChange::idFor({"F", "G/H"}) && inner.id() != top.id());
        assert((top.playlistNamesReliedOn() == QStringList{QStringLiteral("B"), QStringLiteral("A/1")}));
        assert((inner.playlistNamesReliedOn()
                == QStringList{QStringLiteral("F/G/H"), QStringLiteral("F/G/H/B"), QStringLiteral("F/G/H/A")}));
        assert(top.reshapesPlaylistTree() && top.restagedGoesLast() && top.sharesHeldWrites() && !top.writesRows());
        assert(top.unit() == QStringLiteral("folders") && top.verb() == QStringLiteral("reordered"));
        assert(inner.playlistEdited() == QStringLiteral("F/G/H") && top.playlistEdited() == QStringLiteral("the top level"));
    }
    std::cout << "case 9b (a folder's order: the rule on titles, the change's own terms) OK\n";

    // 10. Renaming: Q1 to "Q One" in all three, read back by path with its
    //     tracks in their order; a name taken, an ambiguous path and an
    //     Engine library with a smart playlist filed by the name refuse
    //     the whole rename, each said (#331); a folder takes its children's
    //     paths along; a name with "/" fails.
    {
        const std::string pdbPath = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        const std::string mdb = pathToUtf8(library / "Database2" / "m.db");
        const std::string logFile = infrastructure::backup::operationLogForStickRoot(
            infrastructure::backup::stickRootForCatalogPath(pathToUtf8(library)));
        const auto logText = [&]() {
            std::ifstream in(pathFromUtf8(logFile));
            std::stringstream all;
            all << in.rdbuf();
            return all.str();
        };
        const auto rename = [&](const std::string &from, const std::string &to, const QStringList &libraries) {
            return std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, from, to, libraries);
        };
        // Each library's tracks of the playlist at `path`, in its order:
        // export.pdb's track ids, OneLibrary's content ids, Engine's ids.
        const auto orderIn = [&](const std::string &path) {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            std::vector<uint32_t> pdb;
            for (const auto &n : rows.playlistTree()) {
                if (n.name == path) {
                    pdb = rows.playlistTrackIds(n.id);
                }
            }
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            std::vector<int64_t> ol;
            for (const auto &[content, seq] : w.playlistContent(path)) {
                ol.push_back(content);
            }
            return std::make_tuple(pdb, ol, engineMembers(library, path));
        };

        const auto before = orderIn("Q1");
        assert(std::get<0>(before).size() == 5 && std::get<1>(before).size() == 5 && std::get<2>(before).size() == 5);
        {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const auto targets = rename("Q1", "Q One", all)->filesToBackup(ctx);
            assert(targets.size() == 4 && "every library it writes is backed up, the marks store with them");
#if defined(_WIN32)
            // One spelling per target: a root handed over with '/' and joined with
            // fs::path's '\' read C:/x/PIONEER\rekordbox\export.pdb.
            for (const auto &target : targets) {
                assert((target.file.find('/') == std::string::npos || target.file.find('\\') == std::string::npos)
                       && "a backup target is spelled with one kind of separator");
            }
#endif
            assert(targets[0].file == pdbPath && targets[0].label == "playlist-rename");
            assert(targets[1].file == infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer)));
            assert(targets[2].file == mdb && targets[2].label == "playlist-rename");
            assert(targets[3].file == marksFile && targets[3].removeOnRestoreIfAbsent
                   && "the marks store is backed up, removable when the save created it");
            assert(rename("Q1", "Q One", all)->id() == QStringLiteral("addcue:rename-playlist:Q1"));
        }
        auto result = save(rename("Q1", "Q One", all));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Q One").having == all && "renamed in all three");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Q1").having.isEmpty() && "the old name is gone");
        if (orderIn("Q One") != before) {
            std::cerr << "a renamed playlist lost its tracks or their order\n";
            assert(false);
        }
        assert(logText().find("playlist-rename: renamed \"Q1\" to \"Q One\" in 3 libraries") != std::string::npos);
        {
            // Still where it was among its siblings in export.pdb.
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            std::map<std::string, uint32_t> order;
            for (const auto &n : rows.playlistTree()) {
                if (n.parentId == 0) {
                    order[n.name] = n.sortOrder;
                }
            }
            assert(order.count("Q One") && order["Q One"] < order["Fresh"] && "kept its place in the level");
        }

        // A name taken: every library has "Fresher". The rename is refused
        // as a whole, before any write, the text naming the playlist and
        // each library's reason (#331).
        size_t mark = logText().size();
        const auto refusedSave = [&](const std::shared_ptr<PendingChange> &change) {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            return runSaveLoop({change}, ctx);
        };
        result = refusedSave(rename("Fresh", "Fresher", all));
        assert(result.appliedIds.isEmpty() && result.skippedIds.isEmpty());
        assert(result.error.startsWith(QStringLiteral("\"Fresh\" is not renamed: rekordbox has a playlist \"Fresher\" "
                                                      "already; OneLibrary has a playlist \"Fresher\" already; Engine DJ "
                                                      "has a playlist \"Fresher\" already.")));
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Fresh").having == all && "left alone");
        for (const char *name : {"rekordbox", "OneLibrary", "Engine DJ"}) {
            assert(logText().substr(mark).find("not renamed in \"Fresh\" anywhere: " + std::string(name)
                                               + " has a playlist \"Fresher\" already")
                   != std::string::npos);
        }

        // Engine's "AC/DC" names two playlists (case 6): refused.
        mark = logText().size();
        result = refusedSave(rename("AC/DC", "Back", QStringList{QStringLiteral("engine")}));
        assert(result.error.contains(QStringLiteral("\"AC/DC\" is not renamed: Engine DJ has 2 playlists named "
                                                    "\"AC/DC\"; rename all but one of them first.")));
        assert(infrastructure::engine::enginePlaylistCountAtPath(pathToUtf8(library), "AC/DC") == 2 && "both still there");
        assert(infrastructure::engine::enginePlaylistCountAtPath(pathToUtf8(library), "Back") == 0);
        assert(logText().substr(mark).find("anywhere: Engine DJ has 2 playlists named \"AC/DC\"") != std::string::npos);

        // A smart playlist filed under "Q One" in Engine: the rename is
        // refused everywhere, saying why and what to do; with the smart
        // playlist gone it goes through in all three.
        {
            sqlite3 *db = nullptr;
            assert(sqlite3_open(mdb.c_str(), &db) == SQLITE_OK);
            int tables = 0;
            sqlite3_exec(db, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'Smartlist';",
                         [](void *n, int, char **, char **) { ++*static_cast<int *>(n); return 0; }, &tables, nullptr);
            assert(tables == 1 && "the Engine library has a Smartlist table to plant in");
            assert(sqlite3_exec(db, "INSERT INTO Smartlist (listUuid, title, parentPlaylistPath, nextPlaylistPath, nextListUuid, rules) "
                                    "VALUES ('u-1', 'Smart', 'Q One;', '', '', '');",
                                nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(db);
        }
        result = refusedSave(rename("Q One", "Q Two", all));
        assert(result.error.startsWith(QStringLiteral("\"Q One\" is not renamed: Engine DJ files a smart playlist under "
                                                      "it, which would lose its place; move that smart playlist "
                                                      "elsewhere in Engine DJ first.")));
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Q One").having == all && "renamed nowhere");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Q Two").having.isEmpty());
        {
            sqlite3 *db = nullptr;
            assert(sqlite3_open(mdb.c_str(), &db) == SQLITE_OK);
            assert(sqlite3_exec(db, "DELETE FROM Smartlist;", nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(db);
        }
        result = save(rename("Q One", "Q Two", all));
        assert(result.appliedIds.size() == 1 && playlistWhereabouts(pioneerQ, libraryQ, "Q Two").having == all);
        assert(std::get<2>(orderIn("Q Two")) == std::get<2>(before) && "Engine's entries in their order");

        // A folder: "Crate" holding "Inside" (with a02) in all three,
        // renamed to "Box": rekordbox's and OneLibrary's folder is no
        // playlist and keeps its name, said; Engine's "Crate" is a playlist
        // holding "Inside", renamed, the child's path following, its track
        // staying.
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            const uint32_t crate = rows.createPlaylist(0, "Crate", true);
            const uint32_t inside = rows.createPlaylist(crate, "Inside", false);
            rows.appendPlaylistEntries(inside, {A02.pdbId});
            assert(rows.commit());
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            w.createPlaylist("", "Crate", true);
            w.createPlaylist("Crate", "Inside", false);
            w.addToPlaylist("Crate/Inside", file(A02));
            infrastructure::engine::createEnginePlaylist(pathToUtf8(library), std::vector<std::string>{"Crate", "Inside"});
            infrastructure::engine::insertIntoEnginePlaylistById(pathToUtf8(library), infrastructure::engine::resolveEnginePlaylistId(pathToUtf8(library), std::vector<std::string>{"Crate", "Inside"}), engineId[A02.relative],
                                                             std::nullopt);
        }
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Crate/Inside").having == all);
        mark = logText().size();
        result = save(rename("Crate", "Box", all));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
        const QStringList pioneerSide{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")};
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Box/Inside").having == QStringList{QStringLiteral("engine")}
               && "Engine's child follows");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Crate/Inside").having == pioneerSide && "the folders' stay");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Crate").having == pioneerSide);
        assert(engineMembers(library, "Box/Inside") == std::vector<std::int64_t>{engineId[A02.relative]});
        assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(pioneer)).playlistContent("Crate/Inside").size() == 1);
        assert(logText().substr(mark).find("not renamed in \"Crate\" there: rekordbox's \"Crate\" is a folder")
               != std::string::npos);
        assert(result.notes.join(QLatin1Char(' ')).contains(
            QStringLiteral("\"Crate\" was not renamed in rekordbox and OneLibrary: there it is a folder")));

        // A name with a ";" fails, nothing written: Engine parts titles
        // with it.
        {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult bad = runSaveLoop({rename("Fresh", "A;B", all)}, ctx);
            assert(!bad.error.isEmpty() && "a name holding a semicolon fails");
            assert(playlistWhereabouts(pioneerQ, libraryQ, "Fresh").having == all);
        }
        {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult bad = runSaveLoop({rename("Fresh", " Padded", all)}, ctx);
            assert(!bad.error.isEmpty() && "an untrimmed name fails");
            assert(playlistWhereabouts(pioneerQ, libraryQ, "Fresh").having == all);
            assert(playlistWhereabouts(pioneerQ, libraryQ, " Padded").having.isEmpty() && "written nowhere");
        }
    }
    std::cout << "case 10 (a playlist renamed in all three libraries; a folder keeps its name) OK\n";

    // 11. Which libraries have a row for a file, asked with the playlist
    //     in one lookup, as an add needs to know before it is staged: a01
    //     everywhere; b01 taken out of Engine (it is in no playlist since
    //     case 3), as a track rekordbox exported and Engine has not been
    //     synced to; a10 nowhere (deleted in case 4).
    {
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Q Two", file(A01)).withFile == all);
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Q Two").withFile.isEmpty() && "asked without a file: none");
        assert(infrastructure::engine::removeEngineTracks(pathToUtf8(library), {engineId[B01.relative]}) == 1);
        const auto b01 = playlistWhereabouts(pioneerQ, libraryQ, "Q Two", file(B01));
        assert((b01.withFile == QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")})
               && "Engine has no row for it");
        assert(b01.having == all && "the playlist is in all three all the same");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Q Two", file(A10)).withFile.isEmpty());
    }
    std::cout << "case 11 (the libraries with a row for a file, read with the playlist) OK\n";

    // 12. A playlist deleted with its tracks (Browse, "Delete playlist and
    //     its tracks"): "Doomed" holds c01, which no other playlist does,
    //     a01, which "Q Two" holds too, and b01, which Engine has no row
    //     for since case 11. The tracks' delete alone, with Doomed still
    //     there, takes nothing: every one of them is in a playlist. Staged
    //     behind the playlist's delete in one save, c01 and b01 go from
    //     every library that lists them, their files queued; a01 stays for
    //     Q Two.
    {
        const std::string pdbPath = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        const std::string manifestPath = pathToUtf8(stick / "Seabass" / "orphaned" / "pending-deletions.jsonl");
        const auto manifestText = [&]() {
            std::ifstream manifest(pathFromUtf8(manifestPath));
            std::stringstream lines;
            lines << manifest.rdbuf();
            return lines.str();
        };
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            assert(!w.isInAnyPlaylist(file(C01)) && !w.isInAnyPlaylist(file(B01)) && "in no playlist since case 3");
            assert(w.isInAnyPlaylist(file(A01)) && "a01 is in Q Two");
        }
        assert(save(std::make_shared<CreatePlaylistChange>(pioneerQ, libraryQ, "Doomed", all)).appliedIds.size() == 1);
        for (const auto &[f, title] : {std::pair{C01, "Tone C01"}, std::pair{A01, "Tone A01"}, std::pair{B01, "Tone B01"}}) {
            const auto added = save(std::make_shared<AddToPlaylistChange>(pioneerQ, libraryQ, "Doomed", file(f),
                                                                          QString::fromLatin1(title), all));
            assert(added.appliedIds.size() == 1 && added.skippedIds.isEmpty());
        }
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Doomed").having == all);
        assert((engineMembers(library, "Doomed") == std::vector<std::int64_t>{engineId[C01.relative], engineId[A01.relative]})
               && "Engine's Doomed is short of b01, which it has no row for");

        const auto rowsFor = [&](const File &f, bool inEngine) {
            std::vector<domain::Track> rows;
            for (const char *format : {"rekordbox", "onelibrary", "engine"}) {
                if (std::string(format) == "engine" && !inEngine) {
                    continue;
                }
                domain::Track t;
                t.format = format;
                t.filePath = file(f);
                rows.push_back(t);
            }
            return rows;
        };
        const auto tracksOfDoomed = [&]() {
            return std::shared_ptr<PendingChange>(DeleteTracksChange::forPlaylist(
                pioneerQ, libraryQ, "Doomed",
                {{file(C01), "Tone C01", "Tone Artist 01", rowsFor(C01, true)},
                 {file(A01), "Tone A01", "Tone Artist 01", rowsFor(A01, true)},
                 {file(B01), "Tone B01", "Nouvel Artiste", rowsFor(B01, false)}}));
        };
        assert(tracksOfDoomed()->id() == DeleteTracksChange::idForPlaylist("Doomed"));
        assert(tracksOfDoomed()->id() != DeleteTracksChange::idFor() && "beside Library Health's, never over it");
        assert(tracksOfDoomed()->owner() == QStringLiteral("addcue") && "Browse's editor stages it");

        // Alone, the playlist still there: nothing goes.
        {
            const auto result = save(tracksOfDoomed());
            assert(result.skippedIds.size() == 1 && "every track is still in a playlist");
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            assert(!rows.trackIdsWithFilePath("/Contents/" + std::string(C01.relative)).empty());
            assert(manifestText().find("c01.mp3") == std::string::npos);
        }

        // Behind the playlist's delete, in one save.
        {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult result =
                runSaveLoop({std::make_shared<DeletePlaylistChange>(pioneerQ, libraryQ, "Doomed", all), tracksOfDoomed()}, ctx);
            assert(result.error.isEmpty());
            assert(result.appliedIds.size() == 2 && result.skippedIds.isEmpty());
        }
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Doomed").having.isEmpty() && "the playlist is gone from all three");
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            assert(rows.trackIdsWithFilePath("/Contents/" + std::string(C01.relative)).empty() && "c01 out of export.pdb");
            assert(rows.trackIdsWithFilePath("/Contents/" + std::string(B01.relative)).empty() && "b01 out of export.pdb");
            assert(!rows.trackIdsWithFilePath("/Contents/" + std::string(A01.relative)).empty() && "a01 kept: Q Two holds it");
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            for (const File &f : {C01, B01}) {
                bool gone = false;
                try {
                    w.addToPlaylist("Q Two", file(f));
                } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
                    gone = true;
                }
                assert(gone && "out of OneLibrary");
            }
            assert(w.isInAnyPlaylist(file(A01)) && "a01 still in OneLibrary's Q Two");
            assert(w.playlistContentRowsWithoutPlaylist() == 0 && "no entry of Doomed left behind");
            auto db = djinterop::engine::load_database(pathToUtf8(library));
            assert(!db.track_by_id(engineId[C01.relative]).has_value() && "c01 out of Engine");
            assert(db.track_by_id(engineId[A01.relative]).has_value() && "a01 kept in Engine");
            assert(engineRowsNaming(library, engineId[C01.relative]) == 0 && "nothing of c01 left behind in Engine");
            const std::string queued = manifestText();
            assert(queued.find("c01.mp3") != std::string::npos && queued.find("b01.mp3") != std::string::npos
                   && "the files wait on the list");
            assert(queued.find("a01.mp3") == std::string::npos && "a01's file does not");
        }
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Q Two").having == all && "the other playlist is untouched");
    }
    std::cout << "case 12 (a playlist deleted with its tracks: only the ones no other playlist holds go) OK\n";

    // 13. An add asked for by a path that is a folder in rekordbox and in
    //     OneLibrary, and in Engine a playlist holding a playlist ("Inner")
    //     and tracks of its own (#361): no entry is written against the
    //     folder; the track goes to the folder's "Holder tracks" playlist,
    //     made first in the folder in both, and Engine's playlist takes it.
    //     The pairing goes to <stick>/Seabass/playlist-tracks-children.tsv,
    //     never to the Engine or Pioneer files.
    //     a. The first add makes the child and the pairing; Undo of that
    //        save takes both away again (the file was absent before).
    //     b. A second add (and the first again) goes to the same child:
    //        no second one is made, the pairing file stays as it was.
    //     c. The child renamed on the Pioneer side keeps its pairing: the
    //        next add goes to it under its new name, none is made again.
    //     d. The child deleted on the Pioneer side is not made again: the
    //        track goes to Engine only, and the save's summary says so.
    //     e. A pairing file Seabass cannot read stops the add, saying so,
    //        with nothing written; it is never taken for "no pairings".
    //     f. A folder already holding a "<name> tracks" playlist Seabass
    //        did not make: that one is left alone, and the summary says so.
    {
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
            const uint32_t holder = rows.createPlaylist(0, "Holder", true);
            rows.createPlaylist(holder, "Inner", false);
            assert(rows.commit());
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            w.createPlaylist("", "Holder", true);
            w.createPlaylist("Holder", "Inner", false);
            auto db = djinterop::engine::load_database(pathToUtf8(library));
            db.create_root_playlist("Holder").create_sub_playlist("Inner");
        }
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Holder").having == all && "the lookup counts the folders");
        const auto holderIds = infrastructure::engine::enginePlaylistIdsAtPath(pathToUtf8(library), "Holder");
        assert(holderIds.size() == 1);
        const std::int64_t engineHolder = holderIds.front();
        const std::string pdbPath = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        // A folder's children in export.pdb, in their order: (name, entries).
        const auto pdbChildrenOf = [&](const std::string &folder) {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            const auto tree = rows.playlistTree();
            uint32_t id = 0;
            for (const auto &n : tree) {
                id = n.parentId == 0 && n.name == folder ? n.id : id;
            }
            assert(id != 0);
            std::vector<infrastructure::rekordbox::PdbRowWriter::PlaylistTreeNode> children;
            for (const auto &n : tree) {
                if (n.parentId == id) {
                    children.push_back(n);
                }
            }
            std::sort(children.begin(), children.end(),
                      [](const auto &a, const auto &b) { return a.sortOrder < b.sortOrder; });
            std::vector<std::pair<std::string, std::vector<uint32_t>>> named;
            for (const auto &n : children) {
                named.emplace_back(n.name, n.isFolder ? std::vector<uint32_t>{} : rows.playlistTrackIds(n.id));
            }
            named.emplace_back("(folder's own)", rows.playlistTrackIds(id));
            return named;
        };
        // The same in OneLibrary: (name, how many rows).
        const auto oneLibraryChildrenOf = [&](const std::string &folder) {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            auto tree = w.playlistTree();
            std::int64_t id = 0;
            for (const auto &n : tree) {
                id = n.parentId == 0 && n.name == folder ? n.id : id;
            }
            assert(id != 0);
            std::sort(tree.begin(), tree.end(), [](const auto &a, const auto &b) { return a.sequenceNo < b.sequenceNo; });
            std::vector<std::pair<std::string, size_t>> named;
            for (const auto &n : tree) {
                if (n.parentId == id) {
                    named.emplace_back(n.name, w.playlistContentById(n.id).size());
                }
            }
            named.emplace_back("(folder's own)", w.playlistContentById(id).size());
            return named;
        };
        using PdbChildren = std::vector<std::pair<std::string, std::vector<uint32_t>>>;
        using OneLibraryChildren = std::vector<std::pair<std::string, size_t>>;
        const fs::path pairsFile = stick / "Seabass" / "playlist-tracks-children.tsv";
        const auto pairsText = [&]() {
            std::ifstream in(pairsFile, std::ios::binary);
            std::stringstream text;
            text << in.rdbuf();
            return text.str();
        };
        const auto engineHolderMembers = [&]() { return engineMembers(library, "Holder"); };
        const auto addTo = [&](const std::string &playlist, const File &f) {
            return std::make_shared<AddToPlaylistChange>(pioneerQ, libraryQ, playlist, file(f),
                                                         QStringLiteral("Tone %1").arg(QString::fromUtf8(f.relative)),
                                                         all);
        };
        const auto printPdb = [](const PdbChildren &children) {
            for (const auto &[name, entries] : children) {
                std::cerr << "  pdb \"" << name << "\": " << entries.size() << " entries\n";
            }
        };

        // a. The first add: the child, first in the folder, and the pairing.
        assert(!fs::exists(pairsFile));
        auto result = save(addTo("Holder", A01));
        assert(result.appliedIds.size() == 1);
        PdbChildren pdb = pdbChildrenOf("Holder");
        if (pdb != PdbChildren{{"Holder tracks", {A01.pdbId}}, {"Inner", {}}, {"(folder's own)", {}}}) {
            printPdb(pdb);
        }
        assert((pdb == PdbChildren{{"Holder tracks", {A01.pdbId}}, {"Inner", {}}, {"(folder's own)", {}}})
               && "export.pdb: the child first in the folder holds the track, the folder itself none");
        assert((oneLibraryChildrenOf("Holder") == OneLibraryChildren{{"Holder tracks", 1}, {"Inner", 0}, {"(folder's own)", 0}})
               && "OneLibrary: the same");
        assert(engineHolderMembers() == std::vector<std::int64_t>{engineId[A01.relative]} && "Engine's playlist takes it");
        assert(result.notes.isEmpty() && "nothing was left alone");
        const std::string afterFirst = pairsText();
        assert(afterFirst.rfind("seabass-playlist-tracks-children\t1\n", 0) == 0 && "the file has its version header");
        assert(afterFirst.find("rekordbox\t") != std::string::npos && afterFirst.find("onelibrary\t") != std::string::npos);
        assert(afterFirst.find("\t" + std::to_string(engineHolder) + "\tHolder\n") != std::string::npos
               && "paired with Engine's Holder by its id");
        {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult undone = runSaveLoop({std::make_shared<RestoreBackupsChange>(result.backups)}, ctx);
            assert(undone.error.isEmpty() && undone.appliedIds.size() == 1);
        }
        assert(!fs::exists(pairsFile) && "Undo removes the pairing file it did not find");
        assert((pdbChildrenOf("Holder") == PdbChildren{{"Inner", {}}, {"(folder's own)", {}}}) && "and the child");
        assert((oneLibraryChildrenOf("Holder") == OneLibraryChildren{{"Inner", 0}, {"(folder's own)", 0}}));
        assert(engineHolderMembers().empty());
        result = save(addTo("Holder", A01));
        assert(result.appliedIds.size() == 1 && pairsText() == afterFirst && "made again alike");
        std::cout << "case 13a (an add to an Engine playlist that is a folder on the Pioneer side: \"Holder tracks\" "
                     "first in the folder takes it, paired on the stick; Undo takes both away) OK\n";

        // b. Again: the same child, no second one.
        result = save(addTo("Holder", A02));
        assert(result.appliedIds.size() == 1);
        assert((pdbChildrenOf("Holder")
                == PdbChildren{{"Holder tracks", {A01.pdbId, A02.pdbId}}, {"Inner", {}}, {"(folder's own)", {}}}));
        assert((oneLibraryChildrenOf("Holder") == OneLibraryChildren{{"Holder tracks", 2}, {"Inner", 0}, {"(folder's own)", 0}}));
        result = save(addTo("Holder", A01));
        assert(result.skippedIds.size() == 1 && "a track it holds already is a skip");
        assert((oneLibraryChildrenOf("Holder") == OneLibraryChildren{{"Holder tracks", 2}, {"Inner", 0}, {"(folder's own)", 0}}));
        assert(pairsText() == afterFirst && "the pairings stay as they were");
        std::cout << "case 13b (a second add goes to the same child; none is made twice) OK\n";

        // c. Renamed on the Pioneer side: the pairing holds.
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            for (const auto &n : rows.playlistTree()) {
                if (n.name == "Holder tracks") {
                    assert(rows.renamePlaylist(n.id, "Own Tracks"));
                }
            }
            assert(rows.commit());
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            assert(w.renamePlaylist("Holder/Holder tracks", "Own Tracks"));
        }
        result = save(addTo("Holder", A03));
        assert(result.appliedIds.size() == 1 && result.notes.isEmpty());
        pdb = pdbChildrenOf("Holder");
        if (pdb != PdbChildren{{"Own Tracks", {A01.pdbId, A02.pdbId, A03.pdbId}}, {"Inner", {}}, {"(folder's own)", {}}}) {
            printPdb(pdb);
        }
        assert((pdb == PdbChildren{{"Own Tracks", {A01.pdbId, A02.pdbId, A03.pdbId}}, {"Inner", {}}, {"(folder's own)", {}}})
               && "the renamed child takes it, none is made again");
        assert((oneLibraryChildrenOf("Holder") == OneLibraryChildren{{"Own Tracks", 3}, {"Inner", 0}, {"(folder's own)", 0}}));
        assert(pairsText() == afterFirst && "the pairing goes by ids, so a rename changes nothing in it");
        std::cout << "case 13c (the child renamed on the Pioneer side keeps its pairing) OK\n";

        // d. Deleted on the Pioneer side: not made again.
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            for (const auto &n : rows.playlistTree()) {
                if (n.name == "Own Tracks") {
                    assert(rows.deletePlaylist(n.id) == 1);
                }
            }
            assert(rows.commit());
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            assert(w.deletePlaylist("Holder/Own Tracks") == 1);
        }
        result = save(addTo("Holder", A04));
        assert(result.appliedIds.size() == 1 && "Engine takes it");
        assert((pdbChildrenOf("Holder") == PdbChildren{{"Inner", {}}, {"(folder's own)", {}}})
               && "export.pdb: no child made again, nothing against the folder");
        assert((oneLibraryChildrenOf("Holder") == OneLibraryChildren{{"Inner", 0}, {"(folder's own)", 0}}));
        assert(engineHolderMembers().size() == 4 && engineHolderMembers().back() == engineId[A04.relative]);
        const QString notes = result.notes.join(QLatin1Char(' '));
        if (!notes.contains(QStringLiteral("In rekordbox the playlist that held the tracks of \"Holder\" is gone"))
            || !notes.contains(QStringLiteral("In OneLibrary the playlist that held the tracks of \"Holder\" is gone"))) {
            std::cerr << "case 13d notes: " << notes.toStdString() << "\n";
        }
        assert(notes.contains(QStringLiteral("In rekordbox the playlist that held the tracks of \"Holder\" is gone")));
        assert(notes.contains(QStringLiteral("In OneLibrary the playlist that held the tracks of \"Holder\" is gone")));
        assert(notes.contains(QStringLiteral("added in Engine DJ only")) && "says what happened to the track");
        assert(!notes.contains(QStringLiteral("there it is a folder")) && "said once, not twice");
        assert(pairsText() == afterFirst && "the pairing stays: the delete is Sync's to ask about");
        std::cout << "case 13d (the child deleted on the Pioneer side is not made again; the summary says so) OK\n";

        // e. A pairing file Seabass cannot read.
        {
            std::ofstream(pairsFile, std::ios::binary | std::ios::trunc) << "seabass-playlist-tracks-children\t9\n";
            const auto bytesOf = [](const fs::path &f) {
                std::ifstream in(f, std::ios::binary);
                std::stringstream bytes;
                bytes << in.rdbuf();
                return bytes.str();
            };
            const std::string mdb = bytesOf(library / "Database2" / "m.db");
            const std::string pdbBytes = bytesOf(pathFromUtf8(pdbPath));
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult refused = runSaveLoop({addTo("Holder", A05)}, ctx);
            if (!refused.error.contains(QStringLiteral("Seabass cannot read its list"))) {
                std::cerr << "case 13e error: \"" << refused.error.toStdString() << "\"\n";
            }
            assert(refused.error.contains(QStringLiteral("Seabass cannot read its list")));
            assert(refused.error.contains(QStringLiteral("Manage Backups")) && "says what to do next");
            assert(refused.appliedIds.isEmpty());
            assert(bytesOf(library / "Database2" / "m.db") == mdb && bytesOf(pathFromUtf8(pdbPath)) == pdbBytes
                   && "nothing written");
            assert(pairsText() == "seabass-playlist-tracks-children\t9\n" && "the file is left as it was");
            std::ofstream(pairsFile, std::ios::binary | std::ios::trunc) << afterFirst;
        }
        std::cout << "case 13e (an unreadable pairing file stops the add, nothing written) OK\n";

        // f. A "<name> tracks" playlist Seabass did not make.
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            const uint32_t other = rows.createPlaylist(0, "Other", true);
            rows.createPlaylist(other, "Other tracks", false);
            assert(rows.commit());
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            w.createPlaylist("", "Other", true);
            w.createPlaylist("Other", "Other tracks", false);
            auto db = djinterop::engine::load_database(pathToUtf8(library));
            db.create_root_playlist("Other");
        }
        result = save(addTo("Other", A01));
        assert(result.appliedIds.size() == 1 && "Engine takes it");
        assert((pdbChildrenOf("Other") == PdbChildren{{"Other tracks", {}}, {"(folder's own)", {}}})
               && "the person's own playlist is left alone");
        assert((oneLibraryChildrenOf("Other") == OneLibraryChildren{{"Other tracks", 0}, {"(folder's own)", 0}}));
        assert(result.notes.join(QLatin1Char(' ')).contains(
            QStringLiteral("already holds a playlist \"Other tracks\" that Seabass did not make")));
        assert(pairsText() == afterFirst && "and not paired");
        std::cout << "case 13f (a folder holding a \"<name> tracks\" Seabass did not make: left alone, said) OK\n";

        // g to k (#361, review): ids are reused on the Pioneer side, so a
        // pairing proves nothing by its ids alone; and the pairing file is
        // written after the Pioneer files are committed, never before.
        struct PioneerIds
        {
            std::int64_t pdbFolder = 0, pdbChild = 0, oneLibraryFolder = 0, oneLibraryChild = 0;
        };
        // A Pioneer folder `folder` holding the playlist `child` (none for
        // ""), which holds `holding`; and Engine's playlist `folder`
        // holding a playlist "In" (as a "both" does).
        const auto makeFolder = [&](const std::string &folder, const std::string &child,
                                    const std::vector<File> &holding) {
            PioneerIds ids;
            {
                infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
                ids.pdbFolder = rows.createPlaylist(0, folder, true);
                if (!child.empty()) {
                    ids.pdbChild = rows.createPlaylist(static_cast<uint32_t>(ids.pdbFolder), child, false);
                    for (const auto &f : holding) {
                        rows.appendPlaylistEntries(static_cast<uint32_t>(ids.pdbChild), {f.pdbId});
                    }
                }
                assert(rows.commit());
            }
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            w.createPlaylist("", folder, true);
            if (!child.empty()) {
                w.createPlaylist(folder, child, false);
                for (const auto &f : holding) {
                    assert(w.addToPlaylist(folder + "/" + child, file(f)));
                }
            }
            for (const auto &n : w.playlistTree()) {
                if (n.parentId == 0 && n.name == folder) {
                    ids.oneLibraryFolder = n.id;
                }
            }
            for (const auto &n : w.playlistTree()) {
                if (n.parentId == ids.oneLibraryFolder && n.name == child) {
                    ids.oneLibraryChild = n.id;
                }
            }
            auto db = djinterop::engine::load_database(pathToUtf8(library));
            db.create_root_playlist(folder).create_sub_playlist("In");
            return ids;
        };
        const auto engineIdOf = [&](const std::string &path) {
            const auto ids = infrastructure::engine::enginePlaylistIdsAtPath(pathToUtf8(library), path);
            assert(ids.size() == 1);
            return ids.front();
        };
        // The pairing file as it is plus both pairings of `ids`.
        const auto pairAlso = [&](const PioneerIds &ids, std::int64_t engine, const std::string &path) {
            const std::string tail = "\t" + std::to_string(engine) + "\t" + path + "\n";
            std::ofstream(pairsFile, std::ios::binary | std::ios::app)
                << "rekordbox\t" << ids.pdbFolder << "\t" << ids.pdbChild << tail << "onelibrary\t"
                << ids.oneLibraryFolder << "\t" << ids.oneLibraryChild << tail;
        };

        // g. Folder and child deleted on the Pioneer side, and a new folder
        //    "Reuse" holding the person's "Set 1" made on the same ids: the
        //    pairing names another Engine playlist, and "Set 1" is neither
        //    named as Seabass names its child nor holds only tracks of
        //    Engine's "Reuse". It is stale: it goes, "Set 1" is left as it
        //    is, and "Reuse tracks" is made.
        {
            const PioneerIds ids = makeFolder("Reuse", "Set 1", {A02});
            const std::string before = pairsText();
            pairAlso(ids, 999999, "Deleted Long Ago");
            result = save(addTo("Reuse", A03));
            assert(result.appliedIds.size() == 1);
            pdb = pdbChildrenOf("Reuse");
            if (pdb != PdbChildren{{"Reuse tracks", {A03.pdbId}}, {"Set 1", {A02.pdbId}}, {"(folder's own)", {}}}) {
                printPdb(pdb);
            }
            assert((pdb == PdbChildren{{"Reuse tracks", {A03.pdbId}}, {"Set 1", {A02.pdbId}}, {"(folder's own)", {}}})
                   && "the person's playlist on a reused id is never written into");
            assert((oneLibraryChildrenOf("Reuse")
                    == OneLibraryChildren{{"Reuse tracks", 1}, {"Set 1", 1}, {"(folder's own)", 0}}));
            const std::string now = pairsText();
            assert(now.find("Deleted Long Ago") == std::string::npos && "the stale pairing is gone");
            assert(now.rfind(before, 0) == 0 && "the others stay");
            assert(now.find("\t" + std::to_string(engineIdOf("Reuse")) + "\tReuse\n") != std::string::npos);
        }
        std::cout << "case 13g (a pairing whose ids were reused for another folder and playlist is stale: never "
                     "written into) OK\n";

        // h. Paired with this same Engine playlist, but the child's id now
        //    names a playlist that is not Seabass's (a re-export renumbered
        //    them): not written into, and not made again; it is still in
        //    the folder under another name, so Seabass cannot tell and says
        //    so (#392 option A).
        {
            const PioneerIds ids = makeFolder("Again", "Set 2", {A02});
            pairAlso(ids, engineIdOf("Again"), "Again");
            const std::string before = pairsText();
            result = save(addTo("Again", A03));
            assert(result.appliedIds.size() == 1 && "Engine takes it");
            assert((pdbChildrenOf("Again") == PdbChildren{{"Set 2", {A02.pdbId}}, {"(folder's own)", {}}})
                   && "never written into, none made");
            assert((oneLibraryChildrenOf("Again") == OneLibraryChildren{{"Set 2", 1}, {"(folder's own)", 0}}));
            if (!result.notes.join(QLatin1Char(' '))
                     .contains(QStringLiteral("holds \"Set 2\", the playlist Seabass made for the tracks of \"Again\", "
                                              "under another name"))
                || !result.notes.join(QLatin1Char(' '))
                        .contains(QStringLiteral("was added to \"Again\" in Engine DJ, not in rekordbox. If it is "
                                                 "still that playlist"))) {
                std::cerr << "case 13h: said (got \"" << result.notes.join(QLatin1Char(' ')).toStdString() << "\")\n";
                assert(false);
            }
            assert(pairsText() == before && "the pairing stays for Sync to ask about");
        }
        std::cout << "case 13h (a paired id that now names another playlist is gone, never written into) OK\n";

        // i. The Engine playlist made again (a new id) at the same path:
        //    the child still carries Seabass's name, so it is taken over.
        {
            const PioneerIds ids = makeFolder("Remade", "Remade tracks", {});
            pairAlso(ids, 999998, "Remade");
            result = save(addTo("Remade", A03));
            assert(result.appliedIds.size() == 1 && result.notes.isEmpty());
            assert((pdbChildrenOf("Remade") == PdbChildren{{"Remade tracks", {A03.pdbId}}, {"(folder's own)", {}}}));
            assert((oneLibraryChildrenOf("Remade") == OneLibraryChildren{{"Remade tracks", 1}, {"(folder's own)", 0}}));
            const std::string now = pairsText();
            assert(now.find("\t999998\t") == std::string::npos);
            assert(now.find("\t" + std::to_string(ids.pdbChild) + "\t" + std::to_string(engineIdOf("Remade"))
                            + "\tRemade\n")
                   != std::string::npos
                   && "the pairing now names Engine's new playlist");
        }
        std::cout << "case 13i (a child still named by Seabass is taken over by the Engine playlist made again) OK\n";

        // j. The pairing file is written once the Pioneer files are, at the
        //    end of the save; a second change failing in the same save
        //    leaves it as it was, with the child gone again.
        {
            makeFolder("Late", "", {});
            const std::string before = pairsText();
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            std::optional<std::string> atFirstFinish;
            ctx.onFinishFirst([&](bool) { atFirstFinish = pairsText(); });
            const SaveLoopResult late = runSaveLoop({addTo("Late", A01)}, ctx);
            assert(late.error.isEmpty() && late.appliedIds.size() == 1);
            assert(atFirstFinish && *atFirstFinish == before
                   && "nothing is written before the Pioneer files are committed");
            assert(pairsText().find("\tLate\n") != std::string::npos && "written at the end");

            makeFolder("Late Too", "", {});
            // "AC/DC" names two Engine playlists (case 6): that add fails.
            const std::string beforeBoth = pairsText();
            SaveContext both(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult failed = runSaveLoop({addTo("Late Too", A01), addTo("AC/DC", A02)}, both);
            assert(!failed.error.isEmpty() && failed.appliedIds.isEmpty());
            assert(pairsText() == beforeBoth && "the failed save leaves the pairings as they were");
            assert((pdbChildrenOf("Late Too") == PdbChildren{{"(folder's own)", {}}}) && "and no child");
        }
        std::cout << "case 13j (the pairing file is written after the Pioneer files; a failed save leaves it) OK\n";

        // k. The pairing file cannot be written (a folder in the way of its
        //    temporary file): the save goes back whole, saying why.
        {
            makeFolder("Blocked", "", {});
            const std::string before = pairsText();
            const fs::path inTheWay = pathFromUtf8(pathToUtf8(pairsFile) + ".tmp-seabass-write");
            fs::create_directories(inTheWay);
            std::ofstream(inTheWay / "keep") << "x";
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult blocked = runSaveLoop({addTo("Blocked", A01)}, ctx);
            if (!blocked.error.contains(QStringLiteral("Seabass cannot record which playlist"))) {
                std::cerr << "case 13k error: \"" << blocked.error.toStdString() << "\"\n";
            }
            assert(blocked.error.contains(QStringLiteral("Seabass cannot record which playlist")));
            assert(blocked.error.contains(QStringLiteral("then save again")) && "says what to do next");
            assert(blocked.appliedIds.isEmpty());
            assert((pdbChildrenOf("Blocked") == PdbChildren{{"(folder's own)", {}}}) && "export.pdb went back");
            assert((oneLibraryChildrenOf("Blocked") == OneLibraryChildren{{"(folder's own)", 0}}));
            assert(engineMembers(library, "Blocked").empty() && "Engine went back");
            assert(pairsText() == before);
            fs::remove_all(inTheWay);
        }
        std::cout << "case 13k (the pairing file cannot be written: the save goes back whole) OK\n";

        // l. A track taken out of the Engine playlist comes out of its
        //    "<name> tracks" playlist on the Pioneer side too, in the same
        //    save; the other tracks stay.
        {
            makeFolder("Out", "", {});
            assert(save(addTo("Out", A04)).appliedIds.size() == 1);
            assert(save(addTo("Out", A05)).appliedIds.size() == 1);
            assert((pdbChildrenOf("Out") == PdbChildren{{"Out tracks", {A04.pdbId, A05.pdbId}}, {"(folder's own)", {}}}));
            result = save(std::make_shared<RemoveFromPlaylistChange>(pioneerQ, libraryQ, "Out", file(A04),
                                                                     QStringLiteral("Tone a04"), all));
            assert(result.appliedIds.size() == 1);
            pdb = pdbChildrenOf("Out");
            if (pdb != PdbChildren{{"Out tracks", {A05.pdbId}}, {"(folder's own)", {}}}) {
                printPdb(pdb);
            }
            assert((pdb == PdbChildren{{"Out tracks", {A05.pdbId}}, {"(folder's own)", {}}})
                   && "export.pdb: out of the child too");
            assert((oneLibraryChildrenOf("Out") == OneLibraryChildren{{"Out tracks", 1}, {"(folder's own)", 0}})
                   && "OneLibrary: the same");
            assert(engineMembers(library, "Out") == std::vector<std::int64_t>{engineId[A05.relative]});
        }
        std::cout << "case 13l (taken out of the Engine playlist, out of its paired child too) OK\n";

        // m. Library Health's Align (#361): Engine's "Out" is the reference
        //    and holds a04 again. The folder "Out" on the Pioneer side is
        //    written through its paired "Out tracks", never refused as a
        //    folder. An Engine create of the child's own path (a scan from
        //    before the pairing) is refused, saying so, and nothing is made.
        {
            assert(infrastructure::engine::addToEnginePlaylistById(pathToUtf8(library), engineIdOf("Out"),
                                                                   engineId[A04.relative]));
            domain::Track pdbRow;
            pdbRow.format = "rekordbox";
            pdbRow.sourceId = std::to_string(A04.pdbId);
            pdbRow.filePath = file(A04);
            domain::Track oneLibraryRow = pdbRow;
            oneLibraryRow.format = "onelibrary";
            domain::PlaylistAlignment toPdb;
            toPdb.format = "rekordbox";
            toPdb.add = {pdbRow};
            domain::PlaylistAlignment toOneLibrary;
            toOneLibrary.format = "onelibrary";
            toOneLibrary.add = {oneLibraryRow};
            result = save(std::make_shared<AlignPlaylistChange>(pioneerQ, libraryQ, "Out", "engine",
                                                                std::vector{toPdb, toOneLibrary}, 1));
            assert(result.appliedIds.size() == 1);
            pdb = pdbChildrenOf("Out");
            if (pdb != PdbChildren{{"Out tracks", {A05.pdbId, A04.pdbId}}, {"(folder's own)", {}}}) {
                printPdb(pdb);
            }
            assert((pdb == PdbChildren{{"Out tracks", {A05.pdbId, A04.pdbId}}, {"(folder's own)", {}}})
                   && "export.pdb: into the child, the folder itself none");
            assert((oneLibraryChildrenOf("Out") == OneLibraryChildren{{"Out tracks", 2}, {"(folder's own)", 0}})
                   && "OneLibrary: the same");

            domain::PlaylistAlignment makeInEngine;
            makeInEngine.format = "engine";
            makeInEngine.create = true;
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult refused = runSaveLoop({std::make_shared<AlignPlaylistChange>(
                                                           pioneerQ, libraryQ, "Out/Out tracks", "rekordbox",
                                                           std::vector{makeInEngine}, 1)},
                                                       ctx);
            if (!refused.error.contains(QStringLiteral("holds the tracks of Engine's playlist \"Out\""))) {
                std::cerr << "case 13m refusal: \"" << refused.error.toStdString() << "\"\n";
            }
            assert(refused.appliedIds.isEmpty());
            assert(refused.error.contains(QStringLiteral("holds the tracks of Engine's playlist \"Out\"")));
            assert(refused.error.contains(QStringLiteral("Open Library Health again")) && "says what to do next");
            assert(infrastructure::engine::enginePlaylistIdsAtPath(pathToUtf8(library), "Out/Out tracks").empty()
                   && "no twin made in Engine");
        }
        std::cout << "case 13m (Align writes a paired folder through its child; never makes the child in Engine) OK\n";

        // n. A paired folder deleted on the Pioneer side in Browse (its
        //    child first, then the folder, in one save): its pairing goes
        //    in the same save, so no later folder on a reused id finds it.
        //    The others stay.
        {
            makeFolder("Dropped", "", {});
            assert(save(addTo("Dropped", A01)).appliedIds.size() == 1);
            const std::string paired = pairsText();
            const std::string droppedTail = "\t" + std::to_string(engineIdOf("Dropped")) + "\tDropped\n";
            assert(paired.find(droppedTail) != std::string::npos && "precondition: paired");
            const QStringList pioneerOnly{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")};
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult deleted = runSaveLoop(
                {deleteOf({"Dropped", "Dropped tracks"}, pioneerOnly),
                 std::make_shared<DeleteFolderChange>(pioneerQ, libraryQ, std::vector<std::string>{"Dropped"},
                                                      pioneerOnly)},
                ctx);
            if (!deleted.error.isEmpty()) {
                std::cerr << "case 13n: \"" << deleted.error.toStdString() << "\"\n";
            }
            assert(deleted.error.isEmpty() && deleted.appliedIds.size() == 2);
            const std::string now = pairsText();
            if (now.find(droppedTail) != std::string::npos) {
                std::cerr << "case 13n pairs:\n" << now;
            }
            assert(now.find(droppedTail) == std::string::npos && "the deleted folder's pairing is gone");
            for (std::string::size_type line = 0; line < paired.size();) {
                const auto end = paired.find('\n', line);
                const std::string row = paired.substr(line, end - line + 1);
                if (row.find(droppedTail) == std::string::npos) {
                    assert(now.find(row) != std::string::npos && "the other pairings stay");
                }
                line = end + 1;
            }
        }
        std::cout << "case 13n (a paired folder deleted on the Pioneer side takes its pairing along) OK\n";

        // o. A paired folder moved in Browse: moved in Engine too, the
        //    pairing follows to the new Engine path; moved on the Pioneer
        //    side only, it stays, with the path Engine has it at (#421).
        //    Both in the same save as the move.
        {
            makeFolder("Mover", "", {});
            makeFolder("Dest", "", {});
            assert(save(addTo("Mover", A01)).appliedIds.size() == 1);
            const std::string moverId = std::to_string(engineIdOf("Mover"));
            assert(pairsText().find("\t" + moverId + "\tMover\n") != std::string::npos && "precondition: paired");
            result = save(std::make_shared<MovePlaylistChange>(pioneerQ, libraryQ, std::vector<std::string>{"Mover"},
                                                               std::vector<std::string>{"Dest"}, "", all));
            assert(result.appliedIds.size() == 1);
            std::string now = pairsText();
            if (now.find("\t" + moverId + "\tDest/Mover\n") == std::string::npos) {
                std::cerr << "case 13o pairs:\n" << now;
            }
            assert(now.find("\t" + moverId + "\tDest/Mover\n") != std::string::npos
                   && now.find("\t" + moverId + "\tMover\n") == std::string::npos
                   && "moved everywhere: the pairing follows to the new Engine path");

            const QStringList pioneerOnly{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")};
            result = save(std::make_shared<MovePlaylistChange>(pioneerQ, libraryQ,
                                                               std::vector<std::string>{"Dest", "Mover"},
                                                               std::vector<std::string>{}, "", pioneerOnly));
            assert(result.appliedIds.size() == 1);
            now = pairsText();
            if (now.find("\t" + moverId + "\tDest/Mover\n") == std::string::npos) {
                std::cerr << "case 13o pairs:\n" << now;
            }
            assert(now.find("\t" + moverId + "\tDest/Mover\n") != std::string::npos
                   && now.find("\t" + moverId + "\tMover\n") == std::string::npos
                   && "moved on the Pioneer side only: the pairing stays, with Engine's path");
        }
        std::cout << "case 13o (a paired folder moved: the pairing follows Engine, or stays with it) OK\n";

        // p. A folder in OneLibrary where rekordbox has a plain playlist:
        //    the pairing file was left out of the undo copy, so nothing is
        //    paired. The track goes to Engine and rekordbox, and the note
        //    says so and what to do next; no Sync is promised.
        {
            {
                infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
                rows.createPlaylist(0, "Split", false);
                assert(rows.commit());
                infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
                w.createPlaylist("", "Split", true);
                w.createPlaylist("Split", "Sub", false);
                auto db = djinterop::engine::load_database(pathToUtf8(library));
                db.create_root_playlist("Split");
            }
            const std::string before = pairsText();
            result = save(addTo("Split", A01));
            assert(result.appliedIds.size() == 1);
            const QString notes = result.notes.join(QLatin1Char(' '));
            const QString said = QStringLiteral(
                "\"Tone %1\" was added in Engine and rekordbox, not in OneLibrary: there \"Split\" is a folder, while "
                "in rekordbox it was a playlist when the save began. Add the track to a playlist inside that folder in "
                "OneLibrary, or rename one of the two.").arg(QString::fromUtf8(A01.relative));
            if (!notes.contains(said) || notes.contains(QStringLiteral("Sync after rekordbox Export"))) {
                std::cerr << "case 13p notes: " << notes.toStdString() << "\n";
            }
            assert(notes.contains(said));
            assert(!notes.contains(QStringLiteral("Sync after rekordbox Export")) && "no Sync is promised");
            assert((oneLibraryChildrenOf("Split") == OneLibraryChildren{{"Sub", 0}, {"(folder's own)", 0}})
                   && "no child made in OneLibrary");
            assert(pairsText() == before && "nothing paired");
        }
        std::cout << "case 13p (a OneLibrary folder that is a rekordbox playlist: not paired, the note says why) OK\n";

        // q. A paired playlist moved in Engine only: the Pioneer folder
        //    stays, the pairing's Engine path follows Engine's move (as it
        //    does when both sides move), for the playlist itself and for
        //    one inside a moved folder; the pairing file is in the undo
        //    copy of such a move.
        {
            makeFolder("Hopper", "", {});
            makeFolder("Dest2", "", {});
            makeFolder("Top2", "", {});
            assert(save(addTo("Hopper", A01)).appliedIds.size() == 1);
            const std::string hopperId = std::to_string(engineIdOf("Hopper"));
            assert(pairsText().find("\t" + hopperId + "\tHopper\n") != std::string::npos && "precondition: paired");
            const QStringList engineOnly{QStringLiteral("engine")};
            const auto move = std::make_shared<MovePlaylistChange>(
                pioneerQ, libraryQ, std::vector<std::string>{"Hopper"}, std::vector<std::string>{"Dest2"}, "",
                engineOnly);
            {
                SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
                const auto targets = move->filesToBackup(ctx);
                assert(std::any_of(targets.begin(), targets.end(),
                                   [&](const BackupTarget &t) { return pathFromUtf8(t.file) == pairsFile; })
                       && "the pairing file is in the undo copy of an Engine-only move");
            }
            result = save(move);
            assert(result.appliedIds.size() == 1);
            std::string now = pairsText();
            if (now.find("\t" + hopperId + "\tDest2/Hopper\n") == std::string::npos) {
                std::cerr << "case 13q pairs:\n" << now;
            }
            assert(now.find("\t" + hopperId + "\tDest2/Hopper\n") != std::string::npos
                   && now.find("\t" + hopperId + "\tHopper\n") == std::string::npos
                   && "moved in Engine only: the pairing follows to the new Engine path");

            result = save(std::make_shared<MovePlaylistChange>(pioneerQ, libraryQ, std::vector<std::string>{"Dest2"},
                                                               std::vector<std::string>{"Top2"}, "", engineOnly));
            assert(result.appliedIds.size() == 1);
            now = pairsText();
            if (now.find("\t" + hopperId + "\tTop2/Dest2/Hopper\n") == std::string::npos) {
                std::cerr << "case 13q pairs:\n" << now;
            }
            assert(now.find("\t" + hopperId + "\tTop2/Dest2/Hopper\n") != std::string::npos
                   && "a folder around it moved in Engine only: the pairing follows too");
        }
        std::cout << "case 13q (a paired playlist moved in Engine only: the pairing's Engine path follows) OK\n";
    }

    // 13b. A path Engine spells twice (the folder Twice holding Child, and a
    //      root titled "Twice/Child"): an add by that path is refused, saying
    //      what, why and what next, and m.db is not touched (#324).
    {
        const std::string engineRoot = pathToUtf8(library);
        (void)infrastructure::engine::createEnginePlaylist(engineRoot, std::vector<std::string>{"Twice", "Child"});
        {
            auto db = djinterop::engine::load_database(engineRoot);
            db.create_root_playlist("Twice/Child");
        }
        assert(infrastructure::engine::enginePlaylistCountAtPath(engineRoot, "Twice/Child") == 2);
        const auto bytesOfMdb = [&]() {
            std::ifstream in(library / "Database2" / "m.db", std::ios::binary);
            std::stringstream bytes;
            bytes << in.rdbuf();
            return bytes.str();
        };
        const std::string planted = bytesOfMdb();
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
        const SaveLoopResult refused = runSaveLoop(
            {std::make_shared<AddToPlaylistChange>(pioneerQ, libraryQ, "Twice/Child", file(A01), QStringLiteral("Tone A01"),
                                                   QStringList{QStringLiteral("engine")})},
            ctx);
        if (!refused.error.contains(QStringLiteral("Engine has 2 playlists named \"Twice/Child\""))) {
            std::cerr << "twin add: \"" << refused.error.toStdString() << "\"\n";
        }
        assert(refused.error.contains(QStringLiteral("Engine has 2 playlists named \"Twice/Child\"")));
        assert(refused.error.contains(QStringLiteral("then open this page again")) && "says what to do next");
        assert(refused.appliedIds.isEmpty());
        assert(bytesOfMdb() == planted && "nothing written");
    }
    std::cout << "case 13b (an add by a path Engine spells twice is refused, nothing written) OK\n";

    // 14. A delete and a rename asked for by a path that is a playlist in
    //     Engine and, in rekordbox and OneLibrary, a folder holding a
    //     playlist with a track (Browse lists the name, browsing Engine):
    //     the folders and what is in them stay, Engine's playlist goes or
    //     is renamed, and the log and the save's summary say what was left
    //     alone. An Engine playlist holding another is not deleted either:
    //     the one inside would go with it.
    {
        const std::string pdbPath = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        for (const std::string name : {"Mixed D", "Mixed R"}) {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            const uint32_t folder = rows.createPlaylist(0, name, true);
            const uint32_t kept = rows.createPlaylist(folder, "Kept", false);
            rows.appendPlaylistEntries(kept, {A01.pdbId});
            assert(rows.commit());
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            w.createPlaylist("", name, true);
            w.createPlaylist(name, "Kept", false);
            w.addToPlaylist(name + "/Kept", file(A01));
            infrastructure::engine::createEnginePlaylist(pathToUtf8(library), std::vector<std::string>{name});
        }
        infrastructure::engine::createEnginePlaylist(pathToUtf8(library), std::vector<std::string>{"Parent", "Child"});
        const QStringList pioneerSide{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")};
        const auto keptIn = [&](const std::string &folder) {
            const auto where = playlistWhereabouts(pioneerQ, libraryQ, folder + "/Kept");
            if (where.having != pioneerSide) {
                return false;
            }
            return infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(pioneer)).playlistContent(folder + "/Kept").size()
                   == 1;
        };
        assert(keptIn("Mixed D") && keptIn("Mixed R") && "precondition: each folder holds a playlist with a01");
        const auto mixed = playlistWhereabouts(pioneerQ, libraryQ, "Mixed D");
        assert(mixed.having == all && "the lookup finds a node at the path in each");

        const std::string logFile = infrastructure::backup::operationLogForStickRoot(
            infrastructure::backup::stickRootForCatalogPath(pathToUtf8(library)));
        const auto logText = [&]() {
            std::ifstream in(pathFromUtf8(logFile));
            std::stringstream text;
            text << in.rdbuf();
            return text.str();
        };
        size_t mark = logText().size();
        auto result = save(std::make_shared<DeletePlaylistChange>(pioneerQ, libraryQ, "Mixed D", all));
        std::cerr << "case 14: after the delete, rekordbox and OneLibrary have \"Mixed D/Kept\" in "
                  << playlistWhereabouts(pioneerQ, libraryQ, "Mixed D/Kept").having.join(QStringLiteral(", ")).toStdString()
                  << "\n";
        assert(keptIn("Mixed D") && "the folder's playlist and its track stay in rekordbox and OneLibrary");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Mixed D").having == pioneerSide && "the folders stay");
        assert(infrastructure::engine::enginePlaylistCountAtPath(pathToUtf8(library), "Mixed D") == 0
               && "Engine's playlist is deleted");
        assert(result.appliedIds.size() == 1);
        std::string log = logText().substr(mark);
        assert(log.find("rekordbox's \"Mixed D\" is a folder") != std::string::npos);
        assert(log.find("OneLibrary's \"Mixed D\" is a folder") != std::string::npos);
        assert(result.notes.join(QLatin1Char(' ')).contains(
                   QStringLiteral("\"Mixed D\" was not deleted in rekordbox and OneLibrary"))
               && "the summary says so");

        mark = logText().size();
        result = save(std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, "Mixed R", "Mixed S", all));
        assert(keptIn("Mixed R") && "the folder keeps its name and its playlist");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Mixed S").having == QStringList{QStringLiteral("engine")}
               && "Engine's playlist is renamed, the folders are not");
        log = logText().substr(mark);
        assert(log.find("rekordbox's \"Mixed R\" is a folder") != std::string::npos);
        assert(result.notes.join(QLatin1Char(' ')).contains(
            QStringLiteral("\"Mixed R\" was not renamed in rekordbox and OneLibrary")));

        result = save(std::make_shared<DeletePlaylistChange>(pioneerQ, libraryQ, "Parent",
                                                             QStringList{QStringLiteral("engine")}));
        assert(result.skippedIds.size() == 1 && "Engine's playlist holding another is left alone: a skip");
        assert(infrastructure::engine::enginePlaylistCountAtPath(pathToUtf8(library), "Parent/Child") == 1
               && "the playlist inside stays");
        assert(result.notes.join(QLatin1Char(' ')).contains(QStringLiteral("\"Parent\" was not deleted in Engine")));
        const auto parent = playlistWhereabouts(pioneerQ, libraryQ, "Parent");
        assert(parent.holdingOthers == QStringList{QStringLiteral("engine")} && parent.folders.isEmpty()
               && "an Engine playlist holding another is no folder, and is said to hold others");
        // It takes tracks as any Engine playlist does (Engine has no folder
        // of its own kind; the reader lists its tracks), as Browse's add
        // always wrote it.
        result = save(std::make_shared<AddToPlaylistChange>(pioneerQ, libraryQ, "Parent", file(A01),
                                                            QStringLiteral("Tone A01"),
                                                            QStringList{QStringLiteral("engine")}));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty() && result.notes.isEmpty());
        assert(engineMembers(library, "Parent") == std::vector<std::int64_t>{engineId[A01.relative]}
               && "Engine's playlist holding another takes the track");
    }
    std::cout << "case 14 (a delete and a rename by a path that is a folder in rekordbox and OneLibrary leave the "
                 "folder and what is in it alone, and say so; an Engine playlist holding another is not deleted) OK\n";

    // 15. A root playlist "Solo" without children in each library, and in
    //     Engine a second root playlist whose name holds a "/"
    //     ("Solo/Inner"; the rekordbox and OneLibrary writers refuse such
    //     a name): "Solo" holds no others (by the tree, not the spelling),
    //     so a delete takes it everywhere and leaves "Solo/Inner".
    {
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
            rows.createPlaylist(0, "Solo", false);
            assert(rows.commit());
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            w.createPlaylist("", "Solo", false);
            auto db = djinterop::engine::load_database(pathToUtf8(library));
            db.create_root_playlist("Solo");
            db.create_root_playlist("Solo/Inner");
        }
        const auto solo = playlistWhereabouts(pioneerQ, libraryQ, "Solo");
        assert(solo.having == all && solo.several.isEmpty());
        std::cerr << "case 15: \"Solo\" holds others in " << solo.holdingOthers.join(QStringLiteral(", ")).toStdString()
                  << "\n";
        assert(solo.holdingOthers.isEmpty() && "a root playlist named \"Solo/Inner\" is no child of \"Solo\"");
        const QStringList engineOnly{QStringLiteral("engine")};
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Solo/Inner").having == engineOnly);
        const auto result = save(std::make_shared<DeletePlaylistChange>(pioneerQ, libraryQ, "Solo", all));
        assert(result.appliedIds.size() == 1 && result.notes.isEmpty() && "deleted, nothing left alone");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Solo").having.isEmpty() && "gone from all three");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Solo/Inner").having == engineOnly
               && "the other root playlist stays");
    }
    std::cout << "case 15 (a root playlist named with a \"/\" is no child of the one its name starts with) OK\n";

    // 16. A library on the stick that cannot be read is not one without
    // the playlist: it is named unreadable, and nothing throws, whether
    // the reader fails on it (a folder where the file should be) or even
    // asking whether the file is there fails (a link to itself).
    {
        const fs::path broken = testing::scratchRoot() / "seabass_playlist_edit_changes_test_unreadable";
        fs::remove_all(broken);
        fs::copy(stick, broken, fs::copy_options::recursive);
        const fs::path pdb = broken / "PIONEER" / "rekordbox" / "export.pdb";
        const fs::path oneLibrary = broken / "PIONEER" / "rekordbox" / "exportLibrary.db";
        const fs::path engineDb = broken / "Engine Library" / "Database2" / "m.db";
        assert(fs::exists(engineDb) && "precondition: Engine's database where the lookup reads it");
        const QString brokenPioneer = pathToQString(broken / "PIONEER");
        const QString brokenLibrary = pathToQString(broken / "Engine Library");
        assert(playlistWhereabouts(brokenPioneer, brokenLibrary, "Q1").unreadable.isEmpty() && "precondition");

        fs::remove(pdb);
        fs::create_directory(pdb);
        fs::remove(oneLibrary);
        fs::create_directory(oneLibrary);
        fs::remove(engineDb);
#if !defined(_WIN32)
        fs::create_symlink(engineDb.filename(), engineDb);  // a link to itself: asking about it fails
        std::error_code ec;
        (void)fs::exists(engineDb, ec);
        assert(ec && "precondition: whether m.db is there cannot even be asked");
#else
        // Windows makes no symlink without rights a test cannot count on:
        // a folder where m.db should be, as for the other two.
        fs::create_directory(engineDb);
#endif
        PlaylistWhereabouts where;
        try {
            where = playlistWhereabouts(brokenPioneer, brokenLibrary, "Q1", file(A01));
        } catch (const std::exception &e) {
            std::cerr << "case 16: the lookup threw: " << e.what() << "\n";
            assert(false && "the lookup throws nothing");
        }
        std::cerr << "case 16: unreadable " << where.unreadable.join(QStringLiteral(", ")).toStdString() << "\n";
        assert(where.unreadable == all && "each one that cannot be read is named");
        assert(where.onStick == all && "and counted as on the stick");
        assert(where.having.isEmpty() && where.folders.isEmpty() && where.holdingOthers.isEmpty()
               && where.withFile.isEmpty());
        fs::remove_all(broken);
    }
    std::cout << "case 16 (a library that cannot be read is said to be, not taken for one without it) OK\n";

    // 17. "Delete playlist and its tracks" names each file in every
    //     library on the stick: a row a library had none for is a stand-in
    //     (Entry::standIns). x96 is in all three, in no playlist; x97 and
    //     x98 are in Engine only, x99 nowhere. x97's rekordbox and
    //     OneLibrary rows are stand-ins: it goes. By one rule for all
    //     three, a real row (one the plan read) that is not found at Save
    //     fails the change before anything is removed, naming the file and
    //     the library: x98's real OneLibrary row, x98's real rekordbox row,
    //     x99's real Engine row. x96 goes first in each of those, so a
    //     removal made before the failure shows in every library. The
    //     change is applied directly, outside the save loop's rollback: a
    //     removal made before the failure would still be in the databases
    //     it writes through. OneLibrary gaining x97 in two spellings, one
    //     of them in a playlist, keeps x97: every row of the file's key is
    //     the file. Library Health's entries carry only the rows of the
    //     libraries that have the file, none a stand-in: x98's Engine row
    //     alone, beside a02 in all three, goes from Engine.
    {
        std::map<std::string, std::int64_t> extra;
        {
            auto db = djinterop::engine::load_database(pathToUtf8(library));
            for (const char *name : {"x96.mp3", "x97.mp3", "x98.mp3"}) {
                djinterop::track_snapshot s;
                s.relative_path = std::string("../Contents/Extra/") + name;
                extra[name] = db.create_track(s).id();
            }
        }
        const std::string oneLibraryDb = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer));
        const auto oneLibraryExec = [&](const std::string &sql) {
            infrastructure::onelibrary::SqlCipherLibrary lib;
            infrastructure::onelibrary::SqlCipherDb db(lib, oneLibraryDb, /*readOnly=*/false);
            db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(oneLibraryDb));
            db.exec(sql);
        };
        // x96 in rekordbox and OneLibrary as well, in no playlist.
        const std::string pdbFile = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            infrastructure::rekordbox::PdbRowWriter::NewTrack x96;
            x96.pathOnStick = "/Contents/Extra/x96.mp3";
            x96.title = "x96";
            x96.date = "2026-11-28";
            rows.addTrack(x96);
            assert(rows.commit());
        }
        oneLibraryExec("INSERT INTO content (content_id, title, path) VALUES (9601, 'x96', '/Contents/Extra/x96.mp3')");
        const auto x96In = [&](const std::string &pdbAt, const fs::path &engineAt) {
            QStringList in;
            if (!infrastructure::rekordbox::PdbRowWriter(pdbAt).trackIdsWithFilePath("/Contents/Extra/x96.mp3").empty()) {
                in << QStringLiteral("rekordbox");
            }
            for (const auto &[id, path] : infrastructure::onelibrary::oneLibraryContentPaths(pathToUtf8(pioneer))) {
                if (id == 9601) {
                    in << QStringLiteral("onelibrary");
                }
            }
            if (djinterop::engine::load_database(pathToUtf8(engineAt)).track_by_id(extra["x96.mp3"]).has_value()) {
                in << QStringLiteral("engine");
            }
            return in;
        };
        assert(x96In(pdbFile, library) == all && "precondition: x96 in all three");
        const auto entryFor = [&](const char *name, const QStringList &standIns) {
            DeleteTracksChange::Entry entry;
            entry.filePath = pathToUtf8(stick / "Contents" / "Extra" / name);
            entry.title = name;
            for (const QString &format : all) {
                domain::Track row;
                row.format = format.toStdString();
                row.filePath = entry.filePath;
                row.sourceId = format == QLatin1String("engine") ? std::to_string(extra[name]) : std::string();
                entry.rows.push_back(row);
                if (standIns.contains(format)) {
                    entry.standIns.push_back(format.toStdString());
                }
            }
            return entry;
        };
        const QStringList standIns{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")};
        const auto engineHas = [&](const char *name) {
            return djinterop::engine::load_database(pathToUtf8(library)).track_by_id(extra[name]).has_value();
        };
        const auto failsBeforeRemoving = [&](const DeleteTracksChange::Entry &failing, const QString &words) {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const auto change = DeleteTracksChange::forPlaylist(pioneerQ, libraryQ, "Gone",
                                                                {entryFor("x96.mp3", {}), entryFor("x97.mp3", standIns), failing});
            const ChangeOutcome outcome = change->apply(ctx);
            std::cerr << "case 17: " << outcome.error.toStdString() << "\n";
            assert(!outcome.ok && "the change fails");
            assert(outcome.error
                       == words.arg(QString::fromStdString(failing.filePath))
                              + QStringLiteral(" since Seabass read the stick, so nothing was saved. Check the stick "
                                               "again, then delete the tracks again.")
                   && "naming the library and the file, and what to do");
            FormatWriteSession *engineWrites = existingFormatWriteSession(ctx, "engine", libraryQ.toStdString());
            FormatWriteSession *pdbWrites = existingFormatWriteSession(ctx, "rekordbox", pioneerQ.toStdString());
            assert(engineWrites != nullptr && pdbWrites != nullptr && "the change wrote through these sessions");
            auto db = djinterop::engine::load_database(engineWrites->writeRoot());
            assert(db.track_by_id(extra["x97.mp3"]).has_value() && db.track_by_id(extra["x98.mp3"]).has_value()
                   && "nothing removed, x97 neither");
            const QStringList x96Now =
                x96In(pathToUtf8(pathFromUtf8(pdbWrites->writeRoot()) / "rekordbox" / "export.pdb"), pathFromUtf8(engineWrites->writeRoot()));
            std::cerr << "case 17: x96 in " << x96Now.join(QStringLiteral(", ")).toStdString() << "\n";
            assert(x96Now == all && "x96, before the failing entry, is still in all three");
        };
        failsBeforeRemoving(entryFor("x98.mp3", QStringList{QStringLiteral("rekordbox")}),
                            QStringLiteral("OneLibrary no longer lists \"%1\""));
        failsBeforeRemoving(entryFor("x98.mp3", QStringList{QStringLiteral("onelibrary")}),
                            QStringLiteral("rekordbox no longer lists \"%1\""));
        failsBeforeRemoving(entryFor("x99.mp3", standIns), QStringLiteral("Engine DJ no longer lists \"%1\""));
        {
            // OneLibrary gains x97 in two spellings, neither the file's
            // own, one of them in a playlist: every row of the key is the
            // file, so x97 is in a playlist there and stays everywhere.
            oneLibraryExec("INSERT INTO content (content_id, title, path) VALUES (9701, 'x97', '/Contents/Extra/X97.mp3'), "
                           "(9702, 'x97', '/Contents/EXTRA/x97.mp3')");
            {
                infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
                w.createPlaylist("", "Holds X97", false);
            }
            oneLibraryExec("INSERT INTO playlist_content (playlist_id, content_id, sequenceNo) SELECT playlist_id, 9702, 1 "
                           "FROM playlist WHERE name = 'Holds X97'");
            const auto kept = save(std::shared_ptr<PendingChange>(
                DeleteTracksChange::forPlaylist(pioneerQ, libraryQ, "Gone", {entryFor("x97.mp3", standIns)})));
            assert(kept.skippedIds.size() == 1 && "x97 is listed in OneLibrary: a skip");
            assert(engineHas("x97.mp3") && "x97 stays in Engine");
            const auto contentLeft = [&] {
                int left = 0;
                for (const auto &[id, path] : infrastructure::onelibrary::oneLibraryContentPaths(pathToUtf8(pioneer))) {
                    left += id == 9701 || id == 9702 ? 1 : 0;
                }
                return left;
            };
            assert(contentLeft() == 2 && "both OneLibrary spellings stay");
            {
                infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
                assert(w.deletePlaylist("Holds X97") == 1);
            }
            // Out of the playlist, both spellings go with the rest of x97.
            const auto gone = save(std::shared_ptr<PendingChange>(
                DeleteTracksChange::forPlaylist(pioneerQ, libraryQ, "Gone", {entryFor("x97.mp3", standIns)})));
            assert(gone.appliedIds.size() == 1 && gone.skippedIds.isEmpty() && "x97 in no playlist anywhere goes");
            assert(contentLeft() == 0 && !engineHas("x97.mp3") && "from both OneLibrary spellings and from Engine");
        }
        const auto result =
            save(std::shared_ptr<PendingChange>(DeleteTracksChange::forPlaylist(pioneerQ, libraryQ, "Gone", {entryFor("x96.mp3", {})})));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty() && "x96 goes");
        assert(x96In(pdbFile, library).isEmpty() && "from all three");
        assert(engineHas("x98.mp3"));

        DeleteTracksChange::Entry a02{file(A02), "Tone A02", "Tone Artist 02", {}};
        for (const QString &format : all) {
            domain::Track row;
            row.format = format.toStdString();
            row.filePath = file(A02);
            a02.rows.push_back(row);
        }
        DeleteTracksChange::Entry x98{entryFor("x98.mp3", {}).filePath, "x98.mp3", "", {}};
        x98.rows.push_back(entryFor("x98.mp3", {}).rows.back());
        assert(x98.rows.front().format == "engine" && "precondition: x98's Engine row alone");
        const auto health = save(std::make_shared<DeleteTracksChange>(pioneerQ, libraryQ, std::vector{a02, x98}));
        assert(health.appliedIds.size() == 1 && "Library Health's delete of a file only Engine has is no failure");
        assert(!engineHas("x98.mp3") && engineRowsNaming(library, engineId[A02.relative]) > 0 && "x98 goes, a02 stays");
    }
    std::cout << "case 17 (a stand-in row a library has none for is nothing to remove; a real row missing in any library "
                 "fails the change before anything is removed; every spelling of a file in a library is the file; Library "
                 "Health's rows are all real) OK\n";

    // 18. A library that is not on the stick is not one that cannot be
    //     read: none is named unreadable, and the others are read as ever.
    {
        const fs::path absent = testing::scratchRoot() / "seabass_playlist_edit_changes_test_absent";
        const auto copyOfStick = [&]() {
            fs::remove_all(absent);
            fs::copy(stick, absent, fs::copy_options::recursive);
        };
        const QString absentPioneer = pathToQString(absent / "PIONEER");
        const QString absentLibrary = pathToQString(absent / "Engine Library");
        const QString engineOnly = QStringLiteral("engine");
        const QStringList pioneerOnly{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")};
        const auto check = [&](const char *what, const QString &pioneerRoot, const QString &enginePath,
                               const QStringList &onStick) {
            const PlaylistWhereabouts where = playlistWhereabouts(pioneerRoot, enginePath, "Q Two");
            std::cerr << "case 18, " << what << ": on the stick " << where.onStick.join(QStringLiteral(", ")).toStdString()
                      << "; unreadable " << where.unreadable.join(QStringLiteral(", ")).toStdString() << "\n";
            assert(where.unreadable.isEmpty() && "an absent library is not unreadable");
            assert(where.onStick == onStick && where.having == onStick && "the others read as ever");
        };
        const auto removeDb = [&](const char *name) {
            for (const char *suffix : {"", "-wal", "-shm"}) {
                fs::remove(absent / "PIONEER" / "rekordbox" / (std::string(name) + suffix));
            }
        };

        copyOfStick();
        removeDb("export.pdb");
        check("a PIONEER folder without export.pdb", absentPioneer, absentLibrary,
              QStringList{QStringLiteral("onelibrary"), engineOnly});

        copyOfStick();
        removeDb("exportLibrary.db");
        check("rekordbox without exportLibrary.db", absentPioneer, absentLibrary,
              QStringList{QStringLiteral("rekordbox"), engineOnly});

        copyOfStick();
        fs::remove_all(absent / "PIONEER");
        check("only Engine, no PIONEER folder", absentPioneer, absentLibrary, QStringList{engineOnly});
        check("only Engine, no rekordbox path", QString(), absentLibrary, QStringList{engineOnly});

        copyOfStick();
        fs::remove_all(absent / "Engine Library");
        check("only rekordbox, no Engine Library folder", absentPioneer, absentLibrary, pioneerOnly);
        check("only rekordbox, no Engine path", absentPioneer, QString(), pioneerOnly);
        fs::remove_all(absent);
    }
    std::cout << "case 18 (a library not on the stick is not one that cannot be read) OK\n";

    // 19. playlistPathsIn says when a library's playlists could not be
    //     read (a folder where its database should be), instead of
    //     listing no playlists and letting the caller take that for
    //     "none" (#159).
    {
        const std::string pioneerUtf8 = pathToUtf8(pioneer);
        const PlaylistPathsRead readable = playlistPathsIn("onelibrary", pioneerUtf8);
        std::cerr << "case 19: readable paths " << readable.paths.size() << ", error \"" << readable.error << "\"\n";
        assert(readable.error.empty() && "precondition: the readable library reports no error");
        assert(!readable.paths.empty() && "precondition: its playlists are listed");

        const fs::path broken = testing::scratchRoot() / "seabass_playlist_edit_changes_test_paths_unreadable";
        fs::remove_all(broken);
        fs::copy(stick, broken, fs::copy_options::recursive);
        const std::string brokenPioneer = pathToUtf8(broken / "PIONEER");
        // A folder where OneLibrary's database should be: the library is
        // there, and no read can open it.
        const fs::path oneLibrary = broken / "PIONEER" / "rekordbox" / "exportLibrary.db";
        fs::remove(oneLibrary);
        fs::create_directory(oneLibrary);
        const PlaylistPathsRead unreadable = playlistPathsIn("onelibrary", brokenPioneer);
        std::cerr << "case 19: onelibrary error \"" << unreadable.error << "\"\n";
        assert(!unreadable.error.empty() && "a folder where the database should be is said to be unreadable");
        assert(unreadable.paths.empty());
        // The other catalog on the same stick still answers without an
        // error, its own file reading fine.
        const PlaylistPathsRead pdb = playlistPathsIn("rekordbox", brokenPioneer);
        assert(pdb.error.empty() && "rekordbox's export.pdb reads fine: no error");
        assert(!pdb.paths.empty());
        // And a folder where export.pdb should be is said to be unreadable
        // too, not listed as no playlists.
        const fs::path pdbFile = broken / "PIONEER" / "rekordbox" / "export.pdb";
        fs::remove(pdbFile);
        fs::create_directory(pdbFile);
        const PlaylistPathsRead pdbUnreadable = playlistPathsIn("rekordbox", brokenPioneer);
        std::cerr << "case 19: rekordbox error \"" << pdbUnreadable.error << "\"\n";
        assert(!pdbUnreadable.error.empty() && "a folder where export.pdb should be is said to be unreadable");
        assert(pdbUnreadable.paths.empty());
        fs::remove_all(broken);
    }
    std::cout << "case 19 (playlistPathsIn says when a library could not be read, not listing no playlists) OK\n";

    // 20. Renaming playlists whose names hold a "/" (#317), through the
    //     change. The top-level "Techno/House" renamed to "House" spells
    //     "Techno/" + "House": the old path as a string, though the leaf
    //     changes; it must be renamed in OneLibrary (a row rekordbox made,
    //     the writer refuses such a name) and in Engine. Then a corrupt
    //     parent loop in OneLibrary must not hang the save.
    {
        const std::string oneLibraryDb = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer));
        const auto oneLibraryExec = [&](const std::string &sql) {
            infrastructure::onelibrary::SqlCipherLibrary lib;
            infrastructure::onelibrary::SqlCipherDb db(lib, oneLibraryDb, /*readOnly=*/false);
            db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(oneLibraryDb));
            db.exec(sql);
        };
        oneLibraryExec("INSERT INTO playlist (playlist_id, sequenceNo, name, image_id, attribute, playlist_id_parent) "
                       "VALUES (9001, 900, 'Techno/House', NULL, 0, 0)");
        {
            auto db = djinterop::engine::load_database(pathToUtf8(library));
            db.create_root_playlist("Techno/House");
        }
        const QStringList both{QStringLiteral("onelibrary"), QStringLiteral("engine")};
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Techno/House").having == both);
        assert(playlistWhereabouts(pioneerQ, libraryQ, "House").having.isEmpty());
        const auto result = save(std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, "Techno/House", "House", both));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty() && "renamed, not skipped as unchanged");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "Techno/House").having.isEmpty());
        assert(playlistWhereabouts(pioneerQ, libraryQ, "House").having == both && "renamed in OneLibrary and Engine");
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            bool found = false;
            for (const auto &n : w.playlistTree()) {
                found = found || (n.id == 9001 && n.name == "House" && n.parentId == 0);
            }
            assert(found && "OneLibrary's row 9001 is now \"House\" at the top level");
        }
        assert(infrastructure::engine::enginePlaylistCountAtPath(pathToUtf8(library), "House") == 1);

        // The same name again: nothing to rename, a skip, no error.
        const auto again = save(std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, "House", "House", both));
        assert(again.skippedIds.size() == 1 && "a skip is in appliedIds too");

        // Two playlists of one path in every library, B in the folder "Tw"
        // and a top-level "Tw/B": a rename that knows the titles is of that
        // one, so either can be given another name (#324). Without titles
        // it is refused, nothing written.
        {
            using Titles = std::vector<std::string>;
            const QStringList three{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};
            {
                infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
                rows.createPlaylist(rows.createPlaylist(0, "Tw", true), "B", false);
                rows.createPlaylist(0, "Tw/B", false, std::nullopt, /*titleMayHoldSlash=*/true);
                assert(rows.commit());
            }
            {
                infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
                const auto folder = w.createPlaylistUnder(0, "Tw", true);
                w.createPlaylistUnder(folder, "B", false);
                w.createPlaylistUnder(0, "Tw/B", false);
            }
            {
                auto db = djinterop::engine::load_database(pathToUtf8(library));
                db.create_root_playlist("Tw").create_sub_playlist("B");
                db.create_root_playlist("Tw/B");
            }
            const auto there = [&](const Titles &titles) { return playlistWhereaboutsByTitles(pioneerQ, libraryQ, titles).having; };
            assert(there({"Tw", "B"}) == three && there({"Tw/B"}) == three);
            const auto twin = [&](const std::string &to, Titles titles) {
                return std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, "Tw/B", to, three, std::move(titles));
            };
            SaveContext unsureCtx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult unsure = runSaveLoop({twin("Which", {})}, unsureCtx);
            assert(unsure.appliedIds.isEmpty() && there({"Tw", "B"}) == three && there({"Tw/B"}) == three);
            assert(unsure.error.contains(QStringLiteral("rename all but one")) && "which is not known");
            const auto top = save(twin("Top", {"Tw/B"}));
            if (!top.error.isEmpty()) {
                std::cerr << "twin rename: " << top.error.toStdString() << "\n";
            }
            assert(top.error.isEmpty() && top.appliedIds.size() == 1 && top.skippedIds.isEmpty());
            assert(there({"Top"}) == three && there({"Tw/B"}).isEmpty() && "the top-level one is renamed");
            assert(there({"Tw", "B"}) == three && "the one in the folder keeps its name");
            // Asked for again with only the one in the folder left, as a
            // kept rename is whose playlist went meanwhile: nothing is
            // renamed, and the save says the path is another playlist's.
            {
                SaveContext goneCtx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
                const SaveLoopResult gone = runSaveLoop({twin("Wrong", {"Tw/B"})}, goneCtx);
                const bool said = gone.error.isEmpty() && gone.skippedIds.size() == 1
                    && (gone.notes + gone.info).join(QLatin1Char(' ')).contains(QStringLiteral("there it is another playlist"));
                if (!said || there({"Tw", "B"}) != three || !there({"Wrong"}).isEmpty() || !there({"Tw", "Wrong"}).isEmpty()) {
                    std::cerr << "rename of a playlist that is gone: \"" << (gone.notes + gone.info + QStringList{gone.error}).join(QLatin1Char(' ')).toStdString() << "\", the other in "
                              << there({"Tw", "B"}).join(", ").toStdString() << "\n";
                }
                assert(said && there({"Tw", "B"}) == three);
                assert(there({"Wrong"}).isEmpty() && there({"Tw", "Wrong"}).isEmpty());
            }
            // And the other one, with a twin at the top again.
            assert(save(std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, "Top", "Top Solo", three, Titles{"Top"}))
                       .appliedIds.size()
                   == 1);
            {
                infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
                rows.createPlaylist(0, "Tw/B", false, std::nullopt, /*titleMayHoldSlash=*/true);
                assert(rows.commit());
                infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(pioneer)).createPlaylistUnder(0, "Tw/B", false);
                djinterop::engine::load_database(pathToUtf8(library)).create_root_playlist("Tw/B");
            }
            const auto inside = save(twin("Inner", {"Tw", "B"}));
            assert(inside.error.isEmpty() && inside.appliedIds.size() == 1);
            assert(there({"Tw", "Inner"}) == three && there({"Tw", "B"}).isEmpty() && there({"Tw/B"}) == three);
            std::cout << "case 20b (one of two playlists of one path is renamed, the other is not) OK\n";
        }

        // A rename inside a folder whose name holds a "/": "A / B" holds
        // "Kid" in OneLibrary, renamed to "Kid2".
        oneLibraryExec("INSERT INTO playlist (playlist_id, sequenceNo, name, image_id, attribute, playlist_id_parent) VALUES "
                       "(9010, 901, 'A / B', NULL, 1, 0), (9011, 0, 'Kid', NULL, 0, 9010)");
        const QStringList oneOnly{QStringLiteral("onelibrary")};
        const auto inFolder = save(std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, "A / B/Kid", "Kid2", oneOnly));
        assert(inFolder.appliedIds.size() == 1 && "renamed inside the folder, not cut at the slash in its name");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "A / B/Kid2").having == oneOnly);

        // The same in Engine (#324): the folder "E / F" holds "Kid". The
        // new path goes to Engine as titles, not cut at the "/" in the
        // folder's title. Browse refuses a "/" in the new name itself, so
        // this rename stays in place, which the cut path also managed by
        // the parent's spelling (#331); the titles route is what it runs.
        (void)infrastructure::engine::createEnginePlaylist(pathToUtf8(library), std::vector<std::string>{"E / F", "Kid"});
        const QStringList engineOnly{QStringLiteral("engine")};
        assert(playlistWhereabouts(pioneerQ, libraryQ, "E / F/Kid").having == engineOnly);
        const auto inEngineFolder =
            save(std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, "E / F/Kid", "Kid2", engineOnly));
        if (!inEngineFolder.error.isEmpty()) {
            std::cerr << "engine rename in \"E / F\": " << inEngineFolder.error.toStdString() << "\n";
        }
        assert(inEngineFolder.error.isEmpty() && inEngineFolder.appliedIds.size() == 1);
        assert(playlistWhereabouts(pioneerQ, libraryQ, "E / F/Kid2").having == engineOnly);
        assert(infrastructure::engine::enginePlaylistCountAtPath(pathToUtf8(library), "E / F/Kid") == 0);

        // Both libraries spell "E / F/Kid2" now, OneLibrary as one title at
        // the top level. Given the titles of Engine's, the rename is its
        // alone; given OneLibrary's, that one's alone (#324).
        oneLibraryExec("INSERT INTO playlist (playlist_id, sequenceNo, name, image_id, attribute, playlist_id_parent) "
                       "VALUES (9015, 903, 'E / F/Kid2', NULL, 0, 0)");
        {
            const auto where = playlistWhereabouts(pioneerQ, libraryQ, "E / F/Kid2");
            assert(where.having == both);
            assert((where.titles.at(QStringLiteral("engine")) == std::vector<std::string>{"E / F", "Kid2"}));
            assert((where.titles.at(QStringLiteral("onelibrary")) == std::vector<std::string>{"E / F/Kid2"}));
            const auto engines = save(std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, "E / F/Kid2", "Kid3", both,
                                                                             std::vector<std::string>{"E / F", "Kid2"}));
            assert(engines.appliedIds.size() == 1 && engines.skippedIds.isEmpty());
            assert(playlistWhereabouts(pioneerQ, libraryQ, "E / F/Kid3").having == engineOnly);
            assert(playlistWhereabouts(pioneerQ, libraryQ, "E / F/Kid2").having == oneOnly && "OneLibrary's keeps its name");
            assert(playlistWhereabouts(pioneerQ, libraryQ, "Kid3").having.isEmpty());
            const auto back = save(std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, "E / F/Kid3", "Kid2", both,
                                                                          std::vector<std::string>{"E / F", "Kid3"}));
            assert(back.appliedIds.size() == 1 && back.skippedIds.isEmpty());
            const auto ones = save(std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, "E / F/Kid2", "Solo", both,
                                                                          std::vector<std::string>{"E / F/Kid2"}));
            assert(ones.appliedIds.size() == 1 && ones.skippedIds.isEmpty());
            assert(playlistWhereabouts(pioneerQ, libraryQ, "Solo").having == oneOnly);
            assert(playlistWhereabouts(pioneerQ, libraryQ, "E / F/Kid2").having == engineOnly && "Engine's keeps its name");
        }

        // Two rows naming each other as parent: a path the guarded walk
        // spells (64 parents up) is the one asked for; the walk up the
        // parents must end, not loop for ever. Nothing can be renamed by
        // that path, and the save says so.
        oneLibraryExec("INSERT INTO playlist (playlist_id, sequenceNo, name, image_id, attribute, playlist_id_parent) VALUES "
                       "(9101, 902, 'LA', NULL, 0, 9102), (9102, 903, 'LB', NULL, 0, 9101)");
        std::string loopPath = "LA";
        for (int i = 0; i < 64; ++i) {
            loopPath = (i % 2 == 0 ? "LB/" : "LA/") + loopPath;
        }
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
        const SaveLoopResult looped = runSaveLoop({std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, loopPath, "LX", oneOnly)}, ctx);
        assert(looped.appliedIds.isEmpty() && looped.skippedIds.isEmpty() && "a parent loop renames nothing, and the save returns");
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
        for (const auto &n : w.playlistTree()) {
            assert(!(n.id == 9101 && n.name != "LA"));
        }
    }
    std::cout << "case 20 (a playlist whose name holds a \"/\" renamed through the change in OneLibrary and Engine; a parent "
                 "loop does not hang) OK\n";

    // 21. A top-level playlist whose name holds a "/" in Engine (#327):
    //     "C / D" is one playlist there, not the folder "C " holding " D".
    //     Delete, create and the import's whereabouts must address it by
    //     its node, not by splitting the path at the slash.
    {
        const std::string oneLibraryDb = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer));
        {
            infrastructure::onelibrary::SqlCipherLibrary lib;
            infrastructure::onelibrary::SqlCipherDb db(lib, oneLibraryDb, /*readOnly=*/false);
            db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(oneLibraryDb));
            db.exec("INSERT INTO playlist (playlist_id, sequenceNo, name, image_id, attribute, playlist_id_parent) "
                    "VALUES (9301, 930, 'C / D', NULL, 0, 0)");
        }
        {
            auto db = djinterop::engine::load_database(pathToUtf8(library));
            db.create_root_playlist("C / D");
        }
        const std::string enginePath = pathToUtf8(library);
        const QStringList engineOnly{QStringLiteral("engine")};
        const QStringList oneAndEngine{QStringLiteral("onelibrary"), QStringLiteral("engine")};
        // The import's question: which libraries have it.
        assert((infrastructure::engine::enginePlaylistCountAtPath(enginePath, "C / D") > 0) && "Engine has the playlist");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "C / D").having == oneAndEngine);
        // Delete in Engine alone: gone, and the save says it did it.
        {
            const auto result = save(std::make_shared<DeletePlaylistChange>(pioneerQ, libraryQ, "C / D", engineOnly));
            assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty() && "deleted, not skipped");
            assert(infrastructure::engine::enginePlaylistCountAtPath(enginePath, "C / D") == 0);
        }
        // Delete in both: Engine's copy goes with OneLibrary's, never left
        // behind under a save that reads as done.
        {
            auto db = djinterop::engine::load_database(enginePath);
            db.create_root_playlist("C / D");
        }
        {
            const auto result = save(deleteOf({"C / D"}, oneAndEngine));
            assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
            assert(infrastructure::engine::enginePlaylistCountAtPath(enginePath, "C / D") == 0 && "Engine's copy is gone");
            assert(playlistWhereabouts(pioneerQ, libraryQ, "C / D").having.isEmpty());
        }
        // Create: no folder "C " exists to put " D" in, as in the other
        // libraries; Engine builds no folder chain for it.
        {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult made =
                runSaveLoop({std::make_shared<CreatePlaylistChange>(pioneerQ, libraryQ, "C / D", engineOnly)}, ctx);
            assert(!made.error.isEmpty() && "refused, not made as a folder chain");
            assert(infrastructure::engine::enginePlaylistCountAtPath(enginePath, "C ") == 0 && "no folder \"C \" made");
            assert(infrastructure::engine::enginePlaylistCountAtPath(enginePath, "C / D") == 0);
        }
    }
    // Two playlists of one spelling (#324): "G / H/Kid" at the top level in
    // OneLibrary, "Kid" in the folder "G / H" in Engine. What an edit of
    // one reaches, and a delete staged for both libraries that finds, at
    // Save, the other one in a library: it stays there, and that is said.
    {
        const std::string oneLibraryDb = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer));
        const auto plantOnes = [&] {
            infrastructure::onelibrary::SqlCipherLibrary lib;
            infrastructure::onelibrary::SqlCipherDb db(lib, oneLibraryDb, /*readOnly=*/false);
            db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(oneLibraryDb));
            db.exec("INSERT INTO playlist (playlist_id, sequenceNo, name, image_id, attribute, playlist_id_parent) "
                    "VALUES (9320, 932, 'G / H/Kid', NULL, 0, 0)");
        };
        plantOnes();
        (void)infrastructure::engine::createEnginePlaylist(pathToUtf8(library), std::vector<std::string>{"G / H", "Kid"});
        const QStringList oneOnly{QStringLiteral("onelibrary")};
        const QStringList engineOnly{QStringLiteral("engine")};
        const QStringList both = oneOnly + engineOnly;
        const auto engines = domain::PlaylistPath::of({"G / H", "Kid"});
        const auto ones = domain::PlaylistPath::of({"G / H/Kid"});
        assert(engines->shown() == ones->shown() && *engines != *ones);
        assert(!domain::PlaylistPath::of({}) && !domain::PlaylistPath::of({"A", ""}));
        const auto where = playlistWhereabouts(pioneerQ, libraryQ, "G / H/Kid");
        const PlaylistReach ofEngines = playlistReach(where, engines);
        assert(ofEngines.libraries == engineOnly && ofEngines.others == oneOnly && ofEngines.leftAlone() == oneOnly);
        const PlaylistReach ofNone = playlistReach(where, std::nullopt);
        assert(ofNone.libraries.isEmpty() && ofNone.undecided == both && !ofNone.path);

        // Told no titles, the save cannot tell them apart: neither goes.
        {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, pioneerQ, libraryQ);
            const SaveLoopResult result =
                runSaveLoop({std::make_shared<DeletePlaylistChange>(pioneerQ, libraryQ, "G / H/Kid", both)}, ctx);
            assert(result.error.contains(QStringLiteral("was not told which folders")) && result.appliedIds.isEmpty());
            assert(playlistWhereabouts(pioneerQ, libraryQ, "G / H/Kid").having == both && "both stay");
        }
        const auto deleted = [&](const std::optional<domain::PlaylistPath> &path) {
            auto change = std::make_shared<DeletePlaylistChange>(pioneerQ, libraryQ, "G / H/Kid", both);
            change->onlyOf(path);
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, pioneerQ, libraryQ);
            const SaveLoopResult result = runSaveLoop({change}, ctx);
            assert(result.error.isEmpty() && result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
            return playlistWhereabouts(pioneerQ, libraryQ, "G / H/Kid");
        };
        assert(deleted(engines).having == oneOnly && "OneLibrary's, of other titles, stays");
        (void)infrastructure::engine::createEnginePlaylist(pathToUtf8(library), std::vector<std::string>{"G / H", "Kid"});
        const auto left = deleted(ones);
        assert(left.having == engineOnly && "Engine's stays");
        const PlaylistReach agreed = playlistReach(left, std::nullopt);
        assert(agreed.libraries == engineOnly && agreed.path == engines && "one library: its titles are the ones meant");

        // Edits of its tracks, staged for both libraries: at Save the one
        // of other titles is left as it is.
        plantOnes();
        const auto files = [&](const char *which) {
            if (std::string(which) == "engine") {
                return infrastructure::engine::engineTrackIdsInPlaylistById(pathToUtf8(library), infrastructure::engine::resolveEnginePlaylistId(pathToUtf8(library), std::vector<std::string>{"G / H", "Kid"}));
            }
            std::vector<std::int64_t> ids;
            infrastructure::onelibrary::OneLibraryCueWriter writer(pathToUtf8(pioneer));
            for (const auto &[content, sequence] : writer.playlistContentById(9320)) {
                ids.push_back(content);
            }
            return ids;
        };
        const std::string kid = "G / H/Kid";
        const QString tone = QStringLiteral("Tone");
        // Made for either of the two; the summary says what stayed.
        const auto landed = [&](const auto &make, const std::optional<domain::PlaylistPath> &path) {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, pioneerQ, libraryQ);
            std::vector<std::shared_ptr<PendingChange>> changes;
            for (const File &f : {A01, A02}) {
                if (auto change = make(f)) {
                    change->onlyOf({path, {}});
                    changes.push_back(std::move(change));
                }
            }
            const SaveLoopResult result = runSaveLoop(changes, ctx);
            assert(result.error.isEmpty() && result.skippedIds.isEmpty());
        };
        const auto add = [&](const File &f) {
            return std::make_shared<AddToPlaylistChange>(pioneerQ, libraryQ, kid, file(f), tone, both);
        };
        const auto move = [&](const File &f) {
            return f.pdbId == A01.pdbId ? std::make_shared<MoveInPlaylistChange>(pioneerQ, libraryQ, kid, file(f), tone, 1, both)
                                        : nullptr;
        };
        const auto place = [&](const File &f) {
            return f.pdbId == A01.pdbId ? std::make_shared<PlaceInPlaylistChange>(
                                              pioneerQ, libraryQ, kid, std::vector<std::string>{file(A01), file(A02)}, 0, both)
                                        : nullptr;
        };
        const auto remove = [&](const File &f) {
            return std::make_shared<RemoveFromPlaylistChange>(pioneerQ, libraryQ, kid, file(f), tone, both);
        };
        // Told no titles, the save cannot tell the two apart: the edit is
        // refused, and neither list changes.
        const auto refused = [&](const auto &make) {
            const auto engineBefore = files("engine");
            const auto oneBefore = files("onelibrary");
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, pioneerQ, libraryQ);
            const SaveLoopResult result = runSaveLoop({make(A01)}, ctx);
            assert(result.error.contains(QStringLiteral("was not told which folders")) && result.appliedIds.isEmpty());
            assert(files("engine") == engineBefore && files("onelibrary") == oneBefore && "neither is changed");
        };
        refused(add);
        landed(add, engines);
        assert(files("engine").size() == 2 && files("onelibrary").empty() && "added to Engine's alone");
        landed(add, ones);
        const auto engineOrder = files("engine");
        const auto oneOrder = files("onelibrary");
        assert(engineOrder.size() == 2 && oneOrder.size() == 2);
        const std::vector<std::int64_t> oneTurned{oneOrder[1], oneOrder[0]};
        refused(move);
        refused(place);
        refused(remove);
        landed(move, ones);
        assert(files("onelibrary") == oneTurned && files("engine") == engineOrder && "moved in OneLibrary's alone");
        landed(place, ones);
        assert(files("onelibrary") == oneOrder && files("engine") == engineOrder && "placed back, Engine's as it was");
        landed(move, ones);
        landed(move, engines);
        const auto engineTurned = files("engine");
        assert(engineTurned != engineOrder && files("onelibrary") == oneTurned);
        landed(place, engines);
        assert(files("engine") == engineOrder && files("onelibrary") == oneTurned && "OneLibrary's not placed");
        landed(remove, ones);
        assert(files("onelibrary").empty() && files("engine") == engineOrder && "Engine's keeps its tracks");
    }
    std::cout << "case 21 (a top-level Engine playlist named \"C / D\": found, deleted, not built as a folder chain) OK\n";

    // 22. The own title of every node, folders included (#328): Engine
    //     counts any playlist with children as a folder, so "A / B"
    //     holding a track and a playlist "Kid" is one, and Rename still
    //     needs its title. Read from the libraries' own files.
    {
        const std::string enginePath = pathToUtf8(library);
        {
            auto db = djinterop::engine::load_database(enginePath);
            djinterop::track_snapshot s;
            s.relative_path = "../Contents/ab.mp3";
            auto t = db.create_track(s);
            auto ab = db.create_root_playlist("A / B");
            ab.add_track_back(t);
            ab.create_sub_playlist("Kid");
        }
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            w.createPlaylist("", "Fold22", true);
            w.createPlaylist("Fold22", "In", false);
        }
        using Titles = std::vector<std::string>;
        const auto titlesOf = [](const PlaylistPathsRead &read, const std::string &path) {
            std::vector<Titles> found;
            for (const auto &node : read.nodes) {
                if (node.path == path) {
                    found.push_back(node.titles);
                }
            }
            return found;
        };
        const PlaylistPathsRead engine = playlistPathsIn("engine", enginePath);
        assert(engine.error.empty());
        assert((titlesOf(engine, "A / B") == std::vector<Titles>{{"A / B"}}) && "the folder holding tracks has its title");
        assert((titlesOf(engine, "A / B/Kid") == std::vector<Titles>{{"A / B", "Kid"}}));
        assert(std::find(engine.paths.begin(), engine.paths.end(), "A / B/Kid") != engine.paths.end());
        const PlaylistPathsRead oneLibrary = playlistPathsIn("onelibrary", pathToUtf8(pioneer));
        assert(oneLibrary.error.empty());
        assert((titlesOf(oneLibrary, "Fold22") == std::vector<Titles>{{"Fold22"}}) && "a folder has its title");
        assert((titlesOf(oneLibrary, "Fold22/In") == std::vector<Titles>{{"Fold22", "In"}}));
        assert(std::find(oneLibrary.paths.begin(), oneLibrary.paths.end(), "Fold22") == oneLibrary.paths.end()
               && "a folder is still no playlist to list");
    }
    std::cout << "case 22 (every node's own titles, folders included, from Engine and OneLibrary) OK\n";

    // 22c. The paths come in the order the players show them, not
    //      alphabetically: Engine by its nextListId chain, OneLibrary by
    //      sequenceNo. A broken Engine chain loses and doubles nothing.
    {
        const std::string enginePath = pathToUtf8(library);
        const std::string mdbPath = pathToUtf8(library / "Database2" / "m.db");
        const auto at = [](const PlaylistPathsRead &read, const std::string &path) {
            const auto found = std::find(read.paths.begin(), read.paths.end(), path);
            return found == read.paths.end() ? -1 : static_cast<int>(found - read.paths.begin());
        };
        const auto count = [](const PlaylistPathsRead &read, const std::string &path) {
            return std::count(read.paths.begin(), read.paths.end(), path);
        };
        infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"Ord Zulu"});
        infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"Ord Alpha"});
        infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"Ord Mike"});
        infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"Ord Zulu", "Child B"});
        infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"Ord Zulu", "Child A"});
        PlaylistPathsRead engine = playlistPathsIn("engine", enginePath);
        assert(engine.error.empty());
        // "Ord Zulu" holds only children, so it is a folder and no playlist to list.
        assert(at(engine, "Ord Zulu/Child B") >= 0 && at(engine, "Ord Zulu/Child B") < at(engine, "Ord Alpha")
               && at(engine, "Ord Alpha") < at(engine, "Ord Mike") && "Engine: the order they were made in");
        assert(at(engine, "Ord Zulu/Child B") >= 0 && at(engine, "Ord Zulu/Child B") < at(engine, "Ord Zulu/Child A")
               && "Engine: children in their own chain order");
        assert(at(engine, "Ord Zulu/Child A") < at(engine, "Ord Alpha") && "Engine: a folder's children follow it");
        const std::filesystem::path chainBackup = library / "Database2" / "m.db.before-chain-break";
        std::filesystem::copy_file(mdbPath, chainBackup, std::filesystem::copy_options::overwrite_existing);
        {
            // The chain broken: Zulu points at no row, and Alpha's link is
            // cut. Every playlist is still listed exactly once.
            sqlite3 *db = nullptr;
            assert(sqlite3_open(mdbPath.c_str(), &db) == SQLITE_OK);
            char *sqlError = nullptr;
            const int sqlResult = sqlite3_exec(db, "UPDATE Playlist SET nextListId = 999999 WHERE title = 'Ord Zulu';"
                                                   "UPDATE Playlist SET nextListId = 999998 WHERE title = 'Ord Alpha';",
                                               nullptr, nullptr, &sqlError);
            if (sqlResult != SQLITE_OK) {
                std::cerr << "breaking the chain: " << (sqlError ? sqlError : "?") << "\n";
            }
            assert(sqlResult == SQLITE_OK);
            sqlite3_close(db);
        }
        engine = playlistPathsIn("engine", enginePath);
        assert(engine.error.empty());
        for (const char *path : {"Ord Alpha", "Ord Mike", "Ord Zulu/Child B", "Ord Zulu/Child A"}) {
            assert(count(engine, path) == 1 && "a broken Engine chain loses and doubles nothing");
        }
        // Later cases write to this library: put the whole chain back.
        std::filesystem::copy_file(chainBackup, mdbPath, std::filesystem::copy_options::overwrite_existing);
        std::filesystem::remove(chainBackup);
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            w.createPlaylist("", "Ord Zulu", false);
            w.createPlaylist("", "Ord Alpha", false);
        }
        const PlaylistPathsRead oneLibrary = playlistPathsIn("onelibrary", pathToUtf8(pioneer));
        assert(oneLibrary.error.empty());
        assert(at(oneLibrary, "Ord Zulu") >= 0 && at(oneLibrary, "Ord Zulu") < at(oneLibrary, "Ord Alpha")
               && "OneLibrary: by sequenceNo, not by name");
    }
    std::cout << "case 22c (paths in the players' order, a broken Engine chain loses nothing) OK\n";

    // 22b. A "/" in a title never makes a create or a rename act on the
    //      wrong Engine playlist (#324). A top-level "YA/YB" and a folder
    //      YA holding YB spell one path: a create or rename addressing it
    //      is refused with m.db untouched. Where only one of them spells
    //      the path, that one is the target and the other is left alone.
    {
        const std::string enginePath = pathToUtf8(library);
        namespace engine = infrastructure::engine;
        using Titles = std::vector<std::string>;
        const QStringList engineOnly{QStringLiteral("engine")};
        const auto mdbBytes = [&]() {
            std::ifstream in(library / "Database2" / "m.db", std::ios::binary);
            std::stringstream bytes;
            bytes << in.rdbuf();
            return bytes.str();
        };
        const auto refused = [&](std::shared_ptr<PendingChange> change) {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            return runSaveLoop({change}, ctx);
        };
        const auto rename = [&](const std::string &from, const std::string &to, const QStringList &libraries) {
            return std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, from, to, libraries);
        };
        const auto titlesAt = [&](const std::string &path) {
            const auto ids = engine::enginePlaylistIdsAtPath(enginePath, path);
            assert(ids.size() == 1);
            return engine::enginePlaylistTitlesOfId(enginePath, ids.front());
        };

        // Create below a path only the top-level playlist spells.
        (void)engine::createEnginePlaylist(enginePath, Titles{"YA/YB"});
        {
            auto create = std::make_shared<CreatePlaylistChange>(pioneerQ, libraryQ, "YA/YB/New", engineOnly);
            create->makeFoldersFrom({"YA/YB", "New"});
            const auto made = save(create);
            assert(made.appliedIds.size() == 1);
            assert((titlesAt("YA/YB/New") == Titles{"YA/YB", "New"}) && "inside the top-level playlist, no folder YA made");
            assert(engine::enginePlaylistCountAtPath(enginePath, "YA") == 0);
        }
        // The folder twin appears: a create without titles below the twin
        // path is refused (it could be in either), nothing written.
        {
            auto db = djinterop::engine::load_database(enginePath);
            db.create_root_playlist("YA").create_sub_playlist("YB");
        }
        assert(engine::enginePlaylistCountAtPath(enginePath, "YA/YB") == 2);
        {
            const std::string before = mdbBytes();
            const SaveLoopResult r = refused(std::make_shared<CreatePlaylistChange>(pioneerQ, libraryQ, "YA/YB/Other", engineOnly));
            assert(r.appliedIds.isEmpty() && r.error.contains(QStringLiteral("\"YA/YB/Other\" is not created")));
            assert(mdbBytes() == before && "nothing written");
            const SaveLoopResult renamed = refused(rename("YA/YB", "YC", engineOnly));
            assert(renamed.appliedIds.isEmpty() && renamed.error.contains(QStringLiteral("2 playlists")));
            assert(mdbBytes() == before && "the rename of a twin path writes nothing");
        }
        // Rename by a path only the top-level playlist spells, with another
        // playlist inside a folder of the same first title: the folder's
        // child is not touched.
        (void)engine::createEnginePlaylist(enginePath, Titles{"ZA/ZB"});
        (void)engine::createEnginePlaylist(enginePath, Titles{"ZA", "Kid"});
        {
            const auto done = save(rename("ZA/ZB", "ZC", engineOnly));
            assert(done.appliedIds.size() == 1);
            assert((titlesAt("ZC") == Titles{"ZC"}) && "the top-level playlist is renamed, at the top level");
            assert(engine::enginePlaylistCountAtPath(enginePath, "ZA/ZB") == 0);
            assert((titlesAt("ZA/Kid") == Titles{"ZA", "Kid"}) && "the folder's child stays");
        }
    }
    std::cout << "case 22b (Engine twins spelling one path: the right one created in or renamed, ambiguity refused) OK\n";

    // 22d. A create without its titles, of a path holding a "/" (#324):
    //      "F1/Newer" may be Newer inside the folder F1, or one top-level
    //      playlist whose name holds the "/". Seabass cannot tell, so the
    //      create is refused, saying why, and no library is written.
    {
        const std::string spelled = "F1/Newer"; // path-ok: the path a caller without titles would pass
        const QStringList pioneerOnes{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")};
        assert(playlistWhereabouts(pioneerQ, libraryQ, "F1").folders == pioneerOnes && "precondition: F1 a folder");
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
        const SaveLoopResult r = runSaveLoop({std::make_shared<CreatePlaylistChange>(pioneerQ, libraryQ, spelled, pioneerOnes)}, ctx);
        assert(r.appliedIds.isEmpty() && "refused, not guessed");
        assert(r.error.contains(QStringLiteral("\"F1/Newer\" is not created")) && r.error.contains(QStringLiteral("titles")));
        assert(r.error.contains(QStringLiteral("Open this page again and stage it once more.")) && "says what to do");
        assert(createRefusalFor(spelled, {}) == r.error.toStdString() && "the same refusal a page asks when staging");
        assert(createRefusalFor(spelled, {"F1", "Newer"}).empty() && createRefusalFor("Newer", {}).empty());
        assert(playlistWhereabouts(pioneerQ, libraryQ, spelled).having.isEmpty() && "made in no library");
    }
    std::cout << "case 22d (a create of a path with a \"/\" and no titles: refused, never guessed) OK\n";

    // 23. A rename one library refuses is made nowhere (#331): every
    //     library is checked before the first write, so rekordbox,
    //     OneLibrary or Engine alone holding the new name, or Engine having
    //     smart playlists filed under the old one, leaves all three with
    //     the old name and the save fails with a text naming the playlist.
    //     A library where the new path is the old one has nothing to do and
    //     refuses nothing. A nested name clash in Engine is refused by the
    //     check, before any write. A rename in place keeps Engine's own
    //     parent even where another playlist spells the parent's path. A
    //     real failure while writing Engine, after rekordbox and OneLibrary
    //     were written, is taken back by the save loop. Each step on
    //     playlists of its own, every failure said, so one run shows them
    //     all.
    {
        const std::string pdbPath = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        const std::string enginePath = pathToUtf8(library);
        const std::string mdb = pathToUtf8(library / "Database2" / "m.db");
        bool ok = true;
        const auto expect = [&](bool holds, const std::string &what) {
            if (!holds) {
                std::cerr << "case 23: " << what << "\n";
                ok = false;
            }
        };
        const auto pdbPlaylist = [&](const std::string &name) {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            rows.createPlaylist(0, name, false);
            assert(rows.commit());
        };
        const auto oneLibraryPlaylist = [&](const std::string &name) {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            w.createPlaylist("", name, false);
        };
        const auto everywhere = [&](const std::string &name) {
            pdbPlaylist(name);
            oneLibraryPlaylist(name);
            infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{name});
            assert(playlistWhereabouts(pioneerQ, libraryQ, name).having == all);
        };
        const auto saveRename = [&](const std::string &from, const std::string &to) {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            return runSaveLoop({std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, from, to, all)}, ctx);
        };
        const auto having = [&](const std::string &path) { return playlistWhereabouts(pioneerQ, libraryQ, path).having; };
        // One library alone holds the new name.
        const auto refusedBy = [&](const std::string &step, const std::string &from, const std::string &to,
                                   const QString &library, const std::function<void(const std::string &)> &plant) {
            everywhere(from);
            plant(to);
            const SaveLoopResult result = saveRename(from, to);
            expect(!result.error.isEmpty(), step + ": the save reports a failure");
            expect(result.error.contains(QStringLiteral("\"%1\" is not renamed").arg(QString::fromStdString(from)))
                       && result.error.contains(QString::fromStdString(to)),
                   step + ": the text names the playlist and the name (got \"" + result.error.toStdString() + "\")");
            expect(having(from) == all, step + ": all three keep the old name, it is in "
                                            + having(from).join(QStringLiteral(", ")).toStdString());
            expect(having(to) == QStringList{library}, step + ": the new name only where it was, it is in "
                                                         + having(to).join(QStringLiteral(", ")).toStdString());
        };
        refusedBy("rekordbox only", "R23", "R23 New", QStringLiteral("rekordbox"), pdbPlaylist);
        refusedBy("OneLibrary only", "O23", "O23 New", QStringLiteral("onelibrary"), oneLibraryPlaylist);
        refusedBy("Engine only", "E23", "E23 New", QStringLiteral("engine"),
                  [&](const std::string &name) { infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{name}); });

        // Engine has a smart playlist filed under the old name.
        {
            everywhere("S23");
            sqlite3 *db = nullptr;
            assert(sqlite3_open(mdb.c_str(), &db) == SQLITE_OK);
            assert(sqlite3_exec(db, "INSERT INTO Smartlist (listUuid, title, parentPlaylistPath, nextPlaylistPath, nextListUuid, rules) "
                                    "VALUES ('u-23', 'Smart', 'S23;', '', '', '');",
                                nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(db);
            const SaveLoopResult result = saveRename("S23", "S23 New");
            expect(!result.error.isEmpty() && result.error.contains(QStringLiteral("\"S23\" is not renamed"))
                       && result.error.contains(QStringLiteral("smart playlist")),
                   "smart playlist: the save fails, saying why (got \"" + result.error.toStdString() + "\")");
            expect(having("S23") == all, "smart playlist: all three keep the old name");
            expect(having("S23 New").isEmpty(), "smart playlist: the new name nowhere");
            assert(sqlite3_open(mdb.c_str(), &db) == SQLITE_OK);
            assert(sqlite3_exec(db, "DELETE FROM Smartlist;", nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(db);
        }

        // The new path is the old one in rekordbox only: there "T23" is a
        // folder holding "H23", so "H23" stays "T23/H23"; OneLibrary and
        // Engine have a top-level "T23/H23" that becomes "H23".
        {
            {
                infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
                const uint32_t folder = rows.createPlaylist(0, "T23", true);
                rows.createPlaylist(folder, "H23", false);
                assert(rows.commit());
            }
            {
                infrastructure::onelibrary::SqlCipherLibrary lib;
                const std::string dbPath = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer));
                infrastructure::onelibrary::SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
                db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
                db.exec("INSERT INTO playlist (playlist_id, sequenceNo, name, image_id, attribute, playlist_id_parent) "
                        "VALUES (9231, 923, 'T23/H23', NULL, 0, 0)");
            }
            djinterop::engine::load_database(enginePath).create_root_playlist("T23/H23");
            assert(having("T23/H23") == all);
            const SaveLoopResult result = saveRename("T23/H23", "H23");
            expect(result.error.isEmpty() && result.appliedIds.size() == 1,
                   "same path in one library: not a refusal (got \"" + result.error.toStdString() + "\")");
            expect(having("T23/H23") == QStringList{QStringLiteral("rekordbox")}, "same path: rekordbox keeps its path");
            expect((having("H23") == QStringList{QStringLiteral("onelibrary"), QStringLiteral("engine")}),
                   "same path: renamed in OneLibrary and Engine");
        }

        // A nested name clash in Engine, found before anything is written:
        // Engine's "W23" holds "Kid", and a top-level playlist titled
        // "V23/Kid" makes the child's new spelling name two. The save says
        // so in plain words and rekordbox and OneLibrary are not renamed.
        {
            everywhere("W23");
            infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"W23", "Kid"});
            djinterop::engine::load_database(enginePath).create_root_playlist("V23/Kid");
            const SaveLoopResult result = saveRename("W23", "V23");
            expect(!result.error.isEmpty() && result.error.contains(QStringLiteral("\"W23\" is not renamed: Engine DJ would "
                                                                                  "then have two playlists named "
                                                                                  "\"V23/Kid\"")),
                   "nested clash: the save says why, before writing (got \"" + result.error.toStdString() + "\")");
            expect(having("W23") == all, "nested clash: all three keep the old name, it is in "
                                             + having("W23").join(QStringLiteral(", ")).toStdString());
            expect(having("V23").isEmpty(), "nested clash: the new name nowhere");
            expect(infrastructure::engine::enginePlaylistCountAtPath(enginePath, "W23/Kid") == 1,
                   "nested clash: Engine's child where it was");
        }

        // A rename in place keeps Engine's own parent: Engine's "P23" holds
        // "Q23" holding "K23", and a top-level playlist titled "P23/Q23"
        // spells the parent's path too. Renaming "P23/Q23/K23" to "L23"
        // goes through in all three; Engine does not look the parent up by
        // a path that names two playlists there.
        {
            {
                infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
                const uint32_t p = rows.createPlaylist(0, "P23", true);
                const uint32_t q = rows.createPlaylist(p, "Q23", true);
                rows.createPlaylist(q, "K23", false);
                assert(rows.commit());
            }
            {
                infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
                w.createPlaylist("", "P23", true);
                w.createPlaylist("P23", "Q23", true);
                w.createPlaylist("P23/Q23", "K23", false);
            }
            infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"P23", "Q23", "K23"});
            djinterop::engine::load_database(enginePath).create_root_playlist("P23/Q23");
            assert(having("P23/Q23/K23") == all);
            assert(infrastructure::engine::enginePlaylistCountAtPath(enginePath, "P23/Q23") == 2);
            const SaveLoopResult result = saveRename("P23/Q23/K23", "L23");
            expect(result.error.isEmpty() && result.appliedIds.size() == 1,
                   "in place beside a look-alike parent: the save goes through (got \"" + result.error.toStdString()
                       + "\")");
            expect(having("P23/Q23/L23") == all, "in place beside a look-alike parent: renamed in all three, it is in "
                                                     + having("P23/Q23/L23").join(QStringLiteral(", ")).toStdString());
            expect(having("P23/Q23/K23").isEmpty(), "in place beside a look-alike parent: the old name nowhere");
            expect(infrastructure::engine::enginePlaylistCountAtPath(enginePath, "P23/Q23/L23") == 1
                       && infrastructure::engine::enginePlaylistCountAtPath(enginePath, "L23") == 0,
                   "in place beside a look-alike parent: Engine's playlist stays in its folder");
        }

        // A real failure while writing Engine, after rekordbox and
        // OneLibrary were written, is taken back by the save loop. Engine's
        // "F23" holds "X23", "Y23" and "Z23"; X23's nextListId is then
        // pointed at no row, so the sibling chain has two heads. The checks
        // before writing do not walk that chain (libdjinterop's reads still
        // find Y23 and Z23 from the end of it); the read back after Engine's
        // write does, and throws. All three keep the old name.
        {
            {
                infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
                const uint32_t f = rows.createPlaylist(0, "F23", true);
                rows.createPlaylist(f, "Z23", false);
                assert(rows.commit());
            }
            {
                infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
                w.createPlaylist("", "F23", true);
                w.createPlaylist("F23", "Z23", false);
            }
            infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"F23", "X23"});
            infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"F23", "Y23"});
            infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"F23", "Z23"});
            const auto engineExec = [&](const char *sql) {
                sqlite3 *db = nullptr;
                assert(sqlite3_open(mdb.c_str(), &db) == SQLITE_OK);
                const int rc = sqlite3_exec(db, sql, nullptr, nullptr, nullptr);
                sqlite3_close(db);
                assert(rc == SQLITE_OK);
            };
            engineExec("UPDATE Playlist SET nextListId = 999999 WHERE title = 'X23';");
            assert(having("F23/Z23") == all);
            const SaveLoopResult result = saveRename("F23/Z23", "Z23 New");
            expect(!result.error.isEmpty() && result.error.contains(QStringLiteral("the playlists under parent id=")),
                   "Engine write fails: the save fails on the planted chain (got \"" + result.error.toStdString() + "\")");
            expect(having("F23/Z23") == all, "Engine write fails: all three keep the old name, it is in "
                                                 + having("F23/Z23").join(QStringLiteral(", ")).toStdString());
            expect(having("F23/Z23 New").isEmpty(), "Engine write fails: the new name nowhere, it is in "
                                                        + having("F23/Z23 New").join(QStringLiteral(", ")).toStdString());
            expect(infrastructure::engine::enginePlaylistCountAtPath(enginePath, "F23/Z23") == 1
                       && infrastructure::engine::enginePlaylistCountAtPath(enginePath, "Z23 New") == 0,
                   "Engine write fails: Engine's playlist where it was");
            engineExec("UPDATE Playlist SET nextListId = (SELECT id FROM Playlist WHERE title = 'Y23') "
                       "WHERE title = 'X23';");
        }

        // An ordinary rename still goes through in all three.
        {
            everywhere("G23");
            const SaveLoopResult result = saveRename("G23", "G23 New");
            expect(result.error.isEmpty() && result.appliedIds.size() == 1, "ordinary rename: the save goes through");
            expect(having("G23 New") == all && having("G23").isEmpty(), "ordinary rename: renamed in all three");
        }
        // A title Engine cannot store is said by the check, not thrown by the write.
        expect(infrastructure::engine::engineRenameRefusal(enginePath, "G23 New", std::vector<std::string>{"G23 New;x"})
                   == "does not take a ';' in a playlist name",
               "unwritable title: the check names it");
        assert(ok && "case 23: see above");
    }
    std::cout << "case 23 (a rename one library refuses is made nowhere, saying why before any write) OK\n";

    // 24. A folder is called a folder: the new path held by a folder in
    //     rekordbox refuses the rename, saying "a folder", and nothing is
    //     written anywhere.
    {
        const std::string pdbPath = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        const std::string enginePath = pathToUtf8(library);
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            rows.createPlaylist(0, "P24", false);
            rows.createPlaylist(0, "P24 New", true);
            assert(rows.commit());
        }
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            w.createPlaylist("", "P24", false);
        }
        infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"P24"});
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
        const SaveLoopResult result =
            runSaveLoop({std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, "P24", "P24 New", all)}, ctx);
        if (!result.error.contains(QStringLiteral("rekordbox has a folder \"P24 New\" already"))) {
            std::cerr << "case 24: the folder is called a folder (got \"" << result.error.toStdString() << "\")\n";
            assert(false);
        }
        assert(playlistWhereabouts(pioneerQ, libraryQ, "P24").having == all && "case 24: nothing renamed anywhere");
        assert(infrastructure::engine::enginePlaylistCountAtPath(enginePath, "P24 New") == 0
               && "case 24: no \"P24 New\" made in Engine");
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            assert(w.playlistCountAtPath("P24 New") == 0 && "case 24: no \"P24 New\" made in OneLibrary");
        }

        // Two at the old path, one of them a folder: worded as "folders or
        // playlists", nothing written.
        {
            // Written straight into OneLibrary's table: rekordbox's writer
            // refuses a second "D24" at one level.
            const std::string dbPath = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer));
            infrastructure::onelibrary::SqlCipherLibrary lib;
            infrastructure::onelibrary::SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            db.exec("INSERT INTO playlist (playlist_id, sequenceNo, name, image_id, attribute, playlist_id_parent) "
                    "VALUES (9241, 924, 'D24', NULL, 1, 0), (9242, 925, 'D24', NULL, 0, 0)");
        }
        SaveContext twoCtx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
        const SaveLoopResult two =
            runSaveLoop({std::make_shared<RenamePlaylistChange>(pioneerQ, libraryQ, "D24", "D24 New", all)}, twoCtx);
        if (!two.error.contains(QStringLiteral("OneLibrary has 2 folders or playlists named \"D24\""))) {
            std::cerr << "case 24: two at the old path, one a folder (got \"" << two.error.toStdString() << "\")\n";
            assert(false);
        }
        assert(playlistWhereabouts(pioneerQ, libraryQ, "D24 New").having.isEmpty() && "case 24: \"D24 New\" nowhere");
    }
    std::cout << "case 24 (a folder is worded as a folder) OK\n";
    // 25. A folder renamed (#405): rekordbox's and OneLibrary's folder and
    //     Engine's playlist holding the others take the new name, what they
    //     hold goes along, and a pairing's Engine path follows ("F25 2" is
    //     not inside "F25"). A library where the path is a playlist keeps it.
    {
        const std::string pdbPath = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        const std::string enginePath = pathToUtf8(library);
        uint32_t f25 = 0;
        uint32_t kid = 0;
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            f25 = rows.createPlaylist(0, "F25", true);
            kid = rows.createPlaylist(f25, "Kid", false);
            const uint32_t m25 = rows.createPlaylist(0, "M25", true);
            rows.createPlaylist(m25, "Kid", false);
            assert(rows.commit());
        }
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            w.createPlaylist("", "F25", true);
            w.createPlaylist("F25", "Kid", false);
            w.createPlaylist("", "M25", false);
        }
        infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"F25", "Kid"});
        infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"F25 2"});
        infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"M25", "Kid"});
        const std::int64_t engineF25 =
            infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{"F25"});
        const std::int64_t engineF252 =
            infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{"F25 2"});
        std::string error;
        assert(infrastructure::local::writePlaylistTracksChildren(
            stick,
            {{"rekordbox", static_cast<std::int64_t>(f25), static_cast<std::int64_t>(kid), engineF25, "F25"},
             {"rekordbox", 99001, 99002, engineF252, "F25 2"}},
            [](const std::string &) {}, &error));
        assert(playlistWhereabouts(pioneerQ, libraryQ, "F25/Kid").having == all);

        const auto result = save(std::make_shared<RenameFolderChange>(pioneerQ, libraryQ, std::vector<std::string>{"F25"},
                                                                      "G25", all));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty() && "case 25: applied");
        if (playlistWhereabouts(pioneerQ, libraryQ, "G25/Kid").having != all) {
            std::cerr << "case 25: the folder is renamed in every library, what it holds along\n";
            assert(false);
        }
        assert(playlistWhereabouts(pioneerQ, libraryQ, "F25").having.isEmpty() && "case 25: the old name is gone");
        assert(playlistWhereabouts(pioneerQ, libraryQ, "F25 2").having == QStringList{QStringLiteral("engine")});
        {
            const auto pairs = infrastructure::local::readPlaylistTracksChildren(stick, &error);
            assert(pairs && pairs->size() == 2);
            for (const auto &p : *pairs) {
                if (p.engineId == engineF25) {
                    assert(p.enginePath == "G25" && "case 25: the pairing's Engine path follows");
                } else {
                    assert(p.enginePath == "F25 2" && "case 25: a sibling that only starts the same stays");
                }
            }
        }

        // OneLibrary's "M25" is a playlist: it keeps its name, said.
        const auto mixed = save(std::make_shared<RenameFolderChange>(pioneerQ, libraryQ, std::vector<std::string>{"M25"},
                                                                     "N25", all));
        assert(mixed.appliedIds.size() == 1);
        assert(playlistWhereabouts(pioneerQ, libraryQ, "N25/Kid").having
               == (QStringList{QStringLiteral("rekordbox"), QStringLiteral("engine")}));
        assert(playlistWhereabouts(pioneerQ, libraryQ, "M25").having == QStringList{QStringLiteral("onelibrary")});
        if (!mixed.notes.join(QLatin1Char(' ')).contains(
                QStringLiteral("\"M25\" was not renamed in OneLibrary: there it is a playlist, not a folder"))) {
            std::cerr << "case 25: said (got \"" << mixed.notes.join(QLatin1Char(' ')).toStdString() << "\")\n";
            assert(false);
        }
    }
    std::cout << "case 25 (a folder renamed in every library, its pairing following) OK\n";

    // 26. A folder renamed (#405), review: its paired "F26 tracks" becomes
    //     "G26 tracks" in rekordbox and OneLibrary; what it holds keeps its
    //     order; a top-level Engine playlist titled "F26/x" is not in it, so
    //     its pairing keeps its path (by id, never by spelling, #324). A
    //     smart playlist Engine files under it refuses the rename in every
    //     library, all three files as they were (#331). Undo puts
    //     export.pdb, exportLibrary.db and the pairing file back.
    {
        const std::string pdbPath = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        const std::string enginePath = pathToUtf8(library);
        const fs::path oneLibraryDb = pioneer / "rekordbox" / "exportLibrary.db";
        const fs::path mdbFile = library / "Database2" / "m.db";
        const fs::path pairsPath = infrastructure::paths::stickPlaylistTracksChildren(stick);
        const auto bytesOf = [](const fs::path &f) {
            std::ifstream in(f, std::ios::binary);
            std::stringstream bytes;
            bytes << in.rdbuf();
            return bytes.str();
        };
        uint32_t f26 = 0;
        uint32_t pdbChild = 0;
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            f26 = rows.createPlaylist(0, "F26", true);
            pdbChild = rows.createPlaylist(f26, "F26 tracks", false);
            rows.createPlaylist(f26, "Zed", false);
            rows.createPlaylist(f26, "Alpha", false);
            assert(rows.commit());
        }
        std::int64_t olF26 = 0;
        std::int64_t olChild = 0;
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            w.createPlaylist("", "F26", true);
            w.createPlaylist("F26", "F26 tracks", false);
            w.createPlaylist("F26", "Zed", false);
            w.createPlaylist("F26", "Alpha", false);
            for (const auto &n : w.playlistTree()) {
                olF26 = n.parentId == 0 && n.name == "F26" ? n.id : olF26;
            }
            for (const auto &n : w.playlistTree()) {
                olChild = n.parentId == olF26 && n.name == "F26 tracks" ? n.id : olChild;
            }
        }
        assert(olF26 != 0 && olChild != 0);
        infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"F26", "Zed"});
        infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"F26", "Alpha"});
        infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"F26/x"});
        const std::int64_t engineF26 =
            infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{"F26"});
        const std::int64_t engineSlash =
            infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{"F26/x"});
        std::string error;
        assert(infrastructure::local::writePlaylistTracksChildren(
            stick,
            {{"rekordbox", static_cast<std::int64_t>(f26), static_cast<std::int64_t>(pdbChild), engineF26, "F26"},
             {"onelibrary", olF26, olChild, engineF26, "F26"},
             {"rekordbox", 99003, 99004, engineSlash, "F26/x"}},
            [](const std::string &) {}, &error));
        const auto pdbChildren = [&](const std::string &folder) {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            auto tree = rows.playlistTree();
            uint32_t id = 0;
            for (const auto &n : tree) {
                id = n.parentId == 0 && n.name == folder ? n.id : id;
            }
            std::sort(tree.begin(), tree.end(), [](const auto &a, const auto &b) { return a.sortOrder < b.sortOrder; });
            std::vector<std::string> names;
            for (const auto &n : tree) {
                if (id != 0 && n.parentId == id) {
                    names.push_back(n.name);
                }
            }
            return names;
        };
        const auto oneLibraryChildren = [&](const std::string &folder) {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            auto tree = w.playlistTree();
            std::int64_t id = 0;
            for (const auto &n : tree) {
                id = n.parentId == 0 && n.name == folder ? n.id : id;
            }
            std::sort(tree.begin(), tree.end(), [](const auto &a, const auto &b) { return a.sequenceNo < b.sequenceNo; });
            std::vector<std::string> names;
            for (const auto &n : tree) {
                if (id != 0 && n.parentId == id) {
                    names.push_back(n.name);
                }
            }
            return names;
        };
        const std::vector<std::string> before{"F26 tracks", "Zed", "Alpha"};
        assert(pdbChildren("F26") == before && oneLibraryChildren("F26") == before);

        // A smart playlist filed under "F26": nothing written anywhere.
        {
            const std::string pdbBytes = bytesOf(pdbPath);
            const std::string oneLibraryBytes = bytesOf(oneLibraryDb);
            const std::string pairsBytes = bytesOf(pairsPath);
            sqlite3 *db = nullptr;
            assert(sqlite3_open(pathToUtf8(mdbFile).c_str(), &db) == SQLITE_OK);
            assert(sqlite3_exec(db, "INSERT INTO Smartlist (listUuid, title, parentPlaylistPath, nextPlaylistPath, nextListUuid, rules) "
                                    "VALUES ('u-26', 'Smart', 'F26;', '', '', '');",
                                nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(db);
            const std::string mdbBytes = bytesOf(mdbFile);
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult refused = runSaveLoop(
                {std::make_shared<RenameFolderChange>(pioneerQ, libraryQ, std::vector<std::string>{"F26"}, "G26", all)},
                ctx);
            if (!refused.error.contains(QStringLiteral("\"F26\" is not renamed"))
                || !refused.error.contains(QStringLiteral("smart playlist"))) {
                std::cerr << "case 26: the smart playlist refuses, saying why (got \"" << refused.error.toStdString()
                          << "\")\n";
                assert(false);
            }
            assert(bytesOf(pdbPath) == pdbBytes && "case 26: export.pdb untouched by the refusal");
            assert(bytesOf(oneLibraryDb) == oneLibraryBytes && "case 26: exportLibrary.db untouched by the refusal");
            assert(bytesOf(mdbFile) == mdbBytes && "case 26: m.db untouched by the refusal");
            assert(bytesOf(pairsPath) == pairsBytes && "case 26: the pairing file untouched by the refusal");
            assert(sqlite3_open(pathToUtf8(mdbFile).c_str(), &db) == SQLITE_OK);
            assert(sqlite3_exec(db, "DELETE FROM Smartlist;", nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(db);
        }

        const std::string pdbBytes = bytesOf(pdbPath);
        const std::string oneLibraryBytes = bytesOf(oneLibraryDb);
        const std::string pairsBytes = bytesOf(pairsPath);
        const auto result =
            save(std::make_shared<RenameFolderChange>(pioneerQ, libraryQ, std::vector<std::string>{"F26"}, "G26", all));
        assert(result.appliedIds.size() == 1);
        const std::vector<std::string> after{"G26 tracks", "Zed", "Alpha"};
        if (pdbChildren("G26") != after || oneLibraryChildren("G26") != after) {
            std::cerr << "case 26: the paired child takes the new name, the others keep their order\n";
            for (const auto &n : pdbChildren("G26")) {
                std::cerr << "    rekordbox has \"" << n << "\"\n";
            }
            for (const auto &n : oneLibraryChildren("G26")) {
                std::cerr << "    OneLibrary has \"" << n << "\"\n";
            }
            assert(false);
        }
        assert(playlistWhereabouts(pioneerQ, libraryQ, "G26/Zed").having == all);
        assert(playlistWhereabouts(pioneerQ, libraryQ, "F26/Zed").having.isEmpty());
        {
            const auto pairs = infrastructure::local::readPlaylistTracksChildren(stick, &error);
            assert(pairs && pairs->size() == 3);
            for (const auto &p : *pairs) {
                if (p.engineId == engineSlash) {
                    assert(p.enginePath == "F26/x" && "case 26: a top-level \"F26/x\" is not in \"F26\"");
                } else {
                    assert(p.enginePath == "G26" && "case 26: the folder's pairings follow it");
                }
            }
        }
        {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, libraryQ);
            const SaveLoopResult undone = runSaveLoop({std::make_shared<RestoreBackupsChange>(result.backups)}, ctx);
            assert(undone.error.isEmpty() && undone.appliedIds.size() == 1);
        }
        assert(bytesOf(pdbPath) == pdbBytes && "case 26: Undo puts export.pdb back byte for byte");
        assert(bytesOf(oneLibraryDb) == oneLibraryBytes && "case 26: Undo puts exportLibrary.db back byte for byte");
        assert(bytesOf(pairsPath) == pairsBytes && "case 26: Undo puts the pairing file back");
        assert(pdbChildren("F26") == before && oneLibraryChildren("F26") == before);
        // Engine too: its "F26" holds its playlists again, "G26" is gone.
        if (playlistWhereabouts(pioneerQ, libraryQ, "F26/Zed").having != all
            || playlistWhereabouts(pioneerQ, libraryQ, "F26/Alpha").having != all
            || !playlistWhereabouts(pioneerQ, libraryQ, "G26/Zed").having.isEmpty()
            || !playlistWhereabouts(pioneerQ, libraryQ, "G26").having.isEmpty()) {
            std::cerr << "case 26: Undo puts the folder back under its old name in every library, Engine too\n";
            assert(false);
        }
        assert(infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{"F26"}) == engineF26
               && "case 26: Engine's own row, not a new one");

        // The folder holds a playlist of the child's new name already: the
        // child keeps its name, said; the folder is renamed.
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            uint32_t f = 0;
            for (const auto &n : rows.playlistTree()) {
                f = n.parentId == 0 && n.name == "F26" ? n.id : f;
            }
            rows.createPlaylist(f, "H26 tracks", false);
            assert(rows.commit());
        }
        const auto kept =
            save(std::make_shared<RenameFolderChange>(pioneerQ, libraryQ, std::vector<std::string>{"F26"}, "H26", all));
        assert(kept.appliedIds.size() == 1);
        const std::vector<std::string> pdbKept{"F26 tracks", "Zed", "Alpha", "H26 tracks"};
        const std::vector<std::string> oneLibraryRenamed{"H26 tracks", "Zed", "Alpha"};
        if (pdbChildren("H26") != pdbKept || oneLibraryChildren("H26") != oneLibraryRenamed) {
            std::cerr << "case 26: rekordbox's child keeps its name beside the taken one, OneLibrary's is renamed\n";
            assert(false);
        }
        if (!kept.notes.join(QLatin1Char(' ')).contains(
                QStringLiteral("In rekordbox \"F26 tracks\" keeps its name inside the renamed folder: the folder "
                               "holds a playlist \"H26 tracks\" already."))) {
            std::cerr << "case 26: said (got \"" << kept.notes.join(QLatin1Char(' ')).toStdString() << "\")\n";
            assert(false);
        }
    }
    std::cout << "case 26 (a folder rename takes its paired child along, refuses whole, and goes back on Undo) OK\n";

    // 27. An add to a playlist that is a folder on the Pioneer side, of a
    //     track OneLibrary has no row for: OneLibrary is left as it is, and
    //     the track goes in everywhere else.
    {
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
            rows.createPlaylist(rows.createPlaylist(0, "F27", true), "Inner", false);
            assert(rows.commit());
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            w.createPlaylist("", "F27", true);
            w.createPlaylist("F27", "Inner", false);
            w.removeTrackByPath(file(A04));
            auto db = djinterop::engine::load_database(pathToUtf8(library));
            db.create_root_playlist("F27").create_sub_playlist("Inner");
        }
        const auto result = save(std::make_shared<AddToPlaylistChange>(pioneerQ, libraryQ, "F27", file(A04),
                                                                       QStringLiteral("Tone A04"), all));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
        assert(result.notes.filter(QStringLiteral("there it is a folder")).isEmpty() && "the folder is not why");
        assert(engineMembers(library, "F27") == std::vector<std::int64_t>{engineId[A04.relative]} && "Engine takes it");
        infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
        uint32_t child = 0;
        for (const auto &n : rows.playlistTree()) {
            child = n.name == "F27 tracks" ? n.id : child;
        }
        assert(child != 0 && rows.playlistTrackIds(child) == std::vector<uint32_t>{A04.pdbId} && "rekordbox takes it");
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
        assert(w.playlistCountAtPath("F27/F27 tracks") == 0 && "nothing made in OneLibrary");
        const auto again = save(std::make_shared<AddToPlaylistChange>(pioneerQ, libraryQ, "F27", file(A04),
                                                                      QStringLiteral("Tone A04"), all));
        assert(again.skippedIds.size() == 1 && again.leftAloneIds.isEmpty() && again.notes.isEmpty()
               && "added again, it is found where it can be");
    }
    std::cout << "case 27 (an add of a track OneLibrary has no row for, where the playlist is a folder) OK\n";

    fs::remove_all(stick);
    std::cout << "playlist_edit_changes_test: all cases passed\n";
    return 0;
}
