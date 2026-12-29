// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What Sync after Rekordbox Export plans for rekordbox's My Tags (#369,
// domain/engine_tag_planning.hpp):
//
//  1. a first Sync: one row a tag, however many tracks; the second plans nothing
//  2. a tag put on and taken off in rekordbox
//  3. put in and taken out on the player: kept and listed, with no row
//  4. renamed, moved, swapped; a category renamed; one of a swap alone
//  4b. a new tag or category under the old name of a renamed one: only with
//     that rename
//  4c. two categories that swap names, left out
//  5. deleted: ticked only while each of its tracks is a recorded one
//  6. a save cut off: asked, never ticked, and again while it is left open
//  6b. a save cut off after it renamed: each playlist is known all the same
//  6c. a save cut off, and one that waits for what the DJ decided against
//  7. a tag the player no longer has: asked; the whole folder: one question
//  8. tags that did not read, a vocabulary the two files do not agree on
//  9. declined, and changed since
//  9b. what needs one that is left out waits, and says for what
// 10. what the ticked rows write
// 11. what is recorded of a difference that stays
// 12. the three real exports, through application::engineTagInput()

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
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
#include "domain/engine_tag_tree.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/my_tags.hpp"
#include "domain/recorded_my_tags.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "domain/track.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::domain;
namespace fs = std::filesystem;

namespace
{

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        std::exit(1);
    }
}

const MyTagName House{"Genre", "House"};
const MyTagName Techno{"Genre", "Techno"};
const MyTagName Peak{"Mood", "Peak"};
using Names = std::set<MyTagName>;

// A stick: rekordbox's tags by id, and what each side and the record have.
struct Stick
{
    std::map<std::uint32_t, std::string> categories = {{1, "Genre"}, {2, "Mood"}};
    std::map<std::uint32_t, std::pair<std::uint32_t, std::string>> tags = {
        {10, {1, "House"}}, {11, {1, "Techno"}}, {20, {2, "Peak"}}};
    std::map<std::string, std::set<std::uint32_t>> rekordbox;  // by path
    std::set<std::string> unread;
    std::set<std::string> notInEngine;
    std::map<MyTagName, std::set<std::string>> engine;  // the marked playlists, by the names there
    std::set<std::string> engineCategories;             // more than those need
    RecordedMyTags recorded;
    std::map<std::string, std::string> declined;
    bool sameInOneLibrary = true;
    // By a playlist's or a folder's name in Engine, the one it has in the
    // record; none: nothing was written since.
    using RecordNames = std::map<MyTagName, MyTagName>;
    std::optional<RecordNames> recordedAs;

    static std::int64_t idOf(const std::string &path) { return 100 + path.back(); }

    std::shared_ptr<MyTagVocabulary> vocabulary() const
    {
        auto out = std::make_shared<MyTagVocabulary>();
        for (const auto &[id, name] : categories) {
            out->categories.push_back({id, name});
        }
        for (const auto &[id, tag] : tags) {
            out->tags.push_back({id, tag.first, categories.at(tag.first), tag.second});
        }
        return out;
    }

    TagPlanInput input() const
    {
        TagPlanInput in;
        const auto now = vocabulary();
        in.exportExt = now;
        auto other = std::make_shared<MyTagVocabulary>(*now);
        if (!sameInOneLibrary) {
            other->tags.pop_back();
        }
        in.oneLibrary = other;
        std::int64_t place = 0;
        for (const auto &[path, ids] : rekordbox) {
            TagPlanInput::File file;
            file.path = path;
            file.pathKey = path;
            file.filePath = "/stick/" + path;
            file.title = "Title of " + path;
            file.place = ++place;
            if (!notInEngine.contains(path)) {
                file.engineId = idOf(path);
                file.engineFile = file.filePath;
            }
            file.tags.state = unread.contains(path) ? MyTags::State::Unread : MyTags::State::Read;
            file.tags.vocabulary = now;
            for (const std::uint32_t id : ids) {
                file.tags.tags.push_back(*now->find(id));
            }
            in.files.push_back(std::move(file));
        }
        if (!engine.empty() || !engineCategories.empty()) {
            using Role = EngineTagList::Role;
            in.lists.push_back({Role::Root, 1, 0, "My Tags", {}});
            std::map<std::string, std::int64_t> folder;
            std::int64_t next = 2;
            const auto category = [&](const std::string &name) {
                if (!folder.contains(name)) {
                    folder[name] = next;
                    in.lists.push_back({Role::Category, next++, 1, name, {name, {}}});
                }
                return folder[name];
            };
            for (const auto &name : engineCategories) {
                category(name);
            }
            for (const auto &[tag, paths] : engine) {
                const std::int64_t parent = category(tag.category);
                in.lists.push_back({Role::Tag, next, parent, tag.name, tag});
                auto &members = in.members[next++];
                for (const auto &path : paths) {
                    members.insert(idOf(path));
                }
            }
        }
        in.recorded = recorded;
        if (recordedAs) {
            in.recordedAs.emplace();
            for (const auto &[id, name] : engineTagNames(in.lists)) {
                if (const auto was = recordedAs->find(name); was != recordedAs->end()) {
                    in.recordedAs->emplace(id, was->second);
                }
            }
        }
        return in;
    }

    EngineUpdateProposal plan() const
    {
        EngineUpdateProposal proposal;
        planEngineTags(input(), proposal, declined);
        return proposal;
    }

    // Both sides as they are, recorded as a Sync does.
    void record()
    {
        std::set<std::string> leftAsIs;
        for (const auto &[key, state] : declined) {
            leftAsIs.insert(key);
        }
        TagPlanInput after = input();
        const std::map<std::int64_t, MyTagName> names = engineTagNames(after.lists);
        if (!after.recordedAs) {
            after.recordedAs = names;
        }
        const TagsToRecord now = tagsToRecordAfter(after, leftAsIs);
        recorded.recorded = true;
        recorded.interrupted = now.open;
        recordedAs.reset();
        if (now.open) {
            recordedAs.emplace();
            for (const auto &[id, was] : now.playlists) {
                recordedAs->emplace(names.at(id), was);
            }
        }
        recorded.tagsOf = now.agreed;
        if (now.vocabulary) {
            recorded.vocabulary = *now.vocabulary;
        }
    }

