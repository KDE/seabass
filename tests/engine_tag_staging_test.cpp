// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// rekordbox's My Tags through Sync after Rekordbox Export (#369): planned,
// staged, saved and recorded, then planned again, on a copy of the anonymized
// fixture with two of its tracks tagged as read.
//
// 1. A first Sync makes the playlist and records what both sides have; the
//    note that tags are being changed is gone, and there is nothing to plan.
// 2. A track taken out on the player is listed and kept, and a record made
//    then does not take it for agreed.
// 3. Marks that do not read: said, nothing planned.
// 4. Two tags that swap names: each playlist keeps its tracks under its new
//    name, and later Syncs find nothing to do.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "application/use_cases/plan_engine_tags.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "domain/engine_tag_planning.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/my_tags.hpp"
#include "domain/recorded_my_tags.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "domain/track.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/changes/engine_tag_tree_change.hpp"
#include "gui/edit/changes/record_rekordbox_baseline_change.hpp"
#include "gui/edit/engine_tag_staging.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "infrastructure/engine/engine_tag_tree.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "infrastructure/local/recorded_my_tags.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "rekordbox_baseline_fixture.hpp"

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

const domain::MyTagName House{"Genre", "House"};

struct Planned
{
    std::vector<domain::Track> rekordbox;
    std::vector<domain::PlaylistInfo> playlists;
    std::optional<domain::RekordboxBaseline> baseline;
    std::uint64_t sequence = 0;
    std::shared_ptr<const domain::TagPlanInput> tags;
    domain::EngineUpdateProposal proposal;
};

// As the page does, with House on the tracks at `tagged` (from the stick's
// root) as if exportExt.pdb had it; nullopt: on every track.
// `second`: on these the other tag, Techno. `swapped`: the two have each
// other's name.
Planned planWith(const testing::EngineChangeStick &stick, const std::optional<std::set<std::string>> &tagged,
                 const std::set<std::string> &second = {}, bool swapped = false)
{
    auto facts = infrastructure::local::readEngineUpdateStickFacts(pathToUtf8(stick.pioneer), stick.engineUtf8());
    facts.tags.readOneLibrary = nullptr;  // the fixture's has no tags
    auto vocabulary = std::make_shared<domain::MyTagVocabulary>();
    vocabulary->categories = {{1, "Genre"}};
    vocabulary->tags = {{10, 1, "Genre", swapped ? "Techno" : "House"}, {11, 1, "Genre", swapped ? "House" : "Techno"}};
    Planned out;
    out.rekordbox = infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll();
    for (auto &track : out.rekordbox) {
        track.myTags = {domain::MyTags::State::Read, {}, vocabulary};
        if (!tagged || tagged->contains(application::stickRelativePathOf(track.filePath, facts.stickRoot))) {
            track.myTags.tags = {vocabulary->tags.front()};
        }
        if (second.contains(application::stickRelativePathOf(track.filePath, facts.stickRoot))) {
            track.myTags.tags.push_back(vocabulary->tags.back());
        }
    }
    auto engineTracks = engine::LibdjinteropEngineReader(stick.engineUtf8()).readTracks();
    application::foldEngineUpdateTracksChildren(out.rekordbox, facts);
    application::settleEngineUpdateTrackKeys(out.rekordbox, engineTracks, facts);
    application::settleEngineUpdateTwinRows(out.rekordbox, engineTracks, facts);
    out.playlists = facts.rekordboxPlaylists;
    out.baseline = facts.baseline;
    out.sequence = facts.currentSequence;
    const auto input = application::buildEngineUpdateInput(out.rekordbox, std::move(engineTracks), std::move(facts));
    out.tags = input.tags;
    out.proposal = domain::EngineUpdatePlanner::plan(input);
    return out;
}

// The tags' part of what the page stages, and the record.
SaveLoopResult sync(const testing::EngineChangeStick &stick, const Planned &planned)
{
    std::vector<std::shared_ptr<PendingChange>> changes;
    std::vector<const domain::TagEdit *> ticked;
    for (const auto &edit : planned.proposal.tags) {
        ticked.push_back(&edit);
    }
    if (auto edits = engineTagEdits(*planned.tags, ticked, {}, false)) {
        changes.push_back(std::make_shared<EngineTagTreeChange>(stick.enginePath(), std::move(*edits), 1));
    }
    const std::string root = testing::stickRootOf(stick);
    auto next = domain::nextBaseline(
        planned.baseline ? &*planned.baseline : nullptr, planned.rekordbox, planned.playlists, planned.sequence, {}, {}, {},
        [root](const std::string &file) { return baselineStickRelativePath(root, file); }, baselinePathKey);
    changes.push_back(std::shared_ptr<PendingChange>(recordingEngineTags(
        std::make_unique<RecordRekordboxBaselineChange>(root, std::move(next), RecordRekordboxBaselineChange::AppliedBy{}),
        planned.tags, std::set<std::string>{}, stick.enginePath())));
    return testing::saveChanges(changes, stick.pioneerPath(), stick.enginePath());
}

std::vector<domain::EngineOwnItem> ownTags(const domain::EngineUpdateProposal &proposal)
{
    std::vector<domain::EngineOwnItem> out;
    for (const auto &own : proposal.engineOwnKept) {
        if (own.playlistPath == domain::tagShown(House)) {
            out.push_back(own);
        }
    }
    return out;
}

