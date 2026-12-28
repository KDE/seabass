// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "Breadcrumb.js" as Breadcrumb
import "TabWalk.js" as TabWalk

// Library Health's "Cues at 0:00" page, driven by a stand-in controller:
// every row says why it is here and points at its own cue, and what is
// staged is said beside the buttons that staged it.
TestCase {
    id: testCase
    name: "CuesAtZeroPage"
    width: 1000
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
    function init() {
        toastHost.clear();
    }

    // Bound as Main.qml binds the app's one player: nothing is read
    // from a library while it is being written (see tst_CleanupPage).
    PlaybackController {
        id: realPlayback
        writePlaces: EditSessionRegistry.writePlaces
    }

    // Only what the page and its frame (HealthCheckPage) read.
    Component {
        id: controllerComponent
        QtObject {
            property bool busy: false
            property bool writing: false
            property bool canUndo: false
            property bool stickReadOnly: false
            property int stagedIssueCount: 0
            property int stagedJunkCueCount: 0
            property int unstagedJunkCueCount: 0
            // As the real one: what Remove All would stage, and what it leaves.
            property int removeAllCueCount: unstagedJunkCueCount
            property int removeAllLeavesCueCount: 0
            property var junkCues: ListModel {}
            property string errorMessage: ""
            property string statusMessage: ""
            property string scanningFormat: ""
            property string scanPhase: ""
            property int scanCurrent: 0
            property int scanTotal: 0
            property bool scanCancellable: false
            signal scanCancelled()
            property int scanCalls: 0
            function scan(a, b, c) { scanCalls++; }
            function cancelScan() {}
            function undoLastOperation() {}
            property var removed: []
            property int removeAllCalls: 0
            property var unstaged: []
            function removeJunkCue(i) { removed.push(i); removedChanged(); }
            function removeAllJunkCues() { removeAllCalls++; }
            function unstageJunkCue(i) { unstaged.push(i); unstagedChanged(); }
        }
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

    function junkRow(model, index, role) {
        return model.data(model.index(index, 0), role);
    }

    Component {
        id: pageComponent
        CuesAtZeroPage {
            width: 980
            height: 760
            stickLabel: "TESTSTICK"
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER"
            enginePath: "/nonexistent/TESTSTICK/Engine Library"
            playbackController: realPlayback
        }
    }

    // Opened without the hub, the page scans for itself, and it shows
    // cues only: Library Health's other audits would read every file on
    // the stick for nothing it shows.
    function test_onItsOwnItScansForCuesOnly() {
        const page = createTemporaryObject(pageComponent, testCase);
        verify(page !== null, "the page must instantiate");
        compare(page.consistencyController.scanDepth, LibraryConsistencyController.CuesOnly);
        tryVerify(() => !page.consistencyController.busy, 30000, "its scan of the missing stick ends");
    }

    // Library Health's check pages share one overlay (HealthCheckPage's):
    // a counted bar through every step of the hub's check, the audits
    // included, each named under the bar.
    function test_theOverlayCountsEveryStepOfTheCheck() {
        const fake = createTemporaryObject(controllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: fake});
        const report = findChild(page, "progressReport");
        verify(report !== null, "the check page has a progress overlay");
        fake.busy = true;
        verify(report.visible, "scanning");
        const steps = [
            {format: "rekordbox", phase: "Scanning rekordbox tracks", total: 1501},
            {format: "engine", phase: "Checking cover art", total: 1564},
            {format: "engine", phase: "Counting tracks the player will analyse", total: 1},
            {format: "engine", phase: "Checking sample rates", total: 1564},
        ];
        for (const step of steps) {
            fake.scanningFormat = step.format;
            fake.scanPhase = step.phase;
            fake.scanTotal = step.total;
            fake.scanCurrent = step.total - 1;
            verify(!report.indeterminate, step.phase + ": a counted bar, not a sweeping one");
            compare(findChild(report, "unitsLabel").text, (step.total - 1) + " / " + step.total);
            compare(findChild(report, "currentItemLabel").text, step.phase, "the step is named under the bar");
        }
        fake.busy = false;
    }

    function findCrumb(item) {
        if (item === null || item === undefined) {
            return null;
        }
        if (item.middleClickable !== undefined && item.title !== undefined) {
            return item;
        }
        var kids = item.children ? item.children : [];
        for (var i = 0; i < kids.length; ++i) {
            var found = findCrumb(kids[i]);
            if (found !== null) {
                return found;
            }
        }
        return null;
    }

    // The hub's controller can go before this page does (a stick pulled
    // and its changes discarded); nothing here may read it afterwards.
    // See tst_LibraryConsistencyPage for the case this came from.
    function test_aSharedControllerThatGoesAwayIsNotReadAfterwards() {
        failOnWarning(/Cannot read property/);
        failOnWarning(/Unable to assign/);
        var controller = controllerComponent.createObject(testCase);
        var page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page.consistencyController === controller);
        controller.destroy();
        wait(50);
        verify(page.consistencyController !== null, "the page falls back to a controller of its own");
        compare(page.consistencyController.busy, false);
    }

    // Its own check and no other: the breadcrumb names it under Library
    // Health, the other checks' summaries and buttons are not here, and
    // the hub's scan is shown rather than run again. The header text and
    // the body share the page's one left line.
    function test_thePageIsThisCheckAlone() {
        var controller = createTemporaryObject(controllerComponent, testCase);
        var page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null, "the page must instantiate");
        waitForRendering(page);

        var crumb = findCrumb(page.header);
        verify(crumb !== null, "the header has a breadcrumb");
        compare(crumb.title, "Cues at 0:00");
        compare(crumb.middleLabel, "Library Health", "one level up is the hub");
        // And the stick before it, on screen, as every hub page's children do.
        compare(Breadcrumb.read(page.header).stick, "TESTSTICK");

        verify(findChild(page, "cuesAtZeroSummary") !== null, "its own check is here");
        for (const other of ["missingFilesSummary", "stagedIssuesNote", "importPromptSummary", "markImportedButton",
                             "sampleRateSummary", "fillSampleRatesButton"]) {
            compare(findChild(page, other), null, other + " belongs to another check's page");
        }
        compare(controller.scanCalls, 0, "a shared controller is not scanned again");

        // The Back button's ring is the header's edge on the page's line.
        const home = findChild(page.header, "backButton");
        const body = findChild(page, "healthCheckBody");
        verify(home !== null && body !== null);
        compare(home.mapToItem(page, 0, 0).x, body.mapToItem(page, 0, 0).x,
                "breadcrumb and body must share a left edge");
        page.destroy();
        wait(0);
    }

    function findLabelContaining(item, needle) {
        if (item.text !== undefined && typeof item.text === "string" && item.text.indexOf(needle) >= 0) {
            return item;
        }
        for (const child of item.children) {
            const found = findLabelContaining(child, needle);
            if (found !== null) {
                return found;
            }
        }
        return null;
    }

    function collectHighlights(item, out) {
        if (item.highlightCuePositionMs !== undefined) {
            out.push(item.highlightCuePositionMs);
        }
        for (const child of item.children) {
            collectHighlights(child, out);
        }
    }

    function collectReasons(item, out) {
        if (item.objectName === "junkCueReason" && item.text.length > 0) {
            out.push(item.text);
        }
        for (const child of item.children) {
            collectReasons(child, out);
        }
    }

    // The page opened from a Sync page's link says so in the
    // breadcrumb: hubLabel names the page one level up, "Library Health" by
    // default as the hub's own pages have it.
    function test_theHubLabelNamesThePageOneLevelUp() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null, "the page must instantiate");
        waitForRendering(page);
        compare(page.hubLabel, "Library Health", "the default is the hub");
        const crumb = findCrumb(page.header);
        verify(crumb !== null, "the header has a breadcrumb");
        compare(crumb.middleLabel, "Library Health", "one level up is the hub by default");
        page.hubLabel = "Sync Cue Points";
        compare(crumb.middleLabel, "Sync Cue Points", "the breadcrumb follows hubLabel");
        page.destroy();
        wait(0);
    }

    // What is staged is said beside the buttons that staged it: the note
    // counts stray cues, and missing-file repairs staged on their own page
    // are not counted here.
    function test_theStagedCuesAreCountedBesideTheirButtons() {
        var controller = createTemporaryObject(controllerComponent, testCase);
        var page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null, "the page must instantiate");
        var cues = findChild(page, "stagedJunkCuesNote");
        verify(cues !== null, "the check must have a staged note");
        compare(cues.visible, false, "nothing staged, nothing said");

        controller.stagedJunkCueCount = 29;
        compare(cues.visible, true);
        compare(cues.text, "29 staged, not saved yet");

        controller.stagedJunkCueCount = 0;
        controller.stagedIssueCount = 4;
        compare(cues.visible, false, "a staged repair is not a staged cue removal");
        page.destroy();
        wait(0);
    }

    // A "do all of it" button with everything already staged has nothing
    // behind it.
    function test_removeAllGoesQuietOnceEverythingIsStaged() {
        var controller = createTemporaryObject(controllerComponent, testCase);
        var row = {track: {title: "A track", artist: "An artist", filePath: "/nowhere/a.mp3",
                           durationMs: 0, cues: [], side: "engine", sourceId: "1", artworkPath: ""},
                   staged: false, format: "engine", positionMs: 0,
                   reason: "at the very start of the track"};
        controller.junkCues.append(row);
        controller.junkCues.append(row);
        controller.unstagedJunkCueCount = 2;
        var page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null, "the page must instantiate");
        var removeAll = findButton(page, "Remove All");
        verify(removeAll !== null, "the do-all button must be there");
        compare(removeAll.enabled, true, "with cues waiting it is live");
        controller.unstagedJunkCueCount = 0;
        compare(removeAll.enabled, false, "everything staged: nothing left to press it for");
        page.destroy();
        wait(0);
    }

    // #447: hot cues crowded into the first two seconds are not Remove
    // All's. The tooltip says they are left; with only those left it is
    // quiet and says to remove them one by one.
    function test_removeAllLeavesCrowdedHotCuesAndSaysSo() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        const row = {track: {title: "A track", artist: "An artist", filePath: "/nowhere/a.mp3",
                             durationMs: 0, cues: [], side: "engine", sourceId: "1", artworkPath: ""},
                     staged: false, format: "engine", positionMs: 0,
                     reason: "at the very start of the track"};
        controller.junkCues.append(row);
        controller.junkCues.append(row);
        controller.unstagedJunkCueCount = 2;
        controller.removeAllCueCount = 1;
        controller.removeAllLeavesCueCount = 1;
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null, "the page must instantiate");
        const removeAll = findButton(page, "Remove All");
        compare(removeAll.enabled, true);
        verify(removeAll.ToolTip.text.indexOf("every cue at 0:00") >= 0
                   && removeAll.ToolTip.text.indexOf("left to remove one by one") >= 0, removeAll.ToolTip.text);
        controller.removeAllCueCount = 0;
        compare(removeAll.enabled, false, "only crowded hot cues left: nothing for it to take");
        verify(removeAll.ToolTip.text.indexOf("remove those one by one") >= 0, removeAll.ToolTip.text);
    }

    // Remove and Remove All stage at once: nothing is asked first, since
    // a staged removal is taken back with the row's own Unstage until Save
    // writes it.
    function test_removeStagesWithoutAsking() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        const row = {track: {title: "A track", artist: "An artist", filePath: "/nowhere/a.mp3",
                             durationMs: 0, cues: [], side: "engine", sourceId: "1", artworkPath: ""},
                     staged: false, format: "engine", positionMs: 0,
                     reason: "at the very start of the track"};
        controller.junkCues.append(row);
        controller.junkCues.append(row);
        controller.unstagedJunkCueCount = 2;
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null, "the page must instantiate");
        waitForRendering(page);

        mouseClick(findButton(page, "Remove All"));
        compare(controller.removeAllCalls, 1, "Remove All staged without a question");
        const list = findChild(page, "junkCueList");
        tryVerify(() => list.itemAtIndex(1) !== null, 5000);
        const remove = findButton(list.itemAtIndex(1), "Remove");
        verify(remove !== null, "the row has its Remove");
        mouseClick(remove);
        compare(controller.removed, [1], "the row's Remove staged that row without a question");
        page.destroy();
        wait(0);
    }

    // A save that landed whole is said over the list with the countdown
    // toast, in the summary's own words, and opens no summary dialog. On a
    // copy of the fixture stick, scanned by the page's own controller.
    function test_aFinishedSaveIsSaidOverTheList() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const page = createTemporaryObject(pageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const controller = page.consistencyController;
        tryCompare(controller, "busy", false, 300000);
        verify(controller.junkCues.count > 0, "precondition: the fixture has cues that look accidental");

        mouseClick(findButton(page, "Remove All"));
        tryCompare(controller, "removeAllCueCount", 0, 5000);
        // Hot cues crowded into the first two seconds stay (#447).
        const left = controller.removeAllLeavesCueCount;
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
        verify(session.pendingCount > 0, "the removals are staged");
        const summary = saveSession(session);
        compare(summary.error, "", JSON.stringify(summary));
        verify(summary.written > 0, JSON.stringify(summary));

        const toast = toastHost;
        tryCompare(toast, "showing", true, 5000);
        compare(toast.title, summary.written + " cues removed");
        const dialog = findChild(page, "summaryDialog");
        verify(dialog === null || !dialog.visible, "no summary dialog over a save that landed whole");
        compare(controller.junkCues.count, left, "the written rows are gone from under it");
    }

    // Buttons are found by their label, the words the user reads.
    function findButton(item, text) {
        if (item === null || item === undefined) {
            return null;
        }
        if (item.text === text && item.enabled !== undefined && item.clicked !== undefined) {
            return item;
        }
        var kids = item.children ? item.children : [];
        for (var i = 0; i < kids.length; ++i) {
            var found = findButton(kids[i], text);
            if (found !== null) {
                return found;
            }
        }
        return null;
    }

    // Two checks feed the accidental-cue list now: a cue at the very
    // start of a track, and one of a crowd of hot cues inside its first
    // two seconds (#41). Every row is an offer to delete somebody's
    // cue, so each says why it is there, and the waveform highlights
    // the cue that Remove would actually take.
    //
    // Highlighting 0:00 while removing a cue at 1.188 s is the exact
    // opposite of the "unambiguous which one Remove kills" the row was
    // built for, and it is what this section did the moment a second
    // check started feeding it.
    function test_eachAccidentalCueRowSaysWhyAndPointsAtItself() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        const track = {title: "Too Little Too Late", artist: "Joris Voorn", filePath: "/nowhere/a.mp3",
                       durationMs: 300000, cues: [], side: "rekordbox", sourceId: "1", artworkPath: ""};
        controller.junkCues.append({track: track, staged: false, format: "rekordbox", positionMs: 0,
                                    reason: "at the very start of the track"});
        controller.junkCues.append({track: track, staged: false, format: "rekordbox", positionMs: 1188,
                                    reason: "one of 3 hot cues in the first two seconds, which is not a "
                                            + "pattern anyone plays"});
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null, "the page must instantiate");
        // The rows are a ListView's, made when it lays out, not when the
        // page is built.
        const list = findChild(page, "junkCueList");
        verify(list !== null);
        tryCompare(list, "count", 2);
        waitForRendering(page);

        // The section headline can no longer claim every row is at 0:00.
        const headline = findLabelContaining(page, "look accidental");
        verify(headline !== null, "the section says what it found without naming only one of the two checks");
        verify(headline.text.indexOf("0:00") < 0, "and does not describe a cue at 1.188 s as being at 0:00");

        // Both rows carry their own reason, and the two differ.
        const reasons = [];
        collectReasons(page, reasons);
        compare(reasons.length, 2, "one reason per row");
        verify(reasons[0] !== reasons[1], "the two checks do not describe their rows the same way");
        verify(reasons[1].indexOf("first two seconds") >= 0, reasons[1]);

        // And each row's waveform points at its own cue. The second row
        // removes a cue at 1.188 s; a highlight left at 0 would mark a
        // different cue than the button takes.
        // Counted by value rather than by position: the card passes the
        // property down to the waveform inside it, so each row
        // contributes it more than once and the exact depth is not what
        // this is about.
        const highlights = [];
        collectHighlights(page, highlights);
        verify(highlights.indexOf(1188) >= 0,
               "the clustered row points at its own cue, not at 0:00: " + JSON.stringify(highlights));
        verify(highlights.indexOf(0) >= 0, "and the row that really is at the start still points at 0");
        for (const value of highlights) {
            verify(value === 0 || value === 1188, "no row highlights a cue no row is about: " + value);
        }

        page.destroy();
        wait(0);
    }

    // A stand-in button created after the page, so it sits after the
    // list in the window's focus chain: Shift+Tab from it is the keyboard
    // coming into the list from below.
    Component {
        id: belowButtonComponent
        Button { objectName: "belowListButton"; text: "Below the list" }
    }

    function fakeJunkCue(i) {
        return {track: {title: "Track " + i, artist: "An artist",
                        filePath: "/nowhere/" + i + ".mp3", durationMs: 300000,
                        cues: [], side: "engine", sourceId: String(i), artworkPath: ""},
                staged: false, format: "engine", positionMs: 0,
                reason: "at the very start of the track"};
    }

    // Tab and Shift+Tab reach every row of a list longer than the page,
    // in order, with the focused control checked after every key press
    // and fully in view above the bottom margin, and at either end the
    // focus leaves the list (#268).
    function test_tabWalksEveryRowOfALongList() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            controller.junkCues.append(fakeJunkCue(i));
        }
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "junkCueList");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const expected = [];
        for (let i = 0; i < 60; ++i) {
            expected.push({row: i, name: "cardActionButton"});
            expected.push({row: i, name: "cardPlayButton"});
            expected.push({row: i, name: "ignoreButton"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.tabOut(testCase, list, 1, "Tab after the last row leaves the list");
        TabWalk.walkSequence(testCase, list, expected.slice().reverse(), -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first row leaves the list");
        page.destroy();
        wait(0);
    }

    // Coming in from outside: Tab from the control above the list lands
    // on the first row and Shift+Tab from a control below it on the last,
    // wherever the list is scrolled to (#268).
    function test_tabEntersTheListFromOutsideAtEitherEnd() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            controller.junkCues.append(fakeJunkCue(i));
        }
        controller.unstagedJunkCueCount = 60;
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "junkCueList");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const above = TabWalk.findButton(page, "Ignore All");
        verify(above !== null && above.visible && above.enabled, "the control above the list");
        const below = createTemporaryObject(belowButtonComponent, testCase, {});
        verify(below !== null);
        const firstBox = () => findChild(list.itemAtIndex(0), "cardActionButton");
        const lastBox = () => findChild(list.itemAtIndex(59), "ignoreButton");

        list.positionViewAtBeginning();
        tryVerify(() => list.atYBeginning, 2000, "the list at the top");
        TabWalk.enterFromAbove(testCase, list, above, () => firstBox());
        TabWalk.enterFromBelow(testCase, list, below, () => lastBox());

        list.positionViewAtIndex(list.count - 1, ListView.End);
        tryVerify(() => list.contentY > 0, 2000, "the list scrolled to the end");
        TabWalk.enterFromAbove(testCase, list, above, () => firstBox());
        TabWalk.enterFromBelow(testCase, list, below, () => lastBox());

        page.destroy();
        wait(0);
    }

    // Rendered with a finding on it, and saved to look at when
    // SEABASS_SCREENSHOT_DIR is set.
    function test_rendersWithAFinding() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        const track = {title: "Too Little Too Late", artist: "Joris Voorn", filePath: "/nowhere/a.mp3",
                       durationMs: 300000, cues: [{kind: "memory", positionMs: 0, index: -1}],
                       side: "rekordbox", sourceId: "1", artworkPath: ""};
        controller.junkCues.append({track: track, staged: false, format: "rekordbox", positionMs: 0,
                                    reason: "at the very start of the track"});
        controller.junkCues.append({track: track, staged: true, format: "rekordbox", positionMs: 1188,
                                    reason: "one of 3 hot cues in the first two seconds, which is not a "
                                            + "pattern anyone plays"});
        controller.stagedJunkCueCount = 1;
        controller.unstagedJunkCueCount = 1;
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        waitForRendering(page);
        tryCompare(findChild(page, "junkCueList"), "count", 2);
        if (screenshotDir) {
            grabImage(page).save(screenshotDir + "/CuesAtZeroPage.png");
        }
        page.destroy();
        wait(0);
    }
}
