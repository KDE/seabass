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
// conflictedparent  Not a hardware step (#128): a new playlist inside a
//           folder under an open conflict waits for its answer, and a
//           folder left out of Engine is not made with it
//           (testCreateInConflictedFolder).
// foldermovedout  Not a hardware step (#137): a folder's delete goes with
//           the move of a playlist out of it; the move unticked, the
//           playlist survives (testFolderDeleteWithUntickedMoveOut).
// folderholdsown  Not a hardware step (#137): a folder's delete is refused
//           while Engine's copy holds a playlist of its own, by the plan
//           and by the save (testFolderDeleteHoldingEngineOwn).
// kindrefused  Not a hardware step (#124): nothing inside a refused folder
//           is made by a save (testKindChangedRefused).
//
// argv[1]: tests/fixtures/testshark_t73, argv[2]: the case.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSignalSpy>
#include <QThread>

#include <algorithm>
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
#include <sstream>
#include <string>
#include <variant>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "engine_chain_check.hpp"
#include "engine_change_fixture.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "gui/media_controller.hpp"
#include "gui/rekordbox_export_sync_controller.hpp"
#include "gui/rekordbox_export_sync_list_model.hpp"
#include "gui/stick_read_marks.hpp"
#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#endif
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "rekordbox_baseline_fixture.hpp"
#include "scratch_path.hpp"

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
    std::error_code ec;
    testing::copyPioneerFixture(g_fixture / "stick" / "PIONEER", stick.pioneer, ec);
    assert(!ec && "the fixture's PIONEER copies");
    fs::copy(g_fixture / "stick" / "Contents", stick.root / "Contents", fs::copy_options::recursive, ec);
    assert(!ec && "the fixture's audio copies");
    fs::create_directories(stick.engine / "Database2");
    fs::copy_file(g_fixture / "engine" / engineDb, stick.engine / "Database2" / "m.db", ec);
    assert(!ec && "the Engine state copies");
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
    stick.db = pathToUtf8(stick.engine / "Database2" / "m.db");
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
    QSignalSpy busy(&controller, &RekordboxExportSyncController::busyChanged);
    for (int i = 0; i < 3000 && controller.busy(); ++i) {
        busy.wait(100);
    }
    assert(!controller.busy());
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

