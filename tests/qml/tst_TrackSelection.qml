// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// The selected rows of Browse's track list (#564): what a click, a double
// click, a menu and the keys do to it, that open details follow it, and
// which changes of the list it lives through. Against the real controllers
// the page builds itself; the tracks are the fixture's (row i has the id
// i + 1), no stick is read. Drags are in tst_ScanPagePopup.qml, a real save
// in tst_BrowseKeepsPlaylistAfterSave.qml, a refused comment in
// tst_TrackEditing.qml.
TestCase {
    id: testCase
    name: "TrackSelection"
    width: 1000
    height: 700
    visible: true
    when: windowShown

    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }

    Component {
        id: pageComponent
        ScanPage {}
    }
    Component {
        id: spyComponent
        SignalSpy {}
    }

    property string lastPlaylistBefore: ""

    function init() {
        testCase.lastPlaylistBefore = realAppSettings.lastPlaylistName;
        realAppSettings.lastPlaylistName = "";
        failOnWarning(/recursive rearrange/);
        failOnWarning(/Cannot set activeFocusOnTab/);
    }
    function cleanup() {
        realPlayback.stop();
        realAppSettings.lastPlaylistName = testCase.lastPlaylistBefore;
        realAppSettings.trackRowSize = 2;
        realAppSettings.experimentalFeaturesEnabled = false;
        SystemFontMetrics.generalPointSizeOverride = 0;
        browseFixture.restore();
        // The pointer off the next page's rows.
        mouseMove(testCase, testCase.width - 1, testCase.height - 1);
    }

    function makePage(trackCount, cuesHeld) {
        browseFixture.holdCues(trackCount, true, true);
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1000, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        verify(page !== null);
        page.playlistSidebarOpen = false;
        const controller = findChild(page, "scanController");
        const t = {page: page, controller: controller, tracks: controller.tracks,
                   list: findChild(page, "trackListView"), panel: findChild(page, "trackDetailPanel"),
                   menu: findChild(page, "trackMenu")};
        tryCompare(t.list, "count", trackCount, 30000);
        tryCompare(controller, "busy", false);
        if (cuesHeld !== true) {
            browseFixture.releaseCues();
            tryCompare(controller, "cuesPending", false, 30000);
        }
        settle(t);
        return t;
    }

    function settle(t) {
        verify(waitForPolish(t.page.Window.window), "laid out");
        waitForRendering(t.page);
    }
    function trackRow(t, index) {
        tryVerify(() => {
            const item = t.list.itemAtIndex(index);
            return item !== null && item.width > 0 && item.height > 0;
        }, 5000, "a laid out row " + index);
        return t.list.itemAtIndex(index);
    }
    // On the title: clear of the cover and of the buttons at the end, with
    // the details beside the list too. The line that says how many are
    // selected lies over the last rows, how far up depends on the font: a
    // row under it is clicked beside it, not on its "Clear Selection".
    function clickRow(t, index, button, modifiers) {
        settle(t);
        const row = trackRow(t, index);
        const line = findChild(t.page, "selectionLine");
        const covered = line.visible && line.contains(row.mapToItem(line, 200, row.height / 2));
        const x = covered ? line.mapToItem(row, line.width, 0).x + 10 : 200;
        mouseClick(row, x, row.height / 2, button === undefined ? Qt.LeftButton : button,
                   modifiers === undefined ? Qt.NoModifier : modifiers);
    }
    function closeMenus(t) {
        for (const menu of [t.menu, findChild(t.page, "tracksMenu")]) {
            if (menu !== null) {
                menu.close();
                tryCompare(menu, "visible", false);
            }
        }
    }
    // The selected tracks in the list's order, by the model and by the rows
    // in sight.
    function selectedId(t) {
        const ids = [];
        for (let i = 0; i < t.list.count; ++i) {
            if (t.tracks.isSelected(t.tracks.sourceIdAt(i))) {
                ids.push(t.tracks.sourceIdAt(i));
            }
            const item = t.list.itemAtIndex(i);
            if (item !== null) {
                compare(item.selected, t.tracks.isSelected(item.sourceId), "row " + i + " shows what the model says");
            }
        }
        compare(t.tracks.selectedCount, ids.length);
        return ids.join(",");
    }

    function test_aClickSelectsAndOpensNothing() {
        const t = makePage(6);
        compare(selectedId(t), "");
        clickRow(t, 1);
        compare(selectedId(t), "2");
        compare(t.page.trackPanelOpen, false, "a click opens nothing");
        compare(t.list.activeFocus, true, "the keys are the list's now");
        const row = trackRow(t, 1);
        verify(Qt.colorEqual(row.color, Theme.rowSelected), "filled: " + row.color);
        verify(Qt.colorEqual(findChild(row, "rowSubtitle").color, Theme.rowSelectedMuted), "in readable ink");
        // As text: a Label keeps its colour in 8 bits a channel, the theme's
        // mixed one has more, and colorEqual() tells those two apart.
        compare(String(findChild(trackRow(t, 0), "rowSubtitle").color), String(Theme.textMuted));
        // The pointer is on it: the shade must not lie over the fill.
        mouseMove(row, 201, row.height / 2);
        wait(2 * Theme.shortTransitionDuration);
        compare(findChild(row, "rowHoverShade").visible, false, "no shade over it");

        clickRow(t, 3);
        compare(selectedId(t), "4", "one at a time");
        compare(t.page.trackPanelOpen, false);
    }

    function test_ctrlAddsAndShiftSelectsARange() {
        const t = makePage(12);
        const ctrl = Qt.ControlModifier;
        const shift = Qt.ShiftModifier;
        clickRow(t, 1);
        clickRow(t, 4, Qt.LeftButton, ctrl);
        compare(selectedId(t), "2,5", "Ctrl adds one");
        clickRow(t, 1, Qt.LeftButton, ctrl);
        compare(selectedId(t), "5", "and takes one out");
        clickRow(t, 7, Qt.LeftButton, shift);
        compare(selectedId(t), "2,3,4,5,6,7,8", "from the row clicked last, selected or not");
        clickRow(t, 0, Qt.LeftButton, shift);
        compare(selectedId(t), "1,2", "another range from the same start");
        clickRow(t, 5, Qt.LeftButton, ctrl);
        clickRow(t, 7, Qt.LeftButton, ctrl | shift);
        compare(selectedId(t), "1,2,6,7,8", "Ctrl and Shift add a range");
        clickRow(t, 3);
        compare(selectedId(t), "4", "a plain click is one row again");
        compare(t.page.trackPanelOpen, false);
        // The menu is of all of them, on one of them; else of its own row.
        clickRow(t, 5, Qt.LeftButton, ctrl);
        clickRow(t, 5, Qt.RightButton);
        compare(selectedId(t), "4,6", "a right click on one of them keeps them");
        closeMenus(t);
        clickRow(t, 0, Qt.RightButton);
        compare(selectedId(t), "1", "elsewhere it is that row's");
        closeMenus(t);
    }

    // Two quick clicks with Ctrl are two clicks, and open nothing.
    function test_aDoubleClickWithCtrlOpensNothing() {
        const t = makePage(6);
        clickRow(t, 0);
        settle(t);
        const row = trackRow(t, 2);
        mouseDoubleClickSequence(row, 200, row.height / 2, Qt.LeftButton, Qt.ControlModifier);
        compare(selectedId(t), "1");
        compare(t.page.trackPanelOpen, false);
    }

    // By the rows as they are listed: sorted the other way, and searched.
    function test_aRangeIsOfTheListAsItIsShown() {
        const t = makePage(12);
        t.page.sortByColumn("title");
        t.page.sortByColumn("title");
        compare(t.tracks.sourceIdAt(0), "12");
        clickRow(t, 1);
        clickRow(t, 3, Qt.LeftButton, Qt.ShiftModifier);
        compare(selectedId(t), "11,10,9");
        // The rows a search hides are out, and the range starts where the
        // list still has a row: at the one the keyboard is on.
        t.controller.search("Held Track 1008");
        compare(t.list.count, 1);
        compare(selectedId(t), "9");
        t.controller.search("");
        compare(selectedId(t), "9", "the hidden ones do not come back");
        clickRow(t, 5, Qt.LeftButton, Qt.ShiftModifier);
        compare(selectedId(t), "9,8,7");
    }

    function test_theKeysSelectSeveral() {
        const t = makePage(30);
        clickRow(t, 2);
        keyClick(Qt.Key_Down, Qt.ShiftModifier);
        keyClick(Qt.Key_Down, Qt.ShiftModifier);
        compare(selectedId(t), "3,4,5");
        keyClick(Qt.Key_Up, Qt.ShiftModifier);
        compare(selectedId(t), "3,4", "back again");
        keyClick(Qt.Key_Home, Qt.ShiftModifier);
        compare(selectedId(t), "1,2,3");
        keyClick(Qt.Key_Down);
        compare(selectedId(t), "2", "without Shift one row");
        keyClick(Qt.Key_A, Qt.ControlModifier);
        compare(t.tracks.selectedCount, 30);
        compare(t.tracks.currentSourceId, "2", "the keyboard stays on its row");
        // Several: Enter opens none of them.
        keyClick(Qt.Key_Return);
        compare(t.page.trackPanelOpen, false);
        keyClick(Qt.Key_Escape);
        compare(selectedId(t), "");
        // In the search field it is the text's.
        t.page.openSearch();
        const field = findChild(t.page, "searchField");
        tryCompare(field, "activeFocus", true);
        field.text = "Held";
        keyClick(Qt.Key_A, Qt.ControlModifier);
        compare(field.selectedText, "Held");
        compare(t.tracks.selectedCount, 0);
    }

    // They stay on the last single track, with what is typed there.
    function test_theDetailsStayWhileSeveralAreSelected_data() {
        return [{tag: "the system's font", pointSize: 0}, {tag: "a larger font", pointSize: 12},
                {tag: "a font larger still", pointSize: 14}];
    }
    function test_theDetailsStayWhileSeveralAreSelected(data) {
        SystemFontMetrics.generalPointSizeOverride = data.pointSize;
        const t = makePage(8);
        t.page.openDetails(trackRow(t, 0));
        clickRow(t, 2);
        compare(t.panel.trackSourceId, "3");
        clickRow(t, 4, Qt.LeftButton, Qt.ControlModifier);
        clickRow(t, 6, Qt.LeftButton, Qt.ShiftModifier);
        compare(t.tracks.selectedCount, 3);
        compare(t.panel.trackSourceId, "3");
        clickRow(t, 5);
        compare(t.panel.trackSourceId, "6");
    }

    function test_theLineSaysHowManyAndClearsThem() {
        const t = makePage(12);
        const line = findChild(t.page, "selectionLine");
        const text = findChild(line, "selectionLineText");
        clickRow(t, 1);
        compare(line.visible, false, "nothing to say of one");
        clickRow(t, 4, Qt.LeftButton, Qt.ShiftModifier);
        compare(line.visible, true);
        compare(text.text, "4 of 12 tracks selected");
        // What a search hides is out, and the line follows.
        t.controller.search("Held Track 1002");
        compare(t.tracks.selectedCount, 1);
        compare(line.visible, false);
        t.controller.search("");
        compare(selectedId(t), "3");
        keyClick(Qt.Key_A, Qt.ControlModifier);
        compare(text.text, "12 of 12 tracks selected");
        settle(t);
        // On the line itself no row is clicked, nor the empty list.
        mouseClick(text);
        compare(t.tracks.selectedCount, 12);
        const clear = findChild(line, "clearSelectionButton");
        compare(clear.text, "Clear Selection");
        mouseClick(clear);
        compare(t.tracks.selectedCount, 0);
        compare(line.visible, false);
        keyClick(Qt.Key_Down);
        compare(t.tracks.selectedCount, 1, "the keys are the list's again");
    }

    // The line lies over the last rows; the list can be scrolled until they
    // are clear of it, one that fits without scrolling too. No row moves
    // when the line comes or goes, scrolled or not.
    function test_theLastRowScrollsClearOfTheLine_data() {
        return [{tag: "8 rows, 12 pt", rows: 8, pointSize: 12}, {tag: "8 rows, 14 pt", rows: 8, pointSize: 14},
                {tag: "30 rows, 12 pt", rows: 30, pointSize: 12}];
    }
    function test_theLastRowScrollsClearOfTheLine(data) {
        SystemFontMetrics.generalPointSizeOverride = data.pointSize;
        const t = makePage(data.rows);
        const line = findChild(t.page, "selectionLine");
        const fits = data.rows === 8;
        const last = data.rows - 1;
        const yOf = index => trackRow(t, index).mapToItem(t.list, 0, 0).y;
        function turnTo(end, delta) {
            for (let i = 0; i < 60 && Math.abs(t.list.contentY - end()) > 0.5; ++i) {
                mouseWheel(t.list, 300, 100, 0, delta);
                tryCompare(t.list, "moving", false);
            }
            fuzzyCompare(t.list.contentY, end(), 0.5);
        }
        const bottom = () => t.list.originY + t.list.contentHeight + t.list.bottomMargin - t.list.height;
        t.page.openDetails(trackRow(t, 0));
        clickRow(t, 1);
        compare(t.list.interactive, !fits);
        const y = yOf(2);
        clickRow(t, 2, Qt.LeftButton, Qt.ControlModifier);
        settle(t);
        compare(line.visible, true);
        compare(yOf(2), y, "the row clicked stays as the line comes");
        compare(t.list.interactive, true);

        turnTo(bottom, -120);
        settle(t);
        const row = trackRow(t, last);
        verify(yOf(last) + row.height <= line.y, "clear of the line: " + (yOf(last) + row.height) + " of " + line.y);
        const lastY = yOf(last);
        mouseClick(row, 200, row.height / 2);
        compare(selectedId(t), String(data.rows));
        compare(line.visible, false);
        settle(t);
        compare(yOf(last), lastY, "and stays as the line goes");
        clickRow(t, last - 1, Qt.LeftButton, Qt.ControlModifier);
        settle(t);
        compare(yOf(last), lastY, "and as it comes again");
        clickRow(t, last);
        settle(t);
        compare(yOf(last), lastY);

        // Scrolled back, the list is as it was before.
        turnTo(() => t.list.originY, 120);
        compare(t.list.bottomMargin, 80);
        compare(t.list.interactive, !fits);
    }

    // Right after a turn of the wheel, before the list has moved: it comes
    // to rest, and the next click counts (#601).
    function test_theLineComesAndGoesAsTheWheelTurns() {
        SystemFontMetrics.generalPointSizeOverride = 12;
        for (const rows of [8, 30]) {
            const t = makePage(rows);
            t.page.openDetails(trackRow(t, 0));
            clickRow(t, 1);
            for (const delta of [-120, 120]) {
                mouseWheel(t.list, 300, 100, 0, delta);
                t.tracks.selectAll();
                tryCompare(t.list, "moving", false);
                mouseWheel(t.list, 300, 100, 0, delta);
                t.tracks.selectOnly("2");
                tryCompare(t.list, "moving", false);
                clickRow(t, 3);
                compare(selectedId(t), "4");
            }
            t.page.destroy();
            wait(0);
        }
    }

    // What the actions get: the list's order, and no cues.
    function test_theSelectedTracksAsTheActionsGetThem() {
        const t = makePage(12);
        clickRow(t, 6);
        clickRow(t, 2, Qt.LeftButton, Qt.ControlModifier);
        const got = t.tracks.selectedTracks();
        compare(got.map(track => track.sourceId).join(","), "3,7");
        const row = t.tracks.trackAt(2);
        compare(got[0].filePath, row.filePath);
        compare(got[0].title, row.title);
        compare(got[0].playlistNames, row.playlistNames);
        compare(got[0].cues, undefined);
    }

    // Filled for selected, framed for playing: both on one row.
    function test_theSelectedRowAndThePlayingOneLookDifferent() {
        const t = makePage(6);
        const playing = t.tracks.trackAt(1);
        realPlayback.load(t.page.format, t.page.currentPath(), playing.sourceId, playing.filePath, playing.title,
                          playing.artist, "", []);
        clickRow(t, 3);
        verify(Qt.colorEqual(trackRow(t, 1).border.color, Theme.accent), "the playing row is framed");
        verify(!Qt.colorEqual(trackRow(t, 1).color, Theme.rowSelected), "and not filled");
        compare(trackRow(t, 3).border.width, 0, "the selected row is not framed");
        verify(Qt.colorEqual(trackRow(t, 3).color, Theme.rowSelected));
        clickRow(t, 1);
        verify(Qt.colorEqual(trackRow(t, 1).border.color, Theme.accent), "both");
        verify(Qt.colorEqual(trackRow(t, 1).color, Theme.rowSelected), "both");
        settle(t);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(t.page).save(screenshotDir + "/browse-selected-row.png");
        }
    }

    function test_openDetailsFollowTheClick() {
        const t = makePage(6);
        t.page.openDetails(trackRow(t, 0));
        compare(t.panel.trackSourceId, "1");
        clickRow(t, 2);
        compare(selectedId(t), "3");
        compare(t.page.trackPanelOpen, true);
        compare(t.panel.trackSourceId, "3", "the details follow");
        // A cue being placed there would be gone.
        t.panel.pendingPositionMs = 5000;
        clickRow(t, 4);
        compare(selectedId(t), "5");
        compare(t.panel.trackSourceId, "3", "not while a cue is being placed");
        compare(t.panel.pendingPositionMs, 5000);
        // The shown track clicked is not shown again.
        clickRow(t, 2);
        compare(t.panel.pendingPositionMs, 5000);
        t.panel.pendingPositionMs = -1;
    }

    function test_aDoubleClickOpensTheDetails() {
        const t = makePage(6);
        settle(t);
        const row = trackRow(t, 2);
        mouseDoubleClickSequence(row, 200, row.height / 2);
        compare(selectedId(t), "3", "its first click has selected");
        compare(t.page.trackPanelOpen, true);
        compare(t.panel.trackSourceId, "3");
    }

    // The buttons, the stars and a cover that plays are no part of the row;
    // a menu is of the row it is asked on.
    function test_whatSelectsAndWhatDoesNot() {
        const t = makePage(6);
        clickRow(t, 0);
        settle(t);
        mouseClick(findChild(trackRow(t, 2), "trackRowMenuButton"));
        tryCompare(t.menu, "opened", true);
        compare(t.menu.row.sourceId, "3");
        compare(selectedId(t), "1", "the menu button is that row's alone");
        t.menu.close();
        tryCompare(t.menu, "visible", false);

        mouseClick(findChild(trackRow(t, 3), "trackRowDetailsButton"));
        compare(t.panel.trackSourceId, "4");
        compare(selectedId(t), "1", "nor does the arrow select");
        settle(t);
        mouseClick(findChild(trackRow(t, 4), "rowCell_artwork"));
        compare(realPlayback.currentSourceId, "5");
        compare(t.panel.trackSourceId, "5", "playing turns the details to the track");
        compare(selectedId(t), "1", "and selects nothing");
        realPlayback.stop();
        t.page.trackPanelOpen = false;

        clickRow(t, 2, Qt.RightButton);
        tryCompare(t.menu, "opened", true);
        compare(selectedId(t), "3", "a right click selects the row it is on");
        compare(t.page.trackPanelOpen, false, "and opens nothing");
        t.menu.close();
        tryCompare(t.menu, "visible", false);

        const row = trackRow(t, 1);
        mousePress(row, 200, row.height / 2);
        tryCompare(t.menu, "opened", true, 3000);
        mouseRelease(row, 200, row.height / 2);
        compare(selectedId(t), "2", "a press and hold too");
        t.menu.close();
        tryCompare(t.menu, "visible", false);
    }

    // The rows at another size, as the zoom slider sets it.
    function zoomTo(t, stop) {
        t.page.setRowSizeStop(stop);
        tryCompare(t.page, "rowHeight", t.page.rowHeights[stop], 5000);
        tryCompare(t.page, "zoomAnchorIndex", -1, 5000);
        settle(t);
    }

    // At Extra large (an experimental size) a row holds the most, and any of
    // its text selects it. Its stars rate and do not select: that is in
    // tst_TrackEditing.qml, on a stick with tracks to rate.
    function test_aClickAnywhereOnALargeRowsTextSelects() {
        realAppSettings.experimentalFeaturesEnabled = true;
        const t = makePage(6);
        zoomTo(t, 4);
        const missed = [];
        for (const name of ["rowTitle", "rowSubtitle", "rowMetaText", "rowCueLane", "rowCell_bpm", "rowCell_duration",
                            "cueCountLabel"]) {
            t.tracks.clearSelection();
            const place = findChild(trackRow(t, 2), name);
            verify(place !== null && place.visible && place.width > 0 && place.height > 0, name + " is shown");
            mouseClick(place);
            if (selectedId(t) !== "3") {
                missed.push(name + " (selected: \"" + selectedId(t) + "\")");
            }
        }
        compare(missed.join(", "), "");
        compare(t.page.trackPanelOpen, false);
    }

    // Another row size, or another system font, is the same list.
    function test_theRowSizeKeepsIt() {
        realAppSettings.experimentalFeaturesEnabled = true;
        const t = makePage(12);
        clickRow(t, 1);
        const keys = findChild(t.page, "trackSelectionKeys");
        const check = what => {
            compare(selectedId(t), "2", what);
            compare(t.list.currentIndex, 1, what);
            compare(keys.currentInView(), true, what + ": in sight");
            verify(Qt.colorEqual(trackRow(t, 1).color, Theme.rowSelected), what + ": filled");
        };
        for (const stop of [0, 1, 2, 3, 4, 0]) {
            zoomTo(t, stop);
            check("size " + stop);
        }
        SystemFontMetrics.generalPointSizeOverride = 13;
        settle(t);
        check("a larger font");
    }

    function test_aClickBelowTheRowsDeselects() {
        const t = makePage(3);
        clickRow(t, 1);
        compare(selectedId(t), "2");
        const y = t.list.height - 60;
        verify(t.list.indexAt(200, y + t.list.contentY) < 0, "no row there");
        mouseClick(t.list, 200, y, Qt.RightButton);
        compare(selectedId(t), "2", "a right click there does nothing");
        compare(t.menu.visible, false);
        mouseClick(t.list, 200, y);
        compare(selectedId(t), "");
    }

    function test_theKeysMoveTheSelection() {
        const t = makePage(60);
        clickRow(t, 0);
        keyClick(Qt.Key_Down);
        keyClick(Qt.Key_Down);
        compare(selectedId(t), "3");
        compare(t.list.currentIndex, 2);
        keyClick(Qt.Key_Up);
        compare(selectedId(t), "2");
        keyClick(Qt.Key_End);
        compare(selectedId(t), "60");
        let row = trackRow(t, 59);
        verify(row.y >= t.list.contentY && row.y + row.height <= t.list.contentY + t.list.height, "scrolled into view");
        keyClick(Qt.Key_Down);
        compare(selectedId(t), "60", "the end is the end");
        keyClick(Qt.Key_Home);
        compare(selectedId(t), "1");
        row = trackRow(t, 0);
        verify(row.y >= t.list.contentY, "and back up");
        keyClick(Qt.Key_Up);
        compare(selectedId(t), "1");
        keyClick(Qt.Key_PageDown);
        const down = t.list.currentIndex;
        verify(down > 2 && down < 30, "a page down: " + down);
        row = trackRow(t, down);
        verify(row.y + row.height <= t.list.contentY + t.list.height - t.list.bottomMargin + 1,
               "clear of what lies over the list's end");
        keyClick(Qt.Key_PageUp);
        compare(selectedId(t), "1");
        compare(t.page.trackPanelOpen, false);
    }

    // Shown once, a moment after the last key, not for every row passed.
    function test_theDetailsFollowTheKeysWhenTheyRest() {
        const t = makePage(20);
        clickRow(t, 0);
        t.page.openDetails(trackRow(t, 0));
        settle(t);
        // Longer than the keys take on a busy machine.
        compare(findChild(t.page, "trackSelectionKeys").followDelay, 150);
        findChild(t.page, "trackSelectionKeys").followDelay = 1500;
        const shown = createTemporaryObject(spyComponent, testCase, {target: t.panel, signalName: "trackSourceIdChanged"});
        for (let i = 0; i < 4; ++i) {
            keyClick(Qt.Key_Down);
        }
        compare(selectedId(t), "5");
        compare(shown.count, 0, "not while the keys go");
        tryCompare(t.panel, "trackSourceId", "5", 5000);
        compare(shown.count, 1, "the rows passed were not read");
    }

    function test_enterOpensTheDetailsAndEscapeDeselects_data() {
        return [{tag: "return", key: Qt.Key_Return}, {tag: "enter", key: Qt.Key_Enter}];
    }
    function test_enterOpensTheDetailsAndEscapeDeselects(data) {
        const t = makePage(6);
        clickRow(t, 1);
        keyClick(data.key);
        compare(t.page.trackPanelOpen, true);
        compare(t.panel.trackSourceId, "2");
        keyClick(data.key);
        compare(t.page.trackPanelOpen, true, "open already: stays");
        keyClick(Qt.Key_Escape);
        compare(selectedId(t), "");
        compare(t.page.trackPanelOpen, true, "the details stay open");
        keyClick(data.key);
        compare(t.panel.trackSourceId, "2");
        keyClick(Qt.Key_Down);
        compare(selectedId(t), "3", "the keys go on from where they were");
    }

    // While the stick is read the list still holds the rows of the read
    // before: no key moves in them, and no details open or turn by them.
    // The keys handed over directly: the read must not end in between.
    function test_nothingWhileTheStickIsRead() {
        const t = makePage(6);
        const keys = findChild(t.page, "trackSelectionKeys");
        const during = act => {
            t.page.rescan();
            compare(t.controller.busy, true, "the stick is being read");
            compare(t.list.count, 6, "its old rows are still listed");
            act();
            compare(t.controller.busy, true);
        };
        const press = key => {
            const event = {key: key, modifiers: Qt.NoModifier, accepted: true};
            keys.press(event);
            compare(event.accepted, false, "left alone: " + key);
        };
        clickRow(t, 1);
        during(() => {
            for (const key of [Qt.Key_Return, Qt.Key_Down, Qt.Key_End, Qt.Key_Escape]) {
                press(key);
            }
            compare(selectedId(t), "2");
            compare(t.page.trackPanelOpen, false, "Enter opened nothing");
            keys.detailsRequested("2");
            compare(t.page.trackPanelOpen, false, "nor does the request for it");
            t.page.toggleDetails(t.list.itemAtIndex(3));
            compare(t.page.trackPanelOpen, false, "nor a row's arrow or menu");
        });
        tryCompare(t.controller, "busy", false, 30000);

        verify(t.page.openDetails(trackRow(t, 0)));
        during(() => {
            keys.follow();
            compare(t.panel.trackSourceId, "1", "open details stay on their track");
        });
        tryCompare(t.controller, "busy", false, 30000);
        keys.follow();
        compare(t.panel.trackSourceId, "2", "and follow again afterwards");
    }

    // Tab comes to the list once, and to the current row's menu button.
    function test_theListIsOneTabStop() {
        const t = makePage(6);
        clickRow(t, 1);
        const button = findChild(trackRow(t, 1), "trackRowMenuButton");
        for (let i = 0; i < 6; ++i) {
            const other = findChild(trackRow(t, i), "trackRowMenuButton");
            compare(other.focusPolicy, i === 1 ? Qt.TabFocus : Qt.NoFocus, "row " + i);
        }
        // From that button the keys still move the selection, and the
        // keyboard is back on the row.
        button.forceActiveFocus(Qt.TabFocusReason);
        keyClick(Qt.Key_Down);
        compare(selectedId(t), "3");
        compare(button.activeFocus, false);
        compare(trackRow(t, 2).activeFocus, true);
    }

    // The keyboard's way to a row's menu: the Menu key and Shift+F10.
    function test_theMenuKeysOpenTheRowsMenu_data() {
        return [{tag: "Menu", key: Qt.Key_Menu, modifiers: Qt.NoModifier},
                {tag: "Shift+F10", key: Qt.Key_F10, modifiers: Qt.ShiftModifier}];
    }
    function test_theMenuKeysOpenTheRowsMenu(data) {
        const t = makePage(60);
        t.list.forceActiveFocus();
        keyClick(data.key, data.modifiers);
        compare(t.menu.visible, false, "no current row, no menu");
        clickRow(t, 1);
        keyClick(Qt.Key_F10);
        compare(t.menu.visible, false, "F10 by itself is no menu key");
        keyClick(data.key, data.modifiers);
        tryCompare(t.menu, "opened", true);
        compare(t.menu.row.sourceId, "2");
        compare(selectedId(t), "2");
        compare(t.page.trackPanelOpen, false);
        // By the row, not wherever the pointer was left.
        compare(t.menu.parent, trackRow(t, 1));
        const beside = t.page.trackRowInset + t.page.artworkColumnWidth;
        verify(Math.abs(t.menu.x - beside) < 2, "beside its cover: " + t.menu.x + " for " + beside);
        t.menu.close();
        tryCompare(t.menu, "visible", false);

        // Deselected, the row is still where the keyboard is; it is
        // selected again, as by a right click, and scrolled to.
        t.tracks.clearSelection();
        t.list.positionViewAtEnd();
        t.list.forceActiveFocus();
        keyClick(data.key, data.modifiers);
        tryCompare(t.menu, "opened", true);
        compare(t.menu.row.sourceId, "2");
        compare(selectedId(t), "2");
        t.menu.close();
        tryCompare(t.menu, "visible", false);
    }

    // The narrowest list has no room for the menu button: every other way
    // to the menu stays, and so does the arrow.
    function test_theNarrowestRowHasNoMenuButton() {
        const t = makePage(6);
        compare(findChild(trackRow(t, 1), "trackRowMenuButton").visible, true, "there is room for it here");
        t.page.width = 340;
        settle(t);
        tryCompare(t.page, "browseTier", 0);
        settle(t);
        const row = trackRow(t, 1);
        compare(findChild(row, "trackRowMenuButton").visible, false);
        const arrow = findChild(row, "trackRowDetailsButton");
        compare(arrow.visible, true);
        verify(arrow.mapToItem(row, arrow.width, 0).x <= row.width, "in the row");
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(t.page).save(screenshotDir + "/browse-narrowest-row.png");
        }
        const x = findChild(row, "rowCell_artwork").mapToItem(row, 0, 0).x + t.page.artworkColumnWidth + 10;
        verify(x < arrow.mapToItem(row, 0, 0).x, "a place on the row beside its cover");
        const check = what => {
            tryCompare(t.menu, "opened", true, 3000, what);
            compare(t.menu.row.sourceId, "2", what);
            t.menu.close();
            tryCompare(t.menu, "visible", false);
        };
        mouseClick(row, x, row.height / 2, Qt.RightButton);
        check("a right click");
        mousePress(row, x, row.height / 2);
        tryCompare(t.menu, "opened", true, 3000);
        mouseRelease(row, x, row.height / 2);
        check("a press and hold");
        // In a plain window Qt 6.8 gives the keys to nobody once a menu has
        // closed; in the app's the list has them (tst_TracksMenu.qml).
        t.page.focusTrackList();
        keyClick(Qt.Key_Menu);
        check("the Menu key");
        // The mark of hot cues not saved sits on that button in a narrow
        // list: here it is on the arrow.
        const mark = findChild(row, "rowCuesUnsavedNarrow");
        verify(mark !== null, "the mark is in the row");
        compare(mark.parent, arrow);
    }

    function test_aRowSaysWhatItIs() {
        const t = makePage(3);
        clickRow(t, 1);
        compare(t.list.Accessible.role, Accessible.List);
        compare(t.list.Accessible.name, "Tracks");
        const row = trackRow(t, 1);
        compare(row.Accessible.role, Accessible.ListItem);
        compare(row.Accessible.name, "Held Track 1001, Held Artist");
        compare(row.Accessible.selectable, true);
        compare(row.Accessible.selected, true);
        compare(row.Accessible.focused, true);
        compare(trackRow(t, 0).Accessible.selected, false);
        compare(trackRow(t, 0).Accessible.focused, false);
        trackRow(t, 0).Accessible.pressAction();
        compare(selectedId(t), "1", "an assistive press selects");
    }

    // ---- What the selection lives through ----

    function test_aSortKeepsIt() {
        const t = makePage(100);
        clickRow(t, 2);
        t.page.sortByColumn("title");
        t.page.sortByColumn("title");
        compare(t.page.sortAscending, false);
        compare(selectedId(t), "3");
        compare(t.tracks.indexOfSourceId("3"), 97);
        tryCompare(t.list, "currentIndex", 97);
        const row = trackRow(t, 97);
        verify(row.y >= t.list.contentY && row.y + row.height <= t.list.contentY + t.list.height,
               "it was in sight and still is");

        // Out of sight it stays there: the list is not pulled to it.
        t.list.positionViewAtBeginning();
        settle(t);
        const keys = findChild(t.page, "trackSelectionKeys");
        compare(keys.currentInView(), false);
        // Longest first: the same order, a new list.
        t.page.sortByField("duration");
        compare(selectedId(t), "3");
        compare(t.tracks.indexOfSourceId("3"), 97);
        compare(keys.currentInView(), false);
    }

    // Deselected, a row is no reason to move the list.
    function test_aSortDoesNotFollowADeselectedRow() {
        const t = makePage(100);
        clickRow(t, 2);
        keyClick(Qt.Key_Escape);
        compare(selectedId(t), "");
        t.page.sortByColumn("title");
        t.page.sortByColumn("title");
        compare(t.tracks.indexOfSourceId("3"), 97);
        settle(t);
        const first = t.list.indexAt(200, t.list.contentY + 1);
        verify(first >= 0 && first < 50, "the list stays at its beginning: " + first);
    }

    function test_aSearchDeselectsWhatItHides() {
        const t = makePage(12);
        clickRow(t, 2);
        t.controller.search("Held Track 1002");
        compare(t.list.count, 1);
        compare(selectedId(t), "3", "a row that stays listed stays selected");
        t.controller.search("");
        compare(selectedId(t), "3");
        tryCompare(t.list, "currentIndex", 2);
        t.controller.search("Held Track 1005");
        compare(t.tracks.selectedCount, 0, "nothing is selected unseen");
        t.controller.search("");
        compare(t.list.count, 12);
        compare(selectedId(t), "", "and it does not come back");
    }

    function test_theCuesLandingKeepIt() {
        const t = makePage(12, true);
        clickRow(t, 4);
        const row = trackRow(t, 4);
        browseFixture.releaseCues();
        tryCompare(t.controller, "cuesPending", false);
        compare(selectedId(t), "5");
        compare(t.list.itemAtIndex(4), row, "the same row");
    }

    function test_anotherListClearsIt_data() {
        return [
            {tag: "a playlist", go: t => t.page.selectPlaylist(1, "Held Playlist", false)},
            {tag: "a folder", go: t => { t.page.showFolder("Held", ["Held Playlist"]); t.page.loadFolderTracks(); }},
            // The same ids, of other tracks.
            {tag: "the other library", go: t => { t.page.format = "engine"; }},
        ];
    }
    function test_anotherListClearsIt(data) {
        const t = makePage(12);
        clickRow(t, 2);
        compare(selectedId(t), "3");
        data.go(t);
        tryCompare(t.controller, "busy", false, 30000);
        tryCompare(t.list, "count", 12);
        verify(t.tracks.indexOfSourceId("3") >= 0, "the id is in this list too");
        compare(selectedId(t), "");
    }

    // Nor does a range in the next list start where one did in this one,
    // also when nothing was selected any more.
    function test_anotherListForgetsTheRange() {
        const t = makePage(12);
        clickRow(t, 1);
        clickRow(t, 3, Qt.LeftButton, Qt.ShiftModifier);
        t.tracks.clearSelection();
        // The row the keyboard is on goes, the one the range began at stays.
        t.controller.search("Held Track 1001");
        compare(t.list.count, 1);
        t.controller.search("");
        t.page.selectPlaylist(1, "Held Playlist", false);
        tryCompare(t.list, "count", 12);
        t.tracks.selectRangeTo("7", false);
        compare(selectedId(t), "7");
    }

    // A playlist staged to be renamed is the same list under both names.
    function test_aRenameKeepsIt() {
        const t = makePage(12);
        t.page.selectPlaylist(t.controller.playlistNames.indexOf("Held Playlist") + 1, "Held Playlist", false);
        clickRow(t, 2);
        t.controller.setPlaylistAliases({"Held Playlist": "Held Renamed"});
        compare(t.page.shownPlaylist, "Held Renamed");
        compare(selectedId(t), "3");
        t.controller.setPlaylistAliases({});
        compare(t.page.shownPlaylist, "Held Playlist");
        compare(selectedId(t), "3", "taken back too");
    }

    // The page leaves its playlist while the stick is read again and picks
    // it again: no other list. A playlist that is gone is one.
    function test_aRereadKeepsIt() {
        const t = makePage(12);
        t.page.selectPlaylist(t.controller.playlistNames.indexOf("Held Reversed") + 1, "Held Reversed", true);
        clickRow(t, 2);
        const id = t.tracks.sourceIdAt(2);
        t.page.rescan();
        tryCompare(t.controller, "busy", false, 30000);
        compare(t.page.shownPlaylist, "Held Reversed");
        compare(selectedId(t), id);
        tryCompare(t.list, "currentIndex", 2);

        browseFixture.holdCues(12, false, true);
        t.page.rescan();
        tryCompare(t.controller, "busy", false, 30000);
        browseFixture.releaseCues();
        compare(t.page.shownPlaylist, "");
        compare(selectedId(t), "", "its playlist is gone");
        // And the hold with it: another list is told apart again.
        clickRow(t, 1);
        t.page.selectPlaylist(1, "Held Playlist", false);
        compare(selectedId(t), "");
    }

    // An imported track has an id of the import's until the stick is read
    // again: found by its file then. Taken back, it is deselected.
    function test_anImportedTrackKeepsIt() {
        const t = makePage(4);
        const row = {changeId: "c1", filePath: "/nonexistent/HELD/Contents/held-1004.mp3", title: "New One", artist: "",
                     album: "", genre: "", durationSeconds: 200, bpm: 0, key: "", artworkPath: "", bitrate: 0,
                     existing: false, playlists: []};
        const waiting = {playlist: "", isNew: false, atIndex: -1, rows: [row], landed: []};
        t.controller.setStagedImport(waiting);
        tryCompare(t.list, "count", 5);
        clickRow(t, 4);
        compare(selectedId(t), "import:c1", "it can be selected while it waits");
        t.controller.setStagedImport({});
        tryCompare(t.list, "count", 4);
        compare(t.tracks.selectedCount, 0, "taken back");

        t.controller.setStagedImport(waiting);
        tryCompare(t.list, "count", 5);
        clickRow(t, 4);
        // Saved, and not read yet.
        t.controller.setStagedImport({playlist: "", isNew: false, atIndex: -1, rows: [], landed: [row]});
        compare(selectedId(t), "import:c1");
        browseFixture.holdCues(5, true, true);
        t.page.rescan();
        tryCompare(t.controller, "busy", false, 30000);
        browseFixture.releaseCues();
        tryCompare(t.list, "count", 5);
        compare(t.tracks.indexOfSourceId("import:c1"), -1);
        compare(selectedId(t), "5", "the library's row for the file");
    }

    // The view makes its rows as it scrolls, and drops them.
    function test_recycledRowsShowTheRightState() {
        const t = makePage(20000);
        clickRow(t, 5);
        const inSight = () => {
            settle(t);
            const seen = [];
            const from = t.list.indexAt(200, t.list.contentY + 1);
            for (let i = from; i < from + 6; ++i) {
                const item = trackRow(t, i);
                if (item.selected) {
                    seen.push(item.sourceId);
                    verify(Qt.colorEqual(item.color, Theme.rowSelected));
                }
            }
            return seen.join(",");
        };
        compare(inSight(), "6");
        t.list.positionViewAtIndex(15000, ListView.Beginning);
        compare(inSight(), "", "none far down");
        clickRow(t, 15002);
        compare(inSight(), "15003");
        t.list.positionViewAtBeginning();
        compare(inSight(), "", "the first one is not selected any more");
        t.list.positionViewAtIndex(15000, ListView.Beginning);
        compare(inSight(), "15003");
    }
}
