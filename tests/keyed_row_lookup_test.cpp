// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The changes a save applies find a file's rows the way the readers list
// them (#152), on a copy of a real stick (tests/fixtures/anonymized_library).
// The readers accept a stored path that is not in normal form (export.pdb's
// "//Contents/..." or "/Contents/./...", Engine's "../Contents//./...") and
// fold letter case and accents; a change looking the file up by the exact
// bytes of its path found no row for it, and skipped that library or failed.
//
// 1. PdbRowWriter::trackIdsForFile(): every spelling found, the same with
//    and without the row index, and a row the writer adds after the first
//    look is found by the next.
// 2. EngineTrackFileIndex: every spelling found; a row added after the
//    first look is found, a row removed or pointed elsewhere is not, and a
//    row pointed at the file is.
// Then each change at Save, with the file's rows planted in another
// spelling only:
// 3. Add to a playlist: export.pdb and Engine.
// 4. Remove from a playlist: export.pdb and Engine.
// 5. Move in a playlist: export.pdb and Engine.
// 6. Place a run in a playlist: export.pdb and Engine.
// 7. Sync after Rekordbox Export's Engine membership: an add and a remove.
// 8. Removing an Engine track named by an id of such a row.
// 9. Import's rehearsal of an entry for a file on the stick already.
//
// Analyse again, Restore original analysis and Copy Analysis call the same
// two lookups with the absolute file (trackIdsForFile(pioneer, file),
// sharedEngineTrackFiles().idsForFile(file)), covered by 1, 2 and the
// changes above. Adding an Engine track, and Import's Engine row, read the
// new row back by the same lookup; createEngineTrack() refuses a second
// row of a file by its key before that, so the read-back cannot be made to
// differ from here.

#include <QString>
#include <QStringList>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "application/path_key.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/engine_membership_change.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/remove_engine_track_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "engine_change_fixture.hpp"
#include "scratch_path.hpp"

#include <sqlite3.h>

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;
using infrastructure::rekordbox::PdbRowWriter;

namespace
{

const QStringList Both{QStringLiteral("rekordbox"), QStringLiteral("engine")};

[[noreturn]] void fail(const std::string &why)
{
    std::cerr << "keyed_row_lookup_test: " << why << "\n";
    std::exit(1);
}

void require(bool ok, const std::string &why)
{
    if (!ok) {
        fail(why);
    }
}

std::string listed(const std::vector<std::int64_t> &ids)
{
    std::string out = "{";
    for (const auto id : ids) {
        out += (out.size() > 1 ? ", " : "") + std::to_string(id);
    }
    return out + "}";
}

struct Stick
{
    testing::EngineChangeStick at;
    std::string pdbFile;

