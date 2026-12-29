// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/engine_tag_planning.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>

namespace seabass::domain
{

namespace
{

using Role = EngineTagList::Role;

std::string counted(std::size_t n, const char *what)
{
    return std::to_string(n) + " " + what + (n == 1 ? "" : "s");
}

bool sameNames(const MyTagVocabulary &a, const MyTagVocabulary &b)
{
    const auto names = [](const MyTagVocabulary &vocabulary) {
        std::set<MyTagName> out;
        for (const auto &category : vocabulary.categories) {
            out.insert({category.name, {}});
        }
        for (const MyTag &tag : vocabulary.tags) {
            out.insert({tag.category, tag.name});
        }
        return out;
    };
    return names(a) == names(b);
}

}  // namespace

TagNames::TagNames(const TagPlanInput &input)
{
    const MyTagVocabulary *ext = input.exportExt.get();
    const MyTagVocabulary *one = input.oneLibrary.get();
    m_known = (ext || one) && (!ext || ext->complete) && (!one || one->complete) && (!ext || !one || sameNames(*ext, *one));
    const MyTagVocabulary *main = ext ? ext : one;
    if (main) {
        for (const MyTag &tag : main->tags) {
            const MyTagName name{tag.category, tag.name};
            if (m_now.insert(name).second) {
                m_tags.push_back(name);
            }
        }
    }
    if (!m_known) {
        return;
    }
    for (const auto &category : main->categories) {
        m_vocabulary.push_back({true, category.id, {category.name, {}}, std::nullopt, std::nullopt});
    }
    for (const MyTag &tag : main->tags) {
        RecordedMyTag entry{false, tag.categoryId, {tag.category, tag.name}, std::nullopt, std::nullopt};
        const auto idIn = [&](const MyTagVocabulary *vocabulary) -> std::optional<std::uint32_t> {
            if (vocabulary) {
                for (const MyTag &other : vocabulary->tags) {
                    if (other.category == tag.category && other.name == tag.name) {
                        return other.id;
                    }
                }
            }
            return std::nullopt;
        };
        entry.exportExtId = idIn(ext);
        entry.oneLibraryId = idIn(one);
        m_vocabulary.push_back(std::move(entry));
    }

    // Who the recorded ones are now. By the ids of a file that is there still;
    // two files that say different things say nothing.
    for (const RecordedMyTag &was : input.recorded.vocabulary) {
        if (was.isCategory) {
            const auto found = std::find_if(main->categories.begin(), main->categories.end(),
                                            [&](const auto &category) { return category.id == was.categoryId; });
            if (found != main->categories.end() && found->name != was.tag.category) {
                m_renamedCategories.emplace(was.tag.category, found->name);
            }
            continue;
        }
        std::set<MyTagName> names;
        const auto look = [&](const MyTagVocabulary *vocabulary, const std::optional<std::uint32_t> &id) {
            if (const MyTag *tag = vocabulary && id ? vocabulary->find(*id) : nullptr) {
                names.insert({tag->category, tag->name});
            }
        };
        look(ext, was.exportExtId);
        look(one, was.oneLibraryId);
        if (names.size() == 1 && *names.begin() != was.tag) {
            m_renamed.emplace(was.tag, *names.begin());
        }
    }
}

MyTagName TagNames::now(const MyTagName &was) const
{
    const auto renamed = m_renamed.find(was);
    return renamed == m_renamed.end() ? was : renamed->second;
}

std::optional<MyTagName> TagNames::recordedNow(const MyTagName &was) const
{
    if (!m_renamed.contains(was) && std::any_of(m_renamed.begin(), m_renamed.end(), [&](const auto &renamed) {
            return renamed.second == was;
        })) {
        return std::nullopt;
    }
    return now(was);
}

bool TagNames::hasCategory(const std::string &category) const
{
    return std::any_of(m_vocabulary.begin(), m_vocabulary.end(),
                       [&](const RecordedMyTag &entry) { return entry.isCategory && entry.tag.category == category; });
}

std::string TagNames::categoryNow(const std::string &was) const
{
    const auto renamed = m_renamedCategories.find(was);
    return renamed == m_renamedCategories.end() ? was : renamed->second;
}

namespace
{

// The length tells "A/B" > "C" from "A" > "B/C".
std::string keyWith(const char *kind, const MyTagName &tag)
{
    return kind + std::to_string(tag.category.size()) + ":" + tag.category + "/" + tag.name;
}

}  // namespace

std::string tagItemKey(const MyTagName &tag)
{
    return keyWith("tag:", tag);
}

std::string deletedTagItemKey(const MyTagName &tag)
{
    return keyWith("tag-deleted:", tag);
}

std::string tagCategoryItemKey(const std::string &categoryInEngine)
{
    return "tags:" + categoryInEngine;
}

std::string waitingTagItemKey(const std::string &key)
{
    return "tag-waits:" + key;
}

bool isTagItemKey(const std::string &key)
{
    return key.starts_with("tag:") || key.starts_with("tags:") || key.starts_with("tag-deleted:") || key.starts_with("tag-waits:")
        || key == TagFolderItemKey;
}

std::string tagShown(const MyTagName &tag)
{
    if (tag.category.empty()) {
        return "My Tags";
    }
    return "My Tags/" + tag.category + (tag.name.empty() ? std::string() : "/" + tag.name);
}

bool tagTakesOut(const TagEdit &edit)
{
    return edit.deletes || !edit.remove.empty() || std::any_of(edit.folderOf.begin(), edit.folderOf.end(), tagTakesOut);
}

std::string tagEditSummary(const TagEdit &edit)
{
    if (!edit.folderOf.empty() && edit.deletes) {
        return counted(edit.folderOf.size(), "My Tag") + " deleted, the whole folder";
    }
    if (edit.deletes) {
        return "playlist deleted, with " + counted(static_cast<std::size_t>(edit.tracksInEngine), "track") + " in it";
    }
    if (!edit.folderOf.empty()) {
        std::set<std::string> tracks;
        for (const TagEdit &tag : edit.folderOf) {
            for (const TagMember &member : tag.add) {
                tracks.insert(member.pathKey);
            }
        }
        return "folder made again, " + counted(edit.folderOf.size(), "My Tag") + " with " + counted(tracks.size(), "track");
    }
    std::string what;
    const auto say = [&](const std::string &part) { what += (what.empty() ? "" : ", ") + part; };
    if (edit.renamedFrom) {
        say("renamed from \"" + (edit.renamedFrom->category == edit.tag.category || edit.category
                                     ? (edit.category ? edit.renamedFrom->category : edit.renamedFrom->name)
                                     : edit.renamedFrom->category + "/" + edit.renamedFrom->name)
            + "\"");
    }
    if (edit.make) {
        say("new playlist");
    }
    if (!edit.add.empty()) {
        say(counted(edit.add.size(), "track") + " added");
        const auto waiting = std::count_if(edit.add.begin(), edit.add.end(), [](const TagMember &m) { return m.newInEngine; });
        if (waiting > 0) {
            what += " (" + std::to_string(waiting) + " only if ticked under new tracks too)";
        }
    }
    if (!edit.remove.empty()) {
        say(counted(edit.remove.size(), "track") + " taken out");
    }
    return what;
}

namespace
{

// The name a playlist has in the record.
MyTagName recordedAs(const TagPlanInput &input, const EngineTagList &list)
{
    if (input.recordedAs) {
        if (const auto was = input.recordedAs->find(list.id); was != input.recordedAs->end()) {
            return was->second;
        }
    }
    return list.tag;
}

bool madeSince(const TagPlanInput &input, const EngineTagList &list)
{
    return input.recordedAs && !input.recordedAs->contains(list.id);
}

// The tag a playlist is for, and the category a folder is for, by the names of
// now. One the record does not know was made under such a name.
MyTagName tagNow(const TagPlanInput &input, const TagNames &names, const EngineTagList &list)
{
    return madeSince(input, list) && names.has(list.tag) ? list.tag : names.now(recordedAs(input, list));
}
std::string categoryNow(const TagPlanInput &input, const TagNames &names, const EngineTagList &list)
{
    return madeSince(input, list) && names.hasCategory(list.tag.category)
        ? list.tag.category
        : names.categoryNow(recordedAs(input, list).category);
}

// The marked playlists by the names of now. Two for one name: the one it was
// renamed to is it, and the other is a tag rekordbox deleted.
struct ListsNow
{
    std::map<MyTagName, const EngineTagList *> tags;
    std::map<std::string, const EngineTagList *> categories;  // by Engine's names
    std::vector<const EngineTagList *> gone;  // tags rekordbox no longer has

