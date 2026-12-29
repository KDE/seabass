// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Engine's half of the playlist repair (#61), through the real save loop:
// AlignPlaylistChange adds a track to and takes one out of an Engine
// playlist, and RemoveDanglingPlaylistEntriesChange deletes entries that
// name no track while the rest keep their order.
//
// Then the two resolutions of a playlist only some libraries have, on a
// stick with all three (rekordbox's export.pdb from
// tests/fixtures/pdb_playlist_tree/3-folder.pdb, the OneLibrary database
// rekordbox started from, an Engine library built beside them): Follow
// Engine creates the playlist in rekordbox and OneLibrary holding the
// tracks they list, and Library Health's DeletePlaylistChange deletes a
// playlist from every library that has it, tracks kept.

#include <QByteArray>
#include <QCryptographicHash>
#include <QFile>
#include <QRegularExpression>
#include <QString>
#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "application/ports/cancellation_token.hpp"
#include "application/path_key.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/playlist_sync.hpp"
#include "gui/edit/changes/align_playlist_change.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/engine_playlist_changes.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/remove_dangling_playlist_entries_change.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "infrastructure/local/playlist_tracks_children_file.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "scratch_path.hpp"
#include "unread_engine_playlists_fixture.hpp"

// After the project's headers: sqlcipher_dyn.hpp (through the OneLibrary
// writer) declares names sqlite3.h defines as macros.
#include <sqlite3.h>

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

std::vector<std::int64_t> members(const fs::path &library, const std::string &name)
{
    auto db = djinterop::engine::load_database(pathToUtf8(library));
    for (const auto &pl : db.root_playlists()) {
        if (pl.name() == name) {
            std::vector<std::int64_t> ids;
            for (const auto &t : pl.tracks()) {
                ids.push_back(t.id());
            }
            return ids;
        }
    }
    return {};
}

domain::Track engineRow(std::int64_t id)
{
    domain::Track t;
    t.format = "engine";
    t.sourceId = std::to_string(id);
    return t;
}

// The files of the three-library stick, under its Contents/, with their
// export.pdb row ids (3-folder.pdb).
const char *const A01 = "Tone Artist 01/Tone Album 01/a01.mp3";
const char *const A02 = "Tone Artist 02/Tone Album 02/a02.mp3";
const char *const A03 = "Tone Artist 03/Tone Album 03/a03.mp3";
const char *const A04 = "Tone Artist 04/Tone Album 04/a04.mp3";
const char *const A05 = "Tone Artist 05/Tone Album 01/a05.mp3";
// On the stick for Engine only: rekordbox and OneLibrary do not list it.
const char *const X99 = "Engine Only/x99.mp3";

domain::Track catalogRow(const std::string &format, const std::string &id, const std::string &file,
                         std::vector<std::string> playlists = {})
{
    domain::Track t;
    t.format = format;
    t.sourceId = id;
    t.filePath = file;
    t.title = file;
    for (auto &p : playlists) {
        t.playlists.push_back({p, -1});
    }
    return t;
}

std::vector<uint32_t> pdbMembers(const fs::path &pioneer, const std::string &playlist)
{
    const auto ids = infrastructure::rekordbox::rekordboxPlaylistIdsByPath(pathToUtf8(pioneer));
    const auto it = ids.find(playlist);
    if (it == ids.end()) {
        return {};
    }
    return infrastructure::rekordbox::PdbRowWriter(pathToUtf8(pioneer / "rekordbox" / "export.pdb"))
        .playlistTrackIds(it->second);
}

// OneLibrary's playlist as the files its rows list, in order; empty when
// there is no such playlist.
std::vector<std::string> oneLibraryMembers(const fs::path &pioneer, const std::string &playlist,
                                           const std::vector<std::string> &files)
{
    infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
    if (w.playlistCountAtPath(playlist) == 0) {
        return {};
    }
    std::map<int64_t, std::string> fileOf;
    for (const auto &f : files) {
        try {
            for (const auto id : w.contentIdsForFile(f)) {
                fileOf[id] = f;
            }
        } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
        }
    }
    std::vector<std::string> out;
    for (const auto &[contentId, sequence] : w.playlistContent(playlist)) {
        out.push_back(fileOf.contains(contentId) ? fileOf.at(contentId) : "?");
    }
    return out;
}

// An earlier change of the save that makes a top-level Engine playlist
// spelling `path` beside the folder that spells it already, through the
// save's Engine session forced onto a scratch copy: the stick's m.db
// does not have it until the save commits.
class EngineSlashTwin : public PendingChange
{
public:
    EngineSlashTwin(QString enginePath, std::string path) : m_enginePath(std::move(enginePath)), m_path(std::move(path)) {}
    QString id() const override { return QStringLiteral("test:engine-slash-twin"); }
    QString description() const override { return QStringLiteral("make an Engine twin"); }
    QString unit() const override { return QStringLiteral("playlists"); }
    QStringList formatsTouched() const override { return {QStringLiteral("engine")}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        return {{pathToUtf8(pathFromUtf8(m_enginePath.toStdString()) / "Database2" / "m.db"), "test"}};
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 100000, "test");
        assert(session.usesScratch() && "the case needs the save's writes off the stick");
        djinterop::engine::load_database(session.writeRoot()).create_root_playlist(m_path);
        session.noteItemApplied();
        return ChangeOutcome::success();
    }

private:
    QString m_enginePath;
    std::string m_path;
};

// An earlier change of the save that renames an Engine playlist or
// folder through the save's Engine session, forced onto a scratch copy.
class EngineRename : public PendingChange
{
public:
    EngineRename(QString enginePath, std::string from, std::string to)
        : m_enginePath(std::move(enginePath)), m_from(std::move(from)), m_to(std::move(to))
    {
    }
    QString id() const override { return QStringLiteral("test:engine-rename"); }
    QString description() const override { return QStringLiteral("rename in Engine"); }
    QString unit() const override { return QStringLiteral("playlists"); }
    QStringList formatsTouched() const override { return {QStringLiteral("engine")}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        return {{pathToUtf8(pathFromUtf8(m_enginePath.toStdString()) / "Database2" / "m.db"), "test"}};
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 100000, "test");
        assert(session.usesScratch() && "the case needs the save's writes off the stick");
        assert(infrastructure::engine::renameEnginePlaylistById(
            session.writeRoot(), infrastructure::engine::resolveEnginePlaylistId(session.writeRoot(), std::vector<std::string>{m_from}),
            std::vector<std::string>{m_to}));
        session.noteItemApplied();
        return ChangeOutcome::success();
    }

private:
    QString m_enginePath;
    std::string m_from;
    std::string m_to;
};

// A change of the save that writes nothing and runs `look` when the save
// asks it to look at the stick: a test's hook between the other changes'
// looks and the first write.
class LookHook : public PendingChange
{
public:
    explicit LookHook(std::function<void()> look) : m_look(std::move(look)) {}
    QString id() const override { return QStringLiteral("test:look-hook"); }
    QString description() const override { return QStringLiteral("look hook"); }
    QString unit() const override { return QStringLiteral("hooks"); }
    QStringList formatsTouched() const override { return {}; }
    void beforeSave(SaveContext &) override { m_look(); }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::success(); }

private:
    std::function<void()> m_look;
};

// 11. #361: Follow Engine for an Engine playlist that holds tracks and
//     playlists at once, which a Pioneer library has as a folder or not at
//     all. Read by the app's readers and planned by the domain, as Library
//     Health does it, on a fresh stick per case.
//     Engine's "Crate" holds a02 and a01, in that order, and the playlist
//     "Inner" with a03.
struct CrateStick
{
    using Children = std::vector<std::pair<std::string, size_t>>;
    enum class Pioneer { Folder, Nothing, Playlist };

    fs::path root, pioneer, engine;
    bool withPdb;

    CrateStick(const fs::path &pdbFixtures, const fs::path &olFixture, const std::string &name, Pioneer has, bool pdb = true)
        : root(testing::scratchRoot() / ("seabass_align_crate_" + name)), pioneer(root / "PIONEER"),
          engine(root / "Engine Library"), withPdb(pdb)
    {
        fs::remove_all(root);
        fs::create_directories(pioneer / "rekordbox");
        for (const char *file : {"exportLibrary.db", "exportLibrary.db-wal"}) {
            fs::copy_file(olFixture / "0-base" / "PIONEER" / "rekordbox" / file, pioneer / "rekordbox" / file);
        }
        if (withPdb) {
            fs::copy_file(pdbFixtures / "3-folder.pdb", pdbFile());
        }
        if (has != Pioneer::Nothing) {
            makeBoth("", "Crate", has == Pioneer::Folder);
        }
        auto db = djinterop::engine::create_database(pathToUtf8(engine));
        auto crate = db.create_root_playlist("Crate");
        auto inner = crate.create_sub_playlist("Inner");
        std::vector<djinterop::track> tracks;
        for (const char *f : {A01, A02, A03}) {
            djinterop::track_snapshot t;
            t.relative_path = std::string("../Contents/") + f;
            tracks.push_back(db.create_track(t));
        }
        crate.add_track_back(tracks[1]);
        crate.add_track_back(tracks[0]);
        inner.add_track_back(tracks[2]);
    }
    fs::path pdbFile() const { return pioneer / "rekordbox" / "export.pdb"; }
    fs::path pairsFile() const { return root / "Seabass" / "playlist-tracks-children.tsv"; }

    void makeBoth(const std::string &parent, const std::string &name, bool folder) const
    {
        if (withPdb) {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pdbFile()));
            rows.createPlaylist(parent.empty() ? 0 : idIn(rows.playlistTree(), 0, parent), name, folder);
            assert(rows.commit());
        }
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
        w.createPlaylist(parent, name, folder);
    }
    // Another playlist `name` in the folder Crate of both Pioneer libraries,
    // beside the one there: Seabass's writers make none, other programs do.
    void makeTwinInCrate(const std::string &name)
    {
        makeBoth("Crate", name + "x", false);
        if (withPdb) {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pdbFile()));
            const auto tree = rows.playlistTree();
            assert(rows.overwritePlaylistName(idIn(tree, idIn(tree, 0, "Crate"), name + "x"), name));
            assert(rows.commit());
        }
        namespace ol = infrastructure::onelibrary;
        const std::string db = ol::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer));
        ol::SqlCipherLibrary lib;
        ol::SqlCipherDb conn(lib, db, /*readOnly=*/false);
        conn.exec(ol::oneLibraryKeyPragma(db));
        conn.exec("UPDATE playlist SET name = '" + name + "' WHERE name = '" + name + "x'");
    }
    // The `which`-th playlist `name` in the folder Crate renamed, as in
    // rekordbox with an export of both libraries after it. The error.
    QString renameTwinInCrate(const std::string &name, std::size_t which, const std::string &to) const
    {
        const auto idOf = [&](const auto &tree) {
            std::vector<std::int64_t> ids;
            const std::int64_t crate = idIn(tree, 0, "Crate");
            for (const auto &n : tree) {
                if (static_cast<std::int64_t>(n.parentId) == crate && n.name == name) {
                    ids.push_back(static_cast<std::int64_t>(n.id));
                }
            }
            std::sort(ids.begin(), ids.end());
            return which < ids.size() ? ids[which] : 0;
        };
        try {
            if (withPdb) {
                infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pdbFile()));
                if (!rows.renamePlaylist(static_cast<std::uint32_t>(idOf(rows.playlistTree())), to) || !rows.commit()) {
                    return QStringLiteral("not renamed in rekordbox");
                }
            }
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            return w.renamePlaylistById(idOf(w.playlistTree()), to) ? QString() : QStringLiteral("not renamed in OneLibrary");
        } catch (const std::exception &e) {
            return QString::fromUtf8(e.what());
        }
    }
    template<typename Tree>
    static std::uint32_t idIn(const Tree &tree, std::int64_t parent, const std::string &name)
    {
        for (const auto &n : tree) {
            if (n.parentId == parent && n.name == name) {
                return static_cast<std::uint32_t>(n.id);
            }
        }
        return 0;
    }
    // Crate's children in their order with how many tracks each holds, and
    // last what is written against Crate itself; "(playlist)" first when
    // Crate is one, nothing when it is not there.
    template<typename Tree, typename Place, typename Count>
    static Children describe(const Tree &tree, Place place, Count count)
    {
        Children out;
        const std::uint32_t crate = idIn(tree, 0, "Crate");
        if (crate == 0) {
            return out;
        }
        std::vector<std::pair<std::int64_t, std::pair<std::string, size_t>>> at;
        bool folder = false;
        for (const auto &n : tree) {
            folder = static_cast<std::uint32_t>(n.id) == crate ? n.isFolder : folder;
            if (static_cast<std::uint32_t>(n.parentId) == crate) {
                at.push_back({place(n), {n.name, count(n.id)}});
            }
        }
        std::sort(at.begin(), at.end());
        if (!folder) {
            out.push_back({"(playlist)", 0});
        }
        for (const auto &[unused, child] : at) {
            out.push_back(child);
        }
        out.push_back({"(itself)", count(crate)});
        return out;
    }
    Children inPdb() const
    {
        const infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pdbFile()));
        return describe(rows.playlistTree(), [](const auto &n) { return static_cast<std::int64_t>(n.sortOrder); },
                        [&](auto id) { return rows.playlistTrackIds(static_cast<std::uint32_t>(id)).size(); });
    }
    Children inOneLibrary() const
    {
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
        return describe(w.playlistTree(), [](const auto &n) { return static_cast<std::int64_t>(n.sequenceNo); },
                        [&](auto id) { return w.playlistContentById(static_cast<std::int64_t>(id)).size(); });
    }
    std::string bytesOf(const fs::path &file) const
    {
        QFile in(pathToQString(file));
        return in.open(QIODevice::ReadOnly) ? in.readAll().toStdString() : std::string("(none)");
    }
    // Follow Engine for `path`, as Library Health plans it from a scan of
    // the stick; nothing when the scan finds no difference there.
    std::shared_ptr<AlignPlaylistChange> follow(const std::vector<std::string> &titles) const
    {
        auto planned = plan(titles);
        if (!planned) {
            return nullptr;
        }
        return std::make_shared<AlignPlaylistChange>(pathToQString(pioneer), pathToQString(engine), planned->first,
                                                     "engine", std::move(planned->second), 1,
                                                     std::map<std::string, int>{}, titles);
    }
    // What Library Health says before Save: the libraries where following
    // Engine fills a folder's "<name> tracks" (pioneerTracksChildFormats).
    std::vector<std::string> saysTracksChild(const std::vector<std::string> &titles) const
    {
        const auto planned = plan(titles);
        if (!planned) {
            return {};
        }
        std::map<std::string, PlaylistPathsRead> trees;
        if (withPdb) {
            trees["rekordbox"] = playlistPathsIn("rekordbox", pathToUtf8(pioneer));
        }
        trees["onelibrary"] = playlistPathsIn("onelibrary", pathToUtf8(pioneer));
        trees["engine"] = playlistPathsIn("engine", pathToUtf8(engine));
        return pioneerTracksChildFormats(planned->second, titles, trees);
    }
    std::optional<std::pair<std::string, std::vector<domain::PlaylistAlignment>>>
    plan(const std::vector<std::string> &titles) const
    {
        std::string path;
        for (const auto &t : titles) {
            path += (path.empty() ? "" : "/") + t;
        }
        const std::string pioneerText = pathToUtf8(pioneer);
        std::vector<domain::PlaylistCatalog> catalogs;
        if (withPdb) {
            catalogs.push_back({"rekordbox", infrastructure::rekordbox::KaitaiRekordboxReader(pioneerText).readTracks()});
        }
        catalogs.push_back({"onelibrary", infrastructure::onelibrary::OneLibraryReader(pioneerText).readTracks()});
        catalogs.push_back({"engine", infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(engine)).readTracks()});
        for (auto &c : catalogs) {
            foldPairedTracksChildren(c.tracks, c.format, pioneerText, &catalogs.back().tracks);
        }
        const auto key = [](const std::string &f) { return application::normalizedPathKey(f); };
        for (const auto &d : domain::findPlaylistDifferences(catalogs, key)) {
            if (d.name == path) {
                return std::make_pair(path, domain::alignTo(d, "engine", catalogs, key));
            }
        }
        return std::nullopt;
    }
    // The same plan for following `reference`, the catalogs in Library
    // Health's order (rekordbox, Engine, OneLibrary): Engine's alignment
    // is written before OneLibrary's.
    std::shared_ptr<AlignPlaylistChange> followFrom(const std::vector<std::string> &titles,
                                                    const std::string &reference, bool fold = true) const
    {
        std::string path;
        for (const auto &t : titles) {
            path += (path.empty() ? "" : "/") + t;
        }
        const std::string pioneerText = pathToUtf8(pioneer);
        std::vector<domain::PlaylistCatalog> catalogs;
        if (withPdb) {
            catalogs.push_back({"rekordbox", infrastructure::rekordbox::KaitaiRekordboxReader(pioneerText).readTracks()});
        }
        catalogs.push_back({"engine", infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(engine)).readTracks()});
        catalogs.push_back({"onelibrary", infrastructure::onelibrary::OneLibraryReader(pioneerText).readTracks()});
        const auto engineCatalog = std::find_if(catalogs.begin(), catalogs.end(),
                                                [](const auto &c) { return c.format == "engine"; });
        for (auto &c : catalogs) {
            if (fold) {
                foldPairedTracksChildren(c.tracks, c.format, pioneerText, &engineCatalog->tracks);
            }
        }
        const auto key = [](const std::string &f) { return application::normalizedPathKey(f); };
        for (const auto &d : domain::findPlaylistDifferences(catalogs, key)) {
            if (d.name == path) {
                return std::make_shared<AlignPlaylistChange>(pathToQString(pioneer), pathToQString(engine), path,
                                                             reference, domain::alignTo(d, reference, catalogs, key), 1,
                                                             std::map<std::string, int>{}, titles);
            }
        }
        return nullptr;
    }
    // What Library Health shows as a conflict (#411).
    std::vector<TracksChildConflict> conflicts() const
    {
        const std::string pioneerText = pathToUtf8(pioneer);
        std::vector<domain::Track> engineRows;
        const bool withEngine = fs::exists(engine / "Database2" / "m.db");
        if (withEngine) {
            engineRows = infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(engine)).readTracks();
        }
        std::vector<domain::UnsureTracksChild> unsure;
        const auto fold = [&](const std::string &format, std::vector<domain::Track> rows) {
            foldPairedTracksChildren(rows, format, pioneerText, withEngine ? &engineRows : nullptr,
                                     withEngine ? pathToUtf8(engine) : std::string(), &unsure);
        };
        if (withPdb) {
            fold("rekordbox", infrastructure::rekordbox::KaitaiRekordboxReader(pioneerText).readTracks());
        }
        fold("onelibrary", infrastructure::onelibrary::OneLibraryReader(pioneerText).readTracks());
        return tracksChildConflicts(unsure, PairedPlaylists::read(pathToQString(pioneer), withEngine ? pathToQString(engine) : QString()));
    }
    // What Library Health shows as moved (#421).
    std::vector<MovedPlaylist> moved() const { return movedAndApart().first; }
    // What it asks about: one that may have been moved (#502).
    std::vector<PlaylistApart> apart() const { return movedAndApart().second; }
    std::pair<std::vector<MovedPlaylist>, std::vector<PlaylistApart>> movedAndApart() const
    {
        const std::string pioneerText = pathToUtf8(pioneer);
        std::vector<domain::PlaylistCatalog> catalogs;
        if (withPdb) {
            catalogs.push_back({"rekordbox", rows("rekordbox")});
        }
        catalogs.push_back({"engine", rows("engine")});
        catalogs.push_back({"onelibrary", rows("onelibrary")});
        const auto engineRows = rows("engine");
        std::vector<domain::UnsureTracksChild> unsure;
        for (auto &c : catalogs) {
            foldPairedTracksChildren(c.tracks, c.format, pioneerText, &engineRows, pathToUtf8(engine), &unsure);
        }
        std::vector<PlaylistApart> apart;
        auto moved = movedPlaylists(catalogs, pioneerText, pathToUtf8(engine), unsure, nullptr, &apart);
        return {std::move(moved), std::move(apart)};
    }
    std::shared_ptr<PendingChange> settle(const MovedPlaylist &playlist, const std::string &reference) const
    {
        return std::make_shared<SettleMovedPlaylistChange>(pathToQString(pioneer), pathToQString(engine), playlist, reference);
    }
    // The folder `name` of the top level moved into the top-level folder
    // `into` by another program, in one Pioneer library.
    void moveElsewhere(const std::string &format, const std::string &name, const std::string &into) const
    {
        if (format == "rekordbox") {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pdbFile()));
            const auto tree = rows.playlistTree();
            assert(rows.movePlaylist(idIn(tree, 0, name), idIn(tree, 0, into)));
            assert(rows.commit());
            return;
        }
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
        const auto tree = w.playlistTree();
        assert(w.movePlaylistUnder(idIn(tree, 0, name), idIn(tree, 0, into)));
    }
    // What Sync after Rekordbox Export would do to Engine's playlists.
    domain::EngineUpdateProposal syncPlan() const
    {
        auto facts = infrastructure::local::readEngineUpdateStickFacts(pathToUtf8(pioneer), pathToUtf8(engine));
        return domain::EngineUpdatePlanner::plan(
            application::buildEngineUpdateInput(rows("rekordbox"), rows("engine"), std::move(facts)));
    }
    // The folder "Crate" renamed on the Pioneer side.
    void renameFolder(const std::string &name) const
    {
        if (withPdb) {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pdbFile()));
            assert(rows.renamePlaylist(idIn(rows.playlistTree(), 0, "Crate"), name));
            assert(rows.commit());
        }
        assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(pioneer)).renamePlaylist("Crate", name));
    }
    // A track taken out of the playlist `name` in Crate, everywhere.
    void takeFromChild(const std::string &name, std::uint32_t pdbTrack, const char *file) const
    {
        if (withPdb) {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pdbFile()));
            const auto child = idIn(rows.playlistTree(), idIn(rows.playlistTree(), 0, "Crate"), name);
            assert(rows.removePlaylistEntries(child, {pdbTrack}) == 1);
            assert(rows.commit());
        }
        assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(pioneer))
                   .removeFromPlaylist("Crate/" + name, pathToUtf8(root / "Contents" / file)));
    }
    // Browse's rename of a folder.
    std::shared_ptr<PendingChange> renameFolderInBrowse(const std::vector<std::string> &titles, const std::string &to,
                                                        const QStringList &formats) const
    {
        return std::make_shared<RenameFolderChange>(pathToQString(pioneer), pathToQString(engine), titles, to, formats);
    }
    std::vector<domain::Track> rows(const std::string &format) const
    {
        if (format == "engine") {
            return infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(engine)).readTracks();
        }
        if (format == "onelibrary") {
            return infrastructure::onelibrary::OneLibraryReader(pathToUtf8(pioneer)).readTracks();
        }
        return infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(pioneer)).readTracks();
    }
    // The tracks `format` knows, by file name.
    std::set<std::string> files(const std::string &format) const
    {
        std::set<std::string> known;
        for (const auto &t : rows(format)) {
            known.insert(pathToUtf8(pathFromUtf8(t.filePath).filename()));
        }
        return known;
    }
    // What `format` has at `path`, by file name: the playlist's tracks, with
    // those of the playlist in it that is paired as `pairs` say.
    std::multiset<std::string> heldAt(const std::string &format, const std::string &path,
                                      const domain::PlaylistTracksChildren &pairs) const
    {
        std::multiset<std::string> held;
        for (const auto &t : rows(format)) {
            for (const auto &m : t.playlists) {
                if (m.name == path || (m.name.starts_with(path + "/") && std::any_of(pairs.begin(), pairs.end(), [&](const auto &p) {
                        return p.format == format && p.childId == static_cast<std::int64_t>(m.playlistId);
                    }))) {
                    held.insert(pathToUtf8(pathFromUtf8(t.filePath).filename()));
                }
            }
        }
        return held;
    }
    // "Crate tracks" renamed on the Pioneer side, in every library there.
    void renameChild(const std::string &name) const
    {
        if (withPdb) {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pdbFile()));
            const auto folder = idIn(rows.playlistTree(), 0, "Crate");
            assert(rows.renamePlaylist(idIn(rows.playlistTree(), folder, "Crate tracks"), name));
            assert(rows.commit());
        }
        assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(pioneer)).renamePlaylist("Crate/Crate tracks", name));
    }
    // Browse's own changes for the playlist `name` in Crate.
    std::shared_ptr<PendingChange> renameInBrowse(const std::string &name, const std::string &to) const
    {
        return std::make_shared<RenamePlaylistChange>(pathToQString(pioneer), pathToQString(engine), "Crate/" + name, to,
                                                      pioneerFormats(), std::vector<std::string>{"Crate", name});
    }
    std::shared_ptr<PendingChange> renameInBrowse(const std::vector<std::string> &titles, const std::string &to,
                                                  const QStringList &formats) const
    {
        std::string path;
        for (const auto &t : titles) {
            path += (path.empty() ? "" : "/") + t;
        }
        return std::make_shared<RenamePlaylistChange>(pathToQString(pioneer), pathToQString(engine), path, to, formats, titles);
    }
    // Engine's top-level playlist `name` holds these tracks and no other.
    void engineHolds(const std::string &name, const std::vector<const char *> &files) const
    {
        auto db = djinterop::engine::load_database(pathToUtf8(engine));
        auto list = db.root_playlist_by_name(name);
        if (!list) {
            list = db.create_root_playlist(name);
        }
        list->clear_tracks();
        for (const char *f : files) {
            list->add_track_back(db.tracks_by_relative_path(std::string("../Contents/") + f).front());  // narrow-ok: ASCII fixture name, as Engine stores it
        }
    }
    bool engineHas(const std::string &name) const
    {
        return bool(djinterop::engine::load_database(pathToUtf8(engine)).root_playlist_by_name(name));
    }
    // The stick `from`, copied.
    CrateStick(const CrateStick &from, const std::string &name)
        : root(testing::scratchRoot() / ("seabass_align_crate_" + name)), pioneer(root / "PIONEER"),
          engine(root / "Engine Library"), withPdb(from.withPdb)
    {
        fs::remove_all(root);
        fs::copy(from.root, root, fs::copy_options::recursive);
    }
    // Engine's top-level playlist `name` moved into the top-level `into`,
    // made when it is not there, as Engine DJ would.
    void moveInEngine(const std::string &name, const std::string &into) const
    {
        {
            auto db = djinterop::engine::load_database(pathToUtf8(engine));
            if (!db.root_playlist_by_name(into)) {
                (void)db.create_root_playlist(into);
            }
        }
        const std::string at = pathToUtf8(engine);
        std::int64_t id = 0;
        std::int64_t parent = 0;
        for (const auto &list : infrastructure::engine::listEnginePlaylists(at)) {
            id = list.path == name ? list.id : id;
            parent = list.path == into ? list.id : parent;
        }
        assert(id != 0 && parent != 0);
        assert(infrastructure::engine::moveEnginePlaylistById(at, id, parent, std::nullopt));
    }
    // Every playlist of Engine's, with how many tracks it holds.
    std::map<std::string, std::size_t> enginePaths() const
    {
        std::map<std::string, std::size_t> paths;
        const std::string at = pathToUtf8(engine);
        for (const auto &list : infrastructure::engine::listEnginePlaylists(at)) {
            paths[list.path] = infrastructure::engine::engineTrackIdsInPlaylistById(at, list.id).size();
        }
        return paths;
    }
    // Browse's move of a Pioneer folder, Engine left as it is.
    std::shared_ptr<PendingChange> moveFolder(const std::vector<std::string> &titles, const std::vector<std::string> &into) const
    {
        return std::make_shared<MovePlaylistChange>(pathToQString(pioneer), pathToQString(engine), titles, into,
                                                    std::string(), pioneerFormats());
    }
    // Every change Library Health could stage from a scan of the stick as
    // it is, the rows a conflict stands for included.
    std::vector<std::pair<std::string, std::shared_ptr<PendingChange>>> everyFollow() const
    {
        const std::string pioneerText = pathToUtf8(pioneer);
        std::vector<domain::PlaylistCatalog> catalogs = {
            {"rekordbox", infrastructure::rekordbox::KaitaiRekordboxReader(pioneerText).readTracks()},
            {"engine", infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(engine)).readTracks()},
            {"onelibrary", infrastructure::onelibrary::OneLibraryReader(pioneerText).readTracks()}};
        for (auto &c : catalogs) {
            foldPairedTracksChildren(c.tracks, c.format, pioneerText, &catalogs[1].tracks);
        }
        std::vector<std::pair<std::string, std::shared_ptr<PendingChange>>> changes;
        const auto key = [](const std::string &f) { return application::normalizedPathKey(f); };
        for (const auto &d : domain::findPlaylistDifferences(catalogs, key)) {
            std::vector<std::string> titles;
            std::istringstream parts(d.name);
            for (std::string t; std::getline(parts, t, '/');) {
                titles.push_back(t);
            }
            // The fixture's own playlists are no part of this: Q1 happens
            // to hold Crate's two tracks.
            if (std::none_of(titles.begin(), titles.end(), [](const std::string &t) {
                    return t == "Crate" || t == "Box" || t == "Old" || t == "A" || t == "Case" || t == "Party";
                })) {
                continue;
            }
            for (const auto &side : d.sides) {
                auto alignments = side.hasPlaylist ? domain::alignTo(d, side.format, catalogs, key)
                                                   : std::vector<domain::PlaylistAlignment>{};
                if (!alignments.empty()) {
                    changes.push_back({"follow " + side.format + " for " + d.name,
                                       std::make_shared<AlignPlaylistChange>(pathToQString(pioneer), pathToQString(engine), d.name,
                                                                             side.format, std::move(alignments), 1,
                                                                             std::map<std::string, int>{}, titles)});
                }
            }
        }
        return changes;
    }
    // Every playlist and folder of every library by its id there, which a
    // move and a rename leave alone: its path, and its tracks in order.
    struct Held
    {
        std::string path;
        std::vector<std::int64_t> tracks;
    };
    std::map<std::string, Held> everyPlaylist() const
    {
        std::map<std::string, Held> held;
        const auto add = [&](const std::string &format, const auto &tree, const auto &tracksOf) {
            for (const auto &n : tree) {
                std::string path = n.name;
                for (auto up = n.parentId; up != 0;) {
                    const auto parent = std::find_if(tree.begin(), tree.end(), [&](const auto &t) { return t.id == up; });
                    if (parent == tree.end()) {
                        break;
                    }
                    path = parent->name + "/" + path;
                    up = parent->parentId;
                }
                const auto tracks = tracksOf(n.id);
                held[format + " " + std::to_string(n.id)] = {path, {tracks.begin(), tracks.end()}};
            }
        };
        if (withPdb) {
            const infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pdbFile()));
            add("rekordbox", rows.playlistTree(), [&](auto id) { return rows.playlistTrackIds(static_cast<std::uint32_t>(id)); });
        }
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
        add("onelibrary", w.playlistTree(), [&](auto id) {
            std::vector<std::int64_t> contents;
            for (const auto &entry : w.playlistContentById(static_cast<std::int64_t>(id))) {
                contents.push_back(entry.first);
            }
            return contents;
        });
        const std::string at = pathToUtf8(engine);
        for (const auto &list : infrastructure::engine::listEnginePlaylists(at)) {
            const auto tracks = infrastructure::engine::engineTrackIdsInPlaylistById(at, list.id);
            held["engine " + std::to_string(list.id)] = {list.path, {tracks.begin(), tracks.end()}};
        }
        return held;
    }
    // In each library, how many playlists hold both of Crate's tracks.
    std::map<std::string, int> copiesOfCrate() const
    {
        std::map<std::string, int> copies;
        const auto count = [&](const std::string &format, const std::vector<domain::Track> &tracks) {
            std::map<std::uint32_t, std::set<std::string>> held;
            for (const auto &t : tracks) {
                for (const auto &m : t.playlists) {
                    held[static_cast<std::uint32_t>(m.playlistId)].insert(pathToUtf8(pathFromUtf8(t.filePath).filename()));
                }
            }
            copies[format] = static_cast<int>(std::count_if(held.begin(), held.end(), [](const auto &h) {
                return h.second.contains("a01.mp3") && h.second.contains("a02.mp3");
            }));
        };
        count("rekordbox", infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(pioneer)).readTracks());
        count("onelibrary", infrastructure::onelibrary::OneLibraryReader(pathToUtf8(pioneer)).readTracks());
        count("engine", infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(engine)).readTracks());
        return copies;
    }
    domain::PlaylistTracksChildren pairs() const
    {
        std::string error;
        const auto read = infrastructure::local::readPlaylistTracksChildren(root, &error);
        assert(read && error.empty());
        return *read;
    }
    std::shared_ptr<PendingChange> moveOut(const std::string &name) const
    {
        return std::make_shared<MovePlaylistChange>(pathToQString(pioneer), pathToQString(engine),
                                                    std::vector<std::string>{"Crate", name}, std::vector<std::string>{},
                                                    std::string(), pioneerFormats());
    }
    QStringList pioneerFormats() const
    {
        return withPdb ? QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")}
                       : QStringList{QStringLiteral("onelibrary")};
    }
    // A track added to the playlist `name` in Crate, in every library there.
    void addToChild(const std::string &name, const std::string &leaf, const char *file) const
    {
        if (withPdb) {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pdbFile()));
            const auto child = idIn(rows.playlistTree(), idIn(rows.playlistTree(), 0, "Crate"), name);
            std::uint32_t id = 0;
            for (const auto &row : rows.trackPathRows()) {
                id = row.filePath.ends_with(leaf) ? row.id : id;
            }
            assert(id != 0);
            assert(rows.appendPlaylistEntries(child, {id}) == 1);
            assert(rows.commit());
        }
        assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(pioneer))
                   .addToPlaylist("Crate/" + name, pathToUtf8(root / "Contents" / file)));
    }
    std::vector<std::string> engineChildren(const std::string &name) const
    {
        std::vector<std::string> names;
        auto db = djinterop::engine::load_database(pathToUtf8(engine));
        if (const auto list = db.root_playlist_by_name(name)) {
            for (const auto &child : list->children()) {
                names.push_back(child.name());
            }
        }
        return names;
    }
    std::size_t engineCount(const std::string &name) const
    {
        auto db = djinterop::engine::load_database(pathToUtf8(engine));
        const auto list = db.root_playlist_by_name(name);
        return list ? list->tracks().size() : 0;
    }
    SaveLoopResult save(std::shared_ptr<PendingChange> change) const
    {
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, pathToQString(engine));
        return runSaveLoop({std::move(change)}, ctx);
    }
    SaveLoopResult saveAll(const std::vector<std::shared_ptr<PendingChange>> &changes) const
    {
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, pathToQString(engine));
        return runSaveLoop(changes, ctx);
    }
};

