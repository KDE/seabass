// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// PlaylistDiffController over the committed anonymized library: the
// playlists it lists, the pair it opens on, the counts of the diff and
// the folded rows within the Engine catalog, and a DeviceLibrary playlist
// held against an Engine one. Every number here was read off the fixture's m.db
// by hand (see the comments), so a controller that dropped an entry, or
// folded one away, fails against the fixture rather than against itself.
//
// argv[1]: tests/fixtures/anonymized_library. The catalogs are copied
// into scratch first: opening m.db may roll a journal back, and
// the fixture itself is never written.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QTest>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <memory>
#include <iostream>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/playlist_tracks_child.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/playlist_diff_controller.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/local/playlist_tracks_children_file.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "fixture_copy.hpp"
#include "progress_wait.hpp"
#include "scratch_path.hpp"
#include "unread_engine_playlists_fixture.hpp"

using seabass::gui::PlaylistDiffController;
using seabass::gui::PlaylistDiffRowModel;
namespace fs = std::filesystem;

namespace
{

void waitUntilIdle(PlaylistDiffController &controller)
{
    assert(seabass::tests::waitUntil([&] { return !controller.busy(); }));
}

int foldRows(const PlaylistDiffRowModel &rows)
{
    int n = 0;
    for (const auto &row : rows.rows()) {
        if (row.kind == QLatin1String("fold")) {
            ++n;
        }
    }
    return n;
}

// Tracks named by id, each a member of the playlists that list it, at the
// positions they list it: a playlist naming "x" twice is one track with
// two memberships, the way a catalog with a duplicate entry reads.
std::vector<seabass::domain::Track> tracksOf(const std::vector<std::pair<std::string, std::vector<std::string>>> &playlists)
{
    std::map<std::string, seabass::domain::Track> byId;
    for (const auto &[name, ids] : playlists) {
        for (int position = 0; position < static_cast<int>(ids.size()); ++position) {
            auto &track = byId[ids[static_cast<std::size_t>(position)]];
            track.sourceId = ids[static_cast<std::size_t>(position)];
            track.title = "Title " + track.sourceId;
            track.artist = "Artist " + track.sourceId;
            track.playlists.push_back({name, position + 1});
        }
    }
    std::vector<seabass::domain::Track> out;
    for (auto &[id, track] : byId) {
        out.push_back(std::move(track));
    }
    return out;
}

// "DC" in the folder "AC" and a top-level "AC/DC" have one path and are two
// playlists (#324): each is listed, with its own tracks, and they compare.
void testTwoPlaylistsOfOnePath()
{
    auto tracks = tracksOf({{"AC/DC", {"x", "y"}}, {"Other", {"x"}}});
    for (auto &track : tracks) {
        for (auto &membership : track.playlists) {
            if (membership.name == "Other") {
                membership.titles = {"Other"};
            } else if (track.sourceId == "x") {
                membership.titles = {"AC", "DC"};
            } else {
                membership.titles = {"AC/DC"};
            }
        }
    }
    const QString inFolder = QStringLiteral("AC/DC (DC in AC)");
    const QString atTop = QStringLiteral("AC/DC (top level)");
    PlaylistDiffController controller;
    controller.setTracksForTesting(std::move(tracks));
    assert((controller.playlistNamesA() == QStringList{inFolder, atTop, QStringLiteral("Other")}));
    controller.setPlaylistA(inFolder);
    controller.setPlaylistB(atTop);
    assert(controller.onlyInAText() == QStringLiteral("Artist x - Title x"));
    assert(controller.onlyInBText() == QStringLiteral("Artist y - Title y"));
    assert(controller.sharedCount() == 0);
}

// Duplicate entries, common in rekordbox playlists: an extra copy on B's
// side is a track only B has, never a silent move.
void testExtraCopyInB()
{
    PlaylistDiffController controller;
    controller.setTracksForTesting(tracksOf({{"A", {"x"}}, {"B", {"x", "x"}}}));
    controller.setPlaylistA(QStringLiteral("A"));
    controller.setPlaylistB(QStringLiteral("B"));
    assert(controller.onlyBCount() == 1);
    assert(controller.movedCount() == 0);
    assert(controller.sharedCount() == 1);
    assert(controller.verdict() == QStringLiteral("B is A plus 1 extra copy."));
    assert(controller.onlyInBText() == QStringLiteral("Artist x - Title x"));
    for (const auto &row : controller.rows()->rows()) {
        assert(row.leftKind != QLatin1String("moved") && row.rightKind != QLatin1String("moved"));
    }
}

// An extra copy on A's side is only in A, and every moved row's partner
// is a row on screen (the folded-partner stub is for folds alone).
void testExtraCopyInAAndPartners()
{
    PlaylistDiffController controller;
    controller.setTracksForTesting(tracksOf({{"A", {"x", "x"}}, {"B", {"x"}}, {"C", {"x", "y", "x"}}, {"D", {"y", "x", "x"}}}));
    controller.setFoldIdentical(false);
    controller.setPlaylistA(QStringLiteral("A"));
    controller.setPlaylistB(QStringLiteral("B"));
    assert(controller.onlyACount() == 1 && controller.movedCount() == 0 && controller.sharedCount() == 1);
    assert(controller.verdict() == QStringLiteral("B is A minus 1 extra copy."));
    assert(controller.onlyInAText() == QStringLiteral("Artist x - Title x"));

    controller.setPlaylistA(QStringLiteral("C"));
    controller.setPlaylistB(QStringLiteral("D"));
    assert(controller.movedCount() == 1 && controller.onlyACount() == 0 && controller.onlyBCount() == 0);
    int moved = 0;
    for (const auto &row : controller.rows()->rows()) {
        if (row.leftKind == QLatin1String("moved") || row.rightKind == QLatin1String("moved")) {
            ++moved;
            assert(row.partnerRow >= 0);
        }
    }
    assert(moved == 2);
}

// Two long playlists diff on a worker, the page told so meanwhile, and
// an answer for a pair no longer shown never lands.
void testLongPlaylistsDiffOffTheGuiThread()
{
    // 2500 x 2500 entries, past the synchronous bound; Q is P with every
    // neighbouring pair swapped, so half the entries are moved.
    std::vector<std::string> p;
    std::vector<std::string> q;
    for (int i = 0; i < 2500; ++i) {
        p.push_back("t" + std::to_string(i));
        q.push_back("t" + std::to_string(i ^ 1));
    }
    PlaylistDiffController controller;
    controller.setTracksForTesting(tracksOf({{"P", p}, {"Q", q}, {"S", {"t0", "t1"}}}));
    controller.setPlaylistA(QStringLiteral("P"));
    controller.setPlaylistB(QStringLiteral("Q"));
    assert(controller.busy());
    assert(controller.rows()->rowCount() == 0);
    assert(controller.verdict() == QStringLiteral("Comparing two long playlists: 2500 and 2500 entries."));
    waitUntilIdle(controller);
    assert(controller.sharedCount() == 2500 && controller.movedCount() == 1250);
    assert(controller.onlyACount() == 0 && controller.onlyBCount() == 0);
    assert(controller.rows()->rowCount() > 0);

    // Superseded: the long diff starts, then a short pair is picked
    // before it answers. The short pair's diff stands; the long one's
    // answer, whenever it comes, is dropped.
    controller.setPlaylistB(QStringLiteral("S"));
    controller.setPlaylistB(QStringLiteral("Q"));
    assert(controller.busy());
    controller.setPlaylistB(QStringLiteral("S"));
    const QString shortVerdict = controller.verdict();
    assert(controller.sharedCount() == 2 && controller.onlyACount() == 2498);
    QSignalSpy diffChanged(&controller, &PlaylistDiffController::diffChanged);
    for (int i = 0; i < 20; ++i) {
        QTest::qWait(100);
    }
    assert(!controller.busy());
    assert(diffChanged.isEmpty());
    assert(controller.verdict() == shortVerdict && controller.sharedCount() == 2 && controller.onlyACount() == 2498);
}

// A new scan (the source toggle) drops the catalog shown so far at once,
// and a scan that fails leaves nothing of it behind.
void testRescanDropsTheOldCatalog(const fs::path &scratch)
{
    PlaylistDiffController controller;
    controller.setTracksForTesting(tracksOf({{"A", {"x", "y"}}, {"B", {"y", "z"}}}));
    assert(controller.playlistNamesA().size() == 2);
    assert(controller.rows()->rowCount() > 0);
    assert(!controller.relatives().isEmpty());

    controller.scan(seabass::gui::pathToQString(scratch / "no-such-stick" / "PIONEER"), QString());
    assert(controller.playlistNamesA().isEmpty() && controller.playlistNamesB().isEmpty());
    assert(controller.playlistTrackCountsA().isEmpty());
    assert(controller.formats().isEmpty());
    assert(controller.rows()->rowCount() == 0);
    assert(controller.relatives().isEmpty());
    assert(controller.sharedCount() == 0 && controller.onlyACount() == 0 && controller.onlyBCount() == 0);
    assert(controller.entriesA() == 0 && controller.entriesB() == 0);
    waitUntilIdle(controller);
    assert(!controller.errorMessage().isEmpty());
    assert(controller.playlistNamesA().isEmpty());
    assert(controller.rows()->rowCount() == 0);
}

// A playlist name with "%N" in it is shown as it is, not filled in.
void testPercentInANameIsText()
{
    PlaylistDiffController controller;
    controller.setTracksForTesting(tracksOf({{"100%2 Techno", {"x", "y"}}, {"Mix %1", {"y", "z", "w"}}}));
    controller.setPlaylistA(QStringLiteral("100%2 Techno"));
    controller.setPlaylistB(QStringLiteral("Mix %1"));
    assert(controller.verdict() == QStringLiteral("1 shared. 100%2 Techno has 1 the other lacks, Mix %1 has 2."));
}

// The stick's three catalogs at once. The same-catalog pair the page
// opens on is the one it always opened on; then A is DeviceLibrary's
// "Playlist 000" and B Engine's "Playlist 010".
//
// The pinned numbers were read off the fixture by hand, not through
// Seabass: export.pdb's track, playlist tree and entry tables parsed
// from their pages in Python (filename string 19 of each track row) and
// Engine's m.db with sqlite3 (PlaylistEntity joined to Track.filename).
// The anonymizer gave the catalogs separate paths and artists, so the
// two pair by filename; every DeviceLibrary filename is unique and
// present in Engine. DeviceLibrary's "Playlist 000" has 49 entries,
// Engine's "Playlist 010" 50, and 46 of them are the same files. The
// anonymizer also named each catalog's playlists on its own, so the two
// "Playlist 000"s are different lists: no file in common.
void testAcrossCatalogs(const fs::path &pioneer, const fs::path &engineLibrary)
{
    PlaylistDiffController controller;
    controller.scan(seabass::gui::pathToQString(pioneer), seabass::gui::pathToQString(engineLibrary));
    waitUntilIdle(controller);
    assert(controller.errorMessage().isEmpty());
    assert((controller.formats()
            == QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")}));

    // Unchanged within one catalog: Engine on both sides, 000 and 019.
    assert(controller.formatA() == QStringLiteral("engine") && controller.formatB() == QStringLiteral("engine"));
    assert(controller.playlistA() == QStringLiteral("Playlist 000"));
    assert(controller.playlistB() == QStringLiteral("Playlist 019"));
    assert(controller.sharedCount() == 100 && controller.onlyBCount() == 10 && controller.onlyACount() == 0);
    assert(controller.verdict() == QStringLiteral("Playlist 019 is Playlist 000 plus 10 tracks."));
    assert(controller.relatives().first().toMap().value("label") == QStringLiteral("Playlist 019"));

    // A to DeviceLibrary: its own list of playlists, "Playlist 000" kept
    // because that catalog has one too (another list, see above).
    QSignalSpy playlistsChanged(&controller, &PlaylistDiffController::playlistsChanged);
    controller.setFormatA(QStringLiteral("rekordbox"));
    assert(playlistsChanged.count() == 1);
    assert(controller.formatA() == QStringLiteral("rekordbox"));
    assert(controller.catalogLabelA() == QStringLiteral("DeviceLibrary"));
    assert(controller.playlistNamesA() != controller.playlistNamesB());
    assert(controller.playlistTrackCountsA().value(QStringLiteral("Playlist 000")).toInt() == 49);
    assert(controller.playlistA() == QStringLiteral("Playlist 000"));

    controller.setPlaylistB(QStringLiteral("Playlist 000"));
    assert(controller.entriesA() == 49 && controller.entriesB() == 100);
    assert(controller.sharedCount() == 0);
    assert(controller.verdict() != QStringLiteral("The same playlist on both sides."));

    // The relatives span both catalogs, each chip naming Engine's; the
    // chip for Engine's "Playlist 010" sets B's catalog and playlist.
    QVariantMap chip;
    for (const QVariant &relative : controller.relatives()) {
        const QVariantMap m = relative.toMap();
        if (m.value("format") == QStringLiteral("engine") && m.value("name") == QStringLiteral("Playlist 010")) {
            chip = m;
        }
    }
    assert(!chip.isEmpty());
    assert(chip.value("label") == QStringLiteral("Engine DJ: Playlist 010"));
    assert(chip.value("catalog") == QStringLiteral("Engine DJ"));
    assert(chip.value("shared").toInt() == 46);
    // Most alike first: Engine's 010 and OneLibrary's own copy of the
    // list (its playlists were named on their own as well) share 46 each
    // and lead, ahead of DeviceLibrary's 003 with 4.
    const QVariantList top = controller.relatives();
    assert(top.size() >= 3);
    // Ties keep the catalogs' order: A's own, then OneLibrary, then Engine.
    assert(top.at(0).toMap().value("label") == QStringLiteral("OneLibrary: Playlist 020"));
    assert(top.at(0).toMap().value("shared").toInt() == 46);
    assert(top.at(1).toMap().value("label") == chip.value("label"));
    assert(top.at(2).toMap().value("label") == QStringLiteral("Playlist 003"));
    assert(top.at(2).toMap().value("shared").toInt() == 4);
    controller.chooseB(chip.value("format").toString(), chip.value("name").toString());
    assert(controller.formatB() == QStringLiteral("engine"));
    assert(controller.playlistB() == QStringLiteral("Playlist 010"));

    // Paired by file: 46 in both, 3 only DeviceLibrary's, 4 only Engine's.
    assert(controller.entriesA() == 49 && controller.entriesB() == 50);
    assert(controller.sharedCount() == 46);
    assert(controller.onlyACount() == 3);
    assert(controller.onlyBCount() == 4);
    assert(controller.verdict().startsWith(QStringLiteral("46 shared. Playlist 000 (DeviceLibrary) has 3 the other lacks, "
                                                          "Playlist 010 (Engine DJ) has 4")));
    // Each side's row is that side's track: positions in its own list.
    int sameRows = 0;
    controller.setFoldIdentical(false);
    for (const auto &row : controller.rows()->rows()) {
        if (row.leftKind == QLatin1String("same") || row.leftKind == QLatin1String("moved")) {
            assert(row.leftPosition >= 1 && row.leftPosition <= 49);
        }
        if (row.rightKind == QLatin1String("same")) {
            assert(row.rightPosition >= 1 && row.rightPosition <= 50);
            ++sameRows;
        }
    }
    assert(sameRows > 0);

    // Swap takes the catalogs along.
    controller.swapPlaylists();
    assert(controller.formatA() == QStringLiteral("engine") && controller.formatB() == QStringLiteral("rekordbox"));
    assert(controller.playlistA() == QStringLiteral("Playlist 010") && controller.playlistB() == QStringLiteral("Playlist 000"));
    assert(controller.playlistTrackCountsA().value(QStringLiteral("Playlist 010")).toInt() == 50);
    assert(controller.sharedCount() == 46 && controller.onlyACount() == 4 && controller.onlyBCount() == 3);

    // Both sides one catalog again: compared by row, as before.
    controller.setFormatB(QStringLiteral("engine"));
    controller.setPlaylistA(QStringLiteral("Playlist 000"));
    controller.setPlaylistB(QStringLiteral("Playlist 019"));
    assert(controller.sharedCount() == 100 && controller.onlyBCount() == 10);
}

// #361: a "<name> tracks" playlist Seabass made in rekordbox, paired with
// Engine's "<name>", is compared as that playlist, as Library Health does:
// never listed under its own name. An unreadable pairing file leaves that
// catalog out, said why, rather than showing the child as a playlist.
void testPairedTracksChildIsItsEnginePlaylist(const fs::path &fixture, const fs::path &scratch)
{
    namespace gui = seabass::gui;
    const fs::path stick = scratch / "paired-stick";
    const fs::path pioneer = stick / "PIONEER";
    fs::remove_all(stick);
    fs::create_directories(stick);
    std::error_code copyError;
    seabass::testing::copyPioneerFixture(fixture / "rekordbox", pioneer, copyError);
    assert(!copyError);
    const QString pioneerQ = seabass::gui::pathToQString(pioneer);

    // rekordbox's folder Holder, holding "Holder tracks" with two tracks.
    std::uint32_t folderId = 0;
    {
        seabass::infrastructure::rekordbox::PdbRowWriter rows(seabass::pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
        folderId = static_cast<std::uint32_t>(rows.createPlaylist(0, "Holder", true));
        assert(rows.commit());
    }
    std::vector<std::string> files;
    for (const auto &track : seabass::infrastructure::rekordbox::KaitaiRekordboxReader(seabass::pathToUtf8(pioneer)).readAll()) {
        if (files.size() < 2 && !track.filePath.empty()
            && std::find(files.begin(), files.end(), track.filePath) == files.end()) {
            files.push_back(track.filePath);
        }
    }
    assert(files.size() == 2);
    const QStringList rekordboxOnly{QStringLiteral("rekordbox")};
    std::vector<std::shared_ptr<gui::PendingChange>> changes;
    {
        // Its titles say it goes inside the folder Holder (#324).
        auto create = std::make_shared<gui::CreatePlaylistChange>(pioneerQ, QString(), "Holder/Holder tracks", rekordboxOnly);
        create->makeFoldersFrom({"Holder", "Holder tracks"});
        changes.push_back(create);
    }
    for (const auto &file : files) {
        changes.push_back(std::make_shared<gui::AddToPlaylistChange>(pioneerQ, QString(), "Holder/Holder tracks", file,
                                                                     QString::fromStdString(file), rekordboxOnly));
    }
    {
        seabass::application::CancellationToken token;
        gui::SaveContext ctx(token, seabass::application::NullProgressReporter::instance(), nullptr, {}, QString());
        const gui::SaveLoopResult saved = gui::runSaveLoop(changes, ctx);
        assert(saved.error.isEmpty() && saved.skippedIds.isEmpty());
    }
    const auto scanned = [&]() {
        auto controller = std::make_unique<PlaylistDiffController>();
        controller->scan(pioneerQ, QString());
        waitUntilIdle(*controller);
        return controller;
    };

    auto controller = scanned();
    assert(controller->errorMessage().isEmpty());
    controller->setFormatA(QStringLiteral("rekordbox"));
    assert(controller->playlistNamesA().contains(QStringLiteral("Holder/Holder tracks")) && "unpaired: its own playlist");

    std::int64_t childId = 0;
    {
        seabass::infrastructure::rekordbox::PdbRowWriter rows(seabass::pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
        for (const auto &node : rows.playlistTree()) {
            if (node.parentId == folderId && node.name == "Holder tracks") {
                childId = static_cast<std::int64_t>(node.id);
            }
        }
    }
    assert(childId != 0);
    std::string error;
    assert(seabass::infrastructure::local::writePlaylistTracksChildren(
        stick, {{"rekordbox", static_cast<std::int64_t>(folderId), childId, 1, "Holder"}}, [](const std::string &) {},
        &error));

    controller = scanned();
    assert(controller->errorMessage().isEmpty());
    controller->setFormatA(QStringLiteral("rekordbox"));
    const QStringList names = controller->playlistNamesA();
    if (names.contains(QStringLiteral("Holder/Holder tracks")) || !names.contains(QStringLiteral("Holder"))) {
        std::cerr << "paired names: " << names.join(QStringLiteral(", ")).toStdString() << "\n";
    }
    assert(!names.contains(QStringLiteral("Holder/Holder tracks")) && "paired: never under its own name");
    assert(names.contains(QStringLiteral("Holder")) && "compared as Engine's Holder");
    assert(controller->playlistTrackCountsA().value(QStringLiteral("Holder")).toInt() == 2);

    std::ofstream(stick / "Seabass" / "playlist-tracks-children.tsv", std::ios::binary | std::ios::trunc)
        << "not this format\n";
    controller = scanned();
    const QString said = controller->errorMessage();
    if (!said.contains(QStringLiteral("cannot read its list of the playlists that hold an Engine playlist's own tracks"))) {
        std::cerr << "unreadable pairing: " << said.toStdString() << "\n";
    }
    assert(said.contains(QStringLiteral("DeviceLibrary: Seabass cannot read its list of the playlists that hold an "
                                        "Engine playlist's own tracks")));
    assert(said.contains(QStringLiteral("Restore the file from a backup in Manage Backups")));
    assert(!controller->formats().contains(QStringLiteral("rekordbox")) && "left out, not shown unfolded");
    std::cout << "paired tracks child compared as its Engine playlist: ok\n";
}

// #350: the playlists are listed in the order the library keeps them (the
// players'), not by name; the ones its tree does not list follow by name.
void testPlaylistsInThePlayersOrder(const fs::path &fixture, const fs::path &scratch)
{
    namespace engine = seabass::infrastructure::engine;
    const fs::path stick = scratch / "order-stick";
    fs::remove_all(stick);
    fs::create_directories(stick);
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
    const std::string library = seabass::pathToUtf8(stick / "Engine Library");
    // By name they would be Alpha, Mike, Zulu, and ahead of the fixture's
    // own "Playlist nnn"; made Zulu, Mike, Alpha they are last in that order.
    for (const char *title : {"Order Zulu", "Order Mike", "Order Alpha"}) {
        engine::createEnginePlaylist(library, std::vector<std::string>{title});
        assert(engine::insertIntoEnginePlaylistById(library, engine::resolveEnginePlaylistId(library, {title}), 1, std::nullopt));
    }
    // A playlist with tracks that also holds another: a folder in the tree
    // and a playlist to its tracks. By name it would be first.
    engine::createEnginePlaylist(library, std::vector<std::string>{"Order F"});
    assert(engine::insertIntoEnginePlaylistById(library, engine::resolveEnginePlaylistId(library, {"Order F"}), 1, std::nullopt));
    engine::createEnginePlaylist(library, std::vector<std::string>{"Order F", "Kid"});
    assert(engine::insertIntoEnginePlaylistById(library, engine::resolveEnginePlaylistId(library, {"Order F", "Kid"}), 1, std::nullopt));
    PlaylistDiffController controller;
    controller.scan(QString(), seabass::gui::pathToQString(stick / "Engine Library"));
    waitUntilIdle(controller);
    assert(controller.errorMessage().isEmpty());
    const QStringList names = controller.playlistNamesA();
    const qsizetype zulu = names.indexOf(QStringLiteral("Order Zulu"));
    const qsizetype mike = names.indexOf(QStringLiteral("Order Mike"));
    const qsizetype alpha = names.indexOf(QStringLiteral("Order Alpha"));
    if (!(zulu >= 0 && zulu < mike && mike < alpha)) {
        std::cerr << "order: " << names.join(QStringLiteral(", ")).toStdString() << "\n";
    }
    assert(zulu >= 0 && zulu < mike && mike < alpha && "the library's order, not the names'");
    const qsizetype folderWithTracks = names.indexOf(QStringLiteral("Order F"));
    const qsizetype kid = names.indexOf(QStringLiteral("Order F/Kid"));
    if (!(alpha < folderWithTracks && folderWithTracks < kid)) {
        std::cerr << "order: " << names.join(QStringLiteral(", ")).toStdString() << "\n";
    }
    assert(folderWithTracks >= 0 && alpha < folderWithTracks && folderWithTracks < kid
           && "a playlist that holds children ranks where the tree has it, not among the leftovers by name");
    assert(names.indexOf(QStringLiteral("Playlist 000")) < zulu && "the fixture's own playlists were there first");
    std::cout << "testPlaylistsInThePlayersOrder OK\n";
}

// #647: the songs in Engine's playlists do not read. Engine is left out and
// the page says why, never "missing" or a stick without playlists.
void testEnginePlaylistsUnread(const fs::path &fixture, const fs::path &scratch)
{
    const fs::path stick = scratch / "unread-stick";
    fs::remove_all(stick);
    fs::create_directories(stick);
    std::error_code copyError;
    seabass::testing::copyPioneerFixture(fixture / "rekordbox", stick / "PIONEER", copyError);
    assert(!copyError);
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
    const QString pioneer = seabass::gui::pathToQString(stick / "PIONEER");
    const QString engineLibrary = seabass::gui::pathToQString(stick / "Engine Library");
    seabass::testing::UnreadEnginePlaylists damage(seabass::pathToUtf8(stick / "Engine Library" / "Database2" / "m.db"));

    PlaylistDiffController both;
    both.scan(pioneer, engineLibrary);
    waitUntilIdle(both);
    if (!both.errorMessage().contains(QStringLiteral("playlists of this stick's Engine Library could not be read"))) {
        std::cerr << "unread playlists: " << both.errorMessage().toStdString() << "\n";
    }
    assert(both.errorMessage().contains(QStringLiteral("playlists of this stick's Engine Library could not be read")));
    assert((both.formats() == QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")}));
    assert(!both.playlistNamesA().isEmpty());

    PlaylistDiffController alone;
    alone.scan(QString(), engineLibrary);
    waitUntilIdle(alone);
    assert(alone.formats().isEmpty() && alone.playlistNamesA().isEmpty());
    assert(alone.errorMessage().contains(QStringLiteral("could not be read")));

    // Read again, as the text says: the unread one was not kept.
    damage.putBack();
    alone.scan(QString(), engineLibrary);
    waitUntilIdle(alone);
    assert(alone.errorMessage().isEmpty());
    assert(alone.formats() == QStringList{QStringLiteral("engine")} && !alone.playlistNamesA().isEmpty());
    std::cout << "Engine's playlists that do not read are said, not missing: ok\n";
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 2) {
        std::cerr << "usage: playlist_diff_controller_test <anonymized_library fixture>\n";
        return 2;
    }
    const fs::path fixture = seabass::pathFromUtf8(argv[1]);
    const fs::path scratch = seabass::testing::scratchRoot() / "playlist_diff_controller";
    seabass::testing::sandboxSeabassHome(scratch / "home");
    const fs::path engineLibrary = scratch / "stick" / "Engine Library";
    const fs::path pioneer = scratch / "stick" / "PIONEER";
    fs::remove_all(scratch / "stick");
    fs::create_directories(scratch / "stick");
    fs::copy(fixture / "engine", engineLibrary, fs::copy_options::recursive);
    std::error_code copyError;
    seabass::testing::copyPioneerFixture(fixture / "rekordbox", pioneer, copyError);
    assert(!copyError);

    PlaylistDiffController controller;
    controller.scan(QString(), seabass::gui::pathToQString(engineLibrary));
    assert(controller.busy());
    waitUntilIdle(controller);
    assert(controller.errorMessage().isEmpty());

    // The fixture's Engine library names 33 playlists; three are empty,
    // and an empty playlist has no track to name it.
    assert(controller.formats() == QStringList{QStringLiteral("engine")});
    assert(controller.formatA() == QStringLiteral("engine") && controller.formatB() == QStringLiteral("engine"));
    const QStringList names = controller.playlistNamesA();
    assert(names.size() == 30);
    assert(controller.playlistNamesB() == names);
    assert(names.first() == QStringLiteral("Playlist 000"));
    assert(controller.playlistTrackCountsA().value(QStringLiteral("Playlist 000")).toInt() == 100);
    assert(controller.playlistTrackCountsA().value(QStringLiteral("Playlist 019")).toInt() == 110);

    // Opens on the first playlist and its nearest relative: Playlist 019
    // is Playlist 000 with ten more at the end (the WHALESHARK2 shape).
    assert(controller.playlistA() == QStringLiteral("Playlist 000"));
    assert(controller.playlistB() == QStringLiteral("Playlist 019"));
    assert(controller.onlyACount() == 0);
    assert(controller.onlyBCount() == 10);
    assert(controller.sharedCount() == 100);
    assert(controller.movedCount() == 0);
    assert(controller.entriesA() == 100);
    assert(controller.entriesB() == 110);
    assert(controller.verdict() == QStringLiteral("Playlist 019 is Playlist 000 plus 10 tracks."));
    assert(controller.onlyInAText().isEmpty());
    assert(controller.onlyInBText().count(QLatin1Char('\n')) == 9);

    // Folded: the hundred identical rows keep their last two as context
    // (none at the top, the run starts the list), one fold row stands
    // for the other 98, then the ten added rows.
    const PlaylistDiffRowModel *rows = controller.rows();
    assert(rows->rowCount() == 13);
    assert(foldRows(*rows) == 1);
    assert(rows->rows()[0].kind == QLatin1String("fold"));
    assert(rows->rows()[0].foldCount == 98);
    assert(rows->rows()[2].kind == QLatin1String("same"));
    assert(rows->rows()[2].leftPosition == 100 && rows->rows()[2].rightPosition == 100);
    assert(rows->rows()[3].kind == QLatin1String("onlyB"));
    assert(rows->rows()[3].leftKind.isEmpty() && rows->rows()[3].rightKind == QLatin1String("only"));
    assert(rows->rows()[3].rightPosition == 101);
    assert(!rows->rows()[3].rightTitle.isEmpty());

    // Opening the fold puts the 98 rows in its place.
    controller.expandFold(0);
    assert(rows->rowCount() == 110);
    assert(foldRows(*rows) == 0);
    assert(rows->rows()[0].kind == QLatin1String("same") && rows->rows()[0].leftPosition == 1);

    // Folding off: the same, from the setting.
    controller.setFoldIdentical(false);
    assert(rows->rowCount() == 110);
    controller.setFoldIdentical(true);
    assert(rows->rowCount() == 13);

    // The relatives of A, most alike first: 019 holds all of A plus ten;
    // 004 is the first thirty of A.
    const QVariantList relatives = controller.relatives();
    assert(!relatives.isEmpty());
    const QVariantMap first = relatives.first().toMap();
    assert(first.value("name") == QStringLiteral("Playlist 019"));
    assert(first.value("relation") == QStringLiteral("superset"));
    assert(first.value("onlyB").toInt() == 10);
    const QVariantMap second = relatives.at(1).toMap();
    assert(second.value("name") == QStringLiteral("Playlist 004"));
    assert(second.value("relation") == QStringLiteral("subset"));
    assert(second.value("shared").toInt() == 30);

    // Swapping turns the plus into a minus.
    QSignalSpy diffChanged(&controller, &PlaylistDiffController::diffChanged);
    controller.swapPlaylists();
    assert(diffChanged.count() == 1);
    assert(controller.playlistA() == QStringLiteral("Playlist 019"));
    assert(controller.onlyACount() == 10 && controller.onlyBCount() == 0);
    assert(controller.verdict() == QStringLiteral("Playlist 000 is Playlist 019 minus 10 tracks."));

    // A reordered pair: 025 is 003 plus one track, 36 of the shared
    // ninety out of sequence (LCS 54 of 90). Moved rows show on both
    // sides and point at each other.
    controller.setPlaylistA(QStringLiteral("Playlist 003"));
    controller.setPlaylistB(QStringLiteral("Playlist 025"));
    assert(controller.sharedCount() == 90);
    assert(controller.onlyACount() == 0 && controller.onlyBCount() == 1);
    assert(controller.movedCount() == 36);
    controller.setFoldIdentical(false);
    int movedLeft = 0;
    int movedRight = 0;
    int partnered = 0;
    for (int i = 0; i < static_cast<int>(rows->rows().size()); ++i) {
        const auto &row = rows->rows()[static_cast<std::size_t>(i)];
        if (row.leftKind == QLatin1String("moved")) {
            ++movedLeft;
            assert(row.leftPartnerPosition > 0);
            if (row.partnerRow >= 0) {
                const auto &other = rows->rows()[static_cast<std::size_t>(row.partnerRow)];
                assert(other.rightKind == QLatin1String("moved"));
                assert(other.rightPosition == row.leftPartnerPosition);
                ++partnered;
            }
        }
        if (row.rightKind == QLatin1String("moved")) {
            ++movedRight;
        }
    }
    assert(movedLeft == 36 && movedRight == 36);
    assert(partnered == 36);

    // The same playlist on both sides, said so.
    controller.setPlaylistB(QStringLiteral("Playlist 003"));
    assert(controller.verdict() == QStringLiteral("The same playlist on both sides."));
    assert(controller.onlyACount() == 0 && controller.onlyBCount() == 0 && controller.movedCount() == 0);

    testAcrossCatalogs(pioneer, engineLibrary);
    testTwoPlaylistsOfOnePath();
    testExtraCopyInB();
    testExtraCopyInAAndPartners();
    testLongPlaylistsDiffOffTheGuiThread();
    testRescanDropsTheOldCatalog(scratch);
    testPercentInANameIsText();
    testPairedTracksChildIsItsEnginePlaylist(fixture, scratch);
    testPlaylistsInThePlayersOrder(fixture, scratch);
    testEnginePlaylistsUnread(fixture, scratch);

    std::cout << "playlist_diff_controller_test: ok\n";
    return 0;
}