    ListsNow(const TagPlanInput &input, const TagNames &names)
    {
        std::vector<const EngineTagList *> later;
        for (const EngineTagList &list : input.lists) {
            if (list.role == Role::Category) {
                categories.emplace(list.tag.category, &list);
            } else if (list.role == Role::Tag && tagNow(input, names, list) != list.tag) {
                if (!tags.emplace(tagNow(input, names, list), &list).second) {
                    later.push_back(&list);
                }
            } else if (list.role == Role::Tag) {
                later.push_back(&list);
            }
        }
        for (const EngineTagList *list : later) {
            if ((names.known() && !names.has(list->tag)) || !tags.emplace(list->tag, list).second) {
                gone.push_back(list);
            }
        }
    }
};

// Engine's folders that get another category's name as a whole, old name to
// new. Not one whose new name another folder keeps: its tags move, one by one.
std::map<std::string, std::string> foldersToRename(const TagPlanInput &input, const TagNames &names, const ListsNow &lists)
{
    std::map<std::string, std::string> out;
    for (const auto &[was, list] : lists.categories) {
        const std::string now = categoryNow(input, names, *list);
        const auto holder = lists.categories.find(now);
        if (now != was && (holder == lists.categories.end() || categoryNow(input, names, *holder->second) != now)) {
            out.emplace(was, now);
        }
    }
    return out;
}

// The row that takes its name off a playlist.
std::string keyThatFrees(const TagPlanInput &input, const TagNames &names, const ListsNow &lists,
                         const std::map<std::string, std::string> &folders, const EngineTagList &list)
{
    if (std::find(lists.gone.begin(), lists.gone.end(), &list) != lists.gone.end()) {
        return deletedTagItemKey(list.tag);
    }
    const MyTagName now = tagNow(input, names, list);
    const auto category = folders.find(list.tag.category);
    return category != folders.end() && category->second == now.category && list.tag.name == now.name
        ? tagCategoryItemKey(list.tag.category)
        : tagItemKey(now);
}

// The rows that must be done before a tag's playlist can be made, renamed or
// moved; none where it only goes along with its category's folder.
// `folders`: foldersToRename().
std::vector<std::string> rowsBefore(const TagPlanInput &input, const TagNames &names, const ListsNow &lists,
                                    const std::map<std::string, std::string> &folders, const MyTagName &tag)
{
    std::vector<std::string> keys;
    const auto need = [&](std::string key) {
        if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
            keys.push_back(std::move(key));
        }
    };
    const auto own = lists.tags.find(tag);
    if (own != lists.tags.end()) {
        const MyTagName &was = own->second->tag;
        const auto category = folders.find(was.category);
        const std::string then = category == folders.end() ? was.category : category->second;
        if (was == tag || (then == tag.category && was.name == tag.name)) {
            return keys;
        }
    }
    // The folder that is to be this category's, or there would be two.
    for (const auto &[was, now] : folders) {
        if (now == tag.category) {
            need(tagCategoryItemKey(was));
        }
    }
    // The playlist that has the name now goes first, or the two swap: neither
    // without the other. A new one would be taken for it.
    for (const EngineTagList &other : input.lists) {
        if (other.role == Role::Tag && other.tag == tag && (own == lists.tags.end() || other.id != own->second->id)) {
            need(keyThatFrees(input, names, lists, folders, other));
        }
    }
    // Nor into a folder that is another category's.
    if (folders.contains(tag.category)) {
        need(tagCategoryItemKey(tag.category));
    }
    return keys;
}

std::set<MyTagName> tagsOf(const TagPlanInput::File &file)
{
    std::set<MyTagName> out;
    for (const MyTag &tag : file.tags.tags) {
        out.insert({tag.category, tag.name});
    }
    return out;
}

// A file's recorded tags by the names of now; nullopt: not recorded.
std::optional<std::set<MyTagName>> recordedOf(const TagPlanInput &input, const TagNames &names, const std::string &path)
{
    const auto found = input.recorded.tagsOf.find(path);
    if (found == input.recorded.tagsOf.end()) {
        return std::nullopt;
    }
    std::set<MyTagName> out;
    for (const MyTagName &tag : found->second) {
        if (const auto now = names.recordedNow(tag)) {
            out.insert(*now);
        }
    }
    return out;
}

class Planner
{
public:
    Planner(const TagPlanInput &input, EngineUpdateProposal &proposal, const std::map<std::string, std::string> &declined,
            bool rekordboxTracksMissing)
        : m_input(input), m_proposal(proposal), m_declined(declined), m_tracksMissing(rekordboxTracksMissing),
          m_names(input), m_lists(input, m_names)
    {
    }

