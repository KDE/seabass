// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// EngineMembershipChange through the save loop, on a copy of the
// anonymized fixture with both catalogs, the counter levelled first.
// "Playlist 004" holds 30 tracks.
//
// 1. One save: AddEngineTrackChange for a planted WAV, then one membership
//    change for "Playlist 004" that takes its 6th member out and adds, in
//    this order: the new row after the 10th member (found by its file,
//    made by the change before it in the same save), a track first (no
//    anchor), one whose anchor's file has no Engine row (appended), one
//    whose anchor has a row that is not in the playlist (appended), and
//    the 1st member again (already there, left where it is). The list is
//    exactly the order worked out by hand, one chain; no other playlist
//    changed.
// 2. Undo: m.db byte for byte.
// 3. Refused, nothing written: a path two playlists spell, a playlist
//    Engine does not have, an added file with no Engine row, and an added
//    file with two rows (the second in another spelling, since Track.path
//    is UNIQUE here).

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <iostream>
#include <memory>
#include <set>

#include <djinterop/djinterop.hpp>
#include <sqlite3.h>

#include "domain/track.hpp"
#include "gui/edit/changes/add_engine_track_change.hpp"
#include "gui/edit/changes/engine_membership_change.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "engine_change_fixture.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

class RateProbe : public application::TrackMetadataProbe
{
public:
    std::optional<application::FileMetadata> read(const std::string &) override
    {
        application::FileMetadata m;
        m.sampleRate = 44100;
        return m;
    }
};

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: engine_membership_change_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    testing::sandboxSeabassHome(testing::scratchRoot() / "engine_membership_home");
    const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "engine_membership_stick");
    testing::levelImportCounter(stick);
    const std::string library = stick.engineUtf8();

    const std::vector<std::int64_t> before = testing::rootPlaylistTracks(stick.db, "Playlist 004");
    assert(before.size() == 30);
    const std::set<std::int64_t> members(before.begin(), before.end());
    std::map<std::int64_t, domain::Track> rows;
    std::map<std::string, int> filesSeen;
    for (const auto &t : infrastructure::engine::LibdjinteropEngineReader(library).readAll()) {
        rows[std::stoll(t.sourceId)] = t;
        ++filesSeen[t.filePath];
    }
    // Three tracks outside the playlist, each the one row of its file.
    std::vector<std::int64_t> outsiders;
    for (const auto &[id, t] : rows) {
        if (!members.count(id) && !t.filePath.empty() && filesSeen[t.filePath] == 1 && outsiders.size() < 3) {
            outsiders.push_back(id);
        }
    }
    assert(outsiders.size() == 3);
    const auto fileOf = [&](std::int64_t id) { return rows.at(id).filePath; };
    const std::int64_t taken = before.at(5);
    const std::int64_t anchor = before.at(9);
    assert(filesSeen[fileOf(taken)] == 1 && filesSeen[fileOf(anchor)] == 1 && filesSeen[fileOf(before.at(0))] == 1);

    const std::string originalBytes = testing::fileBytes(pathFromUtf8(stick.db));
    const testing::DatabaseDump original = testing::dumpDatabase(stick.db);
    std::map<std::string, std::vector<std::int64_t>> otherLists;
    for (const char *list : {"Playlist 000", "Playlist 002", "Playlist 019"}) {
        otherLists[list] = testing::rootPlaylistTracks(stick.db, list);
    }

    // 1. The new track and the playlist in one save.
    const fs::path wav = stick.root / "Music" / "New Member.wav";
    testing::writeSilentWav(wav, 44100, 2);
    domain::Track newTrack;
    newTrack.format = "rekordbox";
    newTrack.title = "New Member";
    newTrack.filePath = pathToUtf8(wav);
    auto add = std::make_shared<AddEngineTrackChange>(stick.enginePath(), newTrack, std::make_shared<RateProbe>(), 3);
    // A track with a row that is not in the playlist and that this save
    // does not add: the fourth add's anchor.
    std::int64_t notMember = 0;
    for (const auto &[id, t] : rows) {
        if (!members.count(id) && id != outsiders[0] && id != outsiders[1] && id != outsiders[2] && !t.filePath.empty()
            && filesSeen[t.filePath] == 1) {
            notMember = id;
            break;
        }
    }
    assert(notMember != 0);
    const std::vector<EngineMembershipChange::Add> adds{
        {newTrack.filePath, fileOf(anchor), "New Member"},
        {fileOf(outsiders[0]), std::nullopt, "first"},
        {fileOf(outsiders[1]), pathToUtf8(stick.root / "Music" / "never exported.wav"), "anchor without a row"},
        {fileOf(outsiders[2]), fileOf(notMember), "anchor not a member"},
        {fileOf(before.at(0)), std::nullopt, "already a member"},
    };
    auto membership = std::make_shared<EngineMembershipChange>(
        stick.enginePath(), "Playlist 004", adds,
        std::vector<EngineMembershipChange::Remove>{{std::to_string(taken), fileOf(taken), "taken out"}}, 3);
    assert(membership->id() == QStringLiteral("rekordbox-export-sync:engine-membership:Playlist 004"));
    assert(membership->owner() == QStringLiteral("rekordbox-export-sync"));
    assert(membership->unit() == QStringLiteral("playlists") && membership->verb() == QStringLiteral("updated"));
    assert(membership->description()
           == QStringLiteral("Update the playlist \"Playlist 004\" in Engine (5 tracks to add, 1 track to take out)"));

    const SaveLoopResult saved = testing::saveChanges({add, membership}, stick.pioneerPath(), stick.enginePath());
    if (!saved.error.isEmpty()) {
        std::cerr << "save: " << saved.error.toStdString() << "\n";
    }
    assert(saved.error.isEmpty() && saved.warning.isEmpty() && saved.skippedIds.isEmpty());
    assert((saved.appliedIds == QStringList{add->id(), membership->id()}));
    assert(add->createdId() == 1575);
    assert(membership->entriesAdded() == 4 && membership->entriesRemoved() == 1 && membership->entriesAlreadyDone() == 1);

    // By hand: the 6th out; 1575 after the 10th (index 8 once the 6th is
    // gone); outsiders[0] first; outsiders[1] and outsiders[2] last, in
    // that order; the 1st member still right after outsiders[0].
    std::vector<std::int64_t> expected;
    expected.push_back(outsiders[0]);
    for (size_t i = 0; i < before.size(); ++i) {
        if (i == 5) {
            continue;
        }
        expected.push_back(before[i]);
        if (i == 9) {
            expected.push_back(1575);
        }
    }
    expected.push_back(outsiders[1]);
    expected.push_back(outsiders[2]);
    const auto after = testing::rootPlaylistTracks(stick.db, "Playlist 004");
    assert(after.size() == 33 && "30, one out, four in");
    assert(after == expected && "exactly the order worked out by hand");
    assert(after.at(0) == outsiders[0] && after.at(1) == before.at(0) && after.at(9) == before.at(9) && after.at(10) == 1575);
    for (const auto &[list, order] : otherLists) {
        assert(testing::rootPlaylistTracks(stick.db, list) == order && "other playlists unchanged");
    }
    {
        const auto diffs = testing::differences(original, testing::dumpDatabase(stick.db));
        std::set<std::string> tables;
        for (const auto &d : diffs) {
            tables.insert(d.table);
        }
        if (tables != std::set<std::string>{"PerformanceData", "PlaylistEntity", "Track", "sqlite_sequence"}) {
            testing::printDifferences(diffs);
            assert(false && "only the new row and Playlist 004's entries changed");
        }
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM PlaylistEntity;")
               == testing::sqlScalar(stick.db, "SELECT count(*) FROM PlaylistEntity WHERE listId <> 249;") + 33);
    }
    std::cout << "case 1 (a new row and four tracks in, one out, anchors honoured, missing anchors appended, a member "
                 "left where it is) OK\n";

    // 2. Undo.
    {
        const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
        assert(undone.error.isEmpty() && undone.appliedIds.size() == 1);
        assert(testing::fileBytes(pathFromUtf8(stick.db)) == originalBytes && "Undo puts m.db back byte for byte");
        assert(testing::rootPlaylistTracks(stick.db, "Playlist 004") == before);
        std::cout << "case 2 (Undo: m.db byte for byte) OK\n";
    }

    // 3. Refusals.
    {
        const auto refusedWith = [&](const std::string &playlist, std::vector<EngineMembershipChange::Add> a,
                                     const QString &expect) {
            const std::string bytes = testing::fileBytes(pathFromUtf8(stick.db));
            auto change = std::make_shared<EngineMembershipChange>(stick.enginePath(), playlist, std::move(a),
                                                                   std::vector<EngineMembershipChange::Remove>{}, 1);
            const SaveLoopResult r = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
            if (r.failedId != change->id() || !r.error.contains(expect)) {
                std::cerr << playlist << ": \"" << r.error.toStdString() << "\"\n";
            }
            assert(r.failedId == change->id() && r.error.contains(expect));
            assert(testing::fileBytes(pathFromUtf8(stick.db)) == bytes && "nothing written");
        };
        const EngineMembershipChange::Add one{fileOf(outsiders[0]), std::nullopt, "one"};
        (void)infrastructure::engine::createEnginePlaylist(library, std::vector<std::string>{"Twice", "Child"});
        {
            auto db = djinterop::engine::load_database(library);
            db.create_root_playlist("Twice/Child");
        }
        refusedWith("Twice/Child", {one}, QStringLiteral("Engine has 2 playlists named \"Twice/Child\""));
        refusedWith("Playlist 404", {one}, QStringLiteral("Engine has no playlist \"Playlist 404\""));
        refusedWith("Playlist 004", {{newTrack.filePath, std::nullopt, "never added"}},
                    QStringLiteral("Engine has no row for ") + QString::fromStdString(newTrack.filePath));
        // Two rows for one file: this schema's Track has UNIQUE(path), so
        // the second is stored in another spelling ("./" before the path),
        // which the change finds for the file as the reader lists it
        // (#152). (Sync's planner stages nothing for such a library,
        // DuplicateEngineRows; this is the change's own refusal behind it.)
        {
            const std::int64_t twin = [&] {
                auto db = djinterop::engine::load_database(library);
                djinterop::track_snapshot s;
                s.relative_path = "../Contents/Placeholder/twin.mp3";
                return db.create_track(s).id();
            }();
            sqlite3 *db = nullptr;
            const int opened = sqlite3_open_v2(stick.db.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
            sqlite3_stmt *stmt = nullptr;
            const int prepared =
                opened == SQLITE_OK
                    ? sqlite3_prepare_v2(db,
                                         "UPDATE Track SET path = (SELECT './' || path FROM Track WHERE id = ?1) "
                                         "WHERE id = ?2",
                                         -1, &stmt, nullptr)
                    : opened;
            int stepped = prepared;
            if (prepared == SQLITE_OK) {
                sqlite3_bind_int64(stmt, 1, outsiders[0]);
                sqlite3_bind_int64(stmt, 2, twin);
                stepped = sqlite3_step(stmt);
            }
            sqlite3_finalize(stmt);
            const int changed = stepped == SQLITE_DONE ? sqlite3_changes(db) : 0;
            sqlite3_close(db);
            assert(changed == 1 && "the second row names the file in another spelling");
            (void)changed;
            refusedWith("Playlist 004", {one},
                        QStringLiteral("Engine has 2 rows for ") + QString::fromStdString(fileOf(outsiders[0])));
        }
        std::cout << "case 3 (an ambiguous path, a missing playlist, a file with no row, a file with two rows: "
                     "refused, nothing written) OK\n";
    }

    // (case 3 left outsiders[0] with a second row; the rest use others.)
    // 4. By id (#324): a root playlist titled "Mb/Pl" and the folder Mb
    //    holding "Pl" spell one path. Without titles the change refuses;
    //    with them it writes only the one meant. Two playlists of one
    //    title in different folders are told apart the same way.
    {
        {
            auto db = djinterop::engine::load_database(library);
            db.create_root_playlist("Mb/Pl");
            db.create_root_playlist("Mb").create_sub_playlist("Pl");
            db.create_root_playlist("MbA").create_sub_playlist("Same");
            db.create_root_playlist("MbB").create_sub_playlist("Same");
        }
        using Titles = std::vector<std::string>;
        const auto idOf = [&](const Titles &t) { return infrastructure::engine::resolveEnginePlaylistId(library, t); };
        const auto listed = [&](const Titles &t) {
            return infrastructure::engine::engineTrackIdsInPlaylistById(library, idOf(t));
        };
        const auto run = [&](const std::string &path, const Titles &titles, std::int64_t trackId) {
            auto change = std::make_shared<EngineMembershipChange>(
                stick.enginePath(), path,
                std::vector<EngineMembershipChange::Add>{{fileOf(trackId), std::nullopt, "t"}},
                std::vector<EngineMembershipChange::Remove>{}, 1, titles);
            return testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
        };
        const auto twins = run("Mb/Pl", {}, outsiders[1]);
        assert(twins.error.contains(QStringLiteral("Engine has 2 playlists named \"Mb/Pl\"")));
        assert(listed({"Mb/Pl"}).empty() && listed({"Mb", "Pl"}).empty());
        assert(run("Mb/Pl", {"Mb/Pl"}, outsiders[1]).error.isEmpty());
        assert((listed({"Mb/Pl"}) == std::vector<std::int64_t>{outsiders[1]}) && listed({"Mb", "Pl"}).empty());
        // The titles of the folder chain spell the same path: the nested one.
        assert(run("Mb/Pl", {"Mb", "Pl"}, outsiders[2]).error.isEmpty());
        assert((listed({"Mb", "Pl"}) == std::vector<std::int64_t>{outsiders[2]}));
        assert((listed({"Mb/Pl"}) == std::vector<std::int64_t>{outsiders[1]}) && "the flat one is untouched");
        // Titles that name nothing in Engine (here one title "Mg/Pl" where
        // Engine has only the chain Mg > Pl) are not read as the path's
        // other spelling: refused, nothing written.
        {
            {
                auto db = djinterop::engine::load_database(library);
                db.create_root_playlist("Mg").create_sub_playlist("Pl");
            }
            const std::string bytes = testing::fileBytes(pathFromUtf8(stick.db));
            const auto r = run("Mg/Pl", {"Mg/Pl"}, outsiders[2]);
            assert(r.error.contains(QStringLiteral("no single playlist with the titles")));
            assert(testing::fileBytes(pathFromUtf8(stick.db)) == bytes && "nothing written");
        }
        assert(run("MbB/Same", {"MbB", "Same"}, notMember).error.isEmpty());
        assert((listed({"MbB", "Same"}) == std::vector<std::int64_t>{notMember}) && listed({"MbA", "Same"}).empty());
        std::cout << "case 4 (by id: a title holding a slash, same-named playlists in two folders) OK\n";
    }

    // The removes kept for an add left out (#488 round 4 review): a reorder
    // of 2,000 entries with nothing left out asks no file key at all, and
    // with one left out once a remove and once for that add; the one
    // remove of its entry, by item key or by file, is kept, and its add
    // marked moved.
    {
        using Change = gui::EngineMembershipChange;
        constexpr std::size_t n = 2000;
        std::vector<Change::Add> adds;
        std::vector<Change::Remove> removes;
        for (std::size_t i = 0; i < n; ++i) {
            const std::string file = "/stick/Contents/Track " + std::to_string(i) + ".mp3";
            adds.push_back({file, std::nullopt, "t", {}, "member:1:" + std::to_string(i)});
            removes.push_back({std::to_string(i), file, "t", "member:1:" + std::to_string(i)});
        }
        removes[7].itemKey.clear();  // found by its file alone
        std::size_t asked = 0;
        const auto keyOf = [&asked](const std::string &path) {
            ++asked;
            return path;
        };
        std::vector<bool> moved;
        auto kept = Change::removesOfLeftOutAdds(adds, std::vector<bool>(n, false), removes, moved, keyOf);
        std::cout << "file keys asked, nothing left out: " << asked << "\n";
        if (asked != 0 || std::count(kept.begin(), kept.end(), true) != 0 || std::count(moved.begin(), moved.end(), true) != 0) {
            std::cerr << "FAIL: a reorder with nothing left out asks " << asked << " file keys and keeps nothing\n";
            return 1;
        }
        for (const std::size_t out : {std::size_t{3}, std::size_t{7}}) {
            std::vector<bool> leftOut(n, false);
            leftOut[out] = true;
            asked = 0;
            kept = Change::removesOfLeftOutAdds(adds, leftOut, removes, moved, keyOf);
            std::cout << "file keys asked, one left out: " << asked << "\n";
            if (asked > n + 1 || std::count(kept.begin(), kept.end(), true) != 1 || !kept[out] || !moved[out]
                || std::count(moved.begin(), moved.end(), true) != 1) {
                std::cerr << "FAIL: one left out: its remove alone is kept, with " << asked << " file keys asked\n";
                return 1;
            }
        }
        std::cout << "case removes kept for an add left out OK\n";
    }

    std::cout << "engine_membership_change_test: all cases passed\n";
    return 0;
}
