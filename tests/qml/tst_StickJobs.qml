// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// A full stick backup outlives its page (#342), in the real window with a
// real StickBackupController on a small stick in scratch. Its run waits
// at its first read (controllerFixture.holdBackupRuns) for as long as a
// test needs it running.
// - Back is enabled while it runs, leaving keeps it running, and the page
//   opened again shows the same live progress.
// - A second backup is refused, on the page with the reason beside the
//   disabled button, and in code with the same sentence.
// - The player goes on to the next track during a backup, which a backup
//   used to stop without a word; during a restore only a queue on the
//   stick being restored to waits, and so do only that stick's waveforms.
// - Closing the window asks: Close when done closes once the backup has
//   ended and not before, Stop and close stops it and closes, Keep
//   working leaves it running.
// - A restore onto a stick closes a page open on it as for a pulled stick,
//   in the restore's words, and stops a track playing from it (#342). A
//   page or a track on another stick, or on a stick a backup has, stays.
TestCase {
    id: testCase
    name: "StickJobs"
    width: 400
    height: 300
    visible: true
    when: windowShown

    Component {
        id: sticksComponent
        QtObject {
            property var sticks: []
            property var musicFolders: []
            property bool listing: false
            property bool busy: false
            property string busyDevicePath: ""
            property string errorMessage: ""
        }
    }
    function makeWindow() {
        const comp = Qt.createComponent("qrc:/qt/qml/SeabassGui/src/gui/qml/Main.qml");
        compare(comp.status, Component.Ready, comp.errorString());
        const win = createTemporaryObject(comp, null, {});
        verify(win !== null);
        return win;
    }

    // Stick job holds a test took itself, let go of here also when the
    // test fails half way: one left would refuse every job after it.
    property var heldJobRoots: []
    function holdJob(root, purpose) {
        const held = controllerFixture.holdStickJob(root, purpose);
        if (held) {
            heldJobRoots = heldJobRoots.concat([root]);
        }
        return held;
    }

    function cleanup() {
        for (const root of heldJobRoots) {
            controllerFixture.releaseStickJob(root);
        }
        heldJobRoots = [];
        controllerFixture.holdBackupRuns(false);
        controllerFixture.holdVerifyRuns(false);
        // A test that failed with a keep or discard still open leaves no
        // backup that every test after it would wait for.
        tryVerify(() => {
            for (const job of StickJobs.jobs) {
                if (job.pendingCancelDecision === true && !job.busy) {
                    job.discardPartial();
                }
            }
            return !StickJobs.running;
        }, 30000, "every backup has ended");
        // Nor a notice about a pulled stick, which every later window would show.
        EditSessionRegistry.acknowledgeStickReturned();
        EditSessionRegistry.quitting = false;
        controllerFixture.restoreStickIdentityProbe();
        browseFixture.restore();
    }
    AppSettingsController { id: pageSettings }

    // The backup page of a new stick in the window, its preview back.
    function openBackupPage(win, label, refused, root) {
        const stick = root || controllerFixture.jobStick(label);
        verify(stick.length > 0, "the stick is made");
        const page = win.openStickBackup({stickLabel: label, rekordboxPath: stick + "/PIONEER", enginePath: ""});
        verify(page !== null);
        tryVerify(() => page.controller.previewing === false && page.controller.lastBackup.exists !== undefined
                  && (refused === true || findChild(page, "backUpButton").enabled), 30000,
                  "the preview is back and Back Up Now offered");
        return {stick: stick, page: page, controller: page.controller};
    }

    // Back Up Now, held running at its first read.
    function startHeldBackup(page, afterFiles) {
        controllerFixture.holdBackupRuns(true, afterFiles || 0);
        const button = findChild(page, "backUpButton");
        verify(button.enabled && button.visible, "Back Up Now is offered");
        button.clicked();
        tryVerify(() => controllerFixture.backupRunHeld(), 30000, "the backup runs");
        tryCompare(StickJobs, "running", true, 5000);
    }

    function test_a_leavingKeepsTheBackupAndComingBackShowsIt() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const opened = openBackupPage(win, "JOBA");
        const controller = opened.controller;
        startHeldBackup(opened.page);
        compare(EditSessionRegistry.anyWriting, false, "a backup is no write: the player and waveforms go on");

        const back = findChild(opened.page, "backButton");
        verify(back.enabled, "Back is enabled while the backup runs");
        back.clicked();
        tryVerify(() => stackView.currentItem !== opened.page && !stackView.busy, 5000, "the page is left and gone");
        wait(100);
        compare(controller.backingUp, true, "the backup still runs without its page");
        compare(StickJobs.running, true);
        verify(StickJobs.jobs.indexOf(controller) >= 0, "and StickJobs keeps its controller");

        const again = win.openStickBackup({stickLabel: "JOBA", rekordboxPath: opened.stick + "/PIONEER",
                                           enginePath: ""});
        verify(again.controller === controller, "the page opened again has the same live controller");
        verify(findChild(again, "backupProgress").visible, "and shows its progress");
        compare(findChild(again, "backUpButton").visible, false, "not Back Up Now");

        controllerFixture.holdBackupRuns(false);
        tryCompare(controller, "busy", false, 30000);
        tryCompare(StickJobs, "running", false, 5000);
        compare(controller.errorMessage, "", "the backup finished well");
        stackView.pop(null, StackView.Immediate);
        tryVerify(() => StickJobs.jobs.indexOf(controller) < 0, 5000, "seen and idle, its page gone: let go of");
    }

    // The backup ends while its page is away (it finished, or its stick
    // was pulled): nothing runs again, and how it ended is said once, on
    // the bar at the foot of the window (step 4); the page opened again,
    // from the same controller, does not say it a second time.
    function test_a2_anOutcomeMissedIsSaidOnceOnTheBar() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const opened = openBackupPage(win, "JOBG");
        const controller = opened.controller;
        startHeldBackup(opened.page);
        findChild(opened.page, "backButton").clicked();
        tryVerify(() => stackView.currentItem !== opened.page && !stackView.busy, 5000, "the page is left and gone");
        const toast = findChild(win, "toastHost");
        toast.text = "";
        controllerFixture.holdBackupRuns(false);
        tryCompare(StickJobs, "running", false, 30000);
        wait(100);
        compare(toast.text, "", "nothing is said with no page to say it on");
        verify(StickJobs.jobs.indexOf(controller) >= 0, "the controller is kept for its outcome");
        const said = controller.statusMessage;
        verify(said.length > 0, "the backup said how it ended");
        const bar = findChild(win, "backgroundSaveBar");
        tryVerify(() => {
            for (const child of bar.children) {
                if (child.objectName === "stickJobRow" && child.job === controller && child.running
                    && child.summary === "Backup of USB Stick JOBG is done.") {
                    return true;
                }
            }
            return false;
        }, 5000, "said on the bar");
        const again = win.openStickBackup({stickLabel: "JOBG", rekordboxPath: opened.stick + "/PIONEER",
                                           enginePath: ""});
        verify(again.controller === controller, "the page opened again has that controller");
        wait(300);
        compare(toast.text, "", "not said again by the page");
        compare(controller.busy, false, "and nothing ran again by itself");
        stackView.pop(null, StackView.Immediate);
        tryVerify(() => StickJobs.jobs.indexOf(controller) < 0, 5000, "seen: let go of with its page");
    }

    // Verify finds a stick's second backup damaged with its page away
    // (#649). The page opened again is back on the usual backup, and asks
    // about the one that was verified: Delete Backup deletes that one. A
    // page of another stick at the same place does not ask. The second name
    // is typed and Verify Backup clicked without the field losing the focus,
    // as on macOS: Verify reads the backup of that name.
    function test_a3_verifysQuestionIsAboutTheBackupItRead() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        // With a library that can be read: a folder has no identifier of its own,
        // so that is what tells its backups from another stick's.
        const first = openBackupPage(win, "JOBV", false, stickFixture.rekordboxOnlyStickCopy(fixtureRoot));
        const backUpAs = (page, name) => {
            const field = findChild(page, "backupNameField");
            if (name.length > 0) {
                field.text = name;
            }
            findChild(page, "backUpButton").clicked();
            tryVerify(() => !page.controller.busy && !page.controller.previewing && page.hasBackup, 30000, "backed up");
            return page.controller.archivePath;
        };
        const usual = backUpAs(first.page, "");
        const gig = backUpAs(first.page, "Before the gig");
        verify(usual !== gig && gig.endsWith("/Before the gig.zip"), gig);
        verify(controllerFixture.breakBackupChecksum(gig), "the second one is damaged");
        const leave = (page) => {
            stackView.pop(null, StackView.Immediate);
            tryVerify(() => stackView.currentItem !== page && !stackView.busy, 5000, "the page is left");
            wait(100);
        };
        const openAgain = () => win.openStickBackup({stickLabel: "JOBV", rekordboxPath: first.stick + "/PIONEER",
                                                     enginePath: ""});
        leave(first.page);

        controllerFixture.setStickStrongIdAt(first.stick, "uuid-v");
        const second = openAgain();
        tryVerify(() => second.controller.previewing === false, 30000);
        compare(second.controller.archivePath, usual, "the page opens on the usual backup");
        controllerFixture.holdVerifyRuns(true);
        findChild(second, "backupNameField").text = "Before the gig";
        findChild(second, "verifyButton").clicked();
        compare(second.controller.activity, "verify");
        compare(second.controller.archivePath, gig, "Verify Backup reads the name just typed");
        leave(second);
        controllerFixture.holdVerifyRuns(false);
        tryCompare(StickJobs, "running", false, 30000);

        controllerFixture.setStickStrongIdAt(first.stick, "uuid-other");
        const others = openAgain();
        wait(300);
        compare(findChild(others, "verifyFailedDialog").visible, false, "another stick's page does not ask");
        leave(others);

        controllerFixture.setStickStrongIdAt(first.stick, "uuid-v");
        const again = openAgain();
        const dialog = findChild(again, "verifyFailedDialog");
        tryVerify(() => dialog.opened, 5000, "its own stick's page asks");
        compare(again.controller.archivePath, usual, "with the page on the usual backup");
        verify(dialog.headline.indexOf("\"Before the gig.zip\"") >= 0, dialog.headline);
        dialog.accept();
        tryVerify(() => !stickFixture.fileExists(gig), 5000, "yes deletes the backup that was verified");
        verify(stickFixture.fileExists(usual), "and the usual one stays");
        tryVerify(() => !again.controller.previewing && !again.controller.busy, 30000);
        leave(again);
    }

    function test_b_aSecondBackupIsRefused() {
        const win = makeWindow();
        const first = openBackupPage(win, "JOBB");
        startHeldBackup(first.page);
        const second = openBackupPage(win, "JOBC", true);
        const button = findChild(second.page, "backUpButton");
        const reason = findChild(second.page, "otherJobRefusalLabel");
        const sentence = "Not started: Seabass is backing up JOBB right now. One backup or restore runs at a time. "
            + "Start this one when that one is done.";
        tryCompare(button, "enabled", false, 5000);
        verify(reason.visible, "the reason is beside the disabled button");
        compare(reason.text, sentence);
        compare(StickJobs.startRefusal, sentence);
        // Started anyway, by another way than the button: refused in code,
        // and the window says the same.
        second.controller.backUp();
        const dialog = findChild(win, "directWriteRefusedDialog");
        tryCompare(dialog, "opened", true, 5000);
        compare(dialog.headline, sentence);
        compare(dialog.title, "One at a time");
        compare(second.controller.busy, false, "the second backup did not start");
        dialog.close();
        controllerFixture.holdBackupRuns(false);
        tryCompare(StickJobs, "running", false, 30000);
        tryCompare(button, "enabled", true, 5000);
        compare(reason.visible, false, "done: the next one may start");
    }

    // An import copies to the stick (#342): Back Up Now says why it may
    // not start beside the disabled button, and a backup started anyway is
    // refused in code with the same sentence. Once the import is done it
    // may start.
    function test_b2_aBackupWaitsForAnImport() {
        const win = makeWindow();
        const opened = openBackupPage(win, "JOBI");
        const button = findChild(opened.page, "backUpButton");
        const reason = findChild(opened.page, "otherJobRefusalLabel");
        const sentence = "Not started: Seabass is importing tracks to JOBI. Back up when the import is done, or "
            + "cancel it.";
        controllerFixture.markImportOn(opened.stick);
        tryCompare(button, "enabled", false, 5000);
        verify(reason.visible, "the reason is beside the disabled button");
        compare(reason.text, sentence);
        opened.controller.backUp();
        const dialog = findChild(win, "directWriteRefusedDialog");
        tryCompare(dialog, "opened", true, 5000);
        compare(dialog.headline, sentence);
        compare(opened.controller.busy, false, "the backup did not start");
        compare(StickJobs.running, false);
        dialog.close();
        controllerFixture.unmarkImportOn(opened.stick);
        tryCompare(button, "enabled", true, 5000);
        compare(reason.visible, false, "the import is done: the backup may start");
    }

    // The window's own player (Main.qml's, bound as the app binds it),
    // and a queue to walk.
    readonly property string aFile: Qt.resolvedUrl("tst_StickJobs.qml").toString()
        .replace("file://", "").replace(/^\/([A-Za-z]:)/, "$1")
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }
    ListModel { id: queue }
    function windowPlayer(win) {
        const bar = findChild(win, "playerBar");
        verify(bar !== null && bar.controller !== null, "the window has its player");
        return bar.controller;
    }
    function loadQueue(player, libraryPath) {
        player.stop();
        queue.clear();
        for (const id of ["a", "b"]) {
            queue.append({sourceId: id, filePath: aFile, streamingSource: "", title: "Track " + id,
                          artist: "Artist", artworkPath: ""});
        }
        player.setQueue(queue, "rekordbox", libraryPath);
        player.load("rekordbox", libraryPath, "a", aFile, "Track a", "Artist", "", []);
    }
    // How many of `ids` the player draws a row waveform for.
    function drawnCount(player, pioneer, ids) {
        let drawn = 0;
        for (const id of ids) {
            if (player.waveformFor("rekordbox", pioneer, id).length > 0) {
                drawn++;
            }
        }
        return drawn;
    }

    function test_c_thePlayerGoesOnDuringABackup() {
        const win = makeWindow();
        const player = windowPlayer(win);
        const stick = controllerFixture.jobStick("JOBP");
        verify(holdJob(stick, "backup"), "the backup's hold is taken");
        verify(EditSessionRegistry.stickJobRunning, "a stick job runs");
        compare(EditSessionRegistry.anyWriting, false, "but no write");
        // "/lib" is on no stick, so no write place could hold it anyway;
        // what this shows is that a backup is no write at all.
        loadQueue(player, "/lib");
        player.next();
        compare(player.currentSourceId, "b", "so the player goes on to the next track");
        controllerFixture.releaseStickJob(stick);

        // A restore replaces the stick: a queue on it stops, and nothing
        // of it is loaded meanwhile (#342).
        loadQueue(player, stick + "/PIONEER");
        verify(holdJob(stick, "restore"), "the restore's hold is taken");
        tryCompare(player, "hasTrack", false, 5000, "the track stops");
        player.next();
        compare(player.currentSourceId, "", "next loads nothing from the stick being restored");
        controllerFixture.releaseStickJob(stick);
        player.stop();
    }

    // A copy onto a stick replaces its files as a restore does (#623): the
    // song from there stops, saying why in words about a copy. One from
    // the stick that is copied plays on.
    function test_c1_aCopyStopsOnlyTheSongOfItsTarget() {
        const win = makeWindow();
        const player = windowPlayer(win);
        const source = controllerFixture.jobStick("COPYFROM");
        const target = controllerFixture.jobStick("COPYONTO");
        heldJobRoots = heldJobRoots.concat([target]);

        loadQueue(player, source + "/PIONEER");
        verify(controllerFixture.holdCopyOnto(source, target), "the copy has both sticks");
        wait(200);
        compare(player.hasTrack, true, "a song from the stick that is copied stays");
        controllerFixture.releaseStickJob(target);

        loadQueue(player, target + "/PIONEER");
        compare(player.hasTrack, true);
        verify(controllerFixture.holdCopyOnto(source, target), "and again, with a song from the other one");
        tryCompare(player, "hasTrack", false, 5000, "the song of the stick copied onto stops");
        const said = EditSessionRegistry.readRefusal(target + "/PIONEER", "play");
        compare(said, "Seabass is copying a library onto COPYONTO right now. Play its tracks when the copy is done, "
                + "or cancel the copy.");
        compare(EditSessionRegistry.readRefusal(target, "leave"), "", "no page closes: the copy's own is open");
        compare(findChild(win, "stickGoneDialog").opened, false);
        compare(EditSessionRegistry.stickJobRunning, false, "a backup of a third stick may still start");
        controllerFixture.releaseStickJob(target);
        loadQueue(player, target + "/PIONEER");
        compare(player.hasTrack, true, "and plays again once the copy is over");
        player.stop();
    }

    // A restore is a write only on the stick it writes (#342): restoring
    // onto stick A, stick B's rows draw their waveforms and a queue on B
    // goes on, where before every stick waited for the restore. A's own
    // rows and queue wait, and are read once it is over.
    function test_c2_aRestoreHoldsOnlyItsOwnStick() {
        const win = makeWindow();
        const player = windowPlayer(win);
        const stickA = stickFixture.stickCopy(testCase.fixtureRoot);
        const stickB = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stickA.length > 0 && stickB.length > 0, "the fixture must copy, twice");
        const pioneerA = stickA + "/PIONEER";
        const pioneerB = stickB + "/PIONEER";
        const idsA = stickFixture.rekordboxTrackIds(pioneerA, 12);
        const idsB = stickFixture.rekordboxTrackIds(pioneerB, 12);
        compare(idsB.length, 12, "the fixture has the tracks to ask about");

        verify(holdJob(stickA, "restore"), "the restore onto A has its hold");
        verify(EditSessionRegistry.anyWriting, "a write for the window, which asks before it closes");
        verify(drawnCount(player, pioneerB, idsB) >= 6, "stick B's rows draw their waveforms meanwhile");
        compare(drawnCount(player, pioneerA, idsA), 0, "stick A's rows wait for the restore");

        loadQueue(player, pioneerB);
        player.next();
        compare(player.currentSourceId, "b", "a queue on B goes on to the next track");
        loadQueue(player, pioneerA);
        compare(player.hasTrack, false, "nothing of A is loaded while it is restored to (#342)");

        controllerFixture.releaseStickJob(stickA);
        tryVerify(() => drawnCount(player, pioneerA, idsA) >= 6, 5000, "A's rows are read once the restore is over");
        loadQueue(player, pioneerA);
        player.next();
        compare(player.currentSourceId, "b", "and its queue goes on");
        player.stop();
    }

    // A player bound as Main.qml binds the window's, for the popup detail:
    // the window's own one also serves its player bar and popup.
    Component {
        id: boundPlayerComponent
        PlaybackController { writePlaces: EditSessionRegistry.writePlaces }
    }
    Component {
        id: detailSpyComponent
        SignalSpy { signalName: "detailWaveformChanged" }
    }
    function detailColumns(player) {
        const detail = player.detailWaveform;
        return detail && detail.columns ? detail.columns.byteLength : 0;
    }

    // The loaded track's popup detail is read again only when a write on
    // its own stick ends (#342): a restore onto another stick ending leaves
    // it as delivered, with no read and no flicker.
    function test_c3_aWriteEndingElsewhereKeepsTheLoadedDetail() {
        const player = createTemporaryObject(boundPlayerComponent, testCase);
        // The TESTSHARK stick: its analysis files carry the detail the
        // anonymized library's leave out.
        const t73 = decodeURIComponent(Qt.resolvedUrl("../fixtures/testshark_t73").toString()
            .replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
        const stickB = stickFixture.t73StickCopy(t73, "m-after-R1b.db");
        verify(stickB.length > 0, "the TESTSHARK stick must assemble");
        const pioneerB = stickB + "/PIONEER";
        const id = "12";   // B04, analysed
        // Where the row has its file: another file's row is not read again.
        const file = stickFixture.audioWhereTheRowHasIt(pioneerB, id, aFile);
        verify(file.length > 0, "the row has a file");
        player.load("rekordbox", pioneerB, id, file, "Track", "Artist", "", []);
        const spy = createTemporaryObject(detailSpyComponent, testCase, {target: player});
        player.requestDetailWaveform();
        tryVerify(() => detailColumns(player) > 0, 30000, "the loaded track's detail is delivered");
        spy.clear();

        const stickA = controllerFixture.jobStick("JOBD");
        verify(holdJob(stickA, "restore"), "a restore onto A has its hold");
        controllerFixture.releaseStickJob(stickA);
        wait(300);
        compare(spy.count, 0, "a write on another stick ending leaves the detail alone");
        verify(detailColumns(player) > 0, "still delivered");

        // A write on B itself ending: read again, and shown until then.
        const before = detailColumns(player);
        verify(holdJob(stickB, "restore"), "a restore onto B has its hold");
        verify(stickFixture.plantScrollWaveform(pioneerB, id, 500), "the restore brings another analysis");
        controllerFixture.releaseStickJob(stickB);
        compare(detailColumns(player), before, "what there is stays until the new one is in");
        tryVerify(() => spy.count > 0 && detailColumns(player) !== before, 30000, "the detail of B's track is read again");
        player.stop();
    }

    function askToClose(win) {
        win.close();
        const dialog = findChild(win, "stickJobCloseDialog");
        tryCompare(dialog, "opened", true, 5000);
        return dialog;
    }

    function test_d_closeAsksAndKeepWorkingLeavesItRunning() {
        const win = makeWindow();
        const opened = openBackupPage(win, "JOBD");
        startHeldBackup(opened.page);
        const dialog = askToClose(win);
        compare(dialog.title, "A backup is running");
        compare(dialog.headline, "Seabass is backing up JOBD. Close the window when the backup is done, or stop it now?");
        verify(findChild(dialog, "closeWhenDoneButton").visible, "Close when done");
        verify(findChild(dialog, "stopAndCloseButton").visible, "Stop and close");
        verify(findChild(dialog, "keepWorkingButton").visible, "Keep working");
        findChild(dialog, "keepWorkingButton").clicked();
        tryCompare(dialog, "opened", false, 5000);
        wait(200);
        compare(win.visible, true, "the window stays");
        compare(opened.controller.backingUp, true, "and the backup runs on");
        controllerFixture.holdBackupRuns(false);
        tryCompare(StickJobs, "running", false, 30000);
        wait(200);
        compare(win.visible, true, "the backup ending later does not close the window");
    }

    function test_e_closeWhenDoneClosesOnlyAfterTheBackup() {
        const win = makeWindow();
        const opened = openBackupPage(win, "JOBE");
        startHeldBackup(opened.page);
        const dialog = askToClose(win);
        findChild(dialog, "closeWhenDoneButton").clicked();
        tryCompare(dialog, "opened", false, 5000);
        wait(300);
        compare(win.visible, true, "not while the backup runs");
        compare(opened.controller.backingUp, true, "and it is not stopped");
        controllerFixture.holdBackupRuns(false);
        tryCompare(win, "visible", false, 30000);
        compare(opened.controller.errorMessage, "", "closed once the backup had finished well");
        compare(opened.controller.pendingCancelDecision, false);
    }

    // Closed in the same turn as the backup starts, and as its keep or
    // discard question is answered: StickJobs tells its changes a turn
    // later, so the window's question knew of no backup, and the close did
    // nothing, or it asked in the words of what was before.
    function test_e2_closeAsksAboutWhatRunsAtThatMoment() {
        const win = makeWindow();
        const opened = openBackupPage(win, "JOBE2");
        const controller = opened.controller;
        const dialog = findChild(win, "stickJobCloseDialog");
        controllerFixture.holdBackupRuns(true, 1);
        controller.backUp();
        compare(controller.busy, true, "it runs");
        win.close();
        compare(win.visible, true);
        compare(dialog.visible, true, "the close asks");
        compare(dialog.title, "A backup is running");
        findChild(dialog, "keepWorkingButton").clicked();
        tryCompare(dialog, "visible", false, 5000);

        tryVerify(() => controllerFixture.backupRunHeld(), 30000, "the backup runs");
        controller.cancel();
        tryCompare(controller, "pendingCancelDecision", true, 30000);
        tryCompare(controller, "busy", false, 30000);
        win.close();
        compare(dialog.visible, true, "asked about the open question");
        compare(dialog.title, "A backup waits for an answer");
        findChild(dialog, "keepWorkingButton").clicked();
        tryCompare(dialog, "visible", false, 5000);

        tryCompare(StickJobs, "runningKind", "pending", 5000);
        wait(100);
        controller.discardPartial();
        win.close();
        compare(dialog.visible, true, "asked while the discard runs");
        compare(dialog.headline, "Seabass is finishing the cancelled backup of JOBE2. Close the window when that is "
                + "done, or stop it now?");
        findChild(dialog, "keepWorkingButton").clicked();
        tryCompare(StickJobs, "running", false, 30000);
    }

    function test_f_stopAndCloseStopsTheBackupThenCloses() {
        const win = makeWindow();
        const opened = openBackupPage(win, "JOBF");
        // Held once a file is in: there is something to keep.
        startHeldBackup(opened.page, 1);
        const controller = opened.controller;
        const dialog = askToClose(win);
        findChild(dialog, "stopAndCloseButton").clicked();
        // Stopping is said until the window goes (it may be quick).
        const stopping = findChild(win, "stickJobStoppingDialog");
        compare(stopping.headline, "Stopping...");
        tryCompare(win, "visible", false, 30000);
        compare(StickJobs.running, false);
        compare(controller.pendingCancelDecision, false, "what was copied was kept, nothing left to ask");
        compare(controller.statusMessage, "Kept. The next backup continues from here.", "kept, not discarded");
        compare(StickJobs.closeNotice, "", "nothing to say on the way out");
    }

    // The question for a restore, with a stand-in for StickJobs: its own
    // words, Stop and close stops it, and the window is asked to close
    // once it has ended, not before.
    Component {
        id: fakeJobsComponent
        QtObject {
            property bool running: true
            property bool stopping: false
            property string runningKind: "restore"
            property string runningName: "TARGET"
            property int stopCalls: 0
            property bool closeWhenDone: false
            property string closeNotice: ""
            function stopAll() { ++stopCalls; stopping = true; }
        }
    }
    Component { id: guardComponent; StickJobCloseGuard {} }
    Component { id: spyComponent; SignalSpy {} }
    // A long save in the background (#371), as the registry lists it.
    Component {
        id: fakeSaveComponent
        QtObject {
            property string backgroundSaveTag: "sync"
            property string stickLabel: "BLUE"
            property bool writing: true
            property bool dirty: true
            property bool cancelRequested: false
            property bool waitingToPutBack: false
            property int discards: 0
            function cancelWrite() { cancelRequested = true; }
            function discard() { dirty = false; ++discards; }
        }
    }
    function syncGuard(save) {
        const jobs = createTemporaryObject(fakeJobsComponent, testCase, {running: false, runningKind: ""});
        const guard = createTemporaryObject(guardComponent, testCase, {jobs: jobs, saves: [save]});
        const closes = createTemporaryObject(spyComponent, testCase, {target: guard, signalName: "closeRequested"});
        return {guard: guard, closes: closes, dialog: findChild(guard, "stickJobCloseDialog")};
    }
    // Closing while a Sync saves in the background: asked in its own words;
    // Close when done closes once the save has ended, not before.
    function test_p_closeDuringSync_whenDone() {
        const save = createTemporaryObject(fakeSaveComponent, testCase);
        const g = syncGuard(save);
        verify(g.guard.ask(), "a Sync saves: the window stays");
        tryCompare(g.dialog, "opened", true, 5000);
        compare(g.dialog.headline, "Seabass is syncing cue points on USB Stick BLUE. Close the window when the sync is "
                + "done, or stop it now?");
        findChild(g.dialog, "closeWhenDoneButton").clicked();
        wait(100);
        compare(g.closes.count, 0, "not while it saves");
        save.dirty = false;
        save.writing = false;
        compare(g.closes.count, 0, "not inside the save's own end, before it has told everyone");
        tryCompare(g.closes, "count", 1, 5000);
        compare(save.discards, 0, "a whole save leaves nothing to drop");
    }
    // Stop and close stops the save after the item in hand, then drops the
    // rest it did not write, without asking again, and closes.
    function test_p_closeDuringSync_stopAndClose() {
        const save = createTemporaryObject(fakeSaveComponent, testCase);
        const g = syncGuard(save);
        verify(g.guard.ask());
        tryCompare(g.dialog, "opened", true, 5000);
        verify(g.dialog.detailText.indexOf("stops after the item in hand") >= 0, g.dialog.detailText);
        findChild(g.dialog, "stopAndCloseButton").clicked();
        compare(save.cancelRequested, true, "the save is stopped");
        const stopping = findChild(g.guard, "stickJobStoppingDialog");
        tryCompare(stopping, "opened", true, 5000);
        compare(g.closes.count, 0, "not while it stops");
        save.writing = false;
        tryCompare(g.closes, "count", 1, 5000);
        compare(save.discards, 1, "the rest is dropped on the way out");
    }
    // Keep working: nothing changes, and the save's end closes nothing.
    function test_p_closeDuringSync_keepWorking() {
        const save = createTemporaryObject(fakeSaveComponent, testCase);
        const g = syncGuard(save);
        verify(g.guard.ask());
        tryCompare(g.dialog, "opened", true, 5000);
        findChild(g.dialog, "keepWorkingButton").clicked();
        compare(save.cancelRequested, false);
        save.writing = false;
        wait(200);
        compare(g.closes.count, 0, "the window stays");
        compare(save.discards, 0, "and the rest stays staged");
    }

    // A backup and a Sync of another stick at once (#371 review): the
    // question names both, and what Stop and close drops; both stop.
    function test_q_aBackupAndASaveAreBothNamed() {
        const save = createTemporaryObject(fakeSaveComponent, testCase);
        const jobs = createTemporaryObject(fakeJobsComponent, testCase, {runningKind: "backup", runningName: "STICKA"});
        const guard = createTemporaryObject(guardComponent, testCase, {jobs: jobs, saves: [save]});
        const closes = createTemporaryObject(spyComponent, testCase, {target: guard, signalName: "closeRequested"});
        const dialog = findChild(guard, "stickJobCloseDialog");
        verify(guard.ask());
        tryCompare(dialog, "opened", true, 5000);
        verify(dialog.headline.indexOf("backing up STICKA") >= 0, dialog.headline);
        verify(dialog.detailText.indexOf("Seabass is also syncing cue points on USB Stick BLUE.") >= 0, dialog.detailText);
        verify(dialog.detailText.indexOf("what it did not write is dropped") >= 0, dialog.detailText);
        verify(dialog.detailText.indexOf("Close when done waits for it too.") >= 0, dialog.detailText);
        findChild(dialog, "stopAndCloseButton").clicked();
        compare(jobs.stopCalls, 1, "the backup stops");
        compare(save.cancelRequested, true, "and the Sync it named");
        jobs.running = false;
        save.writing = false;
        tryCompare(closes, "count", 1, 5000);
        compare(save.discards, 1);
    }
    // Two saves: the headline names one, the details the other.
    function test_q_twoSavesAreBothNamed() {
        const a = createTemporaryObject(fakeSaveComponent, testCase);
        const b = createTemporaryObject(fakeSaveComponent, testCase, {backgroundSaveTag: "beat-grids", stickLabel: "RED"});
        const jobs = createTemporaryObject(fakeJobsComponent, testCase, {running: false, runningKind: ""});
        const guard = createTemporaryObject(guardComponent, testCase, {jobs: jobs, saves: [a, b]});
        const dialog = findChild(guard, "stickJobCloseDialog");
        verify(guard.ask());
        tryCompare(dialog, "opened", true, 5000);
        verify(dialog.headline.indexOf("syncing cue points on USB Stick BLUE") >= 0, dialog.headline);
        verify(dialog.detailText.indexOf("Seabass is also copying beat grids and waveforms on USB Stick RED.") >= 0,
               dialog.detailText);
    }
    // A save that only waits to put the stick back (#271) does not hold
    // the window: nothing is left to stop.
    function test_q_aSaveWaitingToPutBackDoesNotHoldTheWindow() {
        const save = createTemporaryObject(fakeSaveComponent, testCase, {waitingToPutBack: true});
        const g = syncGuard(save);
        compare(g.guard.ask(), false, "the window may close");
    }

    function test_g_aRestoreIsAskedAboutInItsOwnWords() {
        const jobs = createTemporaryObject(fakeJobsComponent, testCase);
        const guard = createTemporaryObject(guardComponent, testCase, {jobs: jobs});
        const closes = createTemporaryObject(spyComponent, testCase, {target: guard, signalName: "closeRequested"});
        verify(guard.ask(), "a job runs: the window stays");
        const dialog = findChild(guard, "stickJobCloseDialog");
        tryCompare(dialog, "opened", true, 5000);
        compare(dialog.title, "A restore is running");
        compare(dialog.headline, "Seabass is restoring a backup to TARGET. Close the window when the restore is done, "
                + "or stop it now?");
        compare(dialog.detailText, "Stop and close stops after the file in hand. The files already restored are "
                + "complete; restore again later to finish.");
        findChild(dialog, "stopAndCloseButton").clicked();
        compare(jobs.stopCalls, 1, "Stop and close stops the restore");
        const stopping = findChild(guard, "stickJobStoppingDialog");
        tryCompare(stopping, "opened", true, 5000);
        compare(stopping.headline, "Stopping...");
        // Closed again while it stops: no new question, the same promise.
        verify(guard.ask());
        compare(dialog.opened, false, "not asked again while stopping");
        wait(100);
        compare(closes.count, 0, "not closed while it still runs");
        jobs.running = false;
        tryCompare(closes, "count", 1, 5000);
        tryCompare(stopping, "opened", false, 5000);
        compare(guard.ask(), false, "nothing runs: nothing to ask");
    }

    // Close when done tells the jobs, so a backup cancelled meanwhile keeps
    // what it copied; Keep working takes it back.
    function test_h_closeWhenDoneTellsTheJobs() {
        const jobs = createTemporaryObject(fakeJobsComponent, testCase, {runningKind: "backup"});
        const guard = createTemporaryObject(guardComponent, testCase, {jobs: jobs});
        const closes = createTemporaryObject(spyComponent, testCase, {target: guard, signalName: "closeRequested"});
        const dialog = findChild(guard, "stickJobCloseDialog");
        verify(guard.ask());
        tryCompare(dialog, "opened", true, 5000);
        findChild(dialog, "closeWhenDoneButton").clicked();
        compare(jobs.closeWhenDone, true, "Close when done: a cancel keeps by itself");
        verify(guard.ask());
        tryCompare(dialog, "opened", true, 5000);
        findChild(dialog, "keepWorkingButton").clicked();
        compare(jobs.closeWhenDone, false, "Keep working: asked again on a cancel");
        compare(closes.count, 0);
        verify(guard.ask());
        tryCompare(dialog, "opened", true, 5000);
        findChild(dialog, "closeWhenDoneButton").clicked();
        jobs.running = false;
        tryCompare(closes, "count", 1, 5000);
    }

    // Stop and close with the keep refused: the jobs stop holding the
    // window and say why in one line; the window shows it a moment and
    // closes all the same.
    function test_i_aRefusedKeepIsSaidAndTheWindowCloses() {
        const jobs = createTemporaryObject(fakeJobsComponent, testCase, {runningKind: "backup", runningName: "JOBI"});
        const guard = createTemporaryObject(guardComponent, testCase, {jobs: jobs, noticeMs: 300});
        const closes = createTemporaryObject(spyComponent, testCase, {target: guard, signalName: "closeRequested"});
        verify(guard.ask());
        const dialog = findChild(guard, "stickJobCloseDialog");
        tryCompare(dialog, "opened", true, 5000);
        findChild(dialog, "stopAndCloseButton").clicked();
        const stopping = findChild(guard, "stickJobStoppingDialog");
        tryCompare(stopping, "opened", true, 5000);
        const line = "The backup of JOBI stopped, but what it copied this time could not be kept now: another task "
            + "is using the stick. The backup goes back to how it was the next time Seabass opens it; back up again "
            + "then.";
        jobs.closeNotice = line;
        jobs.running = false;
        compare(stopping.headline, line, "the line is shown");
        compare(stopping.title, "Backup stopped");
        compare(closes.count, 0, "for a moment");
        tryCompare(closes, "count", 1, 5000);
        tryCompare(stopping, "opened", false, 5000);
    }

    // The line is shown and a job runs again (a Remove Lock retry of the
    // keep): the window stays, no close comes a moment later.
    function test_j_aJobAgainStopsTheClose() {
        const jobs = createTemporaryObject(fakeJobsComponent, testCase, {runningKind: "backup", runningName: "JOBJ"});
        const guard = createTemporaryObject(guardComponent, testCase, {jobs: jobs, noticeMs: 300});
        const closes = createTemporaryObject(spyComponent, testCase, {target: guard, signalName: "closeRequested"});
        verify(guard.ask());
        const dialog = findChild(guard, "stickJobCloseDialog");
        tryCompare(dialog, "opened", true, 5000);
        findChild(dialog, "stopAndCloseButton").clicked();
        const stopping = findChild(guard, "stickJobStoppingDialog");
        tryCompare(stopping, "opened", true, 5000);
        jobs.closeNotice = "The backup of JOBJ stopped.";
        jobs.running = false;
        compare(stopping.opened, true, "the line is shown");
        jobs.running = true;
        tryCompare(stopping, "opened", false, 5000);
        wait(600);
        compare(closes.count, 0, "the window stays");
    }

    // Cancelled on its page, the keep or discard question open: closing
    // asks, in its own words, and Close when done keeps what was copied
    // and closes.
    function test_k_anOpenQuestionIsAskedAboutAndKept() {
        const win = makeWindow();
        const opened = openBackupPage(win, "JOBK");
        startHeldBackup(opened.page, 1);
        const controller = opened.controller;
        controller.cancel();
        tryCompare(controller, "pendingCancelDecision", true, 30000);
        tryCompare(controller, "busy", false, 30000);
        tryCompare(findChild(opened.page, "cancelDecisionDialog"), "opened", true, 5000);
        tryCompare(StickJobs, "running", true, 5000);
        // StickJobs takes the run's end in a queued settle: until then it
        // still says the backup runs. Each wait above may hold at once and
        // turn no event, and a dialog without transitions opens at once.
        tryCompare(StickJobs, "runningKind", "pending", 5000);
        const dialog = askToClose(win);
        compare(dialog.title, "A backup waits for an answer");
        compare(dialog.headline, "The backup of JOBK was cancelled and asks whether to keep what it copied. Close "
                + "the window and keep it, or keep working?");
        findChild(dialog, "closeWhenDoneButton").clicked();
        tryCompare(win, "visible", false, 30000);
        compare(controller.pendingCancelDecision, false);
        compare(controller.statusMessage, "Kept. The next backup continues from here.", "kept, not discarded");
    }

    // A keep or discard runs (it may be a discard the page started): the
    // question does not promise Stop and close keeps anything, only that
    // the choice made finishes first.
    function test_l_aRunningKeepOrDiscardIsNotPromisedAKeep() {
        const jobs = createTemporaryObject(fakeJobsComponent, testCase, {runningKind: "decide", runningName: "JOBL"});
        const guard = createTemporaryObject(guardComponent, testCase, {jobs: jobs});
        verify(guard.ask());
        const dialog = findChild(guard, "stickJobCloseDialog");
        tryCompare(dialog, "opened", true, 5000);
        compare(dialog.detailText, "The keep or discard that was chosen finishes first, either way; then the window "
                + "can close.");
        findChild(dialog, "stopAndCloseButton").clicked();
        const stopping = findChild(guard, "stickJobStoppingDialog");
        tryCompare(stopping, "opened", true, 5000);
        compare(stopping.detailText, "The keep or discard that was chosen finishes first. The window closes by itself "
                + "once it is done.");
        jobs.runningKind = "";
        compare(stopping.detailText, "The keep or discard that was chosen finishes first. The window closes by itself "
                + "once it is done.", "said as it was when stopped");
        jobs.running = false;
    }
    // Browse on a stick, in the window, as Browse Library's card opens it:
    // a library that reads with nothing in it (browseFixture).
    // The stick is listed (an opened folder): a page on a stick that is not
    // is one whose stick was pulled.
    function openBrowse(win, label, stick) {
        browseFixture.holdCues(0);
        const media = EditSessionRegistry.mediaController;
        compare(media.openFolder(stick), "", "the stick is listed");
        verify(media.pathIsPresent(stick + "/PIONEER"));
        const stackView = findChild(win, "stackView");
        const page = stackView.push("qrc:/qt/qml/SeabassGui/src/gui/qml/ScanPage.qml",
            {stickLabel: label, rekordboxPath: stick + "/PIONEER", enginePath: "",
             playbackController: windowPlayer(win), appSettingsController: pageSettings}, StackView.Immediate);
        verify(page !== null);
        tryCompare(stackView, "currentItem", page, 5000);
        return page;
    }

    function test_m_aRestoreClosesABrowsePageOnItsStick() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const stick = controllerFixture.jobStick("JOBBROWSE");
        const other = controllerFixture.jobStick("JOBELSE");
        const page = openBrowse(win, "JOBBROWSE", stick);
        const dialog = findChild(win, "stickGoneDialog");
        verify(dialog !== null);

        // A restore onto another stick, and a backup of this one: the page stays.
        verify(holdJob(other, "restore"), "the restore onto another stick has its hold");
        wait(200);
        compare(dialog.opened, false, "a restore elsewhere leaves the page alone");
        controllerFixture.releaseStickJob(other);
        verify(holdJob(stick, "backup"), "the backup has its hold");
        wait(200);
        compare(dialog.opened, false, "a backup only reads the stick: the page stays");
        controllerFixture.releaseStickJob(stick);

        verify(holdJob(stick, "restore"), "the restore onto the page's stick has its hold");
        tryCompare(dialog, "opened", true, 5000, "the page goes, as for a pulled stick");
        compare(dialog.title, "USB stick being restored");
        compare(dialog.headline, "Seabass is restoring a backup to JOBSTICK right now. Nothing on the stick is read "
                + "while its library is replaced, so this page closes. Open it again when the restore is done.");
        compare(dialog.detailText, "The bar at the bottom of the window shows how far the restore has got.");
        if (screenshotDir) {
            wait(300);
            grabImage(win.Overlay.overlay.parent).save(screenshotDir + "/step6-browse-page-leaves.png");
        }
        verify(dialog.headline.indexOf("\u2014") < 0 && dialog.headline.indexOf("--") < 0, "no dashes on screen");
        // Said once, it stays until pressed, also when the restore ends.
        controllerFixture.releaseStickJob(stick);
        wait(200);
        compare(dialog.opened, true, "still up once the restore is over: the page shows the old library");
        dialog.accept();
        tryVerify(() => stackView.depth === 1 && !stackView.busy, 5000, "back to the stick list");
        tryCompare(dialog, "opened", false, 5000);
        compare(dialog.restoreSentence, "", "the next notice is a pulled stick's again");
        EditSessionRegistry.mediaController.closeFolder(stick);
    }

    function test_n_aRestoreStopsATrackFromItsStick() {
        const win = makeWindow();
        const player = windowPlayer(win);
        const stick = controllerFixture.jobStick("JOBPLAY");
        const other = controllerFixture.jobStick("JOBPLAYELSE");
        const toast = findChild(win, "toastHost");

        loadQueue(player, stick + "/PIONEER");
        verify(player.hasTrack, "a track from the stick is loaded");
        verify(holdJob(other, "restore"), "a restore onto another stick");
        wait(100);
        verify(player.hasTrack, "a restore elsewhere leaves it playing");
        controllerFixture.releaseStickJob(other);
        verify(holdJob(stick, "backup"), "a backup of its stick");
        wait(100);
        verify(player.hasTrack, "a backup only reads the stick: it plays on");
        controllerFixture.releaseStickJob(stick);

        toast.clear();
        verify(holdJob(stick, "restore"), "the restore onto its stick");
        tryCompare(player, "hasTrack", false, 5000, "the track stops as the restore starts");
        compare(toast.showing, true, "the card is up");
        tryCompare(toast.cardItem, "opacity", 1, 3000, "and seen");
        compare(toast.text, "The track stopped. Seabass is restoring a backup to JOBSTICK right now. Play its tracks "
                + "when the restore is done.");
        compare(toast.kind, "warning", "what did not happen (#546)");
        controllerFixture.releaseStickJob(stick);

        // Its audio on the stick, its library elsewhere: stopped too.
        player.stop();
        player.load("rekordbox", "/lib", "a", stick + "/Contents/a.mp3", "Track a", "Artist", "", []);
        verify(player.hasTrack);
        verify(holdJob(stick, "restore"));
        tryCompare(player, "hasTrack", false, 5000, "a track whose file is on the stick stops");

        // Nor is one loaded while the restore runs (a playlist window of
        // the page, the queue), and what plays elsewhere plays on.
        // What is up gives way first: the queue keeps it waiting otherwise.
        toast.clear();
        player.load("rekordbox", stick + "/PIONEER", "a", aFile, "Track a", "Artist", "", []);
        compare(player.hasTrack, false, "a track of the stick is not loaded");
        compare(toast.showing, true, "the card is up");
        tryCompare(toast.cardItem, "opacity", 1, 3000, "and seen");
        compare(toast.text, "Not played. Seabass is restoring a backup to JOBSTICK right now. Play its tracks "
                + "when the restore is done.");
        compare(toast.kind, "warning", "what did not happen (#546)");
        player.load("rekordbox", "/lib", "a", aFile, "Track a", "Artist", "", []);
        verify(player.hasTrack, "a track from elsewhere is");
        queue.clear();
        queue.append({sourceId: "a", filePath: aFile, streamingSource: "", title: "Track a", artist: "Artist",
                      artworkPath: ""});
        queue.append({sourceId: "b", filePath: stick + "/Contents/a.mp3", streamingSource: "", title: "Track b",
                      artist: "Artist", artworkPath: ""});
        player.setQueue(queue, "rekordbox", "/lib");
        player.next();
        compare(player.currentSourceId, "a", "a queue row whose file is on the stick is not loaded");
        controllerFixture.releaseStickJob(stick);
        player.stop();
    }

    // Every page open in the window is asked, not only the one in front,
    // and by the sticks it reads from too (#342): an export's source, a
    // Browse page under another page.
    Component {
        id: plainPage
        Item {
            property string sourceRekordboxPath: ""
        }
    }
    function test_o_aRestoreClosesEveryPageThatReadsItsStick() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const dialog = findChild(win, "stickGoneDialog");
        const stick = controllerFixture.jobStick("JOBSOURCE");

        stackView.push(plainPage, {sourceRekordboxPath: stick + "/PIONEER"}, StackView.Immediate);
        verify(holdJob(stick, "restore"), "the restore onto the export's source");
        tryCompare(dialog, "opened", true, 5000, "a page reading from the stick goes");
        verify(dialog.headline.indexOf("Seabass is restoring a backup to JOBSTICK right now.") === 0, dialog.headline);
        dialog.accept();
        tryVerify(() => stackView.depth === 1 && !stackView.busy, 5000, "back to the stick list");
        controllerFixture.releaseStickJob(stick);

        const page = openBrowse(win, "JOBSOURCE", stick);
        stackView.push(plainPage, {}, StackView.Immediate);
        tryVerify(() => stackView.depth === 3 && !stackView.busy, 5000);
        verify(holdJob(stick, "restore"), "the restore onto the stick Browse below reads");
        tryCompare(dialog, "opened", true, 5000, "a page under another one goes too");
        dialog.accept();
        tryVerify(() => stackView.depth === 1 && !stackView.busy, 5000, "back to the stick list");
        EditSessionRegistry.mediaController.closeFolder(stick);
    }

    // Another stick where the open page's was (#626), as the stick list
    // has it: the notice comes up though nobody saw the first one go, stays
    // when it had, and only the first stick or the start page ends it.
    function test_o2_anotherStickInThePagesPlace() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const dialog = findChild(win, "stickGoneDialog");
        const stick = controllerFixture.jobStick("SWAPPED");
        const media = EditSessionRegistry.mediaController;
        const plug = number => {
            controllerFixture.setStickStrongIdAt(stick, number);
            media.sticks.countsChanged();
        };
        controllerFixture.setStickStrongIdAt(stick, "AAAA-0001");
        openBrowse(win, "SWAPPED", stick);
        plug("AAAA-0001");
        compare(dialog.opened, false, "the page's own stick");

        plug("BBBB-0002");
        tryCompare(dialog, "opened", true, 5000, "swapped without a gone in between");
        compare(dialog.anotherStick, true);
        verify(dialog.headline.indexOf("SWAPPED") >= 0, "names the page's stick: " + dialog.headline);
        const session = () => EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
        compare(session(), null, "nothing can be staged for the other one");
        plug("AAAA-0001");
        tryCompare(dialog, "opened", false, 5000, "its own stick back: the page goes on");
        compare(stackView.depth, 2);

        // Gone first, then the other one.
        media.closeFolder(stick);
        tryCompare(dialog, "opened", true, 5000, "gone");
        compare(dialog.anotherStick, false);
        controllerFixture.setStickStrongIdAt(stick, "BBBB-0002");
        compare(media.openFolder(stick), "", "listed again");
        tryCompare(dialog, "anotherStick", true, 5000);
        wait(200);
        compare(dialog.opened, true, "another stick does not close it");
        plug("AAAA-0001");
        tryCompare(dialog, "opened", false, 5000);

        // Under a page that reads no stick.
        stackView.push(plainPage, {}, StackView.Immediate);
        tryVerify(() => stackView.depth === 3 && !stackView.busy, 5000);
        plug("BBBB-0002");
        tryCompare(dialog, "opened", true, 5000, "the page under it goes too");
        dialog.accept();
        tryVerify(() => stackView.depth === 1 && !stackView.busy, 5000, "back to the stick list");
        plug("BBBB-0002");
        wait(200);
        compare(dialog.opened, false, "nothing left that read the first one");
        verify(session() !== null, "the other stick can be edited at once");
        openBrowse(win, "SWAPPED", stick);
        plug("BBBB-0002");
        wait(200);
        compare(dialog.opened, false, "opened from the list, it is the page's own");
        media.closeFolder(stick);
        controllerFixture.restoreStickIdentityProbe();
    }

    // As a player or rekordbox writes a stick. Other content each time: the
    // same bytes with a new time are no change.
    property int timesWritten: 0
    function writeElsewhere(stick) {
        timesWritten++;
        verify(stickFixture.writeText(stick + "/PIONEER/rekordbox/exportExt.pdb", "x".repeat(timesWritten)));
    }
    // The sticks a page offers. The window's own list holds one opened folder
    // at a time.
    Component {
        id: sticksOfAPage
        QtObject {
            property var rows: []
            readonly property QtObject sticks: QtObject {
                signal countsChanged()
                readonly property int count: rows.length
                function rowCount() { return rows.length; }
                function get(i) { return rows[i]; }
            }
        }
    }
    function listOf(sticks) {
        return createTemporaryObject(sticksOfAPage, testCase, {rows: sticks.map(stick => ({
            label: stick.slice(stick.lastIndexOf("/") + 1), mountPoint: stick, devicePath: "", mounted: true, isFolder: true,
            isBrowsedBackup: false, hasRekordbox: true, rekordboxPath: stick + "/PIONEER", hasEngine: false, enginePath: "",
            libraryId: EditSessionRegistry.libraryIdForPath(stick + "/PIONEER")}))});
    }

    Component {
        id: oneTrackPage
        Item {
            property string rekordboxPath
            property bool showsReadBelow: false
            property int timesLeft: 0
            function leaveForStart() { timesLeft++; }
        }
    }
    Component {
        id: stagedSession
        QtObject {
            property int pendingCount: 2
            property bool writing: false
            // As the page's EditSessionHost.
            readonly property int ownPendingCount: pendingCount
            readonly property bool ownsStagedChanges: pendingCount > 0
            readonly property string feature: "addcue"
            property int discards: 0
            property int questions: 0
            function discardOwn() { discards++; pendingCount = 0; return true; }
            function discardThen(after) { questions++; }
            function pageNameFor(owner) { return "Browse Library"; }
        }
    }

    // #628: the stick was changed on a player while its page stayed open. The
    // page keeps what it shows and says so, until it is asked to read again.
    function test_o3_changedElsewhereWhileThePageStayedOpen() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const line = findChild(win, "oldRowsLine");
        const button = findChild(line, "oldRowsButton");
        const stick = controllerFixture.jobStick("CHANGED");
        const media = EditSessionRegistry.mediaController;
        const page = openBrowse(win, "CHANGED", stick);
        const id = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        compare(line.visible, false);
        // Until the page's stick is stamped nothing can be compared with.
        const away = changed => {
            wait(500);
            media.stickRemoved(id, "CHANGED");
            if (changed) {
                writeElsewhere(stick);
            }
            media.stickReturned(id, "folder", stick);
        };
        away(false);
        wait(500);
        compare(line.visible, false, "back as it was");

        away(true);
        tryCompare(line, "visible", true, 5000);
        compare(stackView.currentItem, page, "the page stays");
        compare(line.text, "This stick was changed since this page read it.");
        compare(button.text, "Read Again");
        const session = createTemporaryObject(stagedSession, testCase);
        line.session = session;
        line.edits = session;
        compare(line.text, "This stick was changed since this page read it. Your 2 unsaved changes are discarded when "
                + "you read again. If you save first, tracks that changed since are left alone.");
        compare(button.text, "Discard and Read Again");
        session.writing = true;
        compare(button.enabled, false, "not while it is being saved");
        session.writing = false;
        // The track's page shows what Browse read: as old as that.
        stackView.push(oneTrackPage, {rekordboxPath: stick + "/PIONEER", showsReadBelow: true}, StackView.Immediate);
        tryCompare(button, "text", "Back to the stick list");
        compare(line.visible, true);
        stackView.pop(StackView.Immediate);
        tryCompare(stackView, "currentItem", page, 5000);
        line.session = session;
        line.edits = session;
        button.clicked();
        compare(session.discards, 1);
        tryCompare(line, "visible", false, 5000);
        compare(stackView.currentItem, page);

        // A page that is about one track has no way to read again.
        const track = stackView.push(oneTrackPage, {rekordboxPath: stick + "/PIONEER"}, StackView.Immediate);
        tryCompare(stackView, "currentItem", track, 5000);
        compare(line.visible, false, "it read what is there now");
        away(true);
        tryCompare(line, "visible", true, 5000);
        compare(button.text, "Back to the stick list");
        button.clicked();
        compare(track.timesLeft, 1);
        stackView.pop(StackView.Immediate);
        tryCompare(stackView, "currentItem", page, 5000);
        tryCompare(line, "visible", true, 5000, "the page under it is as old");
        media.closeFolder(stick);
    }

    Component {
        id: repairPage
        Item {
            property string rekordboxPath
            property int stagedByOthers: 3
            property var ownEdits: null
            property int reads: 0
            function readAgain() { reads++; }
        }
    }

    // #628: reading again discards what the page in front staged, and not
    // what waits for Save on the page under it.
    function test_o4_readAgainLeavesAnotherPagesChanges() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const line = findChild(win, "oldRowsLine");
        const button = findChild(line, "oldRowsButton");
        const stick = controllerFixture.jobStick("BESIDE");
        const media = EditSessionRegistry.mediaController;
        openBrowse(win, "BESIDE", stick);
        const id = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        const page = stackView.push("qrc:/qt/qml/SeabassGui/src/gui/qml/PendingDeletionsPage.qml",
            {stickLabel: "BESIDE", rekordboxPath: stick + "/PIONEER", enginePath: ""}, StackView.Immediate);
        verify(page !== null);
        tryCompare(stackView, "currentItem", page, 5000);
        const comesBackChanged = () => {
            wait(500);
            media.stickRemoved(id, "BESIDE");
            writeElsewhere(stick);
            media.stickReturned(id, "folder", stick);
            // As pressed in the notice about a session that holds the stick.
            EditSessionRegistry.acknowledgeStickReturned();
        };
        comesBackChanged();
        tryCompare(line, "visible", true, 5000);
        const session = page.ownEdits.session;
        verify(session !== null);
        verify(stickFixture.stageAs(session, "addcue", 2), "cues staged in Browse");
        compare(line.text, "This stick was changed since this page read it.", "none of this page's");
        compare(button.text, "Read Again");
        verify(stickFixture.stageAs(session, "free-up-space", 1));
        verify(line.text.indexOf(" Your unsaved change is discarded when you read again. ") > 0, line.text);
        compare(button.text, "Discard and Read Again");
        button.clicked();
        compare(session.pendingCountOf("free-up-space"), 0);
        compare(session.pendingCountOf("addcue"), 2, "Browse's cues are still there");
        tryCompare(line, "visible", false, 5000);
        session.discard();

        // A page whose changes are staged as another page's says how many
        // of them are that one's, and asks.
        const repairs = stackView.push(repairPage, {rekordboxPath: stick + "/PIONEER"}, StackView.Immediate);
        tryCompare(stackView, "currentItem", repairs, 5000);
        comesBackChanged();
        tryCompare(line, "visible", true, 5000);
        const edits = createTemporaryObject(stagedSession, testCase, {pendingCount: 5});
        line.edits = edits;
        verify(line.text.indexOf(" Your 5 unsaved changes are discarded when you read again, 3 of them from Browse Library. ") > 0,
               line.text);
        button.clicked();
        compare([edits.questions, edits.discards, repairs.reads], [1, 0, 0], "asked, and nothing done yet");
        edits.pendingCount = 3;
        compare(button.text, "Read Again", "only the other page's are left");
        button.clicked();
        compare([edits.questions, edits.discards, repairs.reads], [1, 0, 1]);

        // The real one, opened with Browse's cues staged.
        verify(stickFixture.stageAs(session, "addcue", 3));
        const files = stackView.push("qrc:/qt/qml/SeabassGui/src/gui/qml/AnalysisFilesPage.qml",
            {stickLabel: "BESIDE", rekordboxPath: stick + "/PIONEER", enginePath: ""}, StackView.Immediate);
        verify(files !== null);
        tryCompare(stackView, "currentItem", files, 5000);
        tryCompare(files, "stagedByOthers", 3, 5000, "counted once the session is open");
        compare(line.edits, files.ownEdits);
        compare(button.text, "Read Again", "none of its own yet");
        verify(stickFixture.stageAs(session, "addcue", 5), "two repairs beside them");
        verify(line.text.indexOf(" Your 5 unsaved changes are discarded when you read again, 3 of them from Browse Library. ") > 0,
               line.text);
        compare(button.text, "Discard and Read Again");
        button.clicked();
        const question = findChild(files, "discardDialog");
        tryCompare(question, "opened", true, 5000, "asked first");
        compare(session.pendingCountOf("addcue"), 5, "and nothing discarded yet");
        question.reject();
        tryCompare(question, "opened", false, 5000);
        compare(session.pendingCountOf("addcue"), 5);
        session.discard();
        stackView.pop(null, StackView.Immediate);
        media.closeFolder(stick);
    }

    // #628: a page's second stick, picked on the page itself.
    function test_o5_theOtherStickOfAPage_data() {
        return [
            {tag: "update backup", page: "UpdateBackupStickPage", button: "Read Again"},
            {tag: "metadata backup", page: "MetadataBackupPage", button: "Back to the stick list"},
        ];
    }
    function pickSecondStick(page, metadata, stick) {
        if (metadata) {
            findChild(page, "sourcePicker").activated(page.sourceModel.findIndex(entry => entry.catalogPath === stick + "/PIONEER"));
        } else {
            page.compareWith(page.others.find(entry => entry.rekordboxPath === stick + "/PIONEER").key);
        }
    }
    function test_o5_theOtherStickOfAPage(data) {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const line = findChild(win, "oldRowsLine");
        const media = EditSessionRegistry.mediaController;
        const main = controllerFixture.jobStick("MAINONE");
        const other = controllerFixture.jobStick("OTHERONE");
        const third = controllerFixture.jobStick("THIRDONE");
        compare(media.openFolder(main), "");
        const mainId = EditSessionRegistry.libraryIdForPath(main + "/PIONEER");
        const properties = {stickLabel: "MAINONE", rekordboxPath: main + "/PIONEER", enginePath: "",
                            mediaController: listOf([main, other, third])};
        const metadata = data.page === "MetadataBackupPage";
        if (metadata) {
            properties.libraryId = mainId;
            properties.appSettingsController = pageSettings;
        }
        const page = stackView.push("qrc:/qt/qml/SeabassGui/src/gui/qml/" + data.page + ".qml", properties, StackView.Immediate);
        verify(page !== null);
        tryCompare(stackView, "currentItem", page, 5000);
        const idle = () => tryVerify(() => !(metadata ? page.busy : page.controller.busy), 5000);
        const pick = stick => {
            idle();
            pickSecondStick(page, metadata, stick);
        };
        const comesBackChanged = (stick, label) => {
            wait(500);
            const id = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
            media.stickRemoved(id, label);
            writeElsewhere(stick);
            media.stickReturned(id, "folder", stick);
        };
        pick(other);
        tryVerify(() => page.alsoReads.indexOf(other + "/PIONEER") >= 0, 5000, "the page names it");
        comesBackChanged(other, "OTHERONE");
        tryCompare(line, "visible", true, 5000);
        compare(findChild(line, "oldRowsButton").text, data.button);

        // Another one picked instead: what is shown now was just read.
        pick(third);
        tryVerify(() => page.alsoReads.indexOf(third + "/PIONEER") >= 0, 5000, "the page names the new one");
        tryCompare(line, "visible", false, 5000, "the line was about the other one");

        // The new one changed as well, and read again on the page itself.
        comesBackChanged(third, "THIRDONE");
        tryCompare(line, "visible", true, 5000);
        idle();
        if (metadata) {
            findChild(page, "sourcePicker").activated(0);
            tryVerify(() => page.alsoReads.length === 0, 5000, "the backups on this computer");
        } else {
            findChild(page, "compareAgainButton").clicked();
        }
        tryCompare(line, "visible", false, 5000);
        stackView.pop(null, StackView.Immediate);
        media.closeFolder(main);
    }

    // #342: the second stick of a page is restored. The page goes, as one
    // whose own stick is: it shows what was there before. Also when that
    // stick is picked while the restore runs.
    function test_o6_aRestoreOfTheOtherStickClosesThePage_data() {
        const pages = [{tag: "update backup", page: "UpdateBackupStickPage"}, {tag: "metadata backup", page: "MetadataBackupPage"}];
        return pages.map(({tag, page}) => ({tag: tag, page: page, before: false}))
            .concat(pages.map(({tag, page}) => ({tag: tag + ", picked during the restore", page: page, before: true})));
    }
    function test_o6_aRestoreOfTheOtherStickClosesThePage(data) {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const dialog = findChild(win, "stickGoneDialog");
        const media = EditSessionRegistry.mediaController;
        const [main, other, third] = ["RESTMAIN", "RESTOTHER", "RESTTHIRD"].map(label => controllerFixture.jobStick(label));
        compare(media.openFolder(main), "");
        const metadata = data.page === "MetadataBackupPage";
        const properties = {stickLabel: "RESTMAIN", rekordboxPath: main + "/PIONEER", enginePath: "",
                            mediaController: listOf([main, other, third])};
        if (metadata) {
            properties.libraryId = EditSessionRegistry.libraryIdForPath(main + "/PIONEER");
            properties.appSettingsController = pageSettings;
        }
        const page = stackView.push("qrc:/qt/qml/SeabassGui/src/gui/qml/" + data.page + ".qml", properties, StackView.Immediate);
        verify(page !== null);
        tryCompare(stackView, "currentItem", page, 5000);
        const idle = () => tryVerify(() => !(metadata ? page.busy : page.controller.busy), 5000);
        idle();
        if (data.before) {
            verify(holdJob(other, "restore"), "the restore has its hold");
            wait(200);
            compare(dialog.opened, false, "not a stick of this page yet");
            pickSecondStick(page, metadata, other);
        } else {
            pickSecondStick(page, metadata, other);
            tryVerify(() => page.alsoReads.indexOf(other + "/PIONEER") >= 0, 5000, "the page names it");
            idle();
            verify(holdJob(third, "restore"), "a restore onto a stick the page does not read");
            wait(200);
            compare(dialog.opened, false, "leaves it alone");
            controllerFixture.releaseStickJob(third);
            verify(holdJob(other, "restore"), "the restore has its hold");
        }
        tryCompare(dialog, "opened", true, 5000, "the page goes");
        compare(dialog.title, "USB stick being restored");
        controllerFixture.releaseStickJob(other);
        dialog.accept();
        tryVerify(() => stackView.depth === 1 && !stackView.busy, 5000, "back to the stick list");
        tryCompare(dialog, "opened", false, 5000);
        media.closeFolder(main);
    }

    // A music folder on the stick (#458), also one
    // chosen on the page itself: it goes, and nothing is read meanwhile.
    function test_p_aRestoreClosesAFolderOnItsStick() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const dialog = findChild(win, "stickGoneDialog");
        const stick = controllerFixture.jobStick("JOBFOLDER");
        const other = controllerFixture.jobStick("JOBOTHER");
        stackView.get(0).playFolderRequested(other + "/PIONEER");
        tryVerify(() => stackView.depth === 2 && !stackView.busy, 5000);
        const page = stackView.currentItem;
        tryVerify(() => page.controller.listed, 10000);
        verify(holdJob(stick, "restore"), "the restore onto another stick");
        wait(200);
        compare(dialog.opened, false, "a restore elsewhere leaves the page alone");
        page.openAnotherFolder(stick + "/PIONEER");
        tryCompare(dialog, "opened", true, 5000, "a folder chosen on the restore's stick");
        compare(page.controller.scanning, false, "a stick being restored is read");
        compare(page.controller.folderPath, other + "/PIONEER", "a stick being restored was opened");
        dialog.accept();
        tryVerify(() => stackView.depth === 1 && !stackView.busy, 5000, "back to the stick list");
        controllerFixture.releaseStickJob(stick);
    }

    // Dropped on the window (#458): taken at home and by the folder's page,
    // not where a drop imports, and only files from outside.
    function test_q_musicDroppedOnTheWindow() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const area = findChild(win, "musicDropArea");
        const stick = controllerFixture.jobStick("JOBDROP");
        const url = "file://" + (stick.startsWith("/") ? "" : "/") + stick + "/PIONEER";
        compare(area.enabled, true, "home takes it");
        compare(area.takes({source: null, hasUrls: true, urls: [url]}), true);
        compare(area.takes({source: area, hasUrls: true, urls: [url]}), false, "a drag of Seabass's own");
        compare(area.takes({source: null, hasUrls: true, urls: ["https://example.org/a.mp3"]}), false);
        compare(area.takes({source: null, hasUrls: false, urls: []}), false);

        window_drop(area, [url]);
        tryVerify(() => stackView.depth === 2 && !stackView.busy, 5000);
        const page = stackView.currentItem;
        tryCompare(page, "folderPath", stick + "/PIONEER", 5000, "one folder opens");
        compare(area.enabled, true, "and its page takes the next");
        window_drop(area, [url + "/a.mp3", "smb://server/c.mp3", url + "/b.mp3", "https://example.org/a.mp3"]);
        compare(stackView.depth, 2, "on the same page");
        compare(page.droppedPaths.length, 2);
        compare(page.droppedAddresses, 2);
        verify(win.pageStickPaths(page).indexOf(stick + "/PIONEER/a.mp3") >= 0, "a restore and an eject know of them");

        stackView.pop(null, StackView.Immediate);
        openBrowse(win, "JOBDROP", stick);
        compare(area.enabled, false, "Browse imports what is dropped");
        stackView.pop(null, StackView.Immediate);
        EditSessionRegistry.mediaController.closeFolder(stick);
    }
    function window_drop(area, urls) {
        const drop = {source: null, hasUrls: true, urls: urls, accept: () => {}};
        verify(area.takes(drop));
        area.Window.window.playDropped(urls);
    }

    // Dropped music has a row on the home to come back to it, until it is
    // closed (#545); other folders come and go beside it.
    function test_q_droppedMusicIsComeBackTo() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const home = stackView.get(0);
        const stick = controllerFixture.jobStick("JOBDROPAGAIN");
        const url = "file://" + (stick.startsWith("/") ? "" : "/") + stick + "/PIONEER";
        const opened = () => {
            tryVerify(() => stackView.depth === 2 && !stackView.busy, 5000);
            return stackView.currentItem;
        };
        compare(home.hasDroppedMusic, false);
        window_drop(findChild(win, "musicDropArea"), [url + "/a.mp3", url + "/b.mp3", "https://example.org/a.mp3"]);
        let page = opened();
        const paths = page.droppedPaths;
        compare(paths.length, 2);
        tryVerify(() => page.controller.errorMessage.length > 0, 5000, "neither is there");
        compare(home.hasDroppedMusic, false, "nothing to come back to");

        page.droppedMusicListed(paths, 1);  // as when there is music in it
        stackView.pop(null, StackView.Immediate);
        compare(home.hasDroppedMusic, true);
        home.activateComputerEntry("droppedMusic");
        page = opened();
        compare(page.folderPath, "");
        compare(page.droppedPaths.join(), paths.join());
        compare(page.droppedAddresses, 1);
        compare(page.droppedAgain, true, "and it starts nothing");

        page.openAnotherFolder(stick + "/PIONEER");
        compare(home.hasDroppedMusic, true, "another folder is another row");
        stackView.pop(null, StackView.Immediate);

        home.playPickedFolder(url);
        page = opened();
        compare(page.folderPath, stick + "/PIONEER");
        compare(home.hasDroppedMusic, true);
        page.closeRequested("droppedMusic");
        tryVerify(() => stackView.depth === 1 && !stackView.busy, 5000, "closed from a page: back home");
        compare(home.hasDroppedMusic, false);
        win.closeMusic("musicFolder:" + stick + "/PIONEER");
    }

    // Closing a music folder (#553) stops its music, also a song of its
    // playlists that lies elsewhere, and no other.
    function test_q_closingAMusicFolder() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const home = stackView.get(0);
        const media = EditSessionRegistry.mediaController;
        const stick = controllerFixture.jobStick("JOBCLOSEMUSIC");
        const first = controllerFixture.jobStick("JOBMUSICONE") + "/PIONEER";
        const second = controllerFixture.jobStick("JOBMUSICTWO") + "/PIONEER";
        const listed = () => media.musicFolders.map((folder) => folder.path);
        for (const folder of [first, second]) {
            home.playPickedFolder("file://" + (folder.startsWith("/") ? "" : "/") + folder);
            tryVerify(() => stackView.depth === 2 && !stackView.busy, 5000);
            stackView.pop(null, StackView.Immediate);
        }
        verify(listed().indexOf(first) >= 0 && listed().indexOf(second) >= 0, "both have a row: " + listed());

        const song = stick + "/elsewhere.wav";
        verify(artworkFixture.writeNoiseWav(song, 20, 0, 5));
        const player = windowPlayer(win);
        const play = (from) => {
            player.load("folder", "", song, song, "Elsewhere", "", "", [], "");
            win.musicPlaysFrom = from;
            compare(player.hasTrack, true);
        };
        play("musicFolder:" + second);
        win.closeMusic("musicFolder:" + first);
        compare(player.hasTrack, true, "the other folder's music plays on");
        compare(listed().indexOf(first), -1);
        verify(listed().indexOf(second) >= 0);
        win.closeMusic("musicFolder:" + second + "/");
        compare(player.hasTrack, false, "its own stops");
        compare(listed().indexOf(second), -1);

        play("droppedMusic");
        home.playPickedFolder("file://" + (first.startsWith("/") ? "" : "/") + first);
        tryVerify(() => stackView.depth === 2 && !stackView.busy, 5000);
        stackView.currentItem.closeRequested("musicFolder:" + first);
        tryVerify(() => stackView.depth === 1 && !stackView.busy, 5000, "back home");
        compare(listed().indexOf(first), -1);
        compare(player.hasTrack, true);
        win.closeMusic("droppedMusic");
        compare(player.hasTrack, false);

        // A track of a stick that was played after it is not the folder's.
        win.musicPlaysFrom = "droppedMusic";
        player.load("engine", "", "1", song, "Elsewhere", "", "", [], "");
        win.closeMusic("droppedMusic");
        compare(player.hasTrack, true);
        player.stop();
        for (const root of [stick, first.replace("/PIONEER", ""), second.replace("/PIONEER", "")]) {
            media.closeFolder(root);
        }
    }

    // Played by a click in a folder's list, closed on the start page: it
    // stops, and only with its own folder (#553).
    function test_q_aClickedSongStopsWithItsFolder() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const home = stackView.get(0);
        const media = EditSessionRegistry.mediaController;
        const player = windowPlayer(win);
        const folder = controllerFixture.jobStick("JOBCLICKED") + "/PIONEER";
        const other = controllerFixture.jobStick("JOBNOTCLICKED") + "/PIONEER";
        verify(artworkFixture.writeNoiseWav(folder + "/song.wav", 20, 0, 5));
        const open = (path) => {
            home.playPickedFolder("file://" + (path.startsWith("/") ? "" : "/") + path);
            tryVerify(() => stackView.depth === 2 && !stackView.busy, 5000);
            return stackView.currentItem;
        };
        open(other);
        stackView.pop(null, StackView.Immediate);
        const page = open(folder);
        const list = findChild(page, "folderTrackList");
        tryCompare(list, "count", 1, 10000);
        tryVerify(() => { list.forceLayout(); return list.itemAtIndex(0) !== null; }, 5000);
        verify(waitForPolish(win));
        mouseDoubleClickSequence(list.itemAtIndex(0));
        tryCompare(player, "hasTrack", true, 5000);
        stackView.pop(null, StackView.Immediate);
        home.closeMusicRequested("musicFolder:" + other);
        compare(player.hasTrack, true, "the other folder's row");
        home.closeMusicRequested("musicFolder:" + folder);
        compare(player.hasTrack, false, "its own");
        compare(media.musicFolders.filter((row) => row.path === folder || row.path === other).length, 0);
    }

    // The window's own look at a stick, told on the start page and on the
    // folder player's (#553).
    function test_q_aRealNoteIsToldOnBothPages() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const home = stackView.get(0);
        const settings = home.appSettingsController;
        const offers = findChild(win, "stickOffers");
        const stick = controllerFixture.jobStick("JOBNOTE");
        const records = backupFixture.plantRecords(stick, 1, 0);
        verify(backupFixture.noteInProgress(stick, records.automatic));
        const before = settings.justPlayer;
        try {
            settings.justPlayer = true;
            offers.sticks = [{label: "JOBNOTE", mountPoint: stick, devicePath: "/dev/none1", mounted: true, libraryId: "",
                              hasRekordbox: false, hasEngine: false, hasOneLibrary: false, isFolder: false,
                              isBrowsedBackup: false}];
            const title = "The last save to JOBNOTE did not finish";
            const strip = findChild(home, "stickOfferStrip");
            tryCompare(strip, "title", title, 10000);
            compare(strip.visible, true);
            home.playPickedFolder("file://" + (stick.startsWith("/") ? "" : "/") + stick + "/Contents");
            tryVerify(() => stackView.depth === 2 && !stackView.busy, 5000);
            const there = findChild(stackView.currentItem, "stickOfferStrip");
            compare(there.visible, true);
            compare(there.title, title);
            // Settled meanwhile: back on the start page it is looked at again.
            verify(backupFixture.noteInProgress(stick, ["gone"]));
            compare(there.visible, true);
            stackView.currentItem.closeRequested("musicFolder:" + stick + "/Contents");
            tryCompare(strip, "visible", false, 10000);
        } finally {
            settings.justPlayer = before;
        }
    }

    // Just a music player: the window opens on the folder that was open last,
    // plays nothing, and Back leads to the start page (#553).
    function test_q_aPlayerStartsInItsFolder() {
        const folder = controllerFixture.jobStick("JOBSTART") + "/PIONEER";
        verify(artworkFixture.writeNoiseWav(folder + "/song.wav", 20, 0, 5));
        const first = makeWindow();
        const settings = findChild(first, "stackView").get(0).appSettingsController;
        const before = settings.justPlayer;
        try {
            settings.justPlayer = true;
            findChild(first, "stackView").get(0).playPickedFolder("file://" + (folder.startsWith("/") ? "" : "/") + folder);
            const win = makeWindow();
            const stackView = findChild(win, "stackView");
            tryCompare(stackView, "depth", 2, 10000);
            compare(stackView.currentItem.folderPath, folder);
            tryCompare(findChild(stackView.currentItem, "folderTrackList"), "count", 1, 10000);
            compare(windowPlayer(win).hasTrack, false);
            stackView.pop(null, StackView.Immediate);
            wait(1500);
            compare(stackView.depth, 1, "Back stays on the start page");
            stackView.get(0).closeMusicRequested("musicFolder:" + folder);

            const closed = makeWindow();
            wait(1500);
            compare(findChild(closed, "stackView").depth, 1, "closed: the start page");
        } finally {
            settings.justPlayer = before;
        }
    }

    // A save that did not finish comes before the music, and "Show the Tools"
    // leads to the stick on the start page from wherever it is pressed (#553).
    function test_q_anUnfinishedSaveComesBeforeTheMusic() {
        const folder = controllerFixture.jobStick("JOBMUSIC") + "/PIONEER";
        verify(artworkFixture.writeNoiseWav(folder + "/song.wav", 20, 0, 5));
        const url = "file://" + (folder.startsWith("/") ? "" : "/") + folder;
        const stick = controllerFixture.jobStick("JOBHALF");
        const records = backupFixture.plantRecords(stick, 1, 0);
        verify(backupFixture.noteInProgress(stick, records.automatic));
        const row = (label, mountPoint, device, dj) => ({label: label, mountPoint: mountPoint, devicePath: device,
            mounted: true, libraryId: "", hasRekordbox: dj, hasEngine: false, hasOneLibrary: false, isFolder: false,
            isBrowsedBackup: false, isSdCard: false});
        const djStick = row("JOBDJ", controllerFixture.jobStick("JOBDJ"), "/dev/none2", true);
        const half = row("JOBHALF", stick, "/dev/none3", false);
        const first = makeWindow();
        const settings = findChild(first, "stackView").get(0).appSettingsController;
        const before = settings.justPlayer;
        try {
            settings.justPlayer = true;
            findChild(first, "stackView").get(0).playPickedFolder(url);

            // A plain DJ stick: the music, with the strip over it.
            const plain = makeWindow();
            findChild(plain, "stickOffers").sticks = [djStick];
            const plainStack = findChild(plain, "stackView");
            tryCompare(plainStack, "depth", 2, 10000);
            compare(findChild(plainStack.currentItem, "stickOfferStrip").title, "JOBDJ is a DJ stick");

            const win = makeWindow();
            findChild(win, "stickOffers").sticks = [djStick, half];
            const stackView = findChild(win, "stackView");
            const home = stackView.get(0);
            const strip = findChild(home, "stickOfferStrip");
            tryCompare(strip, "title", "The last save to JOBHALF did not finish", 10000);
            wait(1500);
            compare(stackView.depth, 1, "the start page stays");
            compare(strip.visible, true);

            home.playPickedFolder(url);
            tryVerify(() => stackView.depth === 2 && !stackView.busy, 5000);
            const page = stackView.currentItem;
            tryCompare(findChild(page, "folderTrackList"), "count", 1, 10000);
            home.mediaController = createTemporaryObject(sticksComponent, testCase, {sticks: [djStick, half]});
            findChild(findChild(page, "stickOfferStrip"), "askStripAccept").clicked();
            compare(home.appSettingsController.justPlayer, false);
            tryVerify(() => stackView.depth === 1 && !stackView.busy, 5000, "back on the start page");
            compare(home.selectedStickKey, stick);
            const entry = findChild(home, "railStick:" + stick);
            verify(entry !== null && entry.visible);
        } finally {
            settings.justPlayer = before;
        }
    }

    // Not behind a dialog, which keeps the mouse and the keys from the page
    // but not a drag.
    function test_r_nothingIsDroppedBehindADialog() {
        const win = makeWindow();
        const area = findChild(win, "musicDropArea");
        compare(area.enabled, true);
        win.sayDone("Said over the window");
        wait(100);
        compare(area.enabled, true, "a word said over the window is no dialog");
        for (const name of ["stickGoneDialog", "quitDialog"]) {
            const dialog = findChild(win, name);
            verify(dialog, name);
            dialog.open();
            tryCompare(dialog, "opened", true, 5000);
            compare(area.enabled, false, name);
            dialog.close();
            tryCompare(area, "enabled", true, 5000, name + " closed");
        }
    }

    // Dropped while a restore replaces the stick it is on (#342): the page
    // comes, reads nothing, and goes.
    function test_s_aDropFromAStickBeingRestored() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const dialog = findChild(win, "stickGoneDialog");
        const stick = controllerFixture.jobStick("JOBDROPRESTORE");
        const other = controllerFixture.jobStick("JOBDROPOTHER");
        verify(holdJob(stick, "restore"));
        const url = path => "file://" + (path.startsWith("/") ? "" : "/") + path + "/PIONEER";
        window_drop(findChild(win, "musicDropArea"), [url(other), url(stick)]);
        tryCompare(dialog, "opened", true, 5000, "the restore is said");
        const page = stackView.currentItem;
        compare(page.controller.scanning, false, "a stick being restored is read");
        compare(page.controller.listed, false);
        dialog.accept();
        tryVerify(() => stackView.depth === 1 && !stackView.busy, 5000, "back to the stick list");
        controllerFixture.releaseStickJob(stick);
    }

    // "Just a music player" ticked while a backup runs (#553): it goes on,
    // and its bar stays on the start page that shows no stick any more.
    function test_justAPlayerKeepsARunningJobInSight() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const home = stackView.get(0);
        const settings = home.appSettingsController;
        const opened = openBackupPage(win, "JOBP");
        startHeldBackup(opened.page);
        try {
            settings.justPlayer = true;
            stackView.pop(null, StackView.Immediate);
            compare(findChild(home, "stickToolCards").visible, false);
            const bar = findChild(win, "backgroundSaveBar");
            const row = () => Array.from(bar.children).find(
                (child) => child.objectName === "stickJobRow" && child.job === opened.controller);
            tryVerify(() => bar.visible && row() !== undefined && row().visible, 5000, "the backup is on the bar");
            compare(opened.controller.backingUp, true, "and runs on");
        } finally {
            settings.justPlayer = false;
        }
        controllerFixture.holdBackupRuns(false);
        tryCompare(StickJobs, "running", false, 30000);
        compare(opened.controller.errorMessage, "");
    }
}
