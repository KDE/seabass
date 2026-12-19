// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "WheelStep.js" as WheelStep

// RekordboxExportSyncPage.qml over a copy of the committed anonymized
// stick (never the fixture), its real controller running. The fixture is
// in "Sync Needed" state with no record of an earlier save, so the page
// shows the numbers rekordbox_export_sync_controller_test pins: 1 playlist
// to create, 925 membership rows, 1245 conflicts on 959 rows, 1160 of Engine's own and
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
TestCase {
    id: testCase
    name: "RekordboxExportSyncPage"
    width: 1200
    height: 800
    visible: true
    when: windowShown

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
        failOnWarning(/TypeError/);
        failOnWarning(/ReferenceError/);
        failOnWarning(/is not a function/);
        failOnWarning(/Unable to assign/);
        failOnWarning(/Cannot read property/);
    }

    // withCovers: every Engine track names one real cover on the copy
    // (StickFixture::stickCopyWithEngineCovers).
    function openOnAFreshCopy(withCovers) {
        const stick = withCovers ? stickFixture.stickCopyWithEngineCovers(testCase.fixtureRoot)
                                 : stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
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
        compare(sectionCountText(page, "conflicts"), "959");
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
                + "in rekordbox and is selected; what Engine DJ has and rekordbox lacks is left for you to decide. "
                + "Anything you leave undecided counts as Engine DJ's own from now on and is not asked again.");
        verify(intro.visible);
        compare(findChild(page.header, "conflictFigure").value, "959");
        compare(findChild(page.header, "checkedFigure").value, "952");
        compare(findChild(page.header, "checkedFigure").label, "selected");
        compare(findChild(page.header, "stageButton").text, "Stage Selected");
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

    function test_aSectionCheckboxTicksItsRows() {
        const page = openOnAFreshCopy();
        const check = findChild(sectionHeader(page, "membership"), "sectionCheck_membership");
        verify(check.visible);
        compare(check.checked, true, "every membership row starts ticked");
        mouseClick(check);
        compare(page.controller.sectionCheckedCounts["membership"], 0);
        compare(page.controller.checkedCount, 952 - 925);
        compare(findChild(page.header, "checkedFigure").value, String(952 - 925));
        compare(check.checked, false);
        mouseClick(check);
        compare(page.controller.sectionCheckedCounts["membership"], 925);
        compare(page.controller.checkedCount, 952);
        compare(check.checked, true);
        // No section-wide box where a tick writes nothing.
        compare(findChild(sectionHeader(page, "conflicts"), "sectionCheck_conflicts").visible, false);
    }

    function test_uncheckingTheNewPlaylistUnticksItsMembers() {
        const page = openOnAFreshCopy();
        const create = createRow(page);
        compare(rowData(page, create, "section"), "playlists");
        compare(rowData(page, create, "title"), "Playlist 01");
        const members = rowsDependingOn(page, rowData(page, create, "key"));
        compare(members.length, 14);
        for (const m of members) {
            compare(rowData(page, m, "included"), true);
        }
        const check = findChild(rowItem(page, create), "rowCheck");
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
        compare(page.controller.conflictCount, 958);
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
        compare(page.controller.conflictCount, 959);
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
        compare(legendText("changed"), "779 tracks moved between playlists, 1 rating or comment changed, 17 tracks' cues changed, 8 restores onto rekordbox");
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
        const engineAll = findChild(header, "engineSideForAllButton");
        const clearAll = findChild(header, "clearAllChoicesButton");
        verify(rekordboxAll.visible && engineAll.visible && clearAll.visible);
        compare(rekordboxAll.text, "rekordbox's side for all");
        compare(engineAll.text, "Engine DJ's side for all");
        compare(clearAll.text, "Clear all choices");
        compare(clearAll.enabled, false, "nothing to clear yet");
        compare(findChild(sectionHeader(page, "membership"), "rekordboxSideForAllButton").visible, false,
                "only the conflicts have them");
        const removalsBefore = page.controller.sectionCounts["tracksToRemove"];
        mouseClick(findChild(sectionHeader(page, "conflicts"), "rekordboxSideForAllButton"));
        compare(page.controller.conflictCount, 0);
        verify(page.controller.sectionCounts["tracksToRemove"] > removalsBefore, "the import conflicts' removals");
        compare(rowData(page, 0, "resolvedSide"), "rekordbox");
        mouseClick(findChild(sectionHeader(page, "conflicts"), "engineSideForAllButton"));
        compare(page.controller.sectionCounts["tracksToRemove"], removalsBefore);
        compare(rowData(page, 0, "resolvedSide"), "engine");
        const clear = findChild(sectionHeader(page, "conflicts"), "clearAllChoicesButton");
        verify(clear.enabled);
        mouseClick(clear);
        compare(page.controller.conflictCount, 959);
        compare(page.controller.checkedCount, 952);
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
        compare(bar.height, Theme.tightSpacing);
        compare(legend.visible, false);
        verify(page.header.height < fullHeader - 40, "folded " + page.header.height + ", was " + fullHeader);
        for (const name of ["checkedFigure", "conflictFigure", "stageButton", "breadcrumb"]) {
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
    // Engine staged (the fixture adds no track; a cue write is a track the
    // save writes to Engine too): the page says how many get none of
    // rekordbox's analysis and where the switch is, with no link and no
    // dashes. Switched on while staged, the line says to stage again;
    // unstaged, it goes.
    function test_copyingOffIsSaidWhenStaged() {
        const page = openOnAFreshCopy();
        for (const name of ["playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                            "cuesToEngine", "restoresToRekordbox"]) {
            page.controller.setSectionIncluded(name, false);
        }
        const note = findChild(page, "analysisOffNote");
        verify(note !== null);
        compare(note.visible, false, "nothing staged, nothing said");
        page.controller.setSectionIncluded("cuesToEngine", true);
        verify(page.controller.checkedCount > 0, "the fixture has cues for Engine DJ");
        mouseClick(findChild(page.header, "stageButton"));
        compare(page.controller.errorMessage, "");
        // The fixture's cue rows onto Engine are 17 tracks rekordbox analysed.
        compare(note.text, "17 tracks this sync writes to Engine get no beat grid or waveform from rekordbox, "
                + "because copying beat grids and waveforms is off in Preferences, under Cues & Grids.");
        compare(note.visible, true);
        compare(note.textFormat, Text.PlainText, "no link");
        verify(note.text.indexOf("-") < 0 && note.text.indexOf("\u2013") < 0 && note.text.indexOf("\u2014") < 0,
               "no dashes on screen");
        realAppSettings.copyBeatGridsOnSync = true;
        compare(note.text, "Copying beat grids was switched on after this was staged: stage again for the 17 "
                + "tracks this sync writes to Engine to get rekordbox's beat grids. 17 tracks this sync writes to "
                + "Engine get no waveform from rekordbox, because copying waveforms is off in Preferences, under "
                + "Cues & Grids.");
        realAppSettings.copyBeatGridsOnSync = false;
        compare(note.text.indexOf("is off in Preferences, under Cues & Grids.") > 0, true, "off again, said off again");
        mouseClick(findChild(page.header, "unstageAllButton"));
        compare(page.controller.stagedCount, 0);
        compare(page.controller.analysisOffNote, "");
        compare(note.visible, false);
    }

    function test_aSmallSelectionSavedThroughTheHost() {
        const page = openOnAFreshCopy();
        for (const name of ["playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                            "cuesToEngine", "restoresToRekordbox"]) {
            page.controller.setSectionIncluded(name, false);
        }
        compare(page.controller.checkedCount, 0);
        const create = createRow(page);
        const members = rowsDependingOn(page, rowData(page, create, "key"));
        for (const m of members) {
            mouseClick(findChild(rowItem(page, m), "rowCheck"));
        }
        compare(rowData(page, create, "included"), true, "a member brings its playlist");
        compare(page.controller.checkedCount, 15);
        compare(findChild(page.header, "checkedFigure").value, "15");

        mouseClick(findChild(page.header, "stageButton"));
        compare(page.controller.errorMessage, "");
        compare(page.controller.stagedCount, 15);
        compare(findChild(page.header, "stageButton").text, "Stage Selected Again");
        compare(findChild(rowItem(page, create), "stagedLabel").visible, true);
        compare(findChild(page.header, "unstageAllButton").visible, true);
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
        // The save is confirmed by the toast, in the summary's words, not
        // by a dialog to close (#97). Looked at here, while it is up: it
        // hides by itself, and the analysis below can outlast it.
        const toast = findChild(page, "savedToast");
        verify(toast !== null, "the page has its confirmation toast");
        const said = summary.written + " " + summary.unit + " " + summary.verb;
        tryVerify(() => toast.showing && findChild(toast, "confirmationToastLabel").text === said,
                  5000, "the toast says the save");

        // Analysed again: the record is there, and what is left is what
        // nobody decided, now Engine's own, and the conflicts that remain.
        tryVerify(() => page.controller.hasBaseline && !page.controller.busy, 120000, "the page analyses again");
        compare(page.controller.stagedCount, 0);
        compare(page.controller.sectionCounts["conflicts"], 3);
        // 2422 before the empty-pad rule (12391d90): the fixture's 17
        // "Engine set pad N" rows were kept then and are writes onto
        // rekordbox now, so they are no longer Engine's own.
        compare(page.controller.sectionCounts["engineOwnKept"], 2405);
        compare(page.controller.sectionCounts["engineOnlyPlaylists"], 17);
        compare(page.controller.sectionCounts["playlists"], 0);
        compare(page.controller.sectionCounts["membership"], 0);
        compare(findChild(page.header, "introLabel").text,
                "Compared with how this stick looked when Seabass last saved it, export 15132.");
        compare(page.firstSection, "conflicts");
        // Nothing left to write or decide but the conflicts: no bar, and
        // the first line still asks.
        compare(findChild(page.header, "overview").visible, false);
        compare(page.controller.proposalEmpty, false);
        const undo = findChild(page.header, "undoLastSaveButton");
        verify(undo.visible, "Undo is offered");
        verify(undo.enabled);
        const dialog = findChild(page, "summaryDialog");
        verify(dialog !== null, "the lookup reaches the host's summary dialog");
        verify(!dialog.visible, "no summary dialog over a save that landed whole");
        // The record is there and nothing is selected: the conflicts left
        // need an answer first. Stage Selected is not offered for nothing,
        // and says why on hover (#97).
        compare(page.controller.checkedCount, 0);
        compare(page.controller.canStage, false);
        const stage = findChild(page.header, "stageButton");
        verify(stage.visible);
        compare(stage.enabled, false, "nothing to stage");
        compare(stage.tip, "Nothing is selected. Tick the rows to stage, or answer a conflict.");
        // One synthetic move is sometimes never delivered (seen on Qt 6.12
        // under Xvfb), so the move is repeated until the hover lands.
        tryVerify(() => { mouseMove(stage); return findChild(page.header, "stageSlot").tipShown; }, 2000, "the disabled button says why on hover");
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
            readonly property var categoryCounts: ({})
            property bool analyzed: true
            property bool busy: false
            property bool writing: false
            property bool canUndo: false
            property bool onlyCues: false
            property bool proposalEmpty: true
            property bool hasBaseline: true
            property bool canStage: false
            property bool scanCancellable: false
            property int checkedCount: 0
            property int conflictCount: 0
            property int startCueOverEngineCount: 0
            property int stagedCount: 0
            property int scanCurrent: 0
            property int scanTotal: 0
            property string scanLabel: ""
            property string errorMessage: ""
            property string statusMessage: ""
            property string introText: ""
            readonly property var legendTexts: ({})
            property int stageCalls: 0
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
            function clearAllConflictResolutions() {}
            function stageSelected() { stageCalls++; }
            function unstageAll() {}
            function undoLastOperation() {}
            function rememberExport() { rememberCalls++; }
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
        compare(findChild(page.header, "stageButton").visible, false, "no Stage Selected");
        compare(findChild(page.header, "rememberRow").visible, false, "nothing to remember either");
        const save = findChild(page, "saveButton");
        verify(save === null || !save.visible, "no save");
    }

    // Without a record: its own button, saying what it does, and the toast
    // after it in the controller's words.
    function test_matchingLibrariesWithoutARecordOfferToRememberTheExport() {
        const fake = createTemporaryObject(matchingControllerComponent, testCase,
                                           {rows: stickFixture.emptyExportSyncRows(), hasBaseline: false,
                                            canStage: true});
        const page = createTemporaryObject(pageComponent, testCase, {controller: fake});
        verify(page !== null);
        waitForRendering(page);
        compare(findChild(page.header, "explanationLabel").text,
                "Engine already matches this stick's rekordbox library.");
        compare(findChild(page.header, "stageButton").visible, false, "no Stage Selected for an empty change");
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
        compare(fake.stageCalls, 0);
        fake.recordSaved("Remembered this export: 11 tracks and 3 playlists.");
        const toast = findChild(page, "savedToast");
        tryCompare(toast, "showing", true, 2000);
        compare(findChild(toast, "confirmationToastLabel").text, "Remembered this export: 11 tracks and 3 playlists.");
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
    function test_oneLeftLine() {
        const page = openOnAFreshCopy();
        const crumb = findChild(page.header, "breadcrumb");
        compare(leftOf(page, crumb), Theme.pageMargin);
        compare(leftOf(page, findChild(page.header, "introLabel")), Theme.pageMargin);
        compare(leftOf(page, findChild(page.header, "legendChip")), Theme.pageMargin);
        compare(leftOf(page, listOf(page)), Theme.pageMargin);
        const header = sectionHeader(page, "membership");
        const sectionBox = findChild(header, "sectionCheck_membership");
        compare(leftOf(page, sectionBox.indicator), Theme.pageMargin);
        const create = createRow(page);
        compare(leftOf(page, findChild(rowItem(page, create), "rowCheck").indicator), Theme.pageMargin);
        // Their padding is every side's, under any style: FluentWinUI3 sets
        // leftPadding itself, which outweighs a plain `padding: 0`, and put
        // both boxes 4 px off the line on Windows.
        for (const control of [sectionBox, findChild(rowItem(page, create), "rowCheck"),
                               findChild(header, "sectionChevron")]) {
            verify(control !== null);
            compare([control.leftPadding, control.rightPadding, control.topPadding, control.bottomPadding].join(),
                    "0,0,0,0", control.objectName + "'s padding");
        }
        // A row gap between the box and the chip, and the section's title
        // over its rows' chips.
        const chip = findChild(rowItem(page, create), "directionChip");
        const box = findChild(rowItem(page, create), "rowCheck");
        verify(leftOf(page, chip) - (leftOf(page, box.indicator) + box.indicator.width) >= Theme.rowSpacing,
               "chip at " + leftOf(page, chip) + ", box ends at " + (leftOf(page, box.indicator) + box.indicator.width));
        compare(leftOf(page, findChild(sectionHeader(page, "membership"), "sectionTitle")),
                leftOf(page, findChild(rowItem(page, firstRowWhere(page, (i) => rowData(page, i, "section") === "membership")),
                                       "directionChip")));
        // A section without a box puts its title on the line.
        compare(leftOf(page, findChild(sectionHeader(page, "conflicts"), "sectionTitle")), Theme.pageMargin);
        // Every title in one column, whatever the row carries.
        const kept = firstRowWhere(page, (i) => rowData(page, i, "section") === "engineOwnKept");
        page.toggleSection("engineOwnKept");
        compare(leftOf(page, findChild(rowItem(page, kept), "rowTitle")),
                leftOf(page, findChild(rowItem(page, create), "rowTitle")));
        compare(leftOf(page, findChild(rowItem(page, 0), "rowTitle")), leftOf(page, findChild(rowItem(page, create), "rowTitle")));
    }

    // A track's row shows its cover where the model names one, the
    // placeholder square where it names none; a playlist's row leaves the
    // slot empty; the titles stay in one column either way.
    function test_trackRowsShowTheirCovers() {
        const page = openOnAFreshCopy(true);
        // A conflict about an Engine row rekordbox no longer lists:
        // Engine's copy, so Engine's cover.
        const first = firstRowWhere(page, (i) => rowData(page, i, "kind") === "conflict" && rowData(page, i, "hasTrack"));
        verify(first >= 0);
        const url = rowData(page, first, "artworkPath");
        verify(url.indexOf("file:") === 0, url);
        verify(url.indexOf("seabass-test-cover.png") > 0, url);
        let item = rowItem(page, first);
        const slot = findChild(item, "rowCoverSlot");
        verify(slot.visible);
        const art = findChild(item, "rowArtwork");
        compare(art.source.toString(), url);
        tryCompare(art, "showing", "source", 5000, "the cover loads");
        verify(findChild(art, "artworkImage").sourceSize.width > 0, "decoded at the size it is drawn");
        compare(slot.width, page.coverSide);
        // A membership's track is rekordbox's, whose cover the fixture
        // names but does not have (the anonymizer strips the images): the
        // load fails and the placeholder square shows, never a broken frame.
        const member = firstRowWhere(page, (i) => rowData(page, i, "kind") === "addMember");
        const memberUrl = rowData(page, member, "artworkPath");
        verify(memberUrl.indexOf("/PIONEER/Artwork/") > 0, memberUrl);
        item = rowItem(page, member);
        verify(findChild(item, "rowCoverSlot").visible, "the placeholder square");
        const memberArt = findChild(item, "rowArtwork");
        compare(memberArt.source.toString(), memberUrl);
        tryCompare(memberArt, "sourceFailed", true, 5000, "the named file is not there");
        compare(memberArt.showing, "");
        // A playlist's row: no slot drawn, its title in the same column.
        const create = createRow(page);
        compare(rowData(page, create, "hasTrack"), false);
        compare(rowData(page, create, "artworkPath"), "");
        const createItem = rowItem(page, create);
        compare(findChild(createItem, "rowCoverSlot").visible, false);
        compare(leftOf(page, findChild(createItem, "rowTitle")), leftOf(page, findChild(rowItem(page, member), "rowTitle")));
        if (screenshotDir && screenshotDir.length > 0) {
            listOf(page).positionViewAtBeginning();
            const headerDetails = findChild(page.header, "headerDetails");
            tryVerify(() => headerDetails.visible && headerDetails.height === headerDetails.implicitHeight, 2000);
            tryCompare(findChild(rowItem(page, first), "rowArtwork"), "showing", "source", 5000);
            waitForRendering(page);
            wait(300);
            grabImage(page).save(screenshotDir + "/rekordbox-export-sync-page-covers.png");
        }
    }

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
    function test_everySectionFoldsAndUnfoldsToItsRows() {
        const page = openOnAFreshCopy();
        const counts = page.controller.sectionCounts;
        const shown = shownBySection(page);
        for (const name of page.sectionOrder) {
            compare(shown[name] || 0, expectedShown(page, name, counts[name] || 0), name + " at the start");
        }
        foldEverySectionAndBack(page);
        // And with an answer's rows after the conflicts: every conflict
        // answered toward rekordbox adds removal rows to their section.
        page.controller.resolveAllConflicts(true);
        tryVerify(() => (page.controller.sectionCounts["tracksToRemove"] || 0) > 0, 2000);
        wait(50);
        const answered = page.controller.sectionCounts;
        const shownAnswered = shownBySection(page);
        for (const name of page.sectionOrder) {
            compare(shownAnswered[name] || 0, expectedShown(page, name, answered[name] || 0),
                    name + " after the answers");
        }
        foldEverySectionAndBack(page);
    }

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
            property bool proposalEmpty: false
            property bool hasBaseline: true
            property bool scanCancellable: false
            property int checkedCount: 0
            property int conflictCount: 1
            property int stagedCount: 0
            property int scanCurrent: 0
            property int scanTotal: 0
            property string scanLabel: ""
            property string errorMessage: ""
            property string statusMessage: ""
            property string introText: ""
            readonly property var legendTexts: ({})
            signal scanCancelled()
            function analyze() {}
            function cancelScan() {}
            function setIncluded() {}
            function setSectionIncluded() {}
            function resolveConflict() {}
            function clearConflictResolution() {}
            function resolveAllConflicts() {}
            function clearAllConflictResolutions() {}
            function stageSelected() {}
            function unstageAll() {}
            function undoLastOperation() {}
        }
    }
    function test_everySectionFoldsAndUnfoldsOnHandBuiltRows() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase,
                                           {rows: stickFixture.handBuiltExportSyncRows()});
        const page = createTemporaryObject(pageComponent, testCase, {controller: fake});
        verify(page !== null);
        waitForRendering(page);
        compare(fake.sectionCounts["playlists"], 4);
        compare(fake.sectionCounts["cuesToEngine"], 3);
        const shown = shownBySection(page);
        for (const name of page.sectionOrder) {
            compare(shown[name] || 0, expectedShown(page, name, fake.sectionCounts[name] || 0), name + " at the start");
        }
        foldEverySectionAndBack(page);
        // Through the header, as a person does it: fold Playlists, then
        // open it again from its chevron.
        mouseClick(findChild(sectionHeader(page, "playlists"), "sectionChevron"));
        compare(shownBySection(page)["playlists"], 1);
        mouseClick(findChild(sectionHeader(page, "playlists"), "sectionChevron"));
        compare(shownBySection(page)["playlists"], 4, "Playlists opens to its four rows");
        mouseClick(findChild(sectionHeader(page, "cuesToEngine"), "sectionTitle"));
        mouseClick(findChild(sectionHeader(page, "cuesToEngine"), "sectionTitle"));
        compare(shownBySection(page)["cuesToEngine"], 3, "Cues to Engine DJ opens to its three rows");
        // Every section folded through its header, then each opened again.
        for (const name of page.sectionOrder) {
            if ((fake.sectionCounts[name] || 0) > 0 && !page.isCollapsed(name)) {
                mouseClick(findChild(sectionHeader(page, name), "sectionChevron"));
            }
        }
        for (const name of page.sectionOrder) {
            const count = fake.sectionCounts[name] || 0;
            if (count === 0) {
                continue;
            }
            compare(shownBySection(page)[name], 1, name + " folded");
            mouseClick(findChild(sectionHeader(page, name), "sectionChevron"));
            compare(page.isCollapsed(name), false, name + " opened");
            compare(shownBySection(page)[name], count, name + " opens to its rows");
            const first = firstRowWhere(page, (i) => rowData(page, i, "section") === name);
            for (let i = first; i < first + count; ++i) {
                const item = rowItem(page, i);
                verify(item.visible && item.height > 0, name + " row " + i + " is drawn");
                // Drawn as itself: the delegate's section and title are
                // the model's for that row.
                compare(item.section, name, "row " + i + "'s delegate says its section");
                compare(item.title, rowData(page, i, "title"), "row " + i + "'s delegate shows its title");
            }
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
    function test_theViewNeverLosesARowDuringTheOpen() {
        const opened = openOnLargeRows();
        const page = opened.page;
        const list = listOf(page);
        const shown = shownGroup(page);
        verify(shown !== null);
        compare(shown.count, 0);
        const counts = [];
        const positions = [];
        const onCount = () => counts.push(shown.count);
        const onMove = () => positions.push(Math.round(list.contentY) + "/" + Math.round(list.originY));
        shown.countChanged.connect(onCount);
        list.contentYChanged.connect(onMove);
        list.originYChanged.connect(onMove);
        fillLargeRows(opened);
        shown.countChanged.disconnect(onCount);
        list.contentYChanged.disconnect(onMove);
        list.originYChanged.disconnect(onMove);
        const total = expectedShownTotal(page);
        console.log("rows " + page.rowsModel.items.count + ", shown at the end " + total + ", shown over the open: "
                    + JSON.stringify(counts) + ", contentY/originY over the open: " + JSON.stringify(positions));
        compare(page.rowsModel.items.count, 3060);
        compare(total, 3060 - 1297, "1297 rows folded away at the start");
        verify(counts.length > 0, "the view took the rows");
        for (let i = 1; i < counts.length; ++i) {
            verify(counts[i] >= counts[i - 1], "the view lost rows during the open: " + JSON.stringify(counts));
        }
        verify(Math.max(...counts) <= total, "the view held rows a fold then took out: " + JSON.stringify(counts));
        compare(list.count, total);
    }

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
    function test_opensAtTheTopAndStaysThereThroughAReset() {
        const opened = openOnLargeRows();
        const page = opened.page;
        const list = listOf(page);
        fillLargeRows(opened);
        console.log("after the open: contentY " + list.contentY + ", originY " + list.originY);
        expectAtTheTop(page, "on open");
        // Engine's own opened by hand, the list scrolled down it, then the
        // rows analysed again.
        page.toggleSection("engineOwnKept");
        compare(shownBySection(page)["engineOwnKept"], 1000);
        const kept = firstRowWhere(page, (i) => rowData(page, i, "section") === "engineOwnKept");
        list.positionViewAtIndex(page.viewIndexOf(kept), ListView.Beginning);
        waitForRendering(list);
        verify(list.contentY > list.originY + 1000, "scrolled down: " + list.contentY);
        const group = shownGroup(page);
        const counts = [];
        const onCount = () => counts.push(group.count);
        group.countChanged.connect(onCount);
        fillLargeRows(opened);
        group.countChanged.disconnect(onCount);
        console.log("after the second reset: contentY " + list.contentY + ", originY " + list.originY
                    + ", shown over the reset: " + JSON.stringify(counts));
        verify(counts.every((count) => count <= expectedShownTotal(page)),
               "the view held rows a fold then took out: " + JSON.stringify(counts));
        expectAtTheTop(page, "analysed again");
        compare(page.isCollapsed("engineOwnKept"), false, "the hand's fold holds");
        const shown = shownBySection(page);
        compare(shown["engineOwnKept"], 1000);
        compare(shown["engineOnlyPlaylists"], 1, "still folded");
        compare(shown["notAdded"], 1, "still folded");
        compare(shown["membership"], 600);
    }

    // A cue row, opened, draws each copy's cues on its waveform as Sync
    // Cue Points does: rekordbox's and Engine's side by side, the copy the
    // save writes marked as the target. Closed, it draws none; a
    // membership row draws none even open.
    function test_aCueRowShowsBothCopiesCuesWhenOpened() {
        const page = openOnAFreshCopy();
        const cueRow = firstRowWhere(page, (i) => rowData(page, i, "section") === "cuesToEngine");
        verify(cueRow >= 0, "the fixture has cues to Engine DJ");
        const sides = rowData(page, cueRow, "cueSides");
        compare(sides.length, 2);
        compare(sides[0].side, "rekordbox");
        compare(sides[1].side, "engine");
        compare(sides[1].written, true, "cues to Engine DJ write Engine DJ's copy");
        let item = rowItem(page, cueRow);
        compare(findChild(item, "cueStrips").visible, false, "closed: no strips");
        mouseClick(findChild(item, "rowTitle"));
        item = rowItem(page, cueRow);
        const strips = findChild(item, "cueStrips");
        verify(strips.visible);
        const built = findChildrenWhere(strips, (o) => o.objectName === "cueStrip");
        compare(built.length, 2, "one strip per copy");
        const waveforms = findChildrenWhere(strips, (o) => o.objectName === "cueStripWaveform");
        compare(waveforms.length, 2);
        let markers = 0;
        for (let i = 0; i < 2; ++i) {
            compare(waveforms[i].format, sides[i].side);
            // Every cue of that copy is a marker on its strip.
            compare(waveforms[i].cueData.length, sides[i].cues.length, sides[i].side + "'s cues on its strip");
            markers += waveforms[i].cueData.length;
            verify(waveforms[i].height >= 40);
        }
        verify(markers > 0, "the strips carry markers");
        const texts = findChildrenWhere(strips, (o) => o.objectName === "cueStripText").map((o) => o.text);
        compare(texts, [sides[0].cueText, sides[1].cueText]);
        verify(texts[1].indexOf("gains") >= 0 || texts[1].indexOf("loses") >= 0, texts[1]);
        if (screenshotDir && screenshotDir.length > 0) {
            listOf(page).positionViewAtIndex(page.viewIndexOf(cueRow), ListView.Beginning);
            waitForRendering(page);
            wait(300);
            grabImage(page).save(screenshotDir + "/rekordbox-export-sync-page-cue-row-open.png");
        }
        // A membership row: nothing to draw, open or not.
        const member = firstRowWhere(page, (i) => rowData(page, i, "section") === "membership");
        compare(rowData(page, member, "cueSides").length, 0);
        mouseClick(findChild(rowItem(page, member), "rowTitle"));
        const memberItem = rowItem(page, member);
        compare(findChild(memberItem, "cueStrips").visible, false);
        compare(findChildrenWhere(memberItem, (o) => o.objectName === "cueStrip").length, 0);
    }

    // A section folds from its chevron or its title: its rows are gone
    // and the next section moves up; the header stays with its count.
    // Engine's own and the refused adds start folded. A fold is kept by
    // name while the list is analysed again.
    function test_sectionsFold() {
        const page = openOnAFreshCopy();
        compare(page.isCollapsed("engineOwnKept"), true);
        compare(page.isCollapsed("notAdded"), true);
        compare(page.isCollapsed("engineOnlyPlaylists"), true);
        compare(page.isCollapsed("conflicts"), false);
        compare(page.isCollapsed("membership"), false);
        compare(findChild(sectionHeader(page, "engineOwnKept"), "sectionChevron").iconName, "arrow-right");
        // What the two never-written sections are, beside their counts.
        const keptNote = findChild(sectionHeader(page, "engineOwnKept"), "sectionNote");
        compare(keptNote.text, "Engine DJ's own changes. Nothing here is written; Sync Cue Points syncs them back to "
                + "rekordbox.");
        verify(Qt.colorEqual(String(keptNote.color), String(Theme.textMuted)));
        const onlyHeader = sectionHeader(page, "engineOnlyPlaylists");
        compare(findChild(onlyHeader, "sectionTitle").text, "Playlists only Engine DJ has");
        compare(findChild(onlyHeader, "sectionNote").text,
                "rekordbox has no playlist of this name; nothing is written, and nothing is removed");
        const countLabel = findChild(onlyHeader, "sectionCount");
        verify(findChild(onlyHeader, "sectionNote").mapToItem(onlyHeader, 0, 0).x
               < countLabel.mapToItem(onlyHeader, 0, 0).x + countLabel.width + 3 * Theme.rowSpacing, "beside the count");
        compare(findChild(onlyHeader, "sectionChevron").iconName, "arrow-right", "folded at the start");
        const onlyRow = firstRowWhere(page, (i) => rowData(page, i, "section") === "engineOnlyPlaylists");
        verify(/^\d+ tracks?$|^folder$/.test(rowData(page, onlyRow, "detail")), rowData(page, onlyRow, "detail"));
        const kept = firstRowWhere(page, (i) => rowData(page, i, "section") === "engineOwnKept");
        let keptItem = rowItem(page, kept);
        compare(keptItem.visible, false, "a folded section's row is not shown");
        compare(keptItem.height, 0);

        const create = createRow(page);
        // From the playlists' header to the membership's: content
        // coordinates move as the list lays out, the distance does not.
        const gap = () => {
            const playlists = sectionHeader(page, "playlists");
            return findChildWhere(listOf(page), (o) => o.objectName === "sectionHeader_membership" && o.visible).y
                - playlists.y;
        };
        const membershipGap = gap();
        const playlistsHeader = sectionHeader(page, "playlists");
        const chevron = findChild(playlistsHeader, "sectionChevron");
        compare(chevron.iconName, "arrow-down");
        mouseClick(chevron);
        compare(page.isCollapsed("playlists"), true);
        let item = rowItem(page, create);
        compare(item.visible, false, "the create's row is gone");
        compare(item.height, 0);
        compare(findChild(item, "rowTitle"), null, "nothing is built inside a folded row");
        verify(gap() < membershipGap - 20, "the next header moved up: " + gap() + ", was " + membershipGap);
        compare(findChild(sectionHeader(page, "playlists"), "sectionCount").text, "1", "the count stays");
        verify(findChild(sectionHeader(page, "playlists"), "sectionCheck_playlists").visible, "the box stays");
        compare(page.controller.sectionCounts["playlists"], 1, "the model is not filtered");
        // A long section: only its first row stays in the view, as the
        // empty shell that carries the header.
        const members = firstRowWhere(page, (i) => rowData(page, i, "section") === "membership");
        const shownBefore = listOf(page).count;
        mouseClick(findChild(sectionHeader(page, "membership"), "sectionChevron"));
        compare(listOf(page).count, shownBefore - 924);
        compare(page.viewIndexOf(members + 1), -1);
        compare(rowItem(page, members).height, 0);
        compare(findChild(sectionHeader(page, "membership"), "sectionCount").text, "925");
        mouseClick(findChild(sectionHeader(page, "membership"), "sectionChevron"));
        compare(listOf(page).count, shownBefore);
        if (screenshotDir && screenshotDir.length > 0) {
            listOf(page).positionViewAtIndex(page.viewIndexOf(create), ListView.Center);
            waitForRendering(page);
            wait(300);
            grabImage(page).save(screenshotDir + "/rekordbox-export-sync-page-section-folded.png");
        }

        // Analysed again: the fold holds, by name.
        page.controller.analyze(page.stickLabel, page.rekordboxPath, page.enginePath);
        tryVerify(() => page.controller.busy, 5000, "the analysis starts");
        tryCompare(page.controller, "busy", false, 120000);
        compare(page.isCollapsed("playlists"), true);
        compare(rowItem(page, createRow(page)).visible, false, "still folded after the analysis");

        // The title opens it again.
        mouseClick(findChild(sectionHeader(page, "playlists"), "sectionTitle"));
        compare(page.isCollapsed("playlists"), false);
        item = rowItem(page, createRow(page));
        verify(item.visible && item.height > 0, "the row is back");
        verify(findChild(item, "rowTitle") !== null);
        compare(findChild(sectionHeader(page, "playlists"), "sectionChevron").iconName, "arrow-down");
        tryVerify(() => Math.abs(gap() - membershipGap) < 1, 2000, "the next header is back where it was");
    }

    // What picking a side means: a line under the conflicts' header, the
    // two sentences in its help and on the buttons that answer all.
    function test_conflictsSayWhatASideMeans() {
        const page = openOnAFreshCopy();
        const header = sectionHeader(page, "conflicts");
        const line = findChild(header, "conflictExplanation");
        verify(line.visible);
        compare(line.text, "Each button says what it writes. Nothing is written for a conflict you leave open.");
        verify(Qt.colorEqual(String(line.color), String(Theme.textMuted)), "muted");
        const title = findChild(header, "sectionTitle");
        verify(line.mapToItem(header, 0, 0).y > title.mapToItem(header, 0, 0).y + title.height - 1,
               "under the header's title");
        compare(page.conflictExplanation,
                "rekordbox's side makes Engine DJ match what rekordbox has now, for example by removing a track "
                + "rekordbox no longer lists. Engine DJ's side keeps what Engine DJ has, and for some cues and ratings "
                + "puts Engine DJ's version back onto rekordbox, or for a playlist rekordbox may have renamed adds "
                + "rekordbox's beside Engine DJ's.");
        const info = findChild(header, "conflictInfoButton");
        verify(info.visible);
        compare(info.summaryText, page.conflictExplanation);
        verify(findChild(header, "rekordboxSideForAllButton").toolTipText.indexOf(page.conflictExplanation) > 0);
        verify(findChild(header, "engineSideForAllButton").toolTipText.indexOf(page.conflictExplanation) > 0);
        compare(findChild(sectionHeader(page, "membership"), "conflictExplanation").visible, false);
        compare(findChild(sectionHeader(page, "membership"), "conflictInfoButton").visible, false);
        // A row's buttons are its own concrete answer: a track's, and a
        // playlist's worth of them in one row.
        const single = firstRowWhere(page, (i) => rowData(page, i, "kind") === "conflict"
            && rowData(page, i, "rekordboxChoiceLabel") === "Remove this track from Engine DJ");
        verify(single >= 0);
        compare(findChild(rowItem(page, single), "engineChoiceButton").text, "Keep it in Engine DJ");
        const group = firstRowWhere(page, (i) => rowData(page, i, "kind") === "conflictGroup");
        verify(group >= 0);
        const groupItem = rowItem(page, group);
        verify(/^Remove these \d+ tracks from Engine DJ$/.test(findChild(groupItem, "rekordboxChoiceButton").text));
        compare(findChild(groupItem, "engineChoiceButton").text, "Keep them in Engine DJ");
    }

    // The tracks Engine imported that rekordbox no longer lists, asked
    // per Engine playlist rather than per track: a playlist removed or
    // emptied in rekordbox made every one of its tracks a conflict, each
    // with a page of metadata, and nothing said why.
    function test_tracksRekordboxNoLongerListsAreAskedPerPlaylist() {
        const page = openOnAFreshCopy();
        const group = firstRowWhere(page, (i) => rowData(page, i, "kind") === "conflictGroup");
        verify(group >= 0);
        compare(rowData(page, group, "isConflict"), true);
        compare(rowData(page, group, "hasTrack"), false);
        const detail = rowData(page, group, "detail");
        verify(/^\d+ tracks rekordbox no longer lists$/.test(detail), detail);
        const n = parseInt(detail);
        verify(n >= 2);
        verify(rowData(page, group, "reason").indexOf("no longer lists") > 0, rowData(page, group, "reason"));
        compare(findChild(rowItem(page, group), "rowReason").visible, true);
        compare(findChild(rowItem(page, group), "rowCoverSlot").visible, false);
        page.toggleExpanded(group);
        const lines = findChild(rowItem(page, group), "rowDetails").text.split("\n");
        compare(lines[0].indexOf("Why: "), 0);
        compare(lines.length, 6 + n, "what each button does once, then one line a track");
        verify(lines.every((line) => line.indexOf("Title: ") < 0 && line.indexOf("BPM: ") < 0), "no field lists");
        const removalsBefore = page.controller.sectionCounts["tracksToRemove"];
        const openBefore = page.controller.conflictCount;
        mouseClick(findChild(rowItem(page, group), "rekordboxChoiceButton"));
        compare(page.controller.sectionCounts["tracksToRemove"], removalsBefore + n, "one removal a track");
        compare(page.controller.conflictCount, openBefore - 1, "one question answered");
        mouseClick(findChild(rowItem(page, group), "undoChoiceButton"));
        compare(page.controller.sectionCounts["tracksToRemove"], removalsBefore);
    }

    // A track's row plays from its cover: the key shows over the cover
    // while the row is hovered, plays the row's copy, and stays while that
    // is the track playing.
    function test_aTrackRowPlaysFromItsCover() {
        const page = openOnAFreshCopy(true);
        const row = firstRowWhere(page, (i) => rowData(page, i, "kind") === "conflict" && rowData(page, i, "hasTrack")
            && (rowData(page, i, "playTrack").filePath || "").length > 0);
        verify(row >= 0);
        const track = rowData(page, row, "playTrack");
        const item = rowItem(page, row);
        const play = findChild(item, "rowPlayButton");
        mouseMove(page, 1, 1);
        compare(play.visible, false, "hidden until the row is hovered");
        // Repeated until the hover lands, as for the stage button's tip.
        tryVerify(() => { mouseMove(item, item.width / 2, item.height / 2); return play.visible; }, 5000,
                  "the row's play key shows on hover");
        mouseClick(play);
        tryCompare(realPlayback, "currentSourceId", track.sourceId);
        compare(realPlayback.currentFormat, track.side);
        mouseMove(page, 1, 1);
        verify(play.visible, "shown while it is the track playing");
        // A playlist's row has no cover, so no key.
        const create = createRow(page);
        compare(findChild(rowItem(page, create), "rowPlayButton").visible, false);
        realPlayback.pause();
    }

    // A track with no file to play: the key on its cover is disabled and
    // the cover says why (#133).
    function test_aCoverWithoutAFileSaysWhy() {
        realPlayback.stop();
        const page = openOnAFreshCopy(true);
        const row = firstRowWhere(page, (i) => rowData(page, i, "kind") === "conflict" && rowData(page, i, "hasTrack")
            && (rowData(page, i, "playTrack").filePath || "").length > 0);
        verify(row >= 0);
        const item = rowItem(page, row);
        // Mid list, so the tooltip has room above the cover.
        listOf(page).positionViewAtIndex(page.viewIndexOf(row), ListView.Center);
        // Held still before the pointer goes there: the list settles a
        // moment after it is moved.
        tryVerify(() => !listOf(page).moving, 5000);
        wait(500);
        waitForRendering(listOf(page));
        item.playTrack = Object.assign({}, rowData(page, row, "playTrack"), {filePath: ""});
        const cover = findChild(item, "rowCoverSlot");
        const key = findChild(item, "rowPlayButton");
        // Repeated until the hover lands, as for the stage button's tip.
        tryVerify(() => { mouseMove(cover, cover.width / 2, cover.height / 2); return key.visible; }, 5000,
                  "the cover's key shows on hover");
        compare(key.enabled, false, "nothing to play");
        tryVerify(() => cover.ToolTip.visible, 2000, "the cover says why");
        compare(cover.ToolTip.text, "No audio file on the stick for this track");
        mouseClick(key);
        wait(100);
        compare(realPlayback.hasTrack, false, "and nothing is loaded");
    }

    function test_screenshot() {
        if (!screenshotDir || screenshotDir.length === 0) {
            skip("SEABASS_SCREENSHOT_DIR not set");
        }
        const page = openOnAFreshCopy(true);
        waitForRendering(page);
        wait(100);
        grabImage(page).save(screenshotDir + "/rekordbox-export-sync-page.png");
        // Past the conflicts: the header folded, the writable sections.
        listOf(page).positionViewAtIndex(page.viewIndexOf(createRow(page)), ListView.Beginning);
        waitForRendering(page);
        wait(400);
        grabImage(page).save(screenshotDir + "/rekordbox-export-sync-page-playlists.png");
    }
}
