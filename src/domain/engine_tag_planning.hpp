// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "domain/engine_tag_tree.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/my_tags.hpp"
#include "domain/recorded_my_tags.hpp"

// What Sync after Rekordbox Export does about rekordbox's My Tags (#369):
// they go to Engine as playlists (engine_tag_tree.hpp), never back. Decided
// per track and tag, shown as one row per tag (TagEdit).
//
//   rekordbox and Engine agree            nothing
//   the record agrees with Engine         rekordbox changed it: Engine follows
//   the record agrees with rekordbox      changed on the player: kept, listed
//   not recorded, rekordbox has it        put in
//   not recorded, Engine alone has it     kept, listed as the player's
//   a save was cut off while it changed   asked: either side may be Seabass's
//     the tags (RecordedMyTags::            own half of a change
//     interrupted)
//
// Engine's side of a tag is known only where the tag's marked playlist is
// there. A tag the record has on a track and Engine has no playlist of, in a
// tree that is there otherwise: the DJ renamed, moved or deleted it on the
// player, and is asked. With no tag's playlist left at all that is one
// question for the whole folder, and a tag new in rekordbox waits for it too:
// it would make the folder again. rekordbox without a single tag, which it
// never writes itself, is one question as well.
//
// A tag without a track gets no playlist: rekordbox's own 24 would be 24
// empty ones on the player. A playlist there keeps when its last track goes.
//
// A tag's playlist is deleted unasked only when rekordbox no longer has the
// tag and every track in it is one the record knows there: a track put in on
// the player since makes it a question (decision 3b).
namespace seabass::domain
{

struct TagPlanInput
{
    // A track of rekordbox's.
    struct File
    {
        std::string path;     // from the stick's root, as rekordbox spells it
        std::string pathKey;  // as the plan's other rows name the track
        std::string filePath;    // rekordbox's, absolute
        std::string engineFile;  // Engine's row's, empty without one
        std::int64_t engineId = 0;  // Track.id, 0 for a track Engine does not have
        std::string title;
        std::int64_t place = 0;  // in rekordbox's collection
        MyTags tags;  // both files' folded: unread where they differ
        // It shares a path key with another file (#474).
        bool apart = false;
        // Read back after a save that brought its Engine row: nothing recorded
        // before is about that row (tagsToRecordAfter()).
        bool rowIsNew = false;
    };
    std::vector<File> files;
    // What each file has for tags; null: it is not there or did not read.
    std::shared_ptr<const MyTagVocabulary> exportExt;
    std::shared_ptr<const MyTagVocabulary> oneLibrary;

    // The marked playlists that count, and the tracks in each (Track.id).
    std::vector<EngineTagList> lists;
    std::map<std::int64_t, std::set<std::int64_t>> members;
    // Where a save may have renamed some of `lists` since the record was made
    // (one just read back, or one that was cut off): the name each had in the
    // record, by its id. By its name now, of two tags that swapped names each
    // would be taken for the other. One not in here was made since.
    std::optional<std::map<std::int64_t, MyTagName>> recordedAs;
    // Rows of Engine's nothing is said about: their file cannot be told, or
    // rekordbox's tags of it did not read. Never taken for the player's own.
    std::set<std::int64_t> notTold;
    // Engine's rows of tracks the record lists and rekordbox no longer has,
    // with the tags recorded: they leave with their own row.
    std::map<std::int64_t, std::set<MyTagName>> removedFromRekordbox;

    // Only of tracks the record lists.
    RecordedMyTags recorded;
    std::vector<std::string> rekordboxTopTitles;
    // Why nothing can be planned, in words for the DJ; empty: it can.
    std::string cannot;
};

// What the tags recorded are called now, by the ids they had: rekordbox keeps
// a tag's id when it is renamed or moved. The names of both files must agree
// (known()), or nothing is taken for renamed or deleted.
class TagNames
{
public:
    explicit TagNames(const TagPlanInput &input);