    // As EngineTagTreeChange has it done, by hand.
    void write(const TagTreeWork &work)
    {
        std::map<MyTagName, std::set<std::string>> next;
        const auto was = [&](const MyTagName &name) {
            const auto found = recordedAs ? recordedAs->find(name) : RecordNames::const_iterator{};
            return !recordedAs ? std::optional(name) : found == recordedAs->end() ? std::nullopt : std::optional(found->second);
        };
        RecordNames after;
        for (const EngineTagList &list : input().lists) {
            if (list.role == EngineTagList::Role::Category) {
                MyTagName folder = list.tag;
                for (const auto &[from, to] : work.tree.renamedCategories) {
                    if (list.tag.category == from) {
                        folder.category = to;
                    }
                }
                if (const auto name = was(list.tag)) {
                    after.emplace(folder, *name);
                }
            }
        }
        const auto listed = [](const auto &list, const auto &value) { return std::find(list.begin(), list.end(), value) != list.end(); };
        for (const auto &[tag, paths] : engine) {
            if (listed(work.tree.deletedTags, tag)) {
                continue;
            }
            MyTagName name = tag;
            for (const auto &[from, to] : work.tree.renamedCategories) {
                if (tag.category == from) {
                    name.category = to;
                }
            }
            for (const auto &[from, to] : work.tree.renamedTags) {
                if (tag == from) {
                    name = to;
                }
            }
            require(next.emplace(name, paths).second, "no two playlists of one name");
            if (const auto before = was(tag)) {
                after.emplace(name, *before);
            }
        }
        for (const auto &tag : work.tree.tags) {
            next[tag];
        }
        for (const auto &[tag, member] : work.add) {
            require(next.contains(tag), "a track goes into a playlist that is there");
            next[tag].insert(member.pathKey);
        }
        for (const auto &[tag, member] : work.remove) {
            next.at(tag).erase(member.pathKey);
        }
        engine = next;
        recordedAs = after;
    }

    // A save that got to change Engine and not to record it.
    void stoppedAfter()
    {
        const auto todo = work(plan(), true);
        require(todo.has_value(), "something to write");
        write(*todo);
        recorded.interrupted = true;
    }

    // `only`: of the rows these alone, by their place.
    std::optional<TagTreeWork> work(const EngineUpdateProposal &proposal, bool answers = false,
                                    const std::set<std::size_t> &only = {}) const
    {
        std::vector<const TagEdit *> ticked;
        for (std::size_t i = 0; i < proposal.tags.size(); ++i) {
            if (only.empty() || only.contains(i)) {
                ticked.push_back(&proposal.tags[i]);
            }
        }
        for (const auto &conflict : proposal.conflicts) {
            for (const auto &edit : conflict.rekordboxChoice) {
                if (answers) {
                    ticked.push_back(&std::get<TagEdit>(edit));
                }
            }
        }
        return tagTreeWork(input(), ticked, {}, false);
    }

    // Every row ticked, and every question answered with rekordbox's side.
    void sync()
    {
        const auto proposal = plan();
        if (const auto todo = work(proposal, true)) {
            write(*todo);
        }
        record();
    }
};

// Three tracks; a and b House, b Techno too; synced once.
Stick synced()
{
    Stick stick;
    stick.rekordbox = {{"a", {10}}, {"b", {10, 11}}, {"c", {}}};
    stick.sync();
    return stick;
}

bool nothing(const EngineUpdateProposal &proposal)
{
    return proposal.empty() && proposal.engineOwnKept.empty() && proposal.declinedBefore == 0;
}

void firstSync()
{
    Stick stick;
    stick.rekordbox = {{"a", {10}}, {"b", {10, 11}}, {"c", {}}};
    const auto proposal = stick.plan();
    require(proposal.tags.size() == 2 && proposal.conflicts.empty() && proposal.engineOwnKept.empty(),
            "1: a row for each tag that has a track");
    const TagEdit &house = proposal.tags.front();
    require(house.tag == House && house.make && house.add.size() == 2 && house.header.checkedByDefault, "1: House, ticked");
    require(tagShown(house.tag) == "My Tags/Genre/House" && tagEditSummary(house) == "new playlist, 2 tracks added",
            "1: as shown: " + tagEditSummary(house));
    require(isTagItemKey(house.header.key) && !parseItemKey(house.header.key), "1: a key the record keeps no value for");
    stick.sync();
    require(stick.engine == std::map<MyTagName, std::set<std::string>>{{House, {"a", "b"}}, {Techno, {"b"}}}, "1: in Engine");
    require(stick.recorded.tagsOf == std::map<std::string, Names>{{"a", {House}}, {"b", {House, Techno}}, {"c", {}}},
            "1: recorded");
    require(nothing(stick.plan()), "1: and then nothing");
}

void changedInRekordbox()
{
    Stick stick = synced();
    stick.rekordbox = {{"a", {}}, {"b", {10}}, {"c", {10, 20}}};
    const auto proposal = stick.plan();
    require(proposal.tags.size() == 3 && proposal.conflicts.empty() && proposal.engineOwnKept.empty(), "2: three rows");
    require(proposal.tags[0].tag == House && tagEditSummary(proposal.tags[0]) == "1 track added, 1 track taken out", "2: House");
    require(proposal.tags[1].tag == Techno && tagEditSummary(proposal.tags[1]) == "1 track taken out", "2: Techno");
    stick.sync();
    require(stick.engine == std::map<MyTagName, std::set<std::string>>{{House, {"b", "c"}}, {Techno, {}}, {Peak, {"c"}}},
            "2: a playlist without tracks stays");
    require(nothing(stick.plan()), "2: and then nothing");
}

void changedOnThePlayer()
{
    Stick stick = synced();
    stick.engine[House] = {"a", "c"};  // c put in, b taken out
    for (int round = 0; round < 2; ++round) {
        const auto proposal = stick.plan();
        require(proposal.empty() && proposal.engineOwnKept.size() == 1, "3: listed, nothing to write");
        const EngineOwnItem &own = proposal.engineOwnKept.front();
        require(own.playlistPath == "My Tags/Genre/House" && own.trackCount == 2
                    && own.header.reasonText.find("1 track put in, 1 track taken out") != std::string::npos,
                "3: one row: " + own.header.reasonText);
        stick.sync();
        require(stick.engine[House] == std::set<std::string>{"a", "c"}, "3: kept");
    }
    // rekordbox comes to say the same: agreed from then on.
    stick.rekordbox = {{"a", {10}}, {"b", {11}}, {"c", {10}}};
    require(nothing(stick.plan()), "3: the same on both sides");
    // A track rekordbox does not have.
    stick.engine[House].insert("z");
    require(stick.plan().engineOwnKept.size() == 1 && stick.plan().empty(), "3: a track of Engine's own");
    // One rekordbox deleted leaves with its own row.
    Stick deleted = synced();
    deleted.rekordbox.erase("a");
    TagPlanInput in = deleted.input();
    in.removedFromRekordbox[Stick::idOf("a")] = {House};
    EngineUpdateProposal proposal;
    planEngineTags(in, proposal);
    require(nothing(proposal), "3: a track rekordbox deleted is not the player's");
}