int followEngineIntoFolders(const fs::path &pdbFixtures, const fs::path &olFixture)
{
    using Children = CrateStick::Children;
    using Has = CrateStick::Pioneer;
    int failed = 0;
    // Every check runs, so one fault does not hide the next.
    const auto check = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            std::cerr << "FAILED case 11" << what << "\n";
            ++failed;
        }
    };
    const auto is = [&check](const Children &now, const Children &wanted, const std::string &what) {
        check(now == wanted, what);
        if (now != wanted) {
            for (const auto &[name, entries] : now) {
                std::cerr << "    has \"" << name << "\": " << entries << "\n";
            }
        }
    };
    const std::vector<std::string> crate{"Crate"};
    const std::vector<std::string> inner{"Crate", "Inner"};
    const Children made{{"Crate tracks", 2}, {"Inner", 0}, {"(itself)", 0}};

    // a. A folder in both: "Crate tracks" first in it, in Engine's order,
    //    nothing against the folder; the next scan finds no difference; the
    //    same change again is a skip; Undo takes it all back.
    {
        CrateStick stick(pdbFixtures, olFixture, "both", Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        const std::string pdbBefore = stick.bytesOf(stick.pdbFile());
        check((stick.saysTracksChild(crate) == std::vector<std::string>{"rekordbox", "onelibrary"}),
              "a: said before Save for both");
        const auto change = stick.follow(crate);
        assert(change && "Engine only has Crate's tracks");
        const auto result = stick.save(change);
        check(result.error.isEmpty() && result.appliedIds.size() == 1, "a: the save stands: " + result.error.toStdString());
        is(stick.inPdb(), made, "a: export.pdb");
        is(stick.inOneLibrary(), made, "a: OneLibrary");
        check((pdbMembers(stick.pioneer, "Crate/Crate tracks") == std::vector<uint32_t>{2, 1}), "a: in Engine's order");
        check(fs::exists(stick.pairsFile()), "a: paired on the stick");
        check(stick.follow(crate) == nullptr, "a: the next scan finds no difference");
        const auto again = stick.save(change);
        check(again.error.isEmpty() && again.skippedIds.size() == 1, "a: again is a skip");
        is(stick.inPdb(), made, "a: no second child");
        const auto undone = stick.save(std::make_shared<RestoreBackupsChange>(result.backups));
        check(undone.error.isEmpty() && undone.appliedIds.size() == 1, "a: Undo: " + undone.error.toStdString());
        check(stick.bytesOf(stick.pdbFile()) == pdbBefore, "a: Undo puts export.pdb back byte for byte");
        is(stick.inOneLibrary(), Children{{"Inner", 0}, {"(itself)", 0}}, "a: Undo in OneLibrary");
        check(!fs::exists(stick.pairsFile()), "a: Undo removes the pairing file");
        fs::remove_all(stick.root);
    }
    // h. #392: "Crate tracks" renamed on the Pioneer side ("Mine"), in a
    //    folder still at Engine's path, is still the folder's own tracks:
    //    the scan folds it, and a track added in Engine goes into it.
    for (const bool withPdb : {true, false}) {
        const std::string tag = withPdb ? "h (with export.pdb): " : "h (OneLibrary alone): ";
        CrateStick stick(pdbFixtures, olFixture, withPdb ? "renamed" : "renamed_ol", Has::Folder, withPdb);
        stick.makeBoth("Crate", "Inner", false);
        const auto first = stick.save(stick.follow(crate));
        check(first.error.isEmpty(), tag + "made: " + first.error.toStdString());
        if (withPdb) {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
            const auto folder = CrateStick::idIn(rows.playlistTree(), 0, "Crate");
            assert(rows.renamePlaylist(CrateStick::idIn(rows.playlistTree(), folder, "Crate tracks"), "Mine"));
            assert(rows.commit());
        }
        assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                   .renamePlaylist("Crate/Crate tracks", "Mine"));
        {
            auto db = djinterop::engine::load_database(pathToUtf8(stick.engine));
            auto tracks = db.tracks_by_relative_path(std::string("../Contents/") + A03);  // narrow-ok: ASCII fixture name, as Engine stores it
            assert(!tracks.empty());
            db.root_playlist_by_name("Crate")->add_track_back(tracks.front());
        }
        const auto change = stick.follow(crate);
        check(change != nullptr, tag + "the scan offers Crate");
        if (change) {
            const std::string pdbBefore = withPdb ? stick.bytesOf(stick.pdbFile()) : std::string();
            const std::string pairsBefore = stick.bytesOf(stick.pairsFile());
            const Children before = stick.inOneLibrary();
            const auto result = stick.save(change);
            check(result.error.isEmpty() && result.appliedIds.size() == 1,
                  tag + "the save stands: " + result.error.toStdString());
            const Children mine{{"Mine", 3}, {"Inner", 0}, {"(itself)", 0}};
            if (withPdb) {
                is(stick.inPdb(), mine, tag + "export.pdb");
            }
            is(stick.inOneLibrary(), mine, tag + "OneLibrary");
            check(stick.follow(crate) == nullptr, tag + "the next scan finds no difference");
            const auto undone = stick.save(std::make_shared<RestoreBackupsChange>(result.backups));
            check(undone.error.isEmpty() && undone.appliedIds.size() == 1, tag + "Undo");
            if (withPdb) {
                check(stick.bytesOf(stick.pdbFile()) == pdbBefore, tag + "Undo puts export.pdb back byte for byte");
            }
            is(stick.inOneLibrary(), before, tag + "Undo in OneLibrary");
            check(stick.bytesOf(stick.pairsFile()) == pairsBefore, tag + "Undo puts the pairing file back");
        }
        fs::remove_all(stick.root);
    }
    // i. #392: renamed ("Mine") and holding a track Engine's "Crate" does
    //    not (a03, in Engine's "Inner" only): perhaps a playlist of the
    //    user's that took the child's id. Seabass cannot tell, so it
    //    neither writes into it nor makes a second "Crate tracks" beside
    //    it, and says so, naming it.
    for (const bool withPdb : {true, false}) {
        const std::string tag = withPdb ? "i (with export.pdb): " : "i (OneLibrary alone): ";
        CrateStick stick(pdbFixtures, olFixture, withPdb ? "foreign" : "foreign_ol", Has::Folder, withPdb);
        stick.makeBoth("Crate", "Inner", false);
        const auto first = stick.save(stick.follow(crate));
        check(first.error.isEmpty(), tag + "made: " + first.error.toStdString());
        const std::string a03 = pathToUtf8(stick.root / "Contents" / A03);
        if (withPdb) {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
            const auto folder = CrateStick::idIn(rows.playlistTree(), 0, "Crate");
            const auto child = CrateStick::idIn(rows.playlistTree(), folder, "Crate tracks");
            assert(rows.renamePlaylist(child, "Mine"));
            std::uint32_t a03Id = 0;
            for (const auto &row : rows.trackPathRows()) {
                if (row.filePath.ends_with("a03.mp3")) {
                    a03Id = row.id;
                }
            }
            assert(a03Id != 0);
            assert(rows.appendPlaylistEntries(child, {a03Id}) == 1);
            assert(rows.commit());
        }
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(stick.pioneer));
            assert(w.renamePlaylist("Crate/Crate tracks", "Mine"));
            assert(w.addToPlaylist("Crate/Mine", a03));
        }
        const Children mine{{"Mine", 3}, {"Inner", 0}, {"(itself)", 0}};
        const auto change = stick.follow(crate);
        check(change != nullptr, tag + "the scan shows Crate without Mine's tracks");
        if (change) {
            const auto result = stick.save(change);
            check(result.appliedIds.empty() && result.error.contains(QStringLiteral("\"Mine\"")),
                  tag + "refused, naming Mine: " + result.error.toStdString());
        }
        if (withPdb) {
            is(stick.inPdb(), mine, tag + "export.pdb as it was");
        }
        is(stick.inOneLibrary(), mine, tag + "OneLibrary as it was");
        // #445: Sync asks too, and does nothing to it, until Browse gave it
        // the name back or took it out of the folder.
        if (withPdb) {
            const auto asked = [](const domain::EngineUpdateProposal &plan) {
                return std::count_if(plan.conflicts.begin(), plan.conflicts.end(), [](const auto &c) {
                    return c.header.reasonText.find("\"Mine\"") != std::string::npos
                           && c.header.reasonText.find("in Browse") != std::string::npos;
                });
            };
            const auto intoCrate = [](const domain::EngineUpdateProposal &plan) {
                return std::count_if(plan.membership.begin(), plan.membership.end(),
                                     [](const auto &m) { return m.playlistPath == "Crate"; });
            };
            const auto plan = stick.syncPlan();
            check(asked(plan) == 1 && intoCrate(plan) == 0, tag + "Sync asks about Mine and adds nothing to Crate");
            for (const bool out : {false, true}) {
                const CrateStick settled(stick, out ? "foreign_out" : "foreign_named");
                const auto done = settled.save(out ? settled.moveOut("Mine") : settled.renameInBrowse("Mine", "Crate tracks"));
                check(done.error.isEmpty() && done.appliedIds.size() == 1, tag + "in Browse: " + done.error.toStdString());
                const auto next = settled.syncPlan();
                check(asked(next) == 0, tag + "nothing asked any more");
                check(intoCrate(next) == (out ? 0 : 1), tag + "a03 goes into Crate only as its own");
                fs::remove_all(settled.root);
            }
        }
        fs::remove_all(stick.root);
    }
    // j. #392: following rekordbox, Engine's alignment written before
    //    OneLibrary's (Library Health's order). OneLibrary's child renamed
    //    ("Mine") holds a01 and a02, Engine's "Crate" too; rekordbox lacks
    //    a02. Both take it out: OneLibrary's child is decided before
    //    Engine is written, so its removal is not lost.
    {
        const std::string tag = "j: ";
        CrateStick stick(pdbFixtures, olFixture, "order", Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        const auto first = stick.save(stick.follow(crate));
        check(first.error.isEmpty(), tag + "made: " + first.error.toStdString());
        assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                   .renamePlaylist("Crate/Crate tracks", "Mine"));
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
            const auto folder = CrateStick::idIn(rows.playlistTree(), 0, "Crate");
            const auto child = CrateStick::idIn(rows.playlistTree(), folder, "Crate tracks");
            assert(rows.removePlaylistEntries(child, {2}) == 1);  // a02
            assert(rows.commit());
        }
        const auto change = stick.followFrom(crate, "rekordbox");
        check(change != nullptr, tag + "the scan offers Crate");
        if (change) {
            const auto result = stick.save(change);
            check(result.error.isEmpty() && result.appliedIds.size() == 1,
                  tag + "the save stands: " + result.error.toStdString());
            is(stick.inOneLibrary(), Children{{"Mine", 1}, {"Inner", 0}, {"(itself)", 0}},
               tag + "OneLibrary's child lost a02 too");
            check(stick.engineCount("Crate") == 1, tag + "Engine's Crate lost a02");
            check(stick.followFrom(crate, "rekordbox") == nullptr, tag + "the next scan finds no difference");
        }
        fs::remove_all(stick.root);
    }
    // k. #392, plan all then write (#331): rekordbox's child is gone (made
    //    again), OneLibrary's is renamed and holds a03, which Engine's
    //    "Crate" lacks. The save is refused before rekordbox is written:
    //    export.pdb and Engine as they were.
    {
        const std::string tag = "k: ";
        CrateStick stick(pdbFixtures, olFixture, "planned", Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        const auto first = stick.save(stick.follow(crate));
        check(first.error.isEmpty(), tag + "made: " + first.error.toStdString());
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
            const auto folder = CrateStick::idIn(rows.playlistTree(), 0, "Crate");
            assert(rows.deletePlaylist(CrateStick::idIn(rows.playlistTree(), folder, "Crate tracks")) >= 1);
            assert(rows.commit());
        }
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(stick.pioneer));
            assert(w.renamePlaylist("Crate/Crate tracks", "Mine"));
            assert(w.addToPlaylist("Crate/Mine", pathToUtf8(stick.root / "Contents" / A03)));
        }
        const std::string pdbBefore = stick.bytesOf(stick.pdbFile());
        const std::string mdbBefore = stick.bytesOf(stick.engine / "Database2" / "m.db");
        const Children oneLibraryBefore = stick.inOneLibrary();
        // Never written, not written and put back: refused before any write.
        const auto pdbTime = fs::last_write_time(stick.pdbFile());
        const auto mdbTime = fs::last_write_time(stick.engine / "Database2" / "m.db");
        const auto change = stick.follow(crate);
        check(change != nullptr, tag + "the scan offers Crate");
        if (change) {
            const auto result = stick.save(change);
            check(result.appliedIds.empty() && result.error.contains(QStringLiteral("\"Mine\""))
                      && result.error.contains(QStringLiteral("nothing was changed")),
                  tag + "refused, naming Mine: " + result.error.toStdString());
        }
        check(stick.bytesOf(stick.pdbFile()) == pdbBefore, tag + "export.pdb as it was, byte for byte");
        check(stick.bytesOf(stick.engine / "Database2" / "m.db") == mdbBefore, tag + "m.db as it was, byte for byte");
        check(fs::last_write_time(stick.pdbFile()) == pdbTime, tag + "export.pdb never written");
        check(fs::last_write_time(stick.engine / "Database2" / "m.db") == mdbTime, tag + "m.db never written");
        is(stick.inOneLibrary(), oneLibraryBefore, tag + "OneLibrary as it was");
        fs::remove_all(stick.root);
    }
    // l. #392: renamed ("Mine") and emptied: nothing shows it is the
    //    folder's own, and the refusal says so (not that it holds tracks
    //    Engine lacks).
    {
        const std::string tag = "l: ";
        CrateStick stick(pdbFixtures, olFixture, "emptied", Has::Folder, /*pdb=*/false);
        stick.makeBoth("Crate", "Inner", false);
        const auto first = stick.save(stick.follow(crate));
        check(first.error.isEmpty(), tag + "made: " + first.error.toStdString());
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(stick.pioneer));
            assert(w.renamePlaylist("Crate/Crate tracks", "Mine"));
            for (const char *f : {A01, A02}) {
                assert(w.removeFromPlaylist("Crate/Mine", pathToUtf8(stick.root / "Contents" / f)));
            }
        }
        const auto change = stick.follow(crate);
        check(change != nullptr, tag + "the scan offers Crate");
        if (change) {
            const auto result = stick.save(change);
            const QString wanted = QStringLiteral(
                "In OneLibrary the folder \"Crate\" holds \"Mine\", the playlist Seabass made for the tracks of "
                "\"Crate\", under another name. Seabass cannot tell it is still that playlist: it holds no tracks that "
                "would show it. So nothing was changed. Check the library in Library Health: it says what you can do.");
            check(result.appliedIds.empty() && result.error == wanted, tag + "said: " + result.error.toStdString());
        }
        is(stick.inOneLibrary(), Children{{"Mine", 0}, {"Inner", 0}, {"(itself)", 0}}, tag + "OneLibrary as it was");
        fs::remove_all(stick.root);
    }
    // m. #392: Engine's "Crate" made again (a new id, a01 only), the child
    //    renamed ("Mine") still holding a01 and a02: its pairing is stale
    //    and nothing shows Mine is the folder's own. No second "Crate
    //    tracks" beside it: refused, naming Mine.
    {
        const std::string tag = "m: ";
        CrateStick stick(pdbFixtures, olFixture, "stale", Has::Folder, /*pdb=*/false);
        stick.makeBoth("Crate", "Inner", false);
        const auto first = stick.save(stick.follow(crate));
        check(first.error.isEmpty(), tag + "made: " + first.error.toStdString());
        assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                   .renamePlaylist("Crate/Crate tracks", "Mine"));
        {
            auto db = djinterop::engine::load_database(pathToUtf8(stick.engine));
            db.remove_playlist(*db.root_playlist_by_name("Crate"));
            auto again = db.create_root_playlist("Crate");
            again.create_sub_playlist("Inner");
            auto tracks = db.tracks_by_relative_path(std::string("../Contents/") + A01);  // narrow-ok: ASCII fixture name, as Engine stores it
            assert(!tracks.empty());
            again.add_track_back(tracks.front());
        }
        const auto change = stick.follow(crate);
        check(change != nullptr, tag + "the scan offers Crate");
        if (change) {
            const auto result = stick.save(change);
            check(result.appliedIds.empty() && result.error.contains(QStringLiteral("\"Mine\"")),
                  tag + "refused, naming Mine: " + result.error.toStdString());
        }
        is(stick.inOneLibrary(), Children{{"Mine", 2}, {"Inner", 0}, {"(itself)", 0}},
           tag + "no second Crate tracks, OneLibrary as it was");
        fs::remove_all(stick.root);
    }
    // n. #411: the renamed child of i ("Mine", holding a03 too), followed
    //    into Engine as a playlist of its own. Seabass cannot tell whether
    //    it is Crate's own tracks, so the save makes no "Crate/Mine" in
    //    Engine either, and writes nothing.
    for (const bool withPdb : {true, false}) {
        const std::string tag = withPdb ? "n (with export.pdb): " : "n (OneLibrary alone): ";
        CrateStick stick(pdbFixtures, olFixture, withPdb ? "own" : "own_ol", Has::Folder, withPdb);
        stick.makeBoth("Crate", "Inner", false);
        const auto first = stick.save(stick.follow(crate));
        check(first.error.isEmpty(), tag + "made: " + first.error.toStdString());
        stick.renameChild("Mine");
        stick.addToChild("Mine", "a03.mp3", A03);
        const std::string mdbBefore = stick.bytesOf(stick.engine / "Database2" / "m.db");
        const std::string pdbBefore = stick.bytesOf(stick.pdbFile());
        const auto change = stick.followFrom({"Crate", "Mine"}, withPdb ? "rekordbox" : "onelibrary");
        if (change) {  // a scan that shows a conflict offers nothing here
            const auto result = stick.save(change);
            check(result.appliedIds.empty() && result.error.contains(QStringLiteral("\"Mine\"")),
                  tag + "refused, naming Mine: " + result.error.toStdString());
        }
        check(stick.engineChildren("Crate") == std::vector<std::string>{"Inner"}, tag + "no Crate/Mine in Engine");
        check(stick.bytesOf(stick.engine / "Database2" / "m.db") == mdbBefore, tag + "m.db as it was, byte for byte");
        check(stick.bytesOf(stick.pdbFile()) == pdbBefore, tag + "export.pdb as it was");
        fs::remove_all(stick.root);
    }
    // o. #411: what Library Health shows for a paired child renamed "Mine",
    //    in every state. Unsure: one conflict for "Crate", said once for
    //    both Pioneer libraries, and the save makes no playlist of its own
    //    of it in Engine. Not unsure: no conflict.
    {
        const auto engineDb = [](const CrateStick &s) { return djinterop::engine::load_database(pathToUtf8(s.engine)); };
        const QString both = QStringLiteral("In rekordbox and OneLibrary the folder ");
        const QString asked = QStringLiteral("If it is still that playlist, rename \"Mine\" to ");
        struct State
        {
            std::string name;
            std::function<void(const CrateStick &)> make;
            QString why;                       // empty: no conflict
            std::vector<std::string> child;    // followed as a playlist of its own
            QString next;
            // Engine's playlists the conflict also stands for, and those
            // it does not: their own row stays.
            std::set<std::string> also{};
            std::set<std::string> notFor{};
        };
        const QString sameName = QStringLiteral("If it is still that playlist, first give the folder \"%1\" and \"%2\" in Engine DJ "
                                                "the same name in Browse.");
        // Browse cannot: Engine has another one of the folder's name (#420).
        const QString otherFirst = QStringLiteral("first rename the other \"%1\" in Engine DJ to a name nothing else has.");
        const auto mine = [](const CrateStick &s) { s.renameChild("Mine"); };
        const State states[] = {
            {"foreign", [&](const CrateStick &s) { mine(s); s.addToChild("Mine", "a03.mp3", A03); },
             QStringLiteral("it holds tracks that \"Crate\" in Engine DJ does not."), {"Crate", "Mine"}, asked},
            {"empty", [&](const CrateStick &s) { mine(s); s.takeFromChild("Mine", 1, A01); s.takeFromChild("Mine", 2, A02); },
             QStringLiteral("it holds no tracks that would show it."), {}, asked},
            {"engine_gone", [&](const CrateStick &s) {
                 mine(s);
                 auto db = engineDb(s);
                 db.remove_playlist(*db.root_playlist_by_name("Crate"));
             },
             QStringLiteral("\"Crate\" is not in Engine DJ, so there is nothing to compare it with."), {"Crate", "Mine"},
             QStringLiteral("If you want \"Crate\" in Engine DJ, rename \"Mine\" to \"Crate tracks\" in Browse.")},
            {"engine_renamed", [&](const CrateStick &s) { mine(s); engineDb(s).root_playlist_by_name("Crate")->set_name("Box"); },
             QStringLiteral("\"Crate\" in Engine DJ is \"Box\" now."), {"Crate", "Mine"}, sameName.arg("Crate", "Box"),
             {"Box"}},
            // A new Engine library gave the id to a playlist of its own.
            {"id_on_another", [&](const CrateStick &s) {
                 mine(s);
                 engineDb(s).root_playlist_by_name("Crate")->set_name("House");
                 s.engineHolds("House", {A03});
             },
             QStringLiteral("\"House\" in Engine DJ may be the playlist it was made for, renamed since, or another one."), {"Crate", "Mine"},
             QStringLiteral("If it is another one, rename \"Mine\" to \"Crate tracks\" in Browse."),
             {}, {"House"}},
            // So too, but Crate is there again with the child's tracks: that
            // one is it, and nobody is asked about House (#420).
            {"id_on_another_known", [&](const CrateStick &s) {
                 mine(s);
                 s.addToChild("Mine", "a03.mp3", A03);
                 engineDb(s).root_playlist_by_name("Crate")->set_name("House");
                 s.engineHolds("House", {A03});
                 s.engineHolds("Crate", {A01, A02});
             },
             QStringLiteral("it holds tracks that \"Crate\" in Engine DJ does not."), {"Crate", "Mine"}, asked},
            {"folder_renamed", [&](const CrateStick &s) { mine(s); s.renameFolder("Box"); },
             QStringLiteral("the folder was \"Crate\" then."), {"Box", "Mine"}, sameName.arg("Box", "Crate")},
            {"another_at_folder", [&](const CrateStick &s) { mine(s); s.renameFolder("Box"); s.engineHolds("Box", {A03}); },
             QStringLiteral("the folder was \"Crate\" then."), {"Box", "Mine"}, otherFirst.arg("Box"), {},
             {"Box"}},
            {"another_took_the_name", [&](const CrateStick &s) {
                 mine(s);
                 s.addToChild("Mine", "a03.mp3", A03);
                 engineDb(s).root_playlist_by_name("Crate")->set_name("House");
                 s.engineHolds("House", {A03});
                 s.engineHolds("Crate", {A01});
             },
             QStringLiteral("\"House\" in Engine DJ may be the playlist it was made for, renamed since, or another one."), {"Crate", "Mine"},
             otherFirst.arg("Crate"), {}, {"House"}},
            {"only_folder_renamed", [&](const CrateStick &s) { s.renameFolder("Box"); },
             QStringLiteral("the folder was \"Crate\" then."), {"Box", "Crate tracks"},
             sameName.arg("Box", "Crate")},
            // Half of its tracks are Engine's Crate's.
            {"half_shared", [&](const CrateStick &s) {
                 mine(s);
                 s.addToChild("Mine", "a03.mp3", A03);
                 s.takeFromChild("Mine", 2, A02);
                 s.renameFolder("Box");
             },
             QStringLiteral("the folder was \"Crate\" then."), {"Box", "Mine"}, sameName.arg("Box", "Crate")},
            {"both_renamed", [&](const CrateStick &s) {
                 mine(s);
                 s.renameFolder("Box");
                 engineDb(s).root_playlist_by_name("Crate")->set_name("Box");
             },
             QStringLiteral("the folder was \"Crate\" then, and \"Crate\" in Engine DJ is \"Box\" now."), {"Box", "Mine"}, asked},
            {"named", [&](const CrateStick &s) { s.addToChild("Crate tracks", "a03.mp3", A03); }, {}, {}, {}},
            {"own", mine, {}, {}, {}},
            {"moved_out", [&](const CrateStick &s) {
                 mine(s);
                 s.addToChild("Mine", "a03.mp3", A03);
                 const auto moved = s.save(s.moveOut("Mine"));
                 assert(moved.error.isEmpty() && moved.appliedIds.size() == 1);
             }, {}, {}, {}},
            // The folder's and the child's ids at another place, with one
            // track in three of Engine's Crate: numbered anew, the user's own.
            {"ids_reused", [&](const CrateStick &s) {
                 mine(s);
                 s.addToChild("Mine", "a03.mp3", A03);
                 s.addToChild("Mine", "a04.mp3", A04);
                 s.takeFromChild("Mine", 2, A02);
                 s.renameFolder("Box");
             }, {}, {}, {}},
            {"no_engine", [&](const CrateStick &s) { mine(s); fs::remove_all(s.engine); }, {}, {}, {}},
        };
        for (const State &state : states) {
            const std::string tag = "o (" + state.name + "): ";
            CrateStick stick(pdbFixtures, olFixture, "state_" + state.name, Has::Folder);
            stick.makeBoth("Crate", "Inner", false);
            const auto first = stick.save(stick.follow(crate));
            check(first.error.isEmpty(), tag + "made: " + first.error.toStdString());
            state.make(stick);
            const auto conflicts = stick.conflicts();
            if (state.why.isEmpty()) {
                check(conflicts.empty(), tag + "no conflict");
            } else {
                check(conflicts.size() == 1 && conflicts.front().enginePath == "Crate", tag + "one conflict, for Crate");
                if (conflicts.size() == 1) {
                    const QString &text = conflicts.front().text;
                    check(text.startsWith(both) && text.count(QStringLiteral("In rekordbox")) == 1
                              && text.contains(state.why) && text.contains(state.next),
                          tag + "says why and what next: " + text.toStdString());
                    check(!text.contains(QStringLiteral("\u2014")) && !text.contains(QStringLiteral("--")), tag + "no dashes");
                    const std::string folder = state.child.empty() ? "Crate" : state.child.front();
                    std::set<std::string> covers{"Crate", folder, folder + "/" + (state.child.empty() ? "Mine" : state.child.back())};
                    covers.insert(state.also.begin(), state.also.end());
                    for (const auto &name : state.notFor) {
                        covers.erase(name);
                    }
                    check(text.contains(QStringLiteral("under another name")) == (state.name != "only_folder_renamed"),
                          tag + "under another name only when it is");
                    check(conflicts.front().covers == covers,
                          tag + "in place of the rows for Crate, wherever Engine has it now, the folder and Mine");
                    auto held = conflicts.front().holds;
                    std::erase_if(held, [](const auto &path) { return path.ends_with("/Inner"); });
                    check(held == state.notFor, tag + "Engine's other playlist is held until it is settled");
                }
            }
            if (!state.child.empty()) {
                const std::string mdb = stick.bytesOf(stick.engine / "Database2" / "m.db");
                const std::string pdb = stick.bytesOf(stick.pdbFile());
                const auto lists = stick.everyPlaylist();
                const auto time = fs::last_write_time(stick.engine / "Database2" / "m.db");
                for (const char *reference : {"rekordbox", "onelibrary"}) {
                    const auto change = stick.followFrom(state.child, reference);
                    check(change != nullptr, tag + "there to follow");
                    if (change) {
                        const auto result = stick.save(change);
                        check(result.appliedIds.empty() && result.error.contains(state.why)
                                  && result.error.contains(QStringLiteral("nothing was changed")),
                              tag + "Save refuses it: " + result.error.toStdString());
                    }
                }
                check(stick.bytesOf(stick.engine / "Database2" / "m.db") == mdb
                          && fs::last_write_time(stick.engine / "Database2" / "m.db") == time,
                      tag + "m.db never written");
                check(stick.bytesOf(stick.pdbFile()) == pdb, tag + "export.pdb as it was");
                // OneLibrary by what it holds: opening it may touch its file.
                const auto now = stick.everyPlaylist();
                check(now.size() == lists.size() && std::equal(now.begin(), now.end(), lists.begin(), [](const auto &a, const auto &b) {
                          return a.first == b.first && a.second.path == b.second.path && a.second.tracks == b.second.tracks;
                      }), tag + "every playlist of every library as it was");
            }
            fs::remove_all(stick.root);
        }
    }
    // o2. #443: the tracks playlist moved into a folder in the folder is not
    //     the folder's own any more: that library lacks the playlist.
    {
        using Node = PlaylistPathsRead::Node;
        const domain::PlaylistTracksChildren pairs{{"rekordbox", 1, 2, 9, "Crate"}};
        const Node folder{"Crate", {"Crate"}, true, 1};
        const Node sub{"Crate/Old", {"Crate", "Old"}, true, 3};
        check(pioneerHasPlaylist({folder, {"Crate/Mine", {"Crate", "Mine"}, false, 2}}, pairs, "rekordbox", "Crate"),
              "o2: in the folder itself");
        check(!pioneerHasPlaylist({folder, sub, {"Crate/Old/Mine", {"Crate", "Old", "Mine"}, false, 2}}, pairs, "rekordbox", "Crate"),
              "o2: not one folder further down");
    }
    // o3. #443: a follow made ready while the stick could be followed, and
    //     the tracks playlist moved one folder further down before Save, as
    //     another program does it. The check would hold Crate back now, so
    //     the save does: that row is left alone, saying why, nothing written
    //     for it, and the other row of the save is written.
    {
        const std::string tag = "o3: ";
        CrateStick stick(pdbFixtures, olFixture, "held_at_save", Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        (void)stick.save(stick.follow(crate));
        {
            auto db = djinterop::engine::load_database(pathToUtf8(stick.engine));
            auto tracks = db.tracks_by_relative_path(std::string("../Contents/") + A03);  // narrow-ok: ASCII fixture name, as Engine stores it
            assert(!tracks.empty());
            db.root_playlist_by_name("Crate")->add_track_back(tracks.front());
        }
        const auto crateFollow = stick.follow(crate);
        const auto innerFollow = stick.follow(inner);
        check(crateFollow != nullptr && innerFollow != nullptr, tag + "both there to follow");
        stick.makeBoth("Crate", "Old", true);
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
            const auto tree = rows.playlistTree();
            const auto folder = CrateStick::idIn(tree, 0, "Crate");
            assert(rows.movePlaylist(CrateStick::idIn(tree, folder, "Crate tracks"), CrateStick::idIn(tree, folder, "Old")));
            assert(rows.commit());
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(stick.pioneer));
            const auto olTree = w.playlistTree();
            const auto olFolder = CrateStick::idIn(olTree, 0, "Crate");
            assert(w.movePlaylistUnder(CrateStick::idIn(olTree, olFolder, "Crate tracks"),
                                       CrateStick::idIn(olTree, olFolder, "Old")));
        }
        const auto held = tracksChildrenFurtherDown(PairedPlaylists::read(pathToQString(stick.pioneer), pathToQString(stick.engine)));
        check(held.contains("Crate"), tag + "a check now holds Crate back");
        const auto engineBefore = stick.enginePaths();
        if (crateFollow && innerFollow) {
            const auto result = stick.saveAll({crateFollow, innerFollow});
            check(result.error.isEmpty(), tag + "the save goes on: " + result.error.toStdString());
            check(result.skippedIds == QStringList{crateFollow->id()}, tag + "Crate's row is left alone");
            check(result.appliedIds.contains(innerFollow->id()) && !result.skippedIds.contains(innerFollow->id()),
                  tag + "Inner's row is written");
            check(result.notes.join(QLatin1Char('\n')).contains(QStringLiteral("further down now")),
                  tag + "the summary says why: " + result.notes.join(QLatin1Char('|')).toStdString());
        }
        check(pdbMembers(stick.pioneer, "Crate/Crate tracks").empty(), tag + "no second Crate tracks in rekordbox");
        check(pdbMembers(stick.pioneer, "Crate/Old/Crate tracks").size() == 2, tag + "the moved one as it was");
        check(pdbMembers(stick.pioneer, "Crate/Inner").size() == 1, tag + "Inner followed in rekordbox");
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(stick.pioneer));
            check(w.playlistCountAtPath("Crate/Crate tracks") == 0, tag + "no second Crate tracks in OneLibrary");
            check(w.playlistContent("Crate/Old/Crate tracks").size() == 2, tag + "OneLibrary's moved one as it was");
            check(w.playlistContent("Crate/Inner").size() == 1, tag + "Inner followed in OneLibrary");
        }
        check(stick.enginePaths() == engineBefore, tag + "Engine's Crate and what it holds as they were");
        fs::remove_all(stick.root);
    }
    // o4. The same save taken back: Undo puts export.pdb back byte for byte,
    //     the left-alone row having written nothing to take back.
    {
        const std::string tag = "o4: ";
        CrateStick stick(pdbFixtures, olFixture, "held_at_save_undo", Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        (void)stick.save(stick.follow(crate));
        {
            auto db = djinterop::engine::load_database(pathToUtf8(stick.engine));
            auto tracks = db.tracks_by_relative_path(std::string("../Contents/") + A03);  // narrow-ok: ASCII fixture name, as Engine stores it
            assert(!tracks.empty());
            db.root_playlist_by_name("Crate")->add_track_back(tracks.front());
        }
        const auto crateFollow = stick.follow(crate);
        assert(crateFollow);
        stick.makeBoth("Crate", "Old", true);
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
            const auto tree = rows.playlistTree();
            const auto folder = CrateStick::idIn(tree, 0, "Crate");
            assert(rows.movePlaylist(CrateStick::idIn(tree, folder, "Crate tracks"), CrateStick::idIn(tree, folder, "Old")));
            assert(rows.commit());
        }
        const std::string pdbBefore = stick.bytesOf(stick.pdbFile());
        const auto result = stick.saveAll({crateFollow, stick.follow(inner)});
        check(result.error.isEmpty() && result.skippedIds == QStringList{crateFollow->id()},
              tag + "left alone: " + result.error.toStdString());
        const auto undone = stick.save(std::make_shared<RestoreBackupsChange>(result.backups));
        check(undone.error.isEmpty() && undone.appliedIds.size() == 1, tag + "Undo: " + undone.error.toStdString());
        check(stick.bytesOf(stick.pdbFile()) == pdbBefore, tag + "Undo puts export.pdb back byte for byte");
        fs::remove_all(stick.root);
    }
    // o5. #443: a follow of a playlist inside a paired folder made ready, and
    //     Engine's playlist of that folder moved into another before Save, as
    //     Engine DJ does it. A check would hold it back, waiting for the row
    //     that settles where the folder is. Followed, Engine would get a
    //     second "Crate" for it, and that row would be gone. Left alone,
    //     saying why; the other row of the save is written.
    {
        const std::string tag = "o5: ";
        CrateStick stick(pdbFixtures, olFixture, "inside_moved_at_save", Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        stick.makeBoth("Crate", "New", false);
        stick.addToChild("New", "a01.mp3", A01);
        stick.makeBoth("", "Other", false);
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
            std::uint32_t id = 0;
            for (const auto &row : rows.trackPathRows()) {
                id = row.filePath.ends_with("a02.mp3") ? row.id : id;
            }
            assert(id != 0);
            assert(rows.appendPlaylistEntries(CrateStick::idIn(rows.playlistTree(), 0, "Other"), {id}) == 1);
            assert(rows.commit());
            assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                       .addToPlaylist("Other", pathToUtf8(stick.root / "Contents" / A02)));
        }
        (void)stick.save(stick.follow(crate));
        const auto newFollow = stick.followFrom({"Crate", "New"}, "rekordbox");
        const auto otherFollow = stick.followFrom({"Other"}, "rekordbox");
        check(newFollow != nullptr && otherFollow != nullptr, tag + "both there to follow");
        stick.moveInEngine("Crate", "F");
        const auto moved = stick.moved();
        check(moved.size() == 1 && moved.front().inside.contains("Crate/New"), tag + "a check now holds Crate/New back");
        if (newFollow && otherFollow) {
            const auto result = stick.saveAll({newFollow, otherFollow});
            check(result.error.isEmpty(), tag + "the save goes on: " + result.error.toStdString());
            check(result.skippedIds == QStringList{newFollow->id()}, tag + "Crate/New's row is left alone");
            check(result.appliedIds.contains(otherFollow->id()) && !result.skippedIds.contains(otherFollow->id()),
                  tag + "Other's row is written");
            check(result.notes.join(QLatin1Char('\n')).contains(QStringLiteral("F/Crate")),
                  tag + "the summary says why: " + result.notes.join(QLatin1Char('|')).toStdString());
        }
        const auto paths = stick.enginePaths();
        check(!paths.contains("Crate") && !paths.contains("Crate/New") && !paths.contains("F/Crate/New"),
              tag + "no second Crate in Engine, nothing made for New");
        check(paths.contains("F/Crate") && paths.contains("Other"), tag + "Crate where it went, Other made");
        check(stick.moved().size() == 1, tag + "the row that settles where Crate is still there");
        fs::remove_all(stick.root);
    }
    // o6. #443: a follow that makes "Café" in Engine made ready, and Engine DJ
    //     given a "Café" whose accent is stored the other way before Save. A
    //     check would ask about the two names in place of the row; followed,
    //     Engine would have two playlists that look the same. Left alone,
    //     saying why; the other row of the save is written.
    {
        const std::string tag = "o6: ";
        const std::string inOne = "Caf\xC3\xA9";
        const std::string inTwo = "Cafe\xCC\x81";
        CrateStick stick(pdbFixtures, olFixture, "accent_at_save", Has::Folder);
        const auto withTrack = [&](const std::string &name, const char *leaf, const char *file) {
            stick.makeBoth("", name, false);
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
            std::uint32_t id = 0;
            for (const auto &row : rows.trackPathRows()) {
                id = row.filePath.ends_with(leaf) ? row.id : id;
            }
            assert(id != 0);
            assert(rows.appendPlaylistEntries(CrateStick::idIn(rows.playlistTree(), 0, name), {id}) == 1);
            assert(rows.commit());
            assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                       .addToPlaylist(name, pathToUtf8(stick.root / "Contents" / file)));
        };
        withTrack(inOne, "a02.mp3", A02);
        withTrack("Other", "a01.mp3", A01);
        const auto cafeFollow = stick.followFrom({inOne}, "rekordbox");
        const auto otherFollow = stick.followFrom({"Other"}, "rekordbox");
        check(cafeFollow != nullptr && otherFollow != nullptr, tag + "both there to follow");
        (void)djinterop::engine::load_database(pathToUtf8(stick.engine)).create_root_playlist(inTwo);
        check(!accentConflicts({inOne}, PairedPlaylists::read(pathToQString(stick.pioneer), pathToQString(stick.engine))).empty(),
              tag + "a check now asks about the two names");
        if (cafeFollow && otherFollow) {
            const auto result = stick.saveAll({cafeFollow, otherFollow});
            check(result.error.isEmpty(), tag + "the save goes on: " + result.error.toStdString());
            check(result.skippedIds == QStringList{cafeFollow->id()}, tag + "Café's row is left alone");
            check(result.appliedIds.contains(otherFollow->id()) && !result.skippedIds.contains(otherFollow->id()),
                  tag + "Other's row is written");
            check(result.notes.join(QLatin1Char('\n')).contains(QStringLiteral("the stick changed since it was chosen")),
                  tag + "the summary says why: " + result.notes.join(QLatin1Char('|')).toStdString());
        }
        const auto paths = stick.enginePaths();
        check(!paths.contains(inOne) && paths.contains(inTwo), tag + "no second Café in Engine");
        check(paths.contains("Other"), tag + "Other made in Engine");
        fs::remove_all(stick.root);
    }
    // o7-o9. #443: the stick of o5, with `rows` follows made ready inside
    //     Crate ("New", "New2", ...) and one for "Other", Engine's Crate then
    //     moved into "F". Every library's tracks come from a cache whose
    //     Engine read a test can cancel or fail, and count.
    struct InsideMoved
    {
        std::unique_ptr<CrateStick> stick;
        std::vector<std::shared_ptr<PendingChange>> inside;
        std::shared_ptr<PendingChange> other;
    };
    const auto insideMoved = [&](const std::string &name, int rows) {
        InsideMoved made{std::make_unique<CrateStick>(pdbFixtures, olFixture, name, Has::Folder), {}, nullptr};
        CrateStick &stick = *made.stick;
        stick.makeBoth("Crate", "Inner", false);
        for (int i = 0; i < rows; ++i) {
            const std::string row = i == 0 ? "New" : "New" + std::to_string(i + 1);
            stick.makeBoth("Crate", row, false);
            stick.addToChild(row, "a01.mp3", A01);
        }
        stick.makeBoth("", "Other", false);
        {
            infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pdbFile()));
            std::uint32_t id = 0;
            for (const auto &row : pdb.trackPathRows()) {
                id = row.filePath.ends_with("a02.mp3") ? row.id : id;
            }
            assert(id != 0);
            assert(pdb.appendPlaylistEntries(CrateStick::idIn(pdb.playlistTree(), 0, "Other"), {id}) == 1);
            assert(pdb.commit());
            assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                       .addToPlaylist("Other", pathToUtf8(stick.root / "Contents" / A02)));
        }
        (void)stick.save(stick.follow(crate));
        for (int i = 0; i < rows; ++i) {
            auto change = stick.followFrom({"Crate", i == 0 ? "New" : "New" + std::to_string(i + 1)}, "rekordbox");
            assert(change);
            made.inside.push_back(std::move(change));
        }
        made.other = stick.followFrom({"Other"}, "rekordbox");
        assert(made.other);
        stick.moveInEngine("Crate", "F");
        return made;
    };
    enum class EngineRead { Real, Cancel, Fail };
    EngineRead engineRead = EngineRead::Real;
    int engineReads = 0;
    bool alwaysStale = false;
    std::int64_t tick = 0;
    // Run once, right after Engine's tracks are read.
    std::function<void()> afterEngineRead;
    LibraryCatalogCache readCounted(
        [&, real = LibraryCatalogCache::realStageForTesting()](
            LibraryCatalogCache::Detail stage, const std::string &format, const std::string &path,
            std::vector<domain::Track> &tracks, LibraryCatalogCache::StageNotes &notes,
            application::ProgressReporter &progress, application::CancellationToken cancel) {
            if (format == "engine" && stage == LibraryCatalogCache::Detail::Tracks) {
                ++engineReads;
                if (engineRead == EngineRead::Cancel) {
                    cancel.cancel();
                    throw application::OperationCancelled();
                }
                if (engineRead == EngineRead::Fail) {
                    throw std::runtime_error("engine: database disk image is malformed (test)");
                }
            }
            real(stage, format, path, tracks, notes, progress, cancel);
            if (format == "engine" && stage == LibraryCatalogCache::Detail::Tracks && afterEngineRead) {
                std::exchange(afterEngineRead, nullptr)();
            }
        },
        [&, real = LibraryCatalogCache::realMtimeForTesting()](const std::string &format, const std::string &path) {
            return alwaysStale ? LibraryCatalogCache::CatalogStamp(std::chrono::system_clock::time_point(std::chrono::seconds(++tick)))
                               : real(format, path);
        });
    LibraryCatalogCache::setInstanceForTesting(&readCounted);
    // o7. Cancel while the save reads where Crate is: a cancelled save that
    //     wrote nothing, not one that stopped halfway with an error.
    {
        const std::string tag = "o7: ";
        InsideMoved m = insideMoved("inside_moved_cancel", 1);
        const auto engineBefore = m.stick->enginePaths();
        const std::string pdbBefore = m.stick->bytesOf(m.stick->pdbFile());
        engineRead = EngineRead::Cancel;
        application::CancellationToken token;
        try {
            // Gone before the stick is deleted: it has the stick's log open.
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, pathToQString(m.stick->engine));
            const auto result = runSaveLoop({m.inside.front(), m.other}, ctx);
            check(result.cancelled && result.error.isEmpty(), tag + "a cancel, no error: " + result.error.toStdString());
            check(result.appliedIds.isEmpty(), tag + "nothing landed");
        } catch (const std::exception &e) {
            check(false, tag + "the save loop let out " + e.what());
        }
        engineRead = EngineRead::Real;
        check(m.stick->enginePaths() == engineBefore, tag + "Engine as it was");
        check(m.stick->bytesOf(m.stick->pdbFile()) == pdbBefore, tag + "export.pdb as it was");
        fs::remove_all(m.stick->root);
    }
    // o8. Engine's tracks do not read while the save looks where Crate is:
    //     it cannot tell, so the row is held, saying so. Let through, Engine
    //     would get a second "Crate". The other row is written.
    {
        const std::string tag = "o8: ";
        InsideMoved m = insideMoved("inside_moved_unread", 1);
        engineRead = EngineRead::Fail;
        const auto result = m.stick->saveAll({m.inside.front(), m.other});
        engineRead = EngineRead::Real;
        check(result.error.isEmpty(), tag + "the save goes on: " + result.error.toStdString());
        check(result.skippedIds == QStringList{m.inside.front()->id()}, tag + "Crate/New's row is left alone");
        check(result.appliedIds.contains(m.other->id()) && !result.skippedIds.contains(m.other->id()), tag + "Other's row is written");
        check(result.notes.join(QLatin1Char('\n')).contains(QStringLiteral("could not check")),
              tag + "the summary says it could not tell: " + result.notes.join(QLatin1Char('|')).toStdString());
        const auto paths = m.stick->enginePaths();
        check(!paths.contains("Crate") && paths.contains("F/Crate") && paths.contains("Other"), tag + "no second Crate in Engine");
        fs::remove_all(m.stick->root);
    }
    // o9. Two rows inside Crate in one save: where the moved playlists are
    //     is worked out once for the save. With a cache that reads again on
    //     every ask, Engine's tracks are read once, not once per row.
    {
        const std::string tag = "o9: ";
        InsideMoved m = insideMoved("inside_moved_once", 2);
        alwaysStale = true;
        engineReads = 0;
        const auto result = m.stick->saveAll({m.inside[0], m.inside[1], m.other});
        const int reads = engineReads;
        alwaysStale = false;
        check(result.error.isEmpty(), tag + "the save goes on: " + result.error.toStdString());
        check(result.skippedIds == QStringList({m.inside[0]->id(), m.inside[1]->id()}), tag + "both rows left alone");
        check(reads == 1, tag + "Engine's tracks read once, not " + std::to_string(reads) + " times");
        fs::remove_all(m.stick->root);
    }
    // o10. Every library's tracks read, then the pairing file, or OneLibrary's
    //     exportLibrary.db for its playlists, does not: a folder in the way
    //     from right after the tracks until every change has looked. It cannot
    //     tell, so the row is held, saying so, and the other row is written:
    //     not a save that stopped halfway.
    for (const char *what : {"pairs", "onelibrary"}) {
        const std::string tag = std::string("o10 ") + what + ": ";
        InsideMoved m = insideMoved(std::string("inside_moved_unread_") + what, 1);
        const fs::path file = std::string_view(what) == "pairs" ? m.stick->pairsFile()
                                                                : m.stick->pioneer / "rekordbox" / "exportLibrary.db";
        const fs::path aside = fs::path(file).concat(".aside");
        bool wasInTheWay = false;
        alwaysStale = true;
        afterEngineRead = [&] {
            fs::rename(file, aside);
            fs::create_directory(file);
            wasInTheWay = true;
        };
        const auto putBack = std::make_shared<LookHook>([&] {
            if (wasInTheWay) {
                fs::remove_all(file);
                fs::rename(aside, file);
            }
        });
        SaveLoopResult result;
        try {
            result = m.stick->saveAll({m.inside.front(), m.other, putBack});
        } catch (const std::exception &e) {
            check(false, tag + "the save loop let out " + e.what());
        }
        alwaysStale = false;
        afterEngineRead = nullptr;
        check(wasInTheWay, tag + "the file was in the way while the save looked");
        check(result.error.isEmpty(), tag + "the save goes on: " + result.error.toStdString());
        check(result.skippedIds == QStringList{m.inside.front()->id()}, tag + "Crate/New's row is left alone");
        check(result.appliedIds.contains(m.other->id()) && !result.skippedIds.contains(m.other->id()), tag + "Other's row is written");
        check(result.notes.join(QLatin1Char('\n')).contains(QStringLiteral("could not check")),
              tag + "the summary says it could not tell: " + result.notes.join(QLatin1Char('|')).toStdString());
        const auto paths = m.stick->enginePaths();
        check(!paths.contains("Crate") && paths.contains("F/Crate") && paths.contains("Other"), tag + "no second Crate in Engine");
        fs::remove_all(m.stick->root);
    }
    LibraryCatalogCache::setInstanceForTesting(nullptr);
    // p. #411: a renamed child Seabass can show is its own, followed by a
    //    change from before the pairing was known: not made in Engine.
    {
        const std::string tag = "p: ";
        CrateStick stick(pdbFixtures, olFixture, "own_followed", Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        (void)stick.save(stick.follow(crate));
        stick.renameChild("Mine");
        const auto change = stick.followFrom({"Crate", "Mine"}, "rekordbox", /*fold=*/false);
        check(change != nullptr, tag + "there to follow");
        if (change) {
            const auto result = stick.save(change);
            check(result.appliedIds.empty() && result.error.contains(QStringLiteral("holds the tracks of Engine's playlist \"Crate\"")),
                  tag + "refused: " + result.error.toStdString());
        }
        check(stick.engineChildren("Crate") == std::vector<std::string>{"Inner"}, tag + "no Crate/Mine in Engine");
        fs::remove_all(stick.root);
    }
    // q. #411: rekordbox's child cannot be told, OneLibrary's can: still a
    //    conflict, naming rekordbox alone.
    {
        const std::string tag = "q: ";
        CrateStick stick(pdbFixtures, olFixture, "one_unsure", Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        (void)stick.save(stick.follow(crate));
        stick.renameChild("Mine");
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
            const auto child = CrateStick::idIn(rows.playlistTree(), CrateStick::idIn(rows.playlistTree(), 0, "Crate"), "Mine");
            assert(rows.appendPlaylistEntries(child, {3}) == 1);  // a03
            assert(rows.commit());
        }
        const auto conflicts = stick.conflicts();
        check(conflicts.size() == 1 && conflicts.front().text.startsWith(QStringLiteral("In rekordbox the folder ")),
              tag + "one conflict, for rekordbox");
        fs::remove_all(stick.root);
    }
    // r. #411, the ways out it names, by Browse's own changes: renamed back
    //    it is Crate's again, moved out it is a playlist of its own; and
    //    with Engine's playlist gone, renamed back it can be made there.
    for (const std::string way : {"rename", "move", "rename_gone"}) {
        const std::string tag = "r (" + way + "): ";
        CrateStick stick(pdbFixtures, olFixture, "way_" + way, Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        (void)stick.save(stick.follow(crate));
        stick.renameChild("Mine");
        if (way == "rename_gone") {
            auto db = djinterop::engine::load_database(pathToUtf8(stick.engine));
            db.remove_playlist(*db.root_playlist_by_name("Crate"));
        } else {
            stick.addToChild("Mine", "a03.mp3", A03);
        }
        check(stick.conflicts().size() == 1, tag + "a conflict first");
        const auto out = stick.save(way == "move" ? stick.moveOut("Mine") : stick.renameInBrowse("Mine", "Crate tracks"));
        check(out.error.isEmpty() && out.appliedIds.size() == 1, tag + "done in Browse: " + out.error.toStdString());
        check(stick.conflicts().empty(), tag + "no conflict after it");
        const auto next = stick.followFrom(way == "move" ? std::vector<std::string>{"Mine"} : crate, "rekordbox");
        check(next != nullptr, tag + "a plain difference then");
        if (next) {
            const auto result = stick.save(next);
            check(result.error.isEmpty() && result.appliedIds.size() == 1, tag + "followed: " + result.error.toStdString());
            check(stick.engineCount(way == "move" ? "Mine" : "Crate") == (way == "rename_gone" ? 2u : 3u),
                  tag + "Engine has its tracks");
            check(stick.conflicts().empty(), tag + "and still no conflict");
        }
        fs::remove_all(stick.root);
    }
    // s. #411, the way out when the folder and Engine's playlist no longer
    //    have one name: one name first, either's, then the child. Followed,
    //    the tracks go into the one Engine has, and no second is made.
    for (const bool toCrate : {true, false}) {
        const std::string name = toCrate ? "Crate" : "Box";
        const std::string tag = "s (" + name + "): ";
        CrateStick stick(pdbFixtures, olFixture, "same_name_" + name, Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        (void)stick.save(stick.follow(crate));
        stick.renameChild("Mine");
        stick.addToChild("Mine", "a03.mp3", A03);
        djinterop::engine::load_database(pathToUtf8(stick.engine)).root_playlist_by_name("Crate")->set_name("Box");
        const auto before = stick.conflicts();
        check(before.size() == 1 && before.front().text.contains(QStringLiteral("first give the folder \"Crate\" and \"Box\" in Engine DJ the same name in Browse")),
              tag + "the conflict says one name first");
        const auto one = stick.save(toCrate ? stick.renameInBrowse({"Box"}, "Crate", {QStringLiteral("engine")})
                                            : std::make_shared<RenameFolderChange>(pathToQString(stick.pioneer), pathToQString(stick.engine),
                                                                                   crate, "Box", stick.pioneerFormats()));
        check(one.error.isEmpty() && one.appliedIds.size() == 1, tag + "one name: " + one.error.toStdString());
        const auto two = stick.save(stick.renameInBrowse({name, "Mine"}, name + " tracks", stick.pioneerFormats()));
        check(two.error.isEmpty() && two.appliedIds.size() == 1, tag + "the child: " + two.error.toStdString());
        const auto after = stick.conflicts();
        check(after.empty(), tag + "no conflict after it: " + (after.empty() ? "" : after.front().text.toStdString()));
        const auto next = stick.followFrom({name}, "rekordbox");
        check(next != nullptr, tag + "a plain difference then");
        if (next) {
            const auto result = stick.save(next);
            check(result.error.isEmpty() && result.appliedIds.size() == 1, tag + "followed: " + result.error.toStdString());
        }
        check(stick.engineCount(name) == 3u && !stick.engineHas(toCrate ? "Box" : "Crate"),
              tag + "the three tracks in the one playlist, no second");
        check(stick.engineChildren(name) == std::vector<std::string>{"Inner"}, tag + "nothing made in it");
        check(stick.conflicts().empty() && !stick.followFrom({name}, "rekordbox"), tag + "settled");
        fs::remove_all(stick.root);
    }
    // t. #411, the way out by moving: Engine's Crate moved into "A" there,
    //    the Pioneer folder moved after it in Browse, then the child named.
    {
        const std::string tag = "t: ";
        CrateStick stick(pdbFixtures, olFixture, "same_place", Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        stick.makeBoth("", "A", true);
        (void)stick.save(stick.follow(crate));
        stick.renameChild("Mine");
        stick.addToChild("Mine", "a03.mp3", A03);
        stick.moveInEngine("Crate", "A");
        const auto before = stick.conflicts();
        check(before.size() == 1 && before.front().text.contains(QStringLiteral("first give \"A/Crate\" the name and place of the folder \"Crate\" in Engine DJ")),
              tag + "the conflict says one place first, in Engine DJ, as Browse has no one rename for it");
        const auto one = stick.save(stick.moveFolder({"Crate"}, {"A"}));
        check(one.error.isEmpty() && one.appliedIds.size() == 1, tag + "one place: " + one.error.toStdString());
        check(stick.conflicts().size() == 1, tag + "still to be told, by the child's name");
        const auto two = stick.save(stick.renameInBrowse({"A", "Crate", "Mine"}, "Crate tracks", stick.pioneerFormats()));
        check(two.error.isEmpty() && two.appliedIds.size() == 1, tag + "the child: " + two.error.toStdString());
        check(stick.conflicts().empty(), tag + "no conflict after it");
        const auto next = stick.followFrom({"A", "Crate"}, "rekordbox");
        check(next != nullptr, tag + "a plain difference then");
        if (next) {
            const auto result = stick.save(next);
            check(result.error.isEmpty() && result.appliedIds.size() == 1, tag + "followed: " + result.error.toStdString());
        }
        check(stick.enginePaths() == std::map<std::string, std::size_t>{{"A", 0}, {"A/Crate", 3}, {"A/Crate/Inner", 1}},
              tag + "the three tracks in the one playlist, no second");
        check(stick.conflicts().empty() && !stick.followFrom({"A", "Crate"}, "rekordbox")
                  && !stick.followFrom({"A", "Crate", "Crate tracks"}, "rekordbox"),
              tag + "settled");
        fs::remove_all(stick.root);
    }
    // v. #412: only the Pioneer folder moved in Browse, onto the path of the
    //    Engine playlist it is paired with: the pairing goes along, and no
    //    twin of its tracks is offered. In one library, then the other.
    //    With the name first (Engine's is "A/Box"), then the place. Put
    //    back where it was. Moved elsewhere, it keeps Engine's path (#421).
    for (const std::string way : {"both at once", "one library first", "name first", "put back", "elsewhere"}) {
        const std::string tag = "v (" + way + "): ";
        CrateStick stick(pdbFixtures, olFixture, "lands", Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        stick.makeBoth("", "A", true);
        (void)stick.save(stick.follow(crate));
        check(stick.pairs().size() == 2, tag + "paired");
        const auto put = [&](const std::shared_ptr<PendingChange> &change, const std::string &what) {
            const auto result = stick.save(change);
            check(result.error.isEmpty() && result.appliedIds.size() == 1, tag + what + ": " + result.error.toStdString());
        };
        const auto moveIn = [&](const std::vector<std::string> &from, const std::vector<std::string> &into,
                                const QStringList &libraries) {
            put(std::make_shared<MovePlaylistChange>(pathToQString(stick.pioneer), pathToQString(stick.engine), from, into,
                                                     std::string(), libraries),
                "moved");
        };
        std::vector<std::string> ends = {"A", "Crate"};
        std::string enginePath = "A/Crate";
        if (way == "put back") {
            // Moved by rekordbox, where no pairing is kept or dropped.
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
            const auto tree = rows.playlistTree();
            assert(rows.movePlaylist(CrateStick::idIn(tree, 0, "Crate"), CrateStick::idIn(tree, 0, "A")));
            assert(rows.commit());
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(stick.pioneer));
            const auto olTree = w.playlistTree();
            assert(w.movePlaylistUnder(CrateStick::idIn(olTree, 0, "Crate"), CrateStick::idIn(olTree, 0, "A")));
            ends = crate;
            enginePath = "Crate";
        } else if (way != "elsewhere") {
            stick.moveInEngine("Crate", "A");
        }
        if (way == "put back") {
            moveIn({"A", "Crate"}, {}, stick.pioneerFormats());
        } else if (way == "one library first") {
            moveIn(crate, {"A"}, {QStringLiteral("rekordbox")});
            check(stick.pairs().size() == 2, tag + "both pairings after the first");
            moveIn(crate, {"A"}, {QStringLiteral("onelibrary")});
        } else if (way == "name first") {
            {
                auto db = djinterop::engine::load_database(pathToUtf8(stick.engine));
                db.root_playlist_by_name("A")->sub_playlist_by_name("Crate")->set_name("Box");
            }
            put(std::make_shared<RenameFolderChange>(pathToQString(stick.pioneer), pathToQString(stick.engine), crate, "Box",
                                                     stick.pioneerFormats()),
                "renamed");
            moveIn({"Box"}, {"A"}, stick.pioneerFormats());
            ends = {"A", "Box"};
            enginePath = "A/Box";
        } else {
            moveIn(crate, {"A"}, stick.pioneerFormats());
        }
        const auto pairs = stick.pairs();
        if (way == "elsewhere") {
            check(pairs.size() == 2 && std::all_of(pairs.begin(), pairs.end(), [](const auto &p) { return p.enginePath == "Crate"; }),
                  tag + "both paired with Engine's Crate still");
            check(stick.moved().size() == 1, tag + "told as moved");
        } else {
            check(pairs.size() == 2 && std::all_of(pairs.begin(), pairs.end(),
                                                   [&](const auto &p) { return p.enginePath == enginePath; }),
                  tag + "both paired with " + enginePath);
            auto twin = ends;
            twin.push_back(ends.back() + " tracks");
            check(!stick.followFrom(twin, "rekordbox") && !stick.followFrom(twin, "onelibrary"), tag + "no twin offered");
            check(!stick.followFrom(ends, "engine") && !stick.followFrom(ends, "rekordbox"), tag + "no difference");
            check(stick.conflicts().empty(), tag + "no conflict");
        }
        fs::remove_all(stick.root);
    }
    // w. #412: Engine's database cannot be read. A move that does not write
    //    it goes through all the same, and no pairing is followed.
    {
        const std::string tag = "w: ";
        CrateStick stick(pdbFixtures, olFixture, "lands-unread", Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        stick.makeBoth("", "A", true);
        (void)stick.save(stick.follow(crate));
        check(stick.pairs().size() == 2, tag + "paired");
        std::ofstream(stick.engine / "Database2" / "m.db", std::ios::binary | std::ios::trunc) << "not a database";
        const auto result = stick.save(std::make_shared<MovePlaylistChange>(
            pathToQString(stick.pioneer), pathToQString(stick.engine), crate, std::vector<std::string>{"A"}, std::string(),
            stick.pioneerFormats()));
        check(result.error.isEmpty() && result.appliedIds.size() == 1, tag + "moved: " + result.error.toStdString());
        check(stick.pairs().size() == 2, tag + "the pairings as they were");
        fs::remove_all(stick.root);
    }
    // u. #411: Engine has a playlist at the child's own path. Its
    //    difference has no row, so the conflict names it, and says so when
    //    its tracks are not the child's.
    for (const bool same : {true, false}) {
        const std::string tag = same ? "u (same tracks): " : "u (other tracks): ";
        CrateStick stick(pdbFixtures, olFixture, "at_child", Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        (void)stick.save(stick.follow(crate));
        stick.renameChild("Mine");
        stick.addToChild("Mine", "a03.mp3", A03);
        {
            auto db = djinterop::engine::load_database(pathToUtf8(stick.engine));
            auto mine = db.root_playlist_by_name("Crate")->create_sub_playlist("Mine");
            for (const char *f : same ? std::vector<const char *>{A01, A02, A03} : std::vector<const char *>{A01, A02}) {
                mine.add_track_back(db.tracks_by_relative_path(std::string("../Contents/") + f).front());  // narrow-ok: ASCII fixture name, as Engine stores it
            }
        }
        const auto conflicts = stick.conflicts();
        const QString said = same ? QStringLiteral("Engine DJ also has a playlist \"Crate/Mine\", with the same tracks.")
                                  : QStringLiteral("Engine DJ also has a playlist \"Crate/Mine\", and its tracks differ.");
        check(conflicts.size() == 1 && conflicts.front().text.contains(said),
              tag + (conflicts.empty() ? std::string("no conflict") : conflicts.front().text.toStdString()));
        fs::remove_all(stick.root);
    }
    // b. No export.pdb: the same in OneLibrary alone.
    {
        CrateStick stick(pdbFixtures, olFixture, "onelibrary", Has::Folder, /*pdb=*/false);
        stick.makeBoth("Crate", "Inner", false);
        check((stick.saysTracksChild(crate) == std::vector<std::string>{"onelibrary"}), "b: said before Save");
        const auto result = stick.save(stick.follow(crate));
        check(result.error.isEmpty() && result.appliedIds.size() == 1, "b: the save stands: " + result.error.toStdString());
        is(stick.inOneLibrary(), made, "b: OneLibrary");
        fs::remove_all(stick.root);
    }
    // c. Not there at all: the folder is made, not a playlist, so Inner can
    //    go into it.
    {
        CrateStick stick(pdbFixtures, olFixture, "nothing", Has::Nothing);
        check((stick.saysTracksChild(crate) == std::vector<std::string>{"rekordbox", "onelibrary"}),
              "c: said before Save");
        const auto result = stick.save(stick.follow(crate));
        check(result.error.isEmpty(), "c: the save stands: " + result.error.toStdString());
        const Children alone{{"Crate tracks", 2}, {"(itself)", 0}};
        is(stick.inPdb(), alone, "c: export.pdb");
        is(stick.inOneLibrary(), alone, "c: OneLibrary");
        const auto change = stick.follow(inner);
        assert(change && "Inner is in Engine only");
        check(stick.saysTracksChild(inner).empty(), "c: Inner is a playlist as it is, nothing said");
        const auto second = stick.save(change);
        check(second.error.isEmpty(), "c: Inner goes into it: " + second.error.toStdString());
        const Children whole{{"Crate tracks", 2}, {"Inner", 1}, {"(itself)", 0}};
        is(stick.inPdb(), whole, "c: export.pdb with Inner");
        is(stick.inOneLibrary(), whole, "c: OneLibrary with Inner");
        fs::remove_all(stick.root);
    }
    // d. The folder holds a "Crate tracks" Seabass did not make, in
    //    OneLibrary only: refused, and rekordbox's is not touched either.
    {
        CrateStick stick(pdbFixtures, olFixture, "foreign", Has::Folder);
        infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer)).createPlaylist("Crate", "Crate tracks", false);
        const std::string before = stick.bytesOf(stick.pdbFile());
        const auto result = stick.save(stick.follow(crate));
        check(result.error.contains(QStringLiteral("that Seabass did not make")), "d: refused: " + result.error.toStdString());
        check(stick.bytesOf(stick.pdbFile()) == before, "d: export.pdb untouched");
        is(stick.inOneLibrary(), Children{{"Crate tracks", 0}, {"(itself)", 0}}, "d: OneLibrary untouched");
        check(!fs::exists(stick.pairsFile()), "d: nothing paired");
        fs::remove_all(stick.root);
    }
    // e. A plain playlist "Crate" on the Pioneer side: Inner cannot go into
    //    it, said in plain words.
    for (const bool withPdb : {true, false}) {
        CrateStick stick(pdbFixtures, olFixture, "playlist", Has::Playlist, withPdb);
        check(stick.saysTracksChild(crate).empty() && stick.saysTracksChild(inner).empty(), "e: nothing said");
        const auto result = stick.save(stick.follow(inner));
        check(result.error.contains(QStringLiteral("\"Crate\" is a playlist, and a playlist there cannot hold another one")),
              "e: refused: " + result.error.toStdString());
        is(stick.inOneLibrary(), Children{{"(playlist)", 0}, {"(itself)", 0}}, "e: OneLibrary untouched");
        fs::remove_all(stick.root);
    }
    // f. "Crate tracks" deleted on the Pioneer side since: matching Engine
    //    makes it again (an add does not, playlist_edit_changes_test 13d).
    {
        CrateStick stick(pdbFixtures, olFixture, "deleted", Has::Folder);
        stick.makeBoth("Crate", "Inner", false);
        (void)stick.save(stick.follow(crate));
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
            const auto tree = rows.playlistTree();
            const std::uint32_t child = CrateStick::idIn(tree, CrateStick::idIn(tree, 0, "Crate"), "Crate tracks");
            check(child != 0, "f: there to delete");
            if (child != 0) {
                rows.deletePlaylist(child);
                assert(rows.commit());
                infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer)).deletePlaylist("Crate/Crate tracks");
            }
        }
        const auto change = stick.follow(crate);
        assert(change && "the tracks are in Engine only again");
        check((stick.saysTracksChild(crate) == std::vector<std::string>{"rekordbox", "onelibrary"}),
              "f: said before Save");
        const auto result = stick.save(change);
        check(result.error.isEmpty(), "f: the save stands: " + result.error.toStdString());
        is(stick.inPdb(), made, "f: export.pdb");
        is(stick.inOneLibrary(), made, "f: OneLibrary");
        check(stick.follow(crate) == nullptr, "f: the next scan finds no difference");
        fs::remove_all(stick.root);
    }
    // g. A 1.0.x stick: a released build listed tracks against
    //    OneLibrary's folder "Crate" (a02, which Engine's Crate has, and
    //    a03, which it has not). The scan shows the folder as a playlist;
    //    matching Engine moves a02 into "Crate tracks", takes a03 off, adds
    //    a01, and leaves nothing against the folder. Undo takes it back.
    for (const bool withPdb : {true, false}) {
        const std::string tag = withPdb ? "g (with export.pdb): " : "g (OneLibrary alone): ";
        CrateStick stick(pdbFixtures, olFixture, withPdb ? "oldrows" : "oldrows_ol", Has::Folder, withPdb);
        stick.makeBoth("Crate", "Inner", false);
        {
            namespace ol = infrastructure::onelibrary;
            const std::string pioneerText = pathToUtf8(stick.pioneer);
            ol::OneLibraryCueWriter w(pioneerText);
            const auto a02 = w.contentIdsForFile(pathToUtf8(stick.root / "Contents" / A02));
            const auto a03 = w.contentIdsForFile(pathToUtf8(stick.root / "Contents" / A03));
            assert(!a02.empty() && !a03.empty());
            const std::string db = ol::OneLibraryCueWriter::dbPathFor(pioneerText);
            ol::SqlCipherLibrary lib;
            ol::SqlCipherDb conn(lib, db, /*readOnly=*/false);
            conn.exec(ol::oneLibraryKeyPragma(db));
            int seq = 1;
            for (const auto id : {a02.front(), a03.front()}) {
                conn.exec("INSERT INTO playlist_content (content_id, playlist_id, sequenceNo) SELECT " + std::to_string(id)
                          + ", playlist_id, " + std::to_string(seq++)
                          + " FROM playlist WHERE name = 'Crate' AND coalesce(playlist_id_parent, 0) = 0");
            }
        }
        is(stick.inOneLibrary(), Children{{"Inner", 0}, {"(itself)", 2}}, tag + "planted");
        const bool pairedBefore = fs::exists(stick.pairsFile());
        const std::string pairsBefore = pairedBefore ? stick.bytesOf(stick.pairsFile()) : std::string();
        const auto change = stick.follow(crate);
        assert(change && "the folder's rows differ from Engine's Crate");
        const auto says = stick.saysTracksChild(crate);
        check(std::find(says.begin(), says.end(), "onelibrary") != says.end(), tag + "OneLibrary said before Save");
        const auto result = stick.save(change);
        check(result.error.isEmpty() && result.appliedIds.size() == 1, tag + "the save stands: " + result.error.toStdString());
        is(stick.inOneLibrary(), made, tag + "OneLibrary");
        check(fs::exists(stick.pairsFile()), tag + "paired on the stick");
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(stick.pioneer));
            std::vector<std::int64_t> order;
            for (const auto &[content, unused] : w.playlistContent("Crate/Crate tracks")) {
                order.push_back(content);
            }
            const auto a02 = w.contentIdsForFile(pathToUtf8(stick.root / "Contents" / A02));
            const auto a01 = w.contentIdsForFile(pathToUtf8(stick.root / "Contents" / A01));
            check((order == std::vector<std::int64_t>{a02.front(), a01.front()}), tag + "in Engine's order");
        }
        if (withPdb) {
            is(stick.inPdb(), made, tag + "export.pdb");
        }
        check(stick.follow(crate) == nullptr, tag + "the next scan finds no difference");
        const auto undone = stick.save(std::make_shared<RestoreBackupsChange>(result.backups));
        check(undone.error.isEmpty(), tag + "Undo");
        is(stick.inOneLibrary(), Children{{"Inner", 0}, {"(itself)", 2}}, tag + "Undo puts the rows back");
        check(fs::exists(stick.pairsFile()) == pairedBefore
                  && (!pairedBefore || stick.bytesOf(stick.pairsFile()) == pairsBefore),
              tag + "Undo takes the pairing back too");
        fs::remove_all(stick.root);
    }
    if (failed == 0) {
        std::cout << "case 11 (Follow Engine puts the tracks of a playlist that holds playlists into the folder's "
                     "\"<name> tracks\", or refuses) OK\n";
    }
    return failed;
}

}  // namespace