// The stick as it is now counts as what the page shows.
void pageHasRead(const testing::EngineChangeStick &stick)
{
    auto &marks = seabass::gui::StickReadMarks::instance();
    const std::string root = testing::stickRootOf(stick);
    marks.forget(root);
    for (const char *format : {"rekordbox", "engine"}) {
        const auto now = seabass::gui::databaseMarks(format, stick.root);
        marks.publish(root, format, seabass::gui::marksOfRead(format, now, now));
    }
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
    for (int i = 0; i < 1200 && finished.isEmpty(); ++i) {
        finished.wait(100);
    }
    assert(!finished.isEmpty() && "the save finished");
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
            const std::string to = e.direction == d::MetadataEdit::Direction::ToEngine ? "Engine" : "rekordbox";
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
        "rating to Engine " + b01 + ": 4",
        "comment to Engine " + b01 + ": \"T73 comment\"",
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

void assertGoldenProposal(RekordboxExportSyncController &controller)
{
    assert(controller.hasBaseline());
    assert(controller.baselineSequence() == 40);
    assert(controller.currentSequence() == 128);
    assert(controller.introText()
           == QStringLiteral("Compared with how this stick looked when Seabass last saved it, export 40."));
    const auto got = listed(controller);
    assert(sameList(expectedProposal(), got));
    assert(controller.checkedCount() == 24);
    assert(controller.conflictCount() == 0);
    const QVariantMap counts = controller.sectionCounts();
    const std::map<QString, int> want{{"conflicts", 0},        {"playlists", 5},          {"tracksToAdd", 3},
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
    std::cout << "proposal: export 128 against the record at 40 is R3b-proposal-final.txt's 24 rows OK\n";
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
    controller.stageSelected();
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
    controller.stageSelected();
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

// Track id by the file's short name ("B01", "N1").
std::int64_t trackIdOf(const testing::EngineChangeStick &stick, const std::string &name)
{
    return testing::sqlScalar(stick.db, "SELECT id FROM Track WHERE filename LIKE 'T73-" + name + "-%';");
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
        seabass::infrastructure::engine::removeFromEnginePlaylist(enginePath, "Old Folder/T73 New", std::stoll(row[0]));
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
    controller.stageSelected();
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
        controller.stageSelected();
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
    assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, "T73 Folder/T73 Old") > 0);
    assert(seabass::infrastructure::engine::addToEnginePlaylist(enginePath, "T73 Folder/T73 Old",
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
        want.insert("[x] rating to Engine " + track.pathKey + ": " + std::to_string(track.rating == 5 ? 3 : 5));
    }
    assert(record->tracks.size() >= 11 && "with the four playlist rows, 15 Engine changes");
    assert(sameList(want, got));
    controller.stageSelected();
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
        assert(!session->lastSaveBackupIds().empty());
        for (const QString &id : session->lastSaveBackupIds()) {
            std::cout << "    backup record " << id.toStdString() << "\n";
            if (!id.endsWith(QStringLiteral("-rekordbox-export-sync"))) {
                std::cerr << "FAIL: the save's backup is filed as " << id.toStdString() << "\n";
            }
            assert(id.endsWith(QStringLiteral("-rekordbox-export-sync")));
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
    assert(seabass::infrastructure::engine::deleteEnginePlaylist(enginePath, "T73 Folder") > 0);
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
    controller.stageSelected();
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
    assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, "T73 Old Home") > 0);
    if (moved) {
        order->path = "T73 Old Home/T73 Order";
        order->parentId = homeId;
        assert(seabass::infrastructure::engine::renameEnginePlaylist(enginePath, "T73 Order", "T73 Old Home/T73 Order"));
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

    controller.stageSelected();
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
        assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, "T73 Old Home/T73 Mine") > 0);
        assert(seabass::infrastructure::engine::addToEnginePlaylist(enginePath, "T73 Old Home/T73 Mine",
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
        controller.stageSelected();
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
        // Made after the analysis: what the plan could not see. And not
        // seen as somebody else's write either, which would end the save
        // before the delete is tried (#627).
        const std::string enginePath = pathToUtf8(stick.engine);
        assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, "T73 Old Home/T73 Mine") > 0);
        pageHasRead(stick);
        controller.stageSelected();
        assert(controller.errorMessage().isEmpty());
        LibraryEditSession *session = sessionOf(stick);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        for (int i = 0; i < 1200 && finished.isEmpty(); ++i) {
            finished.wait(100);
        }
        assert(!finished.isEmpty());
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

// #124 on the page, saved: the record at 128 and Engine hold "T73 Old"
// (B01) under the id rekordbox now gives the new folder "T73 NewF", which
// holds "T73 NewF/T73 Kid" (B07); Engine's "T73 Old" also holds B02 since
// the record. One refusal for the folder, one for the playlist in it;
// saved with everything ticked, Engine has neither "T73 NewF" nor "T73
// Kid" and keeps "T73 Old", and the next analysis refuses again.
void testKindChangedRefused()
{
    const auto stick = makeStick("t73_kind_refused", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
    std::string error;
    auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    assert(record && error.empty());
    const d::BaselineTrack *b01 = recordedTrack(*record, "b01");
    const d::BaselineTrack *b07 = recordedTrack(*record, "b07");
    assert(b01 && b07 && b07->pdbId);
    std::uint32_t folderId = 0;
    std::uint32_t kidId = 0;
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        folderId = pdb.createPlaylist(0, "T73 NewF", true);
        kidId = pdb.createPlaylist(folderId, "T73 Kid", false);
        assert(folderId && kidId);
        assert(pdb.appendPlaylistEntries(kidId, {b07->pdbId}) == 1);
        // A change of its own, so every round has a save.
        assert(pdb.setTrackRating(b07->pdbId, b07->rating == 5 ? 3 : 5));
        assert(pdb.commit());
    }
    record->playlists.push_back(d::BaselinePlaylist{folderId, 0, false, "T73 Old", {b01->pathKey}});
    assert(seabass::infrastructure::local::writeRekordboxBaseline(stick.root, *record, [](const std::string &) {},
                                                                    &error));
    const std::string enginePath = pathToUtf8(stick.engine);
    assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, "T73 Old") > 0);
    assert(seabass::infrastructure::engine::addToEnginePlaylist(enginePath, "T73 Old", trackIdOf(stick, "B01")));
    assert(seabass::infrastructure::engine::addToEnginePlaylist(enginePath, "T73 Old", trackIdOf(stick, "B02")));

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
        controller.stageSelected();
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
    assert(old && old->path == "T73 Old" && !old->folder && old->members == std::vector<std::string>{b01->pathKey});
    assert(!after->findPlaylist(kidId));
    std::cout << "kindrefused: nothing of a refused folder is made, and it is refused again OK\n";
}