void renamed()
{
    Stick stick = synced();
    stick.tags[10].second = "Deep House";
    auto proposal = stick.plan();
    require(proposal.tags.size() == 1 && tagEditSummary(proposal.tags[0]) == "renamed from \"House\"", "4: a rename alone");
    // Left out: offered again, never as another tag.
    Stick left = stick;
    left.record();
    require(left.plan().tags.size() == 1 && left.plan().tags[0].renamedFrom == House && left.plan().engineOwnKept.empty(),
            "4: left out, offered again");
    stick.sync();
    require(stick.engine.contains({"Genre", "Deep House"}) && !stick.engine.contains(House) && nothing(stick.plan()),
            "4: renamed");

    stick = synced();
    stick.tags[10].first = 2;
    require(tagEditSummary(stick.plan().tags.at(0)) == "renamed from \"Genre/House\"", "4: moved to another category");
    stick.sync();
    require(stick.engine.contains({"Mood", "House"}) && nothing(stick.plan()), "4: moved");

    stick = synced();
    std::swap(stick.tags[10].second, stick.tags[11].second);
    proposal = stick.plan();
    require(proposal.tags.size() == 2 && proposal.tags[0].header.dependsOn == std::vector<std::string>{proposal.tags[1].header.key}
                && proposal.tags[1].header.dependsOn == std::vector<std::string>{proposal.tags[0].header.key},
            "4: a swap needs both");
    require(!tagTreeWork(stick.input(), {&proposal.tags[0]}, {}, false), "4: one of a swap alone writes nothing");
    stick.sync();
    require(stick.engine[Techno] == std::set<std::string>{"a", "b"} && stick.engine[House] == std::set<std::string>{"b"}
                && nothing(stick.plan()),
            "4: swapped");
    require(stick.recorded.tagsOf == std::map<std::string, Names>{{"a", {Techno}}, {"b", {House, Techno}}, {"c", {}}},
            "4: and recorded by the new names");

    // Not taken: the same two rows again, and nothing called the player's.
    stick = synced();
    std::swap(stick.tags[10].second, stick.tags[11].second);
    stick.record();
    require(stick.plan().tags.size() == 2 && stick.plan().tags[0].renamedFrom && stick.plan().tags[1].renamedFrom
                && stick.plan().engineOwnKept.empty(),
            "4: a swap left out, offered again");

    // One takes the name another gives up.
    const MyTagName trance{"Genre", "Trance"};
    stick = synced();
    stick.tags[10].second = "Techno";
    stick.tags[11].second = "Trance";
    stick.sync();
    require(stick.engine == std::map<MyTagName, std::set<std::string>>{{Techno, {"a", "b"}}, {trance, {"b"}}}
                && nothing(stick.plan()),
            "4: one name after the other");

    // A tag and its category renamed, and only the category's row ticked.
    stick = synced();
    stick.categories[1] = "Style";
    stick.tags[10].second = "Deep House";
    proposal = stick.plan();
    require(proposal.tags.size() == 2 && proposal.tags[0].category, "4: the category and the tag");
    const auto folder = tagTreeWork(stick.input(), {&proposal.tags[0]}, {}, false);
    require(folder.has_value(), "4: the category alone");
    stick.write(*folder);
    stick.record();
    proposal = stick.plan();
    require(proposal.tags.size() == 1 && proposal.conflicts.empty() && proposal.engineOwnKept.empty()
                && proposal.tags[0].renamedFrom == MyTagName{"Style", "House"},
            "4: the tag's rename is offered again");

    stick = synced();
    stick.categories[1] = "Style";
    stick.rekordbox["c"] = {10};
    proposal = stick.plan();
    require(proposal.tags.size() == 2 && proposal.tags[0].category && tagEditSummary(proposal.tags[0]) == "renamed from \"Genre\""
                && proposal.tags[1].header.dependsOn == std::vector<std::string>{proposal.tags[0].header.key}
                && !proposal.tags[1].renamedFrom,
            "4: a category is one row, and its tags' rows need it");
    const auto alone = tagTreeWork(stick.input(), {&proposal.tags[1]}, {}, false);
    require(alone && alone->add.size() == 1 && alone->add[0].first == House, "4: without it, by the name Engine has");
    stick.sync();
    require(stick.engine[(MyTagName{"Style", "House"})] == std::set<std::string>{"a", "b", "c"} && nothing(stick.plan()),
            "4: the category renamed");
}

// Two categories that swap names, left out: two rows again.
void categoriesSwapped()
{
    Stick stick = synced();
    stick.rekordbox["c"] = {20};
    stick.sync();
    std::swap(stick.categories[1], stick.categories[2]);
    for (int round = 0; round < 2; ++round) {
        const auto proposal = stick.plan();
        require(proposal.tags.size() == 2 && proposal.tags[0].category && proposal.tags[1].category
                    && proposal.engineOwnKept.empty(),
                "4c: a row for each category, round " + std::to_string(round));
        stick.record();
    }
    stick.sync();
    require(stick.engine
                    == std::map<MyTagName, std::set<std::string>>{
                        {{"Mood", "House"}, {"a", "b"}}, {{"Mood", "Techno"}, {"b"}}, {{"Genre", "Peak"}, {"c"}}}
                && nothing(stick.plan()),
            "4c: swapped");
}

