// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Putting a folder's playlists in the order Browse shows (#384), through
// the real save loop on a stick holding the same tree in rekordbox's
// export.pdb (tests/fixtures/pdb_playlist_tree/3-folder.pdb), OneLibrary
// and Engine, as playlist_move_test builds it:
//
//   F1/  F1A, F1B     Q1     P2     F2/ (empty)     P3
//
// After every save each library is read back with its own reader and
// compared in full with what the order should give: the level ordered,
// every other level, parent and entry as it was. Cases: three libraries
// in three orders, one lacking a playlist and one with a playlist of its
// own, all end in the order shown; a folder's level; nothing to write is
// a skip; a damaged Engine chain and a folder one library lacks each
// leave that library alone with a note while the others are written;
// two children of one title leave every library alone; a move and an
// order in one save; the backups; Undo Last Save takes the exact bytes
// back; a failure injected halfway through Engine's relink leaves
// every file as it was and Engine readable, and says so without the raw
// reason; a playlist where the folder should be, and a parent link
// broken anywhere in Engine, each leave that library alone with a note.

#include <algorithm>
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
#include <tuple>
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
    k.root = testing::scratchRoot() / ("seabass_playlist_reorder_test_" + name);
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

// Each save and undo reads the stick afresh: the cases write it directly
// in between, behind the read copies' back.
SaveLoopResult save(const Stick &k, std::vector<std::shared_ptr<PendingChange>> changes)
{
    infrastructure::StickReadSnapshots::instance().forget();
    SaveContext ctx(g_token, application::NullProgressReporter::instance(), nullptr, {}, k.libraryQ);
    return runSaveLoop(changes, ctx);
}

// Undo Last Save of one save's backups, the way LibraryEditSession does.
SaveLoopResult undo(const Stick &k, const std::vector<UndoableBackup> &backups)
{
    infrastructure::StickReadSnapshots::instance().forget();
    SaveContext ctx(g_token, application::NullProgressReporter::instance(), nullptr, {}, k.libraryQ);
    std::vector<std::shared_ptr<PendingChange>> changes = {std::make_shared<RestoreBackupsChange>(backups)};
    return runSaveLoop(changes, ctx);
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

// The children of `parent` ("" the top level) by their own titles, in
// their stored order.
std::vector<std::string> levelOf(const Snapshot &s, const std::string &parent)
{
    std::vector<std::string> out;
    // Kept: a range-for over a member of a temporary reads it freed.
    auto levels = levelsOf(s);
    for (const auto &path : levels[parent]) {
        out.push_back(parent.empty() ? path : path.substr(parent.size() + 1));
    }
    return out;
}

// `s` with the level `parent` in `order` (its children's own titles, every
// one of them), nothing else changed.
Snapshot reordered(const Snapshot &s, const std::string &parent, const std::vector<std::string> &order)
{
    Snapshot out = s;
    if (order.size() != levelOf(s, parent).size()) {
        out["<the expected order of " + parent + " is not the whole level>"] = Node{};
        return out;
    }
    for (size_t i = 0; i < order.size(); ++i) {
        const std::string path = parent.empty() ? order[i] : parent + "/" + order[i];
        if (!out.count(path)) {
            out["<" + path + " is not there>"] = Node{};
            continue;
        }
        out[path].index = static_cast<int>(i);
    }
    return out;
}

std::shared_ptr<PendingChange> reorder(const Stick &k, const std::vector<std::string> &folder,
                                       const std::vector<std::string> &order, const std::string &dragged,
                                       const QString &shown = QStringLiteral("onelibrary"))
{
    return std::make_shared<ReorderPlaylistsChange>(k.pioneerQ, k.libraryQ, folder, order, dragged, shown, k.list);
}

bool noted(const SaveLoopResult &r, const std::string &fragment)
{
    return std::any_of(r.notes.begin(), r.notes.end(),
                       [&](const QString &n) { return n.contains(QString::fromStdString(fragment)); });
}

std::string notesOf(const SaveLoopResult &r)
{
    return r.notes.join(QStringLiteral(" | ")).toStdString();
}

// No dash a person would read as one, in any note.
void calm(const SaveLoopResult &r, const std::string &what)
{
    for (const QString &n : r.notes + QStringList{r.error}) {
        check(!n.contains(QStringLiteral("--")) && !n.contains(QChar(0x2014)), what + ": no dashes in \""
                                                                                + n.toStdString() + "\"");
    }
}

// The bytes of the three libraries' files.
struct Bytes
{
    std::string pdb, ol, olWal, mdb;
    bool operator==(const Bytes &) const = default;
};
Bytes bytesOf(const Stick &k)
{
    return {readWhole(k.pioneer / "rekordbox" / "export.pdb"), readWhole(k.pioneer / "rekordbox" / "exportLibrary.db"),
            readWhole(k.pioneer / "rekordbox" / "exportLibrary.db-wal"), readWhole(k.library / "Database2" / "m.db")};
}

// Engine's playlist id by titles, from the top level down.
std::int64_t engineIdOf(const Stick &k, const std::vector<std::string> &titles)
{
    const auto ids = infrastructure::engine::enginePlaylistIdsByTitles(pathToUtf8(k.library), titles);
    return ids.size() == 1 ? ids.front() : -1;
}

// OneLibrary's playlist id by titles.
std::int64_t oneLibraryIdOf(const Stick &k, const std::vector<std::string> &titles)
{
    infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(k.pioneer));
    const auto nodes = playlistNodesByTitles(w.playlistTree(), titles);
    return nodes.size() == 1 ? nodes.front().id : -1;
}