struct KindChange
{
    std::uint32_t folderId = 0;
    std::uint32_t kidId = 0;
    std::string b01;  // its path key
};

// The stick of testKindChangedRefused(), without the rating it changes.
KindChange plantKindChange(const testing::EngineChangeStick &stick)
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
        assert(pdb.commit());
    }
    record->playlists.push_back(d::BaselinePlaylist{folderId, 0, false, "T73 Old", {b01->pathKey}});
    assert(seabass::infrastructure::local::writeRekordboxBaseline(stick.root, *record, [](const std::string &) {},
                                                                    &error));
    const std::string enginePath = pathToUtf8(stick.engine);
    assert(seabass::infrastructure::engine::createEnginePlaylist(enginePath, "T73 Old") > 0);
    assert(seabass::infrastructure::engine::addToEnginePlaylist(enginePath, "T73 Old", trackIdOf(stick, "B01")));
    assert(seabass::infrastructure::engine::addToEnginePlaylist(enginePath, "T73 Old", trackIdOf(stick, "B02")));
    return {folderId, kidId, b01Key};
}

// Runs the event loop until `done`, at most two minutes.
bool waitUntil(const std::function<bool()> &done)
{
    QElapsedTimer since;
    since.start();
    while (!done()) {
        if (since.elapsed() > 120000) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QThread::msleep(5);
    }
    return true;
}

// --- ownsaves (#457) ---------------------------------------------------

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
              << ", ticked " << page.checkedCount() << "\n";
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
    auto db = djinterop::engine::load_database(pathToUtf8(stick.engine));
    auto row = db.track_by_id(trackIdOf(stick, track));
    assert(row);
    // An Engine row the player has not analysed has no rate; the name has it.
    const double rate = row->sample_rate().value_or(row->relative_path().find("-48k-") != std::string::npos ? 48000 : 44100);
    row->set_hot_cue_at(pad - 1, djinterop::hot_cue{"", atMs * rate / 1000.0, {}});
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

using Changes = std::vector<std::unique_ptr<seabass::gui::PendingChange>>;

// The changes staged and saved as Browse saves them.
void saveOwn(const testing::EngineChangeStick &stick, Changes changes)
{
    LibraryEditSession *session = sessionOf(stick);
    session->setLibraryPaths(stick.pioneerPath(), stick.enginePath());
    pageHasRead(stick);
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    const bool staged = session->stageAll(std::move(changes));
    assert(staged);
    (void)staged;
    session->save();
    assert(waitUntil([&] { return !finished.isEmpty(); }) && "the save finished");
    const auto summary = finished.takeFirst().at(0).toMap();
    if (!summary.value("error").toString().isEmpty()) {
        std::cerr << "save: " << summary.value("error").toString().toStdString() << "\n";
    }
    assert(summary.value("error").toString().isEmpty());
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

void undoOwn(const testing::EngineChangeStick &stick)
{
    LibraryEditSession *session = sessionOf(stick);
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    assert(session->canUndo());
    session->undoLastSave();
    assert(waitUntil([&] { return !finished.isEmpty(); }) && "the undo finished");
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

void testFailedSave()
{
    using namespace seabass::gui;
    const QStringList both{QStringLiteral("rekordbox"), QStringLiteral("engine")};
    const auto own = [](const testing::EngineChangeStick &s, std::unique_ptr<PendingChange> change) {
        Changes changes;
        changes.push_back(std::move(change));
        saveOwn(s, std::move(changes));
    };
    const auto authorKnown = [](const testing::EngineChangeStick &s) {
        const auto facts = seabass::infrastructure::local::readEngineUpdateStickFacts(pathToUtf8(s.pioneer), pathToUtf8(s.engine));
        assert(facts.baseline);
        return !facts.baseline->authorUnknown;
    };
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
    // The undo says that the record may miss changes, after its save's own
    // backups, before it says at the end that it does not.
    {
        const auto stick = makeStick("t73_undo_lines", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        own(stick, std::make_unique<CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), "Ours", both));
        undoOwn(stick);
        const std::string log = fileBytes(seabass::infrastructure::paths::stickOperationLog(stick.root));
        const std::size_t notInStep = log.rfind(seabass::infrastructure::local::RecordNotInStepLogLine);
        const std::size_t inStep = log.rfind(seabass::infrastructure::local::RecordInStepLogLine);
        assert(notInStep != std::string::npos && inStep != std::string::npos);
        assert(log.rfind(": backed up ") < notInStep && notInStep < inStep);
        assert(authorKnown(stick));
    }
    // An older Seabass saved after the record was made: the undo of a later
    // save leads back to that stick, whose record still misses its change.
    {
        const auto stick = makeStick("t73_undo_to_older", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        const d::RekordboxBaseline record = recordNow(stick);
        const auto *list = record.findPlaylistByPath("T73 Order");
        assert(list);
        {
            seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
            const bool renamed = pdb.renamePlaylist(list->id, "By An Older One") && pdb.commit();
            assert(renamed);
            (void)renamed;
        }
        std::ofstream(seabass::infrastructure::paths::stickOperationLog(stick.root), std::ios::app)
            << "2026-12-20T10:00:00  playlist: backed up export.pdb\n";
        assert(!authorKnown(stick) && "precondition: nothing vouches for the record");
        own(stick, std::make_unique<CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), "Ours", both));
        undoOwn(stick);
        assert(!recordNow(stick).authorUnknown && "precondition: the record itself is the one from before");
        assert(!authorKnown(stick) && "the undo does not vouch for it either");
    }
    std::cout << "failedsave OK\n";
}