// A tag renamed, and a new one made under its old name.
void newUnderAnOldName()
{
    const MyTagName deep{"Genre", "Deep"};
    Stick stick = synced();
    stick.tags[10].second = "Deep";
    stick.tags[30] = {1, "House"};
    stick.rekordbox["c"] = {30};
    auto proposal = stick.plan();
    require(proposal.tags.size() == 2 && proposal.tags[0].tag == deep && proposal.tags[1].tag == House && proposal.tags[1].make,
            "4b: the rename and the new one");
    require(proposal.tags[1].header.dependsOn == std::vector<std::string>{proposal.tags[0].header.key},
            "4b: the new one needs the rename");
    require(!stick.work(proposal, false, {1}), "4b: alone it writes nothing, least of all into the other's playlist");
    stick.sync();
    require(stick.engine == std::map<MyTagName, std::set<std::string>>{{deep, {"a", "b"}}, {House, {"c"}}, {Techno, {"b"}}}
                && nothing(stick.plan()),
            "4b: both, each with its own tracks");

    // The same with a category, and a tag in it of a name the old one has.
    const std::string folder = tagCategoryItemKey("Genre");
    for (const std::string name : {"House", "Trance"}) {
        stick = synced();
        stick.categories = {{1, "Style"}, {2, "Mood"}, {3, "Genre"}};
        stick.tags[30] = {3, name};
        stick.rekordbox["c"] = {30};
        proposal = stick.plan();
        require(proposal.tags.size() == 2 && proposal.tags[0].header.key == folder && proposal.tags[1].make
                    && proposal.tags[1].header.dependsOn == std::vector<std::string>{folder},
                "4b: the new category's tag needs the old one's rename: " + name);
        require(!stick.work(proposal, false, {1}), "4b: alone it writes nothing: " + name);
        stick.sync();
        require(stick.engine
                        == std::map<MyTagName, std::set<std::string>>{
                            {{"Style", "House"}, {"a", "b"}}, {{"Style", "Techno"}, {"b"}}, {{"Genre", name}, {"c"}}}
                    && nothing(stick.plan()),
                "4b: each in its own category: " + name);
    }

    // And with a tag that moves into the new category.
    stick = synced();
    stick.rekordbox["c"] = {20};
    stick.sync();
    stick.categories = {{1, "Style"}, {2, "Mood"}, {3, "Genre"}};
    stick.tags[20].first = 3;
    proposal = stick.plan();
    require(proposal.tags.size() == 2 && proposal.tags[1].renamedFrom == Peak
                && proposal.tags[1].header.dependsOn == std::vector<std::string>{folder},
            "4b: one that moves there needs it too");
    require(!stick.work(proposal, false, {1}), "4b: alone it writes nothing");
    stick.sync();
    require(stick.engine[(MyTagName{"Genre", "Peak"})] == std::set<std::string>{"c"}
                && stick.engine.contains({"Style", "House"}) && nothing(stick.plan()),
            "4b: moved");
}

void deleted()
{
    Stick stick = synced();
    stick.tags.erase(10);
    stick.rekordbox = {{"a", {}}, {"b", {11}}, {"c", {}}};
    auto proposal = stick.plan();
    require(proposal.tags.size() == 1 && proposal.tags[0].deletes && proposal.tags[0].tag == House && proposal.conflicts.empty()
                && static_cast<int>(proposal.tags[0].engineIds.size()) == proposal.tags[0].tracksInEngine,
            "5: its tracks are the recorded ones: ticked");
    require(tagEditSummary(proposal.tags[0]) == "playlist deleted, with 2 tracks in it", "5: as shown");
    Stick more = stick;
    more.engine[House].insert("c");
    proposal = more.plan();
    require(proposal.tags.empty() && proposal.conflicts.size() == 1 && !proposal.conflicts[0].header.checkedByDefault
                && proposal.conflicts[0].rekordboxChoice.size() == 1 && proposal.conflicts[0].engineChoice.empty(),
            "5: one put in on the player: asked");
    more.record();  // kept in Engine
    require(more.plan().conflicts.size() == 1, "5: and asked again, not deleted unasked");
    stick.sync();
    require(!stick.engine.contains(House) && nothing(stick.plan()), "5: deleted");

    // The tracks the DJ was told of go along, for the save to compare.
    require(tagTreeWork(more.input(), {&std::get<TagEdit>(proposal.conflicts[0].rekordboxChoice[0])}, {}, false)
                    ->tree.tracksOfDeleted.at(House).size() == 3,
            "5: with what its playlist held");

    // Another tag takes the name: the old playlist goes first.
    stick = synced();
    stick.tags = {{11, {1, "House"}}, {20, {2, "Peak"}}};
    stick.rekordbox = {{"a", {11}}, {"b", {11}}, {"c", {}}};
    proposal = stick.plan();
    require(proposal.tags.size() == 2 && proposal.tags[0].header.dependsOn == std::vector<std::string>{deletedTagItemKey(House)}
                && proposal.tags[0].add.size() == 1 && proposal.engineOwnKept.empty(),
            "5: needs the other's deletion, and a track that had that one is new to this one");
    stick.sync();
    require(stick.engine == std::map<MyTagName, std::set<std::string>>{{House, {"a", "b"}}} && nothing(stick.plan()), "5: took its name");

    // The last tag of a category takes the folder along.
    stick = synced();
    stick.tags = {{20, {2, "Peak"}}};
    stick.categories = {{2, "Mood"}};
    stick.rekordbox = {{"a", {}}, {"b", {}}, {"c", {}}};
    const auto work = stick.work(stick.plan());
    require(work && work->tree.deletedTags.size() == 2 && work->tree.deletedCategories == std::vector<std::string>{"Genre"}
                && work->tree.categories.empty(),
            "5: the empty category goes too");
}

void cutOff()
{
    Stick stick = synced();
    stick.recorded.interrupted = true;
    require(nothing(stick.plan()), "6: nothing differs, nothing to ask");
    stick.engine[House] = {"a", "c"};
    stick.rekordbox["a"] = {10, 11};
    const auto proposal = stick.plan();
    require(proposal.tags.empty() && proposal.conflicts.size() == 2 && proposal.engineOwnKept.empty(), "6: a question a tag");
    require(tagEditSummary(std::get<TagEdit>(proposal.conflicts[0].rekordboxChoice[0])) == "1 track added, 1 track taken out",
            "6: with everything that differs");
    stick.record();
    require(stick.recorded.interrupted && !stick.recorded.tagsOf.contains("a") && stick.plan().conflicts.size() == 2
                && stick.plan().engineOwnKept.empty(),
            "6: left open, both are asked again");
    // One answered with Engine's side: that one is not asked again.
    stick.declined[proposal.conflicts[0].header.key] = proposal.conflicts[0].header.rekordboxState;
    stick.record();
    require(stick.recorded.interrupted && stick.plan().conflicts.size() == 1 && stick.plan().declinedBefore == 1,
            "6: the other is still open");
    Stick answered = stick;
    answered.sync();
    require(!answered.recorded.interrupted && answered.plan().conflicts.empty() && answered.engine[Techno].contains("a")
                && answered.engine[House] == std::set<std::string>{"a", "c"} && answered.plan().engineOwnKept.size() == 1,
            "6: answered with rekordbox's side: written, and over");
    stick.declined[proposal.conflicts[1].header.key] = proposal.conflicts[1].header.rekordboxState;
    stick.record();
    const auto next = stick.plan();
    require(!stick.recorded.interrupted && next.empty() && next.engineOwnKept.size() == 2,
            "6: both answered with Engine's side: the player's from then on");
}

