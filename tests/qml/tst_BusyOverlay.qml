// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// BusyOverlay's Cancel button: present only for a cancellable (read-only)
// operation, and it asks the page to cancel rather than doing anything
// itself.
TestCase {
    id: testCase
    name: "BusyOverlay"
    width: 600
    height: 400
    visible: true
    when: windowShown

    Component {
        id: overlayComponent
        BusyOverlay { width: 600; height: 400 }
    }

    Component {
        id: spyComponent
        SignalSpy {}
    }

    function findCancelButton(item) {
        if (item.objectName === "cancelButton") return item;
        for (var i = 0; i < item.children.length; ++i) {
            var found = findCancelButton(item.children[i]);
            if (found) return found;
        }
        return null;
    }

    function test_notCancellableHidesTheButton() {
        var overlay = createTemporaryObject(overlayComponent, testCase, {busy: true, label: "Scanning..."});
        verify(overlay !== null);
        waitForRendering(overlay);
        var button = findCancelButton(overlay);
        verify(button !== null);
        compare(button.visible, false);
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

    function yIn(overlay, item) {
        return item.mapToItem(overlay, 0, 0).y;
    }

    // #118: the remaining time comes in after ten seconds. It used to be a
    // line of its own under Cancel, in a column centred on the page, so
    // its arrival pushed the title, the bar and the button all up. It sits
    // beside Cancel now, on a line that is there from the start, and
    // nothing above it moves; nor does the button.
    // Runs the overlay's estimator on its own clock: from `fromMs`, one
    // step every `stepMs`, `steps` times, starting at `done`.
    function stepAlong(overlay, fromMs, done, steps, stepMs) {
        overlay.estimate.clockMs = fromMs;
        for (let i = 1; i <= steps; ++i) {
            overlay.estimate.clockMs = fromMs + i * stepMs;
            overlay.current = done + i;
        }
    }

    function test_theTimeLeftIsHonest() {
        const overlay = createTemporaryObject(overlayComponent, testCase,
                                              {busy: true, current: 0, total: 100, phase: "read",
                                               label: "Reading..."});
        verify(overlay !== null);
        // Three quick steps in the first two seconds say nothing yet.
        stepAlong(overlay, 0, 0, 3, 600);
        compare(overlay.etaText, "", "nothing in the first five seconds");
        // A step a second for ten seconds: about 90 seconds left, worded
        // the way the transfer pages word it.
        stepAlong(overlay, 1800, 3, 10, 1000);
        compare(overlay.etaText, "about 90 seconds remaining");

        // A new phase starts from nothing, even with the same total.
        overlay.phase = "write";
        compare(overlay.etaText, "", "a new phase starts again");
        stepAlong(overlay, 11800, 13, 3, 400);
        compare(overlay.etaText, "", "and waits five seconds again");
        stepAlong(overlay, 13000, 16, 20, 4000);
        verify(overlay.etaText.indexOf("minutes remaining") > 0,
               "the slow phase has its own pace: " + overlay.etaText);

        // A step that hangs: unknown, not a guess growing without end.
        overlay.estimate.clockMs = 13000 + 20 * 4000 + 60000;
        compare(overlay.etaText, "", "a hanging step says nothing");
        // The hang says nothing about the steps after it: the pace starts
        // again from the first step after it, four seconds a step, 59 left.
        overlay.current = 37;
        compare(overlay.etaText, "", "the first step after the hang starts again");
        stepAlong(overlay, 13000 + 20 * 4000 + 60000, 37, 4, 4000);
        compare(overlay.etaText, "about 4 minutes remaining", "the pace after the hang, not with it");

        // Done, or no longer busy: nothing.
        overlay.current = 100;
        compare(overlay.etaText, "", "nothing left, nothing said");
        overlay.current = 50;
        overlay.busy = false;
        compare(overlay.etaText, "");
    }

    function test_theRemainingTimeMovesNothing_data() {
        return [
            {tag: "cancellable", cancellable: true},
            {tag: "not cancellable", cancellable: false},
        ];
    }

    function test_theRemainingTimeMovesNothing(row) {
        const overlay = createTemporaryObject(overlayComponent, testCase,
                                              {busy: true, cancellable: row.cancellable, current: 3, total: 10,
                                               label: "Scanning..."});
        verify(overlay !== null);
        waitForRendering(overlay);
        compare(overlay.etaText, "", "no estimate at the start");
        const title = findWhere(overlay, (item) => item.text === "Scanning..." && item.visible);
        const bar = findChild(overlay, "progressTrack");
        const button = findCancelButton(overlay);
        verify(title !== null && bar !== null && button !== null);
        const titleY = yIn(overlay, title);
        const barY = yIn(overlay, bar);
        const buttonY = yIn(overlay, button);

        // A step every four seconds for twenty seconds: an estimate.
        stepAlong(overlay, 0, 3, 5, 4000);
        verify(overlay.etaText.length > 0, "an estimate after twenty seconds");
        const eta = findWhere(overlay, (item) => item.visible && item.text === overlay.etaText);
        verify(eta !== null, "the remaining time is shown");
        waitForPolish(overlay);
        waitForRendering(overlay);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(overlay).save(screenshotDir + "/busy-overlay-remaining-"
                                    + (row.cancellable ? "cancellable" : "not-cancellable") + ".png");
        }

        compare(yIn(overlay, title), titleY, "the title stays put");
        compare(yIn(overlay, bar), barY, "the bar stays put");
        if (row.cancellable) {
            compare(yIn(overlay, button), buttonY, "the Cancel line stays put");
            // On Cancel's line, to its left, and not under it.
            const etaTop = yIn(overlay, eta);
            verify(etaTop < buttonY + button.height && etaTop + eta.height > buttonY,
                   "the remaining time shares Cancel's line: " + etaTop + " vs " + buttonY);
            verify(eta.mapToItem(overlay, eta.width, 0).x <= button.mapToItem(overlay, 0, 0).x,
                   "and sits left of the button");
        }
    }

    // A page with a tall header over its content area, the overlay over
    // the content area only, and something clickable under the overlay.
    Component {
        id: pageComponent
        Item {
            width: 600
            height: 400
            property alias overlay: overlayItem
            property alias under: underArea
            property alias keyTaker: keyTakerItem
            Rectangle {
                id: header
                width: parent.width
                height: 120
                color: "transparent"
                // Something on the page that holds the keyboard.
                Item {
                    id: keyTakerItem
                    width: 40
                    height: 20
                }
            }
            Item {
                anchors.top: header.bottom
                anchors.bottom: parent.bottom
                width: parent.width
                MouseArea {
                    id: underArea
                    anchors.fill: parent
                    property int clicks: 0
                    onClicked: ++clicks
                }
                BusyOverlay {
                    id: overlayItem
                    anchors.fill: parent
                    busy: true
                    current: 3
                    total: 10
                    label: "Syncing with the rekordbox export..."
                }
            }
        }
    }

    // The column the title and the report sit in.
    function columnOf(overlay) {
        return findChild(overlay, "progressReport").parent;
    }

    function columnRect(overlay) {
        const column = columnOf(overlay);
        return column.mapToItem(null, 0, 0, column.width, column.height);
    }

    // The area a toast keeps clear of for the column, in the window, as
    // ConfirmationToast reads it: the ProgressAreas entry's own x, y and
    // size mapped through its parents.
    function reportedColumnArea(overlay) {
        const column = columnOf(overlay);
        const areas = ProgressAreas.items.filter((area) => area === column);
        compare(areas.length, 1, "the column is one of the areas a toast keeps clear of");
        const area = areas[0];
        return area.mapToItem(null, 0, 0, area.width, area.height);
    }

    // Snapped geometry, equal to within a pixel.
    function near(actual, expected, message) {
        verify(Math.abs(actual - expected) <= 1, message + ": " + actual + ", expected " + expected);
    }

    // Centred on the window, not on the content area under a tall header,
    // where it sat in the lower part of the window. Dragged by the scrim
    // it moves, and ProgressAreas follows it there; busy again, it is
    // centred again.
    function test_theColumnIsCentredOnTheWindowAndMovable() {
        const page = createTemporaryObject(pageComponent, testCase);
        const overlay = page.overlay;
        verify(waitForPolish(testCase.Window.window));
        waitForRendering(overlay);
        const column = columnOf(overlay);
        verify(column !== null);
        let r = columnRect(overlay);
        const windowHeight = testCase.Window.window.height;
        verify(Math.abs(r.y + r.height / 2 - windowHeight / 2) <= 1,
               "centred on the window's middle: " + (r.y + r.height / 2) + " of " + windowHeight);
        verify(Math.abs(r.x + r.width / 2 - testCase.Window.window.width / 2) <= 1, "and across it");
        verify(r.y >= overlay.mapToItem(null, 0, 0).y, "inside the overlay");

        // A drag from the empty scrim moves the column by the distance,
        // and the area a toast keeps clear of moves with it.
        const start = r;
        const startArea = reportedColumnArea(overlay);
        mouseDrag(overlay, 20, overlay.height - 60, 60, 40);
        verify(waitForPolish(testCase.Window.window));
        r = columnRect(overlay);
        near(r.x - start.x, 60, "dragged across the scrim, the column moves across");
        near(r.y - start.y, 40, "and down");
        const movedArea = reportedColumnArea(overlay);
        near(movedArea.x, startArea.x + 60, "the area a toast keeps clear of is where the column was dragged to");
        near(movedArea.y, startArea.y + 40, "down as well");
        near(movedArea.width, startArea.width, "and as wide");

        // Never out of the overlay: not over the header.
        mouseDrag(overlay, 20, overlay.height - 20, 0, -1000);
        verify(waitForPolish(testCase.Window.window));
        near(columnRect(overlay).y, overlay.mapToItem(null, 0, 0).y, "it stops at the overlay's top");

        // The next busy spell starts centred again.
        overlay.busy = false;
        overlay.busy = true;
        verify(waitForPolish(testCase.Window.window));
        r = columnRect(overlay);
        verify(Math.abs(r.y + r.height / 2 - windowHeight / 2) <= 1, "busy again, centred again: " + r.y);
        near(r.x, start.x, "and across");
    }

    // An overlay over the right part of the window only: the column is
    // centred on the window's middle where that keeps it inside the
    // overlay, and kept inside the overlay where it does not.
    Component {
        id: offsetPageComponent
        Item {
            width: 600
            height: 400
            property real overlayX: 0
            property alias overlay: offsetOverlay
            BusyOverlay {
                id: offsetOverlay
                x: parent.overlayX
                width: parent.width - parent.overlayX
                height: parent.height
                busy: true
                current: 3
                total: 10
                label: "Working..."
            }
        }
    }

    function test_theColumnIsCentredAcrossTheWindowInsideTheOverlay_data() {
        return [
            // A 420 wide column, centred at 300, is 90 to 510: inside 50 to 600.
            {tag: "room to centre on the window", overlayX: 50, centred: true},
            // A 236 wide column, centred at 300, would start at 182: left of 300.
            {tag: "over the right half", overlayX: 300, centred: false},
        ];
    }

    function test_theColumnIsCentredAcrossTheWindowInsideTheOverlay(row) {
        const page = createTemporaryObject(offsetPageComponent, testCase, {overlayX: row.overlayX});
        const overlay = page.overlay;
        verify(waitForPolish(testCase.Window.window));
        waitForRendering(overlay);
        const r = columnRect(overlay);
        const windowMiddle = testCase.Window.window.width / 2;
        const overlayLeft = overlay.mapToItem(null, 0, 0).x;
        const overlayRight = overlayLeft + overlay.width;
        verify(r.x >= overlayLeft - 1 && r.x + r.width <= overlayRight + 1,
               "inside the overlay: " + r.x + " to " + (r.x + r.width) + " in " + overlayLeft + " to " + overlayRight);
        if (row.centred) {
            near(r.x + r.width / 2, windowMiddle, "centred on the window's middle, not the overlay's");
            verify(Math.abs(r.x + r.width / 2 - (overlayLeft + overlayRight) / 2) > 1,
                   "which is not the overlay's middle");
        } else {
            near(r.x, overlayLeft, "as near the window's middle as the overlay allows: at its left edge");
        }
    }

    // The scrim still swallows clicks for what is under it.
    function test_theScrimSwallowsClicks() {
        const page = createTemporaryObject(pageComponent, testCase);
        verify(waitForPolish(testCase.Window.window));
        mouseClick(page.overlay, 20, page.overlay.height - 20);
        compare(page.under.clicks, 0, "a click on the scrim does not reach what is under it");
        page.overlay.busy = false;
        mouseClick(page.under, 20, page.under.height - 20);
        compare(page.under.clicks, 1, "with the overlay gone, the same click does");
    }

    // The title and the report's numbers can be selected.
    function test_theTextsAreSelectable() {
        const page = createTemporaryObject(pageComponent, testCase);
        verify(waitForPolish(testCase.Window.window));
        const title = findChild(page.overlay, "busyOverlayTitle");
        verify(title !== null);
        compare(title.selectByMouse, true);
        compare(findChild(page.overlay, "unitsLabel").selectByMouse, true);
        compare(findChild(page.overlay, "currentItemLabel").selectByMouse, true);
        compare(findChild(page.overlay, "remainingLabel").selectByMouse, true);
        mouseDrag(title, 2, title.height / 2, title.width - 4, 0);
        verify(title.selectedText.length > 0, "a drag across the title selects it");
    }

    // A press on the title gives it the focus, for Ctrl+C. When the
    // overlay stops being busy, the item that had the focus before has it
    // again, not the hidden title.
    function test_theFocusComesBackWhenTheOverlayHides() {
        const page = createTemporaryObject(pageComponent, testCase);
        verify(waitForPolish(testCase.Window.window));
        page.overlay.busy = false;
        page.keyTaker.forceActiveFocus();
        verify(page.keyTaker.activeFocus, "the page's item has the focus");
        page.overlay.busy = true;
        verify(waitForPolish(testCase.Window.window));
        waitForRendering(page.overlay);

        const title = findChild(page.overlay, "busyOverlayTitle");
        mouseDrag(title, 2, title.height / 2, title.width - 4, 0);
        verify(title.selectedText.length > 0, "a drag across the title selects it");
        verify(title.activeFocus, "and gives it the focus");

        page.overlay.busy = false;
        verify(page.keyTaker.activeFocus, "the page's item has the focus again once the overlay hides");
    }

    // A report that changes the counts but not the item it is on keeps a
    // selection made in the item's line.
    function test_aSelectionSurvivesAReportOnTheSameItem() {
        const overlay = createTemporaryObject(overlayComponent, testCase,
                                              {busy: true, current: 3, total: 10,
                                               currentItem: "Kelp - Late Set.mp3"});
        verify(waitForPolish(testCase.Window.window));
        waitForRendering(overlay);
        const line = findChild(overlay, "currentItemLabel");
        verify(line !== null && line.visible);
        mouseDrag(line, 2, line.height / 2, line.width / 2, 0);
        const selected = line.selectedText;
        verify(selected.length > 0, "a drag selects part of the line");
        overlay.current = 4;
        overlay.currentItem = "Kelp - Late Set.mp3";
        compare(findChild(overlay, "unitsLabel").text, "4 / 10", "the counts moved on");
        compare(line.selectedText, selected, "the selection in the item's line stays");
    }

    function test_cancellableShowsTheButtonAndRequestsCancel() {
        var overlay = createTemporaryObject(overlayComponent, testCase,
                                            {busy: true, cancellable: true, current: 3, total: 10});
        verify(overlay !== null);
        waitForRendering(overlay);
        var button = findCancelButton(overlay);
        verify(button !== null);
        compare(button.visible, true);
        var spy = createTemporaryObject(spyComponent, testCase, {target: overlay, signalName: "cancelRequested"});
        button.clicked();
        compare(spy.count, 1);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(overlay).save(screenshotDir + "/busy-overlay-cancel.png");
        }
    }

    // The overlays that say not to remove the stick and offer Cancel
    // (Pending Deletions, Recordings, Create Engine Library): the button
    // is under that text, however it wraps.
    Component {
        id: warningOverlayComponent
        BusyOverlay {
            height: 380
            busy: true
            current: 3
            total: 40
            unitName: "recordings"
            currentItem: "Contents/" + "A very long folder name/".repeat(8) + "Title.mp3"
            label: "Deleting recordings. Do not remove your USB stick."
            cancellable: true
        }
    }
    function test_cancelIsUnderTheWarning_data() {
        return [{tag: "wide", width: 600}, {tag: "narrow", width: 260}];
    }
    function test_cancelIsUnderTheWarning(row) {
        const overlay = createTemporaryObject(warningOverlayComponent, testCase, {width: row.width});
        waitForPolish(testCase.Window.window);
        const bottomOf = (item) => item.mapToItem(overlay, 0, item.height).y;
        const cancel = findChild(overlay, "cancelButton");
        verify(cancel.mapToItem(overlay, 0, 0).y >= bottomOf(findChild(overlay, "busyOverlayTitle")));
        verify(bottomOf(cancel) <= overlay.height, "inside the overlay");
    }
}