// #411. A place the folder "Crate", its child and Engine's playlist can have
// got to since they were paired, and what is to come of it, written down
// here for each and not asked of the code.
struct ChildState
{
    std::string folder;
    std::string child;  // "rekordbox": renamed in rekordbox only
    // Beside Crate's two tracks: "one more", "three more"; or "nothing".
    std::string holds;
    std::string engine;
    // The Engine path the pairing names once the folder was moved (into A,
    // or out of it); empty where Seabass can tell the child.
    std::string afterMove;
    // The same once Browse renamed the folder "Case" on the Pioneer side.
    std::string afterRename;
    // The saves, by how they end, that make a second copy all the same, and
    // how many playlists with Crate's two tracks each library has then.
    struct Known
    {
        std::string ends;
        std::map<std::string, int> copies;
    };
    std::vector<Known> known = {};
};

// With a second copy in both Pioneer libraries: how many playlists hold
// Crate's two tracks then (rekordbox's own Q1 is one). The child holds them
// itself, or holds nothing.
const std::map<std::string, int> OneMore{{"engine", 1}, {"onelibrary", 2}, {"rekordbox", 3}};
const std::map<std::string, int> OneMoreOfNothing{{"engine", 1}, {"onelibrary", 1}, {"rekordbox", 2}};

