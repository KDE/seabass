// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// EngineTagTreeChange (#369) through the save loop, on a copy of the
// anonymized fixture with both catalogs, its import counter levelled first.
//
// 1. A save makes the tree and puts tracks in; the marks and the note that
//    tags are being changed are on the stick. Neither Sync's planner nor the
//    reader every page lists playlists by sees any of it.
// 2. The same again: a skip.
// 2b. An edit by a path that leads into the tree is refused.
// 3. Undo: m.db as it was, no marks, no note.
// 4. Marks that do not read stop the save before anything is written.

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "domain/recorded_my_tags.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/changes/engine_playlist_changes.hpp"
#include "gui/edit/changes/engine_tag_tree_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_tag_tree.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "infrastructure/local/recorded_my_tags.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;
namespace engine = seabass::infrastructure::engine;

namespace
{

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        std::exit(1);
    }
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: engine_tag_tree_change_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "engine_tag_tree_change");
    testing::levelImportCounter(stick);
    const domain::MyTagName house{"Genre", "House"};
    const auto tracks = engine::LibdjinteropEngineReader(stick.engineUtf8()).readTracks();
    // Two files Engine has one row of each.
    std::vector<domain::Track> two;
    for (const auto &track : tracks) {
        if (two.size() < 2 && !track.filePath.empty()
            && engine::engineTrackIdsForFile(stick.engineUtf8(), stick.engineUtf8(), track.filePath).size() == 1) {
            two.push_back(track);
        }
    }
    require(two.size() == 2, "the fixture has two tracks to tag");
    const auto make = [&] {
        EngineTagTreeChange::Edits edits;
        edits.tree.categories = {"Genre"};
        edits.tree.tags = {house};
        edits.add = {{house, two[0].filePath, two[0].title}, {house, two[1].filePath, two[1].title}};
        edits.placeOf = {{two[0].filePath, 2}, {two[1].filePath, 1}};
        return std::make_shared<EngineTagTreeChange>(stick.enginePath(), edits, 1);
    };
    const fs::path marks = infrastructure::paths::stickEngineMyTags(stick.root);
    const fs::path companion = infrastructure::paths::stickRekordboxBaselineMore(stick.root);
    const auto listed = [&] { return playlistPathsIn("engine", stick.engineUtf8()).nodes.size(); };
    const auto planned = [&] {
        return infrastructure::local::readEngineUpdateStickFacts(pathToUtf8(stick.pioneer), stick.engineUtf8())
            .enginePlaylists.size();
    };
    const auto before = testing::dumpDatabase(stick.db);
    const std::size_t listedBefore = listed();
    const std::size_t plannedBefore = planned();
    require(!fs::exists(marks) && !fs::exists(companion), "nothing of ours on the stick yet");

    const auto saved = testing::saveChanges({make()}, stick.pioneerPath(), stick.enginePath());
    require(saved.error.isEmpty(), "1: " + saved.error.toStdString());
    const auto lists = engine::engineTagLists(stick.engineUtf8(), stick.engineUtf8()).lists;
    require(lists.size() == 3, "1: the tree is there and marked");
    const std::vector<std::int64_t> members = {std::stoll(two[1].sourceId), std::stoll(two[0].sourceId)};
    require(engine::engineTrackIdsInPlaylistById(stick.engineUtf8(), lists.back().id) == members,
            "1: with its tracks in rekordbox's order");
    require(infrastructure::local::recordedMyTags(stick.root).interrupted, "1: noted as being changed until a Sync records it");
    require(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist;") == static_cast<std::int64_t>(listedBefore) + 3
                && listed() == listedBefore && planned() == plannedBefore,
            "1: in no listing and no plan");

    const auto again = testing::saveChanges({make()}, stick.pioneerPath(), stick.enginePath());
    require(again.error.isEmpty() && again.skippedIds.contains(EngineTagTreeChange::idFor()), "2: there already");

    // Browse and Sync find Engine's playlists by a path: never one of these.
    const auto withTree = testing::dumpDatabase(stick.db);
    const auto refusedAt = [&](std::shared_ptr<PendingChange> change, const std::string &what) {
        const auto result = testing::saveChanges({std::move(change)}, stick.pioneerPath(), stick.enginePath());
        require(result.error.contains(QStringLiteral("keeps rekordbox's My Tags")), "2b: " + what + ": " + result.error.toStdString());
        require(testing::differences(withTree, testing::dumpDatabase(stick.db)).empty(), "2b: nothing written: " + what);
    };
    const QStringList engineOnly{QStringLiteral("engine")};
    // With its titles, as an import of folders stages it.
    const auto party = std::make_shared<CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), "My Tags/Party", engineOnly);
    party->makeFoldersFrom({"My Tags", "Party"});
    refusedAt(party, "a playlist made in the My Tags folder");
    // Sync leaves it alone and says so: the rest of its save stands.
    for (const auto &titles : {std::vector<std::string>{"My Tags"}, std::vector<std::string>{"My Tags", "Party"}}) {
        const std::string path = titles.size() == 1 ? "My Tags" : "My Tags/Party";
        const auto change = std::make_shared<CreateEnginePlaylistChange>(stick.enginePath(), path, 1, titles);
        const auto result = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
        require(result.error.isEmpty() && result.leftAloneIds.contains(change->id()), "2b: Sync's is left alone: " + path);
        require(testing::differences(withTree, testing::dumpDatabase(stick.db)).empty(), "2b: nothing written: " + path);
    }

    const auto undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
    require(undone.error.isEmpty(), "3: " + undone.error.toStdString());
    const auto differ = testing::differences(before, testing::dumpDatabase(stick.db));
    testing::printDifferences(differ);
    require(differ.empty(), "3: Engine as it was");
    require(!fs::exists(marks) && !fs::exists(companion), "3: no marks and no note");

    fs::create_directories(marks.parent_path());
    std::ofstream(marks, std::ios::binary) << "not ours\n";
    const auto refused = testing::saveChanges({make()}, stick.pioneerPath(), stick.enginePath());
    require(refused.error.contains(QStringLiteral("could not be read")), "4: said: " + refused.error.toStdString());
    require(testing::differences(before, testing::dumpDatabase(stick.db)).empty() && !fs::exists(companion)
                && testing::fileBytes(marks) == "not ours\n",
            "4: nothing written");

    std::cout << "engine_tag_tree_change_test: all passed\n";
    return 0;
}
