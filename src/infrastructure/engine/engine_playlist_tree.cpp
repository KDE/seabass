// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/engine/engine_playlist_tree.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

#include <sqlite3.h>

#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::engine
{

namespace
{

using Clock = std::chrono::steady_clock;

// As long as every connection here waits for a lock, and how often a read
// that something other than a plain lock stopped (a journal that appeared,
// m.db replaced) starts over.
constexpr std::chrono::milliseconds WaitForWriter{5000};
constexpr int ReadsAtMost = 4;

// What a second read may find gone.
class Passing : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

bool passes(int code)
{
    const int primary = code & 0xff;
    return primary == SQLITE_BUSY || primary == SQLITE_LOCKED || primary == SQLITE_READONLY || primary == SQLITE_SCHEMA
        // A journal there that a read-only connection may not roll back.
        || primary == SQLITE_CANTOPEN;
}

// A read-only connection and its one transaction. BEGIN takes no lock: the
// first row read does, and it is held until the end, so nothing is written
// to the rows in between.
class OneRead
{
public:
    OneRead(const std::filesystem::path &file, std::chrono::milliseconds wait)
        : m_file(pathToUtf8(file))
    {
        sqlite3 *handle = nullptr;
        const int opened = sqlite3_open_v2(m_file.c_str(), &handle, SQLITE_OPEN_READONLY, nullptr);
        m_db.reset(handle);
        if (opened != SQLITE_OK) {
            fail(opened);
        }
        sqlite3_busy_timeout(m_db.get(), static_cast<int>(wait.count()));
        exec("BEGIN;");
    }

    // A transaction that only read has nothing to lose: closing ends it.
    void finish() { exec("COMMIT;"); }

    template<typename Row>
    void each(const char *sql, const Row &row)
    {
        sqlite3_stmt *prepared = nullptr;
        const int ready = sqlite3_prepare_v2(m_db.get(), sql, -1, &prepared, nullptr);
        const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(prepared, &sqlite3_finalize);
        if (ready != SQLITE_OK) {
            fail(ready);
        }
        int step = SQLITE_ROW;
        while ((step = sqlite3_step(stmt.get())) == SQLITE_ROW) {
            row(stmt.get());
        }
        if (step != SQLITE_DONE) {
            fail(step);
        }
    }

    sqlite3 *handle() const { return m_db.get(); }

private:
    void exec(const char *sql)
    {
        if (const int code = sqlite3_exec(m_db.get(), sql, nullptr, nullptr, nullptr); code != SQLITE_OK) {
            fail(code);
        }
    }

    [[noreturn]] void fail(int code) const
    {
        const std::string why = m_db ? sqlite3_errmsg(m_db.get()) : "out of memory";
        if (passes(code)) {
            throw Passing(why);
        }
        throw std::runtime_error("engine: could not read the playlists in " + m_file + ": " + why);
    }

    std::string m_file;
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> m_db{nullptr, &sqlite3_close};
};

std::string textOf(sqlite3_stmt *stmt, int column)
{
    const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(stmt, column));
    return text ? std::string(text, static_cast<std::size_t>(sqlite3_column_bytes(stmt, column))) : std::string();
}

// One row of a list Engine keeps by "the one after me", 0 after the last,
// and what the list is to hold for it.
struct Link
{
    std::int64_t id = 0;
    std::int64_t next = 0;
    std::int64_t value = 0;
};

// The values in the list's order, as libdjinterop finds it: from the last
// row back along the one that names it. Where two rows name the same one,
// the later in `links` counts, and a row the walk does not meet is left out.
//
// A list without a last row made libdjinterop read past the end of its map.
// Its order is lost, its rows are not: they come by id.
std::vector<std::int64_t> inOrder(std::vector<Link> links)
{
    std::vector<std::int64_t> out;
    std::unordered_map<std::int64_t, const Link *> before;
    for (const Link &link : links) {
        before[link.next] = &link;
    }
    if (!before.contains(0)) {
        std::sort(links.begin(), links.end(), [](const Link &a, const Link &b) { return a.id < b.id; });
        for (const Link &link : links) {
            out.push_back(link.value);
        }
        return out;
    }
    std::int64_t at = 0;
    for (auto link = before.find(at); link != before.end() && out.size() < links.size(); link = before.find(at)) {
        out.push_back(link->second->value);
        at = link->second->id;
    }
    std::reverse(out.begin(), out.end());
    return out;
}

void readChained(OneRead &db, EnginePlaylistTree &tree, PlaylistMembers members)
{
    // The order of the rows is that of the index libdjinterop's statements
    // use: it decides between two that name the same next one.
    std::map<std::int64_t, std::vector<Link>> levels;
    db.each("SELECT id, parentListId, nextListId, title FROM Playlist ORDER BY parentListId, nextListId, id;",
            [&](sqlite3_stmt *row) {
                const std::int64_t id = sqlite3_column_int64(row, 0);
                // Id 0 stands for the top level: a row of that number would
                // be its own parent.
                if (id == 0) {
                    return;
                }
                const std::int64_t parent = sqlite3_column_int64(row, 1);
                tree.nodes.emplace(id, EnginePlaylistNode{id, parent, textOf(row, 3), {}, {}});
                // NULL is no parent, not the top level.
                if (sqlite3_column_type(row, 1) != SQLITE_NULL) {
                    levels[parent].push_back({id, sqlite3_column_int64(row, 2), id});
                }
            });
    for (auto &[parent, links] : levels) {
        if (parent == 0) {
            tree.top = inOrder(std::move(links));
        } else if (const auto node = tree.nodes.find(parent); node != tree.nodes.end()) {
            node->second.children = inOrder(std::move(links));
        }
    }
    if (members == PlaylistMembers::LeaveOut) {
        return;
    }
    std::int64_t list = 0;
    std::vector<Link> links;
    const auto take = [&] {
        if (const auto node = tree.nodes.find(list); node != tree.nodes.end()) {
            node->second.trackIds = inOrder(std::move(links));
        }
        links.clear();
    };
    db.each("SELECT listId, id, nextEntityId, trackId FROM PlaylistEntity ORDER BY listId, databaseUuid, trackId, id;",
            [&](sqlite3_stmt *row) {
                if (const std::int64_t of = sqlite3_column_int64(row, 0); of != list) {
                    take();
                    list = of;
                }
                links.push_back({sqlite3_column_int64(row, 1), sqlite3_column_int64(row, 2), sqlite3_column_int64(row, 3)});
            });
    take();
}

void readFlat(OneRead &db, EnginePlaylistTree &tree, PlaylistMembers members)
{
    db.each("SELECT id, title FROM Playlist ORDER BY id;", [&](sqlite3_stmt *row) {
        const std::int64_t id = sqlite3_column_int64(row, 0);
        if (tree.nodes.emplace(id, EnginePlaylistNode{id, 0, textOf(row, 1), {}, {}}).second) {
            tree.top.push_back(id);
        }
    });
    if (members == PlaylistMembers::LeaveOut) {
        return;
    }
    db.each("SELECT playlistId, trackId FROM PlaylistTrackList ORDER BY playlistId, trackNumber;", [&](sqlite3_stmt *row) {
        if (const auto node = tree.nodes.find(sqlite3_column_int64(row, 0)); node != tree.nodes.end()) {
            node->second.trackIds.push_back(sqlite3_column_int64(row, 1));
        }
    });
}

EnginePlaylistTree readOnce(const StickDatabaseRead &read, PlaylistMembers members, std::chrono::milliseconds wait,
                            const std::function<void(sqlite3 *, const EnginePlaylistTree &)> &alongside)
{
    EnginePlaylistTree tree;
    std::error_code ec;
    // The read's own path is always Database2/m.db.
    tree.flat = !std::filesystem::exists(read.path(), ec);
    OneRead db(tree.flat ? read.root() / "m.db" : read.path(), wait);
    if (tree.flat) {
        readFlat(db, tree, members);
    } else {
        readChained(db, tree, members);
    }
    try {
        db.each("SELECT uuid FROM Information LIMIT 1;", [&](sqlite3_stmt *row) { tree.libraryUuid = textOf(row, 0); });
    } catch (const Passing &) {
        throw;
    } catch (const std::exception &) {
        // The playlists read without it; what is kept by it is not found.
    }
    if (alongside) {
        alongside(db.handle(), tree);
    }
    db.finish();
    return tree;
}

void walkFrom(const EnginePlaylistTree &tree, const std::vector<std::int64_t> &level, std::vector<std::string> &titles,
              const std::function<void(const EnginePlaylistNode &, const std::vector<std::string> &)> &visit)
{
    for (const std::int64_t id : level) {
        const EnginePlaylistNode &node = tree.nodes.at(id);
        titles.push_back(node.title);
        visit(node, titles);
        walkFrom(tree, node.children, titles, visit);
        titles.pop_back();
    }
}

}  // namespace