const std::vector<ChildState> ChildStates = {
    // The child has the name Seabass gave it.
    {"same", "same", "one more", "same", "", ""},
    {"same", "same", "one more", "renamed", "", ""},
    {"same", "same", "one more", "moved", "", ""},
    {"same", "same", "one more", "gone", "", ""},
    {"same", "same", "one more", "another there", "", ""},
    {"same", "same", "one more", "gone, another there", "", ""},
    {"same", "same", "one more", "gone, another where the folder goes", "", ""},
    {"moved", "same", "one more", "same", "", ""},
    {"moved", "same", "one more", "renamed", "", ""},
    {"moved", "same", "one more", "moved", "", ""},
    {"moved", "same", "one more", "gone", "", ""},
    {"moved", "same", "one more", "another there", "", ""},
    // The folder is elsewhere, and nothing of Engine's says it is that one.
    {"renamed", "same", "one more", "gone", "", ""},
    {"renamed", "renamed", "one more", "gone", "", ""},
    {"moved", "renamed", "one more", "gone", "", ""},
    // Engine's Crate holds most of the child wherever it is: the pairing
    // names it still. It goes along only to where Engine has it too.
    {"same", "renamed", "one more", "same", "Crate", "Crate"},
    {"same", "renamed", "one more", "renamed", "Crate", "Crate"},
    {"same", "renamed", "one more", "moved", "A/Crate", "Crate"},
    {"same", "renamed", "one more", "another there", "Crate", "Crate"},
    {"same", "rekordbox", "one more", "same", "Crate", "Crate"},
    {"same", "rekordbox", "one more", "renamed", "Crate", "Crate"},
    {"same", "rekordbox", "one more", "moved", "A/Crate", "Crate"},
    {"same", "rekordbox", "one more", "another there", "Crate", "Crate"},
    {"renamed", "same", "one more", "same", "Crate", "Crate"},
    {"renamed", "same", "one more", "renamed", "Crate", "Crate"},
    {"renamed", "same", "one more", "moved", "Crate", "Crate"},
    {"renamed", "same", "one more", "another there", "Crate", "Crate"},
    {"renamed", "renamed", "one more", "same", "Crate", "Crate"},
    {"renamed", "renamed", "one more", "renamed", "Crate", "Crate"},
    {"renamed", "renamed", "one more", "moved", "Crate", "Crate"},
    {"renamed", "renamed", "one more", "another there", "Crate", "Crate"},
    {"moved", "renamed", "one more", "same", "Crate", "Crate"},
    {"moved", "renamed", "one more", "renamed", "Crate", "Crate"},
    {"moved", "renamed", "one more", "moved", "Crate", "Crate"},
    {"moved", "renamed", "one more", "another there", "Crate", "Crate"},
    // An Engine library made anew has a Crate with most of the child, under
    // another id: that one is not to be copied a second time either.
    {"same", "renamed", "one more", "made anew", "Crate", "Crate"},
    {"same", "rekordbox", "one more", "made anew", "Crate", "Crate"},
    {"same", "renamed", "one more", "made anew, its id now House", "Crate", "Crate"},
    {"same", "rekordbox", "one more", "made anew, its id now House", "Crate", "Crate"},
    // OneLibrary's pairing has the new id already, rekordbox's the old one.
    {"same", "rekordbox", "one more", "made anew, OneLibrary follows it", "Crate", "Crate"},
    // Nothing of Engine's would speak for the child at the folder's new
    // place: the path goes along.
    {"same", "renamed", "one more", "gone", "A/Crate", "Case"},
    {"same", "renamed", "one more", "gone, its id now House", "A/Crate", "Case"},
    {"same", "renamed", "one more", "gone, another there", "A/Crate", "Case"},
    {"same", "renamed", "one more", "gone, another where the folder goes", "A/Crate", "Case"},
    {"same", "rekordbox", "one more", "gone", "A/Crate", "Case"},
    {"same", "rekordbox", "one more", "gone, its id now House", "A/Crate", "Case"},
    {"same", "rekordbox", "one more", "gone, another there", "A/Crate", "Case"},
    {"same", "rekordbox", "one more", "gone, another where the folder goes", "A/Crate", "Case"},
    {"same", "renamed", "three more", "same", "A/Crate", "Case"},
    {"same", "renamed", "three more", "moved", "A/Crate", "Case"},
    {"same", "renamed", "three more", "gone", "A/Crate", "Case"},
    {"same", "rekordbox", "three more", "same", "A/Crate", "Case"},
    {"same", "renamed", "nothing", "same", "A/Crate", "Case"},
    {"same", "renamed", "nothing", "gone", "A/Crate", "Case"},
    {"same", "rekordbox", "nothing", "same", "A/Crate", "Case"},
    // As these, with a second copy that is known. Less than half of the child
    // is in Engine's list of that name, so nothing says that list is the
    // paired one, and it has a row of its own. The copy comes only from
    // following that row. To refuse the move until the question is answered
    // gains nothing: once it is, the pairing goes with the move, as every
    // clear one does (#361), and the same row makes the same copy.
    {"same", "renamed", "three more", "made anew", "A/Crate", "Case",
     {{"move the folder, then follow engine for Crate", OneMore},
      {"rename the folder, then follow engine for Crate", OneMore}}},
    {"same", "renamed", "three more", "made anew, its id now House", "A/Crate", "Case",
     {{"move the folder, then follow engine for Crate", OneMore},
      {"rename the folder, then follow engine for Crate", OneMore}}},
    {"same", "rekordbox", "three more", "made anew", "A/Crate", "Case",
     {{"move the folder, then follow engine for Crate", OneMore},
      {"rename the folder, then follow engine for Crate", OneMore}}},
    {"same", "rekordbox", "three more", "made anew, OneLibrary follows it", "A/Crate", "Case",
     {{"move the folder, then follow engine for Crate", OneMore},
      {"rename the folder, then follow engine for Crate", OneMore}}},
    {"same", "renamed", "nothing", "made anew", "A/Crate", "Case",
     {{"move the folder, then follow engine for Crate", OneMoreOfNothing},
      {"rename the folder, then follow engine for Crate", OneMoreOfNothing}}},
    // Without any move: the paired playlist by its id alone, under another
    // name. Not believed, a new Engine library gives an id anew, and not
    // offered as a playlist of its own either (#420).
    {"same", "renamed", "three more", "renamed", "A/Crate", "Case"},
    {"same", "rekordbox", "three more", "renamed", "A/Crate", "Case"},
    {"same", "renamed", "nothing", "renamed", "A/Crate", "Case"},
    {"same", "rekordbox", "nothing", "renamed", "A/Crate", "Case"},
    {"same", "renamed", "three more", "another there", "A/Crate", "Case"},
    {"same", "rekordbox", "three more", "another there", "A/Crate", "Case"},
    {"same", "renamed", "nothing", "another there", "A/Crate", "Case"},
    // All of the child's tracks are in the playlist where the folder goes:
    // there it passes for that one's.
    {"same", "renamed", "one more", "gone, another with all where the folder goes", "A/Crate", "Case"},
    // The paired playlist is where it was, and the one where the folder goes
    // is another, with all of the child's tracks among many more.
    {"same", "renamed", "three more", "same, another with all where the folder goes", "A/Crate", "Case"},
    {"same", "rekordbox", "three more", "same, another with all where the folder goes", "A/Crate", "Case"},
};

std::string nameOf(const ChildState &state)
{
    return "folder " + state.folder + ", child " + state.child + ", holds " + state.holds + ", Engine's " + state.engine;
}

// Where the folder is in it, top level first.
std::vector<std::string> folderIn(const ChildState &state)
{
    return state.folder == "renamed" ? std::vector<std::string>{"Box"}
        : state.folder == "moved"    ? std::vector<std::string>{"A", "Crate"}
                                     : std::vector<std::string>{"Crate"};
}

// A copy of `base`, "Crate" paired in it, brought into `state`.
CrateStick stickIn(const CrateStick &base, const ChildState &state, const std::string &name)
{
    const std::string &folder = state.folder;
    const std::string &child = state.child;
    const std::string &holds = state.holds;
    // One more of Engine's, in the place of a folder renamed and moved.
    const std::string also = ", and A/Case with all";
    const bool alsoCase = state.engine.ends_with(also);
    const std::string engine = alsoCase ? state.engine.substr(0, state.engine.size() - also.size()) : state.engine;
    const bool oneOnly = child == "rekordbox";
    CrateStick stick(base, name);
    const auto inEngine = [](djinterop::database &db, const char *file) {
        return db.tracks_by_relative_path(std::string("../Contents/") + file).front();  // narrow-ok: ASCII fixture name, as Engine stores it
    };
    // A playlist in A with all of the child's tracks among many more.
    const auto largerWithAll = [&](djinterop::database &db, const std::string &leaf) {
        auto top = db.root_playlist_by_name("A");
        auto other = (top ? *top : db.create_root_playlist("A")).create_sub_playlist(leaf);
        for (const char *file : {A01, A02, A03}) {
            other.add_track_back(inEngine(db, file));
        }
        for (const std::string file : {A04, A05, "x01.mp3", "x02.mp3", "x03.mp3", "x04.mp3", "x05.mp3", "x06.mp3"}) {
            djinterop::track_snapshot t;
            t.relative_path = "../Contents/" + file;
            other.add_track_back(db.create_track(t));
        }
    };
    if (holds == "nothing") {
        stick.takeFromChild("Crate tracks", 1, A01);
        stick.takeFromChild("Crate tracks", 2, A02);
    } else {
        stick.addToChild("Crate tracks", "a03.mp3", A03);
    }
    if (holds == "three more") {
        stick.addToChild("Crate tracks", "a04.mp3", A04);
        stick.addToChild("Crate tracks", "a05.mp3", A05);
    }
    if (child == "renamed") {
        stick.renameChild("Mine");
    } else if (oneOnly) {
        infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
        const auto tree = rows.playlistTree();
        assert(rows.renamePlaylist(CrateStick::idIn(tree, CrateStick::idIn(tree, 0, "Crate"), "Crate tracks"), "Mine"));
        assert(rows.commit());
    }
    if (folder == "renamed") {
        stick.renameFolder("Box");
    } else if (folder == "moved") {
        infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
        const auto tree = rows.playlistTree();
        assert(rows.movePlaylist(CrateStick::idIn(tree, 0, "Crate"), CrateStick::idIn(tree, 0, "A")));
        assert(rows.commit());
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(stick.pioneer));
        const auto olTree = w.playlistTree();
        assert(w.movePlaylistUnder(CrateStick::idIn(olTree, 0, "Crate"), CrateStick::idIn(olTree, 0, "A")));
    }
    const std::vector<std::string> at = folderIn(state);
    if (engine == "moved") {
        stick.moveInEngine("Crate", "A");
    } else if (engine != "same") {
        auto db = djinterop::engine::load_database(pathToUtf8(stick.engine));
        auto crate = *db.root_playlist_by_name("Crate");
        if (engine == "renamed") {
            crate.set_name("Box");
        } else if (engine.starts_with("made anew") || engine == "gone, its id now House") {
            if (engine.ends_with("House")) {
                crate.set_name("House");
                crate.clear_tracks();
            } else {
                db.remove_playlist(crate);
            }
            if (engine.starts_with("made anew")) {
                auto anew = db.create_root_playlist("Crate");
                anew.add_track_back(inEngine(db, A02));
                anew.add_track_back(inEngine(db, A01));
            }
        } else if (engine.ends_with("another with all where the folder goes") && !engine.starts_with("gone")) {
            if (engine.starts_with("renamed")) {
                crate.set_name("Old");
            }
            largerWithAll(db, "Crate");
        } else if (engine.starts_with("gone")) {
            db.remove_playlist(crate);
            if (engine != "gone") {
                auto other = engine == "gone, another there" ? db.create_root_playlist("Crate")
                                                             : db.create_root_playlist("A").create_sub_playlist("Crate");
                other.add_track_back(inEngine(db, A03));
                if (engine == "gone, another with all where the folder goes") {
                    other.add_track_back(inEngine(db, A01));
                    other.add_track_back(inEngine(db, A02));
                }
            }
        } else {
            if (folder == "same") {
                crate.set_name("Old");
            }
            auto other = folder == "moved" ? db.create_root_playlist("A").create_sub_playlist("Crate")
                                           : db.create_root_playlist(at.front());
            other.add_track_back(inEngine(db, A03));
        }
    }
    if (engine.starts_with("made anew")) {
        std::int64_t anew = 0;
        for (const auto &list : infrastructure::engine::listEnginePlaylists(pathToUtf8(stick.engine))) {
            anew = list.path == "Crate" ? list.id : anew;
        }
        auto pairs = stick.pairs();
        assert(anew != 0 && pairs.size() == 2 && pairs.front().engineId != anew);
        if (engine.ends_with("OneLibrary follows it")) {
            for (auto &p : pairs) {
                p.engineId = p.format == "onelibrary" ? anew : p.engineId;
            }
            std::string error;
            const bool written = infrastructure::local::writePlaylistTracksChildren(stick.root, pairs, [](const std::string &) {}, &error);
            assert(written && error.empty());
            (void)written;
        }
    }
    if (alsoCase) {
        auto db = djinterop::engine::load_database(pathToUtf8(stick.engine));
        largerWithAll(db, "Case");
    }
    if (folder == "same") {
        // A place for Engine's paired one to be moved to, alone.
        auto db = djinterop::engine::load_database(pathToUtf8(stick.engine));
        if (!db.root_playlist_by_name("A")) {
            (void)db.create_root_playlist("A");
        }
    }
    return stick;
}

// While Seabass cannot tell the child, nothing it can save, whichever row
// or page asks, drops the pairing, makes a second copy of Crate's tracks in
// any library or changes the tracks of a playlist it does not name; nor
// does the save after that. Part `part` of `parts`, to run side by side.
int unclearChildStates(const fs::path &pdbFixtures, const fs::path &olFixture, std::size_t part, std::size_t parts)
{
    int failures = 0;
    CrateStick base(pdbFixtures, olFixture, "states_base", CrateStick::Pioneer::Folder);
    base.makeBoth("Crate", "Inner", false);
    base.makeBoth("", "A", true);
    const auto first = base.save(base.follow({"Crate"}));
    if (!first.error.isEmpty() || base.pairs().size() != 2) {
        std::cout << "FAILED: the pairing is made: " << first.error.toStdString() << "\n";
        return 1;
    }
    int unclearStates = 0;
    int clearStates = 0;
    int saves = 0;
    int folderMoves = 0;
    int undos = 0;
    for (std::size_t n = part; n < ChildStates.size(); n += parts) {
        const auto &[folder, child, holds, engine, afterMove, afterRename, known] = ChildStates[n];
        const bool oneOnly = child == "rekordbox";
        const std::string state = nameOf(ChildStates[n]);
        const CrateStick stick = stickIn(base, ChildStates[n], "states");
        const std::vector<std::string> at = folderIn(ChildStates[n]);
        if (stick.conflicts().empty() != afterMove.empty()) {
            ++failures;
            std::cout << "FAILED " << state << ": the child is " << (afterMove.empty() ? "not told" : "told") << "\n";
        }
        if (stick.conflicts().empty()) {
            ++clearStates;
            fs::remove_all(stick.root);
            continue;
        }
        ++unclearStates;
        // The pairings that cannot be told: a clear one may follow
        // its folder, or be dropped with it.
        auto pairsBefore = stick.pairs();
        if (oneOnly) {
            std::erase_if(pairsBefore, [](const auto &p) { return p.format != "rekordbox"; });
        }
        // Why, in a refused Follow: the same as in the conflict, whichever
        // library it names first. What to do is only in the conflict.
        const auto reasonIn = [](QString text) {
            const auto at = text.indexOf(QStringLiteral("Seabass cannot tell it is still that playlist: "));
            const auto end = std::max(text.indexOf(QStringLiteral(" So it changes neither.")), text.indexOf(QStringLiteral(" So nothing was changed.")));
            return at < 0 || end < at ? QString() : text.mid(at, end - at);
        };
        std::set<QString> reasons;
        for (const auto &conflict : stick.conflicts()) {
            reasons.insert(reasonIn(conflict.text));
        }
        int follows = 0;
        std::set<std::string> knownSeen;
        const auto copiesBefore = stick.copiesOfCrate();
        // Every follow, and Browse's own: the folder moved, a track
        // added to the playlist at its path, a playlist deleted.
        const auto acts = [&](const CrateStick &s) {
            auto all = s.everyFollow();
            all.push_back({"move the folder", s.moveFolder(at, at.size() == 1 ? std::vector<std::string>{"A"}
                                                                              : std::vector<std::string>{})});
            const std::string path = at.size() == 1 ? at.front() : at.front() + "/" + at.back();
            all.push_back({"rename the folder", s.renameFolderInBrowse(at, "Case", s.pioneerFormats())});
            all.push_back({"rename the folder, Engine's too",
                           s.renameFolderInBrowse(at, "Case", s.pioneerFormats() << QStringLiteral("engine"))});
            // Engine's paired playlist alone, the folder left where it is
            // (#420): by its id, whatever it is called now.
            const std::string engineAt = pathToUtf8(s.engine);
            for (const auto &list : infrastructure::engine::listEnginePlaylists(engineAt)) {
                const QStringList alone{QStringLiteral("engine")};
                if (list.id != s.pairs().front().engineId) {
                    continue;
                }
                all.push_back({"rename Engine's alone", s.renameInBrowse(list.titles, "Party", alone)});
                if (list.titles.size() > 1) {
                    all.push_back({"move Engine's alone",
                                   std::make_shared<MovePlaylistChange>(pathToQString(s.pioneer), pathToQString(s.engine), list.titles,
                                                                        std::vector<std::string>{}, std::string(), alone)});
                } else if (s.enginePaths().contains("A") && !s.enginePaths().contains("A/" + list.titles.front())) {
                    all.push_back({"move Engine's alone",
                                   std::make_shared<MovePlaylistChange>(pathToQString(s.pioneer), pathToQString(s.engine), list.titles,
                                                                        std::vector<std::string>{"A"}, std::string(), alone)});
                }
            }
            if (s.enginePaths().contains(path)) {
                all.push_back({"add a track to " + path,
                               std::make_shared<AddToPlaylistChange>(
                                   pathToQString(s.pioneer), pathToQString(s.engine), path,
                                   pathToUtf8(s.root / "Contents" / A03), QStringLiteral("a03"),
                                   s.pioneerFormats() << QStringLiteral("engine"))});
            }
            // Deleted everywhere, by its path, as a row's button does.
            for (const auto &[engineList, holds] : s.enginePaths()) {
                if (engineList == path || engineList == "Crate" || engineList == "Old") {
                    all.push_back({"delete " + engineList,
                                   std::make_shared<DeletePlaylistChange>(
                                       pathToQString(s.pioneer), pathToQString(s.engine), engineList,
                                       s.pioneerFormats() << QStringLiteral("engine"))});
                }
            }
            return all;
        };
        // Whether the save landed; what it must not have done. The
        // first one makes no copy at all. After it the child may be
        // told (its folder moved, Engine's playlist gone), and the
        // library without a copy may then get its one.
        std::vector<UndoableBackup> undoOfLast;
        // The accepted one: nothing of Engine's says that the playlist where
        // the folder goes is not the paired one.
        const bool passesAfterMove = engine == "gone, another with all where the folder goes";
        const auto run = [&](const CrateStick &s, const std::shared_ptr<PendingChange> &change, const std::string &what,
                             int mayHave) {
            const auto heldBefore = s.everyPlaylist();
            const auto pairedBefore = s.pairs();
            const std::string act = what.substr(what.rfind(", then ") == std::string::npos ? 0 : what.rfind(", then ") + 7);
            const bool deletes = act.starts_with("delete ");
            const std::string named = deletes ? act.substr(7)
                : act.starts_with("follow ") ? act.substr(act.find(" for ") + 5)
                : act.starts_with("add a track to ") ? act.substr(15)
                                                     : std::string();
            std::map<std::string, std::multiset<std::string>> namedBefore;
            for (const std::string format : {"rekordbox", "onelibrary", "engine"}) {
                namedBefore[format] = named.empty() ? std::multiset<std::string>() : s.heldAt(format, named, pairedBefore);
            }
            const auto result = s.save(change);
            undoOfLast = result.backups;
            ++saves;
            const auto pairs = s.pairs();
            const bool kept = std::all_of(pairsBefore.begin(), pairsBefore.end(), [&](const auto &p) {
                return std::any_of(pairs.begin(), pairs.end(), [&](const auto &now) {
                    return now.format == p.format && now.folderId == p.folderId && now.childId == p.childId;
                });
            });
            auto copies = s.copiesOfCrate();
            // Engine's other playlist, asked for by its own row, is no copy.
            if (engine.ends_with("another with all where the folder goes") && what.find("follow engine for A/Crate") != std::string::npos) {
                --copies["rekordbox"];
                --copies["onelibrary"];
            }
            const bool noSecond = std::all_of(copies.begin(), copies.end(),
                                              [&](const auto &c) { return c.second <= std::max(copiesBefore.at(c.first), mayHave); });
            const auto knownOne = std::find_if(known.begin(), known.end(), [&](const auto &k) {
                return what.ends_with(k.ends) && copies == k.copies;
            });
            const bool isKnown = !noSecond && knownOne != known.end();
            if (isKnown) {
                knownSeen.insert(knownOne->ends);
            }
            // What the act names is its own, with the child of a folder that
            // has the name Seabass gave it; every other playlist is there
            // still, with its tracks.
            const auto heldNow = s.everyPlaylist();
            bool untouched = true;
            for (const auto &[id, was] : heldBefore) {
                const auto now = heldNow.find(id);
                if (!named.empty()
                    && (was.path == named || was.path == named + "/" + named.substr(named.rfind('/') + 1) + " tracks" || (deletes && was.path.starts_with(named + "/")))) {
                    continue;
                }
                if (now == heldNow.end() || now->second.tracks != was.tracks) {
                    untouched = false;
                    ++failures;
                    std::cout << "FAILED " << state << ": " << what << ": " << id << " \"" << was.path << "\" had "
                              << was.tracks.size() << " tracks and "
                              << (now == heldNow.end() ? std::string("is gone")
                                                       : "has " + std::to_string(now->second.tracks.size()))
                              << "\n";
                }
            }
            if (!kept || (!noSecond && !isKnown)) {
                ++failures;
                std::cout << "FAILED " << state << ": " << what << (kept ? "" : ": the pairing is dropped")
                          << (noSecond ? "" : ": a second copy of Crate's tracks:");
                for (const auto &[format, count] : copies) {
                    std::cout << " " << format << " " << count;
                }
                std::cout << "\n";
            }
            // What it does name: a Follow leaves its reference as it was and
            // gives every other library that, as far as it knows the tracks;
            // a track added is in each, with all that was there, or left out
            // and said; a deleted playlist is gone, one that holds others is
            // as it was.
            if (!named.empty() && result.error.isEmpty() && !result.appliedIds.empty()) {
                const auto pairsNow = s.pairs();
                const std::string reference = act.starts_with("follow ") ? act.substr(7, act.find(" for ") - 7) : std::string();
                for (const std::string format : {"rekordbox", "onelibrary", "engine"}) {
                    const auto now = s.heldAt(format, named, pairsNow);
                    auto expected = namedBefore.at(reference.empty() ? format : reference);
                    if (deletes) {
                        if (std::none_of(heldBefore.begin(), heldBefore.end(), [&](const auto &h) {
                                return h.first.starts_with(format + " ") && h.second.path.starts_with(named + "/");
                            })) {
                            expected.clear();
                        }
                    } else if (reference.empty()) {
                        const bool saidSo = result.notes.join(QStringLiteral(" "))
                                                .contains(QString::fromStdString(format == "onelibrary" ? "OneLibrary" : format));
                        if (!expected.contains("a03.mp3") && !(now == expected && saidSo)) {
                            expected.insert("a03.mp3");
                        }
                    } else {
                        const auto known = s.files(format);
                        std::erase_if(expected, [&](const std::string &file) { return !known.contains(file); });
                    }
                    if (now != expected) {
                        ++failures;
                        std::cout << "FAILED " << state << ": " << what << ": " << format << " has at \"" << named << "\"";
                        for (const auto &file : now) {
                            std::cout << " " << file;
                        }
                        std::cout << ", not";
                        for (const auto &file : expected) {
                            std::cout << " " << file;
                        }
                        std::cout << " " << result.notes.join(QStringLiteral(" ")).toStdString() << "\n";
                    }
                }
            }
            // Both libraries' pairings, also where only rekordbox's
            // child cannot be told.
            const bool renames = what.starts_with("rename the folder") || what.ends_with(" Engine's alone");
            if (renames && what.find(", then ") == std::string::npos && result.error.isEmpty() && s.conflicts().empty()) {
                ++failures;
                std::cout << "FAILED " << state << ": " << what << ": the child passes for told\n";
            }
            if (what == "move the folder" && s.conflicts().empty() != passesAfterMove) {
                ++failures;
                std::cout << "FAILED " << state << ": " << what << ": the child " << (passesAfterMove ? "is not" : "passes for")
                          << " told\n";
            }
            if (what == "rename the folder"
                && (!result.error.isEmpty() || pairs.size() != 2
                    || !std::all_of(pairs.begin(), pairs.end(), [&](const auto &p) { return p.enginePath == afterRename; }))) {
                ++failures;
                std::cout << "FAILED " << state << ": " << what << ": not two pairings with " << afterRename << ", but";
                for (const auto &p : pairs) {
                    std::cout << " " << p.format << " " << p.enginePath;
                }
                std::cout << " " << result.error.toStdString() << "\n";
            }
            if (what == "move the folder") {
                ++folderMoves;
                if (!result.error.isEmpty() || pairs.size() != 2
                    || !std::all_of(pairs.begin(), pairs.end(), [&](const auto &p) { return p.enginePath == afterMove; })) {
                    ++failures;
                    std::cout << "FAILED " << state << ": " << what << ": not two pairings with " << afterMove << ", but";
                    for (const auto &p : pairs) {
                        std::cout << " " << p.format << " " << p.enginePath;
                    }
                    std::cout << " " << result.error.toStdString() << "\n";
                }
            }
            // "Inner" is another playlist, refused or not for its own reasons.
            if (what.starts_with("follow ") && what.find("/Inner") == std::string::npos && mayHave == 0) {
                ++follows;
                if (!result.error.isEmpty() && !reasons.contains(reasonIn(result.error))) {
                    ++failures;
                    std::cout << "FAILED " << state << ": " << what << " is refused in other words: "
                              << result.error.toStdString() << "\n";
                }
            }
            return kept && noSecond && untouched && result.error.isEmpty() && !result.appliedIds.empty();
        };
        const std::size_t firstActs = acts(stick).size();
        for (std::size_t i = 0; i < firstActs; ++i) {
            // Changes name the stick they were planned on.
            CrateStick once(stick, "states_once");
            const auto change = acts(once)[i];
            const auto heldBefore = once.everyPlaylist();
            const std::string pairsBytes = once.bytesOf(once.pairsFile());
            const bool ran = run(once, change.second, change.first, 0);
            const auto undo = undoOfLast;
            if (!ran) {
                fs::remove_all(once.root);
                continue;
            }
            const std::size_t secondActs = once.everyFollow().size();
            for (std::size_t j = 0; j < secondActs; ++j) {
                CrateStick twice(once, "states_twice");
                const auto then = twice.everyFollow()[j];
                (void)run(twice, then.second, change.first + ", then " + then.first, 1);
                fs::remove_all(twice.root);
            }
            // Undo of the folder's move or rename: its place, its tracks and
            // the pairings as they were.
            if (change.first.starts_with("move the folder") || change.first.starts_with("rename the folder")) {
                ++undos;
                const auto undone = once.save(std::make_shared<RestoreBackupsChange>(undo));
                const auto now = once.everyPlaylist();
                const bool same = now.size() == heldBefore.size()
                    && std::all_of(heldBefore.begin(), heldBefore.end(), [&](const auto &was) {
                           const auto at = now.find(was.first);
                           return at != now.end() && at->second.path == was.second.path && at->second.tracks == was.second.tracks;
                       });
                if (!undone.error.isEmpty() || !same || once.bytesOf(once.pairsFile()) != pairsBytes) {
                    ++failures;
                    std::cout << "FAILED " << state << ": Undo of " << change.first << ": "
                              << (same ? "" : "the playlists are not as they were; ")
                              << (once.bytesOf(once.pairsFile()) == pairsBytes ? "" : "the pairings are not as they were; ")
                              << undone.error.toStdString() << "\n";
                }
            }
            fs::remove_all(once.root);
        }
        for (const auto &k : known) {
            if (knownSeen.contains(k.ends)) {
                continue;
            }
            ++failures;
            std::cout << "FAILED " << state << ": not the known second copies any more from " << k.ends << "\n";
        }
        // Nothing in the child and nothing in Engine: no row at all.
        if ((follows == 0) != (holds == "nothing" && engine == "gone")) {
            ++failures;
            std::cout << "FAILED " << state << ": " << follows << " Follows were tried\n";
        }
        fs::remove_all(stick.root);
    }
    fs::remove_all(base.root);
    std::cout << unclearStates << " states cannot be told, " << clearStates << " can, " << saves << " saves, " << folderMoves
              << " folders moved, " << undos << " undone, " << failures << " wrong\n";
    return failures + (unclearStates == 0 || folderMoves != unclearStates || undos == 0 ? 1 : 0);
}