    bool known() const { return m_known; }
    // rekordbox's tags and categories now, in its order.
    const std::vector<MyTagName> &tags() const { return m_tags; }
    bool has(const MyTagName &tag) const { return m_now.contains(tag); }
    bool hasCategory(const std::string &category) const;
    // A tag as it was recorded or marked: its name now, or its own where
    // rekordbox no longer has it (has() then says no).
    MyTagName now(const MyTagName &was) const;
    // The same for a recorded tag: nullopt for one rekordbox deleted and then
    // gave its name to another.
    std::optional<MyTagName> recordedNow(const MyTagName &was) const;
    std::string categoryNow(const std::string &was) const;
    // For the next record.
    std::vector<RecordedMyTag> vocabulary() const { return m_vocabulary; }

private:
    bool m_known = false;
    std::vector<MyTagName> m_tags;
    std::set<MyTagName> m_now;
    std::map<MyTagName, MyTagName> m_renamed;
    std::map<std::string, std::string> m_renamedCategories;
    std::vector<RecordedMyTag> m_vocabulary;
};

// A tag's row, a renamed category's, and the row of a tag rekordbox deleted,
// by its name in Engine. All outside the record's own grammar (parseItemKey
// gives nullopt): the record keeps no value for them, only a "no" with its
// state.
std::string tagItemKey(const MyTagName &tag);
std::string tagCategoryItemKey(const std::string &categoryInEngine);
std::string deletedTagItemKey(const MyTagName &tag);
inline constexpr const char *TagFolderItemKey = "tag-folder:";
// The row that stands for the one of `key` while what it needs is left out: a
// refusal. Not under `key`, or what only goes along with that row would wait
// as well.
std::string waitingTagItemKey(const std::string &key);
bool isTagItemKey(const std::string &key);

// "My Tags/Genre/House", where Engine shows it, and what a row does there:
// "12 tracks added, 3 taken out". For a list and the command line.
std::string tagShown(const MyTagName &tag);
std::string tagEditSummary(const TagEdit &edit);
// It takes something out of Engine: none of "All the safe ones" (#570).
bool tagTakesOut(const TagEdit &edit);

// Adds the tags' rows, questions and Engine's own to `proposal`. `declined`:
// the record's (RekordboxBaseline::declined). `rekordboxTracksMissing`: the
// input's own; a track of Engine's that rekordbox does not list is then not
// said to be the player's.
void planEngineTags(const TagPlanInput &input, EngineUpdateProposal &proposal,
                    const std::map<std::string, std::string> &declined = {}, bool rekordboxTracksMissing = false);

// What the ticked rows do to the tree. `adding`: the pathKeys of the tracks
// this save brings to Engine; a track Engine lacks and that stays out is left
// out of its tags too. `newTopTitles`: the save makes or renames a playlist at
// Engine's top level. Then the tree gives way to one that takes its name, also
// when no tag is ticked. nullopt: nothing to do.
struct TagTreeWork
{
    EngineTagTreeEdits tree;
    std::vector<std::pair<MyTagName, TagMember>> add;
    std::vector<std::pair<MyTagName, TagMember>> remove;
};
std::optional<TagTreeWork> tagTreeWork(const TagPlanInput &input, const std::vector<const TagEdit *> &ticked,
                                       const std::set<std::string> &adding, bool newTopTitles);

// What both sides have after a save, for the record: Engine's tree as
// `after` (lists, members and each File::engineId read back, rekordbox's side
// as planned).
struct TagsToRecord
{
    std::map<std::string, std::set<MyTagName>> agreed;  // by File::path
    std::set<std::string> apart;                        // File::apart
    std::optional<std::vector<RecordedMyTag>> vocabulary;
    // After a cut-off save: something still differs that nobody decided about.
    // The note of that save stays, and the next Sync asks again.
    bool open = false;
    // Then, for that note: RecordedMyTags::playlists beside this record.
    std::map<std::int64_t, MyTagName> playlists;
};
// A track's line holds what was last agreed tag by tag: where rekordbox and
// Engine differ, what was recorded before, so a change the DJ left out, or one
// made on the player, is still told for what it is next time. A tag whose
// playlist still has its old name (its rename was left out) is recorded under
// that one, or the rename could not be offered again.
//
// After a cut-off save nothing recorded before counts, but for what rekordbox
// has taken out since and nobody decided about. `leftAsIs`: the item
// keys answered with Engine's side, in this Sync or before. What differs under
// one of them is recorded as rekordbox has it, and so reads as changed on the
// player from then on; what differs otherwise is `open`.
TagsToRecord tagsToRecordAfter(const TagPlanInput &after, const std::set<std::string> &leftAsIs = {});

}  // namespace seabass::domain