void EnginePlaylistTree::walk(
    const std::function<void(const EnginePlaylistNode &, const std::vector<std::string> &)> &visit) const
{
    std::vector<std::string> titles;
    walkFrom(*this, top, titles, visit);
}

std::vector<domain::EngineListRow> EnginePlaylistTree::listRows() const
{
    std::vector<domain::EngineListRow> rows;
    for (const auto &[id, node] : nodes) {
        rows.push_back({id, node.parentId, node.title});
    }
    return rows;
}

EnginePlaylistTree readEnginePlaylistTree(const StickDatabaseRead &read, PlaylistMembers members,
                                          const std::function<void(sqlite3 *, const EnginePlaylistTree &)> &alongside)
{
    const Clock::time_point until = Clock::now() + WaitForWriter;
    for (int reads = 1;; ++reads) {
        // SQLite itself waits a lock out; what is left of the time is for
        // the reads after it.
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now());
        try {
            return readOnce(read, members, std::max(left, std::chrono::milliseconds(1)), alongside);
        } catch (const Passing &e) {
            if (reads >= ReadsAtMost || Clock::now() >= until) {
                throw EnginePlaylistsBusy(std::string("the Engine Library is being written right now (") + e.what()
                                          + "); try again once that has finished");
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100 * reads));
    }
}

}  // namespace seabass::infrastructure::engine
