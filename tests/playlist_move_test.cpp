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
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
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
                                    const std::string &before)
{
    return std::make_shared<MovePlaylistChange>(k.pioneerQ, k.libraryQ, split(node), split(parent), before, k.list);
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
                       "a folder cannot go inside itself or one of its own folders; choose a folder outside it"});
        expectMove(k, "refusals: F2 into F1", "F2", "F1", "");
        expectRefused(k, "into its own folder", {move(k, "F1", "F1/F2", "")},
                      {"a folder cannot go inside itself or one of its own folders"});
        expectRefused(k, "into a playlist with tracks", {move(k, "P2", "Q1", "")},
                      {"rekordbox's \"Q1\" is a playlist, not a folder, so nothing can go inside it; choose a folder",
                       "OneLibrary's \"Q1\" is a playlist",
                       "Engine DJ's \"Q1\" is a playlist with tracks, not a folder"});
        // P3 is an empty playlist everywhere: Engine refuses it too, as
        // nothing there tells it from an empty folder and no other library
        // calls it one.
        expectRefused(k, "into an empty playlist", {move(k, "P2", "P3", "")},
                      {"rekordbox's \"P3\" is a playlist, not a folder",
                       "Engine DJ's \"P3\" is an empty playlist, and Engine DJ cannot tell that from an empty folder"});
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
            infrastructure::engine::createEnginePlaylist(pathToUtf8(k.library), "F2/P2");
        }
        expectRefused(k, "a same-title sibling", {move(k, "P2", "F2", "")},
                      {"rekordbox already has a \"P2\" in \"F2\"; rename one of them first",
                       "OneLibrary already has a \"P2\" in \"F2\"", "Engine DJ already has a \"P2\" in \"F2\""});
        std::cout << "case 6b (a same-title sibling) done\n";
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
                       "Engine DJ has a playlist of that name at the top level"});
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
        // Engine alone cannot tell the empty F2 from an empty playlist
        // (case 11), so there the moves go into a folder the same Save
        // makes.
        const std::string into = libs.pdb ? "F2" : "M";
        std::vector<std::shared_ptr<PendingChange>> stack;
        if (!libs.pdb) {
            stack.push_back(std::make_shared<CreateFolderChange>(k.pioneerQ, k.libraryQ, "M", k.list));
        }
        for (auto c : {move(k, "Q1", "F1", ""), move(k, "F1/Q1", into, ""), move(k, "P2", into, "")}) {
            stack.push_back(c);
        }
        const SaveLoopResult r = save(k, stack);
        check(r.error.isEmpty() && static_cast<std::size_t>(r.appliedIds.size()) == stack.size() && r.skippedIds.isEmpty(),
              tag + ": all applied (got \"" + r.error.toStdString() + "\")");
        const auto now = k.snap(tag + " (after)");
        const auto expected = [&](const Snapshot &s) {
            const Snapshot from = libs.pdb ? s : created(s, "M", false);
            return moved(moved(moved(from, "Q1", "F1", ""), "F1/Q1", into, ""), "P2", into, "");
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

    // 11. An empty Engine playlist with no children is no folder Seabass
    //     can tell: nothing there marks a folder. It takes a move only when
    //     rekordbox or OneLibrary call it a folder, or when this Save made
    //     it; a folder is not created over it.
    {
        // Engine only: a folder made in one Save, moved into in the next,
        // is refused; so is a folder over the empty playlist P3.
        const Stick k = stick("engine-empty", Libs{false, false, true});
        made.push_back(k.root);
        const SaveLoopResult c = save(k, {std::make_shared<CreateFolderChange>(k.pioneerQ, k.libraryQ, "M", k.list)});
        check(c.error.isEmpty() && c.appliedIds.size() == 1, "Engine only, a folder alone: created (got \""
                                                                  + c.error.toStdString() + "\")");
        expectRefused(k, "Engine only, into a folder from an earlier Save", {move(k, "P2", "M", "")},
                      {"\"P2\" is not moved, nothing was changed",
                       "Engine DJ's \"M\" is an empty playlist, and Engine DJ cannot tell that from an empty folder; "
                       "make a new folder and move into it in the same Save"});
        expectRefused(k, "Engine only, into an empty playlist", {move(k, "P2", "P3", "")},
                      {"Engine DJ's \"P3\" is an empty playlist"});
        expectRefused(k, "Engine only, a folder over an empty playlist",
                      {std::make_shared<CreateFolderChange>(k.pioneerQ, k.libraryQ, "P3", k.list)},
                      {"The folder \"P3\" is not created, nothing was changed",
                       "Engine DJ has an empty playlist of that name at the top level, which it cannot tell from a "
                       "folder; rename it, or choose another name for the folder"});
        // F2 is an empty Engine playlist too: refused alike.
        expectRefused(k, "Engine only, into F2", {move(k, "Q1", "F2", "")}, {"Engine DJ's \"F2\" is an empty playlist"});
        // A folder that holds something is one: F1 takes a move.
        expectMove(k, "Engine only, into a folder with children", "P2", "F1", "");
    }
    {
        // All three: a folder made in one Save takes a move in the next,
        // as rekordbox and OneLibrary know it as a folder; a create of F2
        // (a folder there, an empty playlist in Engine) is a skip.
        const Stick k = stick("engine-known", Libs{});
        made.push_back(k.root);
        const SaveLoopResult c = save(k, {std::make_shared<CreateFolderChange>(k.pioneerQ, k.libraryQ, "M", k.list)});
        check(c.error.isEmpty() && c.appliedIds.size() == 1, "all three, a folder alone: created");
        expectMove(k, "all three, into a folder from an earlier Save", "P2", "M", "");
        const auto was = k.snap("all three, F2 again (before)");
        const SaveLoopResult s = save(k, {std::make_shared<CreateFolderChange>(k.pioneerQ, k.libraryQ, "F2", k.list)});
        check(s.error.isEmpty() && s.skippedIds.size() == 1, "all three, F2 again: skipped (got \""
                                                                 + s.error.toStdString() + "\")");
        const auto now = k.snap("all three, F2 again (after)");
        same(now.engine, was.engine, "all three, F2 again: Engine unchanged");
    }
    {
        // Engine and OneLibrary, where OneLibrary has P3 as a playlist: no
        // library calls it a folder, so Engine refuses with the others.
        const Stick k = stick("engine-ol", Libs{false, true, true});
        made.push_back(k.root);
        expectRefused(k, "OneLibrary and Engine, into an empty playlist", {move(k, "P2", "P3", "")},
                      {"OneLibrary's \"P3\" is a playlist, not a folder", "Engine DJ's \"P3\" is an empty playlist"});
        expectMove(k, "OneLibrary and Engine, into F2", "Q1", "F2", "");
    }
    std::cout << "case 11 (an empty Engine playlist is no folder) done\n";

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
