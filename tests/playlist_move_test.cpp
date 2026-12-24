// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Moving a playlist or folder, and creating a folder, through the real save
// loop on a stick holding the same tree in rekordbox's export.pdb (from
// tests/fixtures/pdb_playlist_tree/3-folder.pdb), OneLibrary and Engine:
//
//   Q1 (a01..a05)
//   F1/            F1A (b01, c01), F1B (a02)
//   P2 (a03)
//   F2/            empty folder (in Engine: an empty playlist)
//   P3             empty playlist
//
// After every save each library is read back with its own reader (kaitai
// for export.pdb, a copy of exportLibrary.db for OneLibrary, m.db's rows
// and libdjinterop for Engine) into path -> {place among siblings, folder,
// entries}, and compared in full with what the move should give: the order
// of both levels, the parent, the moved playlist's entries, every other
// playlist. A refusal or a failed write leaves all three as they were.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/local/engine_folder_marks.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

// After the project's headers: sqlcipher_dyn.hpp (through the OneLibrary
// writer) declares names sqlite3.h defines as macros.
#include <sqlite3.h>

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

int g_failures = 0;

void check(bool holds, const std::string &what)
{
    if (!holds) {
        ++g_failures;
        std::cerr << "FAILED: " << what << "\n";
    }
}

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

struct Node
{
    int index = 0;  // place among its siblings, 0 first
    bool folder = false;
    std::vector<std::int64_t> entries;
    bool operator==(const Node &o) const
    {
        return index == o.index && folder == o.folder && entries == o.entries;
    }
};
using Snapshot = std::map<std::string, Node>;