// Cut off once Engine had the new names and the record had not.
void cutOffAfterRenames()
{
    const auto check = [](const std::string &what, const std::function<void(Stick &)> &change) {
        Stick stick = synced();
        stick.rekordbox["c"] = {20};
        stick.sync();
        change(stick);
        Stick notBegun = stick;
        stick.stoppedAfter();
        const auto engine = stick.engine;
        require(nothing(stick.plan()), "6b: " + what + ": nothing to ask, Engine has it all");
        // Something else changes, and is left open: still nothing of the rest.
        stick.rekordbox["d"] = {20};
        for (int round = 0; round < 2; ++round) {
            const auto proposal = stick.plan();
            require(proposal.tags.empty() && proposal.conflicts.size() == 1 && proposal.engineOwnKept.empty()
                        && !std::get<TagEdit>(proposal.conflicts[0].rekordboxChoice[0]).renamedFrom,
                    "6b: " + what + ": the new one alone, round " + std::to_string(round));
            stick.record();
            require(stick.recorded.interrupted, "6b: " + what + ": still open");
        }
        stick.rekordbox["d"] = {};
        stick.sync();
        require(stick.engine == engine && !stick.recorded.interrupted && nothing(stick.plan()), "6b: " + what + ": over");

        // Cut off before the first change it looks the same but for the names.
        const auto rows = notBegun.plan().tags.size();
        notBegun.recordedAs.emplace();
        for (const auto &[id, name] : engineTagNames(notBegun.input().lists)) {
            notBegun.recordedAs->emplace(name, name);
        }
        notBegun.recorded.interrupted = true;
        require(notBegun.plan().conflicts.size() == rows && notBegun.plan().tags.empty(),
                "6b: " + what + ": not begun, all of it is asked");
        notBegun.sync();
        require(notBegun.engine == engine && nothing(notBegun.plan()), "6b: " + what + ": and done");
    };
    check("a swap", [](Stick &stick) { std::swap(stick.tags[10].second, stick.tags[11].second); });
    check("a chain", [](Stick &stick) {
        stick.tags[10].second = "Techno";
        stick.tags[11].second = "Trance";
    });
    check("two categories", [](Stick &stick) { std::swap(stick.categories[1], stick.categories[2]); });
}

// Cut off, and then one answered with Engine's side that another waits for:
// that one has no answer to give, and does not keep the save cut off.
void cutOffAndWaiting()
{
    const MyTagName deep{"Genre", "Deep"};
    Stick stick = synced();
    stick.tags[10].second = "Deep";
    stick.tags[30] = {1, "House"};
    stick.rekordbox["c"] = {30};
    stick.recordedAs.emplace();
    for (const auto &[id, name] : engineTagNames(stick.input().lists)) {
        stick.recordedAs->emplace(name, name);
    }
    stick.recorded.interrupted = true;
    const auto asked = stick.plan();
    require(asked.tags.empty() && asked.conflicts.size() == 2 && asked.conflicts[0].header.key == tagItemKey(deep), "6c: both asked");
    stick.declined[tagItemKey(deep)] = asked.conflicts[0].header.rekordboxState;
    stick.record();
    require(!stick.recorded.interrupted, "6c: over with the answer");
    auto next = stick.plan();
    require(next.tags.empty() && next.conflicts.size() == 1 && next.conflicts[0].header.key == waitingTagItemKey(tagItemKey(House))
                && next.engineOwnKept.empty(),
            "6c: the new one waits");

    // Another change is a plain row again.
    stick.rekordbox["d"] = {11};
    next = stick.plan();
    require(next.tags.size() == 1 && next.tags[0].tag == Techno && next.tags[0].add.size() == 1 && next.conflicts.size() == 1,
            "6c: not asked as cut off");

    // The name free, the new one is offered as what it is.
    stick.declined.clear();
    stick.sync();
    require(stick.engine == std::map<MyTagName, std::set<std::string>>{{deep, {"a", "b"}}, {House, {"c"}}, {Techno, {"b", "d"}}}
                && nothing(stick.plan()),
            "6c: all of it, each with its own tracks");

    // A track to take out of one that waits is not the player's own from then
    // on, also after a save that answered nothing.
    for (const bool savedBefore : {false, true}) {
        const std::string when = savedBefore ? "6c, saved without an answer first: " : "6c: ";
        stick = synced();
        stick.tags[10].second = "Deep";
        stick.tags[11].second = "House";
        stick.rekordbox["b"] = {10};
        stick.recordedAs.emplace();
        for (const auto &[id, name] : engineTagNames(stick.input().lists)) {
            stick.recordedAs->emplace(name, name);
        }
        stick.recorded.interrupted = true;
        if (savedBefore) {
            stick.record();
            require(stick.recorded.interrupted, when + "still open");
        }
        const auto questions = stick.plan();
        for (const auto &question : questions.conflicts) {
            if (question.header.key == tagItemKey(deep)) {
                stick.declined[question.header.key] = question.header.rekordboxState;
            }
        }
        require(questions.conflicts.size() == 2 && stick.declined.size() == 1, when + "both asked");
        stick.record();
        next = stick.plan();
        require(!stick.recorded.interrupted && next.conflicts.size() == 1 && next.engineOwnKept.empty(),
                when + "over, one waits, nothing is the player's");
        stick.declined.clear();
        next = stick.plan();
        const auto house = std::find_if(next.tags.begin(), next.tags.end(), [](const TagEdit &row) { return row.tag == House; });
        require(house != next.tags.end() && house->renamedFrom == Techno && house->remove.size() == 1, when + "taken out with the name");
        stick.sync();
        require(stick.engine == std::map<MyTagName, std::set<std::string>>{{deep, {"a", "b"}}, {House, {}}} && nothing(stick.plan()),
                when + "both as rekordbox has them");
    }
}