    QString pioneer() const { return at.pioneerPath(); }
    QString engine() const { return at.enginePath(); }
    std::string pioneerUtf8() const { return pathToUtf8(at.pioneer); }
    // The file `relative` (under the stick root) as a reader spells it.
    std::string file(const std::string &relative) const { return pathToUtf8(at.root / pathFromUtf8(relative)); }
};

// A track row in export.pdb whose file_path is `stored` exactly: made under
// a placeholder as long, then pointed at `stored`. Returns its id.
uint32_t plantPdbRow(const Stick &stick, const std::string &stored)
{
    // The same file name (setTrackFilePath writes it in place), in a
    // folder of its own as long as the stored one's.
    static int planted = 0;
    const std::string filename = stored.substr(stored.find_last_of('/') + 1);
    const std::string head = "/Contents/P" + std::to_string(planted++);
    require(stored.size() >= head.size() + 1 + filename.size(), "a stored path as long as its placeholder's parts");
    const std::string placeholder = head + std::string(stored.size() - head.size() - 1 - filename.size(), 'x') + "/" + filename;
    PdbRowWriter rows(stick.pdbFile);
    PdbRowWriter::NewTrack track;
    track.pathOnStick = placeholder;
    track.title = "Spelled " + stored;
    track.date = "2026-11-29";
    const uint32_t id = rows.addTrack(track);
    std::string refusal;
    require(rows.setTrackFilePath(id, filename, stored, &refusal), "planting " + stored + ": " + refusal);
    require(rows.commit(), "export.pdb written");
    return id;
}

std::optional<uint32_t> pdbPlaylistId(const Stick &stick, const std::string &name)
{
    for (const auto &node : PdbRowWriter(stick.pdbFile).playlistTree()) {
        if (node.name == name && node.parentId == 0) {
            return node.id;
        }
    }
    return std::nullopt;
}

void pdbPlaylist(const Stick &stick, const std::string &name, const std::vector<uint32_t> &tracks)
{
    PdbRowWriter rows(stick.pdbFile);
    const uint32_t id = rows.createPlaylist(0, name, false);
    if (!tracks.empty()) {
        rows.appendPlaylistEntries(id, tracks);
    }
    require(rows.commit(), "export.pdb written");
}

std::vector<uint32_t> pdbEntries(const Stick &stick, const std::string &name)
{
    const auto id = pdbPlaylistId(stick, name);
    require(id.has_value(), "export.pdb has " + name);
    return PdbRowWriter(stick.pdbFile).playlistTrackIds(*id);
}

void sql(const std::string &file, const std::string &statement)
{
    sqlite3 *db = nullptr;
    require(sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "open " + file);
    char *error = nullptr;
    const int rc = sqlite3_exec(db, statement.c_str(), nullptr, nullptr, &error);
    const std::string why = error ? error : "";
    sqlite3_free(error);
    sqlite3_close(db);
    require(rc == SQLITE_OK, statement + ": " + why);
}

std::string quoted(const std::string &text)
{
    std::string out = "'";
    for (const char c : text) {
        out += c == '\'' ? std::string("''") : std::string(1, c);
    }
    return out + "'";
}

// An Engine track whose Track.path is `stored` exactly.
std::int64_t plantEngineRow(const Stick &stick, const std::string &stored)
{
    std::int64_t id = 0;
    {
        auto db = djinterop::engine::load_database(stick.at.engineUtf8());
        djinterop::track_snapshot s;
        s.relative_path = "../Contents/Placeholder/" + std::to_string(db.tracks().size()) + ".mp3";
        id = db.create_track(s).id();
    }
    sql(stick.at.db, "UPDATE Track SET path = " + quoted(stored) + " WHERE id = " + std::to_string(id));
    return id;
}

// An Engine playlist at the top level holding `tracks` in order.
void enginePlaylist(const Stick &stick, const std::string &name, const std::vector<std::int64_t> &tracks)
{
    auto db = djinterop::engine::load_database(stick.at.engineUtf8());
    auto list = db.create_root_playlist(name);
    for (const std::int64_t id : tracks) {
        const auto track = db.track_by_id(id);
        require(track.has_value(), "Engine has track " + std::to_string(id));
        list.add_track_back(*track);
    }
}

std::vector<std::int64_t> engineEntries(const Stick &stick, const std::string &name)
{
    return infrastructure::engine::engineTrackIdsInPlaylist(stick.at.engineUtf8(), name);
}

SaveLoopResult save(const Stick &stick, const std::vector<std::shared_ptr<PendingChange>> &changes)
{
    application::CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneer(), stick.engine());
    return runSaveLoop(changes, ctx);
}

void requireLanded(const SaveLoopResult &result, const std::string &what)
{
    if (!result.error.isEmpty()) {
        fail(what + ": the save failed: " + result.error.toStdString());
    }
    require(result.skippedIds.isEmpty(), what + ": the change was applied, not skipped");
}

// A file of the stick's with export.pdb and Engine rows planted in another
// spelling only: "Contents/Keyed/<name>.mp3", stored in export.pdb as
// "//Contents/Keyed/<name>.mp3" and in Engine as "../Contents//Keyed/./<name>.mp3".
struct Planted
{
    std::string file;
    uint32_t pdbId = 0;
    std::int64_t engineId = 0;
};
Planted plant(const Stick &stick, const std::string &name)
{
    Planted p;
    p.file = stick.file("Contents/Keyed/" + name + ".mp3");
    p.pdbId = plantPdbRow(stick, "//Contents/Keyed/" + name + ".mp3");
    p.engineId = plantEngineRow(stick, "../Contents//Keyed/./" + name + ".mp3");
    return p;
}