std::string parentOf(const std::string &path)
{
    const size_t slash = path.rfind('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

std::string show(const Snapshot &s)
{
    std::map<std::string, std::vector<std::pair<int, std::string>>> levels;
    for (const auto &[path, node] : s) {
        levels[parentOf(path)].push_back({node.index, path});
    }
    std::string out;
    for (auto &[parent, kids] : levels) {
        std::sort(kids.begin(), kids.end());
        out += "  [" + (parent.empty() ? std::string("top") : parent) + "]";
        for (const auto &[index, path] : kids) {
            const Node &n = s.at(path);
            out += " " + std::to_string(index) + ":" + path.substr(parent.empty() ? 0 : parent.size() + 1)
                   + (n.folder ? "/" : "") + "(";
            for (size_t i = 0; i < n.entries.size(); ++i) {
                out += (i ? "," : "") + std::to_string(n.entries[i]);
            }
            out += ")";
        }
        out += "\n";
    }
    return out;
}

void same(const Snapshot &got, const Snapshot &want, const std::string &what)
{
    if (got != want) {
        ++g_failures;
        std::cerr << "FAILED: " << what << "\n got:\n" << show(got) << " want:\n" << show(want);
    }
}

// Siblings grouped by parent path, in their stored order.
std::map<std::string, std::vector<std::string>> levelsOf(const Snapshot &s)
{
    std::map<std::string, std::vector<std::pair<int, std::string>>> sorted;
    for (const auto &[path, node] : s) {
        sorted[parentOf(path)].push_back({node.index, path});
    }
    std::map<std::string, std::vector<std::string>> out;
    for (auto &[parent, kids] : sorted) {
        std::sort(kids.begin(), kids.end());
        for (const auto &k : kids) {
            out[parent].push_back(k.second);
        }
    }
    return out;
}

// What moving `node` into `parent` ("" the top level), before the sibling
// `before` ("" last), should leave: both levels renumbered from 0, the node
// and everything under it under the new path, nothing else changed.
Snapshot moved(const Snapshot &s, const std::string &node, const std::string &parent, const std::string &before)
{
    auto levels = levelsOf(s);
    auto &from = levels[parentOf(node)];
    const auto it = std::find(from.begin(), from.end(), node);
    if (it == from.end()) {
        // Not there to move: the expectation cannot match what was read.
        Snapshot out = s;
        out["<" + node + " was not there to move>"] = Node{};
        return out;
    }
    from.erase(it);
    auto &to = levels[parent];
    const std::string beforePath = before.empty() ? "" : (parent.empty() ? before : parent + "/" + before);
    auto at = before.empty() ? to.end() : std::find(to.begin(), to.end(), beforePath);
    to.insert(at, node);
    const std::string leaf = node.substr(parentOf(node).empty() ? 0 : parentOf(node).size() + 1);
    const std::string newPath = parent.empty() ? leaf : parent + "/" + leaf;
    const auto rename = [&](const std::string &p) {
        if (p == node) {
            return newPath;
        }
        if (p.compare(0, node.size() + 1, node + "/") == 0) {
            return newPath + p.substr(node.size());
        }
        return p;
    };
    Snapshot out;
    for (const auto &[lvl, kids] : levels) {
        for (size_t i = 0; i < kids.size(); ++i) {
            Node n = s.at(kids[i]);
            n.index = static_cast<int>(i);
            out[rename(kids[i])] = n;
        }
    }
    return out;
}

// A new folder last at the top level.
Snapshot created(const Snapshot &s, const std::string &name, bool folderFlag)
{
    Snapshot out = s;
    int top = 0;
    for (const auto &[path, node] : s) {
        top += parentOf(path).empty() ? 1 : 0;
    }
    out[name] = Node{top, folderFlag, {}};
    return out;
}

// A new folder last inside the folder `parent` ("" the top level).
Snapshot createdIn(const Snapshot &s, const std::string &parent, const std::string &name, bool folderFlag)
{
    if (parent.empty()) {
        return created(s, name, folderFlag);
    }
    Snapshot out = s;
    int kids = 0;
    for (const auto &[path, node] : s) {
        kids += parentOf(path) == parent ? 1 : 0;
    }
    out[parent + "/" + name] = Node{kids, folderFlag, {}};
    return out;
}

// The node at `path` and everything under it gone, its level renumbered.
Snapshot removed(const Snapshot &s, const std::string &path)
{
    auto levels = levelsOf(s);
    auto &from = levels[parentOf(path)];
    const auto it = std::find(from.begin(), from.end(), path);
    if (it == from.end()) {
        Snapshot out = s;
        out["<" + path + " was not there to delete>"] = Node{};
        return out;
    }
    from.erase(it);
    Snapshot out;
    for (const auto &[lvl, kids] : levels) {
        for (size_t i = 0; i < kids.size(); ++i) {
            if (kids[i].compare(0, path.size() + 1, path + "/") == 0) {
                continue;
            }
            Node n = s.at(kids[i]);
            n.index = static_cast<int>(i);
            out[kids[i]] = n;
        }
    }
    return out;
}

// export.pdb through the kaitai reader, entries through the row writer's
// own parse; sort_order checked to run 0..n-1 on every level.
Snapshot pdbSnapshot(const fs::path &pioneer, const std::string &what)
{
    const auto tree = infrastructure::rekordbox::rekordboxPlaylistTree(pathToUtf8(pioneer));
    std::map<std::uint32_t, std::string> pathById;
    for (const auto &p : tree) {
        std::string joined;
        for (const auto &t : p.titles) {
            joined += (joined.empty() ? "" : "/") + t;
        }
        pathById[p.id] = p.titles.empty() ? p.path : joined;
    }
    std::map<std::uint32_t, std::vector<std::pair<std::uint32_t, std::uint32_t>>> levels;  // parent -> (sort, id)
    for (const auto &p : tree) {
        levels[p.parentId].push_back({p.sortOrder, p.id});
    }
    infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
    Snapshot s;
    for (auto &[parent, kids] : levels) {
        std::sort(kids.begin(), kids.end());
        for (size_t i = 0; i < kids.size(); ++i) {
            check(kids[i].first == i, what + ": export.pdb sort_order runs 0..n-1 under parent id "
                                          + std::to_string(parent) + " (slot " + std::to_string(i) + " holds "
                                          + std::to_string(kids[i].first) + ")");
            const auto it = std::find_if(tree.begin(), tree.end(), [&](const auto &p) { return p.id == kids[i].second; });
            Node n;
            n.index = static_cast<int>(i);
            n.folder = it->folder;
            if (!n.folder) {
                for (const uint32_t t : rows.playlistTrackIds(it->id)) {
                    n.entries.push_back(t);
                }
            }
            check(parent == 0 || pathById.count(parent) == 1,
                  what + ": export.pdb's \"" + it->name + "\" has a parent that exists");
            s[pathById[it->id]] = n;
        }
    }
    return s;
}

// OneLibrary through a copy of exportLibrary.db, entries through the
// writer; sequenceNo checked to run 0..n-1 on every level.
Snapshot olSnapshot(const fs::path &pioneer, const std::string &what)
{
    const auto tree = infrastructure::onelibrary::oneLibraryPlaylistTree(pathToUtf8(pioneer));
    std::map<std::int64_t, const infrastructure::onelibrary::OneLibraryCueWriter::PlaylistNode *> byId;
    for (const auto &n : tree) {
        byId[n.id] = &n;
    }
    const auto pathOf = [&](std::int64_t id) {
        std::string out;
        for (size_t steps = 0; id != 0 && steps <= tree.size(); ++steps) {
            const auto it = byId.find(id);
            if (it == byId.end()) {
                check(false, what + ": OneLibrary parent id " + std::to_string(id) + " exists");
                return out;
            }
            out = it->second->name + (out.empty() ? "" : "/" + out);
            id = it->second->parentId;
        }
        return out;
    };
    std::map<std::int64_t, std::vector<std::pair<std::int64_t, std::int64_t>>> levels;
    for (const auto &n : tree) {
        levels[n.parentId].push_back({n.sequenceNo, n.id});
    }
    infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
    Snapshot s;
    for (auto &[parent, kids] : levels) {
        std::sort(kids.begin(), kids.end());
        for (size_t i = 0; i < kids.size(); ++i) {
            check(kids[i].first == static_cast<std::int64_t>(i),
                  what + ": OneLibrary sequenceNo runs 0..n-1 under parent id " + std::to_string(parent));
            const auto *node = byId[kids[i].second];
            Node n;
            n.index = static_cast<int>(i);
            n.folder = node->isFolder;
            for (const auto &[content, seq] : w.playlistContentById(node->id)) {
                n.entries.push_back(content);
            }
            s[pathOf(node->id)] = n;
        }
    }
    return s;
}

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

// Engine through m.db's Playlist rows: each level's nextListId chain walked
// from its head to 0, covering every sibling once; entries through
// libdjinterop. Engine has no folder flag, so `folder` stays false.
Snapshot engineSnapshot(const fs::path &library, const std::string &what)
{
    struct Row
    {
        std::int64_t id, parent, next;
        std::string title;
    };
    std::vector<Row> rows;
    sqlite3 *db = nullptr;
    const std::string mdb = pathToUtf8(library / "Database2" / "m.db");
    if (sqlite3_open_v2(mdb.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        check(false, what + ": Engine's m.db opens");
        sqlite3_close(db);
        return {};
    }
    sqlite3_stmt *st = nullptr;
    sqlite3_prepare_v2(db, "PRAGMA integrity_check", -1, &st, nullptr);
    check(sqlite3_step(st) == SQLITE_ROW
              && std::string(reinterpret_cast<const char *>(sqlite3_column_text(st, 0))) == "ok",
          what + ": Engine's m.db passes integrity_check");
    sqlite3_finalize(st);
    sqlite3_prepare_v2(db, "SELECT id, parentListId, nextListId, title FROM Playlist", -1, &st, nullptr);
    while (sqlite3_step(st) == SQLITE_ROW) {
        rows.push_back({sqlite3_column_int64(st, 0), sqlite3_column_int64(st, 1), sqlite3_column_int64(st, 2),
                        reinterpret_cast<const char *>(sqlite3_column_text(st, 3))});
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    std::map<std::int64_t, Row> byId;
    std::map<std::int64_t, std::vector<std::int64_t>> levels;
    for (const auto &r : rows) {
        byId[r.id] = r;
        levels[r.parent].push_back(r.id);
    }
    const auto pathOf = [&](std::int64_t id) {
        std::string out;
        for (size_t steps = 0; id != 0 && steps <= rows.size(); ++steps) {
            const auto it = byId.find(id);
            if (it == byId.end()) {
                check(false, what + ": Engine parentListId " + std::to_string(id) + " exists");
                return out;
            }
            out = it->second.title + (out.empty() ? "" : "/" + out);
            id = it->second.parent;
        }
        return out;
    };
    Snapshot s;
    for (const auto &[parent, kids] : levels) {
        std::set<std::int64_t> pointedAt;
        for (const auto id : kids) {
            pointedAt.insert(byId[id].next);
        }
        std::vector<std::int64_t> heads;
        for (const auto id : kids) {
            if (!pointedAt.count(id)) {
                heads.push_back(id);
            }
        }
        check(heads.size() == 1, what + ": Engine level under " + std::to_string(parent) + " has one head, has "
                                     + std::to_string(heads.size()));
        if (heads.size() != 1) {
            continue;
        }
        std::vector<std::int64_t> chain;
        for (std::int64_t at = heads.front(); at != 0 && chain.size() <= kids.size(); at = byId[at].next) {
            if (!byId.count(at) || byId[at].parent != parent) {
                check(false, what + ": Engine chain under " + std::to_string(parent) + " stays in its level");
                break;
            }
            chain.push_back(at);
        }
        check(chain.size() == kids.size(), what + ": Engine chain under " + std::to_string(parent) + " covers its "
                                               + std::to_string(kids.size()) + " playlists, walked "
                                               + std::to_string(chain.size()));
        for (size_t i = 0; i < chain.size(); ++i) {
            const std::string path = pathOf(chain[i]);
            s[path] = Node{static_cast<int>(i), false, engineMembers(library, path)};
        }
    }
    return s;
}

struct Libs
{
    bool pdb = true;
    bool ol = true;
    bool engine = true;
};

struct Stick
{
    fs::path root, pioneer, library;
    Libs libs;
    QString pioneerQ, libraryQ;
    QStringList list;
    std::map<std::string, std::int64_t> engineId;

    struct Snap
    {
        Snapshot pdb, ol, engine;
    };
    Snap snap(const std::string &what) const
    {
        Snap s;
        if (libs.pdb) {
            s.pdb = pdbSnapshot(pioneer, what);
        }
        if (libs.ol) {
            s.ol = olSnapshot(pioneer, what);
        }
        if (libs.engine) {
            s.engine = engineSnapshot(library, what);
        }
        return s;
    }
};

Stick makeStick(const fs::path &pdbFixtures, const fs::path &olFixture, const std::string &name, Libs libs = {})
{
    Stick k;
    k.root = testing::scratchRoot() / ("seabass_playlist_move_test_" + name);
    fs::remove_all(k.root);
    k.pioneer = k.root / "PIONEER";
    k.library = k.root / "Engine Library";
    k.libs = libs;
    fs::create_directories(k.pioneer / "rekordbox");
    const auto file = [&](const File &f) { return pathToUtf8(k.root / "Contents" / f.relative); };
    if (libs.pdb) {
        fs::copy_file(pdbFixtures / "3-folder.pdb", k.pioneer / "rekordbox" / "export.pdb");
        infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(k.pioneer / "rekordbox" / "export.pdb"));
        // The fixture is F1 (F1A), a long Unicode playlist, Q1; the
        // Unicode one goes, so every library starts as F1 Q1 P2 F2 P3.
        uint32_t f1 = 0;
        uint32_t unicode = 0;
        for (const auto &n : rows.playlistTree()) {
            f1 = n.name == "F1" ? n.id : f1;
            unicode = n.parentId == 0 && n.name != "F1" && n.name != "Q1" ? n.id : unicode;
        }
        if (unicode == 0 || rows.deletePlaylist(unicode) != 1) {
            check(false, name + ": export.pdb fixture as expected (F1, a Unicode playlist, Q1)");
        }
        const uint32_t f1b = rows.createPlaylist(f1, "F1B", false);
        rows.appendPlaylistEntries(f1b, {A02.pdbId});
        const uint32_t p2 = rows.createPlaylist(0, "P2", false);
        rows.appendPlaylistEntries(p2, {A03.pdbId});
        rows.createPlaylist(0, "F2", true);
        rows.createPlaylist(0, "P3", false);
        if (!rows.commit()) {
            check(false, name + ": export.pdb set up");
        }
        k.list << QStringLiteral("rekordbox");
    }
    if (libs.ol) {
        for (const char *db : {"exportLibrary.db", "exportLibrary.db-wal"}) {
            fs::copy_file(olFixture / "0-base" / "PIONEER" / "rekordbox" / db, k.pioneer / "rekordbox" / db);
        }
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(k.pioneer));
        w.createPlaylist("", "F1", true);
        w.createPlaylist("F1", "F1A", false);
        w.addToPlaylist("F1/F1A", file(B01));
        w.addToPlaylist("F1/F1A", file(C01));
        w.createPlaylist("F1", "F1B", false);
        w.addToPlaylist("F1/F1B", file(A02));
        w.createPlaylist("", "Q1", false);
        for (const File &f : {A01, A02, A03, A04, A05}) {
            w.addToPlaylist("Q1", file(f));
        }
        w.createPlaylist("", "P2", false);
        w.addToPlaylist("P2", file(A03));
        w.createPlaylist("", "F2", true);
        w.createPlaylist("", "P3", false);
        k.list << QStringLiteral("onelibrary");
    }
    if (libs.engine) {
        auto db = djinterop::engine::create_database(pathToUtf8(k.library));
        auto f1 = db.create_root_playlist("F1");
        auto f1a = f1.create_sub_playlist("F1A");
        auto f1b = f1.create_sub_playlist("F1B");
        auto q1 = db.create_root_playlist("Q1");
        auto p2 = db.create_root_playlist("P2");
        db.create_root_playlist("F2");
        db.create_root_playlist("P3");
        for (const File &f : {A01, A02, A03, A04, A05, B01, C01}) {
            djinterop::track_snapshot s;
            s.relative_path = std::string("../Contents/") + f.relative;
            auto t = db.create_track(s);
            k.engineId[f.relative] = t.id();
            (f.pdbId <= 5 ? q1 : f1a).add_track_back(t);
            if (f.pdbId == 2) {
                f1b.add_track_back(t);
            }
            if (f.pdbId == 3) {
                p2.add_track_back(t);
            }
        }
        k.list << QStringLiteral("engine");
    }
    k.pioneerQ = pathToQString(k.pioneer);
    k.libraryQ = pathToQString(k.library);
    return k;
}

application::CancellationToken g_token;

SaveLoopResult save(const Stick &k, std::vector<std::shared_ptr<PendingChange>> changes)
{
    SaveContext ctx(g_token, application::NullProgressReporter::instance(), nullptr, {}, k.libraryQ);
    return runSaveLoop(changes, ctx);
}

// Undo Last Save of one save's backups, the way LibraryEditSession does.
SaveLoopResult undo(const Stick &k, const std::vector<UndoableBackup> &backups)
{
    SaveContext ctx(g_token, application::NullProgressReporter::instance(), nullptr, {}, k.libraryQ);
    std::vector<std::shared_ptr<PendingChange>> changes = {std::make_shared<RestoreBackupsChange>(backups)};
    return runSaveLoop(changes, ctx);
}

// The folder-marks store of the stick's Engine library, and its marks.
std::set<infrastructure::local::EngineFolderMark> marksOf(const Stick &k)
{
    const std::string uuid = infrastructure::engine::engineLibraryUuid(pathToUtf8(k.library));
    if (uuid.empty()) {
        return {};
    }
    return infrastructure::local::readEngineFolderMarks(k.root, uuid);
}

fs::path marksFileOf(const Stick &k)
{
    const std::string uuid = infrastructure::engine::engineLibraryUuid(pathToUtf8(k.library));
    return infrastructure::local::engineFolderMarksFile(k.root, uuid);
}

std::string readWhole(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

int enginePlaylistId(const Stick &k, const std::string &path)
{
    const auto ids = infrastructure::engine::enginePlaylistIdsAtPath(pathToUtf8(k.library), path);
    return ids.empty() ? -1 : static_cast<int>(ids.front());
}

std::vector<std::string> split(const std::string &path)
{
    std::vector<std::string> out;
    size_t start = 0;
    while (!path.empty() && start <= path.size()) {
        const size_t slash = path.find('/', start);
        out.push_back(path.substr(start, slash == std::string::npos ? std::string::npos : slash - start));
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    return out;
}

std::shared_ptr<PendingChange> move(const Stick &k, const std::string &node, const std::string &parent,
                                    const std::string &before, int staging = 0)
{
    return std::make_shared<MovePlaylistChange>(k.pioneerQ, k.libraryQ, split(node), split(parent), before, k.list,
                                                staging);
}

std::shared_ptr<PendingChange> folder(const Stick &k, const std::string &name)
{
    return std::make_shared<CreateFolderChange>(k.pioneerQ, k.libraryQ, name, k.list);
}

// A new folder inside the folder at `parent` ("" the top level).
std::shared_ptr<PendingChange> folderIn(const Stick &k, const std::string &parent, const std::string &name)
{
    return std::make_shared<CreateFolderChange>(k.pioneerQ, k.libraryQ, name, k.list, split(parent));
}

// Deletes the folder at `path`, which must be empty when its turn comes.
std::shared_ptr<PendingChange> dropFolder(const Stick &k, const std::string &path)
{
    return std::make_shared<DeleteFolderChange>(k.pioneerQ, k.libraryQ, split(path), k.list);
}

std::shared_ptr<PendingChange> dropPlaylist(const Stick &k, const std::string &path)
{
    auto change = std::make_shared<DeletePlaylistChange>(k.pioneerQ, k.libraryQ, path, k.list);
    change->onlyOf(domain::PlaylistPath::of(split(path)));
    return change;
}

// Presses Cancel while the save runs, between the changes around it.
class CancelHere : public PendingChange
{
public:
    QString id() const override { return QStringLiteral("test:cancel-here"); }
    QString description() const override { return QStringLiteral("Cancel here"); }
    QString unit() const override { return QStringLiteral("cancels"); }
    QStringList formatsTouched() const override { return {}; }
    bool writesRows() const override { return false; }
    ChangeOutcome apply(SaveContext &) override
    {
        g_token.cancel();
        return ChangeOutcome::success();
    }
};

// The ids a save applied, in order.
QStringList idsOf(const std::vector<std::shared_ptr<PendingChange>> &changes)
{
    QStringList out;
    for (const auto &c : changes) {
        out << c->id();
    }
    return out;
}

void sameEverywhere(const Stick &k, const Stick::Snap &got, const Stick::Snap &want, const std::string &what)
{
    if (k.libs.pdb) {
        same(got.pdb, want.pdb, what + ": export.pdb");
    }
    if (k.libs.ol) {
        same(got.ol, want.ol, what + ": OneLibrary");
    }
    if (k.libs.engine) {
        same(got.engine, want.engine, what + ": Engine");
    }
}

// Every library's expectation through one function of its snapshot and
// whether it has folder nodes (Engine has none).
template<typename F>
Stick::Snap expect(const Stick::Snap &was, F f)
{
    return Stick::Snap{f(was.pdb, true), f(was.ol, true), f(was.engine, false)};
}

// One move, saved, then each library compared in full with the expectation.
void expectMove(const Stick &k, const std::string &what, const std::string &node, const std::string &parent,
                const std::string &before)
{
    const auto was = k.snap(what + " (before)");
    const SaveLoopResult r = save(k, {move(k, node, parent, before)});
    check(r.error.isEmpty(), what + ": the save goes through (got \"" + r.error.toStdString() + "\")");
    check(r.appliedIds.size() == 1 && r.skippedIds.isEmpty(), what + ": applied, not skipped");
    const auto now = k.snap(what + " (after)");
    if (k.libs.pdb) {
        same(now.pdb, moved(was.pdb, node, parent, before), what + ": export.pdb");
    }
    if (k.libs.ol) {
        same(now.ol, moved(was.ol, node, parent, before), what + ": OneLibrary");
    }
    if (k.libs.engine) {
        same(now.engine, moved(was.engine, node, parent, before), what + ": Engine");
    }
}

// A refused move: the error carries every fragment, and nothing changed.
void expectRefused(const Stick &k, const std::string &what, std::vector<std::shared_ptr<PendingChange>> changes,
                   const std::vector<std::string> &fragments, const std::vector<std::string> &absent = {})
{
    const auto was = k.snap(what + " (before)");
    const SaveLoopResult r = save(k, std::move(changes));
    check(!r.error.isEmpty(), what + ": the save fails");
    for (const auto &f : fragments) {
        check(r.error.contains(QString::fromStdString(f)),
              what + ": the text says \"" + f + "\" (got \"" + r.error.toStdString() + "\")");
    }
    for (const auto &f : absent) {
        check(!r.error.contains(QString::fromStdString(f)),
              what + ": the text does not say \"" + f + "\" (got \"" + r.error.toStdString() + "\")");
    }
    check(!r.error.contains(QStringLiteral("--")) && !r.error.contains(QString(QChar(0x2014))),
          what + ": no dashes in the text");
    const auto now = k.snap(what + " (after)");
    same(now.pdb, was.pdb, what + ": export.pdb unchanged");
    same(now.ol, was.ol, what + ": OneLibrary unchanged");
    same(now.engine, was.engine, what + ": Engine unchanged");
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 3) {
        std::cerr << "usage: playlist_move_test <pdb_playlist_tree dir> <onelibrary_playlist_tree dir>\n";
        return 2;
    }
    const fs::path pdbFixtures = pathFromUtf8(argv[1]);
    const fs::path olFixture = pathFromUtf8(argv[2]);
    const auto stick = [&](const std::string &name, Libs libs = {}) {
        return makeStick(pdbFixtures, olFixture, name, libs);
    };
    std::vector<fs::path> made;

    // 0. The tree as built, the same in all three libraries.
    {
        const Stick k = stick("setup");
        made.push_back(k.root);
        const auto s = k.snap("setup");
        const std::vector<std::string> paths{"F1", "F1/F1A", "F1/F1B", "Q1", "P2", "F2", "P3"};
        for (const auto *lib : {&s.pdb, &s.ol, &s.engine}) {
            check(lib->size() == paths.size(), "setup: seven nodes in each library");
            for (const auto &p : paths) {
                check(lib->count(p) == 1, "setup: " + p + " is there");
            }
        }
        for (const auto *lib : {&s.pdb, &s.ol, &s.engine}) {
            const auto at = [&](const std::string &p) { return lib->count(p) ? lib->at(p).index : -1; };
            check(at("F1") == 0 && at("Q1") == 1 && at("P2") == 2 && at("F2") == 3 && at("P3") == 4
                      && at("F1/F1A") == 0 && at("F1/F1B") == 1,
                  "setup: order F1 Q1 P2 F2 P3, F1A F1B in each library");
        }
        check(s.pdb.at("Q1").entries.size() == 5 && s.ol.at("Q1").entries.size() == 5
                  && s.engine.at("Q1").entries.size() == 5,
              "setup: Q1 holds five tracks everywhere");
        std::cout << "case 0 (the tree as built) done\n";
    }

    // 1. Round trip: Q1 into F2, then back to the top level before P2.
    {
        const Stick k = stick("roundtrip");
        made.push_back(k.root);
        const auto original = k.snap("round trip (original)");
        expectMove(k, "round trip, into F2", "Q1", "F2", "");
        expectMove(k, "round trip, back", "F2/Q1", "", "P2");
        const auto back = k.snap("round trip (back)");
        same(back.pdb, original.pdb, "round trip: export.pdb as it was");
        same(back.ol, original.ol, "round trip: OneLibrary as it was");
        same(back.engine, original.engine, "round trip: Engine as it was");
        std::cout << "case 1 (round trip) done\n";
    }

    // 2. Reorders on one level: to the front, into the middle, to the end,
    //    and inside a folder.
    {
        const Stick k = stick("reorder");
        made.push_back(k.root);
        expectMove(k, "reorder, last to first", "P3", "", "F1");
        expectMove(k, "reorder, first to the middle", "P3", "", "F2");
        expectMove(k, "reorder, to the end", "Q1", "", "");
        expectMove(k, "reorder, inside a folder", "F1/F1B", "F1", "F1A");
        // Already in place: nothing written anywhere, a skip.
        const auto was = k.snap("reorder, in place (before)");
        const SaveLoopResult r = save(k, {move(k, "F1/F1A", "F1", "")});
        check(r.error.isEmpty() && r.skippedIds.size() == 1, "reorder, already last: skipped, no error (got \""
                                                                  + r.error.toStdString() + "\")");
        const auto now = k.snap("reorder, in place (after)");
        same(now.pdb, was.pdb, "reorder, in place: export.pdb unchanged");
        same(now.ol, was.ol, "reorder, in place: OneLibrary unchanged");
        same(now.engine, was.engine, "reorder, in place: Engine unchanged");
        // Each library says it had nothing to do, in the stick's log.
        std::ifstream in(infrastructure::paths::stickOperationLog(k.root), std::ios::binary);
        std::stringstream logged;
        logged << in.rdbuf();
        for (const char *library : {"rekordbox", "OneLibrary", "Engine DJ"}) {
            check(logged.str().find("playlist-tree-move: \"F1/F1A\" not moved there: " + std::string(library)
                                    + " has it in that place already")
                      != std::string::npos,
                  std::string("reorder, in place: the log says so for ") + library);
        }
        std::cout << "case 2 (reorder first, middle, last, in a folder) done\n";
    }

    // 3. Into a folder, last and before a sibling.
    {
        const Stick k = stick("into");
        made.push_back(k.root);
        expectMove(k, "into a folder, last", "P2", "F1", "");
        expectMove(k, "into a folder, before a sibling", "Q1", "F1", "F1B");
        expectMove(k, "into an empty folder", "P3", "F2", "");
        std::cout << "case 3 (into a folder) done\n";
    }

    // 4. A folder with its children, and 5. back out to the top level.
    {
        const Stick k = stick("folder");
        made.push_back(k.root);
        expectMove(k, "a folder with children", "F1", "F2", "");
        expectMove(k, "out of nested folders to the top level", "F2/F1/F1A", "", "P2");
        expectMove(k, "a folder out to the top level", "F2/F1", "", "");
        std::cout << "case 4-5 (a folder with children, out to the top level) done\n";
    }

    // 6. Refusals.
    {
        const Stick k = stick("refuse");
        made.push_back(k.root);
        expectRefused(k, "into itself", {move(k, "F1", "F1", "")},
                      {"\"F1\" is not moved, nothing was changed",
                       "a folder cannot go inside itself or one of its own folders; choose a folder outside it",
                       "Discard the staged changes, then stage the move again once that is done."});
        expectMove(k, "refusals: F2 into F1", "F2", "F1", "");
        expectRefused(k, "into its own folder", {move(k, "F1", "F1/F2", "")},
                      {"a folder cannot go inside itself or one of its own folders"});
        expectRefused(k, "into a playlist with tracks", {move(k, "P2", "Q1", "")},
                      {"rekordbox's \"Q1\" is a playlist, not a folder, so nothing can go inside it; choose a folder",
                       "OneLibrary's \"Q1\" is a playlist",
                       "Engine DJ's \"Q1\" is a playlist with tracks, not a folder"});
        // P3 is an empty playlist everywhere: rekordbox and OneLibrary
        // say so, and their word decides for Engine's empty row too.
        expectRefused(k, "into an empty playlist", {move(k, "P2", "P3", "")},
                      {"rekordbox's \"P3\" is a playlist, not a folder", "OneLibrary's \"P3\" is a playlist"},
                      {"Engine DJ"});
        expectRefused(k, "before a sibling not there", {move(k, "P2", "", "Nope")},
                      {"has no \"Nope\" in the top level to place it before"});
        expectRefused(k, "into a folder nowhere", {move(k, "P2", "Nope", "")},
                      {"rekordbox has no folder \"Nope\" to move it into; create that folder there first",
                       "Engine DJ has no folder \"Nope\""});
        std::cout << "case 6a (itself, a descendant, not a folder, no sibling, no target) done\n";
    }
    {
        // A same-title sibling in the target: F2/P2 made in all three.
        const Stick k = stick("clash");
        made.push_back(k.root);
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(k.pioneer / "rekordbox" / "export.pdb"));
            uint32_t f2 = 0;
            for (const auto &n : rows.playlistTree()) {
                f2 = n.name == "F2" ? n.id : f2;
            }
            rows.createPlaylist(f2, "P2", false);
            check(rows.commit(), "clash: export.pdb F2/P2 made");
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(k.pioneer));
            w.createPlaylist("F2", "P2", false);
            infrastructure::engine::createEnginePlaylist(pathToUtf8(k.library), std::vector<std::string>{"F2", "P2"});
        }
        expectRefused(k, "a same-title sibling", {move(k, "P2", "F2", "")},
                      {"rekordbox already has a \"P2\" in \"F2\"; rename one of them first",
                       "OneLibrary already has a \"P2\" in \"F2\"", "Engine DJ already has a \"P2\" in \"F2\""});
        std::cout << "case 6b (a same-title sibling) done\n";
    }
    {
        // The same in one library alone (F2/P2 in Engine only): Save still
        // refuses the whole move, names that library, and writes nothing
        // anywhere. Browse refuses such a move when it is staged
        // (moveIntoTwinRefusal); this pins Save's net under it.
        const Stick k = stick("clash-one");
        made.push_back(k.root);
        infrastructure::engine::createEnginePlaylist(pathToUtf8(k.library), std::vector<std::string>{"F2", "P2"});
        expectRefused(k, "a same-title sibling in one library", {move(k, "P2", "F2", "")},
                      {"\"P2\" is not moved, nothing was changed: Engine DJ already has a \"P2\" in \"F2\"; rename "
                       "one of them first."},
                      {"rekordbox already has", "OneLibrary already has"});
        std::cout << "case 6b' (a same-title sibling in one library) done\n";
    }
    {
        // A library lacking the playlist is left alone; one lacking the
        // target folder refuses the whole move.
        const Stick k = stick("partial");
        made.push_back(k.root);
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(k.pioneer / "rekordbox" / "export.pdb"));
            rows.createPlaylist(0, "Only", false);
            rows.createPlaylist(0, "G", true);
            check(rows.commit(), "partial: export.pdb Only and G made");
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(k.pioneer));
            w.createPlaylist("", "G", true);
        }
        const auto was = k.snap("partial (before)");
        const SaveLoopResult r = save(k, {move(k, "Only", "F2", "")});
        check(r.error.isEmpty() && r.appliedIds.size() == 1 && r.skippedIds.isEmpty(),
              "lacking the playlist: moved where it is (got \"" + r.error.toStdString() + "\")");
        const auto now = k.snap("partial (after)");
        same(now.pdb, moved(was.pdb, "Only", "F2", ""), "lacking the playlist: export.pdb moved");
        same(now.ol, was.ol, "lacking the playlist: OneLibrary left alone");
        same(now.engine, was.engine, "lacking the playlist: Engine left alone");
        expectRefused(k, "lacking the target", {move(k, "Q1", "G", "")},
                      {"Engine DJ has no folder \"G\" to move it into; create that folder there first"});
        std::cout << "case 6c (a library lacking the playlist or the target) done\n";
    }

    // 7. Sticks with one or two libraries: only those are written, and the
    //    missing ones are not made.
    {
        const Stick k = stick("only-pdb", Libs{true, false, false});
        made.push_back(k.root);
        expectMove(k, "rekordbox only", "Q1", "F2", "");
        check(!fs::exists(k.pioneer / "rekordbox" / "exportLibrary.db") && !fs::exists(k.library),
              "rekordbox only: no OneLibrary or Engine library made");
    }
    {
        const Stick k = stick("pdb-engine", Libs{true, false, true});
        made.push_back(k.root);
        expectMove(k, "rekordbox and Engine", "F1", "F2", "");
        check(!fs::exists(k.pioneer / "rekordbox" / "exportLibrary.db"), "rekordbox and Engine: no OneLibrary made");
    }
    {
        const Stick k = stick("ol-engine", Libs{false, true, true});
        made.push_back(k.root);
        expectMove(k, "OneLibrary and Engine", "F1/F1A", "", "Q1");
        check(!fs::exists(k.pioneer / "rekordbox" / "export.pdb"), "OneLibrary and Engine: no export.pdb made");
    }
    {
        const Stick k = stick("only-engine", Libs{false, false, true});
        made.push_back(k.root);
        expectMove(k, "Engine only", "P2", "F1", "F1A");
    }
    std::cout << "case 7 (one or two libraries) done\n";

    // 8. A new folder, and a move into it, in one Save; then the folder's
    //    own refusals and skips.
    {
        const Stick k = stick("create");
        made.push_back(k.root);
        const auto was = k.snap("create (before)");
        const SaveLoopResult r =
            save(k, {std::make_shared<CreateFolderChange>(k.pioneerQ, k.libraryQ, "New", k.list), move(k, "Q1", "New", "")});
        check(r.error.isEmpty() && r.appliedIds.size() == 2 && r.skippedIds.isEmpty(),
              "create and move: both applied (got \"" + r.error.toStdString() + "\")");
        const auto now = k.snap("create (after)");
        same(now.pdb, moved(created(was.pdb, "New", true), "Q1", "New", ""), "create and move: export.pdb");
        same(now.ol, moved(created(was.ol, "New", true), "Q1", "New", ""), "create and move: OneLibrary");
        same(now.engine, moved(created(was.engine, "New", false), "Q1", "New", ""), "create and move: Engine");
        const auto where = playlistWhereabouts(k.pioneerQ, k.libraryQ, "New");
        check(where.having == k.list, "create: the folder is found by name in all three");

        // An empty folder created on its own: in Engine an empty playlist.
        const auto was2 = k.snap("create empty (before)");
        const SaveLoopResult e = save(k, {std::make_shared<CreateFolderChange>(k.pioneerQ, k.libraryQ, "Empty", k.list)});
        check(e.error.isEmpty() && e.appliedIds.size() == 1 && e.skippedIds.isEmpty(), "create empty: applied");
        const auto now2 = k.snap("create empty (after)");
        same(now2.pdb, created(was2.pdb, "Empty", true), "create empty: export.pdb");
        same(now2.ol, created(was2.ol, "Empty", true), "create empty: OneLibrary");
        same(now2.engine, created(was2.engine, "Empty", false), "create empty: Engine");

        // There already, as a folder everywhere: a skip, nothing written.
        const SaveLoopResult s = save(k, {std::make_shared<CreateFolderChange>(k.pioneerQ, k.libraryQ, "F2", k.list)});
        check(s.error.isEmpty() && s.skippedIds.size() == 1, "create existing folder: skipped");
        const auto now3 = k.snap("create existing (after)");
        same(now3.pdb, now2.pdb, "create existing: export.pdb unchanged");
        same(now3.ol, now2.ol, "create existing: OneLibrary unchanged");
        same(now3.engine, now2.engine, "create existing: Engine unchanged");

        expectRefused(k, "create over a playlist",
                      {std::make_shared<CreateFolderChange>(k.pioneerQ, k.libraryQ, "P2", k.list)},
                      {"The folder \"P2\" is not created, nothing was changed",
                       "rekordbox has a playlist of that name at the top level; rename it, or choose another name for "
                       "the folder",
                       "Engine DJ has a playlist of that name at the top level",
                       "Discard the staged changes, then create the folder again once that is done."});
        expectRefused(k, "create with a slash",
                      {std::make_shared<CreateFolderChange>(k.pioneerQ, k.libraryQ, "A/B", k.list)},
                      {"\"A/B\" cannot be a folder name"});
        std::cout << "case 8 (create a folder and move into it in one Save) done\n";
    }

    // 9. Forced write failures, with something in the way, never a mode bit.
    {
        // export.pdb lands last, through "export.pdb.tmp-seabass-write": a
        // folder with a file in it there makes that write fail after
        // OneLibrary and Engine were written, and the save puts them back.
        const Stick k = stick("fail-pdb");
        made.push_back(k.root);
        const auto was = k.snap("pdb in the way (before)");
        const fs::path obstacle = k.pioneer / "rekordbox" / "export.pdb.tmp-seabass-write";
        fs::create_directories(obstacle / "in the way");
        const SaveLoopResult r = save(k, {move(k, "Q1", "F2", "")});
        fs::remove_all(obstacle);
        std::cout << "pdb in the way: the save said \"" << r.error.toStdString() << "\"\n";
        check(!r.error.isEmpty(), "pdb in the way: the save fails");
        const auto now = k.snap("pdb in the way (after)");
        same(now.pdb, was.pdb, "pdb in the way: export.pdb unchanged");
        same(now.ol, was.ol, "pdb in the way: OneLibrary put back");
        same(now.engine, was.engine, "pdb in the way: Engine put back");
        // And the same move goes through once the way is clear.
        expectMove(k, "pdb in the way, cleared", "Q1", "F2", "");
    }
    {
        // A folder where Engine's rollback journal goes: Engine cannot
        // write, and no library changes.
        const Stick k = stick("fail-engine");
        made.push_back(k.root);
        const auto was = k.snap("engine in the way (before)");
        const fs::path db2 = k.library / "Database2";
        const std::vector<fs::path> obstacles{db2 / "m.db-journal", db2 / "m.db.tmp-seabass-write"};
        for (const auto &o : obstacles) {
            fs::create_directories(o / "in the way");
        }
        const SaveLoopResult r = save(k, {move(k, "F1", "F2", "")});
        for (const auto &o : obstacles) {
            fs::remove_all(o);
        }
        std::cout << "engine in the way: the save said \"" << r.error.toStdString() << "\"\n";
        check(!r.error.isEmpty(), "engine in the way: the save fails (got \"" + r.error.toStdString() + "\")");
        const auto now = k.snap("engine in the way (after)");
        same(now.pdb, was.pdb, "engine in the way: export.pdb unchanged");
        same(now.ol, was.ol, "engine in the way: OneLibrary unchanged");
        same(now.engine, was.engine, "engine in the way: Engine unchanged");
        std::cout << "case 9 (forced write failures) done\n";
    }

    // 10. Moves stack in one Save, each naming the node where the moves
    //     staged before it put it: Q1 into F1, then F1/Q1 into F2, then P2
    //     into F2. And a new folder moved, then moved into, in one Save.
    for (const Libs libs : {Libs{}, Libs{false, false, true}}) {
        const std::string tag = libs.pdb ? "stacked" : "stacked, Engine only";
        const Stick k = stick(libs.pdb ? "stacked" : "stacked-engine", libs);
        made.push_back(k.root);
        const auto was = k.snap(tag + " (before)");
        // On Engine alone the empty F2 is undecided until something goes
        // in (case 11): the first move makes it a folder.
        const std::string into = "F2";
        std::vector<std::shared_ptr<PendingChange>> stack{move(k, "Q1", "F1", "", 1), move(k, "F1/Q1", into, "", 2),
                                                          move(k, "P2", into, "", 3)};
        const SaveLoopResult r = save(k, stack);
        check(r.error.isEmpty() && r.appliedIds == idsOf(stack) && r.skippedIds.isEmpty(),
              tag + ": all applied, each by its own id (got \"" + r.error.toStdString() + "\")");
        const auto now = k.snap(tag + " (after)");
        const auto expected = [&](const Snapshot &s) {
            return moved(moved(moved(s, "Q1", "F1", ""), "F1/Q1", into, ""), "P2", into, "");
        };
        if (libs.pdb) {
            same(now.pdb, expected(was.pdb), tag + ": export.pdb");
            same(now.ol, expected(was.ol), tag + ": OneLibrary");
        }
        same(now.engine, expected(was.engine), tag + ": Engine");

        // A folder staged new, moved into F1, then P3 into it.
        const auto was2 = k.snap(tag + ", new folder (before)");
        const SaveLoopResult n = save(k, {std::make_shared<CreateFolderChange>(k.pioneerQ, k.libraryQ, "N", k.list),
                                          move(k, "N", "F1", ""), move(k, "P3", "F1/N", "")});
        check(n.error.isEmpty() && n.appliedIds.size() == 3 && n.skippedIds.isEmpty(),
              tag + ", new folder: all three applied (got \"" + n.error.toStdString() + "\")");
        const auto now2 = k.snap(tag + ", new folder (after)");
        const auto expected2 = [](const Snapshot &s, bool folder) {
            return moved(moved(created(s, "N", folder), "N", "F1", ""), "P3", "F1/N", "");
        };
        if (libs.pdb) {
            same(now2.pdb, expected2(was2.pdb, true), tag + ", new folder: export.pdb");
            same(now2.ol, expected2(was2.ol, true), tag + ", new folder: OneLibrary");
        }
        same(now2.engine, expected2(was2.engine, false), tag + ", new folder: Engine");
    }
    std::cout << "case 10 (stacked moves, a new folder moved and moved into) done\n";

    // 11. One semantic on every stick: a folder takes playlists and
    //     folders, a playlist takes tracks. Engine has no folder flag, so
    //     where rekordbox or OneLibrary is on the stick their flag decides
    //     what an Engine row is; on Engine alone an empty childless row is
    //     undecided until the first thing goes in, and a row holding
    //     tracks is a playlist. A folder is not laid over a row of its
    //     name: that is a name clash.
    {
        const Stick k = stick("engine-empty", Libs{false, false, true});
        made.push_back(k.root);
        const SaveLoopResult c = save(k, {folder(k, "M")});
        check(c.error.isEmpty() && c.appliedIds.size() == 1, "Engine only, a folder alone: created (got \""
                                                                  + c.error.toStdString() + "\")");
        expectMove(k, "Engine only, into a folder from an earlier Save", "P2", "M", "");
        expectMove(k, "Engine only, into the empty P3", "Q1", "P3", "");
        expectMove(k, "Engine only, into the empty F2", "P3", "F2", "");
        expectRefused(k, "Engine only, into a playlist with tracks", {move(k, "F1/F1A", "M/P2", "")},
                      {"Engine DJ's \"M/P2\" is a playlist with tracks, not a folder, so nothing can go inside it",
                       "Discard the staged changes"});
        // F2 now holds P3, so it is the folder: a create of it is a skip.
        const auto wasF2 = k.snap("Engine only, F2 again (before)");
        const SaveLoopResult f = save(k, {folder(k, "F2")});
        check(f.error.isEmpty() && f.skippedIds.size() == 1,
              "Engine only, a folder over a row holding playlists: skipped (got \"" + f.error.toStdString() + "\")");
        same(k.snap("Engine only, F2 again (after)").engine, wasF2.engine, "Engine only, F2 again: Engine unchanged");
        const SaveLoopResult e = save(k, {folder(k, "Lone")});
        check(e.error.isEmpty() && e.appliedIds.size() == 1 && e.skippedIds.isEmpty(),
              "Engine only, a lone new empty folder: created (got \"" + e.error.toStdString() + "\")");
        expectRefused(k, "Engine only, a folder over an empty row of that name", {folder(k, "Lone")},
                      {"The folder \"Lone\" is not created, nothing was changed",
                       "Engine DJ already has \"Lone\" at the top level; choose another name for the folder",
                       "Discard the staged changes, then create the folder again once that is done."});
    }
    {
        // All three: a folder made in one Save takes a move in the next,
        // as rekordbox and OneLibrary know it as a folder; a create of F2
        // (a folder there, an empty playlist in Engine) is a skip.
        const Stick k = stick("engine-known", Libs{});
        made.push_back(k.root);
        const SaveLoopResult c = save(k, {folder(k, "M")});
        check(c.error.isEmpty() && c.appliedIds.size() == 1, "all three, a folder alone: created");
        expectMove(k, "all three, into a folder from an earlier Save", "P2", "M", "");
        const auto was = k.snap("all three, F2 again (before)");
        const SaveLoopResult s = save(k, {folder(k, "F2")});
        check(s.error.isEmpty() && s.skippedIds.size() == 1, "all three, F2 again: skipped (got \""
                                                                 + s.error.toStdString() + "\")");
        const auto now = k.snap("all three, F2 again (after)");
        same(now.engine, was.engine, "all three, F2 again: Engine unchanged");
    }
    {
        // Engine and OneLibrary, where OneLibrary has P3 as a playlist:
        // its word decides, and Engine adds no refusal of its own.
        const Stick k = stick("engine-ol", Libs{false, true, true});
        made.push_back(k.root);
        expectRefused(k, "OneLibrary and Engine, into an empty playlist", {move(k, "P2", "P3", "")},
                      {"OneLibrary's \"P3\" is a playlist, not a folder"}, {"Engine DJ"});
        expectMove(k, "OneLibrary and Engine, into F2", "Q1", "F2", "");
    }
    {
        // OneLibrary lacks the playlist moved but has the target as a
        // playlist: its flag still decides for Engine's empty row.
        const Stick k = stick("engine-ol-lacking", Libs{false, true, true});
        made.push_back(k.root);
        infrastructure::engine::createEnginePlaylist(pathToUtf8(k.library), std::vector<std::string>{"OnlyEngine"});
        expectRefused(k, "OneLibrary lacking the playlist, into its playlist P3", {move(k, "OnlyEngine", "P3", "")},
                      {"OneLibrary has \"P3\" as a playlist, and that decides for Engine DJ's empty \"P3\"; choose "
                       "a folder"});
    }
    {
        // A mixed Engine row (tracks and playlists) is left alone: nothing
        // is moved into it.
        const Stick k = stick("engine-mixed", Libs{false, false, true});
        made.push_back(k.root);
        {
            auto db = djinterop::engine::load_database(pathToUtf8(k.library));
            auto f1 = db.root_playlist_by_name("F1");
            const auto t = db.track_by_id(k.engineId.at(A01.relative));
            check(f1 && t, "mixed: F1 and a01 found");
            if (f1 && t) {
                f1->add_track_back(*t);
            }
        }
        expectRefused(k, "Engine only, into a row with tracks and playlists", {move(k, "P2", "F1", "")},
                      {"Engine DJ's \"F1\" holds tracks as well as playlists, and Seabass leaves such a row as it "
                       "is; choose a folder"});
        // Moving one of its own playlists out still works.
        expectMove(k, "Engine only, out of a mixed row", "F1/F1B", "", "");
    }
    std::cout << "case 11 (one semantic on every stick) done\n";

    // 12. Engine only: a folder's playlists all moved out, then one moved
    //     back and another moved in, in one Save; and an emptied folder
    //     from an earlier Save takes its playlist back in the next.
    {
        const Stick k = stick("engine-out-in", Libs{false, false, true});
        made.push_back(k.root);
        const auto was = k.snap("out and in (before)");
        const std::vector<std::shared_ptr<PendingChange>> stack{
            move(k, "F1/F1A", "", "", 1), move(k, "F1/F1B", "", "", 2), move(k, "F1A", "F1", "", 3),
            move(k, "P2", "F1", "", 4)};
        const SaveLoopResult r = save(k, stack);
        check(r.error.isEmpty() && r.appliedIds == idsOf(stack) && r.skippedIds.isEmpty(),
              "out and in: all four applied (got \"" + r.error.toStdString() + "\")");
        same(k.snap("out and in (after)").engine,
             moved(moved(moved(moved(was.engine, "F1/F1A", "", ""), "F1/F1B", "", ""), "F1A", "F1", ""), "P2", "F1",
                   ""),
             "out and in: Engine");
        const SaveLoopResult o = save(k, {move(k, "F1/F1A", "", "", 5), move(k, "F1/P2", "", "", 6)});
        check(o.error.isEmpty() && o.appliedIds.size() == 2, "out: F1 emptied (got \"" + o.error.toStdString() + "\")");
        expectMove(k, "back into the folder emptied by an earlier Save", "F1A", "F1", "");
        std::cout << "case 12 (Engine only, moved out, then back in) done\n";
    }

    // 13. A swap of two playlists, and a move there and back, in one Save,
    //     on all three libraries.
    {
        const Stick k = stick("swap");
        made.push_back(k.root);
        const auto was = k.snap("swap (before)");
        // F1/F1B and P2 trade places.
        const std::vector<std::shared_ptr<PendingChange>> swap{move(k, "P2", "F1", "F1B", 1),
                                                               move(k, "F1/F1B", "", "F2", 2)};
        const SaveLoopResult r = save(k, swap);
        check(r.error.isEmpty() && r.appliedIds == idsOf(swap) && r.skippedIds.isEmpty(),
              "swap: both applied (got \"" + r.error.toStdString() + "\")");
        const auto swapped = k.snap("swap (after)");
        sameEverywhere(k, swapped, expect(was, [](const Snapshot &s, bool) {
                           return moved(moved(s, "P2", "F1", "F1B"), "F1/F1B", "", "F2");
                       }),
                       "swap");
        check(swapped.pdb.count("F1/P2") && swapped.pdb.count("F1B") && swapped.pdb.at("F1B").index == 2,
              "swap: F1B is where P2 was, P2 is in F1");
        // There and back: Q1 into F2, then back before P2's old place.
        const std::vector<std::shared_ptr<PendingChange>> back{move(k, "Q1", "F2", "", 3),
                                                               move(k, "F2/Q1", "", "F1B", 4)};
        const SaveLoopResult b = save(k, back);
        check(b.error.isEmpty() && b.appliedIds == idsOf(back) && b.skippedIds.isEmpty(),
              "there and back: both applied (got \"" + b.error.toStdString() + "\")");
        sameEverywhere(k, k.snap("there and back (after)"), swapped, "there and back: as it was");
        std::cout << "case 13 (a swap, there and back) done\n";
    }

    // 14. A change that fails halfway through a stack sends the whole save
    //     back, in all three libraries; what is staged after it never runs.
    //     A second Save goes through.
    {
        const Stick k = stick("midstack");
        made.push_back(k.root);
        const auto was = k.snap("mid stack (before)");
        const std::vector<std::shared_ptr<PendingChange>> stack{move(k, "Q1", "F1", "", 1),
                                                                move(k, "P2", "Nope", "", 2), move(k, "P3", "F2", "", 3)};
        const SaveLoopResult r = save(k, stack);
        check(!r.error.isEmpty() && r.error.contains(QStringLiteral("has no folder \"Nope\"")),
              "mid stack: the save fails on the second (got \"" + r.error.toStdString() + "\")");
        check(!r.appliedIds.contains(stack[2]->id()), "mid stack: the third never ran");
        sameEverywhere(k, k.snap("mid stack (after)"), was, "mid stack: all put back");

        // A write that fails at the end (export.pdb lands last), after
        // three moves landed in OneLibrary and Engine.
        const fs::path obstacle = k.pioneer / "rekordbox" / "export.pdb.tmp-seabass-write";
        fs::create_directories(obstacle / "in the way");
        const std::vector<std::shared_ptr<PendingChange>> three{move(k, "Q1", "F1", "", 4), move(k, "F1/Q1", "F2", "", 5),
                                                                move(k, "P3", "F2", "", 6)};
        const SaveLoopResult f = save(k, three);
        fs::remove_all(obstacle);
        check(!f.error.isEmpty(), "stack, pdb in the way: the save fails");
        sameEverywhere(k, k.snap("stack, pdb in the way (after)"), was, "stack, pdb in the way: all put back");

        // Q1 moves into F2, then P3 into F2: the second Save goes through.
        const std::vector<std::shared_ptr<PendingChange>> again{move(k, "Q1", "F1", "", 7), move(k, "F1/Q1", "F2", "", 8),
                                                                move(k, "P3", "F2", "", 9)};
        const SaveLoopResult g = save(k, again);
        check(g.error.isEmpty() && g.appliedIds == idsOf(again), "the second Save goes through (got \""
                                                                     + g.error.toStdString() + "\")");
        sameEverywhere(k, k.snap("second Save (after)"), expect(was, [](const Snapshot &s, bool) {
                           return moved(moved(moved(s, "Q1", "F1", ""), "F1/Q1", "F2", ""), "P3", "F2", "");
                       }),
                       "the second Save");
        std::cout << "case 14 (a failure mid stack, then a second Save) done\n";
    }

    // 15. A move of a playlist no library has fails, and stops what is
    //     staged after it, which was named by the tree that move leaves.
    {
        const Stick k = stick("missing");
        made.push_back(k.root);
        expectRefused(k, "a playlist no library has",
                      {move(k, "Gone", "F2", "", 1), move(k, "F2/Gone", "F1", "", 2)},
                      {"\"Gone\" is not moved, nothing was changed: no library on the stick has it any more, so "
                       "what was staged after it cannot follow",
                       "Discard the staged changes"});
        std::cout << "case 15 (a playlist no library has stops the rest) done\n";
    }

    // 16. Cancel halfway through a stack: what landed before the cancel
    //     stays, the rest does not run, and a second Save of the rest,
    //     named by the tree the first part left, goes through.
    {
        const Stick k = stick("cancel");
        made.push_back(k.root);
        const auto was = k.snap("cancel (before)");
        const auto first = move(k, "Q1", "F1", "", 1);
        const auto second = move(k, "F1/Q1", "F2", "", 2);
        const SaveLoopResult r = save(k, {first, std::make_shared<CancelHere>(), second});
        g_token = application::CancellationToken();
        check(r.cancelled && r.appliedIds.contains(first->id()) && !r.appliedIds.contains(second->id()),
              "cancel: the first landed, the second did not run (got \"" + r.error.toStdString() + "\")");
        const auto half = expect(was, [](const Snapshot &s, bool) { return moved(s, "Q1", "F1", ""); });
        sameEverywhere(k, k.snap("cancel (after)"), half, "cancel: the first move only");
        const SaveLoopResult g = save(k, {second});
        check(g.error.isEmpty() && g.appliedIds.size() == 1 && g.skippedIds.isEmpty(),
              "cancel, the rest saved: applied (got \"" + g.error.toStdString() + "\")");
        sameEverywhere(k, k.snap("cancel, the rest (after)"),
                       expect(was, [](const Snapshot &s, bool) {
                           return moved(moved(s, "Q1", "F1", ""), "F1/Q1", "F2", "");
                       }),
                       "cancel, the rest");
        std::cout << "case 16 (cancel mid stack) done\n";
    }

    // 17. A new folder moved into F2, a playlist moved into it there, then
    //     the folder moved back out, on all three, in one Save: each named
    //     by the tree the earlier ones leave.
    {
        const Stick k = stick("new-stack");
        made.push_back(k.root);
        const auto was = k.snap("new stack (before)");
        const std::vector<std::shared_ptr<PendingChange>> stack{folder(k, "N"), move(k, "N", "F2", "", 1),
                                                                move(k, "P2", "F2/N", "", 2),
                                                                move(k, "F2/N", "", "F1", 3)};
        const SaveLoopResult r = save(k, stack);
        check(r.error.isEmpty() && r.appliedIds == idsOf(stack) && r.skippedIds.isEmpty(),
              "new stack: all applied (got \"" + r.error.toStdString() + "\")");
        sameEverywhere(k, k.snap("new stack (after)"), expect(was, [](const Snapshot &s, bool f) {
                           return moved(moved(moved(created(s, "N", f), "N", "F2", ""), "P2", "F2/N", ""), "F2/N", "",
                                        "F1");
                       }),
                       "new stack");
        std::cout << "case 17 (a new folder through a stack of moves) done\n";
    }

    // 18. A new folder inside a folder, last there, in all three: beside a
    //     top-level folder of the same name, inside a folder made earlier
    //     in the same Save, and the refusals of a parent that is missing,
    //     a playlist, or holds the name already.
    {
        const Stick k = stick("nested-create");
        made.push_back(k.root);
        const auto was = k.snap("nested (before)");
        const std::vector<std::shared_ptr<PendingChange>> stack{folder(k, "House"), folderIn(k, "F1", "House"),
                                                                folderIn(k, "F1/House", "Deep")};
        const SaveLoopResult r = save(k, stack);
        check(r.error.isEmpty() && r.appliedIds == idsOf(stack) && r.skippedIds.isEmpty(),
              "nested: all three applied (got \"" + r.error.toStdString() + "\")");
        check(stack[0]->id() != stack[1]->id(), "nested: a folder in F1 and one at the top level have their own ids");
        sameEverywhere(k, k.snap("nested (after)"), expect(was, [](const Snapshot &s, bool f) {
                           return createdIn(createdIn(created(s, "House", f), "F1", "House", f), "F1/House", "Deep",
                                            f);
                       }),
                       "nested");
        const auto where = playlistWhereabouts(k.pioneerQ, k.libraryQ, "F1/House/Deep");
        check(where.having == k.list, "nested: the deepest folder is found by its path in all three");

        // The same folder in the same place again: there, a skip.
        const auto before = k.snap("nested again (before)");
        const SaveLoopResult s = save(k, {folderIn(k, "F1", "House")});
        check(s.error.isEmpty() && s.skippedIds.size() == 1, "nested again: skipped (got \"" + s.error.toStdString()
                                                                 + "\")");
        sameEverywhere(k, k.snap("nested again (after)"), before, "nested again: unchanged");

        expectRefused(k, "nested in a missing folder", {folderIn(k, "Nope", "In")},
                      {"The folder \"In\" is not created in \"Nope\", nothing was changed",
                       "rekordbox has no folder \"Nope\" to create it in; create that folder there first",
                       "Engine DJ has no folder \"Nope\" to create it in",
                       "Discard the staged changes, then create the folder again once that is done."});
        expectRefused(k, "nested in a playlist", {folderIn(k, "P2", "In")},
                      {"rekordbox's \"P2\" is a playlist, not a folder, so nothing can go inside it; choose a folder",
                       "Engine DJ's \"P2\" is a playlist with tracks, not a folder"});
        expectRefused(k, "nested over a playlist", {folderIn(k, "F1", "F1A")},
                      {"rekordbox has a playlist of that name in \"F1\"; rename it, or choose another name for the "
                       "folder",
                       "Engine DJ has a playlist of that name in \"F1\""},
                      {"at the top level"});
        expectRefused(k, "nested with a slash", {folderIn(k, "F1", "A/B")}, {"\"A/B\" cannot be a folder name"});
    }
    {
        // Engine alone: its empty F2 is undecided, so it takes the folder
        // as it takes a move.
        const Stick k = stick("nested-engine", Libs{false, false, true});
        made.push_back(k.root);
        const auto was = k.snap("nested Engine (before)");
        const SaveLoopResult r = save(k, {folderIn(k, "F2", "In")});
        check(r.error.isEmpty() && r.appliedIds.size() == 1,
              "nested Engine: applied (got \"" + r.error.toStdString() + "\")");
        same(k.snap("nested Engine (after)").engine, createdIn(was.engine, "F2", "In", false), "nested Engine");
        std::cout << "case 18 (a new folder inside a folder) done\n";
    }

    // 19. Deleting a folder: the empty F2 on its own, on every stick shape;
    //     F1 with its playlists and a subfolder in one Save, the tracks
    //     staying on the stick; F1 still holding playlists at Save
    //     refused, nothing written.
    for (const Libs libs : {Libs{}, Libs{true, false, false}, Libs{false, true, false}, Libs{false, false, true}}) {
        const std::string tag = std::string("delete empty folder (") + (libs.pdb ? "pdb " : "") + (libs.ol ? "ol " : "")
                                + (libs.engine ? "engine" : "") + ")";
        const Stick k = stick(std::string("del-empty-") + (libs.pdb ? "p" : "") + (libs.ol ? "o" : "")
                                  + (libs.engine ? "e" : ""),
                              libs);
        made.push_back(k.root);
        const auto was = k.snap(tag + " (before)");
        const SaveLoopResult r = save(k, {dropFolder(k, "F2")});
        check(r.error.isEmpty() && r.appliedIds.size() == 1 && r.skippedIds.isEmpty(),
              tag + ": applied (got \"" + r.error.toStdString() + "\")");
        sameEverywhere(k, k.snap(tag + " (after)"),
                       expect(was, [](const Snapshot &s, bool) { return removed(s, "F2"); }), tag);
        // Gone everywhere: the same delete again is a skip.
        const SaveLoopResult again = save(k, {dropFolder(k, "F2")});
        check(again.error.isEmpty() && again.skippedIds.size() == 1,
              tag + ", again: skipped (got \"" + again.error.toStdString() + "\")");
    }
    {
        const Stick k = stick("del-full");
        made.push_back(k.root);
        expectRefused(k, "delete a folder still holding playlists", {dropFolder(k, "F1")},
                      {"The folder \"F1\" is not deleted, nothing of it was changed",
                       "rekordbox's \"F1\" still holds playlists or folders",
                       "OneLibrary's \"F1\" still holds playlists or folders",
                       "Engine DJ's \"F1\" still holds playlists",
                       "Keep the folder (its menu, Keep this folder); once that is put right, delete it again."});
        expectRefused(k, "delete a playlist as a folder", {dropFolder(k, "P2")},
                      {"rekordbox's \"P2\" is a playlist, not a folder; delete it as a playlist"});
        // A subfolder first, then F1 with all it holds, as the folder
        // menu stages it: playlists, then folders deepest first.
        const SaveLoopResult c = save(k, {folderIn(k, "F1", "Sub")});
        check(c.error.isEmpty() && c.appliedIds.size() == 1, "delete with content: F1/Sub made");
        const auto was = k.snap("delete with content (before)");
        const std::vector<std::shared_ptr<PendingChange>> stack{dropPlaylist(k, "F1/F1A"), dropPlaylist(k, "F1/F1B"),
                                                                dropFolder(k, "F1/Sub"), dropFolder(k, "F1")};
        const SaveLoopResult r = save(k, stack);
        check(r.error.isEmpty() && r.appliedIds == idsOf(stack) && r.skippedIds.isEmpty(),
              "delete with content: all four applied (got \"" + r.error.toStdString() + "\")");
        sameEverywhere(k, k.snap("delete with content (after)"),
                       expect(was, [](const Snapshot &s, bool) { return removed(s, "F1"); }), "delete with content");
        // The tracks stay: every Engine track row is still there (Q1 and
        // P2, compared above, still list theirs).
        auto db = djinterop::engine::load_database(pathToUtf8(k.library));
        for (const File &f : {A01, A02, A03, A04, A05, B01, C01}) {
            check(db.track_by_id(k.engineId.at(f.relative)).has_value(),
                  std::string("delete with content: Engine keeps the track ") + f.relative);
        }
        std::cout << "case 19 (delete a folder) done\n";
    }

    // 20. A folder whose Engine row lists tracks of its own (rekordbox's
    //     empty folder F2 over Engine's F2 holding a01) is refused at Save
    //     before anything is written, its track list kept.
    {
        const Stick k = stick("del-engine-tracks");
        made.push_back(k.root);
        check(infrastructure::engine::insertIntoEnginePlaylistById(pathToUtf8(k.library), infrastructure::engine::resolveEnginePlaylistId(pathToUtf8(k.library), std::vector<std::string>{"F2"}),
                                                               k.engineId.at(A01.relative), std::nullopt),
              "Engine tracks: a01 listed in F2");
        expectRefused(k, "delete a folder whose Engine row lists tracks", {dropFolder(k, "F2")},
                      {"The folder \"F2\" is not deleted, nothing of it was changed",
                       "Engine DJ's \"F2\" lists tracks of its own"});
        std::cout << "case 20 (a folder over an Engine track list) done\n";
    }

    // 21, 22. A folder's delete guarded by what it held when chosen (the
    //     folder menu's FolderDeleteGuard). 21: its playlists' deletes,
    //     the save's first half, refused before anything is written when
    //     the folder changed since. 22: the folder's own delete, the second
    //     half, its playlists gone: refused when a subfolder came in, and
    //     the text does not say nothing changed; the way back (Undo Last
    //     Save) is the summary's, through leftByOtherEdits.
    const auto guardFor = [](const Stick &k, const std::string &path) {
        auto guard = std::make_shared<FolderDeleteGuard>();
        guard->pioneerRoot = k.pioneerQ;
        guard->enginePath = k.libraryQ;
        guard->titles = split(path);
        guard->expected = folderEntries(folderContents(k.pioneerQ, k.libraryQ, guard->titles));
        guard->folderPaths << QString::fromStdString(path);
        return guard;
    };
    const auto guardedPlaylist = [](const Stick &k, const std::string &path,
                                    const std::shared_ptr<const FolderDeleteGuard> &guard) {
        auto change = std::make_shared<DeletePlaylistChange>(k.pioneerQ, k.libraryQ, path, k.list);
        change->onlyOf(domain::PlaylistPath::of(split(path)));
        change->guardFolder(guard);
        return change;
    };
    const auto guardedFolder = [](const Stick &k, const std::string &path,
                                  const std::shared_ptr<const FolderDeleteGuard> &guard) {
        auto change = std::make_shared<DeleteFolderChange>(k.pioneerQ, k.libraryQ, split(path), k.list);
        change->guardFolder(guard);
        return change;
    };
    {
        const Stick k = stick("del-guard-first");
        made.push_back(k.root);
        const auto guard = guardFor(k, "F1");
        guard->playlistIds << DeletePlaylistChange::idFor("F1/F1A") << DeletePlaylistChange::idFor("F1/F1B");
        const SaveLoopResult c = save(k, {folderIn(k, "F1", "New")});
        check(c.error.isEmpty() && c.appliedIds.size() == 1, "guarded first half: F1/New made");
        expectRefused(k, "guarded first half on a changed folder",
                      {guardedPlaylist(k, "F1/F1A", guard), guardedPlaylist(k, "F1/F1B", guard)},
                      {"The folder \"F1\" is not deleted, nothing of it was changed",
                       "it is not as it was when you chose to delete it", "\"F1/New\" is new in it",
                       "Keep the folder (its menu, Keep this folder)"});
        std::cout << "case 21 (a guarded first half refused) done\n";
    }
    {
        const Stick k = stick("del-guard-second");
        made.push_back(k.root);
        const auto guard = guardFor(k, "F1");
        guard->playlistIds << DeletePlaylistChange::idFor("F1/F1A") << DeletePlaylistChange::idFor("F1/F1B");
        const SaveLoopResult first =
            save(k, {guardedPlaylist(k, "F1/F1A", guard), guardedPlaylist(k, "F1/F1B", guard)});
        check(first.error.isEmpty() && first.appliedIds.size() == 2,
              "guarded second half: the playlists deleted (got \"" + first.error.toStdString() + "\")");
        const SaveLoopResult c = save(k, {folderIn(k, "F1", "Late")});
        check(c.error.isEmpty() && c.appliedIds.size() == 1, "guarded second half: F1/Late made");
        const auto folderDelete = guardedFolder(k, "F1", guard);
        expectRefused(k, "guarded second half after its playlists went", {folderDelete},
                      {"The folder \"F1\" is not deleted: ", "it is not as it was when you chose to delete it",
                       "\"F1/Late\" is new in it"},
                      {"nothing of it was changed"});
        const QString left = folderDelete->leftByOtherEdits({});
        check(left.contains(QStringLiteral("The playlists inside \"F1\" are deleted already"))
                  && left.contains(QStringLiteral("Undo Last Save")),
              "guarded second half: the summary names the way back (got \"" + left.toStdString() + "\")");
        check(folderDelete->leftByOtherEdits({DeletePlaylistChange::idFor("F1/F1A")}).isEmpty(),
              "guarded second half: nothing said while a playlist still waits");
        // F1/Late gone again, the folder is as chosen, and goes.
        const SaveLoopResult d = save(k, {dropFolder(k, "F1/Late")});
        check(d.error.isEmpty() && d.appliedIds.size() == 1, "guarded second half: F1/Late deleted");
        const auto was = k.snap("guarded second half (before)");
        const SaveLoopResult r = save(k, {guardedFolder(k, "F1", guard)});
        check(r.error.isEmpty() && r.appliedIds.size() == 1,
              "guarded second half: F1 deleted (got \"" + r.error.toStdString() + "\")");
        sameEverywhere(k, k.snap("guarded second half (after)"),
                       expect(was, [](const Snapshot &s, bool) { return removed(s, "F1"); }), "guarded second half");
        std::cout << "case 22 (a guarded second half) done\n";
    }

    // 23. OneLibrary deletes by path: a top-level playlist titled "F2/X"
    //     spells the same path as the folder X in F2, so deleting that
    //     folder is refused, both kept.
    {
        const Stick k = stick("del-ol-spelled", Libs{false, true, false});
        made.push_back(k.root);
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(k.pioneer));
            w.createPlaylist("F2", "X", true);
            w.createPlaylistUnder(0, "F2/X", false);
        }
        expectRefused(k, "delete a folder OneLibrary spells twice", {dropFolder(k, "F2/X")},
                      {"The folder \"F2/X\" is not deleted, nothing of it was changed",
                       "OneLibrary has more than one playlist or folder spelled \"F2/X\""});
        std::cout << "case 23 (a folder path OneLibrary spells twice) done\n";
    }

    // 24. A new folder inside P3, an empty playlist in rekordbox and
    //     OneLibrary and an empty row in Engine: what they call it decides
    //     for Engine's row, so it is refused, nothing written.
    {
        const Stick k = stick("new-in-playlist");
        made.push_back(k.root);
        expectRefused(k, "a new folder inside an empty playlist", {folderIn(k, "P3", "Sub")},
                      {"rekordbox's \"P3\" is a playlist, not a folder",
                       "OneLibrary's \"P3\" is a playlist, not a folder"},
                      {"Engine DJ has no folder"});
        std::cout << "case 24 (a new folder inside an empty playlist) done\n";
    }

    // 25. A folder whose Engine row gains a track list after the delete
    //     was chosen: the guarded first half is refused before anything
    //     is written, its playlists kept.
    {
        const Stick k = stick("del-guard-engine-tracks");
        made.push_back(k.root);
        const auto guard = guardFor(k, "F1");
        guard->playlistIds << DeletePlaylistChange::idFor("F1/F1A") << DeletePlaylistChange::idFor("F1/F1B");
        check(infrastructure::engine::insertIntoEnginePlaylistById(pathToUtf8(k.library), infrastructure::engine::resolveEnginePlaylistId(pathToUtf8(k.library), std::vector<std::string>{"F1"}),
                                                               k.engineId.at(A01.relative), std::nullopt),
              "guarded Engine tracks: a01 listed in F1");
        expectRefused(k, "guarded first half over a folder row that gained tracks",
                      {guardedPlaylist(k, "F1/F1A", guard), guardedPlaylist(k, "F1/F1B", guard)},
                      {"The folder \"F1\" is not deleted, nothing of it was changed",
                       "Engine DJ's \"F1\" lists tracks of its own now"});
        std::cout << "case 25 (a guarded folder row that gained tracks) done\n";
    }

    // 26. Two libraries that spell one path for two nodes (rekordbox's
    //     "A" > "B", OneLibrary's "A/B"): one of them gone, or changed,
    //     is a difference all the same.
    {
        const QChar s = FolderEntrySeparator;
        const QString rb = QStringLiteral("F/A/B") + s + s + QStringLiteral("rekordbox");
        const QString ol = QStringLiteral("F/A/B") + s + s + QStringLiteral("onelibrary");
        const QString olFolder = QStringLiteral("F/A/B") + s + QStringLiteral("onelibrary") + s;
        const QString top = QStringLiteral("F") + s + QStringLiteral("onelibrary,rekordbox") + s;
        QStringList was{top, rb, ol};
        was.sort();
        QStringList olGone{top, rb};
        olGone.sort();
        QStringList olChanged{top, rb, olFolder};
        olChanged.sort();
        const QString gone = folderDrift(was, olGone);
        check(gone.contains(QStringLiteral("\"F/A/B\" is in fewer libraries than before")),
              "one path, two nodes: one gone is said (got \"" + gone.toStdString() + "\")");
        const QString changed = folderDrift(was, olChanged);
        check(changed.contains(QStringLiteral("\"F/A/B\" is a folder or a playlist in other libraries")),
              "one path, two nodes: one changed is said (got \"" + changed.toStdString() + "\")");
        check(folderDrift(was, was).isEmpty(), "one path, two nodes: the same lists say nothing");
        std::cout << "case 26 (one path spelled by two libraries) done\n";
    }

    // 27. #360 review MUST 1: a saved folder's mark is in the side store,
    //     and Undo Last Save removes the file the save created; the id the
    //     undo frees is not read as a folder when a new playlist takes it.
    {
        const Stick k = stick("marks-undo");
        made.push_back(k.root);
        const std::string lib = pathToUtf8(k.library);
        const std::string mdb = pathToUtf8(k.library / "Database2" / "m.db");
        check(!fs::exists(marksFileOf(k)), "marks-undo: no store before the save");
        const SaveLoopResult r = save(k, {folder(k, "Fresh")});
        check(r.error.isEmpty(), "marks-undo: the folder save goes through (got \"" + r.error.toStdString() + "\")");
        check(fs::exists(marksFileOf(k)), "marks-undo: the save created the store file");
        const auto marks = marksOf(k);
        check(marks.size() == 1 && marks.begin()->title == "Fresh" && marks.begin()->parentListId == 0,
              "marks-undo: one mark, Fresh at the top level");
        const std::int64_t freshId = marks.empty() ? 0 : marks.begin()->playlistId;
        check(freshId == enginePlaylistId(k, "Fresh"), "marks-undo: the mark names the row");
        check(infrastructure::engine::engineMarkedFolderIds(lib) == std::set<std::int64_t>{freshId},
              "marks-undo: Engine reads the empty row as a folder");
        // Undo Last Save: m.db and the store file both go back.
        const SaveLoopResult u = undo(k, r.backups);
        check(u.error.isEmpty(), "marks-undo: the undo goes through (got \"" + u.error.toStdString() + "\")");
        check(!fs::exists(marksFileOf(k)), "marks-undo: Undo removed the store file the save created");
        // The undo rewrote m.db behind the read copies' back: drop them,
        // or a copy keyed on the old size and second reads the old rows.
        infrastructure::StickReadSnapshots::instance().forget();
        check(enginePlaylistId(k, "Fresh") == -1, "marks-undo: the row is gone with the undo");
        // The next playlist made takes the id over (sqlite_sequence went back
        // with m.db): it is a playlist, not a folder.
        const SaveLoopResult r2 = save(k, {std::make_shared<CreatePlaylistChange>(k.pioneerQ, k.libraryQ, "Reused", k.list)});
        check(r2.error.isEmpty(), "marks-undo: the next playlist's save goes through");
        const std::int64_t reusedId = enginePlaylistId(k, "Reused");
        check(reusedId == freshId, "marks-undo: the id was reused after the undo (got " + std::to_string(reusedId)
                                     + ", wanted " + std::to_string(freshId) + ")");
        check(infrastructure::engine::engineMarkedFolderIds(lib).empty(),
              "marks-undo: a reused id is not a folder");
        const auto infos = infrastructure::engine::listEnginePlaylists(lib);
        const auto found = std::find_if(infos.begin(), infos.end(), [](const auto &i) { return i.path == "Reused"; });
        check(found != infos.end() && !found->folder && found->id == reusedId,
              "marks-undo: the new playlist with the reused id reads as a playlist, not a folder");
        std::cout << "case 27 (undo takes the marks file back; a reused id is not a folder) done\n";
    }

    // 28. #360 review MUST 1: a Manage Backups restore of an older m.db whose
    //     record does not hold the store (it predates the folder's save):
    //     the store file survives, m.db goes back, and the reused id is
    //     still not a folder.
    {
        const Stick k = stick("marks-older-restore");
        made.push_back(k.root);
        const std::string lib = pathToUtf8(k.library);
        const std::string mdb = pathToUtf8(k.library / "Database2" / "m.db");
        // m.db as it was before the folder's save, put back by a record that
        // holds it alone, the way an older backup does.
        const fs::path mdbBefore = k.root / "mdb-before";
        fs::remove_all(mdbBefore);
        fs::create_directories(mdbBefore);
        fs::copy(k.library / "Database2" / "m.db", mdbBefore / "m.db");
        const SaveLoopResult r = save(k, {folder(k, "Fresh")});
        check(r.error.isEmpty(), "marks-older-restore: the folder save goes through");
        const auto marks = marksOf(k);
        check(marks.size() == 1, "marks-older-restore: one mark");
        const std::int64_t freshId = marks.empty() ? 0 : marks.begin()->playlistId;
        // The older record: m.db alone, made before the folder's save.
        fs::copy(mdbBefore / "m.db", k.library / "Database2" / "m.db", fs::copy_options::overwrite_existing);
        for (const char *side : {"m.db-wal", "m.db-shm", "m.db-journal"}) {
            std::error_code ec;
            fs::remove(k.library / "Database2" / side, ec);
        }
        infrastructure::backup::FilesystemBackupStore store(pathToUtf8(k.root / "Seabass" / "backups"));
        const auto record = store.backup({mdb}, "older-record");
        const SaveLoopResult u = undo(k, {{pathToQString(k.root / "Seabass" / "backups"), QString::fromStdString(record.id)}});
        check(u.error.isEmpty(), "marks-older-restore: the restore goes through (got \"" + u.error.toStdString() + "\")");
        check(fs::exists(marksFileOf(k)), "marks-older-restore: the store file is not in that record, it survives");
        check(enginePlaylistId(k, "Fresh") == -1, "marks-older-restore: the row is gone with the restore");
        // The restore rewrote m.db behind the read copies' back: drop them.
        infrastructure::StickReadSnapshots::instance().forget();
        const SaveLoopResult r2 = save(k, {std::make_shared<CreatePlaylistChange>(k.pioneerQ, k.libraryQ, "Reused2", k.list)});
        check(r2.error.isEmpty(), "marks-older-restore: the next playlist's save goes through");
        const std::int64_t reusedId = enginePlaylistId(k, "Reused2");
        check(reusedId == freshId, "marks-older-restore: the id was reused (got " + std::to_string(reusedId) + ")");
        check(infrastructure::engine::engineMarkedFolderIds(lib).empty(),
              "marks-older-restore: the reused id is not a folder though the mark survived");
        std::cout << "case 28 (an older m.db restore leaves the store; a reused id is not a folder) done\n";
    }

    // 29. #360 review SHOULD 3: a save whose marks write fails says so and
    //     goes back whole: no folder in any library, no store file.
    {
        const Stick k = stick("marks-write-fails");
        made.push_back(k.root);
        // The store's folder cannot be made: a file sits where it would go.
        fs::create_directories(k.root / "Seabass");
        { std::ofstream out(k.root / "Seabass" / "engine-folders", std::ios::binary); out << "not a folder"; }
        const auto was = k.snap("marks-write-fails (before)");
        const SaveLoopResult r = save(k, {folder(k, "Fresh")});
        check(!r.error.isEmpty(), "marks-write-fails: the save fails");
        check(r.error.contains(QStringLiteral("engine-folders")),
              "marks-write-fails: the error names the store (got \"" + r.error.toStdString() + "\")");
        check(r.error.contains(QStringLiteral("read-only or full")),
              "marks-write-fails: the error says what to do (got \"" + r.error.toStdString() + "\")");
        const auto now = k.snap("marks-write-fails (after)");
        sameEverywhere(k, now, was, "marks-write-fails: nothing changed anywhere");
        check(!fs::exists(marksFileOf(k)), "marks-write-fails: no store file was made");
        std::cout << "case 29 (a failed marks write fails the save and says why) done\n";
    }

    // 30. #360 review SHOULD 4: a store that cannot be read is an error for
    //     a save, not an empty set: the save fails, and the file is left
    //     byte for byte, not overwritten with only the new marks.
    {
        const Stick k = stick("marks-garbage");
        made.push_back(k.root);
        const SaveLoopResult r0 = save(k, {folder(k, "Kept")});
        check(r0.error.isEmpty(), "marks-garbage: the first folder save goes through");
        const fs::path file = marksFileOf(k);
        check(fs::exists(file), "marks-garbage: the store exists");
        const std::string garbage = "garbage, no header\n";
        { std::ofstream out(file, std::ios::binary | std::ios::trunc); out << garbage; }
        const SaveLoopResult r = save(k, {folder(k, "Fresh")});
        check(!r.error.isEmpty(), "marks-garbage: the save fails on the unreadable store");
        check(r.error.contains(QStringLiteral("folder-marks file")),
              "marks-garbage: the error names the folder-marks file as the cause (got \"" + r.error.toStdString()
                  + "\")");
        // The message spells the file as the system does (backslashes on Windows), not as Qt paths are.
        check(r.error.contains(QString::fromStdString(pathToUtf8(file))),
              "marks-garbage: the error says where that file is (got \"" + r.error.toStdString() + "\")");
        check(r.error.contains(QStringLiteral("not a folder-marks file")),
              "marks-garbage: the error says what is wrong with it (got \"" + r.error.toStdString() + "\")");
        check(r.error.contains(QStringLiteral("move the file off the stick")),
              "marks-garbage: the error says what to do (got \"" + r.error.toStdString() + "\")");
        check(r.error.contains(QStringLiteral("the empty folders it marked read as playlists after that")),
              "marks-garbage: the error says what that means (got \"" + r.error.toStdString() + "\")");
        check(r.error.contains(QStringLiteral("update Seabass")),
              "marks-garbage: the error says to update Seabass for a newer file (got \"" + r.error.toStdString()
                  + "\")");
        check(readWhole(file) == garbage, "marks-garbage: the unreadable store is not overwritten");
        check(enginePlaylistId(k, "Fresh") == -1, "marks-garbage: the folder was not created");
        // A newer version of the store fails the same way, and says to
        // update Seabass for it.
        {
            std::ofstream out(file, std::ios::binary | std::ios::trunc);
            out << "seabass-engine-folder-marks\t99\n";
        }
        const SaveLoopResult r99 = save(k, {folder(k, "Fresh")});
        check(!r99.error.isEmpty(), "marks-garbage: a newer-version store fails the save too");
        check(r99.error.contains(QStringLiteral("folder-marks file")) && r99.error.contains(QString::fromStdString(pathToUtf8(file))),
              "marks-garbage: the newer-version error names the file and where it is (got \""
                  + r99.error.toStdString() + "\")");
        check(r99.error.contains(QStringLiteral("newer than this build reads")),
              "marks-garbage: the newer-version error says what the file is (got \"" + r99.error.toStdString() + "\")");
        check(r99.error.contains(QStringLiteral("update Seabass")),
              "marks-garbage: the newer-version error says what to do (got \"" + r99.error.toStdString() + "\")");
        check(readWhole(file) == "seabass-engine-folder-marks\t99\n",
              "marks-garbage: the newer-version store is not overwritten");
        check(enginePlaylistId(k, "Fresh") == -1, "marks-garbage: still no folder was created");
        // The header alone, without the tab and version: no header either
        // (#360 review SHOULD 2: it once threw std::out_of_range, past the
        // reader's own error and past the read paths' "no marks").
        {
            std::ofstream out(file, std::ios::binary | std::ios::trunc);
            out << "seabass-engine-folder-marks\n";
        }
        bool clean = false;
        try {
            (void)infrastructure::local::readEngineFolderMarks(k.root, infrastructure::engine::engineLibraryUuid(pathToUtf8(k.library)));
        } catch (const infrastructure::local::EngineFolderMarksError &) {
            clean = true;
        } catch (const std::exception &) {
        }
        check(clean, "marks-garbage: a bare header is the reader's own error");
        bool listed = false;
        try {
            listed = infrastructure::local::readEngineFolderMarksOrEmpty(
                         k.root, infrastructure::engine::engineLibraryUuid(pathToUtf8(k.library)))
                         .empty()
                && infrastructure::engine::engineMarkedFolderIds(pathToUtf8(k.library)).empty();
        } catch (const std::exception &) {
        }
        check(listed, "marks-garbage: a bare header reads as no marks on the read paths");
        const SaveLoopResult rBare = save(k, {folder(k, "Fresh")});
        check(rBare.error.contains(QStringLiteral("folder-marks file")),
              "marks-garbage: a bare header fails the save, naming the file (got \"" + rBare.error.toStdString() + "\")");
        std::cout << "case 30 (a garbage or newer store fails the save, says which file and what to do, and is left alone) done\n";
    }

    // 31. #360 review SHOULD 7: through createEnginePlaylistMarkingFolders
    //     itself: a playlist create that makes its folder level marks only
    //     the levels it made (existed[]), the last level stays a playlist
    //     (folderLast=false); moving the marked folder itself keeps its
    //     mark, with the parent the save left.
    {
        const Stick k = stick("marks-through-create");
        made.push_back(k.root);
        const std::string lib = pathToUtf8(k.library);
        auto withTitles = [&](const std::string &path, std::vector<std::string> titles) {
            auto c = std::make_shared<CreatePlaylistChange>(k.pioneerQ, k.libraryQ, path, k.list);
            c->makeFoldersFrom(std::move(titles));
            return c;
        };
        // "NewF/Deep": both levels new; the folder level is marked, the
        // playlist level is not.
        SaveLoopResult r = save(k, {withTitles("NewF/Deep", {"NewF", "Deep"})});
        check(r.error.isEmpty(), "marks-through-create: NewF/Deep save (got \"" + r.error.toStdString() + "\")");
        {
            const auto marks = marksOf(k);
            check(marks.size() == 1 && marks.begin()->title == "NewF" && marks.begin()->parentListId == 0,
                  "marks-through-create: only the folder level is marked");
            check(marks.begin()->playlistId == enginePlaylistId(k, "NewF"), "marks-through-create: the mark names NewF's row");
            const auto infos = infrastructure::engine::listEnginePlaylists(lib);
            const auto nf = std::find_if(infos.begin(), infos.end(), [](const auto &i) { return i.path == "NewF"; });
            const auto deep = std::find_if(infos.begin(), infos.end(), [](const auto &i) { return i.path == "NewF/Deep"; });
            check(nf != infos.end() && nf->folder, "marks-through-create: NewF reads as a folder");
            check(deep != infos.end() && !deep->folder, "marks-through-create: NewF/Deep reads as a playlist");
        }
        // "F2/Deep2": the folder level existed, so nothing new is marked.
        r = save(k, {withTitles("F2/Deep2", {"F2", "Deep2"})});
        check(r.error.isEmpty(), "marks-through-create: F2/Deep2 save");
        check(marksOf(k).size() == 1, "marks-through-create: an existing folder level is not marked again (existed[])");
        // Move the marked folder itself into F2: the mark follows, with the
        // parent the save left on the row.
        r = save(k, {move(k, "NewF", "F2", "")});
        check(r.error.isEmpty(), "marks-through-create: the move of the marked folder (got \"" + r.error.toStdString() + "\")");
        {
            const auto marks = marksOf(k);
            check(marks.size() == 1 && marks.begin()->title == "NewF", "marks-through-create: the mark survived the move");
            const std::int64_t f2 = enginePlaylistId(k, "F2");
            check(marks.begin()->parentListId == f2,
                  "marks-through-create: the mark carries the new parent (got " + std::to_string(marks.begin()->parentListId)
                      + ", wanted " + std::to_string(f2) + ")");
            const auto infos = infrastructure::engine::listEnginePlaylists(lib);
            const auto movedFolder = std::find_if(infos.begin(), infos.end(), [](const auto &i) { return i.path == "F2/NewF"; });
            check(movedFolder != infos.end() && movedFolder->folder,
                  "marks-through-create: the moved folder still reads as a folder");
            check(infrastructure::engine::engineMarkedFolderIds(lib)
                      == std::set<std::int64_t>{marks.begin()->playlistId},
                  "marks-through-create: the moved folder is among the marked");
        }
        // Rename the marked folder: the mark keeps the new title too.
        r = save(k, {std::make_shared<RenamePlaylistChange>(k.pioneerQ, k.libraryQ, "F2/NewF", "RenamedF", k.list)});
        check(r.error.isEmpty(), "marks-through-create: the rename of the marked folder (got \"" + r.error.toStdString() + "\")");
        {
            const auto marks = marksOf(k);
            check(marks.size() == 1 && marks.begin()->title == "RenamedF",
                  "marks-through-create: the mark carries the new title");
            const auto infos = infrastructure::engine::listEnginePlaylists(lib);
            const auto renamed = std::find_if(infos.begin(), infos.end(), [](const auto &i) { return i.path == "F2/RenamedF"; });
            check(renamed != infos.end() && renamed->folder,
                  "marks-through-create: the renamed folder still reads as a folder");
        }
        std::cout << "case 31 (marks through the create and the move/rename of the marked folder) done\n";
    }

    // 32. A stale mark must not survive into a new row that reuses the id
    //     with the same title and parent: the prune runs before the
    //     create, so a save that makes a playlist of the same name again
    //     after an older m.db restore (the mark for the old row still in
    //     the store, which that restore's record does not hold) leaves it
    //     a playlist, not a folder.
    {
        const Stick k = stick("marks-reuse-same-name");
        made.push_back(k.root);
        const std::string lib = pathToUtf8(k.library);
        // m.db as it was before the folder's save, put back over the row the
        // way an older backup's record puts it back.
        const fs::path mdbBefore = k.root / "mdb-before";
        fs::remove_all(mdbBefore);
        fs::create_directories(mdbBefore);
        fs::copy(k.library / "Database2" / "m.db", mdbBefore / "m.db");
        const SaveLoopResult r = save(k, {folder(k, "Fresh")});
        check(r.error.isEmpty(), "marks-reuse-same-name: the folder save goes through (got \""
                                      + r.error.toStdString() + "\")");
        const auto marks = marksOf(k);
        check(marks.size() == 1 && marks.begin()->title == "Fresh" && marks.begin()->parentListId == 0,
              "marks-reuse-same-name: one mark, Fresh at the top level");
        const std::int64_t freshId = marks.empty() ? 0 : marks.begin()->playlistId;
        fs::copy(mdbBefore / "m.db", k.library / "Database2" / "m.db", fs::copy_options::overwrite_existing);
        for (const char *side : {"m.db-wal", "m.db-shm", "m.db-journal"}) {
            std::error_code ec;
            fs::remove(k.library / "Database2" / side, ec);
        }
        // The restore rewrote m.db behind the read copies' back: drop them.
        infrastructure::StickReadSnapshots::instance().forget();
        check(enginePlaylistId(k, "Fresh") == -1, "marks-reuse-same-name: the row is gone with the restore");
        check(marksOf(k).size() == 1, "marks-reuse-same-name: the stale mark is still in the store");
        // The same title at the same parent: the new row takes the id over.
        const SaveLoopResult r2 = save(k, {std::make_shared<CreatePlaylistChange>(k.pioneerQ, k.libraryQ, "Fresh", k.list)});
        check(r2.error.isEmpty(), "marks-reuse-same-name: the playlist's save goes through (got \""
                                      + r2.error.toStdString() + "\")");
        const std::int64_t reusedId = enginePlaylistId(k, "Fresh");
        check(reusedId == freshId, "marks-reuse-same-name: the id was reused (got " + std::to_string(reusedId) + ")");
        check(marksOf(k).empty(), "marks-reuse-same-name: the stale mark was pruned before the create");
        check(!fs::exists(marksFileOf(k)), "marks-reuse-same-name: the store file went with the last mark");
        check(infrastructure::engine::engineMarkedFolderIds(lib).empty(),
              "marks-reuse-same-name: the reused id is not a folder though the title and parent match the mark");
        const auto infos = infrastructure::engine::listEnginePlaylists(lib);
        const auto found = std::find_if(infos.begin(), infos.end(), [](const auto &i) { return i.path == "Fresh"; });
        check(found != infos.end() && !found->folder && found->id == reusedId,
              "marks-reuse-same-name: the new playlist with the reused id reads as a playlist, not a folder");
        std::cout << "case 32 (a same-title same-parent reused id is not a folder: pruned before the create) done\n";
    }

    // 33. Asking where a playlist is (playlistWhereabouts, the stager's
    //     look before a drop) only reads: with m.db in WAL mode and another
    //     connection holding uncheckpointed frames, m.db, -wal and -shm are
    //     byte for byte what they were, and the empty marked folder still
    //     reads as Engine's folder (#360 review MUST: the look once opened
    //     m.db read-write, with BEGIN IMMEDIATE, for the id of an empty
    //     playlist).
    {
        const Stick k = stick("whereabouts-reads-only");
        made.push_back(k.root);
        const SaveLoopResult r = save(k, {folder(k, "Fresh")});
        check(r.error.isEmpty(), "whereabouts-reads-only: the folder save goes through (got \""
                                      + r.error.toStdString() + "\")");
        infrastructure::StickReadSnapshots::instance().forget();
        const fs::path dbDir = k.library / "Database2";
        const std::string mdb = pathToUtf8(dbDir / "m.db");
        sqlite3 *other = nullptr;
        check(sqlite3_open_v2(mdb.c_str(), &other, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK,
              "whereabouts-reads-only: the other program opens m.db");
        check(sqlite3_exec(other,
                           "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;"
                           " CREATE TABLE seabass_probe(x); INSERT INTO seabass_probe VALUES(1);",
                           nullptr, nullptr, nullptr)
                  == SQLITE_OK,
              "whereabouts-reads-only: WAL with frames not yet checkpointed");
        const auto bytes = [&](const char *name) {
            std::ifstream in(dbDir / name, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        };
        const std::string db0 = bytes("m.db"), wal0 = bytes("m.db-wal"), shm0 = bytes("m.db-shm");
        check(!wal0.empty() && !shm0.empty(), "whereabouts-reads-only: -wal and -shm are there");
        const auto where = playlistWhereabouts(k.pioneerQ, k.libraryQ, "Fresh");
        check(where.folders.contains(QStringLiteral("engine")), "whereabouts-reads-only: the marked folder reads as one");
        check(bytes("m.db") == db0, "whereabouts-reads-only: m.db unchanged");
        check(bytes("m.db-wal") == wal0, "whereabouts-reads-only: m.db-wal unchanged");
        check(bytes("m.db-shm") == shm0, "whereabouts-reads-only: m.db-shm unchanged");
        sqlite3_close(other);
        std::cout << "case 33 (where a playlist is: a read that leaves m.db, -wal and -shm as they were) done\n";
    }

    // 34. The marks follow the right row of an "A/B" pair: a top-level
    //     playlist titled "A/B" beside the marked folder B inside the
    //     marked folder A spell the same path. Moving the top-level one
    //     leaves B's mark alone; moving, renaming and deleting B carry
    //     or drop B's mark, and the top-level one is never marked.
    {
        const Stick k = stick("marks-slash-pair", Libs{false, false, true});
        made.push_back(k.root);
        const std::string lib = pathToUtf8(k.library);
        SaveLoopResult r = save(k, {folder(k, "A"), folderIn(k, "A", "B")});
        check(r.error.isEmpty(), "marks-slash-pair: A and A/B saved (got \"" + r.error.toStdString() + "\")");
        const std::int64_t aId = enginePlaylistId(k, "A");
        const std::int64_t f2Id = enginePlaylistId(k, "F2");
        const auto idsB = infrastructure::engine::enginePlaylistIdsByTitles(lib, {"A", "B"});
        const std::int64_t bId = idsB.size() == 1 ? idsB.front() : -1;
        const std::int64_t xId = infrastructure::engine::createEnginePlaylist(lib, {"A/B"}, true);
        infrastructure::StickReadSnapshots::instance().forget();
        check(aId > 0 && bId > 0 && xId > 0 && xId != bId, "marks-slash-pair: three rows, B and the top-level A/B apart");
        const auto infoOf = [&](std::int64_t id) {
            const auto infos = infrastructure::engine::listEnginePlaylists(lib);
            const auto it = std::find_if(infos.begin(), infos.end(), [&](const auto &i) { return i.id == id; });
            return it == infos.end() ? domain::EnginePlaylistInfo{} : *it;
        };
        const auto markOf = [&](std::int64_t id) -> std::optional<infrastructure::local::EngineFolderMark> {
            for (const auto &m : marksOf(k)) {
                if (m.playlistId == id) {
                    return m;
                }
            }
            return std::nullopt;
        };
        check(marksOf(k).size() == 2 && markOf(aId) && markOf(bId) && markOf(bId)->parentListId == aId,
              "marks-slash-pair: A and B are marked, B under A");
        check(!markOf(xId) && !infoOf(xId).folder && infoOf(bId).folder,
              "marks-slash-pair: the top-level A/B is a playlist, B a folder");

        // Move the top-level "A/B" into F2: B's mark stays as it was.
        r = save(k, {std::make_shared<MovePlaylistChange>(k.pioneerQ, k.libraryQ, std::vector<std::string>{"A/B"},
                                                          std::vector<std::string>{"F2"}, "", k.list)});
        check(r.error.isEmpty(), "marks-slash-pair: the move of the top-level A/B (got \"" + r.error.toStdString() + "\")");
        check(infoOf(xId).titles == std::vector<std::string>{"F2", "A/B"}, "marks-slash-pair: the top-level A/B is in F2");
        check(infoOf(bId).titles == std::vector<std::string>{"A", "B"}, "marks-slash-pair: B stayed in A");
        check(markOf(bId) && markOf(bId)->parentListId == aId && markOf(bId)->title == "B" && !markOf(xId),
              "marks-slash-pair: B's mark untouched by the other row's move, that row unmarked");
        check(infoOf(bId).folder && !infoOf(xId).folder, "marks-slash-pair: B still a folder, F2/A/B a playlist");

        // Move B itself into F2: its mark follows, the other row is untouched.
        r = save(k, {move(k, "A/B", "F2", "")});
        check(r.error.isEmpty(), "marks-slash-pair: the move of B (got \"" + r.error.toStdString() + "\")");
        check(infoOf(bId).titles == std::vector<std::string>{"F2", "B"}, "marks-slash-pair: B is in F2");
        check(markOf(bId) && markOf(bId)->parentListId == f2Id,
              "marks-slash-pair: B's mark carries F2 as its parent (got "
                  + std::to_string(markOf(bId) ? markOf(bId)->parentListId : -1) + ", wanted " + std::to_string(f2Id) + ")");
        check(infoOf(bId).folder && !infoOf(xId).folder && !markOf(xId)
                  && infoOf(xId).titles == std::vector<std::string>{"F2", "A/B"},
              "marks-slash-pair: after B's move, B a folder, the other row an unmarked playlist where it was");

        // Rename B: its mark takes the new title.
        r = save(k, {std::make_shared<RenamePlaylistChange>(k.pioneerQ, k.libraryQ, "F2/B", "C", k.list)});
        check(r.error.isEmpty(), "marks-slash-pair: the rename of B (got \"" + r.error.toStdString() + "\")");
        check(markOf(bId) && markOf(bId)->title == "C" && infoOf(bId).folder,
              "marks-slash-pair: B's mark carries the title C, the row still a folder");
        check(infoOf(xId).titles == std::vector<std::string>{"F2", "A/B"} && !infoOf(xId).folder,
              "marks-slash-pair: the rename left the other row alone");

        // Delete it: only A is marked after that, and still a folder.
        r = save(k, {dropFolder(k, "F2/C")});
        check(r.error.isEmpty(), "marks-slash-pair: the delete of C (got \"" + r.error.toStdString() + "\")");
        check(infrastructure::engine::engineMarkedFolderIds(lib) == std::set<std::int64_t>{aId},
              "marks-slash-pair: after the delete only A is marked");
        check(infoOf(aId).folder && !infoOf(xId).folder, "marks-slash-pair: A a folder, the other row a playlist");
        std::cout << "case 34 (marks follow the right row of an \"A/B\" pair through move, rename and delete) done\n";
    }

    {
        // No library may be left with two nodes that read the same: a
        // playlist titled "F1/P2" beside P2 moved into the folder F1
        // (#324). Refused before the first write, in every library.
        const Stick k = stick("reads-the-same");
        made.push_back(k.root);
        const auto titled = [&](const std::string &title) {
            auto change = std::make_shared<CreatePlaylistChange>(k.pioneerQ, k.libraryQ, title, k.list);
            change->makeFoldersFrom({title});
            const SaveLoopResult r = save(k, {change});
            check(r.error.isEmpty(), "reads the same: \"" + title + "\" made (got \"" + r.error.toStdString() + "\")");
        };
        titled("F1/P2");
        titled("F2/F1/F1A");
        titled("F2/New");
        expectRefused(k, "a move onto another's spelling", {move(k, "P2", "F1", "")},
                      {"rekordbox already has a playlist or folder that reads \"F1/P2\"; rename one of them first",
                       "OneLibrary already has a playlist or folder that reads \"F1/P2\"",
                       "Engine DJ already has a playlist or folder that reads \"F1/P2\""});
        expectRefused(k, "a folder whose playlist lands on another's spelling", {move(k, "F1", "F2", "")},
                      {"rekordbox already has a playlist or folder that reads \"F2/F1/F1A\"",
                       "OneLibrary already has a playlist or folder that reads \"F2/F1/F1A\"",
                       "Engine DJ already has a playlist or folder that reads \"F2/F1/F1A\""});
        expectRefused(k, "a new folder on another's spelling",
                      {std::make_shared<CreateFolderChange>(k.pioneerQ, k.libraryQ, "New", k.list,
                                                            std::vector<std::string>{"F2"})},
                      {"rekordbox already has a playlist or folder that reads \"F2/New\"",
                       "OneLibrary already has a playlist or folder that reads \"F2/New\"",
                       "Engine DJ already has a playlist or folder that reads \"F2/New\""});
        std::cout << "case 35 (a move or a new folder onto another's spelling) done\n";
    }

    // 36. #436: a save of playlist edits alone takes its undo copy
    //     alongside, and the folder-marks file is in it, but the marks are
    //     written straight onto the stick. Their write waits for that copy:
    //     the copy waits 300 ms here, so a write that did not wait would
    //     land first. Only while m.db is edited on its local scratch copy:
    //     written straight on the stick, Engine joins the copy first itself
    //     (FormatWriteSession), and the marks would wait anyway.
    {
        const std::string alongside = "taken while the changes were applied to local copies";
        const std::string engineOnCopy = "engine update(s) to a local scratch copy first";
        const auto logOf = [](const Stick &k) { return readWhole(k.root / "Seabass" / "seabass.log"); };
        // What the log gained since `from` (its length before a save).
        const auto logSince = [&](const Stick &k, std::size_t from) {
            const std::string log = logOf(k);
            return from < log.size() ? log.substr(from) : std::string();
        };
        // Back to no delay however the save ends, a throw included.
        struct UndoCopyDelay
        {
            UndoCopyDelay() { SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(300)); }
            ~UndoCopyDelay() { SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(0)); }
            UndoCopyDelay(const UndoCopyDelay &) = delete;
            UndoCopyDelay &operator=(const UndoCopyDelay &) = delete;
        };
        const auto delayed = [&](const Stick &k, std::vector<std::shared_ptr<PendingChange>> changes) {
            const UndoCopyDelay delay;
            return save(k, std::move(changes));
        };
        const auto infoAt = [](const Stick &k, std::int64_t id) {
            for (const auto &info : infrastructure::engine::listEnginePlaylists(pathToUtf8(k.library))) {
                if (info.id == id) {
                    return std::optional<domain::EnginePlaylistInfo>(info);
                }
            }
            return std::optional<domain::EnginePlaylistInfo>();
        };

        // a. The first folder on an Engine-only stick: the marks file is
        //    not there yet, so the copy notes it absent.
        {
            const Stick k = stick("marks-alongside-first", Libs{false, false, true});
            made.push_back(k.root);
            check(!fs::exists(marksFileOf(k)), "marks alongside, first folder: no store before the save");
            const SaveLoopResult r = delayed(k, {folder(k, "M")});
            check(r.error.isEmpty() && r.appliedIds.size() == 1,
                  "marks alongside, first folder: created (got \"" + r.error.toStdString() + "\")");
            check(logOf(k).find(alongside) != std::string::npos,
                  "marks alongside, first folder: precondition, the undo copy ran alongside");
            check(logOf(k).find(engineOnCopy) != std::string::npos,
                  "marks alongside, first folder: precondition, m.db was edited on its scratch copy");
            const std::int64_t id = enginePlaylistId(k, "M");
            check(id > 0 && infrastructure::engine::engineMarkedFolderIds(pathToUtf8(k.library)) == std::set<std::int64_t>{id},
                  "marks alongside, first folder: M is made and marked");
            const SaveLoopResult u = undo(k, r.backups);
            check(u.error.isEmpty(), "marks alongside, first folder: the undo (got \"" + u.error.toStdString() + "\")");
            check(!fs::exists(marksFileOf(k)), "marks alongside, first folder: Undo removed the store the save made");
        }

        // b. A folder Seabass made earlier, moved and renamed: Undo Last
        //    Save takes the marks file back byte for byte, and the folder
        //    reads as a folder again where it was.
        {
            const Stick k = stick("marks-alongside-move", Libs{false, false, true});
            made.push_back(k.root);
            const SaveLoopResult made2 = save(k, {folder(k, "A"), folder(k, "B")});
            check(made2.error.isEmpty(), "marks alongside, move: A and B made (got \"" + made2.error.toStdString() + "\")");
            const std::string before = readWhole(marksFileOf(k));
            const std::int64_t aId = enginePlaylistId(k, "A");
            const std::int64_t bId = enginePlaylistId(k, "B");
            check(marksOf(k).size() == 2, "marks alongside, move: A and B marked");
            const SaveLoopResult r = delayed(
                k, {move(k, "B", "A", ""),
                    std::make_shared<RenamePlaylistChange>(k.pioneerQ, k.libraryQ, "A/B", "C", k.list)});
            check(r.error.isEmpty() && r.appliedIds.size() == 2,
                  "marks alongside, move: moved and renamed (got \"" + r.error.toStdString() + "\")");
            check(logOf(k).find(alongside) != std::string::npos,
                  "marks alongside, move: precondition, the undo copy ran alongside");
            const auto afterMove = infoAt(k, bId);
            check(afterMove && afterMove->path == "A/C" && afterMove->folder, "marks alongside, move: B is A/C, a folder");
            const SaveLoopResult u = undo(k, r.backups);
            check(u.error.isEmpty(), "marks alongside, move: the undo (got \"" + u.error.toStdString() + "\")");
            infrastructure::StickReadSnapshots::instance().forget();
            check(readWhole(marksFileOf(k)) == before, "marks alongside, move: Undo put the marks file back byte for byte");
            const auto back = infoAt(k, bId);
            check(back && back->path == "B" && back->folder,
                  "marks alongside, move: after Undo B is at the top level and reads as a folder (got "
                      + (back ? back->path + (back->folder ? ", a folder" : ", a playlist") : std::string("no row"))
                      + ")");
            const auto a = infoAt(k, aId);
            check(a && a->folder, "marks alongside, move: after Undo A reads as a folder");

            // The last mark gone removes the file: the same wait, and Undo
            // brings the file back. A delete leaves its mark; the next
            // create prunes the marks whose rows are gone.
            const SaveLoopResult d = delayed(
                k, {dropFolder(k, "B"), dropFolder(k, "A"),
                    std::make_shared<CreatePlaylistChange>(k.pioneerQ, k.libraryQ, "Plain", k.list)});
            check(d.error.isEmpty() && d.appliedIds.size() == 3,
                  "marks alongside, delete: both deleted, Plain made (got \"" + d.error.toStdString() + "\")");
            check(!fs::exists(marksFileOf(k)), "marks alongside, delete: no marks left, no store");
            const SaveLoopResult ud = undo(k, d.backups);
            check(ud.error.isEmpty(), "marks alongside, delete: the undo (got \"" + ud.error.toStdString() + "\")");
            infrastructure::StickReadSnapshots::instance().forget();
            check(readWhole(marksFileOf(k)) == before, "marks alongside, delete: Undo put the marks file back byte for byte");
        }

        // c. The undo copy fails (a file where the backups folder goes):
        //    the save refuses before the marks are written, and m.db and
        //    the marks file are the bytes they were.
        {
            const Stick k = stick("marks-alongside-fails", Libs{false, false, true});
            made.push_back(k.root);
            const SaveLoopResult r0 = save(k, {folder(k, "A")});
            check(r0.error.isEmpty(), "marks alongside, copy fails: A made (got \"" + r0.error.toStdString() + "\")");
            const fs::path backups = pathFromUtf8(infrastructure::backup::backupDirForStickRoot(pathToUtf8(k.root)));
            fs::remove_all(backups);
            std::ofstream(backups) << "in the way";
            const fs::path file = marksFileOf(k);
            const fs::path mdb = k.library / "Database2" / "m.db";
            const std::string marksBefore = readWhole(file);
            const std::string mdbBefore = readWhole(mdb);
            // Marked old: a write, and a write put back, both move it.
            const auto old = fs::last_write_time(file) - std::chrono::hours(48);
            fs::last_write_time(file, old);
            const std::size_t logFrom = logOf(k).size();
            const SaveLoopResult r = delayed(k, {folder(k, "Fresh")});
            check(logSince(k, logFrom).find(engineOnCopy) != std::string::npos,
                  "marks alongside, copy fails: precondition, m.db was edited on its scratch copy");
            check(r.error.contains(QStringLiteral("could not back up before saving")),
                  "marks alongside, copy fails: the save refuses (got \"" + r.error.toStdString() + "\")");
            check(readWhole(file) == marksBefore && fs::last_write_time(file) == old,
                  "marks alongside, copy fails: the marks file was not written");
            check(readWhole(mdb) == mdbBefore, "marks alongside, copy fails: m.db unchanged");
            check(enginePlaylistId(k, "Fresh") == -1, "marks alongside, copy fails: no folder Fresh");
        }

        // d. The marks are written, then the save fails later, at the
        //    commit of m.db's scratch copy (a folder where its new copy is
        //    written beside it): the save goes back, and the marks file is
        //    the bytes it was.
        {
            const Stick k = stick("marks-alongside-later-fails", Libs{false, false, true});
            made.push_back(k.root);
            const SaveLoopResult r0 = save(k, {folder(k, "A"), folder(k, "B")});
            check(r0.error.isEmpty(), "marks alongside, later failure: A and B made (got \"" + r0.error.toStdString() + "\")");
            const fs::path file = marksFileOf(k);
            const fs::path mdb = k.library / "Database2" / "m.db";
            const std::string marksBefore = readWhole(file);
            const std::string mdbBefore = readWhole(mdb);
            const fs::path obstacle = k.library / "Database2" / "m.db.tmp-seabass-write";
            fs::create_directories(obstacle / "in the way");
            const auto old = fs::last_write_time(file) - std::chrono::hours(48);
            fs::last_write_time(file, old);
            const std::size_t logFrom = logOf(k).size();
            const SaveLoopResult r = delayed(k, {move(k, "B", "A", "")});
            fs::remove_all(obstacle);
            const std::string log = logSince(k, logFrom);
            check(!r.error.isEmpty(), "marks alongside, later failure: the save fails");
            check(log.find(engineOnCopy) != std::string::npos && log.find(alongside) != std::string::npos,
                  "marks alongside, later failure: precondition, m.db on its scratch copy, the undo copy alongside");
            check(log.find("could not back up before saving") == std::string::npos,
                  "marks alongside, later failure: precondition, the undo copy itself did not fail");
            check(r.error.contains(QStringLiteral("failed to commit the scratch-built engine database")),
                  "marks alongside, later failure: it failed at m.db's commit (got \"" + r.error.toStdString() + "\")");
            // Marked old before the save: moved, the marks were written
            // and then put back, not left alone.
            check(fs::last_write_time(file) != old, "marks alongside, later failure: precondition, the marks were written");
            check(readWhole(file) == marksBefore, "marks alongside, later failure: the marks file put back byte for byte");
            check(readWhole(mdb) == mdbBefore, "marks alongside, later failure: m.db unchanged");
            const auto b = infoAt(k, enginePlaylistId(k, "B"));
            check(b && b->path == "B" && b->folder, "marks alongside, later failure: B where it was, a folder");
        }
        std::cout << "case 36 (folder marks written straight on the stick wait for the undo copy alongside) done\n";
    }

    if (g_failures != 0) {
        std::cerr << "playlist_move_test: " << g_failures << " check(s) failed\n";
        return 1;
    }
    for (const auto &p : made) {
        fs::remove_all(p);
    }
    std::cout << "playlist_move_test: all cases passed\n";
    return 0;
}