void testOwnSaves()
{
    using namespace seabass::gui;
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
        page.stageSelected();
        waitForSave(sessionOf(stick), page, false);
        assert(recordNow(stick).authorUnknown && "one question open: not in step");
        assert(page.conflictCount() == 1 && page.checkedCount() == 0);
        const auto &rows = page.rows()->rows();
        const auto at = std::find_if(rows.begin(), rows.end(), [](const Row &row) { return row.conflict.has_value(); });
        assert(at != rows.end() && at->header.key == "playlist:7");
        page.resolveConflict(static_cast<int>(at - rows.begin()), true);
        page.stageSelected();
        waitForSave(sessionOf(stick), page, false);
        assert(page.proposalEmpty() && !recordNow(stick).authorUnknown && "answered: in step");
        assert(look(stick, "answered").empty());
        waitForSave(sessionOf(stick), page, true);
        assert(recordNow(stick).authorUnknown && page.conflictCount() == 1 && "undone: asked again");
    }
    {
        const auto stick = makeStick("t73_older_refused", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz", false);
        plantKindChange(stick);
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
        const auto stick = makeStick("t73_own_firstrecord", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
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
            page.stageSelected();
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
        page.stageSelected();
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
    // The stick was in a newer Seabass before: a folder with a track of its
    // own, a playlist in the record (#361), and the mark of a comment that
    // one wrote (#108). A save beside them leaves both.
    {
        const auto stick = makeStick("t73_own_newer_record", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz");
        auto record = recordNow(stick);
        const std::string track = record.tracks.front().pathKey;
        const auto folder = std::find_if(record.playlists.begin(), record.playlists.end(),
                                         [](const auto &p) { return p.path == "T73 Folder"; });
        assert(folder != record.playlists.end() && folder->folder);
        folder->folder = false;
        folder->members = {track};
        const std::string mark = d::commentItemKey(track);
        record.declined[mark] = "written 00ff";
        std::string error;
        const bool written = seabass::infrastructure::local::writeRekordboxBaseline(
            stick.root, record, [](const std::string &) {}, &error);
        assert(written);
        (void)written;
        save(stick, create("Beside It"), both);
        const auto now = recordNow(stick);
        assert(now.findPlaylistByPath("Beside It") && "precondition: the save moved the record on");
        const auto *kept = now.findPlaylistByPath("T73 Folder");
        assert(kept && !kept->folder && (kept->members == std::vector<std::string>{track}));
        assert(now.declined.contains(mark) && now.declined.at(mark) == "written 00ff");
    }
    std::cout << "ownsaves OK\n";
}

// #455: with a record that asks about every rename, the renames go in the
// plan's order however the DJ answers: a folder and the playlist in it,
// answered last one first. `cancelled`: the save stops before the renames,
// and the record still cannot say who made them.
void testRenamesAnsweredBackwards(bool cancelled)
{
    using namespace seabass::gui;
    const auto stick = makeStick(cancelled ? "t73_backwards_cancelled" : "t73_backwards", "m-after-R3d.db", "rekordbox-baseline-export128.tsv.gz", false);
    const std::string list = engineFacts(stick.engine).at("list T73 Folder/T73 New");
    assert(!list.empty());
    const d::RekordboxBaseline record = recordNow(stick);
    const auto folder = record.findPlaylistByPath("T73 Folder");
    const auto inside = record.findPlaylistByPath("T73 Folder/T73 New");
    assert(record.authorUnknown && folder && inside);
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        const bool renamed = pdb.renamePlaylist(folder->id, "Box") && pdb.renamePlaylist(inside->id, "Inner") && pdb.commit();
        assert(renamed);
        (void)renamed;
    }
    RekordboxExportSyncController page;
    analyze(page, stick);
    sayBadgeAndPage("backwards", stick, page);
    std::vector<std::string> keys;
    for (const Row &row : page.rows()->rows()) {
        if (row.section == Section::Conflicts) {
            keys.push_back(row.header.key);
        }
    }
    assert(keys.size() == 2);
    for (auto key = keys.rbegin(); key != keys.rend(); ++key) {
        const auto &rows = page.rows()->rows();
        const auto at = std::find_if(rows.begin(), rows.end(), [&](const Row &row) {
            return row.section == Section::Conflicts && row.header.key == *key;
        });
        assert(at != rows.end());
        page.resolveConflict(static_cast<int>(at - rows.begin()), true);
    }
    page.stageSelected();
    assert(page.errorMessage().isEmpty());
    if (cancelled) {
        // What the page staged, behind a change after which the save stops.
        std::vector<std::shared_ptr<PendingChange>> changes{std::make_shared<CreateThenCancel>(
            stick.pioneerPath(), stick.enginePath(), "First",
            QStringList{QStringLiteral("rekordbox"), QStringLiteral("engine")})};
        for (const auto &change : sessionOf(stick)->pendingChanges()) {
            changes.push_back(change);
        }
        assert(changes.size() == 4 && "precondition: two renames and the record");
        const auto saved = testing::saveChanges(changes, stick.pioneerPath(), stick.enginePath());
        assert(saved.cancelled && saved.error.isEmpty() && saved.appliedIds.size() == 1);
        assert(engineFacts(stick.engine).at("list T73 Folder/T73 New") == list);
        assert(fileBytes(seabass::infrastructure::paths::stickOperationLog(stick.root)).find("rekordbox baseline: recorded at sequence")
                   != std::string::npos
               && "precondition: the page's own record");
        const d::RekordboxBaseline now = recordNow(stick);
        assert(now.findPlaylistByPath("T73 Folder/T73 New") && now.authorUnknown);
        sessionOf(stick)->discard();
        return;
    }
    waitForSave(sessionOf(stick), page, false);
    const auto facts = engineFacts(stick.engine);
    assert(facts.at("list Box/Inner") == list && !facts.count("list T73 Folder/T73 New"));
    analyze(page, stick);
    sayBadgeAndPage("read again", stick, page);
    assert(page.proposalEmpty() && !recordNow(stick).authorUnknown);
    std::cout << "answeredbackwards OK\n";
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
            page.stageSelected();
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
    page.stageSelected();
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

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 3) {
        std::cerr << "usage: testshark_t73_test <tests/fixtures/testshark_t73> fixture|proposal|save|replay|folder|reused|reusedrenamed|kindrefused|conflictedparent|foldermovedout|folderholdsown|ownsaves|failedsave|answeredbackwards\n";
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

    if (which == "fixture") {
        testFixture();
    } else if (which == "proposal") {
        testProposal();
    } else if (which == "unmarked") {
        testUnmarked();
    } else if (which == "masterids") {
        testMasterIds();
    } else if (which == "putback") {
        testPutBackWhileExportOpen();
    } else if (which == "seabassadded") {
        testSeabassAddedChain();
    } else if (which == "save") {
        testSaveUndoSave();
    } else if (which == "folder") {
        testFolderRenameWithEmptyPlaylist();
    } else if (which == "replay") {
        testReplay();
    } else if (which == "reused") {
        testReusedId();
    } else if (which == "reusedrenamed") {
        testReusedInRenamedFolder();
    } else if (which == "conflictedparent") {
        testCreateInConflictedFolder();
    } else if (which == "foldermovedout") {
        testFolderDeleteWithUntickedMoveOut();
    } else if (which == "folderholdsown") {
        testFolderDeleteHoldingEngineOwn();
    } else if (which == "ownsaves") {
        testOwnSaves();
    } else if (which == "answeredbackwards") {
        testRenamesAnsweredBackwards(true);
        testRenamesAnsweredBackwards(false);
    } else if (which == "failedsave") {
        testFailedSave();
    } else if (which == "kindrefused") {
        testKindChangedRefused();
    } else {
        std::cerr << "unknown case " << which << "\n";
        return 2;
    }
    std::cout << "testshark_t73_test " << which << ": OK\n";
    return 0;
}