    void run()
    {
        // Whether Engine has a tree to have lost one of.
        const bool tree = std::any_of(m_input.lists.begin(), m_input.lists.end(),
                                      [](const EngineTagList &list) { return list.role == Role::Tag; });
        m_folderLost = !tree && std::any_of(m_input.recorded.tagsOf.begin(), m_input.recorded.tagsOf.end(),
                                            [](const auto &line) { return !line.second.empty(); });
        m_noTagsLeft = tree && m_names.known() && m_names.tags().empty();
        std::size_t unread = 0;
        for (const TagPlanInput::File &file : m_input.files) {
            if (file.engineId != 0) {
                m_files.insert(file.engineId);
            }
            if (!file.tags.read()) {
                unread += file.tags.unread() ? 1 : 0;
                continue;
            }
            const std::set<MyTagName> rekordbox = tagsOf(file);
            const auto recorded = recordedOf(m_input, m_names, file.path);
            for (const MyTagName &tag : rekordbox) {
                decide(file, tag, true, recorded, tree);
            }
            for (const auto &[tag, list] : m_lists.tags) {
                if (!rekordbox.contains(tag)) {
                    decide(file, tag, false, recorded, tree);
                }
            }
        }
        // Tracks rekordbox does not have.
        for (const auto &[tag, list] : m_lists.tags) {
            for (const std::int64_t id : membersOf(*list)) {
                if (!m_tracksMissing && !m_files.contains(id) && !m_input.notTold.contains(id) && !leaves(id, recordedAs(m_input, *list))) {
                    ++m_rows[tag].playersOwn;
                }
            }
        }
        categoriesRenamed();
        // In rekordbox's order, then what is not in its vocabulary (a file of
        // which only the tracks' tags read).
        std::vector<MyTagName> order = m_names.tags();
        for (const auto &[tag, row] : m_rows) {
            if (!m_names.has(tag)) {
                order.push_back(tag);
            }
        }
        for (const auto &[tag, list] : m_lists.tags) {
            if (!m_names.has(tag) && !m_rows.contains(tag)) {
                order.push_back(tag);
            }
        }
        for (const MyTagName &tag : order) {
            tagRow(tag);
        }
        for (const EngineTagList *list : m_lists.gone) {
            deletedRow(*list);
        }
        if (!m_folder.folderOf.empty()) {
            m_folder.header.key = TagFolderItemKey;
            m_folder.header.reason = EngineUpdateReason::OriginUnknown;
            m_folder.make = m_folderLost;
            m_folder.deletes = m_noTagsLeft;
            m_folder.header.reasonText = m_noTagsLeft
                ? "rekordbox has no My Tags on this stick any more, not even its own. Something else may have written "
                  "this export"
                : "The folder with your My Tags is no longer in Engine: it was deleted or has another name now. One you "
                  "renamed stays as it is";
            offer(std::move(m_folder), true, m_noTagsLeft ? "Delete them from Engine" : "Make it again in Engine",
                  m_noTagsLeft ? "Keep them in Engine" : "Leave it out");
        }
        holdWhatWaits();
        if (unread > 0) {
            EngineOwnItem own;
            own.header.key = "tag-kept:unread";
            own.header.reason = EngineUpdateReason::EngineOwn;
            own.header.reasonText = "The My Tags of " + counted(unread, "track")
                + " could not be read for certain, so they stay in Engine as they are. Export to this stick again from "
                  "rekordbox, then open this page again";
            own.playlistPath = tagShown({});
            own.trackCount = static_cast<int>(unread);
            m_proposal.engineOwnKept.push_back(std::move(own));
        }
    }

private:
    struct Row
    {
        std::vector<TagMember> add;
        std::vector<TagMember> remove;
        std::size_t playersOwn = 0;      // put in on the player
        std::size_t playersRemoved = 0;  // taken out there
        bool unrecorded = false;  // an add nothing is recorded about
        bool lost = false;        // the player no longer has its playlist
    };