// The stick with three orders at the top level:
//   rekordbox  F1 Q1 P2 F2 P3 OnlyPdb   (a playlist of its own, last)
//   OneLibrary P3 F1 F2 Q1 P2
//   Engine     F1 F2 P3 Q1              (no P2)
void giveThreeOrders(const Stick &k, const std::string &what)
{
    {
        infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(k.pioneer / "rekordbox" / "export.pdb"));
        rows.createPlaylist(0, "OnlyPdb", false);
        check(rows.commit(), what + ": OnlyPdb made in export.pdb");
    }
    {
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(k.pioneer));
        w.movePlaylistUnder(oneLibraryIdOf(k, {"P3"}), 0, oneLibraryIdOf(k, {"F1"}));
        w.movePlaylistUnder(oneLibraryIdOf(k, {"F2"}), 0, oneLibraryIdOf(k, {"Q1"}));
    }
    const std::string lib = pathToUtf8(k.library);
    infrastructure::engine::deleteEnginePlaylistById(lib, engineIdOf(k, {"P2"}));
    infrastructure::engine::moveEnginePlaylistById(lib, engineIdOf(k, {"Q1"}), 0);
    const auto s = k.snap(what + " (three orders)");
    check(levelOf(s.pdb, "") == std::vector<std::string>{"F1", "Q1", "P2", "F2", "P3", "OnlyPdb"},
          what + ": rekordbox's order as planted");
    check(levelOf(s.ol, "") == std::vector<std::string>{"P3", "F1", "F2", "Q1", "P2"}, what + ": OneLibrary's order as planted");
    check(levelOf(s.engine, "") == std::vector<std::string>{"F1", "F2", "P3", "Q1"}, what + ": Engine's order as planted");
}

