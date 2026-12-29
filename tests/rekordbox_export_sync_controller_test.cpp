// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Sync after Rekordbox Export through RekordboxExportSyncController, on
// copies of tests/fixtures/anonymized_library (never the fixture itself).
//
// The fixture is a stick in "Sync Needed" state with no baseline: export.pdb
// at 15132, Engine's import counter at 14204. The proposal's numbers were
// pinned by hand by the planner's own steps (seabass-cli sync-after-export
// on the same fixture, steps 2b and 13): 1 playlist to create, 925
// membership rows, 1246 conflicts, 1160 of Engine's own kept, 17 playlists only Engine has, 953 rows
// ticked. Counted here off the model the page binds to, so a model that
// dropped or folded a row fails against the fixture rather than itself.
//
// 1. analyze fills the model with those counts and says it had no record.
// 2. dependsOn both ways: unticking the create unticks its members, ticking
//    a member ticks the create; whole sections.
// 3. An import conflict answered toward rekordbox becomes a removal row
//    under the conflict's key; answered toward Engine, none.
// 4. A small selection (the create, its members, one cue row) staged and
//    saved through the session: Engine has the playlist with those
//    members, the record is on the stick at 15132 with the applied items
//    at rekordbox's value and the declined ones out of it and listed as
//    declined, the analysis after the save no longer lists any of them,
//    and the import counter is level. Undo puts m.db back (but for the
//    import counter, which every save with both catalogs levels) and
//    takes the record away.
// 5. A damaged record fails the analysis with its reason and an empty
//    list: refused, never a fallback.
// 6. Every conflict answered at once: toward rekordbox every import
//    conflict has its ticked removal row, cleared none has.
// 7. The section order (conflicts first when there are any, playlists
//    first when there are none) and the details of an add, a membership
//    and a cue row, pinned by hand on a proposal built here.
// 8. An order difference on a run without a record is no question: a
//    playlist saved onto Engine, its record taken away and two of its
//    Engine members swapped gives Engine rekordbox's order, checked, every
//    move under the playlist's order item. Left out, it is counted and not
//    listed, can be shown and offered again, and Undo leaves it out again.
//    8b. What a save leaves unticked is offered by the next sync (#570).
// 9. Only what the user left out is declined: the new playlist's create
//    left out takes its members with it, and the record declines the
//    create alone. When rekordbox later changes the playlist (its declined
//    state no longer matches) the create comes back ticked, and so do its
//    members.
// 10. What a rating write onto rekordbox says it does: a restore of
//    Seabass's own write (ExportDropped) puts it back; an answer toward
//    Engine of a conflict nothing recorded the origin of (OriginUnknown)
//    sets Engine's, and does not call it Seabass's.
//
// 13. #126: a reused id among rekordbox playlists sharing one path: the old
//     playlist offered for deletion and deleted (testReusedAtASharedPath).
//
// 16. A cue row onto Engine whose Engine row's quickCues blob is damaged:
//     the save skips it, the record holds none of its cue items, and once
//     the row is whole again the next analysis offers the row again
//     (testDamagedEngineRow; argv[2] "damaged" runs it alone).
//
// 17. #178: copying rekordbox's analysis switched off (Experimental on),
//     three cue rows onto Engine staged whose tracks rekordbox analysed:
//     the page says so of the three. One of them skipped by the save (its
//     Engine row damaged, as in 16): the summary counts two, never the
//     skip. A save stopped after the first change: the summary counts the
//     one that landed, and the page then says the two still staged
//     (testAnalysisOffSaid; argv[2] "analysisoff" runs it alone).
//
// 18. #440: a rating onto rekordbox is written into OneLibrary only over
//     the rating the page read there, the page names OneLibrary's rating
//     where it is neither side's, and an answer left alone is not
//     remembered (testOneLibraryRatingSinceRead; argv[2] "rating" runs
//     them alone, argv[3] one of them).
//
// 19. #425: a row the last save left alone because it changed on the stick
//     comes back marked and not ticked; its section's tick and one answer
//     for all leave it out (testChangedSinceChosen).
// 20. And the next save does not record it as declined
//     (testMarkedIsNotDeclined; argv[2] "marked" runs both alone).
//
// 21. #488: rekordbox's playlists "Peak", two of one path, hold a track
//     whose file is there and a third track; rekordbox lists the other
//     track of almost its name second, whose file is gone and whose row is
//     Engine's only one of them, in no playlist. Through the page and the
//     save, the shared path's answer puts only the third into Engine's
//     playlist; a row says why the track is left out, and it is still on
//     the page after the save. The record the save writes holds the other
//     track, Engine's row's, not the one listed first: the page and the
//     save's ledger both put it first (#490, settleEngineUpdateTwinRows)
//     (testTwinRowAnswer; argv[2] "twinrow" runs it alone).
//
// 26. #570: nothing is ticked when the list opens; "All the safe ones" ticks
//     what is offered, and no removal, no playlist's order and nothing behind
//     an open question; what comes along with a tick, on the model, and what
//     5,000 rows cost (testNothingTickedAtOpening; argv[2] "opening").
// 27. #570: a tick is the staging, through the page's controller: opening
//     stages nothing and takes no lock, a tick stages and unticking takes it
//     back, each choice stages once, a refused tick stays unticked, a save
//     writes what is counted, and what a cancelled one did not reach stays
//     ticked and staged (testTickIsStaging; argv[2] "tick").
// 28. #369, #570: My Tags by the same rules: one that takes tracks or a
//     playlist out of Engine is not one of the safe ones, nor is the question
//     about the whole folder answered with them (testMyTagsAsTheAppRuns); and
//     on a stick, one ticked, one not and one left out, saved, and a new one
//     under the old name of another (testMyTagsSaved; argv[2] "mytags" runs both).
// 29. #651: read again, the list gives a tick, an answer or a no back only to
//     what it was given for, for every kind of row; what changed on either
//     side is marked and not chosen (testOldAnswersOnNewValues), also after a
//     save that wrote nothing (testOldAnswerAfterASaveThatWroteNothing). A
//     cancelled save leaves the rest answered (testAnswerAfterACancelledSave;
//     argv[2] "oldanswers" runs the three).
// The other cases stage by hand (setStageByHandForTesting).
//
// argv[1]: tests/fixtures/anonymized_library.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QTest>
#include <QUrl>

#include <algorithm>
#include <cassert>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

// Before sqlite3.h (engine_change_fixture.hpp): sqlcipher_dyn.hpp declares
// SQLite's names of its own, which that header's macros would break.
#include "onelibrary_rows_fixture.hpp"

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/sync_analysis_policy.hpp"
#include "gui/edit/save_context.hpp"
#include "engine_change_fixture.hpp"
#include "engine_rates_fixture.hpp"
#include "leave_out_unticked.hpp"
#include "mytag_fixture.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/edit/changes/restore_metadata_change.hpp"
#include "gui/edit/changes/analysis_folder_move.hpp"
#include "gui/edit/changes/fix_analysis_folder_change.hpp"
#include "gui/rekordbox_export_sync_controller.hpp"
#include "gui/rekordbox_export_sync_list_model.hpp"
#include "gui/library_catalog_cache.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "application/use_cases/scan_library.hpp"
#include "domain/track_matching.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "application/path_key.hpp"
#include "domain/engine_tag_planning.hpp"
#include "domain/playlists_renamed_here.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "application/ports/beat_grid_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_beat_grid_reader.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/deleted_tracks_record.hpp"
#include "infrastructure/local/rekordbox_baseline_more_file.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "rekordbox_baseline_fixture.hpp"
#include "scratch_path.hpp"
#include "twin_files_fixture.hpp"
#include "unread_engine_playlists_fixture.hpp"

using seabass::pathFromUtf8;
using seabass::pathToUtf8;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryEditSession;
using seabass::gui::PendingChange;
using seabass::gui::RekordboxExportSyncController;
using seabass::gui::RekordboxExportSyncListModel;
using Section = RekordboxExportSyncListModel::Section;
using Row = RekordboxExportSyncListModel::Row;
namespace fs = std::filesystem;
namespace testing = seabass::testing;

namespace
{

constexpr int FixtureCreates = 1;
constexpr int FixtureMembership = 925;
// The planner's conflicts, and the rows they are asked as: the tracks
// Engine imported that rekordbox no longer lists go one row per Engine
// playlist (RekordboxExportSyncListModel's importedRowGroups()).
// Since #368 one more of each: the one question about the genres nothing
// recorded (the fixture's two libraries differ on some).
constexpr int FixtureConflicts = 1246;
constexpr int FixtureConflictRows = 960;
// Engine's own, without the playlists only Engine has, which have their
// own section.
constexpr int FixtureKept = 1160;
constexpr int FixtureEngineOnlyPlaylists = 17;
// One fewer since 2026-10-17: the track whose only difference was Engine's
// cue point, which is not a memory cue to copy onto rekordbox any more.
constexpr int FixtureChecked = 952;

void waitUntilIdle(RekordboxExportSyncController &controller)
{
    assert(seabass::tests::waitUntil([&] { return !controller.busy(); }));
}

void analyze(RekordboxExportSyncController &controller, const testing::EngineChangeStick &stick)
{
    controller.analyze(QStringLiteral("TEST"), stick.pioneerPath(), stick.enginePath());
    waitUntilIdle(controller);
}

int count(const RekordboxExportSyncController &controller, const char *section)
{
    return controller.sectionCounts().value(QString::fromLatin1(section)).toInt();
}

void printCounts(const RekordboxExportSyncController &controller)
{
    const QVariantMap counts = controller.sectionCounts();
    for (auto it = counts.begin(); it != counts.end(); ++it) {
        std::cout << "  " << it.key().toStdString() << ": " << it.value().toInt() << "\n";
    }
    std::cout << "  checked: " << controller.checkedCount() << ", conflicts open: " << controller.conflictCount()
              << "\n";
}

const std::vector<Row> &rowsOf(RekordboxExportSyncController &controller)
{
    return controller.rows()->rows();
}

int firstRow(RekordboxExportSyncController &controller, Section section, const QString &kind = QString())
{
    const auto &rows = rowsOf(controller);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].section == section && (kind.isEmpty() || rows[i].kind == kind)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool dependsOn(const Row &row, const std::string &key)
{
    return std::find(row.header.dependsOn.begin(), row.header.dependsOn.end(), key) != row.header.dependsOn.end();
}

std::vector<int> rowsDependingOn(RekordboxExportSyncController &controller, const std::string &key)
{
    std::vector<int> out;
    const auto &rows = rowsOf(controller);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (RekordboxExportSyncListModel::writable(rows[i].section) && dependsOn(rows[i], key)) {
            out.push_back(static_cast<int>(i));
        }
    }
    return out;
}

bool included(RekordboxExportSyncController &controller, int row)
{
    return rowsOf(controller)[static_cast<std::size_t>(row)].included;
}

std::set<std::string> keysListed(RekordboxExportSyncController &controller)
{
    std::set<std::string> keys;
    for (const auto &row : rowsOf(controller)) {
        keys.insert(row.header.key);
        for (const auto &item : row.header.cueItems) {
            keys.insert(item.key);
        }
    }
    return keys;
}

// An item's, an origin's (#559) or the mark of an item left open (#570).
bool ofTheRecordsGrammar(const std::string &declinedKey)
{
    namespace d = seabass::domain;
    return d::parseItemKey(d::leftOpenItem(declinedKey).value_or(declinedKey)) || d::isItemOriginKey(declinedKey);
}

LibraryEditSession *sessionOf(const testing::EngineChangeStick &stick)
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.pioneerPath()));
    assert(session);
    return session;
}

QVariantMap saveAndWait(LibraryEditSession *session, RekordboxExportSyncController &controller,
                        void (*start)(LibraryEditSession *, RekordboxExportSyncController &))
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    start(session, controller);
    assert(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }) && "the save finished");
    // The page is analysed again after every save of its session.
    waitUntilIdle(controller);
    return finished.takeFirst().at(0).toMap();
}

// 1, 2, 3 on a copy no save touches.
void testProposalTicksAndAnswers(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_proposal");
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    if (!controller.errorMessage().isEmpty()) {
        std::cerr << controller.errorMessage().toStdString() << "\n";
    }
    assert(controller.errorMessage().isEmpty());
    assert(controller.analyzed());
    printCounts(controller);

    // 1. The fixture's proposal, and what it was compared against.
    assert(!controller.hasBaseline());
    assert(controller.currentSequence() == 15132);
    assert(controller.introText()
           == QStringLiteral("No earlier record of this stick. What rekordbox has and Engine DJ lacks is taken as added in "
                             "rekordbox and is offered; what Engine DJ has and rekordbox lacks is left for you to "
                             "decide. Anything you leave undecided stays as it is and is asked again next time."));
    assert(count(controller, "playlists") == FixtureCreates);
    assert(firstRow(controller, Section::Playlists, QStringLiteral("createPlaylist")) >= 0);
    assert(count(controller, "membership") == FixtureMembership);
    std::cout << "  conflict rows " << count(controller, "conflicts") << "\n";
    assert(count(controller, "conflicts") == FixtureConflictRows);
    assert(controller.conflictCount() == FixtureConflictRows);
    {
        // Every conflict under exactly one row, and a group never of one.
        std::set<std::string> keys;
        int conflicts = 0;
        for (const auto &row : rowsOf(controller)) {
            if (row.section != Section::Conflicts) {
                continue;
            }
            assert(row.group.empty() || row.group.size() >= 2);
            for (const auto *conflict : RekordboxExportSyncListModel::conflictsOf(row)) {
                ++conflicts;
                keys.insert(conflict->header.key);
            }
        }
        assert(conflicts == FixtureConflicts);
        assert(static_cast<int>(keys.size()) == FixtureConflicts);
    }
    std::cout << "  kept " << count(controller, "engineOwnKept") << ", Engine-only playlists "
              << count(controller, "engineOnlyPlaylists") << "\n";
    assert(count(controller, "engineOwnKept") == FixtureKept);
    assert(count(controller, "engineOnlyPlaylists") == FixtureEngineOnlyPlaylists);
    for (const auto &row : rowsOf(controller)) {
        if (row.section == Section::EngineOnlyPlaylists) {
            assert(!row.included && row.title.size() > 0);
            assert(row.detail == QStringLiteral("folder") || row.detail.endsWith(QStringLiteral(" track"))
                   || row.detail.endsWith(QStringLiteral(" tracks")));
        } else if (row.section == Section::EngineOwnKept) {
            // Its playlists are ones rekordbox has too, or members.
            assert(!(row.header.key.empty() && row.kind == QStringLiteral("kept") && !row.hasTrack
                     && row.header.reason == seabass::domain::EngineUpdateReason::NoBaselineEngineOnly));
        }
    }
    assert(controller.checkedCount() == FixtureChecked);
    assert(controller.rows()->rowCount() == [&] {
        int total = 0;
        for (const auto &value : controller.sectionCounts()) {
            total += value.toInt();
        }
        return total;
    }());
    // Conflicts come first: they are the only rows that need an answer.
    assert(rowsOf(controller).front().section == Section::Conflicts);
    assert(controller.rows()->index(0).data(RekordboxExportSyncListModel::SectionRole).toString()
           == QStringLiteral("conflicts"));
    // Sections are contiguous and in the page's order, for section.property.
    {
        int last = -1;
        for (const auto &row : rowsOf(controller)) {
            assert(static_cast<int>(row.section) >= last);
            last = static_cast<int>(row.section);
        }
    }
    // The overview bar's categories: membership split into its adds
    // (changed) and its removes (removed), counted here off the rows.
    {
        int adds = 0;
        int removes = 0;
        int changedElsewhere = 0;
        for (const auto &row : rowsOf(controller)) {
            if (row.section == Section::Membership) {
                (row.kind == QStringLiteral("addMember") ? adds : removes) += 1;
            } else if (row.section == Section::MetadataToEngine || row.section == Section::CuesToEngine
                       || row.section == Section::RestoresToRekordbox) {
                ++changedElsewhere;
            }
        }
        const QVariantMap categories = controller.categoryCounts();
        std::cout << "  categories: new tracks " << categories.value("newTracks").toInt() << ", new playlists "
                  << categories.value("newPlaylists").toInt() << ", changed " << categories.value("changed").toInt()
                  << ", removed " << categories.value("removed").toInt() << ", other "
                  << categories.value("other").toInt() << " (membership " << adds << " in, " << removes << " out)\n";
        assert(adds + removes == FixtureMembership);
        assert(categories.value("newTracks").toInt() == count(controller, "tracksToAdd"));
        assert(categories.value("newPlaylists").toInt() == FixtureCreates);
        assert(categories.value("changed").toInt() == adds + changedElsewhere);
        assert(categories.value("removed").toInt() == removes + count(controller, "tracksToRemove"));
        assert(categories.value("other").toInt() == 0);
        // 925 membership adds, 1 rating or comment, 17 cue rows, 8 restores
        // (9 until 2026-10-17: one was Engine's cue point as a memory cue).
        assert(categories.value("changed").toInt() == 951);
        assert(!controller.proposalEmpty());
    }
    // The one line over the page, counted here off the rows: the
    // membership rows' distinct tracks, a track in two playlists once.
    {
        std::set<std::string> moved;
        int added = 0;
        int removed = 0;
        for (const auto &row : rowsOf(controller)) {
            if (row.section == Section::Membership) {
                moved.insert(std::get<seabass::domain::MembershipEdit>(*row.edit).pathKey);
            } else if (row.section == Section::TracksToAdd) {
                ++added;
            } else if (row.section == Section::TracksToRemove) {
                ++removed;
            }
        }
        const QVariantMap legend = controller.legendTexts();
        std::cout << "  legend: " << legend.value("newPlaylists").toString().toStdString() << " | "
                  << legend.value("changed").toString().toStdString() << " | "
                  << legend.value("removed").toString().toStdString() << " | " << moved.size() << "\n";
        const QVariantMap summary = controller.summaryCounts();
        assert(summary.value("tracksAdded").toInt() == added);
        assert(summary.value("tracksRemoved").toInt() == removed);
        assert(summary.value("tracksMoved").toInt() == static_cast<int>(moved.size()));
        assert(summary.value("playlistsCreated").toInt() == FixtureCreates);
        assert(legend.value("newPlaylists").toString() == QStringLiteral("1 playlist created"));
        assert(legend.value("changed").toString() == QStringLiteral("779 tracks moved between playlists, 1 rating, comment or genre changed, 17 tracks' cues changed, 8 restores onto rekordbox"));
    }

    // The conflicts' buttons say what they do, as the page shows them
    // (the model's label roles), for the three kinds the fixture holds;
    // a row's details are headed by the same words.
    {
        std::set<std::pair<QString, QString>> pairs;
        int imported = -1;
        for (int i = 0; i < controller.rows()->rowCount(); ++i) {
            const QModelIndex at = controller.rows()->index(i);
            if (!at.data(RekordboxExportSyncListModel::IsConflictRole).toBool()) {
                continue;
            }
            pairs.emplace(at.data(RekordboxExportSyncListModel::RekordboxChoiceLabelRole).toString(),
                          at.data(RekordboxExportSyncListModel::EngineChoiceLabelRole).toString());
            if (imported < 0 && rowsOf(controller)[static_cast<std::size_t>(i)].conflict
                && rowsOf(controller)[static_cast<std::size_t>(i)].header.reason
                    == seabass::domain::EngineUpdateReason::NoBaselineImportedRow) {
                imported = i;
            }
        }
        // An imported row rekordbox no longer lists, on a row of its own.
        assert(pairs.count({QStringLiteral("Remove this track from Engine DJ"), QStringLiteral("Keep it in Engine DJ")}));
        // A member only Engine's playlist holds.
        assert(pairs.count({QStringLiteral("Take it out of \"Playlist 007\" in Engine DJ"),
                            QStringLiteral("Keep it in \"Playlist 007\"")}));
        // Three rekordbox playlists spelled alike at one path.
        assert(pairs.count({QStringLiteral("Create one Engine DJ playlist \"Playlist\" holding all 3 of them"),
                            QStringLiteral("Leave Engine DJ without \"Playlist\"")}));
        assert(imported >= 0);
        const QStringList lines = controller.rows()->details(imported);
        assert(lines.contains(QStringLiteral("Remove this track from Engine DJ (rekordbox's side):")));
        assert(lines.contains(QStringLiteral("Keep it in Engine DJ (Engine DJ's side):")));
    }
    std::cout << "case 1 (the fixture's proposal: 1 create, 925 members, 1246 conflicts on 960 rows, 1160 kept, 17 Engine-only playlists, 953 ticked) OK\n";

    // 2. dependsOn, both ways.
    const int create = firstRow(controller, Section::Playlists, QStringLiteral("createPlaylist"));
    const std::string createKey = rowsOf(controller)[static_cast<std::size_t>(create)].header.key;
    const std::vector<int> members = rowsDependingOn(controller, createKey);
    assert(!members.empty() && "the new playlist's members depend on its create");
    for (int m : members) {
        assert(included(controller, m));
    }
    controller.setIncluded(create, false);
    assert(!included(controller, create));
    for (int m : members) {
        assert(!included(controller, m) && "unticking the create unticks its members");
    }
    const int afterUntick = controller.checkedCount();
    assert(afterUntick <= FixtureChecked - 1 - static_cast<int>(members.size()));
    controller.setIncluded(members.front(), true);
    assert(included(controller, members.front()));
    assert(included(controller, create) && "ticking a member ticks its playlist's create");
    for (std::size_t i = 1; i < members.size(); ++i) {
        assert(!included(controller, members[i]) && "the other members stay as they were");
    }
    controller.setSectionIncluded(QStringLiteral("membership"), true);
    for (int m : members) {
        assert(included(controller, m));
    }
    assert(controller.checkedCount() == FixtureChecked);
    assert(controller.sectionCheckedCounts().value(QStringLiteral("membership")).toInt() == FixtureMembership);
    controller.setSectionIncluded(QStringLiteral("membership"), false);
    assert(controller.checkedCount() == FixtureChecked - FixtureMembership - 1);
    assert(controller.sectionCheckedCounts().value(QStringLiteral("membership")).toInt() == 0);
    assert(controller.sectionCheckedCounts().value(QStringLiteral("playlists")).toInt() == FixtureCreates - 1
           && "unticking members leaves their playlist");
    assert(!included(controller, create) && "but for the one only a member had ticked again");
    controller.setSectionIncluded(QStringLiteral("playlists"), false);
    controller.setSectionIncluded(QStringLiteral("membership"), true);
    assert(included(controller, create) && "a section ticked brings what it depends on");
    assert(controller.checkedCount() == FixtureChecked);
    std::cout << "case 2 (dependsOn both ways; whole sections) OK\n";

    // 3. An import conflict answered: toward rekordbox it is a removal
    //    from Engine under the conflict's key, toward Engine nothing.
    int conflict = -1;
    for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
        const Row &row = rowsOf(controller)[i];
        if (row.section == Section::Conflicts && row.conflict
            && row.header.reason == seabass::domain::EngineUpdateReason::NoBaselineImportedRow) {
            conflict = static_cast<int>(i);
            break;
        }
    }
    assert(conflict >= 0 && "an import conflict on a row of its own");
    const std::string conflictKey = rowsOf(controller)[static_cast<std::size_t>(conflict)].header.key;
    const int removalsBefore = count(controller, "tracksToRemove");
    const int checkedBefore = controller.checkedCount();
    controller.resolveConflict(conflict, true);
    assert(count(controller, "tracksToRemove") == removalsBefore + 1);
    assert(controller.conflictCount() == FixtureConflictRows - 1);
    assert(controller.checkedCount() == checkedBefore + 1);
    int removal = -1;
    for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
        const Row &row = rowsOf(controller)[i];
        if (row.section == Section::TracksToRemove && row.fromConflictUid >= 0) {
            removal = static_cast<int>(i);
        }
    }
    assert(removal >= 0);
    {
        const QModelIndex at = controller.rows()->index(removal);
        assert(at.data(RekordboxExportSyncListModel::KeyRole).toString().toStdString() == conflictKey);
        assert(at.data(RekordboxExportSyncListModel::IncludedRole).toBool());
        assert(at.data(RekordboxExportSyncListModel::ResolvedSideRole).toString() == QStringLiteral("rekordbox"));
        assert(at.data(RekordboxExportSyncListModel::DirectionRole).toString() == QStringLiteral("to Engine"));
        assert(at.data(RekordboxExportSyncListModel::KindRole).toString() == QStringLiteral("removeTrack"));
    }
    // The conflict row did not move: answers go into their own sections,
    // which come after the conflicts.
    assert(rowsOf(controller)[static_cast<std::size_t>(conflict)].header.key == conflictKey);
    controller.resolveConflict(conflict, false);
    assert(count(controller, "tracksToRemove") == removalsBefore);
    assert(controller.conflictCount() == FixtureConflictRows - 1);
    assert(controller.rows()->index(conflict).data(RekordboxExportSyncListModel::ResolvedSideRole).toString()
           == QStringLiteral("engine"));
    controller.clearConflictResolution(conflict);
    assert(controller.conflictCount() == FixtureConflictRows);
    assert(controller.checkedCount() == checkedBefore);
    std::cout << "case 3 (an import conflict answered: a removal toward rekordbox, nothing toward Engine) OK\n";

    // 3b. A playlist's worth of them, one row: answered toward rekordbox,
    //     one removal per track under that track's own key; toward Engine,
    //     nothing; taken back, the list as it was.
    {
        int groupRow = -1;
        for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
            if (!rowsOf(controller)[i].group.empty()) {
                groupRow = static_cast<int>(i);
                break;
            }
        }
        assert(groupRow >= 0);
        const Row &group = rowsOf(controller)[static_cast<std::size_t>(groupRow)];
        std::set<std::string> memberKeys;
        for (const auto &member : group.group) {
            memberKeys.insert(member.header.key);
        }
        const QModelIndex at = controller.rows()->index(groupRow);
        assert(at.data(RekordboxExportSyncListModel::IsConflictRole).toBool());
        assert(at.data(RekordboxExportSyncListModel::RekordboxChoiceLabelRole).toString()
               == QStringLiteral("Remove these %1 tracks from Engine DJ").arg(memberKeys.size()));
        assert(at.data(RekordboxExportSyncListModel::EngineChoiceLabelRole).toString() == QStringLiteral("Keep them in Engine DJ"));
        const QStringList lines = at.data(RekordboxExportSyncListModel::DetailsRole).toStringList();
        assert(lines.front().startsWith(QStringLiteral("Why: ")));
        assert(lines.contains(QStringLiteral("Tracks:")));
        assert(lines.size() == 6 + static_cast<int>(memberKeys.size()) && "one line a track, no field lists");
        controller.resolveConflict(groupRow, true);
        assert(count(controller, "tracksToRemove") == removalsBefore + static_cast<int>(memberKeys.size()));
        assert(controller.conflictCount() == FixtureConflictRows - 1);
        std::set<std::string> removed;
        for (const auto &row : rowsOf(controller)) {
            if (row.section == Section::TracksToRemove && row.fromConflictUid >= 0) {
                assert(row.included);
                removed.insert(row.header.key);
            }
        }
        assert(removed == memberKeys);
        controller.resolveConflict(groupRow, false);
        assert(count(controller, "tracksToRemove") == removalsBefore);
        controller.clearConflictResolution(groupRow);
        assert(controller.conflictCount() == FixtureConflictRows);
        assert(controller.checkedCount() == checkedBefore);
    }
    std::cout << "case 3b (a playlist of import conflicts answered as one row) OK\n";

    // 6. Every conflict at once, the one answered above included.
    controller.resolveConflict(conflict, false);
    std::set<std::string> importConflicts;
    for (const auto &row : rowsOf(controller)) {
        if (row.section == Section::Conflicts
            && row.header.reason == seabass::domain::EngineUpdateReason::NoBaselineImportedRow) {
            for (const auto *member : RekordboxExportSyncListModel::conflictsOf(row)) {
                importConflicts.insert(member->header.key);
            }
        }
    }
    assert(!importConflicts.empty());
    const auto tickedRemovalKeys = [&controller] {
        std::set<std::string> keys;
        for (const auto &row : rowsOf(controller)) {
            if (row.section == Section::TracksToRemove && row.fromConflictUid >= 0 && row.included) {
                keys.insert(row.header.key);
            }
        }
        return keys;
    };
    {
        QSignalSpy listChanged(&controller, &RekordboxExportSyncController::listChanged);
        controller.resolveAllConflicts(true);
        assert(!listChanged.isEmpty());
    }
    const std::set<std::string> removalsAnswered = tickedRemovalKeys();
    for (const auto &key : importConflicts) {
        assert(removalsAnswered.count(key) == 1 && "every import conflict has its ticked removal");
    }
    for (const auto &row : rowsOf(controller)) {
        if (row.section != Section::Conflicts) {
            continue;
        }
        const auto members = RekordboxExportSyncListModel::conflictsOf(row);
        if (std::any_of(members.begin(), members.end(), [](const auto *c) {
                return !(c->rekordboxChoice.empty() && c->engineChoice.empty());
            })) {
            assert(row.resolvedSide == QStringLiteral("rekordbox"));
        }
    }
    std::cout << "  rekordbox's side for all: " << importConflicts.size() << " import conflicts, "
              << controller.conflictCount() << " left open, " << controller.checkedCount() << " ticked\n";
    controller.clearAllConflictResolutions();
    assert(tickedRemovalKeys().empty());
    assert(controller.conflictCount() == FixtureConflictRows);
    assert(controller.checkedCount() == checkedBefore);
    controller.resolveAllConflicts(false);
    assert(tickedRemovalKeys().empty() && "Engine's side removes nothing");
    assert(controller.conflictCount() < FixtureConflictRows);
    controller.clearAllConflictResolutions();
    assert(controller.conflictCount() == FixtureConflictRows);
    // Engine's side for the ones still open: the answer given stays (#570).
    assert(controller.openAnswerCount() == FixtureConflictRows);
    controller.resolveConflict(conflict, true);
    const std::size_t answeredAt = static_cast<std::size_t>(conflict);
    assert(controller.openAnswerCount() == FixtureConflictRows - 1);
    controller.keepEngineForTheRest();
    assert(controller.openAnswerCount() == 0);
    assert(rowsOf(controller)[answeredAt].resolvedSide == QStringLiteral("rekordbox"));
    assert(tickedRemovalKeys() == std::set<std::string>{conflictKey} && "only the answered one is removed");
    controller.clearAllConflictResolutions();
    std::cout << "case 6 (every conflict answered at once, the open ones alone, and every answer cleared) OK\n";

    // 5. A damaged record on this stick: the analysis fails with its
    //    reason, and the list it had is gone.
    const fs::path record = testing::baselineFileOf(stick);
    fs::create_directories(record.parent_path());
    {
        std::ofstream out(record, std::ios::binary);
        out << "this is not a rekordbox baseline";
    }
    controller.analyze(QStringLiteral("TEST"), stick.pioneerPath(), stick.enginePath());
    waitUntilIdle(controller);
    std::cout << "  damaged record: " << controller.errorMessage().toStdString() << "\n";
    assert(!controller.errorMessage().isEmpty());
    assert(controller.rows()->rowCount() == 0);
    assert(!controller.analyzed());
    assert(controller.checkedCount() == 0 && controller.introText().isEmpty());
    std::cout << "case 5 (a damaged record is refused: the error, an empty list) OK\n";
}

// 4. A small selection saved through the session, the record, the
//    analysis after it, and Undo.
void testSmallSave(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_save");
    testing::giveRowsASampleRate(stick.engine);  // no cues without a rate (#433)
    const testing::DatabaseDump before = testing::dumpDatabase(stick.db);
    const auto informationBefore = testing::sqlRows(stick.db, "SELECT id, uuid, schemaVersionMajor, schemaVersionMinor, "
                                                              "schemaVersionPatch, currentPlayedIndiciator, "
                                                              "lastRekordBoxLibraryImportReadCounter FROM Information;");
    const fs::path record = testing::baselineFileOf(stick);
    assert(!fs::exists(record));

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());

    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine", "restoresToRekordbox"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    assert(controller.checkedCount() == 0);

    const int create = firstRow(controller, Section::Playlists, QStringLiteral("createPlaylist"));
    const Row createRow = rowsOf(controller)[static_cast<std::size_t>(create)];
    const std::string playlistPath = std::get<seabass::domain::PlaylistCreate>(*createRow.edit).path;
    std::vector<std::string> memberFiles;
    std::vector<std::string> memberKeys;
    std::vector<std::string> memberItems;
    for (int m : rowsDependingOn(controller, createRow.header.key)) {
        controller.setIncluded(m, true);
        memberItems.push_back(rowsOf(controller)[static_cast<std::size_t>(m)].header.key);
        const auto &edit = std::get<seabass::domain::MembershipEdit>(*rowsOf(controller)[static_cast<std::size_t>(m)].edit);
        assert(edit.kind == seabass::domain::MembershipEdit::Kind::Add);
        memberFiles.push_back(edit.track.filePath);
        memberKeys.push_back(edit.pathKey);
    }
    assert(included(controller, create));
    const int cue = firstRow(controller, Section::CuesToEngine);
    assert(cue >= 0 && "the fixture proposes cues for Engine");
    controller.setIncluded(cue, true);
    const Row cueRow = rowsOf(controller)[static_cast<std::size_t>(cue)];
    const int ticked = controller.checkedCount();
    assert(ticked == 1 + static_cast<int>(memberFiles.size()) + 1);

    // One declined membership of another playlist, to find in the record.
    std::string declinedKey;
    std::string declinedState;
    for (const auto &row : rowsOf(controller)) {
        if (row.section == Section::Membership && !row.included) {
            declinedKey = row.header.key;
            declinedState = row.header.rekordboxState;
            break;
        }
    }
    assert(!declinedKey.empty());

    seabass::testing::stageLeavingOut(controller);
    if (!controller.errorMessage().isEmpty()) {
        std::cerr << controller.errorMessage().toStdString() << "\n";
    }
    assert(controller.errorMessage().isEmpty());
    assert(controller.stagedCount() == ticked);
    LibraryEditSession *session = sessionOf(stick);
    // The create, one membership change for the playlist, the cues, and
    // the record last.
    std::cout << "  staged:\n";
    for (const auto &line : session->pendingDescriptions()) {
        std::cout << "    " << line.toStdString() << "\n";
    }
    assert(session->pendingCount() == 4);
    assert(session->editorOwner() == QStringLiteral("rekordbox-export-sync"));

    const QVariantMap summary = saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) {
        s->save();
    });
    std::cout << "  summary: " << summary.value("written").toInt() << " of " << summary.value("total").toInt() << " "
              << summary.value("unit").toString().toStdString() << " " << summary.value("verb").toString().toStdString()
              << "; error \"" << summary.value("error").toString().toStdString() << "\", warning \""
              << summary.value("warning").toString().toStdString() << "\"\n";
    assert(summary.value("error").toString().isEmpty());
    assert(summary.value("warning").toString().isEmpty());
    // Three kinds of change in one save are told in changes.
    assert(summary.value("unit").toString() == QStringLiteral("changes"));
    assert(summary.value("verb").toString() == QStringLiteral("made"));
    assert(summary.value("written").toInt() == 3 && summary.value("total").toInt() == 3);
    assert(controller.stagedCount() == 0);

    // Engine has the playlist, its members in rekordbox's order.
    {
        const std::string leaf = playlistPath.substr(playlistPath.rfind('/') == std::string::npos
                                                         ? 0
                                                         : playlistPath.rfind('/') + 1);
        assert(playlistPath.find('/') == std::string::npos && "the fixture's new playlist is at the top level");
        const auto tracks = testing::rootPlaylistTracks(stick.db, leaf);
        assert(tracks.size() == memberFiles.size());
        for (std::size_t i = 0; i < tracks.size(); ++i) {
            const auto path = testing::sqlRows(stick.db, "SELECT path FROM Track WHERE id = " + std::to_string(tracks[i]) + ";");
            assert(path.size() == 1);
            const std::string file = pathToUtf8(pathFromUtf8(memberFiles[i]).filename());
            assert(path[0][0].size() >= file.size()
                   && path[0][0].compare(path[0][0].size() - file.size(), file.size(), file) == 0);
        }
    }

    // The record: at 15132, the applied items at rekordbox's value, the
    // declined membership out of its playlist and listed as declined.
    assert(fs::exists(record));
    const auto baseline = testing::readBaseline(stick);
    assert(baseline);
    assert(baseline->pdbSequence == 15132);
    const auto *created = baseline->findPlaylistByPath(playlistPath);
    assert(created && created->members == memberKeys);
    {
        const auto &edit = std::get<seabass::domain::CueEdit>(*cueRow.edit);
        const auto *track = baseline->findTrack(edit.pathKey);
        assert(track && "the track whose cues went to Engine is recorded");
    }
    assert(baseline->declined.count(declinedKey) == 1 && baseline->declined.at(declinedKey) == declinedState);
    {
        const auto parsed = seabass::domain::parseItemKey(declinedKey);
        assert(parsed && parsed->kind == seabass::domain::ItemKey::Kind::Member);
        const auto *playlist = baseline->findPlaylist(parsed->playlistId);
        assert(playlist);
        assert(std::find(playlist->members.begin(), playlist->members.end(), parsed->pathKey) == playlist->members.end()
               && "a declined member is not recorded as there");
    }

    // The analysis after the save: none of the applied rows, none of the
    // declined ones, and the import counter level.
    printCounts(controller);
    assert(controller.hasBaseline());
    assert(controller.introText()
           == QStringLiteral("Compared with how this stick looked when Seabass last saved it, export 15132."));
    const auto listed = keysListed(controller);
    assert(!listed.count(createRow.header.key));
    for (const auto &key : memberItems) {
        assert(!listed.count(key));
    }
    for (const auto &item : cueRow.header.cueItems) {
        assert(!listed.count(item.key));
    }
    assert(!listed.count(cueRow.header.key));
    assert(!listed.count(declinedKey));
    for (const auto &row : rowsOf(controller)) {
        assert(!RekordboxExportSyncListModel::writable(row.section) && "only conflicts and Engine's own are left");
    }
    // Nobody answered a question, so every one is asked again, the record or
    // not (#570).
    assert(controller.conflictCount() == FixtureConflictRows);
    assert(baseline->findPlaylistByPath(playlistPath) && std::any_of(baseline->declined.begin(), baseline->declined.end(), [](const auto &entry) {
               return seabass::domain::leftOpenItem(entry.first).has_value();
           }));
    const auto importState = seabass::infrastructure::engine::readRekordboxImportState(stick.engineUtf8(),
                                                                                       pathToUtf8(stick.pioneer));
    assert(importState.error.empty() && !importState.playerWillOfferImport());
    std::cout << "case 4a (a small save: the playlist and its members on Engine, the record at 15132, the "
                 "analysis after it empty but for conflicts and Engine's own) OK\n";

    // Undo: m.db as it was, and no record.
    assert(controller.canUndo());
    const QVariantMap undone = saveAndWait(session, controller, [](LibraryEditSession *, RekordboxExportSyncController &c) {
        c.undoLastOperation();
    });
    assert(undone.value("error").toString().isEmpty());
    // Every table as it was but Information's import counter: Undo is a
    // save with both catalogs too, and every such save leaves the player's
    // import record level with export.pdb (keepImportLevel in
    // save_loop.cpp), so the 14204 the fixture had comes back as 15132.
    testing::DatabaseDump after = testing::dumpDatabase(stick.db);
    testing::DatabaseDump beforeButInformation = before;
    beforeButInformation.erase("Information");
    after.erase("Information");
    const auto diffs = testing::differences(beforeButInformation, after);
    testing::printDifferences(diffs);
    assert(diffs.empty());
    const auto information = testing::sqlRows(stick.db, "SELECT id, uuid, schemaVersionMajor, schemaVersionMinor, "
                                                        "schemaVersionPatch, currentPlayedIndiciator, "
                                                        "lastRekordBoxLibraryImportReadCounter FROM Information;");
    assert(information.size() == informationBefore.size() && information.size() == 1);
    for (std::size_t c = 0; c + 1 < information[0].size(); ++c) {
        assert(information[0][c] == informationBefore[0][c]);
    }
    assert(informationBefore[0].back() == "14204" && information[0].back() == "15132");
    assert(!fs::exists(record));
    assert(!controller.hasBaseline() && count(controller, "membership") == FixtureMembership);
    std::cout << "case 4b (Undo puts m.db back and takes the record away) OK\n";
}

// 7. On a proposal built here, no stick: the order without conflicts and
//    with one, and what an add, a membership and a cue row say they do.
void testOrderAndDetails()
{
    namespace d = seabass::domain;
    using Cue = d::CuePoint;
    const auto header = [](const std::string &key, std::vector<std::string> dependsOn = {}) {
        d::EngineUpdateItemHeader h;
        h.key = key;
        h.checkedByDefault = true;
        h.reasonText = "test";
        h.dependsOn = std::move(dependsOn);
        return h;
    };
    const auto hot = [](int pad, double ms) {
        Cue cue;
        cue.kind = Cue::Kind::Hot;
        cue.hotCueNumber = pad;
        cue.positionMs = ms;
        return cue;
    };

    d::Track night;
    night.title = "Night Drive";
    night.artist = "Ana Example";
    night.filename = "night.mp3";
    night.filePath = "/stick/Contents/night.mp3";
    night.bpm = 124.0;
    night.key = "Am";
    night.durationSeconds = 391.4;
    night.rating = 4;
    night.comment = "warm up";
    night.artworkPath = "/stick/PIONEER/Artwork/00001/a1.jpg";
    Cue loop = hot(2, 30000);
    loop.isLoop = true;
    loop.loopEndMs = 34000;
    Cue memory;
    memory.positionMs = 60500;
    night.cues = {hot(1, 1000), loop, memory};
    night.playlists = {{"Warm Up", 1, 7}};

    d::Track second;
    second.title = "Second Song";
    second.filename = "second.mp3";
    second.filePath = "/stick/Contents/second.mp3";
    second.playlists = {{"Warm Up", 2, 7}};

    d::EngineUpdateProposal proposal;
    d::PlaylistCreate create;
    create.header = header("playlist|7");
    create.pdbId = 7;
    create.path = "Warm Up";
    proposal.playlistsToCreate.push_back(create);
    d::TrackToAdd add;
    add.header = header("track|contents/night.mp3");
    add.rekordbox = night;
    add.stickRelativePath = "Contents/night.mp3";
    add.pathKey = "contents/night.mp3";
    proposal.tracksToAdd.push_back(add);
    d::MembershipEdit first;
    first.header = header("member|7|contents/night.mp3", {"playlist|7", "track|contents/night.mp3"});
    first.pdbId = 7;
    first.playlistPath = "Warm Up";
    first.pathKey = "contents/night.mp3";
    first.track = night;
    d::MembershipEdit after = first;
    after.header = header("member|7|contents/second.mp3", {"playlist|7"});
    after.pathKey = "contents/second.mp3";
    after.track = second;
    after.afterPathKey = "contents/night.mp3";
    proposal.membership = {first, after};
    d::CueEdit cues;
    cues.header = header("cue|contents/second.mp3|pad1");
    cues.plan.direction = d::SyncPlan::Direction::ToB;
    cues.plan.match.trackA = second;
    cues.plan.match.trackB = second;
    cues.plan.match.trackB.cues = {hot(1, 1500), hot(3, 90000)};
    cues.plan.cuesToApply = {hot(1, 1000), hot(2, 5000)};
    cues.plan.positionToleranceMs = 50;
    cues.pathKey = "contents/second.mp3";
    proposal.cuesToEngine.push_back(cues);

    RekordboxExportSyncListModel model;
    model.setProposal(proposal, "/stick");
    assert(model.rowCount() == 5);
    // The legend's words: Night Drive added; Night Drive and Second Song
    // put into "Warm Up" (two tracks, each once); the playlist created.
    {
        const QVariantMap legend = RekordboxExportSyncListModel::legendTexts(model.summaryCounts());
        assert(legend.value("newTracks").toString() == QStringLiteral("1 track added"));
        assert(legend.value("newPlaylists").toString() == QStringLiteral("1 playlist created"));
        assert(legend.value("changed").toString()
               == QStringLiteral("2 tracks moved between playlists, 1 track's cues changed"));
        assert(legend.value("removed").toString().isEmpty() && legend.value("other").toString().isEmpty());
        QVariantMap some;
        some.insert(QStringLiteral("tracksRemoved"), 3);
        some.insert(QStringLiteral("playlistsRemoved"), 1);
        some.insert(QStringLiteral("membershipRemoves"), 1);
        some.insert(QStringLiteral("playlistsRenamed"), 2);
        some.insert(QStringLiteral("ratingsAndComments"), 2);
        const QVariantMap other = RekordboxExportSyncListModel::legendTexts(some);
        assert(other.value("removed").toString()
               == QStringLiteral("3 tracks removed, 1 playlist removed, 1 track taken out of a playlist"));
        assert(other.value("other").toString() == QStringLiteral("2 playlists renamed"));
        assert(other.value("changed").toString() == QStringLiteral("2 ratings, comments and genres changed"));
        assert(other.value("newTracks").toString().isEmpty());
    }
    assert(model.index(0).data(RekordboxExportSyncListModel::SectionRole).toString() == QStringLiteral("playlists"));
    assert(model.index(0).data(RekordboxExportSyncListModel::SectionIndexRole).toInt() == 1);

    const auto rowOf = [&model](const QString &kind, int nth = 0) {
        for (int i = 0; i < model.rowCount(); ++i) {
            if (model.rows()[static_cast<std::size_t>(i)].kind == kind && nth-- == 0) {
                return i;
            }
        }
        return -1;
    };
    // The cue strips' data (CueSidesRole): a cue row has both copies,
    // rekordbox's first, and the one the save writes (Engine) says what it
    // gains and loses and holds the cues it will have.
    {
        const int cueRow = rowOf(QStringLiteral("cues"));
        const QVariantList sides = model.index(cueRow).data(RekordboxExportSyncListModel::CueSidesRole).toList();
        assert(sides.size() == 2);
        const QVariantMap rb = sides[0].toMap();
        const QVariantMap en = sides[1].toMap();
        std::cout << "  cue sides: " << rb.value("cueText").toString().toStdString() << " | "
                  << en.value("cueText").toString().toStdString() << "\n";
        assert(rb.value("written").toBool() == false);
        assert(en.value("written").toBool() == true);
        assert(rb.value("cues").toList().isEmpty());
        assert(rb.value("cueText").toString() == QStringLiteral("no cues"));
        const QVariantList now = en.value("cues").toList();
        assert(now.size() == 2);
        assert(now[0].toMap().value("hotCueNumber").toInt() == 1 && now[0].toMap().value("positionMs").toDouble() == 1500);
        assert(now[1].toMap().value("hotCueNumber").toInt() == 3 && now[1].toMap().value("positionMs").toDouble() == 90000);
        const QVariantList proposed = en.value("proposedCues").toList();
        assert(proposed.size() == 2);
        assert(proposed[0].toMap().value("hotCueNumber").toInt() == 1
               && proposed[0].toMap().value("positionMs").toDouble() == 1000);
        assert(proposed[1].toMap().value("hotCueNumber").toInt() == 2
               && proposed[1].toMap().value("positionMs").toDouble() == 5000);
        // Pad 1 at 0:01.500 becomes 0:01.000, pad 3 goes, pad 2 comes:
        // two gained, two lost.
        assert(en.value("cueText").toString() == QStringLiteral("2 hot · gains 2 · loses 2"));
        // A track to add: rekordbox's copy alone, its three cues.
        const QVariantList add = model.index(rowOf(QStringLiteral("addTrack")))
                                     .data(RekordboxExportSyncListModel::CueSidesRole).toList();
        assert(add.size() == 1 && add[0].toMap().value("cues").toList().size() == 3);
        assert(add[0].toMap().value("cueText").toString() == QStringLiteral("2 hot · 1 memory"));
        // A membership carries none.
        assert(model.index(rowOf(QStringLiteral("addMember"))).data(RekordboxExportSyncListModel::CueSidesRole)
                   .toList().isEmpty());
    }
    const auto expect = [&model](int row, const QStringList &lines) {
        const QStringList got = model.index(row).data(RekordboxExportSyncListModel::DetailsRole).toStringList();
        if (got != lines) {
            std::cerr << "details of row " << row << ":\n";
            for (const auto &line : got) {
                std::cerr << "  " << line.toStdString() << "\n";
            }
        }
        assert(got == lines);
        assert(model.details(row) == lines);
    };
    expect(rowOf(QStringLiteral("addTrack")),
           {QStringLiteral("Adds this track to Engine, as rekordbox has it:"), QStringLiteral("Title: Night Drive"),
            QStringLiteral("Artist: Ana Example"), QStringLiteral("File: Contents/night.mp3"),
            QStringLiteral("BPM: 124, key: Am, length: 6:31"), QStringLiteral("Rating: 4 stars"),
            QStringLiteral("Comment: \"warm up\""), QStringLiteral("Pad 1: 0:01.000"),
            QStringLiteral("Pad 2: loop 0:30.000 to 0:34.000"), QStringLiteral("Memory cue: 1:00.500"),
            QStringLiteral("Cover: yes"), QStringLiteral("Joins \"Warm Up\" #1")});
    expect(rowOf(QStringLiteral("addMember"), 1),
           {QStringLiteral("Puts Second Song into \"Warm Up\" on Engine"),
            QStringLiteral("Position in rekordbox: #2"), QStringLiteral("Goes after Night Drive by Ana Example"),
            QStringLiteral("If that track is left out, it goes where that track would have gone"),
            QStringLiteral("File: Contents/second.mp3")});
    expect(rowOf(QStringLiteral("cues")),
           {QStringLiteral("Writes Engine's cues:"), QStringLiteral("Pad 1: was 0:01.500, now 0:01.000"),
            QStringLiteral("Pad 2: new, 0:05.000"), QStringLiteral("Pad 3: 1:30.000, cleared")});
    // Covers: the add's is the rekordbox track's, as a local file URL; a
    // playlist row has no track and no cover; a cue row falls back on the
    // other side's copy.
    {
        const QModelIndex addAt = model.index(rowOf(QStringLiteral("addTrack")));
        assert(addAt.data(RekordboxExportSyncListModel::HasTrackRole).toBool());
        const QString url = addAt.data(RekordboxExportSyncListModel::ArtworkPathRole).toString();
        assert(url.startsWith(QStringLiteral("file:")));
        assert(QUrl(url).toLocalFile().toStdString() == night.artworkPath);
        const QModelIndex createAt = model.index(rowOf(QStringLiteral("createPlaylist")));
        assert(!createAt.data(RekordboxExportSyncListModel::HasTrackRole).toBool());
        assert(createAt.data(RekordboxExportSyncListModel::ArtworkPathRole).toString().isEmpty());
        const QModelIndex memberAt = model.index(rowOf(QStringLiteral("addMember")));
        assert(QUrl(memberAt.data(RekordboxExportSyncListModel::ArtworkPathRole).toString()).toLocalFile().toStdString()
               == night.artworkPath);
        assert(model.index(rowOf(QStringLiteral("cues"))).data(RekordboxExportSyncListModel::HasTrackRole).toBool());
    }
    // The overview bar's categories, by hand: the add, the create, two
    // membership adds and the cues.
    {
        const QVariantMap categories = model.categoryCounts();
        assert(categories.value("newTracks").toInt() == 1);
        assert(categories.value("newPlaylists").toInt() == 1);
        assert(categories.value("changed").toInt() == 3);
        assert(categories.value("removed").toInt() == 0);
        assert(categories.value("other").toInt() == 0);
    }
    // A playlist the add no longer joins in this save says so.
    model.setIncluded(rowOf(QStringLiteral("addMember")), false);
    assert(model.details(rowOf(QStringLiteral("addTrack"))).last() == QStringLiteral("Joins no playlist in this save"));

    // With a conflict, it heads the list.
    d::EngineUpdateConflict conflict;
    conflict.header = header("member|7|contents/third.mp3");
    conflict.header.checkedByDefault = false;
    conflict.header.conflict = true;
    conflict.rekordboxSide = "Take it out";
    conflict.engineSide = "Keep it";
    d::MembershipEdit takeOut = first;
    takeOut.kind = d::MembershipEdit::Kind::Remove;
    takeOut.track = second;
    takeOut.header.dependsOn.clear();
    conflict.rekordboxChoice = {takeOut};
    proposal.conflicts.push_back(conflict);
    model.setProposal(proposal, "/stick");
    assert(model.index(0).data(RekordboxExportSyncListModel::SectionRole).toString() == QStringLiteral("conflicts"));
    assert(model.index(0).data(RekordboxExportSyncListModel::SectionIndexRole).toInt() == 0);
    assert(model.index(1).data(RekordboxExportSyncListModel::SectionRole).toString() == QStringLiteral("playlists"));
    expect(0, {QStringLiteral("Why: test"), QStringLiteral("Take it out (rekordbox's side):"),
               QStringLiteral("  Takes Second Song out of \"Warm Up\" on Engine"), QStringLiteral("  Position on Engine: #2"),
               QStringLiteral("  The track stays in the library"), QStringLiteral("  File: Contents/second.mp3"),
               QStringLiteral("Keep it (Engine DJ's side):"), QStringLiteral("  writes nothing; Engine keeps what it has")});
    // Not in the bar until answered; answered toward rekordbox it is a
    // membership remove, and removed.
    assert(model.categoryCounts().value("removed").toInt() == 0);
    assert(model.resolveConflict(0, true));
    assert(model.categoryCounts().value("removed").toInt() == 1);
    assert(model.categoryCounts().value("changed").toInt() == 3);
    std::cout << "case 7 (conflicts first, playlists first without them; details of an add, a membership, cues "
                 "and a conflict) OK\n";
}

// 8. See the top of the file.
void testOrderOnFirstRun(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_unanswered_order");
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    const auto uncheckAll = [&] {
        for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                    "cuesToEngine", "restoresToRekordbox"}) {
            controller.setSectionIncluded(QString::fromLatin1(section), false);
        }
        assert(controller.checkedCount() == 0);
    };

    // The fixture's one new playlist and its members, onto Engine.
    uncheckAll();
    const int create = firstRow(controller, Section::Playlists, QStringLiteral("createPlaylist"));
    const Row createRow = rowsOf(controller)[static_cast<std::size_t>(create)];
    const std::string playlistPath = std::get<seabass::domain::PlaylistCreate>(*createRow.edit).path;
    const std::uint32_t pdbId = std::get<seabass::domain::PlaylistCreate>(*createRow.edit).pdbId;
    std::vector<std::string> memberKeys;
    for (int m : rowsDependingOn(controller, createRow.header.key)) {
        controller.setIncluded(m, true);
        memberKeys.push_back(std::get<seabass::domain::MembershipEdit>(*rowsOf(controller)[static_cast<std::size_t>(m)].edit).pathKey);
    }
    assert(memberKeys.size() >= 3);
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });

    // No record, and Engine's first and last member swapped.
    fs::remove(testing::baselineFileOf(stick));
    const auto list = testing::sqlRows(stick.db, "SELECT id FROM Playlist WHERE parentListId = 0 AND title = '"
                                                     + playlistPath + "';");
    assert(list.size() == 1);
    const auto tracks = testing::rootPlaylistTracks(stick.db, playlistPath);
    assert(tracks.size() == memberKeys.size());
    const std::string first = std::to_string(tracks.front());
    const std::string last = std::to_string(tracks.back());
    const std::string where = " WHERE listId = " + list[0][0] + " AND trackId = ";
    assert(testing::sqlExec(stick.db, "UPDATE PlaylistEntity SET trackId = -1" + where + first + ";"
                                          "UPDATE PlaylistEntity SET trackId = " + first + where + last + ";"
                                          "UPDATE PlaylistEntity SET trackId = " + last + where + "-1;"));

    const auto orderRows = [&](seabass::domain::EngineUpdateReason reason) {
        int n = 0;
        for (const auto &row : rowsOf(controller)) {
            if (row.header.reason == reason) {
                assert(row.section == Section::Membership && "an order is never a conflict");
                ++n;
            }
        }
        return n;
    };
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    assert(!controller.hasBaseline());
    printCounts(controller);
    // No question: the swap moves two members, each a remove and an add,
    // checked, all under the playlist's order item. The fixture's
    // conflicts and nothing more.
    assert(orderRows(seabass::domain::EngineUpdateReason::NoBaselineOrder) == 4
           && "the swap is four checked moves on a run without a record");
    assert(controller.conflictCount() == FixtureConflictRows);
    // The new playlist's members are on Engine now, and the order's four
    // moves join the rest, ticked: 925 - 14 + 4 = 915, 953 - 1 - 14 + 4.
    const int saved = static_cast<int>(memberKeys.size());
    assert(count(controller, "membership") == FixtureMembership - saved + 4);
    assert(controller.checkedCount() == FixtureChecked - FixtureCreates - saved + 4);
    int takes = 0;
    int puts = 0;
    for (int i = 0; i < controller.rows()->rowCount(); ++i) {
        const Row &row = rowsOf(controller)[static_cast<std::size_t>(i)];
        if (row.header.reason != seabass::domain::EngineUpdateReason::NoBaselineOrder) {
            continue;
        }
        assert(row.header.key == seabass::domain::orderItemKey(pdbId));
        assert(row.included && row.header.checkedByDefault && !row.header.conflict);
        assert(row.header.reasonText == "The two orders differ (2 tracks move); Engine DJ takes rekordbox's order");
        const auto &edit = std::get<seabass::domain::MembershipEdit>(*row.edit);
        assert(edit.playlistPath == playlistPath);
        (edit.kind == seabass::domain::MembershipEdit::Kind::Remove ? takes : puts) += 1;
    }
    assert(takes == 2 && puts == 2);

    // Saved with every question unanswered and every change left out: only
    // the record is written.
    uncheckAll();
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    assert(session->pendingCount() == 1);
    saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });

    const auto baseline = testing::readBaseline(stick);
    assert(baseline);
    const auto *recorded = baseline->findPlaylist(pdbId);
    assert(recorded && recorded->members == memberKeys && "every member, in rekordbox's order");

    printCounts(controller);
    assert(controller.hasBaseline());
    assert(orderRows(seabass::domain::EngineUpdateReason::NoBaselineOrder) == 0);
    assert(orderRows(seabass::domain::EngineUpdateReason::BothChanged) == 0);
    const std::string orderKey = seabass::domain::orderItemKey(pdbId);
    assert(!keysListed(controller).count(orderKey) && "left out, and not said to be Engine's own change");

    // In the one place that counts it, and from there offered again: listed
    // with the rest, still left out until the DJ says otherwise.
    const int leftOut = controller.keptOutCount();
    assert(leftOut > 1 && !controller.keptOutShown() && !controller.canStage());
    controller.showKeptOut();
    waitUntilIdle(controller);
    assert(controller.errorMessage().isEmpty() && controller.keptOutShown() && controller.checkedCount() == 0);
    assert(!controller.canStage() && "to look is no change");
    int order = -1;
    for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
        const Row &row = rowsOf(controller)[i];
        if (row.header.key == orderKey) {
            assert(row.keptOut && !row.included);
            order = static_cast<int>(i);
        }
    }
    assert(order >= 0 && orderRows(seabass::domain::EngineUpdateReason::NoBaselineOrder) == 4);
    controller.setKeptOut(order, false);
    assert(controller.canStage() && "offered again: the save records it");
    controller.stageSelected();
    assert(session->pendingCount() == 1 && "the record alone");
    saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    assert(controller.keptOutCount() == leftOut - 1 && !controller.keptOutShown());
    assert(orderRows(seabass::domain::EngineUpdateReason::NoBaselineOrder) == 4 && "offered, by the next sync too");
    assert(controller.checkedCount() == 0 && "and never ticked over what may be Engine's own by now");

    // Undo Last Save leaves it out again.
    saveAndWait(session, controller, [](LibraryEditSession *, RekordboxExportSyncController &c) { c.undoLastOperation(); });
    assert(controller.keptOutCount() == leftOut && !keysListed(controller).count(orderKey));
    std::cout << "case 8 (an order without a record: rekordbox's, checked; left out, counted, shown and offered "
                 "again) OK\n";
}

// 8a. An order Seabass changed and rekordbox still has as it was (#571): asked.
//     Engine's side is remembered, and the record keeps Seabass's order with
//     the note; rekordbox's side gives Engine rekordbox's order.
void testOrderOfBeforeSeabass(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_order_of_before");
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine", "restoresToRekordbox"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    const int create = firstRow(controller, Section::Playlists, QStringLiteral("createPlaylist"));
    assert(create >= 0);
    const Row createRow = rowsOf(controller)[static_cast<std::size_t>(create)];
    const std::string path = std::get<seabass::domain::PlaylistCreate>(*createRow.edit).path;
    const std::uint32_t id = std::get<seabass::domain::PlaylistCreate>(*createRow.edit).pdbId;
    for (int m : rowsDependingOn(controller, createRow.header.key)) {
        controller.setIncluded(m, true);
    }
    seabass::testing::stageLeavingOut(controller);
    saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });

    // As a reorder in Seabass and an export after it leave the stick: the
    // first and the last track have changed places in Engine and the record.
    const auto tracks = testing::rootPlaylistTracks(stick.db, path);
    assert(tracks.size() >= 3);
    const auto list = testing::sqlRows(stick.db, "SELECT id FROM Playlist WHERE parentListId = 0 AND title = '" + path + "';");
    assert(list.size() == 1);
    const std::string first = std::to_string(tracks.front());
    const std::string last = std::to_string(tracks.back());
    const std::string where = " WHERE listId = " + list[0][0] + " AND trackId = ";
    assert(testing::sqlExec(stick.db, "UPDATE PlaylistEntity SET trackId = -1" + where + first + ";"
                                          "UPDATE PlaylistEntity SET trackId = " + first + where + last + ";"
                                          "UPDATE PlaylistEntity SET trackId = " + last + where + "-1;"));
    auto record = testing::readBaseline(stick);
    assert(record);
    std::vector<std::string> turned;
    for (auto &playlist : record->playlists) {
        if (playlist.id == id) {
            assert(playlist.members.size() == tracks.size());
            seabass::domain::writeReorderedHere(*record, id, {record->pdbSequence, playlist.members});
            std::swap(playlist.members.front(), playlist.members.back());
            turned = playlist.members;
        }
    }
    assert(!turned.empty());
    const std::string orderKey = seabass::domain::orderItemKey(id);
    const auto question = [&] {
        int found = -1;
        for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
            const Row &row = rowsOf(controller)[i];
            if (row.header.key == orderKey) {
                assert(row.section == Section::Conflicts && !row.included && found < 0 && "one question, not ticked");
                found = static_cast<int>(i);
            }
        }
        return found;
    };
    for (const bool rekordboxs : {false, true}) {
        testing::plantBaseline(stick, *record);
        analyze(controller, stick);
        assert(controller.errorMessage().isEmpty());
        const int asked = question();
        assert(asked >= 0 && !controller.canStage());
        controller.resolveConflict(asked, rekordboxs);
        assert(controller.canStage());
        controller.stageSelected();
        const QVariantMap summary =
            saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
        assert(summary.value("error").toString().isEmpty());
        assert(question() < 0 && "answered, and not asked again");
        const auto after = testing::readBaseline(stick);
        const auto *recorded = after ? after->findPlaylist(id) : nullptr;
        assert(recorded);
        const auto note = seabass::domain::reorderedHere(*after, id);
        if (rekordboxs) {
            assert(testing::rootPlaylistTracks(stick.db, path) == tracks && "rekordbox's order, in Engine");
            assert(recorded->members != turned && !note);
        } else {
            assert(testing::rootPlaylistTracks(stick.db, path) != tracks && "Engine keeps Seabass's");
            assert(recorded->members == turned && note && after->declined.count(orderKey) == 1);
        }
    }
    std::cout << "case 8a (an order of before Seabass's: asked, either answer holds) OK\n";
}

// 8b. One row ticked and saved settles that row alone (#570): every other
//     one is offered by the next sync, question or not.
void testUntickedIsOfferedAgain(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_unticked_again");
    testing::giveRowsASampleRate(stick.engine);  // no cues without a rate (#433)
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    const auto open = [&] {
        std::set<std::string> keys;
        for (const Row &row : rowsOf(controller)) {
            if (row.section == Section::Conflicts || RekordboxExportSyncListModel::writable(row.section)) {
                keys.insert(row.header.key);
            }
        }
        return keys;
    };
    for (int save = 0; save < 2; ++save) {
        std::set<std::string> before = open();
        const int cue = firstRow(controller, Section::CuesToEngine);
        assert(cue >= 0);
        for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                    "cuesToEngine", "restoresToRekordbox"}) {
            controller.setSectionIncluded(QString::fromLatin1(section), false);
        }
        assert(save == 0 || !controller.canStage());
        controller.setIncluded(cue, true);
        assert(controller.checkedCount() == 1);
        before.erase(rowsOf(controller)[static_cast<std::size_t>(cue)].header.key);
        controller.stageSelected();
        assert(controller.errorMessage().isEmpty());
        const QVariantMap summary =
            saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
        assert(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == 1);
        const std::set<std::string> after = open();
        for (const auto &key : before) {
            if (!after.count(key)) {
                std::cerr << "FAIL: " << key << " is not offered again after save " << save + 1 << "\n";
            }
        }
        assert(after == before);
        assert(controller.keptOutCount() == 0 && "nobody left anything out");
    }
    std::cout << "case 8b (one row saved, every other one offered again, twice) OK\n";
}

// 9. See the top of the file.
void testDeclinedByDependency(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_declined_by_dependency");
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine", "restoresToRekordbox"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    assert(controller.checkedCount() == 0);

    // The user unticks the create only; its members go with it.
    const int create = firstRow(controller, Section::Playlists, QStringLiteral("createPlaylist"));
    const std::string createKey = rowsOf(controller)[static_cast<std::size_t>(create)].header.key;
    std::vector<std::string> memberItems;
    for (int m : rowsDependingOn(controller, createKey)) {
        memberItems.push_back(rowsOf(controller)[static_cast<std::size_t>(m)].header.key);
        controller.setIncluded(m, true);
    }
    assert(memberItems.size() >= 3);
    assert(included(controller, create));
    controller.setIncluded(create, false);
    for (int m : rowsDependingOn(controller, createKey)) {
        assert(!included(controller, m));
    }
    assert(controller.checkedCount() == 0);
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    assert(session->pendingCount() == 1 && "only the record");
    saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });

    auto baseline = testing::readBaseline(stick);
    assert(baseline);
    assert(baseline->declined.count(createKey) == 1 && "the create the user left out is declined");
    int membersDeclined = 0;
    for (const auto &key : memberItems) {
        membersDeclined += static_cast<int>(baseline->declined.count(key));
    }
    std::cout << "  members declined with the create: " << membersDeclined << " of " << memberItems.size() << "\n";
    assert(membersDeclined == 0 && "a member unticked only with its create is not declined");

    // rekordbox renames the playlist: the create's declined state no
    // longer matches, so it is offered again.
    baseline->declined[createKey] = "renamed in rekordbox since";
    testing::plantBaseline(stick, *baseline);
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    const int again = firstRow(controller, Section::Playlists, QStringLiteral("createPlaylist"));
    assert(again >= 0 && rowsOf(controller)[static_cast<std::size_t>(again)].header.key == createKey);
    assert(included(controller, again) && "the create comes back ticked");
    const std::vector<int> back = rowsDependingOn(controller, createKey);
    std::cout << "  members offered again: " << back.size() << " of " << memberItems.size() << "\n";
    assert(back.size() == memberItems.size() && "its members come back with it");
    for (int m : back) {
        assert(included(controller, m) && "ticked, as the create is");
    }

    // The create off and on again: its members come back. Then off, and one
    // member ticked, which brings the create alone: the others stay out,
    // offered again and not declined (#503).
    controller.setIncluded(again, false);
    controller.setIncluded(again, true);
    for (int m : back) {
        assert(included(controller, m) && "back with the create");
    }
    controller.setIncluded(again, false);
    controller.setIncluded(back.back(), true);
    assert(included(controller, again) && !included(controller, back.front()));
    const auto memberAt = [&](int row) {
        return std::get<seabass::domain::MembershipEdit>(*rowsOf(controller)[static_cast<std::size_t>(row)].edit);
    };
    const seabass::domain::MembershipEdit lastMember = memberAt(back.back());
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    baseline = testing::readBaseline(stick);
    assert(baseline && !baseline->declined.count(createKey));
    for (const auto &key : memberItems) {
        assert(!baseline->declined.count(key) && "nobody said no to this one");
    }

    // Engine's playlist holds its last track now. The first left out, the
    // second one goes first and not behind the last (#503).
    analyze(controller, stick);
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine", "restoresToRekordbox"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    std::vector<int> left;
    for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
        const auto &key = rowsOf(controller)[i].header.key;
        if (std::find(memberItems.begin(), memberItems.end(), key) != memberItems.end()) {
            left.push_back(static_cast<int>(i));
        }
    }
    assert(left.size() + 1 == memberItems.size());
    const seabass::domain::MembershipEdit second = memberAt(left[1]);
    assert(second.afterPathKey == memberAt(left[0]).pathKey && memberAt(left[0]).afterPathKey.empty());
    controller.setIncluded(left[1], true);
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    const auto tracks = testing::rootPlaylistTracks(stick.db, second.playlistPath);
    assert(tracks.size() == 2);
    for (std::size_t i = 0; i < 2; ++i) {
        const auto path = testing::sqlRows(stick.db, "SELECT path FROM Track WHERE id = " + std::to_string(tracks[i]) + ";");
        const std::string file = pathToUtf8(pathFromUtf8((i == 0 ? second : lastMember).track.filePath).filename());
        assert(path.size() == 1 && path[0][0].size() >= file.size()
               && path[0][0].compare(path[0][0].size() - file.size(), file.size(), file) == 0);
    }
    std::cout << "case 9 (a row unticked with its dependency is not declined: the create comes back with its "
                 "members) OK\n";
}

// 12. Issue #99 on a copy of the fixture's stick: rekordbox gives a
//     deleted playlist's id to a new, unrelated one. The record says id N
//     was "Reused Old" holding tracks Q, and Engine has "Reused Old"
//     holding exactly Q; rekordbox's id N is "Playlist 006", which holds
//     none of Q. The page deletes "Reused Old" and creates "Playlist 006",
//     two items (the delete under a key of the plan's own), never renames
//     the one into the other. Saved:
//     a: everything ticked: "Playlist 006" holds rekordbox's tracks in
//        rekordbox's order;
//     b: the whole Membership section unticked: it holds nothing;
//     c: the old playlist's delete unticked, the rest ticked: Engine
//        keeps "Reused Old";
//     d: the create unticked, the delete ticked: Engine has neither;
//     e: both unticked: Engine untouched.
//     Every time: none of Q under the new name, the record holds no
//     "Reused Old" and nothing but the file's key grammar, the next
//     analysis offers nothing under the id, and a "Reused Old" left on
//     Engine is listed as Engine's own playlist. Then (where Engine has
//     "Playlist 006") rekordbox puts one of Q into it: the page offers
//     the add, ticked, and nothing says Engine took it out (the defect
//     the reviews left open: the old playlist's tracks recorded under
//     the new one).
//     f: as a, the record also declining a rename of "Reused Old" to
//        "Playlist 006" (a decline of the old item that matches the new
//        create's state): the create is offered all the same, ticked, and
//        no decline under the id survives the save.
//     g: every decline the first save recorded kept, and one more: the
//        add of one of "Playlist 006"'s tracks into the old playlist
//        (rekordbox's old playlist held it). Not certain any more that the
//        two are unrelated, nor that they are one: "Playlist 006" keeps
//        one of the four tracks, so a conflict under the id (#125), never
//        a rename, nothing saved.
//     Every case that ticks both: the old playlist's delete is staged
//        directly before the new one's create (stageSelected), so no
//        stopped save lands the create without the delete.
//     h: as a, the DJ's Cancel arriving while "Reused Old" is deleted:
//        the delete lands, the create does not. No warning; Engine has
//        neither playlist; the record holds nothing under the id; the
//        next analysis offers the create, ticked, with every member's add,
//        no conflict and nothing saying Engine took a track out. Staged
//        and saved, the record is a's.
//     j: as h, one of "Playlist 006"'s members unticked: the next analysis
//        offers the create and the other adds; that one stays out, its
//        decline made about this same playlist.
//     i: as a, a cancel arriving after a change staged before both halves
//        landed: neither half on the stick, the record keeps "Reused Old"
//        with Q and exactly its own declines under the id (one planted),
//        and the next analysis offers the delete and the create again.
//     k: as i, one of "Playlist 006"'s members unticked.
//     l: as i, the create unticked (the delete ticked).
//     m: as i, "Reused Old" made in Seabass (#579): its delete is asked,
//        answered with it, and asked again afterwards, never ticked.
enum class ReusedSave {
    Members,
    Bare,
    OldLeft,
    NewLeft,
    Declined,
    RenameDeclined,
    MemberDeclined,
    CancelAfterDelete,
    CancelBeforeBoth,
    CancelAfterDeleteMemberUnticked,
    CancelBeforeBothMemberUnticked,
    CancelBeforeBothCreateUnticked,
    CancelBeforeBothMarked
};

// A staged change, forwarded, that stops the save once it has landed
// (stopAfter) the way the DJ's Cancel arrives while it is written, through
// the save's own token. Everything else is the staged change's own.
class Forwarded final : public PendingChange
{
public:
    Forwarded(std::shared_ptr<PendingChange> staged, bool stopAfter)
        : m_staged(std::move(staged)), m_stopAfter(stopAfter)
    {
    }
    QString id() const override { return m_staged->id(); }
    QString description() const override { return m_staged->description(); }
    QString subject() const override { return m_staged->subject(); }
    QString unit() const override { return m_staged->unit(); }
    int unitsWritten() const override { return m_staged->unitsWritten(); }
    int unitsSkipped() const override { return m_staged->unitsSkipped(); }
    QString verb() const override { return m_staged->verb(); }
    QString playlistEdited() const override { return m_staged->playlistEdited(); }
    bool writesRows() const override { return m_staged->writesRows(); }
    QStringList unitKeys() const override { return m_staged->unitKeys(); }
    QStringList formatsTouched() const override { return m_staged->formatsTouched(); }
    QString owner() const override { return m_staged->owner(); }
    std::vector<seabass::gui::BackupTarget> filesToBackup(seabass::gui::SaveContext &ctx) const override
    {
        return m_staged->filesToBackup(ctx);
    }
    std::vector<seabass::gui::RekordboxWrite> rekordboxWrites() const override { return m_staged->rekordboxWrites(); }
    void beforeSave(seabass::gui::SaveContext &ctx) override { m_staged->beforeSave(ctx); }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &ctx) override
    {
        const auto outcome = m_staged->apply(ctx);
        if (m_stopAfter) {
            const_cast<seabass::application::CancellationToken &>(ctx.cancel()).cancel();
        }
        return outcome;
    }

private:
    std::shared_ptr<PendingChange> m_staged;
    bool m_stopAfter = false;
};

// Writes nothing and stops the save once it has landed: a change staged
// before everything else, which the cancel lets land.
class LandsThenStops final : public PendingChange
{
public:
    QString id() const override { return QStringLiteral("rekordbox-export-sync:test-stop"); }
    QString description() const override { return QStringLiteral("stops the save"); }
    QString unit() const override { return QStringLiteral("changes"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &ctx) override
    {
        const_cast<seabass::application::CancellationToken &>(ctx.cancel()).cancel();
        return seabass::gui::ChangeOutcome::success();
    }
};

void testReusedPlaylistId(const fs::path &fixture, ReusedSave how)
{
    const char *const names[] = {"export_sync_reused_id",          "export_sync_reused_id_bare",
                                 "export_sync_reused_id_old",      "export_sync_reused_id_new",
                                 "export_sync_reused_id_declined", "export_sync_reused_id_rename_declined",
                                 "export_sync_reused_id_member_declined", "export_sync_reused_id_cancel_after_delete",
                                 "export_sync_reused_id_cancel_before_both", "export_sync_reused_id_cancel_after_delete_member",
                                 "export_sync_reused_id_cancel_member_unticked",
                                 "export_sync_reused_id_cancel_create_unticked",
                                 "export_sync_reused_id_cancel_marked"};
    const char *const letters[] = {"a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "l", "m"};
    const bool marked = how == ReusedSave::CancelBeforeBothMarked;
    const bool afterDelete = how == ReusedSave::CancelAfterDelete || how == ReusedSave::CancelAfterDeleteMemberUnticked;
    const bool beforeBoth = how == ReusedSave::CancelBeforeBoth || how == ReusedSave::CancelBeforeBothMemberUnticked
        || how == ReusedSave::CancelBeforeBothCreateUnticked || marked;
    const bool cancelled = afterDelete || beforeBoth;
    const bool all = how == ReusedSave::Members || how == ReusedSave::RenameDeclined || cancelled;
    const bool tickDelete = all || how == ReusedSave::Bare || how == ReusedSave::NewLeft;
    const bool tickCreate =
        (all && how != ReusedSave::CancelBeforeBothCreateUnticked) || how == ReusedSave::Bare || how == ReusedSave::OldLeft;
    const bool tickMembers = (all && how != ReusedSave::CancelBeforeBothCreateUnticked) || how == ReusedSave::OldLeft;
    namespace d = seabass::domain;
    namespace engine = seabass::infrastructure::engine;
    const auto stick =
        testing::makeEngineChangeStick(fixture, names[static_cast<int>(how)]);
    const std::string letter = letters[static_cast<int>(how)];
    const std::string newName = "Playlist 006";
    const std::string oldName = "Reused Old";
    const std::string enginePath = pathToUtf8(stick.engine);
    const char *sections[] = {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                              "cuesToEngine", "restoresToRekordbox"};

    // A record of the stick as it stands: a save with nothing ticked.
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    for (const char *section : sections) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    auto baseline = testing::readBaseline(stick);
    assert(baseline);
    d::BaselinePlaylist *reused = nullptr;
    for (auto &playlist : baseline->playlists) {
        if (playlist.path == newName) {
            reused = &playlist;
        }
    }
    assert(reused && !reused->folder);

    // Both catalogs, paired as the planner pairs them. rekordbox's
    // "Playlist 006" from export.pdb (the record holds only the members
    // that were level), and Q: three tracks both catalogs list that it
    // does not hold, by their Engine rows.
    seabass::infrastructure::rekordbox::KaitaiRekordboxReader rekordboxReader(pathToUtf8(stick.pioneer));
    const std::vector<d::Track> rekordbox = rekordboxReader.readAll();
    engine::LibdjinteropEngineReader engineReader(enginePath);
    const std::vector<d::Track> engineTracks = seabass::application::ScanLibrary(engineReader).execute();
    std::map<std::string, std::int64_t> engineIdByKey;
    for (const auto &[r, e] : d::matchTracks(rekordbox, engineTracks, d::MatchScope::OneStick)) {
        engineIdByKey[testing::keyOf(stick, *r)] = std::stoll(e->sourceId);
    }
    std::vector<std::pair<int, const d::Track *>> placed;
    for (const auto &track : rekordbox) {
        for (const auto &membership : track.playlists) {
            if (membership.name == newName) {
                placed.emplace_back(membership.position, &track);
            }
        }
    }
    std::sort(placed.begin(), placed.end());
    assert(!placed.empty() && "the fixture's playlist has tracks");
    std::set<std::string> rekordboxSet;
    std::vector<std::string> rekordboxFiles;  // its tracks' file names, in its order
    for (const auto &entry : placed) {
        rekordboxSet.insert(testing::keyOf(stick, *entry.second));
        rekordboxFiles.push_back(pathToUtf8(pathFromUtf8(entry.second->filePath).filename()));
    }
    std::vector<std::string> q;
    for (const auto &entry : engineIdByKey) {
        if (!rekordboxSet.count(entry.first) && q.size() < 3) {
            q.push_back(entry.first);
        }
    }
    assert(q.size() == 3 && "the fixture has tracks for the old playlist");

    const std::uint32_t id = reused->id;
    const std::string key = "playlist:" + std::to_string(id);
    reused->path = oldName;
    reused->members = q;
    // Nothing of id N declined, so the page offers what it plans for it
    // (but f, which declines the old item's rename to the new name, g,
    // whose one decline under the id is a member's, and i to l, which
    // plant an order's).
    // The old playlist and its tracks are rekordbox's: no line of the
    // first Sync's says otherwise of id N (#559, a delete goes by the
    // record's origin of the id, also under the plan's reused: key).
    assert(baseline->marksOwnAdditions);
    for (auto it = baseline->declined.begin(); it != baseline->declined.end();) {
        const bool ofReused = it->first == key || it->first == "order:" + std::to_string(id)
            || it->first.rfind("member:" + std::to_string(id) + ":", 0) == 0
            || it->first == "seabass:" + key || it->first == "seabass-unknown:" + key
            || it->first.rfind("seabass:member:" + std::to_string(id) + ":", 0) == 0;
        it = ofReused ? baseline->declined.erase(it) : std::next(it);
    }
    if (beforeBoth) {
        baseline->declined["order:" + std::to_string(id)] = "planted for the old playlist";
    }
    if (marked) {
        d::setItemOrigin(*baseline, key, d::ItemOrigin::Seabass);
    }
    if (how == ReusedSave::RenameDeclined) {
        baseline->declined[key] = d::engineUpdateStateHash("list:" + newName);
    }
    if (how == ReusedSave::MemberDeclined) {
        baseline->declined["member:" + std::to_string(id) + ":" + *rekordboxSet.begin()] = "the add, declined";
    }
    testing::plantBaseline(stick, *baseline);

    // Engine: its "Playlist 006" becomes "Reused Old", holding Q.
    assert(testing::sqlExec(stick.db, "UPDATE Playlist SET title = '" + oldName + "' WHERE title = '" + newName
                                          + "' AND parentListId = 0;"));
    for (const std::int64_t track : testing::rootPlaylistTracks(stick.db, oldName)) {
        engine::removeFromEnginePlaylistById(enginePath, engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{oldName}), track);
    }
    for (const auto &member : q) {
        engine::addToEnginePlaylistById(enginePath, engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{oldName}), engineIdByKey.at(member));
    }
    assert(testing::rootPlaylistTracks(stick.db, oldName).size() == q.size());

    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    if (how == ReusedSave::MemberDeclined) {
        // Not certainly two playlists (#99), and rekordbox's keeps one of
        // the four tracks rekordbox's old playlist held: not certainly the
        // same either, so a conflict under the id, never a guess (#125).
        bool asked = false;
        for (const auto &row : rowsOf(controller)) {
            const auto *rename = row.edit ? std::get_if<d::PlaylistRename>(&*row.edit) : nullptr;
            assert(!(rename && rename->fromPath == oldName) && "never a rename on a guess");
            const auto *c = row.edit ? std::get_if<d::PlaylistCreate>(&*row.edit) : nullptr;
            if (c && c->path == newName) {
                std::cerr << "FAIL: a playlist rekordbox held one of its tracks in is taken as unrelated\n";
                assert(false);
            }
            asked = asked || (row.section == Section::Conflicts && row.header.key == key);
        }
        assert(asked && "not certain either way: a conflict under the id");
        std::cout << "case 12g (#99, #125: the record's one decline under the id says rekordbox's old playlist held "
                     "a new track, one of four kept: a conflict) OK\n";
        return;
    }
    int create = -1;
    int del = -1;
    std::string oldKey;
    const std::string markedKey = d::reusedPlaylistItemKey(id, oldName);
    const auto asksAboutTheOldOne = [&]() {
        for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
            const Row &row = rowsOf(controller)[i];
            if (row.section == Section::Conflicts && row.header.key == markedKey) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    if (marked) {
        assert(asksAboutTheOldOne() >= 0 && "Seabass made it: its delete is asked");
        controller.resolveConflict(asksAboutTheOldOne(), true);
    }
    {
        bool renamed = false;
        const auto &rows = rowsOf(controller);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (!rows[i].edit) {
                continue;
            }
            if (const auto *rename = std::get_if<d::PlaylistRename>(&*rows[i].edit)) {
                std::cerr << "  the page renames \"" << rename->fromPath << "\" to \"" << rename->toPath << "\"\n";
                renamed = renamed || rename->fromPath == oldName;
            }
            if (const auto *c = std::get_if<d::PlaylistCreate>(&*rows[i].edit); c && c->path == newName) {
                create = static_cast<int>(i);
            }
            if (const auto *e = std::get_if<d::PlaylistDelete>(&*rows[i].edit); e && e->path == oldName) {
                del = static_cast<int>(i);
            }
            if (const auto *m = std::get_if<d::MembershipEdit>(&*rows[i].edit)) {
                assert(m->playlistPath != oldName && "no row of its own for the old playlist's tracks");
            }
        }
        assert(!renamed && "no rename of the old playlist into the new one");
        if (create < 0 && how == ReusedSave::RenameDeclined) {
            std::cerr << "FAIL: the create of \"" << newName << "\" is suppressed by the old playlist's decline\n";
        }
        assert(create >= 0 && del >= 0 && "the old playlist deleted, the new one created");
        assert(rows[static_cast<std::size_t>(create)].included && "the create is offered ticked");
        assert(rows[static_cast<std::size_t>(create)].header.key == key);
        oldKey = rows[static_cast<std::size_t>(del)].header.key;
        assert(oldKey == "reused:" + std::to_string(id) + ":" + oldName && "two items: the delete keyed by the plan");
        assert(!d::parseItemKey(oldKey));
    }

    for (const char *section : sections) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    assert(!included(controller, create) && !included(controller, del));
    if (tickCreate) {
        controller.setIncluded(create, true);
        assert(!included(controller, del) && "the delete is an item of its own");
    }
    if (tickDelete) {
        controller.setIncluded(del, true);
        assert(included(controller, create) == tickCreate && "the create is an item of its own");
    }
    if (tickMembers) {
        for (int m : rowsDependingOn(controller, key)) {
            controller.setIncluded(m, true);
        }
    }
    if (how == ReusedSave::CancelBeforeBothMemberUnticked || how == ReusedSave::CancelAfterDeleteMemberUnticked) {
        const auto members = rowsDependingOn(controller, key);
        assert(!members.empty());
        controller.setIncluded(members.front(), false);
    }
    // What the next analysis may list under the id: nothing.
    const auto underTheId = [&]() {
        int count = 0;
        for (const auto &row : rowsOf(controller)) {
            if (row.header.key == key || row.header.key == oldKey
                || row.header.key.rfind("member:" + std::to_string(id) + ":", 0) == 0) {
                std::cerr << "  listed again: " << row.kind.toStdString() << " " << row.header.key << "\n";
                ++count;
            }
        }
        return count;
    };
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    // The staging order: the old playlist's delete directly before the new
    // one's create, whenever both are ticked.
    int createAt = -1;
    int deleteAt = -1;
    {
        const auto &pending = session->pendingChanges();
        for (std::size_t i = 0; i < pending.size(); ++i) {
            if (pending[i]->unitKeys().contains(QString::fromStdString(key)) && createAt < 0) {
                createAt = static_cast<int>(i);
            }
            if (pending[i]->unitKeys().contains(QString::fromStdString(oldKey))) {
                deleteAt = static_cast<int>(i);
            }
        }
        assert((deleteAt >= 0) == tickDelete && (createAt >= 0) == tickCreate);
        if (tickDelete && tickCreate && createAt != deleteAt + 1) {
            std::cerr << "FAIL: the old playlist's delete is staged at " << deleteAt << ", the create at " << createAt
                      << "\n";
        }
        assert((!tickDelete || !tickCreate || createAt == deleteAt + 1)
               && "the old playlist's delete directly before the new one's create");
    }
    if (cancelled) {
        // The staged changes, each forwarded, in the session's order: the
        // stop after the delete (h, j), or a change before all of them (i).
        const std::vector<std::shared_ptr<PendingChange>> staged = session->pendingChanges();
        QStringList ids;
        for (const auto &change : staged) {
            ids << change->id();
        }
        session->unstageAll(ids);
        std::vector<std::unique_ptr<PendingChange>> restaged;
        if (beforeBoth) {
            restaged.push_back(std::make_unique<LandsThenStops>());
        }
        for (std::size_t i = 0; i < staged.size(); ++i) {
            const bool stop = afterDelete && static_cast<int>(i) == deleteAt;
            restaged.push_back(std::make_unique<Forwarded>(staged[i], stop));
        }
        assert(session->stageAll(std::move(restaged)));
        const QVariantMap first =
            saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
        std::cout << "  cancelled save: error \"" << first.value("error").toString().toStdString() << "\", warning \""
                  << first.value("warning").toString().toStdString() << "\"\n";
        assert(first.value("cancelled").toBool() && first.value("error").toString().isEmpty());
        const auto record = testing::readBaseline(stick);
        assert(record);
        const auto *under = record->findPlaylist(id);
        if (beforeBoth) {
            // Neither half landed: the record as before, the old playlist
            // whole with exactly its own declines under the id, and both
            // halves offered again.
            assert(testing::rootPlaylistTracks(stick.db, oldName).size() == q.size());
            assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = '" + newName + "';") == 0);
            if (!under || under->path != oldName) {
                std::cerr << "FAIL: the record holds id " << id << " as "
                          << (under ? "\"" + under->path + "\"" : std::string("nothing")) << "\n";
            }
            assert(under && under->path == oldName && under->members == q);
            assert(first.value("warning").toString().isEmpty());
            std::map<std::string, std::string> declinedUnderTheId;
            for (const auto &[declinedKey, state] : record->declined) {
                if (declinedKey == key || declinedKey == "order:" + std::to_string(id)
                    || declinedKey.rfind("member:" + std::to_string(id) + ":", 0) == 0) {
                    declinedUnderTheId.emplace(declinedKey, state);
                }
            }
            if (declinedUnderTheId.size() != 1) {
                for (const auto &[declinedKey, state] : declinedUnderTheId) {
                    std::cerr << "  the record declines under the id: " << declinedKey << "\n";
                }
            }
            assert((declinedUnderTheId
                    == std::map<std::string, std::string>{
                        {"order:" + std::to_string(id), "planted for the old playlist"}})
                   && "exactly the previous record's declines under the id");
            bool createAgain = false;
            bool deleteAgain = false;
            for (const auto &row : rowsOf(controller)) {
                createAgain = createAgain || (row.header.key == key && row.kind == QStringLiteral("createPlaylist"));
                deleteAgain = deleteAgain || row.header.key == oldKey;
            }
            if (!createAgain || !deleteAgain) {
                for (const auto &row : rowsOf(controller)) {
                    std::cerr << "  listed: " << row.kind.toStdString() << " " << row.header.key << "\n";
                }
            }
            assert(createAgain && deleteAgain && "both halves offered again");
            if (marked) {
                if (d::itemOrigin(*record, key) != d::ItemOrigin::Seabass) {
                    std::cerr << "FAIL #579: the record no longer says that Seabass made \"" << oldName << "\"\n";
                }
                assert(d::itemOrigin(*record, key) == d::ItemOrigin::Seabass);
                assert(asksAboutTheOldOne() >= 0 && "asked again, never ticked");
            }
            session->unstageAll(session->pendingIds());
            std::cout << "case 12" << letter << " (#99: a cancel before both halves keeps the old playlist in the "
                      << "record, both offered again) OK\n";
            return;
        }
        // The delete landed, the create did not: nothing to warn about,
        // nothing under the id in the record.
        assert(first.value("warning").toString().isEmpty());
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = '" + oldName + "';") == 0);
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = '" + newName + "';") == 0);
        if (under) {
            std::cerr << "FAIL: the record holds id " << id << " as \"" << under->path << "\"\n";
        }
        assert(!under && !record->findPlaylistByPath(oldName));
        // The next analysis: the create, ticked, and its members' adds.
        bool createOffered = false;
        int adds = 0;
        for (const auto &row : rowsOf(controller)) {
            const bool ofTheId =
                row.header.key == key || row.header.key.rfind("member:" + std::to_string(id) + ":", 0) == 0;
            if (!ofTheId) {
                continue;
            }
            std::cout << "  then lists: " << row.kind.toStdString() << " " << row.header.key << ": "
                      << row.header.reasonText << "\n";
            assert(row.section != Section::Conflicts && "no conflict");
            assert(row.header.reasonText.find("took this track out") == std::string::npos);
            assert(row.header.key != oldKey);
            if (row.kind == QStringLiteral("createPlaylist")) {
                createOffered = row.included;
            } else if (row.kind == QStringLiteral("addMember") && row.included) {
                ++adds;
            }
        }
        assert(createOffered && "the create offered again, ticked");
        const int wantAdds = static_cast<int>(rekordboxFiles.size())
            - (how == ReusedSave::CancelAfterDeleteMemberUnticked ? 1 : 0);
        if (adds != wantAdds) {
            std::cerr << "FAIL: " << adds << " member adds offered, not " << wantAdds << "\n";
        }
        assert(adds == wantAdds);
        if (how == ReusedSave::CancelAfterDeleteMemberUnticked) {
            std::cout << "case 12j (#99: a cancel after the delete, a member unticked: the create offered again, "
                         "that member's decline kept for this playlist) OK\n";
            return;
        }
        seabass::testing::stageLeavingOut(controller);
        assert(controller.errorMessage().isEmpty());
    }
    const QVariantMap summary =
        saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    assert(summary.value("error").toString().isEmpty());
    assert(summary.value("warning").toString().isEmpty());

    const auto oldLeft = testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = '" + oldName + "';");
    const auto newMade = testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = '" + newName + "';");
    assert(oldLeft == (tickDelete ? 0 : 1));
    assert(newMade == (tickCreate ? 1 : 0));
    if (!tickDelete) {
        assert(testing::rootPlaylistTracks(stick.db, oldName).size() == q.size() && "Engine's old playlist untouched");
    }
    if (tickCreate) {
        const auto holds = testing::rootPlaylistTracks(stick.db, newName);
        for (const auto &member : q) {
            assert(std::find(holds.begin(), holds.end(), engineIdByKey.at(member)) == holds.end()
                   && "none of the old playlist's tracks under the new name");
        }
        if (tickMembers) {
            // Every track of rekordbox's list, in its order.
            std::vector<std::string> files;
            for (const std::int64_t track : holds) {
                const auto path =
                    testing::sqlRows(stick.db, "SELECT path FROM Track WHERE id = " + std::to_string(track) + ";");
                assert(path.size() == 1);
                files.push_back(pathToUtf8(pathFromUtf8(path[0][0]).filename()));
            }
            std::cout << "  \"" << newName << "\" holds " << files.size() << " of rekordbox's " << rekordboxFiles.size()
                      << " tracks\n";
            assert(files == rekordboxFiles);
        } else {
            assert(holds.empty());
        }
    }

    // The record: rekordbox's playlist under the id or nothing, never the
    // old one or its tracks, and only keys of the file's grammar.
    {
        const auto record = testing::readBaseline(stick);
        assert(record);
        const auto *under = record->findPlaylist(id);
        assert(!under == !tickCreate);
        if (under) {
            assert(under->path == newName);
            for (const auto &member : q) {
                if (std::find(under->members.begin(), under->members.end(), member) != under->members.end()) {
                    std::cerr << "FAIL: the record holds " << member << " under \"" << newName << "\"\n";
                    assert(false);
                }
            }
        }
        assert(!record->findPlaylistByPath(oldName));
        for (const auto &[declinedKey, state] : record->declined) {
            if (!ofTheRecordsGrammar(declinedKey)) {
                std::cerr << "FAIL: the record holds the key \"" << declinedKey << "\"\n";
                assert(false);
            }
            const std::string item = d::leftOpenItem(declinedKey).value_or(declinedKey);
            if (all && (item == key || item == "order:" + std::to_string(id)
                        || item.rfind("member:" + std::to_string(id) + ":", 0) == 0)) {
                std::cerr << "FAIL: everything saved, and the record still declines " << declinedKey << "\n";
                assert(false);
            }
        }
    }

    // The page analysed the stick again after the save.
    assert(underTheId() == 0 && "the record is right: nothing under the id again");
    {
        bool listedAsEngines = false;
        for (const auto &row : rowsOf(controller)) {
            assert(row.section != Section::Conflicts || row.title.toStdString().find(oldName) == std::string::npos);
            if (row.section == Section::EngineOnlyPlaylists && row.title.toStdString() == oldName) {
                listedAsEngines = true;
            }
        }
        assert(listedAsEngines == !tickDelete && "left on Engine, the old playlist is Engine's own");
    }

    if (tickCreate) {
        // rekordbox puts the first of Q into "Playlist 006".
        const auto *q0 = baseline->findTrack(q[0]);
        assert(q0 && q0->pdbId != 0);
        {
            seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
            assert(pdb.appendPlaylistEntries(id, {q0->pdbId}) == 1);
            assert(pdb.commit());
        }
        analyze(controller, stick);
        assert(controller.errorMessage().isEmpty());
        int add = -1;
        const auto &rows = rowsOf(controller);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const Row &row = rows[i];
            if (row.header.key != "member:" + std::to_string(id) + ":" + q[0]) {
                continue;
            }
            std::cout << "  after rekordbox's add: " << row.kind.toStdString() << ": " << row.header.reasonText << "\n";
            assert(row.header.reasonText.find("took this track out") == std::string::npos
                   && "nothing says Engine took it out");
            const auto *m = row.edit ? std::get_if<d::MembershipEdit>(&*row.edit) : nullptr;
            if (m && m->kind == d::MembershipEdit::Kind::Add && m->playlistPath == newName) {
                add = static_cast<int>(i);
            }
        }
        assert(add >= 0 && included(controller, add) && "the add is offered, ticked");
    }
    std::cout << "case 12" << letter << " (#99: a reused rekordbox playlist id, delete " << (tickDelete ? "ticked" : "unticked")
              << ", create " << (tickCreate ? "ticked" : "unticked") << ", members "
              << (tickMembers ? "ticked" : "unticked") << ") OK\n";
}

// A staged change that cancels the save once it has landed, the way the
// DJ's Cancel arrives while it is written. Everything else is the staged
// change's own.
class CancelsOnceLanded final : public PendingChange
{
public:
    CancelsOnceLanded(std::shared_ptr<PendingChange> staged, seabass::application::CancellationToken &token)
        : m_staged(std::move(staged)), m_token(token)
    {
    }
    QString id() const override { return m_staged->id(); }
    QString description() const override { return m_staged->description(); }
    QString subject() const override { return m_staged->subject(); }
    QString unit() const override { return m_staged->unit(); }
    int unitsWritten() const override { return m_staged->unitsWritten(); }
    int unitsSkipped() const override { return m_staged->unitsSkipped(); }
    QString verb() const override { return m_staged->verb(); }
    QString playlistEdited() const override { return m_staged->playlistEdited(); }
    bool writesRows() const override { return m_staged->writesRows(); }
    QStringList unitKeys() const override { return m_staged->unitKeys(); }
    QStringList formatsTouched() const override { return m_staged->formatsTouched(); }
    QString owner() const override { return m_staged->owner(); }
    std::vector<seabass::gui::BackupTarget> filesToBackup(seabass::gui::SaveContext &ctx) const override
    {
        return m_staged->filesToBackup(ctx);
    }
    std::vector<seabass::gui::RekordboxWrite> rekordboxWrites() const override { return m_staged->rekordboxWrites(); }
    void beforeSave(seabass::gui::SaveContext &ctx) override { m_staged->beforeSave(ctx); }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &ctx) override
    {
        const auto outcome = m_staged->apply(ctx);
        m_token.cancel();
        return outcome;
    }

private:
    std::shared_ptr<PendingChange> m_staged;
    seabass::application::CancellationToken &m_token;
};

// The staged changes saved as the session would, with a cancel arriving
// while changes[cancelAt] is written.
seabass::gui::SaveLoopResult saveCancelledAt(const testing::EngineChangeStick &stick,
                                             std::vector<std::shared_ptr<PendingChange>> changes, std::size_t cancelAt)
{
    seabass::application::CancellationToken token;
    changes[cancelAt] = std::make_shared<CancelsOnceLanded>(changes[cancelAt], token);
    seabass::gui::SaveContext ctx(token, seabass::application::NullProgressReporter::instance(), {},
                                  stick.pioneerPath(), stick.enginePath());
    return seabass::gui::runSaveLoop(changes, ctx);
}

// 11. A cancel never splits what one staged change of this page shares
//     with another (PendingChange::unitKeys()): a playlist's create and
//     its members, a track added to Engine and the playlist it goes into,
//     a conflict's chosen cues and the track's other cue write, staged
//     last. Saved with the cancel arriving, on the stick: what a cancel
//     lets land must land, not fail for want of what it depends on.
void testCancelUnits(const fs::path &fixture)
{
    const auto untickAll = [](RekordboxExportSyncController &controller) {
        for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                    "cuesToEngine", "restoresToRekordbox"}) {
            controller.setSectionIncluded(QString::fromLatin1(section), false);
        }
        assert(controller.checkedCount() == 0);
    };
    const auto stagedChanges = [](RekordboxExportSyncController &controller, const testing::EngineChangeStick &stick) {
        seabass::testing::stageLeavingOut(controller);
        if (!controller.errorMessage().isEmpty()) {
            std::cerr << controller.errorMessage().toStdString() << "\n";
        }
        assert(controller.errorMessage().isEmpty());
        return sessionOf(stick)->pendingChanges();
    };
    const auto leafOf = [](const std::string &path) {
        return path.rfind('/') == std::string::npos ? path : path.substr(path.rfind('/') + 1);
    };

    // A playlist's create and its members, and cues of a track that is
    // in none of it. A cancel while the playlist is created lets its
    // members land and not the cues: the playlist is on Engine, whole.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_cancel_units");
        RekordboxExportSyncController controller;
        analyze(controller, stick);
        assert(controller.errorMessage().isEmpty());
        untickAll(controller);
        const int create = firstRow(controller, Section::Playlists, QStringLiteral("createPlaylist"));
        const Row createRow = rowsOf(controller)[static_cast<std::size_t>(create)];
        const std::string playlistPath = std::get<seabass::domain::PlaylistCreate>(*createRow.edit).path;
        std::set<std::string> memberTracks;
        for (int m : rowsDependingOn(controller, createRow.header.key)) {
            controller.setIncluded(m, true);
            memberTracks.insert(
                std::get<seabass::domain::MembershipEdit>(*rowsOf(controller)[static_cast<std::size_t>(m)].edit).pathKey);
        }
        assert(!memberTracks.empty());
        bool cues = false;
        for (std::size_t i = 0; i < rowsOf(controller).size() && !cues; ++i) {
            const Row &row = rowsOf(controller)[i];
            if (row.section == Section::CuesToEngine && row.fromConflictUid < 0
                && !memberTracks.count(std::get<seabass::domain::CueEdit>(*row.edit).pathKey)) {
                controller.setIncluded(static_cast<int>(i), true);
                cues = true;
            }
        }
        assert(cues);
        const auto changes = stagedChanges(controller, stick);
        assert(changes.size() == 4 && "the create, the members, the cues, the record");
        const auto result = saveCancelledAt(stick, changes, 0);
        if (!result.error.isEmpty()) {
            std::cerr << result.error.toStdString() << "\n";
        }
        assert(result.cancelled && result.error.isEmpty());
        assert(result.appliedIds == (QStringList{changes[0]->id(), changes[1]->id()})
               && "the create and its members land, the cues do not");
        assert(testing::rootPlaylistTracks(stick.db, leafOf(playlistPath)).size() == memberTracks.size()
               && "the playlist is on Engine with every member");
        sessionOf(stick)->unstageAll(sessionOf(stick)->pendingIds());
    }

    // A track added to Engine and the membership that holds it. The
    // fixture's Engine has every track, so a member of the playlist the
    // analysis creates is taken out of it first (and its file put on the
    // stick, which the fixture has no audio for) for the analysis to add
    // back. A cancel while it is added lets the membership land.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_cancel_units_add");
        RekordboxExportSyncController controller;
        analyze(controller, stick);
        assert(controller.errorMessage().isEmpty());
        std::string playlistPath;
        {
            const int create = firstRow(controller, Section::Playlists, QStringLiteral("createPlaylist"));
            const Row &createRow = rowsOf(controller)[static_cast<std::size_t>(create)];
            playlistPath = std::get<seabass::domain::PlaylistCreate>(*createRow.edit).path;
            const auto members = rowsDependingOn(controller, createRow.header.key);
            assert(!members.empty());
            const auto &member =
                std::get<seabass::domain::MembershipEdit>(*rowsOf(controller)[static_cast<std::size_t>(members.front())].edit);
            const std::string name = pathToUtf8(pathFromUtf8(member.track.filePath).filename());
            assert(testing::sqlExec(stick.db, "DELETE FROM Track WHERE path LIKE '%/" + name + "';"));
            const fs::path file = pathFromUtf8(member.track.filePath);
            fs::create_directories(file.parent_path());
            // Adding it reads its sample rate, so it is a real MP3: a few
            // seconds of silent MPEG-1 Layer III frames, 128 kbit/s at
            // 44.1 kHz (417 bytes each).
            std::ofstream mp3(file, std::ios::binary);
            for (int frame = 0; frame < 200; ++frame) {
                std::string bytes(417, '\0');
                bytes[0] = '\xFF';
                bytes[1] = '\xFB';
                bytes[2] = '\x90';
                bytes[3] = '\x00';
                mp3 << bytes;
            }
        }
        analyze(controller, stick);
        assert(controller.errorMessage().isEmpty());
        untickAll(controller);
        const int add = firstRow(controller, Section::TracksToAdd);
        assert(add >= 0 && "the analysis adds the track back");
        const std::vector<int> holding = rowsDependingOn(controller, rowsOf(controller)[static_cast<std::size_t>(add)].header.key);
        assert(!holding.empty() && "and a membership holds it");
        controller.setIncluded(add, true);
        for (int m : holding) {
            controller.setIncluded(m, true);
        }
        const auto changes = stagedChanges(controller, stick);
        // The add is the first change that holds the track's key: the
        // memberships after it depend on it, the create before it does not.
        const QString trackKey = QString::fromStdString(rowsOf(controller)[static_cast<std::size_t>(add)].header.key);
        std::size_t addAt = changes.size();
        for (std::size_t i = 0; i < changes.size(); ++i) {
            if (changes[i]->unitKeys().contains(trackKey)) {
                addAt = i;
                break;
            }
        }
        assert(addAt + 1 < changes.size());
        const auto result = saveCancelledAt(stick, changes, addAt);
        if (!result.error.isEmpty()) {
            std::cerr << result.error.toStdString() << "\n";
        }
        assert(result.cancelled && result.error.isEmpty());
        assert(result.appliedIds.size() == static_cast<qsizetype>(changes.size() - 1)
               && "everything but the record lands: the playlist, the add and its membership");
        assert(testing::rootPlaylistTracks(stick.db, leafOf(playlistPath)).size() == holding.size()
               && "the added track is in its playlist");
        sessionOf(stick)->unstageAll(sessionOf(stick)->pendingIds());

        // Taken out of Engine again, with no record, and the stick's note
        // of the deleted tracks damaged: the track is listed unticked, with
        // why. Left out of a Sync that is saved, it is noted: still unticked
        // the next time, for that, and new tracks are taken as new again.
        {
            const std::string name = pathToUtf8(
                pathFromUtf8(std::get<seabass::domain::TrackToAdd>(*rowsOf(controller)[static_cast<std::size_t>(add)].edit)
                                 .rekordbox.filePath)
                    .filename());
            assert(testing::sqlExec(stick.db, "DELETE FROM Track WHERE path LIKE '%/" + name + "';"));
            fs::remove(seabass::infrastructure::paths::stickRekordboxBaseline(pathFromUtf8(testing::stickRootOf(stick))));
            const auto companion = seabass::infrastructure::paths::stickRekordboxBaselineMore(
                pathFromUtf8(testing::stickRootOf(stick)));
            fs::create_directories(companion.parent_path());
            std::ofstream(companion, std::ios::binary) << "damaged";
            const auto addRow = [](RekordboxExportSyncController &page) {
                const int at = firstRow(page, Section::TracksToAdd);
                assert(at >= 0);
                return rowsOf(page)[static_cast<std::size_t>(at)];
            };
            RekordboxExportSyncController again;
            analyze(again, stick);
            assert(!addRow(again).included
                   && addRow(again).header.reason == seabass::domain::EngineUpdateReason::DeletionsUnread);
            untickAll(again);
            assert(!again.hasBaseline());
            again.setKeptOut(firstRow(again, Section::TracksToAdd), true);
            bool cues = false;
            for (std::size_t i = 0; i < rowsOf(again).size() && !cues; ++i) {
                if (rowsOf(again)[i].section == Section::CuesToEngine && rowsOf(again)[i].fromConflictUid < 0) {
                    again.setIncluded(static_cast<int>(i), true);
                    cues = true;
                }
            }
            assert(cues);
            const auto changes = stagedChanges(again, stick);
            const auto saved =
                testing::saveChanges(changes, stick.pioneerPath(), stick.enginePath());
            if (!saved.error.isEmpty()) {
                std::cerr << saved.error.toStdString() << "\n";
            }
            assert(saved.error.isEmpty());
            sessionOf(stick)->unstageAll(sessionOf(stick)->pendingIds());
            RekordboxExportSyncController next;
            analyze(next, stick);
            assert(firstRow(next, Section::TracksToAdd) < 0 && next.keptOutCount() > 0);
            const auto lostLines = [&] {
                return seabass::infrastructure::local::readRekordboxBaselineMore(pathFromUtf8(testing::stickRootOf(stick)))
                    .countedLines(seabass::infrastructure::local::DeletionsLostKind)
                    .size();
            };
            assert(lostLines() == 0);

            // The cues are left out too (the fixture has no audio to write
            // them by), so nothing but the track is left to say.
            untickAll(next);
            const auto rest = testing::saveChanges(stagedChanges(next, stick), stick.pioneerPath(), stick.enginePath());
            assert(rest.error.isEmpty());
            sessionOf(stick)->unstageAll(sessionOf(stick)->pendingIds());

            // Offered again: the note still says it was deleted.
            RekordboxExportSyncController shown;
            analyze(shown, stick);
            shown.showKeptOut();
            waitUntilIdle(shown);
            assert(addRow(shown).keptOut && !shown.canStage());
            shown.setKeptOut(firstRow(shown, Section::TracksToAdd), false);
            const auto offered = testing::saveChanges(stagedChanges(shown, stick), stick.pioneerPath(), stick.enginePath());
            assert(offered.error.isEmpty());
            sessionOf(stick)->unstageAll(sessionOf(stick)->pendingIds());

            // Lost again, with a record on the stick. Undecided, there is
            // nothing to save. Left out, that can be saved, writes the record
            // alone, and settles it. Undo takes it back.
            const auto before = seabass::infrastructure::local::deletedTracks(pathFromUtf8(testing::stickRootOf(stick)));
            assert(before.size() == 1);
            std::ofstream(companion, std::ios::binary | std::ios::trunc) << "damaged";
            RekordboxExportSyncController alone;
            analyze(alone, stick);
            assert(!addRow(alone).included
                   && addRow(alone).header.reason == seabass::domain::EngineUpdateReason::DeletionsUnread);
            assert(std::none_of(rowsOf(alone).begin(), rowsOf(alone).end(), [](const Row &row) { return row.included; }));
            assert(!alone.canStage() && "nothing decided");
            alone.setKeptOut(firstRow(alone, Section::TracksToAdd), true);
            assert(alone.canStage() && "leaving it out is worth a save");
            const auto recordAlone = stagedChanges(alone, stick);
            assert(recordAlone.size() == 1 && "the record, and nothing else");
            const auto savedAlone = testing::saveChanges(recordAlone, stick.pioneerPath(), stick.enginePath());
            assert(savedAlone.error.isEmpty() && savedAlone.warning.isEmpty());
            sessionOf(stick)->unstageAll(sessionOf(stick)->pendingIds());
            const auto noted = seabass::infrastructure::local::deletedTracks(pathFromUtf8(testing::stickRootOf(stick)));
            assert(lostLines() == 0 && noted.size() == 1 && noted[0].stickRelativePath == before[0].stickRelativePath);
            RekordboxExportSyncController settled;
            analyze(settled, stick);
            assert(firstRow(settled, Section::TracksToAdd) < 0 && !settled.canStage() && "said once, not asked again");
            const auto undone = testing::undoSave(savedAlone, stick.pioneerPath(), stick.enginePath());
            assert(undone.error.isEmpty());
            std::ifstream companionNow(companion, std::ios::binary);
            assert(std::string(std::istreambuf_iterator<char>(companionNow), {}) == "damaged" && "Undo takes it back");
        }
    }

    // A conflict's chosen cues and the track's other cue write, and a
    // membership of a playlist inside a renamed folder. The fixture has
    // neither (no record for two sides to have moved from, no folder to
    // rename), so the rows are built here and asked of the rule the
    // staging uses.
    {
        const auto cueRow = [](const std::string &key, const std::string &pathKey) {
            Row row;
            row.section = Section::CuesToEngine;
            row.header.key = key;
            seabass::domain::CueEdit cues;
            cues.pathKey = pathKey;
            row.edit = cues;
            return row;
        };
        Row answer = cueRow("cue|contents/night.mp3|2", "contents/night.mp3");
        answer.fromConflictUid = 3;
        Row rename;
        rename.section = Section::Playlists;
        rename.header.key = "playlist|10";
        rename.edit = seabass::domain::PlaylistRename{};
        Row member;
        member.section = Section::Membership;
        member.header.key = "member|11|contents/day.mp3";
        member.header.dependsOn = {"playlist|10", "playlist|11"};
        member.edit = seabass::domain::MembershipEdit{};
        const std::vector<Row> rows{cueRow("cue|contents/night.mp3|1", "contents/night.mp3"),
                                    cueRow("cue|contents/day.mp3|1", "contents/day.mp3"), answer, rename, member};
        const auto shares = [&rows](std::size_t a, std::size_t b) {
            const QStringList left = RekordboxExportSyncController::unitKeysOf(rows, {a});
            const QStringList right = RekordboxExportSyncController::unitKeysOf(rows, {b});
            return std::any_of(left.begin(), left.end(), [&right](const QString &key) { return right.contains(key); });
        };
        assert(shares(0, 2) && "the chosen cues are the track's unit, staged apart from its other cue write");
        assert(!shares(0, 1) && "another track's cues are not");
        assert(shares(3, 4) && "a membership lands with the rename of the folder above its playlist");
    }
    std::cout << "case 11 (a cancel lands a create with its members and an add with its playlist, and links a "
                 "conflict's answer to its track and a member to its folder's rename) OK\n";
}

// 15. #128, on the page's model alone: a folder "F" under an open
//     conflict P (rekordbox's side creates it, Engine's renames "Old" to
//     it), a conflict C about "F/G" inside it, and two new playlists "F/H"
//     and "F/I" that wait on P.
//     a: C answered while P is open: its row says it waits for P, not
//        answered with nothing written; P answered, C's answer is ticked.
//     b: P answered, F/H unticked by the DJ; P switched to Engine's side,
//        then taken back and answered again: F/H stays out, F/I ticked.
void testWaitingAnswers()
{
    namespace d = seabass::domain;
    const auto header = [](const std::string &key, std::vector<std::string> dependsOn, bool conflict) {
        d::EngineUpdateItemHeader h;
        h.key = key;
        h.checkedByDefault = !conflict;
        h.conflict = conflict;
        h.reasonText = "test";
        h.dependsOn = std::move(dependsOn);
        return h;
    };
    const auto create = [&](const std::string &key, std::uint32_t id, const std::string &path,
                            std::vector<std::string> dependsOn) {
        d::PlaylistCreate c;
        c.header = header(key, std::move(dependsOn), false);
        c.pdbId = id;
        c.path = path;
        return c;
    };
    d::EngineUpdateProposal proposal;
    d::EngineUpdateConflict p;
    p.header = header("playlist:1", {}, true);
    p.rekordboxSide = "Create \"F\"";
    p.engineSide = "Rename \"Old\" to \"F\"";
    p.rekordboxChoice.emplace_back(create("playlist:1", 1, "F", {}));
    d::PlaylistRename rename;
    rename.header = header("playlist:1", {}, false);
    rename.pdbId = 1;
    rename.fromPath = "Old";
    rename.toPath = "F";
    p.engineChoice.emplace_back(rename);
    proposal.conflicts.push_back(p);
    d::EngineUpdateConflict c;
    c.header = header("playlist:2", {"playlist:1"}, true);
    c.rekordboxSide = "Create \"F/G\"";
    c.engineSide = "Leave Engine DJ without \"F/G\"";
    c.rekordboxChoice.emplace_back(create("playlist:2", 2, "F/G", {"playlist:1"}));
    proposal.conflicts.push_back(c);
    proposal.playlistsToCreate.push_back(create("playlist:3", 3, "F/H", {"playlist:1"}));
    proposal.playlistsToCreate.push_back(create("playlist:4", 4, "F/I", {"playlist:1"}));

    RekordboxExportSyncListModel model;
    model.setProposal(proposal, "/stick");
    const auto at = [&](const std::string &key, bool conflictRow) {
        for (std::size_t i = 0; i < model.rows().size(); ++i) {
            const Row &row = model.rows()[i];
            if (row.header.key == key && (row.section == Section::Conflicts) == conflictRow) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const auto ticked = [&](const std::string &key) {
        const int i = at(key, false);
        return i >= 0 && model.rows()[static_cast<std::size_t>(i)].included;
    };
    const auto direction = [&](const std::string &key) {
        return model.index(at(key, true)).data(RekordboxExportSyncListModel::DirectionRole).toString().toStdString();
    };
    assert(!ticked("playlist:3") && !ticked("playlist:4") && "held back while P is open");

    // a: C answered first.
    assert(model.resolveConflict(at("playlist:2", true), true));
    assert(!ticked("playlist:2") && "C's create waits for P");
    const QStringList details = model.index(at("playlist:2", true)).data(RekordboxExportSyncListModel::DetailsRole).toStringList();
    std::cout << "  C answered while P is open: [" << direction("playlist:2") << "] "
              << (details.isEmpty() ? std::string() : details.front().toStdString()) << "\n";
    if (direction("playlist:2") != "waits") {
        std::cerr << "FAIL (a): C reads \"" << direction("playlist:2") << "\" while nothing of its answer is written\n";
    }
    assert(direction("playlist:2") == "waits");
    assert(!details.isEmpty() && details.front().startsWith(QStringLiteral("Waits for an answer to ")));
    assert(model.resolveConflict(at("playlist:1", true), true));
    assert(ticked("playlist:1") && ticked("playlist:2") && "P answered: C's answer goes with it");
    assert(direction("playlist:2") == "to Engine");
    assert(ticked("playlist:3") && ticked("playlist:4"));

    // b: F/H unticked by the DJ, then P switched, taken back, answered.
    assert(model.setIncluded(at("playlist:3", false), false));
    assert(!ticked("playlist:3") && ticked("playlist:4"));
    assert(model.resolveConflict(at("playlist:1", true), false));
    if (ticked("playlist:3")) {
        std::cerr << "FAIL (b): switching P's answer ticks F/H again, which the DJ unticked\n";
    }
    assert(!ticked("playlist:3") && ticked("playlist:4"));
    model.setIncluded(at("playlist:1", true), false);  // taken back
    assert(!ticked("playlist:3") && !ticked("playlist:4"));
    assert(model.resolveConflict(at("playlist:1", true), true));
    assert(!ticked("playlist:3") && ticked("playlist:4") && "F/H stays out");
    std::cout << "case 15 (#128: an answer waiting on an open conflict says so; switching an answer keeps what the "
                 "DJ unticked out) OK\n";
}

// #369: a My Tag is one row, in the list and in the counts; two that swap
// names need each other and their category's row, and go and come back with it.
void testMyTagRows()
{
    namespace d = seabass::domain;
    d::EngineUpdateProposal proposal;
    d::TagEdit category;
    category.category = true;
    category.tag = {"Style", {}};
    category.renamedFrom = d::MyTagName{"Genre", {}};
    category.header.key = "tags:Genre";
    category.header.checkedByDefault = true;
    proposal.tags.push_back(category);
    for (const auto &[name, other] : std::vector<std::pair<std::string, std::string>>{{"House", "Techno"}, {"Techno", "House"}}) {
        d::TagEdit edit;
        edit.tag = {"Style", name};
        edit.renamedFrom = d::MyTagName{"Genre", other};
        edit.header.key = d::tagItemKey(edit.tag);
        edit.header.dependsOn = {"tags:Genre", d::tagItemKey({"Style", other})};
        edit.header.checkedByDefault = true;
        edit.add.resize(name == "House" ? 12 : 0);
        proposal.tags.push_back(edit);
    }
    RekordboxExportSyncListModel model;
    model.setProposal(proposal, "/stick");
    assert(model.rows().size() == 3 && model.checkedCount() == 3);
    assert(model.rows()[1].title == QLatin1String("My Tags/Style/House"));
    assert(model.rows()[1].detail.endsWith(QLatin1String("12 tracks added")));
    assert(model.summaryCounts().value(QStringLiteral("myTags")).toInt() == 3);
    model.setIncluded(1, false);
    assert(!model.rows()[2].included && "neither of a swap without the other");
    model.setIncluded(1, true);
    assert(model.checkedCount() == 3);
    model.setIncluded(0, false);
    assert(model.checkedCount() == 0);
    model.setIncluded(0, true);
    assert(model.checkedCount() == 3 && "they come back with what they waited for");

    // Left out (#570): not ticked, and not brought back by what it needs.
    assert(model.setKeptOut(1, true));
    assert(model.rows()[1].keptOut && !model.rows()[1].included && !model.rows()[2].included);
    model.setIncluded(0, false);
    model.setIncluded(0, true);
    assert(!model.rows()[1].included && !model.rows()[2].included && model.checkedCount() == 1);
    assert(model.setKeptOut(1, false) && !model.rows()[1].keptOut);
}

// Tracks offered unticked, two of them in a new playlist in a new folder and
// one also in a playlist Engine has: ticked by hand, a track brings its
// places and the playlist, and unticked it takes them away again. What the
// person unticked themselves stays out.
void testPlacesFollowTheirTrack()
{
    namespace d = seabass::domain;
    d::EngineUpdateProposal proposal;
    const auto header = [](const std::string &key, std::vector<std::string> needs, bool withTrack) {
        d::EngineUpdateItemHeader h;
        h.key = key;
        h.dependsOn = std::move(needs);
        h.untickedWithTrack = withTrack;
        return h;
    };
    for (const auto &[key, needs, folder] : std::vector<std::tuple<std::string, std::vector<std::string>, bool>>{
             {"playlist:3", {}, true}, {"playlist:7", {"playlist:3"}, false}}) {
        d::PlaylistCreate create;
        create.header = header(key, needs, true);
        create.path = folder ? "Folder" : "Folder/List";
        create.folder = folder;
        proposal.playlistsToCreate.push_back(create);
    }
    for (const std::string name : {"a", "b"}) {
        d::TrackToAdd add;
        add.header = header("track:" + name, {}, false);
        add.pathKey = name;
        proposal.tracksToAdd.push_back(add);
        for (const std::string list : {"7", "8"}) {
            if (list == "8" && name == "b") {
                continue;
            }
            d::MembershipEdit place;
            place.header = header("member:" + list + ":" + name, {"track:" + name}, true);
            if (list == "7") {
                place.header.dependsOn.push_back("playlist:7");
            }
            place.pathKey = name;
            proposal.membership.push_back(place);
        }
    }
    RekordboxExportSyncListModel model;
    const auto fresh = [&] { model.setProposal(proposal, "/stick"); };
    const auto tick = [&](const std::string &key, bool on) {
        for (std::size_t i = 0; i < model.rows().size(); ++i) {
            if (model.rows()[i].header.key == key) {
                model.setIncluded(static_cast<int>(i), on);
                return;
            }
        }
        assert(false && "no such row");
    };
    const auto ticked = [&] {
        std::set<std::string> keys;
        for (const Row &row : model.rows()) {
            // Not an answered question's own row, which counts as included.
            if (row.included && RekordboxExportSyncListModel::writable(row.section)) {
                keys.insert(row.header.key);
            }
        }
        return keys;
    };
    using Keys = std::set<std::string>;
    const Keys withA{"track:a", "member:7:a", "member:8:a", "playlist:3", "playlist:7"};
    fresh();
    assert(ticked().empty());
    tick("track:a", true);
    assert(ticked() == withA);
    Keys both = withA;
    both.insert({"track:b", "member:7:b"});
    tick("track:b", true);
    assert(ticked() == both);
    tick("track:b", false);
    assert(ticked() == withA && "the playlist still has the other track");
    tick("track:a", false);
    assert(ticked().empty() && "no empty playlist or folder stays behind");
    for (const Row &row : model.rows()) {
        assert(!row.header.untickedWithTrack || (!row.touched && "not a no of the person"));
    }
    tick("track:a", true);
    assert(ticked() == withA && "and they come back with it");

    // A place unticked by hand stays out, and so do all of a playlist.
    tick("member:8:a", false);
    tick("track:a", false);
    tick("track:a", true);
    assert(ticked() == (Keys{"track:a", "member:7:a", "playlist:3", "playlist:7"}));
    fresh();
    tick("playlist:7", true);
    tick("playlist:7", false);
    tick("track:b", true);
    assert(ticked().count("track:b") && !ticked().count("playlist:7") && !ticked().count("member:7:b"));

    // A playlist ticked by hand is wanted, empty too.
    fresh();
    tick("playlist:7", true);
    tick("track:b", true);
    tick("track:b", false);
    assert(ticked() == (Keys{"playlist:3", "playlist:7"}));

    // A folder ticked by hand brings no playlist that would be empty.
    fresh();
    tick("playlist:3", true);
    assert(ticked() == Keys{"playlist:3"});

    // One place ticked by hand brings the track and not its other places.
    fresh();
    tick("member:8:a", true);
    assert(ticked() == (Keys{"track:a", "member:8:a"}));

    // What a tick brought along goes with the last row that needs it,
    // whichever tick that was: no empty playlist or folder, no track nobody
    // chose.
    tick("member:8:a", false);
    assert(ticked().empty());
    for (const Row &row : model.rows()) {
        assert(row.touched == (row.header.key == "member:8:a") && "only the place was decided by hand");
    }
    fresh();
    tick("track:a", true);
    tick("member:7:a", false);
    assert(ticked() == (Keys{"track:a", "member:8:a"}) && "the only place in the playlist unticked by hand");
    fresh();
    tick("member:7:a", true);
    assert(ticked() == (Keys{"track:a", "member:7:a", "playlist:3", "playlist:7"}));
    tick("track:a", false);
    assert(ticked().empty() && "a place ticked by hand, then its track unticked");
    fresh();
    tick("track:a", true);
    tick("playlist:7", false);
    assert(ticked() == (Keys{"track:a", "member:8:a"}) && "the folder of a playlist unticked by hand");

    // Left out: unticked with its places, and no "all" takes it. A tick of
    // its own does, and what was chosen can be chosen again.
    {
        const auto rowOf = [&model](const std::string &key) {
            for (std::size_t i = 0; i < model.rows().size(); ++i) {
                if (model.rows()[i].header.key == key) {
                    return static_cast<int>(i);
                }
            }
            return -1;
        };
        fresh();
        tick("track:a", true);
        assert(model.setKeptOut(rowOf("track:a"), true) && !model.setKeptOut(rowOf("track:a"), true));
        assert(ticked().empty());
        model.setSectionIncluded(Section::TracksToAdd, true);
        assert(ticked() == (Keys{"track:b", "member:7:b", "playlist:3", "playlist:7"}));
        const auto chosen = model.choices();
        assert(chosen.keptOut.size() == 1 && chosen.keptOut.count("track:a"));
        fresh();
        model.choose(chosen);
        assert(ticked() == (Keys{"track:b", "member:7:b", "playlist:3", "playlist:7"}));
        assert(model.rows()[static_cast<std::size_t>(rowOf("track:a"))].keptOut);
        tick("track:a", true);
        assert(ticked() == both && !model.rows()[static_cast<std::size_t>(rowOf("track:a"))].keptOut);
    }

    // All new tracks at once.
    fresh();
    model.setSectionIncluded(Section::TracksToAdd, true);
    assert(ticked() == both);
    model.setSectionIncluded(Section::TracksToAdd, false);
    assert(ticked().empty());

    // Not one the DJ is known to have deleted, nor what would bring it, nor
    // a playlist with nothing else in it. By hand, still.
    const auto deleted = [&proposal](std::size_t track) {
        const std::string name = proposal.tracksToAdd[track].pathKey;
        proposal.tracksToAdd[track].header.reason = d::EngineUpdateReason::DeletedBefore;
        proposal.tracksToAdd[track].header.forDeletedTrack = true;
        for (auto &place : proposal.membership) {
            place.header.forDeletedTrack = place.header.forDeletedTrack || place.pathKey == name;
        }
    };
    const auto leftOut = [&model](const char *section) {
        return model.sectionLeftOutCounts().value(QString::fromLatin1(section)).toInt();
    };
    deleted(0);
    fresh();
    assert(leftOut("tracksToAdd") == 1 && leftOut("membership") == 2 && leftOut("playlists") == 0);
    model.setSectionIncluded(Section::TracksToAdd, true);
    assert(ticked() == (Keys{"track:b", "member:7:b", "playlist:3", "playlist:7"}));
    fresh();
    model.setSectionIncluded(Section::Membership, true);
    assert(ticked() == (Keys{"track:b", "member:7:b", "playlist:3", "playlist:7"}));
    tick("track:a", true);
    assert(ticked() == both && leftOut("tracksToAdd") == 0 && leftOut("membership") == 0);
    // Nor does one answer for all bring it: a question whose answer needs it
    // stays open for its own. An answer that writes nothing brings nothing.
    {
        const auto before = proposal;
        for (const std::string name : {"a", "b"}) {
            d::EngineUpdateConflict conflict;
            conflict.header = header("playlist:asked-" + name, {"track:" + name}, false);
            conflict.header.conflict = true;
            conflict.rekordboxSide = "Add";
            conflict.engineSide = "Leave";
            d::MembershipEdit place;
            place.header = header(conflict.header.key, {"track:" + name}, false);
            place.pathKey = name;
            conflict.rekordboxChoice.emplace_back(place);
            proposal.conflicts.push_back(conflict);
        }
        const auto answeredAlike = [&model] {
            std::map<std::string, bool> answered;
            for (const Row &row : model.rows()) {
                if (row.section == Section::Conflicts) {
                    answered[row.header.key] = !row.resolvedSide.isEmpty();
                }
            }
            return answered;
        };
        fresh();
        model.resolveAllConflicts(true);
        assert((answeredAlike() == std::map<std::string, bool>{{"playlist:asked-a", false}, {"playlist:asked-b", true}}));
        assert(ticked().count("track:b") && !ticked().count("track:a"));
        for (std::size_t i = 0; i < model.rows().size(); ++i) {
            if (model.rows()[i].section == Section::Conflicts && model.rows()[i].header.key == "playlist:asked-a") {
                assert(model.resolveConflict(static_cast<int>(i), true));
                break;
            }
        }
        assert(ticked().count("track:a") && "its own answer brings it");
        fresh();
        model.resolveAllConflicts(false);
        assert((answeredAlike() == std::map<std::string, bool>{{"playlist:asked-a", true}, {"playlist:asked-b", true}}));
        // "Keep Engine's for the rest" makes and renames no playlist: such a
        // question stays open. The button counts what it answers (#570).
        {
            d::EngineUpdateConflict guess;
            guess.header = header("playlist:guess", {}, false);
            guess.header.conflict = true;
            guess.rekordboxSide = "Rename";
            guess.engineSide = "Keep and create";
            d::PlaylistRename rename;
            rename.header = guess.header;
            rename.fromPath = "Old";
            rename.toPath = "New";
            guess.rekordboxChoice.emplace_back(rename);
            d::PlaylistCreate create;
            create.header = guess.header;
            create.path = "New";
            guess.engineChoice.emplace_back(create);
            proposal.conflicts.push_back(guess);
            d::EngineUpdateConflict needsDeleted;
            needsDeleted.header = header("rating:needs-a", {"track:a"}, false);
            needsDeleted.header.conflict = true;
            needsDeleted.rekordboxSide = "Set";
            needsDeleted.engineSide = "Put back";
            d::MetadataEdit back;
            back.header = needsDeleted.header;
            back.pathKey = "a";
            needsDeleted.engineChoice.emplace_back(back);
            proposal.conflicts.push_back(needsDeleted);
        }
        fresh();
        assert(model.unresolvedConflictCount() == 4 && model.openAnswerCount() == 2);
        model.resolveAllConflicts(false, true);
        assert((answeredAlike()
                == std::map<std::string, bool>{{"playlist:asked-a", true},
                                               {"playlist:asked-b", true},
                                               {"playlist:guess", false},
                                               {"rating:needs-a", false}}));
        assert(model.openAnswerCount() == 0 && ticked().empty());
        proposal = before;
    }
    deleted(1);
    for (auto &create : proposal.playlistsToCreate) {
        create.header.forDeletedTrack = true;
    }
    fresh();
    assert(leftOut("tracksToAdd") == 2 && leftOut("membership") == 3 && leftOut("playlists") == 2);
    for (const Section section : {Section::Playlists, Section::TracksToAdd, Section::Membership}) {
        model.setSectionIncluded(section, true);
        assert(ticked().empty());
    }
    tick("track:b", true);
    assert(leftOut("playlists") == 0);
    assert(ticked() == (Keys{"track:b", "member:7:b", "playlist:3", "playlist:7"}));

    // A place that waits for its track and for an answer comes with the last
    // of the two, whichever that is (#503).
    {
        const auto before = proposal;
        d::EngineUpdateConflict conflict;
        conflict.header = header("playlist:9", {}, false);
        conflict.header.conflict = true;
        conflict.rekordboxSide = "Create";
        conflict.engineSide = "Leave";
        d::PlaylistCreate create;
        create.header = header("playlist:9", {}, false);
        create.path = "Asked";
        conflict.rekordboxChoice.emplace_back(create);
        proposal.conflicts.push_back(conflict);
        d::MembershipEdit place;
        place.header = header("member:9:a", {"track:a", "playlist:9"}, true);
        place.pathKey = "a";
        proposal.membership.push_back(place);
        // The conflicts are the page's first rows.
        for (const bool answerFirst : {true, false}) {
            fresh();
            if (answerFirst) {
                assert(model.resolveConflict(0, true));
                assert(ticked() == (Keys{"playlist:9"}) && "the track is still not wanted");
                tick("track:a", true);
            } else {
                tick("track:a", true);
                assert(!ticked().count("member:9:a") && "not while its playlist is a question");
                assert(model.resolveConflict(0, true));
            }
            assert(ticked().count("member:9:a") && ticked().count("playlist:9"));
            assert(model.setIncluded(0, false) && !ticked().count("member:9:a") && ticked().count("track:a"));
            assert(model.resolveConflict(0, false) && !ticked().count("member:9:a"));
            assert(model.resolveConflict(0, true) && ticked().count("member:9:a"));
        }
        proposal = before;
    }

    // The same for what was offered ticked (#503): off and on again, by hand
    // or by the section's checkbox, brings back what went with it, and what
    // the person unticked stays out.
    for (auto &edit : proposal.tracksToAdd) {
        edit.header = header(edit.header.key, {}, false);
        edit.header.checkedByDefault = true;
    }
    for (auto &edit : proposal.playlistsToCreate) {
        edit.header = header(edit.header.key, edit.header.dependsOn, false);
        edit.header.checkedByDefault = true;
    }
    for (auto &edit : proposal.membership) {
        edit.header = header(edit.header.key, edit.header.dependsOn, false);
        edit.header.checkedByDefault = true;
    }
    fresh();
    assert(ticked() == both);
    for (const char *key : {"track:a", "playlist:7", "playlist:3"}) {
        tick(key, false);
        assert(ticked() != both);
        tick(key, true);
        assert(ticked() == both && "a folder brings its playlist, and that its places");
    }
    for (const Section section : {Section::TracksToAdd, Section::Playlists}) {
        model.setSectionIncluded(section, false);
        model.setSectionIncluded(section, true);
        assert(ticked() == both);
    }
    // A section cleared is a no to all of it, also to what had gone out with
    // the section cleared before.
    for (const auto &order : {std::vector{Section::Playlists, Section::Membership}, {Section::Membership, Section::Playlists}}) {
        for (const Section section : order) {
            model.setSectionIncluded(section, false);
        }
        tick("playlist:7", true);
        assert(!ticked().count("member:7:a") && ticked().count("playlist:7"));
        model.setSectionIncluded(Section::Membership, true);
        model.setSectionIncluded(Section::Playlists, true);
        assert(ticked() == both);
    }
    tick("member:7:a", false);
    for (const char *key : {"track:a", "playlist:7"}) {
        tick(key, false);
        tick(key, true);
        assert(!ticked().count("member:7:a") && ticked().size() == both.size() - 1);
    }

    // Thousands of them in one playlist: the rows looked at follow the
    // page's rows, not their square.
    constexpr int Many = 5000;
    proposal = {};
    d::PlaylistCreate create;
    create.header = header("playlist:7", {}, true);
    create.path = "List";
    proposal.playlistsToCreate.push_back(create);
    for (int i = 0; i < Many; ++i) {
        const std::string name = std::to_string(i);
        d::TrackToAdd add;
        add.header = header("track:" + name, {}, false);
        add.pathKey = name;
        proposal.tracksToAdd.push_back(add);
        d::MembershipEdit place;
        place.header = header("member:7:" + name, {"track:" + name, "playlist:7"}, true);
        place.pathKey = name;
        proposal.membership.push_back(place);
    }
    fresh();
    for (const Section section : {Section::TracksToAdd, Section::Membership, Section::Playlists}) {
        for (const bool on : {true, false}) {
            const long long before = model.rowsVisitedForTests();
            model.setSectionIncluded(section, on);
            const long long visits = model.rowsVisitedForTests() - before;
            if (visits > 40LL * Many) {
                std::cerr << "section " << static_cast<int>(section) << (on ? " on: " : " off: ") << visits << " rows\n";
            }
            assert(visits <= 40LL * Many);
            assert(section == Section::Playlists || model.checkedCount() == (on ? 2 * Many + 1 : 0));
        }
    }
}

// 19. #425: a row the last save left alone, changed on the stick since it was
//     chosen, comes back marked and not ticked, and takes what depends on it
//     along. A section's tick and "all" answers leave it out; ticked on its
//     own, it is chosen again. Ticked through a row that needs it, it keeps
//     its mark, so that it is still seen.
void testChangedSinceChosen()
{
    namespace d = seabass::domain;
    const auto header = [](const std::string &key, std::vector<std::string> dependsOn, bool conflict) {
        d::EngineUpdateItemHeader h;
        h.key = key;
        h.checkedByDefault = !conflict;
        h.conflict = conflict;
        h.reasonText = "test";
        h.dependsOn = std::move(dependsOn);
        return h;
    };
    const auto create = [&](const std::string &key, std::uint32_t id, const std::string &path,
                            std::vector<std::string> dependsOn) {
        d::PlaylistCreate c;
        c.header = header(key, std::move(dependsOn), false);
        c.pdbId = id;
        c.path = path;
        return c;
    };
    d::EngineUpdateProposal proposal;
    proposal.playlistsToCreate.push_back(create("playlist:1", 1, "F", {}));
    proposal.playlistsToCreate.push_back(create("playlist:3", 3, "F/H", {"playlist:1"}));
    proposal.playlistsToCreate.push_back(create("playlist:4", 4, "G", {}));
    for (const std::uint32_t id : {5u, 6u}) {
        const std::string key = "playlist:" + std::to_string(id);
        d::EngineUpdateConflict c;
        c.header = header(key, {}, true);
        c.rekordboxSide = "Create";
        c.engineSide = "Leave";
        c.rekordboxChoice.emplace_back(create(key, id, "P" + std::to_string(id), {}));
        proposal.conflicts.push_back(c);
    }

    RekordboxExportSyncListModel model;
    model.setProposal(proposal, "/stick");
    const auto at = [&](const std::string &key, bool conflictRow) {
        for (std::size_t i = 0; i < model.rows().size(); ++i) {
            if (model.rows()[i].header.key == key && (model.rows()[i].section == Section::Conflicts) == conflictRow) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const auto row = [&](const std::string &key, bool conflictRow = false) -> const Row & {
        const int i = at(key, conflictRow);
        assert(i >= 0);
        return model.rows()[static_cast<std::size_t>(i)];
    };
    const auto leftOut = [&] { return model.sectionLeftOutCounts().value(QStringLiteral("playlists")).toInt(); };
    assert(row("playlist:1").included && row("playlist:3").included && row("playlist:4").included && leftOut() == 0);

    model.markChangedSinceChosen({QStringLiteral("playlist:1"), QStringLiteral("playlist:5")});
    for (int read = 0; read < 2; ++read) {
        assert(row("playlist:1").changedSinceChosen && !row("playlist:1").included && "marked, not ticked");
        assert(!row("playlist:3").changedSinceChosen && !row("playlist:3").included && "nor what needs it");
        assert(row("playlist:1").untickedByMark && row("playlist:3").untickedByMark && !row("playlist:1").touched
               && !row("playlist:3").touched && "which is no answer of the DJ's");
        assert(row("playlist:4").included && !row("playlist:4").changedSinceChosen);
        assert(row("playlist:5", true).changedSinceChosen && !row("playlist:6", true).changedSinceChosen);
        assert(model.index(at("playlist:1", false)).data(RekordboxExportSyncListModel::ChangedSinceChosenRole).toBool());
        assert(leftOut() == 2);
        model.setProposal(proposal, "/stick");  // the stick read again
    }

    model.setSectionIncluded(Section::Playlists, false);
    model.setSectionIncluded(Section::Playlists, true);
    assert(row("playlist:4").included && !row("playlist:1").included && !row("playlist:3").included
           && "the section's tick leaves out the marked one and what would bring it");
    model.resolveAllConflicts(true);
    assert(at("playlist:6", false) >= 0 && row("playlist:6").included && at("playlist:5", false) < 0
           && "one answer for all leaves the marked conflict open");

    assert(model.setIncluded(at("playlist:3", false), true));
    assert(row("playlist:3").included && row("playlist:1").included && "a tick brings what the row needs");
    assert(row("playlist:1").changedSinceChosen
           && model.index(at("playlist:1", false)).data(RekordboxExportSyncListModel::ChangedSinceChosenRole).toBool()
           && "brought along by another row's tick, it keeps its mark");
    assert(leftOut() == 0 && "nothing is left to tick");
    assert(model.resolveConflict(at("playlist:5", true), true));
    assert(!row("playlist:5", true).changedSinceChosen && row("playlist:5").included);
    assert(row("playlist:1").included && row("playlist:1").changedSinceChosen && "an answer elsewhere leaves both");
    model.clearStaged();
    assert(row("playlist:1").included && row("playlist:3").included && row("playlist:1").changedSinceChosen
           && "and so does a discard");
    model.setProposal(proposal, "/stick");
    assert(row("playlist:1").changedSinceChosen && !row("playlist:1").included && !row("playlist:3").included
           && "read again, it is still not chosen");

    model.setIncluded(at("playlist:3", false), true);
    model.setIncluded(at("playlist:1", false), true);
    assert(row("playlist:1").included && !row("playlist:1").changedSinceChosen
           && "ticked on its own, it is chosen again");
    model.setProposal(proposal, "/stick");
    assert(row("playlist:1").included && row("playlist:3").included && !row("playlist:5", true).changedSinceChosen);
    std::cout << "case 19 (a row changed since it was chosen is marked, not ticked, and left out by its section) OK\n";
}

// 20. #425: such a row is unticked by the page, not by the DJ: the record of
//     the next save must not hold it as declined, or it would never be
//     offered again. One the DJ leaves out is recorded.
void testMarkedIsNotDeclined(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_marked_not_declined");
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    const int create = firstRow(controller, Section::Playlists, QStringLiteral("createPlaylist"));
    assert(create >= 0 && included(controller, create));
    const std::string createKey = rowsOf(controller)[static_cast<std::size_t>(create)].header.key;
    std::vector<std::string> members;
    for (int m : rowsDependingOn(controller, createKey)) {
        members.push_back(rowsOf(controller)[static_cast<std::size_t>(m)].header.key);
    }
    controller.rows()->markChangedSinceChosen({QString::fromStdString(createKey)});
    assert(!included(controller, firstRow(controller, Section::Playlists, QStringLiteral("createPlaylist"))));
    // The DJ says no to the rest.
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine", "restoresToRekordbox"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    assert(controller.checkedCount() == 0);
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    assert(session->pendingCount() == 1 && "only the record");
    saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });

    const auto baseline = testing::readBaseline(stick);
    assert(baseline);
    std::cout << "  declined: " << baseline->declined.size() << "\n";
    assert(!baseline->declined.empty() && "what the DJ left out is recorded");
    assert(baseline->declined.count(createKey) == 0 && "the marked row is not");
    for (const auto &key : members) {
        assert(baseline->declined.count(key) == 0 && "nor what went with it");
    }
    analyze(controller, stick);
    const int again = firstRow(controller, Section::Playlists, QStringLiteral("createPlaylist"));
    assert(again >= 0 && rowsOf(controller)[static_cast<std::size_t>(again)].header.key == createKey);
    assert(!included(controller, again) && rowsOf(controller)[static_cast<std::size_t>(again)].changedSinceChosen
           && "offered again, still marked");
    std::cout << "case 20 (a marked row is not recorded as declined) OK\n";
}

// 10. See the top of the file.
void testMetadataWords()
{
    namespace d = seabass::domain;
    d::MetadataEdit edit;
    edit.field = d::MetadataEdit::Field::Rating;
    edit.direction = d::MetadataEdit::Direction::ToRekordbox;
    edit.rekordbox.title = "Night Drive";
    edit.engine.title = "Night Drive";
    edit.rating = 3;
    // The planner says which it is (MetadataEdit::restoresSeabassWrite);
    // the reason alone no longer decides the words.
    edit.header.reason = d::EngineUpdateReason::ExportDropped;
    edit.restoresSeabassWrite = true;
    const QString restore = RekordboxExportSyncController::describeMetadataWrite({edit}, false);
    edit.header.reason = d::EngineUpdateReason::OriginUnknown;
    edit.restoresSeabassWrite = false;
    const QString overwrite = RekordboxExportSyncController::describeMetadataWrite({edit}, false);
    d::MetadataEdit comment = edit;
    comment.field = d::MetadataEdit::Field::Comment;
    comment.comment = "warm up";
    const QString both = RekordboxExportSyncController::describeMetadataWrite({edit, comment}, false);
    std::cout << "  restore: " << restore.toStdString() << "\n  overwrite: " << overwrite.toStdString()
              << "\n  both: " << both.toStdString() << "\n";
    assert(restore == QStringLiteral("Put the rating Seabass wrote back on \"Night Drive\" in rekordbox"));
    assert(overwrite == QStringLiteral("Set the rating of \"Night Drive\" in rekordbox to 3 star(s), Engine's")
           && "nothing recorded that Seabass wrote it");
    assert(both == QStringLiteral("Set the rating and comment of \"Night Drive\" in rekordbox to Engine's"));
    edit.direction = d::MetadataEdit::Direction::ToEngine;
    assert(RekordboxExportSyncController::describeMetadataWrite({edit}, true)
           == QStringLiteral("Set the rating of \"Night Drive\" in Engine to 3 star(s)"));
    std::cout << "case 10 (a rating onto rekordbox: Seabass's put back, or Engine's set over it) OK\n";
}

// 8. canStageChanged follows ticks and answers, as the page's button needs
//    (#97). And with a record on the stick, an empty answer to rekordbox
//    playlists sharing one path (RekordboxPathShared) is not something to
//    stage: the planner raises that conflict from the libraries whatever
//    the record says, so a save of it would change nothing. An empty
//    answer the record does settle is testshark_t73_test insync's.
void testEmptyAnswerWithARecord(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_empty_answer");
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty() && !controller.hasBaseline());
    QSignalSpy canStageChanged(&controller, &RekordboxExportSyncController::canStageChanged);
    const int someRow = firstRow(controller, Section::Playlists, QStringLiteral("createPlaylist"));
    assert(someRow >= 0);
    controller.setIncluded(someRow, false);
    assert(canStageChanged.size() > 0 && "unticking a row is told");
    canStageChanged.clear();
    controller.setIncluded(someRow, true);
    assert(canStageChanged.size() > 0 && "ticking a row is told");

    // A first save of nothing ticked: the record, and with it the
    // conflicts the planner can ask again on top of a record.
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine", "restoresToRekordbox"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    seabass::testing::stageLeavingOut(controller);
    LibraryEditSession *session = sessionOf(stick);
    const QVariantMap first =
        saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    assert(first.value("error").toString().isEmpty());
    assert(controller.hasBaseline());
    printCounts(controller);

    // A conflict whose one side writes nothing.
    int row = -1;
    bool rekordboxSide = false;
    const auto &rows = rowsOf(controller);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].section != Section::Conflicts) {
            continue;
        }
        const auto conflicts = RekordboxExportSyncListModel::conflictsOf(rows[i]);
        std::cout << "  conflict " << rows[i].header.key << ":";
        for (const auto *c : conflicts) {
            std::cout << " rekordbox " << (c->rekordboxChoice.empty() ? "empty" : "writes") << ", engine "
                      << (c->engineChoice.empty() ? "empty" : "writes") << ";";
        }
        std::cout << " (" << rows[i].header.reasonText << ")\n";
        const bool engineWritesNothing = std::all_of(conflicts.begin(), conflicts.end(), [](const auto *c) {
            return c->engineChoice.empty() && !c->rekordboxChoice.empty();
        });
        const bool rekordboxWritesNothing = std::all_of(conflicts.begin(), conflicts.end(), [](const auto *c) {
            return c->rekordboxChoice.empty() && !c->engineChoice.empty();
        });
        // One the planner raises whatever the record says.
        if (row < 0 && !conflicts.empty() && (engineWritesNothing || rekordboxWritesNothing)
            && rows[i].header.reason == seabass::domain::EngineUpdateReason::RekordboxPathShared) {
            row = static_cast<int>(i);
            rekordboxSide = rekordboxWritesNothing;
        }
    }
    assert(row >= 0 && "precondition: a conflict one of whose sides writes nothing");
    const std::string conflictKey = rows[static_cast<std::size_t>(row)].header.key;
    std::cout << "  answering " << conflictKey << " with " << (rekordboxSide ? "rekordbox's" : "Engine's")
              << " side, which writes nothing\n";
    assert(controller.checkedCount() == 0);
    assert(!controller.canStage() && "precondition: nothing ticked, nothing answered");

    canStageChanged.clear();
    controller.resolveConflict(row, rekordboxSide);
    assert(canStageChanged.size() > 0 && "an answer is told");
    assert(controller.checkedCount() == 0 && "the answer writes nothing, so it ticks nothing");
    assert(rows[static_cast<std::size_t>(row)].header.reason
           == seabass::domain::EngineUpdateReason::RekordboxPathShared);
    assert(!controller.canStage() && "an empty answer the record cannot settle is nothing to stage");
    canStageChanged.clear();
    controller.clearConflictResolution(row);
    assert(canStageChanged.size() > 0 && "taking the answer back is told");
    assert(!controller.canStage());
    controller.resolveConflict(row, rekordboxSide);
    seabass::testing::stageLeavingOut(controller);
    assert(session->pendingCount() == 0 && "nothing staged for it");
    std::cout << "case 8 (canStageChanged follows ticks and answers; an empty answer to playlists sharing a path "
                 "is nothing to stage) OK\n";
}


// 16. A cue update onto Engine that meets a damaged Engine row was not
//     written: the record must not say it was, or the next analysis takes
//     rekordbox's cues for synced and never offers them again.
void testDamagedEngineRow(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_damaged_row");
    testing::giveRowsASampleRate(stick.engine);  // damaged and nothing else (#433)
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty() && !controller.hasBaseline());
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine", "restoresToRekordbox"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    // The first cue row onto Engine whose Engine row has cues to cut short.
    int cue = -1;
    std::string engineId;
    const auto &rows = rowsOf(controller);
    for (std::size_t i = 0; i < rows.size() && cue < 0; ++i) {
        if (rows[i].section != Section::CuesToEngine || !rows[i].edit) {
            continue;
        }
        const auto &plan = std::get<seabass::domain::CueEdit>(*rows[i].edit).plan;
        const auto &engine = plan.match.trackA.format == "engine" ? plan.match.trackA : plan.match.trackB;
        if (engine.format != "engine" || engine.sourceId.empty()
            || engine.sourceId.find_first_not_of("0123456789") != std::string::npos) {
            continue;
        }
        if (testing::sqlScalar(stick.db, "SELECT count(*) FROM PerformanceData WHERE trackId = " + engine.sourceId
                                             + " AND length(quickCues) > 12;")
            == 1) {
            cue = static_cast<int>(i);
            engineId = engine.sourceId;
        }
    }
    assert(cue >= 0 && "the fixture proposes cues for an Engine row that has some");
    controller.setIncluded(cue, true);
    const Row cueRow = rowsOf(controller)[static_cast<std::size_t>(cue)];
    const auto &edit = std::get<seabass::domain::CueEdit>(*cueRow.edit);
    assert(!cueRow.header.cueItems.empty());
    std::cout << "  cue row " << cueRow.header.key << " onto Engine id " << engineId << ", "
              << cueRow.header.cueItems.size() << " cue item(s)\n";

    // Cut short, the stream no longer ends: damaged as the save loop's
    // DamagedEngineRowError means it. Kept, to make the row whole again.
    const std::string where = " WHERE trackId = " + engineId + ";";
    const auto healthy = testing::sqlRows(stick.db, "SELECT hex(quickCues) FROM PerformanceData" + where);
    assert(healthy.size() == 1 && !healthy[0][0].empty());
    assert(testing::sqlExec(stick.db, "UPDATE PerformanceData SET quickCues = substr(quickCues, 1, 14)" + where));

    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    const QVariantMap summary =
        saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    std::cout << "  summary: " << summary.value("written").toInt() << " of " << summary.value("total").toInt()
              << ", skipped " << summary.value("skipped").toInt() << "; error \""
              << summary.value("error").toString().toStdString() << "\"; notes \""
              << summary.value("notes").toString().toStdString() << "\"\n";
    assert(summary.value("error").toString().isEmpty());
    assert(summary.value("skipped").toInt() == 1 && summary.value("written").toInt() == 0);
    // Said as a damaged row, not as Sync being unsure (left alone) or as
    // the stick changing after the scan.
    assert(summary.value("damagedRow").toInt() == 1 && summary.value("leftAlone").toInt() == 0);
    assert(summary.value("notes").toString().contains(QStringLiteral("the Engine row is damaged")));

    // (a) The record holds none of the row's cue items: nothing of them
    //     reached Engine, and on a first run there is no earlier value.
    const auto baseline = testing::readBaseline(stick);
    assert(baseline && "the record of the save is on the stick");
    std::set<std::string> recordedItems;
    if (const auto *track = baseline->findTrack(edit.pathKey)) {
        for (const auto &c : track->cues) {
            recordedItems.insert(seabass::domain::cueItemKey(edit.pathKey, c.cue));
        }
    }
    int moved = 0;
    for (const auto &item : cueRow.header.cueItems) {
        moved += recordedItems.count(item.key) ? 1 : 0;
    }
    if (moved > 0) {
        std::cerr << "case 16: the record holds " << moved << " of the " << cueRow.header.cueItems.size()
                  << " cue item(s) that were never written onto Engine\n";
    }
    assert(moved == 0 && "an update skipped for a damaged Engine row is not recorded as synced");

    // (b) The row made whole again (the player re-analysed it, or a
    //     repair): the next analysis offers the update again.
    assert(testing::sqlExec(stick.db, "UPDATE PerformanceData SET quickCues = X'" + healthy[0][0] + "'" + where));
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty() && controller.hasBaseline());
    // Offered as it was the first time: a ticked cue row onto Engine, not
    // a row of Engine's own kept or a question.
    int offered = 0;
    for (const auto &row : rowsOf(controller)) {
        for (const auto &item : cueRow.header.cueItems) {
            const bool holds = row.header.key == item.key
                || std::any_of(row.header.cueItems.begin(), row.header.cueItems.end(),
                               [&](const auto &i) { return i.key == item.key; });
            if (holds) {
                std::cout << "  after the row is whole again: " << item.key << " listed in section "
                          << static_cast<int>(row.section) << (row.included ? ", ticked" : ", unticked") << " ("
                          << row.header.reasonText << ")\n";
                offered += row.section == Section::CuesToEngine && row.included ? 1 : 0;
            }
        }
    }
    assert(offered == static_cast<int>(cueRow.header.cueItems.size())
           && "the update that was never written is offered again");
    std::cout << "case 16 (a cue update skipped for a damaged Engine row is not recorded, and is offered again) OK\n";
}
}  // namespace

// 13. #126 on a copy of the fixture's stick: rekordbox spells one path for
//     several playlists (the shared-path conflict), and the record holds
//     one of them, one with tracks, as "Reused Shared Old" with a track
//     none of the group holds, as Engine has it: rekordbox gave that
//     playlist's id to a member of the group. The page lists the old
//     playlist's delete under the plan's own key, ticked, beside the
//     group's conflict; saved alone, Engine and the record lose "Reused
//     Shared Old", and the next analysis offers nothing of it.
void testReusedAtASharedPath(const fs::path &fixture)
{
    namespace d = seabass::domain;
    namespace engine = seabass::infrastructure::engine;
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_reused_shared");
    const std::string oldName = "Reused Shared Old";
    const std::string enginePath = pathToUtf8(stick.engine);
    const char *sections[] = {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                              "cuesToEngine", "restoresToRekordbox"};

    // A record of the stick as it stands: a save with nothing ticked, the
    // shared path left as Engine has it (left open, the record holds none
    // of the group, #570).
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    LibraryEditSession *session = sessionOf(stick);
    for (const char *section : sections) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    for (int i = 0; i < controller.rows()->rowCount(); ++i) {
        const Row &row = rowsOf(controller)[static_cast<std::size_t>(i)];
        if (row.section == Section::Conflicts && row.header.reason == d::EngineUpdateReason::RekordboxPathShared) {
            controller.resolveConflict(i, false);
        }
    }
    assert(controller.checkedCount() == 0);
    seabass::testing::stageLeavingOut(controller);
    saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    auto baseline = testing::readBaseline(stick);
    assert(baseline);

    // A shared path, and a recorded member of its group that holds tracks.
    std::string sharedPath;
    for (const auto &row : rowsOf(controller)) {
        if (row.section == Section::Conflicts && row.header.reason == d::EngineUpdateReason::RekordboxPathShared) {
            for (const auto *c : RekordboxExportSyncListModel::conflictsOf(row)) {
                for (const auto &edit : c->rekordboxChoice) {
                    if (const auto *create = std::get_if<d::PlaylistCreate>(&edit)) {
                        sharedPath = create->path;
                    } else if (const auto *m = std::get_if<d::MembershipEdit>(&edit)) {
                        sharedPath = m->playlistPath;
                    }
                }
            }
        }
        if (!sharedPath.empty()) {
            break;
        }
    }
    assert(!sharedPath.empty() && "the precondition: the fixture has rekordbox playlists sharing a path");
    std::set<std::string> groupMembers;
    d::BaselinePlaylist *reused = nullptr;
    for (auto &playlist : baseline->playlists) {
        if (playlist.path == sharedPath) {
            groupMembers.insert(playlist.members.begin(), playlist.members.end());
            if (!playlist.folder && !playlist.members.empty() && !reused) {
                reused = &playlist;
            }
        }
    }
    assert(reused && "the precondition: a recorded member of the group holds tracks");
    // Track keys both catalogs list, by Engine row.
    seabass::infrastructure::rekordbox::KaitaiRekordboxReader rekordboxReader(pathToUtf8(stick.pioneer));
    const std::vector<d::Track> rekordbox = rekordboxReader.readAll();
    engine::LibdjinteropEngineReader engineReader(enginePath);
    const std::vector<d::Track> engineTracks = seabass::application::ScanLibrary(engineReader).execute();
    std::map<std::string, std::int64_t> engineIdByKey;
    for (const auto &[r, e] : d::matchTracks(rekordbox, engineTracks, d::MatchScope::OneStick)) {
        engineIdByKey[testing::keyOf(stick, *r)] = std::stoll(e->sourceId);
    }
    std::string q;
    for (const auto &entry : engineIdByKey) {
        if (!groupMembers.count(entry.first)) {
            q = entry.first;
            break;
        }
    }
    assert(!q.empty());
    const std::uint32_t id = reused->id;
    reused->path = oldName;
    reused->parentId = 0;
    reused->members = {q};
    for (auto it = baseline->declined.begin(); it != baseline->declined.end();) {
        const auto item = d::parseItemKey(it->first);
        it = item && item->playlistId == id ? baseline->declined.erase(it) : std::next(it);
    }
    testing::plantBaseline(stick, *baseline);
    assert(engine::createEnginePlaylist(enginePath, std::vector<std::string>{oldName}) > 0);
    assert(engine::addToEnginePlaylistById(enginePath, engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{oldName}), engineIdByKey.at(q)));

    analyze(controller, stick);
    const std::string oldKey = d::reusedPlaylistItemKey(id, oldName);
    int del = -1;
    bool sharedConflict = false;
    const auto &rows = rowsOf(controller);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].header.key == oldKey) {
            del = static_cast<int>(i);
        }
        sharedConflict = sharedConflict
            || (rows[i].section == Section::Conflicts
                && rows[i].header.reason == d::EngineUpdateReason::RekordboxPathShared);
        if (rows[i].edit) {
            if (const auto *rename = std::get_if<d::PlaylistRename>(&*rows[i].edit)) {
                assert(rename->fromPath != oldName && "never a rename of the old playlist");
            }
        }
    }
    if (del < 0) {
        std::cerr << "FAIL: \"" << oldName << "\" is not offered for deletion\n";
    }
    assert(del >= 0 && included(controller, del) && "the old playlist's delete, ticked");
    assert(sharedConflict && "the group's conflict as before");
    for (const char *section : sections) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    controller.setIncluded(del, true);
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    const QVariantMap saved =
        saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    assert(saved.value("error").toString().isEmpty());
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = '" + oldName + "';") == 0);
    const auto after = testing::readBaseline(stick);
    assert(after && !after->findPlaylistByPath(oldName));
    for (const auto &[key, state] : after->declined) {
        assert(ofTheRecordsGrammar(key));
    }
    for (const auto &row : rowsOf(controller)) {
        assert(row.header.key != oldKey);
    }
    std::cout << "case 13 (#126: a reused id in a group sharing a path: the old playlist offered and deleted) OK\n";
}

// #579: a playlist renamed in rekordbox, and a track in it that Engine lists
// twice, its row in the playlist the one Seabass did not pair with
// rekordbox's. Both libraries had the entry before the rename, and nothing
// says who put it there: the rename did not bring it.
void testRenamedWithATwiceListedTrack(const fs::path &fixture)
{
    namespace d = seabass::domain;
    namespace engine = seabass::infrastructure::engine;
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_renamed_twice_listed");
    const std::string newName = "Playlist 006";
    const std::string oldName = "Before The Rename";
    const std::string enginePath = pathToUtf8(stick.engine);
    const char *sections[] = {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                              "cuesToEngine", "restoresToRekordbox"};

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    for (const char *section : sections) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    seabass::testing::stageLeavingOut(controller);
    saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    auto baseline = testing::readBaseline(stick);
    assert(baseline);

    const std::vector<d::Track> rekordbox =
        seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll();
    // Engine's row paired with each of rekordbox's tracks, by its key.
    const auto pairedRows = [&]() {
        engine::LibdjinteropEngineReader reader(enginePath);
        const std::vector<d::Track> rows = seabass::application::ScanLibrary(reader).execute();
        std::map<std::string, std::int64_t> ids;
        for (const auto &[r, e] : seabass::application::engineUpdatePairs(rekordbox, rows)) {
            ids[testing::keyOf(stick, *r)] = std::stoll(e->sourceId);
        }
        return ids;
    };
    std::vector<std::pair<int, const d::Track *>> placed;
    for (const auto &track : rekordbox) {
        for (const auto &membership : track.playlists) {
            if (membership.name == newName) {
                placed.emplace_back(membership.position, &track);
            }
        }
    }
    std::sort(placed.begin(), placed.end());
    assert(placed.size() >= 3 && "the fixture's playlist has tracks");
    const d::Track &twice = *placed.back().second;
    const std::string twiceKey = testing::keyOf(stick, twice);

    // The record: under its old name, without that entry.
    std::uint32_t id = 0;
    for (auto &playlist : baseline->playlists) {
        if (playlist.path == newName) {
            id = playlist.id;
            playlist.path = oldName;
            playlist.members.clear();
            for (const auto &[position, track] : placed) {
                if (track != &twice) {
                    playlist.members.push_back(testing::keyOf(stick, *track));
                }
            }
        }
    }
    assert(id != 0);
    const std::string key = d::playlistItemKey(id);
    const std::string twiceItem = d::memberItemKey(id, twiceKey);
    d::setItemOrigin(*baseline, twiceItem, d::ItemOrigin::Rekordbox);  // takes its lines out
    std::erase_if(baseline->declined, [&](const auto &entry) {
        return entry.first == key || entry.first == d::orderItemKey(id)
            || entry.first.rfind("member:" + std::to_string(id) + ":", 0) == 0;
    });
    testing::plantBaseline(stick, *baseline);

    // Engine: the same under its old name, and two rows of the file, spelled
    // differently. The fixture's own row is of Engine's copy, another file.
    std::string file = seabass::gui::baselineStickRelativePath(testing::stickRootOf(stick), twice.filePath);
    testing::plantEngineRowFor(stick, file, "Listed Once");
    const std::int64_t first = testing::sqlScalar(stick.db, "SELECT max(id) FROM Track;");
    for (std::size_t i = file.rfind('/') + 1; i < file.size(); ++i) {
        file[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(file[i])));
    }
    testing::plantEngineRowFor(stick, file, "Listed Twice");
    const std::int64_t second = testing::sqlScalar(stick.db, "SELECT max(id) FROM Track;");
    const auto paired = pairedRows();
    assert(paired.at(twiceKey) == first || paired.at(twiceKey) == second);
    const std::int64_t unpaired = paired.at(twiceKey) == first ? second : first;
    assert(first != second);
    assert(testing::sqlExec(stick.db, "UPDATE Playlist SET title = '" + oldName + "' WHERE title = '" + newName
                                          + "' AND parentListId = 0;"));
    const std::int64_t list = engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{oldName});
    for (const std::int64_t track : testing::rootPlaylistTracks(stick.db, oldName)) {
        engine::removeFromEnginePlaylistById(enginePath, list, track);
    }
    for (const auto &[position, track] : placed) {
        engine::addToEnginePlaylistById(enginePath, list,
                                        track == &twice ? unpaired : paired.at(testing::keyOf(stick, *track)));
    }

    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    for (const char *section : sections) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    int rename = -1;
    for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
        const Row &row = rowsOf(controller)[i];
        const auto *edit = row.edit ? std::get_if<d::PlaylistRename>(&*row.edit) : nullptr;
        if (edit && edit->fromPath == oldName && edit->toPath == newName) {
            rename = static_cast<int>(i);
        }
    }
    assert(rename >= 0 && "the rename is offered");
    controller.setIncluded(rename, true);
    seabass::testing::stageLeavingOut(controller);
    const QVariantMap saved =
        saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    assert(saved.value("error").toString().isEmpty());

    const auto record = testing::readBaseline(stick);
    assert(record);
    const auto *under = record->findPlaylist(id);
    assert(under && under->path == newName);
    assert(std::find(under->members.begin(), under->members.end(), twiceKey) != under->members.end() && "both have it");
    if (d::itemOrigin(*record, twiceItem) != d::ItemOrigin::Unknown) {
        std::cerr << "FAIL #579: the record says rekordbox put in an entry nobody knows the maker of\n";
    }
    assert(d::itemOrigin(*record, twiceItem) == d::ItemOrigin::Unknown);
    std::cout << "an entry Engine had through a row that was not paired is not taken for rekordbox's (#579) OK\n";
}

// 14. Issue #125 on a copy of the fixture's stick: the record says id N
//     was "Reused Old" holding Q (three tracks) and P0, the first track of
//     rekordbox's "Playlist 006"; Engine's "Reused Old" holds the same;
//     rekordbox's id N is "Playlist 006", which keeps P0 alone of the
//     four. Neither certainly another playlist nor certainly the same one:
//     a conflict under the id. Answered and saved:
//     a: rekordbox's side: "Reused Old" deleted, "Playlist 006" created
//        with rekordbox's tracks; the delete staged directly before the
//        create, as #99's;
//     b: Engine's side: "Reused Old" renamed "Playlist 006" and given
//        rekordbox's tracks;
//     c: as a, the DJ's Cancel arriving once "Playlist 006" is created;
//     d: as a, the Cancel arriving once "Reused Old" is deleted: the
//        create does not land, and the next analysis offers it, ticked,
//        with its tracks; staged and saved, the stick is a's.
//     Every time (d after its second save): Engine has no "Reused Old"
//     and its "Playlist 006" holds rekordbox's tracks; the record holds
//     "Playlist 006" under the id with exactly rekordbox's tracks in
//     rekordbox's order, never Q; the next analysis lists nothing under
//     the id and no "Reused Old"; and rekordbox putting the first of Q
//     into "Playlist 006" is offered as that add, ticked, alone.
//     e: Engine's "Reused Old" also holds X, put in on the player since
//        the record: both readings would keep X and so write the same,
//        so nothing is asked. One rename row, ticked as any rename, its
//        reason saying why; saved with the default ticks: no delete,
//        "Reused Old" renamed, Q taken out and rekordbox's tracks put in;
//        X stays, after rekordbox's tracks.
//     f: as e, the Cancel arriving once the save's first change of the
//        id has landed: the rest is one unit with it (the playlist's key)
//        and lands too, so X is never left nowhere.
//     For e and f, X is listed as Engine's own afterwards, nothing more.
enum class UnsureSave { Rekordbox, Engine, CancelAfterCreate, CancelAfterDelete, EngineAdded, EngineAddedCancel };

void testUnsureReuse(const fs::path &fixture, UnsureSave how)
{
    namespace d = seabass::domain;
    namespace engine = seabass::infrastructure::engine;
    const char *const names[] = {"export_sync_unsure_rekordbox",      "export_sync_unsure_engine",
                                 "export_sync_unsure_cancel_create",  "export_sync_unsure_cancel_delete",
                                 "export_sync_unsure_engine_added",   "export_sync_unsure_engine_added_cancel"};
    const char *const letters[] = {"a", "b", "c", "d", "e", "f"};
    const auto stick = testing::makeEngineChangeStick(fixture, names[static_cast<int>(how)]);
    const std::string letter = letters[static_cast<int>(how)];
    const bool rekordboxSide = how != UnsureSave::Engine;
    const bool engineAdded = how == UnsureSave::EngineAdded || how == UnsureSave::EngineAddedCancel;
    const std::string newName = "Playlist 006";
    const std::string oldName = "Reused Old";
    const std::string enginePath = pathToUtf8(stick.engine);
    const char *sections[] = {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                              "cuesToEngine", "restoresToRekordbox"};

    // A record of the stick as it stands: a save with nothing ticked.
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    for (const char *section : sections) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    auto baseline = testing::readBaseline(stick);
    assert(baseline);
    d::BaselinePlaylist *reused = nullptr;
    for (auto &playlist : baseline->playlists) {
        if (playlist.path == newName) {
            reused = &playlist;
        }
    }
    assert(reused && !reused->folder);

    seabass::infrastructure::rekordbox::KaitaiRekordboxReader rekordboxReader(pathToUtf8(stick.pioneer));
    const std::vector<d::Track> rekordbox = rekordboxReader.readAll();
    engine::LibdjinteropEngineReader engineReader(enginePath);
    const std::vector<d::Track> engineTracks = seabass::application::ScanLibrary(engineReader).execute();
    std::map<std::string, std::int64_t> engineIdByKey;
    for (const auto &[r, e] : d::matchTracks(rekordbox, engineTracks, d::MatchScope::OneStick)) {
        engineIdByKey[testing::keyOf(stick, *r)] = std::stoll(e->sourceId);
    }
    std::vector<std::pair<int, const d::Track *>> placed;
    for (const auto &track : rekordbox) {
        for (const auto &membership : track.playlists) {
            if (membership.name == newName) {
                placed.emplace_back(membership.position, &track);
            }
        }
    }
    std::sort(placed.begin(), placed.end());
    std::vector<std::string> rekordboxKeys;   // its tracks, in its order
    std::vector<std::string> rekordboxFiles;  // their file names
    for (const auto &entry : placed) {
        rekordboxKeys.push_back(testing::keyOf(stick, *entry.second));
        rekordboxFiles.push_back(pathToUtf8(pathFromUtf8(entry.second->filePath).filename()));
    }
    assert(rekordboxKeys.size() >= 3 && "the fixture's playlist has tracks");
    const std::set<std::string> rekordboxSet(rekordboxKeys.begin(), rekordboxKeys.end());
    std::vector<std::string> q;
    for (const auto &entry : engineIdByKey) {
        if (!rekordboxSet.count(entry.first) && q.size() < 3) {
            q.push_back(entry.first);
        }
    }
    assert(q.size() == 3);
    std::vector<std::string> old = q;
    old.push_back(rekordboxKeys.front());  // P0: one of the four kept
    // X (e, f): a track neither list holds, put into Engine's copy on the
    // player since the record.
    std::string xKey;
    for (const auto &entry : engineIdByKey) {
        if (!rekordboxSet.count(entry.first) && std::find(q.begin(), q.end(), entry.first) == q.end()) {
            xKey = entry.first;
            break;
        }
    }
    assert(!xKey.empty());
    std::string xFile;
    for (const auto &track : engineTracks) {
        if (track.sourceId == std::to_string(engineIdByKey.at(xKey))) {
            xFile = pathToUtf8(pathFromUtf8(track.filePath).filename());
        }
    }
    assert(!xFile.empty());

    const std::uint32_t id = reused->id;
    const std::string key = "playlist:" + std::to_string(id);
    const std::string oldKey = "reused:" + std::to_string(id) + ":" + oldName;
    reused->path = oldName;
    reused->members = old;
    for (auto it = baseline->declined.begin(); it != baseline->declined.end();) {
        const bool ofTheId = it->first == key || it->first == "order:" + std::to_string(id)
            || it->first.rfind("member:" + std::to_string(id) + ":", 0) == 0;
        it = ofTheId ? baseline->declined.erase(it) : std::next(it);
    }
    testing::plantBaseline(stick, *baseline);

    // Engine: its "Playlist 006" becomes "Reused Old", holding what the
    // record says.
    assert(testing::sqlExec(stick.db, "UPDATE Playlist SET title = '" + oldName + "' WHERE title = '" + newName
                                          + "' AND parentListId = 0;"));
    for (const std::int64_t track : testing::rootPlaylistTracks(stick.db, oldName)) {
        engine::removeFromEnginePlaylistById(enginePath, engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{oldName}), track);
    }
    for (const auto &member : old) {
        engine::addToEnginePlaylistById(enginePath, engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{oldName}), engineIdByKey.at(member));
    }
    assert(testing::rootPlaylistTracks(stick.db, oldName).size() == old.size());
    if (engineAdded) {
        engine::addToEnginePlaylistById(enginePath, engine::resolveEnginePlaylistId(enginePath, std::vector<std::string>{oldName}), engineIdByKey.at(xKey));
    }

    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    int conflict = -1;
    int renameRow = -1;
    for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
        const Row &row = rowsOf(controller)[i];
        if (row.section == Section::Conflicts && row.header.key == key) {
            conflict = static_cast<int>(i);
        }
        const auto *rename = row.edit ? std::get_if<d::PlaylistRename>(&*row.edit) : nullptr;
        if (rename && rename->fromPath == oldName && rename->toPath == newName) {
            renameRow = static_cast<int>(i);
        }
    }
    if (engineAdded) {
        // Both readings would keep X: nothing to ask, one rename, ticked as
        // any rename, whose reason says so.
        if (conflict >= 0) {
            std::cerr << "FAIL: asked \"" << rowsOf(controller)[static_cast<std::size_t>(conflict)].header.reasonText
                      << "\"\n";
        }
        assert(conflict < 0 && "no question with one answer");
        assert(renameRow >= 0 && included(controller, renameRow));
        const std::string &why = rowsOf(controller)[static_cast<std::size_t>(renameRow)].header.reasonText;
        std::cout << "  the rename: " << why << "\n";
        assert(why.find("the 1 track added on the player") != std::string::npos
               && why.find("\"" + oldName + "\" is not deleted, and this is not asked") != std::string::npos);
    } else {
        assert(conflict >= 0 && "a conflict under the id");
        controller.resolveConflict(conflict, rekordboxSide);
    }
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());

    // The staging order: rekordbox's side deletes the old playlist directly
    // before it creates the new one, so no stopped save lands the create
    // without the delete (#99's rule).
    // Where Engine's copy holds X (e, f), no delete at all: a stop between
    // it and the adds would leave X nowhere.
    int createAt = -1;
    int deleteAt = -1;
    {
        const auto &pending = session->pendingChanges();
        for (std::size_t i = 0; i < pending.size(); ++i) {
            if (pending[i]->unitKeys().contains(QString::fromStdString(key)) && createAt < 0) {
                createAt = static_cast<int>(i);
            }
            if (pending[i]->unitKeys().contains(QString::fromStdString(oldKey))) {
                deleteAt = static_cast<int>(i);
            }
        }
        const bool plain = rekordboxSide && !engineAdded;
        if (plain && (deleteAt < 0 || createAt != deleteAt + 1)) {
            std::cerr << "FAIL: the old playlist's delete is staged at " << deleteAt << " under its own key, the create at "
                      << createAt << "\n";
        }
        if (engineAdded && deleteAt >= 0) {
            std::cerr << "FAIL: Engine's copy holding X is deleted (change " << deleteAt << ")\n";
        }
        assert(createAt >= 0);
        assert(!(engineAdded && deleteAt >= 0) && "no delete of Engine's copy holding X");
        assert((!plain || (deleteAt >= 0 && createAt == deleteAt + 1))
               && "the old playlist's delete directly before the new one's create");
    }

    const auto saveStoppedAfter = [&](int at) {
        const std::vector<std::shared_ptr<PendingChange>> staged = session->pendingChanges();
        QStringList ids;
        for (const auto &change : staged) {
            ids << change->id();
        }
        session->unstageAll(ids);
        std::vector<std::unique_ptr<PendingChange>> restaged;
        for (std::size_t i = 0; i < staged.size(); ++i) {
            restaged.push_back(std::make_unique<Forwarded>(staged[i], static_cast<int>(i) == at));
        }
        assert(session->stageAll(std::move(restaged)));
        const QVariantMap result =
            saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
        std::cout << "  cancelled save: error \"" << result.value("error").toString().toStdString() << "\", warning \""
                  << result.value("warning").toString().toStdString() << "\"\n";
        assert(result.value("cancelled").toBool() && result.value("error").toString().isEmpty());
        assert(result.value("warning").toString().isEmpty());
    };
    if (how == UnsureSave::CancelAfterCreate) {
        saveStoppedAfter(createAt);
    } else if (how == UnsureSave::EngineAddedCancel) {
        // Once the answer's first change has landed, whatever it is.
        saveStoppedAfter(deleteAt >= 0 ? std::min(deleteAt, createAt) : createAt);
    } else if (how == UnsureSave::CancelAfterDelete) {
        saveStoppedAfter(deleteAt);
        // The delete landed, the create did not: nothing under the id.
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = '" + oldName + "';") == 0);
        assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = '" + newName + "';") == 0);
        const auto record = testing::readBaseline(stick);
        assert(record);
        if (const auto *under = record->findPlaylist(id)) {
            std::cerr << "FAIL: the record holds id " << id << " as \"" << under->path << "\"\n";
            assert(false);
        }
        assert(!record->findPlaylistByPath(oldName));
        bool createOffered = false;
        int adds = 0;
        for (const auto &row : rowsOf(controller)) {
            if (row.header.key != key && row.header.key.rfind("member:" + std::to_string(id) + ":", 0) != 0) {
                continue;
            }
            std::cout << "  then lists: " << row.kind.toStdString() << " " << row.header.key << ": "
                      << row.header.reasonText << "\n";
            assert(row.section != Section::Conflicts && "no conflict");
            assert(row.header.reasonText.find("took this track out") == std::string::npos);
            if (row.kind == QStringLiteral("createPlaylist")) {
                createOffered = row.included;
            } else if (row.kind == QStringLiteral("addMember") && row.included) {
                ++adds;
            }
        }
        assert(createOffered && "the create offered again, ticked");
        assert(adds == static_cast<int>(rekordboxKeys.size()) && "with every track's add");
        seabass::testing::stageLeavingOut(controller);
        assert(controller.errorMessage().isEmpty());
        const QVariantMap summary =
            saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
        assert(summary.value("error").toString().isEmpty());
    } else {
        const QVariantMap summary =
            saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
        assert(summary.value("error").toString().isEmpty());
        assert(summary.value("warning").toString().isEmpty());
    }

    // Engine: no "Reused Old"; "Playlist 006" holds rekordbox's tracks.
    assert(testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = '" + oldName + "';") == 0);
    if (testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = '" + newName + "';") != 1) {
        std::cerr << "FAIL: Engine has no \"" << newName << "\"" << (engineAdded ? " and X is in no playlist" : "")
                  << "\n";
        assert(false);
    }
    {
        std::vector<std::string> files;
        for (const std::int64_t track : testing::rootPlaylistTracks(stick.db, newName)) {
            const auto path = testing::sqlRows(stick.db, "SELECT path FROM Track WHERE id = " + std::to_string(track) + ";");
            assert(path.size() == 1);
            files.push_back(pathToUtf8(pathFromUtf8(path[0][0]).filename()));
        }
        std::cout << "  \"" << newName << "\" holds " << files.size() << " of rekordbox's " << rekordboxFiles.size()
                  << " tracks\n";
        std::vector<std::string> want = rekordboxFiles;
        if (engineAdded) {
            want.push_back(xFile);  // X kept, after rekordbox's tracks
        }
        if (files != want) {
            std::cerr << "FAIL: \"" << newName << "\" holds " << files.size() << " tracks, not " << want.size()
                      << (engineAdded && std::find(files.begin(), files.end(), xFile) == files.end() ? " (X lost)" : "")
                      << "\n";
        }
        assert(files == want);
    }

    // The record: rekordbox's playlist under the id, exactly its tracks in
    // its order, nothing of "Reused Old".
    {
        const auto record = testing::readBaseline(stick);
        assert(record);
        const auto *under = record->findPlaylist(id);
        assert(under && under->path == newName);
        if (under->members != rekordboxKeys) {
            std::cerr << "FAIL: the record holds " << under->members.size() << " tracks under \"" << newName
                      << "\", rekordbox " << rekordboxKeys.size() << ":\n";
            for (const auto &member : under->members) {
                std::cerr << "    " << member << "\n";
            }
        }
        assert(under->members == rekordboxKeys && "exactly what was applied");
        assert(!record->findPlaylistByPath(oldName));
        for (const auto &[declinedKey, state] : record->declined) {
            assert(ofTheRecordsGrammar(declinedKey));
            assert(declinedKey != key && declinedKey != "order:" + std::to_string(id)
                   && declinedKey.rfind("member:" + std::to_string(id) + ":", 0) != 0);
        }
    }

    // The page analysed the stick again after the save: nothing under the
    // id, no "Reused Old"; X (e, f) listed as Engine's own.
    const std::string xItem = "member:" + std::to_string(id) + ":" + xKey;
    const auto xListedAsOwn = [&](const Row &row) {
        return engineAdded && row.header.key == xItem && row.section == Section::EngineOwnKept;
    };
    bool xOwn = false;
    for (const auto &row : rowsOf(controller)) {
        const bool ofTheId = row.header.key == key || row.header.key == oldKey
            || row.header.key.rfind("member:" + std::to_string(id) + ":", 0) == 0
            || row.header.key == "order:" + std::to_string(id);
        if (xListedAsOwn(row)) {
            xOwn = true;
            continue;
        }
        if (ofTheId || row.title.toStdString().find(oldName) != std::string::npos) {
            std::cerr << "FAIL: listed again: " << row.kind.toStdString() << " " << row.header.key << ": "
                      << row.header.reasonText << "\n";
            assert(false);
        }
    }
    assert(xOwn == engineAdded && "X is Engine's own");

    // rekordbox puts the first of Q into "Playlist 006": that add, ticked,
    // and nothing else under the id.
    {
        const auto *q0 = baseline->findTrack(q[0]);
        assert(q0 && q0->pdbId != 0);
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        assert(pdb.appendPlaylistEntries(id, {q0->pdbId}) == 1);
        assert(pdb.commit());
    }
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    int add = -1;
    int others = 0;
    for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
        const Row &row = rowsOf(controller)[i];
        const bool ofTheId = row.header.key == key || row.header.key == "order:" + std::to_string(id)
            || row.header.key.rfind("member:" + std::to_string(id) + ":", 0) == 0;
        if (!ofTheId || xListedAsOwn(row)) {
            continue;
        }
        std::cout << "  after rekordbox's add: " << row.kind.toStdString() << " " << row.header.key << ": "
                  << row.header.reasonText << "\n";
        const auto *m = row.edit ? std::get_if<d::MembershipEdit>(&*row.edit) : nullptr;
        if (row.header.key == "member:" + std::to_string(id) + ":" + q[0] && m && m->kind == d::MembershipEdit::Kind::Add
            && m->playlistPath == newName && row.header.reasonText.find("took this track out") == std::string::npos) {
            add = static_cast<int>(i);
        } else {
            ++others;
        }
    }
    assert(add >= 0 && included(controller, add) && "the add is offered, ticked");
    assert(others == 0 && "nothing else under the id");
    std::cout << "case 14" << letter << " (#125: a reused id answered "
              << (rekordboxSide ? "rekordbox's way" : "Engine's way")
              << (how == UnsureSave::CancelAfterCreate ? ", cancelled after the create"
                  : how == UnsureSave::CancelAfterDelete ? ", cancelled after the delete"
                  : how == UnsureSave::EngineAdded       ? ", Engine's copy holding X, kept"
                  : how == UnsureSave::EngineAddedCancel ? ", Engine's copy holding X, cancelled after the first change"
                                                         : "")
              << ": the record holds exactly rekordbox's list, a later add offered alone) OK\n";
}

// 17.
void testAnalysisOffSaid(const fs::path &fixture)
{
    using seabass::application::SyncAnalysisPolicy;
    SyncAnalysisPolicy::reset();
    SyncAnalysisPolicy::set(false, false);
    SyncAnalysisPolicy::setExperimentalEnabled(true);
    // Three cue rows onto Engine, each a track rekordbox analysed (an
    // analysis file and a tempo) and an Engine row with cues to cut short;
    // the Engine ids, in row order.
    const auto stageThree = [](RekordboxExportSyncController &controller, const testing::EngineChangeStick &stick) {
        for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                    "cuesToEngine", "restoresToRekordbox"}) {
            controller.setSectionIncluded(QString::fromLatin1(section), false);
        }
        std::vector<std::string> engineIds;
        const auto &rows = rowsOf(controller);
        for (std::size_t i = 0; i < rows.size() && engineIds.size() < 3; ++i) {
            if (rows[i].section != Section::CuesToEngine || !rows[i].edit || rows[i].fromConflictUid >= 0) {
                continue;
            }
            const auto &plan = std::get<seabass::domain::CueEdit>(*rows[i].edit).plan;
            const auto &engine = plan.match.trackA.format == "engine" ? plan.match.trackA : plan.match.trackB;
            const auto &rekordbox = plan.match.trackA.format == "engine" ? plan.match.trackB : plan.match.trackA;
            if (engine.sourceId.empty() || engine.sourceId.find_first_not_of("0123456789") != std::string::npos
                || rekordbox.analysisFile.empty() || rekordbox.bpm <= 0.0
                || testing::sqlScalar(stick.db, "SELECT count(*) FROM PerformanceData WHERE trackId = "
                                                    + engine.sourceId + " AND length(quickCues) > 12;")
                    != 1) {
                continue;
            }
            controller.setIncluded(static_cast<int>(i), true);
            engineIds.push_back(engine.sourceId);
        }
        assert(engineIds.size() == 3 && "the fixture proposes cues for three analysed tracks");
        seabass::testing::stageLeavingOut(controller);
        assert(controller.errorMessage().isEmpty());
        return engineIds;
    };
    const QString stagedThree = QStringLiteral("3 tracks this sync writes to Engine get no beat grid or waveform "
                                               "from rekordbox, because copying beat grids and waveforms is off in "
                                               "Preferences, under Cues & Grids.");

    // A skip is not counted.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_analysis_off_skip");
        testing::giveRowsASampleRate(stick.engine);  // no cues without a rate (#433)
        RekordboxExportSyncController controller;
        analyze(controller, stick);
        assert(controller.errorMessage().isEmpty());
        const auto engineIds = stageThree(controller, stick);
        std::cout << "  page: \"" << controller.analysisOffNote().toStdString() << "\"\n";
        assert(controller.analysisOffNote() == stagedThree);
        // One cue write taken back through the session, as another page
        // does (the track panel's cue unstage): the page is told, and
        // counts one fewer.
        {
            LibraryEditSession *session = sessionOf(stick);
            QSignalSpy told(&controller, &RekordboxExportSyncController::analysisOffNoteChanged);
            const auto pending = session->pendingChanges();
            const QString last = pending.at(2)->id();
            session->unstage(last);
            assert(!told.isEmpty() && "the page is told");
            assert(controller.analysisOffNote()
                   == QStringLiteral("2 tracks this sync writes to Engine get no beat grid or waveform from "
                                     "rekordbox, because copying beat grids and waveforms is off in Preferences, "
                                     "under Cues & Grids."));
            seabass::testing::stageLeavingOut(controller);
            assert(controller.errorMessage().isEmpty());
            assert(controller.analysisOffNote() == stagedThree && "staged again, three");
        }
        // Beat grids switched on since staging, waveforms still off: only
        // what is off is said, the rest is staged as the save starts.
        SyncAnalysisPolicy::set(true, false);
        assert(controller.analysisOffNote()
               == QStringLiteral("3 tracks this sync writes to Engine get no waveform from rekordbox, because "
                                 "copying waveforms is off in Preferences, under Cues & Grids."));
        SyncAnalysisPolicy::set(false, false);
        assert(testing::sqlExec(stick.db, "UPDATE PerformanceData SET quickCues = substr(quickCues, 1, 14) WHERE "
                                          "trackId = " + engineIds[0] + ";"));
        const QVariantMap summary = saveAndWait(sessionOf(stick), controller,
                                                [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
        const QString notes = summary.value("notes").toString();
        std::cout << "  skipped " << summary.value("skipped").toInt() << "; notes \"" << notes.toStdString() << "\"\n";
        assert(summary.value("error").toString().isEmpty() && summary.value("skipped").toInt() == 1);
        assert(notes.contains(QStringLiteral("2 tracks were written to Engine without rekordbox's beat grid and "
                                             "waveform, because copying beat grids and waveforms is off in "
                                             "Preferences, under Cues & Grids.")));
        assert(!notes.contains(QStringLiteral("3 tracks were written")));
        assert(controller.analysisOffNote().isEmpty() && "nothing of the save left staged");
    }

    // A save stopped after its first change.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_analysis_off_partial");
        testing::giveRowsASampleRate(stick.engine);  // no cues without a rate (#433)
        RekordboxExportSyncController controller;
        analyze(controller, stick);
        assert(controller.errorMessage().isEmpty());
        stageThree(controller, stick);
        assert(controller.analysisOffNote() == stagedThree);
        LibraryEditSession *session = sessionOf(stick);
        const std::vector<std::shared_ptr<PendingChange>> staged = session->pendingChanges();
        assert(staged.size() == 4 && "three cue writes and the record");
        QStringList ids;
        for (const auto &change : staged) {
            ids << change->id();
        }
        session->unstageAll(ids);
        std::vector<std::unique_ptr<PendingChange>> restaged;
        for (std::size_t i = 0; i < staged.size(); ++i) {
            restaged.push_back(std::make_unique<Forwarded>(staged[i], i == 0));
        }
        assert(session->stageAll(std::move(restaged)));
        const QVariantMap summary =
            saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
        const QString notes = summary.value("notes").toString();
        std::cout << "  stopped: written " << summary.value("written").toInt() << "; notes \"" << notes.toStdString()
                  << "\"; page \"" << controller.analysisOffNote().toStdString() << "\"\n";
        assert(summary.value("cancelled").toBool() && summary.value("error").toString().isEmpty());
        assert(summary.value("written").toInt() == 1);
        assert(notes.contains(QStringLiteral("One track was written to Engine without rekordbox's beat grid and "
                                             "waveform, because copying beat grids and waveforms is off in "
                                             "Preferences, under Cues & Grids.")));
        assert(controller.analysisOffNote()
               == QStringLiteral("2 tracks this sync writes to Engine get no beat grid or waveform from rekordbox, "
                                 "because copying beat grids and waveforms is off in Preferences, under Cues & Grids."));
        // Taken back, nothing said; and nothing left staged for the cases
        // after this one.
        controller.unstageAll();
        assert(session->pendingCount() == 0);
        assert(controller.analysisOffNote().isEmpty());
    }
    SyncAnalysisPolicy::reset();
    std::cout << "case 17 (copying off said of the tracks that landed, never a skip; a stopped save leaves the "
                 "rest said) OK\n";
}

// 18. #327: a rekordbox playlist whose name holds a "/" is created in
//     Engine as ONE playlist of that name, at the top level and inside a
//     folder, never as a folder cut at the slash holding the rest.
//     export.pdb refuses such a name from Seabass's writer (rekordbox
//     itself writes one), so the rows are made with a stand-in character
//     and the name's bytes changed afterwards (short ASCII, same length).
void testSlashNameCreate(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_slash_name");
    const std::string pdbPath = pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb");
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pdbPath);
        const std::uint32_t folder = pdb.createPlaylist(0, "Q327 Folder", true);
        pdb.createPlaylist(0, "Q327 Top _ Level", false);
        pdb.createPlaylist(folder, "Q327 Inner _ List", false);
        assert(pdb.commit());
    }
    {
        std::string bytes;
        {
            std::ifstream in(pdbPath, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), {});
        }
        int replaced = 0;
        for (const auto &[from, to] : std::vector<std::pair<std::string, std::string>>{
                 {"Q327 Top _ Level", "Q327 Top / Level"}, {"Q327 Inner _ List", "Q327 Inner / List"}}) {
            for (auto at = bytes.find(from); at != std::string::npos; at = bytes.find(from, at + 1)) {
                bytes.replace(at, from.size(), to);
                ++replaced;
            }
        }
        assert(replaced >= 2);
        std::ofstream out(pdbPath, std::ios::binary | std::ios::trunc);
        out << bytes;
    }

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine", "restoresToRekordbox"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    const std::set<std::string> wanted{"Q327 Folder", "Q327 Top / Level", "Q327 Folder/Q327 Inner / List"};
    std::set<std::string> offered;
    for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
        const Row &row = rowsOf(controller)[i];
        if ((row.kind != QStringLiteral("createPlaylist") && row.kind != QStringLiteral("createFolder")) || !row.edit
            || !std::holds_alternative<seabass::domain::PlaylistCreate>(*row.edit)) {
            continue;
        }
        const auto &create = std::get<seabass::domain::PlaylistCreate>(*row.edit);
        if (wanted.count(create.path)) {
            offered.insert(create.path);
            controller.setIncluded(static_cast<int>(i), true);
        }
    }
    if (offered != wanted) {
        for (const Row &row : rowsOf(controller)) {
            std::cerr << "row " << row.kind.toStdString() << ": " << row.header.reasonText << "\n";
        }
    }
    assert(offered == wanted);
    seabass::testing::stageLeavingOut(controller);
    if (!controller.errorMessage().isEmpty()) {
        std::cerr << controller.errorMessage().toStdString() << "\n";
    }
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    const QVariantMap summary = saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) {
        s->save();
    });
    std::cout << "  summary: " << summary.value("written").toInt() << " of " << summary.value("total").toInt()
              << "; error \"" << summary.value("error").toString().toStdString() << "\"\n";
    assert(summary.value("error").toString().isEmpty());

    std::set<std::vector<std::string>> engineHas;
    for (const auto &info : seabass::infrastructure::engine::listEnginePlaylists(stick.engineUtf8())) {
        if (info.titles.front().rfind("Q327", 0) == 0) {
            std::string joined;
            for (const auto &t : info.titles) {
                joined += "[" + t + "]";
            }
            std::cout << "  Engine: " << joined << "\n";
            engineHas.insert(info.titles);
        }
    }
    const std::set<std::vector<std::string>> expected{
        {"Q327 Folder"}, {"Q327 Top / Level"}, {"Q327 Folder", "Q327 Inner / List"}};
    assert(engineHas == expected);
    std::cout << "case 18 (#327: a rekordbox name with a \"/\" is one Engine playlist, at the top and in a folder) "
                 "OK\n";
}

// 18. #440: a rating onto rekordbox goes into OneLibrary only over the
//     rating the page read there. One track's rating restored (the record
//     says Seabass wrote 3 stars, Engine has them, the export dropped them),
//     and OneLibrary's rating of it, before the page's read or between it
//     and Save:
//       Changed: set to 2 stars after the read: left alone in both halves,
//         the summary names the track, the library and its 2 stars, and the
//         page then shows the row with "OneLibrary has 2 stars", unticked;
//       Same: written into both, and Undo Last Save takes both back;
//       Unreadable, a value that is no rating: left alone in both, and said;
//       NoOneLibrary, the stick has none: written into export.pdb as before;
//       NullToZero: NULL when read, 0 at Save, the same rating: written;
//       ListedTwice: two rows of the file when read: written into both;
//       RowAdded: a second row of the file at Save: left alone, and said
//         without claiming the rating changed;
//       KnownBefore: 2 stars before the read, neither the row's 3 nor
//         export.pdb's none: the row names it and is not ticked by itself;
//         ticked, it writes both;
//       PdbFails: export.pdb cannot be written (a folder in the way of its
//         temporary file) after OneLibrary took the rating: the save fails
//         and puts both back;
//       Remembered: rekordbox has 4 stars where Seabass wrote 3, answered
//         "keep Engine's" and left alone (OneLibrary changed): the answer is
//         not remembered, so the page asks again;
//       Disagree: two rows of the file, 2 and 4 stars, before the read: the
//         row says so, writing "over them", and is not ticked by itself;
//         ticked, both take 3;
//       UnreadableBefore: a value that is no rating before the read: the
//         row says the save leaves it alone and what helps instead, and is
//         not ticked; ticked, it is left alone, and the summary says what
//         helps rather than "choose anew";
//       RowGone: OneLibrary's row of the file deleted before Save: left
//         alone, "no longer lists it";
//       RowsNew: OneLibrary listed the file nowhere when read, and does at
//         Save: left alone, "lists it now";
//       NoRatingColumn: OneLibrary's content table has no rating column:
//         the row says the save leaves the rating alone and what helps
//         instead, and is not ticked (choosing anew cannot help); ticked,
//         it is left alone in both halves, and the summary says why and
//         what helps, as the row did, not "choose anew";
//       TwoSpellings: OneLibrary lists the file under two other spellings,
//         which a write refuses: the same;
//       Offered: that "keep Engine's" answered and remembered before, so the
//         export's 4 stars get Engine's 3 back, but OneLibrary has 2: the
//         row is unticked by Seabass, and a save of another track's rating
//         past it leaves it offered, not declined: the next scan shows it
//         again with its remark, and the remembered answer stays.
//     This page's tracks carry no OneLibrary annotation, so the save's own
//     look at the stick (#424, annotationSinceStaged()) finds OneLibrary
//     "not checked here": Same shows that it is never taken for unreadable
//     (the rating is written), Changed that the check above is the one that
//     notices OneLibrary's newer rating.
//     (testOneLibraryRatingSinceRead; argv[2] "rating" runs them alone, or
//     argv[3] names one.)
enum class RatingSince { Changed, Same, Unreadable, NoOneLibrary, NullToZero, ListedTwice, RowAdded, KnownBefore,
                         PdbFails, Remembered, Disagree, RowGone, RowsNew, Offered, UnreadableBefore,
                         NoRatingColumn, TwoSpellings };

const std::map<RatingSince, std::string> &ratingSinceNames()
{
    static const std::map<RatingSince, std::string> names{
        {RatingSince::Changed, "changed"},         {RatingSince::Same, "same"},
        {RatingSince::Unreadable, "unreadable"},   {RatingSince::NoOneLibrary, "none"},
        {RatingSince::NullToZero, "nulltozero"},   {RatingSince::ListedTwice, "twice"},
        {RatingSince::RowAdded, "rowadded"},       {RatingSince::KnownBefore, "knownbefore"},
        {RatingSince::PdbFails, "pdbfails"},       {RatingSince::Remembered, "remembered"},
        {RatingSince::Disagree, "disagree"},       {RatingSince::RowGone, "rowgone"},
        {RatingSince::RowsNew, "rowsnew"},         {RatingSince::Offered, "offered"},
        {RatingSince::UnreadableBefore, "unreadablebefore"}, {RatingSince::NoRatingColumn, "noratingcolumn"},
        {RatingSince::TwoSpellings, "twospellings"}};
    return names;
}

// Offered (case 18): the restore row Seabass unticked itself, with a save
// of another track's rating past it. Left unticked by the person, it is
// offered, not declined: the remembered answer stays in the record, and
// the next scan shows the row again, with its remark, unticked.
void testOneLibraryRatingOfferedPast(RekordboxExportSyncController &controller, const testing::EngineChangeStick &stick,
                                     LibraryEditSession *session, const seabass::domain::Track &other, int ratingRow,
                                     const std::string &ratingKey, const std::string &rememberedAnswer)
{
    using seabass::domain::MetadataEdit;
    const std::string restoreKey = rowsOf(controller)[static_cast<std::size_t>(ratingRow)].header.key;
    // Everything else unticked, section by section, but not the restores:
    // the person never touches this row.
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    int otherRow = -1;
    const auto &rows = rowsOf(controller);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto *m = rows[i].edit ? std::get_if<MetadataEdit>(&*rows[i].edit) : nullptr;
        if (rows[i].section == Section::MetadataToEngine && m && m->field == MetadataEdit::Field::Rating
            && m->rekordbox.sourceId == other.sourceId) {
            otherRow = static_cast<int>(i);
        }
    }
    assert(otherRow >= 0 && "rekordbox's new rating of the other track goes to Engine");
    controller.setIncluded(otherRow, true);
    assert(controller.checkedCount() == 1 && "only the other track's rating is saved");
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty() && session->pendingCount() >= 1);
    const QVariantMap summary =
        saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    assert(summary.value("error").toString().isEmpty());

    const auto record = *testing::readBaseline(stick);
    const auto answer = record.declined.find(ratingKey);
    std::cout << "  record's entry for the rating: "
              << (answer == record.declined.end() ? std::string("none") : "\"" + answer->second + "\"") << "\n";
    assert(answer != record.declined.end() && answer->second == rememberedAnswer
           && "the remembered \"keep Engine's\" is not replaced by a decline nobody made");

    // The page scans again after the save.
    int again = -1;
    for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
        const auto &row = rowsOf(controller)[i];
        if (row.section == Section::RestoresToRekordbox && row.header.key == restoreKey) {
            again = static_cast<int>(i);
        }
    }
    assert(again >= 0 && "the restore is offered again");
    const auto &shown = rowsOf(controller)[static_cast<std::size_t>(again)];
    assert(shown.header.reasonText.find("OneLibrary has 2 stars: ticking this row writes 3 stars over it.")
           != std::string::npos);
    assert(!shown.included);
}

void testOneLibraryRatingSinceRead(const fs::path &fixture, RatingSince since)
{
    namespace ol = seabass::infrastructure::onelibrary;
    using seabass::domain::MetadataEdit;
    const std::string name = ratingSinceNames().at(since);
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_onelibrary_rating_" + name);
    const std::string stickRoot = pathToUtf8(stick.root);
    const std::string pioneer = pathToUtf8(stick.pioneer);
    if (since == RatingSince::NoOneLibrary) {
        for (const char *file : {"exportLibrary.db", "exportLibrary.db-wal", "exportLibrary.db-shm"}) {
            fs::remove(stick.pioneer / "rekordbox" / file);
        }
    }

    // The track: a rekordbox row whose file Engine lists once, and
    // OneLibrary too where the stick has it.
    const auto candidates = testing::rekordboxTracks(stick, 60);
    std::optional<seabass::domain::Track> chosen;
    std::string engineId;
    std::vector<std::int64_t> contentIds;
    for (const auto &track : candidates) {
        if (track.filename.empty() || track.filename.find('\'') != std::string::npos) {
            continue;
        }
        const auto engine = testing::sqlRows(stick.db, "SELECT id FROM Track WHERE filename = '" + track.filename + "';");
        if (engine.size() != 1) {
            continue;
        }
        if (since != RatingSince::NoOneLibrary) {
            const auto rows = ol::oneLibraryRatingsOf(pioneer, {track.filePath});
            if (rows.count(track.filePath) == 0 || rows.at(track.filePath).size() != 1) {
                continue;
            }
            contentIds = {rows.at(track.filePath).front().contentId};
        }
        chosen = track;
        engineId = engine[0][0];
        break;
    }
    assert(chosen && "the fixture has a track both catalogs list once");
    const seabass::domain::Track track = *chosen;
    const std::string inOneLibrary = contentIds.empty() ? std::string() : std::to_string(contentIds.front());
    std::cout << "  track \"" << track.title << "\" (rekordbox " << track.sourceId << ", Engine " << engineId
              << ", OneLibrary " << (inOneLibrary.empty() ? "none" : inOneLibrary) << ")\n";
    const auto pdbRating = [&]() {
        for (const auto &t : testing::rekordboxTracks(stick, 60)) {
            if (t.sourceId == track.sourceId) {
                return seabass::domain::effectiveRating(t.rating);
            }
        }
        assert(false && "the track is still in export.pdb");
        return std::optional<int>{};
    };
    // Every row of the file in OneLibrary.
    const auto oneLibraryRows = [&]() {
        const auto rows = ol::oneLibraryRatingsOf(pioneer, {track.filePath});
        assert(rows.count(track.filePath) == 1);
        return rows.at(track.filePath);
    };
    const auto oneLibraryRating = [&]() {
        const auto rows = oneLibraryRows();
        assert(rows.size() == 1);
        return rows.front();
    };
    const auto everyRowHas = [&](std::optional<std::int64_t> rating) {
        const auto rows = oneLibraryRows();
        return !rows.empty() && std::all_of(rows.begin(), rows.end(), [&](const ol::OneLibraryRatingAsRead &r) {
            return r.readable && r.rating == rating;
        });
    };

    // A first save of nothing ticked, for a record.
    RekordboxExportSyncController controller;
    const auto untickAll = [&]() {
        for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                    "cuesToEngine", "restoresToRekordbox"}) {
            controller.setSectionIncluded(QString::fromLatin1(section), false);
        }
    };
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    untickAll();
    seabass::testing::stageLeavingOut(controller);
    LibraryEditSession *session = sessionOf(stick);
    const auto save = [&]() {
        return saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    };
    assert(save().value("error").toString().isEmpty());

    // The record says Seabass wrote 3 stars and Engine has them. The export
    // dropped them (export.pdb has none), or for Remembered brought back 4:
    // the page restores them onto rekordbox, or asks.
    const bool remembered = since == RatingSince::Remembered;
    const bool offered = since == RatingSince::Offered;
    const std::uint8_t pdbBefore = remembered || offered ? 4 : 0;
    // Offered: another track, whose rating rekordbox changes to 5, for a
    // save that is not about this one.
    std::optional<seabass::domain::Track> other;
    if (offered) {
        for (const auto &t : candidates) {
            if (t.sourceId != track.sourceId && !t.filename.empty() && t.filename.find('\'') == std::string::npos
                && seabass::domain::effectiveRating(t.rating) != 5
                && testing::sqlRows(stick.db, "SELECT id FROM Track WHERE filename = '" + t.filename + "';").size() == 1) {
                other = t;
                break;
            }
        }
        assert(other && "the fixture has a second track");
    }
    {
        seabass::infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        assert(rows.setTrackRating(static_cast<std::uint32_t>(std::stoul(track.sourceId)), pdbBefore));
        if (other) {
            assert(rows.setTrackRating(static_cast<std::uint32_t>(std::stoul(other->sourceId)), 5));
        }
        assert(rows.commit());
    }
    seabass::infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8()).writeRating(engineId, 3);
    if (!inOneLibrary.empty()) {
        const std::string before = since == RatingSince::NullToZero ? "NULL"
            : since == RatingSince::KnownBefore || offered          ? "2"
            : remembered                                            ? "4"
            : since == RatingSince::UnreadableBefore                ? "'x'"
                                                                    : "0";
        testing::execOnOneLibrary(stickRoot, "UPDATE content SET rating = " + before + " WHERE content_id = " + inOneLibrary);
    }
    if (since == RatingSince::ListedTwice || since == RatingSince::Disagree) {
        const std::string copy = testing::copyOneLibraryRow(stickRoot, inOneLibrary);
        assert(oneLibraryRows().size() == 2 && "the file is listed twice");
        if (since == RatingSince::Disagree) {
            testing::execOnOneLibrary(stickRoot, "UPDATE content SET rating = 4 WHERE content_id = " + copy);
            testing::execOnOneLibrary(stickRoot, "UPDATE content SET rating = 2 WHERE content_id = " + inOneLibrary);
        }
    }
    if (since == RatingSince::NoRatingColumn) {
        testing::execOnOneLibrary(stickRoot, "ALTER TABLE content DROP COLUMN rating");
    }
    if (since == RatingSince::TwoSpellings) {
        // The file's row in upper case and a copy in lower case: both
        // fold to the file, neither is its spelling.
        const std::string copy = testing::copyOneLibraryRow(stickRoot, inOneLibrary);
        testing::execOnOneLibrary(stickRoot, "UPDATE content SET path = upper(path) WHERE content_id = " + inOneLibrary);
        testing::execOnOneLibrary(stickRoot, "UPDATE content SET path = lower(path) WHERE content_id = " + copy);
        seabass::infrastructure::onelibrary::OneLibraryRatingsLeftOut leftOut;
        const auto rows = ol::oneLibraryRatingsOf(pioneer, {track.filePath}, &leftOut);
        assert(rows.count(track.filePath) == 0 && leftOut.twoSpellings.count(track.filePath) == 1
               && "the file is listed under two other spellings");
    }
    if (since == RatingSince::RowsNew) {
        testing::execOnOneLibrary(stickRoot, "UPDATE content SET path = path || '.elsewhere' WHERE content_id = "
                                                 + inOneLibrary);
        assert(oneLibraryRows().empty() && "OneLibrary lists the file nowhere when the page reads it");
    }
    const std::string key = testing::keyOf(stick, track);
    const std::string ratingKey = seabass::domain::ratingItemKey(key);
    {
        auto record = *testing::readBaseline(stick);
        bool found = false;
        for (auto &row : record.tracks) {
            if (row.pathKey == key) {
                row.rating = 3;
                row.ratingOrigin = seabass::domain::ValueOrigin::Seabass;
                found = true;
            }
        }
        assert(found && "the record lists the track");
        if (offered) {
            // "Keep Engine's" answered when the export brought back 4 stars.
            record.declined[ratingKey] = seabass::domain::keptRatingAnswer(3, "rating:4");
        }
        record.trackIndex.invalidate();
        testing::plantBaseline(stick, record);
    }
    const std::string rememberedAnswer = seabass::domain::keptRatingAnswer(3, "rating:4");
    seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(stickRoot);
    const std::string unreadableRemark =
        "OneLibrary holds a rating for this track that Seabass cannot read, so a save leaves its rating alone in "
        "rekordbox and in OneLibrary. To change it, set the rating in rekordbox and export to this stick again.";
    const auto ratingRowOf = [&](Section section) {
        const auto &rows = rowsOf(controller);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const auto *m = rows[i].edit ? std::get_if<MetadataEdit>(&*rows[i].edit) : nullptr;
            if (rows[i].section == section && m && m->direction == MetadataEdit::Direction::ToRekordbox
                && m->field == MetadataEdit::Field::Rating && m->rekordbox.sourceId == track.sourceId) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const auto ratingConflictRow = [&]() {
        const auto &rows = rowsOf(controller);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].section == Section::Conflicts && rows[i].header.key == ratingKey) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    if (remembered) {
        const int conflict = ratingConflictRow();
        assert(conflict >= 0 && "rekordbox's 4 stars where Seabass wrote 3 is a question");
        assert(ratingRowOf(Section::RestoresToRekordbox) < 0);
        untickAll();
        controller.resolveConflict(conflict, false);  // keep Engine's, written back onto rekordbox
    } else {
        // What the row says, and whether it comes ticked: OneLibrary's
        // rating is named only when it is neither the row's nor export.pdb's.
        const int row = ratingRowOf(Section::RestoresToRekordbox);
        assert(row >= 0 && "the page restores the rating onto rekordbox");
        const auto &shown = rowsOf(controller)[static_cast<std::size_t>(row)];
        const std::string reason = shown.header.reasonText;
        std::cout << "  reason \"" << reason << "\", ticked " << shown.included << "\n";
        if (since == RatingSince::KnownBefore || offered) {
            assert(reason.find("OneLibrary has 2 stars: ticking this row writes 3 stars over it.") != std::string::npos);
            assert(!shown.included && "writing over OneLibrary's own rating is a choice");
        } else if (since == RatingSince::Disagree) {
            assert(reason.find("OneLibrary lists this track 2 times, with different ratings (2 stars and 4 stars): "
                               "ticking this row writes 3 stars over them.")
                   != std::string::npos);
            assert(!shown.included && "rows that disagree are not written over by themselves");
        } else if (since == RatingSince::UnreadableBefore) {
            assert(reason.find(unreadableRemark) != std::string::npos);
            assert(!shown.included && "a rating the save leaves alone is not ticked");
        } else if (since == RatingSince::NoRatingColumn) {
            assert(reason.find("OneLibrary on this stick keeps no ratings, so a save leaves this track's rating alone "
                               "in rekordbox and in OneLibrary. To change it, set the rating in rekordbox and export "
                               "to this stick again.")
                   != std::string::npos);
            assert(!shown.included && "a rating the save leaves alone is not ticked");
        } else if (since == RatingSince::TwoSpellings) {
            assert(reason.find("OneLibrary lists this track under two other spellings of its file name, so Seabass "
                               "cannot tell which rating is its, and a save leaves its rating alone in rekordbox and "
                               "in OneLibrary. To change it, set the rating in rekordbox and export to this stick "
                               "again.")
                   != std::string::npos);
            assert(!shown.included && "a rating the save leaves alone is not ticked");
        } else {
            assert(reason.find("OneLibrary has") == std::string::npos);
            assert(shown.included);
        }
        if (offered) {
            testOneLibraryRatingOfferedPast(controller, stick, session, *other, row, ratingKey, rememberedAnswer);
            std::cout << "case 18 (#440: a rating onto rekordbox, OneLibrary's " << name << ") OK\n";
            return;
        }
        untickAll();
        controller.setIncluded(row, true);
    }
    assert(controller.checkedCount() == 1);
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty() && session->pendingCount() >= 1);

    // Between the page's read and Save.
    const fs::path inTheWay = stick.pioneer / "rekordbox" / "export.pdb.tmp-seabass-write";
    switch (since) {
    case RatingSince::Changed:
    case RatingSince::Remembered:
        testing::execOnOneLibrary(stickRoot, "UPDATE content SET rating = 2 WHERE content_id = " + inOneLibrary);
        break;
    case RatingSince::Unreadable:
        testing::execOnOneLibrary(stickRoot, "UPDATE content SET rating = 'x' WHERE content_id = " + inOneLibrary);
        break;
    case RatingSince::NullToZero:
        testing::execOnOneLibrary(stickRoot, "UPDATE content SET rating = 0 WHERE content_id = " + inOneLibrary);
        break;
    case RatingSince::RowAdded:
        testing::copyOneLibraryRow(stickRoot, inOneLibrary);
        break;
    case RatingSince::RowGone:
        testing::execOnOneLibrary(stickRoot, "DELETE FROM content WHERE content_id = " + inOneLibrary);
        break;
    case RatingSince::RowsNew:
        testing::execOnOneLibrary(stickRoot, "UPDATE content SET path = substr(path, 1, length(path) - 10) WHERE "
                                             "content_id = " + inOneLibrary);
        break;
    case RatingSince::PdbFails:
        fs::create_directories(inTheWay / "in the way");
        break;
    default:
        break;
    }
    const QVariantMap summary = save();
    const QString notes = summary.value("notes").toString();
    const QString error = summary.value("error").toString();
    std::cout << "  error \"" << error.toStdString() << "\"; notes \"" << notes.toStdString() << "\"\n";
    if (since == RatingSince::PdbFails) {
        assert(!error.isEmpty() && "export.pdb could not be written");
    } else {
        assert(error.isEmpty());
    }
    const QString title = QString::fromStdString(track.title.empty() ? track.filename : track.title);
    const QString again = QStringLiteral(" Look at it again on this page and choose anew.");
    switch (since) {
    case RatingSince::Changed:
    case RatingSince::Remembered:
        assert(notes.contains(title + QStringLiteral(" was left alone: its rating in OneLibrary changed on the stick "
                                                     "after you chose this, and OneLibrary now has 2 stars.")
                              + again));
        assert(oneLibraryRating().rating == 2 && "OneLibrary's own rating is kept");
        assert(pdbRating() == (remembered ? std::optional<int>(4) : std::nullopt)
               && "export.pdb is left as it was, so the two halves agree");
        break;
    case RatingSince::Same: {
        assert(!notes.contains(QStringLiteral("left alone")));
        assert(oneLibraryRating().rating == 3);
        assert(pdbRating() == 3);
        // Undo Last Save takes back both halves.
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->undoLastSave();
        assert(QTest::qWaitFor([&] { return !finished.isEmpty(); }, 120000) && "undo ends");
        seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(stickRoot);
        std::cout << "  after Undo Last Save: OneLibrary "
                  << (oneLibraryRating().rating ? std::to_string(*oneLibraryRating().rating) : "NULL") << ", export.pdb "
                  << (pdbRating() ? std::to_string(*pdbRating()) : "none") << "\n";
        assert(oneLibraryRating().rating == 0 && "Undo puts OneLibrary's rating back");
        assert(!pdbRating() && "and export.pdb's");
        break;
    }
    case RatingSince::Unreadable:
        assert(notes.contains(title + QStringLiteral(" was left alone: its rating in OneLibrary could not be read "
                                                     "again at Save, so Seabass cannot tell what changed on the "
                                                     "stick.")
                              + again));
        assert(!oneLibraryRating().readable && "the value is left as it was");
        assert(!pdbRating());
        break;
    case RatingSince::UnreadableBefore:
        assert(notes.contains(title + QStringLiteral(" was left alone: OneLibrary holds a rating for it that Seabass "
                                                     "cannot read. To change it, set the rating in rekordbox and "
                                                     "export to this stick again.")));
        assert(!notes.contains(again) && "choosing anew cannot help a rating that was unreadable all along");
        assert(!oneLibraryRating().readable && "the value is left as it was");
        assert(!pdbRating());
        break;
    case RatingSince::NoOneLibrary:
        assert(!notes.contains(QStringLiteral("left alone")));
        assert(!fs::exists(stick.pioneer / "rekordbox" / "exportLibrary.db"));
        assert(pdbRating() == 3);
        break;
    case RatingSince::NullToZero:
    case RatingSince::KnownBefore:
        assert(!notes.contains(QStringLiteral("left alone")));
        assert(oneLibraryRating().rating == 3);
        assert(pdbRating() == 3);
        break;
    case RatingSince::ListedTwice:
        assert(!notes.contains(QStringLiteral("left alone")));
        assert(oneLibraryRows().size() == 2 && everyRowHas(3) && "both rows of the file take the rating");
        assert(pdbRating() == 3);
        break;
    case RatingSince::RowAdded:
        assert(notes.contains(title + QStringLiteral(" was left alone: OneLibrary lists it in other rows than when "
                                                     "you chose this, so Seabass cannot tell whether its rating "
                                                     "there changed.")
                              + again));
        assert(!notes.contains(QStringLiteral("its rating in OneLibrary changed")));
        assert(oneLibraryRows().size() == 2 && everyRowHas(0) && "neither row is written");
        assert(!pdbRating());
        break;
    case RatingSince::Disagree:
        assert(!notes.contains(QStringLiteral("left alone")));
        assert(oneLibraryRows().size() == 2 && everyRowHas(3) && "ticked, both rows take the rating");
        assert(pdbRating() == 3);
        break;
    case RatingSince::RowGone:
        assert(notes.contains(title + QStringLiteral(" was left alone: OneLibrary no longer lists it, and did when "
                                                     "you chose this.")
                              + again));
        assert(oneLibraryRows().empty());
        assert(!pdbRating());
        break;
    case RatingSince::RowsNew:
        assert(notes.contains(title + QStringLiteral(" was left alone: OneLibrary lists it now, and did not when you "
                                                     "chose this.")
                              + again));
        assert(oneLibraryRating().rating == 0 && "the row it lists now is not written");
        assert(!pdbRating());
        break;
    case RatingSince::NoRatingColumn:
    case RatingSince::TwoSpellings:
        // Ticked anyway: left alone in both halves, and said as the row
        // said it, not "choose anew".
        assert(notes.contains(
            title
            + (since == RatingSince::NoRatingColumn
                   ? QStringLiteral(" was left alone: OneLibrary on this stick keeps no ratings.")
                   : QStringLiteral(" was left alone: OneLibrary lists it under two other spellings of its file name, "
                                    "so Seabass cannot tell which rating is its."))
            + QStringLiteral(" To change it, set the rating in rekordbox and export to this stick again.")));
        assert(!notes.contains(again) && "choosing anew cannot help a rating that can never be read");
        assert(!notes.contains(QStringLiteral("could not be read again at Save")));
        assert(!pdbRating() && "export.pdb is left as it was");
        break;
    case RatingSince::Offered:
        assert(false && "Offered ends before Save");
        break;
    case RatingSince::PdbFails:
        {
            const QString said = QStringLiteral("Could not write export.pdb for the restored rating of \"%1\". ").arg(title);
            const qsizetype at = error.indexOf(said);
            assert(at >= 0 && "which file and which track");
            assert(error.mid(at + said.size()).trimmed().size() > 10 && "and why");
        }
        {
            // OneLibrary took the rating before export.pdb refused it: the
            // save's log on the stick says so.
            std::ifstream in(seabass::infrastructure::paths::stickOperationLog(stick.root));
            const std::string log((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            assert(log.find("OneLibrary rating written as read for \"" + track.title + "\"") != std::string::npos
                   && "OneLibrary had been written when export.pdb failed");
        }
        assert(oneLibraryRating().rating == 0 && "the rollback puts OneLibrary's rating back");
        assert(!pdbRating() && "export.pdb is as it was");
        fs::remove_all(inTheWay);
        break;
    }
    // Left alone, the rating is still to do: the page offers it again, and
    // names OneLibrary's rating where it is neither side's.
    if (since == RatingSince::Changed || since == RatingSince::Unreadable || since == RatingSince::RowAdded
        || since == RatingSince::UnreadableBefore) {
        const int row = ratingRowOf(Section::RestoresToRekordbox);
        assert(row >= 0 && "the record does not count the rating as written");
        if (since == RatingSince::Unreadable || since == RatingSince::UnreadableBefore) {
            // Unreadable now, at this scan: said, and not ticked.
            const auto &shown = rowsOf(controller)[static_cast<std::size_t>(row)];
            assert(shown.header.reasonText.find(unreadableRemark) != std::string::npos);
            assert(!shown.included && "a rating the save leaves alone is not ticked");
        }
        if (since == RatingSince::Changed) {
            const auto &shown = rowsOf(controller)[static_cast<std::size_t>(row)];
            assert(shown.header.reasonText.find("OneLibrary has 2 stars: ticking this row writes 3 stars over it.") != std::string::npos);
            assert(!shown.included && "the next Save does not take OneLibrary's new rating as given");
        }
    }
    if (remembered) {
        // The answer went with the rating it was given for: not recorded,
        // so the page asks again rather than restoring Engine's by itself.
        const auto record = *testing::readBaseline(stick);
        assert(record.declined.count(ratingKey) == 0 && "an answer left alone is not remembered");
        assert(ratingConflictRow() >= 0 && "the page asks again");
        assert(ratingRowOf(Section::RestoresToRekordbox) < 0);
    }
    std::cout << "case 18 (#440: a rating onto rekordbox, OneLibrary's " << name << ") OK\n";
}

// 21. Genre (#368): at the first Sync the differing genres are one question,
//     nothing ticked; answered with rekordbox's, the genre goes into Engine,
//     the save reports it and the record's companion holds it; Engine's own
//     change after that is kept, never ticked back.
void testGenreSync(const fs::path &fixture)
{
    namespace d = seabass::domain;
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_genre");
    testing::levelImportCounter(stick);
    const std::string root = testing::stickRootOf(stick);
    const auto rekordbox = seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readTracks();
    seabass::infrastructure::engine::LibdjinteropEngineReader engineReader(stick.engineUtf8());
    const auto engine = engineReader.readTracks();
    std::map<std::string, int> engineRowsAt;
    for (const auto &e : engine) {
        ++engineRowsAt[e.filePath];
    }
    // Both rekordbox libraries must give the genre for the record to hold
    // it: the fixture's OneLibrary gets export.pdb's.
    std::map<std::string, std::vector<std::string>> oneLibraryIds;
    for (const auto &o : seabass::infrastructure::onelibrary::OneLibraryReader(
             pathToUtf8(stick.pioneer), seabass::infrastructure::ReadFor::Writing).readTracks()) {
        oneLibraryIds[seabass::gui::baselinePathKey(seabass::gui::baselineStickRelativePath(root, o.filePath))]
            .push_back(o.sourceId);
    }
    std::string pathKey, relative, genre, engineId, oneLibraryId;
    std::string staleId;  // a second track, whose Engine genre changes after staging
    for (const auto &[r, e] : seabass::application::engineUpdatePairs(rekordbox, engine)) {
        const std::string rel = seabass::gui::baselineStickRelativePath(root, r->filePath);
        const auto ids = oneLibraryIds.find(seabass::gui::baselinePathKey(rel));
        if (!r->genre.empty() && r->genre.find('\'') == std::string::npos && engineRowsAt[e->filePath] == 1
            && ids != oneLibraryIds.end() && ids->second.size() == 1) {
            if (!pathKey.empty()) {
                staleId = e->sourceId;
                break;
            }
            relative = rel;
            pathKey = seabass::gui::baselinePathKey(relative);
            genre = r->genre;
            engineId = e->sourceId;
            oneLibraryId = ids->second.front();
        }
    }
    assert(!pathKey.empty() && !staleId.empty() && "the fixture has two paired tracks with a genre in rekordbox");
    {
        namespace ol = seabass::infrastructure::onelibrary;
        const std::string file = pathToUtf8(stick.pioneer / "rekordbox" / "exportLibrary.db");
        ol::SqlCipherLibrary lib;
        ol::SqlCipherDb db(lib, file, false);
        db.exec(ol::oneLibraryKeyPragma(file));
        db.exec("INSERT INTO genre (genre_id, name) SELECT coalesce(max(genre_id), 0) + 1, '" + genre + "' FROM genre;");
        db.exec("UPDATE content SET genre_id = (SELECT max(genre_id) FROM genre) WHERE content_id = " + oneLibraryId
                + ";");
    }
    const auto engineGenre = [&](const std::string &id) {
        const auto rows = testing::sqlRows(stick.db, "SELECT genre FROM Track WHERE id = " + id + ";");
        assert(rows.size() == 1);
        return rows[0][0];
    };
    const auto setEngineGenre = [&](const std::string &id, const std::string &value) {
        const bool set = testing::sqlExec(stick.db, "UPDATE Track SET genre = '" + value + "' WHERE id = " + id + ";");
        assert(set);
        (void)set;
    };
    setEngineGenre(engineId, "Engine Genre Before");
    setEngineGenre(staleId, "Engine Genre Before");
    const std::string itemKey = d::genreItemKey(pathKey);

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    const auto findRow = [&](const std::string &key) {
        const auto &rows = rowsOf(controller);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].header.key == key) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const int question = findRow(d::UnrecordedGenresItemKey);
    assert(question >= 0 && "one question for the genres nothing recorded");
    {
        const Row &row = rowsOf(controller)[static_cast<std::size_t>(question)];
        assert(row.section == Section::Conflicts && row.conflict && !row.included && !row.header.checkedByDefault);
    }
    for (const auto &row : rowsOf(controller)) {
        if (row.section == Section::MetadataToEngine) {
            assert(row.kind != QStringLiteral("genre") && "nothing ticked beforehand");
        }
    }
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine", "restoresToRekordbox"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    assert(controller.checkedCount() == 0);
    controller.resolveConflict(question, true);
    int answers = 0;
    bool ours = false;
    for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
        const Row &row = rowsOf(controller)[i];
        if (row.fromConflictUid < 0) {
            continue;
        }
        assert(row.section == Section::MetadataToEngine && row.kind == QStringLiteral("genre"));
        ++answers;
        const auto *edit = row.edit ? std::get_if<d::MetadataEdit>(&*row.edit) : nullptr;
        assert(edit && edit->field == d::MetadataEdit::Field::Genre);
        assert(row.header.key == d::genreItemKey(edit->pathKey) && "an answer row carries its track's own key");
        ours = ours || edit->pathKey == pathKey;
        if (!row.included) {
            controller.setIncluded(static_cast<int>(i), true);  // its section was switched off above
        }
    }
    assert(answers >= 1 && ours && "every track of the question, ours among them");
    assert(controller.checkedCount() == answers);
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    bool described = false;
    for (const auto &line : session->pendingDescriptions()) {
        described = described || line.contains(QStringLiteral("Set the genre of"));
    }
    assert(described);
    // Set on the player between choosing and saving: never written over.
    setEngineGenre(staleId, "Changed After Staging");
    const QVariantMap summary = saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) {
        s->save();
    });
    if (!summary.value("error").toString().isEmpty() || !summary.value("warning").toString().isEmpty()) {
        std::cerr << summary.value("error").toString().toStdString() << " / "
                  << summary.value("warning").toString().toStdString() << "\n";
    }
    assert(summary.value("error").toString().isEmpty() && summary.value("warning").toString().isEmpty());
    assert(summary.value("leftAlone").toInt() == 1 && summary.value("written").toInt() == answers - 1);
    assert(summary.value("notes").toString().contains(QStringLiteral("was left alone: it changed in Engine DJ after you chose this")));
    assert(engineGenre(engineId) == genre && "rekordbox's genre, as it spells it, in Engine");
    assert(engineGenre(staleId) == "Changed After Staging" && "a genre set since the page read it is left alone");
    const auto recorded = seabass::infrastructure::local::recordedGenres(
        seabass::infrastructure::local::readRekordboxBaselineMore(pathFromUtf8(root)));
    assert(recorded.genreOf(pathKey, relative) == std::optional<std::string>(genre) && "the companion holds it");
    assert(findRow(itemKey) < 0 && "in step after the save");
    {
        // Asked again for the one left alone, alone: it was never written, so
        // never recorded.
        const int again = findRow(d::UnrecordedGenresItemKey);
        assert(again >= 0);
        const Row &row = rowsOf(controller)[static_cast<std::size_t>(again)];
        assert(row.conflict && !row.included && row.conflict->rekordboxChoice.size() == 1);
        const auto *edit = std::get_if<d::MetadataEdit>(&row.conflict->rekordboxChoice.front());
        assert(edit && edit->engine.sourceId == staleId);
        // Changed on the stick since it was chosen (#425): marked, and
        // "rekordbox for all" leaves it for the DJ to look at.
        assert(row.changedSinceChosen && "the left-alone genre's mark reaches the question");
        controller.resolveAllConflicts(true);
        const Row &after = rowsOf(controller)[static_cast<std::size_t>(findRow(d::UnrecordedGenresItemKey))];
        assert(after.resolvedSide.isEmpty() && "rekordbox for all skips a genre changed since");
    }

    // The player changes it: Engine's own, kept and shown, never ticked.
    setEngineGenre(engineId, "Set On The Player");
    analyze(controller, stick);
    const int own = findRow(itemKey);
    assert(own >= 0);
    {
        const Row &row = rowsOf(controller)[static_cast<std::size_t>(own)];
        assert(!RekordboxExportSyncListModel::writable(row.section) && !row.conflict
               && row.header.reason == d::EngineUpdateReason::EngineOwn);
    }
    std::cout << "case 21 (#368: the first Sync's genres one question, answered into Engine and recorded; "
              << answers << " track(s), one set on the player since left alone; Engine's own change kept) OK\n";
}

// 22. Genre (#368): the one question answered with Engine's side writes
//     nothing and is not asked again; a genre changed since brings it back.
void testGenreKeptEngine(const fs::path &fixture)
{
    namespace d = seabass::domain;
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_genre_kept");
    testing::levelImportCounter(stick);
    const auto genres = [&] { return testing::sqlRows(stick.db, "SELECT id, genre FROM Track ORDER BY id;"); };
    const auto before = genres();
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    const auto findRow = [&](const std::string &key) {
        const auto &rows = rowsOf(controller);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].header.key == key) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const int question = findRow(d::UnrecordedGenresItemKey);
    assert(question >= 0);
    std::string engineId;
    for (const auto &edit : rowsOf(controller)[static_cast<std::size_t>(question)].conflict->rekordboxChoice) {
        engineId = std::get<d::MetadataEdit>(edit).engine.sourceId;
    }
    // The question's row is no one track's: its own title, no track, and
    // one line a track in its details, naming it.
    {
        const QModelIndex at = controller.rows()->index(question);
        const QString title = at.data(RekordboxExportSyncListModel::TitleRole).toString();
        const QStringList lines = at.data(RekordboxExportSyncListModel::DetailsRole).toStringList();
        std::cout << "  question row: \"" << title.toStdString() << "\", " << lines.size() << " detail lines, e.g. \""
                  << (lines.size() > 3 ? lines[3].toStdString() : std::string()) << "\"\n";
        assert(title == QStringLiteral("Genres of 12 tracks"));
        assert(!at.data(RekordboxExportSyncListModel::HasTrackRole).toBool());
        assert(at.data(RekordboxExportSyncListModel::ArtistRole).toString().isEmpty());
        int trackLines = 0;
        for (const QString &line : lines) {
            assert(!line.contains(QStringLiteral("Sets Engine's genre")) && "no field list repeated per track");
            trackLines += line.startsWith(QStringLiteral("  ")) && line.contains(QStringLiteral(": was ")) ? 1 : 0;
        }
        assert(trackLines == 12 && "one line a track");
    }
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine", "restoresToRekordbox"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    // rekordbox's side first: one row a track, each under its own key, so
    // unticking one leaves the rest ticked.
    controller.resolveConflict(question, true);
    std::vector<int> answers;
    for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
        const Row &row = rowsOf(controller)[i];
        if (row.fromConflictUid >= 0 && row.edit && std::get_if<d::MetadataEdit>(&*row.edit)
            && std::get<d::MetadataEdit>(*row.edit).field == d::MetadataEdit::Field::Genre) {
            answers.push_back(static_cast<int>(i));
        }
    }
    assert(answers.size() == 12);
    for (int i : answers) {
        const Row &row = rowsOf(controller)[static_cast<std::size_t>(i)];
        assert(row.header.key == d::genreItemKey(std::get<d::MetadataEdit>(*row.edit).pathKey));
        if (!row.included) {
            controller.setIncluded(i, true);
        }
    }
    controller.setIncluded(answers.front(), false);
    int stillTicked = 0;
    for (int i : answers) {
        stillTicked += rowsOf(controller)[static_cast<std::size_t>(i)].included ? 1 : 0;
    }
    std::cout << "  unticked one answer: " << stillTicked << " of " << answers.size() << " still ticked\n";
    assert(stillTicked == 11 && "one track unticked, the rest stay");
    controller.resolveConflict(findRow(d::UnrecordedGenresItemKey), false);
    assert(controller.checkedCount() == 0);
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    const QVariantMap summary = saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) {
        s->save();
    });
    assert(summary.value("error").toString().isEmpty());
    assert(genres() == before && "Engine's genres kept, nothing written");
    assert(controller.hasBaseline());
    assert(findRow(d::UnrecordedGenresItemKey) < 0 && "Engine's side, remembered: not asked again");
    const bool set = testing::sqlExec(stick.db, "UPDATE Track SET genre = 'Changed Since' WHERE id = " + engineId + ";");
    assert(set);
    (void)set;
    analyze(controller, stick);
    const int back = findRow(d::UnrecordedGenresItemKey);
    assert(back >= 0 && "a genre changed since asks again");
    const auto &again = rowsOf(controller)[static_cast<std::size_t>(back)].conflict->rekordboxChoice;
    std::cout << "  asked again about " << again.size() << " track(s)\n";
    assert(again.size() == 1 && std::get<d::MetadataEdit>(again.front()).engine.sourceId == engineId
           && "only the track whose genre changed: the other declines hold");
    std::cout << "case 22 (#368: the genre question answered with Engine's side writes nothing, is not asked again, "
                 "and comes back for the one track whose genre changed; its answers are one a track) OK\n";
}

// An answer row of the one genre question (#368), by its edit.
bool isGenreAnswer(const Row &row)
{
    const auto *m = row.edit ? std::get_if<seabass::domain::MetadataEdit>(&*row.edit) : nullptr;
    return m && m->field == seabass::domain::MetadataEdit::Field::Genre;
}

// 23. Genre (#368) and Seabass's analysis (#236): a track the page brings in
//     only through the genre question is not a track the save writes for
//     analysis. Answered or not, its analysis is not compared, not asked
//     about, not counted as replaced, and not written.
void testGenreLeavesAnalysisAlone(const fs::path &fixture)
{
    namespace d = seabass::domain;
    using seabass::application::SyncAnalysisPolicy;
    SyncAnalysisPolicy::reset();
    SyncAnalysisPolicy::set(true, true);
    SyncAnalysisPolicy::setExperimentalEnabled(true);
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_genre_analysis");
    testing::levelImportCounter(stick);
    const fs::path root = stick.root;
    const std::string engine = stick.engineUtf8();
    const std::string pioneer = pathToUtf8(stick.pioneer);
    // Every Engine track with a grid down as Seabass's, its analysis
    // replaced by an export since (the QML page test's planted ledger).
    {
        const auto keyOf = [&](const std::string &filePath) {
            return seabass::application::normalizedPathKey(
                pathToUtf8(pathFromUtf8(filePath).lexically_normal().lexically_relative(root.lexically_normal())));
        };
        std::map<std::string, d::Track> rekordboxByName;
        for (auto &track : seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll()) {
            if (!track.filePath.empty()) {
                rekordboxByName.emplace(pathToUtf8(pathFromUtf8(track.filePath).filename()), std::move(track));
            }
        }
        seabass::infrastructure::local::AnalysisLedger ledger;
        seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer(engine);
        for (const auto &track : seabass::infrastructure::engine::LibdjinteropEngineReader(engine).readAll()) {
            if (track.filePath.empty()) {
                continue;
            }
            const auto r = rekordboxByName.find(pathToUtf8(pathFromUtf8(track.filePath).filename()));
            std::string grid = writer.gridFingerprintOf(track.sourceId);
            if (grid.empty() && r != rekordboxByName.end()) {
                const auto beats = seabass::infrastructure::rekordbox::readBeatGrid(pioneer, r->second.sourceId);
                const double seconds = r->second.durationSeconds > 0 ? r->second.durationSeconds : track.durationSeconds;
                if (beats.size() >= 2 && seconds > 0) {
                    seabass::application::BeatGridWriteOptions write;
                    write.unanalysed = seabass::application::UnanalysedRowGrid::Fill;
                    write.fileSampleRateHz = 44100.0;
                    write.fileDurationMs = seconds * 1000.0;
                    const auto written = writer.writeBeatGrid(track.sourceId, beats, write);
                    if (written.outcome == seabass::application::BeatGridWriteResult::Outcome::Written) {
                        grid = written.gridFingerprint;
                    }
                }
            }
            if (grid.empty()) {
                continue;
            }
            seabass::infrastructure::local::AnalysisLedgerEntry e;
            e.pathKey = r != rekordboxByName.end() ? keyOf(r->second.filePath) : keyOf(track.filePath);
            e.fileSize = 1000;
            e.fileMtimeUnix = 1764160000;
            e.libraryVersion = "0.4.0";
            e.tempoMin = "70.00";
            e.tempoMax = "180.00";
            e.analysedAtUnix = 1764163600;
            e.rekordboxGrid = std::string(64, 'a');
            e.engineGrid = grid;
            ledger[e.pathKey] = e;
        }
        std::string error;
        const bool planted =
            seabass::infrastructure::local::writeAnalysisLedger(root, ledger, [](const std::string &) {}, &error);
        assert(planted && !ledger.empty());
        (void)planted;
    }

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    const auto findRow = [&](const std::string &key) {
        const auto &rows = rowsOf(controller);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].header.key == key) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const int question = findRow(d::UnrecordedGenresItemKey);
    assert(question >= 0);
    // The tracks the genre question names, and those of them nothing else
    // on the page brings in (no other row, no other question).
    std::map<std::string, std::string> genreTracks;  // pathKey -> Engine id
    for (const auto &edit : rowsOf(controller)[static_cast<std::size_t>(question)].conflict->rekordboxChoice) {
        const auto &m = std::get<d::MetadataEdit>(edit);
        genreTracks[m.pathKey] = m.engine.sourceId;
    }
    std::set<std::string> otherwise;
    const auto note = [&](const d::EngineUpdateEdit &edit) {
        if (const auto *m = std::get_if<d::MetadataEdit>(&edit); m && m->field != d::MetadataEdit::Field::Genre) {
            otherwise.insert(m->pathKey);
        } else if (const auto *c = std::get_if<d::CueEdit>(&edit)) {
            otherwise.insert(c->pathKey);
        }
    };
    for (const auto &row : rowsOf(controller)) {
        if (row.edit) {
            note(*row.edit);
        }
        for (const auto *conflict : RekordboxExportSyncListModel::conflictsOf(row)) {
            if (conflict->header.reason == d::EngineUpdateReason::AnalysisDiffers) {
                continue;
            }
            for (const auto &edit : conflict->rekordboxChoice) {
                note(edit);
            }
            for (const auto &edit : conflict->engineChoice) {
                note(edit);
            }
        }
    }
    std::map<std::string, std::string> genreOnly;
    for (const auto &[key, id] : genreTracks) {
        if (!otherwise.count(key)) {
            genreOnly.emplace(key, id);
        }
    }
    assert(!genreOnly.empty() && "the fixture has tracks only the genre question brings in");
    int analysisAsked = 0;
    for (const auto &row : rowsOf(controller)) {
        for (const auto *conflict : RekordboxExportSyncListModel::conflictsOf(row)) {
            if (conflict->header.reason == d::EngineUpdateReason::AnalysisDiffers && genreOnly.count(conflict->pathKey)) {
                ++analysisAsked;
            }
        }
    }
    const std::string intro = controller.introText().toStdString();
    std::cout << "  genre question: " << genreTracks.size() << " tracks, " << genreOnly.size()
              << " brought in by it alone; analysis questions on those: " << analysisAsked << "\n  intro: " << intro
              << "\n";
    assert(analysisAsked == 0 && "no analysis question raised by a genre question");
    assert(intro.find("17 tracks Seabass analysed have had their analysis replaced") != std::string::npos
           && "the genre question's tracks are not counted as replaced");

    // rekordbox's side: the genres go in, the analysis stays.
    std::map<std::string, std::string> gridsBefore;
    const auto waveformOf = [&](const std::string &id) {
        const auto rows = testing::sqlRows(stick.db, "SELECT hex(overviewWaveFormData) || ':' || hex(trackData) "
                                                     "FROM PerformanceData WHERE "
                                                     "trackId = " + id + ";");
        return rows.empty() ? std::string() : rows[0][0];
    };
    std::map<std::string, std::string> waveformsBefore;
    {
        seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer(engine);
        for (const auto &[key, id] : genreOnly) {
            gridsBefore[key] = writer.gridFingerprintOf(id);
        }
    }
    for (const auto &[key, id] : genreOnly) {
        waveformsBefore[key] = waveformOf(id);
    }
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine", "restoresToRekordbox"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    controller.resolveConflict(question, true);
    for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
        const Row &row = rowsOf(controller)[i];
        if (row.fromConflictUid >= 0 && isGenreAnswer(row) && !row.included) {
            controller.setIncluded(static_cast<int>(i), true);
        }
    }
    seabass::testing::stageLeavingOut(controller);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    const QVariantMap summary = saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) {
        s->save();
    });
    assert(summary.value("error").toString().isEmpty());
    int gridsChanged = 0;
    int genresWritten = 0;
    {
        seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer(engine);
        for (const auto &[key, id] : genreOnly) {
            gridsChanged += writer.gridFingerprintOf(id) != gridsBefore[key] ? 1 : 0;
        }
    }
    int waveformsChanged = 0;
    for (const auto &[key, id] : genreOnly) {
        waveformsChanged += waveformOf(id) != waveformsBefore[key] ? 1 : 0;
    }
    for (const auto &[key, id] : genreOnly) {
        const auto rows = testing::sqlRows(stick.db, "SELECT genre FROM Track WHERE id = " + id + ";");
        genresWritten += rows.size() == 1 && rows[0][0] != "<null>" ? 1 : 0;
    }
    std::cout << "  rekordbox's side saved: " << genresWritten << " genres in, " << gridsChanged
              << " grids and " << waveformsChanged << " waveforms of those tracks changed\n";
    assert(genresWritten == static_cast<int>(genreOnly.size()));
    assert(gridsChanged == 0 && "a genre written replaces no analysis");
    assert(waveformsChanged == 0 && "nor a waveform");

    // Copying switched off: the genres bring no track into "the analysis
    // of N tracks was not copied" either.
    SyncAnalysisPolicy::set(false, false);
    {
        const auto off = testing::makeEngineChangeStick(fixture, "export_sync_genre_analysis_off");
        testing::levelImportCounter(off);
        RekordboxExportSyncController page;
        analyze(page, off);
        assert(page.errorMessage().isEmpty());
        int at = -1;
        for (std::size_t i = 0; i < rowsOf(page).size(); ++i) {
            if (rowsOf(page)[i].header.key == d::UnrecordedGenresItemKey) {
                at = static_cast<int>(i);
            }
        }
        assert(at >= 0);
        for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                    "cuesToEngine", "restoresToRekordbox"}) {
            page.setSectionIncluded(QString::fromLatin1(section), false);
        }
        page.resolveConflict(at, true);
        for (std::size_t i = 0; i < rowsOf(page).size(); ++i) {
            const Row &row = rowsOf(page)[i];
            if (row.fromConflictUid >= 0 && isGenreAnswer(row) && !row.included) {
                page.setIncluded(static_cast<int>(i), true);
            }
        }
        seabass::testing::stageLeavingOut(page);
        assert(page.errorMessage().isEmpty());
        std::cout << "  copying off: \"" << page.analysisOffNote().toStdString() << "\"\n";
        assert(page.analysisOffNote().isEmpty() && "a genre is no analysis left uncopied");
        sessionOf(off)->discard();
    }
    SyncAnalysisPolicy::reset();
    std::cout << "case 23 (#368: tracks only the genre question brings in leave Seabass's analysis alone, answered "
                 "or not) OK\n";
}

// 25. The analysis moved to the folder a track's path gives (#551 review):
//     the record follows it to its new name, and Sync after rekordbox
//     Export offers nothing it did not offer before the move.
void testAnalysisFolderMoveKeepsTheRecord(const fs::path &fixture)
{
    namespace d = seabass::domain;
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_analysis_folder");
    testing::levelImportCounter(stick);
    const std::string rootText = pathToUtf8(stick.root);
    const auto tracks = seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll();
    const auto tree = seabass::infrastructure::rekordbox::rekordboxPlaylistTree(pathToUtf8(stick.pioneer));
    const auto baseline = d::baselineFrom(
        tracks, tree, testing::FixtureSequence,
        [&](const std::string &p) { return seabass::application::stickRelativePathOf(p, rootText); },
        [](const std::string &p) { return seabass::application::normalizedPathKey(p); });
    testing::plantBaseline(stick, baseline);

    // A track of the record whose analysis is in another path's folder.
    const auto misplaced = seabass::gui::findMisplacedAnalysis(
        rootText, tracks, seabass::infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll(), {});
    const seabass::gui::MisplacedAnalysis *one = nullptr;
    for (const auto &entry : misplaced) {
        if (!one && entry.rekordbox && entry.oneLibrary && fs::exists(stick.root / pathFromUtf8(entry.dat.substr(1)))) {
            one = &entry;
        }
    }
    assert(one && "the fixture has a track whose analysis is in another path's folder");
    const std::string pathKey = seabass::application::normalizedPathKey(one->trackPath.substr(1));
    const d::BaselineTrack *recorded = baseline.findTrack(pathKey);
    if (!recorded) {
        std::cerr << "FAILED: case 25: the record has no row for " << one->trackPath << "\n";
        std::exit(1);
    }
    assert(recorded->analysisFile == one->dat);

    const auto offered = [&]() {
        seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(testing::stickRootOf(stick));
        RekordboxExportSyncController controller;
        analyze(controller, stick);
        assert(controller.errorMessage().isEmpty());
        std::set<std::string> keys;
        for (const Row &row : rowsOf(controller)) {
            keys.insert(row.header.key);
        }
        return keys;
    };
    const std::set<std::string> before = offered();

    seabass::gui::AnalysisFolderFix fix;
    fix.trackPath = one->trackPath;
    fix.oldDat = one->dat;
    fix.rekordbox = true;
    fix.oneLibrary = true;
    fix.name = QStringLiteral("the track");
    const auto change = std::make_shared<seabass::gui::FixAnalysisFolderChange>(seabass::gui::pathToQString(stick.pioneer),
                                                                               std::vector{fix});
    const seabass::gui::SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
    if (!saved.error.isEmpty() || change->unitsWritten() != 1) {
        std::cerr << "FAILED: case 25: the move: " << saved.error.toStdString() << "\n";
        std::exit(1);
    }
    std::string now;
    for (const auto &row : seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
        if (seabass::application::normalizedPathKey(seabass::application::stickRelativePathOf(row.filePath, rootText)) == pathKey) {
            now = row.analysisFile;
        }
    }
    assert(!now.empty() && now != one->dat);
    const auto record = testing::readBaseline(stick);
    const d::BaselineTrack *after = record ? record->findTrack(pathKey) : nullptr;
    std::cout << "  record names " << (after ? after->analysisFile : std::string("(no row)")) << ", export.pdb " << now << "\n";
    if (!after || after->analysisFile != now) {
        std::cerr << "FAILED: case 25: the record does not follow the analysis to its new name\n";
        std::exit(1);
    }
    const std::set<std::string> afterKeys = offered();
    if (afterKeys != before) {
        for (const auto &key : afterKeys) {
            if (!before.contains(key)) {
                std::cerr << "  offered after the move only: " << key << "\n";
            }
        }
        std::cerr << "FAILED: case 25: Sync offers something new after the move\n";
        std::exit(1);
    }
    std::cout << "case 25 (the analysis moved: the record follows, Sync offers nothing new) OK\n";
}

// 24. Genre (#368): the one genre question left open is nothing to sync.
//     A record level with both libraries but for that question (no
//     companion: every differing genre unrecorded), an export since that
//     changes nothing: a save moves the record on to it ("Engine has all
//     of the export").
void testOpenGenreQuestionLetsTheRecordMoveOn(const fs::path &fixture)
{
    namespace d = seabass::domain;
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_genre_open");
    testing::levelImportCounter(stick);
    const fs::path root = stick.root;
    const std::string rootText = pathToUtf8(root);
    const auto tracks = seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll();
    const auto tree = seabass::infrastructure::rekordbox::rekordboxPlaylistTree(pathToUtf8(stick.pioneer));
    auto baseline = d::baselineFrom(
        tracks, tree, testing::FixtureSequence,
        [&](const std::string &p) { return seabass::application::stickRelativePathOf(p, rootText); },
        [](const std::string &p) { return seabass::application::normalizedPathKey(p); });
    std::optional<d::MetadataEdit> one;
    {
        auto facts = seabass::infrastructure::local::readEngineUpdateStickFacts(pathToUtf8(stick.pioneer),
                                                                               stick.engineUtf8());
        facts.baseline = baseline;
        const auto plan = d::EngineUpdatePlanner::plan(seabass::application::buildEngineUpdateInput(
            tracks, seabass::infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readTracks(),
            std::move(facts)));
        // The fixture's playlist paths rekordbox spells twice, answered as
        // a save of the page leaves them.
        for (const auto &conflict : plan.conflicts) {
            if (conflict.header.key == d::UnrecordedGenresItemKey) {
                one = std::get<d::MetadataEdit>(conflict.rekordboxChoice.front());
            } else if (conflict.header.key.rfind("cue:", 0) != 0) {
                baseline.declined[conflict.header.key] = conflict.header.rekordboxState;
            }
        }
    }
    assert(one && "the genre question is open");
    testing::plantBaseline(stick, baseline);
    // An export that changes nothing: only its sequence moves.
    {
        std::fstream pdb(stick.pioneer / "rekordbox" / "export.pdb", std::ios::binary | std::ios::in | std::ios::out);
        assert(pdb);
        const std::uint32_t sequence = testing::FixtureSequence + 1;
        pdb.seekp(5 * sizeof(std::uint32_t));
        const unsigned char bytes[4] = {static_cast<unsigned char>(sequence), static_cast<unsigned char>(sequence >> 8),
                                        static_cast<unsigned char>(sequence >> 16),
                                        static_cast<unsigned char>(sequence >> 24)};
        pdb.write(reinterpret_cast<const char *>(bytes), 4);
    }
    // One genre written, as Sync stages it; the rest of the question stays
    // open.
    d::MetadataRestoreProposal proposal;
    proposal.stickTrack = one->engine;
    proposal.genreOffered = true;
    proposal.genre = one->genre;
    const auto change = std::make_shared<seabass::gui::RestoreMetadataChange>(
        QStringLiteral("engine"), stick.enginePath(), QString::fromStdString(one->engine.sourceId), proposal);
    const seabass::gui::SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
    assert(saved.error.isEmpty());
    const auto record = testing::readBaseline(stick);
    assert(record);
    std::cout << "  record at " << record->pdbSequence << " after the export at " << testing::FixtureSequence + 1
              << "\n";
    assert(record->pdbSequence == testing::FixtureSequence + 1 && "Engine has all of the export: the record moves on");

    // A record that could not say who changed what, level but for the
    // question: a save of the page leaves only the question open, and the
    // record knows again (RekordboxBaseline::authorUnknown).
    {
        auto unsure = *record;
        unsure.authorUnknown = true;
        testing::plantBaseline(stick, unsure);
        // The My Tags are open too (#369): their list does not read.
        const fs::path marks = seabass::infrastructure::paths::stickEngineMyTags(root);
        fs::create_directories(marks.parent_path());
        std::ofstream(marks, std::ios::binary) << "something else\n";
        seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(testing::stickRootOf(stick));
        RekordboxExportSyncController controller;
        analyze(controller, stick);
        assert(controller.errorMessage().isEmpty());
        assert(std::any_of(rowsOf(controller).begin(), rowsOf(controller).end(), [](const Row &row) {
            return row.section == Section::Conflicts && d::isTagItemKey(row.header.key);
        }) && "the My Tags are open");
        int asked = -1;
        for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
            const Row &row = rowsOf(controller)[i];
            if (row.conflict && row.header.key == d::UnrecordedGenresItemKey) {
                asked = static_cast<int>(i);
            }
        }
        assert(asked >= 0 && "the genre question is still open");
        // Answered with rekordbox's side and every answer unticked again:
        // as open as before, under the tracks' own keys.
        controller.resolveConflict(asked, true);
        int unticked = 0;
        for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
            const Row &row = rowsOf(controller)[i];
            if (row.fromConflictUid >= 0 && isGenreAnswer(row)) {
                if (row.included) {
                    controller.setIncluded(static_cast<int>(i), false);
                }
                ++unticked;
            }
        }
        assert(unticked > 0);
        seabass::testing::stageLeavingOut(controller);
        assert(controller.errorMessage().isEmpty());
        const QVariantMap summary = saveAndWait(sessionOf(stick), controller,
                                                [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
        assert(summary.value("error").toString().isEmpty());
        const auto after = testing::readBaseline(stick);
        assert(after);
        std::cout << "  page save: authorUnknown " << after->authorUnknown << "\n";
        assert(!after->authorUnknown && "the open genre question and the My Tags leave nothing open");
    }
    std::cout << "case 24 (#368: the genre question left open is nothing to sync; the record moves on to the "
                 "export, and knows who changed what again) OK\n";
}

// 25. Genre (#368): the one question with 5,000 tracks, timed on the
//     page's model (the GUI thread): answering, unticking one track,
//     answering again and taking the answer back, beside 5,000 other rows.
void testGenreQuestionTiming()
{
    namespace d = seabass::domain;
    using Clock = std::chrono::steady_clock;
    const int n = 5000;
    d::EngineUpdateProposal proposal;
    d::EngineUpdateConflict question;
    question.header.key = d::UnrecordedGenresItemKey;
    question.header.conflict = true;
    question.header.reasonText = "timing";
    for (int i = 0; i < n; ++i) {
        const std::string path = "Contents/Track " + std::to_string(i) + ".mp3";
        const std::string key = "contents/track " + std::to_string(i) + ".mp3";
        d::MetadataEdit m;
        m.field = d::MetadataEdit::Field::Genre;
        m.direction = d::MetadataEdit::Direction::ToEngine;
        m.pathKey = key;
        m.rekordbox.sourceId = std::to_string(i + 1);
        m.rekordbox.filePath = "/stick/" + path;
        m.rekordbox.title = "Track " + std::to_string(i);
        m.rekordbox.genre = "House";
        m.engine = m.rekordbox;
        m.engine.sourceId = std::to_string(100000 + i);
        m.engine.genre = "Techno";
        m.genre = "House";
        m.header.key = d::genreItemKey(key);
        m.header.rekordboxState = "genres:house\x1ftechno";
        m.header.checkedByDefault = true;
        question.rekordboxChoice.emplace_back(m);
        // A rating row for another 5,000 tracks: the rest of a big page.
        d::MetadataEdit r = m;
        r.field = d::MetadataEdit::Field::Rating;
        r.pathKey = "contents/other " + std::to_string(i) + ".mp3";
        r.rating = 3;
        r.header.key = d::ratingItemKey(r.pathKey);
        r.header.checkedByDefault = true;
        proposal.metadataToEngine.push_back(r);
    }
    proposal.conflicts.push_back(question);
    RekordboxExportSyncListModel model;
    auto t0 = Clock::now();
    model.setProposal(proposal, "/stick");
    const auto ms = [](Clock::time_point a, Clock::time_point b) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
    };
    auto t1 = Clock::now();
    int at = -1;
    for (int i = 0; i < model.rowCount(); ++i) {
        if (model.index(i).data(RekordboxExportSyncListModel::IsConflictRole).toBool()) {
            at = i;
        }
    }
    assert(at >= 0);
    const auto a0 = Clock::now();
    const bool answered = model.resolveConflict(at, true);
    const auto a1 = Clock::now();
    assert(answered && model.rowCount() == 2 * n + 1);
    (void)answered;
    int first = -1;
    for (int i = 0; i < model.rowCount() && first < 0; ++i) {
        if (model.index(i).data(RekordboxExportSyncListModel::KindRole).toString() == QStringLiteral("genre")) {
            first = i;
        }
    }
    assert(first >= 0);
    const auto u0 = Clock::now();
    model.setIncluded(first, false);
    const auto u1 = Clock::now();
    int conflictAt = -1;
    for (int i = 0; i < model.rowCount(); ++i) {
        if (model.index(i).data(RekordboxExportSyncListModel::IsConflictRole).toBool()) {
            conflictAt = i;
        }
    }
    const auto r0 = Clock::now();
    model.resolveConflict(conflictAt, true);
    const auto r1 = Clock::now();
    for (int i = 0; i < model.rowCount(); ++i) {
        if (model.index(i).data(RekordboxExportSyncListModel::IsConflictRole).toBool()) {
            conflictAt = i;
        }
    }
    const auto c0 = Clock::now();
    model.clearResolution(conflictAt);
    const auto c1 = Clock::now();
    assert(model.rowCount() == n + 1);
    std::cout << "  5,000 genre tracks beside 5,000 rows: setProposal " << ms(t0, t1) << " ms, answer " << ms(a0, a1)
              << " ms, untick one " << ms(u0, u1) << " ms, answer again " << ms(r0, r1) << " ms, take back "
              << ms(c0, c1) << " ms\n";
    // It took eleven seconds an answer, row by row into the middle and a
    // scan of the page for each tick; the bound is loose for a busy box.
    assert(ms(a0, a1) < 5000 && ms(r0, r1) < 5000 && "answering 5,000 tracks is no stall on the GUI thread");
    std::cout << "case 25 (#368: the genre question with 5,000 tracks, timed) OK\n";
}

// 21: see the top of the file.
void testTwinRowAnswer(const fs::path &fixture)
{
    const auto need = [](bool ok, const std::string &what) {
        if (!ok) {
            std::cerr << "FAIL: " << what << std::endl;
            std::exit(1);
        }
    };
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_twin_row");
    const auto twins = testing::makeTwinFiles(stick.root, "row");
#if defined(__linux__)
    need(twins.has_value(), "the two files are made");
#endif
    if (!twins) {
        return;  // makeTwinFiles() has said so: on a Mac's own disk the two are one file
    }
    const std::string third = "Contents/Twins/thirdtr\xC3\xA9.mp3";
    std::ofstream(stick.root / pathFromUtf8(third), std::ios::binary) << "the third one";
    fs::remove(stick.root / pathFromUtf8(twins->decomposed));
    // Each in a playlist "Peak" of its own: two of one path. The writer
    // takes no second name, so each is made under a stand-in of its length
    // and renamed in the file. The other track is in none: Engine's row of
    // it belongs in no "Peak".
    testing::plantRekordboxRow(stick, twins->composed, "Chosen", "Zq81");
    testing::plantRekordboxRow(stick, twins->decomposed, "Other");
    testing::plantRekordboxRow(stick, third, "Third", "Zq83");
    {
        const fs::path exportPdb = stick.pioneer / "rekordbox" / "export.pdb";
        std::ifstream in(exportPdb, std::ios::binary);
        std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        in.close();
        int renamed = 0;
        for (const char *standIn : {"Zq81", "Zq83"}) {
            for (auto at = bytes.find(standIn); at != std::string::npos; at = bytes.find(standIn, at + 4)) {
                bytes.replace(at, 4, "Peak");
                ++renamed;
            }
        }
        need(renamed >= 2, "the two stand-ins renamed: " + std::to_string(renamed));
        std::ofstream(exportPdb, std::ios::binary | std::ios::trunc) << bytes;
    }
    testing::plantEngineRowFor(stick, twins->decomposed, "Other");
    testing::plantEngineRowFor(stick, third, "Third");
    {
        const auto state = seabass::infrastructure::engine::readRekordboxImportState(stick.engineUtf8(), pathToUtf8(stick.pioneer));
        std::string error;
        need(state.error.empty()
                 && seabass::infrastructure::engine::markRekordboxLibraryImported(stick.engineUtf8(), state.librarySequence,
                                                                                  &error),
             "the import counter is level: " + state.error + error);
    }
    const auto rowOf = [&](const std::string &relative) {
        return static_cast<std::int64_t>(testing::sqlScalar(stick.db, "SELECT id FROM Track WHERE path = '../" + relative + "'"));
    };
    const std::int64_t otherRow = rowOf(twins->decomposed);
    const std::int64_t thirdRow = rowOf(third);

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    need(controller.errorMessage().isEmpty(), "analysed: " + controller.errorMessage().toStdString());
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine", "restoresToRekordbox"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    const auto saysWhy = [&] {
        const auto &rows = rowsOf(controller);
        return std::any_of(rows.begin(), rows.end(), [](const Row &row) {
            return row.header.key.rfind("member:", 0) == 0
                && row.header.reasonText.find("cannot tell which of them") != std::string::npos
                && row.header.reasonText.find("Peak") != std::string::npos;
        });
    };
    need(saysWhy(), "a row says why the track is left out of Engine's \"Peak\"");
    int shared = -1;
    for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
        const Row &row = rowsOf(controller)[i];
        if (row.section == Section::Conflicts && row.header.reasonText.find("playlists spelled") != std::string::npos
            && row.header.reasonText.find("Peak") != std::string::npos) {
            shared = static_cast<int>(i);
        }
    }
    need(shared >= 0, "the two playlists of one path are asked about");
    controller.resolveConflict(shared, true);
    seabass::testing::stageLeavingOut(controller);
    need(controller.errorMessage().isEmpty(), "staged: " + controller.errorMessage().toStdString());
    LibraryEditSession *session = sessionOf(stick);
    const QVariantMap summary = saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) {
        s->save();
    });
    need(summary.value("error").toString().isEmpty(), "saved: " + summary.value("error").toString().toStdString());
    const auto peak = testing::rootPlaylistTracks(stick.db, "Peak");
    need(std::find(peak.begin(), peak.end(), otherRow) == peak.end(),
         "Engine's row of the other track is not put into \"Peak\"");
    need(peak == std::vector<std::int64_t>{thirdRow}, "the third track is: " + std::to_string(peak.size()) + " entries");
    // Analysed again, the track left out is still on the page: by the same
    // refusal, or, once the save has told the two files apart, as the track
    // Engine has no row of. Never recorded as put in, and no row of the
    // other track is planned into "Peak".
    const std::string composedKey = seabass::application::normalizedPathKey(twins->composed);
    const auto &after = rowsOf(controller);
    need(saysWhy() || std::any_of(after.begin(), after.end(), [&](const Row &row) {
             return row.header.key == "track:" + twins->composed || row.header.key == "track:" + composedKey;
         }),
         "the track left out is still on the page after the save");
    need(std::none_of(after.begin(), after.end(), [&](const Row &row) {
             const auto *m = row.edit ? std::get_if<seabass::domain::MembershipEdit>(&*row.edit) : nullptr;
             return m && m->kind == seabass::domain::MembershipEdit::Kind::Add && m->playlistPath == "Peak"
                 && seabass::pathToGenericUtf8(pathFromUtf8(m->track.filePath)).find("Twins/row") != std::string::npos;
         }),
         "and nothing of it is planned into Engine's \"Peak\"");
    std::string error;
    const auto record = seabass::infrastructure::local::readRekordboxBaseline(stick.root, &error);
    need(record.has_value(), "a record is written: " + error);
    // Both rows are kept, in order; what goes by the key takes the first.
    const auto first = std::find_if(record->tracks.begin(), record->tracks.end(), [&](const auto &track) {
        return track.stickRelativePath == twins->decomposed || track.stickRelativePath == twins->composed;
    });
    need(first != record->tracks.end() && first->stickRelativePath == twins->decomposed,
         "the record's first row of the two is the one Engine's row is, not the one listed first");
}

// Every case of a whole run, in its order. Each builds its own stick, so
// they run apart as well: CTest runs them in parts, side by side.
// 25. A damaged entry in export.pdb (#508). One track entry whose file path
//     does not read, with a record of the last sync that has the track and
//     an Engine that still has it: the page reads the rest, and no removal
//     is offered, since the missing entry would read as a track removed in
//     rekordbox, already ticked. A damaged playlist entry still stops the
//     page, as it did.
namespace
{
bool pdbSpellsOnce(const std::string &bytes, const std::string &text)
{
    if (text.empty() || text.size() > 126
        || std::any_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; })) {
        return false;
    }
    // Spelled once, behind a short ASCII header (low bit set): its length
    // byte may count padding the fixture's anonymizer left after it.
    const auto at = bytes.find(text);
    return at != std::string::npos && at > 0 && bytes.find(text, at + 1) == std::string::npos
        && (static_cast<unsigned char>(bytes[at - 1]) & 1) == 1;
}

// Makes the one short ASCII string `text` in export.pdb unreadable: its
// header says long ASCII, with a length shorter than that header.
void damagePdbString(const fs::path &pdb, const std::string &text)
{
    std::string bytes;
    {
        std::ifstream in(pdb, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    assert(pdbSpellsOnce(bytes, text) && "one row spells it");
    const auto at = bytes.find(text) - 1;
    bytes[at] = '\x40';
    bytes[at + 1] = '\x01';
    bytes[at + 2] = '\0';
    std::ofstream out(pdb, std::ios::binary | std::ios::trunc);
    out << bytes;
}

}  // namespace

void testDamagedPdbEntry(const fs::path &fixture)
{
    namespace d = seabass::domain;
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_damaged_pdb_entry");
    const std::string rootText = pathToUtf8(stick.root);
    const fs::path pdb = stick.pioneer / "rekordbox" / "export.pdb";
    const auto tracks = seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll();
    const auto tree = seabass::infrastructure::rekordbox::rekordboxPlaylistTree(pathToUtf8(stick.pioneer));
    const auto engineTracks =
        seabass::infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readTracks();
    std::string bytes;
    {
        std::ifstream in(pdb, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    // A track Engine has too, whose path export.pdb spells once in ASCII.
    // This fixture keeps Engine's copies under "Engine Library/Contents",
    // which pair with rekordbox's file of one name only while rekordbox
    // lists it: the record holds Engine's file as recorded too, as a record
    // of a stick whose two libraries name one file does.
    const auto nameOf = [](const std::string &path) { return pathToUtf8(pathFromUtf8(path).filename()); };
    std::string lostPath;
    std::string engineFile;
    d::Track lost;
    for (const auto &t : tracks) {
        std::string relative = seabass::application::stickRelativePathOf(t.filePath, rootText);
        if (relative.empty() || relative.front() != '/') {
            relative.insert(relative.begin(), '/');
        }
        const auto e = std::find_if(engineTracks.begin(), engineTracks.end(),
                                    [&](const d::Track &x) { return nameOf(x.filePath) == nameOf(t.filePath); });
        // In a playlist: the record is to keep its places too.
        if (e != engineTracks.end() && !t.playlists.empty() && pdbSpellsOnce(bytes, relative)) {
            lostPath = relative;
            engineFile = e->filePath;
            lost = t;
            break;
        }
    }
    assert(!lostPath.empty() && "precondition: a track of both libraries with a plain path");
    auto recorded = tracks;
    lost.sourceId = "999999";
    lost.filePath = engineFile;
    lost.playlists.clear();
    recorded.push_back(lost);
    const d::RekordboxBaseline planted = d::baselineFrom(
        recorded, tree, testing::FixtureSequence,
        [&](const std::string &p) { return seabass::application::stickRelativePathOf(p, rootText); },
        [](const std::string &p) { return seabass::application::normalizedPathKey(p); });
    testing::plantBaseline(stick, planted);
    // The genres the record knows, every track's (#368): a save with a
    // track left out forgets none of them (the review's R2).
    std::map<seabass::infrastructure::local::GenreTrack, std::string> genresBefore;
    for (const auto &row : planted.tracks) {
        const auto t = std::find_if(recorded.begin(), recorded.end(), [&](const d::Track &x) {
            return seabass::application::stickRelativePathOf(x.filePath, rootText) == row.stickRelativePath;
        });
        genresBefore[{row.pathKey, row.stickRelativePath}] = t == recorded.end() ? std::string() : t->genre;
    }
    {
        std::string error;
        const bool written = seabass::infrastructure::local::writeRekordboxBaselineGenres(
            stick.root, genresBefore, [](const std::string &) {}, &error);
        assert(written && "precondition: the record's genres planted");
    }

    std::cout << "  damaging the entry of " << lostPath << "\n";
    const std::string wholeBytes = bytes;
    damagePdbString(pdb, lostPath);
    seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(testing::stickRootOf(stick));

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    if (!controller.errorMessage().isEmpty()) {
        std::cerr << "error: " << controller.errorMessage().toStdString() << "\n";
    }
    assert(controller.errorMessage().isEmpty() && "one damaged track entry does not stop Sync");
    assert(controller.hasBaseline());
    if (controller.tracksLeftOutNote()
        != "1 track could not be read from export.pdb, because its entry is damaged, so this Sync leaves it out, "
           "and removes no track from Engine DJ until it reads. Export your library from rekordbox again.") {
        std::cerr << "said: " << controller.tracksLeftOutNote().toStdString() << "\n";
        assert(false && "the page says the track left out, and what to do");
    }
    printCounts(controller);
    assert(count(controller, "tracksToRemove") == 0 && "no removal is offered while a track entry is left out");
    bool keptSaid = false;
    for (const Row &row : rowsOf(controller)) {
        assert(row.section != Section::TracksToRemove);
        if (row.section == Section::EngineOwnKept
            && row.header.reasonText.find("1 track in export.pdb could not be read, and this may be it")
                   != std::string::npos) {
            keptSaid = true;
        }
    }
    assert(keptSaid && "the track Engine keeps says why");

    // Cue points of other tracks differ (the fixture's): Sync offers them,
    // and the save copies them, past the track left out (the review's R3).
    const int restoresOffered = count(controller, "restoresToRekordbox");
    assert(restoresOffered > 0 && "precondition: cue points of other tracks are offered");

    // What is ticked saves, and Engine keeps the track.
    const std::size_t engineBefore = engineTracks.size();
    seabass::testing::stageLeavingOut(controller);
    LibraryEditSession *session = sessionOf(stick);
    const QVariantMap saved =
        saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    std::cout << "  save: " << saved.value("error").toString().toStdString() << "\n";
    assert(saved.value("error").toString().isEmpty() && "the plan saves");
    const auto engineAfter =
        seabass::infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readTracks();
    assert(engineAfter.size() >= engineBefore && "no track left Engine");
    assert(controller.errorMessage().isEmpty() && count(controller, "tracksToRemove") == 0
           && "and the analysis after the save offers none either");
    std::cerr << "  cue rows: " << restoresOffered << " offered, " << saved.value("written").toInt() << " of "
              << saved.value("total").toInt() << " written, left alone " << saved.value("leftAlone").toInt()
              << ", offered again after the save " << count(controller, "restoresToRekordbox") << "\n";
    assert(saved.value("leftAlone").toInt() == 0 && count(controller, "restoresToRekordbox") == 0
           && "the cue points offered are copied, past the track left out");
    const auto genresAfter = seabass::infrastructure::local::recordedGenres(
        seabass::infrastructure::local::readRekordboxBaselineMore(stick.root));
    std::size_t genresKept = 0;
    for (const auto &[track, genre] : genresBefore) {
        if (genresAfter.genreOf(track.first, track.second) == genre) {
            ++genresKept;
        }
    }
    std::cerr << "  genres recorded: " << genresBefore.size() << " before the save, " << genresKept
              << " of them after it\n";
    assert(genresKept == genresBefore.size() && "a save with a track left out forgets no recorded genre");
    std::cout << "case 25a (#508: a damaged track entry with a record: Sync reads on and offers no removal) OK\n";

    // The next export reads whole again, and nothing changed since: the
    // record of that save kept what it knew of the track left out, so
    // nothing of it is offered as new, ticked (the review's M1).
    {
        std::ofstream out(pdb, std::ios::binary | std::ios::trunc);
        out << wholeBytes;
    }
    seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(testing::stickRootOf(stick));
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty() && controller.hasBaseline());
    printCounts(controller);
    std::string lostKey = lostPath.substr(1);
    std::transform(lostKey.begin(), lostKey.end(), lostKey.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    for (const Row &row : rowsOf(controller)) {
        if (row.included && row.header.key.find(lostKey) != std::string::npos) {
            std::cerr << "ticked: " << row.header.key << ": " << row.header.reasonText << "\n";
            assert(false && "the next whole Sync offers nothing of the track left out, ticked");
        }
    }
    assert(controller.tracksLeftOutNote().isEmpty() && "nothing left out, no note");
    std::cout << "case 25a2 (#508: the next whole Sync finds the record whole) OK\n";

    // The page that track is on says it is of another table (#568): every
    // track on it is missing, and nobody knows how many those are.
    {
        std::string foreign = wholeBytes;
        const std::size_t pageSize = static_cast<unsigned char>(foreign[4]) | static_cast<unsigned char>(foreign[5]) << 8;
        foreign[foreign.find(lostPath) / pageSize * pageSize + 8] = '\x63';
        std::ofstream(pdb, std::ios::binary | std::ios::trunc) << foreign;
    }
    seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(testing::stickRootOf(stick));
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty() && controller.hasBaseline());
    if (controller.tracksLeftOutNote()
        != "Some tracks could not be read from export.pdb, because part of its track list is damaged, so this Sync "
           "leaves them out, and removes no track from Engine DJ until they read. Export your library from rekordbox "
           "again.") {
        std::cerr << "said: " << controller.tracksLeftOutNote().toStdString() << "\n";
        assert(false && "the page says that tracks are missing, without a number");
    }
    assert(count(controller, "tracksToRemove") == 0 && "no removal is offered while a page of tracks is missing");
    std::cout << "case 25a3 (#568: a page of tracks that is not the table's own: no removal offered) OK\n";
    std::ofstream(pdb, std::ios::binary | std::ios::trunc) << wholeBytes;

    // A damaged playlist entry: Sync stops, saying so, as it did.
    std::string listName;
    {
        std::ifstream in(pdb, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    for (const auto &node : tree) {
        if (pdbSpellsOnce(bytes, node.name)) {
            listName = node.name;
            break;
        }
    }
    assert(!listName.empty() && "precondition: a playlist with a plain name");
    damagePdbString(pdb, listName);
    seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(testing::stickRootOf(stick));
    analyze(controller, stick);
    const std::string said = controller.errorMessage().toStdString();
    std::cout << "  said: " << said << "\n";
    assert(said.find("The playlists in export.pdb could not be read, because an entry is damaged") != std::string::npos
           && said.find("Export your library from rekordbox again.") != std::string::npos
           && "a damaged playlist entry stops Sync with what to do");
    std::cout << "case 25b (#508: a damaged playlist entry stops Sync, saying so) OK\n";
}

// 26. Engine's playlists read by name and not their songs (#643): Sync stops
//     and offers nothing. Every song would count as taken out in Engine, and
//     a playlist rekordbox deleted as an empty one, ticked. Once they read,
//     the page is as it was.
void testUnreadEnginePlaylists(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_unread_engine_playlists");
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty() && controller.analyzed());
    const int rows = controller.rows()->rowCount();
    assert(rows > 0);

    testing::UnreadEnginePlaylists damage(stick.db);
    seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(testing::stickRootOf(stick));
    analyze(controller, stick);
    const QString said = controller.errorMessage();
    std::cout << "  said: " << said.toStdString() << "\n";
    assert(said.startsWith(QStringLiteral("The songs in the playlists of this stick's Engine Library could not be read ("))
           && said.contains(QStringLiteral("Nothing was changed.")) && said.contains(QStringLiteral("restore the stick from a backup"))
           && "Sync says what happened, why and what to do");
    assert(!controller.analyzed() && controller.rows()->rowCount() == 0 && controller.checkedCount() == 0
           && "and offers nothing from such a read");

    damage.putBack();
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty() && controller.rows()->rowCount() == rows && "tried again, it reads them");
    std::cout << "case 26 (#643: Engine's playlists do not read: Sync stops, saying so) OK\n";
}

// As the app runs, for one case: nothing ticked, and every choice stages.
struct AsTheAppRuns
{
    AsTheAppRuns() { RekordboxExportSyncController::setStageByHandForTesting(false); }
    ~AsTheAppRuns() { RekordboxExportSyncController::setStageByHandForTesting(true); }
};

// 26.
void testNothingTickedAtOpening()
{
    namespace d = seabass::domain;
    using Keys = std::set<std::string>;
    using Clock = std::chrono::steady_clock;
    const AsTheAppRuns live;
    const auto header = [](const std::string &key, std::vector<std::string> needs = {}) {
        d::EngineUpdateItemHeader h;
        h.key = key;
        h.dependsOn = std::move(needs);
        h.checkedByDefault = true;
        return h;
    };
    const auto place = [&](const std::string &key, const std::string &track, d::MembershipEdit::Kind kind,
                           std::vector<std::string> needs = {}) {
        d::MembershipEdit m;
        m.header = header(key, std::move(needs));
        m.pathKey = track;
        m.kind = kind;
        return m;
    };
    const auto adds = d::MembershipEdit::Kind::Add;
    const auto takes = d::MembershipEdit::Kind::Remove;
    d::EngineUpdateProposal proposal;
    d::PlaylistCreate create;
    create.header = header("playlist:7");
    create.path = "New";
    proposal.playlistsToCreate.push_back(create);
    d::TrackToAdd add;
    add.header = header("track:a");
    add.pathKey = "a";
    proposal.tracksToAdd.push_back(add);
    proposal.membership = {place("member:7:a", "a", adds, {"playlist:7", "track:a"}),
                           place("member:8:a", "a", adds, {"track:a"}),
                           place("member:8:b", "b", adds),
                           place("member:8:c", "c", takes),
                           place(d::orderItemKey(8), "d", takes),
                           place(d::orderItemKey(8), "d", adds)};
    d::TrackToRemove gone;
    gone.header = header("track:gone");
    gone.pathKey = "gone";
    proposal.tracksToRemove.push_back(gone);
    // One the planner itself leaves to the person (#582): listed with why.
    d::TrackToRemove unsure;
    unsure.header = header("track:unsure");
    unsure.header.checkedByDefault = false;
    unsure.header.reasonText = "Look before you take it out";
    unsure.pathKey = "unsure";
    proposal.tracksToRemove.push_back(unsure);
    // Cues, by what the write leaves in Engine and not by the reason, which is
    // one for all the changes of a track.
    const auto pad = [](int number, double ms) {
        return seabass::domain::CuePoint{seabass::domain::CuePoint::Kind::Hot, number, ms, "", ""};
    };
    const seabass::domain::CuePoint cuePoint{seabass::domain::CuePoint::Kind::Memory, 0, 500.0, "", ""};
    const auto cues = [&](const std::string &key, std::vector<seabass::domain::CuePoint> has,
                          std::vector<seabass::domain::CuePoint> gets) {
        d::CueEdit edit;
        edit.header = header(key);
        edit.header.reason = d::EngineUpdateReason::RekordboxChanged;
        edit.pathKey = key;
        edit.plan.direction = d::SyncPlan::Direction::ToB;
        edit.plan.positionToleranceMs = 50.0;
        edit.plan.match.trackB.cues = std::move(has);
        edit.plan.cuesToApply = std::move(gets);
        proposal.cuesToEngine.push_back(edit);
    };
    auto loop = pad(1, 8000);
    loop.isLoop = true;
    loop.loopEndMs = 9000;
    cues("cue:moved", {pad(1, 1000), cuePoint}, {pad(1, 2000), pad(2, 3000), cuePoint});
    cues("cue:cleared", {pad(1, 1000), pad(2, 3000)}, {pad(1, 2000)});
    cues("cue:point", {pad(1, 1000), cuePoint}, {pad(1, 1000), pad(2, 3000)});
    cues("cue:loop", {pad(1, 1000), loop}, {pad(1, 1000), pad(2, 3000)});
    // A rating, a comment and a genre, set and emptied.
    const auto words = [&](const std::string &key, d::MetadataEdit::Field field, bool empties) {
        d::MetadataEdit edit;
        edit.header = header(key);
        edit.header.reason = d::EngineUpdateReason::RekordboxChanged;
        edit.field = field;
        edit.pathKey = key;
        edit.engine.rating = 4;
        edit.engine.comment = "Peak time";
        edit.engine.genre = "Techno";
        if (!empties) {
            edit.rating = 3;
            edit.comment = "Opener";
            edit.genre = "House";
        }
        proposal.metadataToEngine.push_back(edit);
    };
    const Keys emptied{"rating:gone", "comment:gone", "genre:gone"};
    words("rating:set", d::MetadataEdit::Field::Rating, false);
    words("rating:gone", d::MetadataEdit::Field::Rating, true);
    words("comment:set", d::MetadataEdit::Field::Comment, false);
    words("comment:gone", d::MetadataEdit::Field::Comment, true);
    words("genre:set", d::MetadataEdit::Field::Genre, false);
    words("genre:gone", d::MetadataEdit::Field::Genre, true);
    const Keys safe{"playlist:7", "track:a",    "member:7:a",  "member:8:a", "member:8:b",
                    "cue:moved",  "rating:set", "comment:set", "genre:set"};
    const int all = static_cast<int>(safe.size());

    RekordboxExportSyncListModel model;
    const auto fresh = [&] { model.setProposal(proposal, "/stick"); };
    const auto rowAt = [&](const std::string &key) {
        for (std::size_t i = 0; i < model.rows().size(); ++i) {
            if (model.rows()[i].header.key == key) {
                return static_cast<int>(i);
            }
        }
        assert(false && "no such row");
        return -1;
    };
    const auto ticked = [&] {
        Keys keys;
        for (const Row &row : model.rows()) {
            if (row.included) {
                keys.insert(row.header.key);
            }
        }
        return keys;
    };
    const auto counted = [&](const char *what) { return model.safeCounts().value(QString::fromLatin1(what)).toInt(); };

    fresh();
    assert(ticked().empty() && model.checkedCount() == 0);
    std::cout << "  safe " << counted("safe") << ", left " << counted("left") << ", removals " << counted("removals")
              << ", orders " << counted("orders") << "\n";
    // A place, two tracks, three cue rows, and a rating, comment and genre.
    assert(counted("removals") == 9 && counted("orders") == 1);
    assert(counted("safe") == all && counted("left") == all);

    assert(model.includeSafe());
    for (const std::string &key : ticked()) {
        if (!safe.count(key)) {
            std::cerr << "FAIL: \"All the safe ones\" ticked " << key << "\n";
        }
    }
    assert(ticked() == safe);
    assert(counted("safe") == all && counted("left") == 0);
    assert(!model.includeSafe() && "nothing more to tick");
    assert(model.rows()[static_cast<std::size_t>(rowAt("track:unsure"))].header.reasonText == "Look before you take it out");
    assert(model.selectNone() && ticked().empty() && !model.selectNone());

    // A removal and an order are ticked by hand, and stay with the rest.
    model.setIncluded(rowAt("track:gone"), true);
    model.setIncluded(rowAt(d::orderItemKey(8)), true);
    assert(model.includeSafe());
    Keys more = safe;
    more.insert({"track:gone", d::orderItemKey(8)});
    for (const std::string &key : emptied) {
        model.setIncluded(rowAt(key), true);
        more.insert(key);
    }
    assert(ticked() == more);

    // A new playlist comes with what is in it. A track comes with its places
    // in the playlists Engine has, and makes no new playlist.
    fresh();
    model.setIncluded(rowAt("playlist:7"), true);
    assert(ticked() == (Keys{"playlist:7", "member:7:a", "track:a"}));
    fresh();
    model.setIncluded(rowAt("track:a"), true);
    assert(ticked() == (Keys{"track:a", "member:8:a"}));

    // Unticked by hand is a no to the row, and not one of the safe ones' way
    // around it: it is offered with them again.
    fresh();
    model.setIncluded(rowAt("member:8:b"), true);
    model.setIncluded(rowAt("member:8:b"), false);
    assert(ticked().empty() && counted("left") == all);

    // Left out, it is no longer one of them, and offered again it is.
    assert(model.setKeptOut(rowAt("member:8:b"), true) && counted("safe") == all - 1);
    assert(model.includeSafe() && !ticked().count("member:8:b"));
    assert(model.setKeptOut(rowAt("member:8:b"), false) && counted("safe") == all && counted("left") == 1);

    // Chosen again in the next list: the same rows, and nothing beside them.
    fresh();
    model.setIncluded(rowAt("track:a"), true);
    model.setIncluded(rowAt("member:8:a"), false);
    const auto chosen = model.choices();
    fresh();
    assert(ticked().empty());
    model.choose(chosen);
    assert(ticked() == Keys{"track:a"});

    // 5,000 tracks in one new playlist. What holds on a busy machine is how
    // many rows are looked at; the time is for whoever reads the log.
    constexpr int Many = 5000;
    proposal = {};
    proposal.playlistsToCreate.push_back(create);
    for (int i = 0; i < Many; ++i) {
        const std::string name = std::to_string(i);
        proposal.membership.push_back(place("member:7:" + name, name, adds, {"playlist:7"}));
    }
    fresh();
    const auto timed = [&](const char *what, const std::function<void()> &act) {
        const long long before = model.rowsVisitedForTests();
        const auto start = Clock::now();
        act();
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
        const long long visits = model.rowsVisitedForTests() - before;
        std::cout << "  5,000 rows, " << what << ": " << took << " ms, " << visits << " rows looked at\n";
        assert(visits <= 40LL * Many);
    };
    const int one = rowAt("member:7:17");
    timed("one tick", [&] { model.setIncluded(one, true); });
    assert(ticked() == (Keys{"playlist:7", "member:7:17"}));
    timed("untick", [&] { model.setIncluded(one, false); });
    timed("all the safe ones", [&] { assert(model.includeSafe()); });
    assert(model.checkedCount() == Many + 1);
    timed("counting them", [&] { assert(counted("safe") == Many + 1); });
    timed("select none", [&] { assert(model.selectNone()); });
    assert(model.checkedCount() == 0);
    std::cout << "case 26 (#570: nothing ticked at opening; the safe ones are no removal and no order) OK\n";
}

// "All the safe ones" on the planner's own cue rows, Engine with a cue and a
// loop on one pad: none it ticks clears a cue or a loop off a pad, whether the
// track has a record, one without cues, or none.
void testSafeOnesClearNoPad()
{
    namespace d = seabass::domain;
    using Cues = std::vector<d::CuePoint>;
    const AsTheAppRuns live;
    const auto pad = [](int number, double ms) { return d::CuePoint{d::CuePoint::Kind::Hot, number, ms, "", ""}; };
    const auto loop = [&](int number, double ms) {
        d::CuePoint cue = pad(number, ms);
        cue.isLoop = true;
        cue.loopEndMs = ms + 2000.0;
        return cue;
    };
    const d::CuePoint memory{d::CuePoint::Kind::Memory, 0, 90000.0, "", ""};
    const d::CuePoint start{d::CuePoint::Kind::Memory, 0, 0.0, "", ""};
    const std::vector<Cues> rekordboxs{{}, {start}, {pad(1, 20000)}, {pad(1, 25000)}, {loop(1, 60000)}, {pad(2, 40000)},
                                       {memory}, {pad(1, 20000), loop(2, 60000)}, {pad(1, 20000), loop(4, 60000)},
                                       {pad(1, 20000), loop(4, 65000)}, {pad(1, 20000), pad(2, 40000), pad(3, 50000)}};
    const std::vector<Cues> engines{{pad(1, 20000), loop(1, 60000)},
                                    {pad(1, 20000), loop(1, 60000), pad(2, 40000)},
                                    {pad(1, 20000), loop(1, 60000), pad(3, 50000), memory}};
    // How many of a kind on each pad.
    const auto held = [](const Cues &cues) {
        std::map<std::pair<int, bool>, int> out;
        for (const auto &cue : cues) {
            if (cue.kind == d::CuePoint::Kind::Hot) {
                ++out[{cue.hotCueNumber, cue.isLoop}];
            }
        }
        return out;
    };
    int ticked = 0;
    int own = 0;
    int toEngine = 0;
    bool good = true;
    for (const Cues &r : rekordboxs) {
        for (const Cues &e : engines) {
            d::Track track;
            track.sourceId = "1";
            track.filePath = "music/a.mp3";
            track.filename = "a.mp3";
            track.title = "A";
            track.artist = "Artist";
            track.durationSeconds = 200.0;
            track.fileSizeBytes = 1000;
            track.bpm = 120.0;
            d::EngineUpdateInput in;
            track.format = "rekordbox";
            in.rekordbox = {track};
            const auto recorded = [&](const Cues &cues) {
                std::vector<d::Track> then = in.rekordbox;
                then[0].cues = cues;
                const auto same = [](const std::string &path) { return path; };
                return d::baselineFrom(then, {}, 100, same, same);
            };
            in.rekordbox[0].cues = r;
            track.format = "engine";
            track.cues = e;
            in.engine = {track};
            in.enginePdbImportKey = {{"1", 100}};
            in.currentSequence = 200;
            for (const auto &base : std::vector<std::optional<d::RekordboxBaseline>>{
                     std::nullopt, recorded({}), recorded({start}), recorded({pad(1, 20000), loop(2, 60000)})}) {
                in.baseline = base;
                RekordboxExportSyncListModel model;
                model.setProposal(d::EngineUpdatePlanner::plan(in), "/stick");
                model.includeSafe();
                for (const Row &row : model.rows()) {
                    const auto *edit = row.edit ? std::get_if<d::CueEdit>(&*row.edit) : nullptr;
                    if (!edit) {
                        continue;
                    }
                    ++(row.included ? ticked : own);
                    const auto gets = held(edit->plan.cuesToApply);
                    const bool ontoEngine = edit->plan.direction == d::SyncPlan::Direction::ToB;
                    toEngine += ontoEngine ? 1 : 0;
                    for (const auto &[place, count] : held(ontoEngine ? e : r)) {
                        const auto now = gets.find(place);
                        // In rekordbox a loop may go onto another pad, as the
                        // row says: then it is there.
                        const bool moved = !ontoEngine && std::all_of(r.begin(), r.end(), [&](const d::CuePoint &cue) {
                            return cue.kind != d::CuePoint::Kind::Hot || cue.hotCueNumber != place.first
                                || std::any_of(edit->plan.cuesToApply.begin(), edit->plan.cuesToApply.end(),
                                               [&](const d::CuePoint &own) {
                                                   return own.isLoop == cue.isLoop && own.positionMs == cue.positionMs;
                                               });
                        });
                        if (row.included && !moved && (now == gets.end() || now->second < count)) {
                            std::cerr << "FAIL: \"All the safe ones\" clears a " << (place.second ? "loop" : "cue") << " off pad "
                                      << place.first << ", rekordbox " << r.size() << " Engine " << e.size() << ": "
                                      << row.header.reasonText << "\n";
                            good = false;
                        }
                    }
                }
            }
        }
    }
    std::cout << "  cue rows ticked " << ticked << ", left " << own << ", onto Engine " << toEngine << "\n";
    assert(good && ticked > 0);
    std::cout << "the safe ones clear no pad OK\n";
}

// Staged by another page.
class AnotherPages final : public PendingChange
{
public:
    QString id() const override { return QStringLiteral("another-page:edit"); }
    QString description() const override { return QStringLiteral("an edit of another page"); }
    QString unit() const override { return QStringLiteral("changes"); }
    QString owner() const override { return QStringLiteral("another-page"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        return seabass::gui::ChangeOutcome::success();
    }
};

// This page's, writes nothing and stops the save: nothing after it is
// written.
class StopsFirst final : public PendingChange
{
public:
    QString id() const override { return QStringLiteral("rekordbox-export-sync:test-stops-first"); }
    QString description() const override { return QStringLiteral("stops the save"); }
    QString unit() const override { return QStringLiteral("changes"); }
    int unitsWritten() const override { return 0; }  // it only stops the save
    QString owner() const override { return QStringLiteral("rekordbox-export-sync"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &ctx) override
    {
        const_cast<seabass::application::CancellationToken &>(ctx.cancel()).cancel();
        return seabass::gui::ChangeOutcome::success();
    }
};

// 28.
void testMyTagsAsTheAppRuns()
{
    namespace d = seabass::domain;
    using Keys = std::set<std::string>;
    const AsTheAppRuns live;
    const auto tag = [](const std::string &name, int adds, int takes, std::vector<std::string> needs = {}) {
        d::TagEdit edit;
        edit.tag = {"Genre", name};
        edit.header.key = d::tagItemKey(edit.tag);
        edit.header.dependsOn = std::move(needs);
        edit.header.checkedByDefault = true;
        edit.add.resize(static_cast<std::size_t>(adds));
        edit.remove.resize(static_cast<std::size_t>(takes));
        return edit;
    };
    const auto keyOf = [](const std::string &name) { return d::tagItemKey({"Genre", name}); };
    d::TagEdit category;
    category.category = true;
    category.tag = {"Genre", {}};
    category.renamedFrom = d::MyTagName{"Style", {}};
    category.header.key = d::tagCategoryItemKey("Style");
    category.header.checkedByDefault = true;
    d::TagEdit gone = tag("Gone", 0, 0);
    gone.header.key = d::deletedTagItemKey(gone.tag);
    gone.deletes = true;
    gone.tracksInEngine = 3;
    // Two that swap names, one of them with a track to take out.
    d::TagEdit left = tag("Left", 1, 0, {category.header.key, keyOf("Right")});
    left.renamedFrom = d::MyTagName{"Style", "Right"};
    d::TagEdit right = tag("Right", 0, 1, {category.header.key, keyOf("Left")});
    right.renamedFrom = d::MyTagName{"Style", "Left"};
    d::EngineUpdateProposal proposal;
    proposal.tags = {category, tag("Adds", 2, 0), tag("Both", 1, 1), gone, left, right};
    // The player lost the whole folder: asked, with the row that makes it again.
    d::TagEdit whole;
    whole.header.key = d::TagFolderItemKey;
    whole.header.checkedByDefault = true;
    whole.folderOf = {tag("Adds", 2, 0)};
    d::EngineUpdateConflict question;
    question.header = whole.header;
    question.header.conflict = true;
    question.header.checkedByDefault = false;
    question.rekordboxChoice.push_back(whole);
    proposal.conflicts.push_back(question);

    RekordboxExportSyncListModel model;
    const auto rowAt = [&](const std::string &key, bool conflict = false) {
        for (std::size_t i = 0; i < model.rows().size(); ++i) {
            if (model.rows()[i].header.key == key && (model.rows()[i].section == Section::Conflicts) == conflict) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const auto ticked = [&] {
        Keys keys;
        for (const Row &row : model.rows()) {
            if (row.included) {
                keys.insert(row.header.key);
            }
        }
        return keys;
    };
    const auto counted = [&](const char *what) { return model.safeCounts().value(QString::fromLatin1(what)).toInt(); };
    const auto fresh = [&] { model.setProposal(proposal, "/stick"); };

    fresh();
    assert(ticked().empty() && "nothing is ticked when the list opens");
    std::cout << "  My Tags: safe " << counted("safe") << ", removals " << counted("removals") << "\n";
    assert(counted("safe") == 2 && counted("removals") == 3);
    assert(model.includeSafe());
    assert(ticked() == (Keys{category.header.key, keyOf("Adds")}));
    const int asked = rowAt(d::TagFolderItemKey, true);
    assert(asked >= 0 && model.rows()[static_cast<std::size_t>(asked)].resolvedSide.isEmpty() && "still a question");

    // By hand: with the folder it is in and the other of the swap, and each
    // goes with what it needs.
    fresh();
    model.setIncluded(rowAt(keyOf("Left")), true);
    assert(ticked() == (Keys{category.header.key, keyOf("Left"), keyOf("Right")}));
    model.setIncluded(rowAt(category.header.key), false);
    assert(ticked().empty());
    model.setIncluded(rowAt(gone.header.key), true);
    assert(ticked() == Keys{gone.header.key});

    // Unticked it is offered with the safe ones again; left out it is not.
    fresh();
    model.setIncluded(rowAt(keyOf("Adds")), true);
    model.setIncluded(rowAt(keyOf("Adds")), false);
    assert(ticked().empty() && counted("left") == 2);
    assert(model.setKeptOut(rowAt(keyOf("Adds")), true) && counted("safe") == 1);
    assert(model.includeSafe() && ticked() == Keys{category.header.key});
    assert(model.setKeptOut(rowAt(keyOf("Adds")), false) && counted("safe") == 2 && counted("left") == 1);

    // The question: rekordbox's side ticks its row, taken back it is open.
    fresh();
    assert(model.resolveConflict(rowAt(d::TagFolderItemKey, true), true));
    const int answer = rowAt(d::TagFolderItemKey);
    assert(answer >= 0 && model.rows()[static_cast<std::size_t>(answer)].included);
    assert(model.clearResolution(rowAt(d::TagFolderItemKey, true)));
    assert(rowAt(d::TagFolderItemKey) < 0 && ticked().empty());
    std::cout << "case 28 (#369, #570: My Tags that take something out are ticked one by one, and the folder's "
                 "question stays one) OK\n";
}

// 28, on a stick: exportExt.pdb of another export, its tags given to two
// tracks both libraries have.
void testMyTagsSaved(const fs::path &fixture)
{
    namespace d = seabass::domain;
    const AsTheAppRuns live;
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_my_tags");
    testing::levelImportCounter(stick);
    const fs::path rekordbox = stick.pioneer / "rekordbox";
    // OneLibrary has no tags here, which would be a difference of its own.
    for (const char *file : {"exportLibrary.db", "exportLibrary.db-wal", "exportLibrary.db-shm"}) {
        fs::remove(rekordbox / file);
    }
    fs::copy_file(fixture / ".." / "mytags" / "export1" / "PIONEER" / "rekordbox" / "exportExt.pdb",
                  rekordbox / "exportExt.pdb");
    std::vector<std::uint32_t> tracks;
    {
        // Paired as the page pairs them: Engine has copies of its own.
        const auto inEngine = seabass::infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readTracks();
        const auto all = seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readTracks();
        std::map<std::string, int> pairs;
        const auto matched = d::matchTracks(all, inEngine, d::MatchScope::OneStick);
        for (const auto &[r, e] : matched) {
            ++pairs[testing::keyOf(stick, *r)];
            ++pairs["engine " + e->sourceId];
        }
        for (const auto &[r, e] : matched) {
            const auto id = static_cast<std::uint32_t>(std::stoul(r->sourceId));
            // 1 to 3 have tags in that file already.
            if (tracks.size() < 2 && id > 3 && pairs[testing::keyOf(stick, *r)] == 1 && pairs["engine " + e->sourceId] == 1) {
                tracks.push_back(id);
            }
        }
    }
    assert(tracks.size() == 2);
    {
        testing::ExportExtFile ext(rekordbox / "exportExt.pdb");
        ext.tagTrack(tracks[0], 2382471205u);  // Ta18x
        ext.tagTrack(tracks[1], 2382471205u);
        ext.tagTrack(tracks[0], 1374247041u);  // Ta09x
        ext.tagTrack(tracks[1], 2226801761u);  // Tag 015
        ext.save();
    }
    const std::string ticked = d::tagItemKey({"Ca01x", "Ta18x"});
    const std::string unticked = d::tagItemKey({"Ca04xxx", "Ta09x"});
    const std::string leftOut = d::tagItemKey({"Ca01x", "Tag 015"});

    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    const auto rowOf = [&](const std::string &key) {
        for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
            if (rowsOf(controller)[i].header.key == key) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const auto lists = [&](const std::string &title) {
        return testing::sqlScalar(stick.db, "SELECT count(*) FROM Playlist WHERE title = '" + title + "'");
    };
    const auto saveTicked = [&](int rows) {
        assert(controller.checkedCount() == rows);
        assert(seabass::tests::waitUntil([&] { return controller.stagedCount() == rows; }));
        QTest::qWait(20);
        const QVariantMap summary = saveAndWait(sessionOf(stick), controller,
                                                [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
        assert(summary.value("error").toString().isEmpty());
        assert(controller.errorMessage().isEmpty());
    };
    assert(rowOf(ticked) >= 0 && rowOf(unticked) >= 0 && rowOf(leftOut) >= 0 && "the three My Tags are offered");
    assert(controller.checkedCount() == 0);
    controller.setKeptOut(rowOf(leftOut), true);
    controller.setIncluded(rowOf(ticked), true);
    saveTicked(1);
    assert(lists("Ta18x") == 1 && lists("Ta09x") == 0 && lists("Tag 015") == 0 && "only the ticked one is written");
    assert(rowOf(ticked) < 0 && "that one is done");
    assert(rowOf(unticked) >= 0 && !included(controller, rowOf(unticked)) && "the unticked one is offered again");
    assert(rowOf(leftOut) < 0 && controller.keptOutCount() == 1 && "the one left out is not");

    controller.setIncluded(rowOf(unticked), true);
    saveTicked(1);
    assert(lists("Ta18x") == 1 && lists("Ta09x") == 1 && lists("Tag 015") == 0);
    assert(rowOf(unticked) < 0 && controller.keptOutCount() == 1);

    // rekordbox renames the first and makes a new one under its old name: a
    // tick on the new one brings the rename, and each has its own tracks.
    {
        testing::ExportExtFile ext(rekordbox / "exportExt.pdb");
        const std::size_t row = ext.tag(2382471205u).row;
        const std::size_t name = ext.bytes.find("Ta18x", row);
        assert(name != std::string::npos && name < row + 64);
        ext.bytes.replace(name, 5, "Deep1");
        ext.addTag(3000000001u, 1, 20, testing::sqlShortString("Ta18x"));
        ext.tagTrack(tracks[1], 3000000001u);
        ext.save();
    }
    seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(testing::stickRootOf(stick));
    analyze(controller, stick);
    const std::string renamed = d::tagItemKey({"Ca01x", "Deep1"});
    assert(rowOf(renamed) >= 0 && rowOf(ticked) >= 0 && controller.checkedCount() == 0);
    controller.setIncluded(rowOf(ticked), true);
    assert(included(controller, rowOf(renamed)) && "the rename comes along");
    controller.setIncluded(rowOf(renamed), false);
    assert(controller.checkedCount() == 0 && "and takes the new one with it");

    // The rename left out: the new one says what it waits for, and there is
    // nothing to tick until that is shown again.
    controller.setKeptOut(rowOf(renamed), true);
    assert(seabass::tests::waitUntil([&] { return sessionOf(stick)->dirty(); }));
    saveAndWait(sessionOf(stick), controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    assert(controller.errorMessage().isEmpty() && controller.keptOutCount() == 2);
    assert(rowOf(renamed) < 0 && rowOf(ticked) < 0);
    const int waiting = rowOf(d::waitingTagItemKey(ticked));
    assert(waiting >= 0);
    {
        const auto &row = rowsOf(controller)[static_cast<std::size_t>(waiting)];
        assert(row.section == Section::Conflicts && !row.included && row.title == "My Tags/Ca01x/Ta18x");
        assert(row.header.reasonText
               == "Waits for the change of name of \"Ta18x\" to \"Deep1\", which you left out. Show it again to add this My Tag");
    }
    controller.setIncluded(waiting, true);
    controller.resolveConflict(waiting, true);
    QTest::qWait(50);
    assert(controller.checkedCount() == 0 && controller.stagedCount() == 0 && !sessionOf(stick)->dirty());
    controller.showKeptOut();
    waitUntilIdle(controller);
    assert(rowOf(d::waitingTagItemKey(ticked)) < 0 && rowOf(ticked) >= 0 && rowOf(renamed) >= 0);
    controller.setIncluded(rowOf(ticked), true);
    assert(included(controller, rowOf(renamed)) && "shown again it comes along");
    saveTicked(2);
    const auto tracksIn = [&](const std::string &title) {
        return testing::sqlScalar(stick.db, "SELECT count(*) FROM PlaylistEntity WHERE listId IN (SELECT id FROM Playlist "
                                            "WHERE title = '" + title + "')");
    };
    // Track 1 and 2 of that export have the first tag too, where both
    // libraries have them.
    assert(lists("Deep1") == 1 && lists("Ta18x") == 1);
    assert(tracksIn("Deep1") >= 2 && tracksIn("Ta18x") == 1 && "each with its own tracks");
    assert(rowOf(renamed) < 0 && rowOf(ticked) < 0 && controller.keptOutCount() == 1);

    controller.showKeptOut();
    waitUntilIdle(controller);
    assert(rowOf(leftOut) >= 0 && rowsOf(controller)[static_cast<std::size_t>(rowOf(leftOut))].keptOut && "shown again");
    std::cout << "case 28 (#369, #570: of three My Tags the ticked one is written, the other offered again, the one "
                 "left out not) OK\n";
}

// 27.
void testTickIsStaging(const fs::path &fixture)
{
    using Clock = std::chrono::steady_clock;
    const AsTheAppRuns live;
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_tick_is_staging");
    testing::giveRowsASampleRate(stick.engine);  // no cues without a rate (#433)
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    QSignalSpy staged(session, &LibraryEditSession::pendingChanged);
    // What a choice stages, staged once.
    const auto settle = [&](int times = 1) {
        assert(seabass::tests::waitUntil([&] { return staged.count() >= times; }) && "the choice was staged");
        QTest::qWait(20);
        if (staged.count() != times) {
            std::cerr << "FAIL: staged " << staged.count() << " times, not " << times << "\n";
        }
        assert(staged.count() == times);
        staged.clear();
        assert(controller.stagedCount() == controller.checkedCount() && "what is counted is what Save writes");
    };

    // Opened, and left: nothing to ask about.
    QTest::qWait(50);
    assert(controller.checkedCount() == 0 && controller.stagedCount() == 0 && !controller.canStage());
    assert(!session->dirty() && !session->lockHeld() && staged.isEmpty());

    // One tick, and back.
    const int cue = firstRow(controller, Section::CuesToEngine);
    assert(cue >= 0);
    controller.setIncluded(cue, true);
    assert(session->lockHeld() && "held before the tick moved");
    settle();
    assert(included(controller, cue) && controller.checkedCount() == 1);
    assert(session->pendingCount() == 2 && "the cues and the record");
    controller.setIncluded(cue, false);
    settle();
    assert(!session->dirty() && "nothing left to ask about");

    // All the safe ones in one go, and none.
    const QVariantMap counts = controller.safeCounts();
    assert(counts.value("safe").toInt() > FixtureMembership / 2 && counts.value("left") == counts.value("safe"));
    const auto start = Clock::now();
    controller.includeSafe();
    const auto chosen = Clock::now();
    settle();
    const auto ms = [](Clock::time_point a, Clock::time_point b) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
    };
    std::cout << "  " << controller.checkedCount() << " rows ticked in " << ms(start, chosen) << " ms, staged within "
              << ms(chosen, Clock::now()) << " ms\n";
    assert(controller.checkedCount() >= counts.value("safe").toInt());
    assert(controller.safeCounts().value("left").toInt() == 0);
    for (const Row &row : rowsOf(controller)) {
        assert(!row.included || !std::holds_alternative<seabass::domain::TrackToRemove>(*row.edit));
    }
    // Several choices before the event loop comes round are staged once.
    controller.selectNone();
    controller.setIncluded(cue, true);
    controller.selectNone();
    settle();
    assert(controller.checkedCount() == 0 && !session->dirty());

    // Another page's edit waits on this stick: the tick springs back.
    std::vector<std::unique_ptr<PendingChange>> others;
    others.push_back(std::make_unique<AnotherPages>());
    assert(session->stageAll(std::move(others)));
    staged.clear();
    QSignalSpy conflict(session, &LibraryEditSession::editorConflict);
    controller.setIncluded(cue, true);
    controller.includeSafe();
    QTest::qWait(20);
    assert(conflict.count() == 2 && "and it is said");
    assert(controller.checkedCount() == 0 && controller.stagedCount() == 0 && staged.isEmpty());
    session->unstageAll({QStringLiteral("another-page:edit")});
    staged.clear();

    // A save cancelled before anything was written: a place in the new
    // playlist is ticked again, and the playlist only with it.
    {
        const int create = firstRow(controller, Section::Playlists, QStringLiteral("createPlaylist"));
        assert(create >= 0);
        const std::string list = rowsOf(controller)[static_cast<std::size_t>(create)].header.key;
        const std::vector<int> places = rowsDependingOn(controller, list);
        assert(!places.empty());
        const std::string placed = rowsOf(controller)[static_cast<std::size_t>(places.front())].header.key;
        controller.setIncluded(places.front(), true);
        settle();
        assert(included(controller, create) && "brought along");
        const int before = controller.checkedCount();
        std::vector<std::unique_ptr<PendingChange>> changes;
        changes.push_back(std::make_unique<StopsFirst>());
        for (const auto &change : session->pendingChanges()) {
            changes.push_back(std::make_unique<Forwarded>(change, false));
        }
        assert(session->replaceAll(QStringLiteral("rekordbox-export-sync"), std::move(changes)));
        const QVariantMap stoppedAt = saveAndWait(
            session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
        assert(stoppedAt.value("cancelled").toBool());
        assert(seabass::tests::waitUntil([&] { return controller.stagedCount() == before; }));
        assert(controller.checkedCount() == before && session->dirty());
        int place = -1;
        for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
            if (rowsOf(controller)[i].header.key == placed) {
                place = static_cast<int>(i);
            }
        }
        assert(place >= 0 && included(controller, place));
        controller.setIncluded(place, false);
        if (controller.checkedCount() != 0) {
            std::cerr << "FAIL: " << controller.checkedCount() << " row(s) nobody chose stay ticked\n";
        }
        assert(controller.checkedCount() == 0 && "no empty playlist, no track nobody chose");
        assert(seabass::tests::waitUntil([&] { return !session->dirty(); }));
        QTest::qWait(20);
        staged.clear();
    }

    // A save cancelled after the first of two: the second is still ticked,
    // and staged, in the list read afterwards.
    int second = -1;
    for (std::size_t i = static_cast<std::size_t>(cue) + 1; i < rowsOf(controller).size() && second < 0; ++i) {
        if (rowsOf(controller)[i].section == Section::CuesToEngine) {
            second = static_cast<int>(i);
        }
    }
    assert(second >= 0);
    controller.setIncluded(cue, true);
    controller.setIncluded(second, true);
    settle();
    assert(session->pendingCount() == 3);
    const std::set<std::string> both{rowsOf(controller)[static_cast<std::size_t>(cue)].header.key,
                                     rowsOf(controller)[static_cast<std::size_t>(second)].header.key};
    const auto waiting = session->pendingChanges();
    std::vector<std::unique_ptr<PendingChange>> stopped;
    for (std::size_t i = 0; i < waiting.size(); ++i) {
        stopped.push_back(std::make_unique<Forwarded>(waiting[i], i == 0));
    }
    assert(session->replaceAll(QStringLiteral("rekordbox-export-sync"), std::move(stopped)));
    QVariantMap summary = saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &c) {
        s->save();
        assert(s->writing());
        // Refused while it writes, and said why.
        const int before = c.checkedCount();
        c.selectNone();
        assert(c.checkedCount() == before && !c.errorMessage().isEmpty());
    });
    assert(summary.value("cancelled").toBool() && summary.value("written").toInt() == 1);
    assert(seabass::tests::waitUntil([&] { return controller.stagedCount() == 1; }));
    assert(controller.checkedCount() == 1 && session->dirty());
    for (const Row &row : rowsOf(controller)) {
        assert(!row.included || both.count(row.header.key));
    }

    // Saved, a tick made just before Save with it: the event loop had not
    // come round.
    const int place = firstRow(controller, Section::Membership);
    assert(place >= 0);
    controller.setIncluded(place, true);
    const int ticked = controller.checkedCount();
    assert(ticked >= 2 && controller.stagedCount() == 1);
    const std::string late = rowsOf(controller)[static_cast<std::size_t>(place)].header.key;
    summary = saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    assert(summary.value("error").toString().isEmpty() && !summary.value("cancelled").toBool());
    assert(summary.value("written").toInt() == summary.value("total").toInt());
    QTest::qWait(50);
    assert(!keysListed(controller).count(late) && "written with it");
    assert(controller.checkedCount() == 0 && !session->dirty() && "and nothing is ticked anew");

    // Copying switched on after the tick: the save copies (#178). What the
    // switch says is read as the save starts.
    {
        using seabass::application::SyncAnalysisPolicy;
        SyncAnalysisPolicy::set(false, false);
        SyncAnalysisPolicy::setExperimentalEnabled(true);
        staged.clear();
        // Until one is of a track rekordbox analysed.
        for (std::size_t i = 0; i < rowsOf(controller).size() && controller.analysisOffNote().isEmpty(); ++i) {
            if (rowsOf(controller)[i].section == Section::CuesToEngine && !rowsOf(controller)[i].included) {
                controller.setIncluded(static_cast<int>(i), true);
                settle();
            }
        }
        assert(!controller.analysisOffNote().isEmpty() && "the fixture has such a track left");
        const auto idsNow = [&] { return session->pendingIds(); };
        const QStringList before = idsNow();
        SyncAnalysisPolicy::set(true, true);
        assert(controller.analysisOffNote().isEmpty());
        emit session->aboutToSave();
        std::cout << "  copying switched on: " << before.size() << " changes, then " << idsNow().size() << "\n";
        assert(idsNow().size() > before.size() && "the copying is staged with it");
        SyncAnalysisPolicy::reset();
    }
    // Discarded: the ticks go with it.
    session->discard();
    assert(controller.checkedCount() == 0 && controller.stagedCount() == 0 && !session->dirty());

    // Left with something selected, and opened again: said while it waits,
    // and no longer once it is saved or discarded. "Show Them" is no choice
    // and leaves it waiting.
    {
        const auto idle = [&](RekordboxExportSyncController &page) {
            waitUntilIdle(controller);
            waitUntilIdle(page);
        };
        const auto said = [](const RekordboxExportSyncController &page) {
            return page.statusMessage().contains(QStringLiteral("still waiting to be saved"));
        };
        const auto leaveWithACue = [&] {
            RekordboxExportSyncController page;
            analyze(page, stick);
            const int row = firstRow(page, Section::CuesToEngine);
            assert(row >= 0);
            page.setIncluded(row, true);
            assert(seabass::tests::waitUntil([&] { return page.stagedCount() == 1; }));
        };
        {
            RekordboxExportSyncController page;
            analyze(page, stick);
            int row = -1;
            for (std::size_t i = 0; i < rowsOf(page).size(); ++i) {
                if (rowsOf(page)[i].section == Section::Membership
                    && RekordboxExportSyncListModel::canKeepOut(rowsOf(page)[i])) {
                    row = static_cast<int>(i);
                }
            }
            assert(row >= 0);
            page.setKeptOut(row, true);
            assert(seabass::tests::waitUntil([&] { return session->dirty(); }));
            saveAndWait(session, page, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
            idle(page);
            assert(page.keptOutCount() == 1 && !session->dirty());
        }
        for (const bool saves : {true, false}) {
            leaveWithACue();
            assert(session->dirty());
            const QStringList waiting = session->pendingIds();
            RekordboxExportSyncController page;
            analyze(page, stick);
            assert(said(page) && page.checkedCount() == 0);
            page.showKeptOut();
            waitUntilIdle(page);
            QTest::qWait(50);
            assert(page.keptOutShown() && session->pendingIds() == waiting && "to look replaces nothing");
            assert(said(page));
            if (saves) {
                const QVariantMap written = saveAndWait(
                    session, page, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
                assert(written.value("error").toString().isEmpty() && written.value("written").toInt() == 1);
                idle(page);
            } else {
                session->discard();
            }
            assert(!session->dirty() && !said(page) && "nothing waits any more");
        }
    }
    std::cout << "case 27 (#570: a tick is the staging, a save writes what is ticked and offers the rest again) OK\n";
}

// 29. #651: the list read again gives back only what is still about the same.
//     One value moved on either side: that row is not chosen, and marked;
//     every other one keeps its tick, its answer or its no.
void testOldAnswersOnNewValues()
{
    namespace d = seabass::domain;
    const AsTheAppRuns live;
    const auto header = [](const std::string &key, std::vector<std::string> needs = {}, bool conflict = false) {
        d::EngineUpdateItemHeader h;
        h.key = key;
        h.dependsOn = std::move(needs);
        h.conflict = conflict;
        return h;
    };
    const auto hot = [](int pad, double at) {
        d::CuePoint cue;
        cue.kind = d::CuePoint::Kind::Hot;
        cue.hotCueNumber = pad;
        cue.positionMs = at;
        return cue;
    };
    const auto words = [&](const std::string &key, d::MetadataEdit::Field field) {
        d::MetadataEdit m;
        m.header = header(key);
        m.field = field;
        m.rekordbox.title = m.engine.title = "Tone";
        m.rekordbox.rating = m.rating = 2;
        m.engine.rating = 4;
        m.rekordbox.comment = m.comment = "warm up";
        m.engine.comment = "late";
        m.rekordbox.genre = m.genre = "House";
        m.engine.genre = "Techno";
        return m;
    };
    const auto cues = [&](const std::string &key, const std::string &track) {
        d::CueEdit c;
        c.header = header(key);
        c.header.cueItems = {d::CueItemState{key, "state"}};
        c.pathKey = track;
        c.plan.direction = d::SyncPlan::Direction::ToB;
        c.plan.match.trackA.cues = {hot(1, 1000.0), hot(2, 2000.0)};
        c.plan.match.trackB.cues = {hot(1, 5000.0)};
        c.plan.cuesToApply = c.plan.match.trackA.cues;
        return c;
    };
    const auto place = [&](const std::string &key, const std::string &list, const std::string &track,
                           d::MembershipEdit::Kind kind, std::vector<std::string> needs = {}) {
        d::MembershipEdit m;
        m.header = header(key, std::move(needs));
        m.playlistPath = list;
        m.pathKey = track;
        m.kind = kind;
        return m;
    };
    const auto question = [&](const std::string &key, d::EngineUpdateEdit rekordboxSide) {
        d::EngineUpdateConflict c;
        c.header = header(key, {}, true);
        c.rekordboxSide = "Take rekordbox's";
        c.engineSide = "Keep Engine's";
        c.rekordboxChoice.push_back(std::move(rekordboxSide));
        return c;
    };
    using Field = d::MetadataEdit::Field;
    using Kind = d::MembershipEdit::Kind;

    d::EngineUpdateProposal first;
    first.conflicts = {question("rating:q", words("rating:q", Field::Rating)),
                       question("comment:q", words("comment:q", Field::Comment)),
                       question("genre:q", words("genre:q", Field::Genre)), question("cue:q", cues("cue:q", "q"))};
    first.conflicts[3].header.cueItems = {d::CueItemState{"cue:q", "state"}};
    d::PlaylistDelete asked;
    asked.header = header("playlist:9");
    asked.path = "Asked";
    asked.engineMembers = 2;
    asked.members = {"m1", "m2"};
    first.conflicts.push_back(question("playlist:9", asked));
    d::PlaylistCreate create;
    create.header = header("playlist:7");
    create.path = "New";
    first.playlistsToCreate = {create};
    d::PlaylistRename rename;
    rename.header = header("playlist:3");
    rename.fromPath = "Old name";
    rename.toPath = "New name";
    first.playlistsToRename = {rename};
    d::PlaylistDelete gone = asked;
    gone.header = header("playlist:4");
    gone.path = "Gone";
    first.playlistsToDelete = {gone};
    d::TagEdit tag;
    tag.header = header("tag:t");
    tag.header.rekordboxState = "make";
    tag.tag = {"Mood", "Dark"};
    d::TagEdit tagGone = tag;
    tagGone.header.key = "tag-gone:t";
    tagGone.deletes = true;
    tagGone.tracksInEngine = 1;
    tagGone.engineIds = {11};
    first.tags = {tag, tagGone};
    d::TrackToRemove removal;
    removal.header = header("track:r");
    removal.pathKey = "r";
    removal.engine.title = "Tone R";
    removal.engine.cues = {hot(1, 1000.0)};
    const auto inList = [](const std::string &name) {
        d::PlaylistMembership in;
        in.name = name;
        return in;
    };
    removal.engine.playlists = {inList("One"), inList("Two")};
    first.tracksToRemove = {removal};
    first.membership = {place("member:7:y", "New", "y", Kind::Add, {"playlist:7"}),
                        place("member:5:x", "Five", "x", Kind::Add), place("member:5:z", "Five", "z", Kind::Remove),
                        place("order:6", "Six", "o", Kind::Remove), place("order:6", "Six", "o", Kind::Add)};
    first.metadataToEngine = {words("rating:p", Field::Rating), words("comment:p", Field::Comment),
                              words("genre:p", Field::Genre), words("rating:no", Field::Rating),
                              words("rating:out", Field::Rating)};
    first.cuesToEngine = {cues("cue:p", "p")};

    const auto at = [](const RekordboxExportSyncListModel &model, const std::string &key, bool asks) {
        for (std::size_t i = 0; i < model.rows().size(); ++i) {
            const Row &row = model.rows()[i];
            if (row.header.key == key && row.fromConflictUid < 0 && (row.section == Section::Conflicts) == asks) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const std::vector<std::string> ticked{"playlist:3", "playlist:4", "tag:t", "tag-gone:t", "track:r", "member:7:y",
                                          "member:5:x", "member:5:z", "order:6", "rating:p", "comment:p", "genre:p",
                                          "cue:p"};
    const std::vector<std::string> answered{"rating:q", "comment:q", "genre:q", "cue:q", "playlist:9"};
    // Chooses in `model`, reads `second` in its place, and checks that all is
    // chosen again but `lost`, which is marked instead.
    const auto readAgain = [&](const std::string &what, const d::EngineUpdateProposal &second,
                               const std::set<std::string> &lost) {
        RekordboxExportSyncListModel model;
        model.setProposal(first, "/stick");
        for (const std::string &key : ticked) {
            assert(model.setIncluded(at(model, key, false), true));
        }
        // Ticked and unticked: a no of the person's.
        model.setIncluded(at(model, "rating:no", false), true);
        model.setIncluded(at(model, "rating:no", false), false);
        assert(model.setKeptOut(at(model, "rating:out", false), true));
        for (const std::string &key : answered) {
            // Engine's side of the rating, as the finding has it.
            assert(model.resolveConflict(at(model, key, true), key != "rating:q"));
        }
        const RekordboxExportSyncListModel::Choices chosen = model.choices();
        model.setProposal(second, "/stick");
        model.choose(chosen);
        bool good = true;
        const auto expect = [&](const std::string &key, bool isChosen, const Row &row) {
            const bool shouldBe = !lost.count(key);
            if (isChosen != shouldBe || row.changedSinceChosen == shouldBe) {
                std::cerr << "FAIL: " << what << ": " << key << (isChosen ? " chosen again" : " not chosen")
                          << (row.changedSinceChosen ? ", marked\n" : ", not marked\n");
                good = false;
            }
        };
        for (const std::string &key : ticked) {
            if (const int i = at(model, key, false); i >= 0) {
                expect(key, model.rows()[static_cast<std::size_t>(i)].included, model.rows()[static_cast<std::size_t>(i)]);
            }
        }
        for (const std::string &key : answered) {
            const Row &row = model.rows()[static_cast<std::size_t>(at(model, key, true))];
            expect(key, row.resolvedSide == (key == "rating:q" ? QStringLiteral("engine") : QStringLiteral("rekordbox")), row);
        }
        const Row &no = model.rows()[static_cast<std::size_t>(at(model, "rating:no", false))];
        assert(!no.included);
        expect("rating:no", no.touched, no);
        const Row &out = model.rows()[static_cast<std::size_t>(at(model, "rating:out", false))];
        assert(!out.included);
        expect("rating:out", out.keptOut, out);
        // What was brought along comes with what needs it, and not alone.
        const Row &brought = model.rows()[static_cast<std::size_t>(at(model, "playlist:7", false))];
        assert(brought.included == !lost.count("member:7:y"));
        assert(good);
        // Nor does "Keep Engine's for the rest" or a section's tick take one.
        model.resolveAllConflicts(false, true);
        model.setSectionIncluded(Section::MetadataToEngine, true);
        for (const std::string &key : answered) {
            assert(!lost.count(key) || model.rows()[static_cast<std::size_t>(at(model, key, true))].resolvedSide.isEmpty());
        }
        for (const std::string &key : {std::string("rating:p"), std::string("comment:p"), std::string("genre:p")}) {
            assert(!lost.count(key) || !model.rows()[static_cast<std::size_t>(at(model, key, false))].included);
        }
    };

    readAgain("nothing changed", first, {});
    const auto moved = [&](const std::string &what, const std::set<std::string> &lost,
                           const std::function<void(d::EngineUpdateProposal &)> &change) {
        d::EngineUpdateProposal second = first;
        change(second);
        readAgain(what, second, lost);
    };
    const auto wordsOf = [](d::EngineUpdateConflict &c) -> d::MetadataEdit & {
        return std::get<d::MetadataEdit>(c.rekordboxChoice.front());
    };
    moved("a rating, exported again", {"rating:q"}, [&](auto &p) { wordsOf(p.conflicts[0]).rekordbox.rating = 5; });
    moved("a rating, Engine's", {"rating:q"}, [&](auto &p) { wordsOf(p.conflicts[0]).engine.rating = 1; });
    moved("a comment", {"comment:q"}, [&](auto &p) { wordsOf(p.conflicts[1]).rekordbox.comment = "peak"; });
    moved("a genre", {"genre:q"}, [&](auto &p) { wordsOf(p.conflicts[2]).engine.genre = "Dub"; });
    moved("ratings on offer", {"rating:p", "rating:no", "rating:out"}, [](auto &p) {
        for (auto &m : p.metadataToEngine) {
            m.rekordbox.rating = m.rating = 5;
        }
    });
    moved("a comment on offer", {"comment:p"}, [](auto &p) { p.metadataToEngine[1].engine.comment = "peak"; });
    moved("a genre on offer", {"genre:p"}, [](auto &p) { p.metadataToEngine[2].engine.genre = "Dub"; });

    // A cue: the same within a millisecond and in any colour, and no longer
    // when it moved, on either side.
    const auto cuesOf = [](d::EngineUpdateConflict &c) -> d::CueEdit & {
        return std::get<d::CueEdit>(c.rekordboxChoice.front());
    };
    moved("a cue read a sample off, in another colour", {}, [&](auto &p) {
        for (d::CueEdit *c : {&cuesOf(p.conflicts[3]), &p.cuesToEngine[0]}) {
            c->header.cueItems.front().rekordboxState = "rounded the other way";
            c->plan.match.trackA.cues[0].positionMs += 0.9;
            c->plan.match.trackA.cues[0].color = "#ff0000";
            c->plan.match.trackB.cues[0].color = "#00ff00";
            c->plan.cuesToApply[0].positionMs += 0.9;
        }
        p.conflicts[3].header.cueItems.front().rekordboxState = "rounded the other way";
        p.conflicts[3].header.rekordboxState = "rounded the other way";
    });
    moved("a hot cue moved in rekordbox", {"cue:q"},
          [&](auto &p) { cuesOf(p.conflicts[3]).plan.match.trackA.cues[1].positionMs = 2400.0; });
    moved("a hot cue moved in Engine", {"cue:p"},
          [](auto &p) { p.cuesToEngine[0].plan.match.trackB.cues[0].positionMs = 5400.0; });
    {
        // Listed by the first cue that differs: another key, the same track.
        d::EngineUpdateProposal second = first;
        second.cuesToEngine = {cues("cue:p2", "p")};
        RekordboxExportSyncListModel model;
        model.setProposal(first, "/stick");
        model.setIncluded(at(model, "cue:p", false), true);
        const auto chosen = model.choices();
        model.setProposal(second, "/stick");
        model.choose(chosen);
        const Row &row = model.rows()[static_cast<std::size_t>(at(model, "cue:p2", false))];
        assert(!row.included && row.changedSinceChosen && "known by its track");
    }

    moved("a rename to another name", {"playlist:3"}, [](auto &p) { p.playlistsToRename[0].toPath = "Third name"; });
    moved("as many tracks, but others", {"playlist:4", "playlist:9"}, [](auto &p) {
        p.playlistsToDelete[0].members = {"m1", "m3"};
        std::get<d::PlaylistDelete>(p.conflicts[4].rekordboxChoice.front()).members = {"m1", "m3"};
    });
    moved("its tracks in another order", {}, [](auto &p) { p.playlistsToDelete[0].members = {"m2", "m1"}; });
    moved("a playlist's order", {"order:6"}, [](auto &p) { p.membership[4].afterPathKey = "n"; });
    moved("the same moves of another order", {"order:6"}, [](auto &p) {
        p.membership[3].bothOrders = p.membership[4].bothOrders = "another";
    });
    moved("a new track's neighbour", {}, [](auto &p) { p.membership[1].afterPathKey = "n"; });
    moved("an id of another playlist", {"member:5:x", "member:5:z"}, [](auto &p) {
        p.membership[1].playlistPath = p.membership[2].playlistPath = "Another";
    });
    moved("what a tick brings", {"member:7:y"}, [](auto &p) { p.playlistsToCreate[0].path = "Newer"; });
    moved("a track to remove, with cues set since", {"track:r"},
          [&](auto &p) { p.tracksToRemove[0].engine.cues.push_back(hot(2, 9000.0)); });
    // A cancelled save has taken it out of one already.
    moved("a track to remove, in fewer playlists", {}, [](auto &p) { p.tracksToRemove[0].engine.playlists.pop_back(); });
    moved("a track to remove, in one more playlist", {"track:r"},
          [&](auto &p) { p.tracksToRemove[0].engine.playlists.push_back(inList("Three")); });
    moved("a track to remove, in as many playlists", {"track:r"},
          [&](auto &p) { p.tracksToRemove[0].engine.playlists[1] = inList("Three"); });
    moved("a My Tag", {"tag:t"}, [](auto &p) { p.tags[0].header.rekordboxState = "make, with another track"; });
    moved("a My Tag to delete, as many tracks", {"tag-gone:t"}, [](auto &p) { p.tags[1].engineIds = {12}; });

    // A question that is a plain offer now, under the same key: not ticked,
    // and marked.
    {
        d::EngineUpdateProposal second = first;
        second.conflicts.erase(second.conflicts.begin());
        second.metadataToEngine.push_back(words("rating:q", Field::Rating));
        RekordboxExportSyncListModel model;
        model.setProposal(first, "/stick");
        model.resolveConflict(at(model, "rating:q", true), true);
        const auto chosen = model.choices();
        model.setProposal(second, "/stick");
        model.choose(chosen);
        const Row &row = model.rows()[static_cast<std::size_t>(at(model, "rating:q", false))];
        assert(!row.included && row.changedSinceChosen);
        // Ticked by hand, it is chosen, and stays so in the list after that.
        assert(model.setIncluded(at(model, "rating:q", false), true));
        const auto again = model.choices();
        model.setProposal(second, "/stick");
        model.choose(again);
        const Row &now = model.rows()[static_cast<std::size_t>(at(model, "rating:q", false))];
        assert(now.included && !now.changedSinceChosen);
    }
    // The genre question about fewer tracks, as a cancelled save leaves it, is
    // still answered. One more track, or another genre, and it is asked again.
    {
        const auto asks = [&](const std::vector<std::string> &keys, const std::string &genreOfLast) {
            d::EngineUpdateConflict many = question(d::UnrecordedGenresItemKey, words(keys.front(), Field::Genre));
            many.rekordboxChoice.clear();
            for (const std::string &key : keys) {
                many.rekordboxChoice.push_back(words(key, Field::Genre));
                many.header.rekordboxState += key;
            }
            std::get<d::MetadataEdit>(many.rekordboxChoice.back()).rekordbox.genre = genreOfLast;
            d::EngineUpdateProposal p;
            p.conflicts = {many};
            return p;
        };
        const auto answeredIn = [&](const d::EngineUpdateProposal &second, bool rekordboxSide) {
            RekordboxExportSyncListModel model;
            model.setProposal(asks({"genre:1", "genre:2", "genre:3"}, "House"), "/stick");
            assert(model.resolveConflict(0, rekordboxSide));
            const auto chosen = model.choices();
            model.setProposal(second, "/stick");
            model.choose(chosen);
            const Row &row = model.rows()[0];
            assert(row.changedSinceChosen == row.resolvedSide.isEmpty() && "marked only where it is asked again");
            return !row.resolvedSide.isEmpty();
        };
        for (const bool side : {true, false}) {
            assert(answeredIn(asks({"genre:2", "genre:3"}, "House"), side));
            assert(!answeredIn(asks({"genre:2", "genre:3"}, "Dub"), side));
            assert(!answeredIn(asks({"genre:2", "genre:3", "genre:4"}, "House"), side));
        }
    }
    // One track unticked in the answer for many stays unticked.
    {
        d::EngineUpdateProposal genres;
        d::EngineUpdateConflict both = question(d::UnrecordedGenresItemKey, words("genre:1", Field::Genre));
        both.rekordboxChoice.push_back(words("genre:2", Field::Genre));
        genres.conflicts = {both};
        RekordboxExportSyncListModel model;
        model.setProposal(genres, "/stick");
        const auto rowOf = [&model](const std::string &key) {
            for (std::size_t i = 0; i < model.rows().size(); ++i) {
                if (model.rows()[i].header.key == key) {
                    return static_cast<int>(i);
                }
            }
            return -1;
        };
        assert(model.resolveConflict(0, true) && model.checkedCount() == 2);
        assert(model.setIncluded(rowOf("genre:2"), false));
        const auto chosen = model.choices();
        model.setProposal(genres, "/stick");
        model.choose(chosen);
        assert(model.checkedCount() == 1 && model.rows()[static_cast<std::size_t>(rowOf("genre:1"))].included);

        // Asked again as the other track's genre changed, and read once more
        // before it is answered: still unticked under the new answer. With
        // another genre of its own it is a track like any other.
        for (const bool ownChanged : {false, true}) {
            d::EngineUpdateProposal later = genres;
            std::get<d::MetadataEdit>(later.conflicts[0].rekordboxChoice[ownChanged ? 1 : 0]).rekordbox.genre = "Dub";
            model.setProposal(later, "/stick");
            model.choose(chosen);
            assert(model.rows()[0].resolvedSide.isEmpty() && model.checkedCount() == 0);
            const auto again = model.choices();
            model.setProposal(later, "/stick");
            model.choose(again);
            assert(model.resolveConflict(0, true));
            assert(model.rows()[static_cast<std::size_t>(rowOf("genre:1"))].included);
            assert(model.rows()[static_cast<std::size_t>(rowOf("genre:2"))].included == ownChanged);
        }

        // Nothing chosen, or discarded: the unticking goes with the rest.
        d::EngineUpdateProposal later = genres;
        std::get<d::MetadataEdit>(later.conflicts[0].rekordboxChoice[0]).rekordbox.genre = "Dub";
        model.setProposal(later, "/stick");
        model.choose(chosen);
        model.selectNone();
        assert(model.resolveConflict(0, true) && model.checkedCount() == 2);
    }
    // A question about one thing, its row unticked under the answer: so it
    // stays while the answer does. Asked again, here as the row would bring a
    // changed playlist along, the new answer ticks it.
    {
        d::EngineUpdateProposal one;
        d::MetadataEdit rating = words("rating:1", Field::Rating);
        rating.header.dependsOn = {"playlist:7"};
        one.conflicts = {question("rating:1", rating)};
        one.playlistsToCreate = {create};
        RekordboxExportSyncListModel model;
        model.setProposal(one, "/stick");
        const auto answerRow = [&model]() -> const Row & {
            const auto &rows = model.rows();
            const auto it = std::find_if(rows.begin(), rows.end(), [](const Row &row) { return row.fromConflictUid >= 0; });
            assert(it != rows.end());
            return *it;
        };
        assert(model.setIncluded(at(model, "playlist:7", false), true));
        assert(model.resolveConflict(0, true) && answerRow().included);
        assert(model.setIncluded(static_cast<int>(&answerRow() - model.rows().data()), false));
        const auto chosen = model.choices();
        model.setProposal(one, "/stick");
        model.choose(chosen);
        assert(!model.rows()[0].resolvedSide.isEmpty() && !answerRow().included);
        d::EngineUpdateProposal later = one;
        later.playlistsToCreate[0].path = "Newer";
        model.setProposal(later, "/stick");
        model.choose(chosen);
        assert(model.rows()[0].resolvedSide.isEmpty());
        assert(model.resolveConflict(0, true) && answerRow().included);
    }
    // A question for several tracks: one gone, the others are still answered;
    // one more, and nobody has answered for that.
    {
        const auto imported = [&](const std::string &track) {
            d::TrackToRemove r;
            r.header = header("track:" + track);
            r.pathKey = track;
            r.engine.title = track;
            d::PlaylistMembership in;
            in.name = "Lost";
            r.engine.playlists = {in};
            d::EngineUpdateConflict c = question("track:" + track, r);
            c.header.reason = d::EngineUpdateReason::NoBaselineImportedRow;
            return c;
        };
        d::EngineUpdateProposal three;
        three.conflicts = {imported("a"), imported("b"), imported("c")};
        d::EngineUpdateProposal fewer;
        fewer.conflicts = {imported("b"), imported("c")};
        d::EngineUpdateProposal more;
        more.conflicts = {imported("0"), imported("a"), imported("b"), imported("c")};
        for (const bool grows : {false, true}) {
            RekordboxExportSyncListModel model;
            model.setProposal(three, "/stick");
            assert(model.rows().size() == 1 && model.rows()[0].group.size() == 3);
            assert(model.resolveConflict(0, true));
            const auto chosen = model.choices();
            model.setProposal(grows ? more : fewer, "/stick");
            model.choose(chosen);
            assert(model.rows()[0].group.size() == (grows ? 4u : 2u));
            assert(model.rows()[0].resolvedSide.isEmpty() == grows && model.rows()[0].changedSinceChosen == grows);
            assert(model.checkedCount() == (grows ? 0 : 2));
        }
    }
    std::cout << "case 29 (#651: an answer is given again only to what it was given for) OK\n";
}

// 29b. #651, through the page: a save that writes nothing, and one of two
//     things chosen has changed on the stick by then. The list read afterwards
//     asks about that one again and stages the other.
void testOldAnswerAfterASaveThatWroteNothing(const fs::path &fixture)
{
    const AsTheAppRuns live;
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_old_answer");
    testing::giveRowsASampleRate(stick.engine);  // no cues without a rate (#433)
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);

    // Tracks to take out of Engine, the fewest that are asked about as one.
    int asked = -1;
    for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
        const Row &row = rowsOf(controller)[i];
        if (!row.group.empty()
            && (asked < 0 || row.group.size() < rowsOf(controller)[static_cast<std::size_t>(asked)].group.size())) {
            asked = static_cast<int>(i);
        }
    }
    assert(asked >= 0);
    const std::string group = rowsOf(controller)[static_cast<std::size_t>(asked)].header.key;
    const auto &removal = std::get<seabass::domain::TrackToRemove>(
        rowsOf(controller)[static_cast<std::size_t>(asked)].group.front().rekordboxChoice.front());
    const std::string engineId = removal.engine.sourceId;
    const int tracks = static_cast<int>(rowsOf(controller)[static_cast<std::size_t>(asked)].group.size());
    controller.resolveConflict(asked, true);
    const int cue = firstRow(controller, Section::CuesToEngine);
    assert(cue >= 0);
    const std::string cueKey = rowsOf(controller)[static_cast<std::size_t>(cue)].header.key;
    controller.setIncluded(cue, true);
    const int chosen = controller.checkedCount();
    assert(chosen > tracks);
    assert(seabass::tests::waitUntil([&] { return controller.stagedCount() == chosen; }));

    const bool set =
        testing::sqlExec(stick.db, "UPDATE Track SET comment = 'Written since' WHERE id = " + engineId + ";");
    assert(set);
    (void)set;
    std::vector<std::unique_ptr<PendingChange>> changes;
    changes.push_back(std::make_unique<StopsFirst>());
    for (const auto &change : session->pendingChanges()) {
        changes.push_back(std::make_unique<Forwarded>(change, false));
    }
    assert(session->replaceAll(QStringLiteral("rekordbox-export-sync"), std::move(changes)));
    const QVariantMap summary =
        saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    assert(summary.value("written").toInt() == 0);
    assert(seabass::tests::waitUntil([&] { return controller.stagedCount() == controller.checkedCount(); }));

    const auto rowAt = [&](const std::string &key) {
        for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
            if (rowsOf(controller)[i].header.key == key) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const int again = rowAt(group);
    assert(again >= 0);
    std::cout << "  " << chosen << " chosen, " << controller.checkedCount() << " chosen again\n";
    assert(rowsOf(controller)[static_cast<std::size_t>(again)].resolvedSide.isEmpty() && "not answered for the person");
    assert(rowsOf(controller)[static_cast<std::size_t>(again)].changedSinceChosen && "and it says why");
    assert(rowAt(cueKey) >= 0 && included(controller, rowAt(cueKey)) && "what did not change keeps its tick");
    for (const Row &row : rowsOf(controller)) {
        assert(!row.included || !row.edit || !std::holds_alternative<seabass::domain::TrackToRemove>(*row.edit));
    }
    // Answered on what the stick holds now, it is staged as before.
    controller.resolveConflict(again, true);
    assert(!rowsOf(controller)[static_cast<std::size_t>(rowAt(group))].changedSinceChosen);
    assert(controller.checkedCount() == chosen);
    assert(seabass::tests::waitUntil([&] { return controller.stagedCount() == chosen; }));
    session->discard();
    std::cout << "case 29b (#651: a save that wrote nothing gives no old answer to a new value) OK\n";
}

// 29c. #651: a save cancelled after the first of the genre question's tracks.
//     The rest is still answered: only Seabass has changed the stick.
void testAnswerAfterACancelledSave(const fs::path &fixture)
{
    namespace d = seabass::domain;
    const AsTheAppRuns live;
    const auto stick = testing::makeEngineChangeStick(fixture, "export_sync_answer_cancelled");
    testing::levelImportCounter(stick);
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    assert(controller.errorMessage().isEmpty());
    LibraryEditSession *session = sessionOf(stick);
    const auto question = [&] {
        for (std::size_t i = 0; i < rowsOf(controller).size(); ++i) {
            if (rowsOf(controller)[i].header.key == d::UnrecordedGenresItemKey) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    assert(question() >= 0);
    controller.resolveConflict(question(), true);
    const int tracks = controller.checkedCount();
    assert(tracks > 1);
    assert(seabass::tests::waitUntil([&] { return controller.stagedCount() == tracks; }));

    std::vector<std::unique_ptr<PendingChange>> changes;
    for (const auto &change : session->pendingChanges()) {
        changes.push_back(std::make_unique<Forwarded>(change, false));
        if (changes.size() == 1) {
            changes.push_back(std::make_unique<StopsFirst>());
        }
    }
    assert(session->replaceAll(QStringLiteral("rekordbox-export-sync"), std::move(changes)));
    const QVariantMap summary =
        saveAndWait(session, controller, [](LibraryEditSession *s, RekordboxExportSyncController &) { s->save(); });
    const int written = summary.value("written").toInt();
    std::cout << "  " << tracks << " genres answered, " << written << " written before the cancel\n";
    assert(written >= 1 && written < tracks);
    assert(question() >= 0);
    const Row &rest = rowsOf(controller)[static_cast<std::size_t>(question())];
    assert(static_cast<int>(rest.conflict->rekordboxChoice.size()) < tracks);
    assert(rest.resolvedSide == QStringLiteral("rekordbox") && "the rest is still answered");
    assert(!rest.changedSinceChosen && "and nothing says the stick changed");
    session->discard();
    std::cout << "case 29c (#651: a cancelled save leaves the rest of an answer as it was) OK\n";
}

std::vector<std::pair<std::string, std::function<void()>>> allCases(const fs::path &fixture)
{
    std::vector<std::pair<std::string, std::function<void()>>> cases{
        {"testOrderAndDetails", [&] { testOrderAndDetails(); }},
        {"testWaitingAnswers", [&] { testWaitingAnswers(); }},
        {"testMyTagRows", [&] { testMyTagRows(); }},
        {"testPlacesFollowTheirTrack", [&] { testPlacesFollowTheirTrack(); }},
        {"testNothingTickedAtOpening", [&] { testNothingTickedAtOpening(); }},
        {"testSafeOnesClearNoPad", [&] { testSafeOnesClearNoPad(); }},
        {"testTickIsStaging", [&] { testTickIsStaging(fixture); }},
        {"testOldAnswersOnNewValues", [&] { testOldAnswersOnNewValues(); }},
        {"testOldAnswerAfterASaveThatWroteNothing", [&] { testOldAnswerAfterASaveThatWroteNothing(fixture); }},
        {"testAnswerAfterACancelledSave", [&] { testAnswerAfterACancelledSave(fixture); }},
        {"testMyTagsAsTheAppRuns", [&] { testMyTagsAsTheAppRuns(); }},
        {"testMyTagsSaved", [&] { testMyTagsSaved(fixture); }},
        {"testChangedSinceChosen", [&] { testChangedSinceChosen(); }},
        {"testMetadataWords", [&] { testMetadataWords(); }},
        {"testProposalTicksAndAnswers", [&] { testProposalTicksAndAnswers(fixture); }},
        {"testSmallSave", [&] { testSmallSave(fixture); }},
        {"testOrderOnFirstRun", [&] { testOrderOnFirstRun(fixture); }},
        {"testOrderOfBeforeSeabass", [&] { testOrderOfBeforeSeabass(fixture); }},
        {"testUntickedIsOfferedAgain", [&] { testUntickedIsOfferedAgain(fixture); }},
        {"testDeclinedByDependency", [&] { testDeclinedByDependency(fixture); }},
        {"testMarkedIsNotDeclined", [&] { testMarkedIsNotDeclined(fixture); }},
        {"testCancelUnits", [&] { testCancelUnits(fixture); }},
        {"testEmptyAnswerWithARecord", [&] { testEmptyAnswerWithARecord(fixture); }},
        {"testReusedPlaylistId(Members)", [&] { testReusedPlaylistId(fixture, ReusedSave::Members); }},
        {"testReusedPlaylistId(Bare)", [&] { testReusedPlaylistId(fixture, ReusedSave::Bare); }},
        {"testReusedPlaylistId(OldLeft)", [&] { testReusedPlaylistId(fixture, ReusedSave::OldLeft); }},
        {"testReusedPlaylistId(NewLeft)", [&] { testReusedPlaylistId(fixture, ReusedSave::NewLeft); }},
        {"testReusedPlaylistId(Declined)", [&] { testReusedPlaylistId(fixture, ReusedSave::Declined); }},
        {"testReusedPlaylistId(RenameDeclined)", [&] { testReusedPlaylistId(fixture, ReusedSave::RenameDeclined); }},
        {"testReusedPlaylistId(MemberDeclined)", [&] { testReusedPlaylistId(fixture, ReusedSave::MemberDeclined); }},
        {"testReusedPlaylistId(CancelAfterDelete)", [&] { testReusedPlaylistId(fixture, ReusedSave::CancelAfterDelete); }},
        {"testReusedPlaylistId(CancelBeforeBoth)", [&] { testReusedPlaylistId(fixture, ReusedSave::CancelBeforeBoth); }},
        {"testReusedPlaylistId(CancelAfterDeleteMemberUnticked)", [&] { testReusedPlaylistId(fixture, ReusedSave::CancelAfterDeleteMemberUnticked); }},
        {"testReusedPlaylistId(CancelBeforeBothMemberUnticked)", [&] { testReusedPlaylistId(fixture, ReusedSave::CancelBeforeBothMemberUnticked); }},
        {"testReusedPlaylistId(CancelBeforeBothCreateUnticked)", [&] { testReusedPlaylistId(fixture, ReusedSave::CancelBeforeBothCreateUnticked); }},
        {"testReusedPlaylistId(CancelBeforeBothMarked)", [&] { testReusedPlaylistId(fixture, ReusedSave::CancelBeforeBothMarked); }},
        {"testRenamedWithATwiceListedTrack", [&] { testRenamedWithATwiceListedTrack(fixture); }},
        {"testReusedAtASharedPath", [&] { testReusedAtASharedPath(fixture); }},
        {"testUnsureReuse(Rekordbox)", [&] { testUnsureReuse(fixture, UnsureSave::Rekordbox); }},
        {"testUnsureReuse(Engine)", [&] { testUnsureReuse(fixture, UnsureSave::Engine); }},
        {"testUnsureReuse(CancelAfterCreate)", [&] { testUnsureReuse(fixture, UnsureSave::CancelAfterCreate); }},
        {"testUnsureReuse(CancelAfterDelete)", [&] { testUnsureReuse(fixture, UnsureSave::CancelAfterDelete); }},
        {"testUnsureReuse(EngineAdded)", [&] { testUnsureReuse(fixture, UnsureSave::EngineAdded); }},
        {"testUnsureReuse(EngineAddedCancel)", [&] { testUnsureReuse(fixture, UnsureSave::EngineAddedCancel); }},
        {"testAnalysisOffSaid", [&] { testAnalysisOffSaid(fixture); }},
        {"testDamagedEngineRow", [&] { testDamagedEngineRow(fixture); }},
        {"testSlashNameCreate", [&] { testSlashNameCreate(fixture); }},
        {"testGenreSync", [&] { testGenreSync(fixture); }},
        {"testGenreKeptEngine", [&] { testGenreKeptEngine(fixture); }},
        {"testGenreLeavesAnalysisAlone", [&] { testGenreLeavesAnalysisAlone(fixture); }},
        {"testOpenGenreQuestionLetsTheRecordMoveOn", [&] { testOpenGenreQuestionLetsTheRecordMoveOn(fixture); }},
        {"testAnalysisFolderMoveKeepsTheRecord", [&] { testAnalysisFolderMoveKeepsTheRecord(fixture); }},
        {"testGenreQuestionTiming", [&] { testGenreQuestionTiming(); }},
        {"testTwinRowAnswer", [&] { testTwinRowAnswer(fixture); }},
        {"testDamagedPdbEntry", [&] { testDamagedPdbEntry(fixture); }},
        {"testUnreadEnginePlaylists", [&] { testUnreadEnginePlaylists(fixture); }},
    };
    for (const auto &[since, name] : ratingSinceNames()) {
        cases.emplace_back("rating " + name, [&fixture, since = since] { testOneLibraryRatingSinceRead(fixture, since); });
    }
    return cases;
}

// Runs one case and removes what it left. Kept until the end, the sticks of
// all cases are over 100,000 small files, more than a disk of 6 GB with 32 KB
// blocks holds. A case that fails stops the test before that, so its files
// stay for a look.
void runCase(const std::function<void()> &run)
{
    const auto left = [] {
        std::set<fs::path> found;
        std::error_code ec;
        for (fs::directory_iterator it(testing::scratchRoot(), ec), end; !ec && it != end; it.increment(ec)) {
            found.insert(it->path());
        }
        return found;
    };
    const std::set<fs::path> before = left();
    run();
    for (const fs::path &path : left()) {
        if (!before.contains(path)) {
#if defined(_WIN32)
            testing::detail::removeTreeWindows(L"\\\\?\\" + fs::absolute(path).lexically_normal().native());
#else
            std::error_code ec;
            fs::remove_all(path, ec);
#endif
        }
    }
}

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: rekordbox_export_sync_controller_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    // "part N M": every Mth case from the Nth on.
    const bool part = argc >= 5 && std::string(argv[2]) == "part";
    const fs::path scratch = testing::scratchRoot()
        / (part ? "rekordbox_export_sync_controller_test_" + std::string(argv[3]) : "rekordbox_export_sync_controller_test");
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    // Tests what a selection stages: the list opens ticked, and stageSelected()
    // stages it.
    seabass::gui::RekordboxExportSyncController::setStageByHandForTesting(true);

    // One case alone, for a quick red/green run (argv[2]: a to f of
    // 14, or "waiting" for 15).
    if (part) {
        const std::size_t first = std::stoul(argv[3]);
        const std::size_t parts = std::stoul(argv[4]);
        const auto cases = allCases(fixture);
        if (parts == 0 || first >= parts) {
            std::cerr << "no part " << first << " of " << parts << "\n";
            return 2;
        }
        for (std::size_t i = first; i < cases.size(); i += parts) {
            std::cout << "running " << cases[i].first << std::endl;
            runCase(cases[i].second);
        }
        std::cout << "rekordbox_export_sync_controller_test: part " << first << " of " << parts << " OK\n";
        return 0;
    }

    if (argc >= 3) {
        const std::string which = argv[2];
        if (which == "waiting") {
            testWaitingAnswers();
            testPlacesFollowTheirTrack();
            testMyTagRows();
            return 0;
        }
        if (which == "opening") {
            testNothingTickedAtOpening();
            testSafeOnesClearNoPad();
            return 0;
        }
        if (which == "mytags") {
            testMyTagsAsTheAppRuns();
            testMyTagsSaved(fixture);
            return 0;
        }
        if (which == "tick") {
            testTickIsStaging(fixture);
            return 0;
        }
        if (which == "oldanswers") {
            testOldAnswersOnNewValues();
            testOldAnswerAfterASaveThatWroteNothing(fixture);
            testAnswerAfterACancelledSave(fixture);
            return 0;
        }
        if (which == "marked") {
            testChangedSinceChosen();
            testMarkedIsNotDeclined(fixture);
            return 0;
        }
        if (which == "analysisoff") {
            testAnalysisOffSaid(fixture);
            return 0;
        }
        if (which == "damaged") {
            testDamagedEngineRow(fixture);
            return 0;
        }
        if (which == "rating") {
            if (argc >= 4) {
                for (const auto &[since, name] : ratingSinceNames()) {
                    if (name == argv[3]) {
                        testOneLibraryRatingSinceRead(fixture, since);
                        return 0;
                    }
                }
                std::cerr << "unknown rating case " << argv[3] << "\n";
                return 2;
            }
            for (const auto &[since, name] : ratingSinceNames()) {
                testOneLibraryRatingSinceRead(fixture, since);
            }
            return 0;
        }
        if (which == "damagedpdb") {
            testDamagedPdbEntry(fixture);
            return 0;
        }
        if (which == "twinrow") {
            testTwinRowAnswer(fixture);
            return 0;
        }
        if (which == "genretiming") {
            testGenreQuestionTiming();
            return 0;
        }
        if (which == "analysisfolder") {
            testAnalysisFolderMoveKeepsTheRecord(fixture);
            return 0;
        }
        if (which == "genreopen") {
            testOpenGenreQuestionLetsTheRecordMoveOn(fixture);
            return 0;
        }
        if (which == "genreanalysis") {
            testGenreLeavesAnalysisAlone(fixture);
            return 0;
        }
        if (which == "genre") {
            testGenreSync(fixture);
            testGenreKeptEngine(fixture);
            return 0;
        }
        if (which == "slash") {
            testSlashNameCreate(fixture);
            return 0;
        }
        const std::map<std::string, UnsureSave> cases{{"a", UnsureSave::Rekordbox},
                                                      {"b", UnsureSave::Engine},
                                                      {"c", UnsureSave::CancelAfterCreate},
                                                      {"d", UnsureSave::CancelAfterDelete},
                                                      {"e", UnsureSave::EngineAdded},
                                                      {"f", UnsureSave::EngineAddedCancel}};
        const auto it = cases.find(which);
        if (it == cases.end()) {
            std::cerr << "unknown case " << which << "\n";
            return 2;
        }
        testUnsureReuse(fixture, it->second);
        return 0;
    }

    for (const auto &[name, run] : allCases(fixture)) {
        runCase(run);
    }
    std::cout << "rekordbox_export_sync_controller_test: all cases OK\n";
    return 0;
}
