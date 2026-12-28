// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "TabWalk.js" as TabWalk
import "Breadcrumb.js" as Breadcrumb

// Clean Up Stray Cues: the floating save button says what this page's
// save does.
//
// The page stages one kind of change and nothing else, so "Save" told
// the user less than it could -- the button is the moment a stack of
// stray cues stops being a list and gets written to the stick.
//
// Paths point nowhere on purpose, the same as tst_PagesCompile: the page
// must build without a stick, and the label is not a property of one.
TestCase {
    id: testCase
    name: "JunkCuePage"
    width: 900
    height: 700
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

    AppSettingsController { id: realAppSettings }
    // Bound as Main.qml binds the app's one player: nothing is read
    // from a library while it is being written (see tst_CleanupPage).
    PlaybackController {
        id: realPlayback
        writePlaces: EditSessionRegistry.writePlaces
    }

    Component {
        id: pageComponent
        JunkCuePage {
            width: 880
            height: 660
            stickLabel: "TESTSTICK"
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER"
            enginePath: "/nonexistent/TESTSTICK/Engine Library"
            appSettingsController: realAppSettings
        }
    }

    function test_theSaveButtonSaysCleanUp() {
        var page = createTemporaryObject(pageComponent, testCase);
        verify(page !== null, "the page must instantiate");
        var overlay = findChild(page, "saveOverlay");
        verify(overlay, "the standard save overlay must exist");
        compare(overlay.label, "Clean Up", "the save button says what this page's save does");
    }

    // tests/qml/ -> tests/fixtures/anonymized_library, the committed
    // real-scale library (about 1,400 tracks, 214 cues the scan lists).
    // A local path, not a URL (see tst_SettingsPage.qml for why the naive
    // strip is wrong).
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    // The page on a real stick, so the controller behind it runs its real
    // scan. Paths are handed in at creation, per copy.
    Component {
        id: stickPageComponent
        JunkCuePage {
            width: 880
            height: 660
            stickLabel: "TESTSTICK"
            rekordboxPath: ""
            enginePath: ""
            appSettingsController: realAppSettings
            playbackController: realPlayback
        }
    }

    function openOnAFreshCopy() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        return createTemporaryObject(stickPageComponent, testCase,
                                     {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
    }

    // The scan runs off the UI thread, behind the same overlay Duplicates
    // and Library Health put over theirs. It used to announce itself with
    // a spinner in the header's corner only.
    //
    // The first check is the one that says "not on this thread": the page
    // is complete, scan() has been called and has returned, and the scan
    // is still running. A scan done on the UI thread would be over, its
    // result applied, before the page ever existed to look at.
    function test_theScanRunsBehindAnOverlayAndTheWindowKeepsDrawing() {
        // A 10 ms timer on the UI thread. How long it ever goes without
        // firing is how long the window went without drawing.
        let ticks = 0;
        let lastTick = Date.now();
        let longestGap = 0;
        const ticker = createTemporaryQmlObject("import QtQuick; Timer { interval: 10; repeat: true; running: true }",
                                                testCase);
        ticker.triggered.connect(() => {
            const now = Date.now();
            longestGap = Math.max(longestGap, now - lastTick);
            lastTick = now;
            ticks++;
        });

        const page = openOnAFreshCopy();
        verify(page !== null, "the page must instantiate");
        const overlay = findChild(page, "junkCueBusyOverlay");
        verify(overlay !== null, "the page has a scan overlay");
        verify(overlay.visible, "the scan is still running once the page is up, behind the overlay");
        verify(overlay.label.indexOf("Looking for stray cues") === 0, "the overlay says what it is doing: "
               + overlay.label);
        verify(overlay.cancellable, "a read-only scan can be stopped");
        compare(findChild(page, "junkCueNoneFound").visible, false, "no verdict while scanning");
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/JunkCuePage-scanning.png");
        }

        const ticksAtStart = ticks;
        const scanStart = Date.now();
        lastTick = scanStart;
        longestGap = 0;
        tryVerify(() => !overlay.visible, 180000, "the scan finishes");
        const scanMs = Date.now() - scanStart;
        verify(ticks - ticksAtStart >= 3, "the UI thread kept turning while the scan ran: "
               + (ticks - ticksAtStart) + " ticks");
        // Reading a catalog on this thread stalls it for most of the scan;
        // merging a finished catalog's rows into the list is the longest
        // it may stall now (about 0.1 s here, measured).
        verify(longestGap < scanMs / 2, "the UI thread stalled for " + longestGap + " ms of a " + scanMs
               + " ms scan");

        // And its result arrived: the fixture's cues, the whole library,
        // no hedge.
        const summary = findChild(page, "junkCueSummary");
        verify(summary !== null && summary.visible, "the result reaches the page");
        verify(summary.text.indexOf("across the whole library") > 0, summary.text);
        verify(summary.text.indexOf("so far") < 0, "a finished scan is not called incomplete: " + summary.text);
        // The fixture has hot cues crowded into the first two seconds, so
        // not every row is a cue at 0:00 (#447).
        verify(summary.text.indexOf("look accidental") > 0 && summary.text.indexOf("0:00") < 0, summary.text);
        compare(findChild(page, "junkCueScanStopped").visible, false);
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/JunkCuePage-scanned.png");
        }
    }

    // Only what the page reads, and a scan that goes where the test says.
    Component {
        id: fakeControllerComponent
        QtObject {
            property bool busy: false
            property bool writing: false
            property bool canUndo: false
            property bool scanCancellable: true
            property int scanCurrent: 0
            property int scanTotal: 0
            property string scanningFormat: ""
            property string scanPhase: ""
            property int unstagedJunkCueCount: 0
            // As the real one: what Remove All would stage, and what it leaves.
            property int removeAllCueCount: unstagedJunkCueCount
            property int removeAllLeavesCueCount: 0
            property var junkCues: ListModel {}
            property var playlistNames: []
            property var playlistTrackCounts: ({})
            property bool playlistRefused: false
            property string errorMessage: ""
            property string statusMessage: ""
            signal scanCancelled()
            function scan(a, b, c) {}
            function cancelScan() {}
            function removeJunkCue(i) {}
            function removeAllJunkCues() {}
            function unstageJunkCue(i) {}
            function ignoreJunkCue(i) {}
            function ignoreAllJunkCues() {}
            function undoLastOperation() {}
        }
    }

    // Every step of the scan shows a counted bar and says which step it
    // is. The steps the page used to sit through (the audits it no longer
    // runs) never reported at all, so the bar swept for minutes and the
    // page looked hung; the catalog reads it keeps each report a total.
    function test_theOverlayCountsEveryStepAndNamesIt() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {controllerForTesting: fake});
        verify(page.consistencyController === fake, "precondition: the page reads the stand-in");
        const overlay = findChild(page, "junkCueBusyOverlay");
        const report = findChild(overlay, "progressReport");
        fake.busy = true;
        verify(overlay.visible, "scanning");
        const steps = [
            {format: "rekordbox", phase: "Scanning rekordbox tracks", total: 1501},
            {format: "rekordbox", phase: "Reading rekordbox cues", total: 1161},
            {format: "engine", phase: "Scanning Engine tracks", total: 1564},
            {format: "onelibrary", phase: "Reading OneLibrary", total: 1644},
        ];
        for (const step of steps) {
            fake.scanningFormat = step.format;
            fake.scanPhase = step.phase;
            fake.scanTotal = step.total;
            fake.scanCurrent = Math.floor(step.total / 3);
            verify(!report.indeterminate, step.phase + ": a counted bar, not a sweeping one");
            compare(findChild(report, "unitsLabel").text, Math.floor(step.total / 3) + " / " + step.total + " tracks");
            compare(findChild(report, "currentItemLabel").text, step.phase, "the step is named under the bar");
            verify(overlay.label.indexOf(page.formatLabel(step.format)) > 0, "and the catalog above it: "
                   + overlay.label);
        }
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/JunkCuePage-counted-step.png");
        }
        fake.busy = false;
        verify(!overlay.visible);
    }

    Component {
        id: fullControllerComponent
        LibraryConsistencyController {}
    }

    // The stray-cue page reads cues and nothing else. It used to run
    // Library Health's whole scan per catalog: the playlist
    // comparison, the cover-art, analysis and sample-rate audits, and a stat of
    // every track's file. On a full USB stick the sample-rate audit alone
    // (one audio file opened per Engine row without a rate) held the
    // overlay up for minutes, for results this page never shows.
    //
    // The same library through Library Health's depth first, on its own
    // copy so neither scan is answered from the other's catalog cache: it
    // shows each check that the page skips does find something here, so
    // the page's zeroes below are the checks not running, not a library
    // with nothing to find.
    function test_theStrayCueScanReadsCuesAndNothingElse() {
        const fullStick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(fullStick.length > 0, "the fixture must copy");
        const full = createTemporaryObject(fullControllerComponent, testCase);
        compare(full.scanDepth, LibraryConsistencyController.Full, "a controller scans fully unless told otherwise");
        const fullStart = Date.now();
        full.scan(fullStick + "/PIONEER", fullStick + "/Engine Library", "");
        verify(full.busy, "scanning");
        tryVerify(() => !full.busy, 300000, "the full scan finishes");
        const fullMs = Date.now() - fullStart;
        compare(full.errorMessage, "", "the full scan read everything");
        verify(full.issues.count > 0, "precondition: the fixture has no audio, so every row is a missing file");
        verify(full.artworkTracksWithArt > 0, "precondition: the cover-art audit finds art here");
        verify(full.analysisLibraryPresent, "precondition: the analysis audit finds the Engine library");
        verify(full.playlistsChecked, "precondition: the playlist comparison runs on this stick");
        verify(full.junkCues.count > 0, "precondition: the fixture has stray cues");

        const page = openOnAFreshCopy();
        const controller = page.consistencyController;
        compare(controller.scanDepth, LibraryConsistencyController.CuesOnly, "the page asks for cues only");
        const cuesStart = Date.now();
        const overlay = findChild(page, "junkCueBusyOverlay");
        tryVerify(() => !overlay.visible, 300000, "the page's scan finishes");
        const cuesMs = Date.now() - cuesStart;
        compare(controller.errorMessage, "", "the page's scan read everything");

        compare(controller.junkCues.count, full.junkCues.count, "the same stray cues either way");
        compare(controller.playlistNames, full.playlistNames, "and the same playlists for the picker");
        compare(controller.issues.count, 0, "no file presence check");
        compare(controller.artworkTracksWithArt, 0, "no cover-art audit");
        compare(controller.artworkError, "", "no cover-art audit");
        compare(controller.analysisLibraryPresent, false, "no analysis audit");
        compare(controller.sampleRateMissingCount, 0, "no sample-rate audit");
        compare(controller.sampleRateError, "", "no sample-rate audit");
        compare(controller.playlistsChecked, false, "no playlist comparison");
        console.log("stray-cue scan on the committed fixture (local disk): full " + fullMs + " ms, cues only "
                    + cuesMs + " ms");
    }

    // The depth is part of what was asked. A scan for the same paths is
    // answered by the one already running (tst_StagedScanRequests), but a
    // cues-only scan does not answer a request for the whole check: it
    // would leave Library Health's checks never run and read as clean.
    function test_aFullScanIsNotAnsweredByACuesOnlyOne() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const controller = createTemporaryObject(fullControllerComponent, testCase);
        controller.scanDepth = LibraryConsistencyController.CuesOnly;
        controller.scan(stick + "/PIONEER", stick + "/Engine Library", "");
        verify(controller.busy, "precondition: the cues-only scan is still running");
        controller.scanDepth = LibraryConsistencyController.Full;
        controller.scan(stick + "/PIONEER", stick + "/Engine Library", "");
        tryVerify(() => !controller.busy, 300000, "the scan finishes");
        verify(controller.issues.count > 0, "the full check ran after all");
        verify(controller.playlistsChecked, "every part of it");
    }

    // Stopped from the overlay, the page stays and says the list is not
    // the whole answer. Above all it must not say "No cues look
    // accidental" about a library it never finished reading.
    function test_aStoppedScanSaysSoRatherThanNone() {
        const page = openOnAFreshCopy();
        const overlay = findChild(page, "junkCueBusyOverlay");
        verify(overlay.visible, "scanning");
        overlay.cancelRequested();
        tryVerify(() => !overlay.visible, 180000, "the scan stops");
        verify(findChild(page, "junkCueScanStopped").visible, "the page says the scan was stopped");
        compare(findChild(page, "junkCueNoneFound").visible, false, "a stopped scan found nothing, it did not find none");
        const summary = findChild(page, "junkCueSummary");
        if (summary.visible) {
            verify(summary.text.indexOf("so far") > 0, "a partial count says it is partial: " + summary.text);
        }
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/JunkCuePage-stopped.png");
        }
    }

    // A stick that cannot be read (here: never there; in life, pulled
    // mid-scan) is an error on the page and no count at all.
    function test_aScanThatCouldNotReadTheStickDoesNotSayNone() {
        const page = createTemporaryObject(pageComponent, testCase);
        const overlay = findChild(page, "junkCueBusyOverlay");
        tryVerify(() => !overlay.visible, 30000, "the scan ends");
        compare(findChild(page, "junkCueNoneFound").visible, false,
                "an unreadable stick is not a stick without stray cues");
    }

    // A playlist that may be any of several is refused, and nothing is
    // checked (#324): the summary must not count what it did not look for.
    function test_aRefusedPlaylistIsNotCounted() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {controllerForTesting: fake});
        const summary = findChild(page, "junkCueSummary");
        page.selectedPlaylistName = "Odd/Kid";
        fake.busy = true;
        fake.errorMessage = "Two playlists on this stick read \"Odd/Kid\"";
        fake.playlistRefused = true;
        fake.busy = false;
        compare(summary.text, "Nothing was checked");
        // Another failure keeps the count, and says it is not the whole.
        fake.busy = true;
        fake.playlistRefused = false;
        fake.busy = false;
        verify(summary.text.endsWith("(so far: not every catalog was read)"), summary.text);
    }

    // A playlist the failed scan did not list is not a playlist the
    // library lacks: the catalog that holds it may be the one that could
    // not be read. The pick stays, and the page does not turn round and
    // rescan the whole library on a stick that just failed.
    function test_aFailedScanKeepsThePickedPlaylist() {
        const page = createTemporaryObject(pageComponent, testCase);
        const overlay = findChild(page, "junkCueBusyOverlay");
        tryVerify(() => !overlay.visible, 30000, "the first scan ends");
        let scansStarted = 0;
        overlay.visibleChanged.connect(() => { if (overlay.visible) scansStarted++; });

        page.selectedPlaylistName = "Only On The Unreadable Catalog";
        page.rescan();
        tryVerify(() => !overlay.visible, 30000, "the playlist's scan ends");
        verify(page.scanFailed, "precondition: the scan failed, it was not stopped");
        compare(page.scanStopped, false);
        wait(200);  // past the Qt.callLater that checks for a missing playlist
        compare(page.selectedPlaylistName, "Only On The Unreadable Catalog", "the user's pick survives a failed scan");
        compare(scansStarted, 1, "no whole-library rescan after the failure");
    }

    // Leaving while the scan runs destroys the page and its controller
    // under a task still reading the stick. Nothing may reach the page
    // afterwards, and the next page on the same stick scans as normal.
    function test_leavingMidScanLeavesNothingBehind() {
        failOnWarning(/TypeError|Cannot read property|Unable to assign/);
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        const props = {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"};
        const first = stickPageComponent.createObject(testCase, props);
        verify(findChild(first, "junkCueBusyOverlay").visible, "scanning");
        first.destroy();
        wait(200);

        const second = createTemporaryObject(stickPageComponent, testCase, props);
        const overlay = findChild(second, "junkCueBusyOverlay");
        tryVerify(() => !overlay.visible, 180000, "the next page's scan finishes");
        verify(findChild(second, "junkCueSummary").visible, "and shows what it found");
    }

    // The page as the app shows it: inside a StackView, `levelsBelow`
    // pages up from the bottom (1 = pushed from Home, 2 = from a hub on
    // top of Home). The breadcrumb reads the stack's depth to decide
    // whether its middle segment is a link, so a page on its own cannot
    // show that.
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

    function saveCrumbShot(page, name) {
        if (screenshotDir && screenshotDir.length > 0) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/crumb-" + name + ".png");
        }
    }

    // From Maintain's card on the home, and from Sync Cue Points' stray-cue link.
    function test_breadcrumb_data() {
        return [
            {tag: "maintain", props: {}, below: 1, middle: "", link: false},
            {tag: "sync", props: {hubLabel: "Sync Cue Points"}, below: 2, middle: "Sync Cue Points", link: true},
        ];
    }

    function test_breadcrumb(data) {
        const page = pushOnStack(data.below, data.props);
        waitForRendering(page);
        const crumb = Breadcrumb.read(page);
        compare(crumb.stick, "TESTSTICK");
        compare(crumb.middle, data.middle);
        compare(crumb.middleIsLink, data.link);
        compare(crumb.title, "Clean Up Stray Cues");
        saveCrumbShot(page, "junk-cues-" + data.tag);
    }

    // One row is one cue, one change is one track: the change strips every
    // stray cue the track carries and staging marks every row of it. After
    // the save every row of the track has to go too. Only the first went,
    // so a track with two stray cues kept one row listed, unstaged, with
    // its cue already off the stick: the list Sebastian saw still full
    // after Save on 2026-10-17 (TESTSHARK, 409 cues, 132 tracks with two).
    Component {
        id: cuesOnlyControllerComponent
        LibraryConsistencyController { scanDepth: LibraryConsistencyController.CuesOnly }
    }
    Component {
        id: addCueComponent
        AddCueController {}
    }
    readonly property int junkFormatRole: Qt.UserRole + 1
    readonly property int junkTrackRole: Qt.UserRole + 4
    function junkRow(model, i, role) {
        return model.data(model.index(i, 0), role);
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
    function test_everyRowOfATrackGoesWhenItsCuesAreWritten() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const rb = stick + "/PIONEER";
        const eng = stick + "/Engine Library";
        // A rekordbox track the fixture lists with one stray cue gets a
        // second one through Add Cue, saved and settled before the page.
        const before = createTemporaryObject(cuesOnlyControllerComponent, testCase);
        before.scan(rb, eng, "");
        tryVerify(() => !before.busy, 300000, "the first scan finishes");
        let planted = null;
        for (let i = 0; i < before.junkCues.count && planted === null; ++i) {
            if (junkRow(before.junkCues, i, testCase.junkFormatRole) === "rekordbox") {
                planted = junkRow(before.junkCues, i, testCase.junkTrackRole);
            }
        }
        verify(planted !== null, "precondition: a rekordbox track with a stray cue");
        const adder = createTemporaryObject(addCueComponent, testCase);
        adder.addCue("rekordbox", rb, planted.sourceId, 450, "memory", 0, "", "", false, 0, planted.title);
        compare(adder.errorMessage, "");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(rb));
        compare(session.pendingCount, 1, "the second cue is staged");
        const plantedSave = saveSession(session);
        compare(plantedSave.error, "", JSON.stringify(plantedSave));

        const page = createTemporaryObject(stickPageComponent, testCase, {rekordboxPath: rb, enginePath: eng});
        const controller = page.consistencyController;
        const overlay = findChild(page, "junkCueBusyOverlay");
        tryVerify(() => !overlay.visible, 300000, "the page's scan finishes");
        compare(controller.errorMessage, "");
        const rows = controller.junkCues.count;
        const tracks = controller.junkCues.trackCount();
        verify(rows > tracks, "precondition: a track with two stray cues (" + rows + " rows on " + tracks + " tracks)");
        let plantedRows = 0;
        for (let i = 0; i < rows; ++i) {
            if (junkRow(controller.junkCues, i, testCase.junkFormatRole) === "rekordbox"
                && junkRow(controller.junkCues, i, testCase.junkTrackRole).sourceId === planted.sourceId) {
                ++plantedRows;
            }
        }
        compare(plantedRows, 2, "the planted track has two rows");

        // Hot cues crowded into the first two seconds stay (#447).
        const left = controller.removeAllLeavesCueCount;
        controller.removeAllJunkCues();
        verify(controller.statusMessage.indexOf("Staged removing " + (rows - left) + " stray cue") === 0,
               controller.statusMessage);
        const summary = saveSession(session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(controller.junkCues.count, left, "every row of every staged track goes with the save");
        // And the stick agrees.
        controller.scan(rb, eng, "");
        tryVerify(() => !controller.busy, 300000, "the second scan finishes");
        compare(controller.errorMessage, "");
        compare(controller.junkCues.count, left, "nothing else left on the stick either");
    }

    // #447: Stage Removing All takes the cues at 0:00 its tooltip names,
    // and leaves a track with hot cues crowded into its first two seconds
    // (a guess) whole in the list, says how many cues it left, and a tick
    // still stages that track.
    readonly property int junkReasonRole: Qt.UserRole + 6
    function test_removeAllLeavesClusteredHotCues() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const rb = stick + "/PIONEER";
        const eng = stick + "/Engine Library";
        // Three hot cues between 1.2 and 1.8 s on a rekordbox track the
        // fixture lists with a cue at 0:00, saved before the page opens.
        const before = createTemporaryObject(cuesOnlyControllerComponent, testCase);
        before.scan(rb, eng, "");
        tryVerify(() => !before.busy, 300000, "the first scan finishes");
        let planted = null;
        for (let i = 0; i < before.junkCues.count && planted === null; ++i) {
            if (junkRow(before.junkCues, i, testCase.junkFormatRole) === "rekordbox") {
                planted = junkRow(before.junkCues, i, testCase.junkTrackRole);
            }
        }
        verify(planted !== null, "precondition: a rekordbox track with a stray cue");
        const taken = planted.cues.filter((cue) => cue.kind === "hot").map((cue) => cue.hotCueNumber);
        const free = [1, 2, 3, 4, 5, 6, 7, 8].filter((pad) => taken.indexOf(pad) < 0);
        verify(free.length >= 3, "precondition: three free pads, taken " + JSON.stringify(taken));
        const adder = createTemporaryObject(addCueComponent, testCase);
        for (let i = 0; i < 3; ++i) {
            adder.addCue("rekordbox", rb, planted.sourceId, 1200 + 300 * i, "hot", free[i], "", "", false, 0,
                         planted.title);
            compare(adder.errorMessage, "");
        }
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(rb));
        const plantedSave = saveSession(session);
        compare(plantedSave.error, "", JSON.stringify(plantedSave));

        const page = createTemporaryObject(stickPageComponent, testCase, {rekordboxPath: rb, enginePath: eng});
        const controller = page.consistencyController;
        const overlay = findChild(page, "junkCueBusyOverlay");
        tryVerify(() => !overlay.visible, 300000, "the page's scan finishes");
        compare(controller.errorMessage, "");
        const rows = controller.junkCues.count;
        // Every row of an audio file with a clustered row, in any library,
        // and the planted track's own rows.
        const trackOf = (i) => junkRow(controller.junkCues, i, testCase.junkFormatRole) + ":"
                               + junkRow(controller.junkCues, i, testCase.junkTrackRole).sourceId;
        const fileOf = (i) => junkRow(controller.junkCues, i, testCase.junkTrackRole).filePath;
        const clusteredFiles = {};
        for (let i = 0; i < rows; ++i) {
            if (junkRow(controller.junkCues, i, testCase.junkReasonRole).indexOf("first two seconds") >= 0) {
                clusteredFiles[fileOf(i)] = true;
            }
        }
        const plantedKey = "rekordbox:" + planted.sourceId;
        verify(clusteredFiles[planted.filePath] === true, "precondition: the planted cues are listed as crowded");
        let leftRows = [];
        let plantedRows = [];
        let plantedFileRows = 0;
        for (let i = 0; i < rows; ++i) {
            if (clusteredFiles[fileOf(i)] === true) {
                leftRows.push(i);
            }
            if (trackOf(i) === plantedKey) {
                plantedRows.push(i);
            }
            if (fileOf(i) === planted.filePath) {
                ++plantedFileRows;
            }
        }
        verify(plantedRows.length >= 4, "precondition: the cue at 0:00 and three crowded ones, got " + plantedRows.length);
        verify(rows > leftRows.length, "precondition: tracks with cues at 0:00 alone too");
        compare(controller.removeAllLeavesCueCount, leftRows.length);
        compare(controller.removeAllCueCount, rows - leftRows.length);
        const stageAll = findChild(page, "stageAllButton");
        compare(stageAll.enabled, true);
        verify(stageAll.ToolTip.text.indexOf("left to stage one by one") >= 0, stageAll.ToolTip.text);

        controller.removeAllJunkCues();
        compare(controller.stagedJunkCueCount, rows - leftRows.length, "every cue of the other tracks is staged");
        for (const i of leftRows) {
            compare(junkRow(controller.junkCues, i, testCase.junkStagedRole), false, "row " + i + " is left");
        }
        verify(controller.statusMessage.indexOf("Staged removing " + (rows - leftRows.length) + " stray cue(s)") === 0,
               controller.statusMessage);
        verify(controller.statusMessage.indexOf(" " + leftRows.length + " cues on ") > 0
                   && controller.statusMessage.indexOf("are left in the list, to stage one by one.") > 0,
               controller.statusMessage);
        compare(controller.removeAllCueCount, 0);
        compare(controller.removeAllLeavesCueCount, leftRows.length);
        compare(stageAll.enabled, false, "nothing left that it takes");
        verify(stageAll.ToolTip.text.indexOf("stage those one by one") >= 0, stageAll.ToolTip.text);

        // The planted track's tick says it takes the crowded cues too.
        const plantedTick = findChild(rowItem(page, plantedRows[0]), "rowStageCheck");
        verify(plantedTick.ToolTip.text.indexOf("crowded into its first two seconds") > 0, plantedTick.ToolTip.text);
        // Picked by hand, the planted track goes, every row of it.
        controller.removeJunkCue(plantedRows[plantedRows.length - 1]);
        for (const i of plantedRows) {
            compare(junkRow(controller.junkCues, i, testCase.junkStagedRole), true, "row " + i + " staged by hand");
        }
        compare(controller.removeAllLeavesCueCount, leftRows.length - plantedRows.length);
        const summary = saveSession(session);
        compare(summary.error, "", JSON.stringify(summary));
        controller.scan(rb, eng, "");
        tryVerify(() => !controller.busy, 300000, "the second scan finishes");
        // The planted track's rekordbox change writes OneLibrary's list too.
        compare(controller.junkCues.count, leftRows.length - plantedFileRows,
                "what is left on the stick is what Stage Removing All left and no tick took");
    }

    // The page on a copy of the fixture, its scan done.
    function openScanned() {
        const page = openOnAFreshCopy();
        const overlay = findChild(page, "junkCueBusyOverlay");
        tryVerify(() => !overlay.visible, 300000, "the page's scan finishes");
        compare(page.consistencyController.errorMessage, "");
        verify(page.consistencyController.junkCues.count > 0, "precondition: the fixture has stray cues");
        return page;
    }
    readonly property int junkStagedRole: Qt.UserRole + 5
    function rowItem(page, i) {
        const list = findChild(page, "junkCueListView");
        list.positionViewAtIndex(i, ListView.Beginning);
        tryVerify(() => list.itemAtIndex(i) !== null, 5000, "row " + i + " is built");
        return list.itemAtIndex(i);
    }
    function unstageEveryRow(controller) {
        for (let i = 0; i < controller.junkCues.count; ++i) {
            if (junkRow(controller.junkCues, i, testCase.junkStagedRole) === true) {
                controller.unstageJunkCue(i);
            }
        }
        compare(controller.stagedJunkCueCount, 0);
    }

    // Every row says which cue it is, to the millisecond: a track with a
    // memory cue at 0:00 and a hot cue at 0:00.450 has two rows alike in
    // every other column, and the tick on either stages both.
    function test_everyRowNamesItsCue() {
        const page = openScanned();
        const controller = page.consistencyController;
        const rows = controller.junkCues.count;
        const byTrack = {};
        for (let i = 0; i < rows; ++i) {
            const row = rowItem(page, i);
            const which = findChild(row, "junkCueWhich").text;
            verify(/^(Memory cue|Hot cue [1-8]) at \d+:\d\d\.\d{3}$/.test(which), "row " + i + ": " + which);
            const key = row.format + ":" + row.track.sourceId;
            byTrack[key] = (byTrack[key] || []).concat([which]);
        }
        const twins = Object.keys(byTrack).filter((key) => byTrack[key].length > 1);
        verify(twins.length > 0, "precondition: the fixture has a track with two stray cues");
        for (const key of twins) {
            const labels = byTrack[key];
            compare(new Set(labels).size, labels.length, key + " rows tell apart: " + labels.join(" / "));
        }
    }

    // A track's rows sit together: the first carries the tick, cover and
    // key, the ones after it are continuation rows with none of their
    // own, and the first row's tick stages them all.
    function test_aTracksRowsSitTogetherUnderOneTick() {
        const page = openScanned();
        const controller = page.consistencyController;
        const rows = controller.junkCues.count;
        let firstTwin = -1;
        const seen = {};
        for (let i = 0; i < rows; ++i) {
            const t = junkRow(controller.junkCues, i, testCase.junkTrackRole);
            const key = junkRow(controller.junkCues, i, testCase.junkFormatRole) + ":" + t.sourceId;
            if (seen[key] !== undefined) {
                compare(seen[key], i - 1, key + ": its rows sit together");
                if (firstTwin < 0) {
                    firstTwin = i - 1;
                }
            }
            seen[key] = i;
        }
        verify(firstTwin >= 0, "precondition: a track with two stray cues");
        // The first row brought into view and ticked before the second is
        // looked at: rowItem scrolls the row it is asked for to the top,
        // which would put the first one out of reach of the click.
        const first = rowItem(page, firstTwin);
        compare(first.firstOfTrack, true);
        mouseClick(findChild(first, "rowStageCheck"));
        tryCompare(first, "staged", true, 5000, "the first row's tick stages it");
        const second = rowItem(page, firstTwin + 1);
        compare(second.firstOfTrack, false);
        compare(second.staged, true, "the first row's tick stages the track, so its other row too");
        compare(findChild(second, "rowStageCheck").checked, true);
        compare(findChild(second, "rowStageCheck").enabled, false, "no tick of its own");
        compare(findChild(second, "rowCell_artwork").visible, false, "no cover of its own");
        unstageEveryRow(controller);
    }

    // A row's tick and Stage Removing All stage at once: nothing is asked
    // first, the row reads Staged as the tick lands, and unticking takes it
    // back. The rows used to carry a Remove button, which read as all or
    // nothing next to Stage Removing All; a tick says a few can be picked.
    function test_aTickStagesWithoutAsking() {
        const page = openScanned();
        const controller = page.consistencyController;
        const row = rowItem(page, 0);
        const tick = findChild(row, "rowStageCheck");
        compare(tick.checked, false);
        mouseClick(tick);
        compare(row.staged, true, "staged as the tick lands");
        compare(tick.checked, true);
        verify(controller.stagedJunkCueCount >= 1);
        mouseClick(tick);
        compare(row.staged, false, "and taken back out");
        compare(tick.checked, false);
        compare(controller.stagedJunkCueCount, 0);

        mouseClick(findChild(page, "stageAllButton"));
        compare(controller.removeAllCueCount, 0, "every row it takes staged, nothing asked");
        tryCompare(tick, "checked", true, 5000, "the tick follows Stage Removing All");
        verify(controller.statusMessage.indexOf("Staged removing") === 0, controller.statusMessage);
        unstageEveryRow(controller);
        tryCompare(tick, "checked", false, 5000, "and follows the unstaging too");
    }

    // A Clean Up that wrote everything it staged is said over the list,
    // in the summary's own words, and opens no summary dialog.
    function test_aFinishedCleanUpIsSaidOverTheList() {
        const page = openScanned();
        const controller = page.consistencyController;
        mouseClick(findChild(page, "stageAllButton"));
        compare(controller.removeAllCueCount, 0);
        // Hot cues crowded into the first two seconds stay (#447).
        const left = controller.removeAllLeavesCueCount;
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(page.rekordboxPath));
        const summary = saveSession(session);
        compare(summary.error, "", JSON.stringify(summary));
        verify(summary.written > 0, JSON.stringify(summary));
        const toast = toastHost;
        tryCompare(toast, "showing", true);
        compare(toast.title, summary.written + " cues removed");
        const dialog = findChild(page, "summaryDialog");
        verify(dialog === null || !dialog.visible, "no summary dialog over a save that landed whole");
        compare(controller.junkCues.count, left, "the written rows are gone from under it");
    }

    // #78: the page that saved offers the save's undo. One row cleaned
    // up, the button shows; pressed, the cue is back on the stick and
    // the rescan lists it again.
    function test_aCleanUpIsUndoneFromThisPage() {
        const page = openScanned();
        const controller = page.consistencyController;
        const before = controller.junkCues.count;
        const undo = findChild(page.header, "undoLastSaveButton");
        verify(undo !== null, "the page has an Undo Last Save button");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(page.rekordboxPath));
        compare(undo.visible, session.canUndo, "the button is the session's undo");

        mouseClick(findChild(rowItem(page, 0), "rowStageCheck"));
        verify(controller.stagedJunkCueCount >= 1, "precondition: one row staged");
        const saved = saveSession(session);
        compare(saved.error, "", JSON.stringify(saved));
        verify(saved.written > 0, JSON.stringify(saved));
        tryVerify(() => !controller.busy, 300000, "the save's rescan finishes");
        verify(controller.junkCues.count < before, "precondition: the saved row is gone");
        tryCompare(undo, "visible", true, 5000, "the save is offered for undo here");
        verify(undo.enabled);
        // The save's progress is modal, and a style's exit transition keeps
        // it over the page for a moment: the press goes in once it is gone.
        tryVerify(() => !findChild(page, "writeProgressDialog").visible, 10000, "the save's progress is gone");

        let undone = null;
        const done = (result) => { undone = result; };
        session.saveFinished.connect(done);
        mouseClick(undo);
        tryVerify(() => undone !== null, 300000, "the press ran the undo");
        session.saveFinished.disconnect(done);
        compare(undone.error, "", JSON.stringify(undone));
        tryVerify(() => !controller.busy, 300000, "the undo's rescan finishes");
        compare(controller.junkCues.count, before, "the cue is back");
        tryCompare(undo, "visible", false, 5000, "and there is nothing left to undo");
    }

    // #357: Clean Up saves as the other saving pages do. The press goes
    // through the page's own save button, the save's progress is the
    // shared modal dialog (not a save in the background), and its first
    // step is the undo copy, before the cues are removed.
    function test_aCleanUpShowsTheUndoCopyInTheSaveProgress() {
        const page = openScanned();
        const controller = page.consistencyController;
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(page.rekordboxPath));
        const dialog = findChild(page, "writeProgressDialog");
        verify(dialog !== null, "the page has the shared save progress");
        mouseClick(findChild(rowItem(page, 0), "rowStageCheck"));
        verify(controller.stagedJunkCueCount >= 1, "precondition: one row staged");

        const labels = [];
        let shownWhileWriting = false;
        const seen = () => {
            if (session.writing && session.writeLabel.length > 0) {
                labels.push(session.writeLabel);
                shownWhileWriting = shownWhileWriting || dialog.visible;
            }
        };
        let saved = null;
        const done = (result) => { saved = result; };
        session.writeProgressChanged.connect(seen);
        session.saveFinished.connect(done);
        const button = findChild(findChild(page, "saveOverlay"), "saveButton");
        tryVerify(() => button.visible && button.enabled, 5000, "Clean Up is offered");
        mouseClick(button);
        tryVerify(() => saved !== null, 300000, "the save finishes");
        session.writeProgressChanged.disconnect(seen);
        session.saveFinished.disconnect(done);
        compare(saved.error, "", JSON.stringify(saved));
        verify(saved.written > 0, JSON.stringify(saved));

        // The summary says so: writingPassively is cleared before
        // saveFinished, so it would read false either way.
        compare(saved.passive, false, "not a save in the background");
        verify(shownWhileWriting, "the save's progress showed while it wrote: " + JSON.stringify(labels));
        const firstCopy = labels.findIndex(l => l.startsWith("Saving an undo copy"));
        verify(firstCopy >= 0, "the undo copy is named in the progress: " + JSON.stringify(labels));
        // "Preparing" opens every save; anything after it that is not the
        // undo copy is a change being written.
        const firstOther = labels.findIndex(l => l !== "Preparing" && !l.startsWith("Saving an undo copy"));
        verify(firstOther < 0 || firstCopy < firstOther,
               "the undo copy comes before the cues are removed: " + JSON.stringify(labels));
        tryVerify(() => !controller.busy, 300000, "the save's rescan finishes");
    }

    // A stray cue's row on a track with a file, and the row's delegate.
    function playableRow(page) {
        const controller = page.consistencyController;
        for (let i = 0; i < controller.junkCues.count; ++i) {
            const t = junkRow(controller.junkCues, i, testCase.junkTrackRole);
            if ((t.filePath || "").length > 0 && (t.streamingSource || "").length === 0) {
                return {index: i, track: t, item: rowItem(page, i)};
            }
        }
        verify(false, "precondition: a stray cue on a track with a file");
        return null;
    }

    // A track with no file to play: the key on its cover is disabled and
    // the cover says why (#133).
    function test_aCoverWithoutAFileSaysWhy() {
        realPlayback.stop();
        const page = openScanned();
        const r = playableRow(page);
        r.item.track = Object.assign({}, r.track, {filePath: ""});
        const cover = findChild(r.item, "rowCell_artwork");
        const key = findChild(r.item, "rowPlayButton");
        mouseMove(cover, cover.width / 2, cover.height / 2);
        tryCompare(key, "visible", true);
        compare(key.enabled, false, "nothing to play");
        tryVerify(() => cover.ToolTip.visible, 2000, "the cover says why");
        compare(cover.ToolTip.text, "No audio file on the stick for this track");
        mouseClick(key);
        wait(100);
        compare(realPlayback.hasTrack, false, "and nothing is loaded");
    }

    // The same track of another library (the same id under another path)
    // is not this row's: neither the row nor its cover take it as playing.
    function test_anotherLibrarysCopyIsNotThisRow() {
        const page = openScanned();
        const r = playableRow(page);
        realPlayback.load(r.item.format, "/elsewhere/PIONEER", r.track.sourceId, r.track.filePath, r.track.title,
                          r.track.artist, "", [], "", false);
        compare(realPlayback.currentSourceId, r.track.sourceId);
        compare(r.item.isPlaying, false, "not drawn as the track playing");
        compare(findChild(r.item, "rowCell_artwork").isCurrentTrack, false, "and its key would load its own copy");
        realPlayback.stop();
    }

    // Its other library's side shown by the player: still this row's track,
    // so the row stays marked and its key pauses rather than loads (#397).
    function test_aRowStaysMarkedWhileTheOtherSideIsShown() {
        const page = openScanned();
        const r = playableRow(page);
        const format = r.item.format;
        const other = format === "engine" ? "rekordbox" : "engine";
        // The audio has to be there for a switch; the row goes by the id.
        const aFile = Qt.resolvedUrl("../fixtures/beat-click/beats-A-notag-44100.mp3").toString()
            .replace("file://", "").replace(/^\/([A-Za-z]:)/, "$1");
        realPlayback.load(format, page.pathForFormat(format), r.track.sourceId, aFile, r.track.title,
                          r.track.artist, "", [], "", false);
        compare(r.item.isPlaying, true);
        verify(realPlayback.switchSide(other, "/other/library", "another-id", aFile, r.track.title,
                                       r.track.artist, "", []), "the same file");
        compare(realPlayback.currentSourceId, "another-id");
        compare(r.item.isPlaying, true, "still the track playing");
        compare(findChild(r.item, "rowCell_artwork").isCurrentTrack, true, "and its key pauses it");
        realPlayback.stop();
        compare(r.item.isPlaying, false);
    }

    // A track without a tempo shows one hyphen, never two, as in Browse.
    function test_aMissingTempoShowsAHyphen() {
        const item = rowItem(openScanned(), 0);
        const cell = findChild(item, "rowCell_bpm");
        const track = item.track;
        item.track = Object.assign({}, track, {bpm: 128});
        compare(cell.text, "128");
        item.track = Object.assign({}, track, {bpm: 0});
        verify(cell.text.indexOf("--") < 0, cell.text);
        compare(cell.text, "-");
    }

    // A row is drawn as Browse draws one: the cover, which plays the track
    // while the row is hovered and stays while it is the track playing, and
    // the key beside the title.
    function test_aRowPlaysFromItsCover() {
        const page = openScanned();
        const controller = page.consistencyController;
        let index = -1;
        let track = null;
        for (let i = 0; i < controller.junkCues.count && index < 0; ++i) {
            const t = junkRow(controller.junkCues, i, testCase.junkTrackRole);
            if ((t.filePath || "").length > 0 && (t.streamingSource || "").length === 0) {
                index = i;
                track = t;
            }
        }
        verify(index >= 0, "precondition: a stray cue on a track with a file");
        const item = rowItem(page, index);
        verify(findChild(item, "rowArtwork") !== null, "the cover");
        verify(findChild(item, "rowCell_key") !== null, "the key badge");
        const play = findChild(item, "rowPlayButton");
        const cover = findChild(item, "rowCell_artwork");
        mouseMove(page, 1, 1);
        compare(play.visible, false, "hidden until the cover is hovered");
        mouseMove(item, item.width / 2, item.height / 2);
        wait(50);
        compare(play.visible, false, "the pointer on the row, off the cover, shows no key (Browse shows none)");
        mouseMove(cover, cover.width / 2, cover.height / 2);
        tryCompare(play, "visible", true);
        mouseClick(play);
        tryCompare(realPlayback, "currentSourceId", track.sourceId);
        compare(realPlayback.currentFormat, item.format);
        mouseMove(page, 1, 1);
        verify(play.visible, "shown while it is the track playing");
        tryCompare(item, "isPlaying", true);
        // The playing row's waveform behind its text has no ruler lane:
        // the row is taller than a lane needs, but a lane and its numbers
        // there would sit behind the title (#104).
        const backdrop = findChild(item, "rowBackdropWaveform");
        verify(backdrop !== null, "the playing row's backdrop");
        verify(backdrop.height >= Theme.beatRulerMinimumViewHeight, "tall enough for a lane: " + backdrop.height);
        // Handed marks, as a track with a grid hands them (the fixture's
        // may have none): still no lane.
        backdrop.trackDurationMs = 60000;
        backdrop.beatsSelected = true;
        backdrop.beatData = [{timeMs: 1000, downbeat: true, strong: true, bar: 1}];
        verify(backdrop.beatTicks.length > 0);
        compare(backdrop.gridStyle, "lines");
        compare(backdrop.rulerHeight, 0, "no lane");
        realPlayback.pause();
    }

    // A stand-in button created after the page, so it sits after the
    // list in the window's focus chain: Shift+Tab from it is the keyboard
    // coming into the list from below.
    Component {
        id: belowButtonComponent
        Button { objectName: "belowListButton"; text: "Below the list" }
    }

    function fakeJunkRow(i, firstOfTrack) {
        return {format: "engine", title: "Track " + i, artist: "An artist",
                track: {title: "Track " + i, artist: "An artist", filePath: "/nowhere/" + i + ".mp3",
                        durationMs: 300000, cues: [], sourceId: String(i), artworkPath: "",
                        key: "", bpm: 120},
                staged: false, reason: "at the very start of the track", positionMs: 0,
                cueLabel: "Memory cue", firstOfTrack: firstOfTrack};
    }

    // Tab and Shift+Tab reach every row of a list longer than the page,
    // in order, with the focused control checked after every key press
    // and fully in view above the bottom margin, and at either end the
    // focus leaves the list (#268).
    function test_tabWalksEveryRowOfALongList() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.junkCues.append(fakeJunkRow(i, true));
        }
        const page = createTemporaryObject(pageComponent, testCase, {controllerForTesting: fake});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "junkCueListView");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const expected = [];
        for (let i = 0; i < 60; ++i) {
            expected.push({row: i, name: "rowStageCheck"});
            expected.push({row: i, name: "rowIgnoreButton"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.tabOut(testCase, list, 1, "Tab after the last row leaves the list");
        TabWalk.walkSequence(testCase, list, expected.slice().reverse(), -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first row leaves the list");
        page.destroy();
        wait(0);
    }

    // Continuation rows (a track's further stray cues) have their tick
    // and cover hidden and disabled: only their Ignore button is walked
    // (#268).
    function test_tabWalksContinuationRowsMixedIn() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 30; ++i) {
            fake.junkCues.append(fakeJunkRow(i, true));
            fake.junkCues.append(fakeJunkRow(i, false));
        }
        const page = createTemporaryObject(pageComponent, testCase, {controllerForTesting: fake});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "junkCueListView");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const expected = [];
        for (let i = 0; i < 60; ++i) {
            if (i % 2 === 0) {
                expected.push({row: i, name: "rowStageCheck"});
            }
            expected.push({row: i, name: "rowIgnoreButton"});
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
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.junkCues.append(fakeJunkRow(i, true));
        }
        fake.unstagedJunkCueCount = 60;
        const page = createTemporaryObject(pageComponent, testCase, {controllerForTesting: fake});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "junkCueListView");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const above = TabWalk.findButton(page, "Ignore All");
        verify(above !== null && above.visible && above.enabled, "the control above the list");
        const below = createTemporaryObject(belowButtonComponent, testCase, {});
        verify(below !== null);
        const firstBox = () => findChild(list.itemAtIndex(0), "rowStageCheck");
        const lastBox = () => findChild(list.itemAtIndex(59), "rowIgnoreButton");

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
}