// Q1 dragged to the front of OneLibrary's order.
const std::vector<std::string> ShownTop{"Q1", "P3", "F1", "F2", "P2"};

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 3) {
        std::cerr << "usage: playlist_reorder_test <pdb_playlist_tree dir> <onelibrary_playlist_tree dir>\n";
        return 2;
    }
    const fs::path pdbFixtures = pathFromUtf8(argv[1]);
    const fs::path olFixture = pathFromUtf8(argv[2]);
    std::vector<fs::path> made;
    const auto stick = [&](const std::string &name) {
        Stick k = makeStick(pdbFixtures, olFixture, name);
        made.push_back(k.root);
        return k;
    };

    // 1. Three libraries in three orders, one lacking P2 and one with a
    //    playlist of its own: each ends in the order shown, what it lacks
    //    left out and its own playlist right after the one it followed;
    //    every other level and entry as it was.
    {
        const Stick k = stick("aligned");
        giveThreeOrders(k, "aligned");
        const auto was = k.snap("aligned (before)");
        // No two of one title at the top level anywhere: Browse stages it.
        check(playlistWhereaboutsByTitles(k.pioneerQ, k.libraryQ, {"Q1"}).levelTwice.empty(),
              "aligned: the lookup finds no two of one title at the top level");
        const SaveLoopResult r = save(k, {reorder(k, {}, ShownTop, "Q1")});
        check(r.error.isEmpty(), "aligned: the save goes through (got \"" + r.error.toStdString() + "\")");
        check(r.appliedIds.size() == 1 && r.skippedIds.isEmpty(), "aligned: applied, not skipped");
        check(r.notes.isEmpty(), "aligned: nothing to note (got \"" + notesOf(r) + "\")");
        const auto now = k.snap("aligned (after)");
        same(now.pdb, reordered(was.pdb, "", {"Q1", "P3", "OnlyPdb", "F1", "F2", "P2"}), "aligned: export.pdb");
        same(now.ol, reordered(was.ol, "", ShownTop), "aligned: OneLibrary");
        same(now.engine, reordered(was.engine, "", {"Q1", "P3", "F1", "F2"}), "aligned: Engine");
        std::cout << "case 1 (three orders end in the one shown) done\n";
    }

    // 2. A folder's level: F1B before F1A. Engine has that order already
    //    and is left as it is; the other two are written.
    {
        const Stick k = stick("folder");
        infrastructure::engine::moveEnginePlaylistById(pathToUtf8(k.library), engineIdOf(k, {"F1", "F1B"}),
                                                       engineIdOf(k, {"F1"}), engineIdOf(k, {"F1", "F1A"}));
        const auto was = k.snap("folder (before)");
        const std::string mdb = readWhole(k.library / "Database2" / "m.db");
        const SaveLoopResult r = save(k, {reorder(k, {"F1"}, {"F1B", "F1A"}, "F1B")});
        check(r.error.isEmpty() && r.appliedIds.size() == 1, "folder: applied (got \"" + r.error.toStdString() + "\")");
        const auto now = k.snap("folder (after)");
        same(now.pdb, reordered(was.pdb, "F1", {"F1B", "F1A"}), "folder: export.pdb");
        same(now.ol, reordered(was.ol, "F1", {"F1B", "F1A"}), "folder: OneLibrary");
        same(now.engine, was.engine, "folder: Engine as it was");
        check(readWhole(k.library / "Database2" / "m.db") == mdb, "folder: m.db not written, its order was that");
        std::cout << "case 2 (a folder's level) done\n";
    }

    // 3. In that order everywhere already: nothing written, a skip.
    {
        const Stick k = stick("skip");
        const auto was = k.snap("skip (before)");
        const Bytes before = bytesOf(k);
        const SaveLoopResult r = save(k, {reorder(k, {}, {"F1", "Q1", "P2", "F2", "P3"}, "Q1")});
        check(r.error.isEmpty() && r.skippedIds.size() == 1,
              "skip: skipped, no error (got \"" + r.error.toStdString() + "\", applied "
                  + std::to_string(r.appliedIds.size()) + ", skipped " + std::to_string(r.skippedIds.size()) + ")");
        // Nothing was left to do: an ordinary skip, not one left alone.
        check(r.leftAloneIds.isEmpty(), "skip: not left alone");
        check(bytesOf(k).pdb == before.pdb && bytesOf(k).mdb == before.mdb, "skip: export.pdb and m.db not written");
        sameEverywhere(k, k.snap("skip (after)"), was, "skip");
        std::cout << "case 3 (nothing to write is a skip) done\n";
    }

    // 4. Engine's chain at the top level damaged (P3 points back at F1):
    //    Engine keeps it as it is, the summary says what, why and what
    //    next, the other two are written and the save goes through.
    {
        const Stick k = stick("damaged");
        const std::string mdbFile = pathToUtf8(k.library / "Database2" / "m.db");
        {
            sqlite3 *db = nullptr;
            sqlite3_open_v2(mdbFile.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
            const std::string sql = "UPDATE Playlist SET nextListId = " + std::to_string(engineIdOf(k, {"F1"}))
                                    + " WHERE id = " + std::to_string(engineIdOf(k, {"P3"})) + ";";
            check(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK, "damaged: the chain is broken");
            sqlite3_close(db);
        }
        check(!infrastructure::engine::engineChildrenInOrder(pathToUtf8(k.library), 0), "damaged: Engine's top level does not walk");
        Stick only = k;
        only.libs.engine = false;
        const auto was = only.snap("damaged (before)");
        const std::string mdb = readWhole(k.library / "Database2" / "m.db");
        const SaveLoopResult r = save(k, {reorder(k, {}, {"P3", "F2", "F1", "P2", "Q1"}, "P3")});
        check(r.error.isEmpty() && r.appliedIds.size() == 1, "damaged: the save goes through (got \""
                                                                 + r.error.toStdString() + "\")");
        check(noted(r, "The top level of the playlist list keeps its own order in Engine DJ: Seabass found damaged "
                       "playlist links in Engine DJ's library and does not change it then. rekordbox and OneLibrary "
                       "have the new order. Export the library to the stick again from Engine DJ to repair it, then "
                       "drag here again."),
              "damaged: the note says what, why and what next (got \"" + notesOf(r) + "\")");
        calm(r, "damaged");
        check(readWhole(k.library / "Database2" / "m.db") == mdb, "damaged: m.db untouched");
        const auto now = only.snap("damaged (after)");
        same(now.pdb, reordered(was.pdb, "", {"P3", "F2", "F1", "P2", "Q1"}), "damaged: export.pdb written");
        same(now.ol, reordered(was.ol, "", {"P3", "F2", "F1", "P2", "Q1"}), "damaged: OneLibrary written");
        std::cout << "case 4 (a damaged Engine chain is left alone with a note) done\n";
    }

    // 5. A folder Engine lacks: Engine is left alone with a note naming
    //    it, the other two are written.
    {
        const Stick k = stick("missing");
        infrastructure::engine::deleteEnginePlaylistById(pathToUtf8(k.library), engineIdOf(k, {"F1"}));
        const auto was = k.snap("missing (before)");
        const SaveLoopResult r = save(k, {reorder(k, {"F1"}, {"F1B", "F1A"}, "F1B")});
        check(r.error.isEmpty() && r.appliedIds.size() == 1, "missing: the save goes through (got \""
                                                                 + r.error.toStdString() + "\")");
        check(noted(r, "Engine DJ keeps its own order of \"F1\": it has no such folder, so nothing needs doing "
                       "there. rekordbox and OneLibrary have the new order."),
              "missing: the note names Engine DJ (got \"" + notesOf(r) + "\")");
        calm(r, "missing");
        const auto now = k.snap("missing (after)");
        same(now.pdb, reordered(was.pdb, "F1", {"F1B", "F1A"}), "missing: export.pdb written");
        same(now.ol, reordered(was.ol, "F1", {"F1B", "F1A"}), "missing: OneLibrary written");
        same(now.engine, was.engine, "missing: Engine as it was");
        std::cout << "case 5 (a folder one library lacks is noted) done\n";
    }

    // 6. Two children of one title in F2 in rekordbox (planted by
    //    respelling "Dux" in the file): no library is written, and the
    //    note says why and what next. Two of one title in the order shown
    //    are the same.
    {
        const Stick k = stick("twice");
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(k.pioneer / "rekordbox" / "export.pdb"));
            std::uint32_t f2 = 0;
            for (const auto &n : rows.playlistTree()) {
                f2 = n.parentId == 0 && n.name == "F2" ? n.id : f2;
            }
            rows.createPlaylist(f2, "Dup", false);
            rows.createPlaylist(f2, "Dux", false);
            rows.createPlaylist(f2, "Other", false);
            check(rows.commit(), "twice: export.pdb's F2 filled");
        }
        {
            const fs::path pdb = k.pioneer / "rekordbox" / "export.pdb";
            std::string b = readWhole(pdb);
            // Every copy: each create rewrote the level, and a deleted
            // row's bytes stay on its page.
            const std::string dux = std::string("\x09") + "Dux";
            int respelled = 0;
            for (size_t at = b.find(dux); at != std::string::npos; at = b.find(dux, at + 1)) {
                b[at + 3] = 'p';
                ++respelled;
            }
            check(respelled > 0, "twice: \"Dux\" respelled");
            std::ofstream(pdb, std::ios::binary | std::ios::trunc) << b;
        }
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(k.pioneer));
            w.createPlaylist("F2", "Dup", false);
            w.createPlaylist("F2", "Other", false);
        }
        infrastructure::engine::createEnginePlaylist(pathToUtf8(k.library), {"F2", "Dup"});
        infrastructure::engine::createEnginePlaylist(pathToUtf8(k.library), {"F2", "Other"});
        // Told before staging (#384 follow-up): the lookup by titles that
        // Browse makes when a drop is staged names rekordbox and the
        // title for F2's level, whether the dragged row is there yet
        // (Other) or is being moved in (Q1), and nothing for a level
        // without two of one title.
        const auto twiceAt = [&](const std::vector<std::string> &titles) {
            std::string said;
            for (const auto &[library, title] : playlistWhereaboutsByTitles(k.pioneerQ, k.libraryQ, titles).levelTwice) {
                said += (said.empty() ? "" : " ") + library.toStdString() + ":" + title;
            }
            return said;
        };
        check(twiceAt({"F2", "Other"}) == "rekordbox:Dup",
              "twice: the lookup names rekordbox's two \"Dup\" (got \"" + twiceAt({"F2", "Other"}) + "\")");
        check(twiceAt({"F2", "Q1"}) == "rekordbox:Dup",
              "twice: also for a row moved in (got \"" + twiceAt({"F2", "Q1"}) + "\")");
        check(twiceAt({"Q1"}).empty(), "twice: the top level has none (got \"" + twiceAt({"Q1"}) + "\")");
        check(twiceAt({"F1", "F1B"}).empty(), "twice: F1 has none (got \"" + twiceAt({"F1", "F1B"}) + "\")");
        Stick noPdb = k;
        noPdb.libs.pdb = false;
        const auto was = noPdb.snap("twice (before)");
        const Bytes before = bytesOf(k);
        SaveLoopResult r = save(k, {reorder(k, {"F2"}, {"Other", "Dup"}, "Other")});
        check(r.error.isEmpty() && r.skippedIds.size() == 1,
              "twice: a skip, no error (got \"" + r.error.toStdString() + "\")");
        // Left alone, so the summary says the note's reason, not "changed
        // on the stick after the scan".
        check(r.leftAloneIds == r.skippedIds, "twice: the skip is left alone");
        check(noted(r, "The new order of \"F2\" is not saved in any library: rekordbox has two playlists called "
                       "\"Dup\" there, and Seabass cannot tell them apart. Rename one of them, then drag again."),
              "twice: the note (got \"" + notesOf(r) + "\")");
        calm(r, "twice");
        check(bytesOf(k).pdb == before.pdb && bytesOf(k).mdb == before.mdb, "twice: export.pdb and m.db not written");
        sameEverywhere(noPdb, noPdb.snap("twice (after)"), was, "twice: OneLibrary and Engine as they were");

        r = save(k, {reorder(k, {"F2"}, {"Dup", "Other", "Dup"}, "Other")});
        check(r.error.isEmpty() && r.skippedIds.size() == 1, "twice in the order: a skip");
        check(r.leftAloneIds == r.skippedIds, "twice in the order: the skip is left alone");
        check(noted(r, "two playlists there are called \"Dup\""), "twice in the order: the note (got \"" + notesOf(r) + "\")");
        check(bytesOf(k).pdb == before.pdb && bytesOf(k).mdb == before.mdb, "twice in the order: nothing written");
        std::cout << "case 6 (two of one title leave every library alone) done\n";
    }

    // 7. A move in last, then that folder's order, in one save: the drop
    //    between two rows of another folder.
    {
        const Stick k = stick("move-then-order");
        const auto was = k.snap("move-then-order (before)");
        const auto mover = std::make_shared<MovePlaylistChange>(k.pioneerQ, k.libraryQ, std::vector<std::string>{"Q1"},
                                                                std::vector<std::string>{"F1"}, std::string(), k.list);
        const SaveLoopResult r = save(k, {mover, reorder(k, {"F1"}, {"F1A", "Q1", "F1B"}, "Q1")});
        check(r.error.isEmpty() && r.appliedIds.size() == 2, "move-then-order: both applied (got \""
                                                                 + r.error.toStdString() + "\")");
        const auto now = k.snap("move-then-order (after)");
        for (const auto &[got, before, library] : {std::tuple{&now.pdb, &was.pdb, "export.pdb"},
                                                   std::tuple{&now.ol, &was.ol, "OneLibrary"},
                                                   std::tuple{&now.engine, &was.engine, "Engine"}}) {
            check(levelOf(*got, "F1") == std::vector<std::string>{"F1A", "Q1", "F1B"},
                  std::string("move-then-order: F1 in the order shown in ") + library);
            check(levelOf(*got, "") == std::vector<std::string>{"F1", "P2", "F2", "P3"},
                  std::string("move-then-order: Q1 left the top level in ") + library);
            check(got->count("F1/Q1") && before->count("Q1") && got->at("F1/Q1").entries == before->at("Q1").entries,
                  std::string("move-then-order: Q1's entries went along in ") + library);
        }
        std::cout << "case 7 (a move and an order in one save) done\n";
    }

    // 8. The backups: export.pdb, exportLibrary.db and m.db, under the
    //    change's own label.
    {
        const Stick k = stick("backups");
        SaveContext ctx(g_token, application::NullProgressReporter::instance(), nullptr, {}, k.libraryQ);
        const auto targets = reorder(k, {}, ShownTop, "Q1")->filesToBackup(ctx);
        std::set<std::string> files;
        for (const auto &t : targets) {
            files.insert(pathToUtf8(fs::path(pathFromUtf8(t.file)).filename()));
            check(t.label == "playlist-order", "backups: labelled playlist-order (got " + t.label + ")");
        }
        check(files == std::set<std::string>{"export.pdb", "exportLibrary.db", "m.db"},
              "backups: export.pdb, exportLibrary.db and m.db");
        std::cout << "case 8 (the backups) done\n";
    }

    // 9. Undo Last Save takes every library back to its exact bytes.
    {
        const Stick k = stick("undo");
        giveThreeOrders(k, "undo");
        infrastructure::StickReadSnapshots::instance().forget();
        const Bytes before = bytesOf(k);
        const SaveLoopResult r = save(k, {reorder(k, {}, ShownTop, "Q1")});
        check(r.error.isEmpty() && r.appliedIds.size() == 1, "undo: the save goes through");
        check(!(bytesOf(k) == before), "undo: the save wrote");
        const SaveLoopResult u = undo(k, r.backups);
        check(u.error.isEmpty(), "undo: the undo goes through (got \"" + u.error.toStdString() + "\")");
        const Bytes after = bytesOf(k);
        check(after.pdb == before.pdb, "undo: export.pdb byte for byte as before");
        check(after.ol == before.ol && after.olWal == before.olWal, "undo: exportLibrary.db byte for byte as before");
        check(after.mdb == before.mdb, "undo: m.db byte for byte as before");
        std::cout << "case 9 (undo restores the exact bytes) done\n";
    }

    // 10. A failure injected halfway through Engine's relink, after
    //     rekordbox and OneLibrary took the order: the save fails and goes
    //     back whole, every file as it was, Engine's chain walking. Saved
    //     again without the failure it lands, and Undo Last Save takes
    //     the bytes back to before both.
    {
        const Stick k = stick("crash");
        giveThreeOrders(k, "crash");
        infrastructure::StickReadSnapshots::instance().forget();
        const auto was = k.snap("crash (before)");
        const Bytes before = bytesOf(k);
        int reached = 0;
        infrastructure::engine::engineRelinkStepForTesting() = [&](int step) {
            reached = step;
            if (step == 2) {
                throw std::runtime_error("the stick went away");
            }
        };
        const SaveLoopResult r = save(k, {reorder(k, {}, ShownTop, "Q1")});
        infrastructure::engine::engineRelinkStepForTesting() = nullptr;
        check(reached == 2, "crash: the relink reached its second step");
        // What, why and next for the person; the raw reason only in the log.
        check(!r.error.isEmpty() && r.error.contains(QStringLiteral("is not saved, and nothing was changed"))
                  && r.error.contains(QStringLiteral("Save again")),
              "crash: the save fails and says what, why and next (got \"" + r.error.toStdString() + "\")");
        check(!r.error.contains(QStringLiteral("the stick went away")),
              "crash: the raw reason is not shown (got \"" + r.error.toStdString() + "\")");
        calm(r, "crash");
        infrastructure::StickReadSnapshots::instance().forget();
        const Bytes failed = bytesOf(k);
        check(failed.pdb == before.pdb, "crash: export.pdb as it was");
        check(failed.ol == before.ol, "crash: exportLibrary.db as it was");
        check(failed.mdb == before.mdb, "crash: m.db byte for byte as it was");
        check(infrastructure::engine::engineChildrenInOrder(pathToUtf8(k.library), 0).has_value(),
              "crash: Engine's chain walks");
        sameEverywhere(k, k.snap("crash (after the failure)"), was, "crash: every library reads as it did");

        const SaveLoopResult again = save(k, {reorder(k, {}, ShownTop, "Q1")});
        check(again.error.isEmpty() && again.appliedIds.size() == 1, "crash: saved again, it lands (got \""
                                                                         + again.error.toStdString() + "\")");
        same(k.snap("crash (saved again)").engine, reordered(was.engine, "", {"Q1", "P3", "F1", "F2"}),
             "crash: Engine in the order shown");
        const SaveLoopResult u = undo(k, again.backups);
        check(u.error.isEmpty(), "crash: the undo goes through (got \"" + u.error.toStdString() + "\")");
        const Bytes undone = bytesOf(k);
        check(undone.pdb == before.pdb && undone.ol == before.ol && undone.mdb == before.mdb,
              "crash: Undo Last Save takes every file back to its bytes before both saves");
        std::cout << "case 10 (a failure halfway through Engine's relink) done\n";
    }

    // 11. Not a folder there. a) F1 holds no playlists in Engine (they are
    //     deleted there, F1 kept): Engine is left alone with a note, the
    //     other two are written. b) "P2", a playlist in every library:
    //     each says so in a note, nothing is written, a skip.
    {
        const Stick k = stick("notfolder");
        const std::string lib = pathToUtf8(k.library);
        infrastructure::engine::deleteEnginePlaylistById(lib, engineIdOf(k, {"F1", "F1A"}));
        infrastructure::engine::deleteEnginePlaylistById(lib, engineIdOf(k, {"F1", "F1B"}));
        const auto was = k.snap("notfolder (before)");
        const std::string mdb = readWhole(k.library / "Database2" / "m.db");
        const SaveLoopResult r = save(k, {reorder(k, {"F1"}, {"F1B", "F1A"}, "F1B")});
        check(r.error.isEmpty() && r.appliedIds.size() == 1 && r.skippedIds.isEmpty(),
              "notfolder: the save goes through (got \"" + r.error.toStdString() + "\")");
        check(noted(r, "Engine DJ keeps its own order of \"F1\": there it holds no playlists, so there is nothing "
                       "to put in order. rekordbox and OneLibrary have the new order."),
              "notfolder: the note says what, why and what next (got \"" + notesOf(r) + "\")");
        calm(r, "notfolder");
        check(readWhole(k.library / "Database2" / "m.db") == mdb, "notfolder: m.db untouched");
        const auto now = k.snap("notfolder (after)");
        same(now.pdb, reordered(was.pdb, "F1", {"F1B", "F1A"}), "notfolder: export.pdb written");
        same(now.ol, reordered(was.ol, "F1", {"F1B", "F1A"}), "notfolder: OneLibrary written");
        same(now.engine, was.engine, "notfolder: Engine as it was");
        // The same drop again on rekordbox and Engine DJ alone: rekordbox
        // has that order already (an ordinary no-write), Engine DJ is left
        // alone, and its note names rekordbox as the one with the order.
        Stick two = k;
        two.list = QStringList{QStringLiteral("rekordbox"), QStringLiteral("engine")};
        const SaveLoopResult again = save(two, {reorder(two, {"F1"}, {"F1B", "F1A"}, "F1B")});
        check(again.error.isEmpty() && again.leftAloneIds.size() == 1,
              "notfolder again: left alone (got \"" + again.error.toStdString() + "\")");
        check(noted(again, "Engine DJ keeps its own order of \"F1\": there it holds no playlists, so there is "
                           "nothing to put in order. rekordbox has the new order."),
              "notfolder again: the note names rekordbox alone (got \"" + notesOf(again) + "\")");

        const Stick p = stick("playlist");
        const Bytes before = bytesOf(p);
        const SaveLoopResult q = save(p, {reorder(p, {"P2"}, {"X"}, "X")});
        check(q.error.isEmpty() && q.skippedIds.size() == 1,
              "playlist: a skip, no error (got \"" + q.error.toStdString() + "\")");
        check(q.leftAloneIds == q.skippedIds, "playlist: the skip is left alone");
        for (const char *library : {"rekordbox", "OneLibrary"}) {
            check(noted(q, std::string(library) + " keeps its own order of \"P2\": there it is a playlist, not a "
                                                  "folder, so it holds no playlists to order; nothing needs doing."),
                  std::string("playlist: ") + library + " says it is a playlist there (got \"" + notesOf(q) + "\")");
        }
        // Nothing written anywhere: no note says another library has it.
        check(noted(q, "Engine DJ keeps its own order of \"P2\": there it holds no playlists, so there is nothing "
                       "to put in order. Nothing was changed in any library."),
              "playlist: Engine DJ says so too, and that nothing changed (got \"" + notesOf(q) + "\")");
        check(!noted(q, "the new order"), "playlist: no note claims a library has the new order (got \""
                                              + notesOf(q) + "\")");
        calm(q, "playlist");
        const Bytes after = bytesOf(p);
        check(after.pdb == before.pdb && after.mdb == before.mdb, "playlist: export.pdb and m.db not written");
        std::cout << "case 11 (a playlist where the folder should be is left alone with a note) done\n";
    }

    // 12. A parent link broken far from the folder (P2 under a row 9999
    //     that does not exist): Engine is left alone with the note, the
    //     other two are written and the save goes through.
    {
        const Stick k = stick("parent");
        const std::string mdbFile = pathToUtf8(k.library / "Database2" / "m.db");
        {
            sqlite3 *db = nullptr;
            sqlite3_open_v2(mdbFile.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
            const std::string sql =
                "UPDATE Playlist SET parentListId = 9999 WHERE id = " + std::to_string(engineIdOf(k, {"P2"})) + ";";
            check(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK, "parent: P2's parent broken");
            sqlite3_close(db);
        }
        Stick only = k;
        only.libs.engine = false;
        const auto was = only.snap("parent (before)");
        const std::string mdb = readWhole(k.library / "Database2" / "m.db");
        const SaveLoopResult r = save(k, {reorder(k, {"F1"}, {"F1B", "F1A"}, "F1B")});
        check(r.error.isEmpty() && r.appliedIds.size() == 1 && r.skippedIds.isEmpty(),
              "parent: the save goes through (got \"" + r.error.toStdString() + "\")");
        check(noted(r, "\"F1\" keeps its own order in Engine DJ: Seabass found damaged playlist links in Engine DJ's "
                       "library"),
              "parent: the note says what, why and what next (got \"" + notesOf(r) + "\")");
        calm(r, "parent");
        check(readWhole(k.library / "Database2" / "m.db") == mdb, "parent: m.db untouched");
        const auto now = only.snap("parent (after)");
        same(now.pdb, reordered(was.pdb, "F1", {"F1B", "F1A"}), "parent: export.pdb written");
        same(now.ol, reordered(was.ol, "F1", {"F1B", "F1A"}), "parent: OneLibrary written");
        std::cout << "case 12 (a broken parent anywhere in Engine is left alone with a note) done\n";
    }

    if (g_failures != 0) {
        std::cerr << "playlist_reorder_test: " << g_failures << " check(s) failed\n";
        return 1;
    }
    for (const auto &p : made) {
        fs::remove_all(p);
    }
    std::cout << "playlist_reorder_test: all cases passed\n";
    return 0;
}