// #420: what a conflict's text says to do, one act each, as the user does
// it: in Browse by its own changes, or in Engine DJ.
struct AdvisedAct
{
    std::string says;
    // Whether what decides it when Browse stages it says yes. In Engine DJ
    // everything goes but a name that is taken.
    bool accepted = false;
    std::function<QString(const CrateStick &)> act;  // returns the error
};

std::vector<AdvisedAct> actsNamedIn(const CrateStick &stick, const QString &text)
{
    std::vector<AdvisedAct> acts;
    const auto titlesOf = [](const std::string &path) {
        std::vector<std::string> titles;
        for (const QString &t : QString::fromStdString(path).split(QLatin1Char('/'))) {
            titles.push_back(t.toStdString());
        }
        return titles;
    };
    const auto parentOf = [](const std::string &path) { return path.substr(0, path.rfind('/') == std::string::npos ? 0 : path.rfind('/') + 1); };
    const auto leafOf = [&](const std::string &path) { return path.substr(parentOf(path).size()); };
    const auto whereIs = [](const CrateStick &s, const std::string &path) {
        return playlistWhereabouts(pathToQString(s.pioneer), pathToQString(s.engine), path);
    };
    // A rename in Browse, as PlaylistEditController decides it. What is
    // typed has its accents composed (#443), and the name it has is none.
    const auto inBrowse = [&](const std::string &from, const std::string &typed, bool folder) {
        const std::string to = parentOf(typed) + application::composedPathSpelling(leafOf(typed));
        const auto reach = renameReach(pathToQString(stick.pioneer), pathToQString(stick.engine), from, to, titlesOf(from), folder);
        const auto here = whereIs(stick, from);
        const bool accepted = from != to && parentOf(from) == parentOf(to) && !here.having.isEmpty() && here.several.isEmpty()
                              && reach.unreadable.isEmpty() && reach.taken.isEmpty()
                              && (whereIs(stick, to).having.isEmpty() || reach.joinsPaired);
        acts.push_back({"Browse: " + from + " to " + to, accepted, [=](const CrateStick &s) {
                            const QStringList having = whereIs(s, from).having;
                            return s.save(folder ? s.renameFolderInBrowse(titlesOf(from), leafOf(to), having)
                                                 : s.renameInBrowse(titlesOf(from), leafOf(to), having)).error;
                        }});
    };
    const auto inEngineDj = [&](const std::string &path, bool paired, const std::string &to) {
        const auto idIn = [=](const CrateStick &s) {
            std::int64_t id = 0;
            const auto pairs = s.pairs();
            for (const auto &list : infrastructure::engine::listEnginePlaylists(pathToUtf8(s.engine))) {
                const bool isPaired = std::any_of(pairs.begin(), pairs.end(), [&](const auto &p) { return p.engineId == list.id; });
                id = list.path == path && (paired || !isPaired) ? list.id : id;
            }
            return id;
        };
        acts.push_back({"Engine DJ: " + path + " to " + to, idIn(stick) != 0 && !stick.enginePaths().contains(to), [=](const CrateStick &s) {
                            const std::int64_t id = idIn(s);
                            if (parentOf(to) == "A/" && !s.enginePaths().contains("A")) {
                                (void)djinterop::engine::load_database(pathToUtf8(s.engine)).create_root_playlist("A");
                            }
                            return infrastructure::engine::renameEnginePlaylistById(pathToUtf8(s.engine), id, titlesOf(to))
                                       ? QString() : QStringLiteral("not renamed");
                        }});
    };
    const auto each = [](const QString &in, const char *pattern, const std::function<void(const std::string &, const std::string &)> &then) {
        for (auto m = QRegularExpression(QString::fromUtf8(pattern)).globalMatch(in); m.hasNext();) {
            const auto match = m.next();
            then(match.captured(1).toStdString(), match.captured(2).toStdString());
        }
    };
    for (const QString &one : text.split(QStringLiteral("\n\n"))) {
        std::string folder;
        each(one, R"x(the folder "([^"]+)" holds )x", [&](const auto &f, const auto &) { folder = f; });
        each(one, R"x(give the folder "([^"]+)" and "([^"]+)" in Engine DJ the same name in Browse)x", [&](const auto &f, const auto &e) {
            inBrowse(f, e, true);
            inBrowse(e, f, whereIs(stick, e).holdingOthers.contains(QStringLiteral("engine")));
        });
        each(one, R"x(open Rename for the folder "([^"]+)" in Browse and confirm the name as it is)x",
             [&](const auto &f, const auto &) { inBrowse(f, f, true); });
        each(one, R"x(open Rename for "([^"]+)" of Engine DJ in Browse and confirm the name as it is)x", [&](const auto &e, const auto &) {
            inBrowse(e, e, whereIs(stick, e).holdingOthers.contains(QStringLiteral("engine")));
        });
        each(one, R"x(give "([^"]+)" the name and place of the folder "([^"]+)" in Engine DJ)x",
             [&](const auto &e, const auto &f) { inEngineDj(e, true, f); });
        each(one, R"x(rename the other "([^"]+)" in Engine DJ to a name nothing else has)x",
             [&](const auto &e, const auto &) { inEngineDj(e, false, parentOf(e) + "Nothing Else"); });
        each(one, R"x(rename the other playlist "([^"]+)" in Browse to a name nothing else has)x",
             [&](const auto &p, const auto &) { inBrowse(p, parentOf(p) + "Nothing Else", false); });
        // Either of them: the person sees both, and Seabass which is which
        // once their names differ (#443).
        each(one, R"x(rename one of the playlists "([^"]+)" in (rekordbox) to a name nothing else has)x", [&](const auto &p, const auto &) {
            const std::string leaf = leafOf(p);
            for (const std::size_t which : {std::size_t{0}, std::size_t{1}}) {
                acts.push_back({"rekordbox: " + p + " (" + std::to_string(which + 1) + ") to another name", parentOf(p) == "Crate/",
                                [=](const CrateStick &s) { return s.renameTwinInCrate(leaf, which, "Told Apart"); }});
            }
        });
        each(one, R"x(rename "([^"]+)" to "([^"]+)" in Browse)x",
             [&](const auto &from, const auto &to) { inBrowse(folder + "/" + from, folder + "/" + to, false); });
    }
    return acts;
}

// Every way the conflicts' texts name is one that is accepted, and done one
// after the other each way ends without a conflict. `steps` counts them.
int followTheAdvice(const CrateStick &stick, const std::string &state, int depth, int &steps)
{
    const auto conflicts = stick.conflicts();
    if (conflicts.empty()) {
        return 0;
    }
    if (depth == 6) {
        std::cout << "FAILED " << state << ": no end to it\n";
        return 1;
    }
    int failures = 0;
    const QString text = conflicts.front().text;
    const auto acts = actsNamedIn(stick, text);
    if (acts.empty()) {
        std::cout << "FAILED " << state << ": nothing to do is named: " << text.toStdString() << "\n";
        return 1;
    }
    for (const AdvisedAct &act : acts) {
        ++steps;
        const std::string way = state + "; " + act.says;
        if (!act.accepted) {
            ++failures;
            std::cout << "FAILED " << way << ": is named, and refused: " << text.toStdString() << "\n";
            continue;
        }
        CrateStick next(stick, "advice_" + std::to_string(depth));
        if (const QString error = act.act(next); !error.isEmpty()) {
            ++failures;
            std::cout << "FAILED " << way << ": " << error.toStdString() << "\n";
        } else {
            failures += followTheAdvice(next, way, depth + 1, steps);
        }
        fs::remove_all(next.root);
    }
    return failures;
}

// The advice in every state, and in those where a name it would give is
// taken; there the rows that would make a second copy wait, and Save
// refuses them too. Part `part` of `parts`.
int adviceIsAccepted(const fs::path &pdbFixtures, const fs::path &olFixture, std::size_t part, std::size_t parts)
{
    struct Also
    {
        std::string name;
        ChildState state;
        std::function<void(CrateStick &)> make;
        // Held, and refused at Save when followed from the library named.
        std::vector<std::pair<std::string, std::string>> waits;
    };
    std::vector<Also> all;
    for (const ChildState &state : ChildStates) {
        all.push_back({nameOf(state), state, [](CrateStick &) {}, {}});
    }
    for (const std::string child : {"renamed", "rekordbox"}) {
        const ChildState renamed{"same", child, "three more", "renamed", "", ""};
        const std::string tag = ", child " + child;
        all.push_back({"a folder Box" + tag, renamed, [](CrateStick &s) { s.makeBoth("", "Box", true); }, {{"Box", "engine"}}});
        all.push_back({"a folder Box with Inner" + tag, renamed,
                       [](CrateStick &s) { s.makeBoth("", "Box", true); s.makeBoth("Box", "Inner", false); }, {{"Box", "engine"}}});
        all.push_back({"a playlist Box" + tag, renamed, [](CrateStick &s) { s.makeBoth("", "Box", false); }, {}});
        all.push_back({"Crate/Sub in the folder" + tag, renamed,
                       [](CrateStick &s) { s.makeBoth("Crate", "Sub", false); s.addToChild("Sub", "a03.mp3", A03); },
                       {{"Crate/Sub", "rekordbox"}, {"Crate/Sub", "onelibrary"}, {"Box", "engine"}, {"Box/Inner", "engine"}}});
        all.push_back({"Engine's other at the folder holds most" + tag, {"renamed", child, "one more", "same", "", ""},
                       [](CrateStick &s) { s.engineHolds("Box", {A01, A02}); }, {}});
        if (child == "renamed") {
            all.push_back({"another Crate tracks in the folder", {"same", child, "one more", "same", "", ""},
                           [](CrateStick &s) { s.makeBoth("Crate", "Crate tracks", false); }, {}});
        }
    }
    // #443: two of one name, which Browse cannot tell apart: the child and
    // another, or two with the name the child was given.
    all.push_back({"two playlists Crate/Mine", {"same", "renamed", "one more", "same", "", ""},
                   [](CrateStick &s) { s.makeTwinInCrate("Mine"); }, {}});
    all.push_back({"two playlists Crate/Crate tracks", {"same", "renamed", "one more", "same", "", ""},
                   [](CrateStick &s) { s.makeBoth("Crate", "Crate tracks", false); s.makeTwinInCrate("Crate tracks"); }, {}});
    // #443: one name with its accent stored in two ways, "e" with a mark
    // after it and the one letter that typing gives.
    const std::string inTwo = "Cafe\xCC\x81";
    const std::string inOne = "Caf\xC3\xA9";
    for (const bool folderInTwo : {true, false}) {
        all.push_back({std::string("the accent of ") + (folderInTwo ? "the folder" : "Engine's") + " stored in two",
                       {"same", "renamed", "one more", "same", "", ""},
                       [=](CrateStick &s) {
                           s.renameFolder(folderInTwo ? inTwo : inOne);
                           auto db = djinterop::engine::load_database(pathToUtf8(s.engine));
                           db.root_playlist_by_name("Crate")->set_name(folderInTwo ? inOne : inTwo);
                       },
                       {}});
    }
    CrateStick base(pdbFixtures, olFixture, "advice_base", CrateStick::Pioneer::Folder);
    base.makeBoth("Crate", "Inner", false);
    base.makeBoth("", "A", true);
    const auto first = base.save(base.follow({"Crate"}));
    int failures = first.error.isEmpty() && base.pairs().size() == 2 ? 0 : 1;
    int steps = 0;
    int waited = 0;
    for (std::size_t n = part; n < all.size(); n += parts) {
        const Also &one = all[n];
        CrateStick stick = stickIn(base, one.state, "advice");
        one.make(stick);
        const auto conflicts = stick.conflicts();
        for (const auto &[path, reference] : one.waits) {
            ++waited;
            if (conflicts.size() != 1 || !conflicts.front().holds.contains(path)) {
                ++failures;
                std::cout << "FAILED " << one.name << ": \"" << path << "\" does not wait\n";
            }
            CrateStick copy(stick, "advice_follow");
            const auto before = copy.everyPlaylist();
            const auto follow = copy.followFrom(QString::fromStdString(path).split(QLatin1Char('/')).size() == 1
                                                    ? std::vector<std::string>{path}
                                                    : std::vector<std::string>{path.substr(0, path.find('/')), path.substr(path.find('/') + 1)},
                                                reference);
            const auto result = follow ? copy.save(follow) : decltype(copy.save(follow)){};
            const auto after = copy.everyPlaylist();
            if (!follow || result.error.isEmpty() || after.size() != before.size()) {
                ++failures;
                std::cout << "FAILED " << one.name << ": follow " << reference << " for \"" << path << "\" "
                          << (follow ? "is not refused" : "is not there to try") << "\n";
            }
            fs::remove_all(copy.root);
        }
        if (one.state.afterMove.empty() && n >= ChildStates.size() && conflicts.empty()) {
            ++failures;
            std::cout << "FAILED " << one.name << ": no conflict\n";
        }
        failures += followTheAdvice(stick, one.name, 0, steps);
        fs::remove_all(stick.root);
    }
    fs::remove_all(base.root);
    std::cout << steps << " acts named, " << waited << " rows that wait, " << failures << " wrong\n";
    return failures + (steps == 0 ? 1 : 0);
}

// The folder moved and renamed on the Pioneer side, back and forth: every
// two of rename, move, move back and rename back that can follow each other,
// in one save and in two, from every state with the folder in its place.
// Whatever the order, no playlist changes; a child under another name is
// never taken for a playlist of Engine's other than the paired one while
// that is there; one save leaves what two do; and with the folder back in
// its place it is asked about as before.
int foldersBackAndForth(const fs::path &pdbFixtures, const fs::path &olFixture, std::size_t part, std::size_t parts)
{
    int failures = 0;
    CrateStick base(pdbFixtures, olFixture, "walk_base", CrateStick::Pioneer::Folder);
    base.makeBoth("Crate", "Inner", false);
    base.makeBoth("", "A", true);
    const auto first = base.save(base.follow({"Crate"}));
    assert(first.error.isEmpty() && base.pairs().size() == 2);
    std::vector<ChildState> states;
    for (const ChildState &state : ChildStates) {
        if (state.folder == "same") {
            states.push_back(state);
        }
    }
    // One more of Engine's waits where the folder gets by both acts.
    for (const char *engine : {"same", "renamed", "moved", "gone", "made anew", "gone, its id now House"}) {
        for (const char *holds : {"one more", "three more"}) {
            states.push_back({"same", "renamed", holds, std::string(engine) + ", and A/Case with all", "", ""});
        }
    }
    states.push_back({"same", "renamed", "three more", "renamed, another with all where the folder goes", "", ""});
    states.push_back({"same", "rekordbox", "three more", "same, and A/Case with all", "", ""});
    states.push_back({"same", "rekordbox", "one more", "gone, its id now House, and A/Case with all", "", ""});
    states.push_back({"same", "same", "three more", "same, and A/Case with all", "", ""});
    int saves = 0;
    int pairsOfActs = 0;
    using Titles = std::vector<std::string>;
    const auto spelled = [](const Titles &at) { return at.size() == 1 ? at.front() : at.front() + "/" + at.back(); };
    // The act `renames` or not on the folder at `at`, which goes along.
    const auto act = [](const CrateStick &s, bool renames, Titles &at) -> std::shared_ptr<PendingChange> {
        const Titles was = at;
        if (renames) {
            at.back() = was.back() == "Crate" ? "Case" : "Crate";
            return s.renameFolderInBrowse(was, at.back(), s.pioneerFormats());
        }
        at = was.size() == 1 ? Titles{"A", was.back()} : Titles{was.back()};
        return s.moveFolder(was, was.size() == 1 ? Titles{"A"} : Titles{});
    };
    for (std::size_t n = part; n < states.size(); n += parts) {
        const ChildState &state = states[n];
        const CrateStick start = stickIn(base, state, "walk");
        const bool asked = !start.conflicts().empty();
        const auto held = start.everyPlaylist();
        const auto pairedAtStart = start.pairs();
        const std::int64_t pairedId = pairedAtStart.front().engineId;
        // Engine's playlists by path: the paired one is Crate, whatever became
        // of it, or the one made anew.
        std::set<std::int64_t> counterparts;
        bool pairedThere = false;
        for (const auto &list : infrastructure::engine::listEnginePlaylists(pathToUtf8(start.engine))) {
            pairedThere = pairedThere || list.id == pairedId;
            if ((list.id == pairedId && list.path != "House") || (state.engine.starts_with("made anew") && list.path == "Crate")) {
                counterparts.insert(list.id);
            }
        }
        const auto fail = [&](const std::string &what, const CrateStick &s, const std::string &why) {
            ++failures;
            std::cout << "FAILED " << nameOf(state) << ":" << what << ": " << why << "; paired";
            for (const auto &p : s.pairs()) {
                std::cout << " " << p.format << " " << p.enginePath;
            }
            std::cout << "\n";
        };
        const auto check = [&](const CrateStick &s, const Titles &at, const std::string &what, const SaveLoopResult &result) {
            ++saves;
            if (!result.error.isEmpty() || result.appliedIds.empty()) {
                fail(what, s, "not saved: " + result.error.toStdString());
                return false;
            }
            const auto now = s.everyPlaylist();
            const bool same = now.size() == held.size() && std::all_of(held.begin(), held.end(), [&](const auto &was) {
                const auto it = now.find(was.first);
                return it != now.end() && it->second.tracks == was.second.tracks;
            });
            if (!same) {
                fail(what, s, "a playlist changed");
            }
            const std::string path = spelled(at);
            const bool askedNow = !s.conflicts().empty();
            // Gone from Engine, the playlist with all of its tracks passes
            // for it, and the pairing goes with the next move.
            if (path == "Crate" && askedNow != asked && (askedNow || pairedThere)) {
                fail(what, s, askedNow ? "asked about, back in its place" : "not asked about any more, back in its place");
            }
            if (askedNow || state.child == "same" || !pairedThere) {
                return true;
            }
            // Told by the pairing's path alone, so by what Engine has there.
            const auto paired = s.pairs();
            const bool named = std::any_of(paired.begin(), paired.end(), [&](const auto &p) { return p.enginePath == path; });
            for (const auto &list : infrastructure::engine::listEnginePlaylists(pathToUtf8(s.engine))) {
                if (named && list.path == path && !counterparts.contains(list.id)) {
                    fail(what, s, "taken for Engine's other playlist there");
                }
            }
            return true;
        };
        // The two acts from `from`, in every order, and once in one save.
        const auto everyTwo = [&](const CrateStick &from, const Titles &at, const std::string &what) {
            for (const bool renames : {true, false}) {
                CrateStick once(from, "walk_once");
                Titles then = at;
                const auto change = act(once, renames, then);
                const std::string whatNow = what + " " + spelled(then);
                const bool ran = check(once, then, whatNow, once.save(change));
                for (const bool second : {true, false}) {
                    if (!ran) {
                        continue;
                    }
                    ++pairsOfActs;
                    CrateStick two(once, "walk_two");
                    Titles last = then;
                    const auto next = act(two, second, last);
                    const bool saved = check(two, last, whatNow + " " + spelled(last), two.save(next));
                    CrateStick both(from, "walk_both");
                    Titles reached = at;
                    std::vector<std::shared_ptr<PendingChange>> changes;
                    changes.push_back(act(both, renames, reached));
                    changes.push_back(act(both, second, reached));
                    const std::string inOne = what + " (in one save) " + spelled(then) + " " + spelled(last);
                    const bool savedBoth = check(both, last, inOne, both.saveAll(changes));
                    if (saved && savedBoth && both.bytesOf(both.pairsFile()) != two.bytesOf(two.pairsFile())) {
                        fail(inOne, both, "not paired as after two saves");
                    }
                    fs::remove_all(both.root);
                    fs::remove_all(two.root);
                }
                fs::remove_all(once.root);
            }
        };
        everyTwo(start, {"Crate"}, "");
        // And back again, from where both together bring it.
        CrateStick away(start, "walk_away");
        Titles at{"Crate"};
        for (const bool renames : {true, false}) {
            const auto result = away.save(act(away, renames, at));
            (void)check(away, at, " " + spelled(at), result);
        }
        everyTwo(away, at, " Case A/Case");
        fs::remove_all(away.root);
        fs::remove_all(start.root);
    }
    fs::remove_all(base.root);
    std::cout << pairsOfActs << " times two acts, " << saves << " saves, " << failures << " wrong\n";
    return failures + (pairsOfActs == 0 ? 1 : 0);
}

// A renamed child in a folder moved elsewhere by rekordbox, Engine's Crate
// gone: the user's own playlist, as the scan has it. Its pairing goes with
// the folder's next move, and no longer waits for a folder to come to Crate.
int ownPlaylistLosesPairing(const fs::path &pdbFixtures, const fs::path &olFixture)
{
    CrateStick base(pdbFixtures, olFixture, "own_base", CrateStick::Pioneer::Folder);
    base.makeBoth("", "A", true);
    assert(base.save(base.follow({"Crate"})).error.isEmpty());
    const CrateStick stick = stickIn(base, {"moved", "renamed", "one more", "gone", "", ""}, "own");
    const bool told = stick.conflicts().empty() && stick.pairs().size() == 2;
    const auto result = stick.save(stick.moveFolder({"A", "Crate"}, {}));
    const bool ok = told && result.error.isEmpty() && stick.pairs().empty();
    if (!ok) {
        std::cout << "FAILED the user's own playlist keeps a pairing: " << stick.pairs().size() << " "
                  << result.error.toStdString() << "\n";
    }
    fs::remove_all(stick.root);
    fs::remove_all(base.root);
    return ok ? 0 : 1;
}

// A child that keeps the name Seabass gave it when its folder is renamed,
// the new one being taken: Engine's Crate gone, only the pairing's path
// still says whose it is.
int renamedFolderKeepsChild(const fs::path &pdbFixtures, const fs::path &olFixture)
{
    CrateStick stick(pdbFixtures, olFixture, "kept_name", CrateStick::Pioneer::Folder);
    stick.makeBoth("Crate", "Inner", false);
    assert(stick.save(stick.follow({"Crate"})).error.isEmpty());
    stick.makeBoth("Crate", "Case tracks", false);
    {
        auto db = djinterop::engine::load_database(pathToUtf8(stick.engine));
        db.remove_playlist(*db.root_playlist_by_name("Crate"));
    }
    const auto result = stick.save(stick.renameFolderInBrowse({"Crate"}, "Case", stick.pioneerFormats()));
    const auto pairs = stick.pairs();
    const bool ok = result.error.isEmpty() && pairs.size() == 2 && !stick.conflicts().empty()
        && std::all_of(pairs.begin(), pairs.end(), [](const auto &p) { return p.enginePath == "Case"; });
    if (!ok) {
        std::cout << "FAILED a folder renamed whose child kept its name: "
                  << (pairs.empty() ? "no pairing" : pairs.front().enginePath) << ", " << stick.conflicts().size()
                  << " conflicts " << result.error.toStdString() << "\n";
    }
    fs::remove_all(stick.root);
    return ok ? 0 : 1;
}

// Two folders in P, "Y" with a child nobody can tell. After a new Engine
// library OneLibrary's X has the id rekordbox's Y still names: P moved, X
// does not get Y's path.
int anotherFoldersId(const fs::path &pdbFixtures, const fs::path &olFixture)
{
    CrateStick stick(pdbFixtures, olFixture, "other_id", CrateStick::Pioneer::Nothing);
    stick.makeBoth("", "P", true);
    stick.makeBoth("", "A", true);
    domain::PlaylistTracksChildren pairs;
    std::int64_t engineX = 0;
    {
        auto db = djinterop::engine::load_database(pathToUtf8(stick.engine));
        (void)db.create_root_playlist("P").create_sub_playlist("X");
    }
    for (const auto &list : infrastructure::engine::listEnginePlaylists(pathToUtf8(stick.engine))) {
        engineX = list.path == "P/X" ? list.id : engineX;
    }
    assert(engineX != 0);
    {
        infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
        const auto p = CrateStick::idIn(rows.playlistTree(), 0, "P");
        const auto x = rows.createPlaylist(p, "X", true);
        const auto xTracks = rows.createPlaylist(x, "X tracks", false);
        const auto y = rows.createPlaylist(p, "Y", true);
        const auto mine = rows.createPlaylist(y, "Mine", false);
        assert(rows.commit());
        pairs.push_back({"rekordbox", x, xTracks, engineX + 900, "P/X"});
        pairs.push_back({"rekordbox", y, mine, engineX, "P/Y"});
    }
    {
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(stick.pioneer));
        w.createPlaylist("P", "X", true);
        w.createPlaylist("P", "Y", true);
        w.createPlaylist("P/X", "X tracks", false);
        w.createPlaylist("P/Y", "Y tracks", false);
        const auto tree = w.playlistTree();
        const auto p = CrateStick::idIn(tree, 0, "P");
        const auto x = CrateStick::idIn(tree, p, "X");
        const auto y = CrateStick::idIn(tree, p, "Y");
        pairs.push_back({"onelibrary", x, CrateStick::idIn(tree, x, "X tracks"), engineX, "P/X"});
        pairs.push_back({"onelibrary", y, CrateStick::idIn(tree, y, "Y tracks"), engineX + 901, "P/Y"});
    }
    std::string error;
    fs::create_directories(stick.pairsFile().parent_path());
    assert(infrastructure::local::writePlaylistTracksChildren(stick.root, pairs, [](const std::string &) {}, &error));
    int failures = 0;
    for (const bool renamed : {false, true}) {
        CrateStick once(stick, "other_id_once");
        const auto result = once.save(renamed ? once.renameFolderInBrowse({"P"}, "Case", once.pioneerFormats())
                                              : once.moveFolder({"P"}, {"A"}));
        const std::string at = renamed ? "Case" : "A/P";
        std::map<std::string, std::string> now;
        for (const auto &p : once.pairs()) {
            for (const auto &was : pairs) {
                if (was.format == p.format && was.folderId == p.folderId) {
                    now[p.format + " " + was.enginePath] = p.enginePath;
                }
            }
        }
        if (!result.error.isEmpty() || now["rekordbox P/Y"] != at + "/Y" || now["onelibrary P/Y"] != at + "/Y"
            || now["onelibrary P/X"] != "P/X") {
            ++failures;
            std::cout << "FAILED another folder's id, P " << (renamed ? "renamed" : "moved") << ": "
                      << result.error.toStdString();
            for (const auto &[pair, path] : now) {
                std::cout << " | " << pair << " -> " << path;
            }
            std::cout << "\n";
        }
        fs::remove_all(once.root);
    }
    fs::remove_all(stick.root);
    return failures;
}

// #421: the paired folder "Crate" and Engine's playlist in different
// folders. One row says where each library has it; following any of them
// moves the others there, with no second copy, and Undo takes it back.
int movedInSomeLibraries(const fs::path &pdbFixtures, const fs::path &olFixture)
{
    int failed = 0;
    const auto check = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            std::cerr << "FAILED moved, " << what << "\n";
            ++failed;
        }
    };
    const std::vector<std::string> crate{"Crate"};
    const std::vector<std::string> inA{"A", "Crate"};
    const std::vector<std::string> inB{"B", "Crate"};
    // Into "A" and "B" (OneLibrary's own), folders of the Pioneer side.
    struct Way
    {
        std::string name;
        std::vector<std::string> rekordbox, onelibrary, engine;
        bool browse = false;  // moved by Browse, not by rekordbox
    };
    const std::vector<Way> ways = {
        {"the Pioneer side, by rekordbox", inA, inA, crate},
        {"the Pioneer side, in Browse", inA, inA, crate, true},
        {"rekordbox only", inA, crate, crate},
        {"OneLibrary only", crate, inA, crate},
        {"Engine only", crate, crate, inA},
        {"Engine and rekordbox", inA, crate, inA},
        {"three places", inA, inB, crate},
    };
    CrateStick base(pdbFixtures, olFixture, "moved_base", CrateStick::Pioneer::Folder);
    base.makeBoth("Crate", "Inner", false);
    base.makeBoth("", "A", true);
    base.makeBoth("", "B", true);
    const auto first = base.save(base.follow(crate));
    check(first.error.isEmpty() && base.pairs().size() == 2, "paired: " + first.error.toStdString());
    check(base.moved().empty(), "nothing moved yet");
    const auto stickOf = [&](const Way &way, const std::string &name) {
        CrateStick stick(base, name);
        if (way.browse) {
            const auto result = stick.save(stick.moveFolder(crate, {"A"}));
            check(result.error.isEmpty() && result.appliedIds.size() == 1, way.name + ": moved in Browse: " + result.error.toStdString());
        } else {
            for (const auto &[format, at] : {std::pair{"rekordbox", way.rekordbox}, std::pair{"onelibrary", way.onelibrary}}) {
                if (at != crate) {
                    stick.moveElsewhere(format, "Crate", at.front());
                }
            }
        }
        if (way.engine != crate) {
            stick.moveInEngine("Crate", way.engine.front());
        }
        return stick;
    };
    // Every playlist's path by its id, and its tracks, alike.
    const auto same = [](const auto &a, const auto &b) {
        return a.size() == b.size() && std::all_of(a.begin(), a.end(), [&](const auto &one) {
            const auto at = b.find(one.first);
            return at != b.end() && at->second.path == one.second.path && at->second.tracks == one.second.tracks;
        });
    };
    for (const Way &way : ways) {
        for (const std::string reference : {"rekordbox", "onelibrary", "engine"}) {
            const CrateStick stick = stickOf(way, "moved_one");
            const std::string tag = way.name + ", following " + reference + ": ";
            const auto moved = stick.moved();
            if (moved.size() != 1) {
                check(false, tag + std::to_string(moved.size()) + " told as moved");
                fs::remove_all(stick.root);
                continue;
            }
            const std::map<std::string, std::vector<std::string>> places{
                {"rekordbox", way.rekordbox}, {"onelibrary", way.onelibrary}, {"engine", way.engine}};
            check(moved.front().places == places, tag + "each library's place is told");
            check(!moved.front().tracksDiffer, tag + "the tracks are the same");
            // Before it is settled, Sync makes no second copy.
            const auto plan = stick.syncPlan();
            for (const auto &c : plan.playlistsToCreate) {
                check(c.path != "A/Crate" && c.path != "Crate" && c.path.find("tracks") == std::string::npos,
                      tag + "Sync would make " + c.path);
            }
            const auto copies = stick.copiesOfCrate();
            const auto before = stick.everyPlaylist();
            const std::string pairsBefore = stick.bytesOf(stick.pairsFile());
            const auto change = stick.settle(moved.front(), reference);
            const auto result = stick.save(change);
            check(result.error.isEmpty() && result.appliedIds.size() == 1, tag + "saved: " + result.error.toStdString()
                                                                                + result.notes.join(QStringLiteral(" ")).toStdString());
            const std::string target = places.at(reference).size() == 1 ? "Crate" : places.at(reference).front() + "/Crate";
            for (const std::string format : {"rekordbox", "onelibrary", "engine"}) {
                check(stick.heldAt(format, target, stick.pairs()) == std::multiset<std::string>{"a01.mp3", "a02.mp3"},
                      tag + format + " has it at " + target);
            }
            check(stick.copiesOfCrate() == copies, tag + "no second copy");
            const auto after = stick.everyPlaylist();
            for (const auto &[id, was] : before) {
                const auto now = after.find(id);
                check(now != after.end() && now->second.tracks == was.tracks, tag + id + " \"" + was.path + "\" keeps its tracks");
            }
            const auto pairs = stick.pairs();
            check(pairs.size() == 2 && std::all_of(pairs.begin(), pairs.end(), [&](const auto &p) { return p.enginePath == target; }),
                  tag + "both paired with " + target);
            check(stick.moved().empty() && stick.conflicts().empty(), tag + "settled");
            const std::vector<std::string> titles = places.at(reference);
            for (const std::string from : {"rekordbox", "engine", "onelibrary"}) {
                for (const auto &at : {crate, inA, inB}) {
                    check(!stick.followFrom(at, from), tag + "no difference left");
                }
            }
            const auto undone = stick.save(std::make_shared<RestoreBackupsChange>(result.backups));
            check(undone.error.isEmpty() && same(stick.everyPlaylist(), before), tag + "Undo: " + undone.error.toStdString());
            check(stick.bytesOf(stick.pairsFile()) == pairsBefore, tag + "the pairings as before after Undo");
            fs::remove_all(stick.root);
        }
    }
    // Sync's own row says to move one of the two in Browse: that settles it
    // also where Library Health has no such row, as with a OneLibrary
    // Seabass has no pairing for.
    for (const Way &way : ways) {
        for (const bool paired : {true, false}) {
            for (const bool moveEngine : {false, true}) {
                const CrateStick stick = stickOf(way, "moved_sync");
                const std::string tag = way.name + (paired ? "" : ", OneLibrary unpaired")
                                        + (moveEngine ? ", Engine's moved: " : ", rekordbox's moved: ");
                const auto &from = moveEngine ? way.engine : way.rekordbox;
                const auto &to = moveEngine ? way.rekordbox : way.engine;
                const std::vector<std::string> into(to.begin(), to.end() - 1);
                if (from == to || (moveEngine && !into.empty() && !stick.engineHas(into.front()))) {
                    fs::remove_all(stick.root);
                    continue;
                }
                if (!paired) {
                    auto pairs = stick.pairs();
                    std::erase_if(pairs, [](const auto &p) { return p.format == "onelibrary"; });
                    std::string error;
                    assert(infrastructure::local::writePlaylistTracksChildren(stick.root, pairs, [](const std::string &) {}, &error));
                    check(stick.moved().empty(), tag + "no row in Library Health");
                }
                const auto asked = [&stick]() {
                    const auto plan = stick.syncPlan();
                    return std::count_if(plan.conflicts.begin(), plan.conflicts.end(), [](const auto &c) {
                        return c.header.reasonText.find("move one of the two in Browse") != std::string::npos;
                    });
                };
                check(asked() == 1, tag + "Sync asks, " + std::to_string(asked()));
                const auto result = stick.save(std::make_shared<MovePlaylistChange>(
                    pathToQString(stick.pioneer), pathToQString(stick.engine), from, into, std::string(),
                    stick.pioneerFormats() << QStringLiteral("engine")));
                check(result.error.isEmpty() && result.appliedIds.size() == 1, tag + "moved in Browse: " + result.error.toStdString());
                check(asked() == 0, tag + "nothing asked any more");
                for (const auto &c : stick.syncPlan().playlistsToCreate) {
                    check(!c.path.ends_with("Crate") && !c.path.ends_with("Crate tracks"), tag + "Sync would make " + c.path);  // path-ok: the test's own names
                }
                fs::remove_all(stick.root);
            }
        }
    }
    // What the save finds changed since the check: nothing is written, and
    // the summary says why.
    const std::vector<std::string> since = {"the folder renamed", "the folder deleted", "another one there", "moved again",
                                            "replaced by another", "one that reads the same as what is in it"};
    for (const std::string &what : since) {
        const CrateStick stick = stickOf(ways[4], "moved_since");
        const auto moved = stick.moved();
        check(moved.size() == 1, what + ": told");
        const auto change = moved.empty() ? nullptr : stick.settle(moved.front(), "engine");
        infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer));
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pdbFile()));
            const auto a = CrateStick::idIn(rows.playlistTree(), 0, "A");
            if (what == "the folder renamed") {
                assert(rows.renamePlaylist(a, "Z"));
            } else if (what == "the folder deleted") {
                assert(rows.deletePlaylist(a));
            } else if (what == "another one there") {
                rows.createPlaylist(a, "Crate", false);
            } else if (what == "replaced by another") {
                assert(rows.renamePlaylist(CrateStick::idIn(rows.playlistTree(), 0, "Crate"), "Old"));
                rows.createPlaylist(0, "Crate", true);
            } else if (what == "one that reads the same as what is in it") {
                rows.createPlaylist(0, "A/Crate/Inner", false, std::nullopt, /*titleMayHoldSlash=*/true);
            } else {
                assert(rows.movePlaylist(CrateStick::idIn(rows.playlistTree(), 0, "Crate"),
                                         CrateStick::idIn(rows.playlistTree(), 0, "B")));
            }
            assert(rows.commit());
        }
        const auto before = stick.everyPlaylist();
        const std::string pairsBefore = stick.bytesOf(stick.pairsFile());
        if (change) {
            const auto result = stick.save(change);
            check(result.error.isEmpty(), what + ": no failed save: " + result.error.toStdString());
            check(result.notes.join(QStringLiteral(" ")).contains(QStringLiteral("\"Crate\" was not moved, nothing was changed for it")),
                  what + ": said: " + result.notes.join(QStringLiteral(" ")).toStdString());
        }
        check(same(stick.everyPlaylist(), before) && stick.bytesOf(stick.pairsFile()) == pairsBefore, what + ": nothing written");
        fs::remove_all(stick.root);
    }
    // A folder that was missing already at the check is made, in Engine too.
    {
        const CrateStick stick = stickOf(ways[0], "moved_makes");
        const auto moved = stick.moved();
        check(!stick.engineHas("A") && moved.size() == 1, "Engine has no A yet");
        if (moved.size() == 1) {
            const auto result = stick.save(stick.settle(moved.front(), "rekordbox"));
            check(result.error.isEmpty() && stick.enginePaths().contains("A/Crate"), "A is made in Engine");
        }
        fs::remove_all(stick.root);
    }
    // Both Pioneer libraries move in one change: an old pairing inside the
    // folder, whose playlist Engine no longer has, goes in both.
    {
        const CrateStick stick = stickOf(ways[6], "moved_old_inside");
        auto pairs = stick.pairs();
        for (const std::string format : {"rekordbox", "onelibrary"}) {
            const auto own = std::find_if(pairs.begin(), pairs.end(), [&](const auto &p) { return p.format == format; });
            assert(own != pairs.end());
            std::int64_t inner = 0;
            if (format == "rekordbox") {
                inner = CrateStick::idIn(infrastructure::rekordbox::PdbRowWriter(pathToUtf8(stick.pdbFile())).playlistTree(),
                                         own->folderId, "Inner");
            } else {
                inner = CrateStick::idIn(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer)).playlistTree(),
                                         own->folderId, "Inner");
            }
            assert(inner != 0);
            pairs.push_back({format, inner, 987654, 987654, "Crate/Gone"});
        }
        std::string error;
        assert(infrastructure::local::writePlaylistTracksChildren(stick.root, pairs, [](const std::string &) {}, &error));
        const auto moved = stick.moved();
        check(moved.size() == 1, "an old pairing inside: told");
        if (moved.size() == 1) {
            const auto result = stick.save(stick.settle(moved.front(), "engine"));
            const auto after = stick.pairs();
            check(result.error.isEmpty() && after.size() == 2
                      && std::all_of(after.begin(), after.end(), [](const auto &p) { return p.enginePath == "Crate"; }),
                  "an old pairing inside goes in both libraries: " + std::to_string(after.size()) + " left "
                      + result.error.toStdString());
        }
        fs::remove_all(stick.root);
    }
    // Not one move away: today's rows stay.
    for (const std::string what : {"another Crate at the place", "renamed too", "no longer the same playlist"}) {
        const CrateStick stick = stickOf(ways[4], "moved_not");
        if (what == "another Crate at the place") {
            stick.engineHolds("Crate", {A03});
        } else if (what == "renamed too") {
            stick.renameFolder("Case");
        } else {
            auto db = djinterop::engine::load_database(pathToUtf8(stick.engine));
            auto list = *db.root_playlist_by_name("A")->sub_playlist_by_name("Crate");
            list.clear_tracks();
            list.add_track_back(db.tracks_by_relative_path(std::string("../Contents/") + A03).front());  // narrow-ok: ASCII fixture name
        }
        check(stick.moved().empty(), what + ": not told as moved");
        fs::remove_all(stick.root);
    }
    // #502: moved or renamed in Engine DJ, and not to be told from another
    // playlist, or not to be brought together in one step. It is asked, and
    // a playlist rekordbox has inside it is held back, in the check and at
    // Save: followed, Engine would get a second one for it. Settled either
    // way, nothing is asked and nothing held.
    {
        CrateStick asks(base, "apart_base");
        asks.makeBoth("Crate", "New", false);
        asks.addToChild("New", "a01.mp3", A01);
        const auto engineDb = [](const CrateStick &s) { return djinterop::engine::load_database(pathToUtf8(s.engine)); };
        const auto otherTracks = [&](const CrateStick &s) { s.engineHolds("Crate", {A03}); };
        const auto noTracks = [](const CrateStick &s) {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(s.pdbFile()));
            const auto child = CrateStick::idIn(rows.playlistTree(), CrateStick::idIn(rows.playlistTree(), 0, "Crate"), "Crate tracks");
            std::set<std::uint32_t> ids;
            for (const auto &row : rows.trackPathRows()) {
                ids.insert(row.id);
            }
            assert(rows.removePlaylistEntries(child, ids) == 2);
            assert(rows.commit());
            infrastructure::onelibrary::OneLibraryCueWriter ol(pathToUtf8(s.pioneer));
            for (const char *file : {A01, A02}) {
                assert(ol.removeFromPlaylist("Crate/Crate tracks", pathToUtf8(s.root / "Contents" / file)));
            }
        };
        const auto called = [&](const CrateStick &s, const char *name) {
            engineDb(s).root_playlist_by_name("Crate")->set_name(name);
        };
        struct Case
        {
            std::string what;
            std::function<void(const CrateStick &)> change;
            std::string engineNow;
            QString why;     // empty: it is the same one
            QString toDo;
            bool byIdOnly = false;  // Engine's row stays, held
        };
        const QString move = QStringLiteral("move one of the two in Browse");
        const QString rename = QStringLiteral("rename one of the two in Browse");
        const std::vector<Case> cases = {
            {"moved, other tracks", [&](const auto &s) { otherTracks(s); s.moveInEngine("Crate", "F"); }, "F/Crate",
             QStringLiteral("fewer than half of the tracks are the same"), move},
            {"moved, none of its own", [&](const auto &s) { noTracks(s); s.moveInEngine("Crate", "F"); }, "F/Crate",
             QStringLiteral("it has no tracks in rekordbox and OneLibrary that would show it"), move},
            {"renamed", [&](const auto &s) { called(s, "Box"); }, "Box", QStringLiteral("it has another name"), rename},
            {"renamed, other tracks", [&](const auto &s) { otherTracks(s); called(s, "Box"); }, "Box",
             QStringLiteral("it has another name"), rename, true},
            {"moved to where rekordbox has another", [&](const auto &s) {
                 s.makeBoth("", "F", true);
                 s.makeBoth("F", "Crate", false);
                 s.moveInEngine("Crate", "F");
             },
             "F/Crate", QString(), move},
        };
        // Sync asks about the same, with nothing to choose, and makes none
        // of it a second time (#510).
        const auto syncAsks = [&](const CrateStick &s, const std::string &tag, bool asked) {
            const auto plan = s.syncPlan();
            int questions = 0;
            for (const auto &conflict : plan.conflicts) {
                const std::string &text = conflict.header.reasonText;
                const bool about = text.find("rekordbox has this playlist at \"Crate\"") != std::string::npos;
                questions += about ? 1 : 0;
                check(!about || (conflict.rekordboxChoice.empty() && conflict.engineChoice.empty()), tag + "Sync's question has no buttons: " + text);
            }
            check(questions == (asked ? 1 : 0), tag + "Sync asks " + std::to_string(questions));
            for (const auto &create : plan.playlistsToCreate) {
                check(!asked || (create.path != "Crate" && !create.path.starts_with("Crate/")), tag + "Sync would make " + create.path);
            }
        };
        for (const Case &c : cases) {
            const std::string tag = "apart, " + c.what + ": ";
            CrateStick stick(asks, "apart");
            const auto newFollow = stick.followFrom({"Crate", "New"}, "rekordbox");
            check(newFollow && stick.apart().empty() && stick.moved().empty(), tag + "nothing to ask before");
            // Staged before Engine DJ changed it: the playlist itself.
            {
                const CrateStick before(stick, "apart_itself");
                before.engineHolds("Crate", {A02});
                const auto itself = before.followFrom({"Crate"}, "rekordbox");
                check(itself != nullptr, tag + "itself: a difference to follow");
                c.change(before);
                const auto had = before.everyPlaylist();
                const auto result = itself ? before.save(itself) : seabass::gui::SaveLoopResult{};
                check(itself && result.error.isEmpty() && result.skippedIds == QStringList{itself->id()} && !before.engineHas("Crate")
                          && same(before.everyPlaylist(), had),
                      tag + "itself: left alone at Save: " + result.error.toStdString() + result.notes.join(QLatin1Char('|')).toStdString());
                fs::remove_all(before.root);
            }
            c.change(stick);
            const auto asked = stick.apart();
            check(stick.moved().empty() && asked.size() == 1, tag + std::to_string(asked.size()) + " asked");
            if (asked.size() == 1) {
                const PlaylistApart &one = asked.front();
                check(one.name == "Crate" && one.paths == (c.byIdOnly ? std::set<std::string>{"Crate"} : std::set<std::string>{"Crate", c.engineNow})
                          && one.inside.contains(c.engineNow) == c.byIdOnly
                          && heldByPlaylistApart(one, c.engineNow).contains(QStringLiteral("may be one playlist"))
                          && heldByPlaylistApart(one, "Crate/New").contains(QStringLiteral("It is inside \"Crate\""))
                          && heldByPlaylistApart(one, "Other").isEmpty(),
                      tag + "it stands for both rows, or Engine's waits");
                check(one.inside.contains("Crate/New"), tag + "what is inside waits");
                check(one.text.contains(QStringLiteral("In rekordbox and OneLibrary it is \"Crate\"."))
                          && one.text.contains(QStringLiteral("In Engine DJ the playlist that belonged to it is \"%1\".").arg(QString::fromStdString(c.engineNow)))
                          && one.text.contains(c.toDo) && one.text.contains(QStringLiteral("cannot tell")) == !c.why.isEmpty()
                          && one.text.contains(c.why)
                          && one.text.contains(QStringLiteral("make an empty playlist \"Crate\" in Engine DJ")) == !c.why.isEmpty(),
                      tag + "said: " + one.text.toStdString());
            }
            syncAsks(stick, tag, true);
            const auto before = stick.everyPlaylist();
            if (newFollow) {
                const auto result = stick.save(newFollow);
                check(result.error.isEmpty() && result.skippedIds == QStringList{newFollow->id()},
                      tag + "left alone at Save: " + result.error.toStdString());
                check(result.notes.join(QLatin1Char('\n')).contains(QStringLiteral("It is inside \"Crate\", which has another name or folder")),
                      tag + "and why: " + result.notes.join(QLatin1Char('|')).toStdString());
            }
            check(!stick.engineHas("Crate") && same(stick.everyPlaylist(), before), tag + "no second Crate in Engine");
            // It is another one: Engine DJ gets a "Crate".
            {
                const CrateStick other(stick, "apart_other");
                (void)engineDb(other).create_root_playlist("Crate");
                check(other.apart().empty() && other.moved().empty(), tag + "another one made: nothing asked");
                syncAsks(other, tag + "another one made: ", false);
                const auto follow = other.followFrom({"Crate", "New"}, "rekordbox");
                const auto result = follow ? other.save(follow) : seabass::gui::SaveLoopResult{};
                check(follow && result.error.isEmpty() && other.enginePaths().contains("Crate/New") && other.engineHas("Crate"),
                      tag + "another one made: New goes into it: " + result.error.toStdString());
                fs::remove_all(other.root);
            }
            // It is that one: back in one place, as the text says.
            {
                const bool renamed = c.toDo == rename;
                const auto change = renamed
                    ? std::static_pointer_cast<PendingChange>(std::make_shared<RenamePlaylistChange>(
                          pathToQString(stick.pioneer), pathToQString(stick.engine), "Box", "Crate",
                          QStringList{QStringLiteral("engine")}, std::vector<std::string>{"Box"}))
                    : std::static_pointer_cast<PendingChange>(std::make_shared<MovePlaylistChange>(
                          pathToQString(stick.pioneer), pathToQString(stick.engine), std::vector<std::string>{"F", "Crate"},
                          std::vector<std::string>{}, std::string(), QStringList{QStringLiteral("engine")}));
                check(!renamed || PairedPlaylists::read(pathToQString(stick.pioneer), pathToQString(stick.engine)).allowsRename("Box", "Crate"),
                      tag + "Browse allows the rename");
                const auto result = stick.save(change);
                check(result.error.isEmpty() && result.appliedIds.size() == 1, tag + "settled in Browse: " + result.error.toStdString());
                check(stick.apart().empty() && stick.moved().empty(), tag + "settled: nothing asked");
                syncAsks(stick, tag + "settled: ", false);
                const auto follow = stick.followFrom({"Crate", "New"}, "rekordbox");
                const auto followed = follow ? stick.save(follow) : seabass::gui::SaveLoopResult{};
                const auto paths = stick.enginePaths();
                check(follow && followed.error.isEmpty() && paths.contains("Crate/New") && !paths.contains(c.engineNow),
                      tag + "settled: New goes into the one Crate: " + followed.error.toStdString());
            }
            fs::remove_all(stick.root);
        }
        // The other ways to bring it together: rekordbox's side to Engine's
        // name, its place, or both in two steps; from three places; and with
        // OneLibrary not paired, or only rekordbox's renamed.
        {
            const auto settles = [&](CrateStick &s, const std::string &tag, const std::vector<std::shared_ptr<PendingChange>> &steps,
                                     const std::string &at) {
                for (std::size_t i = 0; i < steps.size(); ++i) {
                    check(s.apart().size() == 1, tag + "still asked before step " + std::to_string(i + 1));
                    const auto result = s.save(steps[i]);
                    check(result.error.isEmpty() && result.appliedIds.size() == 1,
                          tag + "step " + std::to_string(i + 1) + ": " + result.error.toStdString() + result.notes.join(QLatin1Char('|')).toStdString());
                }
                check(s.apart().empty() && s.moved().empty(), tag + "settled: nothing asked");
                std::vector<std::string> titles;
                std::istringstream parts(at + "/New");
                for (std::string title; std::getline(parts, title, '/');) {
                    titles.push_back(title);
                }
                const auto follow = s.followFrom(titles, "rekordbox");
                const auto followed = follow ? s.save(follow) : seabass::gui::SaveLoopResult{};
                const auto paths = s.enginePaths();
                check(follow && followed.error.isEmpty() && paths.contains(at + "/New"), tag + "New goes into it: " + followed.error.toStdString());
            };
            const auto said = [&](const CrateStick &s, const std::string &tag, const std::vector<QString> &pieces) {
                const auto asked = s.apart();
                check(asked.size() == 1, tag + std::to_string(asked.size()) + " asked");
                for (const QString &piece : pieces) {
                    check(asked.size() == 1 && asked.front().text.contains(piece),
                          tag + "\"" + piece.toStdString() + "\" in: " + (asked.empty() ? std::string() : asked.front().text.toStdString()));
                }
                return asked;
            };
            {
                CrateStick s(asks, "apart_folder_renamed");
                called(s, "Box");
                settles(s, "apart, rekordbox's folder renamed: ", {s.renameFolderInBrowse({"Crate"}, "Box", s.pioneerFormats())}, "Box");
                fs::remove_all(s.root);
            }
            {
                CrateStick s(asks, "apart_folder_moved");
                otherTracks(s);
                s.moveInEngine("Crate", "A");
                settles(s, "apart, rekordbox's folder moved: ", {s.moveFolder({"Crate"}, {"A"})}, "A/Crate");
                fs::remove_all(s.root);
            }
            // With none of the tracks the same too, where only the id says it.
            for (const bool others : {false, true}) {
                CrateStick s(asks, "apart_move_and_rename");
                if (others) {
                    otherTracks(s);
                }
                called(s, "Box");
                s.moveInEngine("Box", "A");
                said(s, "apart, moved and renamed: ", {QStringLiteral("move and rename one of the two in Browse, so both have the same name in the same folder")});
                // Sync between the two steps makes no second one (#510),
                // whichever is done first, and on whichever side.
                const QStringList engineOnly{QStringLiteral("engine")};
                for (const std::string first : {"rekordbox's moved", "rekordbox's renamed", "Engine's moved", "Engine's renamed"}) {
                    const std::string tag = "apart, " + first + " and not yet the rest" + (others ? ", other tracks: " : ": ");
                    const CrateStick between(s, "apart_between_two_steps");
                    const auto root = pathToQString(between.pioneer);
                    const auto engine = pathToQString(between.engine);
                    std::shared_ptr<PendingChange> step;
                    std::string at = "Crate";
                    if (first == "rekordbox's moved") {
                        step = between.moveFolder({"Crate"}, {"A"});
                        at = "A/Crate";
                    } else if (first == "rekordbox's renamed") {
                        step = between.renameFolderInBrowse({"Crate"}, "Box", between.pioneerFormats());
                        at = "Box";
                    } else if (first == "Engine's moved") {
                        step = std::make_shared<MovePlaylistChange>(root, engine, std::vector<std::string>{"A", "Box"},
                                                                    std::vector<std::string>{}, std::string(), engineOnly);
                    } else {
                        step = std::make_shared<RenamePlaylistChange>(root, engine, "A/Box", "Crate", engineOnly,
                                                                      std::vector<std::string>{"A", "Box"});
                    }
                    const auto done = between.save(step);
                    const auto plan = between.syncPlan();
                    check(done.error.isEmpty() && done.appliedIds.size() == 1, tag + "done: " + done.error.toStdString());
                    check(std::any_of(plan.conflicts.begin(), plan.conflicts.end(), [&](const auto &c) {
                              return c.header.reasonText.find("rekordbox has this playlist at \"" + at + "\"") != std::string::npos;
                          }), tag + "Sync asks");
                    for (const auto &create : plan.playlistsToCreate) {
                        check(create.path != at && !create.path.starts_with(at + "/"), tag + "Sync would make " + create.path);
                    }
                    fs::remove_all(between.root);
                }
                settles(s, "apart, moved and renamed: ",
                        {s.moveFolder({"Crate"}, {"A"}), s.renameFolderInBrowse({"A", "Crate"}, "Box", s.pioneerFormats())}, "A/Box");
                fs::remove_all(s.root);
            }
            {
                CrateStick s(asks, "apart_three_places");
                called(s, "Box");
                s.moveElsewhere("rekordbox", "Crate", "A");
                s.moveElsewhere("onelibrary", "Crate", "B");
                const std::string tag = "apart, three places: ";
                const auto asked = said(s, tag, {QStringLiteral("In rekordbox it is \"A/Crate\", in OneLibrary \"B/Crate\". In Engine DJ the playlist that belonged to it is \"Box\"."),
                                                 QStringLiteral("move and rename them in Browse, so all have the same name")});
                for (const std::string at : {"A/Crate", "B/Crate", "Box"}) {
                    const QString held = asked.empty() ? QString() : heldByPlaylistApart(asked.front(), at);
                    check(held.contains(QStringLiteral("may be one playlist")) && !held.contains(QStringLiteral("inside")),
                          tag + at + " is itself held: " + held.toStdString());
                }
                check(!asked.empty() && heldByPlaylistApart(asked.front(), "B/Crate/New").contains(QStringLiteral("inside \"B/Crate\"")),
                      tag + "what is inside names its own folder");
                const auto move = [&](const std::vector<std::string> &from) {
                    return std::make_shared<MovePlaylistChange>(pathToQString(s.pioneer), pathToQString(s.engine), from, std::vector<std::string>{},
                                                                std::string(), s.pioneerFormats());
                };
                settles(s, tag, {move({"A", "Crate"}), move({"B", "Crate"}), s.renameFolderInBrowse({"Crate"}, "Box", s.pioneerFormats())}, "Box");
                fs::remove_all(s.root);
            }
            {
                CrateStick s(asks, "apart_unpaired");
                const std::string tag = "apart, OneLibrary not paired: ";
                auto pairs = s.pairs();
                std::erase_if(pairs, [](const auto &p) { return p.format == "onelibrary"; });
                std::string error;
                assert(infrastructure::local::writePlaylistTracksChildren(s.root, pairs, [](const std::string &) {}, &error));
                called(s, "Box");
                // Browse refuses that rename, so it is not what is said.
                check(!PairedPlaylists::read(pathToQString(s.pioneer), pathToQString(s.engine)).allowsRename("Box", "Crate"), tag + "Browse refuses");
                said(s, tag, {QStringLiteral("In rekordbox and OneLibrary it is \"Crate\"."),
                              QStringLiteral("give \"Box\" the name and place of \"Crate\" in Engine DJ")});
                engineDb(s).root_playlist_by_name("Box")->set_name("Crate");
                settles(s, tag, {}, "Crate");
                fs::remove_all(s.root);
            }
            {
                CrateStick s(asks, "apart_one_renamed");
                const std::string tag = "apart, only rekordbox's renamed: ";
                {
                    infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(s.pdbFile()));
                    assert(rows.renamePlaylist(CrateStick::idIn(rows.playlistTree(), 0, "Crate"), "Case"));
                    assert(rows.commit());
                }
                // Its child has the old name, so its own row asks (#411), and
                // says what Browse takes.
                const auto asked = s.conflicts();
                check(s.apart().empty() && asked.size() == 1
                          && asked.front().text.contains(QStringLiteral("first give the folder \"Case\" and \"Crate\" in Engine DJ the same name in Browse")),
                      tag + "asked once" + (asked.empty() ? std::string() : ": " + asked.front().text.toStdString()));
                check(PairedPlaylists::read(pathToQString(s.pioneer), pathToQString(s.engine)).allowsRename("Case", "Crate"), tag + "Browse allows it");
                const auto result = s.save(s.renameFolderInBrowse({"Case"}, "Crate", {QStringLiteral("rekordbox")}));
                check(result.error.isEmpty() && result.appliedIds.size() == 1 && s.conflicts().empty() && s.apart().empty() && s.moved().empty(),
                      tag + "settled in Browse: " + result.error.toStdString());
                fs::remove_all(s.root);
            }
        }
        // Chosen while it was in one place, and moved in Engine DJ before
        // Save with half of its tracks the same: that row waits, and the
        // rest is saved.
        {
            CrateStick s(asks, "apart_moved_before_save");
            s.makeBoth("", "Side", false);
            s.engineHolds("Crate", {A02});
            const auto row = s.followFrom({"Crate"}, "rekordbox");
            s.moveInEngine("Crate", "F");
            check(row && s.moved().size() == 1, "moved before Save: it is told as moved");
            const auto other = s.renameInBrowse({"Side"}, "Aside", s.pioneerFormats());
            const auto result = row ? s.saveAll({row, other}) : seabass::gui::SaveLoopResult{};
            check(row && result.error.isEmpty() && result.skippedIds == QStringList{row->id()} && result.appliedIds.contains(other->id()),
                  "moved before Save: the row waits, the rest is saved: " + result.error.toStdString());
            check(result.notes.join(QLatin1Char('|')).contains(QStringLiteral("\"Crate\" is not in the same folder in every library any more")),
                  "moved before Save: and why: " + result.notes.join(QLatin1Char('|')).toStdString());
            check(!s.engineHas("Crate"), "moved before Save: no second Crate");
            fs::remove_all(s.root);
        }
        // Moved like that, and at Save the songs in Engine's playlists do not
        // read (#647): it cannot tell, so the row waits. Every playlist of
        // Engine's looked empty, and none moved.
        {
            CrateStick s(asks, "apart_unread_at_save");
            s.engineHolds("Crate", {A02});
            const auto row = s.followFrom({"Crate"}, "rekordbox");
            s.moveInEngine("Crate", "F");
            const auto now = [&s] {
                return movedPlaylistsNow(pathToQString(s.pioneer), pathToQString(s.engine), application::CancellationToken{});
            };
            const auto held = [&](const MovedPlaylistsNow &found) {
                return heldBackFromFollowing(PairedPlaylists::read(pathToQString(s.pioneer), pathToQString(s.engine)), "Crate",
                                             [&]() -> const MovedPlaylistsNow & { return found; });
            };
            testing::UnreadEnginePlaylists damage(pathToUtf8(s.engine / "Database2" / "m.db"));
            const MovedPlaylistsNow unread = now();
            check(unread.unknown && unread.moved.empty() && unread.apart.empty(), "unread at Save: it cannot tell what was moved");
            check(held(unread).contains(QStringLiteral("could not check whether")),
                  "unread at Save: the row is held: " + held(unread).toStdString());
            // The row itself, as the save calls it.
            check(row != nullptr, "unread at Save: Crate's row was there");
            if (row) {
                application::CancellationToken token;
                SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, pathToQString(s.engine));
                row->beforeSave(ctx);
                const ChangeOutcome outcome = row->apply(ctx);
                check(outcome.ok && outcome.leftAlone && outcome.reason == LeftAloneReason::ChangedSinceStaged,
                      "unread at Save: the row is left alone: " + outcome.error.toStdString());
                check(ctx.summaryNotes().join(QLatin1Char('|')).contains(QStringLiteral("could not check whether")),
                      "unread at Save: and the summary says why: " + ctx.summaryNotes().join(QLatin1Char('|')).toStdString());
            }
            // Read again, not kept.
            damage.putBack();
            const MovedPlaylistsNow read = now();
            check(!read.unknown && read.moved.size() == 1, "unread at Save: told as moved once they read");
            fs::remove_all(s.root);
        }
        // Only the id says it is the paired one, as with a new Engine
        // library, and rekordbox has that playlist there too: not asked.
        {
            const CrateStick stick(asks, "apart_reused");
            otherTracks(stick);
            called(stick, "Party");
            check(stick.apart().size() == 1, "apart, an id alone: asked while only Engine has it");
            stick.makeBoth("", "Party", false);
            check(stick.apart().empty(), "apart, an id alone: not where rekordbox has that playlist too");
            fs::remove_all(stick.root);
        }
        fs::remove_all(asks.root);
    }
    // Its child was renamed as well: Library Health's conflict (#411) asks
    // for one place first, and with that done in Browse all agree.
    {
        const CrateStick stick(base, "moved_renamed_child");
        stick.renameChild("Mine");
        const auto one = stick.save(stick.moveFolder(crate, {"A"}));
        check(one.error.isEmpty() && one.appliedIds.size() == 1, "child renamed: moved in Browse: " + one.error.toStdString());
        const auto asked = stick.conflicts();
        check(stick.moved().empty() && asked.size() == 1
                  && asked.front().text.contains(QStringLiteral("first give \"Crate\" the name and place of the folder \"A/Crate\" in Engine DJ")),
              "child renamed: one conflict, for one place" + (asked.empty() ? std::string() : ": " + asked.front().text.toStdString()));
        (void)djinterop::engine::load_database(pathToUtf8(stick.engine)).create_root_playlist("A");
        const auto two = stick.save(std::make_shared<MovePlaylistChange>(pathToQString(stick.pioneer), pathToQString(stick.engine), crate,
                                                                         std::vector<std::string>{"A"}, std::string(),
                                                                         QStringList{QStringLiteral("engine")}));
        check(two.error.isEmpty(), "child renamed: Engine's moved too: " + two.error.toStdString());
        check(two.appliedIds.size() == 1 && stick.conflicts().empty() && stick.moved().empty(), "child renamed: settled");
        fs::remove_all(stick.root);
    }
    // Its tracks differ too: moved all the same, and said.
    {
        const CrateStick stick = stickOf(ways[0], "moved_differ");
        stick.engineHolds("Crate", {A01, A02, A03});
        const auto moved = stick.moved();
        check(moved.size() == 1 && moved.front().tracksDiffer, "other tracks as well are said");
        fs::remove_all(stick.root);
    }
    fs::remove_all(base.root);
    std::cout << "moved in some libraries: " << failed << " wrong\n";
    return failed;
}