void lostOnThePlayer()
{
    Stick stick = synced();
    stick.engine.erase(House);
    const auto proposal = stick.plan();
    require(proposal.tags.empty() && proposal.conflicts.size() == 1
                && std::get<TagEdit>(proposal.conflicts[0].rekordboxChoice[0]).make,
            "7: asked whether to make it again");
    stick.declined[proposal.conflicts[0].header.key] = proposal.conflicts[0].header.rekordboxState;
    stick.record();
    require(stick.plan().empty() && stick.plan().declinedBefore == 1, "7: and not again once left out");

    // The whole folder: one question, however many tags.
    stick = synced();
    stick.engine.clear();
    const auto folder = stick.plan();
    require(folder.tags.empty() && folder.conflicts.size() == 1 && folder.engineOwnKept.empty()
                && !folder.conflicts[0].header.checkedByDefault && folder.conflicts[0].header.key == TagFolderItemKey
                && isTagItemKey(TagFolderItemKey) && folder.conflicts[0].rekordboxChoice.size() == 1,
            "7: the folder gone: one question");
    const auto &whole = std::get<TagEdit>(folder.conflicts[0].rekordboxChoice[0]);
    require(tagShown(whole.tag) == "My Tags" && tagEditSummary(whole) == "folder made again, 2 My Tags with 2 tracks",
            "7: as shown: " + tagEditSummary(whole));
    stick.record();
    require(stick.plan().conflicts.size() == 1 && stick.plan().tags.empty(), "7: left open, asked again");
    Stick more = stick;
    more.rekordbox["c"] = {20};
    require(more.plan().tags.empty() && more.plan().conflicts.size() == 1
                && std::get<TagEdit>(more.plan().conflicts[0].rekordboxChoice[0]).folderOf.size() == 3,
            "7: a tag new in rekordbox waits for the same question");
    Stick out = stick;
    out.declined[TagFolderItemKey] = folder.conflicts[0].header.rekordboxState;
    out.record();
    require(out.plan().empty() && out.plan().declinedBefore == 1, "7: left out, not asked again");
    stick.sync();
    require(stick.engine == synced().engine && nothing(stick.plan()), "7: made again, whole");
}

void notRead()
{
    Stick stick = synced();
    stick.unread = {"a"};
    stick.rekordbox["a"] = {11};
    const auto unread = stick.plan();
    require(unread.empty() && unread.engineOwnKept.size() == 1 && unread.engineOwnKept[0].trackCount == 1,
            "8: a track whose tags did not read is said, and nothing planned for it");
    require(!tagsToRecordAfter(stick.input()).agreed.contains("a"), "8: nor recorded");

    stick = synced();
    stick.sameInOneLibrary = false;
    stick.tags.erase(10);
    stick.rekordbox = {{"a", {}}, {"b", {11}}, {"c", {}}};
    const auto proposal = stick.plan();
    require(std::none_of(proposal.tags.begin(), proposal.tags.end(), [](const TagEdit &e) { return e.deletes || e.renamedFrom; })
                && !tagsToRecordAfter(stick.input()).vocabulary,
            "8: nothing is renamed or deleted on names the two files do not agree on");

    // exportExt.pdb taken away after a Sync, and no OneLibrary.
    TagPlanInput away = synced().input();
    away.exportExt = away.oneLibrary = nullptr;
    for (auto &file : away.files) {
        file.tags = {};
    }
    EngineUpdateProposal silent;
    planEngineTags(away, silent);
    require(nothing(silent) && tagsToRecordAfter(away).agreed.empty() && !tagsToRecordAfter(away).vocabulary,
            "8: without either file nothing is planned, and nothing recorded");

    // Tracks rekordbox's damaged rows left out are not the player's.
    TagPlanInput damaged = synced().input();
    std::erase_if(damaged.files, [](const auto &file) { return file.path == "a"; });
    EngineUpdateProposal quiet;
    planEngineTags(damaged, quiet, {}, true);
    require(nothing(quiet), "8: not said to be put in on the player");

    // rekordbox without a single tag.
    stick = synced();
    stick.tags.clear();
    stick.rekordbox = {{"a", {}}, {"b", {}}, {"c", {}}};
    const auto none = stick.plan();
    require(none.tags.empty() && none.conflicts.size() == 1
                && tagEditSummary(std::get<TagEdit>(none.conflicts[0].rekordboxChoice[0])) == "2 My Tags deleted, the whole folder",
            "8: one question, no deletion ticked");
    stick.record();
    require(stick.recorded.vocabulary.size() == 5 && stick.plan().conflicts.size() == 1, "8: left open, and asked again");
    stick.sync();
    require(stick.engine.empty() && nothing(stick.plan()), "8: answered");

    TagPlanInput in = stick.input();
    in.cannot = "The marks did not read";
    EngineUpdateProposal refused;
    planEngineTags(in, refused);
    require(refused.tags.empty() && refused.conflicts.size() == 1 && refused.conflicts[0].rekordboxChoice.empty()
                && refused.conflicts[0].header.reasonText == in.cannot,
            "8: said, and nothing planned");
}

void declinedBefore()
{
    Stick stick = synced();
    stick.rekordbox["c"] = {10};
    const auto proposal = stick.plan();
    stick.declined[proposal.tags.at(0).header.key] = proposal.tags[0].header.rekordboxState;
    stick.record();
    require(stick.plan().empty() && stick.plan().declinedBefore == 1
                && stick.plan().declinedSuppressed == std::vector<std::string>{tagItemKey(House)},
            "9: left out");

    // Left out it is counted as such, and shown again on request (#570).
    EngineUpdateInput in;
    in.tags = std::make_shared<const TagPlanInput>(stick.input());
    in.baseline.emplace();
    in.baseline->declined = stick.declined;
    const auto kept = EngineUpdatePlanner::plan(in);
    require(kept.tags.empty() && kept.keptOut == std::vector<std::string>{tagItemKey(House)} && keptOutCount(kept.keptOut) == 1,
            "9: one row left out");
    in.baseline = offeringAgain(*in.baseline, kept.keptOut);
    const auto shown = EngineUpdatePlanner::plan(in);
    require(shown.tags.size() == 1 && shown.keptOut.empty() && shown.declinedBefore == 0
                && shown.tags[0].header.rekordboxState == stick.declined.at(tagItemKey(House)),
            "9: shown again, as it was left out");

    stick.rekordbox["b"] = {11};
    require(stick.plan().tags.size() == 1, "9: offered again once the tag changed");
    require(!tagTakesOut(proposal.tags[0]) && tagTakesOut(stick.plan().tags[0]), "9: and taking a track out is none of the safe ones");

    // A question answered with Engine's side is no row left out.
    stick = synced();
    stick.engine.erase(House);
    const auto asked = stick.plan();
    stick.declined[asked.conflicts.at(0).header.key] = asked.conflicts[0].header.rekordboxState;
    require(stick.plan().declinedBefore == 1 && stick.plan().keptOut.empty(), "9: an answer");
}