    const std::set<std::int64_t> &membersOf(const EngineTagList &list) const
    {
        static const std::set<std::int64_t> none;
        const auto found = m_input.members.find(list.id);
        return found == m_input.members.end() ? none : found->second;
    }

    bool leaves(std::int64_t id, const MyTagName &tag) const
    {
        const auto found = m_input.removedFromRekordbox.find(id);
        return found != m_input.removedFromRekordbox.end() && found->second.contains(tag);
    }

    static TagMember memberOf(const TagPlanInput::File &file)
    {
        return {file.engineFile.empty() ? file.filePath : file.engineFile, file.title, file.pathKey, file.engineId == 0,
                file.place};
    }

    void decide(const TagPlanInput::File &file, const MyTagName &tag, bool rekordbox,
                const std::optional<std::set<MyTagName>> &recorded, bool tree)
    {
        const auto list = m_lists.tags.find(tag);
        const bool there = list != m_lists.tags.end();
        const bool engine = there && file.engineId != 0 && membersOf(*list->second).contains(file.engineId);
        if (rekordbox == engine) {
            return;
        }
        const bool was = recorded && recorded->contains(tag);
        Row &row = m_rows[tag];
        if (m_input.recorded.interrupted) {
            (rekordbox ? row.add : row.remove).push_back(memberOf(file));
            return;
        }
        if (rekordbox) {
            if (there && was && file.engineId != 0) {
                ++row.playersRemoved;
                return;
            }
            row.lost = row.lost || (!there && was && tree);
            row.unrecorded = row.unrecorded || !recorded;
            row.add.push_back(memberOf(file));
        } else if (was) {
            row.remove.push_back(memberOf(file));
        } else {
            ++row.playersOwn;
        }
    }

    // A category's folder is one row; its tags' rows need it.
    void categoriesRenamed()
    {
        m_categoryRows = foldersToRename(m_input, m_names, m_lists);
        for (const auto &[was, now] : m_categoryRows) {
            TagEdit edit;
            edit.category = true;
            edit.tag = {now, {}};
            edit.renamedFrom = MyTagName{was, {}};
            edit.header.key = tagCategoryItemKey(was);
            edit.header.reason = EngineUpdateReason::RekordboxRenamed;
            edit.header.reasonText = "rekordbox renamed this My Tag category";
            if (m_lists.categories.contains(now)) {
                edit.header.dependsOn.push_back(tagCategoryItemKey(now));
                m_needsName[edit.header.key].push_back(tagCategoryItemKey(now));
            }
            offer(std::move(edit), m_input.recorded.interrupted, "Rename it in Engine", "Keep Engine's name");
        }
    }

    void tagRow(const MyTagName &tag)
    {
        const auto found = m_rows.find(tag);
        Row row = found == m_rows.end() ? Row{} : found->second;
        const auto list = m_lists.tags.find(tag);
        TagEdit edit;
        edit.tag = tag;
        edit.header.key = tagItemKey(tag);
        edit.make = list == m_lists.tags.end();
        if (!edit.make) {
            const MyTagName &was = list->second->tag;
            const auto category = m_categoryRows.find(was.category);
            const bool alongWithIt = category != m_categoryRows.end() && category->second == tag.category;
            if (alongWithIt) {
                edit.header.dependsOn.push_back(tagCategoryItemKey(was.category));
            }
            if (was != tag && !(alongWithIt && was.name == tag.name)) {
                edit.renamedFrom = was;
            }
        }
        if (const auto keys = rowsBefore(m_input, m_names, m_lists, m_categoryRows, tag); !keys.empty()) {
            m_needsName[edit.header.key] = keys;
            for (const std::string &key : keys) {
                auto &needs = edit.header.dependsOn;
                if (std::find(needs.begin(), needs.end(), key) == needs.end()) {
                    needs.push_back(key);
                }
            }
        }
        const std::size_t playersOwn = row.playersOwn;
        const std::size_t playersRemoved = row.playersRemoved;
        edit.add = std::move(row.add);
        edit.remove = std::move(row.remove);
        if (m_folderLost && !edit.add.empty()) {
            m_folder.folderOf.push_back(std::move(edit));
        } else if (!edit.add.empty() || !edit.remove.empty() || edit.renamedFrom) {
            const bool ask = m_input.recorded.interrupted || row.lost;
            if (m_input.recorded.interrupted) {
                edit.header.reason = EngineUpdateReason::OriginUnknown;
                edit.header.reasonText = "A save that changed the My Tags was cut off, so Seabass cannot tell which "
                                         "side changed this since";
            } else if (row.lost) {
                edit.header.reason = EngineUpdateReason::OriginUnknown;
                edit.header.reasonText = "Engine had a playlist for this My Tag, which is gone or has another name or "
                                         "folder now. One you renamed or moved on the player stays as it is either way";
            } else if (row.unrecorded) {
                edit.header.reason = EngineUpdateReason::NoBaselineAddition;
                edit.header.reasonText = "rekordbox has this My Tag on tracks Engine does not have it on";
            } else {
                edit.header.reason = EngineUpdateReason::RekordboxChanged;
                edit.header.reasonText = "This My Tag was changed in rekordbox";
            }
            const bool lost = row.lost;
            offer(std::move(edit), ask, lost ? "Make it again in Engine" : "Take rekordbox's",
                  lost ? "Leave it out" : "Keep Engine's");
        }
        if (playersOwn + playersRemoved > 0) {
            EngineOwnItem own;
            own.header.key = keyWith("tag-kept:", tag);
            own.header.reason = EngineUpdateReason::EngineOwn;
            std::string what;
            if (playersOwn > 0) {
                what = counted(playersOwn, "track") + " put in";
            }
            if (playersRemoved > 0) {
                what += (what.empty() ? "" : ", ") + counted(playersRemoved, "track") + " taken out";
            }
            own.header.reasonText = "Changed on the player: " + what
                + ". rekordbox does not know of it, and Engine keeps it. To have it in rekordbox too, change the My Tag "
                  "there";
            own.playlistPath = tagShown(tag);
            own.trackCount = static_cast<int>(playersOwn + playersRemoved);
            m_proposal.engineOwnKept.push_back(std::move(own));
        }
    }

