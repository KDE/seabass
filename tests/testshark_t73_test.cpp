// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The #73 hardware round of 2026-11-13 (stick TESTSHARK, rekordbox 7.2.18,
// Prime 4, Prime Go+), replayed on what the stick held at each step
// (tests/fixtures/testshark_t73, README.md there), through
// RekordboxExportSyncController and the session's save as the page drives
// them. Each case a ctest of its own, by name:
//
// fixture   The audio heads read as the stick's whole files did: TagLib's
//           sample rate and length, and the MP3 lead-in, as the stick's
//           metadata cache recorded them. And the chain checker
//           (engine_chain_check.hpp) finds what it is there to find: the
//           fixture's lists whole, a broken copy of them broken.
// proposal  Export 128 against the baseline at 40, Engine as before save 1:
//           exactly the 24 rows of expected/R3b-proposal-final.txt, all
//           ticked, nothing else on the page.
// save      Those 24 saved: Engine's playlists, tracks, rating, comment and
//           the new tracks' cues as the hardware round found them, and as
//           Seabass/1.0 wrote them on the stick (engine/m-after-R3c-
//           save1.db); every chain whole, the record at 128, the next
//           analysis empty. Undo: m.db as before (Engine's import counter
//           levelled, as every save with both catalogs leaves it) and the
//           record back at 40, the 24 rows again. Saved again: the same
//           m.db as the first save, row for row, but the write times.
//           And one row of the 24 alone, the others only unticked: the next
//           analysis has the other 23 again (#570).
// insync    The libraries match (#97). With the record at 128: nothing to
//           stage or save, nothing to select offered, nothing staged by
//           a press. Without a record: "Remember this export" records
//           export 128 through the session's save, backed up, with
//           nothing left staged, and says what it recorded; the page then
//           has the record, and Undo Last Save takes it away again.
// analysis  "Copy beat grids/waveforms from rekordbox to Engine when
//           syncing" (Preferences, application::SyncAnalysisPolicy) on the
//           same save, B01 made a row the player analysed (B04's analysis
//           copied onto it): both on, the four tracks the save writes (N1,
//           N2, N3 created, B01's rating) get rekordbox's grid and waveform,
//           the created rows completed over their files' exact length,
//           B01's own analysis kept, the ledger written, the summary's note
//           saying what landed, every other row as it was; Undo takes all
//           of it back. B01's grid locked on the player: left alone and
//           counted. Grids only: B01's grid, the new rows left for the
//           player. Both off, explicitly or never set: the save the "save"
//           case makes, the same m.db and the same files on the stick.
// replay    What the players wrote after the saves (engine/m-after-R3d.db,
//           the Prime 4's analysis; engine/m-after-R1b.db, the Go+) against
//           export 128 and the record at 128: nothing on the page, no cue
//           row in any section; the cues the players kept are the samples
//           Seabass wrote.
// folder    Not a hardware step (#99's review): the replay's stick with
//           "T73 Folder/T73 New" emptied in export.pdb, and the record and
//           Engine as before rekordbox renamed "Old Folder" to "T73 Folder":
//           the folder's rename alone, and the save lands.
// reused    Not a hardware step (#99): the record at 40 with "T73 Delete
//           Me" under the id export 128 gives "T73 Renamed", as rekordbox
//           reused an id in the round: delete and create, saved whole and
//           with the old playlist left on Engine (testReusedId).
// reusedrenamed  Not a hardware step (#99): the old playlist of a reused
//           id in a folder rekordbox renamed in the same export; its delete
//           is staged before the create and the rename, under the path
//           Engine has then (testReusedInRenamedFolder).
// renamedparent  Not a hardware step (#127): a new playlist inside a folder
//           rekordbox renamed in the same export, staged after the
//           rename and saved whole (testCreateInRenamedFolder).
// conflictedparent  Not a hardware step (#128): a new playlist inside a
//           folder under an open conflict waits for its answer, and a
//           folder left out of Engine is not made with it
//           (testCreateInConflictedFolder).
// deleteunderunticked  Not a hardware step (#112): a ticked delete of a
//           playlist inside a folder whose rename is left out is made at
//           the path Engine has (testDeleteUnderUntickedRename).
// deletechained  Not a hardware step (#112): a delete under a folder and
//           its subfolder both renamed, either rename left out
//           (testDeleteUnderChainedRenames).
// deletebesiderenamed  Not a hardware step (#324): a top-level "A/B" is
//           deleted where it is when folder A is renamed in the same save
//           (testDeleteBesideRenamedFolder).
// deletebesiderenamedcreate  Not a hardware step (#324): as
//           deletebesiderenamed, with a new "A2/B" made in the same save:
//           the delete takes the old top-level "A/B", never the new one
//           (testDeleteBesideRenamedFolder).
// foldermovedout  Not a hardware step (#137): a folder's delete goes with
//           the move of a playlist out of it; the move unticked, the
//           playlist survives (testFolderDeleteWithUntickedMoveOut).
// folderholdsown  Not a hardware step (#137): a folder's delete is refused
//           while Engine's copy holds a playlist of its own, by the plan
//           and by the save (testFolderDeleteHoldingEngineOwn).
// reusedpulled  Not a hardware step (#127 with #99): a reused id's delete
//           stays before a rename a create pulls ahead
//           (testReusedAfterPulledRename).
// reusedpath  Not a hardware step (#126): a reused id whose new path Engine
//           already has, saved from the page (testReusedAtAPathEngineHas).
// kindrefused  Not a hardware step (#124): nothing inside a refused folder
//           is made by a save (testKindChangedRefused).
//
// argv[1]: tests/fixtures/testshark_t73, argv[2]: the case.

// syncs may do nothing: the observer sees every sync asked for, done or not

#include <QRegularExpression>
#include <QCoreApplication>
#include <QSignalSpy>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <sstream>
#include <string>
#include <variant>
#include <vector>

#include <djinterop/djinterop.hpp>
#include <djinterop/engine/v3/track_data_blob.hpp>
#include <sqlite3.h>

#include "engine_chain_check.hpp"
#include "leave_out_unticked.hpp"
#include "engine_change_fixture.hpp"
#include "rekordbox_baseline_fixture.hpp"
#include "application/sync_analysis_policy.hpp"
#include "gui/edit/changes/moved_file_changes.hpp"
#include "gui/edit/changes/delete_tracks_change.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/engine_library_creation_task.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/media_controller.hpp"
#include "gui/rekordbox_export_sync_controller.hpp"
#include "gui/sync_controller.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/libdjinterop_engine_library_creator.hpp"
#include "gui/rekordbox_export_sync_list_model.hpp"
#include "domain/engine_tag_planning.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/exact_sample_count.hpp"
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#endif
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/local/beat_grid_ledger_file.hpp"
#include "infrastructure/local/cached_sample_rates.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "read_stops.hpp"
#include "scratch_path.hpp"

using seabass::pathToGenericUtf8;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryEditSession;
using seabass::gui::RekordboxExportSyncController;
using seabass::gui::RekordboxExportSyncListModel;
using Section = RekordboxExportSyncListModel::Section;
using Row = RekordboxExportSyncListModel::Row;
namespace fs = std::filesystem;
namespace testing = seabass::testing;
namespace d = seabass::domain;

namespace
{

fs::path g_fixture;

// A stick under the scratch root: the fixture's PIONEER (export 128) and
// Contents, `engineDb` as Engine's m.db, `baseline` as Seabass's record.
// An empty `baseline` leaves the stick without one.
// `inStep`: the record as this Seabass keeps it, with every change of its
// own; false: as an older one wrote it, which is what the fixture holds.
// inStep: the record as a Seabass that records its own saves left it, in
// step with the stick. marks: and one that marks what Seabass added (#559):
// nothing in the fixture's record is marked, so all of it is rekordbox's.
testing::EngineChangeStick makeStick(const std::string &name, const std::string &engineDb,
                                     const std::string &baseline, bool inStep = true, bool marks = true)
{
    testing::EngineChangeStick stick;
    stick.root = testing::scratchRoot() / name;
    fs::remove_all(stick.root);
    fs::create_directories(stick.root);
    stick.pioneer = stick.root / "PIONEER";
    stick.engine = stick.root / "Engine Library";
    stick.db = pathToUtf8(stick.engine / "Database2" / "m.db");
    std::error_code ec;
    testing::copyPioneerFixture(g_fixture / "stick" / "PIONEER", stick.pioneer, ec);
    assert(!ec && "the fixture's PIONEER copies");
    fs::copy(g_fixture / "stick" / "Contents", stick.root / "Contents", fs::copy_options::recursive, ec);
    assert(!ec && "the fixture's audio copies");
    fs::create_directories(stick.engine / "Database2");
    fs::copy_file(g_fixture / "engine" / engineDb, stick.engine / "Database2" / "m.db", ec);
    assert(!ec && "the Engine state copies");
    if (baseline.empty()) {
        return stick;  // no record yet: the first visit
    }
    const fs::path record = seabass::infrastructure::paths::stickRekordboxBaseline(stick.root);
    fs::create_directories(record.parent_path());
    fs::copy_file(g_fixture / "baseline" / baseline, record, ec);
    assert(!ec && "the record copies");
    if (inStep) {
        std::string error;
        auto kept = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
        assert(kept && kept->authorUnknown && "the fixture's record is an older Seabass's");
        kept->authorUnknown = false;
        kept->marksOwnAdditions = marks;
        const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
            stick.root, *kept, [](const std::string &) {}, &error);
        assert(written);
        (void)written;
        std::ofstream(seabass::infrastructure::paths::stickOperationLog(stick.root))
            << "2026-12-20T09:00:00  " << seabass::infrastructure::local::RecordInStepLogLine << "\n";
    }
    return stick;
}

fs::path recordOf(const testing::EngineChangeStick &stick)
{
    return seabass::infrastructure::paths::stickRekordboxBaseline(stick.root);
}

// An Engine state of the fixture as a library of its own, for reading
// with libdjinterop and SQLite without touching the fixture.
fs::path engineCopy(const std::string &engineDb, const std::string &name)
{
    const fs::path library = testing::scratchRoot() / name / "Engine Library";
    fs::remove_all(library.parent_path());
    fs::create_directories(library / "Database2");
    fs::copy_file(g_fixture / "engine" / engineDb, library / "Database2" / "m.db");
    return library;
}

void waitUntilIdle(RekordboxExportSyncController &controller)
{
    assert(seabass::tests::waitUntil([&] { return !controller.busy(); }));
}

void analyze(RekordboxExportSyncController &controller, const testing::EngineChangeStick &stick)
{
    controller.analyze(QStringLiteral("TESTSHARK"), stick.pioneerPath(), stick.enginePath());
    waitUntilIdle(controller);
    if (!controller.errorMessage().isEmpty()) {
        std::cerr << "analysis: " << controller.errorMessage().toStdString() << "\n";
    }
    assert(controller.errorMessage().isEmpty());
    assert(controller.analyzed());
}

LibraryEditSession *sessionOf(const testing::EngineChangeStick &stick)
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.pioneerPath()));
    assert(session);
    return session;
}

QVariantMap waitForSave(LibraryEditSession *session, RekordboxExportSyncController &controller, bool undo)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    if (undo) {
        controller.undoLastOperation();
    } else {
        session->save();
    }
    assert(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }) && "the save finished");
    // The page is analysed again after every save of its session.
    waitUntilIdle(controller);
    const QVariantMap summary = finished.takeFirst().at(0).toMap();
    std::cout << "  " << (undo ? "undo" : "save") << ": " << summary.value("written").toInt() << " of "
              << summary.value("total").toInt() << " " << summary.value("unit").toString().toStdString() << " "
              << summary.value("verb").toString().toStdString() << "; error \""
              << summary.value("error").toString().toStdString() << "\", warning \""
              << summary.value("warning").toString().toStdString() << "\"\n";
    assert(summary.value("error").toString().isEmpty());
    assert(summary.value("warning").toString().isEmpty());
    return summary;
}

// One row of the proposal as what it writes, no wording: the edit's kind
// and its paths, values and anchor.
std::string describe(const Row &row)
{
    if (!row.edit) {
        return "no edit: " + row.kind.toStdString() + " " + row.header.key;
    }
    struct Describe
    {
        std::string operator()(const d::PlaylistCreate &e) const
        {
            return std::string("create ") + (e.folder ? "folder" : "playlist") + " " + e.path;
        }
        std::string operator()(const d::PlaylistRename &e) const { return "rename " + e.fromPath + " to " + e.toPath; }
        std::string operator()(const d::PlaylistDelete &e) const
        {
            return std::string("delete ") + (e.folder ? "folder" : "playlist") + " " + e.path + " ("
                + std::to_string(e.engineMembers) + ")";
        }
        std::string operator()(const d::TrackToAdd &e) const { return "add " + e.pathKey; }
        std::string operator()(const d::TrackToRemove &e) const
        {
            return "remove " + e.pathKey + " (" + std::to_string(e.playlistCount) + ")";
        }
        std::string operator()(const d::MembershipEdit &e) const
        {
            if (e.kind == d::MembershipEdit::Kind::Remove) {
                return "take out of " + e.playlistPath + ": " + e.pathKey;
            }
            return "put into " + e.playlistPath + ": " + e.pathKey + " after "
                + (e.afterPathKey.empty() ? std::string("(first)") : e.afterPathKey);
        }
        std::string operator()(const d::MetadataEdit &e) const
        {
            const std::string to = e.direction == d::MetadataEdit::Direction::ToEngine ? "Engine DJ" : "rekordbox";
            if (e.field == d::MetadataEdit::Field::Rating) {
                return "rating to " + to + " " + e.pathKey + ": "
                    + (e.rating ? std::to_string(*e.rating) : std::string("none"));
            }
            return "comment to " + to + " " + e.pathKey + ": \"" + e.comment + "\"";
        }
        std::string operator()(const d::CueEdit &e) const
        {
            return std::string("cues to ")
                + (e.plan.direction == d::SyncPlan::Direction::ToB ? "Engine " : "rekordbox ") + e.pathKey;
        }
        std::string operator()(const d::AnalysisEdit &e) const
        {
            return std::string("rekordbox's ") + (e.part == d::AnalysisEdit::Part::Grid ? "grid" : "waveform")
                + " to Engine " + e.pathKey;
        }
        std::string operator()(const d::CueGridMoveEdit &e) const
        {
            return "Engine's cues onto rekordbox's grid " + e.pathKey;
        }
        std::string operator()(const d::TagEdit &e) const { return d::tagShown(e.tag) + ": " + d::tagEditSummary(e); }
    };
    return std::visit(Describe{}, *row.edit);
}

// What the page lists, every row described, ticked or not.
std::multiset<std::string> listed(RekordboxExportSyncController &controller)
{
    std::multiset<std::string> out;
    for (const Row &row : controller.rows()->rows()) {
        out.insert(std::string(row.included ? "[x] " : "[ ] ") + describe(row));
    }
    return out;
}

const std::string Base = "contents/seabass test/t73 base/";
const std::string New = "contents/seabass test/t73/";
const std::string Unknown = "contents/unknownartist/unknownalbum/";

// expected/R3b-proposal-final.txt's 24 rows, every one ticked.
std::multiset<std::string> expectedProposal()
{
    const std::string b01 = Base + "t73-b01-click-44k-102bpm.flac";
    const std::string b02 = Base + "t73-b02-click-44k-104bpm.flac";
    const std::string b03 = Base + "t73-b03-click-44k-106bpm.flac";
    const std::string b04 = Base + "t73-b04-click-44k-108bpm.mp3";
    const std::string b08 = Base + "t73-b08-click-44k-116bpm.flac";
    const std::string b12 = Base + "t73-b12-click-44k-124bpm.flac";
    const std::string n1 = New + "t73-n1-click-48k-120bpm.flac";
    const std::string n2 = Unknown + "t73-n2-click-48k-125bpm.aiff";
    const std::string n3 = New + "t73-n3-click-44k-128bpm.flac";
    std::multiset<std::string> out{
        // Playlists to create, rename, delete (5)
        "create folder T73 Folder",
        "create playlist T73 Renamed",
        "create playlist T73 Folder/T73 New",
        "delete playlist T73 Delete Me (2)",
        "delete playlist T73 Rename Me (4)",
        // Tracks to add to Engine (3)
        "add " + n1,
        "add " + n3,
        "add " + n2,
        // Tracks to remove from Engine (4)
        "remove " + Base + "t73-b05-click-44k-110bpm.flac (1)",
        "remove " + Base + "t73-b09-click-44k-118bpm.mp3 (1)",
        "remove " + Base + "t73-b10-click-44k-120bpm.flac (1)",
        "remove " + Unknown + "t73-b06-click-48k-112bpm.aiff (1)",
        // Playlist membership (10)
        "take out of T73 Order: " + b08,
        "put into T73 Order: " + b08 + " after " + b12,
        "put into T73 Folder/T73 New: " + n1 + " after (first)",
        "put into T73 Folder/T73 New: " + n2 + " after " + n1,
        "put into T73 Folder/T73 New: " + n3 + " after " + n2,
        "put into T73 Renamed: " + b01 + " after (first)",
        "put into T73 Renamed: " + b02 + " after " + b01,
        "put into T73 Renamed: " + b03 + " after " + b02,
        "put into T73 Renamed: " + b04 + " after " + b03,
        "put into T73 Renamed: " + b12 + " after " + b04,
        // Ratings and comments to Engine (2)
        "rating to Engine DJ " + b01 + ": 4",
        "comment to Engine DJ " + b01 + ": \"T73 comment\"",
    };
    std::multiset<std::string> ticked;
    for (const auto &row : out) {
        ticked.insert("[x] " + row);
    }
    return ticked;
}

bool sameList(const std::multiset<std::string> &want, const std::multiset<std::string> &got)
{
    if (want == got) {
        return true;
    }
    for (const auto &w : want) {
        if (!got.count(w)) {
            std::cerr << "  missing: " << w << "\n";
        }
    }
    for (const auto &g : got) {
        if (!want.count(g)) {
            std::cerr << "  not expected: " << g << "\n";
        }
    }
    return false;
}

// "T73-B07-click-44k-114bpm.flac" -> "B07", "T73-N1-click-..." -> "N1".
std::string shortName(const std::string &filename)
{
    const auto first = filename.find('-');
    const auto second = first == std::string::npos ? first : filename.find('-', first + 1);
    return second == std::string::npos ? filename : filename.substr(first + 1, second - first - 1);
}

// What a player shows of an Engine library, by the tracks' short names:
// the playlist tree in order with each list's members in chain order, and
// per track its rating, comment, sample rate and cues as sample offsets.
// Ids, timestamps and uuids are left out, so two saves of the same
// proposal compare equal. Asserts the chains walk (checkEngineChains).
std::map<std::string, std::string> engineFacts(const fs::path &library)
{
    const std::string db = pathToUtf8(library / "Database2" / "m.db");
    const testing::EngineChainReport chains = testing::checkEngineChains(db);
    if (!chains.whole()) {
        std::cerr << db << ":\n" << chains.text();
    }
    assert(chains.whole() && "every chain walks");

    std::map<std::int64_t, std::string> nameOf;
    for (const auto &r : testing::sqlRows(db, "SELECT id, filename FROM Track;")) {
        nameOf[std::stoll(r[0])] = shortName(r[1]);
    }
    std::map<std::int64_t, std::string> titleOf;
    for (const auto &r : testing::sqlRows(db, "SELECT id, title FROM Playlist;")) {
        titleOf[std::stoll(r[0])] = r[1];
    }
    std::map<std::string, std::string> facts;
    // The tree, depth first from the roots.
    std::vector<std::pair<std::int64_t, std::string>> pending{{0, ""}};
    while (!pending.empty()) {
        const auto [parent, prefix] = pending.back();
        pending.pop_back();
        const auto it = chains.children.find(parent);
        if (it == chains.children.end()) {
            continue;
        }
        std::string names;
        for (const std::int64_t child : it->second) {
            names += (names.empty() ? "" : ", ") + titleOf.at(child);
            const std::string path = prefix + titleOf.at(child);
            std::string members;
            if (const auto e = chains.entryTracks.find(child); e != chains.entryTracks.end()) {
                for (const std::int64_t track : e->second) {
                    members += (members.empty() ? "" : ", ") + nameOf.at(track);
                }
            }
            facts["list " + path] = members;
            pending.emplace_back(child, path + "/");
        }
        facts["children of " + (prefix.empty() ? std::string("(root)") : prefix)] = names;
    }

    auto engine = djinterop::engine::load_database(pathToUtf8(library));
    for (const auto &r : testing::sqlRows(db, "SELECT id, rating, comment FROM Track;")) {
        const auto track = engine.track_by_id(std::stoll(r[0]));
        assert(track);
        std::ostringstream out;
        out << std::setprecision(12);
        out << "rating " << r[1] << ", comment \"" << (r[2] == "<null>" ? "" : r[2]) << "\", rate "
            << track->sample_rate().value_or(0.0) << ", main cue ";
        if (const auto main = track->main_cue()) {
            out << *main;
        } else {
            out << "none";
        }
        const auto hot = track->hot_cues();
        for (std::size_t pad = 0; pad < hot.size(); ++pad) {
            if (hot[pad]) {
                out << ", pad " << pad + 1 << " " << hot[pad]->sample_offset << " \"" << hot[pad]->label << "\"";
            }
        }
        const auto loops = track->loops();
        for (std::size_t pad = 0; pad < loops.size(); ++pad) {
            if (loops[pad]) {
                out << ", loop " << pad + 1 << " " << loops[pad]->start_sample_offset << "-"
                    << loops[pad]->end_sample_offset;
            }
        }
        facts["track " + nameOf.at(std::stoll(r[0]))] = out.str();
    }
    return facts;
}

bool sameFacts(const std::map<std::string, std::string> &want, const std::map<std::string, std::string> &got,
               const char *what)
{
    if (want == got) {
        return true;
    }
    std::cerr << "  " << what << " differs:\n";
    std::set<std::string> keys;
    for (const auto &[k, v] : want) {
        keys.insert(k);
    }
    for (const auto &[k, v] : got) {
        keys.insert(k);
    }
    for (const auto &k : keys) {
        const auto w = want.find(k);
        const auto g = got.find(k);
        if (w == want.end() || g == got.end() || w->second != g->second) {
            std::cerr << "    " << k << "\n      want: " << (w == want.end() ? "(none)" : w->second)
                      << "\n      got:  " << (g == got.end() ? "(none)" : g->second) << "\n";
        }
    }
    return false;
}

void printFacts(const std::map<std::string, std::string> &facts)
{
    for (const auto &[k, v] : facts) {
        std::cout << "    " << k << ": " << v << "\n";
    }
}

// The facts the hardware round checked by hand after save 1 (session
// README, R3c and R2): the playlists, the tracks left, B01's rating and
// comment, the new tracks' cues at their own rate.
void assertSavedAsOnHardware(const std::map<std::string, std::string> &facts)
{
    const auto at = [&facts](const std::string &key) {
        const auto it = facts.find(key);
        if (it == facts.end()) {
            std::cerr << "  no " << key << "\n";
        }
        assert(it != facts.end());
        return it->second;
    };
    const auto starts = [](const std::string &text, const std::string &head) {
        if (text.rfind(head, 0) != 0) {
            std::cerr << "  \"" << text << "\" does not start with \"" << head << "\"\n";
        }
        return text.rfind(head, 0) == 0;
    };
    assert(at("children of (root)") == "T73 Order, T73 Folder, T73 Renamed");
    assert(at("children of T73 Folder/") == "T73 New");
    assert(at("list T73 Order") == "B07, B11, B12, B08");
    assert(at("list T73 Renamed") == "B01, B02, B03, B04, B12");
    assert(at("list T73 Folder/T73 New") == "N1, N2, N3");
    std::set<std::string> tracks;
    for (const auto &[k, v] : facts) {
        if (k.rfind("track ", 0) == 0) {
            tracks.insert(k.substr(6));
        }
    }
    assert((tracks == std::set<std::string>{"B01", "B02", "B03", "B04", "B07", "B08", "B11", "B12", "N1", "N2",
                                             "N3"}));
    assert(starts(at("track B01"), "rating 80, comment \"T73 comment\""));
    // N1: rekordbox's hot cues A 30 s and B 60 s, as samples at the
    // file's 48 kHz (a save leaves the row's rate for the player to
    // analyse; the samples are what it reads).
    assert(at("track N1").find(", pad 1 1440000 ") != std::string::npos);
    assert(at("track N1").find(", pad 2 2880000 ") != std::string::npos);
    // N2: rekordbox's memory cue at 28.8 s on pad 1, as Engine DJ's import
    // puts it; the automatic one at 0:00 not carried.
    assert(at("track N2").find(", pad 1 1382400 ") != std::string::npos);
    assert(at("track N2").find(", pad 2 ") == std::string::npos);
}

// A table's rows in id order without the columns that hold the time of
// the write (dateAdded, lastEditTime).
std::vector<std::vector<std::string>> rowsButClock(const std::string &db, const std::string &table)
{
    std::string columns;
    for (const auto &c : testing::sqlRows(db, "PRAGMA table_info(" + table + ");")) {
        if (c[1] != "dateAdded" && c[1] != "lastEditTime") {
            columns += (columns.empty() ? "\"" : ", \"") + c[1] + "\"";
        }
    }
    assert(!columns.empty());
    return testing::sqlRows(db, "SELECT " + columns + " FROM " + table + " ORDER BY id;");
}

std::string fileBytes(const fs::path &file)
{
    return testing::fileBytes(file);
}

// --- fixture -----------------------------------------------------------

void testFixture()
{
    // What the stick's Seabass/caches/metadata.jsonl recorded for the
    // whole files after save 1 (N3 was never probed there: 44.1 kHz,
    // 240 s by how it was made).
    struct Expected
    {
        const char *file;
        int rate;
        double seconds;
    };
    const Expected expected[] = {
        {"Seabass Test/T73 Base/T73-B01-click-44k-102bpm.flac", 44100, 180.0},
        {"Seabass Test/T73 Base/T73-B02-click-44k-104bpm.flac", 44100, 180.0},
        {"Seabass Test/T73 Base/T73-B03-click-44k-106bpm.flac", 44100, 180.0},
        {"Seabass Test/T73 Base/T73-B04-click-44k-108bpm.mp3", 44100, 180.036},
        {"Seabass Test/T73 Base/T73-B07-click-44k-114bpm.flac", 44100, 180.0},
        {"Seabass Test/T73 Base/T73-B08-click-44k-116bpm.flac", 44100, 180.0},
        {"Seabass Test/T73 Base/T73-B12-click-44k-124bpm.flac", 44100, 180.0},
        {"Seabass Test/T73/T73-N1-click-48k-120bpm.flac", 48000, 240.0},
        {"Seabass Test/T73/T73-N3-click-44k-128bpm.flac", 44100, 240.0},
        {"UnknownArtist/UnknownAlbum/T73-B11-click-48k-122bpm.aiff", 48000, 180.0},
        {"UnknownArtist/UnknownAlbum/T73-N2-click-48k-125bpm.aiff", 48000, 240.0},
    };
    std::size_t onDisk = 0;
    for (auto it = fs::recursive_directory_iterator(g_fixture / "stick" / "Contents");
         it != fs::recursive_directory_iterator(); ++it) {
        onDisk += it->is_regular_file() ? 1 : 0;
    }
    assert(onDisk == std::size(expected) && "the eleven files on the stick at export 128, no others");

#ifdef SEABASS_HAVE_TAGLIB
    seabass::infrastructure::audio::TagLibMetadataProbe probe;
#else
    // Never a pass without the probe the save itself needs: an add to
    // Engine reads the file's sample rate through TagLib.
    std::cerr << "built without TagLib: the fixture's audio cannot be checked, and the save cannot add tracks\n";
    std::exit(1);
    seabass::application::NullTrackMetadataProbe probe;
#endif
    for (const auto &e : expected) {
        const fs::path file = g_fixture / "stick" / "Contents" / pathFromUtf8(e.file);
        const auto read = probe.read(pathToUtf8(file));
        if (!read) {
            std::cerr << "  TagLib cannot read " << e.file << "\n";
        }
        assert(read);
        std::cout << "  " << e.file << ": " << read->sampleRate << " Hz, " << read->durationSeconds << " s\n";
        assert(read->sampleRate == e.rate);
        assert(std::abs(read->durationSeconds - e.seconds) < 0.0005);
        assert(!read->durationIsEstimated);
    }
    // B04's lead-in, as the cache had it for the whole file:
    // "4 1 C 1 576 1008 0 0 44100 1152 1 1".
    {
        const auto read =
            probe.read(pathToUtf8(g_fixture / "stick" / "Contents" / "Seabass Test" / "T73 Base"
                                  / "T73-B04-click-44k-108bpm.mp3"));
        assert(read && read->mp3LeadInRead && read->mp3LeadIn);
        const d::Mp3LeadIn &l = *read->mp3LeadIn;
        assert(l.infoFrame && l.tag == d::Mp3LeadIn::Tag::Lavc && l.lameCrcValid);
        assert(l.encoderDelay == 576 && l.encoderPadding == 1008);
        assert(!l.infoFrameModeMatchesAudio && !l.vbri);
        assert(l.sampleRate == 44100 && l.samplesPerFrame == 1152);
        assert(l.tagFrameFirst && l.tagFrameHasCounts);
    }
    std::cout << "fixture: the audio heads read as the whole files did OK\n";

    // The chain checker: every Engine state of the fixture walks whole.
    for (const char *state : {"m-before-R3.db", "m-after-R3c-save1.db", "m-after-R3d.db", "m-after-R1b.db"}) {
        const fs::path library = engineCopy(state, std::string("chains_") + state);
        const auto report = testing::checkEngineChains(pathToUtf8(library / "Database2" / "m.db"));
        if (!report.whole()) {
            std::cerr << state << ":\n" << report.text();
        }
        assert(report.whole());
        assert(report.children.at(0).size() == 3 && "three playlists at the top, in every state");
    }
    // And finds each way a chain breaks, on copies of save 1's m.db.
    // Engine's delete trigger relinks round a deleted entry, so the breaks
    // are made by UPDATE, as a writer that got it wrong would.
    const auto broken = [](const char *name, const std::string &sql, const std::string &finding) {
        const fs::path library = engineCopy("m-after-R3c-save1.db", std::string("broken_") + name);
        const std::string db = pathToUtf8(library / "Database2" / "m.db");
        assert(testing::sqlExec(db, sql));
        const auto report = testing::checkEngineChains(db);
        std::cout << "  " << name << ":\n" << report.text();
        assert(!report.whole());
        bool found = false;
        for (const auto &p : report.problems) {
            found = found || p.find(finding) != std::string::npos;
        }
        assert(found && "the checker names the break");
    };
    // "T73 Renamed" (list 5) cut after its head: two heads, two tails.
    broken("cut", "UPDATE PlaylistEntity SET nextEntityId = 0 WHERE listId = 5 AND id NOT IN "
                  "(SELECT nextEntityId FROM PlaylistEntity WHERE listId = 5);",
           "list 5: 2 head(s) and 2 tail(s)");
    // Its tail pointed back at its head.
    broken("loop", "UPDATE PlaylistEntity SET nextEntityId = (SELECT id FROM PlaylistEntity WHERE listId = 5 AND "
                   "id NOT IN (SELECT nextEntityId FROM PlaylistEntity WHERE listId = 5)) WHERE listId = 5 AND "
                   "nextEntityId = 0;",
           "0 head(s) and 0 tail(s)");
    // Its tail pointed into "T73 Order" (list 2).
    broken("into another list", "UPDATE PlaylistEntity SET nextEntityId = (SELECT min(id) FROM PlaylistEntity WHERE "
                                "listId = 2) WHERE listId = 5 AND nextEntityId = 0;",
           "which is not in this chain");
    // An entry of a track that does not exist.
    broken("no track", "UPDATE PlaylistEntity SET trackId = 999 WHERE id = (SELECT min(id) FROM PlaylistEntity);",
           "names track 999, which does not exist");
    // The last root playlist pointing at one that does not exist.
    broken("siblings", "UPDATE Playlist SET nextListId = 999 WHERE parentListId = 0 AND nextListId = 0;",
           "points at 999, which is not in this chain");
    std::cout << "fixture: the chain checker finds the fixture whole and every planted break OK\n";
}

// --- proposal ----------------------------------------------------------

// `conflicts`: the keys of the analysis conflicts raised beside the 24
// rows (#136), unticked.
void assertGoldenProposal(RekordboxExportSyncController &controller, const std::set<std::string> &conflicts = {})
{
    assert(controller.hasBaseline());
    assert(controller.baselineSequence() == 40);
    assert(controller.currentSequence() == 128);
    assert(controller.introText()
           == QStringLiteral("Compared with how this stick looked when Seabass last saved it, export 40."));
    const auto got = listed(controller);
    auto expected = expectedProposal();
    for (const auto &key : conflicts) {
        expected.insert("[ ] no edit: conflict " + key);
    }
    assert(sameList(expected, got));
    assert(controller.checkedCount() == 24);
    assert(controller.conflictCount() == static_cast<int>(conflicts.size()));
    const QVariantMap counts = controller.sectionCounts();
    const std::map<QString, int> want{{"conflicts", static_cast<int>(conflicts.size())},
                                      {"playlists", 5},          {"tracksToAdd", 3},
                                      {"tracksToRemove", 4},   {"membership", 10},        {"metadataToEngine", 2},
                                      {"cuesToEngine", 0},     {"restoresToRekordbox", 0}, {"engineOwnKept", 0},
                                      {"engineOnlyPlaylists", 0}, {"notAdded", 0}};
    for (auto it = counts.begin(); it != counts.end(); ++it) {
        const auto w = want.find(it.key());
        if (w == want.end() || w->second != it.value().toInt()) {
            std::cerr << "  section " << it.key().toStdString() << ": " << it.value().toInt() << "\n";
        }
        assert(w != want.end() && w->second == it.value().toInt());
    }
    assert(counts.size() == static_cast<int>(want.size()));
}

void testProposal()
{
    const auto stick = makeStick("t73_proposal", "m-before-R3.db", "rekordbox-baseline-export40.tsv.gz");
    const std::string before = testing::fileBytes(stick.db);
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assertGoldenProposal(controller);
    assert(testing::fileBytes(stick.db) == before && "the analysis wrote nothing");
    // The record is behind (40 against 128), but the libraries differ:
    // the rows settle it, never a bare Remember this export.
    assert(!controller.canRememberExport());
    std::cout << "proposal: export 128 against the record at 40 is R3b-proposal-final.txt's 24 rows OK\n";
}

// #570: what a save leaves unticked, with no word on it, is offered again as
// it was, whatever it would write.
void testOneOfTheRows()
{
    const auto stick = makeStick("t73_one_row", "m-before-R3.db", "rekordbox-baseline-export40.tsv.gz");
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assertGoldenProposal(controller);
    const auto untick = [&controller] {
        for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine"}) {
            controller.setSectionIncluded(QString::fromLatin1(section), false);
        }
        assert(controller.checkedCount() == 0);
    };
    untick();
    auto want = listed(controller);
    int rating = -1;
    const auto &rows = controller.rows()->rows();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].kind == QLatin1String("rating")) {
            rating = static_cast<int>(i);
        }
    }
    assert(rating >= 0);
    controller.setIncluded(rating, true);
    assert(controller.checkedCount() == 1);
    controller.stageSelected();
    assert(controller.errorMessage().isEmpty());
    const QVariantMap summary = waitForSave(sessionOf(stick), controller, false);
    assert(summary.value("written").toInt() == 1 && summary.value("total").toInt() == 1);
    assert(controller.baselineSequence() == 128 && controller.keptOutCount() == 0);
    const auto written = std::find_if(want.begin(), want.end(),
                                      [](const std::string &line) { return line.find("rating") != std::string::npos; });
    assert(written != want.end());
    want.erase(written);
    assert(want.size() == 23);
    untick();
    assert(sameList(want, listed(controller)));
    std::cout << "save: one of the 24 rows saved, the other 23 offered again OK\n";
}

// #559: the same export against the record at 40 as a Seabass before #559
// left it, which does not mark what Seabass added. Nothing in it is known
// to be rekordbox's, and export 128 no longer has the rows of the four
// tracks rekordbox removed, so their master ids say nothing either: every
// removal is a question, unticked, never a tick. (Its only entry taken out
// is B08's move in "T73 Order", not a removal: still ticked.)
void testUnmarked()
{
    const auto stick =
        makeStick("t73_unmarked", "m-before-R3.db", "rekordbox-baseline-export40.tsv.gz", true, false);
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    int failed = 0;
    const auto expect = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            ++failed;
            std::cerr << "FAIL #559 unmarked: " << what << "\n";
        }
    };
    const QVariantMap counts = controller.sectionCounts();
    expect(counts.value(QStringLiteral("tracksToRemove")).toInt() == 0, "no track removal is a row of its own");
    int tracks = 0;
    int playlists = 0;
    for (const Row &row : controller.rows()->rows()) {
        const std::string &text = row.header.reasonText;
        const bool asked = text.find("Seabass can't tell whether") != std::string::npos;
        tracks += asked && text.starts_with("rekordbox no longer has this track.");
        playlists += asked && text.starts_with("rekordbox no longer has this playlist.");
        if (asked) {
            expect(!row.included, "unticked: " + text);
        }
        const auto *remove = row.edit ? std::get_if<d::TrackToRemove>(&*row.edit) : nullptr;
        expect(!(remove && row.included), "no removal ticked");
    }
    expect(tracks == 4, "the four tracks rekordbox removed are asked, got " + std::to_string(tracks));
    expect(playlists == 2, "the two playlists rekordbox deleted are asked, got " + std::to_string(playlists));
    assert(failed == 0);
    std::cout << "unmarked: against a record that marks nothing, every removal is asked OK\n";
}

// #559, review SHOULD 8: rekordbox's export holds both master ids of every
// row, and the reader reads them: if it did not, every track would read as
// of no known maker, and nothing would go red but the questions' count.
void testMasterIds()
{
    const auto rows = seabass::infrastructure::rekordbox::KaitaiRekordboxReader(
                          pathToUtf8(g_fixture / "stick" / "PIONEER"))
                          .readAll();
    assert(!rows.empty());
    std::size_t read = 0;
    std::size_t both = 0;
    for (const auto &t : rows) {
        read += t.masterIdsRead ? 1 : 0;
        both += t.masterContentId != 0 && t.masterDbId != 0 ? 1 : 0;
    }
    std::cout << "  " << rows.size() << " rows, master ids read on " << read << ", both set on " << both << "\n";
    assert(read == rows.size() && "the reader reads the master ids of every row");
    assert(both == rows.size() && "rekordbox's export gives every row both");
    // The record built from them: every track rekordbox's.
    const d::RekordboxBaseline record =
        d::baselineFrom(rows, {}, 128, [](const std::string &file) { return file; },
                        [](const std::string &key) { return key; });
    for (const auto &row : record.tracks) {
        assert(row.maker == d::BaselineTrack::Maker::Rekordbox);
    }
    std::cout << "masterids: rekordbox's export reads with both master ids on every row OK\n";
}

// --- save, undo, save --------------------------------------------------

void testSaveUndoSave()
{
    const auto stick = makeStick("t73_save", "m-before-R3.db", "rekordbox-baseline-export40.tsv.gz");
    const testing::DatabaseDump before = testing::dumpDatabase(stick.db);
    const std::string record40 = fileBytes(recordOf(stick));
    const std::string informationSql = "SELECT id, uuid, schemaVersionMajor, schemaVersionMinor, schemaVersionPatch, "
                                       "currentPlayedIndiciator, lastRekordBoxLibraryImportReadCounter FROM "
                                       "Information;";
    const auto informationBefore = testing::sqlRows(stick.db, informationSql);
    assert(informationBefore.size() == 1 && informationBefore[0].back() == "40");

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assertGoldenProposal(controller);
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    assert(controller.stagedCount() == 24);
    LibraryEditSession *session = sessionOf(stick);
    for (const auto &line : session->pendingDescriptions()) {
        std::cout << "    staged: " << line.toStdString() << "\n";
    }

    // Save 1. The hardware round's page said "16 changes made".
    const QVariantMap first = waitForSave(session, controller, false);
    assert(first.value("written").toInt() == 16 && first.value("total").toInt() == 16);
    assert(first.value("unit").toString() == QStringLiteral("changes"));
    assert(controller.proposalEmpty() && controller.rows()->rowCount() == 0 && "nothing left after the save");
    assert(controller.baselineSequence() == 128);
    const auto saved1 = engineFacts(stick.engine);
    printFacts(saved1);
    assertSavedAsOnHardware(saved1);
    const auto hardware = engineFacts(engineCopy("m-after-R3c-save1.db", "t73_hardware_save1"));
    assert(sameFacts(hardware, saved1, "save 1 against Seabass/1.0's save 1 on the stick"));
    const testing::DatabaseDump dump1 = testing::dumpDatabase(stick.db);
    const auto playlist1 = rowsButClock(stick.db, "Playlist");
    const auto track1 = rowsButClock(stick.db, "Track");
    assert(testing::sqlRows(stick.db, "SELECT lastRekordBoxLibraryImportReadCounter FROM Information;")[0][0]
           == "128");
    std::cout << "save: the 24 rows saved as the hardware round found them, every chain whole OK\n";

    // Undo: m.db as before but Engine's import counter, which the undo
    // (a save with both catalogs) leaves level with export 128; the
    // record back at 40, byte for byte; the 24 rows again.
    assert(controller.canUndo());
    waitForSave(session, controller, true);
    {
        testing::DatabaseDump after = testing::dumpDatabase(stick.db);
        testing::DatabaseDump beforeButInformation = before;
        beforeButInformation.erase("Information");
        after.erase("Information");
        const auto diffs = testing::differences(beforeButInformation, after);
        testing::printDifferences(diffs);
        assert(diffs.empty());
        const auto information = testing::sqlRows(stick.db, informationSql);
        assert(information.size() == 1);
        for (std::size_t c = 0; c + 1 < information[0].size(); ++c) {
            assert(information[0][c] == informationBefore[0][c]);
        }
        assert(information[0].back() == "128");
        const auto chains = testing::checkEngineChains(stick.db);
        assert(chains.whole());
    }
    assert(fileBytes(recordOf(stick)) == record40);
    assertGoldenProposal(controller);
    std::cout << "undo: m.db and the record as before save 1, the 24 rows again OK\n";

    // Save 2: the same Engine as save 1.
    seabass::testing::stageLeavingOut(controller);
    assert(controller.stagedCount() == 24);
    waitForSave(session, controller, false);
    assert(controller.proposalEmpty() && controller.rows()->rowCount() == 0);
    const auto saved2 = engineFacts(stick.engine);
    assert(sameFacts(saved1, saved2, "save 2 against save 1"));
    // Row for row the same m.db as save 1 but the clock: the same ids,
    // entries, tracks, cues and import counter. Playlist.lastEditTime and
    // Track.dateAdded and lastEditTime are the time of the write (whole
    // seconds in Track, so two saves on a loaded machine differ there).
    {
        testing::DatabaseDump dump2 = testing::dumpDatabase(stick.db);
        testing::DatabaseDump dump1ButClocked = dump1;
        for (const char *table : {"Playlist", "Track"}) {
            dump1ButClocked.erase(table);
            dump2.erase(table);
        }
        const auto diffs = testing::differences(dump1ButClocked, dump2);
        testing::printDifferences(diffs);
        assert(diffs.empty());
        assert(rowsButClock(stick.db, "Playlist") == playlist1);
        assert(rowsButClock(stick.db, "Track") == track1);
    }
    std::cout << "save again: the same m.db as save 1 but its write times, nothing left to propose OK\n";
}

// --- in sync (#97) -----------------------------------------------------

// A save that has nothing to do with this page: a playlist made in Engine.
void saveSomethingElse(const testing::EngineChangeStick &stick);
void undoOwn(const testing::EngineChangeStick &stick);

void testInSync()
{
    // The record at 128 and Engine after save 2: nothing to do.
    {
        const auto stick = makeStick("t73_insync_recorded", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        const std::string record = fileBytes(recordOf(stick));
        RekordboxExportSyncController controller;
        analyze(controller, stick);
        assert(controller.hasBaseline() && controller.proposalEmpty());
        assert(!controller.canStage() && "nothing ticked and nothing to decline: nothing to stage");
        LibraryEditSession *session = sessionOf(stick);
        seabass::testing::stageLeavingOut(controller);
        assert(session->pendingCount() == 0 && "a press stages nothing");
        controller.rememberExport();
        assert(session->pendingCount() == 0 && !session->writing() && "the record is there already");
        assert(fileBytes(recordOf(stick)) == record);
        std::cout << "insync: with the record, nothing to stage and nothing saved OK\n";
    }

    // The record behind the stick (export 120), both libraries level: no
    // button for it, the next save on the stick brings the record forward
    // (#451), backed up first.
    {
        const auto stick = makeStick("t73_insync_behind", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        {
            std::string error;
            auto old = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
            assert(old && error.empty() && old->pdbSequence == 128);
            old->pdbSequence = 120;
            const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
                stick.root, *old, [](const std::string &) {}, &error);
            assert(written && error.empty());
            (void)written;
        }
        RekordboxExportSyncController controller;
        analyze(controller, stick);
        assert(controller.hasBaseline() && controller.proposalEmpty() && controller.baselineSequence() == 120
               && controller.currentSequence() == 128);
        assert(!controller.canRememberExport() && "the stick has a record: no button");
        LibraryEditSession *session = sessionOf(stick);
        assert(!session->canUndo());
        controller.rememberExport();
        assert(session->pendingCount() == 0 && !session->writing());
        const std::string old = fileBytes(recordOf(stick));
        saveSomethingElse(stick);
        std::string error;
        const auto now = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
        assert(error.empty() && now && now->pdbSequence == 128 && "the record is at the stick's export");
        undoOwn(stick);
        assert(fileBytes(recordOf(stick)) == old && "Undo Last Save takes it back");
        std::cout << "insync: a record behind the stick, the next save brings it to export 128 OK\n";
    }

    // The same, with two answers in the old record. One still holds: B07's
    // rating, 3 stars in Engine and in the record (who wrote it unknown),
    // none in rekordbox, answered "keep Engine's" at rekordbox's "none",
    // which rekordbox still has. The planner leaves it out and the page is
    // empty. The other is outdated: B08's rating was answered at 4 stars in
    // rekordbox, which both libraries have since dropped. The next save
    // carries the first, with the record's 3 stars, and drops the second.
    {
        const auto stick = makeStick("t73_insync_behind_declines", "m-after-R3d.db",
                                     "rekordbox-baseline-export128.tsv.gz");
        const std::string b07 = "contents/seabass test/t73 base/t73-b07-click-44k-114bpm.flac";
        const std::string b08 = "contents/seabass test/t73 base/t73-b08-click-44k-116bpm.flac";
        const std::string heldKey = seabass::domain::ratingItemKey(b07);
        const std::string heldState = seabass::domain::engineUpdateStateHash("rating:none");
        const std::string outdatedKey = seabass::domain::ratingItemKey(b08);
        assert(testing::sqlExec(stick.db, "UPDATE Track SET rating = 60 WHERE id = 1"));
        {
            std::string error;
            auto old = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
            assert(old && error.empty() && old->pdbSequence == 128);
            old->pdbSequence = 120;
            for (auto &track : old->tracks) {
                if (track.pathKey == b07) {
                    track.rating = 3;
                }
            }
            assert(old->findTrack(b07) && old->findTrack(b07)->rating == 3 && old->findTrack(b08));
            old->declined[heldKey] = heldState;
            old->declined[outdatedKey] = seabass::domain::engineUpdateStateHash("rating:4");
            const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
                stick.root, *old, [](const std::string &) {}, &error);
            assert(written && error.empty());
            (void)written;
        }
        RekordboxExportSyncController controller;
        analyze(controller, stick);
        assert(controller.hasBaseline() && controller.proposalEmpty()
               && "B07's answer still holds, B08 is level: nothing on the page");
        saveSomethingElse(stick);
        std::string error;
        const auto now = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
        assert(error.empty() && now && now->pdbSequence == 128);
        const auto held = now->declined.find(heldKey);
        assert(held != now->declined.end() && held->second == heldState && "the answer that holds carries over");
        assert(now->findTrack(b07)->rating == 3 && "with the value it kept");
        assert(now->declined.count(outdatedKey) == 0 && "the outdated answer drops");
        assert(!now->findTrack(b08)->rating && "B08 advances to the value both libraries have");
        // Analysed again on the new record: still nothing to ask.
        analyze(controller, stick);
        assert(controller.proposalEmpty() && !controller.canRememberExport());
        std::cout << "insync: a save with a record behind keeps the answer that holds, drops the outdated one OK\n";
    }

    // No record yet and a track entry of export.pdb damaged (#508): the
    // first record would be made from a short list, with no earlier one to
    // keep the left-out track from. Remember this export is not offered.
    {
        const auto shortStick = makeStick("t73_insync_first_short", "m-after-R3d.db", "");
        const fs::path pdb = shortStick.pioneer / "rekordbox" / "export.pdb";
        std::string bytes;
        {
            std::ifstream in(pdb, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), {});
        }
        bool damaged = false;
        for (const auto &track :
             seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(shortStick.pioneer)).readTracks()) {
            // As export.pdb writes it: a reader names it with the system's separators.
            const std::string file = pathToGenericUtf8(pathFromUtf8(track.filePath));
            const std::size_t from = file.rfind("/Contents/");
            if (from == std::string::npos) {
                continue;
            }
            const std::string text = file.substr(from);
            const auto at = bytes.find(text);
            if (text.size() > 126 || at == std::string::npos || at == 0 || bytes.find(text, at + 1) != std::string::npos
                || (static_cast<unsigned char>(bytes[at - 1]) & 1) == 0) {
                continue;
            }
            bytes[at - 1] = '\x40';
            bytes[at] = '\x01';
            bytes[at + 1] = '\0';
            std::ofstream(pdb, std::ios::binary | std::ios::trunc) << bytes;
            damaged = true;
            break;
        }
        assert(damaged && "precondition: one track entry damaged");
        RekordboxExportSyncController controller;
        analyze(controller, shortStick);
        std::cout << "  short list, no record: proposal empty " << controller.proposalEmpty() << ", note \""
                  << controller.tracksLeftOutNote().toStdString() << "\"\n";
        assert(!controller.hasBaseline() && !controller.tracksLeftOutNote().isEmpty()
               && "precondition: no record, a track left out");
        if (controller.canRememberExport()) {
            std::cerr << "  Remember this export is offered on a short list\n";
        }
        assert(!controller.canRememberExport() && "no first record from a list with a track left out");
        std::cout << "insync: without a record and with a track entry left out, Remember this export is not offered OK\n";
    }

    // No record yet: the first visit after Create Engine Library.
    const auto stick = makeStick("t73_insync_first", "m-after-R3d.db", "");
    assert(!fs::exists(recordOf(stick)));
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    for (const Row &row : controller.rows()->rows()) {
        std::cerr << "  first visit lists: " << row.kind.toStdString() << " " << describe(row) << "\n";
    }
    assert(!controller.hasBaseline());
    assert(controller.proposalEmpty() && "the libraries match");
    LibraryEditSession *session = sessionOf(stick);
    assert(!session->canUndo());

    QSignalSpy recorded(&controller, &RekordboxExportSyncController::recordSaved);
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);

    // A remember whose save fails leaves nothing staged: no Save offering
    // the record, the failure said, and the button there for a second try.
    // A file where the save's backup folder has to go: the save cannot
    // make its backup, so the record is never applied. A file, not a
    // permission: permissions do not stop root (CI) nor work alike on
    // every platform.
    const fs::path blocker = stick.root / "Seabass" / "backups";
    fs::create_directories(blocker.parent_path());
    assert(!fs::exists(blocker) && "precondition: no backup folder yet");
    {
        std::ofstream(blocker) << "not a folder";
    }
    controller.rememberExport();
    assert(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }) && "the refused save finished");
    waitUntilIdle(controller);
    fs::remove(blocker);
    {
        const QVariantMap refused = finished.takeFirst().at(0).toMap();
        std::cout << "  refused remember: error \"" << refused.value("error").toString().toStdString() << "\"\n";
        assert(!refused.value("error").toString().isEmpty() && "precondition: the save failed");
    }
    std::cout << "  page says: " << controller.errorMessage().toStdString() << "\n";
    assert(session->pendingCount() == 0 && !session->dirty() && "nothing left staged after a remember that failed");
    assert(controller.stagedCount() == 0);
    assert(controller.errorMessage().startsWith(QStringLiteral("This export was not remembered: ")));
    assert(recorded.isEmpty());
    assert(!fs::exists(recordOf(stick)));
    assert(!controller.hasBaseline() && controller.proposalEmpty() && "Remember this export is offered again");
    std::cout << "insync: a remember whose save fails leaves nothing staged and says why OK\n";

    controller.rememberExport();
    assert(session->writing() && "saved at once, nothing left for the user to stage and save");
    assert(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }) && "the save finished");
    waitUntilIdle(controller);
    const QVariantMap summary = finished.takeFirst().at(0).toMap();
    std::cout << "  remember: error \"" << summary.value("error").toString().toStdString() << "\", warning \""
              << summary.value("warning").toString().toStdString() << "\"\n";
    assert(summary.value("error").toString().isEmpty());
    assert(summary.value("warning").toString().isEmpty());
    assert(session->pendingCount() == 0 && !session->dirty());
    assert(controller.stagedCount() == 0);

    std::string error;
    const auto baseline = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(error.empty() && baseline && "the record is on the stick");
    assert(baseline->pdbSequence == 128);
    assert(!baseline->tracks.empty());
    assert(recorded.size() == 1 && "the page is told what was recorded");
    const QString said = recorded.takeFirst().at(0).toString();
    std::cout << "  said: " << said.toStdString() << "\n";
    assert(said.startsWith(QStringLiteral("Remembered this export: ")));
    assert(said.contains(QString::number(baseline->tracks.size()) + QStringLiteral(" tracks")));
    assert(!said.contains(QStringLiteral("record")) && !said.contains(QStringLiteral("0 ")));
    assert(controller.hasBaseline() && controller.proposalEmpty() && controller.baselineSequence() == 128);
    assert(session->canUndo() && "backed up first: Undo Last Save takes it away");
    std::cout << "insync: without a record, Remember this export records export 128 at once OK\n";

    controller.undoLastOperation();
    assert(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }) && "the undo finished");
    waitUntilIdle(controller);
    assert(finished.takeFirst().at(0).toMap().value("error").toString().isEmpty());
    assert(!fs::exists(recordOf(stick)) && "the undo takes the first record away");
    assert(!controller.hasBaseline() && controller.proposalEmpty());
    assert(recorded.isEmpty() && "an undo is not a record saved");
    std::cout << "insync: Undo Last Save takes the first record away again OK\n";

    // Not in sync, every row unticked: nothing to stage. Left out, that is
    // recorded, and the page is told so, the save counting nothing.
    {
        const auto other = makeStick("t73_insync_declined", "m-before-R3.db", "rekordbox-baseline-export40.tsv.gz");
        RekordboxExportSyncController page;
        analyze(page, other);
        assert(page.canStage() && page.checkedCount() > 0);
        for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                    "cuesToEngine", "restoresToRekordbox"}) {
            page.setSectionIncluded(QString::fromLatin1(section), false);
        }
        assert(page.checkedCount() == 0);
        assert(!page.canStage() && "nothing ticked and nothing decided");
        seabass::testing::leaveOutUnticked(page);
        assert(page.canStage() && "nothing ticked, but the rows left out are recorded");
        page.stageSelected();
        LibraryEditSession *otherSession = sessionOf(other);
        assert(otherSession->pendingCount() == 1 && "the record alone");
        QSignalSpy saidDeclined(&page, &RekordboxExportSyncController::recordSaved);
        const QVariantMap declinedSummary = waitForSave(otherSession, page, false);
        assert(declinedSummary.value("total").toInt() == 0);
        assert(saidDeclined.size() == 1);
        assert(saidDeclined.takeFirst().at(0).toString() == QStringLiteral("Recorded your choices for the next sync."));
        std::cout << "insync: a stage of nothing ticked records the declines and says so OK\n";
    }

    // An empty answer the record settles: B01's comment changed on both
    // sides since the record (BothChanged), answered with Engine's side,
    // which writes nothing. Staged as the record alone, saved, and the
    // conflict is not asked again.
    {
        const auto both = makeStick("t73_insync_both_changed", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        assert(testing::sqlExec(both.db, "UPDATE Track SET comment = 'Engine comment' WHERE filename LIKE "
                                         "'T73-B01-%';"));
        std::string error;
        auto record = seabass::infrastructure::local::readRekordboxBaseline(both.root, &error);
        assert(error.empty() && record);
        int planted = 0;
        for (auto &track : record->tracks) {
            if (track.comment == "T73 comment") {
                track.comment = "Older comment";
                ++planted;
            }
        }
        assert(planted == 1 && "precondition: the record knew B01's comment");
        assert(seabass::infrastructure::local::writeRekordboxBaseline(
            both.root, *record, [](const std::string &) {}, &error));
        RekordboxExportSyncController page;
        analyze(page, both);
        int row = -1;
        std::string key;
        for (std::size_t i = 0; i < page.rows()->rows().size(); ++i) {
            const Row &r = page.rows()->rows()[i];
            std::cerr << "  both changed lists: " << r.kind.toStdString() << " " << describe(r) << "\n";
            if (r.section == Section::Conflicts && r.conflict
                && r.header.reason == d::EngineUpdateReason::BothChanged && r.conflict->engineChoice.empty()) {
                row = static_cast<int>(i);
                key = r.header.key;
            }
        }
        assert(row >= 0 && "precondition: the comment is a BothChanged conflict whose Engine side writes nothing");
        assert(page.hasBaseline() && !page.canStage());
        page.resolveConflict(row, false);
        assert(page.checkedCount() == 0 && page.canStage() && "an empty answer the record settles is staged");
        seabass::testing::stageLeavingOut(page);
        LibraryEditSession *bothSession = sessionOf(both);
        assert(bothSession->pendingCount() == 1 && "the record alone");
        QSignalSpy said(&page, &RekordboxExportSyncController::recordSaved);
        const QVariantMap summary = waitForSave(bothSession, page, false);
        assert(summary.value("total").toInt() == 0);
        assert(said.size() == 1);
        for (const Row &r : page.rows()->rows()) {
            assert(!(r.section == Section::Conflicts && r.header.key == key) && "the answered conflict is not asked again");
        }
        std::cout << "insync: an empty answer to a comment both sides changed is recorded and not asked again OK\n";
    }
}

// --- remembered ----------------------------------------------------------

// rekordbox's view of one T73 track ("B01"): its export.pdb row.
seabass::domain::Track rekordboxRowOf(const testing::EngineChangeStick &stick, const std::string &name)
{
    seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(stick.pioneer));
    for (auto &track : reader.readAll()) {
        if (track.filename.rfind("T73-" + name + "-", 0) == 0) {
            return track;
        }
    }
    assert(false && "the track is in export.pdb");
    return {};
}

// What rekordbox's next export does to a rating Seabass wrote: master.db
// never saw it, so export.pdb gets rekordbox's own back.
void exportRating(const testing::EngineChangeStick &stick, const std::string &name, int stars)
{
    seabass::infrastructure::rekordbox::PdbRowWriter writer(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
    assert(writer.setTrackRating(static_cast<std::uint32_t>(std::stoul(rekordboxRowOf(stick, name).sourceId)), stars));
    assert(writer.commit());
}

// What the record remembers across saves of the page (#108): a rating
// Seabass wrote, kept as Engine's when an export brought rekordbox's back,
// goes back by itself after the next such export; the mark of a comment
// Seabass wrote stays while the record's comment is that one, and a stale
// mark goes. Libraries in sync at export 128, then planted: Seabass wrote
// 5 stars on B01 (record and Engine), rekordbox's export still has 4.
void testRemembered()
{
    namespace local = seabass::infrastructure::local;
    const auto stick = makeStick("t73_remembered", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    const std::string b01 = Base + "t73-b01-click-44k-102bpm.flac";
    const std::string b02 = Base + "t73-b02-click-44k-104bpm.flac";
    const std::string ratingKey = "rating:" + b01;
    const std::string commentKey = "comment:" + b01;
    const std::string staleKey = "comment:" + b02;
    const std::string kept = d::keptRatingAnswer(5, "rating:4");
    assert(testing::sqlExec(stick.db, "UPDATE Track SET rating = 100 WHERE filename LIKE 'T73-B01-%';"));
    std::string error;
    auto record = local::readRekordboxBaseline(stick.root, &error);
    assert(error.empty() && record);
    int planted = 0;
    for (auto &track : record->tracks) {
        if (track.pathKey == b01) {
            assert(track.comment == "T73 comment" && "precondition: the record knew B01's comment");
            track.rating = 5;
            track.ratingOrigin = d::ValueOrigin::Seabass;
            ++planted;
        }
    }
    assert(planted == 1);
    record->declined[commentKey] = d::seabassCommentMarker("T73 comment");
    record->declined[staleKey] = d::seabassCommentMarker("long gone");
    assert(local::writeRekordboxBaseline(stick.root, *record, [](const std::string &) {}, &error));
    const auto recorded = [&] {
        std::string why;
        auto now = local::readRekordboxBaseline(stick.root, &why);
        assert(why.empty() && now);
        return *now;
    };
    const auto rowOf = [](RekordboxExportSyncController &page, const std::string &key, Section section) {
        const auto &rows = page.rows()->rows();
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].section == section && rows[i].header.key == key) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };

    // 1. Asked; answered with Engine's 5 stars, written back onto rekordbox.
    {
        RekordboxExportSyncController page;
        analyze(page, stick);
        const int row = rowOf(page, ratingKey, Section::Conflicts);
        assert(row >= 0 && "a rating Seabass wrote that rekordbox has otherwise asks");
        assert(rowOf(page, ratingKey, Section::RestoresToRekordbox) < 0);
        page.resolveConflict(row, false);
        seabass::testing::stageLeavingOut(page);
        assert(page.errorMessage().isEmpty());
        waitForSave(sessionOf(stick), page, false);
        const auto after = recorded();
        assert(after.declined.count(ratingKey) && after.declined.at(ratingKey) == kept && "the answer is remembered");
        assert(after.declined.count(commentKey) && "the mark of B01's comment stays: the record's comment is it");
        assert(!after.declined.count(staleKey) && "a stale mark goes");
        assert(rekordboxRowOf(stick, "B01").rating == 5);
        std::cout << "remembered: a rating kept as Engine's is recorded with rekordbox's at the time OK\n";
    }

    // 2. The next export brings 4 back: Engine's goes back, ticked, not asked.
    exportRating(stick, "B01", 4);
    {
        RekordboxExportSyncController page;
        analyze(page, stick);
        assert(rowOf(page, ratingKey, Section::Conflicts) < 0 && "not asked again");
        const int row = rowOf(page, ratingKey, Section::RestoresToRekordbox);
        assert(row >= 0 && page.rows()->rows()[static_cast<std::size_t>(row)].included);
        seabass::testing::stageLeavingOut(page);
        assert(page.errorMessage().isEmpty());
        waitForSave(sessionOf(stick), page, false);
        assert(rekordboxRowOf(stick, "B01").rating == 5);
        assert(recorded().declined.at(ratingKey) == kept && "still remembered");
        std::cout << "remembered: the next export's 4 stars are put back to Engine's 5 without asking OK\n";
    }

    // 3. A save about another track (rekordbox rated B02) keeps both.
    exportRating(stick, "B02", 1);
    {
        RekordboxExportSyncController page;
        analyze(page, stick);
        assert(rowOf(page, ratingKey, Section::RestoresToRekordbox) < 0 && rowOf(page, ratingKey, Section::Conflicts) < 0);
        assert(rowOf(page, "rating:" + b02, Section::MetadataToEngine) >= 0);
        seabass::testing::stageLeavingOut(page);
        assert(page.errorMessage().isEmpty());
        waitForSave(sessionOf(stick), page, false);
        const auto after = recorded();
        assert(after.declined.count(ratingKey) && after.declined.at(ratingKey) == kept);
        assert(after.declined.count(commentKey) && after.declined.at(commentKey) == d::seabassCommentMarker("T73 comment"));
        std::cout << "remembered: a save that does not offer B01 keeps its answer and its comment's mark OK\n";
    }

    // 4. rekordbox rated B01 otherwise: asked again.
    exportRating(stick, "B01", 2);
    {
        RekordboxExportSyncController page;
        analyze(page, stick);
        assert(rowOf(page, ratingKey, Section::Conflicts) >= 0 && "another rating in rekordbox asks again");
        std::cout << "remembered: another rating in rekordbox asks again OK\n";
    }

    // 5. Both sides moved together outside Sync, rating and comment (Engine
    //    to rekordbox's 2 stars, both to one new comment): nothing offered
    //    for B01, and a save about another track lets the record take
    //    what both have, dropping the answer and the mark. rekordbox's
    //    next change then goes to Engine, ticked, not "both changed".
    assert(testing::sqlExec(stick.db, "UPDATE Track SET rating = 40, comment = 'both moved' WHERE filename LIKE "
                                      "'T73-B01-%';"));
    const auto exportComment = [&](const std::string &text) {
        seabass::infrastructure::rekordbox::PdbRowWriter writer(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        std::string refusal;
        assert(writer.setTrackComment(static_cast<std::uint32_t>(std::stoul(rekordboxRowOf(stick, "B01").sourceId)),
                                      text, &refusal));
        assert(writer.commit());
    };
    exportComment("both moved");
    exportRating(stick, "B02", 3);
    {
        RekordboxExportSyncController page;
        analyze(page, stick);
        for (const auto &key : {ratingKey, commentKey}) {
            for (const Row &r : page.rows()->rows()) {
                assert(r.header.key != key && "level: nothing offered for B01");
            }
        }
        seabass::testing::stageLeavingOut(page);
        assert(page.errorMessage().isEmpty());
        waitForSave(sessionOf(stick), page, false);
        const auto after = recorded();
        assert(!after.declined.count(ratingKey) && !after.declined.count(commentKey)
               && "both moved on: the answer and the mark go");
        const auto *b = after.findTrack(b01);
        assert(b && b->rating == 2 && b->comment == "both moved" && "the record takes what both have");
    }
    exportRating(stick, "B01", 1);
    exportComment("rekordbox's newer");
    {
        RekordboxExportSyncController page;
        analyze(page, stick);
        assert(rowOf(page, ratingKey, Section::Conflicts) < 0 && rowOf(page, commentKey, Section::Conflicts) < 0);
        const int rating = rowOf(page, ratingKey, Section::MetadataToEngine);
        const int comment = rowOf(page, commentKey, Section::MetadataToEngine);
        assert(rating >= 0 && comment >= 0 && "rekordbox's changes go to Engine");
        assert(page.rows()->rows()[static_cast<std::size_t>(rating)].included
               && page.rows()->rows()[static_cast<std::size_t>(comment)].included);
        std::cout << "remembered: both sides moved together, the record follows, rekordbox's next change goes to "
                     "Engine OK\n";
    }
}

// --- replay ------------------------------------------------------------

void testReplay()
{
    for (const char *state : {"m-after-R3d.db", "m-after-R1b.db"}) {
        const auto stick =
            makeStick(std::string("t73_replay_") + state, state, "rekordbox-baseline-export128.tsv.gz");
        RekordboxExportSyncController controller;
        analyze(controller, stick);
        assert(controller.hasBaseline() && controller.baselineSequence() == 128);
        for (const Row &row : controller.rows()->rows()) {
            std::cerr << "  " << state << " lists: " << row.kind.toStdString() << " " << describe(row) << "\n";
        }
        assert(controller.rows()->rowCount() == 0 && "no row in any section, cue rows included");
        assert(controller.proposalEmpty());
        assert(!controller.onlyCues());

        // The players kept what Seabass wrote: N1's pads at 30 and 60 s,
        // N2's at 28.8 s, B11's at 30 s, at 48 kHz; and analysed them.
        const auto facts = engineFacts(stick.engine);
        printFacts(facts);
        assertSavedAsOnHardware(facts);
        assert(facts.at("track B11").find(", pad 1 1440000 ") != std::string::npos);
        for (const char *track : {"track N1", "track N2", "track B11"}) {
            assert(facts.at(track).find("rate 48000") != std::string::npos);
        }
        for (const char *analysed : {"N1", "N2", "B11"}) {
            const auto rows = testing::sqlRows(stick.db, std::string("SELECT isAnalyzed FROM Track WHERE filename LIKE "
                                                                     "'T73-")
                                                             + analysed + "-%';");
            assert(rows.size() == 1 && rows[0][0] == "1" && "the Prime 4 analysed it");
        }
        std::cout << "replay " << state << ": nothing to propose after the players, no cue rows OK\n";
    }
}

// --- rekordbox's analysis with the sync ------------------------------------

using seabass::application::SyncAnalysisPolicy;

// Track id by the file's short name ("B01", "N1").
std::int64_t trackIdOf(const testing::EngineChangeStick &stick, const std::string &name)
{
    return testing::sqlScalar(stick.db, "SELECT id FROM Track WHERE filename LIKE 'T73-" + name + "-%';");
}

// Every row's analysis, the columns a copy may write, by track id.
std::map<std::int64_t, std::vector<std::string>> analysisRows(const std::string &db)
{
    std::map<std::int64_t, std::vector<std::string>> out;
    for (auto row : testing::sqlRows(db, "SELECT t.id, t.isAnalyzed, t.isBeatGridLocked, t.bpmAnalyzed, t.key, "
                                         "p.trackData, p.overviewWaveFormData, p.beatData, t.bpm FROM Track t LEFT JOIN "
                                         "PerformanceData p ON p.trackId = t.id ORDER BY t.id;")) {
        const std::int64_t id = std::stoll(row.front());
        row.erase(row.begin());
        out[id] = std::move(row);
    }
    return out;
}

enum Column { IsAnalyzed = 0, Locked = 1, BpmAnalyzed = 2, Key = 3, TrackData = 4, Overview = 5, BeatData = 6, Bpm = 7 };

// The player analysed B01: B04's analysis (a Prime 4's own, from S4) on
// B01's row, the columns a player writes. `locked`: and its grid locked.
void pretendPlayerAnalysedB01(const testing::EngineChangeStick &stick, bool locked)
{
    const std::string b01 = std::to_string(trackIdOf(stick, "B01"));
    const std::string b04 = std::to_string(trackIdOf(stick, "B04"));
    const bool done = testing::sqlExec(
        stick.db, "UPDATE PerformanceData SET trackData = (SELECT trackData FROM PerformanceData WHERE trackId = " + b04
                      + "), overviewWaveFormData = (SELECT overviewWaveFormData FROM PerformanceData WHERE trackId = "
                      + b04 + "), beatData = (SELECT beatData FROM PerformanceData WHERE trackId = " + b04
                      + ") WHERE trackId = " + b01 + "; UPDATE Track SET isAnalyzed = 1, isBeatGridLocked = "
                      + (locked ? "1" : "0") + " WHERE id = " + b01 + ";");
    assert(done);
    (void)done;
    assert(analysisRows(stick.db).at(std::stoll(b01))[IsAnalyzed] == "1");
}

// The files under `dir`, by path from it with '/' on every platform (the
// keys are compared with "Database2/m.db" and the like), with their bytes;
// none when it is not there.
std::map<std::string, std::string> filesUnder(const fs::path &dir)
{
    std::map<std::string, std::string> out;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return out;
    }
    for (const auto &entry : fs::recursive_directory_iterator(dir)) {
        if (entry.is_regular_file()) {
            out[pathToGenericUtf8(fs::relative(entry.path(), dir))] = fileBytes(entry.path());
        }
    }
    return out;
}

fs::path overviewDirOf(const testing::EngineChangeStick &stick)
{
    return stick.engine / "Database2" / "OverviewData";
}

fs::path keptDirOf(const testing::EngineChangeStick &stick)
{
    return seabass::infrastructure::local::keptEngineAnalysisFile(stick.root, "x").parent_path();
}

std::vector<std::byte> blobOf(const std::string &db, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    sqlite3_open_v2(db.c_str(), &handle, SQLITE_OPEN_READONLY, nullptr);
    sqlite3_stmt *stmt = nullptr;
    sqlite3_prepare_v2(handle, sql.c_str(), -1, &stmt, nullptr);
    std::vector<std::byte> out;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto *bytes = static_cast<const std::byte *>(sqlite3_column_blob(stmt, 0));
        out.assign(bytes, bytes + sqlite3_column_bytes(stmt, 0));
    }
    sqlite3_finalize(stmt);
    sqlite3_close(handle);
    return out;
}

// What one save with the options did: the summary, and the stick before
// and after.
struct AnalysisRun
{
    testing::EngineChangeStick stick;
    QVariantMap summary;
    std::map<std::int64_t, std::vector<std::string>> before;
    std::map<std::int64_t, std::vector<std::string>> after;
    testing::DatabaseDump dumpBefore;
    QStringList pending;
    // Each staged row's text on the page, by the row's key.
    std::map<QString, QString> stagedText;
    // What the page says once staged about rekordbox's analysis it does
    // not copy (#178), and just before the save when something was done
    // between the two.
    QString offNote;
    QString offNoteAtSave;
};

// The staged rows' texts of every run, switches on or off: the same
// proposal staged the same way, so the same text on every row.
std::vector<std::pair<std::string, std::map<QString, QString>>> g_stagedTexts;

int ridersIn(const QStringList &pending);

AnalysisRun runSyncWith(const std::string &name, std::optional<std::pair<bool, bool>> options, bool analyseB01,
                        bool lockB01, RekordboxExportSyncController &controller, bool experimental = true,
                        const std::function<void()> &betweenStageAndSave = {})
{
    AnalysisRun run;
    run.stick = makeStick(name, "m-before-R3.db", "rekordbox-baseline-export40.tsv.gz");
    if (analyseB01) {
        pretendPlayerAnalysedB01(run.stick, lockB01);
    }
    run.before = analysisRows(run.stick.db);
    run.dumpBefore = testing::dumpDatabase(run.stick.db);
    SyncAnalysisPolicy::reset();
    if (options) {
        SyncAnalysisPolicy::set(options->first, options->second);
    }
    // Experimental: the switches count only with the gate open.
    SyncAnalysisPolicy::setExperimentalEnabled(experimental);
    analyze(controller, run.stick);
    // B01 analysed by the player: its grid and waveform differ from
    // rekordbox's, a conflict each part asked for, left open here (#136).
    std::set<std::string> conflicts;
    if (analyseB01 && options && experimental) {
        const std::string b01 = "contents/seabass test/t73 base/t73-b01-click-44k-102bpm.flac";
        if (options->first) {
            conflicts.insert("analysis:grid:" + b01);
        }
        if (options->second) {
            conflicts.insert("analysis:waveform:" + b01);
        }
    }
    assertGoldenProposal(controller, conflicts);
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    assert(controller.stagedCount() == 24);
    LibraryEditSession *session = sessionOf(run.stick);
    run.pending = session->pendingDescriptions();
    run.offNote = controller.analysisOffNote();
    // Every staged row says its own change: one of the save's lines, never
    // an analysis rider's (the riders sit among the changes, before the
    // deletes and removals, and stage no row of their own).
    {
        RekordboxExportSyncListModel *model = controller.rows();
        int staged = 0;
        for (int r = 0; r < model->rowCount(); ++r) {
            const QModelIndex index = model->index(r, 0);
            if (!model->data(index, RekordboxExportSyncListModel::StagedRole).toBool()) {
                continue;
            }
            ++staged;
            const QString key = model->data(index, RekordboxExportSyncListModel::KeyRole).toString();
            const QString text = model->data(index, RekordboxExportSyncListModel::StagedDescriptionRole).toString();
            if (!run.pending.contains(text) || ridersIn({text}) != 0) {
                std::cout << "  staged row " << key.toStdString() << " says \"" << text.toStdString() << "\"\n";
            }
            assert(!text.isEmpty() && run.pending.contains(text) && ridersIn({text}) == 0);
            run.stagedText[key] = text;
        }
        assert(staged == 24);
        g_stagedTexts.emplace_back(name, run.stagedText);
    }
    if (betweenStageAndSave) {
        betweenStageAndSave();
        run.offNoteAtSave = controller.analysisOffNote();
    }
    run.summary = waitForSave(session, controller, false);
    // After the save, nothing of it left staged: nothing said.
    assert(controller.analysisOffNote().isEmpty());
    // The sync's own count, whatever the options: the analysis is said
    // beside it, never in it.
    assert(run.summary.value("written").toInt() == 16 && run.summary.value("total").toInt() == 16);
    assert(run.summary.value("unit").toString() == QStringLiteral("changes"));
    assert(controller.proposalEmpty());
    run.after = analysisRows(run.stick.db);
    std::cout << "  notes: \"" << run.summary.value("notes").toString().toStdString() << "\"\n";
    return run;
}

int ridersIn(const QStringList &pending)
{
    return static_cast<int>(std::count_if(pending.begin(), pending.end(), [](const QString &line) {
        return line.startsWith(QStringLiteral("Copy rekordbox's"));
    }));
}

void testAnalysisBoth()
{
    RekordboxExportSyncController controller;
    AnalysisRun run = runSyncWith("t73_analysis_both", std::make_pair(true, true), true, false, controller);
    const auto &stick = run.stick;
    assert(ridersIn(run.pending) == 4 && "N1, N2, N3 and B01, once each");
    const std::int64_t b01 = trackIdOf(stick, "B01");
    const std::vector<std::int64_t> created = {trackIdOf(stick, "N1"), trackIdOf(stick, "N2"), trackIdOf(stick, "N3")};
    for (const std::int64_t id : created) {
        assert(!run.before.count(id) && "made by this save");
    }

    // The created rows: completed, over their files' exact length.
    int completed = 0;
    for (const std::int64_t id : created) {
        const auto &row = run.after.at(id);
        assert(row[IsAnalyzed] == "1" && row[TrackData] != "<null>" && row[Overview] != "<null>"
               && row[BeatData] != "<null>");
        ++completed;
        const auto file = testing::sqlRows(stick.db, "SELECT path FROM Track WHERE id = " + std::to_string(id) + ";");
        const fs::path audio = fs::weakly_canonical(stick.engine / pathFromUtf8(file.at(0).at(0)));
        const auto exact = seabass::infrastructure::audio::readExactSampleCount(pathToUtf8(audio));
        assert(exact && "the head keeps its container's count");
        const auto record = djinterop::engine::v3::track_data_blob::from_blob(
            blobOf(stick.db, "SELECT trackData FROM PerformanceData WHERE trackId = " + std::to_string(id) + ";"));
        std::cout << "  created row " << id << ": " << record.samples << " samples at " << record.sample_rate
                  << " Hz, the file " << exact->samples << " at " << exact->sampleRateHz << "\n";
        assert(record.samples == static_cast<double>(exact->samples));
        assert(record.sample_rate == exact->sampleRateHz);
    }
    // B01, analysed by the player: its grid and waveform differ from
    // rekordbox's, two conflicts left open, so both stay (#136).
    {
        const auto &was = run.before.at(b01);
        const auto &now = run.after.at(b01);
        assert(now[BeatData] == was[BeatData] && "the player's grid stays while asked");
        assert(now[Overview] == was[Overview] && "the player's waveform stays");
        assert(now[TrackData] == was[TrackData] && now[IsAnalyzed] == "1" && "the player's record stays");
    }
    // Every other row as it was (B05, B06, B09 and B10 the sync removes).
    int removed = 0;
    for (const auto &[id, row] : run.before) {
        if (!run.after.count(id)) {
            ++removed;
        } else if (id != b01) {
            assert(run.after.at(id) == row);
        }
    }
    assert(removed == 4);
    int grids = 0;
    int waveforms = 0;
    for (const auto &[id, row] : run.after) {
        const bool fresh = !run.before.count(id);
        grids += (fresh ? row[BeatData] != "<null>" : row[BeatData] != run.before.at(id)[BeatData]) ? 1 : 0;
        waveforms += (fresh ? row[Overview] != "<null>" : row[Overview] != run.before.at(id)[Overview]) ? 1 : 0;
    }
    // The overview files of the created rows only (B01's waveform is the
    // player's and stays), nothing kept (nothing of the player's
    // replaced), and the ledger with the three grids.
    const auto overviews = filesUnder(overviewDirOf(stick));
    std::set<std::int64_t> overviewIds;
    for (const auto &[path, bytes] : overviews) {
        overviewIds.insert(std::stoll(pathToUtf8(pathFromUtf8(path).stem())));
    }
    assert((overviewIds == std::set<std::int64_t>{created[0], created[1], created[2]}));
    const auto kept = filesUnder(keptDirOf(stick));
    assert(kept.empty() && "nothing of the player's replaced");
    std::string ledgerError;
    const auto ledger = seabass::infrastructure::local::readBeatGridLedger(stick.root, &ledgerError);
    assert(ledgerError.empty() && ledger.size() == 3);
    // The summary says what landed, counted from the stick.
    std::cout << "  landed: " << grids << " grid(s), " << waveforms << " waveform(s), " << completed
              << " completed, " << kept.size() << " kept\n";
    assert(grids == 3 && waveforms == 3 && completed == 3);
    assert(run.summary.value("notes").toString()
           == QStringLiteral("From rekordbox, 3 beat grids and 3 waveforms copied, 3 tracks now load without "
                             "analysis. Analysis left alone: one track whose beat grid or waveform on Engine "
                             "differs from rekordbox's, a conflict for you to answer."));
    std::cout << "analysis both: 3 grids, 3 waveforms, 3 rows completed, B01 asked and left, the rest as it was OK\n";

    // Undo: m.db as before the save (but the import counter, as the "save"
    // case has it), no overview file, nothing kept, no ledger.
    LibraryEditSession *session = sessionOf(stick);
    waitForSave(session, controller, true);
    {
        testing::DatabaseDump after = testing::dumpDatabase(stick.db);
        testing::DatabaseDump before = run.dumpBefore;
        before.erase("Information");
        after.erase("Information");
        const auto diffs = testing::differences(before, after);
        testing::printDifferences(diffs);
        assert(diffs.empty());
    }
    assert(filesUnder(overviewDirOf(stick)).empty());
    assert(filesUnder(keptDirOf(stick)).empty());
    assert(!fs::exists(seabass::infrastructure::paths::stickBeatGridLedger(stick.root)));
    std::cout << "analysis undo: m.db, overview files, kept analysis and ledger as before OK\n";
}

void testAnalysisLocked()
{
    RekordboxExportSyncController controller;
    AnalysisRun run = runSyncWith("t73_analysis_locked", std::make_pair(true, true), true, true, controller);
    const std::int64_t b01 = trackIdOf(run.stick, "B01");
    const auto &was = run.before.at(b01);
    const auto &now = run.after.at(b01);
    assert(now[BeatData] == was[BeatData] && now[Locked] == "1" && "a locked grid is never replaced by a sync");
    assert(now[Overview] == was[Overview] && "the waveform the player drew stays too");
    assert(run.summary.value("notes").toString()
           == QStringLiteral("From rekordbox, 3 beat grids and 3 waveforms copied, 3 tracks now load without "
                             "analysis. Analysis left alone: one track whose beat grid or waveform on Engine "
                             "differs from rekordbox's, a conflict for you to answer."));
    std::cout << "analysis locked: B01's grid and waveform left alone, asked OK\n";
}

void testAnalysisGridsOnly()
{
    RekordboxExportSyncController controller;
    AnalysisRun run = runSyncWith("t73_analysis_grids", std::make_pair(true, false), true, false, controller);
    const auto &stick = run.stick;
    assert(ridersIn(run.pending) == 4);
    const std::int64_t b01 = trackIdOf(stick, "B01");
    for (const char *name : {"N1", "N2", "N3"}) {
        const auto &row = run.after.at(trackIdOf(stick, name));
        assert(row[IsAnalyzed] == "0" && row[TrackData] == "<null>" && row[BeatData] == "<null>"
               && "left for the player: a row is completed with both or not at all");
    }
    assert(run.after.at(b01)[BeatData] == run.before.at(b01)[BeatData] && "differs: asked, left");
    assert(run.after.at(b01)[Overview] == run.before.at(b01)[Overview] && "no waveform asked for");
    assert(filesUnder(overviewDirOf(stick)).empty());
    assert(filesUnder(keptDirOf(stick)).empty());
    // And the part switched off, said (#178).
    assert(run.summary.value("notes").toString()
           == QStringLiteral("Analysis left alone: 3 tracks left for the player to analyse, one track whose beat "
                             "grid or waveform on Engine differs from rekordbox's, a conflict for you to answer.\n"
                             "4 tracks were written to Engine without rekordbox's waveform, because copying "
                             "waveforms is off in Preferences, under Cues & Grids."));
    std::cout << "analysis grids only: B01 asked and left, the 3 new rows left for the player OK\n";
}

// The stick after a save, but what differs between two runs of the same
// save whatever they do: the clock in Playlist and Track, the backups'
// own ids and dates, and the log's times.
struct StickState
{
    testing::DatabaseDump dump;
    std::vector<std::vector<std::string>> playlists;
    std::vector<std::vector<std::string>> tracks;
    std::map<std::string, std::string> engineFiles;
    std::map<std::string, std::string> pioneerFiles;
    std::map<std::string, std::string> contents;
    std::set<std::string> seabassFiles;
    std::string baseline;
};

StickState stateOf(const testing::EngineChangeStick &stick)
{
    StickState state;
    state.dump = testing::dumpDatabase(stick.db);
    state.dump.erase("Playlist");
    state.dump.erase("Track");
    state.playlists = rowsButClock(stick.db, "Playlist");
    state.tracks = rowsButClock(stick.db, "Track");
    for (auto [path, bytes] : filesUnder(stick.engine)) {
        if (path.rfind("Database2/m.db", 0) != 0) {
            state.engineFiles[path] = std::move(bytes);
        }
    }
    state.pioneerFiles = filesUnder(stick.pioneer);
    state.contents = filesUnder(stick.root / "Contents");
    for (const auto &[path, bytes] : filesUnder(stick.root / "Seabass")) {
        state.seabassFiles.insert(path);
    }
    // The record as written, but the second it was written in: read, the
    // time cleared, written again elsewhere. Two runs a second apart
    // otherwise differ there and nowhere else.
    {
        std::string error;
        auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
        assert(record && error.empty());
        record->recordedAtUnix = 0;
        const fs::path elsewhere = stick.root.parent_path() / (pathToUtf8(stick.root.filename()) + "-record");
        fs::remove_all(elsewhere);
        fs::create_directories(elsewhere);
        std::string writeError;
        const bool written = seabass::infrastructure::local::writeRekordboxBaseline(elsewhere, *record, [](const std::string &) {}, &writeError);
        assert(written);
        (void)written;
        state.baseline = fileBytes(seabass::infrastructure::paths::stickRekordboxBaseline(elsewhere));
    }
    return state;
}

void testAnalysisOff()
{
    // #178: on by default. Never set, the save is the one both switches
    // stored on make, byte for byte but the clock, and the page says
    // nothing about copying being off.
    StickState defaulted;
    StickState on;
    int defaultedRiders = 0;
    {
        RekordboxExportSyncController controller;
        AnalysisRun run = runSyncWith("t73_analysis_never", std::nullopt, false, false, controller);
        defaultedRiders = ridersIn(run.pending);
        assert(defaultedRiders > 0 && "never set copies");
        assert(run.summary.value("notes").toString().startsWith(QStringLiteral("From rekordbox, ")));
        assert(run.offNote.isEmpty());
        defaulted = stateOf(run.stick);
    }
    {
        RekordboxExportSyncController controller;
        AnalysisRun run = runSyncWith("t73_analysis_on", std::make_pair(true, true), false, false, controller);
        assert(ridersIn(run.pending) == defaultedRiders);
        assert(run.offNote.isEmpty());
        on = stateOf(run.stick);
    }
    {
        const auto diffs = testing::differences(on.dump, defaulted.dump);
        testing::printDifferences(diffs);
        assert(diffs.empty());
        assert(on.playlists == defaulted.playlists && on.tracks == defaulted.tracks);
        assert(on.engineFiles == defaulted.engineFiles && on.pioneerFiles == defaulted.pioneerFiles);
        // The same files under Seabass/ (the ledger among them), but the
        // backups' own names.
        const auto named = [](const std::set<std::string> &files) {
            std::multiset<std::string> out;
            for (const auto &f : files) {
                out.insert(f.rfind("backups/", 0) == 0 ? std::string("backups/<record>") : f);
            }
            return out;
        };
        assert(named(on.seabassFiles) == named(defaulted.seabassFiles));
        assert(on.contents == defaulted.contents && on.baseline == defaulted.baseline);
    }
    std::cout << "analysis default: never set copies as both on does OK\n";

    // Both off, as someone set them: nothing copied, and the page and the
    // summary say so in one sentence each.
    StickState off;
    {
        RekordboxExportSyncController controller;
        AnalysisRun run = runSyncWith("t73_analysis_off", std::make_pair(false, false), false, false, controller);
        assert(ridersIn(run.pending) == 0);
        std::cout << "  page: \"" << run.offNote.toStdString() << "\"\n";
        assert(run.offNote
               == QStringLiteral("4 tracks this sync writes to Engine get no beat grid or waveform from rekordbox, "
                                 "because copying beat grids and waveforms is off in Preferences, under Cues & Grids."));
        assert(run.summary.value("notes").toString()
               == QStringLiteral("4 tracks were written to Engine without rekordbox's beat grid and waveform, "
                                 "because copying beat grids and waveforms is off in Preferences, under Cues & Grids."));
        off = stateOf(run.stick);
    }
    // Staged by hand with both off, then switched on before the save: the
    // staged save still copies nothing, the page no longer says it is off,
    // and nor does the summary. (The page stages again as its save starts:
    // rekordbox_export_sync_controller_test 27.)
    {
        RekordboxExportSyncController controller;
        AnalysisRun run = runSyncWith("t73_analysis_on_after_staging", std::make_pair(false, false), false, false,
                                      controller, true, [] { SyncAnalysisPolicy::set(true, true); });
        assert(ridersIn(run.pending) == 0);
        std::cout << "  page at the save: \"" << run.offNoteAtSave.toStdString() << "\"\n";
        assert(run.offNoteAtSave.isEmpty());
        const QString notes = run.summary.value("notes").toString();
        assert(notes
               == QStringLiteral("4 tracks were written to Engine without rekordbox's beat grid and waveform, "
                                 "because copying beat grids and waveforms was switched on only after this save "
                                 "was staged."));
        assert(!notes.contains(QStringLiteral(" is off")));
        assert(filesUnder(overviewDirOf(run.stick)).empty() && "nothing copied");
    }
    // One part off: the note names that part only.
    {
        RekordboxExportSyncController controller;
        AnalysisRun run = runSyncWith("t73_analysis_nowaves", std::make_pair(true, false), false, false, controller);
        std::cout << "  page: \"" << run.offNote.toStdString() << "\"\n";
        assert(run.offNote
               == QStringLiteral("4 tracks this sync writes to Engine get no waveform from rekordbox, because "
                                 "copying waveforms is off in Preferences, under Cues & Grids."));
        assert(run.summary.value("notes").toString().endsWith(
            QStringLiteral("4 tracks were written to Engine without rekordbox's waveform, because copying "
                           "waveforms is off in Preferences, under Cues & Grids.")));
    }
    // Both switches stored on, Experimental off: the switches have no
    // effect (SyncAnalysisPolicy reads both off), the same save again.
    StickState gated;
    {
        RekordboxExportSyncController controller;
        AnalysisRun run =
            runSyncWith("t73_analysis_gated", std::make_pair(true, true), false, false, controller, false);
        assert(ridersIn(run.pending) == 0 && "no rider while Experimental is off");
        // The switches are not on the page while Experimental is off, so
        // nothing points at them.
        assert(run.summary.value("notes").toString().isEmpty());
        assert(run.offNote.isEmpty());
        gated = stateOf(run.stick);
    }
    for (const StickState *other : {&gated}) {
        const auto diffs = testing::differences(off.dump, other->dump);
        testing::printDifferences(diffs);
        assert(diffs.empty());
        assert(off.playlists == other->playlists && off.tracks == other->tracks);
        assert(off.engineFiles == other->engineFiles && off.pioneerFiles == other->pioneerFiles);
        for (const auto &[path, bytes] : off.contents) {
            if (!other->contents.count(path) || other->contents.at(path) != bytes) {
                std::cout << "  differs: Contents/" << path << "\n";
            }
        }
        if (off.baseline != other->baseline) {
            std::cout << "  differs: the record\n";
        }
        assert(off.contents == other->contents && off.baseline == other->baseline);
    }
    // The same files under Seabass/, but the backups' own names.
    const auto named = [](const std::set<std::string> &files) {
        std::multiset<std::string> out;
        for (const auto &f : files) {
            out.insert(f.rfind("backups/", 0) == 0 ? std::string("backups/<record>") : f);
        }
        return out;
    };
    assert(named(off.seabassFiles) == named(gated.seabassFiles));
    for (const auto &f : off.seabassFiles) {
        assert(f.find("engine-analysis") == std::string::npos && f.find("beat-grids") == std::string::npos);
    }
    for (const auto &[path, bytes] : off.engineFiles) {
        assert(path.rfind("Database2/OverviewData", 0) != 0 && "no overview file written");
    }
    std::cout << "analysis off: both off, and both on with Experimental off, write the same m.db and the same "
                 "stick, and copy nothing OK\n";
}

void testAnalysis()
{
#ifdef SEABASS_HAVE_TAGLIB
    testAnalysisBoth();
    testAnalysisLocked();
    testAnalysisGridsOnly();
    testAnalysisOff();
    SyncAnalysisPolicy::reset();
    // Riders or none, every run put the same text on the same rows.
    assert(g_stagedTexts.size() >= 2);
    for (const auto &[name, texts] : g_stagedTexts) {
        for (const auto &[key, text] : g_stagedTexts.front().second) {
            if (!texts.count(key) || texts.at(key) != text) {
                std::cout << "  " << name << ": row " << key.toStdString() << " says \""
                          << (texts.count(key) ? texts.at(key).toStdString() : std::string("<not staged>"))
                          << "\", " << g_stagedTexts.front().first << " \"" << text.toStdString() << "\"\n";
            }
        }
        assert(texts == g_stagedTexts.front().second);
    }
    std::cout << "analysis staged rows: every row its own change's text, riders or none, in "
              << g_stagedTexts.size() << " runs OK\n";
#else
    std::cerr << "analysis: needs TagLib (a row is completed from its file's own sample count)\n";
    std::exit(1);
#endif
}


// --- #136: an empty side never wins, a difference is a conflict ------------

// B01 marked analysed with nothing stored (Engine DJ 5.1.0 left 30 such
// rows on two sticks): the flag up, every analysis column NULL.
void pretendAnalysedNothingStoredB01(const testing::EngineChangeStick &stick)
{
    const std::string b01 = std::to_string(trackIdOf(stick, "B01"));
    const bool done = testing::sqlExec(stick.db, "UPDATE PerformanceData SET trackData = NULL, overviewWaveFormData = "
                                                 "NULL, beatData = NULL WHERE trackId = " + b01
                                                     + "; UPDATE Track SET isAnalyzed = 1 WHERE id = " + b01 + ";");
    assert(done);
    (void)done;
}

const std::string B01PathKey = "contents/seabass test/t73 base/t73-b01-click-44k-102bpm.flac";

// The conflicts the page lists, by key.
std::set<std::string> conflictKeys(RekordboxExportSyncController &controller)
{
    std::set<std::string> out;
    for (const Row &row : controller.rows()->rows()) {
        if (row.section == Section::Conflicts) {
            out.insert(row.header.key);
        }
    }
    return out;
}

void answer(RekordboxExportSyncController &controller, const std::string &key, bool rekordboxSide)
{
    const auto &rows = controller.rows()->rows();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].section == Section::Conflicts && rows[i].header.key == key) {
            controller.resolveConflict(static_cast<int>(i), rekordboxSide);
            return;
        }
    }
    std::cerr << "no conflict " << key << "\n";
    assert(false && "the conflict to answer is listed");
}

// FlagDown: the player's analysis broken off, its flag down over the
// waveform it drew (seen on a stick a Prime 4 loaded).
enum class B01Shape { Unanalysed, Analysed, Locked, NothingStored, FlagDown };

// One sync with the switches, B01 in `shape`: the conflicts the page
// raised, then the save of every ticked row and `answers` (key to side,
// true for rekordbox's), and the stick before and after it.
struct DiffersRun
{
    testing::EngineChangeStick stick;
    std::set<std::string> conflicts;
    QVariantMap summary;
    std::map<std::int64_t, std::vector<std::string>> before;
    std::map<std::int64_t, std::vector<std::string>> after;
    std::map<std::string, std::string> pioneerBefore;
    std::map<std::string, std::string> pioneerAfter;
};

DiffersRun runDiffers(const std::string &name, bool grids, bool waveforms, B01Shape shape,
                      const std::map<std::string, bool> &answers, RekordboxExportSyncController &controller,
                      const std::function<void(const testing::EngineChangeStick &)> &prepare = {},
                      const std::function<void(const testing::EngineChangeStick &)> &beforeStage = {})
{
    DiffersRun run;
    run.stick = makeStick(name, "m-before-R3.db", "rekordbox-baseline-export40.tsv.gz");
    if (shape == B01Shape::Analysed || shape == B01Shape::Locked) {
        pretendPlayerAnalysedB01(run.stick, shape == B01Shape::Locked);
    } else if (shape == B01Shape::NothingStored) {
        pretendAnalysedNothingStoredB01(run.stick);
    } else if (shape == B01Shape::FlagDown) {
        pretendPlayerAnalysedB01(run.stick, false);
        const bool down = testing::sqlExec(run.stick.db, "UPDATE Track SET isAnalyzed = 0 WHERE id = "
                                                             + std::to_string(trackIdOf(run.stick, "B01")) + ";");
        assert(down);
        (void)down;
    }
    if (prepare) {
        prepare(run.stick);
    }
    run.before = analysisRows(run.stick.db);
    run.pioneerBefore = filesUnder(run.stick.pioneer);
    SyncAnalysisPolicy::reset();
    SyncAnalysisPolicy::set(grids, waveforms);
    SyncAnalysisPolicy::setExperimentalEnabled(true);
    analyze(controller, run.stick);
    run.conflicts = conflictKeys(controller);
    // The sync's own 24 rows are there and ticked, whatever was raised.
    assert(controller.checkedCount() == 24);
    for (const auto &[key, side] : answers) {
        answer(controller, key, side);
    }
    if (beforeStage) {
        beforeStage(run.stick);
    }
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    run.summary = waitForSave(sessionOf(run.stick), controller, false);
    run.after = analysisRows(run.stick.db);
    run.pioneerAfter = filesUnder(run.stick.pioneer);
    std::cout << "  conflicts:";
    for (const auto &key : run.conflicts) {
        std::cout << " " << key;
    }
    std::cout << "\n  notes: \"" << run.summary.value("notes").toString().toStdString() << "\"\n";
    return run;
}

void testAnalysisConflict()
{
    const std::string gridKey = "analysis:grid:" + B01PathKey;
    const std::string waveformKey = "analysis:waveform:" + B01PathKey;

    // Both sides hold a grid and a waveform of B01, and they differ: left
    // open, the save writes neither, and the page asks, a conflict each.
    {
        RekordboxExportSyncController controller;
        DiffersRun run = runDiffers("t73_differs_open", true, true, B01Shape::Analysed, {}, controller);
        const std::int64_t b01 = trackIdOf(run.stick, "B01");
        const auto &was = run.before.at(b01);
        const auto &now = run.after.at(b01);
        assert(now[BeatData] == was[BeatData] && "Engine's grid stays while the conflict is open");
        assert(now[Overview] == was[Overview] && "and Engine's waveform");
        assert(now[TrackData] == was[TrackData] && now[IsAnalyzed] == "1");
        assert(run.pioneerAfter == run.pioneerBefore && "rekordbox's side byte for byte");
        assert(filesUnder(keptDirOf(run.stick)).empty() && "nothing replaced, so nothing kept");
        assert((run.conflicts == std::set<std::string>{gridKey, waveformKey}));
        assert(run.summary.value("written").toInt() == 16);
        std::cout << "differs, open: B01's grid and waveform stay, two conflicts raised OK\n";
    }
    // Grids only, then waveforms only: the one part's conflict.
    {
        RekordboxExportSyncController controller;
        DiffersRun run = runDiffers("t73_differs_grids", true, false, B01Shape::Analysed, {}, controller);
        const std::int64_t b01 = trackIdOf(run.stick, "B01");
        assert(run.after.at(b01) == run.before.at(b01));
        assert((run.conflicts == std::set<std::string>{gridKey}));
        std::cout << "differs, grids only: one grid conflict, B01 as it was OK\n";
    }
    {
        RekordboxExportSyncController controller;
        DiffersRun run = runDiffers("t73_differs_waveforms", false, true, B01Shape::Analysed, {}, controller);
        const std::int64_t b01 = trackIdOf(run.stick, "B01");
        assert(run.after.at(b01) == run.before.at(b01));
        assert((run.conflicts == std::set<std::string>{waveformKey}));
        std::cout << "differs, waveforms only: one waveform conflict, B01 as it was OK\n";
    }
    // A grid locked on the player differs too: asked, never replaced unasked.
    {
        RekordboxExportSyncController controller;
        DiffersRun run = runDiffers("t73_differs_locked", true, true, B01Shape::Locked, {}, controller);
        const std::int64_t b01 = trackIdOf(run.stick, "B01");
        assert(run.after.at(b01) == run.before.at(b01));
        assert((run.conflicts == std::set<std::string>{gridKey, waveformKey}));
        std::cout << "differs, locked: asked, B01 as it was OK\n";
    }
    // Answered: rekordbox's grid, Engine's waveform. The grid is replaced,
    // the player's analysis kept on the stick first; the waveform stays.
    std::string rekordboxGrid;
    std::string answeredDb;
    {
        RekordboxExportSyncController controller;
        DiffersRun run = runDiffers("t73_differs_answered", true, true, B01Shape::Analysed,
                                    {{gridKey, true}, {waveformKey, false}}, controller);
        const std::int64_t b01 = trackIdOf(run.stick, "B01");
        const auto &was = run.before.at(b01);
        const auto &now = run.after.at(b01);
        assert(now[BeatData] != was[BeatData] && "rekordbox's grid, as answered");
        assert(now[Overview] == was[Overview] && "Engine's waveform, as answered");
        assert(now[TrackData] == was[TrackData]);
        assert(filesUnder(keptDirOf(run.stick)).size() == 1 && "the player's analysis kept first");
        assert(run.pioneerAfter == run.pioneerBefore);
        assert(run.summary.value("notes").toString()
               == QStringLiteral("From rekordbox, 4 beat grids and 3 waveforms copied, 3 tracks now load without "
                                 "analysis. Engine's own analysis of one track was kept on the stick first.")
               && "both answered: nothing left to ask");
        rekordboxGrid = now[BeatData];
        answeredDb = run.stick.db;
        std::cout << "differs, answered: rekordbox's grid in, Engine's waveform stays OK\n";
    }
    // The grids agree (B01 given the grid that answer wrote), and no record
    // says Seabass wrote it: no grid conflict, only the waveform's.
    {
        RekordboxExportSyncController controller;
        const auto sameGrid = [&](const testing::EngineChangeStick &stick) {
            const std::string b01 = std::to_string(trackIdOf(stick, "B01"));
            const bool done = testing::sqlExec(stick.db, "ATTACH DATABASE '" + answeredDb
                                                             + "' AS answered; UPDATE PerformanceData SET beatData = "
                                                               "(SELECT beatData FROM answered.PerformanceData WHERE "
                                                               "trackId = " + b01 + ") WHERE trackId = " + b01
                                                             + "; DETACH DATABASE answered;");
            assert(done);
            (void)done;
        };
        DiffersRun run = runDiffers("t73_differs_agree", true, true, B01Shape::Analysed, {}, controller, sameGrid);
        const std::int64_t b01 = trackIdOf(run.stick, "B01");
        assert(run.before.at(b01)[BeatData] == rekordboxGrid);
        assert((run.conflicts == std::set<std::string>{waveformKey}) && "equal grids are no conflict");
        assert(run.after.at(b01) == run.before.at(b01));
        std::cout << "agree: equal grids raise nothing, the waveform is asked OK\n";
    }
    // Both answered rekordbox's: both replaced.
    {
        RekordboxExportSyncController controller;
        DiffersRun run = runDiffers("t73_differs_both", true, true, B01Shape::Analysed,
                                    {{gridKey, true}, {waveformKey, true}}, controller);
        const std::int64_t b01 = trackIdOf(run.stick, "B01");
        assert(run.after.at(b01)[BeatData] == rekordboxGrid);
        assert(run.after.at(b01)[Overview] != run.before.at(b01)[Overview]);
        assert(filesUnder(overviewDirOf(run.stick)).size() == 4 && "B01's file and the three created rows'");
        assert(!run.summary.value("notes").toString().contains(QStringLiteral("conflict")));
        std::cout << "differs, both answered rekordbox's: grid and waveform replaced OK\n";
    }
    // The player's analysis broken off (flag down over its own waveform):
    // the waveform is asked. rekordbox's answer completes the row with
    // rekordbox's analysis, the only way it can take rekordbox's waveform;
    // Engine's leaves it as it is.
    {
        RekordboxExportSyncController controller;
        DiffersRun run = runDiffers("t73_differs_flag_down_rekordbox", true, true, B01Shape::FlagDown,
                                    {{waveformKey, true}}, controller);
        assert((run.conflicts == std::set<std::string>{waveformKey}));
        const std::int64_t b01 = trackIdOf(run.stick, "B01");
        const auto &was = run.before.at(b01);
        const auto &now = run.after.at(b01);
        assert(was[IsAnalyzed] == "0");
        assert(now[IsAnalyzed] == "1" && now[Overview] != was[Overview] && now[BeatData] != was[BeatData]
               && "answered with rekordbox's: completed with rekordbox's analysis");
        assert(run.pioneerAfter == run.pioneerBefore);
        assert(!run.summary.value("notes").toString().contains(QStringLiteral("conflict")));
        // As the answer says: the player's row was kept first, and Restore
        // Engine's Analysis gives it back, its waveform byte for byte.
        assert(filesUnder(keptDirOf(run.stick)).size() == 1 && "the player's row kept before the completion");
        {
            std::optional<seabass::domain::Track> rekordboxB01;
            for (const auto &track : seabass::gui::LibraryCatalogCache::instance().tracksFor(
                     "rekordbox", run.stick.pioneerPath().toStdString())) {
                if (track.filename.rfind("T73-B01-", 0) == 0) {
                    rekordboxB01 = track;
                }
            }
            assert(rekordboxB01);
            const auto item = seabass::application::beatGridCopyItemFor(
                *rekordboxB01, std::to_string(b01),
                seabass::infrastructure::paths::normalStickRootForCatalogPath(run.stick.pioneerPath().toStdString()));
            seabass::infrastructure::local::StickKeptEngineAnalysisStore store(run.stick.root);
            seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer(pathToUtf8(run.stick.engine));
            writer.setKeptAnalysisStore(&store);
            // The completion wrote B01's overview file and rekordbox's tempo.
            const auto hasB01File = [&]() {
                for (const auto &[path, bytes] : filesUnder(overviewDirOf(run.stick))) {
                    if (std::stoll(pathToUtf8(pathFromUtf8(path).stem())) == b01) {
                        return true;
                    }
                }
                return false;
            };
            assert(hasB01File() && "the completion wrote an overview file the row had not");
            const auto restored = writer.restoreEngineAnalysis(std::to_string(b01), item.ledgerKey, {},
                                                               seabass::application::CuesToMeasure::rowsNow());
            assert(restored.outcome == seabass::application::EngineAnalysisRestoreResult::Outcome::Restored);
            // Every column, Track.bpm included, as the player left it, and
            // the overview file the row had not taken away again.
            assert(analysisRows(run.stick.db).at(b01) == was && "the player's row back, its waveform byte for byte");
            assert(!hasB01File() && "the overview file the completion wrote, removed");
        }
        std::cout << "flag down, rekordbox's answer: completed, the player's row kept and restored exactly OK\n";
    }
    {
        RekordboxExportSyncController controller;
        DiffersRun run = runDiffers("t73_differs_flag_down_engine", true, true, B01Shape::FlagDown,
                                    {{waveformKey, false}}, controller);
        assert((run.conflicts == std::set<std::string>{waveformKey}));
        const std::int64_t b01 = trackIdOf(run.stick, "B01");
        assert(run.after.at(b01) == run.before.at(b01) && "Engine's answer: as it was");
        assert(!run.summary.value("notes").toString().contains(QStringLiteral("conflict")));
        std::cout << "flag down, Engine's answer: the row as it was OK\n";
    }
    // Answered with rekordbox's grid while B01's grid was not locked, then
    // locked on the player before the save: the lock is the DJ's newer word.
    // The grid stays, and the note says why.
    {
        RekordboxExportSyncController controller;
        const auto lockNow = [](const testing::EngineChangeStick &stick) {
            const bool done = testing::sqlExec(stick.db, "UPDATE Track SET isBeatGridLocked = 1 WHERE id = "
                                                             + std::to_string(trackIdOf(stick, "B01")) + ";");
            assert(done);
            (void)done;
        };
        DiffersRun run = runDiffers("t73_differs_locked_since", true, true, B01Shape::Analysed,
                                    {{gridKey, true}, {waveformKey, false}}, controller, {}, lockNow);
        const std::int64_t b01 = trackIdOf(run.stick, "B01");
        assert(run.before.at(b01)[Locked] == "0");
        assert(run.after.at(b01)[BeatData] == run.before.at(b01)[BeatData] && "a lock set since the answer holds");
        assert(run.after.at(b01)[Locked] == "1");
        assert(run.summary.value("notes").toString().contains(QStringLiteral("locked or moved on the player")));
        std::cout << "answered, then locked on the player: the grid stays, said so OK\n";
    }
    // A track whose analysis cannot be compared (here the writer throws: B01
    // has no overview, so its waveform would go in, and the library's uuid
    // cannot name an overview file): named on the page, no conflict, and
    // no rider staged for it, so the save neither writes its analysis nor
    // says it differs. Analysed and staged only: every completion of this
    // library would fail the same way.
    {
        RekordboxExportSyncController controller;
        const auto stick = makeStick("t73_differs_uncompared", "m-before-R3.db", "rekordbox-baseline-export40.tsv.gz");
        pretendPlayerAnalysedB01(stick, false);
        const bool broken = testing::sqlExec(stick.db, "UPDATE PerformanceData SET overviewWaveFormData = NULL WHERE "
                                                       "trackId = " + std::to_string(trackIdOf(stick, "B01"))
                                                           + "; UPDATE Information SET uuid = 'not/a/uuid';");
        assert(broken);
        (void)broken;
        SyncAnalysisPolicy::reset();
        SyncAnalysisPolicy::set(true, true);
        SyncAnalysisPolicy::setExperimentalEnabled(true);
        analyze(controller, stick);
        const QString intro = controller.introText();
        std::cout << "  intro: \"" << intro.toStdString() << "\"\n";
        std::optional<seabass::domain::Track> rekordboxB01;
        for (const auto &track : seabass::gui::LibraryCatalogCache::instance().tracksFor(
                 "rekordbox", stick.pioneerPath().toStdString())) {
            if (track.filename.rfind("T73-B01-", 0) == 0) {
                rekordboxB01 = track;
            }
        }
        assert(rekordboxB01);
        const QString title = QString::fromStdString(rekordboxB01->title.empty() ? rekordboxB01->filename
                                                                                  : rekordboxB01->title);
        assert(intro.contains(QStringLiteral("The beat grid and waveform of \"%1\" could not be compared with "
                                             "rekordbox's, so this sync leaves them as they are.")
                                  .arg(title))
               && "named on the page");
        assert(conflictKeys(controller).empty() && "nothing compared, nothing asked");
        seabass::testing::stageLeavingOut(controller);
        assert(controller.errorMessage().isEmpty());
        const QStringList pending = sessionOf(stick)->pendingDescriptions();
        for (const QString &line : pending) {
            assert(!(line.startsWith(QStringLiteral("Copy rekordbox's")) && line.contains(title))
                   && "no rider for a track not compared");
        }
        assert(ridersIn(pending) == 3 && "the created rows' riders only");
        controller.unstageAll();
        std::cout << "not compared: named on the page, no conflict, no rider OK\n";
    }
    // B01's ledger key, as the save keys the kept store and the ledger.
    const auto b01LedgerKey = [](const testing::EngineChangeStick &stick) {
        std::optional<seabass::domain::Track> rekordboxB01;
        for (const auto &track : seabass::gui::LibraryCatalogCache::instance().tracksFor(
                 "rekordbox", stick.pioneerPath().toStdString())) {
            if (track.filename.rfind("T73-B01-", 0) == 0) {
                rekordboxB01 = track;
            }
        }
        assert(rekordboxB01);
        return seabass::application::beatGridCopyItemFor(
                   *rekordboxB01, std::to_string(trackIdOf(stick, "B01")),
                   seabass::infrastructure::paths::normalStickRootForCatalogPath(stick.pioneerPath().toStdString()))
            .ledgerKey;
    };
    // The flag down over the player's waveform, and what was kept of B01
    // before unreadable: rekordbox's answer could not be carried out, so it
    // is not asked. The page names the track, and the save leaves it alone
    // and says no conflict.
    {
        RekordboxExportSyncController controller;
        const auto damageKept = [&](const testing::EngineChangeStick &stick) {
            const fs::path kept =
                seabass::infrastructure::local::keptEngineAnalysisFile(stick.root, b01LedgerKey(stick));
            fs::create_directories(kept.parent_path());
            std::ofstream(kept, std::ios::binary) << "seabass-engine-analysis\t3\ndamaged";
        };
        QString intro;
        DiffersRun run = runDiffers("t73_differs_unkeepable", true, true, B01Shape::FlagDown, {}, controller, damageKept,
                                    [&](const testing::EngineChangeStick &) { intro = controller.introText(); });
        const std::int64_t b01 = trackIdOf(run.stick, "B01");
        std::cout << "  intro: \"" << intro.toStdString() << "\"\n";
        assert(run.conflicts.empty() && "an answer that cannot be carried out is not asked");
        assert(intro.contains(QStringLiteral("cannot be kept on the stick first")) && "named on the page");
        assert(run.after.at(b01) == run.before.at(b01));
        assert(!run.summary.value("notes").toString().contains(QStringLiteral("conflict")));
        std::cout << "flag down, kept entry damaged: not asked, named, left alone OK\n";
    }
    // A grid Seabass wrote (the ledger's), locked on the player; rekordbox's
    // differs. Asked, answered with Engine's side; unlocked on the player
    // since: no difference by the writer's rule any more (the ledger's grid
    // is replaced), so without the answer the save would write over it.
    // Asked again instead, and left open, the save leaves it alone.
    {
        RekordboxExportSyncController controller;
        const auto stick = makeStick("t73_differs_ledger_unlocked", "m-before-R3.db", "rekordbox-baseline-export40.tsv.gz");
        pretendPlayerAnalysedB01(stick, false);
        const std::int64_t b01 = trackIdOf(stick, "B01");
        {
            seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer(pathToUtf8(stick.engine));
            std::vector<seabass::domain::Beat> beats;
            for (int i = 0; i * 428.5 < 60000.0; ++i) {
                beats.push_back({7.0 + i * 428.5, i % 4 + 1});
            }
            seabass::application::BeatGridWriteOptions write;
            write.overwriteEngineEdits = true;
            const auto written = writer.writeBeatGrid(std::to_string(b01), beats, write);
            assert(written.outcome == seabass::application::BeatGridWriteResult::Outcome::Written);
            std::string error;
            const bool ledgered = seabass::infrastructure::local::writeBeatGridLedger(
                stick.root, {{b01LedgerKey(stick), written.gridFingerprint}}, &error);
            assert(ledgered && error.empty());
            (void)ledgered;
        }
        const bool locked = testing::sqlExec(stick.db, "UPDATE Track SET isBeatGridLocked = 1 WHERE id = "
                                                           + std::to_string(b01) + ";");
        assert(locked);
        (void)locked;
        seabass::gui::LibraryCatalogCache::instance().invalidate("engine", stick.enginePath().toStdString());
        const fs::path dbBefore = pathFromUtf8(stick.db + ".before-save");
        fs::copy_file(pathFromUtf8(stick.db), dbBefore);
        const std::string record40 = fileBytes(recordOf(stick));
        SyncAnalysisPolicy::reset();
        SyncAnalysisPolicy::set(true, false);
        SyncAnalysisPolicy::setExperimentalEnabled(true);
        analyze(controller, stick);
        assert((conflictKeys(controller) == std::set<std::string>{gridKey}) && "the ledger's grid, locked: asked");
        answer(controller, gridKey, false);
        seabass::testing::stageLeavingOut(controller);
        waitForSave(sessionOf(stick), controller, false);
        std::map<std::string, std::string> answers;
        {
            std::string error;
            const auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
            assert(record && record->declined.count(gridKey));
            answers[gridKey] = record->declined.at(gridKey);
        }
        const auto backToBefore = [&](bool unlock) {
            fs::copy_file(dbBefore, pathFromUtf8(stick.db), fs::copy_options::overwrite_existing);
            for (const char *suffix : {"-wal", "-shm", "-journal"}) {
                fs::remove(pathFromUtf8(stick.db + suffix));
            }
            waitUntilIdle(controller);
            {
                std::ofstream(recordOf(stick), std::ios::binary | std::ios::trunc) << record40;
            }
            std::string error;
            auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
            assert(record && error.empty());
            record->declined[gridKey] = answers.at(gridKey);
            const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
                stick.root, *record, [](const std::string &) {}, &error);
            assert(written);
            (void)written;
            if (unlock) {
                const bool done = testing::sqlExec(stick.db, "UPDATE Track SET isBeatGridLocked = 0 WHERE id = "
                                                                 + std::to_string(b01) + ";");
                assert(done);
                (void)done;
            }
            seabass::gui::LibraryCatalogCache::instance().invalidate("engine", stick.enginePath().toStdString());
        };
        backToBefore(false);
        analyze(controller, stick);
        assert(conflictKeys(controller).empty() && "still locked, nothing changed: not asked");
        backToBefore(true);
        const auto gridBefore = analysisRows(stick.db).at(b01)[BeatData];
        analyze(controller, stick);
        assert((conflictKeys(controller) == std::set<std::string>{gridKey}) && "unlocked since: asked again");
        seabass::testing::stageLeavingOut(controller);
        const QVariantMap open = waitForSave(sessionOf(stick), controller, false);
        assert(analysisRows(stick.db).at(b01)[BeatData] == gridBefore && "left open: the ledger's grid stays");
        (void)open;
        std::cout << "ledger's grid, answered while locked, unlocked since: asked again, not written OK\n";
    }
    // Answered with Engine's side: recorded, both sides' state with it, and
    // not asked again while neither changes, also across a save that does
    // not ask (the answers stay in the record). Engine's grid changed
    // since: the grid is asked again, the waveform still not.
    {
        RekordboxExportSyncController controller;
        const auto stick = makeStick("t73_differs_remembered", "m-before-R3.db", "rekordbox-baseline-export40.tsv.gz");
        pretendPlayerAnalysedB01(stick, true);  // locked: see the unlock below
        const fs::path dbBefore = pathFromUtf8(stick.db + ".before-save");
        fs::copy_file(pathFromUtf8(stick.db), dbBefore);
        const std::string record40 = fileBytes(recordOf(stick));
        SyncAnalysisPolicy::reset();
        SyncAnalysisPolicy::set(true, true);
        SyncAnalysisPolicy::setExperimentalEnabled(true);
        const auto answersIn = [&]() {
            std::string error;
            const auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
            assert(record && error.empty());
            std::map<std::string, std::string> out;
            for (const auto &[key, state] : record->declined) {
                if (key.rfind("analysis:", 0) == 0) {
                    out[key] = state;
                }
            }
            return out;
        };
        // The stick as before the save (Engine and the record at 40), but
        // for the answers, which the record keeps.
        const auto backToBefore = [&](const std::map<std::string, std::string> &answers) {
            fs::copy_file(dbBefore, pathFromUtf8(stick.db), fs::copy_options::overwrite_existing);
            for (const char *suffix : {"-wal", "-shm", "-journal"}) {
                fs::remove(pathFromUtf8(stick.db + suffix));
            }
            waitUntilIdle(controller);
            {
                std::ofstream(recordOf(stick), std::ios::binary | std::ios::trunc) << record40;
            }
            std::string error;
            auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
            assert(record && error.empty());
            for (const auto &[key, state] : answers) {
                record->declined[key] = state;
            }
            const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
                stick.root, *record, [](const std::string &) {}, &error);
            assert(written && error.empty());
            (void)written;
            seabass::gui::LibraryCatalogCache::instance().invalidate("engine", stick.enginePath().toStdString());
        };

        analyze(controller, stick);
        assert((conflictKeys(controller) == std::set<std::string>{gridKey, waveformKey}));
        answer(controller, gridKey, false);
        answer(controller, waveformKey, false);
        seabass::testing::stageLeavingOut(controller);
        assert(controller.errorMessage().isEmpty());
        waitForSave(sessionOf(stick), controller, false);
        const auto answers = answersIn();
        assert(answers.size() == 2 && answers.count(gridKey) && answers.count(waveformKey) && "both answers recorded");
        const auto b01 = trackIdOf(stick, "B01");
        assert(analysisRows(stick.db).at(b01) == analysisRows(pathToUtf8(dbBefore)).at(b01));

        // Neither side changed: nothing asked, and the save keeps them.
        backToBefore(answers);
        analyze(controller, stick);
        assert(conflictKeys(controller).empty() && "answered, and nothing changed since");
        assert(controller.checkedCount() == 24);
        seabass::testing::stageLeavingOut(controller);
        const QVariantMap kept = waitForSave(sessionOf(stick), controller, false);
        std::cout << "  remembered, notes: \"" << kept.value("notes").toString().toStdString() << "\"\n";
        assert(!kept.value("notes").toString().contains(QStringLiteral("conflict"))
               && "an answer remembered is not asked in the note either");
        assert(answersIn() == answers && "a save that did not ask keeps the answers");
        assert(analysisRows(stick.db).at(b01) == analysisRows(pathToUtf8(dbBefore)).at(b01));

        // B01's grid changed on the player since: asked again, the grid only.
        backToBefore(answers);
        // Another grid of the player's: B11's (the fixture's other analysed
        // row), unlike both the one answered and rekordbox's.
        const bool moved = testing::sqlExec(stick.db, "UPDATE PerformanceData SET beatData = (SELECT beatData FROM "
                                                      "PerformanceData WHERE trackId = "
                                                          + std::to_string(trackIdOf(stick, "B11")) + ") WHERE trackId = "
                                                          + std::to_string(b01) + ";");
        assert(moved);
        (void)moved;
        analyze(controller, stick);
        std::cout << "  remembered, Engine changed: conflicts";
        for (const auto &key : conflictKeys(controller)) {
            std::cout << " " << key;
        }
        std::cout << "\n";
        assert((conflictKeys(controller) == std::set<std::string>{gridKey}) && "Engine's grid changed: asked again");

        // Answered while B01's grid was locked; unlocked on the player since,
        // the same grid: the lock was part of the answer, so asked again.
        backToBefore(answers);
        const bool unlocked = testing::sqlExec(stick.db, "UPDATE Track SET isBeatGridLocked = 0 WHERE id = "
                                                             + std::to_string(b01) + ";");
        assert(unlocked);
        (void)unlocked;
        analyze(controller, stick);
        assert((conflictKeys(controller) == std::set<std::string>{gridKey}) && "unlocked since: asked again");
        std::cout << "remembered: Engine's side answered once, asked again after Engine's grid changed or was "
                     "unlocked OK\n";
    }
    // Engine's side empty: a row marked analysed with nothing stored is no
    // grid and no waveform. Never a conflict, rekordbox's side untouched,
    // and nothing taken from B01 either.
    {
        RekordboxExportSyncController controller;
        DiffersRun run = runDiffers("t73_differs_nothing_stored", true, true, B01Shape::NothingStored, {}, controller);
        const std::int64_t b01 = trackIdOf(run.stick, "B01");
        assert(run.conflicts.empty() && "an empty side is no side of a conflict");
        assert(run.pioneerAfter == run.pioneerBefore && "rekordbox's grid and waveform byte for byte");
        const auto &now = run.after.at(b01);
        assert(now[IsAnalyzed] == "1");
        // Left as it is, or completed from rekordbox; never anything else.
        assert(now == run.before.at(b01) || (now[BeatData] != "<null>" && now[Overview] != "<null>"));
        std::cout << "Engine empty: no conflict, rekordbox's side byte for byte OK\n";
    }
    // Engine's side empty, never analysed: rekordbox's analysis goes over
    // (the created rows, and B01 as the save finds it), never a conflict.
    {
        RekordboxExportSyncController controller;
        DiffersRun run = runDiffers("t73_differs_unanalysed", true, true, B01Shape::Unanalysed, {}, controller);
        assert(run.conflicts.empty());
        assert(run.pioneerAfter == run.pioneerBefore);
        for (const char *name : {"N1", "N2", "N3"}) {
            const auto &row = run.after.at(trackIdOf(run.stick, name));
            assert(row[IsAnalyzed] == "1" && row[BeatData] != "<null>" && row[Overview] != "<null>");
        }
        std::cout << "Engine never analysed: rekordbox's analysis goes over, no conflict OK\n";
    }
    SyncAnalysisPolicy::reset();
}

// --- Sync Cue Points with rekordbox's analysis ------------------------------

using seabass::gui::SyncController;

std::int64_t trackIdOfDb(const std::string &db, const std::string &name)
{
    return testing::sqlScalar(db, "SELECT id FROM Track WHERE filename LIKE 'T73-" + name + "-%';");
}

void waitUntilIdle(SyncController &controller)
{
    assert(seabass::tests::waitUntil([&] { return !controller.busy(); }));
}

void analyze(SyncController &controller, const testing::EngineChangeStick &stick)
{
    controller.analyze(stick.pioneerPath(), stick.enginePath());
    waitUntilIdle(controller);
    if (!controller.errorMessage().isEmpty()) {
        std::cerr << "sync analysis: " << controller.errorMessage().toStdString() << "\n";
    }
    assert(controller.errorMessage().isEmpty());
}

// A plan's row as the page reads it: `role` of the row whose planIndex is
// `planIndex`, invalid when the search hides it.
QVariant rowRole(SyncController &controller, int planIndex, int role)
{
    auto *model = controller.plansModel();
    for (int r = 0; r < model->rowCount(); ++r) {
        const QModelIndex index = model->index(r);
        if (model->data(index, seabass::gui::SyncPlanListModel::PlanIndexRole).toInt() == planIndex) {
            return model->data(index, role);
        }
    }
    return {};
}

QString analysisTextOf(SyncController &controller, int planIndex)
{
    return rowRole(controller, planIndex, seabass::gui::SyncPlanListModel::AnalysisRole).toString();
}

void printPlans(SyncController &controller)
{
    const auto &plans = controller.plansModel()->plans();
    for (std::size_t i = 0; i < plans.size(); ++i) {
        const auto &plan = plans[i];
        const bool toB = plan.direction == d::SyncPlan::Direction::ToB;
        const auto &src = toB ? plan.match.trackA : plan.match.trackB;
        const auto &tgt = toB ? plan.match.trackB : plan.match.trackA;
        const int index = static_cast<int>(i);
        std::cout << "  " << (controller.plansModel()->isAnalysisOnly(index) ? "analysis only" : "plan") << ": "
                  << src.format << " " << src.filename << " -> " << tgt.format << " id=" << tgt.sourceId << " ("
                  << plan.cuesToApply.size() << " cues) \""
                  << analysisTextOf(controller, index).toStdString() << "\"\n";
    }
}

int cueRowCount(SyncController &controller)
{
    return controller.planCount() - controller.analysisOnlyCount();
}

// Engine's cues of `names` taken away (N3's cue list, which holds none of
// theirs), so Sync Cue Points proposes rekordbox's onto Engine; and
// `toRekordbox` given B02's on Engine, so that row goes the other way.
void makeCueRows(const testing::EngineChangeStick &stick, const std::vector<std::string> &names,
                 const std::string &toRekordbox)
{
    const std::string n3 = std::to_string(trackIdOf(stick, "N3"));
    for (const auto &name : names) {
        const std::string id = std::to_string(trackIdOf(stick, name));
        const bool done = testing::sqlExec(
            stick.db, "UPDATE PerformanceData SET quickCues = (SELECT quickCues FROM PerformanceData WHERE trackId = "
                          + n3 + "), loops = (SELECT loops FROM PerformanceData WHERE trackId = " + n3
                          + ") WHERE trackId = " + id + ";");
        assert(done);
        (void)done;
    }
    if (!toRekordbox.empty()) {
        const std::string b02 = std::to_string(trackIdOf(stick, "B02"));
        const std::string id = std::to_string(trackIdOf(stick, toRekordbox));
        const bool done = testing::sqlExec(
            stick.db, "UPDATE PerformanceData SET quickCues = (SELECT quickCues FROM PerformanceData WHERE trackId = "
                          + b02 + ") WHERE trackId = " + id + ";");
        assert(done);
        (void)done;
    }
}

QVariantMap waitForSyncSave(LibraryEditSession *session, SyncController &controller, bool undo)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    if (undo) {
        controller.undoLastOperation();
    } else {
        session->save();
    }
    assert(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }) && "the save finished");
    waitUntilIdle(controller);
    const QVariantMap summary = finished.takeFirst().at(0).toMap();
    std::cout << "  " << (undo ? "undo" : "save") << ": " << summary.value("written").toInt() << " of "
              << summary.value("total").toInt() << " " << summary.value("unit").toString().toStdString()
              << "; error \"" << summary.value("error").toString().toStdString() << "\", notes \""
              << summary.value("notes").toString().toStdString() << "\"\n";
    assert(summary.value("error").toString().isEmpty());
    assert(summary.value("warning").toString().isEmpty());
    return summary;
}

int planIndexOf(SyncController &controller, const std::string &name)
{
    const auto &plans = controller.plansModel()->plans();
    for (std::size_t i = 0; i < plans.size(); ++i) {
        const auto &m = plans[i].match;
        if (m.trackA.filename.rfind("T73-" + name + "-", 0) == 0 || m.trackB.filename.rfind("T73-" + name + "-", 0) == 0) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

std::string quickCuesOf(const testing::EngineChangeStick &stick, const std::string &name)
{
    return testing::sqlRows(stick.db, "SELECT hex(quickCues) || '/' || hex(loops) FROM PerformanceData WHERE trackId = "
                                          + std::to_string(trackIdOf(stick, name)) + ";")
        .at(0)
        .at(0);
}

// One Sync Cue Points run: B04 and B11 (analysed by the player) and B03
// (not) lose their cues on Engine, so their rekordbox cues go to Engine;
// N3 gains cues on Engine, so its row goes to rekordbox. B11's grid is
// locked on the player. `experimental`: the gate, the switches as
// `options` (none: never set). The rows of tracks that need only
// rekordbox's analysis are unticked (the rider cases here are about the
// cue rows; testCueSyncAnalysisOnly is about those), and so are the cue
// rows named in `untick`; those in `unstage` are unstaged after staging.
struct CueSyncRun
{
    testing::EngineChangeStick stick;
    std::map<std::int64_t, std::vector<std::string>> before;
    testing::DatabaseDump dumpBefore;
    std::map<std::string, std::string> cuesBefore;
    QStringList pending;
    QVariantMap summary;
    std::map<std::int64_t, std::vector<std::string>> after;
    // What each cue row said of rekordbox's analysis (AnalysisRole), read
    // before the save takes the rows away.
    std::map<std::string, QString> rowAnalysis;
};

const std::vector<std::string> CueRowsToEngine = {"B03", "B04", "B11"};

// `prepare` runs on the stick before anything is read, `beforeSave` between
// staging and the save.
CueSyncRun runCueSync(const std::string &name, std::optional<std::pair<bool, bool>> options, bool experimental,
                      SyncController &controller, const std::vector<std::string> &unstage = {},
                      const std::vector<std::string> &untick = {},
                      const std::function<void(const testing::EngineChangeStick &)> &prepare = {},
                      const std::function<void()> &beforeSave = {})
{
    CueSyncRun run;
    run.stick = makeStick(name, "m-after-R3c-save1.db", "rekordbox-baseline-export128.tsv.gz");
    makeCueRows(run.stick, CueRowsToEngine, "N3");
    if (prepare) {
        prepare(run.stick);
    }
    const bool locked = testing::sqlExec(run.stick.db, "UPDATE Track SET isBeatGridLocked = 1 WHERE id = "
                                                           + std::to_string(trackIdOf(run.stick, "B11")) + ";");
    assert(locked);
    (void)locked;
    run.before = analysisRows(run.stick.db);
    run.dumpBefore = testing::dumpDatabase(run.stick.db);
    for (const char *track : {"B03", "B04", "B11", "N3", "B01"}) {
        run.cuesBefore[track] = quickCuesOf(run.stick, track);
    }
    SyncAnalysisPolicy::reset();
    if (options) {
        SyncAnalysisPolicy::set(options->first, options->second);
    }
    SyncAnalysisPolicy::setExperimentalEnabled(experimental);
    analyze(controller, run.stick);
    printPlans(controller);
    // B03, B04 and B11 to Engine, N3 to rekordbox, no other cue row.
    assert(cueRowCount(controller) == 4 && controller.conflictCount() == 0);
    for (const auto &track : CueRowsToEngine) {
        const int i = planIndexOf(controller, track);
        assert(i >= 0);
        const auto &plan = controller.plansModel()->plans()[static_cast<std::size_t>(i)];
        assert(plan.direction == d::SyncPlan::Direction::ToB && plan.match.trackB.format == "engine");
    }
    {
        const auto &plan = controller.plansModel()->plans()[static_cast<std::size_t>(planIndexOf(controller, "N3"))];
        const auto &target = plan.direction == d::SyncPlan::Direction::ToB ? plan.match.trackB : plan.match.trackA;
        assert(target.format == "rekordbox" && "N3 goes the other way");
    }
    // One row per track: a row whose cues go to Engine carries its
    // analysis as a rider and is never offered for its analysis alone as
    // well, and N3, whose cues go the other way, is its cue row only.
    for (const auto &track : {"B03", "B04", "B11", "N3"}) {
        const std::string id = std::to_string(trackIdOf(run.stick, track));
        int rows = 0;
        for (const auto &plan : controller.plansModel()->plans()) {
            // trackIdOf is Engine's id: compared with Engine copies only.
            for (const auto *track : {&plan.match.trackA, &plan.match.trackB}) {
                rows += track->format == "engine" && track->sourceId == id ? 1 : 0;
            }
        }
        assert(rows == 1 && "never both a rider and a change of its own");
    }
    for (const char *track : {"B03", "B04", "B11", "N3"}) {
        run.rowAnalysis[track] = analysisTextOf(controller, planIndexOf(controller, track));
    }
    assert(run.rowAnalysis.at("N3").isEmpty() && "N3's cues go to rekordbox");
    assert(controller.selectedCount() == 0 && controller.stagedCount() == 0 && "nothing is ticked by opening the page");
    controller.setAllIncluded(true);
    assert(controller.errorMessage().isEmpty());
    assert(controller.selectedCount() == controller.planCount() && controller.stagedCount() == controller.planCount());
    for (int i = 0; i < controller.planCount(); ++i) {
        if (controller.plansModel()->isAnalysisOnly(i)) {
            controller.setIncluded(i, false);
        }
    }
    for (const auto &track : untick) {
        controller.setIncluded(planIndexOf(controller, track), false);
    }
    assert(controller.selectedCount() == static_cast<int>(4 - untick.size()));
    assert(controller.stagedCount() == static_cast<int>(4 - untick.size()) && "an unticked row is not staged");
    for (const auto &track : unstage) {
        controller.unstage(planIndexOf(controller, track));
    }
    LibraryEditSession *session = sessionOf(run.stick);
    run.pending = session->pendingDescriptions();
    // One staged change per row, rider or not.
    const int rows = static_cast<int>(4 - unstage.size() - untick.size());
    assert(run.pending.size() == rows);
    assert(ridersIn(run.pending) == 0 && "the analysis rides inside the row's own change");
    if (beforeSave) {
        beforeSave();
    }
    run.summary = waitForSyncSave(session, controller, false);
    // The rows' own count, whatever the switches.
    assert(run.summary.value("written").toInt() == rows);
    assert(run.summary.value("verb").toString() == QStringLiteral("synchronised"));
    assert(run.summary.value("unit").toString() == QStringLiteral("tracks"));
    run.after = analysisRows(run.stick.db);
    return run;
}

void assertCuesLanded(const CueSyncRun &run, const std::vector<std::string> &tracks)
{
    for (const auto &track : tracks) {
        assert(quickCuesOf(run.stick, track) != run.cuesBefore.at(track) && "rekordbox's cues are on Engine");
    }
}

void testCueSyncBoth()
{
    SyncController controller;
    CueSyncRun run = runCueSync("t73_cuesync_both", std::make_pair(true, true), true, controller);
    const auto &stick = run.stick;
    // Each cue row says what its Engine copy gets, as the save then writes
    // it: B11's locked grid is not among it, and neither is a waveform the
    // player drew (B04's and B11's).
    assert(run.rowAnalysis.at("B04") == QStringLiteral("Beat grid from rekordbox"));
    assert(run.rowAnalysis.at("B11").isEmpty() && "a locked grid and the player's waveform: nothing to say");
    assert(run.rowAnalysis.at("B03")
           == QStringLiteral("Beat grid and waveform from rekordbox, then loads without analysis on the player"));
    assertCuesLanded(run, CueRowsToEngine);
    const std::int64_t b03 = trackIdOf(stick, "B03");
    const std::int64_t b04 = trackIdOf(stick, "B04");
    const std::int64_t b11 = trackIdOf(stick, "B11");
    const std::int64_t n3 = trackIdOf(stick, "N3");
    // B04, analysed by the player: rekordbox's grid; the waveform the
    // player drew and its own record stay.
    assert(run.after.at(b04)[BeatData] != run.before.at(b04)[BeatData]);
    assert(run.after.at(b04)[Overview] == run.before.at(b04)[Overview]);
    assert(run.after.at(b04)[TrackData] == run.before.at(b04)[TrackData]);
    // B11, its grid locked: the grid left alone, and the player's waveform.
    assert(run.after.at(b11) == run.before.at(b11) && "a locked grid and the player's waveform are never replaced");
    // B03, not analysed: completed over its file's own length.
    {
        const auto &row = run.after.at(b03);
        assert(row[IsAnalyzed] == "1" && row[TrackData] != "<null>" && row[BeatData] != "<null>");
        const auto file = testing::sqlRows(stick.db, "SELECT path FROM Track WHERE id = " + std::to_string(b03) + ";");
        const fs::path audio = fs::weakly_canonical(stick.engine / pathFromUtf8(file.at(0).at(0)));
        const auto exact = seabass::infrastructure::audio::readExactSampleCount(pathToUtf8(audio));
        const auto record = djinterop::engine::v3::track_data_blob::from_blob(
            blobOf(stick.db, "SELECT trackData FROM PerformanceData WHERE trackId = " + std::to_string(b03) + ";"));
        assert(exact && record.samples == static_cast<std::int64_t>(exact->samples));
    }
    // Every other row as it was, N3 (its cues went to rekordbox) included.
    for (const auto &[id, row] : run.before) {
        if (id != b03 && id != b04 && id != b11) {
            assert(run.after.at(id) == row);
        }
    }
    assert(quickCuesOf(stick, "N3") == run.cuesBefore.at("N3") && "N3's Engine row is not written");
    (void)n3;
    std::set<std::int64_t> overviewIds;
    for (const auto &[path, bytes] : filesUnder(overviewDirOf(stick))) {
        overviewIds.insert(std::stoll(pathToUtf8(pathFromUtf8(path).stem())));
    }
    assert((overviewIds == std::set<std::int64_t>{b03}));
    assert(filesUnder(keptDirOf(stick)).size() == 1 && "B04's own analysis kept");
    std::string ledgerError;
    const auto ledger = seabass::infrastructure::local::readBeatGridLedger(stick.root, &ledgerError);
    assert(ledgerError.empty() && ledger.size() == 2 && "the grids written: B03's and B04's");
    // B11's row said no analysis, so it carried none: nothing of it was
    // asked for, so it is not "left alone" in the note either.
    assert(run.summary.value("notes").toString()
           == QStringLiteral("From rekordbox, 2 beat grids and one waveform copied, one track now loads without "
                             "analysis. Engine's own analysis of one track was kept on the stick first."));
    std::cout << "cue sync both: B03 completed, B04 replaced and kept, B11's locked grid left alone, N3 untouched OK\n";

    // Undo: m.db, overview files, kept analyses and ledger as before.
    waitForSyncSave(sessionOf(stick), controller, true);
    {
        testing::DatabaseDump after = testing::dumpDatabase(stick.db);
        testing::DatabaseDump before = run.dumpBefore;
        before.erase("Information");
        after.erase("Information");
        const auto diffs = testing::differences(before, after);
        testing::printDifferences(diffs);
        assert(diffs.empty());
    }
    assert(filesUnder(overviewDirOf(stick)).empty());
    assert(filesUnder(keptDirOf(stick)).empty());
    assert(!fs::exists(seabass::infrastructure::paths::stickBeatGridLedger(stick.root)));
    std::cout << "cue sync undo: m.db, overview files, kept analyses and ledger as before OK\n";
}

// A row unstaged takes its analysis with it: B04 as it was, cues and all.
void testCueSyncUnstage()
{
    SyncController controller;
    CueSyncRun run = runCueSync("t73_cuesync_unstage", std::make_pair(true, true), true, controller, {"B04"});
    const std::int64_t b04 = trackIdOf(run.stick, "B04");
    assert(run.after.at(b04) == run.before.at(b04) && "no analysis without its row");
    assert(quickCuesOf(run.stick, "B04") == run.cuesBefore.at("B04"));
    assertCuesLanded(run, {"B03", "B11"});
    std::set<std::int64_t> overviewIds;
    for (const auto &[path, bytes] : filesUnder(overviewDirOf(run.stick))) {
        overviewIds.insert(std::stoll(pathToUtf8(pathFromUtf8(path).stem())));
    }
    // B03's only: B11's waveform is the player's, and stays.
    assert(!overviewIds.count(b04) && overviewIds.size() == 1);
    assert(filesUnder(keptDirOf(run.stick)).empty() && "nothing of B11's replaced, so nothing kept");
    std::cout << "cue sync unstage: B04's analysis left with its row OK\n";
}

// A row unticked means "do not touch this track": B04 gets neither its
// cues nor rekordbox's analysis, and is not offered for its analysis
// alone either (one row per track). Its row is still listed afterwards.
void testCueSyncUntick()
{
    SyncController controller;
    CueSyncRun run = runCueSync("t73_cuesync_untick", std::make_pair(true, true), true, controller, {}, {"B04"});
    const std::int64_t b04 = trackIdOf(run.stick, "B04");
    assert(run.rowAnalysis.at("B04") == QStringLiteral("Beat grid from rekordbox"));
    assert(run.after.at(b04) == run.before.at(b04) && "neither cues nor analysis for an unticked row");
    assert(quickCuesOf(run.stick, "B04") == run.cuesBefore.at("B04"));
    assertCuesLanded(run, {"B03", "B11"});
    for (const auto &[path, bytes] : filesUnder(overviewDirOf(run.stick))) {
        assert(std::stoll(pathToUtf8(pathFromUtf8(path).stem())) != b04);
    }
    const int row = planIndexOf(controller, "B04");
    assert(row >= 0 && !controller.plansModel()->isAnalysisOnly(row) && !controller.plansModel()->isStaged(row));
    std::cout << "cue sync untick: B04 left whole, still listed OK\n";
}

// Grids only: B04's grid, B03 left for the player.
void testCueSyncGridsOnly()
{
    SyncController controller;
    CueSyncRun run = runCueSync("t73_cuesync_grids", std::make_pair(true, false), true, controller);
    assert(run.rowAnalysis.at("B04") == QStringLiteral("Beat grid from rekordbox"));
    assert(run.rowAnalysis.at("B11").isEmpty() && "a locked grid: nothing to say");
    assert(run.rowAnalysis.at("B03").isEmpty() && "a row is completed with both or not at all");
    const std::int64_t b03 = trackIdOf(run.stick, "B03");
    assert(run.after.at(b03) == run.before.at(b03) && "a row is completed with both or not at all");
    assert(run.summary.value("notes").toString()
           == QStringLiteral("From rekordbox, one beat grid copied. Engine's own analysis of one track was kept on the "
                             "stick first."));
    // B11 and B03, whose rows said no analysis, carried none: nothing of
    // theirs was asked for, so nothing is said "left alone".
    std::cout << "cue sync grids only: B04's grid, B03 left for the player, B11 locked OK\n";
}

// Both off, and both on with Experimental off: the same save. Never set
// is on (#178): staged as both on stage it.
void testCueSyncOff()
{
    {
        SyncController controller;
        CueSyncRun run = runCueSync("t73_cuesync_never", std::nullopt, true, controller);
        assert(run.rowAnalysis.at("B03")
               == QStringLiteral("Beat grid and waveform from rekordbox, then loads without analysis on the player"));
        std::cout << "cue sync never set: rekordbox's analysis comes with the cues, as on by default OK\n";
    }
    std::vector<StickState> states;
    for (const auto &[name, options, experimental] :
         {std::tuple{"t73_cuesync_off", std::optional<std::pair<bool, bool>>{std::make_pair(false, false)}, true},
          std::tuple{"t73_cuesync_gated", std::optional<std::pair<bool, bool>>{std::make_pair(true, true)}, false}}) {
        SyncController controller;
        CueSyncRun run = runCueSync(name, options, experimental, controller);
        assert(controller.analysisOnlyCount() == 0 && "no track offered for its analysis alone");
        for (const auto &[track, text] : run.rowAnalysis) {
            assert(text.isEmpty() && "no row speaks of rekordbox's analysis");
        }
        assert(run.summary.value("notes").toString().isEmpty());
        assertCuesLanded(run, CueRowsToEngine);
        assert(run.after == run.before && "no row's analysis changes");
        assert(filesUnder(overviewDirOf(run.stick)).empty());
        assert(filesUnder(keptDirOf(run.stick)).empty());
        assert(!fs::exists(seabass::infrastructure::paths::stickBeatGridLedger(run.stick.root)));
        states.push_back(stateOf(run.stick));
    }
    for (std::size_t i = 1; i < states.size(); ++i) {
        const auto diffs = testing::differences(states[0].dump, states[i].dump);
        testing::printDifferences(diffs);
        assert(diffs.empty());
        assert(states[0].tracks == states[i].tracks && states[0].engineFiles == states[i].engineFiles);
        // exportLibrary.db is SQLCipher: N3's cues written into it make
        // different bytes on every write, whatever the switches (its cue
        // write is not this change's); every other file the same.
        auto pioneerA = states[0].pioneerFiles;
        auto pioneerB = states[i].pioneerFiles;
        pioneerA.erase("rekordbox/exportLibrary.db");
        pioneerB.erase("rekordbox/exportLibrary.db");
        assert(pioneerA == pioneerB && states[0].contents == states[i].contents);
    }
    std::cout << "cue sync off: both off and Experimental off write the same stick OK\n";
}

fs::path anlzDatOf(const fs::path &root, const std::string &name);

// The fixture's stick after the R3c save, every track's cues in step, B11's
// grid locked on the player and `unanalysed` made a row the player has not
// analysed (its analysis taken away, as a new row has none).
struct InStepStick
{
    testing::EngineChangeStick stick;
    std::map<std::int64_t, std::vector<std::string>> before;
    testing::DatabaseDump dumpBefore;
};

InStepStick makeInStepStick(const std::string &name, const std::string &unanalysed)
{
    InStepStick out;
    out.stick = makeStick(name, "m-after-R3c-save1.db", "rekordbox-baseline-export128.tsv.gz");
    const std::string b11 = std::to_string(trackIdOf(out.stick, "B11"));
    const std::string row = std::to_string(trackIdOf(out.stick, unanalysed));
    const bool done = testing::sqlExec(
        out.stick.db, "UPDATE Track SET isBeatGridLocked = 1 WHERE id = " + b11
                          + "; UPDATE Track SET isAnalyzed = 0, bpmAnalyzed = NULL WHERE id = " + row
                          + "; UPDATE PerformanceData SET trackData = NULL, overviewWaveFormData = NULL, beatData = "
                            "NULL WHERE trackId = "
                          + row + ";");
    assert(done);
    (void)done;
    out.before = analysisRows(out.stick.db);
    out.dumpBefore = testing::dumpDatabase(out.stick.db);
    return out;
}

// The analysis-only row of `name`'s Engine copy: its plan index, -1 for
// none.
int analysisOnlyOf(SyncController &controller, const testing::EngineChangeStick &stick, const std::string &name)
{
    const std::string id = std::to_string(trackIdOf(stick, name));
    const auto &plans = controller.plansModel()->plans();
    for (std::size_t i = 0; i < plans.size(); ++i) {
        if (controller.plansModel()->isAnalysisOnly(static_cast<int>(i)) && plans[i].match.trackB.sourceId == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// The owner's report: every track's cues in step, both switches on, an
// Engine row the player has not analysed that rekordbox can complete. Sync
// Cue Points lists it (and every other track whose analysis would change)
// as a row of its own, ticked, rekordbox to Engine, saying what it gets;
// the search narrows those rows as it narrows cue rows; an unticked one is
// not written; Save counts them as synced tracks; Undo puts the stick
// back. B11's locked grid is never replaced, and neither is the waveform
// the player drew of it: it is not offered. B04, analysed, is offered its
// grid only.
void testCueSyncAnalysisOnly()
{
    using Model = seabass::gui::SyncPlanListModel;
    InStepStick in = makeInStepStick("t73_cuesync_analysis_only", "B03");
    const auto &stick = in.stick;
    SyncAnalysisPolicy::reset();
    SyncAnalysisPolicy::set(true, true);
    SyncAnalysisPolicy::setExperimentalEnabled(true);
    SyncController controller;
    analyze(controller, stick);
    printPlans(controller);
    assert(cueRowCount(controller) == 0 && controller.conflictCount() == 0 && "every track's cues in step");
    const int offered = controller.analysisOnlyCount();
    // Every Engine row of the fixture but B04 and B11 is one the player has
    // not analysed; B11 offers nothing (its grid locked, its waveform the
    // player's).
    assert(offered == 10);
    // Rows like the others: listed, ticked, counted, rekordbox to Engine.
    assert(controller.planCount() == offered && controller.visiblePlanCount() == offered);
    assert(controller.selectedCount() == 0 && controller.plansModel()->rowCount() == offered);
    const int b03 = analysisOnlyOf(controller, stick, "B03");
    const int b04 = analysisOnlyOf(controller, stick, "B04");
    const int b11 = analysisOnlyOf(controller, stick, "B11");
    assert(b03 >= 0 && b04 >= 0 && b11 < 0);
    for (int i = 0; i < offered; ++i) {
        assert(rowRole(controller, i, Model::AnalysisOnlyRole).toBool());
        assert(rowRole(controller, i, Model::StagedRole).toBool() == false && "not ticked, as a cue row is");
        assert(rowRole(controller, i, Model::SectionRole).toString() == QStringLiteral("ready"));
        assert(rowRole(controller, i, Model::SourceFormatRole).toString() == QStringLiteral("rekordbox"));
        assert(rowRole(controller, i, Model::TargetFormatRole).toString() == QStringLiteral("engine"));
        assert(rowRole(controller, i, Model::CueSummaryRole).toString() == QStringLiteral("cues in step"));
        const QVariantMap change = rowRole(controller, i, Model::CueChangeRole).toMap();
        for (auto it = change.begin(); it != change.end(); ++it) {
            assert(it.value().toInt() == 0 && "no cue counts invented");
        }
    }
    assert(analysisTextOf(controller, b03)
           == QStringLiteral("Beat grid and waveform from rekordbox, then loads without analysis on the player"));
    assert(analysisTextOf(controller, b04) == QStringLiteral("Beat grid from rekordbox")
           && "the waveform the player drew: never");

    // The search narrows them, and Select All ticks what it shows.
    const auto &b03Track = controller.plansModel()->plans()[static_cast<std::size_t>(b03)].match.trackA;
    controller.search(QString::fromStdString(b03Track.title));
    const int shown = controller.visiblePlanCount();
    std::cout << "  search \"" << b03Track.title << "\": " << shown << " row(s)\n";
    assert(shown >= 1 && shown < offered);
    controller.setAllIncluded(true);
    assert(controller.errorMessage().isEmpty());
    assert(controller.stagedCount() == shown && controller.plansModel()->isStaged(b03));
    assert(controller.plansModel()->isStaged(b03) && !controller.plansModel()->isStaged(b04));
    controller.setAllIncluded(false);
    assert(controller.stagedCount() == 0);
    controller.search(QString());
    assert(controller.visiblePlanCount() == offered);

    // B04 unticked: everything else is staged, B04 is not.
    controller.setAllIncluded(true);
    controller.setIncluded(b04, false);
    assert(controller.errorMessage().isEmpty());
    assert(controller.selectedCount() == offered - 1);
    assert(controller.stagedCount() == offered - 1 && !controller.plansModel()->isStaged(b04));
    // Ticked again nothing is staged twice.
    controller.setIncluded(b03, true);
    assert(controller.stagedCount() == offered - 1);
    LibraryEditSession *session = sessionOf(stick);
    const QStringList pending = session->pendingDescriptions();
    assert(pending.size() == offered - 1 && ridersIn(pending) == offered - 1);

    const QVariantMap summary = waitForSyncSave(session, controller, false);
    // Synced tracks, in the page's own words.
    assert(summary.value("written").toInt() == offered - 1 && summary.value("total").toInt() == offered - 1);
    assert(summary.value("skipped").toInt() == 0);
    assert(summary.value("unit").toString() == QStringLiteral("tracks"));
    assert(summary.value("verb").toString() == QStringLiteral("synchronised"));
    // The 9 rows the player has not analysed, completed; B11, offering
    // nothing, was never staged, so it is not "left alone" either.
    assert(summary.value("notes").toString()
           == QStringLiteral("From rekordbox, 9 beat grids and 9 waveforms copied, 9 tracks now load without "
                             "analysis."));
    // The written rows leave; B04's, unticked, stays.
    assert(controller.planCount() == 1 && controller.stagedCount() == 0);
    assert(analysisOnlyOf(controller, stick, "B04") == 0);

    const auto after = analysisRows(stick.db);
    const std::int64_t b03Id = trackIdOf(stick, "B03");
    const std::int64_t b04Id = trackIdOf(stick, "B04");
    const std::int64_t b11Id = trackIdOf(stick, "B11");
    {
        const auto &row = after.at(b03Id);
        assert(row[IsAnalyzed] == "1" && row[TrackData] != "<null>" && row[BeatData] != "<null>"
               && row[Overview] != "<null>" && "B03 completed");
    }
    assert(after.at(b04Id) == in.before.at(b04Id) && "B04, unticked, as it was");
    assert(after.at(b11Id) == in.before.at(b11Id) && "B11's locked grid and the player's waveform left alone");
    // Every row not staged as it was.
    std::set<std::int64_t> changedIds;
    for (const auto &[id, row] : in.before) {
        if (row != after.at(id)) {
            changedIds.insert(id);
        }
    }
    assert(static_cast<int>(changedIds.size()) == offered - 1 && "exactly the staged rows changed");

    // Read again: B04 is all that is left, the cues still in step.
    analyze(controller, stick);
    printPlans(controller);
    assert(controller.planCount() == 1 && analysisOnlyOf(controller, stick, "B04") == 0);
    std::cout << "cue sync analysis only: " << offered
              << " row(s) with cues in step, the search narrows them, B04 unticked left alone, B03 completed, B11's "
                 "locked grid left alone OK\n";

    // Undo: m.db, overview files, kept analyses and ledger as before.
    waitForSyncSave(session, controller, true);
    {
        testing::DatabaseDump now = testing::dumpDatabase(stick.db);
        testing::DatabaseDump before = in.dumpBefore;
        before.erase("Information");
        now.erase("Information");
        const auto diffs = testing::differences(before, now);
        testing::printDifferences(diffs);
        assert(diffs.empty());
    }
    assert(filesUnder(overviewDirOf(stick)).empty());
    assert(filesUnder(keptDirOf(stick)).empty());
    assert(!fs::exists(seabass::infrastructure::paths::stickBeatGridLedger(stick.root)));
    // And listed again.
    analyze(controller, stick);
    assert(controller.analysisOnlyCount() == offered && controller.planCount() == offered);
    std::cout << "cue sync analysis only undo: the stick as before, the rows listed again OK\n";
}

// Grids only, B11's grid locked: B11 has nothing to offer, and B03 (not
// analysed) is not completed with one part. Both off, and both on with
// Experimental off: no row at all, nothing staged.
void testCueSyncAnalysisOnlyNotOffered()
{
    {
        InStepStick in = makeInStepStick("t73_cuesync_analysis_only_grids", "B03");
        SyncAnalysisPolicy::reset();
        SyncAnalysisPolicy::set(true, false);
        SyncAnalysisPolicy::setExperimentalEnabled(true);
        SyncController controller;
        analyze(controller, in.stick);
        printPlans(controller);
        assert(cueRowCount(controller) == 0 && controller.analysisOnlyCount() > 0);
        assert(analysisOnlyOf(controller, in.stick, "B11") < 0 && "a locked grid is never offered");
        assert(analysisOnlyOf(controller, in.stick, "B03") < 0 && "a row is completed with both parts or not at all");
        for (int i = 0; i < controller.planCount(); ++i) {
            const auto parts = controller.plansModel()->analysis(i);
            assert(parts.grid && !parts.waveform);
            assert(analysisTextOf(controller, i) == QStringLiteral("Beat grid from rekordbox"));
        }
        std::cout << "cue sync analysis only, grids: B11 locked and B03 unanalysed not offered OK\n";
    }
    // Never set: on by default (#178), offered as with both on.
    {
        InStepStick in = makeInStepStick("t73_cuesync_analysis_only_never", "B03");
        SyncAnalysisPolicy::reset();
        SyncAnalysisPolicy::setExperimentalEnabled(true);
        SyncController controller;
        analyze(controller, in.stick);
        assert(cueRowCount(controller) == 0 && controller.analysisOnlyCount() > 0 && "never set, offered");
        std::cout << "cue sync analysis only, never set: offered, as on by default OK\n";
    }
    for (const auto &[name, options, experimental] :
         {std::tuple{"t73_cuesync_analysis_only_off", std::optional<std::pair<bool, bool>>{std::make_pair(false, false)},
                     true},
          std::tuple{"t73_cuesync_analysis_only_gated", std::optional<std::pair<bool, bool>>{std::make_pair(true, true)},
                     false}}) {
        InStepStick in = makeInStepStick(name, "B03");
        SyncAnalysisPolicy::reset();
        if (options) {
            SyncAnalysisPolicy::set(options->first, options->second);
        }
        SyncAnalysisPolicy::setExperimentalEnabled(experimental);
        SyncController controller;
        analyze(controller, in.stick);
        assert(controller.planCount() == 0 && controller.analysisOnlyCount() == 0);
        controller.setAllIncluded(true);
        assert(controller.stagedCount() == 0 && controller.statusMessage().isEmpty());
        assert(sessionOf(in.stick)->pendingDescriptions().isEmpty());
        std::cout << "cue sync analysis only, " << name << ": no row, nothing staged OK\n";
    }
}

// Staged on the preview's word: a track whose analysis in rekordbox
// changed between the preview and the save (here: another track's analysis
// files put in its place) is left alone, a skip, never written with what
// the preview did not show; the others land.
void testCueSyncAnalysisOnlyChangedSincePreview()
{
    InStepStick in = makeInStepStick("t73_cuesync_analysis_only_changed", "B03");
    const auto &stick = in.stick;
    SyncAnalysisPolicy::reset();
    SyncAnalysisPolicy::set(true, true);
    SyncAnalysisPolicy::setExperimentalEnabled(true);
    SyncController controller;
    analyze(controller, stick);
    const int offered = controller.analysisOnlyCount();
    assert(offered > 1 && analysisOnlyOf(controller, stick, "B03") >= 0);
    controller.setAllIncluded(true);
    assert(controller.stagedCount() == offered);
    // B04's analysis files put where B03's are.
    const fs::path b03 = anlzDatOf(stick.root, "B03");
    const fs::path b04 = anlzDatOf(stick.root, "B04");
    for (const char *ext : {".DAT", ".EXT", ".2EX"}) {
        const fs::path from = fs::path(b04).replace_extension(ext);
        const fs::path to = fs::path(b03).replace_extension(ext);
        if (fs::exists(from)) {
            // The analysis files are hard links to the committed fixture
            // (copyPioneerFixture): the link goes first, never written
            // through.
            fs::remove(to);
            fs::copy_file(from, to);
        }
    }
    const QVariantMap summary = waitForSyncSave(sessionOf(stick), controller, false);
    assert(summary.value("skipped").toInt() == 1 && summary.value("written").toInt() == offered - 1);
    assert(summary.value("notes").toString().contains(
        QStringLiteral("one track (rekordbox's analysis changed since it was checked)")));
    const auto after = analysisRows(stick.db);
    const std::int64_t b03Id = trackIdOf(stick, "B03");
    assert(after.at(b03Id) == in.before.at(b03Id) && "B03 left as it was");
    std::cout << "cue sync analysis only: a track changed since the preview is skipped, the rest land OK\n";
}

// The switches turned between Analyze and Stage, either way, or
// Experimental turned off: the rows say what the analysis previewed then,
// so nothing is staged ("Re-Analyze to update the list"). Read again, the
// list stages as it says.
void testCueSyncSwitchesMovedBeforeStage()
{
    using Switches = std::pair<bool, bool>;
    const QString moved = QStringLiteral("Copying beat grids and waveforms from rekordbox was changed in Preferences "
                                         "since the list was read. Re-Analyze to update the list.");
    struct Case
    {
        const char *name;
        Switches analysed;
        Switches staged;
        bool experimentalAtStage;
    };
    for (const Case &c : {Case{"t73_cuesync_moved_off", {true, true}, {true, false}, true},
                          Case{"t73_cuesync_moved_on", {true, false}, {true, true}, true},
                          Case{"t73_cuesync_moved_from_none", {false, false}, {true, true}, true},
                          Case{"t73_cuesync_moved_gated", {true, true}, {true, true}, false}}) {
        InStepStick in = makeInStepStick(c.name, "B03");
        makeCueRows(in.stick, CueRowsToEngine, "N3");
        SyncAnalysisPolicy::reset();
        SyncAnalysisPolicy::set(c.analysed.first, c.analysed.second);
        SyncAnalysisPolicy::setExperimentalEnabled(true);
        SyncController controller;
        analyze(controller, in.stick);
        assert(controller.planCount() > 0);
        SyncAnalysisPolicy::set(c.staged.first, c.staged.second);
        SyncAnalysisPolicy::setExperimentalEnabled(c.experimentalAtStage);
        controller.setAllIncluded(true);
        std::cout << "  " << c.name << ": \"" << controller.errorMessage().toStdString() << "\"\n";
        assert(controller.errorMessage() == moved);
        assert(controller.stagedCount() == 0 && sessionOf(in.stick)->pendingDescriptions().isEmpty());
        // Read again with the switches as they are: staged as it says.
        analyze(controller, in.stick);
        controller.setAllIncluded(true);
        assert(controller.errorMessage().isEmpty() && controller.stagedCount() == controller.planCount());
        for (int i = 0; i < controller.planCount(); ++i) {
            const auto parts = controller.plansModel()->analysis(i);
            const bool on = c.experimentalAtStage;
            assert((!parts.grid || (on && c.staged.first)) && (!parts.waveform || (on && c.staged.second)));
        }
        sessionOf(in.stick)->discard();
        std::cout << "cue sync, switches moved (" << c.name << "): refused, then staged after Re-Analyze OK\n";
    }
}

// Staged with the switches on, turned off (or Experimental off) before
// Save: the analysis is not written, said as a skip, and the cues of a
// cue row still land.
void testCueSyncSwitchOffAfterStage()
{
    {
        InStepStick in = makeInStepStick("t73_cuesync_off_after_stage", "B03");
        SyncAnalysisPolicy::reset();
        SyncAnalysisPolicy::set(true, true);
        SyncAnalysisPolicy::setExperimentalEnabled(true);
        SyncController controller;
        analyze(controller, in.stick);
        const int offered = controller.analysisOnlyCount();
        assert(offered > 0);
        controller.setAllIncluded(true);
        assert(controller.stagedCount() == offered);
        // Beat grids off: every row staged carries a grid (B04, analysed,
        // its grid only: the waveform the player drew is never offered).
        SyncAnalysisPolicy::set(false, true);
        const QVariantMap summary = waitForSyncSave(sessionOf(in.stick), controller, false);
        std::cout << "  " << summary.value("notes").toString().toStdString() << "\n";
        assert(summary.value("written").toInt() == 0 && summary.value("skipped").toInt() == offered);
        assert(summary.value("notes").toString().contains(
            QStringLiteral("(copying it from rekordbox was turned off in Preferences since it was staged)")));
        assert(analysisRows(in.stick.db) == in.before && "no analysis written");
        assert(filesUnder(overviewDirOf(in.stick)).empty());
        std::cout << "cue sync, a switch turned off after staging: every analysis-only row skipped OK\n";
    }
    {
        // Waveforms off: every row staged with a waveform (the rows the
        // player has not analysed, completed with both parts) is skipped;
        // B04, staged with its grid only, still gets it.
        InStepStick in = makeInStepStick("t73_cuesync_waveforms_off_after_stage", "B03");
        SyncAnalysisPolicy::reset();
        SyncAnalysisPolicy::set(true, true);
        SyncAnalysisPolicy::setExperimentalEnabled(true);
        SyncController controller;
        analyze(controller, in.stick);
        const int offered = controller.analysisOnlyCount();
        assert(offered > 1 && analysisOnlyOf(controller, in.stick, "B04") >= 0);
        controller.setAllIncluded(true);
        assert(controller.stagedCount() == offered);
        SyncAnalysisPolicy::set(true, false);
        const QVariantMap summary = waitForSyncSave(sessionOf(in.stick), controller, false);
        std::cout << "  " << summary.value("notes").toString().toStdString() << "\n";
        assert(summary.value("written").toInt() == 1 && summary.value("skipped").toInt() == offered - 1);
        assert(summary.value("notes").toString().contains(
            QStringLiteral("(copying it from rekordbox was turned off in Preferences since it was staged)")));
        const auto after = analysisRows(in.stick.db);
        const std::int64_t b04 = trackIdOf(in.stick, "B04");
        for (const auto &[id, row] : in.before) {
            if (id == b04) {
                assert(after.at(id)[BeatData] != row[BeatData] && after.at(id)[Overview] == row[Overview]
                       && "B04: its grid, the player's waveform kept");
            } else {
                assert(after.at(id) == row && "a row staged with a waveform: skipped");
            }
        }
        assert(filesUnder(overviewDirOf(in.stick)).empty());
        std::cout << "cue sync, waveforms turned off after staging: every row with a waveform skipped OK\n";
    }
    {
        SyncController controller;
        CueSyncRun run = runCueSync("t73_cuesync_gated_after_stage", std::make_pair(true, true), true, controller, {},
                                    {}, {}, []() { SyncAnalysisPolicy::setExperimentalEnabled(false); });
        assertCuesLanded(run, CueRowsToEngine);
        assert(run.after == run.before && "Experimental off since staging: no analysis written");
        assert(filesUnder(overviewDirOf(run.stick)).empty() && filesUnder(keptDirOf(run.stick)).empty());
        std::cout << "cue sync, Experimental off after staging: cues land, no analysis OK\n";
    }
}

// The preview could not check a track (here every track: the library's
// uuid cannot name an overview file): its cue row shows no analysis, and
// staged it carries none, so the save lands its cues and writes no
// analysis rather than failing on it. The page says what was not checked.
void testCueSyncPreviewFailedRider()
{
    SyncController controller;
    CueSyncRun run = runCueSync("t73_cuesync_preview_failed", std::make_pair(true, true), true, controller, {}, {},
                                [](const testing::EngineChangeStick &stick) {
                                    const bool done =
                                        testing::sqlExec(stick.db, "UPDATE Information SET uuid = 'not/a/uuid';");
                                    assert(done);
                                    (void)done;
                                });
    for (const auto &[track, text] : run.rowAnalysis) {
        assert(text.isEmpty() && "a track the preview could not check says no analysis");
    }
    const QString unchecked = controller.analysisUncheckedText();
    std::cout << "  \"" << unchecked.toStdString() << "\"\n";
    assert(unchecked.startsWith(QStringLiteral("Beat grids and waveforms could not be checked for "))
           && unchecked.endsWith(QStringLiteral(" tracks.")));
    assert(run.summary.value("error").toString().isEmpty());
    assertCuesLanded(run, CueRowsToEngine);
    assert(run.after == run.before && "no analysis written for a track the preview did not check");
    std::cout << "cue sync, preview failed: no rider, cues land, the page says what was not checked OK\n";
}

// What was kept of B04's own analysis before cannot be read: the save
// would refuse to replace its analysis, so the preview does not offer it,
// and a save of the other rows lands whole instead of rolling back.
void testCueSyncDamagedKeptEntry()
{
    InStepStick in = makeInStepStick("t73_cuesync_damaged_kept", "B03");
    const auto &stick = in.stick;
    SyncAnalysisPolicy::reset();
    SyncAnalysisPolicy::set(true, true);
    SyncAnalysisPolicy::setExperimentalEnabled(true);
    SyncController controller;
    analyze(controller, stick);
    const int b04 = analysisOnlyOf(controller, stick, "B04");
    assert(b04 >= 0 && "precondition: B04 offered while nothing is kept");
    const auto &plan = controller.plansModel()->plans()[static_cast<std::size_t>(b04)];
    const auto item = seabass::application::beatGridCopyItemFor(plan.match.trackA, plan.match.trackB.sourceId,
                                                                pathToUtf8(stick.root));
    assert(!item.ledgerKey.empty());
    const fs::path kept = seabass::infrastructure::local::keptEngineAnalysisFile(stick.root, item.ledgerKey);
    fs::create_directories(kept.parent_path());
    std::ofstream(kept, std::ios::binary) << "seabass-engine-analysis\t3\ndamaged";

    analyze(controller, stick);
    const int offered = controller.analysisOnlyCount();
    assert(analysisOnlyOf(controller, stick, "B04") < 0 && "a track whose kept entry cannot be read is not offered");
    assert(offered > 0);
    controller.setAllIncluded(true);
    assert(controller.stagedCount() == offered);
    const QVariantMap summary = waitForSyncSave(sessionOf(stick), controller, false);
    assert(summary.value("error").toString().isEmpty() && !summary.value("rolledBack").toBool());
    assert(summary.value("written").toInt() == offered && summary.value("skipped").toInt() == 0);
    const std::int64_t b04Id = trackIdOf(stick, "B04");
    const std::int64_t b03Id = trackIdOf(stick, "B03");
    const auto after = analysisRows(stick.db);
    assert(after.at(b04Id) == in.before.at(b04Id) && "B04 left as it was");
    assert(after.at(b03Id)[IsAnalyzed] == "1" && "the others landed");
    std::cout << "cue sync, a damaged kept entry: its track not offered, the rest land OK\n";
}

void testCueSync()
{
#ifdef SEABASS_HAVE_TAGLIB
    testCueSyncAnalysisOnly();
    testCueSyncAnalysisOnlyNotOffered();
    testCueSyncAnalysisOnlyChangedSincePreview();
    testCueSyncSwitchesMovedBeforeStage();
    testCueSyncSwitchOffAfterStage();
    testCueSyncPreviewFailedRider();
    testCueSyncDamagedKeptEntry();
    testCueSyncBoth();
    testCueSyncUnstage();
    testCueSyncUntick();
    testCueSyncGridsOnly();
    testCueSyncOff();
    SyncAnalysisPolicy::reset();
#else
    std::cerr << "cuesync: needs TagLib (a row is completed from its file's own sample count)\n";
    std::exit(1);
#endif
}

// --- Create Engine Library with rekordbox's analysis -----------------------

using seabass::gui::EngineLibraryCreationTaskResult;

// A stick with only the rekordbox side and its audio: the fixture's PIONEER
// (export 128) and Contents, no Engine Library.
fs::path makeRekordboxOnlyStick(const std::string &name)
{
    const fs::path root = testing::scratchRoot() / name;
    fs::remove_all(root);
    fs::create_directories(root);
    std::error_code ec;
    testing::copyPioneerFixture(g_fixture / "stick" / "PIONEER", root / "PIONEER", ec);
    assert(!ec);
    fs::copy(g_fixture / "stick" / "Contents", root / "Contents", fs::copy_options::recursive, ec);
    assert(!ec);
    return root;
}

// The phases a run names, and a hook on each.
struct PhaseReporter : seabass::application::ProgressReporter
{
    std::function<void(const std::string &)> onPhase;
    std::vector<std::string> phases;
    std::size_t planned = 0;
    // Where the bar stands, and where it stood as each phase began.
    std::size_t at = 0;
    std::map<std::string, std::size_t> atStartOf;
    void start(const std::string &label, std::size_t total) override
    {
        if (phases.empty()) {
            planned = total;
        }
        phases.push_back(label);
        atStartOf.emplace(label, at);
        if (onPhase) {
            onPhase(label);
        }
    }
    void tick(std::size_t current) override { at = current; }
    void finish() override {}
    void phase(const std::string &label) override
    {
        phases.push_back(label);
        atStartOf.emplace(label, at);
        if (onPhase) {
            onPhase(label);
        }
    }
    void warn(const std::string &) override {}
};

EngineLibraryCreationTaskResult createOn(const fs::path &root, bool grids, bool waveforms,
                                         PhaseReporter *reporter = nullptr,
                                         seabass::application::CancellationToken cancel = {})
{
    seabass::application::AnalysisCopyOptions options;
    options.grids = grids;
    options.waveforms = waveforms;
    PhaseReporter own;
    const EngineLibraryCreationTaskResult result = seabass::gui::runEngineLibraryCreation(
        QString::fromStdString(pathToUtf8(root / "PIONEER")), 2, options, reporter ? *reporter : own, cancel);
    std::cout << "  create (" << grids << "," << waveforms << "): " << result.tracksCreated << " of "
              << result.tracksTotal << " created, error \"" << result.errorMessage.toStdString() << "\", note \""
              << result.analysisNote.toStdString() << "\"\n";
    return result;
}

std::string createdDb(const fs::path &root)
{
    return pathToUtf8(root / "Engine Library" / "Database2" / "m.db");
}

// The new library's tables, but what differs between two creations of the
// same library whatever they do: the library's uuid and the clock.
testing::DatabaseDump createdDump(const fs::path &root)
{
    testing::DatabaseDump dump = testing::dumpDatabase(createdDb(root));
    dump.erase("Information");
    dump.erase("Track");
    dump.erase("Playlist");
    dump.erase("PlaylistEntity");
    return dump;
}

// The Track and Playlist rows but the clock, and the playlist entries but
// the library's uuid each names.
std::vector<std::vector<std::string>> createdTracks(const fs::path &root)
{
    auto rows = rowsButClock(createdDb(root), "Track");
    for (auto &row : rowsButClock(createdDb(root), "Playlist")) {
        rows.push_back(std::move(row));
    }
    for (auto &row : testing::sqlRows(createdDb(root), "SELECT id, listId, trackId, nextEntityId, membershipReference "
                                                       "FROM PlaylistEntity ORDER BY id;")) {
        rows.push_back(std::move(row));
    }
    // The library's own uuid (originDatabaseUuid) and a clock written as
    // text ("2026-11-19 10:57:12.15"): another on every creation.
    const auto uuid = testing::sqlRows(createdDb(root), "SELECT uuid FROM Information;").at(0).at(0);
    for (auto &row : rows) {
        for (auto &value : row) {
            if (value == uuid) {
                value = "<library uuid>";
            } else if (value.size() > 19 && value[4] == '-' && value[7] == '-' && value[10] == ' ' && value[13] == ':') {
                value = "<clock>";
            }
        }
    }
    return rows;
}

// The rekordbox track's DeviceLibrary analysis file of the fixture file
// named "T73-<name>-...", from the copy under `root`.
fs::path anlzDatOf(const fs::path &root, const std::string &name)
{
    auto &cache = seabass::gui::LibraryCatalogCache::instance();
    for (const auto &track : cache.tracksFor("rekordbox", pathToUtf8(root / "PIONEER"))) {
        if (track.filename.rfind("T73-" + name + "-", 0) == 0) {
            assert(!track.analysisFile.empty());
            return root / pathFromUtf8(track.analysisFile.substr(1));
        }
    }
    assert(false && "no such track");
    return {};
}

fs::path audioOf(const fs::path &root, const std::string &name)
{
    for (const auto &entry : fs::recursive_directory_iterator(root / "Contents")) {
        if (entry.is_regular_file() && pathToUtf8(entry.path().filename()).rfind("T73-" + name + "-", 0) == 0) {
            return entry.path();
        }
    }
    assert(false && "no such file");
    return {};
}

void testCreateBoth()
{
    const fs::path root = makeRekordboxOnlyStick("t73_create_both");
    PhaseReporter reporter;
    const auto result = createOn(root, true, true, &reporter);
    assert(result.errorMessage.isEmpty() && !result.cancelled && result.tracksCreated > 0);
    assert(result.stickWritten && "the library went onto the stick (#232)");
    // One bar: the plan counts the tracks to give rekordbox's analysis.
    assert(std::find(reporter.phases.begin(), reporter.phases.end(), "Copying rekordbox's analysis")
           != reporter.phases.end());
    // The playlists ran the bar to its end before the copy to the stick,
    // which then sat full for as long as it took: the copy has its share
    // of the bar, and the bar ends where the plan said.
    assert(reporter.atStartOf.count("Copying to stick"));
    assert(reporter.atStartOf.at("Copying to stick") < reporter.planned && "the copy to the stick still has bar to go");
    assert(reporter.at == reporter.planned && "and the bar ends on its plan");
    const std::string db = createdDb(root);
    const auto rows = analysisRows(db);
    assert(static_cast<int>(rows.size()) == result.tracksCreated);
    const fs::path engine = root / "Engine Library";
    const auto overviews = filesUnder(engine / "Database2" / "OverviewData");
    std::set<std::int64_t> overviewIds;
    for (const auto &[path, bytes] : overviews) {
        overviewIds.insert(std::stoll(pathToUtf8(pathFromUtf8(path).stem())));
    }
    int completed = 0;
    for (const auto &[id, row] : rows) {
        const bool done = row[IsAnalyzed] == "1";
        if (!done) {
            // Left for the player: as the creator always left it.
            assert(row[TrackData] == "<null>" && row[Overview] == "<null>" && row[BeatData] == "<null>");
            assert(!overviewIds.count(id) && "no overview file for a row left for the player");
            continue;
        }
        ++completed;
        assert(row[TrackData] != "<null>" && row[Overview] != "<null>" && row[BeatData] != "<null>");
        assert(overviewIds.count(id) && "the analysed flag never without its overview file");
        const auto file = testing::sqlRows(db, "SELECT path FROM Track WHERE id = " + std::to_string(id) + ";");
        const fs::path audio = fs::weakly_canonical(engine / pathFromUtf8(file.at(0).at(0)));
        const auto exact = seabass::infrastructure::audio::readExactSampleCount(pathToUtf8(audio));
        assert(exact);
        const auto record = djinterop::engine::v3::track_data_blob::from_blob(
            blobOf(db, "SELECT trackData FROM PerformanceData WHERE trackId = " + std::to_string(id) + ";"));
        assert(record.samples == static_cast<std::int64_t>(exact->samples) && "the file's own length");
        assert(record.sample_rate == exact->sampleRateHz);
    }
    std::cout << "  " << completed << " of " << rows.size() << " rows completed, " << overviews.size()
              << " overview file(s)\n";
    assert(completed > 0);
    assert(static_cast<int>(overviews.size()) == completed);
    // The counts are what landed.
    assert(result.analysisCompleted == completed && result.analysisGrids == completed
           && result.analysisWaveforms == completed);
    assert(result.analysisCompleted + result.analysisLeftForPlayer + result.analysisLeftOther == result.tracksCreated);
    std::string ledgerError;
    const auto ledger = seabass::infrastructure::local::readBeatGridLedger(root, &ledgerError);
    assert(ledgerError.empty() && static_cast<int>(ledger.size()) == completed && "the ledger knows every grid");
    assert(result.analysisNote.startsWith(
        QStringLiteral("From rekordbox, %1 beat grids and %1 waveforms copied, %1 tracks now load without analysis.")
            .arg(completed)));
    // The ledger is what a later copy reads: every row it names carries
    // that very grid.
    std::cout << "create both: every row that can be completed is, counts and ledger as landed OK\n";
}

// One track without a readable audio file, one without a preview: left for
// the player and counted, the rest completed, the creation not failed.
void testCreateLeftForPlayer()
{
    const fs::path root = makeRekordboxOnlyStick("t73_create_left");
    // N1: its audio file no longer reads (the bytes of no audio format).
    const fs::path audio = audioOf(root, "N1");
    const auto size = fs::file_size(audio);
    {
        std::ofstream out(audio, std::ios::binary | std::ios::trunc);
        out << std::string(static_cast<std::size_t>(size), '\x5a');
    }
    // N2: no preview, its .EXT and .2EX gone.
    const fs::path dat = anlzDatOf(root, "N2");
    fs::remove(fs::path(dat).replace_extension(".EXT"));
    fs::remove(fs::path(dat).replace_extension(".2EX"));
    const auto result = createOn(root, true, true);
    assert(result.errorMessage.isEmpty() && !result.cancelled);
    const std::string db = createdDb(root);
    for (const char *name : {"N1", "N2"}) {
        const auto row = analysisRows(db).at(trackIdOfDb(db, name));
        assert(row[IsAnalyzed] == "0" && row[BeatData] == "<null>" && row[TrackData] == "<null>");
    }
    assert(result.analysisLeftForPlayer >= 2);
    assert(result.analysisNote.contains(QStringLiteral("no length for the file")));
    assert(result.analysisNote.contains(QStringLiteral("no rekordbox waveform")));
    std::cout << "create left for the player: an unreadable file and a missing preview counted with why OK\n";
}

// Off, and one switch alone, make the library the creator makes without
// any of this (the infrastructure call as it always was).
void testCreateOffAndOneSwitch()
{
    const fs::path plain = makeRekordboxOnlyStick("t73_create_plain");
    {
        auto &cache = seabass::gui::LibraryCatalogCache::instance();
        const auto tracks = cache.tracksFor("rekordbox", pathToUtf8(plain / "PIONEER"));
        // The rates as Create Engine Library hands them in.
        seabass::infrastructure::audio::TagLibMetadataProbe probe;
        seabass::infrastructure::local::CachedSampleRates rates(
            seabass::infrastructure::paths::stickRootForCatalogPath(pathToUtf8(plain / "PIONEER")), probe);
        const auto made = seabass::infrastructure::engine::EngineLibraryCreator::create(
            pathToUtf8(plain / "Engine Library"), tracks, seabass::infrastructure::engine::EngineSchemaGeneration::V3,
            seabass::infrastructure::rekordbox::rekordboxPlaylistTree(pathToUtf8(plain / "PIONEER")),
            seabass::application::NullProgressReporter::instance(), seabass::application::CancellationToken::none(),
            seabass::infrastructure::engine::readRekordboxImportState({}, pathToUtf8(plain / "PIONEER")).librarySequence,
            [&rates](const std::string &file) { return rates.rateOf(file); });
        assert(made.errorMessage.empty());
    }
    const auto plainDump = createdDump(plain);
    const auto plainTracks = createdTracks(plain);
    for (const auto &[grids, waveforms] : {std::pair{false, false}, std::pair{true, false}, std::pair{false, true}}) {
        const fs::path root = makeRekordboxOnlyStick("t73_create_" + std::to_string(grids) + std::to_string(waveforms));
        const auto result = createOn(root, grids, waveforms);
        assert(result.errorMessage.isEmpty());
        const auto diffs = testing::differences(plainDump, createdDump(root));
        testing::printDifferences(diffs);
        assert(diffs.empty() && "the same library as the creator always made");
        assert(createdTracks(root) == plainTracks);
        assert(filesUnder(root / "Engine Library" / "Database2" / "OverviewData").empty());
        assert(!fs::exists(seabass::infrastructure::paths::stickBeatGridLedger(root)));
        if (!grids && !waveforms) {
            assert(result.analysisNote.isEmpty());
        } else {
            assert(result.analysisLeftForPlayer == result.tracksCreated);
            assert(result.analysisNote
                   == QStringLiteral("Analysis left alone: %1 tracks left for the player to analyse (a new track is "
                                     "completed only with both beat grids and waveforms switched on).")
                          .arg(result.tracksCreated));
        }
    }
    std::cout << "create off and one switch: the library the creator always made, nothing else OK\n";
}

std::vector<fs::path> scratchBuilds()
{
    std::vector<fs::path> out;
    for (const auto &entry : fs::directory_iterator(fs::temp_directory_path())) {
        if (pathToUtf8(entry.path().filename()).rfind("seabass-engine-build-", 0) == 0) {
            out.push_back(entry.path());
        }
    }
    return out;
}

// A cancel during the copy of rekordbox's analysis, and a write that fails
// there: the stick as it was, no half-made library, no ledger, no scratch.
void testCreateCancelAndFailure()
{
    {
        const fs::path root = makeRekordboxOnlyStick("t73_create_cancel");
        seabass::application::CancellationToken cancel;
        PhaseReporter reporter;
        reporter.onPhase = [&](const std::string &label) {
            if (label == "Copying rekordbox's analysis") {
                cancel.cancel();
            }
        };
        const auto result = createOn(root, true, true, &reporter, cancel);
        assert(result.cancelled && result.errorMessage.isEmpty());
        assert(!fs::exists(root / "Engine Library") && "nothing created on the stick");
        assert(!result.stickWritten && "cancelled before the copy: the stick is as it was (#232)");
        assert(!fs::exists(seabass::infrastructure::paths::stickBeatGridLedger(root)));
        assert(scratchBuilds().empty() && "the scratch library is gone");
    }
    {
        const fs::path root = makeRekordboxOnlyStick("t73_create_failure");
        PhaseReporter reporter;
        reporter.onPhase = [&](const std::string &label) {
            if (label != "Copying rekordbox's analysis") {
                return;
            }
            // The overview folder made a file: the first overview write fails.
            const auto builds = scratchBuilds();
            assert(builds.size() == 1);
            std::ofstream(builds.front() / "Database2" / "OverviewData") << "x";
        };
        const auto result = createOn(root, true, true, &reporter);
        assert(!result.errorMessage.isEmpty() && "a write that fails fails the creation");
        assert(!result.stickWritten && "failed in scratch: the stick is as it was, so it may run again (#232)");
        assert(!fs::exists(root / "Engine Library") && "nothing created on the stick");
        assert(!fs::exists(seabass::infrastructure::paths::stickBeatGridLedger(root)));
        assert(scratchBuilds().empty());
    }
    // #232: a failure once the copy to the stick began counts as written,
    // so a pull then never makes it run again by itself. The read of the
    // scratch database stops early (#296), which fails the copy.
    {
        const fs::path root = makeRekordboxOnlyStick("t73_create_copy_fails");
        const fs::path target = root / "Engine Library";
        const testing::ReadStops stops([&](const fs::path &read) -> std::optional<std::size_t> {
            if (read.filename() == "m.db" && pathToUtf8(read).find(pathToUtf8(target)) == std::string::npos) {
                return 4096;
            }
            return std::nullopt;
        });
        const auto result = createOn(root, true, true);
        assert(!result.errorMessage.isEmpty() && "the copy failed");
        assert(result.stickWritten && "a failure in the copy counts as written (#232)");
        assert(!fs::exists(target) && "the copy took back what it had made");
    }
    std::cout << "create cancel and failure: no library, no ledger, no scratch left OK\n";
}

void testCreate()
{
#ifdef SEABASS_HAVE_TAGLIB
    // The scratch builds in a folder of this test's own, to look into.
    const fs::path tmp = testing::scratchRoot() / "testshark_t73_create" / "tmp";
    fs::create_directories(tmp);
    qputenv("TMPDIR", QByteArray::fromStdString(pathToUtf8(tmp)));
#ifdef _WIN32
    // Windows takes its temporary folder from TMP, then TEMP, and never
    // from TMPDIR: without these the count below is of every test's builds.
    qputenv("TMP", QByteArray::fromStdString(pathToUtf8(tmp)));
    qputenv("TEMP", QByteArray::fromStdString(pathToUtf8(tmp)));
#endif
    testCreateBoth();
    testCreateLeftForPlayer();
    testCreateOffAndOneSwitch();
    testCreateCancelAndFailure();
#else
    std::cerr << "create: needs TagLib (a row is completed from its file's own sample count)\n";
    std::exit(1);
#endif
}

// #99's review: rekordbox renames a folder and the playlist in it holds
// no track, in the record and in rekordbox. The id pairs the folder and
// its playlist moves with it: one row, the folder's rename, and the save
// lands. (With the id match judged by members, the empty playlist was
// planned as a create at the new path and a delete, and the create made
// the new folder before the rename could, which then failed.) The stick
// as the players left it (export 128 against the record at 128: nothing
// to offer), then: export.pdb with "T73 Folder/T73 New" emptied, and the
// record and Engine as before a rename from "Old Folder", the playlist
// empty in both.
void testFolderRenameWithEmptyPlaylist()
{
    const auto stick = makeStick("t73_folder", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    std::string error;
    auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(record && error.empty());
    d::BaselinePlaylist *folder = nullptr;
    d::BaselinePlaylist *inside = nullptr;
    for (auto &playlist : record->playlists) {
        if (playlist.path == "T73 Folder") {
            folder = &playlist;
        } else if (playlist.path == "T73 Folder/T73 New") {
            inside = &playlist;
        }
    }
    assert(folder && folder->folder && inside && !inside->folder && !inside->members.empty());

    // rekordbox: the playlist emptied.
    std::set<std::uint32_t> trackIds;
    for (const auto &key : inside->members) {
        const auto *track = record->findTrack(key);
        assert(track);
        trackIds.insert(track->pdbId);
    }
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        assert(pdb.removePlaylistEntries(inside->id, trackIds) == trackIds.size());
        assert(pdb.commit());
    }

    // The record: the folder was "Old Folder", the playlist in it empty.
    folder->path = "Old Folder";
    inside->path = "Old Folder/T73 New";
    inside->members.clear();
    assert(seabass::infrastructure::local::writeRekordboxBaseline(stick.root, *record, [](const std::string &) {},
                                                                    &error));

    // Engine: the same.
    const std::string enginePath = pathToUtf8(stick.engine);
    assert(testing::sqlExec(stick.db, "UPDATE Playlist SET title = 'Old Folder' WHERE title = 'T73 Folder';"));
    for (const auto &row : testing::sqlRows(stick.db, "SELECT DISTINCT e.trackId FROM PlaylistEntity e JOIN Playlist p "
                                                      "ON p.id = e.listId WHERE p.title = 'T73 New';")) {
        seabass::infrastructure::engine::removeFromEnginePlaylistById(enginePath, seabass::infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{"Old Folder", "T73 New"}), std::stoll(row[0]));
    }
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM PlaylistEntity e JOIN Playlist p ON p.id = e.listId "
                                        "WHERE p.title = 'T73 New';")
           == 0);

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    std::vector<std::string> listed;
    for (const Row &row : controller.rows()->rows()) {
        listed.push_back(describe(row));
        std::cout << "  lists: " << row.kind.toStdString() << " " << listed.back() << "\n";
    }
    assert(listed == std::vector<std::string>{"rename Old Folder to T73 Folder"} && "the folder's rename, nothing else");
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    waitForSave(sessionOf(stick), controller, false);
    assert(controller.rows()->rowCount() == 0 && "nothing left after the save");
    const auto parent = testing::sqlRows(stick.db, "SELECT f.title, (SELECT count(*) FROM PlaylistEntity e WHERE "
                                                   "e.listId = p.id) FROM Playlist p JOIN Playlist f ON f.id = "
                                                   "p.parentListId WHERE p.title = 'T73 New';");
    assert(parent.size() == 1 && parent[0][0] == "T73 Folder" && parent[0][1] == "0");
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'Old Folder';") == 0);
    std::cout << "folder: a folder renamed with an empty playlist in it is the folder's rename alone, saved OK\n";
}

// #99 on the hardware round's bytes: the record at 40 as Seabass/1.0 wrote
// it on the stick, read by this code, with one change: "T73 Delete Me"
// under the id export 128 gives "T73 Renamed", which is how rekordbox
// reused id 2 in the round (a deleted playlist's id given to a new,
// unrelated one). Both hold tracks and share none, and Engine (as before
// save 1) holds "T73 Delete Me" as recorded: the page lists the 24 rows of
// R3b-proposal-final.txt, never a rename, the old playlist's delete under
// the plan's own key and "T73 Renamed"'s create under the id.
//   all:  saved as listed: Engine and the record as rekordbox has it, no
//         "T73 Delete Me" in either, nothing left to offer.
//   kept: saved with the old playlist's delete and the whole Membership
//         section unticked: Engine keeps "T73 Delete Me" (B05 and B06
//         removed as tracks); the record holds "T73 Renamed" with none of
//         the old playlist's tracks, and no "T73 Delete Me"; the next
//         analysis lists it as Engine's own, nothing else of it. rekordbox
//         then puts B07 into "T73 Renamed": the add is offered, ticked.
// Both: every key in the record of the file's grammar, as Seabass 1.0.1
// reads it (rekordbox_baseline.hpp, unchanged since).
void testReusedId()
{
    for (const bool keepOld : {false, true}) {
        const std::string which = keepOld ? "kept" : "all";
        const auto stick = makeStick("t73_reused_" + which, "m-before-R3.db", "rekordbox-baseline-export40.tsv.gz");
        std::string error;
        auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
        assert(record && error.empty() && "the record Seabass/1.0 wrote reads");
        std::uint32_t renamedId = 0;
        {
            seabass::infrastructure::rekordbox::PdbRowWriter pdb(
                pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
            for (const auto &node : pdb.playlistTree()) {
                if (node.name == "T73 Renamed" && node.parentId == 0) {
                    renamedId = node.id;
                }
            }
        }
        assert(renamedId != 0);
        assert(!record->findPlaylist(renamedId) && "export 128 gave \"T73 Renamed\" an id the record does not know");
        d::BaselinePlaylist *old = nullptr;
        for (auto &playlist : record->playlists) {
            if (playlist.path == "T73 Delete Me") {
                old = &playlist;
            }
        }
        assert(old && old->members.size() == 2);
        old->id = renamedId;
        assert(seabass::infrastructure::local::writeRekordboxBaseline(stick.root, *record, [](const std::string &) {},
                                                                        &error));
        const std::string oldKey = "reused:" + std::to_string(renamedId) + ":T73 Delete Me";
        const std::string newKey = "playlist:" + std::to_string(renamedId);

        RekordboxExportSyncController controller;
        analyze(controller, stick);
        assertGoldenProposal(controller);
        int del = -1;
        int create = -1;
        const auto &rows = controller.rows()->rows();
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const std::string what = describe(rows[i]);
            if (what == "delete playlist T73 Delete Me (2)") {
                del = static_cast<int>(i);
                assert(rows[i].header.key == oldKey);
            } else if (what == "create playlist T73 Renamed") {
                create = static_cast<int>(i);
                assert(rows[i].header.key == newKey);
            }
        }
        assert(del >= 0 && create >= 0);
        if (keepOld) {
            controller.setSectionIncluded(QStringLiteral("membership"), false);
            controller.setIncluded(del, false);
            assert(!controller.rows()->rows()[static_cast<std::size_t>(del)].included);
            assert(controller.rows()->rows()[static_cast<std::size_t>(create)].included);
        }
        seabass::testing::stageLeavingOut(controller);
        assert(controller.errorMessage().isEmpty());
        waitForSave(sessionOf(stick), controller, false);

        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Delete Me';")
               == (keepOld ? 1 : 0));
        const auto renamed = testing::sqlRows(stick.db, "SELECT (SELECT count(*) FROM PlaylistEntity e WHERE e.listId "
                                                        "= p.id) FROM Playlist p WHERE p.title = 'T73 Renamed';");
        assert(renamed.size() == 1 && renamed[0][0] == (keepOld ? "0" : "5"));

        const auto after = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
        assert(after && error.empty());
        assert(after->pdbSequence == 128);
        const auto *now = after->findPlaylist(renamedId);
        assert(now && now->path == "T73 Renamed");
        assert(now->members.size() == (keepOld ? 0u : 5u));
        for (const auto &member : now->members) {
            assert(member.find("t73-b05") == std::string::npos && member.find("t73-b06") == std::string::npos);
        }
        assert(!after->findPlaylistByPath("T73 Delete Me") && "the old playlist is in no record");
        for (const auto &[key, state] : after->declined) {
            if (!d::parseItemKey(key)) {
                std::cerr << "FAIL: the record holds \"" << key << "\"\n";
            }
            assert(d::parseItemKey(key) && "of the file's grammar");
        }
        std::cout << "  " << which << ": record at 128, " << after->declined.size() << " declined\n";

        if (!keepOld) {
            assert(controller.rows()->rowCount() == 0 && "nothing left after the save");
            std::cout << "reused all: a reused id saved as listed, the record rekordbox's OK\n";
            continue;
        }
        // The next analysis: "T73 Delete Me" is Engine's own; nothing
        // under either key, no conflict.
        bool enginesOwn = false;
        for (const Row &row : controller.rows()->rows()) {
            std::cout << "  then lists: " << row.kind.toStdString() << " " << describe(row) << "\n";
            assert(row.header.key != oldKey && row.header.key != newKey);
            assert(row.section != Section::Conflicts);
            enginesOwn = enginesOwn
                || (row.section == Section::EngineOnlyPlaylists && row.title == QStringLiteral("T73 Delete Me"));
        }
        assert(enginesOwn && "left on Engine, Engine's own playlist");

        // rekordbox puts B07 into "T73 Renamed".
        const d::BaselineTrack *b07 = nullptr;
        for (const auto &track : after->tracks) {
            if (track.pathKey.find("t73-b07") != std::string::npos) {
                b07 = &track;
            }
        }
        assert(b07 && b07->pdbId != 0);
        {
            seabass::infrastructure::rekordbox::PdbRowWriter pdb(
                pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
            assert(pdb.appendPlaylistEntries(renamedId, {b07->pdbId}) == 1);
            assert(pdb.commit());
        }
        analyze(controller, stick);
        bool offered = false;
        for (const Row &row : controller.rows()->rows()) {
            if (row.header.key != "member:" + std::to_string(renamedId) + ":" + b07->pathKey) {
                continue;
            }
            std::cout << "  B07 added in rekordbox: " << describe(row) << ": " << row.header.reasonText << "\n";
            assert(row.header.reasonText.find("took this track out") == std::string::npos);
            offered = offered || (row.included && describe(row).rfind("put into T73 Renamed: ", 0) == 0);
        }
        assert(offered && "the add is offered, ticked");
        std::cout << "reused kept: the old playlist left on Engine as its own, a later add offered OK\n";
    }
}

// #99, the staging order on the hardware round's bytes: the old playlist
// of a reused id sits in a folder rekordbox renamed in the same export.
// The stick as the players left it (export 128, the record at 128), then:
// rekordbox renames "T73 Folder" to "T73 Folder 2" and makes "T73 Fresh"
// holding B07; the record and Engine hold "T73 Folder/T73 Old" with B01
// under the id rekordbox gave "T73 Fresh". The page stages the old
// playlist's delete directly before "T73 Fresh"'s create, so before the
// folder's rename: it names the playlist where Engine has it then, "T73
// Folder/T73 Old". The save lands whole, and nothing is left to offer.
void testReusedInRenamedFolder()
{
    const auto stick = makeStick("t73_reused_renamed", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    std::string error;
    auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(record && error.empty());
    const d::BaselineTrack *b01 = nullptr;
    const d::BaselineTrack *b07 = nullptr;
    for (const auto &track : record->tracks) {
        if (track.pathKey.find("t73-b01") != std::string::npos) {
            b01 = &track;
        } else if (track.pathKey.find("t73-b07") != std::string::npos) {
            b07 = &track;
        }
    }
    assert(b01 && b07 && b01->pdbId && b07->pdbId);
    std::uint32_t folderId = 0;
    std::uint32_t freshId = 0;
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        for (const auto &node : pdb.playlistTree()) {
            if (node.name == "T73 Folder" && node.isFolder) {
                folderId = node.id;
            }
        }
        assert(folderId != 0);
        assert(pdb.renamePlaylist(folderId, "T73 Folder 2"));
        freshId = pdb.createPlaylist(0, "T73 Fresh", false);
        assert(pdb.appendPlaylistEntries(freshId, {b07->pdbId}) == 1);
        // Every track rated anew: one Engine change each, so the save
        // has the 15 and more Engine changes that take a scratch copy of
        // m.db (bulk_write_strategy.cpp), the old playlist's delete first.
        for (const auto &track : record->tracks) {
            assert(pdb.setTrackRating(track.pdbId, track.rating == 5 ? 3 : 5));
        }
        assert(pdb.commit());
    }
    assert(!record->findPlaylist(freshId));
    record->playlists.push_back(d::BaselinePlaylist{freshId, folderId, false, "T73 Folder/T73 Old", {b01->pathKey}});
    assert(seabass::infrastructure::local::writeRekordboxBaseline(stick.root, *record, [](const std::string &) {},
                                                                    &error));
    const std::string enginePath = pathToUtf8(stick.engine);
    assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"T73 Folder", "T73 Old"}) > 0);
    assert(seabass::infrastructure::engine::addToEnginePlaylistById(enginePath, seabass::infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{"T73 Folder", "T73 Old"}),
                                                                trackIdOf(stick, "B01")));

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    const std::string reusedKey = "reused:" + std::to_string(freshId) + ":T73 Folder/T73 Old";
    const auto got = listed(controller);
    for (const auto &row : got) {
        std::cout << "  lists: " << row << "\n";
    }
    std::multiset<std::string> want{
        "[x] rename T73 Folder to T73 Folder 2",
        "[x] delete playlist T73 Folder 2/T73 Old (1)",
        "[x] create playlist T73 Fresh",
        "[x] put into T73 Fresh: " + b07->pathKey + " after (first)",
    };
    for (const auto &track : record->tracks) {
        want.insert("[x] rating to Engine DJ " + track.pathKey + ": " + std::to_string(track.rating == 5 ? 3 : 5));
    }
    assert(record->tracks.size() >= 11 && "with the four playlist rows, 15 Engine changes");
    assert(sameList(want, got));
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    int deleteAt = -1;
    int createAt = -1;
    int renameAt = -1;
    const auto &pending = session->pendingChanges();
    for (std::size_t i = 0; i < pending.size(); ++i) {
        const QStringList keys = pending[i]->unitKeys();
        std::cout << "    staged " << i << ": " << pending[i]->description().toStdString() << "\n";
        if (keys.contains(QString::fromStdString(reusedKey))) {
            deleteAt = static_cast<int>(i);
        } else if (keys.contains(QStringLiteral("playlist:%1").arg(freshId)) && createAt < 0) {
            createAt = static_cast<int>(i);
        } else if (keys.contains(QStringLiteral("playlist:%1").arg(folderId)) && renameAt < 0) {
            renameAt = static_cast<int>(i);
        }
    }
    assert(deleteAt >= 0 && createAt == deleteAt + 1 && "the old playlist's delete directly before the create");
    assert(renameAt > createAt && "both before the folder's rename");
    assert(deleteAt == 0 && "the old playlist's delete is the save's first write");
    const fs::path operationLog = seabass::infrastructure::paths::stickOperationLog(stick.root);
    const std::string logBefore = fs::exists(operationLog) ? fileBytes(operationLog) : std::string();
    waitForSave(session, controller, false);
    // The page's save, opened by that delete: through a scratch copy of
    // m.db for its 15 and more Engine changes, and its backups filed under
    // the page, not under Browse's playlist delete.
    {
        const std::string log =
            fileBytes(operationLog).substr(logBefore.size());
        const bool scratch = log.find(": applying up to") != std::string::npos
            && log.find("to a local scratch copy first") != std::string::npos;
        if (!scratch) {
            std::cerr << "FAIL: the save did not go through a scratch copy of m.db\n";
        }
        assert(scratch);
        assert(!session->lastSaveBackups().empty());
        for (const auto &backup : session->lastSaveBackups()) {
            std::cout << "    backup record " << backup.id.toStdString() << "\n";
            // Its label after the timestamp, and maybe "-1" after it: a
            // name is never made twice, so a record in the same second as
            // one gone gets a suffix.
            static const QRegularExpression filed(QStringLiteral("^\\d{8}T\\d{6}-rekordbox-export-sync(-\\d+)?$"));
            if (!filed.match(backup.id).hasMatch()) {
                std::cerr << "FAIL: the save's backup is filed as " << backup.id.toStdString() << "\n";
            }
            assert(filed.match(backup.id).hasMatch());
        }
    }
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Old';") == 0);
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Folder 2';") == 1);
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM PlaylistEntity e JOIN Playlist p ON p.id = e.listId "
                                        "WHERE p.title = 'T73 Fresh';")
           == 1);
    const auto after = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(after && error.empty());
    assert(after->findPlaylist(freshId) && after->findPlaylist(freshId)->path == "T73 Fresh");
    assert(!after->findPlaylistByPath("T73 Folder/T73 Old") && !after->findPlaylistByPath("T73 Folder 2/T73 Old"));
    for (const Row &row : controller.rows()->rows()) {
        std::cerr << "  then lists: " << describe(row) << "\n";
    }
    assert(controller.rows()->rowCount() == 0 && "nothing left after the save");
    std::cout << "reusedrenamed: the old playlist deleted before its folder's rename, the save whole OK\n";
}

// #127: rekordbox renames a folder and makes a new playlist inside it in
// the same export. The stick as the players left it (export 128, the
// record at 128), then: "T73 Folder" renamed to "T73 Folder 2", and "T73
// Folder 2/T73 Inner" made holding B07. The page lists the folder's rename
// and the new playlist's create, both ticked, and stages the rename first:
// the create needs the folder at its new name. Saved, Engine has one "T73
// Folder 2" holding "T73 New" and "T73 Inner" (B07), no "T73 Folder", and
// nothing is left to offer.
void testCreateInRenamedFolder()
{
    const auto stick = makeStick("t73_renamedparent", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    std::string error;
    const auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(record && error.empty());
    const d::BaselineTrack *b07 = nullptr;
    for (const auto &track : record->tracks) {
        if (track.pathKey.find("t73-b07") != std::string::npos) {
            b07 = &track;
        }
    }
    assert(b07 && b07->pdbId);
    std::uint32_t folderId = 0;
    std::uint32_t innerId = 0;
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        for (const auto &node : pdb.playlistTree()) {
            if (node.name == "T73 Folder" && node.isFolder) {
                folderId = node.id;
            }
        }
        assert(folderId != 0);
        assert(pdb.renamePlaylist(folderId, "T73 Folder 2"));
        innerId = pdb.createPlaylist(folderId, "T73 Inner", false);
        assert(innerId != 0);
        assert(pdb.appendPlaylistEntries(innerId, {b07->pdbId}) == 1);
        assert(pdb.commit());
    }

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    const auto got = listed(controller);
    for (const auto &row : got) {
        std::cout << "  lists: " << row << "\n";
    }
    const std::multiset<std::string> want{
        "[x] rename T73 Folder to T73 Folder 2",
        "[x] create playlist T73 Folder 2/T73 Inner",
        "[x] put into T73 Folder 2/T73 Inner: " + b07->pathKey + " after (first)",
    };
    assert(sameList(want, got));
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    int createAt = -1;
    int renameAt = -1;
    const auto &pending = session->pendingChanges();
    for (std::size_t i = 0; i < pending.size(); ++i) {
        const QStringList keys = pending[i]->unitKeys();
        std::cout << "    staged " << i << ": " << pending[i]->description().toStdString() << "\n";
        if (keys.contains(QStringLiteral("playlist:%1").arg(innerId)) && createAt < 0) {
            createAt = static_cast<int>(i);
        } else if (keys.contains(QStringLiteral("playlist:%1").arg(folderId)) && renameAt < 0) {
            renameAt = static_cast<int>(i);
        }
    }
    assert(createAt >= 0 && renameAt >= 0);
    if (renameAt > createAt) {
        std::cerr << "FAIL: the create of \"T73 Folder 2/T73 Inner\" is staged before the folder's rename\n";
    }
    waitForSave(session, controller, false);
    std::cout << "  saved: error \"" << controller.errorMessage().toStdString() << "\"\n";
    for (const auto &row : testing::sqlRows(stick.db, "SELECT p.id, p.title, p.parentListId FROM Playlist p ORDER BY p.id;")) {
        std::cout << "    Engine playlist " << row[0] << " \"" << row[1] << "\" in " << row[2] << "\n";
    }
    assert(renameAt < createAt && "the folder's rename before the create inside it");
    assert(controller.errorMessage().isEmpty());
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Folder';") == 0);
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Folder 2';") == 1);
    const auto children = testing::sqlRows(stick.db, "SELECT p.title, (SELECT count(*) FROM PlaylistEntity e WHERE "
                                                     "e.listId = p.id) FROM Playlist p JOIN Playlist f ON f.id = "
                                                     "p.parentListId WHERE f.title = 'T73 Folder 2' ORDER BY p.title;");
    assert(children.size() == 2 && children[0][0] == "T73 Inner" && children[0][1] == "1"
           && children[1][0] == "T73 New");
    const auto after = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(after && error.empty());
    assert(after->findPlaylist(innerId) && after->findPlaylist(innerId)->path == "T73 Folder 2/T73 Inner");
    for (const Row &row : controller.rows()->rows()) {
        std::cerr << "  then lists: " << describe(row) << "\n";
    }
    assert(controller.rows()->rowCount() == 0 && "nothing left after the save");
    std::cout << "renamedparent: a new playlist in a folder renamed in the same export, saved whole OK\n";
}

// #112: rekordbox renames a folder and deletes a playlist inside it in the
// same export; the DJ leaves the folder's rename out and keeps the delete.
// The stick as the players left it (export 128, the record at 128), then:
// "T73 Folder" renamed to "T73 Folder 2" and "T73 Folder/T73 New" deleted
// in export.pdb. The page lists both, ticked; the rename is unticked, the
// delete stays ticked (it does not need the rename). Saved: Engine still
// has "T73 Folder", without "T73 New", and no "T73 Folder 2"; the summary
// counts the delete as written, nothing skipped; the record has no "T73
// New" and keeps the folder at its old name, its rename declined. The next
// analysis lists nothing: the declined rename stays out, and "T73 New" is
// in neither library (never Engine's own).
void testDeleteUnderUntickedRename()
{
    const auto stick = makeStick("t73_deleteunderunticked", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    std::string error;
    const auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(record && error.empty());
    const d::BaselinePlaylist *recordedNew = record->findPlaylistByPath("T73 Folder/T73 New");
    assert(recordedNew && !recordedNew->folder && !recordedNew->members.empty());
    const std::uint32_t newId = recordedNew->id;
    std::uint32_t folderId = 0;
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        for (const auto &node : pdb.playlistTree()) {
            if (node.name == "T73 Folder" && node.isFolder) {
                folderId = node.id;
            }
        }
        assert(folderId != 0);
        assert(pdb.renamePlaylist(folderId, "T73 Folder 2"));
        assert(pdb.deletePlaylist(newId) > 0);
        assert(pdb.commit());
    }
    const auto engineNewMembers = testing::sqlScalar(stick.db, "SELECT count(*) FROM PlaylistEntity e JOIN Playlist p "
                                                               "ON p.id = e.listId WHERE p.title = 'T73 New';");
    assert(engineNewMembers > 0);
    const std::string deleteRow =
        "delete playlist T73 Folder 2/T73 New (" + std::to_string(engineNewMembers) + ")";

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    const auto got = listed(controller);
    for (const auto &row : got) {
        std::cout << "  lists: " << row << "\n";
    }
    const std::multiset<std::string> want{"[x] rename T73 Folder to T73 Folder 2", "[x] " + deleteRow};
    assert(sameList(want, got));
    int rename = -1;
    int del = -1;
    const auto &rows = controller.rows()->rows();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (describe(rows[i]) == "rename T73 Folder to T73 Folder 2") {
            rename = static_cast<int>(i);
        } else if (describe(rows[i]) == deleteRow) {
            del = static_cast<int>(i);
        }
    }
    assert(rename >= 0 && del >= 0);
    controller.setIncluded(rename, false);
    assert(!controller.rows()->rows()[static_cast<std::size_t>(rename)].included);
    assert(controller.rows()->rows()[static_cast<std::size_t>(del)].included && "the delete ticks apart");

    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    const auto &pending = session->pendingChanges();
    for (std::size_t i = 0; i < pending.size(); ++i) {
        std::cout << "    staged " << i << ": " << pending[i]->description().toStdString() << "\n";
    }
    const QVariantMap summary = waitForSave(session, controller, false);
    for (const auto &row : testing::sqlRows(stick.db, "SELECT p.id, p.title, p.parentListId FROM Playlist p ORDER BY p.id;")) {
        std::cout << "    Engine playlist " << row[0] << " \"" << row[1] << "\" in " << row[2] << "\n";
    }
    const auto newLeft = testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 New';");
    if (newLeft != 0 || summary.value("skipped").toInt() != 0) {
        std::cerr << "FAIL: the ticked delete of \"T73 Folder/T73 New\" was not made (" << newLeft
                  << " left in Engine, " << summary.value("skipped").toInt() << " skipped)\n";
    }
    assert(newLeft == 0);
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Folder';") == 1);
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Folder 2';") == 0);
    assert(summary.value("skipped").toInt() == 0);
    assert(summary.value("written").toInt() == summary.value("total").toInt());
    assert(summary.value("total").toInt() >= 1);

    const auto after = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(after && error.empty());
    assert(!after->findPlaylist(newId) && !after->findPlaylistByPath("T73 Folder/T73 New")
           && !after->findPlaylistByPath("T73 Folder 2/T73 New") && "the record holds what was applied");
    assert(after->findPlaylist(folderId) && after->findPlaylist(folderId)->path == "T73 Folder"
           && "the folder's rename was left out");

    // The next sync: nothing of "T73 New", nothing at all.
    for (const Row &row : controller.rows()->rows()) {
        std::cout << "  then lists: " << row.kind.toStdString() << " " << describe(row) << " \""
                  << row.title.toStdString() << "\"\n";
        assert(describe(row).find("T73 New") == std::string::npos);
        assert(row.title.toStdString().find("T73 New") == std::string::npos);
    }
    assert(after->declined.count("playlist:" + std::to_string(folderId)) == 1 && "the rename left out is declined");
    assert(after->declined.count("playlist:" + std::to_string(newId)) == 0);
    assert(controller.rows()->rowCount() == 0 && "the declined rename stays out, nothing else is left");
    std::cout << "deleteunderunticked: a ticked delete under a folder whose rename is left out is made OK\n";
}

// #112 with chained renames (review): "T73 Folder/T73 Sub" holds "T73
// Deep" (B01) in the record and in Engine. rekordbox renames "T73 Folder"
// to "T73 Folder 2" and "T73 Sub" to "T73 Sub 2", and deletes "T73 Deep".
// The Sub's rename depends on the folder's; the delete on neither. Saved
// as `untick` says: nothing left out (Deep deleted at "T73 Folder 2/T73
// Sub 2/T73 Deep"), the Sub's rename left out ("T73 Folder 2/T73 Sub/T73
// Deep"), or the folder's (its Sub's going with it: "T73 Folder/T73
// Sub/T73 Deep"). Each time Engine has no "T73 Deep" afterwards, nothing
// is skipped, and the record holds no "T73 Deep".
void testDeleteUnderChainedRenames()
{
    for (const std::string untick : {"", "sub", "folder"}) {
        std::cout << " left out: \"" << untick << "\"\n";
        const auto stick = makeStick("t73_deletechained" + untick, "m-after-R3d.db",
                                     "rekordbox-baseline-export128.tsv.gz");
        std::string error;
        auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
        assert(record && error.empty());
        std::string b01;
        for (const auto &track : record->tracks) {
            if (track.pathKey.find("t73-b01") != std::string::npos) {
                b01 = track.pathKey;
            }
        }
        assert(!b01.empty());
        std::uint32_t folderId = 0;
        std::uint32_t subId = 0;
        std::uint32_t highest = 0;
        {
            seabass::infrastructure::rekordbox::PdbRowWriter pdb(
                pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
            for (const auto &node : pdb.playlistTree()) {
                highest = std::max(highest, node.id);
                if (node.name == "T73 Folder" && node.isFolder) {
                    folderId = node.id;
                }
            }
            assert(folderId != 0);
            subId = pdb.createPlaylist(folderId, "T73 Sub 2", true);
            assert(subId != 0);
            assert(pdb.renamePlaylist(folderId, "T73 Folder 2"));
            assert(pdb.commit());
        }
        for (const auto &playlist : record->playlists) {
            highest = std::max(highest, playlist.id);
        }
        const std::uint32_t deepId = std::max(highest, subId) + 100;
        record->playlists.push_back(d::BaselinePlaylist{subId, folderId, true, "T73 Folder/T73 Sub", {}});
        record->playlists.push_back(
            d::BaselinePlaylist{deepId, subId, false, "T73 Folder/T73 Sub/T73 Deep", {b01}});
        assert(seabass::infrastructure::local::writeRekordboxBaseline(stick.root, *record, [](const std::string &) {},
                                                                        &error));
        const std::string enginePath = pathToUtf8(stick.engine);
        assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"T73 Folder", "T73 Sub"}) > 0);
        assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"T73 Folder", "T73 Sub", "T73 Deep"}) > 0);
        assert(seabass::infrastructure::engine::addToEnginePlaylistById(enginePath, seabass::infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{"T73 Folder", "T73 Sub", "T73 Deep"}),
                                                                    trackIdOf(stick, "B01")));

        RekordboxExportSyncController controller;
        analyze(controller, stick);
        const auto got = listed(controller);
        for (const auto &row : got) {
            std::cout << "  lists: " << row << "\n";
        }
        const std::multiset<std::string> want{"[x] rename T73 Folder to T73 Folder 2",
                                              "[x] rename T73 Folder 2/T73 Sub to T73 Folder 2/T73 Sub 2",
                                              "[x] delete playlist T73 Folder 2/T73 Sub 2/T73 Deep (1)"};
        assert(sameList(want, got));
        const auto &rows = controller.rows()->rows();
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const std::string what = describe(rows[i]);
            if ((untick == "folder" && what == "rename T73 Folder to T73 Folder 2")
                || (untick == "sub" && what == "rename T73 Folder 2/T73 Sub to T73 Folder 2/T73 Sub 2")) {
                controller.setIncluded(static_cast<int>(i), false);
            }
        }
        for (const Row &row : controller.rows()->rows()) {
            if (describe(row).rfind("delete", 0) == 0) {
                assert(row.included && "the delete ticks apart from both renames");
            }
        }
        seabass::testing::stageLeavingOut(controller);
        assert(controller.errorMessage().isEmpty());
        LibraryEditSession *session = sessionOf(stick);
        std::string staged;
        for (const auto &change : session->pendingChanges()) {
            std::cout << "    staged: " << change->description().toStdString() << "\n";
            staged += change->description().toStdString() + "\n";
        }
        const std::string at = untick.empty() ? "T73 Folder 2/T73 Sub 2/T73 Deep"
            : untick == "sub"                  ? "T73 Folder 2/T73 Sub/T73 Deep"
                                               : "T73 Folder/T73 Sub/T73 Deep";
        assert(staged.find("Delete the playlist \"" + at + "\"") != std::string::npos);
        const QVariantMap summary = waitForSave(session, controller, false);
        assert(summary.value("skipped").toInt() == 0);
        assert(summary.value("written").toInt() == summary.value("total").toInt());
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Deep';") == 0);
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Sub';")
               == (untick.empty() ? 0 : 1));
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Folder';")
               == (untick == "folder" ? 1 : 0));
        const auto after = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
        assert(after && error.empty());
        assert(!after->findPlaylist(deepId) && "the record holds what was applied");
    }
    std::cout << "deletechained: a delete under chained renames is made wherever Engine has it OK\n";
}

// #324: a top-level playlist titled "T73 Folder/T73 Top" (B01) beside the
// folder "T73 Folder", in the record and in Engine. rekordbox renames the
// folder to "T73 Folder 2" and deletes the playlist; both saved. The
// playlist is not inside the folder, so the folder's rename does not move
// it: the delete is made at "T73 Folder/T73 Top", Engine has it no more,
// and nothing is skipped.
const d::BaselineTrack *recordedTrack(const d::RekordboxBaseline &record, const std::string &name);
void testDeleteBesideRenamedFolder(bool withCreate)
{
    const auto stick = makeStick(withCreate ? "t73_deletebesiderenamedcreate" : "t73_deletebesiderenamed",
                                 "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    std::string error;
    auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(record && error.empty());
    std::string b01;
    for (const auto &track : record->tracks) {
        if (track.pathKey.find("t73-b01") != std::string::npos) {
            b01 = track.pathKey;
        }
    }
    assert(!b01.empty());
    const d::BaselineTrack *b07 = recordedTrack(*record, "b07");
    assert(b07);
    std::uint32_t folderId = 0;
    std::uint32_t highest = 0;
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        for (const auto &node : pdb.playlistTree()) {
            highest = std::max(highest, node.id);
            if (node.name == "T73 Folder" && node.isFolder) {
                folderId = node.id;
            }
        }
        assert(folderId != 0);
        assert(pdb.renamePlaylist(folderId, "T73 Folder 2"));
        if (withCreate) {
            // The new "T73 Folder 2/T73 Top" spells what the old top-level
            // playlist becomes if the folder's rename is wrongly applied.
            const std::uint32_t newId = pdb.createPlaylist(folderId, "T73 Top", false);
            assert(newId != 0);
            assert(pdb.appendPlaylistEntries(newId, {b07->pdbId}) == 1);
        }
        assert(pdb.commit());
    }
    for (const auto &playlist : record->playlists) {
        highest = std::max(highest, playlist.id);
    }
    const std::uint32_t topId = highest + 100;
    const std::string top = "T73 Folder/T73 Top";
    record->playlists.push_back(d::BaselinePlaylist{topId, 0, false, top, {b01}});
    assert(seabass::infrastructure::local::writeRekordboxBaseline(stick.root, *record, [](const std::string &) {},
                                                                    &error));
    const std::string enginePath = pathToUtf8(stick.engine);
    assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{top}, true) > 0);
    assert(seabass::infrastructure::engine::addToEnginePlaylistById(
        enginePath, seabass::infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{top}),
        trackIdOf(stick, "B01")));
    const std::string topTitle = "SELECT count(*) FROM Playlist WHERE title = 'T73 Folder/T73 Top';";
    assert(testing::sqlScalar(stick.db, topTitle) == 1);

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    const auto got = listed(controller);
    for (const auto &row : got) {
        std::cout << "  lists: " << row << "\n";
    }
    std::multiset<std::string> want{"[x] rename T73 Folder to T73 Folder 2",
                                    "[x] delete playlist T73 Folder/T73 Top (1)"};
    if (withCreate) {
        want.insert("[x] create playlist T73 Folder 2/T73 Top");
        want.insert("[x] put into T73 Folder 2/T73 Top: " + b07->pathKey + " after (first)");
    }
    assert(sameList(want, got));
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    std::string staged;
    for (const auto &change : session->pendingChanges()) {
        std::cout << "    staged: " << change->description().toStdString() << "\n";
        staged += change->description().toStdString() + "\n";
    }
    const QVariantMap summary = waitForSave(session, controller, false);
    const auto left = testing::sqlScalar(stick.db, topTitle);
    const auto made = testing::sqlScalar(
        stick.db, "SELECT count(*) FROM Playlist p JOIN Playlist f ON p.parentListId = f.id"
                  " WHERE p.title = 'T73 Top' AND f.title = 'T73 Folder 2';");
    if (withCreate && made != 1) {
        std::cerr << "FAIL: the new \"T73 Folder 2/T73 Top\" is gone (" << made << " in Engine)\n";
    }
    if (left != 0 || summary.value("skipped").toInt() != 0) {
        std::cerr << "FAIL: the delete of top-level \"" << top << "\" was not made (" << left << " left in Engine, "
                  << summary.value("skipped").toInt() << " skipped)\n";
    }
    assert(staged.find("Delete the playlist \"" + top + "\"") != std::string::npos);
    assert(left == 0);
    assert(summary.value("skipped").toInt() == 0);
    assert(summary.value("written").toInt() == summary.value("total").toInt());
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Folder 2';") == 1);
    if (withCreate) {
        assert(made == 1);
    }
    const auto after = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(after && error.empty());
    assert(!after->findPlaylist(topId) && "the record holds what was applied");
    std::cout << (withCreate ? "deletebesiderenamedcreate" : "deletebesiderenamed") << ": a top-level \"A/B\" is deleted where it is beside a renamed folder A OK\n";
}

// #128: a new playlist inside a folder under an open conflict. The stick
// as the players left it (export 128, the record at 128), then: "T73
// Folder" deleted in Engine DJ, and in rekordbox renamed to "T73 Folder
// 2", with "T73 Folder 2/T73 Inner" made holding B07. The folder's rename
// is a conflict ("Engine no longer has it"); the create of Inner and its
// track wait on it, unticked, and cannot be ticked while it is open.
// Answered "Create", they take their tick; that answer taken back, they
// wait again. Answered "Leave Engine without it" and saved: Engine has
// neither the folder nor Inner. The next analysis does not make them
// behind the DJ's back: Inner is a conflict of its own that says the
// folder would come with it, its create unticked.
const d::BaselineTrack *recordedTrack(const d::RekordboxBaseline &record, const std::string &name);
void testCreateInConflictedFolder()
{
    const auto stick = makeStick("t73_conflictedparent", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    std::string error;
    const auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(record && error.empty());
    const d::BaselineTrack *b07 = recordedTrack(*record, "b07");
    assert(b07 && b07->pdbId);
    std::uint32_t folderId = 0;
    std::uint32_t innerId = 0;
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        for (const auto &node : pdb.playlistTree()) {
            if (node.name == "T73 Folder" && node.isFolder) {
                folderId = node.id;
            }
        }
        assert(folderId != 0);
        assert(pdb.renamePlaylist(folderId, "T73 Folder 2"));
        innerId = pdb.createPlaylist(folderId, "T73 Inner", false);
        assert(innerId != 0);
        assert(pdb.appendPlaylistEntries(innerId, {b07->pdbId}) == 1);
        assert(pdb.commit());
    }
    const std::string enginePath = pathToUtf8(stick.engine);
    assert(seabass::infrastructure::engine::deleteEnginePlaylistById(enginePath, seabass::infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{"T73 Folder"})) > 0);
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title LIKE 'T73 Folder%';") == 0);

    const std::string folderKey = "playlist:" + std::to_string(folderId);
    const std::string innerKey = "playlist:" + std::to_string(innerId);
    const auto rowOf = [](RekordboxExportSyncController &page, const std::string &key, bool conflict) {
        const auto &rows = page.rows()->rows();
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].header.key == key && (rows[i].section == Section::Conflicts) == conflict) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const auto innerRowsTicked = [&](RekordboxExportSyncController &page) {
        int ticked = 0;
        int all = 0;
        for (const Row &row : page.rows()->rows()) {
            if (row.section == Section::Conflicts || !row.edit) {
                continue;
            }
            const std::string text = describe(row);
            if (text.find("T73 Inner") != std::string::npos) {
                ++all;
                ticked += row.included ? 1 : 0;
            }
        }
        assert(all == 2 && "the create of Inner and the put of B07 into it");
        return ticked;
    };

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    for (const auto &row : listed(controller)) {
        std::cout << "  lists: " << row << "\n";
    }
    const int folderConflict = rowOf(controller, folderKey, true);
    assert(folderConflict >= 0 && "the precondition: the folder's rename is a conflict");
    if (innerRowsTicked(controller) != 0) {
        std::cerr << "FAIL: the create of \"T73 Folder 2/T73 Inner\" is ticked under the folder's open conflict\n";
    }
    assert(innerRowsTicked(controller) == 0 && "held back while the conflict is open");
    const int innerCreate = rowOf(controller, innerKey, false);
    assert(innerCreate >= 0);
    controller.setIncluded(innerCreate, true);
    assert(innerRowsTicked(controller) == 0 && "cannot be ticked while the conflict is open");

    controller.resolveConflict(rowOf(controller, folderKey, true), true);
    assert(innerRowsTicked(controller) == 2 && "answered Create: they take their tick");
    controller.clearConflictResolution(rowOf(controller, folderKey, true));
    assert(innerRowsTicked(controller) == 0 && "the answer taken back: they wait again");

    controller.resolveAllConflicts(false);
    assert(innerRowsTicked(controller) == 0 && "answered Leave: they stay out");
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    for (const auto &change : session->pendingChanges()) {
        std::cout << "    staged: " << change->description().toStdString() << "\n";
        assert(!change->unitKeys().contains(QString::fromStdString(innerKey)) && "nothing of Inner staged");
    }
    waitForSave(session, controller, false);
    for (const auto &row : testing::sqlRows(stick.db, "SELECT p.id, p.title, p.parentListId FROM Playlist p ORDER BY p.id;")) {
        std::cout << "    Engine playlist " << row[0] << " \"" << row[1] << "\" in " << row[2] << "\n";
    }
    assert(controller.errorMessage().isEmpty());
    if (testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Folder 2';") != 0) {
        std::cerr << "FAIL: Engine got the folder the DJ said to leave out\n";
    }
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title LIKE 'T73 Folder%';") == 0);
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Inner';") == 0);

    // The next analysis: nothing ticked that would make the folder.
    for (const auto &row : listed(controller)) {
        std::cout << "  then lists: " << row << "\n";
    }
    for (const Row &row : controller.rows()->rows()) {
        if (row.included && row.edit) {
            if (const auto *create = std::get_if<d::PlaylistCreate>(&*row.edit)) {
                if (create->path.rfind("T73 Folder 2", 0) == 0) {
                    std::cerr << "FAIL: the next analysis ticks the create of " << create->path << "\n";
                }
                assert(create->path.rfind("T73 Folder 2", 0) != 0 && "never makes the folder left out");
            }
        }
    }
    const int innerConflict = rowOf(controller, innerKey, true);
    assert(innerConflict >= 0 && "Inner is a question of its own now");
    const Row &asked = controller.rows()->rows()[static_cast<std::size_t>(innerConflict)];
    std::cout << "  then asks: " << asked.header.reasonText << "\n";
    assert(asked.header.reasonText.find("does not have") != std::string::npos);
    std::cout << "conflictedparent: a new playlist inside a folder under an open conflict waits for its answer OK\n";
}

const d::BaselineTrack *recordedTrack(const d::RekordboxBaseline &record, const std::string &name)
{
    for (const auto &track : record.tracks) {
        if (track.pathKey.find("t73-" + name) != std::string::npos) {
            return &track;
        }
    }
    return nullptr;
}

// #127 with #99 (review of the fix): the create that pulls a folder's
// rename ahead comes before a reused id's pair. The stick as the players
// left it (export 128, the record at 128), then: rekordbox renames "T73
// Folder" to "T73 Folder 2" and makes "T73 Folder 2/T73 Inner" (empty);
// "T73 Other", a folder the record and Engine both have, gets "T73
// Other/T73 Fresh" holding B07, under the id the record and Engine hold
// "T73 Folder/T73 Old" with B01. Inner's create needs the rename, so the
// rename is staged before it; the old playlist's delete, which names it
// at "T73 Folder/T73 Old", goes before that rename all the same. Saved:
// no "T73 Old" anywhere, nothing left to offer.
void testReusedAfterPulledRename()
{
    const auto stick = makeStick("t73_reused_pulled", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    std::string error;
    auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(record && error.empty());
    const d::BaselineTrack *b01 = recordedTrack(*record, "b01");
    const d::BaselineTrack *b07 = recordedTrack(*record, "b07");
    assert(b01 && b07 && b01->pdbId && b07->pdbId);
    std::uint32_t folderId = 0;
    std::uint32_t otherId = 0;
    std::uint32_t innerId = 0;
    std::uint32_t freshId = 0;
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        for (const auto &node : pdb.playlistTree()) {
            if (node.name == "T73 Folder" && node.isFolder) {
                folderId = node.id;
            }
        }
        assert(folderId != 0);
        otherId = pdb.createPlaylist(0, "T73 Other", true);
        assert(pdb.renamePlaylist(folderId, "T73 Folder 2"));
        innerId = pdb.createPlaylist(folderId, "T73 Inner", false);
        freshId = pdb.createPlaylist(otherId, "T73 Fresh", false);
        assert(otherId && innerId && freshId);
        assert(pdb.appendPlaylistEntries(freshId, {b07->pdbId}) == 1);
        assert(pdb.commit());
    }
    record->playlists.push_back(d::BaselinePlaylist{otherId, 0, true, "T73 Other", {}});
    record->playlists.push_back(d::BaselinePlaylist{freshId, folderId, false, "T73 Folder/T73 Old", {b01->pathKey}});
    assert(seabass::infrastructure::local::writeRekordboxBaseline(stick.root, *record, [](const std::string &) {},
                                                                    &error));
    const std::string enginePath = pathToUtf8(stick.engine);
    assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"T73 Other"}) > 0);
    assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"T73 Folder", "T73 Old"}) > 0);
    assert(seabass::infrastructure::engine::addToEnginePlaylistById(enginePath, seabass::infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{"T73 Folder", "T73 Old"}),
                                                                trackIdOf(stick, "B01")));

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    const auto got = listed(controller);
    for (const auto &row : got) {
        std::cout << "  lists: " << row << "\n";
    }
    const std::multiset<std::string> want{
        "[x] rename T73 Folder to T73 Folder 2",
        "[x] create playlist T73 Folder 2/T73 Inner",
        "[x] delete playlist T73 Folder 2/T73 Old (1)",
        "[x] create playlist T73 Other/T73 Fresh",
        "[x] put into T73 Other/T73 Fresh: " + b07->pathKey + " after (first)",
    };
    assert(sameList(want, got));
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    const std::string reusedKey = "reused:" + std::to_string(freshId) + ":T73 Folder/T73 Old";
    int deleteAt = -1;
    int renameAt = -1;
    int innerAt = -1;
    int freshAt = -1;
    const auto &pending = session->pendingChanges();
    for (std::size_t i = 0; i < pending.size(); ++i) {
        const QStringList keys = pending[i]->unitKeys();
        std::cout << "    staged " << i << ": " << pending[i]->description().toStdString() << "\n";
        const int at = static_cast<int>(i);
        if (keys.contains(QString::fromStdString(reusedKey))) {
            deleteAt = at;
        } else if (keys.contains(QStringLiteral("playlist:%1").arg(innerId)) && innerAt < 0) {
            innerAt = at;
        } else if (keys.contains(QStringLiteral("playlist:%1").arg(freshId)) && freshAt < 0) {
            freshAt = at;
        } else if (keys.contains(QStringLiteral("playlist:%1").arg(folderId)) && renameAt < 0) {
            renameAt = at;
        }
    }
    assert(deleteAt >= 0 && renameAt >= 0 && innerAt >= 0 && freshAt >= 0);
    assert(renameAt < innerAt && innerAt < freshAt && "the precondition: Inner's create pulls the rename ahead");
    if (deleteAt > renameAt) {
        std::cerr << "FAIL: the old playlist's delete is staged after the rename Inner pulled ahead\n";
    }
    waitForSave(session, controller, false);
    for (const auto &row : testing::sqlRows(stick.db, "SELECT p.id, p.title, p.parentListId FROM Playlist p ORDER BY p.id;")) {
        std::cout << "    Engine playlist " << row[0] << " \"" << row[1] << "\" in " << row[2] << "\n";
    }
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Old';") == 0);
    assert(deleteAt < renameAt && deleteAt < freshAt);
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM PlaylistEntity e JOIN Playlist p ON p.id = e.listId "
                                        "WHERE p.title = 'T73 Fresh';")
           == 1);
    const auto after = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(after && error.empty());
    assert(after->findPlaylist(freshId) && after->findPlaylist(freshId)->path == "T73 Other/T73 Fresh");
    for (const Row &row : controller.rows()->rows()) {
        std::cerr << "  then lists: " << describe(row) << "\n";
    }
    assert(controller.rows()->rowCount() == 0 && "nothing left after the save");
    std::cout << "reusedpulled: a reused id's delete before a rename a create pulled ahead, the save whole OK\n";
}

// #137's stick: the record and Engine as if "T73 Order" had sat in a folder
// "T73 Old Home" (an id export.pdb does not have, so rekordbox deleted the
// folder) and rekordbox had moved it out to the top level. With `moved`
// false, "T73 Order" stays where it is and the folder is empty in the
// record. Gives the folder's id and "T73 Order"'s.
std::pair<std::uint32_t, std::uint32_t> recordOldHome(const testing::EngineChangeStick &stick, bool moved)
{
    std::string error;
    auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(record && error.empty());
    std::uint32_t highest = 0;
    d::BaselinePlaylist *order = nullptr;
    for (auto &playlist : record->playlists) {
        highest = std::max(highest, playlist.id);
        if (playlist.path == "T73 Order") {
            order = &playlist;
        }
    }
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        for (const auto &node : pdb.playlistTree()) {
            highest = std::max(highest, node.id);
        }
    }
    assert(order && !order->folder);
    const std::uint32_t orderId = order->id;
    const std::uint32_t homeId = highest + 100;
    const std::string enginePath = pathToUtf8(stick.engine);
    assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"T73 Old Home"}) > 0);
    if (moved) {
        order->path = "T73 Old Home/T73 Order";
        order->parentId = homeId;
        assert(seabass::infrastructure::engine::renameEnginePlaylistById(enginePath, seabass::infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{"T73 Order"}), std::vector<std::string>{"T73 Old Home", "T73 Order"}));
    }
    record->playlists.push_back(d::BaselinePlaylist{homeId, 0, true, "T73 Old Home", {}});
    assert(seabass::infrastructure::local::writeRekordboxBaseline(stick.root, *record, [](const std::string &) {},
                                                                    &error));
    return {homeId, orderId};
}

std::string engineMembersOf(const testing::EngineChangeStick &stick, const std::string &title)
{
    std::string out;
    for (const auto &row : testing::sqlRows(stick.db, "SELECT e.trackId FROM PlaylistEntity e JOIN Playlist p ON p.id "
                                                      "= e.listId WHERE p.title = '"
                                                          + title + "' ORDER BY e.id;")) {
        out += row[0] + " ";
    }
    return out;
}

// #137: rekordbox moved "T73 Order" out of the folder "T73 Old Home" and
// deleted the folder; the DJ unticks the move. Engine's delete of a folder
// takes everything below it, so the folder's delete goes with the move:
// unticked with it, neither applied nor declined. Saved: Engine still has
// "T73 Old Home/T73 Order" with its tracks; the record keeps the folder,
// and "T73 Order" where Engine has it, its move declined. At the next
// analysis the move stays declined, and the folder's delete, which
// depends on it, is shown held back (no tick), naming the move it waits
// on; the record keeps the folder as before.
void testFolderDeleteWithUntickedMoveOut()
{
    const auto stick = makeStick("t73_foldermovedout", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    const auto [homeId, orderId] = recordOldHome(stick, true);
    const std::string orderBefore = engineMembersOf(stick, "T73 Order");
    assert(!orderBefore.empty());

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    const auto got = listed(controller);
    for (const auto &row : got) {
        std::cout << "  lists: " << row << "\n";
    }
    const std::multiset<std::string> want{"[x] rename T73 Old Home/T73 Order to T73 Order",
                                          "[x] delete folder T73 Old Home (0)"};
    assert(sameList(want, got));
    int move = -1;
    int del = -1;
    const auto &rows = controller.rows()->rows();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (describe(rows[i]) == "rename T73 Old Home/T73 Order to T73 Order") {
            move = static_cast<int>(i);
        } else if (describe(rows[i]) == "delete folder T73 Old Home (0)") {
            del = static_cast<int>(i);
        }
    }
    assert(move >= 0 && del >= 0);
    controller.setIncluded(move, false);
    const bool delTicked = controller.rows()->rows()[static_cast<std::size_t>(del)].included;
    if (delTicked) {
        std::cerr << "FAIL: unticking the move out of \"T73 Old Home\" leaves the folder's delete ticked\n";
    }

    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    for (std::size_t i = 0; i < session->pendingChanges().size(); ++i) {
        std::cout << "    staged " << i << ": " << session->pendingChanges()[i]->description().toStdString() << "\n";
    }
    waitForSave(session, controller, false);
    for (const auto &row : testing::sqlRows(stick.db, "SELECT p.id, p.title, p.parentListId FROM Playlist p ORDER BY p.id;")) {
        std::cout << "    Engine playlist " << row[0] << " \"" << row[1] << "\" in " << row[2] << "\n";
    }
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Order';") == 1
           && "the playlist whose move was left out survives");
    assert(engineMembersOf(stick, "T73 Order") == orderBefore);
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist p JOIN Playlist f ON f.id = p.parentListId "
                                        "WHERE p.title = 'T73 Order' AND f.title = 'T73 Old Home';")
           == 1);
    assert(!delTicked);

    std::string error;
    const auto after = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(after && error.empty());
    assert(after->findPlaylist(homeId) && after->findPlaylist(homeId)->path == "T73 Old Home");
    assert(after->findPlaylist(orderId) && after->findPlaylist(orderId)->path == "T73 Old Home/T73 Order");
    assert(after->declined.count("playlist:" + std::to_string(orderId)) == 1 && "the move left out is declined");
    assert(after->declined.count("playlist:" + std::to_string(homeId)) == 0 && "the folder's delete is not declined");
    // The next analysis: the move stays declined, and the folder's delete
    // is shown held back, naming the move it waits on, and cannot be
    // ticked.
    int held = -1;
    const auto &then = controller.rows()->rows();
    for (std::size_t i = 0; i < then.size(); ++i) {
        std::cout << "  then lists: " << describe(then[i]) << ": " << then[i].header.reasonText << "\n";
        assert(describe(then[i]).find("rename") == std::string::npos && "the move stays declined");
        if (then[i].section == Section::Conflicts && then[i].header.key == "playlist:" + std::to_string(homeId)) {
            held = static_cast<int>(i);
        }
    }
    assert(held >= 0 && "the folder's delete is shown held");
    assert(then[static_cast<std::size_t>(held)].header.reasonText.find("\"T73 Old Home/T73 Order\"")
           != std::string::npos);
    assert(!then[static_cast<std::size_t>(held)].included);
    controller.setIncluded(held, true);
    assert(!controller.rows()->rows()[static_cast<std::size_t>(held)].included && "a held row cannot be ticked");
    for (const Row &row : controller.rows()->rows()) {
        assert(!row.included && "nothing to write");
    }
    std::cout << "foldermovedout: a folder's delete waits for the move out of it OK\n";
}

// #137: rekordbox deleted the folder "T73 Old Home", and Engine's copy
// holds "T73 Mine", a playlist made on the player that rekordbox never
// had. The delete would take it along: the page refuses it, naming "T73
// Mine", and stages no delete. Then the save's own check: the stick
// analysed with the folder empty (a plain, ticked delete), "T73 Mine" made
// in it after the stage; the save refuses the folder's delete, names
// "T73 Mine", and Engine keeps both.
void testFolderDeleteHoldingEngineOwn()
{
    {
        const auto stick = makeStick("t73_folderholdsown", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        const auto ids = recordOldHome(stick, false);
        const std::uint32_t homeId = ids.first;
        const std::string enginePath = pathToUtf8(stick.engine);
        assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"T73 Old Home", "T73 Mine"}) > 0);
        assert(seabass::infrastructure::engine::addToEnginePlaylistById(enginePath, seabass::infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{"T73 Old Home", "T73 Mine"}),
                                                                    trackIdOf(stick, "B01")));
        RekordboxExportSyncController controller;
        analyze(controller, stick);
        bool refused = false;
        for (const Row &row : controller.rows()->rows()) {
            std::cout << "  lists: " << (row.included ? "[x] " : "[ ] ") << describe(row) << ": "
                      << row.header.reasonText << "\n";
            if (row.edit) {
                if (const auto *del = std::get_if<d::PlaylistDelete>(&*row.edit)) {
                    if (row.included && del->path == "T73 Old Home") {
                        std::cerr << "FAIL: the delete of \"T73 Old Home\" is offered ticked\n";
                    }
                    assert(!(row.included && del->path == "T73 Old Home"));
                }
            }
            if (row.section == Section::Conflicts && row.header.key == "playlist:" + std::to_string(homeId)
                && row.header.reasonText.find("\"T73 Old Home/T73 Mine\"") != std::string::npos) {
                refused = true;
            }
        }
        assert(refused && "a refusal names what the folder holds");
        seabass::testing::stageLeavingOut(controller);
        LibraryEditSession *session = sessionOf(stick);
        for (const auto &change : session->pendingChanges()) {
            assert(change->description().indexOf(QStringLiteral("Delete")) < 0);
        }
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Mine';") == 1);
    }
    {
        const auto stick = makeStick("t73_folderholdsown_late", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        recordOldHome(stick, false);
        // A change of its own staged with it: rekordbox renamed "T73
        // Renamed" to "T73 Renamed 2". Staged before the delete, it lands
        // first, and goes back with the rest when the delete is refused.
        {
            seabass::infrastructure::rekordbox::PdbRowWriter pdb(
                pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
            std::uint32_t renamedId = 0;
            for (const auto &node : pdb.playlistTree()) {
                if (node.name == "T73 Renamed") {
                    renamedId = node.id;
                }
            }
            assert(renamedId != 0);
            assert(pdb.renamePlaylist(renamedId, "T73 Renamed 2"));
            assert(pdb.commit());
        }
        const std::string recordBefore = fileBytes(recordOf(stick));
        RekordboxExportSyncController controller;
        analyze(controller, stick);
        const std::multiset<std::string> want{"[x] delete folder T73 Old Home (0)",
                                              "[x] rename T73 Renamed to T73 Renamed 2"};
        const auto got = listed(controller);
        for (const auto &row : got) {
            std::cout << "  lists: " << row << "\n";
        }
        assert(sameList(want, got));
        seabass::testing::stageLeavingOut(controller);
        assert(controller.errorMessage().isEmpty());
        LibraryEditSession *session = sessionOf(stick);
        // Made after the analysis: what the plan could not see.
        const std::string enginePath = pathToUtf8(stick.engine);
        assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"T73 Old Home", "T73 Mine"}) > 0);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        assert(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }) && "the save finished");
        waitUntilIdle(controller);
        const QString saveError = finished.takeFirst().at(0).toMap().value("error").toString();
        std::cout << "  save: error \"" << saveError.toStdString() << "\"\n";
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Mine';") == 1
               && "the save leaves what the folder holds");
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Old Home';") == 1);
        assert(saveError.contains(QStringLiteral("T73 Mine")));
        // The whole save went back: the rename staged before the delete
        // too, and the record is as it was.
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Renamed';") == 1
               && "the rename staged with it went back");
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Renamed 2';") == 0);
        assert(fileBytes(recordOf(stick)) == recordBefore && "the record is unchanged");
    }
    std::cout << "folderholdsown: a folder's delete never takes what Engine's copy holds of its own OK\n";
}

// #126 on the page, saved: the record at 40 with "T73 Delete Me" under the
// id export 128 gives "T73 Renamed" (as in testReusedId), and Engine
// already has "T73 Renamed" (made on the player, empty): no create, "T73
// Delete Me"'s delete under the plan's own key, ticked, and its tracks put
// into Engine's "T73 Renamed". Saved as listed: Engine and the record
// without "T73 Delete Me", and the next analysis offers nothing of it.
// (rekordbox spelling the path twice is rekordbox_export_sync_controller_
// test's case 13: export.pdb's writer here refuses a name a level has.)
void testReusedAtAPathEngineHas()
{
    const auto stick = makeStick("t73_reused_path", "m-before-R3.db", "rekordbox-baseline-export40.tsv.gz");
    std::string error;
    auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(record && error.empty());
    std::uint32_t renamedId = 0;
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        for (const auto &node : pdb.playlistTree()) {
            if (node.name == "T73 Renamed" && node.parentId == 0) {
                renamedId = node.id;
            }
        }
    }
    assert(renamedId != 0);
    for (auto &playlist : record->playlists) {
        if (playlist.path == "T73 Delete Me") {
            playlist.id = renamedId;
        }
    }
    assert(seabass::infrastructure::local::writeRekordboxBaseline(stick.root, *record, [](const std::string &) {},
                                                                    &error));
    assert(seabass::infrastructure::engine::createEnginePlaylist(pathToUtf8(stick.engine), std::vector<std::string>{"T73 Renamed"}) > 0);
    const std::string oldKey = "reused:" + std::to_string(renamedId) + ":T73 Delete Me";

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    bool deleteListed = false;
    for (const Row &row : controller.rows()->rows()) {
        std::cout << "  lists: " << (row.included ? "[x] " : "[ ] ") << row.kind.toStdString() << " " << describe(row)
                  << " " << row.header.key << "\n";
        assert(describe(row) != "create playlist T73 Renamed");
        assert(describe(row).rfind("rename ", 0) != 0);
        if (row.header.key == oldKey) {
            deleteListed = row.included && describe(row) == "delete playlist T73 Delete Me (2)";
        }
    }
    assert(deleteListed && "the old playlist's delete, ticked");
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    waitForSave(sessionOf(stick), controller, false);

    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Delete Me';") == 0);
    const auto renamed = testing::sqlRows(stick.db, "SELECT (SELECT count(*) FROM PlaylistEntity e WHERE e.listId = "
                                                    "p.id) FROM Playlist p WHERE p.title = 'T73 Renamed';");
    assert(renamed.size() == 1 && renamed[0][0] == "5");
    const auto after = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(after && error.empty());
    assert(!after->findPlaylistByPath("T73 Delete Me") && "the old playlist is in no record");
    assert(after->findPlaylist(renamedId) && after->findPlaylist(renamedId)->path == "T73 Renamed");
    for (const auto &[key, state] : after->declined) {
        assert((d::parseItemKey(d::leftOpenItem(key).value_or(key)) || d::isItemOriginKey(key))  // or an origin's (#559)
               && "of the file's grammar");
    }
    // rekordbox's playlist under the reused id is new to the record, not
    // the old one's (#559): Engine had it before the Sync, so nothing says
    // who made it.
    assert(d::itemOrigin(*after, d::playlistItemKey(renamedId)) == d::ItemOrigin::Unknown);
    for (const Row &row : controller.rows()->rows()) {
        std::cerr << "  then lists: " << describe(row) << " " << row.header.key << "\n";
    }
    assert(controller.rows()->rowCount() == 0 && "nothing left after the save");
    std::cout << "reusedpath: the old playlist offered for deletion where Engine had the new path, saved OK\n";
}

struct KindChange
{
    std::uint32_t folderId = 0;
    std::uint32_t kidId = 0;
    std::string b01;  // its path key
};

// The stick of testKindChangedRefused(). `rated`: with a change of its own,
// so every round has a save.
KindChange plantKindChange(const testing::EngineChangeStick &stick, bool rated)
{
    std::string error;
    auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(record && error.empty());
    const d::BaselineTrack *b01 = recordedTrack(*record, "b01");
    const d::BaselineTrack *b07 = recordedTrack(*record, "b07");
    assert(b01 && b07 && b07->pdbId);
    const std::string b01Key = b01->pathKey;
    std::uint32_t folderId = 0;
    std::uint32_t kidId = 0;
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        folderId = pdb.createPlaylist(0, "T73 NewF", true);
        kidId = pdb.createPlaylist(folderId, "T73 Kid", false);
        assert(folderId && kidId);
        assert(pdb.appendPlaylistEntries(kidId, {b07->pdbId}) == 1);
        if (rated) {
            assert(pdb.setTrackRating(b07->pdbId, b07->rating == 5 ? 3 : 5));
        }
        assert(pdb.commit());
    }
    record->playlists.push_back(d::BaselinePlaylist{folderId, 0, false, "T73 Old", {b01->pathKey}});
    assert(seabass::infrastructure::local::writeRekordboxBaseline(stick.root, *record, [](const std::string &) {},
                                                                    &error));
    const std::string enginePath = pathToUtf8(stick.engine);
    assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, std::vector<std::string>{"T73 Old"}) > 0);
    assert(seabass::infrastructure::engine::addToEnginePlaylistById(enginePath, seabass::infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{"T73 Old"}), trackIdOf(stick, "B01")));
    assert(seabass::infrastructure::engine::addToEnginePlaylistById(enginePath, seabass::infrastructure::engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{"T73 Old"}), trackIdOf(stick, "B02")));
    return {folderId, kidId, b01Key};
}

// #124 on the page, saved: the record at 128 and Engine hold "T73 Old"
// (B01) under the id rekordbox now gives the new folder "T73 NewF", which
// holds "T73 NewF/T73 Kid" (B07); Engine's "T73 Old" also holds B02 since
// the record. One refusal for the folder, one for the playlist in it;
// saved with everything ticked, Engine has neither "T73 NewF" nor "T73
// Kid" and keeps "T73 Old", and the next analysis refuses again.
void testKindChangedRefused()
{
    const auto stick = makeStick("t73_kind_refused", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    const auto [folderId, kidId, b01Key] = plantKindChange(stick, true);
    std::string error;
    RekordboxExportSyncController controller;
    for (int round = 0; round < 2; ++round) {
        analyze(controller, stick);
        int refusals = 0;
        for (const Row &row : controller.rows()->rows()) {
            std::cout << "  round " << round << " lists: " << (row.included ? "[x] " : "[ ] ")
                      << row.kind.toStdString() << " " << describe(row) << " " << row.header.key << ": "
                      << row.header.reasonText << "\n";
            assert(describe(row).rfind("rename ", 0) != 0);
            if (row.section == Section::Conflicts
                && (row.header.key == "playlist:" + std::to_string(folderId)
                    || row.header.key == "playlist:" + std::to_string(kidId))) {
                ++refusals;
            }
        }
        if (round == 1) {
            assert(refusals == 2 && "the next analysis refuses again");
            break;
        }
        seabass::testing::stageLeavingOut(controller);
        assert(controller.errorMessage().isEmpty() && !sessionOf(stick)->pendingChanges().empty());
        waitForSave(sessionOf(stick), controller, false);
        for (const auto &row : testing::sqlRows(stick.db, "SELECT p.id, p.title, p.parentListId FROM Playlist p ORDER BY p.id;")) {
            std::cout << "    Engine playlist " << row[0] << " \"" << row[1] << "\" in " << row[2] << "\n";
        }
        if (testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title IN ('T73 NewF', 'T73 Kid');") != 0) {
            std::cerr << "FAIL: the save made what Sync refused\n";
        }
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title IN ('T73 NewF', 'T73 Kid');")
               == 0);
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'T73 Old';") == 1);
        assert(refusals >= 1);
    }
    const auto after = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(after && error.empty());
    const auto *old = after->findPlaylist(folderId);
    assert(old && old->path == "T73 Old" && !old->folder && old->members == std::vector<std::string>{b01Key});
    assert(!after->findPlaylist(kidId));
    std::cout << "kindrefused: nothing of a refused folder is made, and it is refused again OK\n";
}

// --- leftover (#451) ---------------------------------------------------

// What the stick card's badge says of the stick.
std::string badgeOf(const testing::EngineChangeStick &stick)
{
    const auto reading = seabass::gui::MediaController::readEngineUpdate(
        stick.pioneerPath().toStdString(), stick.enginePath().toStdString(), {});
    assert(reading.error.isEmpty());
    return reading.engineUpdate.toStdString();
}

// Badge and page on one stick, as printed facts.
void sayBadgeAndPage(const std::string &name, const testing::EngineChangeStick &stick,
                     RekordboxExportSyncController &page)
{
    std::cout << name << ": badge \"" << badgeOf(stick) << "\", record " << page.baselineSequence() << " of "
              << page.currentSequence() << ", empty " << page.proposalEmpty() << ", onlyCues " << page.onlyCues()
              << ", cuesDiffer " << page.cuesDiffer()
              << ", ticked " << page.checkedCount() << ", canStage " << page.canStage() << ", canRemember "
              << page.canRememberExport() << "\n";
    for (const Row &row : page.rows()->rows()) {
        std::cout << "  " << (row.included ? "[x] " : "[ ] ") << "section " << static_cast<int>(row.section) << " "
                  << row.kind.toStdString() << " " << row.header.key << ": " << row.header.reasonText << "\n";
    }
}

// Both libraries level but for what `change` does, the record at export
// 120 of 128.
testing::EngineChangeStick makeStickBehind(const std::string &name,
                                           const std::function<void(d::RekordboxBaseline &)> &change = {})
{
    const auto stick = makeStick(name, "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    std::string error;
    auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(record && error.empty() && record->pdbSequence == 128);
    record->pdbSequence = 120;
    if (change) {
        change(*record);
    }
    const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
        stick.root, *record, [](const std::string &) {}, &error);
    assert(written && error.empty());
    (void)written;
    return stick;
}

// `track`'s pad 1 on Engine `byMs` later.
void moveEngineCue(const testing::EngineChangeStick &stick, const std::string &track, double byMs)
{
    seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer(pathToUtf8(stick.engine));
    const std::string id = std::to_string(trackIdOf(stick, track));
    auto cues = writer.storedCues(id);
    assert(cues);
    const auto pad = std::find_if(cues->begin(), cues->end(), [](const d::CuePoint &cue) {
        return cue.kind == d::CuePoint::Kind::Hot && cue.hotCueNumber == 1;
    });
    assert(pad != cues->end());
    pad->positionMs += byMs;
    writer.writeEngineStoredCues(id, *cues);
}

d::BaselineTrack &recordedRow(d::RekordboxBaseline &record, const std::string &name)
{
    for (auto &track : record.tracks) {
        if (track.pathKey.find("t73-" + name + "-") != std::string::npos) {
            return track;
        }
    }
    assert(false && "the record has the track");
    std::abort();
}

// A cue set on the player: `track`'s pad `pad` at `atMs`.
void addEngineCue(const testing::EngineChangeStick &stick, const std::string &track, int pad, double atMs)
{
    seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer(pathToUtf8(stick.engine));
    const std::string id = std::to_string(trackIdOf(stick, track));
    auto cues = writer.storedCues(id);
    assert(cues);
    d::CuePoint cue;
    cue.kind = d::CuePoint::Kind::Hot;
    cue.hotCueNumber = pad;
    cue.positionMs = atMs;
    cues->push_back(cue);
    writer.writeEngineStoredCues(id, *cues);
}

// Pad 1 of N1 in the record `byMs` later than both libraries have it.
void moveRecordedCue(d::RekordboxBaseline &record, double byMs)
{
    auto &cues = recordedRow(record, "n1").cues;
    const auto pad = std::find_if(cues.begin(), cues.end(), [](const d::BaselineCue &cue) {
        return cue.cue.kind == d::CuePoint::Kind::Hot && cue.cue.hotCueNumber == 1;
    });
    assert(pad != cues.end());
    pad->cue.positionMs += byMs;
}

// The player's own analysis (B04's) on N1's row, its cues as they are.
void pretendPlayerAnalysedN1(const testing::EngineChangeStick &stick)
{
    const std::string n1 = std::to_string(trackIdOf(stick, "N1"));
    const std::string b04 = std::to_string(trackIdOf(stick, "B04"));
    const std::string from = " FROM PerformanceData WHERE trackId = " + b04 + ")";
    const bool done = testing::sqlExec(stick.db, "UPDATE PerformanceData SET overviewWaveFormData = (SELECT "
                                                 "overviewWaveFormData" + from + ", beatData = (SELECT beatData" + from
                                                     + " WHERE trackId = " + n1 + "; UPDATE Track SET isAnalyzed = 1 "
                                                       "WHERE id = " + n1 + ";");
    assert(done);
    (void)done;
}

void testLeftover()
{
    SyncAnalysisPolicy::reset();
    const std::string N1Key = "contents/seabass test/t73/t73-n1-click-48k-120bpm.flac";
    const std::string N1Cue = "cue:hot:1:" + N1Key;
    // A record behind and nothing else: no badge, no word of cues.
    {
        const auto stick = makeStickBehind("t73_leftover_none");
        RekordboxExportSyncController page;
        analyze(page, stick);
        sayBadgeAndPage("nothing left", stick, page);
        assert(badgeOf(stick).empty() && page.proposalEmpty() && !page.cuesDiffer());
        assert(page.baselineSequence() == 120 && page.currentSequence() == 128 && "the record is behind");
    }
    // The stick #451 was seen on: rekordbox never touched it, an earlier
    // Seabass left the record behind, and cues were set on a player since.
    // They are offered to rekordbox, and the page says only cues differ.
    {
        const auto stick = makeStickBehind("t73_leftover_enginecues");
        addEngineCue(stick, "N1", 3, 45000);
        addEngineCue(stick, "B01", 1, 15000);
        RekordboxExportSyncController page;
        analyze(page, stick);
        sayBadgeAndPage("cues set on Engine", stick, page);
        assert(badgeOf(stick).empty());
        assert(page.checkedCount() == 2 && page.onlyCues() && page.cuesDiffer());
    }
    // One moved on the player: Engine's own, kept, nothing to write. The
    // page would look empty but for the link.
    {
        const auto stick = makeStickBehind("t73_leftover_enginecuemoved");
        moveEngineCue(stick, "N1", 1500);
        RekordboxExportSyncController page;
        analyze(page, stick);
        sayBadgeAndPage("a cue moved on Engine", stick, page);
        assert(badgeOf(stick).empty());
        assert(page.proposalEmpty() && !page.onlyCues() && page.cuesDiffer());
    }
    // A cue moved on both sides, beside the same track's grid and waveform.
    {
        const auto stick = makeStickBehind("t73_leftover_conflicts", [](d::RekordboxBaseline &record) {
            moveRecordedCue(record, 3000);
        });
        moveEngineCue(stick, "N1", 1500);
        pretendPlayerAnalysedN1(stick);
        SyncAnalysisPolicy::set(true, true);
        SyncAnalysisPolicy::setExperimentalEnabled(true);
        RekordboxExportSyncController page;
        analyze(page, stick);
        sayBadgeAndPage("cue, grid and waveform open", stick, page);
        assert(badgeOf(stick).empty() && !page.proposalEmpty());
        assert((conflictKeys(page)
                == std::set<std::string>{N1Cue, "analysis:grid:" + N1Key, "analysis:waveform:" + N1Key}));
        assert(!page.onlyCues() && page.cuesDiffer());
        SyncAnalysisPolicy::reset();
    }
    // rekordbox added a track Engine lacks: the badge as before, and the
    // page speaks of the library, not of cues alone.
    {
        const auto stick = makeStickBehind("t73_leftover_newtrack", [](d::RekordboxBaseline &record) {
            const std::string gone = recordedRow(record, "n1").pathKey;
            std::erase_if(record.tracks, [&](const auto &track) { return track.pathKey == gone; });
            for (auto &list : record.playlists) {
                std::erase(list.members, gone);
            }
        });
        const std::string n1 = std::to_string(trackIdOf(stick, "N1"));
        const bool removed = testing::sqlExec(stick.db, "DELETE FROM PlaylistEntity WHERE trackId = " + n1
                                                            + "; DELETE FROM Track WHERE id = " + n1 + ";");
        assert(removed);
        (void)removed;
        addEngineCue(stick, "B01", 1, 15000);  // a cue differs as well
        RekordboxExportSyncController page;
        analyze(page, stick);
        sayBadgeAndPage("a new rekordbox track", stick, page);
        assert(badgeOf(stick) == "library" && !page.cuesDiffer());
    }
    std::cout << "leftover OK\n";
}

// --- ownsaves (#457) ---------------------------------------------------

using Changes = std::vector<std::unique_ptr<seabass::gui::PendingChange>>;

// The changes staged and saved as Browse saves them.
void saveOwn(const testing::EngineChangeStick &stick, Changes changes)
{
    LibraryEditSession *session = sessionOf(stick);
    session->setLibraryPaths(stick.pioneerPath(), stick.enginePath());
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    const bool staged = session->stageAll(std::move(changes));
    assert(staged);
    (void)staged;
    session->save();
    assert(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }) && "the save finished");
    const auto summary = finished.takeFirst().at(0).toMap();
    if (!summary.value("error").toString().isEmpty()) {
        std::cerr << "save: " << summary.value("error").toString().toStdString() << "\n";
    }
    assert(summary.value("error").toString().isEmpty());
    // The save has the playlists read again in the background. What the test
    // does to m.db next is behind that read's back, as nothing in the app is.
    seabass::gui::LibraryCatalogCache::instance().waitUntilRefreshesIdle();
}

// Creates its playlist, then the user presses Cancel.
class CancelAtTheLook : public seabass::gui::CreatePlaylistChange
{
public:
    using CreatePlaylistChange::CreatePlaylistChange;
    void beforeSave(seabass::gui::SaveContext &ctx) override
    {
        CreatePlaylistChange::beforeSave(ctx);
        seabass::application::CancellationToken pressed = ctx.cancel();
        pressed.cancel();
    }
};

class CreateThenCancel : public seabass::gui::CreatePlaylistChange
{
public:
    using CreatePlaylistChange::CreatePlaylistChange;
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &ctx) override
    {
        auto outcome = CreatePlaylistChange::apply(ctx);
        seabass::application::CancellationToken pressed = ctx.cancel();
        pressed.cancel();
        return outcome;
    }
};

// The stick pulled once this rename is on it, before the save is done:
// nothing more is written, neither the rest nor what would go back.
std::atomic<bool> g_pulled{false};
class RenameThenPull : public seabass::gui::RenamePlaylistChange
{
public:
    using RenamePlaylistChange::RenamePlaylistChange;
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &ctx) override
    {
        auto outcome = RenamePlaylistChange::apply(ctx);
        if (m_pulls) {
            m_pulls = false;  // carried on, the stick is there
            ctx.landHeldWrites();
            g_pulled = true;
            return seabass::gui::ChangeOutcome::failure(QStringLiteral("the stick is gone"));
        }
        return outcome;
    }

private:
    bool m_pulls = true;
};

void saveSomethingElse(const testing::EngineChangeStick &stick)
{
    Changes changes;
    changes.push_back(std::make_unique<seabass::gui::CreatePlaylistChange>(
        stick.pioneerPath(), stick.enginePath(), "Something Else", QStringList{QStringLiteral("engine")}));
    saveOwn(stick, std::move(changes));
}

void undoOwn(const testing::EngineChangeStick &stick)
{
    LibraryEditSession *session = sessionOf(stick);
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    assert(session->canUndo());
    session->undoLastSave();
    assert(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }) && "the undo finished");
    assert(finished.takeFirst().at(0).toMap().value("error").toString().isEmpty());
}

std::vector<std::string> tickedKeys(RekordboxExportSyncController &page)
{
    std::vector<std::string> keys;
    for (const Row &row : page.rows()->rows()) {
        if (row.included) {
            keys.push_back(row.header.key);
        }
    }
    return keys;
}

d::RekordboxBaseline recordNow(const testing::EngineChangeStick &stick)
{
    std::string error;
    auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(record && error.empty());
    return *record;
}

// Seabass changes a playlist in both libraries on a stick whose record is
// current; the player then changes Engine's. Sync must take that for what
// it is, Engine's own change: nothing may be ticked to take it back.
// `older`: the save was an older Seabass's, which left the record alone.
bool ownSaveThenEngine(const std::string &name, bool older,
                       const std::function<void(const testing::EngineChangeStick &, Changes &, const QStringList &)> &mine,
                       const std::function<void(const testing::EngineChangeStick &, Changes &, const QStringList &)> &player)
{
    const auto stick = makeStick((older ? "t73_older_" : "t73_own_") + name, "m-after-R3d.db",
                                 "rekordbox-baseline-export128.tsv.gz", !older);
    const QStringList both{QStringLiteral("rekordbox"), QStringLiteral("engine")};
    const std::string record = fileBytes(recordOf(stick));
    Changes changes;
    mine(stick, changes, both);
    saveOwn(stick, std::move(changes));
    assert(fileBytes(recordOf(stick)) != record && "the save is in the record");
    undoOwn(stick);
    assert(fileBytes(recordOf(stick)) == record && "Undo Last Save puts the record back as it was");
    changes.clear();
    mine(stick, changes, both);
    saveOwn(stick, std::move(changes));
    const auto leaveRecord = [&] {
        if (older) {
            std::ofstream(recordOf(stick), std::ios::binary | std::ios::trunc) << record;
        }
    };
    leaveRecord();
    RekordboxExportSyncController page;
    analyze(page, stick);
    sayBadgeAndPage(name + ", saved", stick, page);
    const bool level = page.proposalEmpty();
    Changes theirs;
    player(stick, theirs, {QStringLiteral("engine")});
    saveOwn(stick, std::move(theirs));
    waitUntilIdle(page);
    leaveRecord();
    analyze(page, stick);
    sayBadgeAndPage(name + ", then changed in Engine", stick, page);
    bool ticked = false;
    bool blamed = false;
    for (const Row &row : page.rows()->rows()) {
        // An older Seabass's: what only adds may be ticked, and nothing
        // says rekordbox did it.
        const auto *member = row.edit ? std::get_if<d::MembershipEdit>(&*row.edit) : nullptr;
        const bool adds = older && row.edit
            && (std::holds_alternative<d::PlaylistCreate>(*row.edit)
                || (member && member->kind == d::MembershipEdit::Kind::Add));
        ticked = ticked || (row.included && !adds);
        blamed = blamed || (older && row.header.reasonText.rfind("rekordbox ", 0) == 0
                            && row.header.reasonText.rfind("rekordbox or ", 0) != 0);
    }
    std::cout << "RESULT " << name << ": level after the save " << level << ", ticked against the player " << ticked
              << ", rekordbox blamed " << blamed << "\n";
    return level && !ticked && !blamed;
}

void testCutOff()
{
    using namespace seabass::gui;
    SyncAnalysisPolicy::reset();
    const std::string List = "T73 Renamed";
    const QStringList both{QStringLiteral("rekordbox"), QStringLiteral("engine")};
    const auto own = [](const testing::EngineChangeStick &s, std::unique_ptr<PendingChange> change) {
        Changes changes;
        changes.push_back(std::move(change));
        saveOwn(s, std::move(changes));
    };
    const auto look = [](const testing::EngineChangeStick &s, const std::string &name) {
        RekordboxExportSyncController page;
        analyze(page, s);
        sayBadgeAndPage(name, s, page);
        return tickedKeys(page);
    };
    const auto authorKnown = [](const testing::EngineChangeStick &s) {
        const auto facts = seabass::infrastructure::local::readEngineUpdateStickFacts(pathToUtf8(s.pioneer), pathToUtf8(s.engine));
        assert(facts.baseline);
        return !facts.baseline->authorUnknown;
    };
    // A save cut off by a pulled stick: nothing vouches for the record, and
    // Undo Last Save or Carry On puts that right.
    for (const bool carryOn : {false, true}) {
        const auto stick = makeStick(carryOn ? "t73_cut_carry_on" : "t73_cut_undo", "m-after-R3d.db",
                                     "rekordbox-baseline-export128.tsv.gz");
        own(stick, std::make_unique<CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), "Ours", both));
        assert(authorKnown(stick));
        seabass::infrastructure::setDurableStepFailureForTests(
            [](const std::string &, seabass::infrastructure::DurableStep) { return g_pulled ? EIO : 0; });
        LibraryEditSession *session = sessionOf(stick);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        const bool staged = session->stage(std::make_unique<RenameThenPull>(stick.pioneerPath(), stick.enginePath(), List,
                                                                            "T73 Cut Off", both));
        assert(staged);
        (void)staged;
        session->save();
        assert(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }) && "the save ended");
        const QString cut = finished.takeFirst().at(0).toMap().value("error").toString();
        std::cout << "cut off: " << cut.toStdString() << "\n";
        assert(!cut.isEmpty());
        session->setStickPresent(false, QStringLiteral("hardware"));
        g_pulled = false;
        assert(session->interruptedSave() && "precondition: cut off, and nothing went back");
        assert(!authorKnown(stick) && "its backup is the log's last word");
        session->setStickPresent(true, QStringLiteral("hardware"));
        if (carryOn) {
            session->confirmCarryOn();
            session->save();
            assert(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }) && "carried on");
            const QString error = finished.takeFirst().at(0).toMap().value("error").toString();
            if (!error.isEmpty()) {
                std::cerr << "carry on: " << error.toStdString() << "\n";
            }
            assert(error.isEmpty());
            assert(recordNow(stick).findPlaylistByPath("T73 Cut Off"));
        } else {
            // As the page does it: the rest of that save dropped, and a yes
            // to what it may ask.
            session->discard();
            session->undoLastSave();
            assert(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }) && "the undo ended");
            QVariantMap undone = finished.takeFirst().at(0).toMap();
            if (!undone.value("undoQuestion").toString().isEmpty()) {
                std::cout << "asked: " << undone.value("undoQuestion").toString().toStdString() << "\n";
                session->undoLastSaveOverAsked();
                assert(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }) && "the undo ended");
                undone = finished.takeFirst().at(0).toMap();
            }
            std::cout << "undo: " << undone.value("error").toString().toStdString() << "\n";
            assert(undone.value("error").toString().isEmpty());
            assert(recordNow(stick).findPlaylistByPath(List));
        }
        const std::string name = carryOn ? "carried on" : "undone";
        assert(authorKnown(stick) && look(stick, name).empty());
        own(stick, std::make_unique<RenamePlaylistChange>(stick.pioneerPath(), stick.enginePath(), carryOn ? "T73 Cut Off" : List,
                                                          "By The Player", QStringList{QStringLiteral("engine")}));
        assert(look(stick, name + ", then renamed in Engine").empty());
        seabass::infrastructure::setDurableStepFailureForTests({});
    }
    // A save that fails and is put back leaves the log saying of the save
    // before it what it said: whether the record was in step before that one.
    for (const bool known : {false, true}) {
        const auto stick = makeStick(known ? "t73_failed_known" : "t73_failed_unknown", "m-after-R3d.db",
                                     "rekordbox-baseline-export128.tsv.gz", known);
        const auto beforeIt = [&] {
            bool before = !known;
            const bool since = seabass::infrastructure::local::savedSinceRecordInStep(stick.root, &before);
            assert(!since);
            (void)since;
            return before;
        };
        own(stick, std::make_unique<CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), "Ours", both));
        assert(beforeIt() == known);
        const auto failed = testing::saveChanges(
            {std::make_shared<CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), "Not made", both),
             std::make_shared<testing::FailingChange>(QStringLiteral("test:fails"))},
            stick.pioneerPath(), stick.enginePath());
        assert(!failed.error.isEmpty() && "precondition: the save failed");
        assert(authorKnown(stick) && beforeIt() == known);
    }
    // #504: a save cancelled before its first change (Cancel while Seabass
    // checks the staged tracks again) took its undo copy and wrote nothing.
    // The log says so of the record: in step as before, so the next Sync
    // after a rekordbox export asks nothing on its account.
    {
        class CancelsInLook : public PendingChange
        {
        public:
            QString id() const override { return QStringLiteral("test:cancels-in-look"); }
            QString description() const override { return QStringLiteral("cancels while it looks"); }
            QString unit() const override { return QStringLiteral("things"); }
            QStringList formatsTouched() const override { return {}; }
            bool looksAtStickBeforeSave() const override { return true; }
            void beforeSave(SaveContext &ctx) override { const_cast<seabass::application::CancellationToken &>(ctx.cancel()).cancel(); }
            ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::success(); }
        };
        const auto stick = makeStick("t73_cancelled_first", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        own(stick, std::make_unique<CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), "Ours", both));
        assert(authorKnown(stick) && !seabass::infrastructure::local::savedSinceRecordInStep(stick.root));
        const std::string pdbBefore = fileBytes(stick.pioneer / "rekordbox" / "export.pdb");
        const std::string dbBefore = fileBytes(pathFromUtf8(stick.db));
        const auto cancelled = testing::saveChanges(
            {std::make_shared<CancelsInLook>(),
             std::make_shared<CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), "Not made", both)},
            stick.pioneerPath(), stick.enginePath());
        assert(cancelled.cancelled && cancelled.error.isEmpty() && cancelled.appliedIds.isEmpty()
               && "precondition: cancelled before its first change");
        assert(pdbBefore == fileBytes(stick.pioneer / "rekordbox" / "export.pdb")
               && dbBefore == fileBytes(pathFromUtf8(stick.db)) && "precondition: nothing written");
        bool before = false;
        const bool since = seabass::infrastructure::local::savedSinceRecordInStep(stick.root, &before);
        std::cout << "cancelled before its first change: saved since the record was in step " << since
                  << ", in step before " << before << "\n";
        assert(!since && "the log says the record is still in step");
        assert(authorKnown(stick) && look(stick, "cancelled before its first change").empty()
               && "and Sync asks nothing on its account");
    }
    // What tells the two apart later is on the stick before either library
    // is written: the line of the save's backup, and the undo's own.
    {
        const auto stick = makeStick("t73_cut_flushed", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        own(stick, std::make_unique<CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), "Ours", both));
        const fs::path log = seabass::infrastructure::paths::stickOperationLog(stick.root);
        std::string pdb;
        std::string db;
        std::string flushed;  // the log as first flushed
        bool untouched = false;
        const auto after = [&](const std::string &line) {
            const std::size_t at = flushed.rfind(line);
            return at != std::string::npos
                && at > flushed.rfind(seabass::infrastructure::local::RecordInStepLogLine);
        };
        const auto note = [&] {
            flushed = fileBytes(log);
            untouched = pdb == fileBytes(stick.pioneer / "rekordbox" / "export.pdb")
                && db == fileBytes(pathFromUtf8(stick.db));
        };
        const auto watch = [&]([[maybe_unused]] const std::string &line) {
            pdb = fileBytes(stick.pioneer / "rekordbox" / "export.pdb");
            db = fileBytes(pathFromUtf8(stick.db));
            flushed.clear();
#if defined(__APPLE__)
            // The log goes out with a sync of the whole volume here, which
            // is no file's flush: the first one with the line in the log.
            seabass::infrastructure::setFilesystemFlushForTests([&, line](const std::string &, std::error_code &) {
                if (flushed.empty()) {
                    note();
                    if (!after(line)) {
                        flushed.clear();
                    }
                }
                return seabass::infrastructure::FilesystemFlush::Done;
            });
#else
            seabass::infrastructure::setFileFlushObserverForTests([&](const std::string &path) {
                if (flushed.empty() && pathFromUtf8(path).filename() == log.filename()) {
                    note();
                }
            });
#endif
        };
        watch(": backed up ");
        own(stick, std::make_unique<RenamePlaylistChange>(stick.pioneerPath(), stick.enginePath(), List, "T73 Flushed", both));
        assert(!flushed.empty() && untouched && after(": backed up ") && "the save's");
        watch(seabass::infrastructure::local::RecordNotInStepLogLine);
        undoOwn(stick);
        assert(!flushed.empty() && untouched && after(seabass::infrastructure::local::RecordNotInStepLogLine) && "the undo's");
        seabass::infrastructure::setFileFlushObserverForTests({});
        seabass::infrastructure::setFilesystemFlushForTests({});
    }
    std::cout << "cutoff OK\n";
}

void testOwnSaves()
{
    using namespace seabass::gui;
    SyncAnalysisPolicy::reset();
    const auto fileOf = [](const testing::EngineChangeStick &stick, const std::string &track) {
        for (const auto &t : seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
            if (t.filePath.find("-" + track + "-") != std::string::npos) {
                return t.filePath;
            }
        }
        assert(false && "the stick has the track");
        std::abort();
    };
    const std::string List = "T73 Renamed";
    const auto create = [](const std::string &list) {
        return [list](const testing::EngineChangeStick &s, Changes &c, const QStringList &in) {
            c.push_back(std::make_unique<CreatePlaylistChange>(s.pioneerPath(), s.enginePath(), list, in));
        };
    };
    const auto drop = [](const std::string &list) {
        return [list](const testing::EngineChangeStick &s, Changes &c, const QStringList &in) {
            c.push_back(std::make_unique<DeletePlaylistChange>(s.pioneerPath(), s.enginePath(), list, in));
        };
    };
    const auto put = [&](const std::string &list, const std::string &track) {
        return [=](const testing::EngineChangeStick &s, Changes &c, const QStringList &in) {
            c.push_back(std::make_unique<AddToPlaylistChange>(s.pioneerPath(), s.enginePath(), list, fileOf(s, track),
                                                              QString::fromStdString(track), in));
        };
    };
    const auto take = [&](const std::string &list, const std::string &track) {
        return [=](const testing::EngineChangeStick &s, Changes &c, const QStringList &in) {
            c.push_back(std::make_unique<RemoveFromPlaylistChange>(s.pioneerPath(), s.enginePath(), list,
                                                                   fileOf(s, track), QString::fromStdString(track), in));
        };
    };
    const auto rename = [](const std::string &from, const std::string &to) {
        return [=](const testing::EngineChangeStick &s, Changes &c, const QStringList &in) {
            c.push_back(std::make_unique<RenamePlaylistChange>(s.pioneerPath(), s.enginePath(), from, to, in));
        };
    };
    std::vector<std::string> wrong;
    const auto check = [&](const std::string &name, const auto &mine, const auto &player) {
        for (const bool older : {false, true}) {
            if (!ownSaveThenEngine(name, older, mine, player)) {
                wrong.push_back(older ? name + " (older Seabass)" : name);
            }
        }
    };
    check("created", create("Made in Seabass"), drop("Made in Seabass"));
    check("deleted", drop(List), create(List));
    const auto createAndFill = [&](const testing::EngineChangeStick &s, Changes &c, const QStringList &in) {
        create(List)(s, c, in);
        put(List, "N1")(s, c, in);
        put(List, "N2")(s, c, in);
    };
    check("deleted-refilled", drop(List), createAndFill);
    // The same playlist again, track by track as it was.
    check("deleted-same", drop(List), [&](const testing::EngineChangeStick &s, Changes &c, const QStringList &in) {
        create(List)(s, c, in);
        for (const char *track : {"B01", "B02", "B03", "B04", "B12"}) {
            put(List, track)(s, c, in);
        }
    });
    check("added", put("T73 Folder/T73 New", "B04"), take("T73 Folder/T73 New", "B04"));
    check("removed", take("T73 Folder/T73 New", "N2"), put("T73 Folder/T73 New", "N2"));
    check("renamed", rename(List, "T73 Renamed Twice"), rename("T73 Renamed Twice", List));
    const std::string New = "T73 Folder/T73 New";
    const auto move = [&](const std::string &list, const std::string &track, int to) {
        return [=](const testing::EngineChangeStick &s, Changes &c, const QStringList &in) {
            c.push_back(std::make_unique<MoveInPlaylistChange>(s.pioneerPath(), s.enginePath(), list, fileOf(s, track),
                                                               QString::fromStdString(track), to, in));
        };
    };
    check("reordered", move(New, "N3", 0), move(New, "N3", 2));
    const auto renameFolder = [](const std::string &from, const std::string &to) {
        return [=](const testing::EngineChangeStick &s, Changes &c, const QStringList &in) {
            c.push_back(std::make_unique<RenameFolderChange>(s.pioneerPath(), s.enginePath(),
                                                             std::vector<std::string>{from}, to, in));
        };
    };
    check("folder-renamed", renameFolder("T73 Folder", "T73 Box"), renameFolder("T73 Box", "T73 Folder"));
    const auto createFolder = [](const testing::EngineChangeStick &s, Changes &c, const QStringList &in) {
        c.push_back(std::make_unique<CreateFolderChange>(s.pioneerPath(), s.enginePath(), "T73 Made", in));
    };
    const auto dropFolder = [](const testing::EngineChangeStick &s, Changes &c, const QStringList &in) {
        c.push_back(std::make_unique<DeleteFolderChange>(s.pioneerPath(), s.enginePath(),
                                                         std::vector<std::string>{"T73 Made"}, in));
    };
    check("folder-created", createFolder, dropFolder);
    check("inside-renamed-folder", renameFolder("T73 Folder", "T73 Box"), take("T73 Box/T73 New", "N1"));
    // Two changes of one save on the same playlist: the record takes what
    // both came to, not the first one or each by itself.
    const auto then = [](const auto &first, const auto &second) {
        return [=](const testing::EngineChangeStick &s, Changes &c, const QStringList &in) {
            first(s, c, in);
            second(s, c, in);
        };
    };
    check("renamed-twice", then(rename(List, "T73 First"), rename("T73 First", "T73 Second")),
          rename("T73 Second", List));
    check("renamed-and-added", then(rename(List, "T73 First"), put("T73 First", "N1")), take("T73 First", "N1"));
    check("added-and-removed", then(put(New, "B04"), take(New, "N2")), then(take(New, "B04"), put(New, "N2")));
    check("added-and-taken-back", then(put(New, "B04"), take(New, "B04")), put(New, "B04"));
    check("moved-twice", then(move(New, "N3", 0), move(New, "N2", 0)), move(New, "N3", 2));
    check("created-and-filled", then(create("Made in Seabass"), put("Made in Seabass", "N1")),
          take("Made in Seabass", "N1"));
    check("created-and-renamed", then(create("Made in Seabass"), rename("Made in Seabass", "Made Twice")),
          drop("Made Twice"));
    check("created-and-deleted", then(create("Made in Seabass"), drop("Made in Seabass")), create("Made in Seabass"));
    check("deleted-and-made-again", then(drop(List), create(List)), put(List, "N1"));
    // A folder's own tracks make it a playlist in Engine, and taking them
    // out makes it a folder again: the record follows both ways.
    check("track-into-folder", put("T73 Folder", "B01"), take("T73 Folder", "B01"));
    check("track-into-folder-and-out", then(put("T73 Folder", "B01"), take("T73 Folder", "B01")), put("T73 Folder", "B01"));
    const QStringList both{QStringLiteral("rekordbox"), QStringLiteral("engine")};
    const auto save = [](const testing::EngineChangeStick &s, const auto &what, const QStringList &in) {
        Changes changes;
        what(s, changes, in);
        saveOwn(s, std::move(changes));
    };
    const auto look = [](const testing::EngineChangeStick &s, const std::string &name) {
        RekordboxExportSyncController page;
        analyze(page, s);
        sayBadgeAndPage(name, s, page);
        return tickedKeys(page);
    };
    using Keys = std::vector<std::string>;
    // An older Seabass's record asks; one save with nothing left to ask, or
    // a sync that answers it all, and it is in step from then on.
    {
        const auto stick = makeStick("t73_older_answered", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz", false);
        const std::string record = fileBytes(recordOf(stick));
        save(stick, rename(List, "T73 Older"), both);
        std::ofstream(recordOf(stick), std::ios::binary | std::ios::trunc) << record;
        save(stick, rename("T73 Older", List), {QStringLiteral("engine")});
        assert(recordNow(stick).authorUnknown && "open: still not known");
        // A new playlist beside it, saved with the question left open.
        save(stick, create("Only In rekordbox"), {QStringLiteral("rekordbox")});
        RekordboxExportSyncController page;
        analyze(page, stick);
        assert(page.conflictCount() == 1 && page.checkedCount() == 1);
        seabass::testing::stageLeavingOut(page);
        waitForSave(sessionOf(stick), page, false);
        assert(recordNow(stick).authorUnknown && "one question open: not in step");
        assert(page.conflictCount() == 1 && page.checkedCount() == 0);
        const auto &rows = page.rows()->rows();
        const auto at = std::find_if(rows.begin(), rows.end(), [](const Row &row) { return row.conflict.has_value(); });
        assert(at != rows.end() && at->header.key == "playlist:7");
        page.resolveConflict(static_cast<int>(at - rows.begin()), true);
        seabass::testing::stageLeavingOut(page);
        waitForSave(sessionOf(stick), page, false);
        assert(page.proposalEmpty() && !recordNow(stick).authorUnknown && "answered: in step");
        assert(look(stick, "answered").empty());
        waitForSave(sessionOf(stick), page, true);
        assert(recordNow(stick).authorUnknown && page.conflictCount() == 1 && "undone: asked again");
    }
    {
        const auto stick = makeStick("t73_older_refused", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz", false);
        plantKindChange(stick, false);
        save(stick, create("Engine Only"), {QStringLiteral("engine")});
        assert(recordNow(stick).authorUnknown && "what Sync refuses is open too");
    }
    {
        const auto stick = makeStick("t73_older_levelled", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz", false);
        save(stick, create("Engine Only"), {QStringLiteral("engine")});
        assert(!recordNow(stick).authorUnknown && "nothing to ask: in step with the next save");
        const auto unknown = [&] {
            return seabass::infrastructure::local::savedSinceRecordInStep(stick.root);
        };
        assert(!unknown());
        save(stick, create("Another"), {QStringLiteral("engine")});
        assert(!unknown() && "a save that leaves rekordbox alone says so too");
        save(stick, create("Third"), both);
        undoOwn(stick);
        assert(!unknown() && "so does Undo Last Save");
        // An older Seabass saves: its backup is logged, the record left.
        std::ofstream(seabass::infrastructure::paths::stickOperationLog(stick.root), std::ios::app)
            << "2026-12-20T10:00:00  playlist-rename: backed up 4 file(s) -> x\n";
        assert(unknown());
        const auto facts = seabass::infrastructure::local::readEngineUpdateStickFacts(
            pathToUtf8(stick.pioneer), pathToUtf8(stick.engine));
        assert(facts.baseline && facts.baseline->authorUnknown);
        save(stick, create("Fourth"), both);
        assert(!recordNow(stick).authorUnknown && !unknown() && "and levelled again");
    }
    // A stick only this Seabass saves to: from the first record on, what
    // rekordbox changed is ticked and nothing is asked, whatever comes
    // between. A record at an older export stands for an export made since.
    const auto authorKnown = [](const testing::EngineChangeStick &stick) {
        const auto facts = seabass::infrastructure::local::readEngineUpdateStickFacts(
            pathToUtf8(stick.pioneer), pathToUtf8(stick.engine));
        assert(facts.baseline);
        return !facts.baseline->authorUnknown;
    };
    const auto logOf = [](const testing::EngineChangeStick &stick) {
        return seabass::infrastructure::paths::stickOperationLog(stick.root);
    };
    const auto rekordboxRenames = [&](const testing::EngineChangeStick &stick) {
        d::RekordboxBaseline record = recordNow(stick);
        const auto list = std::find_if(record.playlists.begin(), record.playlists.end(),
                                       [](const auto &playlist) { return playlist.id == 7; });
        assert(list != record.playlists.end());
        list->path = "Before The Export";
        record.pdbSequence -= 1;
        std::string error;
        const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
            stick.root, record, [](const std::string &) {}, &error);
        assert(written);
        (void)written;
        const bool renamed = testing::sqlExec(
            stick.db, std::string("UPDATE Playlist SET title = 'Before The Export' WHERE title = '") + List + "';");
        assert(renamed);
        (void)renamed;
    };
    {
        const auto stick = makeStick("t73_own_firstrecord", "m-after-R3d.db", "");
        {
            // Gone before the edits below: it reads the stick again after each.
            RekordboxExportSyncController page;
            analyze(page, stick);
            assert(page.canRememberExport());
            page.rememberExport();
            assert(seabass::tests::waitUntil([&] { return fs::exists(recordOf(stick)) && !sessionOf(stick)->writing(); }));
            assert(seabass::tests::waitUntil([&] { return authorKnown(stick); }) && "known from the first record on");
            waitUntilIdle(page);
        }
        save(stick, create("One"), both);
        save(stick, create("Two"), {QStringLiteral("engine")});
        undoOwn(stick);
        assert(authorKnown(stick));
        rekordboxRenames(stick);
        const Keys renamed = look(stick, "renamed by an export");
        assert(renamed == Keys{"playlist:7"} && "ticked, not asked");
        // A save beside the open export, and its undo: still known.
        save(stick, create("Three"), both);
        assert(authorKnown(stick) && look(stick, "and a save") == renamed);
        undoOwn(stick);
        assert(authorKnown(stick) && look(stick, "and its undo") == renamed);
        save(stick, create("Three"), both);
        const std::string log = fileBytes(logOf(stick));
        const std::size_t last = log.rfind(seabass::infrastructure::local::RecordInStepLogLine);
        assert(last != std::string::npos && log.find(": backed up ", last) == std::string::npos
               && "said after every backup of the save");
        // The log gone, or cut within a line: nothing vouches for the record.
        fs::remove(logOf(stick));
        assert(!authorKnown(stick) && look(stick, "without a log").empty());
        std::ofstream(logOf(stick), std::ios::binary) << log.substr(0, log.size() - 1);
        assert(!authorKnown(stick) && look(stick, "a log cut short").empty());
        std::ofstream(logOf(stick), std::ios::binary) << log;
        assert(authorKnown(stick) && look(stick, "the log whole") == renamed);
    }
    // Two computers, the other with an older Seabass: it renames in both
    // libraries and leaves the record, then the player renames back.
    {
        const auto stick = makeStick("t73_older_other", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        save(stick, create("Ours"), both);
        assert(authorKnown(stick));
        const std::string record = fileBytes(recordOf(stick));
        const std::string log = fileBytes(logOf(stick));
        save(stick, rename(List, "T73 Older"), both);
        std::ofstream(recordOf(stick), std::ios::binary | std::ios::trunc) << record;
        std::ofstream(logOf(stick), std::ios::binary | std::ios::trunc)
            << log << "2026-12-20T10:00:00  playlist-rename: backed up 4 file(s) -> x\n";
        assert(!authorKnown(stick) && look(stick, "the other's save, alike").empty());
        save(stick, create("Levels It"), both);
        assert(authorKnown(stick));
        undoOwn(stick);
        assert(!recordNow(stick).authorUnknown && !authorKnown(stick) && "undone: the other's save is missing again");
        save(stick, rename("T73 Older", List), {QStringLiteral("engine")});
        RekordboxExportSyncController page;
        analyze(page, stick);
        assert(page.checkedCount() == 0 && page.conflictCount() == 1 && "asked");
        assert(!authorKnown(stick) && "and still open");
    }
    // A record that could not be written is not said to be in step.
    {
        const auto stick = makeStick("t73_own_unwritten", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        const std::string record = fileBytes(recordOf(stick));
        fs::path temporary = recordOf(stick);
        temporary += ".tmp-seabass-write";
        fs::create_directories(temporary / "in the way");
        save(stick, create("Unrecorded"), both);
        assert(fileBytes(recordOf(stick)) == record && "precondition: the record could not be written");
        assert(!authorKnown(stick));
        fs::remove_all(temporary);
        save(stick, create("Recorded"), both);
        assert(authorKnown(stick) && look(stick, "recorded with the next").empty());
    }
    // One edit in two saves, a library each, either first: with the second
    // both have it, so the record does too, and the player going back to
    // what was is a change of its own.
    const auto twoSaves = [&](const std::string &name, const auto &edit, const auto &back) {
        const QStringList rekordbox{QStringLiteral("rekordbox")};
        const QStringList engine{QStringLiteral("engine")};
        for (const bool engineFirst : {false, true}) {
            const auto stick = makeStick("t73_split_" + name + (engineFirst ? "_engine" : "_rekordbox"),
                                         "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
            save(stick, edit, engineFirst ? engine : rekordbox);
            save(stick, edit, engineFirst ? rekordbox : engine);
            const bool level = look(stick, name + " in two saves").empty();
            save(stick, back, engine);
            if (!level || !look(stick, name + ", and back in Engine").empty()) {
                wrong.push_back(name + (engineFirst ? " in two saves, Engine first" : " in two saves, rekordbox first"));
            }
        }
    };
    twoSaves("added", put(New, "B04"), take(New, "B04"));
    twoSaves("removed", take(New, "N2"), put(New, "N2"));
    twoSaves("reordered", move(New, "N3", 0), move(New, "N3", 2));
    twoSaves("renamed", rename(List, "T73 Renamed Twice"), rename("T73 Renamed Twice", List));
    twoSaves("folder-renamed", renameFolder("T73 Folder", "T73 Box"), renameFolder("T73 Box", "T73 Folder"));
    twoSaves("deleted", drop(List), [&](const testing::EngineChangeStick &s, Changes &c, const QStringList &in) {
        create(List)(s, c, in);
        for (const char *track : {"B01", "B02", "B03", "B04", "B12"}) {
            put(List, track)(s, c, in);
        }
    });
    twoSaves("created", create("Made in Seabass"), drop("Made in Seabass"));
    // Over one rekordbox changed itself, still open.
    {
        const auto stick = makeStick("t73_own_over_open", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        save(stick, rename(List, "By rekordbox"), {QStringLiteral("rekordbox")});
        assert(look(stick, "renamed in rekordbox") == Keys{"playlist:7"});
        save(stick, rename("By rekordbox", "By Both"), {QStringLiteral("rekordbox")});
        save(stick, rename(List, "By Both"), {QStringLiteral("engine")});
        assert(look(stick, "both the same").empty());
        save(stick, rename("By Both", List), {QStringLiteral("engine")});
        if (!look(stick, "and back in Engine").empty()) {
            wrong.push_back("a rename over an open one");
        }
    }
    // Two names swapped, and a playlist made anew under its name, by one
    // save into rekordbox alone: Engine still has the old state.
    {
        const auto stick = makeStick("t73_own_swapped", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        const std::string Other = "T73 Swap";
        save(stick, then(create(Other), put(Other, "N1")), both);
        const d::RekordboxBaseline record = recordNow(stick);
        save(stick, then(then(rename(List, "T73 Aside"), rename(Other, List)), rename("T73 Aside", Other)),
             {QStringLiteral("rekordbox")});
        const d::RekordboxBaseline after = recordNow(stick);
        for (const auto &list : record.playlists) {
            const auto *now = after.findPlaylist(list.id);
            if (!now || now->path != list.path || now->members != list.members) {
                wrong.push_back("names swapped in rekordbox alone: " + list.path);
            }
        }
        (void)look(stick, "names swapped in rekordbox alone");
    }
    {
        const auto stick = makeStick("t73_own_anew", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        const d::RekordboxBaseline record = recordNow(stick);
        save(stick, then(drop(List), then(create(List), put(List, "N1"))), {QStringLiteral("rekordbox")});
        const auto was = record.findPlaylistByPath(List);
        const d::RekordboxBaseline now = recordNow(stick);
        const auto is = now.findPlaylistByPath(List);
        if (!is || is->id != was->id || is->members != was->members) {
            wrong.push_back("made anew in rekordbox alone");
        }
        (void)look(stick, "made anew in rekordbox alone");
    }
    // Made anew in both, and a track put into rekordbox's alone: the new
    // playlist is in the record, and only that track is still to be synced.
    {
        const auto stick = makeStick("t73_own_anew_both", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        Changes changes;
        drop(List)(stick, changes, both);
        create(List)(stick, changes, both);
        put(List, "N1")(stick, changes, {QStringLiteral("rekordbox")});
        saveOwn(stick, std::move(changes));
        const Keys open = look(stick, "made anew in both, a track in rekordbox alone");
        const d::RekordboxBaseline now = recordNow(stick);
        const auto is = now.findPlaylistByPath(List);
        if (!is || !is->members.empty() || open.size() != 1 || open[0].rfind("member:", 0) != 0) {
            wrong.push_back("made anew in both, a track in rekordbox alone");
        }
    }
    // In a playlist whose new name in rekordbox is still open, one edit in
    // two saves: taken back on the player, only the name is ticked. So too
    // with another difference in the list still open.
    for (const bool more : {false, true}) {
        const auto inOpen = [&](const std::string &name, const auto &edit, const auto &back) {
            for (const bool engineFirst : {false, true}) {
                const auto stick = makeStick("t73_in_open_" + name + (more ? "_more" : "") + (engineFirst ? "_engine" : ""),
                                             "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
                const QStringList rekordbox{QStringLiteral("rekordbox")};
                const QStringList engine{QStringLiteral("engine")};
                save(stick, rename(List, "By rekordbox"), rekordbox);
                if (more) {
                    save(stick, put(List, "N1"), engine);
                }
                const auto inRekordbox = [&] { save(stick, edit("By rekordbox"), rekordbox); };
                if (!engineFirst) {
                    inRekordbox();
                }
                save(stick, edit(List), engine);
                if (engineFirst) {
                    inRekordbox();
                }
                const std::string said = name + " in an open one" + (more ? ", another track open" : "")
                    + (engineFirst ? ", Engine first" : "");
                const bool level = look(stick, said) == Keys{"playlist:7"};
                save(stick, back(List), engine);
                if (!level || look(stick, said + ", and back in Engine") != Keys{"playlist:7"}) {
                    wrong.push_back(said);
                }
            }
        };
        inOpen("removed", [&](const std::string &l) { return take(l, "B02"); },
               [&](const std::string &l) { return put(l, "B02"); });
        inOpen("added", [&](const std::string &l) { return put(l, "N3"); },
               [&](const std::string &l) { return take(l, "N3"); });
        inOpen("reordered", [&](const std::string &l) { return move(l, "B04", 0); },
               [&](const std::string &l) { return move(l, "B04", 3); });
    }
    // A record behind, and a change of rekordbox's that Sync cannot make
    // yet, each for another reason. Saves in between, of Seabass's own or
    // of the page syncing something else, leave it open: with the reason
    // out of the way it is offered.
    const std::string added = [&] {
        const auto stick = makeStick("t73_open_key", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        return d::memberItemKey(5, seabass::gui::baselinePathKey(
                                       seabass::gui::baselineStickRelativePath(pathToUtf8(stick.root), fileOf(stick, "N2"))));
    }();
    const auto withoutN2 = [&](d::RekordboxBaseline &record, bool track) {
        const std::string key = added.substr(std::string("member:5:").size());
        for (auto &list : record.playlists) {
            std::erase(list.members, key);
        }
        if (track) {
            std::erase_if(record.tracks, [&](const auto &row) { return row.pathKey == key; });
            record.trackIndex.invalidate();
        }
    };
    const auto offeredAfter = [&](const testing::EngineChangeStick &stick, const std::string &reason, bool fromPage,
                                  const auto &plant, const auto &clear) {
        const std::string name = reason + (fromPage ? ", a sync between" : "");
        const Keys first = look(stick, name + ", nothing in the way");
        assert(std::count(first.begin(), first.end(), added) == 1 && "precondition: rekordbox's, and offered");
        plant();
        const Keys held = look(stick, name + ", in the way");
        assert(std::count(held.begin(), held.end(), added) == 0 && "precondition: Sync cannot make it");
        if (fromPage) {
            save(stick, create("Only In rekordbox"), {QStringLiteral("rekordbox")});
            RekordboxExportSyncController page;
            analyze(page, stick);
            seabass::testing::stageLeavingOut(page);
            waitForSave(sessionOf(stick), page, false);
            assert(page.checkedCount() == 0 && "the new playlist went in");
        } else {
            save(stick, create("Beside It"), both);
            save(stick, create("In Engine"), {QStringLiteral("engine")});
        }
        clear();
        if (look(stick, name + ", out of the way") != first) {
            wrong.push_back(name);
        }
    };
    const auto sql = [](const testing::EngineChangeStick &stick, const std::string &text) {
        const bool done = testing::sqlExec(stick.db, text);
        assert(done);
        (void)done;
    };
    for (const bool fromPage : {false, true}) {
        {
            const auto stick = makeStickBehind(std::string("t73_open_two_paths") + (fromPage ? "_page" : ""), [&](d::RekordboxBaseline &r) { withoutN2(r, false); });
            sql(stick, "DELETE FROM PlaylistEntity WHERE listId = 6 AND trackId = 15;");
            offeredAfter(stick, "two playlists at the path", fromPage,
                         [&] { sql(stick, "INSERT INTO Playlist (title, parentListId, isPersisted, nextListId, lastEditTime, "
                                          "isExplicitlyExported) VALUES ('T73 Folder/T73 New', 0, 1, 0, '2026-12-20 10:00:00', 1);"); },
                         [&] { sql(stick, "DELETE FROM Playlist WHERE title = 'T73 Folder/T73 New';"); });
        }
        {
            const auto stick = makeStickBehind(std::string("t73_open_two_rows") + (fromPage ? "_page" : ""), [&](d::RekordboxBaseline &r) { withoutN2(r, false); });
            sql(stick, "DELETE FROM PlaylistEntity WHERE listId = 6 AND trackId = 15;");
            offeredAfter(stick, "two rows of the file", fromPage,
                         [&] { sql(stick, "INSERT INTO Track (path, filename, title, length) SELECT "
                                          "replace(path, 'Contents', 'contents'), filename, title, length FROM Track WHERE id = 15;"); },
                         [&] { sql(stick, "DELETE FROM Track WHERE path LIKE '../contents/%' AND id <> 15 AND "
                                          "path = (SELECT replace(path, 'Contents', 'contents') FROM Track WHERE id = 15);"); });
        }
        {
            const auto stick = makeStickBehind(std::string("t73_open_no_file") + (fromPage ? "_page" : ""), [&](d::RekordboxBaseline &r) { withoutN2(r, true); });
            sql(stick, "DELETE FROM PlaylistEntity WHERE listId = 6 AND trackId = 15; DELETE FROM Track WHERE id = 15;");
            const fs::path file = pathFromUtf8(fileOf(stick, "N2"));
            fs::path away = file;
            away += ".away";
            offeredAfter(stick, "the file not there yet", fromPage, [&] { fs::rename(file, away); }, [&] { fs::rename(away, file); });
        }
    }
    for (const auto &name : wrong) {
        std::cerr << "FAIL: " << name << "\n";
    }
    assert(wrong.empty());

    // An older Seabass undoes its own save, after this one levelled the
    // record: the old record is back, and nothing says it is in step.
    {
        const auto stick = makeStick("t73_older_undo", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        const std::string record = fileBytes(recordOf(stick));
        save(stick, rename(List, "T73 Older"), both);
        save(stick, create("Levels It"), both);
        assert(authorKnown(stick));
        std::ofstream(recordOf(stick), std::ios::binary | std::ios::trunc) << record;
        std::ofstream(logOf(stick), std::ios::app) << "2026-12-20T10:00:00  undo: restored 1 backup(s) of the last save\n";
        assert(!authorKnown(stick));
        save(stick, rename("T73 Older", List), {QStringLiteral("engine")});
        assert(look(stick, "an older undo").empty() && "asked, not ticked");
    }
    // The same record brought up to date by the first half of a click saved
    // in two: the undo takes back both, and the old record is no more in
    // step than the click found it.
    {
        const auto stick = makeStick("t73_older_halves", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        const std::string record = fileBytes(recordOf(stick));
        save(stick, rename(List, "T73 Older"), both);
        std::ofstream(recordOf(stick), std::ios::binary | std::ios::trunc) << record;
        std::ofstream(logOf(stick), std::ios::app) << "2026-12-20T10:00:00  playlist-rename: backed up 4 file(s) -> x\n";
        assert(!authorKnown(stick));
        const auto linesInStep = [&] {
            const std::string log = fileBytes(logOf(stick));
            const std::string line = seabass::infrastructure::local::RecordInStepLogLine;
            int count = 0;
            for (std::size_t at = log.find(line); at != std::string::npos; at = log.find(line, at + 1)) {
                ++count;
            }
            return count;
        };
        const int before = linesInStep();
        save(stick, then(put(New, "B04"), createFolder), both);  // folders go second
        assert(authorKnown(stick) && linesInStep() == before + 2 && "precondition: saved in two halves");
        undoOwn(stick);
        assert(fileBytes(recordOf(stick)) == record);
        assert(!authorKnown(stick) && "undone: as little in step as before the click");
        save(stick, rename("T73 Older", List), {QStringLiteral("engine")});
        assert(look(stick, "undone in two halves").empty() && "asked, not ticked");
    }
    // Changed in rekordbox's library alone: still to be synced, and the
    // same playlist changed in both beside it is not (the mixed case).
    {
        const auto stick = makeStick("t73_own_mixed", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        save(stick, put(New, "B04"), {QStringLiteral("rekordbox")});
        const Keys b04 = look(stick, "rekordbox only");
        assert(b04.size() == 1 && b04[0].rfind("member:5:", 0) == 0);
        save(stick, put(New, "B01"), both);
        assert(look(stick, "and one in both") == b04 && "the open one is still offered, and only it");
        save(stick, take(New, "B01"), {QStringLiteral("engine")});
        assert(look(stick, "and taken out in Engine") == b04 && "Engine's own removal is not taken back");
        save(stick, rename(List, "T73 Other"), {QStringLiteral("rekordbox")});
        const Keys renamed = look(stick, "renamed in rekordbox only");
        assert(renamed.size() == 2 && std::count(renamed.begin(), renamed.end(), std::string("playlist:7")) == 1);
    }
    // #451: a record left behind by an earlier Seabass, cues set on the
    // player since. Any save brings it up to date; the cues are still asked.
    for (const bool engineOnly : {false, true}) {
        const auto stick = makeStickBehind(engineOnly ? "t73_own_behind_engine" : "t73_own_behind");
        addEngineCue(stick, "N1", 3, 45000);
        addEngineCue(stick, "B01", 1, 15000);
        const Keys cues = look(stick, "behind, cues on Engine");
        assert(cues.size() == 2);
        save(stick, create("Made in Seabass"), engineOnly ? QStringList{QStringLiteral("engine")} : both);
        const auto pdb = seabass::infrastructure::engine::readRekordboxImportState({}, stick.pioneerPath().toStdString());
        assert(recordNow(stick).pdbSequence == pdb.librarySequence && "any save brings the record up to date");
        assert(badgeOf(stick).empty() && look(stick, "after a save") == cues && "the cues are asked again");
    }
    // Cancelled while it looks at the stick, before its first change, a save
    // writes nothing: the record stays behind too, as nothing could undo it.
    {
        const auto stick = makeStickBehind("t73_own_cancelled_first");
        const std::string record = fileBytes(recordOf(stick));
        SaveContext ctx(seabass::application::CancellationToken{}, seabass::application::NullProgressReporter::instance(), nullptr, stick.pioneerPath(),
                        stick.enginePath());
        const SaveLoopResult result = runSaveLoop(
            {std::make_shared<CancelAtTheLook>(stick.pioneerPath(), stick.enginePath(), "Never Made", both)}, ctx);
        assert(result.cancelled && result.appliedIds.isEmpty() && result.error.isEmpty());
        assert(fileBytes(recordOf(stick)) == record && "nothing written, the record neither");
    }
    // Tracks the record does not have, with the same cues in both libraries:
    // they go into it with those, or a cue changed on the player next would
    // read as one changed on both sides.
    {
        std::map<std::string, std::size_t> cues;
        const auto stick = makeStickBehind("t73_own_newcues", [&](d::RekordboxBaseline &record) {
            for (const auto &track : record.tracks) {
                if (!track.cues.empty()) {
                    cues[track.pathKey] = track.cues.size();
                }
            }
            std::erase_if(record.tracks, [&](const auto &track) { return cues.count(track.pathKey) > 0; });
            for (auto &list : record.playlists) {
                std::erase_if(list.members, [&](const auto &member) { return cues.count(member) > 0; });
            }
        });
        assert(!cues.empty());
        look(stick, "tracks the record does not have");
        save(stick, create("Made in Seabass"), both);
        look(stick, "and a save");
        const auto record = recordNow(stick);
        for (const auto &[key, count] : cues) {
            const auto *track = record.findTrack(key);
            // N2's differ: Engine has one as a hot cue that rekordbox has as
            // a memory cue. Recorded without, for the next sync to compare.
            const bool differ = key.find("t73-n2") != std::string::npos;
            assert(track && track->cues.size() == (differ ? 0 : count) && "recorded with its cues");
        }
    }
    // Behind as above, with a track of a rekordbox export still to come: the
    // record stays behind it, and the badge with it.
    {
        const auto stick = makeStickBehind("t73_own_newtrack", [](d::RekordboxBaseline &record) {
            const std::string gone = recordedRow(record, "n1").pathKey;
            std::erase_if(record.tracks, [&](const auto &track) { return track.pathKey == gone; });
            for (auto &list : record.playlists) {
                std::erase(list.members, gone);
            }
        });
        const std::string n1 = std::to_string(trackIdOf(stick, "N1"));
        const bool removed = testing::sqlExec(stick.db, "DELETE FROM PlaylistEntity WHERE trackId = " + n1
                                                            + "; DELETE FROM Track WHERE id = " + n1 + ";");
        assert(removed);
        (void)removed;
        const Keys open = look(stick, "a new rekordbox track");
        assert(!open.empty());
        save(stick, create("Made in Seabass"), both);
        assert(recordNow(stick).pdbSequence == 120 && badgeOf(stick) == "library");
        assert(look(stick, "after a save") == open && "the export is still to be synced");
        assert(recordNow(stick).findPlaylistByPath("Made in Seabass") && "the save's own is recorded all the same");
        save(stick, drop("Made in Seabass"), {QStringLiteral("engine")});
        assert(look(stick, "and deleted in Engine") == open);
    }
    // A sync saved, and taken back: the sync's own record, and nothing the
    // save loop adds to it.
    {
        const auto stick = makeStick("t73_own_roundtrip", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        save(stick, put(New, "B04"), {QStringLiteral("rekordbox")});
        save(stick, create("Made in Seabass"), both);
        const std::string record = fileBytes(recordOf(stick));
        const auto engine = engineFacts(stick.engine);
        const std::string pdb = fileBytes(stick.pioneer / "rekordbox" / "export.pdb");
        RekordboxExportSyncController page;
        analyze(page, stick);
        const Keys open = tickedKeys(page);
        assert(open.size() == 1);
        seabass::testing::stageLeavingOut(page);
        waitForSave(sessionOf(stick), page, false);
        assert(page.proposalEmpty() && badgeOf(stick).empty() && fileBytes(recordOf(stick)) != record);
        waitForSave(sessionOf(stick), page, true);
        assert(fileBytes(recordOf(stick)) == record && fileBytes(stick.pioneer / "rekordbox" / "export.pdb") == pdb);
        assert(sameFacts(engine, engineFacts(stick.engine), "undone against before the sync"));
        assert(tickedKeys(page) == open && "offered again after Undo");
    }
    // Cancelled after its first change: what was written is recorded.
    {
        const auto stick = makeStick("t73_own_cancelled", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        Changes changes;
        changes.push_back(std::make_unique<CreateThenCancel>(stick.pioneerPath(), stick.enginePath(), "First", both));
        create("Second")(stick, changes, both);
        saveOwn(stick, std::move(changes));
        const auto record = recordNow(stick);
        assert(record.findPlaylistByPath("First") && !record.findPlaylistByPath("Second"));
        sessionOf(stick)->discard();
        assert(look(stick, "cancelled").empty() && badgeOf(stick).empty());
        save(stick, drop("First"), {QStringLiteral("engine")});
        assert(look(stick, "and deleted in Engine").empty());
    }
    const auto importTrack = [](const testing::EngineChangeStick &stick) {
        const fs::path source = stick.root.parent_path() / "t73_own_import_source.flac";
        std::ofstream(source, std::ios::binary) << std::string(100000, 'x');
        d::TrackTags tags;
        tags.title = "Imported";
        tags.artist = "Own";
        tags.bpm = 126.5;
        d::AudioFormat audio;
        audio.durationSeconds = 200.5;
        audio.sampleRateHz = 44100;
        audio.bitsPerSample = 16;
        Changes changes;
        changes.push_back(std::make_unique<ImportTrackChange>(
            pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(), stick.enginePath(),
            d::describeImportedTrack(tags, audio, "/Contents/Own/Imported.flac", "2026-12-24"),
            QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")}, 1));
        saveOwn(stick, std::move(changes));
        fs::remove(source);
    };
    // A track imported into both, and deleted from both again.
    {
        const auto stick = makeStick("t73_own_import", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        const std::size_t tracks = recordNow(stick).tracks.size();
        importTrack(stick);
        assert(recordNow(stick).tracks.size() == tracks + 1);
        assert(look(stick, "imported").empty() && badgeOf(stick).empty());
        DeleteTracksChange::Entry entry;
        const auto rowsOf = [&](const std::vector<d::Track> &all) {
            for (const auto &track : all) {
                if (track.title == "Imported") {
                    entry.filePath = track.filePath;
                    entry.title = track.title;
                    entry.artist = track.artist;
                    entry.rows.push_back(track);
                }
            }
        };
        rowsOf(seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll());
        rowsOf(seabass::infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(stick.engine)).readAll());
        assert(entry.rows.size() == 2);
        entry.rows.push_back(entry.rows.front());  // OneLibrary's, as Browse names it
        entry.rows.back().format = "onelibrary";
        Changes gone;
        gone.push_back(std::make_unique<DeleteTracksChange>(stick.pioneerPath(), stick.enginePath(),
                                                            std::vector<DeleteTracksChange::Entry>{entry}));
        saveOwn(stick, std::move(gone));
        assert(recordNow(stick).tracks.size() == tracks);
        assert(look(stick, "and deleted again").empty() && badgeOf(stick).empty());
    }
    // A track in both that is not in the record yet, with a rating only
    // Engine has: the next save takes it in, so deleting it on the player
    // stays the player's own.
    {
        const auto stick = makeStick("t73_own_engine_stars", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        importTrack(stick);
        sql(stick, "UPDATE Track SET rating = 80 WHERE title = 'Imported';");
        const auto isImported = [](const d::BaselineTrack &t) { return t.pathKey.find("imported") != std::string::npos; };
        auto record = recordNow(stick);
        assert(std::erase_if(record.tracks, isImported) == 1);
        record.trackIndex.invalidate();
        std::string error;
        const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
            stick.root, record, [](const std::string &) {}, &error);
        assert(written && error.empty());
        (void)written;
        save(stick, create("Beside It"), both);
        const auto now = recordNow(stick);
        if (std::count_if(now.tracks.begin(), now.tracks.end(), isImported) != 1) {
            wrong.push_back("stars only in Engine: the track is not in the record");
        }
        sql(stick, "DELETE FROM Track WHERE title = 'Imported';");
        if (!look(stick, "stars only in Engine, then deleted there").empty()) {
            wrong.push_back("stars only in Engine, then deleted there: ticked back");
        }
        assert(wrong.empty());
    }
    // One with cues alike in both goes in with them.
    {
        const auto stick = makeStick("t73_own_engine_stars_cues", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        const auto isN1 = [](const d::BaselineTrack &t) { return t.pathKey.find("-n1-") != std::string::npos; };
        auto record = recordNow(stick);
        const auto was = std::find_if(record.tracks.begin(), record.tracks.end(), isN1);
        assert(was != record.tracks.end() && !was->rating && !was->cues.empty());
        const std::size_t cues = was->cues.size();
        record.tracks.erase(was);
        record.trackIndex.invalidate();
        std::string error;
        const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
            stick.root, record, [](const std::string &) {}, &error);
        assert(written && error.empty());
        (void)written;
        sql(stick, "UPDATE Track SET rating = 80 WHERE filename LIKE 'T73-N1-%';");
        save(stick, create("Beside It"), both);
        const auto now = recordNow(stick);
        const auto is = std::find_if(now.tracks.begin(), now.tracks.end(), isN1);
        assert(is != now.tracks.end() && !is->rating && is->cues.size() == cues && "in, with its cues");
        (void)cues;
    }
    // The playlist file the reading needs cannot be read: the save counts,
    // the record stays whole as it was, its number too.
    {
        const auto stick = makeStick("t73_own_unread", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        const std::string record = fileBytes(recordOf(stick));
        fs::create_directories(seabass::infrastructure::paths::stickPlaylistTracksChildren(stick.root));
        save(stick, put(New, "B04"), both);
        assert(fileBytes(recordOf(stick)) == record);
    }
    std::cout << "ownsaves OK\n";
}

// #455, #456: a folder that holds tracks in Engine has them in rekordbox in
// a playlist Seabass made in it. The folder renamed in rekordbox, that
// playlist with its old name: one rename, saved, and nothing left; then the
// playlist renamed as well: still the folder's own tracks.
void testRenamedFolderWithTracks()
{
    using namespace seabass::gui;
    SyncAnalysisPolicy::reset();
    const auto stick = makeStick("t73_renamed_folder_tracks", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    const QStringList both{QStringLiteral("rekordbox"), QStringLiteral("engine")};
    const QStringList rekordbox{QStringLiteral("rekordbox")};
    std::string file;
    for (const auto &t : seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
        if (t.filePath.find("-B01-") != std::string::npos) {
            file = t.filePath;
        }
    }
    assert(!file.empty());
    Changes changes;
    changes.push_back(std::make_unique<AddToPlaylistChange>(stick.pioneerPath(), stick.enginePath(), "T73 Folder", file,
                                                            QStringLiteral("B01"), both));
    saveOwn(stick, std::move(changes));
    RekordboxExportSyncController page;
    analyze(page, stick);
    sayBadgeAndPage("a track in the folder", stick, page);
    assert(page.proposalEmpty() && page.rows()->rowCount() == 0);

    Changes renamed;
    renamed.push_back(std::make_unique<RenameFolderChange>(stick.pioneerPath(), stick.enginePath(),
                                                           std::vector<std::string>{"T73 Folder"}, "T73 Box", rekordbox));
    saveOwn(stick, std::move(renamed));
    analyze(page, stick);
    sayBadgeAndPage("the folder renamed in rekordbox", stick, page);
    assert(page.rows()->rowCount() == 1 && tickedKeys(page) == std::vector<std::string>{"playlist:4"});
    assert(page.rows()->rows()[0].kind == QStringLiteral("renamePlaylist"));
    seabass::testing::stageLeavingOut(page);
    waitForSave(sessionOf(stick), page, false);
    sayBadgeAndPage("saved", stick, page);
    assert(page.proposalEmpty() && page.rows()->rowCount() == 0);
    const auto facts = engineFacts(stick.engine);

    Changes child;
    child.push_back(std::make_unique<RenamePlaylistChange>(stick.pioneerPath(), stick.enginePath(),
                                                           "T73 Box/T73 Folder tracks", "Mine", rekordbox));
    saveOwn(stick, std::move(child));
    analyze(page, stick);
    sayBadgeAndPage("then its tracks playlist", stick, page);
    assert(page.proposalEmpty() && page.rows()->rowCount() == 0 && "no second playlist");
    assert(sameFacts(facts, engineFacts(stick.engine), "Engine untouched"));
    std::cout << "renamedfoldertracks OK\n";
}

// #455: a folder renamed in rekordbox and a new one made at its old name,
// with a playlist of its own or empty. Saved, Engine has both, the old
// one's playlist still in the old one, and nothing is left.
void testNewFolderAtTheOldName()
{
    using namespace seabass::gui;
    const QStringList rekordbox{QStringLiteral("rekordbox")};
    for (const bool withPlaylist : {true, false}) {
        SyncAnalysisPolicy::reset();
        const auto stick = makeStick(withPlaylist ? "t73_folder_at_old_name" : "t73_empty_folder_at_old_name", "m-after-R3d.db",
                                     "rekordbox-baseline-export128.tsv.gz");
        std::string file;
        for (const auto &t : seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
            if (t.filePath.find("-B01-") != std::string::npos) {
                file = t.filePath;
            }
        }
        assert(!file.empty());
        const auto before = engineFacts(stick.engine);
        const auto save = [&](std::unique_ptr<PendingChange> change) {
            Changes changes;
            changes.push_back(std::move(change));
            saveOwn(stick, std::move(changes));
        };
        save(std::make_unique<RenameFolderChange>(stick.pioneerPath(), stick.enginePath(),
                                                  std::vector<std::string>{"T73 Folder"}, "T73 Box", rekordbox));
        save(std::make_unique<CreateFolderChange>(stick.pioneerPath(), stick.enginePath(), "T73 Folder", rekordbox));
        if (withPlaylist) {
            auto set = std::make_unique<CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), "T73 Folder/Set", rekordbox);
            set->makeFoldersFrom({"T73 Folder", "Set"});
            save(std::move(set));
            save(std::make_unique<AddToPlaylistChange>(stick.pioneerPath(), stick.enginePath(), "T73 Folder/Set", file,
                                                       QStringLiteral("B01"), rekordbox));
        }
        RekordboxExportSyncController page;
        analyze(page, stick);
        sayBadgeAndPage("a new folder at the old name", stick, page);
        for (const auto &key : tickedKeys(page)) {
            std::cout << "  ticked: " << key << "\n";
        }
        seabass::testing::stageLeavingOut(page);
        waitForSave(sessionOf(stick), page, false);
        sayBadgeAndPage("saved", stick, page);
        auto facts = engineFacts(stick.engine);
        for (const auto &[what, value] : facts) {
            std::cout << "  " << what << " = " << value << "\n";
        }
        assert(facts.at("children of T73 Box/") == before.at("children of T73 Folder/"));
        assert(facts.at("list T73 Box/T73 New") == before.at("list T73 Folder/T73 New"));
        if (withPlaylist) {
            assert(facts.at("children of T73 Folder/") == "Set" && facts.at("list T73 Folder/Set") == "B01");
        }
        assert(facts.at("children of (root)").find("T73 Folder") != std::string::npos);
        assert(page.proposalEmpty() && page.rows()->rowCount() == 0);
        analyze(page, stick);
        sayBadgeAndPage("read again", stick, page);
        assert(page.proposalEmpty() && page.rows()->rowCount() == 0);
    }
    std::cout << "folderatoldname OK\n";
}

// #455: a playlist put away in a folder made for it, two deep, and a new one
// started at its name: the folders are made first, though deeper than the
// new one, then the old one moves, then the new one is made.
void testArchivedAndStartedAnew()
{
    using namespace seabass::gui;
    const QStringList rekordbox{QStringLiteral("rekordbox")};
    for (const bool withTrack : {true, false}) {
        SyncAnalysisPolicy::reset();
        const auto stick = makeStick(withTrack ? "t73_archived" : "t73_archived_empty", "m-after-R3d.db",
                                     "rekordbox-baseline-export128.tsv.gz");
        std::string file;
        for (const auto &t : seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
            if (t.filePath.find("-B01-") != std::string::npos) {
                file = t.filePath;
            }
        }
        assert(!file.empty());
        const auto before = engineFacts(stick.engine);
        const auto save = [&](std::unique_ptr<PendingChange> change) {
            Changes changes;
            changes.push_back(std::move(change));
            saveOwn(stick, std::move(changes));
        };
        const QString pioneer = stick.pioneerPath();
        const QString engine = stick.enginePath();
        save(std::make_unique<CreateFolderChange>(pioneer, engine, "Archive", rekordbox));
        save(std::make_unique<CreateFolderChange>(pioneer, engine, "2026", rekordbox, std::vector<std::string>{"Archive"}));
        save(std::make_unique<MovePlaylistChange>(pioneer, engine, std::vector<std::string>{"T73 Order"},
                                                  std::vector<std::string>{"Archive", "2026"}, "", rekordbox));
        save(std::make_unique<CreatePlaylistChange>(pioneer, engine, "T73 Order", rekordbox));
        if (withTrack) {
            save(std::make_unique<AddToPlaylistChange>(pioneer, engine, "T73 Order", file, QStringLiteral("B01"), rekordbox));
        }
        RekordboxExportSyncController page;
        analyze(page, stick);
        sayBadgeAndPage("archived and started anew", stick, page);
        for (const auto &key : tickedKeys(page)) {
            std::cout << "  ticked: " << key << "\n";
        }
        seabass::testing::stageLeavingOut(page);
        waitForSave(sessionOf(stick), page, false);
        sayBadgeAndPage("saved", stick, page);
        const auto facts = engineFacts(stick.engine);
        for (const auto &[what, value] : facts) {
            std::cout << "  " << what << " = " << value << "\n";
        }
        assert(facts.at("children of Archive/") == "2026" && facts.at("children of Archive/2026/") == "T73 Order");
        assert(!before.at("list T73 Order").empty());
        assert(facts.at("list Archive/2026/T73 Order") == before.at("list T73 Order"));
        assert(facts.at("list T73 Order") == (withTrack ? "B01" : ""));
        assert(page.proposalEmpty() && page.rows()->rowCount() == 0);
        analyze(page, stick);
        sayBadgeAndPage("read again", stick, page);
        assert(page.proposalEmpty() && page.rows()->rowCount() == 0);
    }
    std::cout << "archivedanew OK\n";
}

// #455: with a record that asks about every rename, the renames go in the
// plan's order however the DJ answers. A playlist moved into a new folder
// of a renamed one's name, P to Q with Q to R, and a folder and a playlist
// in it both renamed, each answered last one first.
void testRenamesAnsweredBackwards()
{
    using namespace seabass::gui;
    const QStringList rekordbox{QStringLiteral("rekordbox")};
    const QStringList both{QStringLiteral("rekordbox"), QStringLiteral("engine")};
    for (const std::string which : {"folder", "chain", "nested"}) {
        SyncAnalysisPolicy::reset();
        const auto stick = makeStick("t73_backwards_" + which, "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        const QString pioneer = stick.pioneerPath();
        const QString engine = stick.enginePath();
        using Path = std::vector<std::string>;
        const auto save = [&](std::unique_ptr<PendingChange> change) {
            Changes changes;
            changes.push_back(std::move(change));
            saveOwn(stick, std::move(changes));
        };
        const auto joined = [](const Path &titles) {
            std::string path;
            for (const auto &title : titles) {
                path += (path.empty() ? "" : "/") + title;
            }
            return path;
        };
        const auto rename = [&](const Path &at, const std::string &to) {
            save(std::make_unique<RenamePlaylistChange>(pioneer, engine, joined(at), to, rekordbox, at));
        };
        const std::string list = engineFacts(stick.engine).at("list T73 Order");
        assert(!list.empty());
        // In both first, so that the record has them; then it is an older
        // Seabass's, which asks.
        if (which == "chain") {
            save(std::make_unique<CreatePlaylistChange>(pioneer, engine, "Q", both));
        } else {
            save(std::make_unique<CreateFolderChange>(pioneer, engine, "X", both));
            auto in = std::make_unique<CreatePlaylistChange>(pioneer, engine, "X/In", both);
            in->makeFoldersFrom({"X", "In"});
            save(std::move(in));
        }
        {
            std::string error;
            auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
            assert(record && !record->authorUnknown);
            record->authorUnknown = true;
            const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
                stick.root, *record, [](const std::string &) {}, &error);
            assert(written);
            (void)written;
        }
        if (which == "chain") {
            rename({"Q"}, "R");
            rename({"T73 Order"}, "Q");
        } else {
            save(std::make_unique<RenameFolderChange>(pioneer, engine, Path{"X"}, "New", rekordbox));
            if (which == "nested") {
                rename({"New", "In"}, "Inner");
            } else {
                save(std::make_unique<CreateFolderChange>(pioneer, engine, "X", rekordbox));
                save(std::make_unique<MovePlaylistChange>(pioneer, engine, Path{"T73 Order"}, Path{"X"}, "", rekordbox));
            }
        }
        RekordboxExportSyncController page;
        analyze(page, stick);
        sayBadgeAndPage(which, stick, page);
        std::vector<std::string> keys;
        for (const Row &row : page.rows()->rows()) {
            if (row.section == Section::Conflicts) {
                std::cout << "  asked: " << row.header.key << " " << row.header.reasonText << "\n";
                keys.push_back(row.header.key);
            }
        }
        assert(keys.size() == 2);
        for (auto key = keys.rbegin(); key != keys.rend(); ++key) {
            answer(page, *key, true);
        }
        for (const auto &key : tickedKeys(page)) {
            std::cout << "  ticked: " << key << "\n";
        }
        seabass::testing::stageLeavingOut(page);
        waitForSave(sessionOf(stick), page, false);
        const auto facts = engineFacts(stick.engine);
        for (const auto &[what, value] : facts) {
            std::cout << "  " << what << " = " << value << "\n";
        }
        if (which == "chain") {
            assert(facts.at("list Q") == list && facts.at("list R").empty() && !facts.count("list T73 Order"));
        } else if (which == "nested") {
            assert(facts.at("children of New/") == "Inner" && !facts.count("children of X/"));
        } else {
            assert(facts.at("children of New/") == "In" && facts.at("children of X/") == "T73 Order");
            assert(facts.at("list X/T73 Order") == list);
        }
        analyze(page, stick);
        sayBadgeAndPage("read again", stick, page);
        assert(page.proposalEmpty() && page.rows()->rowCount() == 0);
    }
    std::cout << "answeredbackwards OK\n";
}

// #128, #455: the answer "Make D again and move S into it" has the folder
// and the move under one key. A new playlist at the old name of one moved
// into a folder pulls the renames before it ahead, S's among them: D is
// made before that. S is the older one, so it comes before P in the plan.
void testFolderMadeAgainForARenamePulledAhead()
{
    using namespace seabass::gui;
    const QStringList rekordbox{QStringLiteral("rekordbox")};
    const QStringList both{QStringLiteral("rekordbox"), QStringLiteral("engine")};
    SyncAnalysisPolicy::reset();
    const auto stick = makeStick("t73_folderagain", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    const QString pioneer = stick.pioneerPath();
    const QString engine = stick.enginePath();
    const std::string enginePath = pathToUtf8(stick.engine);
    using Path = std::vector<std::string>;
    const auto save = [&](std::unique_ptr<PendingChange> change) {
        Changes changes;
        changes.push_back(std::move(change));
        saveOwn(stick, std::move(changes));
    };
    const std::string list = engineFacts(stick.engine).at("list T73 Order");
    assert(!list.empty());
    save(std::make_unique<CreateFolderChange>(pioneer, engine, "D", both));
    save(std::make_unique<CreateFolderChange>(pioneer, engine, "F", both));
    save(std::make_unique<CreatePlaylistChange>(pioneer, engine, "P", both));
    assert(seabass::infrastructure::engine::deleteEnginePlaylistById(
               enginePath, seabass::infrastructure::engine::resolveEnginePlaylistId(enginePath, Path{"D"})) > 0);
    save(std::make_unique<MovePlaylistChange>(pioneer, engine, Path{"T73 Order"}, Path{"D"}, "", rekordbox));
    save(std::make_unique<MovePlaylistChange>(pioneer, engine, Path{"P"}, Path{"F"}, "", rekordbox));
    save(std::make_unique<CreatePlaylistChange>(pioneer, engine, "P", rekordbox));

    RekordboxExportSyncController page;
    analyze(page, stick);
    sayBadgeAndPage("folderagain", stick, page);
    std::vector<std::string> asked;
    for (const Row &row : page.rows()->rows()) {
        if (row.section == Section::Conflicts) {
            std::cout << "  asked: " << row.header.key << " " << row.header.reasonText << "\n";
            asked.push_back(row.header.key);
        }
    }
    assert(asked.size() == 1);
    answer(page, asked.front(), true);
    for (const auto &key : tickedKeys(page)) {
        std::cout << "  ticked: " << key << "\n";
    }
    seabass::testing::stageLeavingOut(page);
    waitForSave(sessionOf(stick), page, false);
    const auto facts = engineFacts(stick.engine);
    for (const auto &[what, value] : facts) {
        std::cout << "  " << what << " = " << value << "\n";
    }
    assert(facts.at("children of D/") == "T73 Order" && facts.at("children of F/") == "P");
    assert(facts.at("list D/T73 Order") == list && facts.count("list P") == 1);
    analyze(page, stick);
    sayBadgeAndPage("read again", stick, page);
    assert(page.proposalEmpty() && page.rows()->rowCount() == 0);
    std::cout << "folderagain OK\n";
}

// #559, review SHOULD 8: the whole chain. Browse makes "Mine" holding one
// track and puts two tracks into rekordbox's "T73 Order"; its save marks
// them in the record. The record is then as a build before the mark left
// it for the two entries (of no known maker). rekordbox's next export has
// none of it. Sync asks about "Mine" and, in one question, about the two
// entries; nothing of it is ticked. Answered either way and saved, the
// next Sync asks nothing more about them.
void testSeabassAddedChain()
{
    using namespace seabass::gui;
    namespace local = seabass::infrastructure::local;
    namespace rbx = seabass::infrastructure::rekordbox;
    SyncAnalysisPolicy::reset();
    const QStringList both{QStringLiteral("rekordbox"), QStringLiteral("engine")};
    int failed = 0;
    const auto expect = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            ++failed;
            std::cerr << "FAIL #559 chain: " << what << "\n";
        }
    };
    for (const bool keep : {true, false}) {
        const std::string side = keep ? "kept: " : "taken out: ";
        const auto stick =
            makeStick(keep ? "t73_added_keep" : "t73_added_out", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        const QString pioneer = stick.pioneerPath();
        const QString engine = stick.enginePath();
        const auto readRows = [&] { return rbx::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll(); };
        const auto inList = [](const d::Track &t, const std::string &list) {
            return std::any_of(t.playlists.begin(), t.playlists.end(),
                               [&](const d::PlaylistMembership &m) { return m.name == list; });
        };
        std::vector<d::Track> outside;
        for (const auto &t : readRows()) {
            if (!inList(t, "T73 Order") && outside.size() < 2) {
                outside.push_back(t);
            }
        }
        assert(outside.size() == 2);
        std::string error;
        const auto before = local::readRekordboxBaseline(stick.root, &error);
        assert(before && before->findPlaylistByPath("T73 Order"));
        const std::vector<std::string> orderBefore = before->findPlaylistByPath("T73 Order")->members;
        {
            Changes c;
            c.push_back(std::make_unique<CreatePlaylistChange>(pioneer, engine, "Mine", both));
            saveOwn(stick, std::move(c));
        }
        {
            Changes c;
            c.push_back(std::make_unique<AddToPlaylistChange>(pioneer, engine, "Mine", outside[0].filePath,
                                                              QString::fromStdString(outside[0].title), both));
            for (const auto &t : outside) {
                c.push_back(std::make_unique<AddToPlaylistChange>(pioneer, engine, "T73 Order", t.filePath,
                                                                  QString::fromStdString(t.title), both));
            }
            saveOwn(stick, std::move(c));
        }
        auto record = local::readRekordboxBaseline(stick.root, &error);
        assert(record && !record->authorUnknown && record->marksOwnAdditions);
        const d::BaselinePlaylist *mine = record->findPlaylistByPath("Mine");
        const d::BaselinePlaylist *order = record->findPlaylistByPath("T73 Order");
        assert(mine && order);
        const std::uint32_t mineId = mine->id;
        const std::uint32_t orderId = order->id;
        std::vector<std::string> added;
        for (const auto &key : order->members) {
            if (std::find(orderBefore.begin(), orderBefore.end(), key) == orderBefore.end()) {
                added.push_back(key);
            }
        }
        expect(added.size() == 2, side + "the record takes the two entries, got " + std::to_string(added.size()));
        expect(d::itemOrigin(*record, d::playlistItemKey(mineId)) == d::ItemOrigin::Seabass,
               side + "the record marks Browse's playlist as Seabass's");
        for (const auto &key : added) {
            expect(d::itemOrigin(*record, d::memberItemKey(orderId, key)) == d::ItemOrigin::Seabass,
                   side + "the record marks Browse's entry " + key);
            d::setItemOrigin(*record, d::memberItemKey(orderId, key), d::ItemOrigin::Unknown);
        }
        assert(local::writeRekordboxBaseline(stick.root, *record, [](const std::string &) {}, &error));
        // rekordbox's next export, without any of it.
        {
            std::set<std::uint32_t> ids;
            for (const auto &t : outside) {
                ids.insert(static_cast<std::uint32_t>(std::stoul(t.sourceId)));
            }
            rbx::PdbRowWriter writer(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
            assert(writer.deletePlaylist(mineId) > 0);
            assert(writer.removePlaylistEntries(orderId, ids) == 2);
            assert(writer.commit());
        }
        RekordboxExportSyncController page;
        analyze(page, stick);
        std::string mineKey;
        std::string groupKey;
        for (const Row &row : page.rows()->rows()) {
            const auto *del = row.edit ? std::get_if<d::PlaylistDelete>(&*row.edit) : nullptr;
            const auto *member = row.edit ? std::get_if<d::MembershipEdit>(&*row.edit) : nullptr;
            expect(!(row.included && del), side + "no ticked delete: " + row.header.reasonText);
            expect(!(row.included && member && member->kind == d::MembershipEdit::Kind::Remove),
                   side + "no ticked removal of an entry: " + row.header.reasonText);
            if (row.section != Section::Conflicts) {
                continue;
            }
            std::cout << "  asked: " << row.header.key << " " << row.header.reasonText << "\n";
            if (row.header.reasonText == "Seabass added this playlist; rekordbox doesn't have it.") {
                mineKey = row.header.key;
            } else if (row.header.reasonText.starts_with("rekordbox no longer has these 2 tracks in \"T73 Order\"")) {
                groupKey = row.header.key;
            }
        }
        expect(!mineKey.empty(), side + "\"Mine\" is asked as Seabass's");
        expect(!groupKey.empty(), side + "the two entries are one question");
        if (!mineKey.empty() && !groupKey.empty()) {
            answer(page, mineKey, !keep);
            answer(page, groupKey, !keep);
            seabass::testing::stageLeavingOut(page);
            assert(page.errorMessage().isEmpty());
            waitForSave(sessionOf(stick), page, false);
            const auto facts = engineFacts(stick.engine);
            expect((facts.count("list Mine") == 1) == keep, side + "Engine DJ's \"Mine\" as answered");
            const std::string list = facts.count("list T73 Order") ? facts.at("list T73 Order") : std::string();
            for (const auto &t : outside) {
                const bool there = list.find(shortName(t.filename)) != std::string::npos;
                expect(there == keep, side + "Engine DJ's \"T73 Order\" holds " + t.title + " as answered");
            }
            // The next Sync: nothing more about them, asked or ticked.
            analyze(page, stick);
            for (const Row &row : page.rows()->rows()) {
                std::cout << "  then: " << row.header.key << " " << row.header.reasonText << "\n";
                const auto *del = row.edit ? std::get_if<d::PlaylistDelete>(&*row.edit) : nullptr;
                const auto *member = row.edit ? std::get_if<d::MembershipEdit>(&*row.edit) : nullptr;
                expect(row.section != Section::Conflicts, side + "the second Sync asks nothing: " + row.header.reasonText);
                expect(!(row.included && (del || member)), side + "the second Sync ticks nothing about them");
            }
        }
    }
    assert(failed == 0);
    std::cout << "seabassadded: Browse's additions, an export without them, Sync asks, both answers hold OK\n";
}

// #559 review round 2, MUST 3b: rekordbox's export drops c from "T73
// Order" and changes something else as well (an entry of another playlist
// goes), which stays open for the next Sync. Before that Sync, Browse puts c
// back into "T73 Order" on rekordbox's side (Engine has it all along). The
// save's record marks c as Seabass's although nothing else of it changes;
// the Sync after it keeps the mark, and the next export without c asks
// about its removal instead of ticking it.
void testPutBackWhileExportOpen()
{
    using namespace seabass::gui;
    namespace local = seabass::infrastructure::local;
    namespace rbx = seabass::infrastructure::rekordbox;
    SyncAnalysisPolicy::reset();
    int failed = 0;
    const auto expect = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            ++failed;
            std::cerr << "FAIL #559 put back: " << what << "\n";
        }
    };
    const auto stick = makeStick("t73_putback", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    const auto readRows = [&] { return rbx::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll(); };
    const auto inList = [](const d::Track &t, const std::string &list) {
        return std::any_of(t.playlists.begin(), t.playlists.end(),
                           [&](const d::PlaylistMembership &m) { return m.name == list; });
    };
    std::string error;
    const auto record = local::readRekordboxBaseline(stick.root, &error);
    assert(record && error.empty() && record->marksOwnAdditions);
    const d::BaselinePlaylist *order = record->findPlaylistByPath("T73 Order");
    assert(order && !order->members.empty());
    const std::uint32_t orderId = order->id;
    // Another playlist with an entry, whose removal stays open.
    const d::BaselinePlaylist *other = nullptr;
    for (const auto &playlist : record->playlists) {
        if (!playlist.folder && playlist.id != orderId && !playlist.members.empty()) {
            other = &playlist;
            break;
        }
    }
    assert(other);
    const std::uint32_t otherId = other->id;
    const std::string otherPath = other->path;
    std::optional<d::Track> c;
    std::optional<d::Track> elsewhere;
    for (const auto &t : readRows()) {
        if (!c && inList(t, "T73 Order")) {
            c = t;
        } else if (!elsewhere && inList(t, otherPath) && !inList(t, "T73 Order")) {
            elsewhere = t;
        }
    }
    assert(c && elsewhere);
    std::string cMember;  // the record's key of c's entry
    {
        std::string file = c->filename;
        std::transform(file.begin(), file.end(), file.begin(), [](unsigned char ch) { return std::tolower(ch); });
        for (const auto &member : record->findPlaylist(orderId)->members) {
            if (member.ends_with("/" + file)) {
                cMember = member;
            }
        }
    }
    assert(!cMember.empty());
    const std::string cKey = d::memberItemKey(orderId, cMember);
    const auto dropC = [&](bool alsoOther) {
        rbx::PdbRowWriter writer(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        assert(writer.removePlaylistEntries(orderId, {static_cast<std::uint32_t>(std::stoul(c->sourceId))}) == 1);
        if (alsoOther) {
            assert(writer.removePlaylistEntries(otherId, {static_cast<std::uint32_t>(std::stoul(elsewhere->sourceId))})
                   == 1);
        }
        assert(writer.commit());
    };
    dropC(true);
    {
        Changes changes;
        changes.push_back(std::make_unique<AddToPlaylistChange>(stick.pioneerPath(), stick.enginePath(), "T73 Order",
                                                                c->filePath, QString::fromStdString(c->title),
                                                                QStringList{QStringLiteral("rekordbox")}));
        saveOwn(stick, std::move(changes));
    }
    const auto afterSave = local::readRekordboxBaseline(stick.root, &error);
    assert(afterSave && error.empty());
    expect(d::itemOrigin(*afterSave, cKey) == d::ItemOrigin::Seabass,
           "the save's record marks c, put back, as Seabass's (" + cKey + ")");

    // The next Sync takes the other playlist's change; c stays Seabass's.
    RekordboxExportSyncController page;
    analyze(page, stick);
    bool otherOffered = false;
    for (const Row &row : page.rows()->rows()) {
        std::cout << "  first: " << (row.included ? "[x] " : "[ ] ") << row.header.key << " " << row.header.reasonText
                  << "\n";
        otherOffered = otherOffered || (row.included && row.header.key.rfind("member:" + std::to_string(otherId) + ":", 0) == 0);
    }
    expect(otherOffered, "the other change is still open at the Sync");
    seabass::testing::stageLeavingOut(page);
    assert(page.errorMessage().isEmpty());
    waitForSave(sessionOf(stick), page, false);
    const auto afterSync = local::readRekordboxBaseline(stick.root, &error);
    assert(afterSync && error.empty());
    expect(d::itemOrigin(*afterSync, cKey) == d::ItemOrigin::Seabass, "after the Sync c is still Seabass's");

    // rekordbox's next export, without c again.
    dropC(false);
    analyze(page, stick);
    bool asked = false;
    for (const Row &row : page.rows()->rows()) {
        std::cout << "  then: " << (row.included ? "[x] " : "[ ] ") << row.header.key << " " << row.header.reasonText
                  << "\n";
        const auto *member = row.edit ? std::get_if<d::MembershipEdit>(&*row.edit) : nullptr;
        if (member && member->kind == d::MembershipEdit::Kind::Remove && member->playlistPath == "T73 Order") {
            expect(!row.included, "c's removal is not ticked: " + row.header.reasonText);
        }
        asked = asked || (row.section == Section::Conflicts && row.header.reasonText.find("T73 Order") != std::string::npos);
    }
    expect(asked, "c's removal is a question");
    assert(failed == 0);
    std::cout << "putback: an entry Browse put back while the export's other change was open stays Seabass's OK\n";
}

// Library Health's Repair Moved Files points the rows at the file where
// it is now; then an export from rekordbox's computer, which never saw the
// move, comes with the old path (#559). Tagged, the track pairs by title
// and artist with Engine's row at the new path: no row for it. Without a
// title and an artist on Engine's row nothing pairs them, and the removal
// of Engine's row is offered, not ticked, and says why (#582; here also
// as it is in a playlist).
void testMovedThenOldExport(bool untagged)
{
    using namespace seabass::gui;
    namespace rbx = seabass::infrastructure::rekordbox;
    SyncAnalysisPolicy::reset();
    const auto stick = makeStick(untagged ? "t73_movedold_untagged" : "t73_movedold", "m-after-R3d.db",
                                 "rekordbox-baseline-export128.tsv.gz");
    if (untagged) {
        sqlite3 *handle = nullptr;
        assert(sqlite3_open_v2(stick.db.c_str(), &handle, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
        const int rc = sqlite3_exec(handle, "UPDATE Track SET title = NULL, artist = NULL WHERE filename LIKE 'T73-B03%';",
                                    nullptr, nullptr, nullptr);
        assert(rc == SQLITE_OK && sqlite3_changes(handle) == 1);
        sqlite3_close(handle);
    }
    const fs::path pdb = stick.pioneer / "rekordbox" / "export.pdb";
    fs::path oldName = stick.root.filename();
    oldName += "-old-export.pdb";
    const fs::path oldExport = stick.root / ".." / oldName;
    fs::copy_file(pdb, oldExport, fs::copy_options::overwrite_existing);

    // Repair Moved Files: B03 renamed (export.pdb keeps a path's length,
    // and a name one letter apart reads as maybe one file), both rows
    // pointed at it.
    const d::Track rekordboxRow = rekordboxRowOf(stick, "B03");
    std::optional<d::Track> engineRow;
    for (const auto &t : seabass::infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(stick.engine)).readAll()) {
        if (t.filename == rekordboxRow.filename) {
            engineRow = t;
        }
    }
    assert(engineRow && (engineRow->title.empty() && engineRow->artist.empty()) == untagged);
    d::MovedFileFinding finding;
    d::Track r = rekordboxRow;
    r.format = "rekordbox";
    d::Track e = *engineRow;
    e.format = "engine";
    finding.rows = {r, e};
    finding.expectedPath = r.filePath;
    const fs::path from = pathFromUtf8(r.filePath);
    std::string movedName = pathToUtf8(from.filename());
    movedName.replace(movedName.find("click-44k-106bpm"), 16, "moved-to-another");
    const fs::path to = from.parent_path() / movedName;
    fs::rename(from, to);
    d::Track file;
    file.filePath = pathToUtf8(to);
    file.fileSizeBytes = fs::file_size(to);
    assert(relinkRefusalFor(stick.pioneerPath(), finding, file.filePath).empty());
    {
        Changes changes;
        changes.push_back(std::make_unique<RelinkMovedFileChange>(stick.pioneerPath(), stick.enginePath(), finding, file));
        saveOwn(stick, std::move(changes));
    }
    assert(rekordboxRowOf(stick, "B03").filePath == file.filePath);
    const std::string oldKey = Base + "t73-b03-click-44k-106bpm.flac";
    const std::string newKey = Base + "t73-b03-moved-to-another.flac";

    // rekordbox's next export, from a collection with the old path, after
    // the relink's record (two commits: one more than the relink's).
    fs::copy_file(oldExport, pdb, fs::copy_options::overwrite_existing);
    fs::remove(oldExport);
    for (const int stars : {5, 4}) {
        rbx::PdbRowWriter writer(pathToUtf8(pdb));
        assert(writer.setTrackRating(static_cast<std::uint32_t>(std::stoul(rekordboxRowOf(stick, "B02").sourceId)),
                                     stars));
        assert(writer.commit());
    }
    assert(rekordboxRowOf(stick, "B03").filePath != file.filePath);

    RekordboxExportSyncController page;
    analyze(page, stick);
    int failed = 0;
    const auto expect = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            std::cerr << "FAIL movedold" << " : " << what << "\n";
            ++failed;
        }
    };
    std::string seen;
    int removals = 0;
    int notAdded = 0;
    int ticked = 0;
    bool saysWhy = false;
    for (const Row &row : page.rows()->rows()) {
        const std::string &key = row.header.key;
        seen += "\n  " + std::string(row.included ? "[x] " : "[ ] ") + key + " " + row.header.reasonText;
        if (key.find("t73-b03") == std::string::npos) {
            continue;
        }
        ticked += row.included ? 1 : 0;
        removals += row.section == Section::TracksToRemove && key == "track:" + newKey ? 1 : 0;
        saysWhy = saysWhy
            || (row.section == Section::TracksToRemove
                && row.header.reasonText.find("it has no title or no artist") != std::string::npos);
        notAdded += row.section == Section::NotAdded && key == "track:" + oldKey ? 1 : 0;
    }
    expect(ticked == 0, "nothing about B03 is ticked:" + seen);
    if (untagged) {
        expect(removals == 1 && notAdded == 1, "Engine's row at the new path offered for removal, the old path not added:" + seen);
        expect(saysWhy, "the removal says it has no title or no artist (#582):" + seen);
    } else {
        expect(removals == 0 && notAdded == 0, "paired by title and artist, no row for B03:" + seen);
    }
    assert(failed == 0);
    std::cout << "movedold" << (untagged ? " untagged" : "") << ": a moved file and an old export, nothing ticked OK\n";
}

// The mark of a genre edited in Browse (#370) along the path it lives on:
// the edit, a Sync save about another track that keeps the mark, then an
// export that brings rekordbox's old genre back. Sync asks, and never ticks
// the old genre over the edit. The record stays in step throughout, as the
// saves of this Seabass leave it: nothing in it is forced.
void testGenreMark()
{
    namespace local = seabass::infrastructure::local;
    const auto stick = makeStick("t73_genremark", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    const std::string b01 = Base + "t73-b01-click-44k-102bpm.flac";
    const std::string genreKey = d::genreItemKey(b01);
    const std::string b01File = rekordboxRowOf(stick, "B01").filePath;
    LibraryEditSession *session = sessionOf(stick);
    RekordboxExportSyncController page;
    analyze(page, stick);
    const auto browseGenre = [&](const std::string &genre) {
        auto change = std::make_unique<seabass::gui::TrackFieldEditChange>(
            stick.pioneerPath(), stick.enginePath(), b01File, "B01",
            seabass::gui::TrackFieldValue{seabass::gui::TrackField::Genre, std::nullopt, genre},
            seabass::gui::findTrackRows(stick.pioneerPath(), stick.enginePath(), b01File));
        assert(session->stage(std::move(change)));
        waitForSave(session, page, false);
        assert(rekordboxRowOf(stick, "B01").genre == genre);
    };
    const auto mark = [&]() -> std::optional<std::string> {
        std::string error;
        const auto record = local::readRekordboxBaseline(stick.root, &error);
        assert(record && error.empty());
        assert(!record->authorUnknown && "the record is in step: nothing forced");
        const auto at = record->declined.find(genreKey);
        return at == record->declined.end() ? std::nullopt : std::optional<std::string>(at->second);
    };
    const auto rowIn = [&](Section section) {
        for (const Row &r : page.rows()->rows()) {
            if (r.section == section && r.header.key == genreKey) {
                return true;
            }
        }
        return false;
    };
    const auto syncAnotherRating = [&](int stars) {
        exportRating(stick, "B02", stars);
        analyze(page, stick);
        assert(!rowIn(Section::Conflicts) && !rowIn(Section::MetadataToEngine) && !rowIn(Section::EngineOwnKept)
               && "nothing offered for B01's genre");
        seabass::testing::stageLeavingOut(page);
        assert(page.errorMessage().isEmpty());
        waitForSave(session, page, false);
    };
    // The genre rekordbox has: set in every library, then levelled by a
    // Sync save, so the record's companion holds it.
    browseGenre("House");
    syncAnotherRating(3);
    // The DJ edits it in Browse.
    browseGenre("Deep House");
    assert(mark() == std::optional<std::string>(d::seabassGenreMarker("Deep House")) && "the record says Seabass wrote it");
    // A Sync save about another track keeps the mark: rekordbox holds the
    // genre written.
    syncAnotherRating(2);
    assert(mark() == std::optional<std::string>(d::seabassGenreMarker("Deep House"))
           && "a real Sync save carries the mark");
    // rekordbox's next export brings its own genre back.
    {
        seabass::infrastructure::rekordbox::PdbRowWriter writer(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        assert(writer.setTrackGenre(static_cast<std::uint32_t>(std::stoul(rekordboxRowOf(stick, "B01").sourceId)),
                                    "House"));
        assert(writer.commit());
    }
    analyze(page, stick);
    assert(rowIn(Section::Conflicts) && "the old genre back is asked about");
    assert(!rowIn(Section::MetadataToEngine) && "and never ticked over the edit");
    std::cout << "genremark: a Browse genre's mark survives a Sync save, and the export's old genre asks OK\n";
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 3) {
        std::cerr << "usage: testshark_t73_test <tests/fixtures/testshark_t73> fixture|proposal|save|insync|replay|analysis|create|cuesync|folder|reused|reusedrenamed|renamedparent|conflictedparent|deleteunderunticked|deletechained|deletebesiderenamed|deletebesiderenamedcreate|foldermovedout|folderholdsown|reusedpulled|reusedpath|kindrefused|remembered|genremark|movedold|movedolduntagged\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    // Every line out before an assert ends the process.
    std::cout << std::unitbuf;
    g_fixture = pathFromUtf8(argv[1]);
    const std::string which = argv[2];
    const fs::path scratch = testing::scratchRoot() / ("testshark_t73_" + which);
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    // Tests what a selection stages: the list opens ticked, and stageSelected()
    // stages it.
    seabass::gui::RekordboxExportSyncController::setStageByHandForTesting(true);

    if (which == "fixture") {
        testFixture();
    } else if (which == "proposal") {
        testProposal();
    } else if (which == "unmarked") {
        testUnmarked();
    } else if (which == "masterids") {
        testMasterIds();
    } else if (which == "movedold") {
        testMovedThenOldExport(false);
    } else if (which == "movedolduntagged") {
        testMovedThenOldExport(true);
    } else if (which == "putback") {
        testPutBackWhileExportOpen();
    } else if (which == "seabassadded") {
        testSeabassAddedChain();
    } else if (which == "save") {
        testSaveUndoSave();
        testOneOfTheRows();
    } else if (which == "insync") {
        testInSync();
    } else if (which == "replay") {
        testReplay();
    } else if (which == "analysis") {
        testAnalysis();
    } else if (which == "analysisconflict") {
#ifdef SEABASS_HAVE_TAGLIB
        testAnalysisConflict();
#else
        std::cerr << "analysisconflict: needs TagLib\n";
        return 1;
#endif
    } else if (which == "create") {
        testCreate();
    } else if (which == "cuesync") {
        testCueSync();
    } else if (which == "folder") {
        testFolderRenameWithEmptyPlaylist();
    } else if (which == "reused") {
        testReusedId();
    } else if (which == "reusedrenamed") {
        testReusedInRenamedFolder();
    } else if (which == "renamedparent") {
        testCreateInRenamedFolder();
    } else if (which == "conflictedparent") {
        testCreateInConflictedFolder();
    } else if (which == "deleteunderunticked") {
        testDeleteUnderUntickedRename();
    } else if (which == "deletechained") {
        testDeleteUnderChainedRenames();
    } else if (which == "deletebesiderenamed") {
        testDeleteBesideRenamedFolder(false);
    } else if (which == "deletebesiderenamedcreate") {
        testDeleteBesideRenamedFolder(true);
    } else if (which == "foldermovedout") {
        testFolderDeleteWithUntickedMoveOut();
    } else if (which == "folderholdsown") {
        testFolderDeleteHoldingEngineOwn();
    } else if (which == "reusedpulled") {
        testReusedAfterPulledRename();
    } else if (which == "reusedpath") {
        testReusedAtAPathEngineHas();
    } else if (which == "kindrefused") {
        testKindChangedRefused();
    } else if (which == "remembered") {
        testRemembered();
    } else if (which == "leftover") {
        testLeftover();
    } else if (which == "cutoff") {
        testCutOff();
    } else if (which == "renamedfoldertracks") {
        testRenamedFolderWithTracks();
    } else if (which == "folderatoldname") {
        testNewFolderAtTheOldName();
    } else if (which == "archivedanew") {
        testArchivedAndStartedAnew();
    } else if (which == "answeredbackwards") {
        testRenamesAnsweredBackwards();
    } else if (which == "folderagain") {
        testFolderMadeAgainForARenamePulledAhead();
    } else if (which == "ownsaves") {
        testOwnSaves();
    } else if (which == "genremark") {
        testGenreMark();
    } else {
        std::cerr << "unknown case " << which << "\n";
        return 2;
    }
    std::cout << "testshark_t73_test " << which << ": OK\n";
    return 0;
}