// What needs the name of a row left out says so, and has nothing to tick.
void waitsForOneLeftOut()
{
    const auto leaveOut = [](Stick &stick, const std::string &key) {
        const auto proposal = stick.plan();
        for (const TagEdit &edit : proposal.tags) {
            if (edit.header.key == key) {
                stick.declined[key] = edit.header.rekordboxState;
            }
        }
        for (const auto &question : proposal.conflicts) {
            if (question.header.key == key) {
                stick.declined[key] = question.header.rekordboxState;
            }
        }
        require(stick.declined.contains(key), "9b: it is there to be left out: " + key);
        stick.record();
    };
    const auto waits = [](const Stick &stick, const std::vector<std::pair<MyTagName, std::string>> &rows, const std::string &what) {
        const auto proposal = stick.plan();
        require(proposal.tags.empty() && proposal.conflicts.size() == rows.size() && proposal.declinedBefore == 1, "9b: " + what);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const auto &row = proposal.conflicts[i];
            require(row.pathKey == tagShown(rows[i].first) && row.header.reasonText == rows[i].second
                        && row.rekordboxChoice.empty() && row.engineChoice.empty() && isTagItemKey(row.header.key),
                    "9b: " + what + ": " + row.pathKey + ": " + row.header.reasonText);
        }
    };
    const MyTagName deep{"Genre", "Deep"};
    Stick stick = synced();
    stick.tags[10].second = "Deep";
    stick.tags[30] = {1, "House"};
    stick.rekordbox["c"] = {30};
    leaveOut(stick, tagItemKey(deep));
    waits(stick, {{House, "Waits for the change of name of \"House\" to \"Deep\", which you left out. Show it again to add this My Tag"}},
          "a new one under the old name");
    stick.record();
    require(stick.plan().conflicts.size() == 1, "9b: and still after another save");
    stick.declined.clear();
    require(stick.plan().tags.size() == 2 && stick.plan().conflicts.empty(), "9b: shown again: two rows to tick");

    // A chain: what waits holds up the next.
    stick = synced();
    stick.tags[10].second = "Techno";
    stick.tags[11].second = "Trance";
    stick.tags[30] = {1, "House"};
    stick.rekordbox["c"] = {30};
    leaveOut(stick, tagItemKey({"Genre", "Trance"}));
    const std::string trance = "Waits for the change of name of \"Techno\" to \"Trance\", which you left out. Show it again to ";
    waits(stick, {{Techno, trance + "change this one too"}, {House, trance + "add this My Tag"}}, "a chain");

    // A category; what goes along with it only is there to tick.
    stick = synced();
    stick.categories = {{1, "Style"}, {2, "Mood"}, {3, "Genre"}};
    stick.tags[30] = {3, "Trance"};
    stick.rekordbox["c"] = {30};
    leaveOut(stick, tagCategoryItemKey("Genre"));
    waits(stick, {{{"Genre", "Trance"},
                   "Waits for the change of name of the category \"Genre\" to \"Style\", which you left out. Show it again to add this My Tag"}},
          "a new category");
    stick.rekordbox["c"] = {10};
    require(stick.plan().tags.size() == 1 && stick.plan().conflicts.empty() && stick.work(stick.plan()),
            "9b: a tag in it goes in under Engine's name");

    // A tag renamed in a category whose change of name is left out, and a new
    // one in it: either would make a second folder.
    stick = synced();
    stick.categories[1] = "Style";
    stick.tags[10].second = "Deep";
    stick.tags[30] = {1, "Trance"};
    stick.rekordbox["c"] = {30};
    {
        const auto proposal = stick.plan();
        const std::vector<std::string> folder{tagCategoryItemKey("Genre")};
        require(proposal.tags.size() == 3 && proposal.tags[1].header.dependsOn == folder && proposal.tags[2].header.dependsOn == folder,
                "9b: both need the category");
        require(!stick.work(proposal, false, {1, 2}), "9b: and do nothing without it");
    }
    leaveOut(stick, tagCategoryItemKey("Genre"));
    const std::string style = "Waits for the change of name of the category \"Genre\" to \"Style\", which you left out. Show it again to ";
    waits(stick, {{{"Style", "Deep"}, style + "change this one too"}, {{"Style", "Trance"}, style + "add this My Tag"}},
          "in a category left out");
    stick.declined.clear();
    stick.sync();
    require(stick.engine
                    == std::map<MyTagName, std::set<std::string>>{
                        {{"Style", "Deep"}, {"a", "b"}}, {{"Style", "Techno"}, {"b"}}, {{"Style", "Trance"}, {"c"}}}
                && nothing(stick.plan()),
            "9b: shown again and taken: one folder");

    // A question answered with Engine's side is not shown again.
    stick = synced();
    stick.engine[House].insert("c");
    stick.tags.erase(10);
    stick.tags[11].second = "House";
    stick.rekordbox = {{"a", {}}, {"b", {11}}, {"c", {}}};
    leaveOut(stick, deletedTagItemKey(House));
    waits(stick, {{House, "Waits for the deletion of \"House\", which you decided against. To have this in Engine, give this My Tag "
                          "another name in rekordbox"}},
          "a playlist kept");
}

void written()
{
    Stick stick;
    stick.rekordbox = {{"a", {10}}, {"b", {11}}};
    stick.notInEngine = {"a"};
    const auto proposal = stick.plan();
    require(tagEditSummary(proposal.tags.at(0)) == "new playlist, 1 track added (1 only if ticked under new tracks too)",
            "10: as shown: " + tagEditSummary(proposal.tags[0]));
    std::vector<const TagEdit *> all;
    for (const auto &edit : proposal.tags) {
        all.push_back(&edit);
    }
    auto work = tagTreeWork(stick.input(), all, {}, false);
    require(work && work->add.size() == 1 && work->tree.tags == std::vector<MyTagName>{Techno},
            "10: a track that stays out is left out, and its tag gets no empty playlist");
    work = tagTreeWork(stick.input(), all, {"a"}, false);
    require(work && work->add.size() == 2 && work->tree.tags.size() == 2, "10: one that comes is put in");
    require(!tagTreeWork(stick.input(), {}, {}, true), "10: nothing ticked, no tree: nothing");

    stick = synced();
    TagPlanInput in = stick.input();
    in.rekordboxTopTitles = {"My Tags"};
    require(!tagTreeWork(in, {}, {}, false), "10: no playlist to make: the folder keeps its name");
    work = tagTreeWork(in, {}, {}, true);
    require(work && work->tree.categories == std::vector<std::string>{"Genre"} && work->add.empty(),
            "10: gives way to rekordbox's own playlist of that name");
}