    void deletedRow(const EngineTagList &list)
    {
        const std::set<std::int64_t> &members = membersOf(list);
        // Each of its tracks must be one both sides had in it.
        std::set<std::int64_t> recorded;
        for (const TagPlanInput::File &file : m_input.files) {
            const auto was = m_input.recorded.tagsOf.find(file.path);
            if (file.engineId != 0 && was != m_input.recorded.tagsOf.end() && was->second.contains(recordedAs(m_input, list))) {
                recorded.insert(file.engineId);
            }
        }
        const bool known = !m_input.recorded.interrupted
            && std::all_of(members.begin(), members.end(),
                           [&](std::int64_t id) { return recorded.contains(id) || leaves(id, recordedAs(m_input, list)); });
        TagEdit edit;
        edit.tag = list.tag;
        edit.deletes = true;
        edit.tracksInEngine = static_cast<int>(members.size());
        edit.engineIds.assign(members.begin(), members.end());
        edit.header.key = deletedTagItemKey(list.tag);
        edit.header.reason = known ? EngineUpdateReason::RekordboxRemoved : EngineUpdateReason::OriginUnknown;
        edit.header.reasonText = known ? "rekordbox no longer has this My Tag"
                                       : "rekordbox no longer has this My Tag, and its playlist in Engine has tracks that "
                                         "may have been put in on the player";
        if (m_noTagsLeft) {
            m_folder.folderOf.push_back(std::move(edit));
            return;
        }
        offer(std::move(edit), !known, "Delete its playlist from Engine", "Keep it in Engine");
    }

    static std::string stateOf(const TagEdit &edit)
    {
        std::string state = edit.deletes ? "deleted" : edit.make ? "make" : "change";
        if (edit.renamedFrom) {
            state += "\nfrom " + tagItemKey(*edit.renamedFrom);
        }
        if (edit.deletes) {
            state += "\n" + std::to_string(edit.tracksInEngine);
        }
        const auto each = [&](char sign, const std::vector<TagMember> &members) {
            std::set<std::string> keys;
            for (const TagMember &member : members) {
                keys.insert(member.pathKey);
            }
            for (const std::string &key : keys) {
                state += std::string("\n") + sign + key;
            }
        };
        each('+', edit.add);
        each('-', edit.remove);
        for (const TagEdit &tag : edit.folderOf) {
            state += "\n" + tag.header.key + "\n" + stateOf(tag);
        }
        return engineUpdateStateHash(state);
    }

    void offer(TagEdit edit, bool ask, const char *rekordboxSide, const char *engineSide)
    {
        edit.header.rekordboxState = stateOf(edit);
        const auto declined = m_declined.find(edit.header.key);
        if (declined != m_declined.end() && declined->second == edit.header.rekordboxState) {
            m_proposal.declinedSuppressed.push_back(edit.header.key);
            ++m_proposal.declinedBefore;
            if (!ask) {
                m_proposal.keptOut.push_back(edit.header.key);
            }
            m_leftOut.emplace(edit.header.key, LeftOut{whatItDoes(edit), edit.category, !ask});
            return;
        }
        edit.header.checkedByDefault = true;
        if (!ask) {
            m_proposal.tags.push_back(std::move(edit));
            return;
        }
        EngineUpdateConflict question;
        question.header = edit.header;
        question.header.conflict = true;
        question.header.checkedByDefault = false;
        question.rekordboxSide = rekordboxSide;
        question.engineSide = engineSide;
        question.rekordboxChoice.push_back(std::move(edit));
        m_proposal.conflicts.push_back(std::move(question));
    }

    // A change of name or a deletion, as the row that waits for it names it.
    static std::string whatItDoes(const TagEdit &edit)
    {
        const auto quoted = [](const std::string &name) { return "\"" + name + "\""; };
        if (edit.deletes) {
            return "the deletion of " + quoted(edit.tag.name);
        }
        if (!edit.renamedFrom) {
            return "the change to " + quoted(edit.tag.name);
        }
        const MyTagName &was = *edit.renamedFrom;
        if (edit.category) {
            return "the change of name of the category " + quoted(was.category) + " to " + quoted(edit.tag.category);
        }
        return was.category == edit.tag.category
            ? "the change of name of " + quoted(was.name) + " to " + quoted(edit.tag.name)
            : "the move of " + quoted(was.category + "/" + was.name) + " to " + quoted(edit.tag.category + "/" + edit.tag.name);
    }

