// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "Breadcrumb.js" as Breadcrumb

// Sync Cue Points, filled with a fixed analysis (SyncPageFixture in
// qml_test_main.cpp) so its layout can be measured, and looked at, without
// a stick.
//
// What the redesign was for, held in numbers: every title in one column
// across both sections; an expanded panel lined up with that title rather
// than hanging off a label column; a decision's two waveforms the same
// size side by side, and stacked on a narrow window; Select All/None and
// Select All confined to what the search shows, the way Clean Up is;
// and a list that can always scroll its last row clear of Save.
TestCase {
    id: testCase
    name: "SyncPage"
    width: 1100
    height: 720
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

    // Bound as Main.qml binds the app's one player: nothing is read
    // from a library while it is being written (see tst_CleanupPage).
    PlaybackController {
        id: realPlayback
        writePlaces: EditSessionRegistry.writePlaces
    }
    AppSettingsController { id: realAppSettings }
    Component { id: addCueComponent; AddCueController {} }

    Component {
        id: pageComponent
        SyncPage {
            stickLabel: "TESTSTICK"
            rekordboxPath: ""
            enginePath: ""
            playbackController: realPlayback
            appSettingsController: realAppSettings
        }
    }

    SignalSpy {
        id: junkSpy
        signalName: "junkCueCleanupRequested"
    }

    SignalSpy {
        id: cuesAtZeroSpy
        signalName: "cuesAtZeroRequested"
    }

    function init() {
        toastHost.clear();
        toastHost.doneDuration = 6000;
        toastHost.anchors.fill = testCase;
        failOnWarning(/TypeError/);
        failOnWarning(/ReferenceError/);
        failOnWarning(/is not a function/);
        failOnWarning(/Unable to assign/);
        failOnWarning(/Cannot read property/);
    }

    function openPage(pageWidth, pageHeight) {
        var page = createTemporaryObject(pageComponent, testCase, {width: pageWidth, height: pageHeight});
        verify(page !== null, "page did not instantiate");
        var controller = findChild(page, "syncController");
        verify(controller !== null, "the page's controller was not found");
        // The page analyzes on open; with no catalogs that finishes at once
        // and empty. Filled only after, or it would wipe the fixture.
        tryCompare(controller, "busy", false, 5000);
        verify(syncPageFixture.fill(controller), "the fixture did not take");
        waitForRendering(page);
        return page;
    }

    // A page on a stick that exists on disk, so staging can take the edit
    // lock; the plans are still the fixture's.
    function openStagingPage(pageWidth, pageHeight) {
        var stick = syncPageFixture.scratchStick();
        verify(stick.length > 0, "no scratch stick");
        var page = createTemporaryObject(pageComponent, testCase, {
            width: pageWidth, height: pageHeight,
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null, "page did not instantiate");
        var controller = findChild(page, "syncController");
        tryCompare(controller, "busy", false, 5000);
        verify(syncPageFixture.fill(controller), "the fixture did not take");
        waitForRendering(page);
        return page;
    }

    function listOf(page) {
        var list = findChild(page, "plansList");
        verify(list !== null, "the list was not found");
        return list;
    }

    function collect(item, name, found) {
        found = found || [];
        if (item.objectName === name && item.visible) {
            found.push(item);
        }
        for (var i = 0; i < item.children.length; ++i) {
            collect(item.children[i], name, found);
        }
        return found;
    }

    function xIn(page, item) {
        return item.mapToItem(page, 0, 0).x;
    }

    function test_decisionsComeFirstAndEveryTitleLinesUp() {
        var page = openPage(1100, 720);
        var list = listOf(page);
        compare(list.count, 8, "two decisions and six tracks ready to sync");

        var titleX = -1;
        for (var r = 0; r < 4; ++r) {
            var row = list.itemAtIndex(r);
            verify(row !== null, "row " + r + " was not built");
            compare(row.needsDecision, r < 2, "decisions come first");
            var x = xIn(page, findChild(row, "rowTitle"));
            if (titleX < 0) {
                titleX = x;
            } else {
                compare(x, titleX, "row " + r + "'s title is out of line with the first row's");
            }
        }

        var decisionBox = findChild(list.itemAtIndex(0), "selectCheckBox");
        compare(decisionBox.enabled, false, "a decision cannot be ticked");
        compare(decisionBox.opacity, 0, "and shows no tick box, only its space");
        compare(findChild(list.itemAtIndex(2), "selectCheckBox").enabled, true);
    }

    function test_rightHandColumnsLineUp() {
        var page = openPage(1100, 720);
        var list = listOf(page);
        var names = ["directionColumn", "cueSummaryColumn", "statusColumn"];
        for (var n = 0; n < names.length; ++n) {
            var first = xIn(page, findChild(list.itemAtIndex(0), names[n]));
            for (var r = 1; r < 4; ++r) {
                compare(xIn(page, findChild(list.itemAtIndex(r), names[n])), first,
                        names[n] + " moves on row " + r);
            }
        }
    }

    function test_expandedSidesLineUpWithTheTitle_data() {
        return [
            {tag: "wide decision", pageWidth: 1100, row: 0, sideBySide: true},
            {tag: "wide ready track", pageWidth: 1100, row: 2, sideBySide: true},
            {tag: "narrow decision", pageWidth: 700, row: 0, sideBySide: false},
            {tag: "narrow ready track", pageWidth: 700, row: 2, sideBySide: false},
        ];
    }

    function test_expandedSidesLineUpWithTheTitle(data) {
        var page = openPage(data.pageWidth, 720);
        var list = listOf(page);
        var row = list.itemAtIndex(data.row);
        row.expanded = true;
        waitForRendering(page);

        var extra = findChild(row, "expandedExtra");
        verify(extra.visible, "the expanded content is not showing");
        compare(xIn(page, extra), xIn(page, findChild(row, "rowTitle")),
                "the panel must start where the title does");

        var cards = collect(row, "sideCard");
        compare(cards.length, 2, "both copies of the track are shown");
        compare(cards[0].width, cards[1].width, "the two sides are not the same width");
        var waves = collect(row, "sideWaveform");
        compare(waves.length, 2);
        compare(waves[0].width, waves[1].width, "the two waveforms are not the same width");
        compare(waves[0].height, waves[1].height, "the two waveforms are not the same height");
        if (data.sideBySide) {
            compare(cards[0].mapToItem(page, 0, 0).y, cards[1].mapToItem(page, 0, 0).y, "side by side");
            verify(xIn(page, cards[1]) > xIn(page, cards[0]));
        } else {
            compare(xIn(page, cards[0]), xIn(page, cards[1]), "stacked");
            verify(cards[1].mapToItem(page, 0, 0).y > cards[0].mapToItem(page, 0, 0).y);
        }
    }

    // Every decision says why it is one, under the track, in the row's
    // small type: the planner's own reason for the fixture's pair. A ready
    // track has nothing to explain and shows no such line.
    function test_aDecisionSaysWhy() {
        const page = openPage(1100, 720);
        const list = listOf(page);
        const decision = list.itemAtIndex(0);
        const note = findChild(decision, "rowNote");
        verify(note !== null, "the decision row has no reason line");
        verify(note.visible, "the reason line is hidden");
        compare(note.text, "Pad 2: rekordbox 2:00.000, Engine DJ 2:30.000; Pad 4: rekordbox 4:20.000, Engine DJ 5:00.000; "
                + "Pad 5: rekordbox 5:30.000, Engine DJ empty");
        compare(note.font.pointSize, Theme.fontSmall);
        compare(note.maximumLineCount, 2);
        const title = findChild(decision, "rowTitle");
        verify(note.mapToItem(page, 0, 0).y > title.mapToItem(page, 0, 0).y, "the reason sits under the title");
        compare(xIn(page, note), xIn(page, title), "and on the title's line");
        compare(findChild(list.itemAtIndex(1), "rowNote").text, "Pad 2: Engine DJ 2:20.000, rekordbox 2:12.000",
                "named in the pair's own order, as the row lists the two sides");
        compare(findChild(list.itemAtIndex(2), "rowNote").visible, false, "a ready track has no reason line");
    }

    // #516: an opened question starts with its reason, a short one too.
    function test_anOpenedQuestionStartsWithItsReason() {
        const page = openPage(1100, 720);
        const row = listOf(page).itemAtIndex(1);
        row.expanded = true;
        waitForRendering(page);
        compare(findChild(row, "panelSentence").text,
                "Pad 2: Engine DJ 2:20.000, rekordbox 2:12.000.\n\nWhichever side you pick goes onto the other "
                + "copy, replacing its cues. Nothing is written until Save.");
        if (screenshotDir) {
            wait(100);
            grabImage(page).save(screenshotDir + "/516-s2-r4-panel-short.png");
        }
    }

    function test_theKeptCueIsCountedAsKept() {
        var page = openPage(1100, 720);
        var row = listOf(page).itemAtIndex(2);
        compare(row.cueSummary, "+3 hot, keeps 1");
        row.expanded = true;
        waitForRendering(page);
        compare(findChild(row, "panelSentence").text,
                "Adds 3 hot cues from Engine DJ and keeps the 1 cue DeviceLibrary already has. "
                + "Not ticked: Save leaves this track as it is.");
    }

    // #548: the tick is the staging. Nothing starts ticked, a tick is
    // staged at once and only that is.
    function test_aTickIsWhatSaveWrites() {
        const page = openStagingPage(1100, 720);
        const controller = findChild(page, "syncController");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(page.rekordboxPath));
        const figure = findChild(page, "selectedFigure");
        const list = listOf(page);
        compare(controller.selectedCount, 0, "nothing is ticked by opening the page");
        compare(controller.stagedCount, 0);
        compare(figure.value, "0");
        const row = list.itemAtIndex(2);
        const box = findChild(row, "selectCheckBox");
        compare(box.checked, false);
        row.expanded = true;
        waitForRendering(page);
        verify(findChild(row, "panelSentence").text.endsWith("Not ticked: Save leaves this track as it is."),
               findChild(row, "panelSentence").text);
        mouseClick(box);
        tryCompare(controller, "stagedCount", 1, 2000);
        compare(session.pendingCount, 1, "what Save writes");
        compare(box.checked, true);
        compare(figure.value, "1");
        verify(findChild(row, "panelSentence").text.endsWith("Nothing is written until Save."));
        mouseClick(box);
        compare(controller.stagedCount, 0);
        compare(session.pendingCount, 0, "nothing to save, nothing to ask on leaving");
        compare(box.checked, false);
    }

    function test_selectAllStaysInsideTheSearch() {
        const page = openStagingPage(1100, 720);
        const controller = findChild(page, "syncController");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(page.rekordboxPath));
        const note = findChild(page, "selectionNote");
        compare(note.visible, false);
        controller.setIncluded(0, true);

        findChild(page, "searchField").text = "kollektiv";
        compare(controller.visibleConflictCount, 1);
        compare(controller.visiblePlanCount, 1);
        tryCompare(note, "text", "1 ticked track is not in this list. Save writes it too.");

        mouseClick(findChild(page, "selectAllButton"));
        compare(controller.selectedVisibleCount, 1);
        compare(session.pendingCount, 2, "the one the search shows and the one ticked before");
        compare(note.text, "1 ticked track is not in this list. Save writes it too. 1 conflict still needs your answer.");
        const notice = findChild(page, "cuesLeftOutDialog");
        verify(!notice.opened, "these tracks fit on Engine DJ's pads, so nothing to say");
        mouseClick(findChild(page, "selectNoneButton"));
        compare(controller.selectedVisibleCount, 0);
        compare(session.pendingCount, 1, "Select None does not reach tracks the search hides");
        compare(note.text, "1 ticked track is not in this list. Save writes it too.");

        findChild(page, "searchField").text = "";
        compare(note.visible, false);
        mouseClick(findChild(page, "selectAllButton"));
        compare(controller.selectedCount, 6, "every ready track, no conflict");
        compare(controller.conflictCount, 2);
        compare(note.text, "2 conflicts still need your answer.");
        if (screenshotDir) {
            if (notice.opened) {
                mouseClick(findChild(notice, "acceptButton"));
                tryCompare(notice, "opened", false, 2000);
            }
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/548-select-all.png");
        }
        findChild(page, "searchField").text = "nothing is called this";
        tryCompare(note, "text", "6 ticked tracks are not in this list. Save writes them too.");
        findChild(page, "searchField").text = "";
        controller.setAllIncluded(false);
        compare(session.pendingCount, 0);
    }

    // A tick stages at once, so Select All on a whole library must not wait
    // for each of them. The bound is far above what it takes (well under a
    // second), and far below what one signal round a row costs.
    function test_selectAllOnAWholeLibrary() {
        const page = openStagingPage(1100, 720);
        const controller = findChild(page, "syncController");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(page.rekordboxPath));
        verify(syncPageFixture.fillMany(controller, 5000));
        const begun = Date.now();
        mouseClick(findChild(page, "selectAllButton"));
        const ticked = Date.now();
        compare(session.pendingCount, 5000);
        compare(controller.selectedCount, 5000);
        mouseClick(findChild(page, "selectNoneButton"));
        const unticked = Date.now();
        compare(session.pendingCount, 0);
        console.log("5000 tracks: ticked in " + (ticked - begun) + " ms, unticked in " + (unticked - ticked) + " ms");
        verify(ticked - begun < 5000, "Select All took " + (ticked - begun) + " ms");
        verify(unticked - ticked < 5000, "Select None took " + (unticked - ticked) + " ms");
    }

    // An answered question is a ticked row; unticked it says that nothing
    // is saved for it, and it can be ticked again.
    function test_anAnswerIsATick() {
        const page = openStagingPage(1100, 720);
        const controller = findChild(page, "syncController");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(page.rekordboxPath));
        const list = listOf(page);
        controller.resolveConflict(1, true);
        compare(controller.conflictCount, 1);
        compare(session.pendingCount, 1);
        compare(controller.selectedCount, 1);
        const at = controller.planCount - 1;
        controller.setIncluded(at, false);
        compare(session.pendingCount, 0);
        list.positionViewAtIndex(list.count - 1, ListView.Contain);
        tryVerify(() => list.itemAtIndex(list.count - 1) !== null, 2000);
        const row = list.itemAtIndex(list.count - 1);
        compare(row.planIndex, at, "it stays in the list");
        compare(findChild(row, "selectCheckBox").checked, false);
        row.expanded = true;
        waitForRendering(page);
        verify(findChild(row, "panelSentence").text.endsWith("Not ticked: Save leaves this track as it is."));
        controller.setIncluded(at, true);
        compare(session.pendingCount, 1);
        controller.setAllIncluded(false);
    }

    function test_selectingSaysWhichTracksLeaveCuesOffEngine() {
        var page = openStagingPage(1100, 720);
        var controller = findChild(page, "syncController");
        controller.resetCuesLeftOutNotice();
        verify(findChild(listOf(page).itemAtIndex(3), "rowNote").text.length > 0, "the row says it itself");
        mouseClick(findChild(page, "selectAllButton"));
        tryCompare(controller, "stagedCount", 6, 2000);
        var notice = findChild(page, "cuesLeftOutDialog");
        tryCompare(notice, "opened", true, 2000);
        compare(notice.tracks.length, 1, "only the track whose pads were full");
        compare(notice.tracks[0].title, "Bloom");
        compare(notice.tracks[0].count, 1);
        mouseClick(findChild(notice, "acceptButton"));
        tryCompare(notice, "opened", false, 2000);

        // Said once a visit, not at every tick.
        controller.setIncluded(1, false);
        controller.setIncluded(1, true);
        wait(200);
        verify(!notice.opened, "once a visit");
        controller.resetCuesLeftOutNotice();
        controller.setIncluded(1, false);
        controller.setIncluded(1, true);
        tryCompare(notice, "opened", true, 2000);

        // "Not again for these tracks": another visit says nothing of Bloom.
        findChild(notice, "leftOutTheseTracksBox").checked = true;
        mouseClick(findChild(notice, "acceptButton"));
        tryCompare(notice, "opened", false, 2000);
        controller.setAllIncluded(false);
        compare(controller.stagedCount, 0);
        page.destroy();
        const again = openStagingPage(1100, 720);
        const next = findChild(again, "syncController");
        next.setAllIncluded(true);
        compare(next.stagedCount, 6);
        wait(200);
        verify(!findChild(again, "cuesLeftOutDialog").opened, "suppressed for Bloom");
        next.resetCuesLeftOutNotice();
        next.setAllIncluded(false);
    }

    // One rekordbox memory cue becomes pad 1 and the cue point on Engine.
    // To the DJ that is one memory cue, and the row says so.
    function test_aMemoryCueOnAPadIsStillOneMemoryCue() {
        var page = openPage(1100, 720);
        var list = listOf(page);
        // The last row: a ListView only creates the delegates in view, and
        // on the CI runner's fonts the list is taller than the window, so
        // scroll there first rather than count on it being on screen.
        list.positionViewAtIndex(list.count - 1, ListView.Contain);
        tryVerify(() => list.itemAtIndex(list.count - 1) !== null, 2000, "the last row is on screen");
        var row = list.itemAtIndex(list.count - 1);
        row.expanded = true;
        waitForRendering(page);
        compare(findChild(row, "panelSentence").text,
                "Adds 1 memory cue from DeviceLibrary. Not ticked: Save leaves this track as it is.");
    }

    // The player's import prompt is offered here, where a sync makes it
    // bite, and the mark is staged into the same session Save writes.
    function test_theImportPromptCanBeSettledFromTheSyncPage() {
        var page = openStagingPage(1100, 720);
        var controller = findChild(page, "syncController");
        var row = findChild(page, "importPromptRow");
        verify(!row.visible, "nothing known about the player: no offer");
        controller.setImportStateForTesting(true);
        tryCompare(row, "visible", true, 2000);
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/SyncPage-import-prompt.png");
        }
        var button = findChild(page, "markImportedButton");
        compare(button.text, "Mark As Already Imported");
        mouseClick(button);
        tryCompare(controller, "importMarkStaged", true, 2000);
        compare(button.text, "Unstage");
        mouseClick(button);
        tryCompare(controller, "importMarkStaged", false, 2000);
        controller.setImportStateForTesting(false);
        tryCompare(row, "visible", false, 2000);
    }

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    function saveSession(session) {
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 300000, "the save finishes");
        session.saveFinished.disconnect(done);
        return summary;
    }

    // A save that landed whole is said over the list with the countdown
    // toast, in the page's own words, and the catalogs are read again: the
    // written row is gone, what is left to sync stays, and no summary
    // dialog opens. On a copy of the fixture stick, through a real save.
    function test_aSaveIsSaidOverTheListAndTheListIsReadAgain() {
        const stick = stickFixture.stickCopyWithSampleRates(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 720, rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null, "page did not instantiate");
        const controller = findChild(page, "syncController");
        tryCompare(controller, "busy", true, 5000);
        tryCompare(controller, "busy", false, 300000);
        const list = listOf(page);
        verify(list.count > 2, "precondition: the fixture has tracks to sync, found " + list.count);
        const before = list.count;

        const row = readyRow(list);
        const title = row.title;
        controller.setIncluded(row.planIndex, true);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
        tryCompare(session, "pendingCount", 1, 5000);

        const summary = saveSession(session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, 1, JSON.stringify(summary));
        // Counted as each change lands, so complete by the time the save is.
        const expectedCues = controller.syncedCueCount;
        verify(expectedCues > 0, "the save counts the cues that came across");

        const toast = toastHost;
        tryCompare(toast, "showing", true, 5000);
        compare(toast.title,
                expectedCues + (expectedCues === 1 ? " cue" : " cues") + " synced");
        const dialog = findChild(page, "summaryDialog");
        verify(dialog === null || !dialog.visible, "no summary dialog over a save that landed whole");

        // Read again from the stick: one row fewer, and not the written one.
        tryCompare(controller, "busy", false, 300000);
        tryCompare(list, "count", before - 1, 5000);
        for (let r = 0; r < list.count; ++r) {
            const left = list.itemAtIndex(r);
            if (left !== null) {
                verify(left.title !== title, "the written track is still listed: " + title);
            }
        }
        verify(!findChild(page, "nothingToSyncLabel").visible, "rows are left, so no empty state");
    }

    function findWhere(item, predicate) {
        if (predicate(item)) {
            return item;
        }
        const kids = item.children ? item.children : [];
        for (let i = 0; i < kids.length; ++i) {
            const found = findWhere(kids[i], predicate);
            if (found) {
                return found;
            }
        }
        return null;
    }

    function rectIn(page, item) {
        const p = item.mapToItem(page, 0, 0);
        const q = item.mapToItem(page, item.width, item.height);
        return {x: p.x, y: p.y, right: q.x, bottom: q.y};
    }

    function intersects(a, b) {
        return a.x < b.right && b.x < a.right && a.y < b.bottom && b.y < a.bottom;
    }

    function describe(r) {
        return "(" + Math.round(r.x) + "," + Math.round(r.y) + ")-(" + Math.round(r.right) + "," + Math.round(r.bottom) + ")";
    }

    // #122: the save's toast goes up in the same call that starts reading
    // the stick again, and both were centred on the page: the toast sat on
    // the very bar of the refresh it started, and for six seconds nobody
    // could read it. They never share a place now, with the page's own
    // words or a long text on a narrow window. A real save on a copy of the
    // fixture stick; the refresh is held showing while the two are measured,
    // since a small stick reads again faster than a test can look.
    function test_theSavedToastStaysClearOfTheRefreshBar_data() {
        return [
            {tag: "wide", pageWidth: 1100, text: ""},
            {tag: "narrow, long text", pageWidth: 480,
             text: "12 cues synced, and the import prompt marked as already answered on this stick"},
        ];
    }

    function test_theSavedToastStaysClearOfTheRefreshBar(row) {
        const stick = stickFixture.stickCopyWithSampleRates(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 720, rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null, "page did not instantiate");
        const controller = findChild(page, "syncController");
        tryCompare(controller, "busy", true, 5000);
        tryCompare(controller, "busy", false, 300000);
        const list = listOf(page);
        let ready = null;
        for (let r = 0; r < list.count && ready === null; ++r) {
            const candidate = list.itemAtIndex(r);
            if (candidate !== null && !candidate.needsDecision) {
                ready = candidate;
            }
        }
        verify(ready !== null, "precondition: a track ready to sync");
        controller.setIncluded(ready.planIndex, true);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
        tryCompare(session, "pendingCount", 1, 5000);
        // Up for as long as the test needs, however slow the machine: the
        // refresh below may take longer than the card's six seconds. The
        // page stands for the window the card is in (#546).
        toastHost.anchors.fill = page;
        const toast = toastHost;
        toast.doneDuration = 600000;
        compare(saveSession(session).error, "");

        tryCompare(toast, "showing", true, 5000);
        // The real refresh first, done, so it changes nothing under the
        // measurement (its end takes Cancel away and the column shrinks).
        tryCompare(controller, "busy", false, 300000);
        verify(toast.showing, "precondition: the toast outlasts the refresh");
        const overlay = findWhere(page, (item) => item.etaText !== undefined && item.cancelRequested !== undefined);
        verify(overlay !== null, "the page's progress overlay was not found");
        // Then held as the refresh looks a moment in: three of ten read,
        // and cancellable, which a read of the stick is.
        overlay.current = 3;
        overlay.total = 10;
        overlay.cancellable = true;
        overlay.busy = true;
        page.width = row.pageWidth;
        if (row.text.length > 0) {
            toast.say(row.text);
        }
        tryCompare(toast.cardItem, "opacity", 1, 2000);
        waitForPolish(page);

        const panel = toast.cardItem;
        const bar = findChild(overlay, "progressTrack");
        const report = findChild(overlay, "progressReport");
        verify(bar !== null && bar.visible && report !== null, "the refresh's bar shows");
        // The toast may glide clear; give it the time to.
        tryVerify(() => !intersects(rectIn(page, panel), rectIn(page, bar))
                        && !intersects(rectIn(page, panel), rectIn(page, report)),
                  2000, "the toast " + describe(rectIn(page, panel)) + " covers the refresh bar "
                        + describe(rectIn(page, bar)) + " or its report " + describe(rectIn(page, report)));
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/SyncPage-toast-over-refresh-" + row.pageWidth + ".png");
        }
        // Clear of it by staying on the page, not by leaving it, and still
        // both up: nothing went away to make room.
        const t = rectIn(page, panel);
        verify(t.x >= -0.5 && t.y >= -0.5 && t.right <= page.width + 0.5 && t.bottom <= page.height + 0.5,
               "the toast " + describe(t) + " stays on the " + page.width + "x" + page.height + " page");
        verify(toast.showing && toast.cardItem.opacity === 1 && overlay.visible && bar.visible, "both still showing");
    }

    // The scan's count is its passes weighed by what they cost, nothing a
    // person counts: the overlay says how far along it is instead.
    function test_theScanSaysHowFarAlongNotTheCount() {
        const page = openPage(1100, 720);
        const overlay = findWhere(page, (item) => item.etaText !== undefined && item.cancelRequested !== undefined);
        verify(overlay !== null, "the page's progress overlay was not found");
        overlay.current = 85412;
        overlay.total = 171922;
        overlay.busy = true;
        compare(findChild(overlay, "unitsLabel").text, "49%");
        overlay.busy = false;
    }

    // Undo Last Save finishes through the same signal as a save, and
    // synced no cues: the toast says what the undo did, not this page's
    // "Marked as already imported", and no summary dialog opens.
    function test_anUndoIsSaidInItsOwnWords() {
        const stick = stickFixture.stickCopyWithSampleRates(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 720, rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null, "page did not instantiate");
        const controller = findChild(page, "syncController");
        tryCompare(controller, "busy", true, 5000);
        tryCompare(controller, "busy", false, 300000);
        const list = listOf(page);
        const row = readyRow(list);
        controller.setIncluded(row.planIndex, true);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
        tryCompare(session, "pendingCount", 1, 5000);
        compare(saveSession(session).error, "");
        // The page reads the catalogs again after a save, but one turn of
        // the event loop later (SyncPage.onSaveFinished), so "not busy"
        // right after the save can be the moment before that read starts.
        // The undo then ran beside it, and on Windows could not replace the
        // Engine database the read had open: "could not write ... m.db".
        // The save's toast goes up in the same call that starts the read.
        const toast = toastHost;
        tryCompare(toast, "showing", true, 5000);
        tryCompare(controller, "busy", false, 300000);
        verify(session.canUndo, "precondition: the save can be undone");

        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.undoLastSave();
        tryVerify(() => summary !== null, 300000, "the undo finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.undo, true, JSON.stringify(summary));
        // The toast below needs the summary whole (SyncPage.afterSave), and
        // its tryCompare can only print the two texts. Each condition on its
        // own, with the summary, so a failure names the one that broke
        // (#93: "5 cues synced" stayed up once and nothing said why).
        const said = JSON.stringify(summary);
        verify(summary.written > 0, "the undo wrote nothing: " + said);
        verify(!(summary.warning && summary.warning.length > 0), "the undo ended with a warning: " + said);
        verify(!(summary.skipped > 0), "the undo skipped steps: " + said);
        compare(summary.written, summary.total, "the undo wrote fewer steps than it had: " + said);
        verify(summary.cancelled !== true, "the undo was cancelled: " + said);

        // The save's own toast can still be up when the undo finishes, so
        // "showing" alone proves nothing: wait for the undo's words.
        tryCompare(toast, "title", "Changes undone.", 5000);
        verify(toast.showing, "the undo's toast is up");
        const dialog = findChild(page, "summaryDialog");
        verify(dialog === null || !dialog.visible, "no summary dialog over an undo that landed whole");
        tryCompare(controller, "busy", false, 300000);
    }

    readonly property string cueOffsetsRoot: {
        const url = Qt.resolvedUrl("../fixtures/cue-offsets/stick").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    // A track whose cues are staged to move a few milliseconds is greyed: a
    // click ticks nothing and says why.
    function test_aTrackWhoseCuesAreMovedCannotBeTicked() {
        const stick = stickFixture.wholeStickCopy(testCase.cueOffsetsRoot);
        verify(stick.length > 0, "the fixture must copy");
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 720, rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = findChild(page, "syncController");
        tryCompare(controller, "busy", true, 5000);
        tryCompare(controller, "busy", false, 300000);
        const list = listOf(page);
        verify(!readyRow(list).selectionHeld);
        // Greyed while the list is read, too.
        page.analyzeInScope();
        compare(controller.busy, true);
        verify(readyRow(list).selectionHeld);
        tryCompare(controller, "busy", false, 300000);
        verify(!readyRow(list).selectionHeld);
        verify(controller.stageKnownCueOffsets() > 0);
        let at = -1;
        for (let r = 0; r < list.count && at < 0; ++r) {
            list.positionViewAtIndex(r, ListView.Center);
            list.forceLayout();
            const row = list.itemAtIndex(r);
            if (row !== null && !row.needsDecision && controller.cuesBeingMoved(row.planIndex)) {
                at = r;
            }
        }
        verify(at >= 0, "precondition: a track to sync whose cues are being moved");
        verify(waitForPolish(testCase.Window.window));
        const row = list.itemAtIndex(at);
        verify(row.selectionHeld);
        const box = findChild(row, "selectCheckBox");
        verify(box.opacity < 1);
        mouseClick(box);
        compare(box.checked, false);
        compare(controller.selectedCount, 0);
        verify(controller.errorMessage.indexOf("has cues staged to move") > 0, controller.errorMessage);
        EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER")).discard();
    }

    // The first row ready to sync, once the list has made its delegate: a
    // ListView makes its rows at the next polish after the model is reset,
    // so the lookup is tried until it finds one (#371 review).
    function readyRow(list) {
        let row = null;
        tryVerify(() => {
            for (let r = 0; r < list.count; ++r) {
                const candidate = list.itemAtIndex(r);
                if (candidate !== null && !candidate.needsDecision) {
                    row = candidate;
                    return true;
                }
            }
            return false;
        }, 10000, "precondition: a track ready to sync");
        return row;
    }

    // A page on a copy of the fixture stick with one row staged, as a DJ
    // leaves it after the last answer (#371).
    function stagedOnAStick() {
        const stick = stickFixture.stickCopyWithSampleRates(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 720, rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = findChild(page, "syncController");
        tryCompare(controller, "busy", true, 5000);
        tryCompare(controller, "busy", false, 300000);
        const list = listOf(page);
        const row = readyRow(list);
        controller.setIncluded(row.planIndex, true);
        const id = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        const session = EditSessionRegistry.sessionFor(id);
        tryCompare(session, "pendingCount", 1, 5000);
        return {stick: stick, page: page, controller: controller, session: session, id: id};
    }
    function lineFor(id) {
        return EditSessionRegistry.backgroundResults.find(r => r.libraryId === id) || null;
    }

    // The Save press after the last answer runs on the bar (#371): no modal
    // dialog over the page, and how it ended is the bar's line, not the
    // page's toast.
    function test_saveRunsOnBar() {
        const s = stagedOnAStick();
        compare(findChild(s.page, "saveOverlay").backgroundTag, "sync", "the batch is all this page's");
        let summary = null;
        const done = (result) => { summary = result; };
        s.session.saveFinished.connect(done);
        const button = findChild(s.page, "saveButton");
        tryVerify(() => button.visible && button.enabled, 5000, "Save is offered");
        mouseClick(button);
        verify(s.session.writingPassively || summary !== null, "the save runs in the background");
        compare(findChild(s.page, "writeProgressDialog").opened === true, false, "no modal dialog over the page");
        tryVerify(() => summary !== null, 300000, "the save finishes");
        s.session.saveFinished.disconnect(done);
        compare(summary.passive, true, JSON.stringify(summary));
        compare(summary.backgroundTag, "sync");
        const line = lineFor(s.id);
        verify(line !== null, "its line is on the bar");
        compare(line.kind, "whole", line.text);
        verify(/^1 \S+ \S+ on USB Stick TESTSTICK\.$/.test(line.text), line.text);
        wait(300);
        compare(toastHost.showing, false, "the page does not say it again");
        EditSessionRegistry.dismissBackgroundResult(line.id);
        tryCompare(s.controller, "busy", false, 300000);
    }

    // While a Sync saves in the background the page can be left at once;
    // the save goes on, and an edit of the stick elsewhere is refused with
    // what runs, until it is done.
    function test_leaveDuringSave() {
        const stick = stickFixture.stickCopyWithSampleRates(testCase.fixtureRoot);
        const view = createTemporaryObject(stackComponent, testCase);
        const page = view.push(pageComponent, {width: 1100, height: 720,
                                               rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"},
                               StackView.Immediate);
        tryCompare(findChild(page, "syncController"), "busy", false, 300000);
        try {
            verify(stickFixture.holdBackgroundSave(stick, "sync"), "a Sync saves in the background");
            const back = findChild(page, "backButton");
            tryCompare(back, "enabled", true, 5000, "Back is free while the save runs");
            mouseClick(back);
            tryCompare(view, "depth", 1, 5000, "the page goes");
            const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
            verify(session.writing, "the save goes on without it");
        } finally {
            stickFixture.releaseAllBackgroundSaves();
        }
    }
    // A real Sync save outlives its page (#371 review): Save, Back at once,
    // and the save still ends, said on the bar.
    function test_leaveDuringARealSave() {
        const stick = stickFixture.stickCopyWithSampleRates(testCase.fixtureRoot);
        const view = createTemporaryObject(stackComponent, testCase);
        const page = view.push(pageComponent, {width: 1100, height: 720,
                                               rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"},
                               StackView.Immediate);
        const controller = findChild(page, "syncController");
        tryCompare(controller, "busy", false, 300000);
        const list = listOf(page);
        const row = readyRow(list);
        controller.setIncluded(row.planIndex, true);
        const id = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        const session = EditSessionRegistry.sessionFor(id);
        tryCompare(session, "pendingCount", 1, 5000);
        const save = findChild(page, "saveButton");
        tryVerify(() => save.visible && save.enabled, 5000);
        // Held before it writes anything (#229), as long as the test says:
        // the page goes while its save runs.
        verify(stickFixture.holdTheSaveAtItsStart(stick), "a background read the save waits for");
        let depthAtEnd = -1;
        // Disconnected inside its own call: once the save has ended clean,
        // with its page gone, the registry closes the session.
        const atEnd = () => {
            depthAtEnd = view.depth;
            session.saveFinished.disconnect(atEnd);
        };
        session.saveFinished.connect(atEnd);
        try {
            mouseClick(save);
            verify(session.writing, "precondition: the save runs");
            mouseClick(findChild(page, "backButton"));
            compare(view.depth, 1, "the page goes at once, the save still running");
            verify(session.writing, "and the save goes on without it");
            compare(session.backgroundTag, "", "the tag went with the press");
        } finally {
            stickFixture.letTheSaveStart(stick);
        }
        tryVerify(() => lineFor(id) !== null, 300000, "the save ends, said on the bar");
        compare(depthAtEnd, 1, "it ended after the page had gone");
        compare(lineFor(id).kind, "whole", lineFor(id).text);
        EditSessionRegistry.dismissBackgroundResult(lineFor(id).id);
    }
    Component {
        id: stackComponent
        StackView {
            width: 1100
            height: 720
            initialItem: Item {}
        }
    }

    // Staging more on the Sync page while its Sync saves: refused, saying
    // what runs and what to do next.
    function test_stageRefusedWhileSyncing() {
        const stick = stickFixture.stickCopyWithSampleRates(testCase.fixtureRoot);
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 720, rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = findChild(page, "syncController");
        tryCompare(controller, "busy", true, 5000);
        tryCompare(controller, "busy", false, 300000);
        try {
            verify(stickFixture.holdBackgroundSave(stick, "sync"), "a Sync saves in the background");
            const list = listOf(page);
            const row = readyRow(list);
            verify(!controller.busy, "the page may stage");
            const before = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"))
                .pendingCount;
            const box = findChild(row, "selectCheckBox");
            mouseClick(box);
            // Said on the page or in its dialog, in the words of what runs.
            const dialog = findChild(page, "writingRefusedDialog");
            const said = () => dialog.opened ? dialog.headline : controller.errorMessage;
            tryVerify(() => said().indexOf("Seabass is syncing cue points on") >= 0, 5000, "refused with what runs: "
                      + said());
            verify(said().indexOf("press Cancel on the bar at the bottom of the window") > 0, said());
            compare(EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER")).pendingCount,
                    before, "nothing more is staged");
            compare(box.checked, false, "and the box is as it was");
            compare(controller.selectedCount, 0);
            dialog.close();
        } finally {
            stickFixture.releaseAllBackgroundSaves();
        }
    }

    // A cue added in Browse (its track panel's AddCueController) while a
    // Sync of the stick saves in the background: refused, in the words of
    // what runs and where to cancel it (#371 review).
    function test_browseEditRefusedWhileSyncing() {
        const stick = stickFixture.stickCopyWithSampleRates(testCase.fixtureRoot);
        const addCue = createTemporaryObject(addCueComponent, testCase);
        try {
            verify(stickFixture.holdBackgroundSave(stick, "sync"), "a Sync saves in the background");
            const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
            const before = session.pendingCount;
            addCue.addCue("rekordbox", stick + "/PIONEER", "1", 1000, "hot", 2, "", "", false, 0, "A track");
            verify(addCue.errorMessage.indexOf("Seabass is syncing cue points on USB Stick") >= 0, addCue.errorMessage);
            verify(addCue.errorMessage.indexOf("press Cancel on the bar at the bottom of the window") > 0,
                   addCue.errorMessage);
            compare(session.pendingCount, before, "nothing staged");
        } finally {
            stickFixture.releaseAllBackgroundSaves();
        }
    }

    // A batch another page staged keeps the modal save on the Sync page
    // (#371 review): not tagged "sync", not on the bar under Sync's name.
    function test_anotherPagesBatchStaysModal() {
        const stick = stickFixture.stickCopyWithSampleRates(testCase.fixtureRoot);
        const addCue = createTemporaryObject(addCueComponent, testCase);
        addCue.addCue("rekordbox", stick + "/PIONEER", "1", 1000, "hot", 2, "", "", false, 0, "A track");
        compare(addCue.errorMessage, "", "precondition: a cue staged as Browse stages it");
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 720, rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = findChild(page, "syncController");
        tryCompare(controller, "busy", false, 300000);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
        verify(session.pendingCount > 0 && session.editorOwner !== "sync", session.editorOwner);
        compare(findChild(page, "saveOverlay").backgroundTag, "", "not tagged as Sync's");
        compare(page.ownBatchStaged, false);
        // Save: the modal dialog, no line on the bar.
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        const save = findChild(page, "saveButton");
        tryVerify(() => save.visible && save.enabled, 5000);
        mouseClick(save);
        verify(session.writingPassively !== true, "not passive");
        tryVerify(() => summary !== null, 300000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(summary.passive, false, "the save ran in the modal dialog");
        compare(summary.backgroundTag, "");
        compare(lineFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER")), null, "no line on the bar");
        tryCompare(controller, "busy", false, 300000);
    }

    // Undo Last Save stays modal, after a Sync saved in the background.
    function test_undoStaysModal() {
        const s = stagedOnAStick();
        let summary = null;
        const done = (result) => { summary = result; };
        s.session.saveFinished.connect(done);
        mouseClick(findChild(s.page, "saveButton"));
        tryVerify(() => summary !== null, 300000, "the save finishes");
        compare(summary.passive, true, "the save ran on the bar");
        tryCompare(s.controller, "busy", false, 300000);
        const line = lineFor(s.id);
        if (line !== null) {
            EditSessionRegistry.dismissBackgroundResult(line.id);
        }
        verify(s.session.canUndo, "precondition: the save can be undone");
        summary = null;
        s.session.undoLastSave();
        verify(s.session.writingPassively !== true, "the undo is not passive");
        tryVerify(() => summary !== null, 300000, "the undo finishes");
        s.session.saveFinished.disconnect(done);
        compare(summary.undo, true);
        compare(summary.passive, false, "the undo ran in the modal dialog");
        compare(lineFor(s.id), null, "and leaves no line on the bar");
        tryCompare(s.controller, "busy", false, 300000);
    }

    // With a playlist picked, "nothing to sync" is about that playlist, and
    // says so: the picker is easy to forget, and the library may not be.
    function test_nothingToSyncNamesThePickedPlaylist() {
        var page = openPage(1100, 720);
        var controller = findChild(page, "syncController");
        verify(syncPageFixture.fillEmpty(controller));
        var nothing = findChild(page, "nothingToSyncLabel");
        tryCompare(nothing, "visible", true, 2000);
        compare(nothing.text, "Nothing to sync. Matched tracks' cues are already consistent.");
        page.selectedPlaylistName = "Warmup";
        compare(nothing.text, "Nothing to sync in playlist “Warmup”. Its matched tracks' cues are already consistent.");
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/SyncPage-nothing-in-playlist.png");
        }
    }

    // With "Copy beat grids/waveforms" on, a track whose cues are in step
    // but that gets rekordbox's analysis is a synced track: a row of the
    // list like the others, ticked, counted, found by the search, saying
    // what it gets. Cues in step everywhere is then not "nothing to sync".
    function test_analysisOnlyTracksAreRows() {
        const page = openPage(1100, 720);
        const controller = findChild(page, "syncController");
        verify(syncPageFixture.fillEmpty(controller));
        const nothing = findChild(page, "nothingToSyncLabel");
        const figure = findChild(page, "analysisOnlyFigure");
        const selectAll = findChild(page, "selectAllButton");
        const list = listOf(page);
        tryCompare(nothing, "visible", true, 2000);
        compare(figure.visible, false, "no figure without such tracks");
        compare(selectAll.enabled, false);

        controller.setAnalysisOnlyForTesting(3, 2, 3, 1);
        verify(waitForPolish(page.Window.window));
        compare(list.count, 3, "each such track is a row");
        compare(nothing.visible, false, "rows, so never \"nothing to sync\"");
        compare(figure.visible, true);
        compare(figure.value, "3");
        compare(findChild(page, "needSyncFigure").value, "3", "counted with the tracks that need sync");
        compare(controller.selectedCount, 0, "not ticked, as a cue row is");
        compare(selectAll.enabled, true);

        const notes = [
            "Beat grid and waveform from rekordbox, then loads without analysis on the player",
            "Beat grid and waveform from rekordbox",
            "Waveform from rekordbox",
        ];
        for (let r = 0; r < 3; ++r) {
            const row = list.itemAtIndex(r);
            verify(row !== null, "row " + r + " was not built");
            compare(row.title, "Analysis Only " + (r + 1));
            verify(row.analysisOnly);
            compare(row.directionText, "DeviceLibrary → Engine DJ");
            compare(row.cueSummary, "cues in step", "no cue counts invented");
            compare(findChild(row, "rowNote").text, notes[r]);
            compare(findChild(row, "rowNote").visible, true);
            compare(findChild(row, "selectCheckBox").enabled, true, "tickable");
            compare(findChild(row, "selectCheckBox").checked, false);
        }
        const first = list.itemAtIndex(0);
        first.expanded = true;
        waitForRendering(page);
        compare(findChild(first, "panelSentence").text, "The cues are already in step. Beat grid and waveform from "
                + "rekordbox, then loads without analysis on the player. Not ticked: Save leaves this track as it is.");

        // The search narrows them as it narrows cue rows.
        findChild(page, "searchField").text = "Only 3";
        tryCompare(list, "count", 1, 2000);
        compare(controller.visiblePlanCount, 1);
        compare(list.itemAtIndex(0).title, "Analysis Only 3");
        findChild(page, "searchField").text = "";
        tryCompare(list, "count", 3, 2000);
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/SyncPage-analysis-only.png");
        }

        controller.setAnalysisOnlyForTesting(0, 0, 0, 0);
        tryCompare(nothing, "visible", true, 2000);
        compare(nothing.text, "Nothing to sync. Matched tracks' cues are already consistent.");
        compare(figure.visible, false);
    }

    // Beside cue rows they come after them, in the same section, and the
    // counts are the list's.
    function test_analysisOnlyRowsFollowTheCueRows() {
        const page = openPage(1100, 720);
        const controller = findChild(page, "syncController");
        const list = listOf(page);
        controller.setAnalysisOnlyForTesting(2, 2, 2, 0);
        verify(waitForPolish(page.Window.window));
        compare(list.count, 10, "two decisions, six cue rows, two analysis rows");
        compare(controller.planCount, 8);
        compare(controller.selectedCount, 0);
        list.positionViewAtIndex(list.count - 1, ListView.Contain);
        tryVerify(() => list.itemAtIndex(list.count - 1) !== null, 2000, "the last row is on screen");
        const last = list.itemAtIndex(list.count - 1);
        verify(last.analysisOnly, "the analysis rows come last");
        compare(last.section, "ready", "in the ready section, not one of their own");
        // Lined up with the cue rows. The last row's columns are read while
        // it is built: the list need not keep it once the third row is in
        // view, and with taller rows (macOS's fonts) it does not.
        const names = ["rowTitle", "directionColumn", "cueSummaryColumn", "statusColumn"];
        const lastX = names.map(name => xIn(page, findChild(last, name)));
        list.positionViewAtIndex(2, ListView.Contain);
        tryVerify(() => list.itemAtIndex(2) !== null, 2000, "the third row is on screen");
        const cueRow = list.itemAtIndex(2);
        verify(!cueRow.analysisOnly);
        compare(findChild(cueRow, "rowNote").visible, false, "a cue row carrying no analysis says none");
        for (let n = 0; n < names.length; ++n) {
            compare(lastX[n], xIn(page, findChild(cueRow, names[n])),
                    names[n] + " is out of line on an analysis row");
        }
        findChild(page, "searchField").text = "kollektiv";
        compare(controller.visiblePlanCount, 1, "the search hides the analysis rows that do not match");
    }

    // Beat grids and waveforms the analysis could not check are unsure:
    // said in a banner, and the list empty of rows is then not the green
    // "nothing to sync" check.
    function test_analysisNotCheckedIsSaidNotShownAsFine() {
        const page = openPage(1100, 720);
        const controller = findChild(page, "syncController");
        verify(syncPageFixture.fillEmpty(controller));
        const nothing = findChild(page, "nothingToSyncLabel");
        const banner = findChild(page, "analysisUncheckedBanner");
        tryCompare(nothing, "visible", true, 2000);
        compare(banner.visible, false, "everything checked: no banner");
        compare(nothing.tone, "good");

        controller.setAnalysisUncheckedForTesting(0, true);
        tryCompare(banner, "visible", true, 2000);
        compare(banner.text, "Beat grids and waveforms could not be checked.");
        compare(nothing.visible, true, "the cues are still in step");
        compare(nothing.tone, "info", "never the green check while unsure");
        verify(nothing.iconName !== "checkmark");

        controller.setAnalysisUncheckedForTesting(3, false);
        compare(banner.text, "Beat grids and waveforms could not be checked for 3 tracks.");
        controller.setAnalysisUncheckedForTesting(1, false);
        compare(banner.text, "Beat grids and waveforms could not be checked for 1 track.");
        verify(banner.text.indexOf("--") < 0 && banner.text.indexOf("\u2014") < 0);
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/SyncPage-analysis-unchecked.png");
        }

        controller.setAnalysisUncheckedForTesting(0, false);
        tryCompare(banner, "visible", false, 2000);
        compare(nothing.tone, "good");
    }

    // A save whose every change was skipped wrote nothing, but its rows
    // left the list with their changes: the page reads the stick again, so
    // what is still to do comes back rather than vanishing.
    function test_aSaveThatOnlySkippedReadsTheListAgain() {
        const page = openPage(1100, 720);
        const controller = findChild(page, "syncController");
        const list = listOf(page);
        verify(list.count > 0, "precondition: the fixture's rows");
        let analysed = 0;
        const count = () => { ++analysed; };
        controller.analysisChanged.connect(count);
        page.afterSave({written: 0, skipped: 2, total: 2, unit: "tracks", verb: "synchronised",
                        error: "", warning: "", notes: "", cancelled: false});
        // Busy from the call on: what the check below the next one relies on.
        verify(controller.busy || analysed > 0, "the read starts in the call");
        tryVerify(() => analysed > 0, 5000, "the list is read again after a save that only skipped");
        tryCompare(controller, "busy", false, 5000);
        controller.analysisChanged.disconnect(count);
        // And a save that did nothing at all is not a reason to read again:
        // an analysis would be running right after the call (busy is set as
        // it starts).
        page.afterSave({written: 0, skipped: 0, total: 0, unit: "tracks", verb: "synchronised"});
        compare(controller.busy, false, "nothing written or skipped: nothing read");
    }

    function test_theJunkCueNoteLinksToStrayCueCleanUp() {
        var page = openPage(1100, 720);
        var row = listOf(page).itemAtIndex(0);
        row.expanded = true;
        waitForRendering(page);
        var cards = collect(row, "sideCard");
        compare(collect(cards[0], "junkCueNote").length, 0, "the side without a 0:00 memory cue has no note");
        var notes = collect(cards[1], "junkCueLink");
        compare(notes.length, 1, "the side with one does");
        junkSpy.target = page;
        junkSpy.clear();
        notes[0].linkActivated("clean-up-stray-cues");
        tryCompare(junkSpy, "count", 1, 2000);
        compare(junkSpy.signalArguments[0][0], "TESTSTICK");
    }

    // #234: the inline note above the list when the plan holds tracks whose
    // Engine cue goes over a 0:00 cue on rekordbox: shown with the count,
    // hidden at 0, and its link asks for the Cues at 0:00 page (Main.qml
    // pushes it).
    function test_theCuesAtZeroNoteCountsAndLinks() {
        var page = openPage(1100, 720);
        var controller = findChild(page, "syncController");
        var note = findChild(page, "cuesAtZeroNote");
        verify(note !== null, "the note is on the page");
        // The plain fixture holds no StartCueOverEngine plan: hidden at 0.
        compare(controller.startCueOverEngineCount, 0);
        tryCompare(note, "visible", false, 2000);

        verify(syncPageFixture.fillWithStartCuesOverEngine(controller, 3), "the fixture did not take");
        waitForRendering(page);
        compare(controller.startCueOverEngineCount, 3, "the count comes from the plan");
        tryCompare(note, "visible", true, 2000);
        compare(note.text,
                "3 tracks have a cue at 0:00 on rekordbox, most likely left by the export. Engine's cue goes over it.");

        // One of them reads as one.
        verify(syncPageFixture.fillWithStartCuesOverEngine(controller, 1), "the fixture did not take");
        waitForRendering(page);
        compare(controller.startCueOverEngineCount, 1);
        tryCompare(note, "visible", true, 2000);
        compare(note.text,
                "1 track has a cue at 0:00 on rekordbox, most likely left by the export. Engine's cue goes over it.");

        // Back to none: hidden again, and the count stays 0 over time.
        verify(syncPageFixture.fill(controller), "the fixture did not take");
        waitForRendering(page);
        compare(controller.startCueOverEngineCount, 0);
        tryCompare(note, "visible", false, 2000);
        wait(200);
        compare(note.visible, false, "still hidden");

        // The link opens the Cues at 0:00 page: this page asks, through the
        // leave guard, and Main.qml pushes the page on the signal.
        verify(syncPageFixture.fillWithStartCuesOverEngine(controller, 2), "the fixture did not take");
        waitForRendering(page);
        tryCompare(note, "visible", true, 2000);
        var button = findChild(page, "cleanUpCuesAtZeroButton");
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

    // #234 round 2: the save toast is only for this page's own save. The
    // edit session is one per library and every page open on it hears
    // saveFinished, so a clean save made on the page this page's note
    // opens (Cues at 0:00, owner "library-health") used to be said here as
    // "Marked as already imported" when this page had synced no cues. The
    // summary names the page that staged the save (owner); a save this
    // page made itself is still said, and every save still reads the list
    // again.
    function test_theCuesAtZeroPagesSaveIsNotSaidHere() {
        const page = openPage(1100, 720);
        const controller = findChild(page, "syncController");
        verify(syncPageFixture.fill(controller), "the fixture did not take");
        waitForRendering(page);
        compare(controller.syncedCueCount, 0, "precondition: nothing synced on this page");
        const toast = toastHost;
        verify(toast !== null, "the toast is on the page");
        compare(toast.showing, false);

        let analyses = 0;
        const count = () => { ++analyses; };
        controller.analysisChanged.connect(count);
        // A clean save of one change staged by the Cues at 0:00 page this
        // page's note links to (Main.qml pushes it on cuesAtZeroRequested):
        // nothing was marked as imported here.
        page.afterSave({written: 1, skipped: 0, total: 1, unit: "cues", verb: "removed",
                        error: "", warning: "", notes: "", cancelled: false, owner: "library-health"});
        compare(toast.showing, false, "another page's clean save is not said on this page");
        tryVerify(() => analyses > 0, 5000, "the list is still read again after any save");
        controller.analysisChanged.disconnect(count);

        // This page's own save that synced no cue is the import mark, and
        // is said: the gate is whose save it was, not whether to speak.
        page.afterSave({written: 1, skipped: 0, total: 1, unit: "tracks", verb: "marked",
                        error: "", warning: "", notes: "", cancelled: false, owner: "sync"});
        tryCompare(toast, "showing", true, 2000);
        compare(toast.title, "Marked as already imported");
    }

    // The stray-cue link (junkCueCleanupRequested, Clean Up Stray Cues) has
    // the same flaw and the same fix: a clean save made on the page that
    // link opens is not said here.
    function test_theStrayCueLinksPageSaveIsNotSaidHere() {
        const page = openPage(1100, 720);
        const controller = findChild(page, "syncController");
        verify(syncPageFixture.fill(controller), "the fixture did not take");
        waitForRendering(page);
        compare(controller.syncedCueCount, 0, "precondition: nothing synced on this page");
        // Down the stray-cue link this path goes.
        const row = listOf(page).itemAtIndex(0);
        row.expanded = true;
        waitForRendering(page);
        const notes = collect(collect(row, "sideCard")[1], "junkCueLink");
        compare(notes.length, 1, "the side with a 0:00 memory cue has the link");
        junkSpy.target = page;
        junkSpy.clear();
        notes[0].linkActivated("clean-up-stray-cues");
        tryCompare(junkSpy, "count", 1, 2000, "the link asks for Clean Up Stray Cues");

        const toast = toastHost;
        verify(toast !== null, "the toast is on the page");
        compare(toast.showing, false);
        let analyses = 0;
        const count = () => { ++analyses; };
        controller.analysisChanged.connect(count);
        // A clean save of one change staged by Clean Up Stray Cues (also
        // owner "library-health"), back on this page within the toast's
        // six seconds.
        page.afterSave({written: 1, skipped: 0, total: 1, unit: "cues", verb: "removed",
                        error: "", warning: "", notes: "", cancelled: false, owner: "library-health"});
        compare(toast.showing, false, "the stray-cue page's save is not said on this page either");
        tryVerify(() => analyses > 0, 5000, "the list is still read again after any save");
        controller.analysisChanged.disconnect(count);
    }

    // #234 round 2: the wiring in Main.qml, driven through Main.qml itself:
    // the note's link pushes the Cues at 0:00 page for this stick from both
    // Sync pages, and while changes are staged the unsaved-changes dialog
    // opens first and no page is pushed until it is answered. Deleting an
    // onCuesAtZeroRequested handler in Main.qml fails these.
    // Held here until the next one: it has no parent, and collected as
    // garbage before its destroy() runs, its popups warn that their own
    // functions are gone, which fails the test.
    property var openedMain: null
    function openMain() {
        const comp = Qt.createComponent("qrc:/qt/qml/SeabassGui/src/gui/qml/Main.qml");
        compare(comp.status, Component.Ready, "Main.qml compiles: " + comp.errorString());
        const win = createTemporaryObject(comp, null, {});
        verify(win !== null, "Main.qml instantiates");
        testCase.openedMain = win;
        const stack = findChild(win, "stackView");
        verify(stack !== null, "the app's stack is found");
        return {win: win, stack: stack};
    }

    function test_mainPushesCuesAtZeroFromSyncCuePoints() {
        const main = openMain();
        const comp = main.win.syncPageComp;
        verify(comp !== null, "Main.qml's SyncPage component is reachable");
        const page = createTemporaryObject(comp, testCase, {
            stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page builds from Main.qml's component");
        const depthBefore = main.stack.depth;
        page.cuesAtZeroRequested("TESTSTICK", "/nonexistent/TESTSTICK/PIONEER",
                                 "/nonexistent/TESTSTICK/Engine Library");
        tryCompare(main.stack, "depth", depthBefore + 1, 2000, "the link pushes a page");
        const top = main.stack.currentItem;
        verify(top !== null && String(top).indexOf("CuesAtZeroPage") >= 0,
               "the pushed page is Cues at 0:00, found: " + top);
        compare(top.stickLabel, "TESTSTICK", "for this stick");
        compare(top.rekordboxPath, "/nonexistent/TESTSTICK/PIONEER");
        compare(top.enginePath, "/nonexistent/TESTSTICK/Engine Library");
        compare(top.hubLabel, "Sync Cue Points", "the breadcrumb's way back is this page");
    }

    // The stray-cue link names this page as its way back too.
    function test_mainPushesStrayCuesFromSyncCuePoints() {
        const main = openMain();
        const comp = main.win.syncPageComp;
        verify(comp !== null, "Main.qml's SyncPage component is reachable");
        const page = createTemporaryObject(comp, testCase, {
            stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page builds from Main.qml's component");
        const depthBefore = main.stack.depth;
        page.junkCueCleanupRequested("TESTSTICK", "/nonexistent/TESTSTICK/PIONEER",
                                     "/nonexistent/TESTSTICK/Engine Library");
        tryCompare(main.stack, "depth", depthBefore + 1, 2000, "the link pushes a page");
        const top = main.stack.currentItem;
        verify(top !== null && String(top).indexOf("JunkCuePage") >= 0,
               "the pushed page is Clean Up Stray Cues, found: " + top);
        compare(top.hubLabel, "Sync Cue Points", "the breadcrumb's way back is this page");
    }

    function test_mainPushesCuesAtZeroFromRekordboxExportSync() {
        const main = openMain();
        const comp = main.win.rekordboxExportSyncPageComp;
        verify(comp !== null, "Main.qml's RekordboxExportSyncPage component is reachable");
        const page = createTemporaryObject(comp, testCase, {
            stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page builds from Main.qml's component");
        const depthBefore = main.stack.depth;
        page.cuesAtZeroRequested("TESTSTICK", "/nonexistent/TESTSTICK/PIONEER",
                                 "/nonexistent/TESTSTICK/Engine Library");
        tryCompare(main.stack, "depth", depthBefore + 1, 2000, "the link pushes a page");
        const top = main.stack.currentItem;
        verify(top !== null && String(top).indexOf("CuesAtZeroPage") >= 0,
               "the pushed page is Cues at 0:00, found: " + top);
        compare(top.stickLabel, "TESTSTICK", "for this stick");
        compare(top.hubLabel, "Sync after rekordbox Export", "the breadcrumb's way back is this page");
    }

    // With staged changes the leave guard asks first: the unsaved-changes
    // dialog opens, no page is pushed while it is open, and answering it
    // lets the leave -- and the push -- through.
    function test_mainHoldsThePushWhileStagedChangesAreUnanswered() {
        const main = openMain();
        const comp = main.win.syncPageComp;
        verify(comp !== null, "Main.qml's SyncPage component is reachable");
        const stick = syncPageFixture.scratchStick();
        verify(stick.length > 0, "no scratch stick");
        const page = createTemporaryObject(comp, testCase, {
            width: 1100, height: 720,
            stickLabel: "TESTSTICK",
            rekordboxPath: stick + "/PIONEER",
            enginePath: stick + "/Engine Library"});
        verify(page !== null, "the page builds from Main.qml's component");
        const controller = findChild(page, "syncController");
        tryCompare(controller, "busy", false, 5000);
        verify(syncPageFixture.fill(controller), "the fixture did not take");
        verify(syncPageFixture.fillWithStartCuesOverEngine(controller, 1), "the fixture did not take");
        waitForRendering(page);
        const note = findChild(page, "cuesAtZeroNote");
        tryCompare(note, "visible", true, 2000, "the note is up");

        // Stage one ready row, so leaving asks first.
        const list = listOf(page);
        let ready = null;
        for (let r = 0; r < list.count && ready === null; ++r) {
            const candidate = list.itemAtIndex(r);
            if (candidate !== null && !candidate.needsDecision) {
                ready = candidate;
            }
        }
        verify(ready !== null, "precondition: a track ready to sync");
        controller.setIncluded(ready.planIndex, true);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
        tryCompare(session, "pendingCount", 1, 5000, "the change is staged");

        const depthBefore = main.stack.depth;
        const button = findChild(page, "cleanUpCuesAtZeroButton");
        verify(button !== null, "the note's button is on the page");
        mouseClick(button);
        const dialog = findChild(page, "unsavedDialog");
        verify(dialog !== null, "the unsaved-changes dialog exists");
        tryCompare(dialog, "visible", true, 2000, "staged changes: the question opens first");
        compare(main.stack.depth, depthBefore, "no page is pushed while the question is open");

        // Answered with Discard, the leave runs and the link's page is pushed.
        const discard = findChild(dialog, "discardButton");
        verify(discard !== null, "the dialog's Discard button");
        mouseClick(discard);
        tryCompare(main.stack, "depth", depthBefore + 1, 2000, "after the answer the page is pushed");
        const top = main.stack.currentItem;
        verify(top !== null && String(top).indexOf("CuesAtZeroPage") >= 0,
               "the pushed page is Cues at 0:00, found: " + top);
        compare(top.stickLabel, "TESTSTICK");
        compare(top.hubLabel, "Sync Cue Points");
    }

    function test_theListScrollsClearOfSave() {
        var page = openPage(1100, 720);
        var overlay = findChild(page, "saveOverlay");
        verify(overlay !== null);
        verify(overlay.implicitHeight > 0);
        verify(listOf(page).bottomMargin >= overlay.implicitHeight + 2 * overlay.anchors.margins,
               "the last row could end up behind the Save button");
    }

    function test_rowsAndControlsFitANarrowWindow_data() {
        return [
            {tag: "700", pageWidth: 700},
            {tag: "560", pageWidth: 560},
        ];
    }

    function test_rowsAndControlsFitANarrowWindow(data) {
        var page = openPage(data.pageWidth, 720);
        var names = ["filterRow", "scopeRow", "introRow"];
        for (var n = 0; n < names.length; ++n) {
            var item = findChild(page, names[n]);
            var right = item.mapToItem(page, item.width, 0).x;
            verify(right <= page.width + 0.5, names[n] + " reaches " + right + " in a " + page.width + " page");
        }
        var row = listOf(page).itemAtIndex(2);
        var status = findChild(row, "statusColumn");
        verify(xIn(page, status) + status.width <= page.width + 0.5, "the status column runs off the page");
        verify(findChild(row, "rowTitle").width > 60, "the title has been squeezed out");
    }

    // #516: a hot cue and a loop on one pad. A ready row says where
    // Engine's loop goes in rekordbox; a choice between Engine's loop and
    // the loop on pad 3 names each button and offers Keep Both, or with no
    // free pad Keep the Pad 3 Loop; two counted lines say how many tracks
    // have a pair on a pad and how many have a loop of Engine's left out.
    function test_aLoopOnAnotherPadSaysWhereAndAsks() {
        const page = openPage(1100, 720);
        const controller = findChild(page, "syncController");
        verify(syncPageFixture.fillWithLoopPads(controller), "the fixture did not take");
        waitForRendering(page);
        const list = listOf(page);
        compare(list.count, 3, "two decisions and one ready track");

        const readyNote = findChild(list.itemAtIndex(2), "rowNote");
        verify(readyNote !== null && readyNote.visible, "the ready row says where the loop goes");
        compare(readyNote.text, "Pad 1 loop goes onto pad 3 in rekordbox: pad 1 holds a hot cue there.");
        const readyNoteText = readyNote.text;

        const choice = list.itemAtIndex(0);
        compare(findChild(choice, "rowNote").text,
                "Engine DJ's loop 1 (0:20.000 to 0:22.000) and the loop on pad 3 in rekordbox (0:05.100 to 0:09."
                + "000) differ. They may be one loop that was changed, or two loops; pad 1 in rekordbox holds a ho"
                + "t cue, so Engine DJ's loop cannot go there");
        choice.expanded = true;
        waitForRendering(page);
        const buttons = collect(choice, "useTheseCuesButton");
        compare(buttons.length, 2, "one button on each side");
        compare(buttons[0].text, "Replace Engine DJ's Loop 1");
        compare(buttons[1].text, "Replace the Loop on Pad 3");
        const keepBoth = collect(choice, "keepBothButton");
        compare(keepBoth.length, 1, "and a third way out");
        compare(keepBoth[0].text, "Keep Both");

        const full = list.itemAtIndex(1);
        full.expanded = true;
        waitForRendering(page);
        verify(findChild(full, "rowNote").text.indexOf("every other pad holds a cue point") >= 0,
               "with no free pad the reason says why: " + findChild(full, "rowNote").text);
        const keepPad3 = collect(full, "keepBothButton");
        compare(keepPad3.length, 1);
        compare(keepPad3[0].text, "Keep the Pad 3 Loop");
        // Read now: the row may leave the view below, and its delegate with it.
        const keepPad3Text = keepPad3[0].text;

        compare(findChild(full, "panelSentence").text,
                "Engine DJ's loop 1 (0:20.000 to 0:22.000) and the loop on pad 3 in rekordbox (0:05.100 to 0:09."
                + "000) differ. They may be one loop that was changed, or two loops; pad 1 in rekordbox holds a ho"
                + "t cue, so Engine DJ's loop cannot go there, and every other pad holds a cue point, so keeping b"
                + "oth leaves Engine DJ's loop off rekordbox.\n\nReplace Engine DJ's Loop 1 gives Engine DJ's loop th"
                + "e place of the loop in DeviceLibrary; Replace the Loop on Pad 3 gives the loop in DeviceLibrary"
                + " the place of Engine DJ's. Keep the Pad 3 Loop gives Engine DJ the loop on DeviceLibrary's pad "
                + "as well, and Engine DJ's own loop stays off DeviceLibrary. Nothing is written until Save.",
                "the panel says the reason in full and what each way out does");

        const pairs = findChild(page, "padPairsNote");
        const leftOut = findChild(page, "loopsLeftOutNote");
        verify(pairs !== null && leftOut !== null, "both counted lines are on the page");
        tryCompare(pairs, "visible", false, 2000);
        tryCompare(leftOut, "visible", false, 2000);
        controller.setPadCountsForTesting(4, 2);
        tryCompare(pairs, "visible", true, 2000);
        tryCompare(leftOut, "visible", true, 2000);
        compare(pairs.text, "4 tracks have a hot cue and a loop on one pad in rekordbox or OneLibrary, and a player shows only one. "
                + "Separate them in the pad's menu in Browse Library.");
        compare(leftOut.text, "2 tracks have a loop of Engine DJ that found no free pad in rekordbox or OneLibrary, so it was not "
                + "copied. Clear a pad in Browse Library, then Sync again.");
        for (const text of [pairs.text, leftOut.text, readyNoteText, keepPad3Text]) {
            verify(text.indexOf("--") < 0 && text.indexOf("\u2014") < 0, "no dashes: " + text);
        }
        if (screenshotDir) {
            list.positionViewAtBeginning();
            full.expanded = false;
            waitForRendering(page);
            wait(100);
            grabImage(page).save(screenshotDir + "/516-s2-loop-pads.png");
            choice.expanded = false;
            full.expanded = true;
            waitForRendering(page);
            list.positionViewAtEnd();
            waitForRendering(page);
            wait(100);
            grabImage(page).save(screenshotDir + "/516-s2-no-free-pad.png");
            full.expanded = false;
            list.positionViewAtEnd();
            waitForRendering(page);
            wait(100);
            grabImage(page).save(screenshotDir + "/516-s2-ready-row.png");
        }

        controller.setPadCountsForTesting(1, 1);
        compare(pairs.text, "1 track has a hot cue and a loop on one pad in rekordbox or OneLibrary, and a player shows only one. "
                + "Separate them in the pad's menu in Browse Library.");
        compare(leftOut.text, "1 track has a loop of Engine DJ that found no free pad in rekordbox or OneLibrary, so it was not "
                + "copied. Clear a pad in Browse Library, then Sync again.");
        controller.setPadCountsForTesting(0, 0);
        tryCompare(pairs, "visible", false, 2000);
        tryCompare(leftOut, "visible", false, 2000);
    }

    // #516 round 5 (review 4, N4): a loop question with one Replace button
    // taken away explains only the button it shows, and Keep Both.
    function test_aWithheldReplaceIsNotExplained() {
        const page = openPage(1100, 720);
        const controller = findChild(page, "syncController");
        verify(syncPageFixture.fillWithLoopPads(controller, true), "the fixture did not take");
        waitForRendering(page);
        const list = listOf(page);
        compare(list.count, 4, "three decisions and one ready track");
        let row = null;
        for (let i = 0; i < list.count; ++i) {
            list.positionViewAtIndex(i, ListView.Beginning);
            waitForRendering(page);
            const item = list.itemAtIndex(i);
            if (item !== null && findChild(item, "rowTitle").text === "Halbe Wahl") {
                row = item;
                break;
            }
        }
        verify(row !== null, "the row whose rekordbox answer is withheld is there");
        row.expanded = true;
        waitForRendering(page);
        const buttons = collect(row, "useTheseCuesButton").filter(b => b.visible && b.text.length > 0);
        compare(buttons.length, 1, "one Replace button");
        compare(buttons[0].text, "Replace the Loop on Pad 3");
        const sentence = findChild(row, "panelSentence").text;
        verify(sentence.indexOf("Replace Engine DJ's Loop 1") < 0, "the withheld button is not explained: " + sentence);
        verify(sentence.endsWith("rekordbox's cues are not offered here: Engine DJ's loop 1 would move to pad 3. To use "
                                 + "them, delete or move that loop in Browse Library, then Sync again.\n\nReplace the "
                                 + "Loop on Pad 3 gives the loop in DeviceLibrary the place of Engine DJ's. Keep Both "
                                 + "gives Engine DJ the loop on DeviceLibrary's pad as well, and the next Sync puts "
                                 + "Engine DJ's own loop on a free pad in DeviceLibrary. Nothing is written until Save."),
               "the panel explains the button it shows and Keep Both: " + sentence);
        verify(sentence.indexOf("--") < 0 && sentence.indexOf("\u2014") < 0, "no dashes: " + sentence);
        if (screenshotDir) {
            list.positionViewAtIndex(list.count - 1, ListView.End);
            waitForRendering(page);
            wait(100);
            grabImage(page).save(screenshotDir + "/516-s2-r6-withheld-replace.png");
        }
    }

    // #516 round 3: what the planner says reaches the rows: which loop
    // each answer overwrites, a move inside a question, the loop taken off
    // rekordbox with no pad free, and what is true where rekordbox's pad
    // is empty. Round 5: one loop on two pads is held out and said, and
    // an answer not offered says what it would do and how to have it.
    function test_loopTextsSayWhatEachAnswerDoes() {
        const page = openPage(1100, 900);
        const controller = findChild(page, "syncController");
        verify(syncPageFixture.fillWithLoopTexts(controller), "the fixture did not take");
        waitForRendering(page);
        const list = listOf(page);
        compare(list.count, 9, "eight decisions and one ready track");
        const notes = {};
        for (let i = 0; i < list.count; ++i) {
            list.positionViewAtIndex(i, ListView.Contain);
            waitForRendering(page);
            const row = list.itemAtIndex(i);
            verify(row !== null, "row " + i + " is there");
            const note = findChild(row, "rowNote");
            verify(note !== null && note.visible, "row " + i + " says why");
            notes[findChild(row, "rowTitle").text] = note.text;
        }
        const has = (title, part) => {
            verify(notes[title] !== undefined, "a row for " + title + " in " + JSON.stringify(Object.keys(notes)));
            verify(notes[title].indexOf(part) >= 0, title + " says \"" + part + "\": " + notes[title]);
        };
        has("Zwei Schleifen", "rekordbox has the same loop on pads 3 and 6. Delete one of them in rekordbox, export "
            + "the track again, then Sync again");
        has("Zweimal auf Engine", "Engine DJ has the same loop on pads 1 and 4. Delete one of them in Browse Library, "
            + "then Sync again");
        // #516 round 6 (review 5, M2 and S3).
        has("Zu nah", "Engine DJ's loops on pads 2 (2:00.000 to 2:00.234) and 3 (2:00.000 to 2:00.117) are too close "
            + "together for Seabass to tell apart, so it leaves the cues of this track alone");
        verify(notes["Zu nah"].indexOf("elete") < 0, "Zu nah gives no advice to delete: " + notes["Zu nah"]);
        has("Kein Platz", "Engine DJ's hot cue (0:01.000) and loop (0:02.268 to 0:02.721) would share pad 1 in "
            + "rekordbox, and a player shows only one");
        has("Doppelt", "rekordbox's cues are not offered here: Engine DJ would get the loop at 2:00.000 twice. To use "
            + "them, delete or move that loop in Browse Library, then Sync again.");
        has("Kein Platz frei", "Engine DJ's cues put the hot cue there and take the loop off rekordbox, so it stays on "
            + "Engine DJ only. Or clear a pad in Browse Library, then Sync again. rekordbox's cues are not offered "
            + "here: Engine DJ's loop on pad 2 at 2:00.000 would go. To use them, delete or move that loop in Browse "
            + "Library, then Sync again.");
        has("Verglichen", "They may be two loops: Engine DJ's cues put its loop on pad 3 in rekordbox, over the loop "
            + "there; rekordbox's cues put the pad 3 loop on Engine DJ as its loop 1, over Engine DJ's");
        has("Kein Platz", "Engine DJ's cues put the hot cue there and take the loop off rekordbox, so it stays on "
            + "Engine DJ only");
        has("Verschoben", "Engine DJ 0:10.000 and loop (2:30.000 to 2:32.000). On pad 1, each side's cues take the "
            + "other's loop off. If Engine DJ wins, its loop goes onto pad 2 in rekordbox, as pad 1 gets Engine "
            + "DJ's hot cue.");
        has("Leeres Pad", "Pad 1 loop goes onto pad 3 in rekordbox: Engine DJ's hot cue 1 goes there.");
        // Opened, every question's panel starts with its reason in full.
        for (let i = 0; i < list.count; ++i) {
            list.positionViewAtIndex(i, ListView.Beginning);
            waitForRendering(page);
            const row = list.itemAtIndex(i);
            const title = findChild(row, "rowTitle").text;
            if (title === "Leeres Pad") {
                continue;
            }
            row.expanded = true;
            waitForRendering(page);
            const sentence = findChild(row, "panelSentence").text;
            verify(sentence.startsWith(notes[title]), title + " opens with its reason: " + sentence);
            // Round 5: with rekordbox's answer taken away, only Engine's
            // side is said to be written.
            if (title === "Doppelt" || title === "Kein Platz frei") {
                verify(sentence.endsWith("\n\nEngine DJ's cues go onto the other copy, replacing its own. "
                                         + "Nothing is written until Save."),
                       title + " says only the side it offers is written: " + sentence);
            }
            if (title === "Verglichen" && screenshotDir) {
                list.positionViewAtIndex(i, ListView.Beginning);
                waitForRendering(page);
                wait(100);
                grabImage(page).save(screenshotDir + "/516-s2-r6-panel-long.png");
            }
            row.expanded = false;
            waitForRendering(page);
        }
        for (const title in notes) {
            verify(notes[title].indexOf("--") < 0 && notes[title].indexOf("\u2014") < 0, "no dashes: " + notes[title]);
        }
        if (screenshotDir) {
            list.positionViewAtBeginning();
            waitForRendering(page);
            wait(100);
            grabImage(page).save(screenshotDir + "/516-s2-r6-rows.png");
            const names = {"Zwei Schleifen": "same-loop-rekordbox", "Zweimal auf Engine": "same-loop-engine",
                           "Verglichen": "compared", "Kein Platz": "no-room", "Verschoben": "moved",
                           "Doppelt": "withheld-twice", "Kein Platz frei": "withheld-lost", "Zu nah": "too-close"};
            for (let i = 0; i < list.count; ++i) {
                list.positionViewAtIndex(i, ListView.Beginning);
                waitForRendering(page);
                const row = list.itemAtIndex(i);
                const name = names[findChild(row, "rowTitle").text];
                if (name === undefined) {
                    continue;
                }
                row.expanded = true;
                waitForRendering(page);
                list.positionViewAtIndex(i, ListView.Beginning);
                waitForRendering(page);
                wait(100);
                grabImage(page).save(screenshotDir + "/516-s2-r6-" + name + ".png");
                row.expanded = false;
                waitForRendering(page);
            }
        }
    }

    function test_screenshot() {
        if (!screenshotDir) {
            skip("SEABASS_SCREENSHOT_DIR not set");
        }
        var page = openPage(1100, 720);
        var list = listOf(page);
        list.itemAtIndex(0).expanded = true;
        waitForRendering(page);
        wait(100);
        grabImage(page).save(screenshotDir + "/SyncPage.png");

        list.itemAtIndex(0).expanded = false;
        list.itemAtIndex(2).expanded = true;
        waitForRendering(page);
        wait(100);
        grabImage(page).save(screenshotDir + "/SyncPage-ready.png");

        var narrow = openPage(640, 720);
        listOf(narrow).itemAtIndex(0).expanded = true;
        waitForRendering(narrow);
        wait(100);
        grabImage(narrow).save(screenshotDir + "/SyncPage-narrow.png");
    }

    // The page as the app shows it: inside a StackView, `levelsBelow`
    // pages up from the bottom (1 = pushed from Home, 2 = from another
    // page on top of Home). The breadcrumb reads the stack's depth to
    // decide whether its middle segment is a link.
    Component {
        id: crumbStackComponent
        StackView { width: testCase.width; height: testCase.height }
    }
    Component {
        id: crumbFillerComponent
        Item {}
    }
    function pushOnStack(levelsBelow, props) {
        const stack = createTemporaryObject(crumbStackComponent, testCase);
        for (let i = 0; i < levelsBelow; ++i) {
            stack.push(crumbFillerComponent, {}, StackView.Immediate);
        }
        return stack.push(pageComponent, props, StackView.Immediate);
    }

    // From Home the stick is all that stands between the house and this
    // page; opened from Library Statistics it names that page too, as the way back,
    // rather than putting the stick's name on a link to it.
    function test_breadcrumb_data() {
        return [
            {tag: "home", below: 1, hubLabel: "", middle: "", link: false},
            {tag: "nested", below: 2, hubLabel: "Library Statistics", middle: "Library Statistics", link: true},
        ];
    }

    function test_breadcrumb(data) {
        const props = {};
        props.hubLabel = data.hubLabel;
        const page = pushOnStack(data.below, props);
        waitForRendering(page);
        const crumb = Breadcrumb.read(page);
        compare(crumb.stick, "TESTSTICK");
        compare(crumb.middle, data.middle);
        compare(crumb.middleIsLink, data.link);
        compare(crumb.title, "Sync Cue Points");
    }
}
