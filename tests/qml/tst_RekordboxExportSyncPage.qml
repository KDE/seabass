// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "NarrowWindow.js" as NarrowWindow
import "WheelStep.js" as WheelStep

// RekordboxExportSyncPage.qml over a copy of the committed anonymized
// stick (never the fixture), its real controller running. The fixture is
// in "Sync Needed" state with no record of an earlier save, so the page
// shows the numbers rekordbox_export_sync_controller_test pins: 1 playlist
// to create, 925 membership rows, 1246 conflicts on 960 rows, 1160 of Engine's own and
// 17 playlists only Engine has.
//
// Through the page: the conflicts head the list, the section headers carry
// those counts, the first-run sentence and the legend of the three
// directions are said, a section checkbox selects its rows, unticking the
// new playlist's create unticks its members, a conflict answered toward
// rekordbox shows its side and adds the removal, every conflict answered
// and cleared from the section's header, a row opened to its details,
// the header folded while the list scrolls, and a small selection staged
// and saved through the host's "Sync Engine" lands, the page analyses
// again and offers Undo. One left line. Screenshots when
// SEABASS_SCREENSHOT_DIR is set.
//
// Split in two on 2026-12-20 (the rows from the fifteenth case on are in
// tst_RekordboxExportSyncRows.qml): one file of 27 cases took 263 s to 335 s
// per style lane. The read-only cases share one copy of the fixture, so the
// process-wide catalog cache serves each analysis after the first; the one
// case that saves takes a copy of its own.
TestCase {
    id: testCase
    name: "RekordboxExportSyncPage"
    width: 1200
    height: 800
    visible: true
    when: windowShown

    // The window's one message card (#546): a page says what it did to the
    // nearest sayDone above it, here as Main.qml's window does.
    ToastHost {
        id: toastHost
        objectName: "toastHost"
        anchors.fill: parent
        z: 2000
    }
    function sayDone(text, options) {
        toastHost.say(text, options);
    }

    AppSettingsController { id: realAppSettings }
    PlaybackController { id: realPlayback }

    SignalSpy {
        id: cuesAtZeroSpy
        signalName: "cuesAtZeroRequested"
    }

    // tests/qml/ -> tests/fixtures/anonymized_library (see tst_JunkCuePage).
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    // RekordboxExportSyncListModel's roles (Qt::UserRole + 1 onwards), for
    // reading rows that are not in view.
    readonly property var role: ({
        section: 257, sectionIndex: 258, kind: 259, key: 260, title: 261, artist: 262, detail: 263,
        reason: 264, isConflict: 265, rekordboxChoiceLabel: 266, engineChoiceLabel: 267, resolvedSide: 268,
        included: 269, dependsOn: 270, staged: 271, stagedDescription: 272, direction: 273, fromConflict: 274,
        details: 275, hasTrack: 276, artworkPath: 277, fallbackArtworkPath: 278, cueSides: 279, playTrack: 280,
    })

    Component {
        id: pageComponent
        RekordboxExportSyncPage {
            width: 1180
            height: 780
            stickLabel: "TESTSTICK"
            rekordboxPath: ""
            enginePath: ""
            appSettingsController: realAppSettings
            playbackController: realPlayback
        }
    }

    // The numbers above are rekordbox_export_sync_controller_test's, which
    // runs with Experimental off and so copies no analysis. Copying is on
    // by default (#178), and with Experimental on here it would add the
    // fixture's analysis conflicts (#136); switched off for every case,
    // as someone may have it, and put back after.
    property var analysisCopyWas: []
    function initTestCase() {
        analysisCopyWas = [realAppSettings.copyBeatGridsOnSync, realAppSettings.copyWaveformsOnSync];
        realAppSettings.copyBeatGridsOnSync = false;
        realAppSettings.copyWaveformsOnSync = false;
    }
    function cleanupTestCase() {
        realAppSettings.copyBeatGridsOnSync = analysisCopyWas[0];
        realAppSettings.copyWaveformsOnSync = analysisCopyWas[1];
    }
    function init() {
        toastHost.clear();
        realAppSettings.copyBeatGridsOnSync = false;
        failOnWarning(/TypeError/);
        failOnWarning(/ReferenceError/);
        failOnWarning(/is not a function/);
        failOnWarning(/Unable to assign/);
        failOnWarning(/Cannot read property/);
    }

    // withCovers: every Engine track names one real cover on the copy
    // (StickFixture::stickCopyWithEngineCovers). fresh: a copy of its own,
    // for a test that saves to the stick, and every other test shares one
    // copy per variant, so the process-wide catalog cache serves each
    // analysis after the first from RAM instead of re-reading the stick
    // (a copy of the fixture costs several seconds here, and this file
    // opens a page nineteen times). The shared copy is never written
    // through: a test that saves passes fresh and gets a copy of its own.
    property string sharedStick: ""
    property string sharedStickWithCovers: ""
    function openOnAFreshCopy(withCovers, fresh) {
        let stick;
        if (fresh) {
            stick = withCovers ? stickFixture.stickCopyWithEngineCovers(testCase.fixtureRoot)
                               : stickFixture.stickCopy(testCase.fixtureRoot);
            verify(stick.length > 0, "the fixture must copy");
        } else if (withCovers) {
            if (sharedStickWithCovers === "") {
                sharedStickWithCovers = stickFixture.stickCopyWithEngineCovers(testCase.fixtureRoot);
                verify(sharedStickWithCovers.length > 0, "the fixture must copy");
            }
            stick = sharedStickWithCovers;
        } else {
            if (sharedStick === "") {
                sharedStick = stickFixture.stickCopy(testCase.fixtureRoot);
                verify(sharedStick.length > 0, "the fixture must copy");
            }
            stick = sharedStick;
        }
        // A tick stages (#570), and the session outlives the page: what the
        // test before this one left there is not this one's.
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
        if (session !== null && session.pendingCount > 0) {
            session.discard();
        }
        const page = createTemporaryObject(pageComponent, testCase,
            {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null, "the page must instantiate");
        tryVerify(() => page.controller.analyzed || page.controller.errorMessage.length > 0, 120000,
                  "the analysis lands");
        tryCompare(page.controller, "busy", false, 120000);
        compare(page.controller.errorMessage, "");
        waitForRendering(page);
        // The header's description takes its height a polish after the
        // analysis lands; on a slow build that is after the first frame.
        tryVerify(() => findChild(page.header, "headerDetails").visible, 5000, "the header lays out");
        return page;
    }

    function listOf(page) {
        return findChild(page, "rowsList");
    }
    function rowData(page, i, name) {
        const rows = page.controller.rows;
        return rows.data(rows.index(i, 0), testCase.role[name]);
    }
    function rowCount(page) {
        return page.controller.rows.rowCount();
    }
    function firstRowWhere(page, predicate) {
        for (let i = 0; i < rowCount(page); ++i) {
            if (predicate(i)) {
                return i;
            }
        }
        return -1;
    }
    function rowsDependingOn(page, key) {
        const out = [];
        for (let i = 0; i < rowCount(page); ++i) {
            if (rowData(page, i, "dependsOn").indexOf(key) >= 0) {
                out.push(i);
            }
        }
        return out;
    }
    // The delegate of model row i, scrolled into view: the view's index
    // differs past a folded section (page.viewIndexOf).
    function rowItem(page, i) {
        const list = listOf(page);
        const v = page.viewIndexOf(i);
        verify(v >= 0, "row " + i + " is in the view, not folded away");
        list.positionViewAtIndex(v, ListView.Beginning);
        waitForRendering(list);
        const item = list.itemAtIndex(v);
        verify(item !== null, "row " + i + " is in view");
        return item;
    }
    // A section header, scrolled into view with its first row.
    function sectionHeader(page, name) {
        const first = firstRowWhere(page, (i) => rowData(page, i, "section") === name);
        verify(first >= 0, name + " has rows");
        const list = listOf(page);
        list.positionViewAtIndex(page.viewIndexOf(first), ListView.Center);
        waitForRendering(list);
        const header = findChildWhere(list, (o) => o.objectName === "sectionHeader_" + name && o.visible);
        verify(header !== null, "the " + name + " header is up");
        return header;
    }
    function sectionCountText(page, name) {
        return findChild(sectionHeader(page, name), "sectionCount").text;
    }
    function leftOf(page, item) {
        return Math.round(item.mapToItem(page, 0, 0).x);
    }
    // The new playlist's create: the first row of the playlists section.
    function createRow(page) {
        const create = firstRowWhere(page, (i) => rowData(page, i, "kind") === "createPlaylist");
        verify(create >= 0, "the fixture proposes a playlist");
        return create;
    }

    function test_analyzesOnOpenAndShowsTheCountsAndTheFirstRunRule() {
        const page = openOnAFreshCopy();
        compare(page.controller.hasBaseline, false);
        // The questions first: the only rows that need an answer.
        compare(rowData(page, 0, "section"), "conflicts");
        compare(rowData(page, 0, "sectionIndex"), 0);
        compare(page.firstSection, "conflicts");
        compare(sectionCountText(page, "playlists"), "1");
        compare(sectionCountText(page, "membership"), "925");
        compare(sectionCountText(page, "conflicts"), "960");
        compare(sectionCountText(page, "engineOwnKept"), "1160");
        compare(sectionCountText(page, "engineOnlyPlaylists"), "17");
        compare(findChild(sectionHeader(page, "membership"), "sectionTitle").text, "Playlist membership");
        // sectionHeader() scrolled the list to each section, which folds
        // the header (test_scrollingFoldsTheHeader); back at the top it
        // unfolds. On a fast build the checks below used to run inside the
        // fold's animation and pass; on a slow one the fold had finished.
        listOf(page).positionViewAtBeginning();
        const intro = findChild(page.header, "introLabel");
        tryVerify(() => intro.visible, 2000, "the header unfolds at the top");
        compare(intro.text, "No earlier record of this stick. What rekordbox has and Engine DJ lacks is taken as added "
                + "in rekordbox and is offered; what Engine DJ has and rekordbox lacks is left for you to decide. "
                + "Anything you leave undecided stays as it is and is asked again next time.");
        verify(intro.visible);
        compare(findChild(page.header, "conflictFigure").value, "960");
        // Nothing is ticked at opening, and nothing waits to be saved (#570).
        compare(findChild(page.header, "checkedFigure").value, "0");
        compare(findChild(page.header, "checkedFigure").label, "selected");
        compare(page.controller.stagedCount, 0);
        const safe = page.controller.safeCounts.safe;
        verify(safe > 0 && safe <= 952, "of the 952 offered: " + safe);
        compare(findChild(page.header, "safeButton").text, "All the safe ones (" + safe + ")");
        compare(findChild(page.header, "safeButton").enabled, true);
        compare(findChild(page.header, "selectNoneButton").enabled, false, "nothing is selected");
        const said = findChild(page.header, "selectionLabel");
        verify(said.visible);
        compare(said.text.indexOf("Sync Engine writes what you select. The rest stays as it is and is offered again at "
                                  + "the next sync."), 0, said.text);
        // What the three directions mean, one line each, the chip as rows
        // show it.
        const chips = [];
        const texts = [];
        for (const name of ["to Engine", "back to rekordbox", "kept"]) {
            const chip = findChildWhere(page.header, (o) => o.objectName === "legendChip" && o.label === name);
            verify(chip !== null && chip.visible, "the legend shows the " + name + " chip");
            chips.push(chip);
        }
        compare(chips[0].badgeColor, Theme.accent);
        compare(chips[1].badgeColor, Theme.warnText);
        compare(chips[2].badgeColor, Theme.textMuted);
        const legendTexts = findChildrenWhere(page.header, (o) => o.objectName === "legendText").map((o) => o.text);
        compare(legendTexts, ["Will write into the Engine library so it matches rekordbox",
                              "Cues or ratings Seabass had put on the rekordbox side that the export dropped will go "
                              + "back onto it",
                              "Engine's own, nothing will be written"]);
        // Engine's own carry no checkbox, nor does a conflict; a writable row does.
        const kept = firstRowWhere(page, (i) => rowData(page, i, "section") === "engineOwnKept");
        page.toggleSection("engineOwnKept");
        compare(findChild(rowItem(page, kept), "rowCheck").visible, false);
        compare(findChild(rowItem(page, 0), "rowCheck").visible, false);
        compare(findChild(rowItem(page, createRow(page)), "rowCheck").visible, true);
    }

    // Depth first over children, in order.
    function findChildrenWhere(item, predicate) {
        let out = [];
        if (predicate(item)) {
            out.push(item);
        }
        for (let i = 0; i < item.children.length; ++i) {
            out = out.concat(findChildrenWhere(item.children[i], predicate));
        }
        return out;
    }
    function findChildWhere(item, predicate) {
        const all = findChildrenWhere(item, predicate);
        return all.length > 0 ? all[0] : null;
    }

    // #508: a track entry of export.pdb that does not read leaves the
    // track out of the Sync. The page says so above the list, with the
    // count and what to do, and never that the stick is in sync. The
    // shared copies have no such entry: no note there.
    function test_aTrackEntryLeftOutIsSaid() {
        const shared = openOnAFreshCopy(false, false);
        compare(findChild(shared, "tracksLeftOutNotice").visible, false, "a whole library: no note");

        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        verify(stickFixture.damageOneTrackEntry(stick), "a track entry to damage");
        const page = createTemporaryObject(pageComponent, testCase,
            {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        tryVerify(() => page.controller.analyzed || page.controller.errorMessage.length > 0, 120000);
        tryCompare(page.controller, "busy", false, 120000);
        compare(page.controller.errorMessage, "", "one damaged track entry does not stop Sync");
        const notice = findChild(page, "tracksLeftOutNotice");
        verify(notice !== null, "the page has the notice");
        tryCompare(notice, "visible", true);
        compare(notice.text, "1 track could not be read from export.pdb, because its entry is damaged, so this Sync "
                + "leaves it out, and removes no track from Engine DJ until it reads. Export your library from "
                + "rekordbox again.");
        verify(findChild(page, "explanationLabel").text.indexOf("in sync") < 0, "never said to be in sync");
    }

    function test_aSectionCheckboxTicksItsRows() {
        const page = openOnAFreshCopy();
        const check = findChild(sectionHeader(page, "membership"), "sectionCheck_membership");
        verify(check.visible);
        compare(check.checked, false, "no row starts ticked");
        mouseClick(check);
        compare(page.controller.sectionCheckedCounts["membership"], 925);
        // And the new playlist 14 of them go into.
        compare(page.controller.checkedCount, 925 + 1);
        compare(findChild(page.header, "checkedFigure").value, String(925 + 1));
        compare(check.checked, true);
        mouseClick(check);
        compare(page.controller.sectionCheckedCounts["membership"], 0);
        compare(page.controller.checkedCount, 0, "nor the playlist, which would be empty");
        compare(check.checked, false);
        // No section-wide box where a tick writes nothing.
        compare(findChild(sectionHeader(page, "conflicts"), "sectionCheck_conflicts").visible, false);
    }

    // The two buttons for the whole page (#570), and that a tick stages.
    function test_allTheSafeOnesAndNone() {
        const page = openOnAFreshCopy();
        const safeButton = findChild(page.header, "safeButton");
        const none = findChild(page.header, "selectNoneButton");
        const left = safeButton.x;
        const height = page.header.height;
        mouseClick(safeButton);
        compare(page.controller.errorMessage, "");
        verify(page.controller.checkedCount >= page.controller.safeCounts.safe);
        compare(page.controller.safeCounts.left, 0);
        compare(page.controller.sectionCheckedCounts["tracksToRemove"] || 0, 0, "no removal is one of them");
        compare(page.controller.conflictCount, 960, "and no question is answered");
        compare(safeButton.enabled, false);
        compare(safeButton.tip, "All of them are selected");
        tryVerify(() => page.controller.stagedCount === page.controller.checkedCount, 5000, "staged as it is ticked");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(page.rekordboxPath));
        verify(session.dirty);
        const save = findChild(page, "saveButton");
        tryVerify(() => save.visible && save.enabled, 5000, "Sync Engine is offered");
        waitForRendering(page);
        compare(safeButton.x, left, "the buttons stay where they are");
        compare(page.header.height, height, "and so does the list");
        verify(none.enabled);
        mouseClick(none);
        compare(page.controller.checkedCount, 0);
        tryCompare(session, "dirty", false, 5000, "leaving asks nothing");
        compare(page.controller.stagedCount, 0);
        compare(none.enabled, false);
    }

    function test_uncheckingTheNewPlaylistUnticksItsMembers() {
        const page = openOnAFreshCopy();
        const create = createRow(page);
        compare(rowData(page, create, "section"), "playlists");
        compare(rowData(page, create, "title"), "Playlist 01");
        const members = rowsDependingOn(page, rowData(page, create, "key"));
        compare(members.length, 14);
        const check = findChild(rowItem(page, create), "rowCheck");
        mouseClick(check);
        compare(rowData(page, create, "included"), true);
        for (const m of members) {
            compare(rowData(page, m, "included"), true, "member " + m + " comes with its playlist");
        }
        mouseClick(check);
        compare(rowData(page, create, "included"), false);
        compare(page.expandedIndex, -1, "the box takes its own click; the row stays closed");
        for (const m of members) {
            compare(rowData(page, m, "included"), false, "member " + m + " goes with its playlist");
        }
        const member = rowItem(page, members[0]);
        compare(findChild(member, "rowCheck").checked, false, "the member's box shows it");
    }

    function test_aConflictAnsweredTowardRekordboxShowsItsSideAndAddsTheRemoval() {
        const page = openOnAFreshCopy();
        const conflict = firstRowWhere(page, (i) => rowData(page, i, "kind") === "conflict"
            && rowData(page, i, "rekordboxChoiceLabel").length > 0 && rowData(page, i, "engineChoiceLabel").length > 0);
        verify(conflict >= 0);
        const key = rowData(page, conflict, "key");
        const removalsBefore = page.controller.sectionCounts["tracksToRemove"];
        let item = rowItem(page, conflict);
        const rekordboxButton = findChild(item, "rekordboxChoiceButton");
        const engineButton = findChild(item, "engineChoiceButton");
        verify(rekordboxButton.visible && engineButton.visible, "both sides are offered");
        compare(rekordboxButton.text, rowData(page, conflict, "rekordboxChoiceLabel"));
        compare(engineButton.text, rowData(page, conflict, "engineChoiceLabel"));
        compare(findChild(item, "rowCheck").visible, false, "a conflict is answered, not ticked");
        compare(findChild(item, "chosenSideLabel").visible, false);
        mouseClick(rekordboxButton);
        compare(page.controller.sectionCounts["tracksToRemove"], removalsBefore + 1);
        compare(page.controller.conflictCount, 959);
        // The answer's row goes after the conflicts: the conflict stays.
        const answered = firstRowWhere(page, (i) => rowData(page, i, "isConflict") && rowData(page, i, "key") === key);
        compare(rowData(page, answered, "resolvedSide"), "rekordbox");
        item = rowItem(page, answered);
        compare(findChild(item, "chosenSideLabel").visible, true);
        compare(findChild(item, "chosenSideLabel").text, "rekordbox's side chosen");
        compare(findChild(item, "rekordboxChoiceButton").highlighted, true);
        const removal = firstRowWhere(page, (i) => rowData(page, i, "section") === "tracksToRemove"
            && rowData(page, i, "fromConflict"));
        verify(removal >= 0);
        compare(rowData(page, removal, "key"), key);
        compare(rowData(page, removal, "included"), true);
        compare(findChild(rowItem(page, removal), "directionChip").label, "to Engine");
        // Undo choice takes it back.
        mouseClick(findChild(rowItem(page, answered), "undoChoiceButton"));
        compare(page.controller.sectionCounts["tracksToRemove"], removalsBefore);
        compare(page.controller.conflictCount, 960);
        compare(answered, conflict);
    }

    // The first line says what the page is for; the overview bar's legend
    // counts what the model holds, by category, and leaves out what is
    // empty; the conflicts are not in it.
    function test_explanationAndOverview() {
        const page = openOnAFreshCopy();
        const explanation = findChild(page.header, "explanationLabel");
        verify(explanation.visible);
        compare(explanation.text, "rekordbox has changed the library on this stick. This page brings everything back "
                + "in step with Engine DJ.");
        compare(explanation.color, Theme.text);
        verify(explanation.mapToItem(page, 0, 0).y < findChild(page.header, "introLabel").mapToItem(page, 0, 0).y,
               "it comes before the intro");
        // What the proposal does is said in the bar's legend, not a line
        // of its own.
        compare(findChild(page.header, "summaryLabel"), null);
        compare(findChild(page.header, "overviewNothing").visible, false);
        // Counted here off the rows.
        let added = 0, created = 0, changed = 0, removed = 0, other = 0;
        for (let i = 0; i < rowCount(page); ++i) {
            const section = rowData(page, i, "section");
            const kind = rowData(page, i, "kind");
            if (section === "tracksToAdd") {
                ++added;
            } else if (section === "tracksToRemove" || kind === "removeMember" || kind.startsWith("delete")) {
                ++removed;
            } else if (kind.startsWith("create")) {
                ++created;
            } else if (kind === "renamePlaylist") {
                ++other;
            } else if (["membership", "metadataToEngine", "cuesToEngine", "restoresToRekordbox"].indexOf(section) >= 0) {
                ++changed;
            }
        }
        compare(changed, 951);
        compare(created, 1);
        const legendText = (key) => findChild(findChildWhere(page.header, (o) => o.objectName === "overviewLegend_" + key),
                                              "overviewLegendText").text;
        compare(legendText("newPlaylists"), "1 playlist created");
        compare(legendText("changed"), "779 tracks moved between playlists, 1 rating, comment or genre changed, 17 tracks' cues changed, 8 restores onto rekordbox");
        const expected = {newTracks: added, newPlaylists: created, changed: changed, removed: removed, other: other};
        verify(findChild(page.header, "overview").visible);
        for (const key in expected) {
            compare(page.controller.categoryCounts[key], expected[key], key);
            const entry = findChildWhere(page.header, (o) => o.objectName === "overviewLegend_" + key);
            verify(entry !== null, key + " has a legend entry");
            compare(entry.visible, expected[key] > 0, key + " shows only with something in it");
            // Said in tracks and playlists, as the controller counts them.
            compare(findChild(entry, "overviewLegendText").text, page.controller.legendTexts[key] || "");
            compare((page.controller.legendTexts[key] || "").length > 0, expected[key] > 0, key + "'s words");
            const segment = findChildWhere(page.header, (o) => o.objectName === "overviewSegment_" + key);
            compare(segment.visible, expected[key] > 0);
        }
        // To scale: changed is most of the bar.
        const bar = findChild(page.header, "overviewBar");
        const changedSegment = findChildWhere(page.header, (o) => o.objectName === "overviewSegment_changed");
        verify(changedSegment.width > bar.width * 0.9, changedSegment.width + " of " + bar.width);
    }

    // The conflicts' header answers every one of them, and takes every
    // answer back.
    function test_everyConflictAnsweredFromTheSectionHeader() {
        const page = openOnAFreshCopy();
        const header = sectionHeader(page, "conflicts");
        const rekordboxAll = findChild(header, "rekordboxSideForAllButton");
        const engineRest = findChild(header, "keepEngineForTheRestButton");
        const clearAll = findChild(header, "clearAllChoicesButton");
        verify(rekordboxAll.visible && engineRest.visible && clearAll.visible);
        compare(rekordboxAll.text, "rekordbox's side for all");
        compare(engineRest.text, "Keep Engine DJ's for the rest (960)");
        verify(clearAll.mapToItem(header, clearAll.width, 0).x <= header.width + 1, "the header has room for them");
        compare(clearAll.text, "Clear all choices");
        compare(clearAll.enabled, false, "nothing to clear yet");
        compare(findChild(sectionHeader(page, "membership"), "rekordboxSideForAllButton").visible, false,
                "only the conflicts have them");
        const removalsBefore = page.controller.sectionCounts["tracksToRemove"];
        mouseClick(findChild(sectionHeader(page, "conflicts"), "rekordboxSideForAllButton"));
        compare(page.controller.conflictCount, 0);
        verify(page.controller.sectionCounts["tracksToRemove"] > removalsBefore, "the import conflicts' removals");
        compare(rowData(page, 0, "resolvedSide"), "rekordbox");
        compare(findChild(sectionHeader(page, "conflicts"), "keepEngineForTheRestButton").enabled, false, "none is open");
        mouseClick(findChild(sectionHeader(page, "conflicts"), "clearAllChoicesButton"));
        // One answered, and Engine's side for the others: the answer stays.
        page.controller.resolveConflict(0, true);
        const rest = findChild(sectionHeader(page, "conflicts"), "keepEngineForTheRestButton");
        compare(rest.text, "Keep Engine DJ's for the rest (959)");
        mouseClick(rest);
        compare(page.controller.conflictCount, 0);
        compare(rowData(page, 0, "resolvedSide"), "rekordbox");
        compare(rowData(page, 1, "resolvedSide"), "engine");
        const clear = findChild(sectionHeader(page, "conflicts"), "clearAllChoicesButton");
        verify(clear.enabled);
        mouseClick(clear);
        compare(page.controller.conflictCount, 960);
        compare(page.controller.checkedCount, 0);
        compare(rowData(page, 0, "resolvedSide"), "");
    }

    // A click on a row's text opens it to what the save does with it; the
    // chevron and a second click close it; one row is open at a time.
    function test_aRowOpensToItsDetails() {
        const page = openOnAFreshCopy();
        const members = rowsDependingOn(page, rowData(page, createRow(page), "key"));
        const member = members[1];
        const lines = rowData(page, member, "details");
        verify(lines.length >= 4, "a membership says what it does: " + JSON.stringify(lines));
        compare(lines[0], "Puts " + rowData(page, member, "title") + " into \"Playlist 01\" on Engine");
        verify(lines.some((line) => line.startsWith("Goes after ")), JSON.stringify(lines));
        let item = rowItem(page, member);
        const details = findChild(item, "rowDetails");
        compare(details.visible, false);
        mouseClick(findChild(item, "rowTitle"));
        compare(page.expandedIndex, member);
        item = rowItem(page, member);
        verify(findChild(item, "rowDetails").visible);
        compare(findChild(item, "rowDetails").text, lines.join("\n"));
        compare(findChild(item, "rowDetails").font.family, Theme.dataFamily);
        compare(findChild(item, "expandButton").iconName, "arrow-down");
        verify(findChild(item, "rowDetails").height > findChild(item, "rowTitle").height * 3, "every line shows");
        // Another row: this one closes.
        const create = createRow(page);
        mouseClick(findChild(rowItem(page, create), "rowTitle"));
        compare(page.expandedIndex, create);
        verify(findChild(rowItem(page, create), "rowDetails").text.indexOf("Creates playlist \"Playlist 01\" on Engine") === 0);
        compare(findChild(rowItem(page, member), "rowDetails").visible, false);
        // The chevron closes it again.
        mouseClick(findChild(rowItem(page, create), "expandButton"));
        compare(page.expandedIndex, -1);
        // A conflict's details list what each side writes, each list
        // headed by its button's words.
        const conflictLines = rowData(page, 0, "details");
        verify(conflictLines.indexOf(rowData(page, 0, "rekordboxChoiceLabel") + " (rekordbox's side):") >= 0,
               JSON.stringify(conflictLines));
        verify(conflictLines.indexOf(rowData(page, 0, "engineChoiceLabel") + " (Engine DJ's side):") >= 0,
               JSON.stringify(conflictLines));
        if (screenshotDir && screenshotDir.length > 0) {
            mouseClick(findChild(rowItem(page, member), "rowTitle"));
            listOf(page).positionViewAtIndex(page.viewIndexOf(member), ListView.Center);
            waitForRendering(page);
            wait(300);
            grabImage(page).save(screenshotDir + "/rekordbox-export-sync-page-row-open.png");
        }
    }

    // Scrolling the list folds the intro and the legend away and keeps the
    // counts and the buttons; back at the top it unfolds (ScrollCollapse,
    // as Clean Up Duplicates does).
    function test_scrollingFoldsTheHeader() {
        const page = openOnAFreshCopy();
        const list = listOf(page);
        const details = findChild(page.header, "headerDetails");
        verify(details.visible, "the intro shows before any scroll");
        const fullHeader = page.header.height;
        // A wheel step at a time, each one waited for on the scrolled
        // distance (WheelStep.js): a step sent while the list is still
        // moving may never land, and the fold's threshold needs three
        // of them.
        for (let i = 0; i < 10 && details.visible; ++i) {
            WheelStep.wheelStep(testCase, list, -120);
        }
        tryVerify(() => !details.visible, 2000, "scrolling never folded the intro");
        waitForRendering(page);
        // The overview stays, slim, as Clean Up Duplicates' space bar
        // does folded (SpaceReclaimBar: Theme.tightSpacing), without its
        // legend.
        const overview = findChild(page.header, "overview");
        const bar = findChild(page.header, "overviewBar");
        const legend = findChild(page.header, "overviewLegend");
        verify(overview.visible && bar.visible, "the bar stays when the header folds");
        // The fold animates (headerCollapse.progress): waited for, as a
        // loaded lane can look a frame before it ends.
        tryCompare(bar, "height", Theme.tightSpacing, 2000);
        compare(legend.visible, false);
        verify(page.header.height < fullHeader - 40, "folded " + page.header.height + ", was " + fullHeader);
        for (const name of ["checkedFigure", "conflictFigure", "safeButton", "breadcrumb"]) {
            const control = findChild(page.header, name);
            verify(control.visible, name + " stays");
            const top = control.mapToItem(page, 0, 0).y;
            verify(top >= 0 && top + control.height <= page.header.height + 0.5, name + " is inside the folded header");
        }
        if (screenshotDir && screenshotDir.length > 0) {
            wait(300);
            grabImage(page).save(screenshotDir + "/rekordbox-export-sync-page-folded.png");
        }
        list.positionViewAtBeginning();
        tryCompare(page.header, "height", fullHeader, 2000, "the header did not unfold at the top");
        verify(details.visible);
        compare(bar.height, 26);
        verify(legend.visible, "the legend is back");
    }

    // The new playlist and its members, staged on the page and saved
    // through the host's floating button, which says "Sync Engine".
    // #178: copying switched off (as initTestCase leaves it), the cues for
    // Engine selected (the fixture adds no track; a cue write is a track the
    // save writes to Engine too): the page says how many get none of
    // rekordbox's analysis and where the switch is, with no link and no
    // dashes. A part switched on is no longer said to be off (the save
    // copies it); with nothing selected the line goes.
    function test_copyingOffIsSaidWhenSelected() {
        const page = openOnAFreshCopy();
        const note = findChild(page, "analysisOffNote");
        verify(note !== null);
        compare(note.visible, false, "nothing selected, nothing said");
        page.controller.setSectionIncluded("cuesToEngine", true);
        verify(page.controller.checkedCount > 0, "the fixture has cues for Engine DJ");
        tryVerify(() => page.controller.stagedCount === page.controller.checkedCount, 5000);
        compare(page.controller.errorMessage, "");
        // The fixture's cue rows onto Engine are 17 tracks rekordbox analysed.
        compare(note.text, "17 tracks this sync writes to Engine get no beat grid or waveform from rekordbox, "
                + "because copying beat grids and waveforms is off in Preferences, under Cues & Grids.");
        compare(note.visible, true);
        compare(note.textFormat, Text.PlainText, "no link");
        verify(note.text.indexOf("-") < 0 && note.text.indexOf("\u2013") < 0 && note.text.indexOf("\u2014") < 0,
               "no dashes on screen");
        realAppSettings.copyBeatGridsOnSync = true;
        compare(note.text, "17 tracks this sync writes to Engine get no waveform from rekordbox, because copying "
                + "waveforms is off in Preferences, under Cues & Grids.");
        realAppSettings.copyBeatGridsOnSync = false;
        compare(note.text.indexOf("is off in Preferences, under Cues & Grids.") > 0, true, "off again, said off again");
        mouseClick(findChild(page.header, "selectNoneButton"));
        tryCompare(page.controller, "stagedCount", 0, 5000);
        compare(page.controller.analysisOffNote, "");
        compare(note.visible, false);
    }

    // Remember this export stays modal (#371): a short save of the record
    // alone, pressed on a stick in step with its export that has no record
    // yet; said by the page's toast, never on the bar.
    function test_rememberExportStaysModal() {
        const url = Qt.resolvedUrl("../fixtures/testshark_t73").toString();
        const t73 = decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
        const stick = stickFixture.t73InStepWithoutRecord(t73);
        verify(stick.length > 0, "the in-step stick must assemble");
        const page = createTemporaryObject(pageComponent, testCase,
            {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        tryVerify(() => page.controller.analyzed || page.controller.errorMessage.length > 0, 120000, "analysed");
        tryCompare(page.controller, "busy", false, 120000);
        verify(page.controller.canRememberExport, "precondition: Remember this export is offered");
        const id = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        const button = findChild(page, "rememberExportButton");
        tryVerify(() => button.visible && button.enabled, 5000);
        const session = EditSessionRegistry.sessionFor(id);
        verify(session !== null, "the page's session");
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        mouseClick(button);
        verify(session.writing, "saved at once");
        verify(session.writingPassively !== true, "not passive");
        tryVerify(() => summary !== null, 120000, "the record is saved");
        session.saveFinished.disconnect(done);
        compare(summary.passive, false, "saved in the modal dialog");
        compare(summary.backgroundTag, "");
        compare((EditSessionRegistry.backgroundResults.find(r => r.libraryId === id) || null), null,
                "and leaves no line on the bar");
        tryVerify(() => toastHost.showing, 5000, "the page's toast says it");
        tryCompare(page.controller, "busy", false, 120000);
    }

    // #236: tracks Seabass analysed whose analysis a rekordbox Export has
    // replaced since, Engine still holding Seabass's grid, are counted at
    // the top of the page, in plain words, while beat grids are copied.
    function test_replacedSeabassAnalysisIsCounted() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        verify(stickFixture.plantReplacedSeabassAnalysis(stick) > 0, "the ledger is planted");
        realAppSettings.copyBeatGridsOnSync = true;
        verify(controllerFixture.syncAnalysisInForce()[0], "beat grids are copied");
        const page = createTemporaryObject(pageComponent, testCase,
            {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null, "the page must instantiate");
        tryVerify(() => page.controller.analyzed || page.controller.errorMessage.length > 0, 120000,
                  "the analysis lands");
        tryCompare(page.controller, "busy", false, 120000);
        compare(page.controller.errorMessage, "");
        waitForRendering(page);
        const intro = findChild(page.header, "introLabel");
        verify(intro !== null);
        const said = " tracks Seabass analysed have had their analysis replaced by a rekordbox Export since.";
        const at = intro.text.indexOf(said);
        verify(at > 0, "said: " + intro.text);
        // The 17 tracks the fixture's rows bring into the sync, each with
        // an Engine grid the planted record says Seabass left there. Not
        // the 12 of its one genre question (#368): a genre brings no track
        // in for the analysis.
        compare(intro.text.substring(intro.text.lastIndexOf(" ", at - 1) + 1, at + said.length),
                "17" + said);
        compare(intro.visible, true);
        const sentence = intro.text.substring(at - 3, at + said.length);
        verify(sentence.indexOf("-") < 0 && sentence.indexOf("\u2013") < 0 && sentence.indexOf("\u2014") < 0,
               "no dashes on screen");
    }

    function test_aSmallSelectionSavedThroughTheHost() {
        // Saves to the stick: on a copy of its own, so the shared one the
        // other tests read stays as the fixture made it.
        const page = openOnAFreshCopy(false, true);
        compare(page.controller.checkedCount, 0);
        const create = createRow(page);
        const members = rowsDependingOn(page, rowData(page, create, "key"));
        for (const m of members) {
            mouseClick(findChild(rowItem(page, m), "rowCheck"));
        }
        compare(rowData(page, create, "included"), true, "a member brings its playlist");
        compare(page.controller.checkedCount, 15);
        compare(findChild(page.header, "checkedFigure").value, "15");

        compare(page.controller.errorMessage, "");
        tryCompare(page.controller, "stagedCount", 15, 5000);
        compare(findChild(page.header, "selectNoneButton").enabled, true);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(page.rekordboxPath));
        verify(session !== null);
        compare(session.editorOwner, "rekordbox-export-sync");
        const save = findChild(page, "saveButton");
        verify(save !== null && save.visible, "the host offers its save");
        tryVerify(() => save.enabled);
        compare(findChild(page, "saveOverlay").label, "Sync Engine");

        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        mouseClick(save);
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.warning, "", JSON.stringify(summary));
        compare(summary.written, summary.total);
        // The batch is all this page's: the save ran in the background, on
        // the bar at the foot of the window (#371), and how it ended is the
        // bar's line, not a toast over the page as well, nor a dialog.
        compare(summary.passive, true, "the save ran in the background");
        compare(summary.backgroundTag, "rekordbox-export-sync");
        const line = EditSessionRegistry.backgroundResults.find(r => r.libraryId === session.libraryId) || null;
        verify(line !== null, "its line is on the bar");
        compare(line.kind, "whole", line.text);
        verify(line.text.indexOf(" on ") > 0, line.text);
        wait(300);
        compare(toastHost.showing, false, "the page does not say it again");
        EditSessionRegistry.dismissBackgroundResult(line.id);

        // Analysed again: the record is there, and what is left is Engine's
        // own and every conflict: nobody decided one (#570).
        tryVerify(() => page.controller.hasBaseline && !page.controller.busy, 120000, "the page analyses again");
        compare(page.controller.stagedCount, 0);
        compare(page.controller.sectionCounts["conflicts"], 960);
        // The 1160 of before. The one track whose Engine pad holds a hot cue
        // and a loop is offered again too: the record has none of its cues.
        compare(page.controller.sectionCounts["engineOwnKept"], 1160);
        compare(page.controller.sectionCounts["restoresToRekordbox"], 8);
        let heldOut = 0;
        for (let i = 0; i < rowCount(page); ++i) {
            if (String(rowData(page, i, "reason")).indexOf("Sync them in Sync Cue Points") >= 0) {
                ++heldOut;
            }
        }
        compare(heldOut, 0, "no track is sent to Sync Cue Points");
        compare(page.controller.sectionCounts["engineOnlyPlaylists"], 17);
        compare(page.controller.sectionCounts["playlists"], 0);
        compare(page.controller.sectionCounts["membership"], 925 - 14, "the rest is offered again");
        compare(findChild(page.header, "introLabel").text,
                "Compared with how this stick looked when Seabass last saved it, export 15132.");
        compare(page.firstSection, "conflicts");
        // What was not selected is offered again, and the bar shows it.
        compare(findChild(page.header, "overview").visible, true);
        compare(page.controller.proposalEmpty, false);
        const undo = findChild(page.header, "undoLastSaveButton");
        verify(undo.visible, "Undo is offered");
        verify(undo.enabled);
        const dialog = findChild(page, "summaryDialog");
        verify(dialog !== null, "the lookup reaches the host's summary dialog");
        verify(!dialog.visible, "no summary dialog over a save that landed whole");
        // Nothing is selected anew. With all the safe ones selected, their
        // button has nothing left to do and says so on hover (#97).
        compare(page.controller.checkedCount, 0);
        compare(page.controller.canStage, false);
        const safe = findChild(page.header, "safeButton");
        verify(safe.visible);
        page.controller.includeSafe();
        compare(safe.enabled, false, "nothing left to select");
        compare(safe.tip, "All of them are selected");
        // One synthetic move is sometimes never delivered (seen on Qt 6.12
        // under Xvfb), so the move is repeated until the hover lands.
        tryVerify(() => { mouseMove(safe); return findChild(page.header, "safeSlot").tipShown; }, 2000, "the disabled button says why on hover");
        page.controller.selectNone();
        if (screenshotDir && screenshotDir.length > 0) {
            listOf(page).positionViewAtBeginning();
            // At the top the header unfolds; the picture waits for all of it.
            const headerDetails = findChild(page.header, "headerDetails");
            tryVerify(() => headerDetails.visible && headerDetails.height === headerDetails.implicitHeight, 2000,
                      "the header unfolds at the top");
            waitForRendering(page);
            wait(100);
            grabImage(page).save(screenshotDir + "/rekordbox-export-sync-page-after-save.png");
        }
    }

    // The libraries match (#97). A stand-in controller: matching
    // libraries and a stick without a record need a stick of their own,
    // which the controller's test has (testshark_t73_test insync); here,
    // what the page offers in each case.
    Component {
        id: matchingControllerComponent
        QtObject {
            property var rows: null
            readonly property var sectionCounts: ({})
            readonly property var sectionCheckedCounts: ({})
            property var categoryCounts: ({})
            property bool analyzed: true
            property bool busy: false
            property bool writing: false
            property bool canUndo: false
            property bool onlyCues: false
            property bool cuesDiffer: false
            property bool proposalEmpty: true
            property bool canRememberExport: false
            property bool hasBaseline: true
            property int baselineSequence: 15851
            property int currentSequence: 15851
            property bool canStage: false
            property bool scanCancellable: false
            property int checkedCount: 0
            property int conflictCount: 0
            property int openAnswerCount: 0
            property int startCueOverEngineCount: 0
            property int stagedCount: 0
            property int scanCurrent: 0
            property int scanTotal: 0
            property string scanLabel: ""
            property string errorMessage: ""
            property string statusMessage: ""
            property string introText: ""
            property string tracksLeftOutNote: ""
            property var legendTexts: ({})
            property int chooseCalls: 0
            property int rememberCalls: 0
            signal scanCancelled()
            signal recordSaved(string text)
            function analyze() {}
            function cancelScan() {}
            function setIncluded() {}
            function setSectionIncluded() {}
            function resolveConflict() {}
            function clearConflictResolution() {}
            function resolveAllConflicts() {}
            function keepEngineForTheRest() {}
            function clearAllConflictResolutions() {}
            property var safeCounts: ({safe: 0, left: 0, removals: 0, orders: 0})
            function includeSafe() { chooseCalls++; }
            function selectNone() { chooseCalls++; }
            function undoLastOperation() {}
            function rememberExport() { rememberCalls++; }
        }
    }

    // #616: in a narrow window the counts, the link and the buttons go below
    // each other and onto more lines, all of them inside the page.
    function cleanup() {
        SystemFontMetrics.generalPointSizeOverride = 0;
    }
    function test_controlsFitANarrowWindow_data() {
        return NarrowWindow.windows();
    }
    function test_controlsFitANarrowWindow(data) {
        const fake = createTemporaryObject(matchingControllerComponent, testCase,
                                           {rows: stickFixture.emptyExportSyncRows(), proposalEmpty: false, canUndo: true,
                                            canStage: true, cuesDiffer: true, canRememberExport: true, checkedCount: 1160,
                                            conflictCount: 1246, safeCounts: {safe: 1160, left: 12, removals: 0, orders: 0},
                                            categoryCounts: {newTracks: 797},
                                            legendTexts: {newTracks: "779 tracks moved between playlists, 1 rating, comment or "
                                                                     + "genre changed, 17 tracks' cues changed"}});
        const page = createTemporaryObject(pageComponent, testCase, {controller: fake});
        verify(page !== null);
        NarrowWindow.show(testCase, page, SystemFontMetrics, data);
        compare(NarrowWindow.settledProblems(testCase, page,
                    ["explanationLabel", "legendText", "checkedFigure", "conflictFigure", "syncCuePointsLink",
                     "undoLastSaveButton", "selectNoneButton", "safeButton", "rememberExportText", "rememberExportButton",
                     "overviewLegendText"], Theme.pageMargin), "");
        const row = findChild(page.header, "summaryRow");
        if (data.width < 620) {
            compare(row.fits, false, "the buttons are below the counts");
        }
        if (!row.fits) {
            for (const name of ["checkedFigure", "syncCuePointsLink", "undoLastSaveButton", "rememberExportText"]) {
                compare(findChild(page.header, name).mapToItem(page, 0, 0).x, Theme.pageMargin, name + " is on the left line");
            }
        }
        if (data.width < 620 && screenshotDir && screenshotDir.length > 0) {
            grabImage(page).save(screenshotDir + "/rekordbox-export-sync-page-narrow-" + data.width
                                 + (data.points > 0 ? "-large" : "") + ".png");
        }
    }

    // With a record: in sync, said plainly, and nothing to stage or save.
    function test_matchingLibrariesWithARecordOfferNothing() {
        const fake = createTemporaryObject(matchingControllerComponent, testCase,
                                           {rows: stickFixture.emptyExportSyncRows()});
        const page = createTemporaryObject(pageComponent, testCase, {controller: fake});
        verify(page !== null);
        waitForRendering(page);
        compare(findChild(page.header, "explanationLabel").text,
                "This stick is in sync: Engine already matches its rekordbox library.");
        compare(findChild(page.header, "safeSlot").visible, false, "nothing to select");
        compare(findChild(page.header, "rememberRow").visible, false, "nothing to remember either");
        const save = findChild(page, "saveButton");
        verify(save === null || !save.visible, "no save");
    }

    // Nothing to write, and cues that differ all the same (set on a player,
    // so Engine's own and kept): the page says so and links to Sync Cue
    // Points instead of looking empty (#451).
    function test_matchingLibrariesWithOnlyCuesDifferentSaySo() {
        const fake = createTemporaryObject(matchingControllerComponent, testCase,
                                           {rows: stickFixture.emptyExportSyncRows(), cuesDiffer: true});
        const page = createTemporaryObject(pageComponent, testCase, {controller: fake});
        verify(page !== null);
        waitForRendering(page);
        compare(findChild(page.header, "explanationLabel").text,
                "The tracks and playlists in Engine DJ match this stick's rekordbox library. Only cue points differ.");
        const link = findChild(page.header, "syncCuePointsLink");
        verify(link.visible);
        verify(link.text.indexOf("Only cues differ. <a href=\"sync-cue-points\">") === 0, link.text);
        let opened = 0;
        page.syncCuePointsRequested.connect(() => opened++);
        link.linkActivated("sync-cue-points");
        tryVerify(() => opened === 1);
    }

    // A record older than the stick's export, both libraries level: nothing
    // to press, the next save on the stick brings it up to date (#451).
    function test_matchingLibrariesWithAnOldRecordOfferNothing() {
        const fake = createTemporaryObject(matchingControllerComponent, testCase,
                                           {rows: stickFixture.emptyExportSyncRows(),
                                            baselineSequence: 15836, currentSequence: 15851});
        const page = createTemporaryObject(pageComponent, testCase, {controller: fake});
        verify(page !== null);
        waitForRendering(page);
        compare(findChild(page.header, "safeSlot").visible, false, "nothing to select");
        compare(findChild(page.header, "rememberRow").visible, false, "nor to remember");
    }

    // Without a record: its own button, saying what it does, and the toast
    // after it in the controller's words.
    function test_matchingLibrariesWithoutARecordOfferToRememberTheExport() {
        const fake = createTemporaryObject(matchingControllerComponent, testCase,
                                           {rows: stickFixture.emptyExportSyncRows(), hasBaseline: false,
                                            canRememberExport: true, canStage: true});
        const page = createTemporaryObject(pageComponent, testCase, {controller: fake});
        verify(page !== null);
        waitForRendering(page);
        compare(findChild(page.header, "explanationLabel").text,
                "Engine already matches this stick's rekordbox library.");
        compare(findChild(page.header, "safeSlot").visible, false, "no selecting for an empty change");
        const row = findChild(page.header, "rememberRow");
        verify(row.visible, "the page offers to remember the export");
        const remember = findChild(row, "rememberExportButton");
        compare(remember.text, "Remember this export");
        verify(remember.enabled);
        compare(findChild(row, "rememberExportText").text,
                "Records this rekordbox export as the starting point, so the next sync can tell what changed.");
        // One left line: the sentence starts where the figures do.
        compare(Math.round(findChild(row, "rememberExportText").mapToItem(page, 0, 0).x),
                Math.round(findChild(page.header, "checkedFigure").mapToItem(page, 0, 0).x));
        mouseClick(remember);
        compare(fake.rememberCalls, 1);
        compare(fake.chooseCalls, 0);
        fake.recordSaved("Remembered this export: 11 tracks and 3 playlists.");
        const toast = toastHost;
        tryCompare(toast, "showing", true, 2000);
        compare(toast.title, "Remembered this export: 11 tracks and 3 playlists.");
        const dialog = findChild(page, "summaryDialog");
        verify(dialog !== null, "the lookup reaches the host's summary dialog");
        verify(!dialog.visible);
        // The lookup above is the one the save tests use to say "no
        // dialog": shown on purpose, it is seen, so those checks can fail.
        dialog.show({written: 0, total: 1, unit: "records", verb: "recorded", error: "planted"});
        tryCompare(dialog, "visible", true, 2000);
        verify(findChild(page, "summaryDialog").visible, "a dialog that is up is found up");
        dialog.close();
        tryCompare(dialog, "visible", false, 2000);
    }

    // #234: the inline note above the list when the proposal holds tracks
    // whose Engine cue goes back over a 0:00 cue on rekordbox: shown with
    // the count, hidden at 0, and its link asks for the Cues at 0:00 page
    // (Main.qml pushes it).
    function test_theCuesAtZeroNoteCountsAndLinks() {
        const fake = createTemporaryObject(matchingControllerComponent, testCase,
                                           {rows: stickFixture.emptyExportSyncRows()});
        const page = createTemporaryObject(pageComponent, testCase, {controller: fake});
        verify(page !== null);
        waitForRendering(page);
        const note = findChild(page, "cuesAtZeroNote");
        verify(note !== null, "the note is on the page");
        compare(fake.startCueOverEngineCount, 0);
        tryCompare(note, "visible", false, 2000, "hidden at 0");

        fake.startCueOverEngineCount = 2;
        tryCompare(note, "visible", true, 2000);
        compare(note.text,
                "2 tracks have a cue at 0:00 on rekordbox, most likely left by the export. Engine's cue goes over it.");

        // Back to none: hidden again, and stays hidden.
        fake.startCueOverEngineCount = 0;
        tryCompare(note, "visible", false, 2000);
        wait(200);
        compare(note.visible, false, "still hidden");

        // One of them reads as one.
        fake.startCueOverEngineCount = 1;
        tryCompare(note, "visible", true, 2000);
        compare(note.text,
                "1 track has a cue at 0:00 on rekordbox, most likely left by the export. Engine's cue goes over it.");

        // The link opens the Cues at 0:00 page: this page asks, through the
        // leave guard, and Main.qml pushes the page on the signal.
        const button = findChild(page, "cleanUpCuesAtZeroButton");
        verify(button !== null, "the note's button is on the page");
        compare(button.text, "Clean Up Cues at 0:00");
        cuesAtZeroSpy.target = page;
        cuesAtZeroSpy.clear();
        mouseClick(button);
        tryCompare(cuesAtZeroSpy, "count", 1, 2000);
        compare(cuesAtZeroSpy.signalArguments[0][0], "TESTSTICK");
        compare(cuesAtZeroSpy.signalArguments[0][1], "");
        compare(cuesAtZeroSpy.signalArguments[0][2], "");
    }

    // #234 round 2: the note is hidden while a scan is running, as Sync
    // Cue Points' note is: a count from a half-read proposal is not shown.
    function test_theCuesAtZeroNoteHidesWhileBusy() {
        const fake = createTemporaryObject(matchingControllerComponent, testCase,
                                           {rows: stickFixture.emptyExportSyncRows()});
        const page = createTemporaryObject(pageComponent, testCase, {controller: fake});
        verify(page !== null);
        waitForRendering(page);
        const note = findChild(page, "cuesAtZeroNote");
        verify(note !== null, "the note is on the page");
        compare(fake.startCueOverEngineCount, 0);
        tryCompare(note, "visible", false, 2000, "hidden at 0");

        fake.startCueOverEngineCount = 2;
        tryCompare(note, "visible", true, 2000);
        fake.busy = true;
        tryCompare(note, "visible", false, 2000, "hidden while the scan runs");
        fake.busy = false;
        tryCompare(note, "visible", true, 2000, "back when the scan ends");
        fake.startCueOverEngineCount = 0;
        tryCompare(note, "visible", false, 2000, "hidden again at 0");
    }

    // One left line: the breadcrumb, the intro, a section header's box
    // and a row's box all start at the page margin.
    // A track's row shows its cover where the model names one, the
    // placeholder square where it names none; a playlist's row leaves the
    // slot empty; the titles stay in one column either way.
    // Rows of each section the view shows (rowsModel's "shown" group),
    // and whether every one of them is drawn: by section name.
    function shownBySection(page) {
        // Through the page's rowItems(), never rowsModel.items.get():
        // see there.
        const items = page.rowItems();
        const out = {};
        for (let i = 0; i < items.length; ++i) {
            const item = items[i];
            // The model's own role: an item's model object is stale for a
            // row without a delegate.
            const name = rowData(page, i, "section");
            if (!(name in out)) {
                out[name] = 0;
            }
            if (item.inShown) {
                ++out[name];
            }
        }
        return out;
    }
    // Folded, a section shows its first row only, as an empty shell.
    function expectedShown(page, name, count) {
        return page.isCollapsed(name) ? Math.min(count, 1) : count;
    }
    // Every section folds and unfolds to exactly its own rows, and no
    // other section's rows change; the rows that come back are drawn.
    function foldEverySectionAndBack(page) {
        const counts = page.controller.sectionCounts;
        for (const name of page.sectionOrder) {
            const count = counts[name] || 0;
            if (count === 0) {
                continue;
            }
            const before = shownBySection(page);
            const startFolded = page.isCollapsed(name);
            page.toggleSection(name);
            page.toggleSection(name);
            compare(page.isCollapsed(name), startFolded);
            if (startFolded) {
                // Open it to look, then fold it back.
                page.toggleSection(name);
            }
            const after = shownBySection(page);
            compare(after[name], count, name + " shows all its " + count + " rows unfolded");
            for (const other of page.sectionOrder) {
                if (other !== name) {
                    compare(after[other] || 0, before[other] || 0, other + " is untouched by " + name + "'s fold");
                }
            }
            // The first few rows that came back are drawn.
            const first = firstRowWhere(page, (i) => rowData(page, i, "section") === name);
            for (let i = first; i < first + Math.min(count, 5); ++i) {
                const item = rowItem(page, i);
                verify(item.visible && item.height > 0, name + " row " + i + " is drawn");
                // Drawn as itself: the delegate's section and title are
                // the model's for that row.
                compare(item.section, name, "row " + i + "'s delegate says its section");
                compare(item.title, rowData(page, i, "title"), "row " + i + "'s delegate shows its title");
            }
            if (startFolded) {
                page.toggleSection(name);
                compare(shownBySection(page)[name], 1, name + " folds back to its shell");
            }
        }
    }

    // Each section by itself, on the fixture.
    // The same on rows built by hand (StickFixture's), where the small
    // sections hold several rows each: four playlist rows, three cue
    // rows. A stand-in for the controller hands them to the page.
    Component {
        id: fakeControllerComponent
        QtObject {
            property var rows: null
            // Bumped by a test after it resets rows: the counts follow.
            property int resets: 0
            readonly property var sectionCounts: {
                resets;
                const counts = {};
                for (let i = 0; i < rows.rowCount(); ++i) {
                    const name = rows.data(rows.index(i, 0), testCase.role.section);
                    counts[name] = (counts[name] || 0) + 1;
                }
                return counts;
            }
            readonly property var sectionCheckedCounts: ({})
            readonly property var categoryCounts: ({})
            property bool analyzed: true
            property bool busy: false
            property bool writing: false
            property bool canUndo: false
            property bool onlyCues: false
            property bool cuesDiffer: false
            property bool proposalEmpty: false
            property bool canRememberExport: false
            property bool hasBaseline: true
            property bool scanCancellable: false
            property int checkedCount: 0
            property int conflictCount: 1
            property int openAnswerCount: 1
            property int stagedCount: 0
            property int scanCurrent: 0
            property int scanTotal: 0
            property string scanLabel: ""
            property string errorMessage: ""
            property string statusMessage: ""
            property string introText: ""
            property string tracksLeftOutNote: ""
            readonly property var legendTexts: ({})
            signal scanCancelled()
            function analyze() {}
            function cancelScan() {}
            function setIncluded() {}
            function setSectionIncluded() {}
            function resolveConflict() {}
            function clearConflictResolution() {}
            function resolveAllConflicts() {}
            function keepEngineForTheRest() {}
            function clearAllConflictResolutions() {}
            function includeSafe() {}
            function selectNone() {}
            function undoLastOperation() {}
        }
    }
    // The page's "shown" group (rowsModel): the rows the view holds.
    function shownGroup(page) {
        const groups = page.rowsModel.groups;
        for (let i = 0; i < groups.length; ++i) {
            if (groups[i].name === "shown") {
                return groups[i];
            }
        }
        return null;
    }
    // What the view should hold for these rows with the page's folds.
    function expectedShownTotal(page) {
        const counts = {};
        for (const name of page.controller.rows.rowSections()) {
            counts[name] = (counts[name] || 0) + 1;
        }
        let total = 0;
        for (const name in counts) {
            total += expectedShown(page, name, counts[name]);
        }
        return total;
    }
    // A page on StickFixture's large hand-built rows, empty when it opens
    // as a page is before its analysis lands; `rows` to fill and reset.
    function openOnLargeRows() {
        const rows = stickFixture.emptyExportSyncRows();
        const fake = createTemporaryObject(fakeControllerComponent, testCase, {rows: rows});
        const page = createTemporaryObject(pageComponent, testCase, {controller: fake});
        verify(page !== null);
        waitForRendering(page);
        return {rows: rows, fake: fake, page: page};
    }
    // An analysis landing: the model reset with every row, and the fold
    // after it.
    function fillLargeRows(opened) {
        stickFixture.fillLargeExportSyncRows(opened.rows);
        ++opened.fake.resets;
        const shown = shownGroup(opened.page);
        tryVerify(() => shown.count === expectedShownTotal(opened.page), 2000, "the folds land");
        waitForRendering(opened.page);
        wait(50);
        waitForRendering(opened.page);
    }

    // On Windows (2026-10-16/17) the page opened halfway down a real
    // export: every row entered the view and the first fold then took 1175
    // of 3089 back out of the middle and the end, and the view's anchor
    // jumped. The view must only ever gain rows while the page opens: it
    // holds nothing it then loses.
    // At the top: the list at its origin, the first section's header at
    // the top of the view and the first row of it under that header.
    function expectAtTheTop(page, when) {
        const list = listOf(page);
        compare(list.contentY, list.originY, when + ": the list is at its top");
        const header = findChildWhere(list, (o) => o.objectName === "sectionHeader_conflicts" && o.visible);
        verify(header !== null, when + ": the first section's header is built");
        verify(Math.abs(header.y - list.contentY) < 1, when + ": the first header is at the top, " + header.y
               + " against " + list.contentY);
        compare(list.indexAt(list.width / 2, list.contentY + header.height + 1), 0,
                when + ": the first row under it");
        const first = list.itemAtIndex(0);
        verify(first !== null);
        compare(first.modelRow, 0);
        compare(first.section, "conflicts");
    }
    // The page opens at the top, and comes back to it every time its rows
    // are analysed again, a fold changed by hand kept by name.
    // A cue row, opened, draws each copy's cues on its waveform as Sync
    // Cue Points does: rekordbox's and Engine's side by side, the copy the
    // save writes marked as the target. Closed, it draws none; a
    // membership row draws none even open.
    // A section folds from its chevron or its title: its rows are gone
    // and the next section moves up; the header stays with its count.
    // Engine's own and the refused adds start folded. A fold is kept by
    // name while the list is analysed again.
    // What picking a side means: a line under the conflicts' header, the
    // two sentences in its help and on the buttons that answer all.
    // The tracks Engine imported that rekordbox no longer lists, asked
    // per Engine playlist rather than per track: a playlist removed or
    // emptied in rekordbox made every one of its tracks a conflict, each
    // with a page of metadata, and nothing said why.
    // A track's row plays from its cover: the key shows over the cover
    // while the row is hovered, plays the row's copy, and stays while that
    // is the track playing.
    // A track with no file to play: the key on its cover is disabled and
    // the cover says why (#133).

    // #616: the conflicts' buttons go below their header where they do not fit
    // beside its title.
    function test_theConflictsHeaderFitsTheLeastWidth() {
        const page = openOnAFreshCopy();
        for (const data of NarrowWindow.mainWindows()) {
            NarrowWindow.show(testCase, page, SystemFontMetrics, data);
            const header = sectionHeader(page, "conflicts");
            compare(NarrowWindow.settledProblems(testCase, header,
                        ["sectionTitle", "sectionCount", "conflictInfoButton", "rekordboxSideForAllButton",
                         "keepEngineForTheRestButton", "clearAllChoicesButton", "sectionChevron"], 0), "", data.tag);
            const below = findChild(header, "conflictActions").mapToItem(header, 0, 0).y
                - findChild(header, "sectionTitle").mapToItem(header, 0, 0).y;
            if (findChild(header, "sectionHeaderRow").fits) {
                verify(below < findChild(header, "sectionTitle").height, data.tag + ": beside the title, " + below);
            } else {
                verify(below > 0, data.tag + ": below the title, " + below);
            }
        }
        compare(findChild(sectionHeader(page, "membership"), "conflictActions").visible, false, "only the conflicts have them");
    }

    // The conflicts' buttons go below the title and back without a word from
    // the layout: a cell taken for a moment may be a warning in the log.
    function test_theConflictsHeaderWrapsAndComesBackQuietly() {
        failOnWarning(/already taken/);
        const page = openOnAFreshCopy();
        for (const width of [1100, 500, 1100, 500, 1100]) {
            NarrowWindow.show(testCase, page, SystemFontMetrics, {width: width, points: 0});
            const header = sectionHeader(page, "conflicts");
            tryCompare(findChild(header, "sectionHeaderRow"), "fits", width === 1100);
            verify(waitForPolish(testCase.Window.window));
            const title = findChild(header, "sectionTitle");
            const chevron = findChild(header, "sectionChevron");
            const titleMiddle = title.mapToItem(header, 0, title.height / 2).y;
            const chevronMiddle = chevron.mapToItem(header, 0, chevron.height / 2).y;
            verify(Math.abs(titleMiddle - chevronMiddle) <= title.height / 2,
                   width + ": the arrow is on the title's line, " + titleMiddle + ", " + chevronMiddle);
            compare(findChild(header, "conflictActions").mapToItem(header, 0, 0).y > titleMiddle, width === 500);
        }
    }
}