    // A row whose name is still another's, by a row left out, would do nothing
    // when ticked, and one for a category whose change of name was left out
    // would make that a second folder. It says what it waits for instead, with
    // nothing to tick.
    void holdWhatWaits()
    {
        std::map<std::string, LeftOut> waits = m_leftOut;
        const auto held = [&](const TagEdit &edit) -> std::optional<EngineUpdateConflict> {
            const auto needs = m_needsName.find(edit.header.key);
            if (needs == m_needsName.end()) {
                return std::nullopt;
            }
            for (const std::string &key : needs->second) {
                const auto found = waits.find(key);
                if (found == waits.end()) {
                    continue;
                }
                const LeftOut cause = found->second;
                waits.emplace(edit.header.key, cause);
                EngineUpdateConflict refusal;
                refusal.header.key = waitingTagItemKey(edit.header.key);
                refusal.header.conflict = true;
                refusal.header.reason = edit.header.reason;
                refusal.header.rekordboxState = edit.header.rekordboxState;
                refusal.header.reasonText = "Waits for " + cause.what
                    + (cause.canBeShown
                           ? std::string(", which you left out. Show it again to ") + (edit.make ? "add this My Tag" : "change this one too")
                           : ", which you decided against. To have this in Engine, give "
                               + std::string(edit.category ? "this category" : cause.category ? "the category of this My Tag" : "this My Tag")
                               + " another name in rekordbox");
                refusal.pathKey = tagShown(edit.tag);
                return refusal;
            }
            return std::nullopt;
        };
        // One that waits holds up what needs its name in turn.
        for (bool again = !waits.empty(); again;) {
            again = false;
            for (auto edit = m_proposal.tags.begin(); edit != m_proposal.tags.end();) {
                if (auto refusal = held(*edit)) {
                    m_proposal.conflicts.push_back(std::move(*refusal));
                    edit = m_proposal.tags.erase(edit);
                    again = true;
                } else {
                    ++edit;
                }
            }
            for (EngineUpdateConflict &question : m_proposal.conflicts) {
                const auto *edit = question.rekordboxChoice.empty() ? nullptr : std::get_if<TagEdit>(&question.rekordboxChoice.front());
                if (auto refusal = edit != nullptr ? held(*edit) : std::nullopt) {
                    question = std::move(*refusal);
                    again = true;
                }
            }
        }
    }

    // A row not offered, for the DJ said no to it.
    struct LeftOut
    {
        std::string what;
        bool category = false;
        bool canBeShown = false;  // "Leave Out"; a question's answer is not shown again
    };

    const TagPlanInput &m_input;
    EngineUpdateProposal &m_proposal;
    const std::map<std::string, std::string> &m_declined;
    bool m_tracksMissing = false;
    TagNames m_names;
    ListsNow m_lists;
    std::set<std::int64_t> m_files;  // Engine's rows of rekordbox's tracks
    std::map<MyTagName, Row> m_rows;
    std::map<std::string, std::string> m_categoryRows;  // renamed as a whole, old name to new
    // By a row's key: the rows that free the name or the folder it takes, or
    // give the folder its name.
    std::map<std::string, std::vector<std::string>> m_needsName;
    std::map<std::string, LeftOut> m_leftOut;  // by the row's key
    bool m_folderLost = false;  // the record has tags, Engine no tag's playlist
    bool m_noTagsLeft = false;  // the other way round: rekordbox has no tag at all
    TagEdit m_folder;
};

}  // namespace

void planEngineTags(const TagPlanInput &input, EngineUpdateProposal &proposal,
                    const std::map<std::string, std::string> &declined, bool rekordboxTracksMissing)
{
    if (!input.cannot.empty()) {
        EngineUpdateConflict refusal;
        refusal.header.key = "tags:";
        refusal.header.conflict = true;
        refusal.header.reason = EngineUpdateReason::OriginUnknown;
        refusal.header.reasonText = input.cannot;
        refusal.pathKey = "My Tags";
        proposal.conflicts.push_back(std::move(refusal));
        return;
    }
    Planner(input, proposal, declined, rekordboxTracksMissing).run();
}