// One track of the fixture's in each library, to stand beside a planted one.
uint32_t anyPdbTrack(const Stick &stick)
{
    const auto rows = PdbRowWriter(stick.pdbFile).trackFilePaths();
    require(!rows.empty(), "export.pdb has tracks");
    return rows.front().first;
}
std::int64_t anyEngineTrack(const Stick &stick)
{
    const auto tracks = djinterop::engine::load_database(stick.at.engineUtf8()).tracks();
    require(!tracks.empty(), "Engine has tracks");
    return tracks.front().id();
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: keyed_row_lookup_test <anonymized_library dir> [section]\n";
        return 2;
    }
    testing::sandboxSeabassHome(testing::scratchRoot() / "keyed_row_lookup_home");
    Stick stick{testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "keyed_row_lookup"), {}};
    stick.pdbFile = pathToUtf8(stick.at.pioneer / "rekordbox" / "export.pdb");
    // One section alone when named, to see each fail on its own.
    const int only = argc > 2 ? std::atoi(argv[2]) : 0;
    const auto run = [&](int section) { return only == 0 || only == section; };

    // 1. export.pdb's lookup.
    if (run(1)) {
        const uint32_t slashes = plantPdbRow(stick, "//Contents/Spell/p1.mp3");
        const uint32_t dot = plantPdbRow(stick, "/Contents/./Spell/p2.mp3");
        const uint32_t letterCase = plantPdbRow(stick, "/contents/SPELL/P3.mp3");
        for (const bool indexed : {true, false}) {
            PdbRowWriter rows(stick.pdbFile);
            rows.setIndexedForTesting(indexed);
            const std::string how = indexed ? " (indexed)" : " (walked)";
            require(rows.trackIdsForFile(stick.pioneerUtf8(), stick.file("Contents/Spell/p1.mp3")) == std::vector<uint32_t>{slashes},
                    "1: \"//Contents/...\" is the file" + how);
            require(rows.trackIdsForFile(stick.pioneerUtf8(), stick.file("Contents/Spell/p2.mp3")) == std::vector<uint32_t>{dot},
                    "1: \"/Contents/./...\" is the file" + how);
            require(rows.trackIdsForFile(stick.pioneerUtf8(), stick.file("Contents/Spell/p3.mp3")) == std::vector<uint32_t>{letterCase},
                    "1: another letter case is the file" + how);
            require(rows.trackIdsForFile(stick.pioneerUtf8(), stick.file("Contents/Spell/p4.mp3")).empty(),
                    "1: a file with no row has none" + how);
        }
        // A row the writer adds after its first look, found by the next;
        // a row it removes, not.
        PdbRowWriter rows(stick.pdbFile);
        const std::string p1 = stick.file("Contents/Spell/p1.mp3");
        const std::string p5 = stick.file("Contents/Spell/p5.mp3");
        require(rows.trackIdsForFile(stick.pioneerUtf8(), p5).empty(), "1: no row before the add");
        PdbRowWriter::NewTrack track;
        track.pathOnStick = "/Contents/Spell/P5.mp3";
        track.title = "Added after the look";
        track.date = "2026-11-29";
        const uint32_t added = rows.addTrack(track);
        require(rows.trackIdsForFile(stick.pioneerUtf8(), p5) == std::vector<uint32_t>{added},
                "1: a row added after the first look is found");
        require(rows.removeTrack(slashes), "1: a row removed");
        require(rows.trackIdsForFile(stick.pioneerUtf8(), p1).empty(), "1: a removed row is not found");
        // Not committed: export.pdb keeps what was planted.
    }

    // 2. Engine's lookup.
    if (run(2)) {
        const std::string engine = stick.at.engineUtf8();
        const std::int64_t odd = plantEngineRow(stick, "../Contents//Spell/./e1.mp3");
        const std::string e1 = stick.file("Contents/Spell/e1.mp3");
        const std::string e2 = stick.file("Contents/Spell/e2.mp3");
        infrastructure::engine::EngineTrackFileIndex index(engine, engine);
        require(index.idsForFile(e1) == std::vector<std::int64_t>{odd}, "2: \"../Contents//Spell/./...\" is the file, not "
                                                                            + listed(index.idsForFile(e1)));
        const std::int64_t later = plantEngineRow(stick, "../contents/SPELL/E1.mp3");
        require(index.idsForFile(e1) == std::vector<std::int64_t>({odd, later}),
                "2: a row added after the first look is found, not " + listed(index.idsForFile(e1)));
        sql(stick.at.db, "DELETE FROM Track WHERE id = " + std::to_string(odd));
        require(index.idsForFile(e1) == std::vector<std::int64_t>{later}, "2: a removed row is not found, not "
                                                                                + listed(index.idsForFile(e1)));
        // Pointed at another file in place: gone from this one, found for that one.
        sql(stick.at.db, "UPDATE Track SET path = '../Contents/Spell/e2.mp3' WHERE id = " + std::to_string(later));
        require(index.idsForFile(e1).empty(), "2: a row pointed elsewhere is not the file's any more");
        require(index.idsForFile(e2) == std::vector<std::int64_t>{later}, "2: a row pointed at a file is found for it");
        sql(stick.at.db, "DELETE FROM Track WHERE id = " + std::to_string(later));
    }

    const uint32_t otherPdb = anyPdbTrack(stick);
    const std::int64_t otherEngine = anyEngineTrack(stick);

    // 3. Add to a playlist.
    if (run(3)) {
        const Planted p = plant(stick, "add");
        pdbPlaylist(stick, "Keyed Add", {});
        enginePlaylist(stick, "Keyed Add", {});
        requireLanded(save(stick, {std::make_shared<AddToPlaylistChange>(stick.pioneer(), stick.engine(), "Keyed Add", p.file,
                                                                         QStringLiteral("add"), Both)}),
                      "3");
        require(pdbEntries(stick, "Keyed Add") == std::vector<uint32_t>{p.pdbId}, "3: export.pdb's row added");
        require(engineEntries(stick, "Keyed Add") == std::vector<std::int64_t>{p.engineId},
                "3: Engine's row added, not " + listed(engineEntries(stick, "Keyed Add")));
    }

    // 4. Remove from a playlist.
    if (run(4)) {
        const Planted p = plant(stick, "remove");
        pdbPlaylist(stick, "Keyed Remove", {otherPdb, p.pdbId});
        enginePlaylist(stick, "Keyed Remove", {otherEngine, p.engineId});
        requireLanded(save(stick, {std::make_shared<RemoveFromPlaylistChange>(stick.pioneer(), stick.engine(), "Keyed Remove",
                                                                              p.file, QStringLiteral("remove"), Both)}),
                      "4");
        require(pdbEntries(stick, "Keyed Remove") == std::vector<uint32_t>{otherPdb}, "4: export.pdb's entry taken out");
        require(engineEntries(stick, "Keyed Remove") == std::vector<std::int64_t>{otherEngine},
                "4: Engine's entry taken out, not " + listed(engineEntries(stick, "Keyed Remove")));
    }

    // 5. Move in a playlist.
    if (run(5)) {
        const Planted p = plant(stick, "move");
        pdbPlaylist(stick, "Keyed Move", {otherPdb, p.pdbId});
        enginePlaylist(stick, "Keyed Move", {otherEngine, p.engineId});
        requireLanded(save(stick, {std::make_shared<MoveInPlaylistChange>(stick.pioneer(), stick.engine(), "Keyed Move", p.file,
                                                                          QStringLiteral("move"), 0, Both)}),
                      "5");
        require(pdbEntries(stick, "Keyed Move") == std::vector<uint32_t>({p.pdbId, otherPdb}), "5: export.pdb's entry moved");
        require(engineEntries(stick, "Keyed Move") == std::vector<std::int64_t>({p.engineId, otherEngine}),
                "5: Engine's entry moved, not " + listed(engineEntries(stick, "Keyed Move")));
    }

    // 6. Place a run in a playlist.
    if (run(6)) {
        const Planted p = plant(stick, "place");
        pdbPlaylist(stick, "Keyed Place", {otherPdb, p.pdbId});
        enginePlaylist(stick, "Keyed Place", {otherEngine, p.engineId});
        requireLanded(save(stick, {std::make_shared<PlaceInPlaylistChange>(stick.pioneer(), stick.engine(), "Keyed Place",
                                                                           std::vector<std::string>{p.file}, 0, Both)}),
                      "6");
        require(pdbEntries(stick, "Keyed Place") == std::vector<uint32_t>({p.pdbId, otherPdb}), "6: export.pdb's entry placed");
        require(engineEntries(stick, "Keyed Place") == std::vector<std::int64_t>({p.engineId, otherEngine}),
                "6: Engine's entry placed, not " + listed(engineEntries(stick, "Keyed Place")));
    }

    // 7. Sync after Rekordbox Export: Engine's membership.
    if (run(7)) {
        const Planted in = plant(stick, "member-add");
        const Planted out = plant(stick, "member-remove");
        enginePlaylist(stick, "Keyed Member", {otherEngine, out.engineId});
        EngineMembershipChange::Add add{in.file, std::nullopt, "member add"};
        EngineMembershipChange::Remove remove{std::to_string(out.engineId), out.file, "member remove"};
        const auto result = save(stick, {std::make_shared<EngineMembershipChange>(stick.engine(), "Keyed Member",
                                                                                 std::vector{add}, std::vector{remove}, 1)});
        requireLanded(result, "7");
        require(engineEntries(stick, "Keyed Member") == std::vector<std::int64_t>({in.engineId, otherEngine}),
                "7: the row added first and the other taken out, not " + listed(engineEntries(stick, "Keyed Member")));
    }

    // 8. Removing an Engine track by an id of a row in another spelling.
    if (run(8)) {
        const Planted p = plant(stick, "engine-remove");
        domain::Track row;
        row.format = "engine";
        row.sourceId = std::to_string(p.engineId);
        row.filePath = p.file;
        row.title = "engine remove";
        requireLanded(save(stick, {std::make_shared<RemoveEngineTrackChange>(stick.engine(), row, 1)}), "8");
        require(!djinterop::engine::load_database(stick.at.engineUtf8()).track_by_id(p.engineId).has_value(),
                "8: the row is gone");
    }

    // 9. Import's rehearsal of an entry for a file on the stick already.
    if (run(9)) {
        const Planted p = plant(stick, "rehearsed");
        ImportRehearsal rehearsal(stick.pioneer());
        require(rehearsal.usePlaylist("Keyed Rehearsal", true).empty(), "9: the rehearsal has its playlist");
        const std::string why = rehearsal.enter(stick.pioneer(), p.file);
        require(why.empty(), "9: the entry is rehearsed, not refused: " + why);
    }

    std::cout << "keyed_row_lookup_test: all checks passed\n";
    return 0;
}