// 4.
void swappedNames(const fs::path &fixture, const std::set<std::string> &two)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "engine_tag_staging_swap");
    testing::levelImportCounter(stick);
    const std::set<std::string> one{*two.begin()};
    const domain::MyTagName techno{"Genre", "Techno"};
    const auto tracksIn = [&](const domain::MyTagName &tag) {
        const auto lists = engine::engineTagLists(stick.engineUtf8(), stick.engineUtf8()).lists;
        const auto members = engine::engineTagMembers(lists, stick.engineUtf8());
        for (const auto &list : lists) {
            if (list.role == domain::EngineTagList::Role::Tag && list.tag == tag) {
                return members.at(list.id).size();
            }
        }
        return std::size_t{0};
    };
    const auto first = sync(stick, planWith(stick, two, one));
    require(first.error.isEmpty() && first.warning.isEmpty(), "4: " + first.error.toStdString() + first.warning.toStdString());
    require(tracksIn(House) == 2 && tracksIn(techno) == 1, "4: House with both, Techno with one");

    for (int round = 0; round < 3; ++round) {
        const Planned planned = planWith(stick, two, one, true);
        require(planned.proposal.tags.size() == (round == 0 ? 2u : 0u),
                "4: " + std::to_string(planned.proposal.tags.size()) + " rows in round " + std::to_string(round));
        for (const auto &own : planned.proposal.engineOwnKept) {
            require(own.playlistPath.rfind("My Tags/", 0) != 0, "4: nothing is taken for the player's: " + own.playlistPath);
        }
        const auto saved = sync(stick, planned);
        require(saved.error.isEmpty() && saved.warning.isEmpty(),
                "4: " + saved.error.toStdString() + saved.warning.toStdString());
        require(tracksIn(techno) == 2 && tracksIn(House) == 1, "4: each under its new name");
    }
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: engine_tag_staging_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "engine_tag_staging");
    testing::levelImportCounter(stick);

    // Two files Engine has a row of.
    std::set<std::string> two;
    const Planned everything = planWith(stick, std::nullopt);
    require(everything.tags != nullptr, "the tags are planned");
    for (const auto &file : everything.tags->files) {
        if (two.size() < 2 && file.engineId != 0) {
            two.insert(file.path);
        }
    }
    require(two.size() == 2, "the fixture has two tracks to tag");

    const Planned first = planWith(stick, two);
    require(first.proposal.tags.size() == 1 && first.proposal.tags[0].tag == House && first.proposal.tags[0].make
                && first.proposal.tags[0].add.size() == 2 && ownTags(first.proposal).empty(),
            "1: one row, House with both");
    const auto once = sync(stick, first);
    require(once.error.isEmpty() && once.warning.isEmpty(),
            "1: saved: " + once.error.toStdString() + once.warning.toStdString());
    // Undone, Engine and the record go back together: the same again.
    const auto undone = testing::undoSave(once, stick.pioneerPath(), stick.enginePath());
    require(undone.error.isEmpty(), "1: " + undone.error.toStdString());
    const Planned again = planWith(stick, two);
    require(again.proposal.tags.size() == 1 && again.proposal.tags[0].make && again.proposal.tags[0].add.size() == 2
                && again.proposal.declinedBefore == first.proposal.declinedBefore,
            "1: undone, planned as at first");
    const auto saved = sync(stick, again);
    require(saved.error.isEmpty() && saved.warning.isEmpty(),
            "1: saved again: " + saved.error.toStdString() + saved.warning.toStdString());
    const auto lists = engine::engineTagLists(stick.engineUtf8(), stick.engineUtf8()).lists;
    const auto members = engine::engineTagMembers(lists, stick.engineUtf8());
    require(lists.size() == 3 && members.size() == 1 && members.begin()->second.size() == 2, "1: in Engine");
    const auto recorded = infrastructure::local::recordedMyTags(stick.root);
    require(recorded.recorded && !recorded.interrupted && recorded.vocabulary.size() == 3, "1: recorded, and no longer being changed");
    std::set<std::string> withHouse;
    for (const auto &[path, tags] : recorded.tagsOf) {
        if (tags == std::set<domain::MyTagName>{House}) {
            withHouse.insert(path);
        } else {
            require(tags.empty(), "1: no other tag recorded");
        }
    }
    require(withHouse == two, "1: of these two tracks");
    const Planned second = planWith(stick, two);
    require(second.proposal.tags.empty() && ownTags(second.proposal).empty(), "1: nothing more to do");

    const std::int64_t taken = *members.begin()->second.begin();
    engine::writeEngineTagMembers(stick.engineUtf8(), lists, {}, {{House, taken}}, {});
    for (int round = 0; round < 2; ++round) {
        const Planned planned = planWith(stick, two);
        require(planned.proposal.tags.empty() && ownTags(planned.proposal).size() == 1
                    && ownTags(planned.proposal)[0].trackCount == 1,
                "2: taken out on the player: listed");
        const auto again = sync(stick, planned);
        require(again.error.isEmpty() && again.warning.isEmpty(), "2: " + again.error.toStdString() + again.warning.toStdString());
        require(engine::engineTagMembers(lists, stick.engineUtf8()).begin()->second.size() == 1, "2: and kept");
    }

    std::ofstream(infrastructure::paths::stickEngineMyTags(stick.root), std::ios::binary | std::ios::trunc) << "not ours\n";
    const Planned refused = planWith(stick, two);
    require(refused.proposal.tags.empty() && !refused.tags->cannot.empty(), "3: nothing planned");
    bool said = false;
    for (const auto &conflict : refused.proposal.conflicts) {
        said = said || conflict.header.reasonText == refused.tags->cannot;
    }
    require(said, "3: and said");

    swappedNames(pathFromUtf8(argv[1]), two);

    std::cout << "engine_tag_staging_test: ok\n";
    return 0;
}