std::optional<TagTreeWork> tagTreeWork(const TagPlanInput &input, const std::vector<const TagEdit *> &rows,
                                       const std::set<std::string> &adding, bool newTopTitles)
{
    std::vector<const TagEdit *> ticked;
    for (const TagEdit *row : rows) {
        if (row->folderOf.empty()) {
            ticked.push_back(row);
        }
        for (const TagEdit &tag : row->folderOf) {
            ticked.push_back(&tag);
        }
    }
    TagTreeWork work;
    work.tree.rekordboxTopTitles = input.rekordboxTopTitles;
    // Renames and new playlists whose name another one keeps are left out:
    // that one's own row was, and one playlist would have the tracks of two
    // tags. So are those that go to a folder which is another category's, or
    // to a category whose folder has its old name still.
    const TagNames names(input);
    const ListsNow lists(input, names);
    std::map<std::string, std::string> categories;
    std::set<MyTagName> deleted;
    std::map<MyTagName, MyTagName> moved;
    for (const TagEdit *edit : ticked) {
        if (edit->category) {
            categories.emplace(edit->renamedFrom->category, edit->tag.category);
        } else if (edit->deletes) {
            deleted.insert(edit->tag);
            auto &told = work.tree.tracksOfDeleted[edit->tag];
            for (const EngineTagList &list : input.lists) {
                const auto members = input.members.find(list.id);
                if (list.role == Role::Tag && list.tag == edit->tag && members != input.members.end()) {
                    told = members->second;
                }
            }
        } else if (edit->renamedFrom) {
            moved.emplace(*edit->renamedFrom, edit->tag);
        }
    }
    const std::map<std::string, std::string> folders = foldersToRename(input, names, lists);
    const auto folderNotReady = [&](const MyTagName &tag) {
        return std::any_of(folders.begin(), folders.end(), [&](const auto &rename) {
            return (rename.first == tag.category || rename.second == tag.category) && !categories.contains(rename.first);
        });
    };
    for (bool again = true; again;) {
        again = std::erase_if(categories, [&](const auto &rename) {
            return !categories.contains(rename.second) && std::any_of(input.lists.begin(), input.lists.end(), [&](const auto &list) {
                return list.role == Role::Category && list.tag.category == rename.second;
            });
        }) > 0;
        again = std::erase_if(moved, [&](const auto &rename) {
            return folderNotReady(rename.second)
                || (!moved.contains(rename.second) && !deleted.contains(rename.second)
                    && std::any_of(input.lists.begin(), input.lists.end(), [&](const auto &list) {
                           return list.role == Role::Tag && list.tag == rename.second && !categories.contains(list.tag.category);
                       }));
        }) > 0 || again;
    }
    work.tree.renamedCategories.assign(categories.begin(), categories.end());
    work.tree.renamedTags.assign(moved.begin(), moved.end());
    work.tree.deletedTags.assign(deleted.begin(), deleted.end());
    // What a playlist is called once those are done.
    const auto listThen = [&](const EngineTagList &list) {
        MyTagName then = list.tag;
        if (const auto to = moved.find(then); to != moved.end()) {
            return to->second;
        }
        if (const auto category = categories.find(then.category); category != categories.end()) {
            then.category = category->second;
        }
        return then;
    };
    std::set<MyTagName> taken;
    for (const EngineTagList &list : input.lists) {
        if (list.role == Role::Tag && !deleted.contains(list.tag)) {
            taken.insert(listThen(list));
        }
    }
    for (const TagEdit *edit : ticked) {
        if (edit->category || edit->deletes) {
            continue;
        }
        if (edit->make && (taken.contains(edit->tag) || folderNotReady(edit->tag))) {
            continue;
        }
        const auto own = lists.tags.find(edit->tag);
        const MyTagName tag = own == lists.tags.end() ? edit->tag : listThen(*own->second);
        std::size_t added = 0;
        for (const TagMember &member : edit->add) {
            if (!member.newInEngine || adding.contains(member.pathKey)) {
                work.add.emplace_back(tag, member);
                ++added;
            }
        }
        for (const TagMember &member : edit->remove) {
            work.remove.emplace_back(tag, member);
        }
        if (edit->make && added > 0) {
            work.tree.tags.push_back(tag);
        }
    }
    // The categories left without a tag by this go too; one that was empty
    // before is left alone.
    std::map<std::string, std::pair<int, int>> tagsIn;  // by Engine's name: before, after
    std::set<std::string> gets;
    for (const EngineTagList &list : input.lists) {
        if (list.role != Role::Tag) {
            continue;
        }
        auto &[before, after] = tagsIn[list.tag.category];
        ++before;
        if (deleted.contains(list.tag)) {
            continue;
        }
        const auto to = moved.find(list.tag);
        const auto category = categories.find(list.tag.category);
        const std::string stays = category == categories.end() ? list.tag.category : category->second;
        if (to == moved.end() || to->second.category == stays) {
            ++after;
        } else {
            gets.insert(to->second.category);
        }
    }
    for (const MyTagName &tag : work.tree.tags) {
        gets.insert(tag.category);
    }
    bool givesWay = false;
    for (const EngineTagList &list : input.lists) {
        if (list.role == Role::Root) {
            givesWay = newTopTitles
                && std::count(input.rekordboxTopTitles.begin(), input.rekordboxTopTitles.end(), list.title) > 0;
        }
        if (list.role != Role::Category) {
            continue;
        }
        const auto renamed = categories.find(list.tag.category);
        const std::string name = renamed == categories.end() ? list.tag.category : renamed->second;
        const auto found = tagsIn.find(list.tag.category);
        if (found != tagsIn.end() && found->second.first > 0 && found->second.second == 0 && !gets.contains(name)
            && renamed == categories.end()) {
            work.tree.deletedCategories.push_back(list.tag.category);
        } else {
            // Named so that the top is looked at too.
            work.tree.categories.push_back(name);
        }
    }
    if (work.add.empty() && work.remove.empty() && work.tree.tags.empty() && work.tree.renamedTags.empty()
        && work.tree.renamedCategories.empty() && work.tree.deletedTags.empty() && !givesWay) {
        return std::nullopt;
    }
    return work;
}

