// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/engine/engine_tag_tree.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>

#include <sqlite3.h>

#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/local/engine_tag_marks.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::engine
{

namespace
{

using domain::EngineListRow;
using domain::EngineTagList;
using domain::MyTagName;
using Role = EngineTagList::Role;

struct Library
{
    std::string uuid;
    std::vector<EngineListRow> rows;
};

using DatabaseHandle = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;

// The m.db under a databaseRoot, opened as it is and read-only.
class LibraryRead
{
public:
    explicit LibraryRead(const std::string &databaseRoot)
        : m_file(pathToUtf8(pathFromUtf8(databaseRoot) / "Database2" / "m.db"))
    {
        sqlite3 *handle = nullptr;
        const int opened = sqlite3_open_v2(m_file.c_str(), &handle, SQLITE_OPEN_READONLY, nullptr);
        m_db.reset(handle);
        if (opened != SQLITE_OK) {
            throw failure();
        }
        sqlite3_busy_timeout(m_db.get(), 5000);
    }

    template<typename Row>
    void each(const char *sql, const Row &row) const
    {
        sqlite3_stmt *prepared = nullptr;
        const int ready = sqlite3_prepare_v2(m_db.get(), sql, -1, &prepared, nullptr);
        const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(prepared, &sqlite3_finalize);
        if (ready != SQLITE_OK) {
            throw failure();
        }
        int step = SQLITE_ROW;
        while ((step = sqlite3_step(stmt.get())) == SQLITE_ROW) {
            row(stmt.get());
        }
        if (step != SQLITE_DONE) {
            throw failure();
        }
    }

private:
    std::runtime_error failure() const
    {
        return std::runtime_error("engine: could not read the playlists in " + m_file + ": "
                                  + (m_db ? sqlite3_errmsg(m_db.get()) : "out of memory"));
    }

    std::string m_file;
    DatabaseHandle m_db{nullptr, &sqlite3_close};
};

// Its uuid and its Playlist rows.
Library readLibrary(const std::string &databaseRoot)
{
    const LibraryRead read(databaseRoot);
    const auto text = [](sqlite3_stmt *stmt, int column) {
        const auto *t = reinterpret_cast<const char *>(sqlite3_column_text(stmt, column));
        return std::string(t ? t : "");
    };
    Library library;
    read.each("SELECT uuid FROM Information LIMIT 1;", [&](sqlite3_stmt *stmt) { library.uuid = text(stmt, 0); });
    read.each("SELECT id, parentListId, title FROM Playlist;", [&](sqlite3_stmt *stmt) {
        library.rows.push_back({sqlite3_column_int64(stmt, 0), sqlite3_column_int64(stmt, 1), text(stmt, 2)});
    });
    return library;
}

constexpr const char *RootTitle = "My Tags";

// One edit of the tree. Every step reads the rows again: they are few, and
// what the writers below left is what the next step has to go by.
class TreeWriter
{
public:
    TreeWriter(std::string databaseRoot, std::vector<EngineTagList> lists, const std::vector<std::string> &reserved)
        : m_root(std::move(databaseRoot)), m_reserved(reserved.begin(), reserved.end())
    {
        for (EngineTagList &list : lists) {
            m_lists.emplace(list.id, std::move(list));
        }
    }

    EngineTagTreeWritten run(const domain::EngineTagTreeEdits &edits)
    {
        std::vector<Placement> tags = placementsOfTags(edits);
        const auto categories = placementsOfCategories(edits);

        for (const MyTagName &tag : edits.deletedTags) {
            const auto id = find(Role::Tag, tag);
            if (!id) {
                continue;
            }
            const auto told = edits.tracksOfDeleted.find(tag);
            if (told == edits.tracksOfDeleted.end() || holdsOnly(*id, told->second)) {
                remove(*id);
                continue;
            }
            const std::string title = m_lists.at(*id).title;
            m_written.notes.push_back("\"" + title + "\" is not deleted: it holds a track that was not there when this was chosen");
            m_written.keptWithNewTracks.push_back(title);
            // Another tag that takes the name now has the only playlist for it.
            if (std::any_of(tags.begin(), tags.end(), [&](const Placement &placement) { return placement.tag == tag; })) {
                m_lists.erase(*id);
            }
        }
        // Of the deleted categories first the empty ones: their titles are
        // free for a renamed one then. The rest once its tags moved away.
        std::vector<std::int64_t> deleted;
        for (const std::string &category : edits.deletedCategories) {
            if (const auto id = find(Role::Category, {category, {}})) {
                if (hasChildren(*id)) {
                    deleted.push_back(*id);
                } else {
                    remove(*id);
                }
            }
        }

        const bool wanted = !edits.categories.empty() || !edits.tags.empty() || !tags.empty() || !categories.empty();
        if (wanted) {
            ensureRoot();
        }
        place(categories);
        // Where a renamed tag goes to, and what is to be there anyway.
        for (const std::string &category : edits.categories) {
            ensureCategory(category);
        }
        for (const Placement &tag : tags) {
            ensureCategory(tag.tag.category);
        }
        for (const MyTagName &tag : edits.tags) {
            ensureCategory(tag.category);
        }
        for (Placement &tag : tags) {
            tag.parentId = find(Role::Category, {tag.tag.category, {}}).value();
        }
        place(tags);
        for (const std::int64_t id : deleted) {
            remove(id);
        }
        for (const MyTagName &tag : edits.tags) {
            ensureTag(tag);
        }
        // An empty "My Tags" says nothing once rekordbox has none.
        if (const auto root = find(Role::Root, {}); root && !wanted && m_written.changed > 0 && !hasChildren(*root)) {
            remove(*root);
        }

        for (const auto &[id, list] : m_lists) {
            m_written.lists.push_back(list);
        }
        return std::move(m_written);
    }

private:
    // Where a playlist of the tree is to be, and for which tag.
    struct Placement
    {
        std::int64_t id = 0;
        std::int64_t parentId = 0;
        MyTagName tag;
        std::string title;
    };

    std::vector<Placement> placementsOfCategories(const domain::EngineTagTreeEdits &edits) const
    {
        std::vector<Placement> out;
        for (const auto &[from, to] : edits.renamedCategories) {
            if (const auto id = find(Role::Category, {from, {}}); id && from != to) {
                out.push_back({*id, m_lists.at(*id).parentId, {to, {}}, domain::engineTitleForTag(to)});
            }
        }
        requireOneEach(Role::Category, out, edits);
        return out;
    }

    std::vector<Placement> placementsOfTags(const domain::EngineTagTreeEdits &edits) const
    {
        std::vector<Placement> out;
        for (const auto &[from, to] : edits.renamedTags) {
            if (const auto id = find(Role::Tag, from)) {
                out.push_back({*id, 0, to, domain::engineTitleForTag(to.name)});
            }
        }
        requireOneEach(Role::Tag, out, edits);
        return out;
    }

    // Two playlists for one tag would each have half of what the DJ does with
    // it. The names are known before anything is written.
    void requireOneEach(Role role, const std::vector<Placement> &placements,
                        const domain::EngineTagTreeEdits &edits) const
    {
        std::map<std::string, std::string> renamed(edits.renamedCategories.begin(), edits.renamedCategories.end());
        std::set<MyTagName> names;
        const auto take = [&](const MyTagName &name) {
            if (!names.insert(name).second) {
                throw std::runtime_error("engine: two My Tags playlists would be the tag \"" + name.category
                                         + (role == Role::Tag ? " > " + name.name : std::string()) + "\"");
            }
        };
        std::set<std::int64_t> placed;
        for (const Placement &placement : placements) {
            placed.insert(placement.id);
            take(placement.tag);
        }
        if (placements.empty()) {
            return;
        }
        for (const auto &[id, list] : m_lists) {
            const bool goes = role == Role::Tag
                ? std::count(edits.deletedTags.begin(), edits.deletedTags.end(), list.tag) > 0
                : std::count(edits.deletedCategories.begin(), edits.deletedCategories.end(), list.tag.category) > 0;
            if (list.role != role || placed.contains(id) || goes) {
                continue;
            }
            MyTagName name = list.tag;
            if (const auto to = renamed.find(name.category); role == Role::Tag && to != renamed.end()) {
                name.category = to->second;
            }
            take(name);
        }
    }

    std::optional<std::int64_t> find(Role role, const MyTagName &tag) const
    {
        for (const auto &[id, list] : m_lists) {
            if (list.role == role && list.tag == tag) {
                return id;
            }
        }
        return std::nullopt;
    }

    bool holdsOnly(std::int64_t id, const std::set<std::int64_t> &tracks) const
    {
        const auto members = engineTagMembers({m_lists.at(id)}, m_root);
        const std::set<std::int64_t> &now = members.at(id);
        return std::includes(tracks.begin(), tracks.end(), now.begin(), now.end());
    }

    std::vector<EngineListRow> rows() const { return readLibrary(m_root).rows; }

    bool hasChildren(std::int64_t id) const
    {
        const auto all = rows();
        return std::any_of(all.begin(), all.end(), [&](const EngineListRow &row) { return row.parentId == id; });
    }

    static std::optional<std::int64_t> titled(const std::vector<EngineListRow> &rows, std::int64_t parentId,
                                              const std::string &title)
    {
        for (const EngineListRow &row : rows) {
            if (row.parentId == parentId && row.title == title) {
                return row.id;
            }
        }
        return std::nullopt;
    }

    // `title`, or what is free beside the playlist of the DJ's that has it.
    // `self`: a title of its own is free for it.
    std::string freeTitle(Role role, std::int64_t parentId, const std::string &title, std::int64_t self)
    {
        const auto all = rows();
        const std::string suffix = role == Role::Root ? "rekordbox tags" : "rekordbox tag";
        for (int n = 0;; ++n) {
            const std::string candidate =
                n == 0 ? title : title + " (" + suffix + (n == 1 ? std::string() : " " + std::to_string(n)) + ")";
            const auto holder = titled(all, parentId, candidate);
            const bool reserved = role == Role::Root && m_reserved.contains(candidate);
            if ((!holder || *holder == self) && !reserved) {
                if (n > 0) {
                    m_written.notes.push_back("the name \"" + title + "\" is taken, so the tags' playlist is \"" + candidate
                                              + "\"");
                }
                return candidate;
            }
        }
    }

    std::vector<std::string> titlesOf(std::int64_t id) const
    {
        return id == 0 ? std::vector<std::string>{} : enginePlaylistTitlesOfId(m_root, id);
    }

    void create(Role role, std::int64_t parentId, const MyTagName &tag, const std::string &name)
    {
        const std::string wanted = role == Role::Root ? name : domain::engineTitleForTag(name);
        if (wanted != name) {
            m_written.notes.push_back("the tag \"" + name + "\" is \"" + wanted + "\" in Engine, which cannot hold its name");
        }
        const std::string title = freeTitle(role, parentId, wanted, 0);
        std::vector<std::string> titles = titlesOf(parentId);
        titles.push_back(title);
        const std::int64_t id = createEnginePlaylist(m_root, titles, /*spellingMayRepeat=*/true);
        m_lists.emplace(id, EngineTagList{role, id, parentId, title, tag});
        ++m_written.changed;
    }

    void ensureRoot()
    {
        const auto root = find(Role::Root, {});
        if (!root) {
            create(Role::Root, 0, {}, RootTitle);
        } else if (m_reserved.contains(m_lists.at(*root).title)) {
            // rekordbox has a playlist of that name now, and it comes to Engine.
            place({{*root, 0, {}, RootTitle}});
            m_written.topInTheWay = m_reserved.contains(m_lists.at(*root).title) ? m_lists.at(*root).title : std::string();
        }
    }

    void ensureCategory(const std::string &category)
    {
        if (!find(Role::Category, {category, {}})) {
            create(Role::Category, find(Role::Root, {}).value(), {category, {}}, category);
        }
    }

    void ensureTag(const MyTagName &tag)
    {
        if (!find(Role::Tag, tag)) {
            create(Role::Tag, find(Role::Category, {tag.category, {}}).value(), tag, tag.name);
        }
    }

    // Gives each playlist its new title and place. One whose title another
    // still has waits for that one; two that swap go by a title in between.
    void place(std::vector<Placement> pending)
    {
        // Which tag each is for, now. A renamed category's tags go along, by
        // the name and not by the folder they are in: one a smart playlist
        // kept in its old category is no tag of that one any more.
        std::map<std::string, std::string> categories;
        for (const Placement &placement : pending) {
            EngineTagList &list = m_lists.at(placement.id);
            if (list.role == Role::Category) {
                categories.emplace(list.tag.category, placement.tag.category);
            }
            list.tag = placement.tag;
        }
        for (auto &[id, list] : m_lists) {
            if (const auto to = categories.find(list.tag.category); list.role == Role::Tag && to != categories.end()) {
                list.tag.category = to->second;
            }
        }
        std::erase_if(pending, [&](const Placement &placement) {
            const int smart = engineSmartlistsFiledUnder(m_root, placement.id);
            if (smart > 0) {
                m_written.notes.push_back("\"" + m_lists.at(placement.id).title + "\" keeps its name and its place in Engine: "
                                          + std::to_string(smart) + " smart playlist(s) in it would be lost");
            }
            return smart > 0;
        });
        while (!pending.empty()) {
            const auto all = rows();
            auto next = std::find_if(pending.begin(), pending.end(), [&](const Placement &placement) {
                const auto holder = titled(all, placement.parentId, placement.title);
                return !holder || *holder == placement.id
                    || std::none_of(pending.begin(), pending.end(),
                                    [&](const Placement &other) { return other.id == *holder; });
            });
            if (next == pending.end()) {
                // The one the first waits for: that one's turn comes with it.
                const auto holder = titled(all, pending.front().parentId, pending.front().title);
                const EngineTagList list = m_lists.at(holder.value());
                std::string between = list.title;
                do {
                    between += " (moving)";
                } while (titled(all, list.parentId, between));
                move(list.id, list.parentId, between);
                continue;
            }
            const EngineTagList list = m_lists.at(next->id);
            const std::string title = freeTitle(list.role, next->parentId, next->title, next->id);
            if (title != list.title || next->parentId != list.parentId) {
                move(next->id, next->parentId, title);
                ++m_written.changed;
            }
            pending.erase(next);
        }
    }

    void move(std::int64_t id, std::int64_t parentId, const std::string &title)
    {
        std::vector<std::string> titles = titlesOf(parentId);
        titles.push_back(title);
        renameEnginePlaylistById(m_root, id, titles, &m_written.notes, /*spellingMayRepeat=*/true);
        EngineTagList &list = m_lists.at(id);
        list.title = title;
        list.parentId = parentId;
    }

    // Deletes a playlist of the tree, or leaves it to the DJ when something of
    // theirs is in it. A category that still has tags stays as it is.
    void remove(std::int64_t id)
    {
        const EngineTagList list = m_lists.at(id);
        bool below = false;
        for (const EngineListRow &row : rows()) {
            if (row.parentId != id) {
                continue;
            }
            if (m_lists.contains(row.id)) {
                m_written.notes.push_back("the category \"" + list.title + "\" stays in Engine: it still has tags");
                return;
            }
            below = true;
        }
        if (below || engineSmartlistsFiledUnder(m_root, id) > 0) {
            m_written.notes.push_back("\"" + list.title + "\" stays in Engine as the DJ's own: a playlist of theirs is in it");
        } else {
            if (deleteEnginePlaylistById(m_root, id) > 0) {
                ++m_written.changed;
            }
        }
        m_lists.erase(id);
    }

    std::string m_root;
    std::set<std::string> m_reserved;
    std::map<std::int64_t, EngineTagList> m_lists;
    EngineTagTreeWritten m_written;
};

}  // namespace

std::set<std::int64_t> EngineTagLists::ids() const
{
    std::set<std::int64_t> out;
    for (const EngineTagList &list : lists) {
        out.insert(list.id);
    }
    return out;
}

namespace
{

// `library` is asked only where the stick has marks.
EngineTagLists tagListsBy(const std::string &engineLibraryPath, const std::function<Library()> &library, std::string *error)
{
    EngineTagLists out;
    try {
        const std::string stick = paths::stickRootForCatalogPath(engineLibraryPath);
        if (stick.empty()) {
            return out;
        }
        const domain::EngineTagMarks marks = local::readEngineTagMarks(pathFromUtf8(stick));
        if (marks.lists.empty()) {
            return out;
        }
        const Library read = library();
        out.lists = domain::tagListsThatCount(marks, read.uuid, read.rows);
        out.hidden = domain::tagListsToHide(out.lists, read.rows);
    } catch (const std::exception &e) {
        if (error) {
            *error = e.what();
        }
        return {};
    }
    return out;
}

}  // namespace

EngineTagLists engineTagLists(const std::string &engineLibraryPath, const std::string &databaseRoot, std::string *error)
{
    return tagListsBy(engineLibraryPath, [&] { return readLibrary(databaseRoot); }, error);
}

EngineTagLists engineTagListsAmong(const std::string &engineLibraryPath, const std::string &libraryUuid,
                                   const std::vector<EngineListRow> &rows, std::string *error)
{
    return tagListsBy(engineLibraryPath, [&] { return Library{libraryUuid, rows}; }, error);
}

std::vector<std::int64_t> withoutTagLists(const std::string &engineLibraryPath, const std::string &databaseRoot,
                                          std::vector<std::int64_t> ids, const std::string &named)
{
    if (ids.empty()) {
        return ids;
    }
    std::string error;
    const std::set<std::int64_t> tags = engineTagLists(engineLibraryPath, databaseRoot, &error).ids();
    if (!error.empty()) {
        throw std::runtime_error("Seabass's list of the playlists in Engine that hold the My Tags could not be read ("
                                 + error + "), so \"" + named + "\" was left as it is. Update Seabass if a newer one was "
                                   "used with this stick, or move the file Seabass/engine-my-tags.tsv off the stick.");
    }
    std::erase_if(ids, [&](std::int64_t id) { return tags.contains(id); });
    if (ids.empty()) {
        throw LeadsToTagLists("Seabass keeps rekordbox's My Tags in Engine's \"" + named
                                 + "\", so it was left as it is. Choose another name or folder. If rekordbox has a "
                                   "playlist folder of that name, run Sync after rekordbox Export first: it gives the "
                                   "tags' folder another name.");
    }
    return ids;
}

std::vector<EngineTagList> engineTagListsNow(const domain::EngineTagMarks &marks, const std::string &databaseRoot,
                                             std::string *libraryUuid)
{
    const Library library = readLibrary(databaseRoot);
    if (libraryUuid) {
        *libraryUuid = library.uuid;
    }
    return domain::tagListsThatCount(marks, library.uuid, library.rows);
}

std::map<std::int64_t, std::set<std::int64_t>> engineTagMembers(const std::vector<EngineTagList> &lists,
                                                                const std::string &databaseRoot)
{
    std::map<std::int64_t, std::set<std::int64_t>> out;
    for (const EngineTagList &list : lists) {
        if (list.role == EngineTagList::Role::Tag) {
            out[list.id];
        }
    }
    if (!out.empty()) {
        LibraryRead(databaseRoot).each("SELECT listId, trackId FROM PlaylistEntity;", [&](sqlite3_stmt *stmt) {
            if (const auto list = out.find(sqlite3_column_int64(stmt, 0)); list != out.end()) {
                list->second.insert(sqlite3_column_int64(stmt, 1));
            }
        });
    }
    return out;
}

EngineTagTreeWritten writeEngineTagTree(const std::string &databaseRoot, std::vector<EngineTagList> lists,
                                        const domain::EngineTagTreeEdits &edits)
{
    return TreeWriter(databaseRoot, std::move(lists), edits.rekordboxTopTitles).run(edits);
}

std::set<MyTagName> writeEngineTagMembers(const std::string &databaseRoot, const std::vector<EngineTagList> &lists,
                                          const std::vector<EngineTagMember> &add,
                                          const std::vector<EngineTagMember> &remove,
                                          const std::map<std::int64_t, std::int64_t> &placeOf)
{
    std::map<MyTagName, std::int64_t> idOf;
    for (const EngineTagList &list : lists) {
        if (list.role == Role::Tag) {
            idOf.emplace(list.tag, list.id);
        }
    }
    std::map<MyTagName, std::pair<std::set<std::int64_t>, std::set<std::int64_t>>> edits;  // added, removed
    for (const auto &[tag, track] : add) {
        if (!idOf.contains(tag)) {
            throw std::runtime_error("engine: the tag \"" + tag.category + " > " + tag.name + "\" has no playlist");
        }
        edits[tag].first.insert(track);
    }
    for (const auto &[tag, track] : remove) {
        if (idOf.contains(tag)) {
            edits[tag].second.insert(track);
        }
    }
    std::vector<EnginePlaylistTracks> wanted;
    std::set<MyTagName> changed;
    for (const auto &[tag, tracks] : edits) {
        const std::int64_t id = idOf.at(tag);
        const auto now = engineTrackIdsInPlaylistById(databaseRoot, id);
        auto order = domain::tagListOrder(now, tracks.second, tracks.first, placeOf);
        if (std::set(order.begin(), order.end()) != std::set(now.begin(), now.end())) {
            wanted.push_back({id, std::move(order)});
            changed.insert(tag);
        }
    }
    setEnginePlaylistTracks(databaseRoot, wanted);
    return changed;
}

}  // namespace seabass::infrastructure::engine
