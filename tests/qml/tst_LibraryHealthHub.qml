// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtTest
import SeabassGui
import "Breadcrumb.js" as Breadcrumb

// The Library Health hub: one card per check, each saying what it found in
// a sentence. Drives HealthCheckCard directly -- the hub itself needs a
// real LibraryConsistencyController, which needs a library on disk -- so
// what is covered here is the part that decides what the user reads.
TestCase {
    id: testCase
    name: "LibraryHealthHub"
    width: 800
    height: 600
    visible: true
    when: windowShown

    Component {
        id: cardComponent
        HealthCheckCard {}
    }

    // The hub page itself. Pointed at a stick that is not there, the same
    // way tst_PagesCompile does it: nothing scans, but the page still
    // builds and lays out, which is all the margin check needs.
    // The page requires a playback controller; the real one, unpointed at
    // any stick, the way tst_PagesCompile builds its pages.
    PlaybackController { id: realPlayback }

    Component {
        id: pageComponent
        LibraryHealthHubPage {
            playbackController: realPlayback
            stickLabel: "TESTSTICK"
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER"
            enginePath: "/nonexistent/TESTSTICK/Engine Library"
        }
    }

    readonly property string fixtureEngineRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library/engine").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }
    property string uncheckedLibrary: ""

    Component {
        id: uncheckedPageComponent
        LibraryHealthHubPage {
            playbackController: realPlayback
            stickLabel: "UNCHECKED"
            rekordboxPath: ""
            enginePath: testCase.uncheckedLibrary
        }
    }

    function findByObjectName(item, name) {
        if (!item) return null;
        if (item.objectName === name) return item;
        var kids = item.children ? item.children : [];
        for (var i = 0; i < kids.length; ++i) {
            var found = findByObjectName(kids[i], name);
            if (found) return found;
        }
        return null;
    }

    // Rows waiting for a choice between copies are counted as that, not
    // as having no healthy copy (#449).
    function test_rowsWaitingForACopyAreCounted() {
        const page = createTemporaryObject(pageComponent, testCase);
        const gone = " tracks point at a file that is no longer on the stick.";
        const why = " a copy chosen, because more than one could replace the missing file.";
        compare(page.brokenSentence(3, 0, 3), "3" + gone + " 3 need" + why);
        compare(page.brokenSentence(5, 2, 2), "5" + gone
            + " 2 of them have a healthy copy elsewhere in the same catalog and can be repaired automatically."
            + " 2 need" + why + " 1 other needs a decision.");
        compare(page.brokenSentence(2, 0, 0), "2" + gone
            + " None of them can be repaired automatically, so each needs a decision.");
        tryCompare(page.consistencyController, "busy", false);
    }

    // A file whose name the library spells with an accent stored another way
    // may be there: never called missing or gone (#501).
    function test_anAccentStoredAnotherWayIsNotMissing() {
        const page = createTemporaryObject(pageComponent, testCase);
        const one = page.otherAccentSentence(1, 1, 0);
        verify(one.includes("one track's file") && one.includes("so a player may not find it.")
               && one.endsWith("Seabass can put it right."), one);
        const none = page.otherAccentSentence(1, 0, 0);
        verify(none.endsWith("Seabass can't put this one right. Review names says what helps."), none);
        const some = page.otherAccentSentence(3, 2, 1);
        verify(some.includes("3 tracks' files") && some.endsWith("Seabass can put 2 of them right."), some);
        const settled = page.otherAccentSentence(2, 0, 2);
        verify(settled.startsWith("DeviceLibrary spells") && !settled.includes("Seabass can't"), settled);
        verify(!/[\u2013\u2014]|--/.test(one + none + some + settled), "no dashes on screen");
        verify(!findByObjectName(page, "accentNamesCard").visible, "with no such name there is no card");
        tryCompare(page.consistencyController, "busy", false);
    }

    // A file a Mac cannot open, or cannot tell from another, is named with
    // why and never called missing (#477).
    function test_aNameInDoubtIsNotMissing() {
        const page = createTemporaryObject(pageComponent, testCase);
        const one = page.namesInDoubtSentence(["/stick/Contents/a.mp3: this Mac cannot open it"]);
        compare(one, "One file is left as it is, with its tracks. /stick/Contents/a.mp3: this Mac cannot open it.");
        const two = page.namesInDoubtSentence(["/stick/Contents/a.mp3: this Mac cannot open it", "/stick/Contents/b.mp3: x"]);
        compare(two, "2 files are left as they are, with their tracks. The first: "
                + "/stick/Contents/a.mp3: this Mac cannot open it.");
        tryCompare(page.consistencyController, "busy", false);
    }

    // The repair takes the stick away and brings it back on purpose, and
    // the window asks the page in front whether that is expected before it
    // says "USB stick removed" -- a scary message to get for the middle of
    // a job the user just pressed for. The repair below finds no device
    // behind this made-up path and gives up straight away, which is all
    // this needs: the flag has to be up for as long as it runs.
    function test_theStickIsNotAnnouncedAsGoneWhileItIsBeingRepaired() {
        var page = createTemporaryObject(pageComponent, testCase);
        tryCompare(page.consistencyController, "busy", false);
        compare(page.stickAwayExpected, false);
        page.consistencyController.repairStickFilesystem();
        // Set before the worker starts and nothing can run a queued slot
        // inside this call, so this is the state during the repair.
        compare(page.stickAwayExpected, true);
        tryCompare(page.consistencyController, "repairingFilesystem", false);
        compare(page.stickAwayExpected, false);
    }

    // A stick known to be worn out that takes writes at the moment (#364):
    // the card says so and offers the backup, not a check with nothing to
    // repair.
    function test_aWornStickIsSaidAndItsBackupOffered() {
        controllerFixture.makeSticksWorn();
        const page = createTemporaryObject(pageComponent, testCase);
        tryCompare(page.consistencyController, "stickTrouble", "worn");
        controllerFixture.restoreStickTrouble();
        const card = findChild(page, "stickFilesystemCard");
        compare(card.failed, true);
        compare(card.actionLabel, "Back Up");
        verify(card.summary.startsWith("This stick is probably worn out. Don't take it to a gig"), card.summary);
        verify(!/[\u2013\u2014]|--/.test(card.summary), "no dashes on screen");
        const spy = createTemporaryObject(backupSpyComponent, testCase, {target: page});
        card.actionRequested();
        compare(spy.count, 1);
    }

    Component {
        id: backupSpyComponent
        SignalSpy { signalName: "backupRequested" }
    }

    // Nor can the page be left while the repair runs: it cannot be
    // stopped, the controller would wait for it with the window frozen,
    // and the page is where it says how it went. Same synchronous window
    // as above.
    function test_backWaitsForTheFilesystemRepair() {
        const page = createTemporaryObject(pageComponent, testCase);
        tryCompare(page.consistencyController, "busy", false);
        const home = findChild(page, "homeCrumb");
        verify(home !== null, "the breadcrumb is on the page");
        compare(home.enabled, true);
        page.consistencyController.repairStickFilesystem();
        compare(home.enabled, false, "Back is disabled while the stick is being repaired");
        tryCompare(page.consistencyController, "repairingFilesystem", false);
        compare(home.enabled, true);
    }

    SignalSpy {
        id: repairFinishedSpy
        signalName: "filesystemRepairFinished"
    }

    // A repair that THROWS says why. The result was taken without asking
    // for the exception, which hands back a default result -- not
    // repaired, not declined, no message -- so the page showed an empty
    // error and the user was told nothing. Every other result in the
    // controller was taken with it; this one was not.
    function test_aRepairThatThrowsSaysWhy() {
        var page = createTemporaryObject(pageComponent, testCase);
        var controller = page.consistencyController;
        tryCompare(controller, "busy", false);
        controllerFixture.makeFilesystemRepairThrow("the repair helper stopped responding");
        repairFinishedSpy.clear();
        repairFinishedSpy.target = controller;
        controller.repairStickFilesystem();
        repairFinishedSpy.wait(5000);
        controllerFixture.restoreFilesystemRepair();
        compare(repairFinishedSpy.count, 1);
        const repaired = repairFinishedSpy.signalArguments[0][0];
        const declined = repairFinishedSpy.signalArguments[0][1];
        const message = repairFinishedSpy.signalArguments[0][2];
        compare(repaired, false);
        compare(declined, false, "a crash is not the user saying no");
        verify(message.indexOf("the repair helper stopped responding") !== -1,
               "the reason reaches the page, got: '" + message + "'");
        verify(controller.errorMessage.indexOf("the repair helper stopped responding") !== -1,
               "and is shown as the error, got: '" + controller.errorMessage + "'");
    }

    SignalSpy {
        id: lockRefusedSpy
        signalName: "lockRefused"
    }

    // The stick this pageComponent is pointed at, as the registry names
    // it: the repair takes its hold on that id.
    readonly property string pageLibraryId: EditSessionRegistry.libraryIdForPath("/nonexistent/TESTSTICK")

    // The library whose direct-write hold a test has taken
    // (tryEnterDirectWrite), so cleanup() releases it even when the test
    // fails half way and would otherwise leave the stick held for every
    // later test.
    property string heldDirectWriteLibrary: ""

    // Check and Repair takes the stick's edit lock like every other direct
    // write (#250): while another task of this window holds the stick, no
    // repair starts. Without the hold the repair would run beside it.
    function test_aRepairDoesNotStartWhileAnotherTaskHoldsTheStick() {
        var page = createTemporaryObject(pageComponent, testCase);
        var controller = page.consistencyController;
        tryCompare(controller, "busy", false);
        verify(pageLibraryId.length > 0, "the page's stick has a library id");
        verify(EditSessionRegistry.tryEnterDirectWrite(pageLibraryId, "TESTSTICK"),
               "the other task takes the stick");
        testCase.heldDirectWriteLibrary = pageLibraryId;
        // The stand-in goes in before the first press, so a press that
        // gets past the refusal never reaches the real repair either.
        controllerFixture.makeFilesystemRepairSucceedWhenFinished();
        repairFinishedSpy.clear();
        repairFinishedSpy.target = controller;
        controller.repairStickFilesystem();
        compare(controller.repairingFilesystem, false,
                "the repair does not start beside another task's hold");
        compare(repairFinishedSpy.count, 0, "and never reports an outcome");
        EditSessionRegistry.leaveDirectWrite(pageLibraryId);
        testCase.heldDirectWriteLibrary = "";
        // Once the other task is done, the same press goes ahead.
        controller.repairStickFilesystem();
        compare(controller.repairingFilesystem, true);
        controllerFixture.finishFilesystemRepair();
        tryCompare(controller, "repairingFilesystem", false);
        controllerFixture.restoreFilesystemRepair();
    }

    // The other direction of the same lock: while the repair runs, no
    // other direct write starts on the stick, and the hold is gone once
    // the repair has finished (also when the stick stayed unmounted or
    // came back under another path: the hold is keyed by the library id).
    function test_noOtherDirectWriteStartsDuringARepairAndTheHoldGoesWithIt() {
        var page = createTemporaryObject(pageComponent, testCase);
        var controller = page.consistencyController;
        tryCompare(controller, "busy", false);
        verify(pageLibraryId.length > 0, "the page's stick has a library id");
        controllerFixture.makeFilesystemRepairSucceedWhenFinished();
        controller.repairStickFilesystem();
        compare(controller.repairingFilesystem, true, "the repair starts with the stick free");
        // An entry that succeeds is remembered, so cleanup() gives it
        // back and a failure here does not block the tests that follow.
        const enteredDuringRepair = EditSessionRegistry.tryEnterDirectWrite(pageLibraryId, "TESTSTICK");
        if (enteredDuringRepair) {
            testCase.heldDirectWriteLibrary = pageLibraryId;
        }
        compare(enteredDuringRepair, false,
                "another direct write is refused while the repair runs");
        controllerFixture.finishFilesystemRepair();
        tryCompare(controller, "repairingFilesystem", false);
        const enteredAfterRepair = EditSessionRegistry.tryEnterDirectWrite(pageLibraryId, "TESTSTICK");
        if (enteredAfterRepair) {
            testCase.heldDirectWriteLibrary = pageLibraryId;
        }
        verify(enteredAfterRepair, "and may start once the repair has finished");
        EditSessionRegistry.leaveDirectWrite(pageLibraryId);
        testCase.heldDirectWriteLibrary = "";
        controllerFixture.restoreFilesystemRepair();
    }

    // Another Seabass instance has the stick locked: the repair is not
    // started, the page shows the same lock dialog as every other direct
    // write, naming the holder, and "Remove Lock" re-runs the repair.
    function test_aStickLockedByAnotherSeabassShowsTheLockDialogAndRemoveLockRetries() {
        var page = createTemporaryObject(pageComponent, testCase);
        var controller = page.consistencyController;
        tryCompare(controller, "busy", false);
        verify(pageLibraryId.length > 0, "the page's stick has a library id");
        controllerFixture.holdLibraryAsAnotherInstance(pageLibraryId);
        // The stand-in goes in before the first press, so a press that
        // gets past the refusal never reaches the real repair either.
        controllerFixture.makeFilesystemRepairSucceedWhenFinished();
        lockRefusedSpy.clear();
        lockRefusedSpy.target = controller;
        repairFinishedSpy.clear();
        repairFinishedSpy.target = controller;
        controller.repairStickFilesystem();
        compare(controller.repairingFilesystem, false, "no repair starts beside another instance's lock");
        compare(repairFinishedSpy.count, 0, "and none is reported");
        tryCompare(lockRefusedSpy, "count", 1);
        const holder = lockRefusedSpy.signalArguments[0][0];
        compare(lockRefusedSpy.signalArguments[0][1], pageLibraryId);
        verify(holder && holder.hostname !== undefined && holder.hostname.length > 0,
               "the refusal names the holder, got: " + JSON.stringify(holder));
        const dialog = findChild(page, "lockedDialog");
        verify(dialog !== null, "the page has the lock dialog");
        tryCompare(dialog, "opened", true);
        // Remove Lock drops the cookie and re-runs the refused repair,
        // which now starts.
        findChild(dialog, "removeLockButton").clicked();
        tryCompare(controller, "repairingFilesystem", true);  // Remove Lock re-runs the repair
        controllerFixture.finishFilesystemRepair();
        tryCompare(controller, "repairingFilesystem", false);
        controllerFixture.releaseOtherInstanceHold();
        controllerFixture.restoreFilesystemRepair();
    }

    // A page pointed at a path the test says which stick is at, so the
    // stick can be swapped under it between the scan and the repair.
    Component {
        id: swappedStickPageComponent
        LibraryHealthHubPage {
            playbackController: realPlayback
            stickLabel: "SWAPPED"
            rekordboxPath: "/nonexistent/SWAPPEDSTICK/PIONEER"
            enginePath: "/nonexistent/SWAPPEDSTICK/Engine Library"
        }
    }

    // #290: the repair acts only on the stick the page scanned. Another
    // stick mounted at the same path since the scan is refused, not
    // repaired: nothing is written to it and the page says the stick
    // changed.
    function test_aRepairRefusesAnotherStickMountedAtTheScannedPath() {
        controllerFixture.setStickStrongIdAt("/nonexistent/SWAPPEDSTICK", "uuid-A");
        const page = createTemporaryObject(swappedStickPageComponent, testCase);
        const controller = page.consistencyController;
        tryCompare(controller, "busy", false);  // the scan of stick A has run
        // A different stick is at the same path now.
        controllerFixture.setStickStrongIdAt("/nonexistent/SWAPPEDSTICK", "uuid-B");
        controllerFixture.makeFilesystemRepairSucceedWhenFinished();
        repairFinishedSpy.clear();
        repairFinishedSpy.target = controller;
        controller.repairStickFilesystem();
        compare(controller.repairingFilesystem, false,
                "no repair starts on the stick that is there now");
        compare(repairFinishedSpy.count, 0, "nothing is written to it, and no outcome is reported");
        verify(controller.errorMessage.indexOf("another stick is there now") !== -1,
               "the page says the stick changed, got: '" + controller.errorMessage + "'");
        controllerFixture.finishFilesystemRepair();
        controllerFixture.restoreFilesystemRepair();
        controllerFixture.restoreStickIdentityProbe();
    }

    // While a scan is running, neither "Remove Lock" (which re-runs a
    // refused repair) nor Check and Repair starts the repair, and the page
    // says a scan is running instead of going nowhere silently.
    function test_aRepairWhileAScanIsRunningSaysSoAndStartsNothing() {
        const page = createTemporaryObject(pageComponent, testCase);
        const controller = page.consistencyController;
        tryCompare(controller, "busy", false);
        verify(pageLibraryId.length > 0, "the page's stick has a library id");
        // Another Seabass has the stick, so the first press is refused and
        // the lock dialog offers "Remove Lock", which runs the repair again.
        controllerFixture.holdLibraryAsAnotherInstance(pageLibraryId);
        // The stand-in goes in before the first press, so a press that
        // gets past the busy check never reaches the real repair either.
        controllerFixture.makeFilesystemRepairSucceedWhenFinished();
        lockRefusedSpy.clear();
        lockRefusedSpy.target = controller;
        repairFinishedSpy.clear();
        repairFinishedSpy.target = controller;
        controller.repairStickFilesystem();
        tryCompare(lockRefusedSpy, "count", 1);
        const dialog = findChild(page, "lockedDialog");
        verify(dialog !== null, "the page has the lock dialog");
        tryCompare(dialog, "opened", true);
        verify(controller.errorMessage !== "A scan is running. Start the repair once it has finished.",
               "precondition: the refusal did not already say a scan is running");
        // A scan starts here and nothing below waits for its answer, so
        // the presses after it land while the scan is still running.
        controller.scan("/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "");
        compare(controller.busy, true, "precondition: the scan is running");
        findChild(dialog, "removeLockButton").clicked();
        compare(controller.busy, true, "precondition: the scan is still running after Remove Lock");
        compare(controller.repairingFilesystem, false, "Remove Lock does not start the repair during a scan");
        compare(controller.errorMessage, "A scan is running. Start the repair once it has finished.",
                "Remove Lock says a scan is running instead of going nowhere");
        // The lock is gone now, so only the running scan stands between
        // a direct press and the repair.
        controller.repairStickFilesystem();
        compare(controller.repairingFilesystem, false, "the repair does not start during a scan");
        compare(repairFinishedSpy.count, 0, "and never reports an outcome");
        compare(controller.errorMessage, "A scan is running. Start the repair once it has finished.",
                "the page says a scan is running instead of going nowhere");
        tryVerify(() => !controller.busy, 300000, "the scan finishes");
    }

    SignalSpy {
        id: detailSpy
        signalName: "detailRequested"
    }

    // Nothing runs before it is asked to, so the way in has to be there on
    // a page just opened, and the card claims neither a pass nor a finding.
    function test_theBrokenAnalysisFilesCheckCanBeOpened() {
        const page = createTemporaryObject(pageComponent, testCase);
        tryCompare(page.consistencyController, "busy", false);
        const card = findByObjectName(page, "analysisFilesCard");
        const button = findChild(card, "checkAction");
        verify(button.visible && button.enabled);
        verify(!findChild(card, "checkPassedMark").visible);
        detailSpy.clear();
        detailSpy.target = page;
        button.clicked();
        compare(detailSpy.count, 1);
        compare(detailSpy.signalArguments[0][0], "analysisfiles");
    }

    // The page behind it is where a check that runs can be stopped.
    function test_aCardCanKeepItsActionWhileItsCheckRuns() {
        const card = createTemporaryObject(cardComponent, testCase, {
            title: "Broken analysis files", summary: "Checking...", ok: true, running: true, actionLabel: "Show check"
        });
        verify(!findByObjectName(card, "checkAction").visible);
        card.actionWhileRunning = true;
        verify(findByObjectName(card, "checkAction").visible);
    }

    // #363. A broken analysis file the hub's own scan comes across is said
    // there and then, with its repair offered before any check was asked for.
    function test_aBrokenAnalysisFileTheScanMeetsIsSaid() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        const ids = stickFixture.rekordboxTrackIds(stick + "/PIONEER", 1);
        verify(ids.length === 1 && stickFixture.damageAnalysisFile(stick + "/PIONEER", ids[0]));
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        tryVerify(() => !page.consistencyController.busy, 300000, "the check finishes");
        const files = page.analysisFilesController;
        compare(files.met.length, 1, "one track, whichever libraries list it");
        verify(!files.checked, "and nothing was read for it");
        const card = findByObjectName(page, "analysisFilesCard");
        verify(!card.ok && !card.notRun);
        compare(card.actionLabel, "Review broken files");
        verify(card.summary.startsWith("Seabass could not read the cue points of 1 track"));

        // A check stopped early may not have come to that track: it is
        // still broken, and the card does not say that none is.
        stickFixture.holdAnalysisReads(true);
        files.scan(stick + "/PIONEER");
        files.stop();
        stickFixture.holdAnalysisReads(false);
        tryVerify(() => !files.busy && files.checked, 60000);
        verify(files.stopped);
        verify(card.summary.startsWith("One track has a broken analysis file. The check was stopped after "), card.summary);
        compare(card.actionLabel, "Review broken files");

        // #628: the stick was changed elsewhere and the hub reads again. The
        // list is of the stick as it was.
        verify(!files.outdated);
        page.readAgain();
        verify(files.checked && files.outdated, "not taken for what is there now");
        tryVerify(() => !page.consistencyController.busy, 300000);
        verify(files.outdated, "until it is asked to check again");
    }

    // The fixture's analysis files are not in the folders its paths give
    // (#551): the card counts what the controller lists.
    function test_analysisInTheWrongFolderIsCounted() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        const page = createTemporaryObject(pageComponent, testCase, {
            rekordboxPath: stick + "/PIONEER",
            enginePath: ""
        });
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy && controller.analysisFoldersChecked, 120000);
        compare(controller.analysisFolderError, "");
        verify(controller.analysisFolderCount > 0, "the fixture has such tracks");
        const card = findByObjectName(page, "analysisFolderCard");
        compare(card.foundCount, controller.analysisFolderCount);
        compare(card.fixableCount, controller.analysisFolderCount);
        verify(!card.ok && !card.failed && !card.notRun && !card.running);
        compare(card.actionLabel, "Review folders");
        verify(!/[\u2013\u2014]|--/.test(card.title + card.summary), "no dashes on screen");
    }

    // Every card that offers a review asks for its OWN check's page. They
    // all used to open one shared page with every check's repair on it, so
    // a press on "Review sample rates" landed on a list of missing files;
    // a section repeated between two cards would put that back for them.
    // Main maps each of these to a page (healthCheckPage()).
    function test_eachCardAsksForItsOwnChecksPage() {
        var page = createTemporaryObject(pageComponent, testCase);
        tryCompare(page.consistencyController, "busy", false);
        detailSpy.clear();
        detailSpy.target = page;
        var expected = [
            {card: "brokenFilesCard", section: "broken"},
            {card: "junkCuesCard", section: "junkcues"},
            {card: "cueAlignmentCard", section: "aligncues"},
            {card: "cueOriginsCard", section: "cueorigins"},
            {card: "importPromptCard", section: "import"},
            {card: "sampleRateCard", section: "samplerates"},
            {card: "analysisFilesCard", section: "analysisfiles"},
            {card: "analysisFolderCard", section: "analysisfolder"},
            {card: "coverArtCard", section: "artwork"},
            {card: "playlistSyncCard", section: "playlists"},
            {card: "noPlaylistCard", section: "noplaylist"},
            {card: "movedFilesCard", section: "movedfiles"},
            {card: "accentNamesCard", section: "accentnames"},
            {card: "cueTableCard", section: "cuetables"},
        ];
        for (var i = 0; i < expected.length; ++i) {
            var card = findByObjectName(page, expected[i].card);
            verify(card !== null, expected[i].card + " exists");
            card.actionRequested();
            compare(detailSpy.count, i + 1, expected[i].card + " asks for a page");
            compare(detailSpy.signalArguments[i][0], expected[i].section, expected[i].card);
        }

        // And from the page itself rather than from the table above: every
        // card in the column, pressed in turn, including any added after
        // this was written. No two may ask for the same page. The
        // filesystem card opens its own dialog instead, track analysis
        // only reports, and the import leftovers card stages its removal
        // in place, so none of the three asks for anything.
        detailSpy.clear();
        var column = findByObjectName(page, "healthColumn");
        verify(column !== null);
        var askedBy = {};
        var cards = 0;
        for (var c = 0; c < column.children.length; ++c) {
            var item = column.children[c];
            if (item.actionRequested === undefined || item.hasTally === undefined) {
                continue;
            }
            ++cards;
            var before = detailSpy.count;
            item.actionRequested();
            if (detailSpy.count === before) {
                continue;
            }
            var asked = detailSpy.signalArguments[before][0];
            verify(askedBy[asked] === undefined,
                   item.objectName + " asks for \"" + asked + "\", which " + askedBy[asked] + " already does");
            askedBy[asked] = item.objectName;
        }
        // The filesystem card's press opened its advice dialog.
        var advice = findChild(page, "repairAdviceDialog");
        if (advice !== null) {
            advice.close();
        }
        // The interrupted import's files are removed from the card itself
        // (with nothing found here, the press does nothing at all).
        compare(cards, expected.length + 3, "every card on the page was pressed");
        compare(detailSpy.count, expected.length, "and all but the three without a page asked for one");
    }

    function test_aCleanCheckStillGetsACard() {
        // "Nothing wrong here" is a result. A page that only lists problems
        // cannot distinguish a clean library from a check that never ran.
        var card = createTemporaryObject(cardComponent, testCase, {
            title: "Tracks and their files",
            summary: "Every track in every catalog on this stick points at a file that is really there.",
            ok: true
        });
        compare(findByObjectName(card, "checkTitle").text, "Tracks and their files");
        verify(findByObjectName(card, "checkSummary").text.length > 0);
        // No action offered when there is nothing to act on.
        compare(findByObjectName(card, "checkAction").visible, false);
    }

    // #38. A finding with no action and no tally is a shape nothing else
    // on this page has, and both halves of it are easy to undo by
    // accident: someone adds a fixableCount "for consistency" and the
    // card starts claiming Seabass can fix none of them, or someone adds
    // an actionLabel and it offers a button for work it must not do.
    function test_aReportOnlyFindingOffersNoActionAndNoTally() {
        var card = createTemporaryObject(cardComponent, testCase, {
            title: "Track analysis",
            summary: "1214 of 1564 tracks have not been analysed for Engine players. Seabass does not do this "
                   + "itself: the analysis is the player's own beatgrid, waveform and key detection.",
            ok: false
        });
        verify(findByObjectName(card, "checkSummary").text.indexOf("1214 of 1564") >= 0);
        // The number is in the sentence, not drawn as "fixable / found".
        compare(card.hasTally, false);
        // And nothing offers to do the work.
        compare(card.actionLabel, "");
        compare(findByObjectName(card, "checkAction").visible, false);
    }

    // The other half: the page must not say "every track is analysed"
    // about a library that simply cannot say. An Engine 1.x library and a
    // fully analysed one both report zero, and they are not the same.
    function test_aLibraryThatCannotSayIsNotReportedAsClean() {
        var page = createTemporaryObject(pageComponent, testCase);
        tryCompare(page.consistencyController, "busy", false);
        // No stick, so nothing was read and nothing is known.
        compare(page.consistencyController.analysisKnown, false);
        verify(page.analysisSummary.indexOf("Every Engine track has been analysed") < 0);
    }

    // Covers the audit could not read to check are not a clean result: the
    // card is not green, and it offers the page that says what they are.
    function test_coversThatCouldNotBeCheckedKeepTheCardOpen() {
        testCase.uncheckedLibrary = artworkFixture.libraryWithUncheckedCovers(testCase.fixtureEngineRoot);
        verify(testCase.uncheckedLibrary.length > 0, "the fixture copy must be made");
        const page = createTemporaryObject(uncheckedPageComponent, testCase);
        tryVerify(function() { return page.consistencyController.busy === false; }, 300000, "the scan must finish");
        compare(page.consistencyController.artworkUnreadableCount, 0);
        verify(page.consistencyController.artworkUncheckedCount > 0);
        const card = findByObjectName(page, "coverArtCard");
        verify(card !== null, "the hub has a cover art card");
        compare(card.ok, false, "a cover that could not be checked is not healthy");
        compare(card.actionLabel, "Review cover art");
        verify(card.summary.indexOf("can find it") < 0, "and it does not say every cover is found: " + card.summary);
    }

    function test_aFindingOffersItsOneAction() {
        var card = createTemporaryObject(cardComponent, testCase, {
            title: "Memory cues at 0:00",
            summary: "27 memory cues sit at 0:00.",
            ok: false,
            actionLabel: "Review these cues"
        });
        var action = findByObjectName(card, "checkAction");
        compare(action.text, "Review these cues");
        compare(action.enabled, true);

        var fired = 0;
        card.actionRequested.connect(function() { fired++; });
        action.clicked();
        compare(fired, 1);
    }

    function test_aBlockedActionSaysWhy() {
        // Rather than a button that silently does nothing -- the case the
        // format-divergence spec runs into, where Seabass can remove a row
        // but cannot yet add one.
        var card = createTemporaryObject(cardComponent, testCase, {
            title: "Library formats in step",
            summary: "483 tracks exist in OneLibrary but not in rekordbox.",
            ok: false,
            actionLabel: "Add them to rekordbox",
            actionEnabled: false,
            actionDisabledReason: "Seabass cannot add rows to export.pdb yet."
        });
        compare(findByObjectName(card, "checkAction").enabled, false);
        var reason = findByObjectName(card, "checkActionReason");
        compare(reason.visible, true);
        verify(reason.text.indexOf("cannot add rows") >= 0);
    }

    // The action sits on the card's right-hand side, beside the text,
    // rather than in a row of its own under it. It used to take a whole
    // line at the bottom of every card that had one, left-aligned, so a
    // page of findings read as a column of buttons interleaved with the
    // prose. Checked at widths from a narrow window to a wide one, and
    // on every shape a card takes: with a tally, without, blocked with a
    // reason, and passing with no action at all.
    function test_theActionSitsOnTheRightOfTheText_data() {
        const shapes = [
            {shape: "tally", props: {title: "Cover art", summary: "29 of 1271 Engine tracks have cover art no "
                + "player can show. 27 of them can be rebuilt from the rekordbox art on this stick.",
                ok: false, fixableCount: 27, foundCount: 29, actionLabel: "Review cover art"}},
            {shape: "noTally", props: {title: "The stick itself", summary: "The stick's filesystem is marked "
                + "as needing a check, so the system mounted it read-only.",
                ok: false, failed: true, actionLabel: "Check and Repair"}},
            {shape: "blocked", props: {title: "Cues at 0:00", summary: "27 cues sit at 0:00.",
                ok: false, fixableCount: 27, foundCount: 27, actionLabel: "Review these cues",
                actionEnabled: false, actionDisabledReason: "The stick is read-only."}},
            {shape: "clean", props: {title: "Tracks and their files", summary: "Every track in every "
                + "catalog on this stick points at a file that is really there.", ok: true}},
        ];
        const rows = [];
        const widths = [380, 640, 900];
        for (let w = 0; w < widths.length; ++w) {
            for (let s = 0; s < shapes.length; ++s) {
                rows.push({tag: shapes[s].shape + "@" + widths[w], width: widths[w], props: shapes[s].props});
            }
        }
        return rows;
    }

    function test_theActionSitsOnTheRightOfTheText(row) {
        const card = createTemporaryObject(cardComponent, testCase, row.props);
        card.width = row.width;
        waitForRendering(card);
        const title = findByObjectName(card, "checkTitle");
        const summary = findByObjectName(card, "checkSummary");
        const action = findByObjectName(card, "checkAction");
        const tx = title.mapToItem(card, 0, 0).x;
        // One left line for everything that is text.
        compare(summary.mapToItem(card, 0, 0).x, tx, "summary and title share a left edge");
        const reason = findByObjectName(card, "checkActionReason");
        if (reason.visible) {
            compare(reason.mapToItem(card, 0, 0).x, tx, "the reason is on the text's left line too");
        }
        // The card's own right inset: the tally or the tick sits against
        // it, and so must the action, so every card shares a right edge.
        const marker = card.hasTally ? findByObjectName(card, "checkTally")
                                     : findByObjectName(card, "checkPassedMark");
        const inner = card.width - card.contentInset;
        if (marker.visible) {
            fuzzyCompare(marker.mapToItem(card, marker.width, 0).x, inner, 0.5,
                         "the tally or tick ends on the card's right inset");
        }
        if (row.props.actionLabel === undefined) {
            compare(action.visible, false, "nothing to act on, no action");
            return;
        }
        verify(action.visible, "the action is shown");
        const a = action.mapToItem(card, 0, 0);
        fuzzyCompare(a.x + action.width, inner, 0.5, "the action ends on the card's right inset");
        // Beside the text, not under it: it starts right of where the
        // summary ends, and its top is above the summary's bottom.
        const s = summary.mapToItem(card, 0, 0);
        verify(a.x >= s.x + summary.width,
               "action at x=" + a.x + " overlaps the summary ending at " + (s.x + summary.width));
        verify(a.y < s.y + summary.height,
               "action at y=" + a.y + " sits below the summary ending at " + (s.y + summary.height));
        verify(a.x > card.width / 2, "the action is on the right-hand side, x=" + a.x);
    }

    function test_screenshotOfTheCardStates() {
        if (!screenshotDir || screenshotDir.length === 0) {
            skip("SEABASS_SCREENSHOT_DIR not set");
        }
        var states = [
            {name: "health-card-clean", props: {title: "Tracks and their files",
                summary: "Every track in every catalog on this stick points at a file that is really there.",
                ok: true}},
            {name: "health-card-finding", props: {title: "Memory cues at 0:00",
                summary: "27 cues sit at 0:00. These are almost always accidental: a stray press "
                       + "while the track was at the start, rather than something you placed on purpose.",
                ok: false, actionLabel: "Review these cues"}},
            {name: "health-card-tally-some", props: {title: "Cover art",
                summary: "29 of 1271 Engine tracks have cover art no player can show. 27 of them can be rebuilt "
                       + "from the rekordbox art on this stick, the tracks' own tags, or a backup on this computer.",
                ok: false, fixableCount: 27, foundCount: 29, actionLabel: "Review cover art"}},
            {name: "health-card-tally-none", props: {title: "Cover art",
                summary: "2 of 1271 Engine tracks have cover art no player can show. No copy of them was found on "
                       + "this stick, in the tracks themselves, or in a backup.",
                ok: false, fixableCount: 0, foundCount: 2, actionLabel: "Review cover art"}},
            {name: "health-card-tally-all", props: {title: "Memory cues at 0:00",
                summary: "27 cues sit at 0:00, and every one of them can be taken out.",
                ok: false, fixableCount: 27, foundCount: 27, actionLabel: "Review these cues"}},
            // #38: a finding that reports and offers nothing. Worth a
            // frame of its own because it is the only card with neither
            // a tally nor an action, and "looks unfinished" is a real
            // risk for that shape.
            {name: "health-card-report-only", props: {title: "Track analysis",
                summary: "1214 of 1564 tracks have not been analysed for Engine players. The player analyses each "
                       + "one the first time it is loaded, which takes a moment, happens once, and is written back "
                       + "to the stick, but that moment is spent on the deck. Load them once before the gig, or "
                       + "let Engine DJ analyse the library, and the first load at the gig is instant. Seabass does "
                       + "not do this itself: the analysis is the player's own beatgrid, waveform and key "
                       + "detection.",
                ok: false}},
            {name: "health-card-running", props: {title: "Tracks and their files",
                summary: "Checking every row in every catalog against the files on the stick (rekordbox)...",
                running: true}}
        ];
        for (var i = 0; i < states.length; ++i) {
            var card = createTemporaryObject(cardComponent, testCase, states[i].props);
            card.width = 640;
            waitForRendering(card);
            grabImage(card).save(screenshotDir + "/" + states[i].name + ".png");
        }
        // Every state stacked, the way the hub shows them, at a narrow, a
        // middling and a wide width: whether the cards agree with each
        // other (one left line, one right edge) is only visible with
        // them side by side.
        // The window widened too: an item wider than it is clipped.
        const wasHeight = testCase.height;
        const wasWidth = testCase.width;
        testCase.height = 1500;
        const widths = [380, 640, 900];
        for (let w = 0; w < widths.length; ++w) {
            testCase.width = Math.max(wasWidth, widths[w]);
            const stack = createTemporaryObject(stackComponent, testCase, {width: widths[w]});
            for (let i = 0; i < states.length; ++i) {
                const props = Object.assign({}, states[i].props);
                cardComponent.createObject(stack.column, props);
            }
            waitForRendering(stack);
            grabImage(stack).save(screenshotDir + "/health-cards-stack-" + widths[w] + ".png");
        }
        testCase.height = wasHeight;
        testCase.width = wasWidth;
    }

    Component {
        id: stackComponent
        Rectangle {
            color: Theme.background
            implicitHeight: stackColumn.implicitHeight + 2 * Theme.pageMargin
            height: implicitHeight
            readonly property alias column: stackColumn
            ColumnLayout {
                id: stackColumn
                x: Theme.pageMargin
                y: Theme.pageMargin
                width: parent.width - 2 * Theme.pageMargin
                spacing: Theme.sectionSpacing
            }
        }
    }
    // The whole page, not one card at a time. The card screenshots above
    // each render a card on its own at a fixed width, so they cannot show
    // the thing alignment actually is: whether the cards agree with each
    // other and with the page's own left line. A card that is correct in
    // isolation and inset differently from its neighbours looks fine in
    // every frame above.
    function test_screenshotOfTheWholePage() {
        if (!screenshotDir || screenshotDir.length === 0) {
            skip("SEABASS_SCREENSHOT_DIR not set");
        }
        // Tall enough for every card at once. At the TestCase's own 600
        // the grab stops after the fifth card, so the frame that was
        // supposed to show the whole page showed most of it -- and the
        // card added most recently is the one off the bottom.
        var wasHeight = testCase.height;
        testCase.height = 1500;
        var page = createTemporaryObject(pageComponent, testCase);
        page.width = testCase.width;
        page.height = testCase.height;
        tryCompare(page.consistencyController, "busy", false);
        waitForRendering(page);
        grabImage(page).save(screenshotDir + "/health-hub-page.png");

        // Left edges, mapped into the page, printed rather than asserted:
        // this case exists to LOOK at the page, and a number beside the
        // picture is what makes "that card is out" checkable instead of a
        // feeling.
        var names = ["stickFilesystemCard", "brokenFilesCard", "junkCuesCard", "importPromptCard",
                     "sampleRateCard", "analysisStateCard", "coverArtCard", "playlistSyncCard"];
        for (var i = 0; i < names.length; ++i) {
            var card = findByObjectName(page, names[i]);
            if (card) {
                var p = card.mapToItem(page, 0, 0);
                console.log("  left edge  " + names[i] + " x=" + p.x + " width=" + card.width);
            } else {
                console.log("  left edge  " + names[i] + " NOT FOUND");
            }
        }
        // The status line, the button, and the button's own label. A
        // Button's item can sit on the left line while its TEXT does not,
        // because the control carries horizontal padding -- and on a flat
        // button with no visible background, the text IS the left edge as
        // far as anyone looking at the page is concerned.
        var status = findByObjectName(page, "errorLabel");
        var button = findByObjectName(page, "recheckButton");
        if (button) {
            var bp = button.mapToItem(page, 0, 0);
            console.log("  left edge  recheckButton item x=" + bp.x + " width=" + button.width
                        + " leftPadding=" + button.leftPadding);
            if (button.contentItem) {
                var cp = button.contentItem.mapToItem(page, 0, 0);
                console.log("  left edge  recheckButton TEXT x=" + cp.x);
            }
        }
        if (status) {
            var sp = status.mapToItem(page, 0, 0);
            console.log("  left edge  errorLabel x=" + sp.x);
        }
        // TEXT left edges, which is what the eye reads as the left line.
        // Item edges are not the same thing: a card sits at 16 and draws
        // its title at 16 + its own padding, so anything that aligns to
        // the CARD rather than to the card's TEXT is out by that padding.
        function textEdges(item, depth, out) {
            if (!item) return;
            var kids = item.children ? item.children : [];
            for (var i = 0; i < kids.length; ++i) {
                var k = kids[i];
                if (k.text !== undefined && String(k.text).length > 0 && k.visible) {
                    var pt = k.mapToItem(page, 0, 0);
                    out.push({x: Math.round(pt.x), y: Math.round(pt.y),
                              t: String(k.text).substring(0, 46)});
                }
                textEdges(k, depth + 1, out);
            }
        }
        var found = [];
        textEdges(page, 0, found);
        found.sort(function (a, b) { return a.y - b.y; });
        for (var j = 0; j < found.length; ++j) {
            console.log("  TEXT x=" + found[j].x + "  y=" + found[j].y + "  " + found[j].t);
        }
        testCase.height = wasHeight;
    }

    // The page used to fill its parent with no margins at all, so every
    // card ran into the window edge while every sibling page inset its
    // content by 16. Asserted on both sides: a left-only anchor would
    // satisfy a check that only looked at x.
    // The breadcrumb was the page's bare header, so it stretched across
    // the full width and its text started at the header's own inset
    // rather than the body's. It is a ToolBar now, like every other
    // section page, and this asserts the thing that was actually wrong:
    // the two left edges agree.
    function test_header_text_lines_up_with_the_body() {
        var page = createTemporaryObject(pageComponent, testCase, {width: 800, height: 600});
        waitForRendering(page);
        var scroll = findByObjectName(page, "healthScroll");
        verify(scroll !== null);
        var crumbText = null;
        function walk(item) {
            for (var i = 0; i < item.children.length; ++i) {
                var child = item.children[i];
                // The header's edge on the page's line is the round
                // Back button's ring, so the button itself is what has
                // to line up with the body.
                if (child.objectName === "backButton") {
                    crumbText = child;
                }
                walk(child);
            }
        }
        walk(page);
        verify(crumbText !== null, "the Home crumb's content item was not found");
        compare(crumbText.mapToItem(page, 0, 0).x, scroll.x,
                "breadcrumb text and page content must share a left edge");
    }

    function test_content_is_inset_from_both_edges() {
        var page = createTemporaryObject(pageComponent, testCase, {width: 800, height: 600});
        waitForRendering(page);
        var scroll = findByObjectName(page, "healthScroll");
        var column = findByObjectName(page, "healthColumn");
        verify(scroll !== null);
        verify(column !== null);
        compare(scroll.x, 16);
        compare(page.width - (scroll.x + scroll.width), 16);
        // And the content inside it stays within that inset box.
        verify(column.width > 0);
        verify(column.width <= scroll.width);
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
    // page; opened from Restore a Stick Backup it names that page too, as the way back,
    // rather than putting the stick's name on a link to it.
    function test_breadcrumb_data() {
        return [
            {tag: "home", below: 1, hubLabel: "", middle: "", link: false},
            {tag: "nested", below: 2, hubLabel: "Restore a Stick Backup", middle: "Restore a Stick Backup", link: true},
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
        compare(crumb.title, "Library Health");
    }

    // A check that finishes with something to offer shows its button beside
    // the summary, and the layout never finds the button's cell taken on the
    // way ("QGridLayoutEngine::addItem: Can't add ..."). The storm saw that
    // warning each time the hub came back from under a check page: the
    // summary's span followed the button's visibility, the parents' included,
    // one step behind it. The last step below is the one that went red.
    function test_a_check_that_ends_with_an_action_lays_out_cleanly() {
        failOnWarning(/QGridLayoutEngine/);
        const card = createTemporaryObject(cardComponent, testCase, {
            title: "Missing files", summary: "Checking...", running: true, width: 700,
        });
        verify(card);
        waitForRendering(card);
        card.actionLabel = "Review";
        card.summary = "3 tracks point at files that are not on the stick.";
        card.running = false;
        waitForRendering(card);
        const action = findChild(card, "checkAction");
        verify(action.visible, "the button shows once the check is over");
        const summary = findChild(card, "checkSummary");
        // The layout, not a frame: a frame already under way when the
        // properties changed can be the one waited for, and the grid's
        // polish then lands after it (seen under a loaded ctest -j4).
        waitForItemPolished(summary.parent);
        verify(summary.x + summary.width <= action.x, "and the summary stays left of it");
        card.running = true;
        waitForRendering(card);
        card.running = false;
        waitForRendering(card);
        // And a card that is built with its action already there, as a
        // page opened after the scan builds its cards.
        const built = createTemporaryObject(cardComponent, testCase, {
            title: "Cues at 0:00", summary: "2 cues sit at 0:00.", actionLabel: "Remove", width: 700,
        });
        verify(built);
        waitForRendering(built);
        verify(findChild(built, "checkAction").visible);
        // A page under another one in the StackView is hidden and shown
        // again, and an item's visible is its parents' as well: the button
        // goes and comes back with the page.
        built.visible = false;
        waitForRendering(testCase);
        built.visible = true;
        waitForRendering(built);
        verify(findChild(built, "checkAction").visible);
    }

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: stickPageComponent
        LibraryHealthHubPage {
            playbackController: realPlayback
            stickLabel: "TESTSTICK"
            rekordboxPath: ""
            enginePath: ""
        }
    }

    // Every step of the check counts. It reads each catalog and then runs
    // its audits: the cover-art audit, the
    // analysis count and the sample-rate audit, which on a full USB stick
    // opens an audio file per Engine row without a rate. None of those
    // used to report, so the bar swept (or sat full) for minutes and the
    // check looked hung. Each now starts its own total and counts, and the
    // hub's progress shows the step and its count.
    //
    // Recorded as each count changes, on the real check of the committed
    // fixture; the bindings under test are re-evaluated before a handler
    // connected here runs.
    function test_everyStepOfTheCheckIsCounted() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = page.consistencyController;
        const report = findChild(page, "healthScanProgress");
        verify(report !== null, "the hub shows the check's progress");
        const seen = {};
        // #58: one check, one bar. Every total announced and every count
        // shown, in order, so the test can say the total never changed
        // and the count never went back.
        const totals = [];
        const counts = [];
        const record = () => {
            // Where the bar stood before this step's first tick: the
            // count the step before it reached (a one-unit step ticks
            // once, so its own first tick is already its last).
            const before = counts.length > 0 ? counts[counts.length - 1] : 0;
            if (controller.scanTotal > 0) {
                totals.push(controller.scanTotal);
                counts.push(controller.scanCurrent);
            }
            if (controller.scanPhase.length === 0 || controller.scanTotal <= 0) {
                return;
            }
            const entry = seen[controller.scanPhase] ?? {counted: false, shown: false, first: before,
                                                         last: controller.scanCurrent};
            entry.last = Math.max(entry.last, controller.scanCurrent);
            entry.counted = entry.counted || (report.visible && !report.indeterminate
                                              && report.unitsTotal === controller.scanTotal);
            entry.shown = entry.shown || findChild(report, "currentItemLabel").text === controller.scanPhase;
            seen[controller.scanPhase] = entry;
        };
        controller.scanProgressChanged.connect(record);
        verify(controller.busy, "precondition: the check is running");
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        controller.scanProgressChanged.disconnect(record);
        compare(controller.errorMessage, "", "the check read everything");
        verify(!report.visible, "the progress goes once the check is done");

        // Not "Reading cover images": this fixture keeps its covers as
        // files, so that pass has no rows (engine_artwork_test counts it).
        const steps = ["Checking cover art", "Counting tracks the player will analyse", "Checking sample rates"];
        for (const step of steps) {
            const entry = seen[step];
            verify(entry !== undefined, "\"" + step + "\" was a step of the bar; seen: " + JSON.stringify(seen));
            verify(entry.last > entry.first, "\"" + step + "\" moved the bar: " + JSON.stringify(entry));
            verify(entry.counted, "\"" + step + "\" showed a counted bar, not a sweeping one");
            verify(entry.shown, "\"" + step + "\" was named under the bar");
        }
        verify(totals.length > 0, "the bar had a total");
        // One verdict each, and the lists written out only for a failure:
        // a check per tick that names every tick is quadratic work, 50
        // minutes of it on the Windows shakedown laptop (2026-11-22).
        const otherTotal = totals.findIndex(total => total !== totals[0]);
        if (otherTotal >= 0) {
            fail("one total for the whole check, never replaced: " + JSON.stringify(totals.slice(0, otherTotal + 1)));
        }
        const wentBack = counts.findIndex((count, i) => i > 0 && count < counts[i - 1]);
        if (wentBack >= 0) {
            fail("the count never goes back: " + JSON.stringify(counts.slice(Math.max(0, wentBack - 5), wentBack + 1)));
        }
        compare(counts[counts.length - 1], totals[0], "and reaches the end");
    }

    Component {
        id: bareControllerComponent
        LibraryConsistencyController {}
    }

    // #61. Playlists across the libraries: a real scan of a fixture copy
    // finds playlists that differ, following one library stages a change
    // that a real save writes, and the rescan finds that playlist in
    // agreement. Following rekordbox writes OneLibrary; following
    // OneLibrary takes entries out of export.pdb.
    function test_aPlaylistFollowsTheLibraryPicked_data() {
        // Not Engine: the fixture's Engine library was anonymized apart
        // from the other two and shares no file path with them, so no
        // playlist there can be compared. align_playlist_change_test
        // covers Engine's writes on a library of its own.
        return [{tag: "rekordbox", reference: "rekordbox"}, {tag: "onelibrary", reference: "onelibrary"}];
    }
    function test_aPlaylistFollowsTheLibraryPicked(data) {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        compare(controller.playlistsError, "");
        verify(controller.playlistsChecked, "the playlists were compared");
        verify(controller.playlistDifferenceCount > 0, "precondition: the fixture's playlists differ");
        const card = findByObjectName(page, "playlistSyncCard");
        verify(card !== null && card.visible && !card.ok, "the hub says so");

        // A playlist whose chosen library has something to hand the others.
        // The name, copied: the list a property hands QML reads through to
        // the controller's current one, so an element held across the save
        // would read whichever playlist sits at its index afterwards.
        let name = "";
        for (const d of controller.playlistDifferences) {
            const r = d.references.find((x) => x.format === data.reference && x.adds + x.removes + x.swaps > 0);
            if (r && !d.missingSomewhere) {
                name = String(d.name);
                break;
            }
        }
        if (name.length === 0) {
            skip("the fixture has no playlist " + data.reference + " can hand the others");
        }
        controller.alignPlaylist(name, data.reference);
        const staged = controller.playlistDifferences.find((d) => d.name === name);
        compare(staged.staged, data.reference, "staged, and the page says which library");

        const libraryId = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        const session = EditSessionRegistry.sessionFor(libraryId, "TESTSTICK");
        verify(session !== null && session.pendingCount === 1);
        let summary = null;
        session.saveFinished.connect((result) => { summary = result; });
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        compare(summary.error, "", "the save wrote it: " + JSON.stringify(summary));
        tryVerify(() => !controller.busy && controller.playlistsChecked, 300000, "the rescan finishes");
        const after = controller.playlistDifferences.find((d) => d.name === name);
        if (after !== undefined) {
            // What is left is only what OneLibrary keeps out to stay level
            // with rekordbox.
            const again = after.references.find((x) => x.format === data.reference);
            verify(again === undefined || again.adds + again.removes + again.swaps === 0,
                   "following " + data.reference + " again has nothing left to do: " + JSON.stringify(after));
        }
    }

    // #361: the scan reads the stick's pairings and compares a paired
    // "<name> tracks" child as its Engine playlist "<name>". Unpaired, the
    // child is a playlist of its own that Engine lacks; paired, it is
    // listed as "Holder" and never under its own name. A pairing file the
    // scan cannot read stops the playlist check and says so, rather than
    // comparing the child as a playlist of its own.
    function test_aPairedTracksChildIsComparedAsItsEnginePlaylist() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        verify(stickFixture.plantFolder(stick, "Holder", "rekordbox"), "rekordbox's Holder");
        verify(stickFixture.plantFolder(stick, "Holder", "onelibrary"), "OneLibrary's Holder");
        verify(stickFixture.plantFolder(stick, "Holder", "engine"), "Engine's Holder, holding a playlist");
        const files = stickFixture.plantPlaylist(stick, "Holder/Holder tracks", ["rekordbox", "onelibrary"], 2,
                                                   ["Holder", "Holder tracks"]);
        compare(files.length, 2, "the child in rekordbox and OneLibrary");
        compare(stickFixture.shareWithEngine(stick, files).length, 2, "Engine lists the two tracks");
        const scan = () => {
            const page = createTemporaryObject(stickPageComponent, testCase,
                                               {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
            const controller = page.consistencyController;
            tryVerify(() => !controller.busy, 300000, "the check finishes");
            return controller;
        };
        const side = (row, format) => row.sides.find((x) => x.format === format);

        let controller = scan();
        compare(controller.playlistsError, "");
        let child = controller.playlistDifferences.find((d) => d.name === "Holder/Holder tracks");
        verify(child !== undefined && child.missingSomewhere, "unpaired: a playlist Engine lacks");

        verify(stickFixture.pairTracksChild(stick, "Holder"), "paired");
        controller = scan();
        compare(controller.playlistsError, "");
        child = controller.playlistDifferences.find((d) => d.name === "Holder/Holder tracks");
        verify(child === undefined, "paired: never under its own name: " + JSON.stringify(child));
        const holder = controller.playlistDifferences.find((d) => d.name === "Holder");
        verify(holder !== undefined, "compared as Engine's Holder");
        compare(side(holder, "rekordbox").members, 2, "rekordbox's child counts as Holder");
        compare(side(holder, "onelibrary").members, 2, "OneLibrary's child counts as Holder");

        verify(stickFixture.writeText(stick + "/Seabass/playlist-tracks-children.tsv", "not this format\n"));
        controller = scan();
        verify(controller.playlistsError.indexOf("cannot read its list of the playlists that hold an Engine "
                                                 + "playlist's own tracks") >= 0,
               "an unreadable pairing file stops the check: " + controller.playlistsError);
        compare(controller.playlistDifferences.length, 0, "nothing compared");
    }

    // #411: the paired "Holder tracks" renamed "Mine" and holding tracks
    // Engine's Holder does not: Seabass cannot tell whether it is still
    // Holder's. One conflict, for Holder, in place of the rows for Holder
    // and Mine; following or deleting it stages nothing.
    function test_aRenamedTracksChildThatCannotBeToldIsAConflict() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            verify(stickFixture.plantFolder(stick, "Holder", library), library);
        }
        const files = stickFixture.plantPlaylist(stick, "Holder/Holder tracks", ["rekordbox", "onelibrary"], 2,
                                                   ["Holder", "Holder tracks"]);
        compare(files.length, 2);
        compare(stickFixture.shareWithEngine(stick, files).length, 2, "Engine lists the two tracks, not in Holder");
        verify(stickFixture.pairTracksChild(stick, "Holder"), "paired");
        verify(stickFixture.renamePlaylistIn(stick, ["rekordbox", "onelibrary"], ["Holder", "Holder tracks"], "Mine"));
        const database = stick + "/Engine Library/Database2/m.db";
        const before = stickFixture.sha256(database);
        // Each on a page of its own, so the text is the act's own.
        for (const act of [(controller) => controller.alignPlaylist("Holder", "rekordbox"),
                           (controller) => controller.deletePlaylistEverywhere("Holder")]) {
            const page = createTemporaryObject(stickPageComponent, testCase,
                                               {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
            const controller = page.consistencyController;
            tryVerify(() => !controller.busy, 300000, "the check finishes");
            compare(controller.playlistsError, "");
            const rows = controller.playlistDifferences.filter((d) => d.name.indexOf("Holder") === 0);
            compare(rows.length, 1, JSON.stringify(rows.map((r) => r.name)));
            compare(rows[0].name, "Holder");
            verify(rows[0].conflict.indexOf("In rekordbox and OneLibrary the folder \"Holder\" holds \"Mine\"") === 0,
                   rows[0].conflict);
            compare(rows[0].references.length, 0, "nothing to follow");
            compare(controller.playlistDifferenceCount, controller.playlistDifferences.length, "counted");
            verify(controller.playlistDifferences.some((d) => d.conflict === ""), "the other rows are no conflicts");
            const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"), "TESTSTICK");
            compare(controller.errorMessage, "", "nothing said yet");
            act(controller);
            compare(controller.errorMessage, rows[0].conflict, "it says why");
            compare(controller.deletingPlaylist, "", "no delete begins");
            verify(session === null || session.pendingCount === 0, "nothing staged");
        }
        compare(stickFixture.sha256(database), before, "Engine's database as it was");
    }

    // #421: Engine has "Holder" in its folder "Shelf", the Pioneer side at
    // the top level. One row, moved and not missing; it is staged and
    // unstaged, and never deleted from here.
    function test_aPlaylistInAnotherFolderIsMovedNotMissing() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.plantFolder(stick, "Holder", library), library);
        }
        const files = stickFixture.plantPlaylist(stick, "Holder/Holder tracks", ["rekordbox", "onelibrary"], 2,
                                                   ["Holder", "Holder tracks"]);
        compare(files.length, 2);
        verify(stickFixture.plantEnginePlaylistOf(stick, ["Shelf", "Holder"], files, []), "Engine's Shelf/Holder");
        const sub = stickFixture.plantPlaylist(stick, "Holder/Sub", ["rekordbox", "onelibrary"], 1, ["Holder", "Sub"]);
        compare(sub.length, 1);
        verify(stickFixture.plantEnginePlaylistOf(stick, ["Shelf", "Holder", "Sub"], sub, []), "Engine's Shelf/Holder/Sub");
        verify(stickFixture.pairTracksChild(stick, "Holder", "Shelf/Holder", "Shelf/Holder"), "paired");
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        compare(controller.playlistsError, "");
        const rowsOf = () => controller.playlistDifferences.filter((d) => /Holder$/.test(d.name));
        compare(rowsOf().length, 1, JSON.stringify(rowsOf()));
        const row = rowsOf()[0];
        compare(row.name, "Shelf/Holder");
        compare(row.references.length, 0, "nothing to follow track by track");
        compare(row.staged, "", "nothing chosen beforehand");
        compare(row.places.length, 2, JSON.stringify(row.places));
        const place = (folder) => row.places.find((p) => p.folder === folder);
        compare(place("Shelf").format, "engine");
        compare(place("").libraries.join(), "OneLibrary,rekordbox");
        compare(place("Shelf").moves.join(), "OneLibrary,rekordbox");
        controller.deletePlaylistEverywhere("Shelf/Holder");
        compare(controller.deletingPlaylist, "", "no delete begins");
        // What is inside goes along with it, and is not missing either.
        const inside = controller.playlistDifferences.filter((d) => /Holder\/Sub$/.test(d.name));
        compare(inside.length, 2, JSON.stringify(inside));
        verify(inside.every((d) => d.heldBy.indexOf("It is inside \"Shelf/Holder\"") === 0), JSON.stringify(inside));
        controller.alignPlaylist("Shelf/Holder", "engine");
        compare(controller.errorMessage, "");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"), "TESTSTICK");
        compare(session.pendingCount, 1, "staged");
        compare(rowsOf()[0].staged, "engine");
        controller.unstagePlaylist("Shelf/Holder");
        compare(session.pendingCount, 0, "unstaged");
        compare(rowsOf()[0].staged, "");
    }

    // #502: Engine DJ gave its "Holder" the name "Box". One row that asks,
    // in place of two that would each make the other a second time; what is
    // inside waits. Browse does what the text says, and then it can go on.
    function test_aPlaylistEngineRenamedIsAskedAbout() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const both = ["rekordbox", "onelibrary"];
        for (const library of both) {
            verify(stickFixture.plantFolder(stick, "Holder", library), library);
        }
        const files = stickFixture.plantPlaylist(stick, "Holder/Holder tracks", both, 2, ["Holder", "Holder tracks"]);
        compare(files.length, 2);
        compare(stickFixture.plantPlaylist(stick, "Holder/Sub", both, 1, ["Holder", "Sub"]).length, 1);
        verify(stickFixture.plantEnginePlaylistOf(stick, ["Box"], files, []), "Engine's Box");
        verify(stickFixture.pairTracksChild(stick, "Holder", "Holder", "Box"), "paired");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer), "TESTSTICK");
        session.discard();
        const check = () => {
            const page = createTemporaryObject(stickPageComponent, testCase, {rekordboxPath: pioneer, enginePath: engine});
            const controller = page.consistencyController;
            tryVerify(() => !controller.busy, 300000, "the check finishes");
            compare(controller.playlistsError, "");
            return controller;
        };
        const rowOf = (controller, name) => controller.playlistDifferences.find((d) => d.name === name);
        const controller = check();
        const row = rowOf(controller, "Holder");
        verify(row !== undefined, "it is asked");
        verify(row.conflict.indexOf("belonged to it is \"Box\"") > 0 && row.conflict.indexOf("rename one of the two in Browse") > 0, row.conflict);
        verify(rowOf(controller, "Box") === undefined, "Box has no row of its own");
        const inside = rowOf(controller, "Holder/Sub");
        verify(inside !== undefined && inside.heldBy.indexOf("It is inside \"Holder\"") === 0, JSON.stringify(inside));
        controller.alignPlaylist("Holder/Sub", "rekordbox");
        compare(controller.errorMessage, inside.heldBy, "it says why");
        controller.alignPlaylist("Holder", "rekordbox");
        compare(session.pendingCount, 0, "nothing staged");

        const browse = createTemporaryObject(browseEditComponent, testCase);
        verify(browse.renamePlaylist(pioneer, engine, "Box", "Holder", ["Box"]), browse.errorMessage);
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "");
        compare(session.pendingCount, 1, "staged");
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(session.pendingCount, 0, JSON.stringify(summary));
        const after = check();
        verify(rowOf(after, "Holder") === undefined, "one name, the same in every library");
        verify(rowOf(after, "Holder/Sub") !== undefined && rowOf(after, "Holder/Sub").heldBy === "", "Sub can go on");
    }

    // #411: the folder "Bag" was Engine's "Holder" when it was paired, and
    // Engine has a "Bag" of its own. Following that one would write into
    // the folder and drop the pairing: its row waits for the conflict.
    function test_anotherEnginePlaylistAtTheFolderWaitsForTheConflict() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.plantFolder(stick, "Bag", library), library);
        }
        const files = stickFixture.plantPlaylist(stick, "Bag/Bag tracks", ["rekordbox", "onelibrary"], 3, ["Bag", "Bag tracks"]);
        compare(files.length, 3);
        verify(stickFixture.plantEnginePlaylistOf(stick, ["Holder"], [files[0], files[1]], []), "Engine's Holder");
        verify(stickFixture.plantEnginePlaylistOf(stick, ["Bag"], [files[2]], []), "Engine's own Bag");
        verify(stickFixture.pairTracksChild(stick, "Bag", "Holder"), "paired");
        verify(stickFixture.renamePlaylistIn(stick, ["rekordbox", "onelibrary"], ["Bag", "Bag tracks"], "Mine"));
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        compare(controller.playlistsError, "");
        const rowOf = (name) => controller.playlistDifferences.find((d) => d.name === name);
        verify(rowOf("Holder") !== undefined && rowOf("Holder").conflict.length > 0, "Holder is the conflict");
        const bag = rowOf("Bag");
        verify(bag !== undefined && bag.conflict === "", "Bag keeps its row");
        verify(bag.heldBy.indexOf("the conflict for \"Holder\" is about \"Bag\" too") > 0, bag.heldBy);
        controller.alignPlaylist("Bag", "engine");
        compare(controller.errorMessage, bag.heldBy, "it says why");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"), "TESTSTICK");
        verify(session === null || session.pendingCount === 0, "nothing staged");
    }

    // #420: Engine's "Holder" is "Box" now and its tracks playlist "Mine",
    // most of its tracks not in Box. What the conflict says to do works in
    // Browse, from either side, and nothing is there twice afterwards.
    function test_whatTheConflictSaysCanBeDoneInBrowse_data() {
        return [
            {tag: "the folder", titles: ["Holder"], to: "Box", folder: true, inside: true},
            {tag: "Engine's, holding a playlist", titles: ["Box"], to: "Holder", folder: true, inside: true},
            {tag: "Engine's, holding none", titles: ["Box"], to: "Holder", folder: false, inside: false},
            // OneLibrary's tracks playlist still has the name Seabass gave it.
            {tag: "the folder, the child renamed in rekordbox", titles: ["Holder"], to: "Box", folder: true, inside: true, only: ["rekordbox"]},
            {tag: "Engine's, the child renamed in rekordbox", titles: ["Box"], to: "Holder", folder: true, inside: true, only: ["rekordbox"]},
        ];
    }
    function test_whatTheConflictSaysCanBeDoneInBrowse(data) {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const both = ["rekordbox", "onelibrary"];
        for (const library of both) {
            verify(stickFixture.plantFolder(stick, "Holder", library), library);
        }
        const files = stickFixture.plantPlaylist(stick, "Holder/Holder tracks", both, 3, ["Holder", "Holder tracks"]);
        compare(files.length, 3);
        verify(stickFixture.plantEnginePlaylistOf(stick, ["Box"], [files[0]], []), "Engine's Box");
        compare(stickFixture.shareWithEngine(stick, files).length, 3);
        if (data.inside) {
            compare(stickFixture.plantPlaylist(stick, "Holder/Sub", both, 1, ["Holder", "Sub"]).length, 1);
            verify(stickFixture.plantEnginePlaylistOf(stick, ["Box", "Sub"], [files[1]], []), "Engine's Box/Sub");
        }
        verify(stickFixture.pairTracksChild(stick, "Holder", "Holder", "Box"), "paired");
        verify(stickFixture.renamePlaylistIn(stick, data.only || both, ["Holder", "Holder tracks"], "Mine"));
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer), "TESTSTICK");
        verify(session !== null);
        session.discard();
        const rows = () => {
            const page = createTemporaryObject(stickPageComponent, testCase, {rekordboxPath: pioneer, enginePath: engine});
            const controller = page.consistencyController;
            tryVerify(() => !controller.busy, 300000, "the check finishes");
            compare(controller.playlistsError, "");
            return controller.playlistDifferences;
        };
        const save = () => {
            compare(session.pendingCount, 1, "staged");
            let summary = null;
            const done = (result) => { summary = result; };
            session.saveFinished.connect(done);
            session.save();
            tryVerify(() => summary !== null, 120000, "the save finishes");
            session.saveFinished.disconnect(done);
            compare(session.pendingCount, 0, JSON.stringify(summary));
        };
        let found = rows();
        const conflict = found.find((d) => d.name === "Holder").conflict;
        verify(conflict.indexOf("give the folder \"Holder\" and \"Box\" in Engine DJ the same name in Browse") > 0, conflict);
        for (const held of data.inside ? ["Box", "Box/Sub"] : ["Box"]) {
            verify(found.find((d) => d.name === held).heldBy.length > 0, held + " waits for the conflict");
        }

        const browse = createTemporaryObject(browseEditComponent, testCase);
        const rename = (titles, to, folder) => {
            verify(folder ? browse.renameFolder(pioneer, engine, titles, to)
                          : browse.renamePlaylist(pioneer, engine, titles.join("/"), to, titles), browse.errorMessage);
            tryCompare(browse, "busy", false, 60000);
            compare(browse.errorMessage, "");
        };
        // Any other name that is there is still refused.
        compare(stickFixture.plantPlaylist(stick, "Elsewhere", ["rekordbox"], 1).length, 1);
        for (const from of ["Holder", "Box"]) {
            verify(from === "Holder" || data.folder ? browse.renameFolder(pioneer, engine, [from], "Elsewhere")
                                                    : browse.renamePlaylist(pioneer, engine, from, "Elsewhere", [from]), browse.errorMessage);
            tryCompare(browse, "busy", false, 60000);
            verify(browse.errorMessage.indexOf("There is already a playlist or folder that reads \"Elsewhere\"") === 0, browse.errorMessage);
            compare(session.pendingCount, 0);
        }

        // The ids may be another playlist's by now, so it is said (#443).
        const notes = [];
        browse.stagedWithNote.connect((message) => notes.push(message));
        rename(data.titles, data.to, data.folder);
        verify(notes.some((n) => n.indexOf("\"" + data.titles[0] + "\" and \"" + data.to + "\" are one playlist to Seabass once you Save.") === 0),
               JSON.stringify(notes));
        save();
        const name = data.titles[0] === "Holder" ? "Box" : "Holder";
        rename([name, "Mine"], name + " tracks", false);
        save();
        found = rows().filter((d) => /^(Holder|Box)/.test(d.name));
        verify(found.every((d) => d.conflict === "" && d.heldBy === ""), JSON.stringify(found.map((d) => d.name + d.conflict)));
        verify(found.every((d) => d.name === name || d.name === name + "/Sub"), JSON.stringify(found.map((d) => d.name)));
        const other = name === "Box" ? "Holder" : "Box";
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            verify(!stickFixture.playlistsIn(stick, library).some((p) => p === other || p.indexOf(other + "/") === 0),
                   library + " has nothing left at " + other);
        }
    }

    // #443: "é" as one letter and as "e" with a mark after it look the same,
    // and are two names. One conflict in place of the two rows that would
    // each call the other's missing, and what it says to do ends it.
    function test_anAccentStoredInTwoWaysIsAConflict_data() {
        return [
            {tag: "Engine's in two", engineInTwo: true, folder: false, where: "Engine DJ"},
            {tag: "rekordbox's in two", engineInTwo: false, folder: false, where: "rekordbox and OneLibrary"},
            {tag: "a folder's", engineInTwo: false, folder: true, where: "rekordbox and OneLibrary"},
        ];
    }
    function test_anAccentStoredInTwoWaysIsAConflict(data) {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const both = ["rekordbox", "onelibrary"];
        const inOne = "Caf\u00e9";
        const inTwo = "Cafe\u0301";
        const pioneerName = data.engineInTwo ? inOne : inTwo;
        const engineName = data.engineInTwo ? inTwo : inOne;
        const titlesOf = (name) => data.folder ? [name, "Sets"] : [name];
        const files = stickFixture.plantPlaylist(stick, titlesOf(pioneerName).join("/"), both, 2, titlesOf(pioneerName));
        compare(files.length, 2);
        verify(stickFixture.plantEnginePlaylistOf(stick, titlesOf(engineName), files, []), "Engine's");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer), "TESTSTICK");
        session.discard();
        const check = () => {
            const page = createTemporaryObject(stickPageComponent, testCase, {rekordboxPath: pioneer, enginePath: engine});
            const controller = page.consistencyController;
            tryVerify(() => !controller.busy, 300000, "the check finishes");
            compare(controller.playlistsError, "");
            return controller;
        };
        const rowsIn = (controller) => controller.playlistDifferences.filter((d) => d.name.normalize("NFC").indexOf(inOne) === 0);
        const controller = check();
        const rows = rowsIn(controller);
        compare(rows.length, 1, JSON.stringify(rows.map((d) => d.name)));
        compare(rows[0].name, inOne);
        compare(rows[0].references.length, 0, "nothing to follow");
        compare(rows[0].staged, "", "nothing chosen");
        verify(rows[0].conflict.indexOf("open Rename for the one in " + data.where + " in Browse and confirm the name as it is") > 0,
               rows[0].conflict);
        controller.alignPlaylist(inOne, "engine");
        compare(controller.errorMessage, rows[0].conflict, "it says why");
        compare(session.pendingCount, 0, "nothing staged");

        const browse = createTemporaryObject(browseEditComponent, testCase);
        verify(data.folder ? browse.renameFolder(pioneer, engine, [inTwo], inTwo)
                           : browse.renamePlaylist(pioneer, engine, inTwo, inTwo, [inTwo]), browse.errorMessage);
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "");
        compare(session.pendingCount, 1, "staged");
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(session.pendingCount, 0, JSON.stringify(summary));
        compare(rowsIn(check()).length, 0, "the same in every library");
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            const there = stickFixture.playlistsIn(stick, library);
            verify(there.indexOf(titlesOf(inOne).join("/")) >= 0, library);
            verify(!there.some((p) => p.indexOf(inTwo) === 0), library + " has the other no more");
        }
    }

    // #443: both of them in rekordbox: which one another library's is, only
    // the person knows. Another name for one of them ends it.
    function test_bothWaysToStoreAnAccentInOneLibrary() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const inOne = "Caf\u00e9";
        const inTwo = "Cafe\u0301";
        const files = stickFixture.plantPlaylist(stick, inOne, ["rekordbox", "onelibrary"], 2);
        compare(files.length, 2);
        compare(stickFixture.plantPlaylist(stick, inTwo, ["rekordbox"], 1).length, 1);
        verify(stickFixture.plantEnginePlaylistOf(stick, [inOne], files, []), "Engine's");
        const rows = () => {
            const page = createTemporaryObject(stickPageComponent, testCase,
                                               {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
            const controller = page.consistencyController;
            tryVerify(() => !controller.busy, 300000, "the check finishes");
            return controller.playlistDifferences;
        };
        const conflicts = rows().filter((d) => d.name.normalize("NFC") === inOne);
        compare(conflicts.length, 1, JSON.stringify(conflicts.map((d) => d.name)));
        verify(conflicts[0].conflict.indexOf("give one of them another name in Browse") > 0, conflicts[0].conflict);
        verify(conflicts[0].conflict.indexOf("rekordbox has it twice") > 0, conflicts[0].conflict);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"), "TESTSTICK");
        session.discard();
        const browse = createTemporaryObject(browseEditComponent, testCase);
        verify(browse.renamePlaylist(stick + "/PIONEER", stick + "/Engine Library", inTwo, "Cellar", [inTwo]), browse.errorMessage);
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "", "Browse can tell them apart");
        compare(session.pendingCount, 1);
        session.discard();
    }

    // #443: the folder's name has its accent in two everywhere, so typing
    // never gave the tracks playlist the very name Seabass had given it, and
    // the conflict about it never ended.
    function test_theTracksPlaylistGetsItsNameBackWithTheFoldersAccent() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const both = ["rekordbox", "onelibrary"];
        const inTwo = "Cafe\u0301";
        for (const library of both) {
            verify(stickFixture.plantFolder(stick, inTwo, library), library);
        }
        const files = stickFixture.plantPlaylist(stick, inTwo + "/" + inTwo + " tracks", both, 3, [inTwo, inTwo + " tracks"]);
        compare(files.length, 3);
        verify(stickFixture.plantEnginePlaylistOf(stick, [inTwo], [files[0]], []), "Engine's");
        verify(stickFixture.pairTracksChild(stick, inTwo, inTwo, inTwo), "paired");
        verify(stickFixture.renamePlaylistIn(stick, both, [inTwo, inTwo + " tracks"], "Mine"));
        const conflicts = () => {
            const page = createTemporaryObject(stickPageComponent, testCase, {rekordboxPath: pioneer, enginePath: engine});
            const controller = page.consistencyController;
            tryVerify(() => !controller.busy, 300000, "the check finishes");
            compare(controller.playlistsError, "");
            return controller.playlistDifferences.filter((d) => d.conflict !== "").map((d) => d.conflict);
        };
        const before = conflicts();
        compare(before.length, 1, JSON.stringify(before));
        verify(before[0].indexOf("rename \"Mine\" to \"" + inTwo + " tracks\" in Browse") > 0, before[0]);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer), "TESTSTICK");
        session.discard();
        const browse = createTemporaryObject(browseEditComponent, testCase);
        verify(browse.renamePlaylist(pioneer, engine, inTwo + "/Mine", "Caf\u00e9 tracks", [inTwo, "Mine"]), browse.errorMessage);
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "");
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(session.pendingCount, 0, JSON.stringify(summary));
        compare(conflicts().length, 0, "told by its name again");
    }

    // #443: the tracks playlist Seabass made is one folder further down.
    // Following Engine would make a second one, and following the moved one
    // would make it in Engine as well: both rows wait and say so, and either
    // way the text names ends it.
    function test_aTracksPlaylistFurtherDownWaits_data() {
        return [
            {tag: "moved back", moved: ["rekordbox", "onelibrary"], back: true},
            {tag: "moved back, in rekordbox alone", moved: ["rekordbox"], back: true},
            {tag: "given another name", moved: ["rekordbox", "onelibrary"], back: false},
        ];
    }
    function test_aTracksPlaylistFurtherDownWaits(data) {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const both = ["rekordbox", "onelibrary"];
        const child = ["Holder", "Holder tracks"];
        const deeper = ["Holder", "Old", "Holder tracks"];
        for (const library of both) {
            verify(stickFixture.plantFolder(stick, "Holder", library), library);
        }
        const files = stickFixture.plantPlaylist(stick, child.join("/"), both, 2, child);
        compare(files.length, 2);
        compare(stickFixture.plantPlaylist(stick, "Holder/Old/Sets", both, 1, ["Holder", "Old", "Sets"]).length, 1);
        verify(stickFixture.plantEnginePlaylistOf(stick, ["Holder"], files, []), "Engine's Holder");
        verify(stickFixture.pairTracksChild(stick, "Holder", "Holder", "Holder"), "paired");
        for (const library of data.moved) {
            verify(stickFixture.movePlaylistIn(stick, library, child, ["Holder", "Old"]), library);
        }
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer), "TESTSTICK");
        session.discard();
        const check = () => {
            const page = createTemporaryObject(stickPageComponent, testCase, {rekordboxPath: pioneer, enginePath: engine});
            const controller = page.consistencyController;
            tryVerify(() => !controller.busy, 300000, "the check finishes");
            compare(controller.playlistsError, "");
            return controller;
        };
        const rowOf = (controller, name) => controller.playlistDifferences.find((d) => d.name === name);
        const controller = check();
        for (const name of ["Holder", deeper.join("/")]) {
            const row = rowOf(controller, name);
            verify(row !== undefined, name + " differs");
            compare(row.conflict, "");
            compare(row.staged, "", "nothing chosen");
            verify(row.heldBy.indexOf("\"Holder/Old/Holder tracks\"") > 0, name + ": " + row.heldBy);
            verify(row.heldBy.indexOf("move it back into \"Holder\" in Browse") > 0, row.heldBy);
            controller.alignPlaylist(name, name === "Holder" ? "engine" : "rekordbox");
            compare(controller.errorMessage, row.heldBy, "it says why");
            compare(session.pendingCount, 0, "nothing staged");
        }
        compare(rowOf(controller, "Holder/Old/Sets").heldBy, "", "another playlist there does not wait");

        const browse = createTemporaryObject(browseEditComponent, testCase);
        verify(data.back ? browse.movePlaylist(pioneer, engine, deeper, ["Holder"], "")
                         : browse.renamePlaylist(pioneer, engine, deeper.join("/"), "Mine", deeper), browse.errorMessage);
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "");
        compare(session.pendingCount, 1, "staged");
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(session.pendingCount, 0, JSON.stringify(summary));
        const after = check();
        verify(rowOf(after, deeper.join("/")) === undefined, "not there any more");
        if (data.back) {
            verify(rowOf(after, "Holder") === undefined, "the same in every library");
        } else {
            compare(rowOf(after, "Holder").heldBy, "", "Holder can be followed");
            compare(rowOf(after, "Holder/Old/Mine").heldBy, "", "and so can the person's own");
        }
    }

    // #443: Save would refuse these, and with them everything that waits, so
    // Browse says it at once. An order within the folder writes no path.
    function test_aPlaylistWithASmartPlaylistUnderItIsNotStaged() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const name of ["Q", "Other", "Third"]) {
            compare(stickFixture.plantPlaylist(stick, name, all, 1).length, 1);
        }
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.plantFolder(stick, "Holder", library), library);
        }
        verify(stickFixture.plantEngineSmartlist(stick, ["Q"]));
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer), "TESTSTICK");
        session.discard();
        const browse = createTemporaryObject(browseEditComponent, testCase);
        const settled = () => {
            tryCompare(browse, "busy", false, 60000);
            return browse.errorMessage;
        };
        const why = ": Engine DJ files a smart playlist under it, which would lose its place; move that smart playlist "
                    + "elsewhere in Engine DJ first.";
        verify(browse.renamePlaylist(pioneer, engine, "Q", "Q 2", ["Q"]));
        compare(settled(), "\"Q\" is not renamed" + why);
        verify(browse.movePlaylist(pioneer, engine, ["Q"], ["Holder"], ""));
        compare(settled(), "\"Q\" is not moved" + why);
        compare(session.pendingCount, 0);
        verify(browse.movePlaylist(pioneer, engine, ["Q"], [], "Other"));
        compare(settled(), "");
        // Not "Other", which the waiting order goes by.
        verify(browse.renamePlaylist(pioneer, engine, "Third", "Third 2", ["Third"]), browse.errorMessage);
        compare(settled(), "");
        compare(session.pendingCount, 2);
        session.discard();
    }

    // #420: a new Engine library gave Holder's id to "House", which
    // rekordbox and OneLibrary have as well: following it makes no second
    // one, so it does not wait for the conflict.
    function test_aPlaylistEveryLibraryHasIsNotHeld() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const both = ["rekordbox", "onelibrary"];
        for (const library of both) {
            verify(stickFixture.plantFolder(stick, "Holder", library), library);
        }
        compare(stickFixture.plantPlaylist(stick, "Holder/Holder tracks", both, 3, ["Holder", "Holder tracks"]).length, 3);
        const files = stickFixture.plantPlaylist(stick, "House", both, 2);
        compare(files.length, 2);
        verify(stickFixture.plantEnginePlaylistOf(stick, ["House"], [files[0]], []), "one track apart");
        compare(stickFixture.shareWithEngine(stick, files).length, 2);
        verify(stickFixture.pairTracksChild(stick, "Holder", "Holder", "House"), "paired");
        verify(stickFixture.renamePlaylistIn(stick, both, ["Holder", "Holder tracks"], "Mine"));
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        const rowOf = (name) => controller.playlistDifferences.find((d) => d.name === name);
        verify(rowOf("Holder").conflict.indexOf("\"House\"") > 0, "asked about: " + rowOf("Holder").conflict);
        compare(rowOf("House").heldBy, "", "and not held");
        controller.alignPlaylist("House", "rekordbox");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"), "TESTSTICK");
        compare(controller.errorMessage, "");
        compare(session.pendingCount, 1, "staged");
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(session.pendingCount, 0, JSON.stringify(summary));
        compare(stickFixture.enginePlaylistTrackIds(stick, "House").length, 2, "Engine has both now");
    }

    // #327/#328: a playlist inside a folder, followed from rekordbox, is
    // made inside that folder in OneLibrary. Only Engine builds folders it
    // lacks, and the fixture's Engine shares no tracks with the other two,
    // so it cannot be the target here; rekordbox's writer refuses a "/"
    // inside a title, so no slash title either. This covers the titles'
    // wiring only as far as the create path takes them.
    function test_aPlaylistInAFolderIsCreatedInThatFolder() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        verify(stickFixture.plantFolder(stick, "Folder", "rekordbox"), "rekordbox's Folder");
        verify(stickFixture.plantFolder(stick, "Folder", "onelibrary"), "OneLibrary's Folder");
        compare(stickFixture.plantPlaylist(stick, "Folder/X", ["rekordbox"], 3, ["Folder", "X"]).length, 3, "Folder/X in rekordbox");
        verify(stickFixture.playlistsIn(stick, "onelibrary").indexOf("Folder/X") < 0, "precondition");
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        compare(controller.playlistsError, "");
        const row = controller.playlistDifferences.find((d) => d.name === "Folder/X");
        verify(row !== undefined && row.missingSomewhere, "listed, missing in OneLibrary");
        controller.alignPlaylist("Folder/X", "rekordbox");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"), "TESTSTICK");
        verify(session !== null && session.pendingCount === 1);
        let summary = null;
        session.saveFinished.connect((result) => { summary = result; });
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        compare(summary.error, "", "the save wrote it: " + JSON.stringify(summary));
        tryVerify(() => !controller.busy && controller.playlistsChecked, 300000, "the rescan finishes");
        verify(stickFixture.playlistsIn(stick, "onelibrary").indexOf("Folder/X") >= 0, "OneLibrary has Folder/X");
        const after = controller.playlistDifferences.find((d) => d.name === "Folder/X");
        verify(after === undefined || after.sides.find((x) => x.format === "onelibrary").members === 3,
               "with its three tracks: " + JSON.stringify(after));
    }

    // #327 with Engine as the target: rekordbox and OneLibrary hold
    // "Folder/X", Engine has no "Folder". The playlist's three tracks get
    // Engine rows (shareWithEngine), so the full scan finds X missing in
    // Engine only, with rekordbox's own node titles; following rekordbox
    // builds the folder in Engine from them and X inside it with the
    // three tracks, and leaves export.pdb as it was. A follow without the titles is
    // refused when staged (test_aFollowWithoutTitlesIsRefusedWhenStaged). OneLibrary as the
    // reference with a "/" inside a title is not here: OneLibrary's
    // writer refuses to create such a name (align_playlist_change_test
    // case 5d covers that title on the change itself).
    function test_aPlaylistInAFolderIsFollowedIntoEngine() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        verify(stickFixture.plantFolder(stick, "Folder", "rekordbox"), "rekordbox's Folder");
        verify(stickFixture.plantFolder(stick, "Folder", "onelibrary"), "OneLibrary's Folder");
        const files = stickFixture.plantPlaylist(stick, "Folder/X", ["rekordbox", "onelibrary"], 3, ["Folder", "X"]);
        compare(files.length, 3, "Folder/X in rekordbox and OneLibrary");
        const ids = stickFixture.shareWithEngine(stick, files);
        compare(ids.length, 3, "Engine lists the three tracks");
        const hasNode = (titles) => stickFixture.engineNodeTitles(stick).filter(
            (t) => JSON.stringify(t) === JSON.stringify(titles)).length;
        compare(hasNode(["Folder"]), 0, "precondition: Engine has no Folder");
        const pdb = stick + "/PIONEER/rekordbox/export.pdb";
        const pdbBefore = stickFixture.sha256(pdb);
        verify(pdbBefore.length > 0);

        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        compare(controller.playlistsError, "");
        const row = controller.playlistDifferences.find((d) => d.name === "Folder/X");
        verify(row !== undefined && row.missingSomewhere, "listed, missing in Engine: " + JSON.stringify(row));
        compare(controller.playlistTitlesForTesting("Folder/X", "rekordbox"), ["Folder", "X"],
                "the finding carries rekordbox's node titles");
        controller.alignPlaylist("Folder/X", "rekordbox");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"), "TESTSTICK");
        verify(session !== null && session.pendingCount === 1);
        let summary = null;
        session.saveFinished.connect((result) => { summary = result; });
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        compare(summary.error, "", "the save wrote it: " + JSON.stringify(summary));
        tryVerify(() => !controller.busy && controller.playlistsChecked, 300000, "the rescan finishes");

        compare(hasNode(["Folder"]), 1, "Engine has the folder, once");
        compare(hasNode(["Folder", "X"]), 1, "and X inside it");
        // The three tracks, in rekordbox's order (#334).
        compare(stickFixture.enginePlaylistTrackIds(stick, "Folder/X"), ids, "the three tracks, in the reference's order");
        compare(stickFixture.sha256(pdb), pdbBefore, "export.pdb untouched");
        const after = controller.playlistDifferences.find((d) => d.name === "Folder/X");
        verify(after === undefined, "nothing left to compare: " + JSON.stringify(after));
    }

    // Following rekordbox's top-level "Crate/Own" leaves Engine's Own in
    // the folder Crate alone: another playlist that only reads the same
    // (#324). OneLibrary's, the same playlist, gets the track it lacks. The
    // row says which library is left alone.
    function test_aFollowLeavesAnotherPlaylistOfTheSameSpelling() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const files = stickFixture.plantPlaylist(stick, "Crate/Own", ["rekordbox"], 2, ["Crate/Own"]);
        compare(files.length, 2);
        // OneLibrary's has the first of the two. Seabass makes no name with
        // a "/" there yet, so it is made under another and named after.
        compare(stickFixture.plantPlaylist(stick, "Planted", ["onelibrary"], 1).length, 1);
        verify(stickFixture.nameOneLibraryPlaylist(stick, "Planted", "Crate/Own"));
        compare(stickFixture.shareWithEngine(stick, files).length, 2, "Engine has the tracks, not in its playlist");
        verify(stickFixture.plantEnginePlaylistWithItsOwnTrack(stick, ["Crate", "Own"], "engines.mp3").length > 0);
        const engines = stickFixture.enginePlaylistTrackIds(stick, "Crate/Own");
        compare(engines.length, 1, "precondition");
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        compare(controller.playlistsError, "");
        const row = controller.playlistDifferences.find((d) => d.name === "Crate/Own");
        verify(row !== undefined, "listed");
        const follow = row.references.find((r) => r.format === "rekordbox");
        compare(follow.creates.length, 0, JSON.stringify(follow));
        compare(JSON.stringify(follow.leavesAlone), JSON.stringify(["Engine DJ"]));
        compare(follow.adds, 1, "OneLibrary's one, none for Engine");
        controller.alignPlaylist("Crate/Own", "rekordbox");
        verify(controller.statusMessage.indexOf("In Engine DJ it is another playlist, with other folders and another name "
                                                + "that only read the same, and it stays.") >= 0, controller.statusMessage);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"), "TESTSTICK");
        verify(session !== null && session.pendingCount === 1);
        let summary = null;
        session.saveFinished.connect((result) => { summary = result; });
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        compare(summary.error, "", JSON.stringify(summary));
        tryVerify(() => !controller.busy && controller.playlistsChecked, 300000, "the rescan finishes");
        compare(stickFixture.enginePlaylistTrackIds(stick, "Crate/Own"), engines, "Engine's holds what it held");
        compare(stickFixture.playlistTrackCountIn(stick, "onelibrary", "Crate/Own"), 2, "OneLibrary's has both");
        // Nothing is left to follow either way.
        const after = controller.playlistDifferences.find((d) => d.name === "Crate/Own");
        verify(after !== undefined, "still listed: the two are not the same");
        for (const r of after.references) {
            compare(r.adds + r.removes + r.swaps + r.creates.length, 0, JSON.stringify(r));
        }
    }

    // #324: the same follow without the reference's titles (a scan that
    // could not read them) cannot tell a playlist inside "Folder" from one
    // named "Folder/X", so the save would refuse the create. It is refused
    // when staged, before the save takes its backups, with the next step.
    function test_aFollowWithoutTitlesIsRefusedWhenStaged() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        verify(stickFixture.plantFolder(stick, "Folder", "rekordbox"), "rekordbox's Folder");
        verify(stickFixture.plantFolder(stick, "Folder", "onelibrary"), "OneLibrary's Folder");
        const files = stickFixture.plantPlaylist(stick, "Folder/X", ["rekordbox", "onelibrary"], 3, ["Folder", "X"]);
        compare(files.length, 3, "Folder/X in rekordbox and OneLibrary");
        compare(stickFixture.shareWithEngine(stick, files).length, 3, "Engine lists the three tracks");
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        compare(controller.playlistsError, "");
        const row = controller.playlistDifferences.find((d) => d.name === "Folder/X");
        verify(row !== undefined && row.missingSomewhere, "listed, missing in Engine: " + JSON.stringify(row));
        controller.forgetPlaylistTitlesForTesting("Folder/X", "rekordbox");
        controller.alignPlaylist("Folder/X", "rekordbox");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"), "TESTSTICK");
        verify(session === null || session.pendingCount === 0, "nothing staged");
        verify(controller.errorMessage.indexOf("without its titles") >= 0, "says why: " + controller.errorMessage);
        verify(controller.errorMessage.indexOf("Open this page again") >= 0, "and what to do: " + controller.errorMessage);
    }

    // A playlist only some libraries have, on a real scan of a fixture
    // copy (Sebastian 2026-10-17: it came back after every save). Planted
    // in rekordbox only, following rekordbox creates it in OneLibrary with
    // the same tracks; planted in rekordbox and OneLibrary, Delete Playlist
    // takes it out of both and the rescan lists it nowhere. The fixture's
    // Engine library shares no file with the other two, so Engine gets no
    // copy: a playlist there could hold none of these tracks.
    function test_aPlaylistMissingSomewhereIsCreatedOrDeleted() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const followed = stickFixture.plantPlaylist(stick, "Planted Follow", ["rekordbox"], 3);
        compare(followed.length, 3, "planted in rekordbox");
        const deleted = stickFixture.plantPlaylist(stick, "Planted Delete", ["rekordbox", "onelibrary"], 2);
        compare(deleted.length, 2, "planted in rekordbox and OneLibrary");
        verify(stickFixture.playlistsIn(stick, "onelibrary").indexOf("Planted Follow") < 0, "precondition");
        verify(stickFixture.playlistsIn(stick, "onelibrary").indexOf("Planted Delete") >= 0, "precondition");

        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        compare(controller.playlistsError, "");
        const find = (name) => controller.playlistDifferences.find((d) => d.name === name);
        const side = (row, format) => row.sides.find((x) => x.format === format);

        const follow = find("Planted Follow");
        verify(follow !== undefined && follow.missingSomewhere, "listed as missing somewhere");
        const reference = follow.references.find((r) => r.format === "rekordbox");
        verify(reference !== undefined, "rekordbox can be followed: " + JSON.stringify(follow.references));
        compare(reference.creates.length, 1, JSON.stringify(reference));
        compare(reference.creates[0], "OneLibrary");
        compare(reference.createdTracks, 3);
        verify(follow.references.every((r) => r.format === "rekordbox"), "a library without it is no reference");

        const libraryId = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        const session = EditSessionRegistry.sessionFor(libraryId, "TESTSTICK");
        const save = () => {
            let summary = null;
            const done = (result) => { summary = result; };
            session.saveFinished.connect(done);
            session.save();
            tryVerify(() => summary !== null, 120000, "the save finishes");
            session.saveFinished.disconnect(done);
            compare(summary.error, "", "the save wrote it: " + JSON.stringify(summary));
            tryVerify(() => !controller.busy && controller.playlistsChecked, 300000, "the rescan finishes");
        };

        // One resolution per playlist: following replaces a staged delete.
        deleteEverywhere(controller, "Planted Follow");
        compare(find("Planted Follow").staged, "delete");
        controller.alignPlaylist("Planted Follow", "rekordbox");
        compare(find("Planted Follow").staged, "rekordbox");
        verify(session !== null);
        compare(session.pendingCount, 1, "the follow alone");
        save();
        verify(stickFixture.playlistsIn(stick, "onelibrary").indexOf("Planted Follow") >= 0, "OneLibrary has it now");
        // Still listed, since Engine lacks it, but only Engine, and
        // nothing is left to follow.
        const after = find("Planted Follow");
        verify(after !== undefined, "Engine still lacks it");
        verify(side(after, "onelibrary").hasPlaylist, JSON.stringify(after));
        compare(side(after, "onelibrary").members, 3, "the three tracks: " + JSON.stringify(after));
        compare(side(after, "onelibrary").lacking.length, 0);
        compare(side(after, "rekordbox").lacking.length, 0);
        verify(!side(after, "engine").hasPlaylist);
        verify(after.references.every((r) => r.adds + r.removes + r.swaps === 0 && r.creates.length === 0),
               "nothing left to do: " + JSON.stringify(after.references));

        verify(find("Planted Delete") !== undefined, "the other planted playlist is listed");
        deleteEverywhere(controller, "Planted Delete");
        compare(find("Planted Delete").staged, "delete", "staged as a delete");
        verify(controller.statusMessage.indexOf("Staged deleting \"Planted Delete\" from rekordbox and OneLibrary.") === 0,
               controller.statusMessage);
        compare(session.pendingCount, 1);
        save();
        compare(find("Planted Delete"), undefined, "gone from the list after the rescan");
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Planted Delete") < 0, "not in " + library);
        }
        verify(stickFixture.playlistsIn(stick, "rekordbox").indexOf("Planted Follow") >= 0, "the other stays");
    }

    // Delete Playlist reads the stick off the GUI thread: the controller
    // names the playlist it reads for until it is done, and stages nothing
    // before.
    function deleteEverywhere(controller, name) {
        controller.deletePlaylistEverywhere(name);
        compare(controller.deletingPlaylist, name, "read off the GUI thread");
        tryCompare(controller, "deletingPlaylist", "", 60000, "the lookup finishes");
    }

    // One lookup at a time, and only about what the page lists: a second
    // Delete Playlist while the first reads starts nothing, and a lookup
    // that a rescan has overtaken stages nothing.
    function test_deleteEverywhereReadsOnceAndOnlyForTheFindingsItWasAskedOf() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        compare(stickFixture.plantPlaylist(stick, "Planted One", ["rekordbox"], 1).length, 1);
        compare(stickFixture.plantPlaylist(stick, "Planted Two", ["rekordbox"], 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        // Clean before the page reads: the fixture's copies share a library id.
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer), "TESTSTICK");
        verify(session !== null);
        session.discard();
        const page = createTemporaryObject(stickPageComponent, testCase, {rekordboxPath: pioneer, enginePath: engine});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        compare(controller.playlistsError, "");
        const find = (name) => controller.playlistDifferences.find((d) => d.name === name);
        verify(find("Planted One") !== undefined && find("Planted Two") !== undefined, "both listed");

        controller.deletePlaylistEverywhere("Planted One");
        compare(controller.deletingPlaylist, "Planted One");
        controller.deletePlaylistEverywhere("Planted Two");
        compare(controller.deletingPlaylist, "Planted One", "the second click starts no second read");
        tryCompare(controller, "deletingPlaylist", "", 60000);
        compare(find("Planted One").staged, "delete");
        compare(find("Planted Two").staged, "", "the second click staged nothing");
        compare(session.pendingCount, 1);

        // A rescan comes before the lookup's answer: the findings it was
        // asked of are gone, so nothing is staged from it.
        controller.deletePlaylistEverywhere("Planted Two");
        compare(controller.deletingPlaylist, "Planted Two");
        controller.scan(pioneer, engine, "");
        tryCompare(controller, "deletingPlaylist", "", 60000);
        compare(session.pendingCount, 1, "nothing staged from the overtaken lookup");
        compare(controller.statusMessage, "\"Planted Two\" is not deleted: the stick was checked again while Seabass "
                + "read it. Choose Delete Playlist again if you still want it gone.", "and said so");
        tryVerify(() => !controller.busy, 300000, "the rescan finishes");
        compare(session.pendingCount, 1, "still nothing");
        verify(find("Planted Two") === undefined || find("Planted Two").staged === "", "Two is not staged");
        session.discard();
    }

    // A later choice for the playlist while Delete Playlist reads, or a
    // discard, wins: the read's answer is dropped and stages nothing.
    function test_aLaterChoiceCancelsTheDeleteBeingRead() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        compare(stickFixture.plantPlaylist(stick, "Planted Late", ["rekordbox"], 1).length, 1);
        compare(stickFixture.plantPlaylist(stick, "Planted Other", ["rekordbox"], 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer), "TESTSTICK");
        verify(session !== null);
        session.discard();
        const page = createTemporaryObject(stickPageComponent, testCase, {rekordboxPath: pioneer, enginePath: engine});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        const find = (name) => controller.playlistDifferences.find((d) => d.name === name);
        verify(find("Planted Late") !== undefined, "listed");
        verify(find("Planted Late").references.some((r) => r.format === "rekordbox"), "rekordbox can be followed");

        // Delete Playlist, then Match rekordbox before the read is done.
        controller.deletePlaylistEverywhere("Planted Late");
        compare(controller.deletingPlaylist, "Planted Late");
        controller.alignPlaylist("Planted Late", "rekordbox");
        compare(find("Planted Late").staged, "rekordbox");
        tryCompare(controller, "deletingPlaylist", "", 60000);
        compare(find("Planted Late").staged, "rekordbox", "the match stays, no delete over it");
        compare(session.pendingCount, 1);

        // Then unstaged before the read is done.
        controller.unstagePlaylist("Planted Late");
        controller.deletePlaylistEverywhere("Planted Late");
        compare(controller.deletingPlaylist, "Planted Late");
        controller.unstagePlaylist("Planted Late");
        tryCompare(controller, "deletingPlaylist", "", 60000);
        compare(find("Planted Late").staged, "", "unstaged stays unstaged");
        compare(session.pendingCount, 0);

        // Then Discard All before the read is done (another edit staged,
        // as Discard All needs one).
        controller.alignPlaylist("Planted Other", "rekordbox");
        compare(session.pendingCount, 1);
        controller.deletePlaylistEverywhere("Planted Late");
        compare(controller.deletingPlaylist, "Planted Late");
        session.discard();
        compare(session.pendingCount, 0);
        tryCompare(controller, "deletingPlaylist", "", 60000);
        compare(find("Planted Late").staged, "", "nothing staged after a discard");
        compare(find("Planted Other").staged, "");
        compare(session.pendingCount, 0);

        // Untouched, the read still stages the delete.
        deleteEverywhere(controller, "Planted Late");
        compare(find("Planted Late").staged, "delete");
        compare(session.pendingCount, 1);
        session.discard();

        // Another stick opened before the read is done: dropped, and said.
        const other = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(other.length > 0, "the fixture must copy");
        controller.deletePlaylistEverywhere("Planted Late");
        compare(controller.deletingPlaylist, "Planted Late");
        controller.scan(other + "/PIONEER", other + "/Engine Library", "");
        tryCompare(controller, "deletingPlaylist", "", 60000);
        compare(controller.statusMessage, "\"Planted Late\" is not deleted: another stick was opened while Seabass read "
                + "it. Choose Delete Playlist again on that stick if you still want it gone.");
        compare(session.pendingCount, 0, "nothing staged on the first stick");
        tryVerify(() => !controller.busy, 300000, "the other stick's check finishes");
    }

    Component {
        id: browseEditComponent
        PlaylistEditController {}
    }

    // A match the session refuses (Browse's batch waits) takes nothing
    // back: the delete being read still stages once Browse's batch is
    // gone.
    function test_aRefusedMatchKeepsTheChoiceBefore() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        compare(stickFixture.plantPlaylist(stick, "Planted Kept", ["rekordbox"], 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer), "TESTSTICK");
        verify(session !== null);
        session.discard();
        const page = createTemporaryObject(stickPageComponent, testCase, {rekordboxPath: pioneer, enginePath: engine});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        const find = (name) => controller.playlistDifferences.find((d) => d.name === name);
        verify(find("Planted Kept") !== undefined, "listed");
        verify(find("Planted Kept").references.some((r) => r.format === "rekordbox"), "rekordbox can be followed");

        // Browse's batch waits while the delete is read.
        const browse = createTemporaryObject(browseEditComponent, testCase);
        verify(browse.createPlaylist(pioneer, engine, "Browse Made"), browse.errorMessage);
        tryVerify(() => browse.isNewPlaylistStaged("Browse Made"), 60000, "Browse's create is staged");
        compare(session.editorOwner, "addcue");
        controller.deletePlaylistEverywhere("Planted Kept");
        compare(controller.deletingPlaylist, "Planted Kept");
        controller.alignPlaylist("Planted Kept", "rekordbox");
        compare(find("Planted Kept").staged, "", "the match is refused");
        browse.dropNewPlaylist("Browse Made");
        compare(session.pendingCount, 0, "Browse's batch is gone");
        tryCompare(controller, "deletingPlaylist", "", 60000);
        compare(find("Planted Kept").staged, "delete", "the delete read before the refused match stages");
        compare(session.pendingCount, 1);
        session.discard();
    }

    // A top-level "Crate/Own" in rekordbox and OneLibrary, Own in the folder
    // Crate in Engine: listed as one name, they are two playlists. Delete
    // Playlist cannot know which is meant and deletes neither (#324).
    function test_deleteEverywhereRefusesTwoPlaylistsOfOneSpelling() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const files = stickFixture.plantPlaylist(stick, "Crate/Own", ["rekordbox", "onelibrary"], 1, ["Crate/Own"]);
        compare(files.length, 1);
        compare(stickFixture.shareWithEngine(stick, files).length, 1, "Engine has the track, not in its own playlist");
        verify(stickFixture.plantEnginePlaylistWithItsOwnTrack(stick, ["Crate", "Own"], "engines.mp3").length > 0);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer), "TESTSTICK");
        verify(session !== null);
        session.discard();
        const page = createTemporaryObject(stickPageComponent, testCase, {rekordboxPath: pioneer, enginePath: engine});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        const find = (name) => controller.playlistDifferences.find((d) => d.name === name);
        verify(find("Crate/Own") !== undefined, "listed: they hold other tracks");
        deleteEverywhere(controller, "Crate/Own");
        compare(controller.errorMessage, "\"Crate/Own\" is not deleted: the playlists of that name in rekordbox, Engine DJ "
                + "and OneLibrary are not all the same one, they only read the same. Delete the one you mean in Browse.");
        compare(find("Crate/Own").staged, "");
        compare(session.pendingCount, 0, "nothing staged");
        session.discard();
    }

    // A library that cannot be read by the time Delete Playlist looks
    // (export.pdb gone, a folder in its place): not deleted anywhere, and
    // said why, rather than deleted from the libraries that still read.
    function test_deleteEverywhereRefusesWhileALibraryCannotBeRead() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        compare(stickFixture.plantPlaylist(stick, "Planted Gone", ["rekordbox", "onelibrary"], 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer), "TESTSTICK");
        verify(session !== null);
        session.discard();
        const page = createTemporaryObject(stickPageComponent, testCase, {rekordboxPath: pioneer, enginePath: engine});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        const find = (name) => controller.playlistDifferences.find((d) => d.name === name);
        verify(find("Planted Gone") !== undefined, "listed: Engine lacks it");
        verify(browseFixture.removeFile(pioneer + "/rekordbox/export.pdb"));
        verify(stickFixture.makeDirectory(pioneer + "/rekordbox/export.pdb"));
        deleteEverywhere(controller, "Planted Gone");
        compare(controller.errorMessage, "\"Planted Gone\" is not deleted: Seabass could not read the playlists of "
                + "rekordbox on this stick. Check the stick, then try again.");
        compare(find("Planted Gone").staged, "", "nothing staged");
        compare(session.pendingCount, 0);
    }

    // "Delete everywhere" of a name that in Engine is a playlist holding
    // others: Save leaves Engine's alone (the ones inside would go with
    // it), so the staged words name only the libraries it is deleted from
    // and say what stays, and the save's summary says it again. Nothing
    // but such a playlist: not staged, saying why.
    function test_deleteEverywhereNamesOnlyWhatItDeletes() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        compare(stickFixture.plantPlaylist(stick, "Holder", ["rekordbox"], 2).length, 2);
        // Engine's with tracks of their own, so the check lists them.
        compare(stickFixture.fillEnginePlaylist(stick, "Holder", 2), 2);
        verify(stickFixture.plantFolder(stick, "Holder", "engine"), "Engine's Holder holds Holder/Inside");
        compare(stickFixture.fillEnginePlaylist(stick, "Box", 1), 1);
        verify(stickFixture.plantFolder(stick, "Box", "engine"), "Engine's Box holds Box/Inside");
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        compare(controller.playlistsError, "");
        const find = (name) => controller.playlistDifferences.find((d) => d.name === name);
        const holder = find("Holder");
        verify(holder !== undefined && holder.missingSomewhere, "listed: OneLibrary lacks it");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"),
                                                       "TESTSTICK");
        verify(session !== null);

        verify(find("Box") !== undefined, "listed: only Engine has it");
        deleteEverywhere(controller, "Box");
        compare(controller.errorMessage, "\"Box\" is not deleted. In Engine DJ it holds other playlists, and it "
                + "stays with them. To delete it there, delete or move those and Save first.");
        verify(find("Box").staged !== "delete", "nothing staged for Box");

        deleteEverywhere(controller, "Holder");
        compare(controller.errorMessage, "");
        compare(find("Holder").staged, "delete");
        compare(controller.statusMessage, "Staged deleting \"Holder\" from rekordbox. Press Save to write it. In "
                + "Engine DJ it holds other playlists, and it stays with them. To delete it there, delete or move those "
                + "and Save first.");
        compare(session.pendingCount, 1, "Holder's delete alone");
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.notes, "\"Holder\" was not deleted in Engine DJ: there it holds other playlists, which a "
                + "delete would take with it. Delete or move those, Save, then delete it again.");
        verify(stickFixture.playlistsIn(stick, "rekordbox").indexOf("Holder") < 0, "deleted from rekordbox");
        const engine = stickFixture.playlistsIn(stick, "engine");
        // playlistsIn leaves a playlist holding others out: the one inside
        // is there, so Engine's Holder is too.
        verify(engine.indexOf("Holder/Inside") >= 0, "Engine's stay: " + engine);
        tryVerify(() => !controller.busy, 300000, "the rescan finishes");
    }

    // "Delete everywhere" of a name that is a folder in one library, which
    // a released build's row lists as a playlist there: the staged words
    // name only the libraries it is deleted from and say the folder stays,
    // the save leaves the folder, and its summary says so.
    function test_deleteEverywhereLeavesAFolderOfItsName() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const files = stickFixture.plantPlaylist(stick, "Crate", ["rekordbox"], 2);
        compare(files.length, 2);
        compare(stickFixture.fillEnginePlaylist(stick, "Crate", 2), 2);
        verify(stickFixture.plantFolder(stick, "Crate", "onelibrary"), "OneLibrary's Crate is a folder");
        // A row a released build wrote against it: Library Health lists the
        // folder as OneLibrary's playlist of that name, one track short.
        verify(stickFixture.addOneLibraryRow(stick, "Crate", files[0]), "a row against the folder");
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        compare(controller.playlistsError, "");
        const find = (name) => controller.playlistDifferences.find((d) => d.name === name);
        verify(find("Crate") !== undefined, "listed: OneLibrary's lacks a track");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"),
                                                       "TESTSTICK");
        verify(session !== null);

        deleteEverywhere(controller, "Crate");
        compare(controller.errorMessage, "");
        compare(find("Crate").staged, "delete");
        compare(controller.statusMessage, "Staged deleting \"Crate\" from rekordbox and Engine DJ. Press Save to write "
                + "it. In OneLibrary it is a folder, not a playlist, and it stays with everything in it.");
        compare(session.pendingCount, 1);
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.notes, "\"Crate\" was not deleted in OneLibrary: there it is a folder, not a playlist, and "
                + "it stays with everything in it.");
        for (const library of ["rekordbox", "engine"]) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Crate") < 0, "deleted from " + library);
        }
        verify(stickFixture.topLevelFoldersIn(stick, "onelibrary").indexOf("Crate") >= 0, "OneLibrary's folder stays");
        tryVerify(() => !controller.busy, 300000, "the rescan finishes");
    }

    // The stray-cue headline counts tracks, each audio file once, and
    // says what the rules are: a cue a library mirrors is a row in each,
    // and "214 cues sit at 0:00" read as 214 separate problems while
    // the rows also held cues up to two seconds in (Library Health
    // audit, 2026-10-04).
    // #57: rows the cue table check could not compare are not a clean
    // result. Content_id 392 given a cue kind Seabass does not know is
    // left alone, so nothing is listed, and the card still says so and
    // opens the page.
    function test_cueTablesNotComparedKeepTheCardOpen() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        verify(stickFixture.plantCueTableRow(stick, 392, 12, 1000).contentId === "392");
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy && controller.cueTablesChecked, 300000, "the check finishes");
        compare(controller.cueTableRowCount, 0);
        compare(controller.cueTableLeftAloneCount, 1);
        const card = findByObjectName(page, "cueTableCard");
        verify(card !== null && card.visible);
        compare(card.ok, false, "tables not compared are not healthy");
        verify(card.summary.indexOf("not compared") >= 0 && card.summary.indexOf("Every OneLibrary") < 0, card.summary);
        compare(card.actionLabel, "Review cue tables");
    }

    function test_theStrayCueHeadlineCountsTracks() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the check finishes");
        const rows = controller.junkCues.count;
        verify(rows > 0, "precondition: the fixture has stray cues");
        const tracks = controller.junkCues.trackCount();
        verify(tracks > 0 && tracks <= rows, "tracks " + tracks + " of " + rows + " rows");
        const card = findByObjectName(page, "junkCuesCard");
        verify(card.summary.indexOf(tracks + (tracks === 1 ? " track has" : " tracks have")) === 0, card.summary);
        verify(card.summary.indexOf(rows + (rows === 1 ? " cue" : " cues")) > 0, card.summary);
        verify(card.summary.indexOf("at 0:00") < 0, "not \"at 0:00\": the rules reach two seconds in");
    }

    // The legs, one per catalog, share the one bar (#58): a leg begins
    // with the chain's total and the count the legs before it reached,
    // and a leg answered from the catalog cache (the second check of the
    // same stick) does not reset either. Only the step is its own: the
    // last leg's step is not shown over the next one's first read.
    function test_eachCatalogContinuesTheOneBar() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const controller = createTemporaryObject(bareControllerComponent, testCase);
        controller.scan(stick + "/PIONEER", stick + "/Engine Library", "");
        tryVerify(() => !controller.busy, 300000, "the first check finishes");

        {
            const run = "warm";
            const legs = [];
            const record = () => legs.push({format: controller.scanningFormat, phase: controller.scanPhase,
                                            current: controller.scanCurrent, total: controller.scanTotal});
            controller.scanningFormatChanged.connect(record);
            controller.scan(stick + "/PIONEER", stick + "/Engine Library", "");
            tryVerify(() => !controller.busy, 300000, "the " + run + " check finishes");
            controller.scanningFormatChanged.disconnect(record);

            const started = legs.filter((leg) => leg.format.length > 0);
            compare(started.map((leg) => leg.format), ["rekordbox", "engine", "onelibrary"],
                    run + ": precondition: every leg ran");
            // The first leg counts the chain on its own thread, so at its
            // start the total is not known yet; every leg after it begins
            // with the chain's total and the count so far.
            for (let i = 0; i < started.length; ++i) {
                const leg = started[i];
                compare(leg.phase, "", run + ": " + leg.format + " starts with no step of its own yet: " + JSON.stringify(leg));
                if (i > 0) {
                    verify(leg.total > 0, run + ": " + leg.format + " begins with the chain's total: " + JSON.stringify(leg));
                    compare(leg.total, started[started.length - 1].total, run + ": " + leg.format + " keeps the chain's total");
                    verify(leg.current >= started[i - 1].current,
                           run + ": " + leg.format + " continues the count: " + JSON.stringify(started));
                }
            }
            compare(controller.scanTotal, started[started.length - 1].total, run + ": one total to the end");
            compare(controller.scanPhase, "", run + ": nothing is left standing once the check is done");
        }
    }

    // Cue points a little off the beat of their own library's grid, on the
    // cue-offsets stick (see tst_AlignCuePointsPage): measured once the
    // check has read the catalogs, counted in songs at the tolerance
    // Align Cue Points was left at, and measured again when that page
    // hands back, at whatever it was left at then.
    readonly property string cueOffsetsRoot: {
        const url = Qt.resolvedUrl("../fixtures/cue-offsets/stick").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: toleranceComponent
        CueAlignmentController {}
    }

    // Set when a test saves a tolerance of its own: put back after it even
    // when it fails half way, so no later test measures at it.
    property bool toleranceSaved: false

    function cleanup() {
        // A test that fails half way leaves its stand-ins behind, and the
        // next test would run against them: put them all back, whatever
        // the test got as far as doing (#290).
        controllerFixture.restoreFilesystemRepair();
        controllerFixture.releaseOtherInstanceHold();
        controllerFixture.restoreStickIdentityProbe();
        if (testCase.heldDirectWriteLibrary.length > 0) {
            EditSessionRegistry.leaveDirectWrite(testCase.heldDirectWriteLibrary);
            testCase.heldDirectWriteLibrary = "";
        }
        if (testCase.toleranceSaved) {
            testCase.toleranceSaved = false;
            const tolerance = createTemporaryObject(toleranceComponent, testCase);
            tolerance.toleranceMs = 20;
        }
    }

    function test_cuePointsOffTheBeatAreCountedInSongs() {
        const tolerance = createTemporaryObject(toleranceComponent, testCase);
        testCase.toleranceSaved = true;
        tolerance.toleranceMs = 20;  // saved, as the page saves it
        const stick = stickFixture.wholeStickCopy(testCase.cueOffsetsRoot);
        verify(stick.length > 0, "the fixture must copy");
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const measure = page.cueAlignmentController;
        const card = findByObjectName(page, "cueAlignmentCard");
        verify(card !== null && card.visible);
        tryVerify(() => !page.consistencyController.busy && measure.checked && !measure.busy, 300000,
                  "the check and the measure finish");
        compare(measure.errorMessage, "");
        // At 20 ms: rekordbox's two pads 2 and 3 ms off their click. The
        // Engine rows off by their file's MP3 offset are 26 ms and more.
        compare(measure.toleranceMs, 20);
        compare(measure.alignableSongCount, 2);
        compare(measure.heldSongCount, 0);
        compare(card.fixableCount, 2);
        compare(card.foundCount, 2);
        compare(card.ok, false);
        compare(card.actionLabel, "Review cue points");
        verify(card.summary.indexOf("2 tracks have cue points up to 20 ms off the beat") === 0, card.summary);
        verify(card.summary.indexOf("not moved") < 0, card.summary);

        // Align Cue Points left at 100 ms: the rows held back by the MP3
        // offset are counted too, apart, and not as fixable.
        tolerance.toleranceMs = 100;
        page.measureCueAlignment();
        tryVerify(() => measure.checked && !measure.busy && measure.toleranceMs === 100, 120000, "measured again");
        // Two songs each way, and none in both: a song one library can
        // align is not also counted as held back by the other.
        compare(measure.alignableSongCount, 2);
        compare(measure.heldSongCount, 2);
        compare(card.fixableCount, measure.alignableSongCount);
        compare(card.foundCount, measure.alignableSongCount + measure.heldSongCount);
        verify(card.summary.indexOf("up to 100 ms") > 0, card.summary);
        verify(card.summary.indexOf("listed but not moved") > 0, card.summary);

        // The next measure cannot read its catalog (a stick that went, or
        // a file that is not a catalog): the last list stays in the
        // controller, and the card must not show it.
        const unreadable = stickFixture.scratchDirectory() + "/unreadable/PIONEER";
        verify(stickFixture.makeDirectory(unreadable + "/rekordbox"));
        verify(stickFixture.writeText(unreadable + "/rekordbox/export.pdb", "not a catalog"));
        measure.scan(unreadable, "");
        tryVerify(() => !measure.busy && measure.errorMessage.length > 0, 120000, "the measure fails");
        compare(card.failed, true);
        compare(card.ok, false);
        compare(card.fixableCount, 0);
        compare(card.foundCount, 0);
        compare(card.actionLabel, "");
        compare(card.summary, measure.errorMessage);
        verify(measure.checked, "the last list is still there, which is what the card must not show");
    }

    SignalSpy {
        id: measuredSpy
        signalName: "scanChanged"
    }

    // Coming back from Align Cue Points measures again, since its save may
    // have moved cues; coming back from any other page does not.
    function test_cuePointsAreMeasuredAgainAfterTheirReview() {
        const stick = stickFixture.wholeStickCopy(testCase.cueOffsetsRoot);
        verify(stick.length > 0, "the fixture must copy");
        const stack = createTemporaryObject(crumbStackComponent, testCase);
        const page = stack.push(stickPageComponent, {rekordboxPath: stick + "/PIONEER",
                                                     enginePath: stick + "/Engine Library"}, StackView.Immediate);
        const measure = page.cueAlignmentController;
        const card = findByObjectName(page, "cueAlignmentCard");
        tryVerify(() => !page.consistencyController.busy && measure.checked && !measure.busy, 300000,
                  "the check and the measure finish");
        measuredSpy.clear();
        measuredSpy.target = measure;

        // Another page opened and closed: nothing is measured.
        stack.push(crumbFillerComponent, {}, StackView.Immediate);
        stack.pop(StackView.Immediate);
        wait(200);
        compare(measuredSpy.count, 0, "no measure after a page that is not the review");
        verify(!measure.busy);

        // The card's own review opened and closed: measured once more.
        card.actionRequested();
        stack.push(crumbFillerComponent, {}, StackView.Immediate);
        stack.pop(StackView.Immediate);
        tryCompare(measuredSpy, "count", 1, 120000, "measured again after the review");
        tryVerify(() => !measure.busy);

        // And only once for that review.
        stack.push(crumbFillerComponent, {}, StackView.Immediate);
        stack.pop(StackView.Immediate);
        wait(200);
        // Not busy either: a second measure would still be under way.
        verify(!measure.busy, "no second measure is running");
        compare(measuredSpy.count, 1, "the review is answered once");
        measuredSpy.target = null;
    }

    // A measure that failed (a save on another page held the library) is
    // made again on coming back, whichever page it was.
    function test_aFailedMeasureIsMadeAgainOnComingBack() {
        const stick = stickFixture.wholeStickCopy(testCase.cueOffsetsRoot);
        verify(stick.length > 0, "the fixture must copy");
        const stack = createTemporaryObject(crumbStackComponent, testCase);
        const page = stack.push(stickPageComponent, {rekordboxPath: stick + "/PIONEER",
                                                     enginePath: stick + "/Engine Library"}, StackView.Immediate);
        const measure = page.cueAlignmentController;
        tryVerify(() => !page.consistencyController.busy && measure.checked && !measure.busy, 300000,
                  "the check and the measure finish");
        stack.push(crumbFillerComponent, {}, StackView.Immediate);
        // Failed on another stick, whose m.db is no database.
        const broken = stickFixture.wholeStickCopy(testCase.cueOffsetsRoot);
        verify(stickFixture.replaceFileInCopy(broken + "/Engine Library/Database2/m.db", "no database"));
        measure.scan("", broken + "/Engine Library");
        tryVerify(() => page.cueAlignmentFailed && !measure.busy, 120000, "precondition: a measure that failed");
        stack.pop(StackView.Immediate);
        tryVerify(() => !page.cueAlignmentFailed && !measure.busy, 120000, "measured again: " + measure.errorMessage);
    }
}
