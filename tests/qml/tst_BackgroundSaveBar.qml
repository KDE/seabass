// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// The bar a background save shows on every page: Clean Up Duplicates
// (#387) and the long saves of Sync, Sync after rekordbox export and beat
// grids (#371). What it is doing, how far, the Cancel that the refusals
// point to, and how a long save ended, until Close.
TestCase {
    id: testCase
    name: "BackgroundSaveBar"
    width: 900
    height: 300
    visible: true
    when: windowShown

    Component {
        id: sessionComponent
        QtObject {
            property string stickLabel: "BLUE"
            property string backgroundSaveTag: "dedup"
            property bool stickPresent: true
            property bool writeStarted: false
            property string writeNotice: ""
            property int writeCurrent: 1
            property int writeTotal: 4
            property bool cancelRequested: false
            property bool waitingToPutBack: false
            property var calls: []
            function cancelWrite() { calls.push("cancelWrite"); cancelRequested = true; }
        }
    }
    Component {
        id: barComponent
        BackgroundSaveBar { width: 800 }
    }

    function test_nothingSavingShowsNothing() {
        const bar = createTemporaryObject(barComponent, testCase, {saves: []});
        verify(!bar.visible);
    }

    function test_aSaveShowsItsStickAndProgressAndCancels() {
        const session = createTemporaryObject(sessionComponent, testCase);
        const bar = createTemporaryObject(barComponent, testCase, {saves: [session]});
        waitForRendering(bar);
        verify(bar.visible);
        const label = findChild(bar, "passiveProgressSummary");
        verify(label.text.indexOf("Cleaning up duplicates on USB Stick BLUE") === 0, label.text);
        const progress = findChild(bar, "passiveProgressBar");
        compare(progress.indeterminate, false);
        compare(progress.value / progress.to, 0.25);
        const cancel = findChild(bar, "passiveProgressAction_cancel");
        verify(cancel !== null, "the control the refusals name exists");
        compare(cancel.text, "Cancel");
        mouseClick(cancel);
        compare(session.calls.length, 1);
        compare(session.calls[0], "cancelWrite");
        tryCompare(cancel, "enabled", false, 2000, "asked once");
        verify(cancel.text.indexOf("Stopping") === 0, cancel.text);
    }

    function test_oneRowPerStick() {
        const a = createTemporaryObject(sessionComponent, testCase);
        const b = createTemporaryObject(sessionComponent, testCase, {stickLabel: "RED"});
        const bar = createTemporaryObject(barComponent, testCase, {saves: [a, b]});
        waitForRendering(bar);
        compare(bar.children.length > 0, true);
        const labels = [];
        for (const row of bar.children) {
            const l = findChild(row, "passiveProgressSummary");
            if (l) { labels.push(l.text.split(".")[0]); }
        }
        compare(JSON.stringify(labels), JSON.stringify(["Cleaning up duplicates on USB Stick BLUE",
                                                          "Cleaning up duplicates on USB Stick RED"]));
    }

    SignalSpy { id: openSpy; signalName: "openSaveRequested" }
    SignalSpy { id: discardSpy; signalName: "discardRestRequested" }
    SignalSpy { id: detailsSpy; signalName: "detailsRequested" }
    SignalSpy { id: closeSpy; signalName: "dismissResultRequested" }
    function spyOn(bar) {
        for (const spy of [openSpy, discardSpy, detailsSpy, closeSpy]) {
            spy.clear();
            spy.target = bar;
        }
    }
    function resultRows(bar) {
        const rows = [];
        for (const row of bar.children) {
            if (row.objectName === "backgroundResultRow") {
                rows.push(row);
            }
        }
        return rows;
    }
    function actionKeys(row) {
        return row.actions.map(a => a.key).join(",");
    }
    function line(kind, staged, more) {
        return Object.assign({id: 7, libraryId: "lib-blue", tag: "sync", page: "Sync Cue Points", strongId: "",
                              kind: kind, text: "The " + kind + " line.", staged: staged, summary: {written: 1}},
                             more || {});
    }

    // A Sync saving in the background (#371): the row says so in the
    // table's words, and Cancel stops after the item in hand.
    function test_syncRowSummary() {
        const session = createTemporaryObject(sessionComponent, testCase, {backgroundSaveTag: "sync"});
        const bar = createTemporaryObject(barComponent, testCase, {saves: [session]});
        waitForRendering(bar);
        const label = findChild(bar, "passiveProgressSummary");
        compare(label.text, "Syncing cue points on USB Stick BLUE. Do not remove the stick.");
        const cancel = findChild(bar, "passiveProgressAction_cancel");
        mouseClick(cancel);
        tryCompare(cancel, "text", "Stopping after this item...");
    }

    // How a long save ended stays as one line until Close: whole with
    // Close only, in part with Show details.
    function test_resultLines() {
        const bar = createTemporaryObject(barComponent, testCase,
                                          {results: [line("whole", false, {id: 1}), line("partial", false, {id: 2})]});
        spyOn(bar);
        waitForRendering(bar);
        verify(bar.visible, "lines show with nothing saving");
        const rows = resultRows(bar);
        compare(rows.length, 2);
        compare(rows[0].summary, "The whole line.");
        compare(actionKeys(rows[0]), "close");
        compare(rows[1].summary, "The partial line.");
        compare(actionKeys(rows[1]), "details,close");
        mouseClick(findChild(rows[1], "passiveProgressAction_details"));
        compare(detailsSpy.count, 1);
        compare(detailsSpy.signalArguments[0][0].id, 2);
        mouseClick(findChild(rows[0], "passiveProgressAction_close"));
        compare(closeSpy.count, 1);
        compare(closeSpy.signalArguments[0][0].id, 1);
        const failed = createTemporaryObject(barComponent, testCase, {results: [line("failed", true)]});
        waitForRendering(failed);
        compare(actionKeys(resultRows(failed)[0]), "open,close");
        compare(findChild(resultRows(failed)[0], "passiveProgressAction_open").text, "Open Sync Cue Points");
    }

    // A cancelled save leaves the rest staged: the line opens the page to
    // save it, or discards it there and then.
    function test_cancelledOffersOpenAndDiscard() {
        const bar = createTemporaryObject(barComponent, testCase, {results: [line("cancelled", true)]});
        spyOn(bar);
        waitForRendering(bar);
        const row = resultRows(bar)[0];
        compare(actionKeys(row), "open,discard,close");
        compare(findChild(row, "passiveProgressAction_open").text, "Open Sync Cue Points");
        compare(findChild(row, "passiveProgressAction_discard").text, "Discard the rest");
        mouseClick(findChild(row, "passiveProgressAction_open"));
        compare(openSpy.count, 1);
        compare(openSpy.signalArguments[0][0].tag, "sync");
        mouseClick(findChild(row, "passiveProgressAction_discard"));
        compare(discardSpy.count, 1);
        compare(discardSpy.signalArguments[0][0].id, 7);
        const nothingLeft = createTemporaryObject(barComponent, testCase, {results: [line("cancelled", false)]});
        waitForRendering(nothingLeft);
        compare(actionKeys(resultRows(nothingLeft)[0]), "close", "nothing staged: nothing to open or discard");
        // Something staged since beside the rest (#371 review round 2): the
        // page decides, the bar discards nothing.
        const mixed = createTemporaryObject(barComponent, testCase,
                                            {results: [line("cancelled", true, {discardable: false})]});
        waitForRendering(mixed);
        compare(actionKeys(resultRows(mixed)[0]), "open,close");
    }

    // A pulled stick is said on the bar, never run again by itself: open
    // the page or discard the rest.
    function test_pulledLine() {
        const bar = createTemporaryObject(barComponent, testCase, {results: [line("pulled", true)]});
        waitForRendering(bar);
        const row = resultRows(bar)[0];
        compare(row.summary, "The pulled line.");
        compare(actionKeys(row), "open,discard,close");
        // Cut off partway: the page's Undo Last Save or Save, never a
        // discard from the bar of what may be half on the stick.
        const cut = createTemporaryObject(barComponent, testCase, {results: [line("pulled", true, {interrupted: true})]});
        waitForRendering(cut);
        compare(actionKeys(resultRows(cut)[0]), "open,close");
    }

    // The stick goes while a long save runs (#371 review): the row says so
    // at once, in the save's own words when it has them, and keeps Cancel.
    function test_aPulledStickIsSaidOnTheRow() {
        const session = createTemporaryObject(sessionComponent, testCase,
                                              {backgroundSaveTag: "sync", stickPresent: false});
        const bar = createTemporaryObject(barComponent, testCase, {saves: [session]});
        waitForRendering(bar);
        const label = findChild(bar, "passiveProgressSummary");
        compare(label.text, "USB Stick BLUE was removed. Plug the same stick back in to carry on, or press Cancel.");
        session.writeNotice = "USB Stick BLUE was removed. Nothing was changed. Plug the same stick back in to carry "
            + "on, or cancel.";
        compare(label.text, session.writeNotice);
        verify(findChild(bar, "passiveProgressAction_cancel").enabled, "Cancel stays");
    }

    // Pulled once the save writes (#371 review round 2): it does not wait
    // for the stick, it is cut off. The row says so, never "carry on".
    function test_aStickPulledMidWriteIsSaidOnTheRow() {
        const session = createTemporaryObject(sessionComponent, testCase,
                                              {backgroundSaveTag: "sync", stickPresent: false, writeStarted: true,
                                               writeNotice: "Waiting for another program"});
        const bar = createTemporaryObject(barComponent, testCase, {saves: [session]});
        waitForRendering(bar);
        compare(findChild(bar, "passiveProgressSummary").text,
                "USB Stick BLUE was removed while the sync was writing. Seabass is stopping it; the bar then says "
                + "what is on the stick and what to do.");
    }

    // A result line says what happened, why and what next: all of it, on
    // as many lines as it takes, never cut off with "..." (#371 shots).
    function test_aLongResultLineIsShownWhole() {
        const text = "USB Stick BLUE was removed during the sync, partway through. It stopped with: The stick could "
            + "not be written. Part of it may be on the stick. Plug it back in and open Sync Cue Points: it offers to "
            + "put the stick back as it was, and Save there writes the rest.";
        const bar = createTemporaryObject(barComponent, testCase,
                                          {results: [line("pulled", true, {interrupted: true, text: text})]});
        waitForRendering(bar);
        const label = findChild(resultRows(bar)[0], "passiveProgressSummary");
        compare(label.text, text);
        compare(label.truncated, false, "nothing cut off");
        verify(label.lineCount > 1, "it wraps");
        const close = findChild(resultRows(bar)[0], "passiveProgressAction_close");
        verify(label.mapToItem(bar, 0, 0).y + label.height <= resultRows(bar)[0].mapToItem(bar, 0, 0).y
               + resultRows(bar)[0].height, "inside its row");
        verify(close.visible);
    }

    // A backup cut off by a pull, whose page was closed, does not run again
    // by itself (#232): the row says so, also after the page had already
    // shown how the run ended.
    function test_aDroppedRerunIsSaidOnTheRow() {
        const told = "With its page closed, the backup of USB Stick BLUE does not run again by itself: "
            + "open Full Stick Backup to start it again.";
        const item = createTemporaryQmlObject(
            "import QtQuick; QtObject { property string kind: \"backup\"; property var controller: null; "
            + "property string stickName: \"BLUE\"; property var result: ({kind: \"notRerun\", message: \""
            + told + "\"}); property int shown: 0; function resultShown() { shown += 1; } }", testCase);
        const bar = createTemporaryObject(barComponent, testCase, {jobs: [item]});
        waitForRendering(bar);
        verify(bar.visible);
        const row = findChild(bar, "stickJobRow");
        verify(row !== null);
        const label = findChild(row, "passiveProgressSummary");
        compare(label.text, told);
        verify(findChild(row, "passiveProgressAction_open") !== null, "Open Full Stick Backup is offered");
    }
}