int main(int argc, char **argv)
{
    // A stick with room, whatever this computer's disk has: a save on a nearly full disk releases the
    // automatic backups of earlier saves, and "the same change again" (case 11a) would take the very
    // backup its Undo needs. A Mac with 1.5 GB free did exactly that.
    {
        seabass::infrastructure::backup::StickSpace roomy;
        roomy.capacityBytes = std::uint64_t{32} << 30;
        roomy.freeBytes = std::uint64_t{30} << 30;
        roomy.worstCaseBackupBytes = std::uint64_t{64} << 20;
        SaveContext::setDefaultMeasuredSpaceForTesting(roomy);
    }
    if (argc < 3) {
        std::cerr << "usage: align_playlist_change_test <pdb_playlist_tree dir> <onelibrary_playlist_tree dir>\n";
        return 2;
    }
    const fs::path stick = testing::scratchRoot() / "seabass_align_playlist_change_test";
    fs::remove_all(stick);
    const fs::path library = stick / "Engine Library";
    fs::create_directories(stick);
    std::int64_t a = 0, b = 0, c = 0, gone = 0;
    {
        auto db = djinterop::engine::create_database(pathToUtf8(library));
        auto track = [&db](const char *file) {
            djinterop::track_snapshot s;
            s.relative_path = std::string("../Contents/") + file;
            return db.create_track(s);
        };
        auto ta = track("a.mp3"), tb = track("b.mp3"), tc = track("c.mp3"), tg = track("gone.mp3");
        a = ta.id();
        b = tb.id();
        c = tc.id();
        gone = tg.id();
        auto peak = db.create_root_playlist("Peak");
        peak.add_track_back(ta);
        peak.add_track_back(tg);
        peak.add_track_back(tc);
        db.remove_track(tg);  // leaves Peak's entry for it behind? libdjinterop may tidy it
    }
    // Make sure there is a dangling entry whatever libdjinterop tidied:
    // an entry for a track id the library does not have, mid-list.
    {
        sqlite3 *h = nullptr;
        assert(sqlite3_open(pathToUtf8(library / "Database2" / "m.db").c_str(), &h) == SQLITE_OK);
        const std::string count = "SELECT count(*) FROM PlaylistEntity WHERE trackId = " + std::to_string(gone);
        sqlite3_stmt *st = nullptr;
        sqlite3_prepare_v2(h, count.c_str(), -1, &st, nullptr);
        sqlite3_step(st);
        const int left = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
        if (left == 0) {
            // Insert one between a and c by hand, linked the way Engine links.
            const std::string sql =
                "INSERT INTO PlaylistEntity (listId, trackId, databaseUuid, nextEntityId, membershipReference) "
                "SELECT e.listId, 999999, e.databaseUuid, e.nextEntityId, 0 FROM PlaylistEntity e WHERE e.trackId = "
                + std::to_string(a) + ";"
                "UPDATE PlaylistEntity SET nextEntityId = last_insert_rowid() WHERE trackId = " + std::to_string(a) + ";";
            assert(sqlite3_exec(h, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        }
        sqlite3_close(h);
    }
    const auto dangling = infrastructure::engine::danglingPlaylistEntries(pathToUtf8(library));
    assert(dangling.size() == 1 && dangling[0].playlist == "Peak" && dangling[0].entries == 1);
    // libdjinterop hands the dead entry back as a track id with no row;
    // the Engine reader drops it, which is why nothing else saw it.
    assert((members(library, "Peak") == std::vector<std::int64_t>{a, gone, c}));
    std::cout << "case 1 (an entry naming no track is found) OK\n";

    application::CancellationToken token;
    {
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, pathToQString(library));
        std::vector<std::shared_ptr<PendingChange>> changes;
        changes.push_back(std::make_shared<RemoveDanglingPlaylistEntriesChange>(pathToQString(library), 1));
        domain::PlaylistAlignment alignment;
        alignment.format = "engine";
        alignment.add = {engineRow(b)};
        alignment.remove = {engineRow(a)};
        changes.push_back(std::make_shared<AlignPlaylistChange>(QString(), pathToQString(library), "Peak", "rekordbox",
                                                                std::vector<domain::PlaylistAlignment>{alignment}, 1));
        const SaveLoopResult result = runSaveLoop(changes, ctx);
        assert(result.error.isEmpty() && result.appliedIds.size() == 2);
    }
    assert(infrastructure::engine::danglingPlaylistEntries(pathToUtf8(library)).empty());
    assert((members(library, "Peak") == std::vector<std::int64_t>{c, b}) && "a out, b at the end, c kept");
    std::cout << "case 2 (the dangling entry goes, and the playlist follows the alignment) OK\n";

    fs::remove_all(stick);

    // The three-library stick.
    const fs::path pdbFixtures = pathFromUtf8(argv[1]);
    const fs::path olFixture = pathFromUtf8(argv[2]);
    if (argc > 3 && std::string(argv[3]) == "moved") {
        return movedInSomeLibraries(pdbFixtures, olFixture) == 0 ? 0 : 1;
    }
    if (argc > 3 && (std::string(argv[3]) == "states" || std::string(argv[3]) == "folders" || std::string(argv[3]) == "advice")) {
        const std::size_t part = argc > 4 ? std::stoul(argv[4]) : 0;
        const std::size_t parts = argc > 5 ? std::stoul(argv[5]) : 1;
        assert(part < parts);
        if (std::string(argv[3]) == "advice") {
            return adviceIsAccepted(pdbFixtures, olFixture, part, parts) == 0 ? 0 : 1;
        }
        const bool folders = std::string(argv[3]) == "folders";
        int failures = folders ? foldersBackAndForth(pdbFixtures, olFixture, part, parts)
                               : unclearChildStates(pdbFixtures, olFixture, part, parts);
        if (!folders && part == 0) {
            failures += renamedFolderKeepsChild(pdbFixtures, olFixture) + anotherFoldersId(pdbFixtures, olFixture)
                + ownPlaylistLosesPairing(pdbFixtures, olFixture);
        }
        return failures == 0 ? 0 : 1;
    }
    const fs::path three = testing::scratchRoot() / "seabass_align_playlist_change_test_three";
    fs::remove_all(three);
    const fs::path pioneer = three / "PIONEER";
    const fs::path engine = three / "Engine Library";
    fs::create_directories(pioneer / "rekordbox");
    fs::copy_file(pdbFixtures / "3-folder.pdb", pioneer / "rekordbox" / "export.pdb");
    for (const char *name : {"exportLibrary.db", "exportLibrary.db-wal"}) {
        fs::copy_file(olFixture / "0-base" / "PIONEER" / "rekordbox" / name, pioneer / "rekordbox" / name);
    }
    const auto file = [&](const char *relative) { return pathToUtf8(three / "Contents" / relative); };
    std::map<std::string, std::int64_t> engineId;
    {
        auto db = djinterop::engine::create_database(pathToUtf8(engine));
        auto solo = db.create_root_playlist("Solo");
        auto both = db.create_root_playlist("Both");
        auto sub = db.create_root_playlist("F1").create_sub_playlist("Sub");
        for (const char *f : {A01, A02, A03, X99}) {
            djinterop::track_snapshot s;
            s.relative_path = std::string("../Contents/") + f;
            auto t = db.create_track(s);
            engineId[f] = t.id();
            if (f != A03) {
                solo.add_track_back(t);
            }
            if (f == A03) {
                both.add_track_back(t);
            }
            if (f == A01) {
                sub.add_track_back(t);
            }
        }
    }
    {
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
        w.createPlaylist("", "Both", false);
        w.addToPlaylist("Both", file(A03));
        // 3-folder.pdb has the folder F1; OneLibrary gets it here.
        w.createPlaylist("", "F1", true);
    }
    const QString pioneerQ = pathToQString(pioneer);
    const QString engineQ = pathToQString(engine);
    const auto save = [&](std::shared_ptr<PendingChange> change) {
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, engineQ);
        const SaveLoopResult result = runSaveLoop({change}, ctx);
        assert(result.error.isEmpty());
        return result;
    };

    // 3. "Solo" is in Engine only, with a01, a02 and x99; rekordbox and
    //    OneLibrary list a01 and a02, not x99. The alignment comes from
    //    the domain over catalogs as the scan reads them.
    {
        const std::vector<domain::PlaylistCatalog> catalogs = {
            {"rekordbox", {catalogRow("rekordbox", "1", file(A01)), catalogRow("rekordbox", "2", file(A02)),
                           catalogRow("rekordbox", "3", file(A03))}},
            {"onelibrary", {catalogRow("onelibrary", "101", file(A01)), catalogRow("onelibrary", "102", file(A02)),
                            catalogRow("onelibrary", "103", file(A03), {"Both"})}},
            {"engine", {catalogRow("engine", std::to_string(engineId[A01]), file(A01), {"Solo"}),
                        catalogRow("engine", std::to_string(engineId[A02]), file(A02), {"Solo"}),
                        catalogRow("engine", std::to_string(engineId[A03]), file(A03), {"Both"}),
                        catalogRow("engine", std::to_string(engineId[X99]), file(X99), {"Solo"})}},
        };
        const auto key = [](const std::string &f) { return f; };
        const auto differences = domain::findPlaylistDifferences(catalogs, key);
        const domain::PlaylistDifference *solo = nullptr;
        for (const auto &d : differences) {
            solo = d.name == "Solo" ? &d : solo;
        }
        assert(solo != nullptr && solo->missingSomewhere());
        const auto alignments = domain::alignTo(*solo, "engine", catalogs, key);
        assert(alignments.size() == 2);
        assert(pdbMembers(pioneer, "Solo").empty() && "rekordbox has no Solo yet");
        const auto change = std::make_shared<AlignPlaylistChange>(pioneerQ, engineQ, "Solo", "engine", alignments, 1);
        assert((change->formatsTouched() == QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")}));
        const auto result = save(change);
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
        assert((pdbMembers(pioneer, "Solo") == std::vector<uint32_t>{1, 2}) && "rekordbox: created, a01 and a02");
        const std::vector<std::string> files{file(A01), file(A02), file(A03), file(X99)};
        assert((oneLibraryMembers(pioneer, "Solo", files) == std::vector<std::string>{file(A01), file(A02)})
               && "OneLibrary: created, a01 and a02");
        assert((members(engine, "Solo") == std::vector<std::int64_t>{engineId[A01], engineId[A02], engineId[X99]})
               && "Engine unchanged");
        // Saved again, everything is there already: a skip, no second
        // playlist and no entry twice.
        const auto again = save(std::make_shared<AlignPlaylistChange>(pioneerQ, engineQ, "Solo", "engine", alignments, 1));
        assert(again.skippedIds.size() == 1 && "nothing to do is a skip");
        assert((pdbMembers(pioneer, "Solo") == std::vector<uint32_t>{1, 2}));
        assert(oneLibraryMembers(pioneer, "Solo", files).size() == 2);
        assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(pioneer)).playlistCountAtPath("Solo") == 1);
        assert(infrastructure::rekordbox::rekordboxPlaylistIdsByPath(pathToUtf8(pioneer)).count("Solo") == 1);
    }
    std::cout << "case 3 (Follow Engine creates the playlist where it is missing, with what each library lists) OK\n";

    // 3b. "F1/Sub", in Engine only, is created in the folder F1 the other
    //     two have: its titles say which "F1/Sub" it is (#324).
    {
        domain::Track a01 = catalogRow("rekordbox", "1", file(A01));
        domain::PlaylistAlignment toPdb;
        toPdb.format = "rekordbox";
        toPdb.create = true;
        toPdb.add = {a01};
        domain::PlaylistAlignment toOneLibrary = toPdb;
        toOneLibrary.format = "onelibrary";
        toOneLibrary.add[0].format = "onelibrary";
        const auto result = save(std::make_shared<AlignPlaylistChange>(pioneerQ,
                                                                       engineQ,
                                                                       "F1/Sub",
                                                                       "engine",
                                                                       std::vector<domain::PlaylistAlignment>{toPdb, toOneLibrary},
                                                                       1,
                                                                       std::map<std::string, int>{},
                                                                       std::vector<std::string>{"F1", "Sub"}));
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
        assert((pdbMembers(pioneer, "F1/Sub") == std::vector<uint32_t>{1}) && "export.pdb: in the folder F1");
        assert((oneLibraryMembers(pioneer, "F1/Sub", {file(A01)}) == std::vector<std::string>{file(A01)})
               && "OneLibrary: in the folder F1");
    }
    std::cout << "case 3b (a playlist in a folder is created in that folder) OK\n";

    // 4. "Both" is in OneLibrary and Engine (a03), not rekordbox. Library
    //    Health deletes it from the two that have it; a03 stays a track.
    {
        const auto change = std::make_shared<DeletePlaylistChange>(
            pioneerQ, engineQ, "Both", QStringList{QStringLiteral("onelibrary"), QStringLiteral("engine")},
            QStringLiteral("library-health"));
        assert(change->owner() == QStringLiteral("library-health"));
        assert(change->id() == DeletePlaylistChange::idFor("Both"));
        assert(DeletePlaylistChange(pioneerQ, engineQ, "Both", {}).owner() == QStringLiteral("addcue")
               && "Browse's stays addcue");
        const auto result = save(change);
        assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
        assert(w.playlistCountAtPath("Both") == 0 && "out of OneLibrary");
        assert(!w.contentIdsForFile(file(A03)).empty() && "OneLibrary keeps the track");
        auto db = djinterop::engine::load_database(pathToUtf8(engine));
        assert(!db.root_playlist_by_name("Both").has_value() && "out of Engine");
        assert(db.track_by_id(engineId[A03]).has_value() && "Engine keeps the track");
        assert(infrastructure::rekordbox::PdbRowWriter(pathToUtf8(pioneer / "rekordbox" / "export.pdb")).trackExists(3));
    }
    std::cout << "case 4 (Library Health deletes a playlist from every library that has it, tracks kept) OK\n";

    // 5. Two playlists that spell one path: "Twin" twice in the top level
    //    of export.pdb and OneLibrary, and (rekordbox) a top-level
    //    "F1/Sub" beside the folder F1 holding "Sub". Aligning that path
    //    refuses the save and writes nothing, to any library.
    {
        const std::string pdbFile = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        uint32_t twin1 = 0, twin2 = 0, slashy = 0;
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            twin1 = rows.createPlaylist(0, "Twin", false);
            twin2 = rows.createPlaylist(0, "Twinn", false);
            slashy = rows.createPlaylist(0, "F1xSub", false);
            assert(rows.commit());
        }
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            assert(rows.overwritePlaylistName(twin2, "Twin"));
            assert(rows.overwritePlaylistName(slashy, "F1/Sub"));
            assert(rows.commit());
        }
        {
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
            w.createPlaylist("", "Twin", false);
            w.createPlaylist("", "Twinn", false);
        }
        {
            const std::string db = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer));
            infrastructure::onelibrary::SqlCipherLibrary lib;
            infrastructure::onelibrary::SqlCipherDb conn(lib, db, /*readOnly=*/false);
            conn.exec(infrastructure::onelibrary::oneLibraryKeyPragma(db));
            conn.exec("UPDATE playlist SET name = 'Twin' WHERE name = 'Twinn'");
        }
        const auto idsAt = [&](const std::string &path) {
            std::vector<uint32_t> ids;
            for (const auto &n : infrastructure::rekordbox::PdbRowWriter(pdbFile).playlistTree()) {
                if (n.name == path) {
                    ids.push_back(n.id);
                }
            }
            return ids;
        };
        assert(idsAt("Twin").size() == 2);
        assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(pioneer)).playlistCountAtPath("Twin") == 2);
        const auto members = [&](uint32_t id) { return infrastructure::rekordbox::PdbRowWriter(pdbFile).playlistTrackIds(id); };
        const auto refused = [&](const std::string &path, bool onelibrary) {
            domain::PlaylistAlignment toPdb;
            toPdb.format = "rekordbox";
            toPdb.add = {catalogRow("rekordbox", "1", file(A01))};
            domain::PlaylistAlignment toOneLibrary;
            toOneLibrary.format = "onelibrary";
            toOneLibrary.add = {catalogRow("onelibrary", "1", file(A01))};
            std::vector<domain::PlaylistAlignment> alignments{toPdb};
            if (onelibrary) {
                alignments.push_back(toOneLibrary);
            }
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, engineQ);
            const SaveLoopResult result = runSaveLoop(
                {std::make_shared<AlignPlaylistChange>(pioneerQ, engineQ, path, "engine", alignments, 1)}, ctx);
            assert(result.appliedIds.isEmpty() && !result.error.isEmpty() && "the save is refused");
            std::cerr << "case 5: " << result.error.toStdString() << "\n";
        };
        const std::vector<uint32_t> twins = idsAt("Twin");
        refused("Twin", true);
        for (const uint32_t id : twins) {
            assert(members(id).empty() && "neither rekordbox twin was written");
        }
        const auto oneLibraryTwinRows = [&] {
            return infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(pioneer)).playlistContent("Twin").size();
        };
        assert(oneLibraryTwinRows() == 0 && "nor the OneLibrary one");
        // A name twinned in OneLibrary alone ("Pair"; rekordbox has one,
        // Engine none) refuses the save too, and rekordbox's single copy,
        // the only library written, is left as it was.
        {
            {
                infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
                rows.createPlaylist(0, "Pair", false);
                assert(rows.commit());
            }
            {
                infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
                w.createPlaylist("", "Pair", false);
                w.createPlaylist("", "Pairr", false);
            }
            {
                const std::string db = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer));
                infrastructure::onelibrary::SqlCipherLibrary lib;
                infrastructure::onelibrary::SqlCipherDb conn(lib, db, /*readOnly=*/false);
                conn.exec(infrastructure::onelibrary::oneLibraryKeyPragma(db));
                conn.exec("UPDATE playlist SET name = 'Pair' WHERE name = 'Pairr'");
            }
            assert(idsAt("Pair").size() == 1);
            domain::PlaylistAlignment toPdb;
            toPdb.format = "rekordbox";
            toPdb.add = {catalogRow("rekordbox", "3", file(A03))};
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, engineQ);
            const SaveLoopResult result = runSaveLoop(
                {std::make_shared<AlignPlaylistChange>(pioneerQ, engineQ, "Pair", "engine",
                                                       std::vector<domain::PlaylistAlignment>{toPdb}, 1)},
                ctx);
            assert(result.appliedIds.isEmpty());
            assert(result.error
                   == QStringLiteral("OneLibrary has 2 playlists named \"Pair\", so nothing was changed. "
                                     "Rename one of them in rekordbox or Engine DJ first."));
            assert(pdbMembers(pioneer, "Pair").empty() && "rekordbox's one Pair is not written");
        }
        // The slash spelling: the folder's "Sub" and the top-level "F1/Sub".
        const auto sub = pdbMembers(pioneer, "F1/Sub");
        refused("F1/Sub", false);
        assert(pdbMembers(pioneer, "F1/Sub") == sub);
        assert(members(slashy).empty() && "the top-level F1/Sub is not written either");
    }
    std::cout << "case 5 (a path two playlists spell refuses the save, nothing written) OK\n";


    // 6. The REFERENCE library and every other library present are asked
    //    too, not only the ones written: the reference's members are the
    //    union of its twins (playlist_sync.cpp indexAll keys by name), so
    //    a twinned reference would push both twins' tracks into a library
    //    with one copy.
    {
        const std::string pdbFile = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        const auto calm = [](const char *library, const char *path) {
            return QStringLiteral("%1 has 2 playlists named \"%2\", so nothing was changed. Rename one of them in rekordbox or Engine DJ first.")
                .arg(QLatin1String(library), QString::fromUtf8(path));
        };
        // rekordbox: "Ref" twice, a01 in one and a02 in the other; a
        // top-level "G/K" (one); a top-level playlist "F1" beside the
        // folder F1.
        uint32_t ref1 = 0, ref2 = 0, gk = 0, f1 = 0;
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            ref1 = rows.createPlaylist(0, "Ref", false);
            ref2 = rows.createPlaylist(0, "Reff", false);
            gk = rows.createPlaylist(0, "GxK", false);
            f1 = rows.createPlaylist(0, "F1x", false);
            assert(rows.commit());
        }
        {
            infrastructure::rekordbox::PdbRowWriter named(pdbFile);
            assert(named.overwritePlaylistName(ref2, "Ref"));
            assert(named.overwritePlaylistName(gk, "G/K"));
            assert(named.overwritePlaylistName(f1, "F1"));
            assert(named.appendPlaylistEntries(ref1, {1}) == 1);
            assert(named.appendPlaylistEntries(ref2, {2}) == 1);
            assert(named.commit());
        }
        // Engine: one "Ref" (a01, x99); the folder "G" holding "K" beside a
        // top-level "G/K"; the folder "H" holding "L".
        {
            auto db = djinterop::engine::load_database(pathToUtf8(engine));
            auto ref = db.create_root_playlist("Ref");
            ref.add_track_back(*db.track_by_id(engineId[A01]));
            ref.add_track_back(*db.track_by_id(engineId[X99]));
            db.create_root_playlist("G").create_sub_playlist("K");
            db.create_root_playlist("G/K");
            db.create_root_playlist("H").create_sub_playlist("L");
        }
        assert(infrastructure::engine::enginePlaylistCountAtPath(pathToUtf8(engine), "G/K") == 2);
        const std::vector<std::int64_t> engineRef{engineId[A01], engineId[X99]};
        const auto engineCount = [&](const std::string &path) {
            return infrastructure::engine::enginePlaylistCountAtPath(pathToUtf8(engine), path);
        };
        const auto run = [&](std::vector<std::shared_ptr<PendingChange>> changes) {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, engineQ);
            const SaveLoopResult result = runSaveLoop(changes, ctx);
            std::cerr << "case 6: " << result.error.toStdString() << "\n";
            return result;
        };

        // 6a. rekordbox (two "Ref") is the reference, Engine has one: the
        //     domain's alignment carries both twins' tracks into Engine and
        //     takes out x99, which rekordbox lists outside "Ref".
        const std::vector<domain::PlaylistCatalog> catalogs = {
            {"rekordbox", {catalogRow("rekordbox", "1", file(A01), {"Ref"}), catalogRow("rekordbox", "2", file(A02), {"Ref"}),
                           catalogRow("rekordbox", "3", file(A03)), catalogRow("rekordbox", "9", file(X99))}},
            {"onelibrary", {catalogRow("onelibrary", "101", file(A01)), catalogRow("onelibrary", "102", file(A02)),
                            catalogRow("onelibrary", "103", file(A03))}},
            {"engine", {catalogRow("engine", std::to_string(engineId[A01]), file(A01), {"Ref"}),
                        catalogRow("engine", std::to_string(engineId[A02]), file(A02)),
                        catalogRow("engine", std::to_string(engineId[A03]), file(A03)),
                        catalogRow("engine", std::to_string(engineId[X99]), file(X99), {"Ref"})}},
        };
        const auto key = [](const std::string &f) { return f; };
        const domain::PlaylistDifference *refDiff = nullptr;
        const auto differences = domain::findPlaylistDifferences(catalogs, key);
        for (const auto &d : differences) {
            refDiff = d.name == "Ref" ? &d : refDiff;
        }
        assert(refDiff != nullptr);
        const auto refAlignments = domain::alignTo(*refDiff, "rekordbox", catalogs, key);
        bool unionReachesEngine = false;
        for (const auto &a : refAlignments) {
            unionReachesEngine = unionReachesEngine || (a.format == "engine" && a.add.size() == 1 && a.remove.size() == 1);
        }
        assert(unionReachesEngine && "the reference's union would add a02 and take x99 out of Engine");
        const auto alignRef = [&] {
            return std::make_shared<AlignPlaylistChange>(pioneerQ, engineQ, "Ref", "rekordbox", refAlignments, 1);
        };
        {
            const auto result = run({alignRef()});
            assert(result.appliedIds.isEmpty() && result.error == calm("rekordbox", "Ref"));
            assert(members(engine, "Ref") == engineRef && "Engine's Ref untouched");
            assert(infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(pioneer)).playlistCountAtPath("Ref") == 0
                   && "OneLibrary gets no Ref");
        }
        std::cout << "case 6a (a twinned reference refuses the save) OK\n";

        // 6b. Engine (two "G/K") is the reference; rekordbox, with one,
        //     is the library written.
        {
            domain::PlaylistAlignment toPdb;
            toPdb.format = "rekordbox";
            toPdb.add = {catalogRow("rekordbox", "3", file(A03))};
            const auto result = run({std::make_shared<AlignPlaylistChange>(
                pioneerQ, engineQ, "G/K", "engine", std::vector<domain::PlaylistAlignment>{toPdb}, 1)});
            assert(result.appliedIds.isEmpty() && result.error == calm("Engine DJ", "G/K"));
            assert(infrastructure::rekordbox::PdbRowWriter(pdbFile).playlistTrackIds(gk).empty()
                   && "rekordbox's G/K untouched");
        }
        std::cout << "case 6b (Engine twins refuse the save) OK\n";

        // 6c. A folder and a playlist at one path in rekordbox: two, not
        //     the folder's "no playlist" and not the playlist alone.
        {
            domain::PlaylistAlignment toPdb;
            toPdb.format = "rekordbox";
            toPdb.add = {catalogRow("rekordbox", "1", file(A01))};
            const auto result = run({std::make_shared<AlignPlaylistChange>(
                pioneerQ, engineQ, "F1", "engine", std::vector<domain::PlaylistAlignment>{toPdb}, 1)});
            assert(result.appliedIds.isEmpty() && result.error == calm("rekordbox", "F1"));
        }
        std::cout << "case 6c (a folder and a playlist at one path refuse the save) OK\n";

        // 6d. A second, unrelated change staged in the same save is
        //     rolled back with it.
        {
            const auto result =
                run({std::make_shared<CreateEnginePlaylistChange>(engineQ, "Unrelated", 1), alignRef()});
            assert(result.appliedIds.isEmpty() && !result.error.isEmpty());
            assert(engineCount("Unrelated") == 0 && "the unrelated playlist is rolled back too");
            assert(members(engine, "Ref") == engineRef);
        }
        std::cout << "case 6d (the whole save is rolled back, the unrelated change too) OK\n";

        // 6e. A playlist an earlier change of the SAME save made at the
        //     path: Engine is counted where the save writes it (its
        //     scratch copy), not on the stick.
        {
            domain::PlaylistAlignment toEngine;
            toEngine.format = "engine";
            toEngine.add = {engineRow(engineId[A02])};
            const auto result = run({std::make_shared<EngineSlashTwin>(engineQ, "H/L"),
                                     std::make_shared<AlignPlaylistChange>(
                                         QString(), engineQ, "H/L", "rekordbox",
                                         std::vector<domain::PlaylistAlignment>{toEngine}, 1)});
            assert(result.appliedIds.isEmpty() && result.error == calm("Engine DJ", "H/L"));
            assert(engineCount("H/L") == 1 && "the earlier change is rolled back");
        }
        std::cout << "case 6e (a twin made earlier in the same save is counted where the save writes) OK\n";

        // 7. Review follow-up 2. The counts as the scan saw them: an
        //    earlier change of the save renames Engine's folder "G", so
        //    the stick now shows one "G/K", yet the alignment was computed
        //    while there were two and may hold both twins' tracks.
        {
            const PlaylistTwins atScan = twinnedPlaylistPaths(pioneerQ, engineQ);
            assert(atScan.contains("G/K") && atScan.at("G/K").at("engine") == 2 && !atScan.at("G/K").contains("rekordbox"));
            assert(atScan.contains("Twin") && atScan.at("Twin").at("rekordbox") == 2
                   && atScan.at("Twin").at("onelibrary") == 2 && !atScan.at("Twin").contains("engine"));
            assert(!atScan.contains("Solo") && "a path one playlist spells is not a twin");
            domain::PlaylistAlignment toPdb;
            toPdb.format = "rekordbox";
            toPdb.add = {catalogRow("rekordbox", "3", file(A03))};
            const auto result = run({std::make_shared<EngineRename>(engineQ, "G", "G2"),
                                     std::make_shared<AlignPlaylistChange>(
                                         pioneerQ, engineQ, "G/K", "engine", std::vector<domain::PlaylistAlignment>{toPdb},
                                         1, atScan.at("G/K"))});
            assert(result.appliedIds.isEmpty() && result.error == calm("Engine DJ", "G/K"));
            assert(infrastructure::rekordbox::PdbRowWriter(pdbFile).playlistTrackIds(gk).empty()
                   && "rekordbox's G/K untouched");
            assert(engineCount("G/K") == 2 && engineCount("G2/K") == 0 && "the rename is rolled back");
        }
        std::cout << "case 7a (twins the scan saw refuse the save after an earlier change merged them) OK\n";

        // 7b. Every library with twins is named, in one sentence.
        {
            domain::PlaylistAlignment toPdb;
            toPdb.format = "rekordbox";
            toPdb.add = {catalogRow("rekordbox", "1", file(A01))};
            const std::vector<domain::PlaylistAlignment> alignments{toPdb};
            const auto soloBefore = pdbMembers(pioneer, "Solo");
            const auto refusal = [&](const std::string &path, std::map<std::string, int> atScan) {
                const auto result = run({std::make_shared<AlignPlaylistChange>(pioneerQ, engineQ, path, "engine",
                                                                               alignments, 1, std::move(atScan))});
                assert(result.appliedIds.isEmpty());
                return result.error;
            };
            assert(refusal("Twin", {})
                   == QStringLiteral("rekordbox has 2 playlists named \"Twin\" and OneLibrary has 2, so nothing was "
                                     "changed. Rename the extra ones in rekordbox or Engine DJ first."));
            assert(refusal("Solo", {{"rekordbox", 2}, {"onelibrary", 3}, {"engine", 2}})
                   == QStringLiteral("rekordbox has 2 playlists named \"Solo\", OneLibrary has 3 and Engine DJ has 2, "
                                     "so nothing was changed. Rename the extra ones in rekordbox or Engine DJ first."));
            assert(refusal("Solo", {{"engine", 3}})
                   == QStringLiteral("Engine DJ has 3 playlists named \"Solo\", so nothing was changed. "
                                     "Rename all but one of them in rekordbox or Engine DJ first."));
            assert(pdbMembers(pioneer, "Solo") == soloBefore && "rekordbox's Solo untouched");
        }
        std::cout << "case 7b (the refusal names every library with twins) OK\n";

        // 7c. A rekordbox playlist gone since the scan.
        {
            domain::PlaylistAlignment toPdb;
            toPdb.format = "rekordbox";
            toPdb.add = {catalogRow("rekordbox", "1", file(A01))};
            const auto result = run({std::make_shared<AlignPlaylistChange>(
                pioneerQ, engineQ, "Nowhere", "engine", std::vector<domain::PlaylistAlignment>{toPdb}, 1)});
            assert(result.appliedIds.isEmpty()
                   && result.error == QStringLiteral("rekordbox has no playlist \"Nowhere\" any more, so nothing was changed. "
                                                 "Open Library Health again, then choose the library to follow once more."));
        }
        std::cout << "case 7c (a rekordbox playlist gone since the scan) OK\n";

        // 7d. Counting never writes to the stick (#110): a refused save
        //     and a save that writes Engine only leave rekordbox's folder
        //     (export.pdb, exportLibrary.db, no -shm or -wal made beside
        //     it) byte for byte as it was, and the refused one Engine's
        //     folder too.
        {
            const fs::path rekordboxDir = pioneer / "rekordbox";
            const std::string oneLibraryDb = pathToUtf8(rekordboxDir / "exportLibrary.db");
            {
                // Folds the fixture's WAL into the database; closing the
                // last connection removes -wal and -shm.
                infrastructure::onelibrary::SqlCipherLibrary lib;
                infrastructure::onelibrary::SqlCipherDb conn(lib, oneLibraryDb, /*readOnly=*/false);
                conn.exec(infrastructure::onelibrary::oneLibraryKeyPragma(oneLibraryDb));
                conn.exec("PRAGMA wal_checkpoint(TRUNCATE)");
            }
            const auto sidecars = [&] {
                return fs::exists(oneLibraryDb + "-shm") || fs::exists(oneLibraryDb + "-wal");
            };
            assert(!sidecars() && "the case starts with no -shm or -wal");
            // Relative name, size and SHA-256 of every file under `dir`.
            const auto listing = [](const fs::path &dir) {
                std::map<std::string, std::pair<std::uintmax_t, QByteArray>> out;
                for (const auto &e : fs::recursive_directory_iterator(dir)) {
                    if (!e.is_regular_file()) {
                        continue;
                    }
                    QFile f(pathToQString(e.path()));
                    assert(f.open(QIODevice::ReadOnly));
                    out[pathToUtf8(fs::relative(e.path(), dir))] = {
                        e.file_size(), QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha256)};
                }
                return out;
            };
            const auto engineSolo = members(engine, "Solo");
            assert(std::find(engineSolo.begin(), engineSolo.end(), engineId[A03]) == engineSolo.end());
            const auto pioneerBefore = listing(pioneer);
            const auto engineBefore = listing(engine);

            // Refused by Engine's twins after rekordbox and OneLibrary
            // were counted; the save writes rekordbox only.
            domain::PlaylistAlignment toPdb;
            toPdb.format = "rekordbox";
            toPdb.add = {catalogRow("rekordbox", "3", file(A03))};
            const auto refused = run({std::make_shared<AlignPlaylistChange>(
                pioneerQ, engineQ, "G/K", "engine", std::vector<domain::PlaylistAlignment>{toPdb}, 1)});
            assert(refused.appliedIds.isEmpty() && refused.error == calm("Engine DJ", "G/K"));
            assert(!sidecars() && "the refused save made no -shm or -wal");
            assert(listing(pioneer) == pioneerBefore && "the refused save left rekordbox's folder as it was");
            assert(listing(engine) == engineBefore && "the refused save left Engine's folder as it was");

            // Engine only: a03 into "Solo", counted in every library.
            domain::PlaylistAlignment toEngine;
            toEngine.format = "engine";
            toEngine.add = {engineRow(engineId[A03])};
            const auto saved = run({std::make_shared<AlignPlaylistChange>(
                pioneerQ, engineQ, "Solo", "rekordbox", std::vector<domain::PlaylistAlignment>{toEngine}, 1)});
            assert(saved.error.isEmpty() && saved.appliedIds.size() == 1);
            auto expected = engineSolo;
            expected.push_back(engineId[A03]);
            assert(members(engine, "Solo") == expected && "Engine was written");
            assert(!sidecars() && "the Engine save made no -shm or -wal");
            assert(listing(pioneer) == pioneerBefore && "the Engine save left rekordbox's folder as it was");
        }
        std::cout << "case 7d (counting leaves the stick as it was) OK\n";
    }
    // 8. Compare Playlists makes a playlist in Engine that only the
    //    reference has (#327): it carries the reference's own node titles,
    //    so a missing folder is built with the reference's title and a
    //    title holding "/" stays one node. Never a split of the joined
    //    path (#324 replaces the joined paths).
    {
        using Titles = std::vector<std::string>;
        const auto engineNodes = [&] {
            std::vector<Titles> out;
            for (const auto &info : infrastructure::engine::listEnginePlaylists(pathToUtf8(engine))) {
                out.push_back(info.titles);
            }
            return out;
        };
        const auto has = [&](const Titles &titles) {
            const auto all = engineNodes();
            return std::count(all.begin(), all.end(), titles);
        };
        const auto engineMembers = [&](const Titles &titles) {
            auto db = djinterop::engine::load_database(pathToUtf8(engine));
            std::optional<djinterop::playlist> at;
            for (const auto &title : titles) {
                std::optional<djinterop::playlist> next;
                for (const auto &pl : at ? at->children() : db.root_playlists()) {
                    next = pl.name() == title ? std::optional<djinterop::playlist>(pl) : next;
                }
                if (!next) {
                    return std::vector<std::int64_t>{-1};
                }
                at = next;
            }
            std::vector<std::int64_t> ids;
            for (const auto &t : at->tracks()) {
                ids.push_back(t.id());
            }
            return ids;
        };
        domain::PlaylistAlignment toEngine;
        toEngine.format = "engine";
        toEngine.create = true;
        toEngine.add = {engineRow(engineId[A01])};
        const auto align = [&](const std::string &path, const Titles &titles) {
            return std::make_shared<AlignPlaylistChange>(pioneerQ, engineQ, path, "rekordbox",
                                                         std::vector<domain::PlaylistAlignment>{toEngine}, 1, std::map<std::string, int>{}, titles);
        };
        // a. Inside a folder Engine has.
        {
            const auto result = save(align("F1/New", {"F1", "New"}));
            assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
            assert(has({"F1", "New"}) == 1 && has({"F1"}) == 1 && "made in the folder F1, no second F1");
            assert((engineMembers({"F1", "New"}) == std::vector<std::int64_t>{engineId[A01]}));
        }
        // b. Inside a folder Engine lacks: built, with the reference's title.
        {
            const auto result = save(align("Missing/Inner", {"Missing", "Inner"}));
            assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
            assert(has({"Missing"}) == 1 && has({"Missing", "Inner"}) == 1 && "the folder is built");
            assert((engineMembers({"Missing", "Inner"}) == std::vector<std::int64_t>{engineId[A01]}));
        }
        // c. A top-level title holding "/": one node, no folder "X ".
        {
            const auto result = save(align("X / Y", {"X / Y"}));
            assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
            assert(has({"X / Y"}) == 1 && has({"X "}) == 0 && has({"X ", " Y"}) == 0 && "one node, no chain");
            assert((engineMembers({"X / Y"}) == std::vector<std::int64_t>{engineId[A01]}));
        }
        // d. "/" in the folder's title and in the playlist's: one node each.
        {
            const auto result = save(align("Fold / er/Li / st", {"Fold / er", "Li / st"}));
            assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
            assert(has({"Fold / er"}) == 1 && has({"Fold / er", "Li / st"}) == 1);
            assert(has({"Fold "}) == 0 && has({"Fold / er", "Li "}) == 0 && "no chain from a split");
            assert((engineMembers({"Fold / er", "Li / st"}) == std::vector<std::int64_t>{engineId[A01]}));
        }
        // e. Without the reference's titles a missing folder is still
        //    refused (the editor and the import never need one).
        {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, engineQ);
            const SaveLoopResult result = runSaveLoop({align("Absent/Kid", {})}, ctx);
            assert(!result.error.isEmpty() && "refused without titles");
            assert(has({"Absent"}) == 0 && has({"Absent", "Kid"}) == 0);
        }
    }
    std::cout << "case 8 (Compare Playlists makes a nested playlist in Engine from the reference's own titles) OK\n";

    // 6. The order of the reference's playlist is the order written (#334).
    //    "Ord" lists a03, a01, a02; by file key that is a01, a02, a03.
    //    Following Engine creates it in rekordbox and OneLibrary, following
    //    rekordbox creates it in Engine, each in the reference's order.
    {
        const auto key = [](const std::string &f) { return f; };
        const auto positioned = [](domain::Track t, int position) {
            t.playlists.push_back({"Ord", position});
            return t;
        };
        const auto findOrd = [&](const std::vector<domain::PlaylistCatalog> &catalogs) {
            for (const auto &d : domain::findPlaylistDifferences(catalogs, key)) {
                if (d.name == "Ord") {
                    return d;
                }
            }
            assert(false && "Ord is listed");
            return domain::PlaylistDifference{};
        };
        const std::vector<std::string> files{file(A01), file(A02), file(A03)};
        {
            const std::vector<domain::PlaylistCatalog> catalogs = {
                {"rekordbox", {catalogRow("rekordbox", "1", file(A01)), catalogRow("rekordbox", "2", file(A02)),
                               catalogRow("rekordbox", "3", file(A03))}},
                {"onelibrary", {catalogRow("onelibrary", "101", file(A01)), catalogRow("onelibrary", "102", file(A02)),
                                catalogRow("onelibrary", "103", file(A03))}},
                {"engine", {positioned(catalogRow("engine", std::to_string(engineId[A01]), file(A01)), 1),
                            positioned(catalogRow("engine", std::to_string(engineId[A02]), file(A02)), 2),
                            positioned(catalogRow("engine", std::to_string(engineId[A03]), file(A03)), 0)}},
            };
            const auto alignments = domain::alignTo(findOrd(catalogs), "engine", catalogs, key);
            assert(alignments.size() == 2);
            const auto result = save(std::make_shared<AlignPlaylistChange>(pioneerQ, engineQ, "Ord", "engine", alignments, 1));
            assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
            assert((pdbMembers(pioneer, "Ord") == std::vector<uint32_t>{3, 1, 2}) && "rekordbox: the reference's order");
            assert((oneLibraryMembers(pioneer, "Ord", files) == std::vector<std::string>{file(A03), file(A01), file(A02)})
                   && "OneLibrary: the reference's order");
        }
        {
            const std::vector<domain::PlaylistCatalog> catalogs = {
                {"rekordbox", {positioned(catalogRow("rekordbox", "1", file(A01)), 1),
                               positioned(catalogRow("rekordbox", "2", file(A02)), 2),
                               positioned(catalogRow("rekordbox", "3", file(A03)), 0)}},
                {"engine", {catalogRow("engine", std::to_string(engineId[A01]), file(A01)),
                            catalogRow("engine", std::to_string(engineId[A02]), file(A02)),
                            catalogRow("engine", std::to_string(engineId[A03]), file(A03))}},
            };
            const auto alignments = domain::alignTo(findOrd(catalogs), "rekordbox", catalogs, key);
            assert(alignments.size() == 1 && alignments[0].format == "engine");
            const auto result =
                save(std::make_shared<AlignPlaylistChange>(pioneerQ, engineQ, "Ord", "rekordbox", alignments, 1));
            assert(result.appliedIds.size() == 1 && result.skippedIds.isEmpty());
            assert((members(engine, "Ord") == std::vector<std::int64_t>{engineId[A03], engineId[A01], engineId[A02]})
                   && "Engine: the reference's order");
        }
    }
    std::cout << "case 6 (a created playlist holds the reference's order in every library) OK\n";

    // 7. Additions to a playlist that already exists (#334). The reference
    //    lists a03, a02, a01 (z, m, a; by file key a, m, z); the target
    //    already holds a02 (m). After the save the target keeps m in place
    //    and appends the others in the reference's relative order: m, z, a.
    {
        const auto key = [](const std::string &f) { return f; };
        const auto in = [](const char *name, domain::Track t, int position) {
            t.playlists.push_back({name, position});
            return t;
        };
        const auto findNamed = [&](const std::vector<domain::PlaylistCatalog> &catalogs, const char *name) {
            for (const auto &d : domain::findPlaylistDifferences(catalogs, key)) {
                if (d.name == name) {
                    return d;
                }
            }
            assert(false && "the playlist is listed");
            return domain::PlaylistDifference{};
        };
        const std::vector<std::string> files{file(A01), file(A02), file(A03)};
        // Following Engine: rekordbox and OneLibrary first get "Ex" holding m only.
        {
            const std::vector<domain::PlaylistCatalog> seed = {
                {"rekordbox", {catalogRow("rekordbox", "1", file(A01)), catalogRow("rekordbox", "2", file(A02)),
                               catalogRow("rekordbox", "3", file(A03))}},
                {"onelibrary", {catalogRow("onelibrary", "101", file(A01)), catalogRow("onelibrary", "102", file(A02)),
                                catalogRow("onelibrary", "103", file(A03))}},
                {"engine", {catalogRow("engine", std::to_string(engineId[A01]), file(A01)),
                            in("Ex", catalogRow("engine", std::to_string(engineId[A02]), file(A02)), 0),
                            catalogRow("engine", std::to_string(engineId[A03]), file(A03))}},
            };
            const auto first = domain::alignTo(findNamed(seed, "Ex"), "engine", seed, key);
            assert(first.size() == 2);
            assert(save(std::make_shared<AlignPlaylistChange>(pioneerQ, engineQ, "Ex", "engine", first, 1))
                       .appliedIds.size() == 1);
            assert((pdbMembers(pioneer, "Ex") == std::vector<uint32_t>{2}));
            const std::vector<domain::PlaylistCatalog> catalogs = {
                {"rekordbox", {catalogRow("rekordbox", "1", file(A01)),
                               in("Ex", catalogRow("rekordbox", "2", file(A02)), 0), catalogRow("rekordbox", "3", file(A03))}},
                {"onelibrary", {catalogRow("onelibrary", "101", file(A01)),
                                in("Ex", catalogRow("onelibrary", "102", file(A02)), 0),
                                catalogRow("onelibrary", "103", file(A03))}},
                {"engine", {in("Ex", catalogRow("engine", std::to_string(engineId[A01]), file(A01)), 2),
                            in("Ex", catalogRow("engine", std::to_string(engineId[A02]), file(A02)), 1),
                            in("Ex", catalogRow("engine", std::to_string(engineId[A03]), file(A03)), 0)}},
            };
            const auto alignments = domain::alignTo(findNamed(catalogs, "Ex"), "engine", catalogs, key);
            assert(alignments.size() == 2 && !alignments[0].create && !alignments[1].create);
            assert(save(std::make_shared<AlignPlaylistChange>(pioneerQ, engineQ, "Ex", "engine", alignments, 1))
                       .appliedIds.size() == 1);
            assert((pdbMembers(pioneer, "Ex") == std::vector<uint32_t>{2, 3, 1}) && "rekordbox: m kept, z then a");
        }
        // Following rekordbox: Engine first gets "Ex2" holding m only, then z and a.
        {
            const std::vector<domain::PlaylistCatalog> seed = {
                {"rekordbox", {catalogRow("rekordbox", "1", file(A01)),
                               in("Ex2", catalogRow("rekordbox", "2", file(A02)), 0), catalogRow("rekordbox", "3", file(A03))}},
                {"engine", {catalogRow("engine", std::to_string(engineId[A01]), file(A01)),
                            catalogRow("engine", std::to_string(engineId[A02]), file(A02)),
                            catalogRow("engine", std::to_string(engineId[A03]), file(A03))}},
            };
            const auto first = domain::alignTo(findNamed(seed, "Ex2"), "rekordbox", seed, key);
            assert(first.size() == 1);
            assert(save(std::make_shared<AlignPlaylistChange>(pioneerQ, engineQ, "Ex2", "rekordbox", first, 1))
                       .appliedIds.size() == 1);
            assert((members(engine, "Ex2") == std::vector<std::int64_t>{engineId[A02]}));
            const std::vector<domain::PlaylistCatalog> catalogs = {
                {"rekordbox", {in("Ex2", catalogRow("rekordbox", "1", file(A01)), 2),
                               in("Ex2", catalogRow("rekordbox", "2", file(A02)), 1),
                               in("Ex2", catalogRow("rekordbox", "3", file(A03)), 0)}},
                {"engine", {catalogRow("engine", std::to_string(engineId[A01]), file(A01)),
                            in("Ex2", catalogRow("engine", std::to_string(engineId[A02]), file(A02)), 0),
                            catalogRow("engine", std::to_string(engineId[A03]), file(A03))}},
            };
            const auto alignments = domain::alignTo(findNamed(catalogs, "Ex2"), "rekordbox", catalogs, key);
            assert(alignments.size() == 1 && !alignments[0].create);
            assert(save(std::make_shared<AlignPlaylistChange>(pioneerQ, engineQ, "Ex2", "rekordbox", alignments, 1))
                       .appliedIds.size() == 1);
            assert((members(engine, "Ex2") == std::vector<std::int64_t>{engineId[A02], engineId[A03], engineId[A01]})
                   && "Engine: m kept, z then a");
        }
    }
    std::cout << "case 7 (adds to an existing playlist go after its members, in the reference's order) OK\n";

    // 9. Engine playlists by id (#324). A root playlist titled "Tw/Pl" and
    //    the folder Tw holding "Pl" spell one path. With the reference's
    //    titles the change finds the one it means, writes only it, and the
    //    path is not refused as ambiguous. Without titles the twins are
    //    still refused, nothing written.
    {
        {
            auto db = djinterop::engine::load_database(pathToUtf8(engine));
            db.create_root_playlist("Tw/Pl");
            db.create_root_playlist("Tw").create_sub_playlist("Pl");
        }
        using Titles = std::vector<std::string>;
        const std::int64_t flat = infrastructure::engine::resolveEnginePlaylistId(pathToUtf8(engine), Titles{"Tw/Pl"});
        const std::int64_t nested = infrastructure::engine::resolveEnginePlaylistId(pathToUtf8(engine), Titles{"Tw", "Pl"});
        assert(flat != nested);
        {
            // The scan tells the two apart by the id its members carry.
            std::map<std::vector<std::string>, std::int64_t> scanned;
            for (const auto &node : infrastructure::engine::listEnginePlaylists(pathToUtf8(engine))) {
                scanned[node.titles] = node.id;
            }
            assert(scanned.at(Titles{"Tw/Pl"}) == flat && scanned.at(Titles{"Tw", "Pl"}) == nested);
        }
        const auto listed = [&](std::int64_t id) {
            return infrastructure::engine::engineTrackIdsInPlaylistById(pathToUtf8(engine), id);
        };
        domain::PlaylistAlignment toEngine;
        toEngine.format = "engine";
        toEngine.add = {engineRow(engineId[A01]), engineRow(engineId[A02])};
        const auto run = [&](const Titles &titles) {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, engineQ);
            return runSaveLoop({std::make_shared<AlignPlaylistChange>(
                                   pioneerQ, engineQ, "Tw/Pl", "rekordbox", std::vector<domain::PlaylistAlignment>{toEngine}, 1,
                                   std::map<std::string, int>{}, titles)},
                               ctx);
        };
        const auto refused = run({});
        assert(!refused.error.isEmpty() && "twins by path, no titles: refused");
        assert(listed(flat).empty() && listed(nested).empty() && "nothing written");
        {
            // As production passes it when the scan could not plan from one
            // playlist: it saw two Engine playlists at the path and planned
            // from the union of both, so titles at apply do not make it
            // safe. Refused, nothing written.
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, engineQ);
            const auto r = runSaveLoop({std::make_shared<AlignPlaylistChange>(
                                           pioneerQ, engineQ, "Tw/Pl", "rekordbox",
                                           std::vector<domain::PlaylistAlignment>{toEngine}, 1,
                                           std::map<std::string, int>{{"engine", 2}}, Titles{"Tw/Pl"})},
                                       ctx);
            assert(!r.error.isEmpty() && "twins seen at the scan still refuse");
            assert(listed(flat).empty() && listed(nested).empty() && "nothing written");
        }
        const auto flatSaved = run({"Tw/Pl"});
        assert(flatSaved.error.isEmpty() && flatSaved.appliedIds.size() == 1);
        assert((listed(flat) == std::vector<std::int64_t>{engineId[A01], engineId[A02]}));
        assert(listed(nested).empty() && "the folder's playlist is not touched");
        // The same, the other way: the nested one by its titles.
        toEngine.remove = {engineRow(engineId[A01])};
        toEngine.add = {engineRow(engineId[A03])};
        const auto nestedSaved = run({"Tw", "Pl"});
        assert(nestedSaved.error.isEmpty());
        assert((listed(nested) == std::vector<std::int64_t>{engineId[A03]}));
        assert((listed(flat) == std::vector<std::int64_t>{engineId[A01], engineId[A02]}) && "the flat one is untouched");
        {
            // What the scan plans from: the ids the reader puts on each
            // member are the ids listEnginePlaylists reports for the twins.
            std::map<std::int64_t, std::set<std::uint32_t>> idsOfTrack;
            for (const auto &track : infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(engine)).readTracks()) {
                for (const auto &m : track.playlists) {
                    if (m.name == "Tw/Pl") {
                        idsOfTrack[std::stoll(track.sourceId)].insert(m.playlistId);
                    }
                }
            }
            assert((idsOfTrack.at(engineId[A01]) == std::set<std::uint32_t>{static_cast<std::uint32_t>(flat)}));
            assert((idsOfTrack.at(engineId[A02]) == std::set<std::uint32_t>{static_cast<std::uint32_t>(flat)}));
            assert((idsOfTrack.at(engineId[A03]) == std::set<std::uint32_t>{static_cast<std::uint32_t>(nested)}));
        }
        {
            // The scan found the flat playlist and the save, by then, finds
            // another (an earlier change of the save deleted and recreated
            // the folder's playlist): refused, nothing written.
            const auto bytesOfDb = [&] {
                QFile f(pathToQString(engine / "Database2" / "m.db"));
                assert(f.open(QIODevice::ReadOnly));
                return f.readAll();
            };
            const QByteArray before = bytesOfDb();
            domain::PlaylistAlignment more;
            more.format = "engine";
            more.add = {engineRow(engineId[A03])};
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, engineQ);
            const auto r = runSaveLoop({std::make_shared<AlignPlaylistChange>(
                                           pioneerQ, engineQ, "Tw/Pl", "rekordbox",
                                           std::vector<domain::PlaylistAlignment>{more}, 1, std::map<std::string, int>{},
                                           Titles{"Tw", "Pl"}, flat)},
                                       ctx);
            assert(!r.error.isEmpty() && r.error.contains(QStringLiteral("open Library Health again"), Qt::CaseInsensitive));
            assert(bytesOfDb() == before && "m.db unchanged");
            assert((listed(nested) == std::vector<std::int64_t>{engineId[A03]}));
            // The same plan against the playlist it was built from goes through.
            SaveContext ok(token, application::NullProgressReporter::instance(), nullptr, {}, engineQ);
            const auto r2 = runSaveLoop({std::make_shared<AlignPlaylistChange>(
                                            pioneerQ, engineQ, "Tw/Pl", "rekordbox",
                                            std::vector<domain::PlaylistAlignment>{more}, 1, std::map<std::string, int>{},
                                            Titles{"Tw/Pl"}, flat)},
                                        ok);
            assert(r2.error.isEmpty());
            assert((listed(flat) == std::vector<std::int64_t>{engineId[A01], engineId[A02], engineId[A03]}));
        }
        // The reference spells it "Ch/Pl" as one title; Engine has only the
        // chain Ch > Pl: another playlist that only reads the same, left as
        // it is. So is one the change has no titles to tell by.
        {
            auto db = djinterop::engine::load_database(pathToUtf8(engine));
            db.create_root_playlist("Ch").create_sub_playlist("Pl");
        }
        {
            domain::PlaylistAlignment toCh;
            toCh.format = "engine";
            toCh.add = {engineRow(engineId[A02])};
            const auto follow = [&](const Titles &titles) {
                SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, engineQ);
                return runSaveLoop({std::make_shared<AlignPlaylistChange>(
                                       pioneerQ, engineQ, "Ch/Pl", "rekordbox",
                                       std::vector<domain::PlaylistAlignment>{toCh}, 1, std::map<std::string, int>{}, titles)},
                                   ctx);
            };
            const std::int64_t chained = infrastructure::engine::resolveEnginePlaylistId(pathToUtf8(engine), Titles{"Ch", "Pl"});
            for (const Titles &titles : {Titles{"Ch/Pl"}, Titles{}}) {
                const auto r = follow(titles);
                assert(r.appliedIds.isEmpty() && r.error.contains(QStringLiteral("Library Health again")));
                assert(listed(chained).empty() && "the chain's playlist is not touched");
            }
            const auto r = follow(Titles{"Ch", "Pl"});
            assert(r.error.isEmpty() && (listed(chained) == std::vector<std::int64_t>{engineId[A02]}));
        }
        // Two playlists of one title in different folders: each by its own titles.
        {
            auto db = djinterop::engine::load_database(pathToUtf8(engine));
            db.create_root_playlist("SameA").create_sub_playlist("Same");
            db.create_root_playlist("SameB").create_sub_playlist("Same");
        }
        domain::PlaylistAlignment toSame;
        toSame.format = "engine";
        toSame.add = {engineRow(engineId[A03])};
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, engineQ);
        const auto r = runSaveLoop({std::make_shared<AlignPlaylistChange>(
                                       pioneerQ, engineQ, "SameB/Same", "rekordbox",
                                       std::vector<domain::PlaylistAlignment>{toSame}, 1, std::map<std::string, int>{},
                                       Titles{"SameB", "Same"})},
                                   ctx);
        assert(r.error.isEmpty());
        assert((listed(infrastructure::engine::resolveEnginePlaylistId(pathToUtf8(engine), Titles{"SameB", "Same"}))
                == std::vector<std::int64_t>{engineId[A03]}));
        assert(listed(infrastructure::engine::resolveEnginePlaylistId(pathToUtf8(engine), Titles{"SameA", "Same"})).empty());
    }
    std::cout << "case 9 (Engine playlists by id: a title holding a slash, same-named playlists in two folders) OK\n";

    // 10. The scan's choice of one Engine twin (#324), through the functions
    //     the Library Health page calls: the playlist the reference's titles
    //     name alone, and what staging then passes on. Two Engine playlists
    //     spell "Tx/Pl". Titles that name exactly one: written there only,
    //     with the twin count dropped and the id kept together. Titles that
    //     name neither: no id, the twins stay, the save refuses.
    {
        using Titles = std::vector<std::string>;
        {
            auto db = djinterop::engine::load_database(pathToUtf8(engine));
            db.create_root_playlist("Tx/Pl");
            db.create_root_playlist("Tx").create_sub_playlist("Pl");
        }
        const auto nodes = infrastructure::engine::listEnginePlaylists(pathToUtf8(engine));
        const std::int64_t flat = infrastructure::engine::resolveEnginePlaylistId(pathToUtf8(engine), Titles{"Tx/Pl"});
        const std::int64_t nested = infrastructure::engine::resolveEnginePlaylistId(pathToUtf8(engine), Titles{"Tx", "Pl"});
        assert(flat != 0 && nested != 0 && flat != nested);
        assert(domain::engineIdNamedBy(nodes, Titles{"Tx", "Pl"}) == nested);
        assert(domain::engineIdNamedBy(nodes, Titles{"Tx/Pl"}) == flat);
        assert(domain::engineIdNamedBy(nodes, Titles{"Tx", "Other"}) == 0 && "titles naming neither");
        assert(domain::engineIdNamedBy(nodes, Titles{}) == 0 && "no titles");
        {
            // Two nodes of the same titles (never in a valid m.db, but the
            // rule is "exactly one"): no choice.
            auto doubled = nodes;
            doubled.push_back(doubled.front());
            assert(domain::engineIdNamedBy(doubled, doubled.front().titles) == 0);
        }
        const std::map<std::string, int> seen{{"engine", 2}, {"rekordbox", 1}};
        const auto listed = [&](std::int64_t id) {
            return infrastructure::engine::engineTrackIdsInPlaylistById(pathToUtf8(engine), id);
        };
        domain::PlaylistAlignment toEngine;
        toEngine.format = "engine";
        toEngine.add = {engineRow(engineId[A01])};
        const auto stage = [&](const std::map<std::string, std::int64_t> &planned, const std::string &reference,
                               const Titles &titles) {
            auto staged = domain::twinsForStaging(seen, planned, reference);
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, engineQ);
            return std::pair{staged, runSaveLoop({std::make_shared<AlignPlaylistChange>(
                                                     pioneerQ, engineQ, "Tx/Pl", reference,
                                                     std::vector<domain::PlaylistAlignment>{toEngine}, 1, staged.twins, titles,
                                                     staged.engineId)},
                                                 ctx)};
        };
        {
            // Titles naming neither: nothing planned by id, twins kept, refused.
            const auto [staged, result] = stage({}, "rekordbox", Titles{"Tx", "Other"});
            assert(staged.engineId == 0 && staged.twins == seen);
            assert(!result.error.isEmpty() && "the twins refuse");
            assert(listed(flat).empty() && listed(nested).empty() && "nothing written");
        }
        {
            // A plan narrowed for another reference is not this one's.
            const auto [staged, result] = stage({{"onelibrary", nested}}, "rekordbox", Titles{"Tx", "Pl"});
            assert(staged.engineId == 0 && staged.twins.contains("engine"));
            assert(!result.error.isEmpty());
            assert(listed(flat).empty() && listed(nested).empty());
        }
        {
            // Titles naming the nested one: it alone is written to.
            const std::int64_t chosen = domain::engineIdNamedBy(nodes, Titles{"Tx", "Pl"});
            const auto [staged, result] = stage({{"rekordbox", chosen}}, "rekordbox", Titles{"Tx", "Pl"});
            assert(staged.engineId == nested && !staged.twins.contains("engine") && staged.twins.at("rekordbox") == 1);
            assert(result.error.isEmpty() && "the scan's choice goes through");
            assert((listed(nested) == std::vector<std::int64_t>{engineId[A01]}));
            assert(listed(flat).empty() && "the other twin is untouched");
        }
    }
    std::cout << "case 10 (the scan's choice of one Engine twin is staged with its id, or refused) OK\n";

    fs::remove_all(three);
    if (followEngineIntoFolders(pdbFixtures, olFixture) != 0) {
        return 1;
    }
    std::cout << "align_playlist_change_test: all cases passed\n";
    return 0;
}
