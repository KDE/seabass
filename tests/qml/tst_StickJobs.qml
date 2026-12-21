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
// - The player goes on to the next track during a backup (not during a
//   restore), which a backup used to stop without a word.
// - Closing the window asks: Close when done closes once the backup has
//   ended and not before, Stop and close stops it and closes, Keep
//   working leaves it running.
TestCase {
    id: testCase
    name: "StickJobs"
    width: 400
    height: 300
    visible: true
    when: windowShown

    function makeWindow() {
        const comp = Qt.createComponent("qrc:/qt/qml/SeabassGui/src/gui/qml/Main.qml");
        compare(comp.status, Component.Ready, comp.errorString());
        const win = createTemporaryObject(comp, null, {});
        verify(win !== null);
        return win;
    }

    function cleanup() {
        controllerFixture.holdBackupRuns(false);
        tryVerify(() => !StickJobs.running, 30000, "every backup has ended");
        EditSessionRegistry.quitting = false;
    }

    // The backup page of a new stick in the window, its preview back.
    function openBackupPage(win, label, refused) {
        const stick = controllerFixture.jobStick(label);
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
    // was pulled): nothing runs again, and the page opened again says
    // how it ended, from the same controller.
    function test_a2_anOutcomeMissedIsSaidWhenThePageIsBack() {
        const win = makeWindow();
        const stackView = findChild(win, "stackView");
        const opened = openBackupPage(win, "JOBG");
        const controller = opened.controller;
        startHeldBackup(opened.page);
        findChild(opened.page, "backButton").clicked();
        tryVerify(() => stackView.currentItem !== opened.page && !stackView.busy, 5000, "the page is left and gone");
        const toast = findChild(win, "windowToast");
        toast.text = "";
        controllerFixture.holdBackupRuns(false);
        tryCompare(StickJobs, "running", false, 30000);
        wait(100);
        compare(toast.text, "", "nothing is said with no page to say it on");
        verify(StickJobs.jobs.indexOf(controller) >= 0, "the controller is kept for its outcome");
        const said = controller.statusMessage;
        verify(said.length > 0, "the backup said how it ended");
        const again = win.openStickBackup({stickLabel: "JOBG", rekordboxPath: opened.stick + "/PIONEER",
                                           enginePath: ""});
        verify(again.controller === controller, "the page opened again has that controller");
        tryCompare(toast, "text", said, 5000);
        compare(controller.busy, false, "and nothing ran again by itself");
        stackView.pop(null, StackView.Immediate);
        tryVerify(() => StickJobs.jobs.indexOf(controller) < 0, 5000, "seen: let go of with its page");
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

    // The player as the window has it, and a queue to walk.
    readonly property string aFile: Qt.resolvedUrl("tst_StickJobs.qml").toString()
        .replace("file://", "").replace(/^\/([A-Za-z]:)/, "$1")
    PlaybackController { id: player; libraryBusy: EditSessionRegistry.anyWriting }
    ListModel { id: queue }
    function loadQueue() {
        player.stop();
        queue.clear();
        for (const id of ["a", "b"]) {
            queue.append({sourceId: id, filePath: aFile, streamingSource: "", title: "Track " + id,
                          artist: "Artist", artworkPath: ""});
        }
        player.setQueue(queue, "rekordbox", "/lib");
        player.load("rekordbox", "/lib", "a", aFile, "Track a", "Artist", "", []);
    }

    function test_c_thePlayerGoesOnDuringABackup() {
        const stick = controllerFixture.jobStick("JOBP");
        verify(controllerFixture.holdStickJob(stick, "backup"), "the backup's hold is taken");
        verify(EditSessionRegistry.stickJobRunning, "a stick job runs");
        compare(EditSessionRegistry.anyWriting, false, "but no write");
        compare(player.libraryBusy, false, "so the player is not held");
        loadQueue();
        player.next();
        compare(player.currentSourceId, "b", "and goes on to the next track");
        controllerFixture.releaseStickJob(stick);

        // A restore writes the stick: then the player waits, as before.
        verify(controllerFixture.holdStickJob(stick, "restore"), "the restore's hold is taken");
        compare(player.libraryBusy, true, "a restore holds the player");
        loadQueue();
        player.next();
        compare(player.currentSourceId, "a", "next waits for the restore");
        controllerFixture.releaseStickJob(stick);
        compare(player.libraryBusy, false);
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
        const dialog = askToClose(win);
        compare(dialog.title, "A backup waits for an answer");
        compare(dialog.headline, "The backup of JOBK was cancelled and asks whether to keep what it copied. Close "
                + "the window and keep it, or keep working?");
        findChild(dialog, "closeWhenDoneButton").clicked();
        tryCompare(win, "visible", false, 30000);
        compare(controller.pendingCancelDecision, false);
        compare(controller.statusMessage, "Kept. The next backup continues from here.", "kept, not discarded");
    }
}