TagsToRecord tagsToRecordAfter(const TagPlanInput &after, const std::set<std::string> &leftAsIs)
{
    TagsToRecord out;
    const TagNames names(after);
    const ListsNow lists(after, names);
    // After a cut-off save, what waits for a row the DJ decided against has no
    // answer to give (Planner::holdWhatWaits), so it is not open: the note
    // would stay for good. By the rows' keys.
    std::set<std::string> waiting;
    const auto stays = [&](const std::string &key) { return leftAsIs.contains(key) || waiting.contains(key); };
    if (after.recorded.interrupted) {
        const std::map<std::string, std::string> folders = foldersToRename(after, names, lists);
        std::vector<MyTagName> tags = names.tags();
        for (const auto &[tag, list] : lists.tags) {
            tags.push_back(tag);
        }
        for (std::size_t before = 1, now = 0; before != now; now = waiting.size()) {
            before = waiting.size();
            for (const auto &[was, name] : folders) {
                if (lists.categories.contains(name) && stays(tagCategoryItemKey(name))) {
                    waiting.insert(tagCategoryItemKey(was));
                }
            }
            for (const MyTagName &tag : tags) {
                const auto keys = rowsBefore(after, names, lists, folders, tag);
                if (std::any_of(keys.begin(), keys.end(), stays)) {
                    waiting.insert(tagItemKey(tag));
                }
            }
        }
    }
    const auto decided = [&](const MyTagName &tag) {
        return stays(tagItemKey(tag)) || (lists.tags.empty() && leftAsIs.contains(TagFolderItemKey));
    };
    if (after.recorded.interrupted) {
        out.open = std::any_of(lists.tags.begin(), lists.tags.end(), [&](const auto &entry) {
            const auto &[tag, list] = entry;
            return tag != list->tag && !decided(tag) && !stays(tagCategoryItemKey(list->tag.category));
        });
    }
    // Under the old name while the playlist has it.
    const auto recordedName = [&](const MyTagName &tag) {
        const auto list = lists.tags.find(tag);
        return list == lists.tags.end() ? tag : list->second->tag;
    };
    // rekordbox without any tag while Engine has some: the ones recorded stay.
    if (names.known() && (!names.tags().empty() || lists.gone.empty())) {
        out.vocabulary = names.vocabulary();
        const auto isFor = [&](const EngineTagList &list, const std::string &category) {
            return categoryNow(after, names, list) == category;
        };
        // One Engine has nothing for, while its name is on another's there
        // still: it cannot be recorded beside that one.
        std::erase_if(*out.vocabulary, [&](const RecordedMyTag &entry) {
            if (entry.isCategory) {
                const std::string &category = entry.tag.category;
                return lists.categories.contains(category)
                    && std::none_of(lists.categories.begin(), lists.categories.end(),
                                    [&](const auto &folder) { return isFor(*folder.second, category); });
            }
            return !lists.tags.contains(entry.tag)
                && std::any_of(after.lists.begin(), after.lists.end(), [&](const EngineTagList &list) {
                       return list.role == Role::Tag && list.tag == entry.tag;
                   });
        });
        for (RecordedMyTag &entry : *out.vocabulary) {
            if (!entry.isCategory) {
                entry.tag = recordedName(entry.tag);
                continue;
            }
            const std::string category = entry.tag.category;
            if (const auto own = lists.categories.find(category); own != lists.categories.end() && isFor(*own->second, category)) {
                continue;
            }
            for (const auto &[was, list] : lists.categories) {
                if (isFor(*list, category)) {
                    entry.tag.category = was;
                    break;
                }
            }
        }
    }
    for (const TagPlanInput::File &file : after.files) {
        if (file.apart) {
            out.apart.insert(file.path);
        }
        if (!file.tags.read() || file.engineId == 0) {
            continue;
        }
        const auto holds = [&](const EngineTagList &list) {
            const auto members = after.members.find(list.id);
            return members != after.members.end() && members->second.contains(file.engineId);
        };
        const std::set<MyTagName> rekordbox = tagsOf(file);
        std::set<MyTagName> engine;
        for (const auto &[tag, list] : lists.tags) {
            if (holds(*list)) {
                engine.insert(tag);
            }
        }
        const auto was = after.recorded.tagsOf.find(file.path);
        const bool recorded = was != after.recorded.tagsOf.end() && !after.recorded.interrupted && !file.rowIsNew;
        std::set<MyTagName> before;
        if (after.recorded.interrupted) {
            // To take out, and nobody decided it: recorded still, or it would
            // read as put in on the player once this save is over.
            std::set<MyTagName> toTakeOut = recordedOf(after, names, file.path).value_or(std::set<MyTagName>{});
            std::erase_if(toTakeOut, [&](const MyTagName &tag) {
                return rekordbox.contains(tag) || !engine.contains(tag) || leftAsIs.contains(tagItemKey(tag));
            });
            std::set<MyTagName> differ;
            std::set_symmetric_difference(rekordbox.begin(), rekordbox.end(), engine.begin(), engine.end(),
                                          std::inserter(differ, differ.end()));
            if (!std::all_of(differ.begin(), differ.end(), decided)) {
                out.open = true;
                for (const MyTagName &tag : toTakeOut) {
                    out.agreed[file.path].insert(recordedName(tag));
                }
                continue;
            }
            before = rekordbox;
            // Nobody decided these: not recorded, they are offered once what
            // they wait for is done.
            std::erase_if(before, [&](const MyTagName &tag) {
                return waiting.contains(tagItemKey(tag)) && !leftAsIs.contains(tagItemKey(tag));
            });
            before.insert(toTakeOut.begin(), toTakeOut.end());
        } else if (recorded) {
            before = *recordedOf(after, names, file.path);
        }
        std::set<MyTagName> &line = out.agreed[file.path];
        std::set<MyTagName> all = rekordbox;
        all.insert(engine.begin(), engine.end());
        for (const MyTagName &tag : all) {
            const bool here = rekordbox.contains(tag);
            const bool there = engine.contains(tag);
            if (here == there ? here : before.contains(tag)) {
                line.insert(recordedName(tag));
            }
        }
        // A deleted tag whose playlist was left: still what both had.
        for (const EngineTagList *list : lists.gone) {
            if (recorded && was->second.contains(recordedAs(after, *list)) && holds(*list)) {
                line.insert(list->tag);
            }
        }
    }
    if (out.open) {
        for (const EngineTagList &list : after.lists) {
            // The vocabulary above has Engine's names, the one kept its own.
            if (list.role != Role::Root && (out.vocabulary || !madeSince(after, list))) {
                out.playlists.emplace(list.id, out.vocabulary ? list.tag : recordedAs(after, list));
            }
        }
    }
    return out;
}

}  // namespace seabass::domain