void recordedOfWhatStays()
{
    Stick stick = synced();
    stick.engine[House] = {"a"};     // b taken out on the player
    stick.rekordbox["c"] = {10};     // put on in rekordbox, not ticked
    stick.engine[Techno] = {"a", "b"};  // a put in on the player
    stick.record();
    require(stick.recorded.tagsOf == std::map<std::string, Names>{{"a", {House}}, {"b", {House, Techno}}, {"c", {}}},
            "11: what was agreed before, tag by tag");
    const auto proposal = stick.plan();
    require(proposal.tags.size() == 1 && proposal.tags[0].add.size() == 1 && proposal.engineOwnKept.size() == 2,
            "11: each still told for what it is");

    // A track gone from Engine that this save brought back without its tag.
    stick = synced();
    stick.engine[House] = {"b"};
    TagPlanInput after = stick.input();
    after.files.at(0).rowIsNew = true;
    require(tagsToRecordAfter(after).agreed.at("a").empty(), "11: its new row never had the tag");
}

void realExports(const fs::path &fixture)
{
    const auto readExport = [&](int number) {
        const fs::path stick = seabass::testing::scratchRoot() / ("tag-planning-" + std::to_string(number));
        fs::remove_all(stick);
        fs::create_directories(stick);
        fs::copy(fixture / ("export" + std::to_string(number)) / "PIONEER", stick / "PIONEER", fs::copy_options::recursive);
        return stick;
    };
    const auto inputOf = [&](const fs::path &stick, application::EngineUpdateStickFacts &facts, std::vector<Track> engine) {
        const std::string pioneer = pathToUtf8(stick / "PIONEER");
        facts.stickRoot = pathToUtf8(stick);
        facts.tags.readOneLibrary = [pioneer] {
            return infrastructure::onelibrary::OneLibraryReader(pioneer, infrastructure::ReadFor::Writing).readTracks();
        };
        auto rekordbox = infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readTracks();
        application::settleEngineUpdateTrackKeys(rekordbox, engine, facts);
        return application::engineTagInput(rekordbox, engine, facts);
    };
    const MyTagName eighteen{"Ca01x", "Ta18x"};
    const MyTagName fifteen{"Ca01x", "Tag 015"};
    const MyTagName nine{"Ca04xxx", "Ta09x"};
    const MyTagName nineNow{"Ca04xxx", "Tag 009"};

    application::EngineUpdateStickFacts first;
    const auto one = inputOf(readExport(1), first, {});
    require(one && one->files.size() == 3 && TagNames(*one).known() && TagNames(*one).tags().size() == 27, "12: export 1 reads");
    EngineUpdateProposal proposal;
    planEngineTags(*one, proposal);
    std::map<MyTagName, std::size_t> adds;
    for (const auto &edit : proposal.tags) {
        adds[edit.tag] = edit.add.size();
        require(edit.make && edit.add.front().newInEngine, "12: all of it new");
    }
    require(adds == std::map<MyTagName, std::size_t>{{eighteen, 2}, {fifteen, 1}, {nine, 1}} && proposal.conflicts.empty(),
            "12: three tags of 27 have tracks");

    // Synced, then export 3: track 2 gets tag 9, which is renamed, and 3 has
    // none any more.
    const fs::path third = readExport(3);
    std::vector<Track> engine;
    application::EngineUpdateStickFacts facts;
    facts.baseline.emplace();
    std::int64_t id = 0;
    std::map<std::string, std::int64_t> idOf;
    for (const auto &file : one->files) {
        Track row;
        row.format = "engine";
        row.sourceId = std::to_string(++id);
        row.filePath = pathToUtf8(third / pathFromUtf8(file.path));
        engine.push_back(row);
        idOf[file.path] = id;
        BaselineTrack recorded;
        recorded.stickRelativePath = file.path;
        facts.baseline->tracks.push_back(recorded);
    }
    TagPlanInput after = *one;
    for (auto &file : after.files) {
        file.engineId = idOf.at(file.path);
    }
    using Role = EngineTagList::Role;
    after.lists = {{Role::Root, 1, 0, "My Tags", {}},
                   {Role::Category, 2, 1, "Ca01x", {"Ca01x", {}}},
                   {Role::Category, 3, 1, "Ca04xxx", {"Ca04xxx", {}}},
                   {Role::Tag, 4, 2, "Ta18x", eighteen},
                   {Role::Tag, 5, 2, "Tag 015", fifteen},
                   {Role::Tag, 6, 3, "Ta09x", nine}};
    for (const auto &file : after.files) {
        for (const auto &tag : file.tags.tags) {
            for (const auto &list : after.lists) {
                if (list.role == Role::Tag && list.tag == MyTagName{tag.category, tag.name}) {
                    after.members[list.id].insert(file.engineId);
                }
            }
        }
    }
    const TagsToRecord record = tagsToRecordAfter(after);
    require(record.agreed.size() == 3 && record.vocabulary && record.vocabulary->size() == 31, "12: recorded whole");
    facts.tags.recorded = {true, false, record.agreed, *record.vocabulary};
    facts.tags.lists = after.lists;
    facts.tags.members = after.members;
    const auto now = inputOf(third, facts, engine);
    require(now && now->files.size() == 3
                && std::all_of(now->files.begin(), now->files.end(), [](const auto &file) { return file.engineId != 0; }),
            "12: each file with its row");
    proposal = {};
    planEngineTags(*now, proposal);
    require(proposal.conflicts.empty() && proposal.engineOwnKept.empty() && proposal.tags.size() == 2, "12: two rows");
    for (const auto &edit : proposal.tags) {
        if (edit.tag == nineNow) {
            require(edit.renamedFrom == nine && edit.add.size() == 1 && edit.remove.empty(), "12: renamed, and on one more");
        } else {
            require(edit.tag == fifteen && edit.add.empty() && edit.remove.size() == 1, "12: off the third track");
        }
    }

    // No tag anywhere and nothing recorded: nothing to plan, or to read.
    std::vector<Track> plain(1);
    plain[0].filePath = pathToUtf8(third / "Contents" / "x.mp3");
    plain[0].myTags.state = MyTags::State::Read;
    application::EngineUpdateStickFacts none;
    none.stickRoot = pathToUtf8(third);
    none.tags.readOneLibrary = []() -> std::vector<Track> { require(false, "12: OneLibrary read for nothing"); return {}; };
    require(!application::engineTagInput(plain, {}, none), "12: a stick without tags");
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: engine_tag_planning_test <tests/fixtures/mytags>\n";
        return 2;
    }
    firstSync();
    changedInRekordbox();
    changedOnThePlayer();
    renamed();
    categoriesSwapped();
    newUnderAnOldName();
    deleted();
    cutOff();
    cutOffAfterRenames();
    cutOffAndWaiting();
    lostOnThePlayer();
    notRead();
    declinedBefore();
    waitsForOneLeftOut();
    written();
    recordedOfWhatStays();
    realExports(pathFromUtf8(argv[1]));
    std::cout << "engine_tag_planning_test: ok\n";
    return 0;
}
