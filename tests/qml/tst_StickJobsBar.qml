// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// A full stick backup or restore on the bar at the foot of the window
// (#342), in the real window with a real StickBackupController on a small
// stick in scratch, its run held at a read (controllerFixture.holdBackupRuns)
// for as long as a test needs it running.
// - The bar's rows are the analyzer's PassiveProgress (one look), never a
//   ProgressTrack of the bar's own.
// - On another page the backup opens as a panel with its steps, minimises
//   to a strip and opens again, and Cancel there stops it.
// - Keep or discard after that cancel is answered on the bar, and the line
//   after says which was done.
// - How a job ended stays as one line with what to do next until Close:
//   done, cancelled, failed, the stick removed, a restore's stick removed.
//   A line seen on the bar is not said again by the page.
// - The title opens the page with the live controller.
// - A Clean Up Duplicates save and a backup show together.
TestCase {
    id: testCase
    name: "StickJobsBar"
    width: 400
    height: 300
    visible: true
    when: windowShown

    function makeWindow() {
        const comp = Qt.createComponent("qrc:/qt/qml/SeabassGui/src/gui/qml/Main.qml");
        compare(comp.status, Component.Ready, comp.errorString());
        const win = createTemporaryObject(comp, null, {width: 1100, height: 800});
        verify(win !== null);
        return win;
    }

    function cleanup() {
        controllerFixture.holdBackupRuns(false);
        controllerFixture.releaseOtherInstanceHold();
        stickFixture.releaseAllBackgroundSaves();
        // A test that failed half way leaves no question open for the next.
        for (const controller of StickJobs.jobs) {
            if (controller.pendingCancelDecision === true && controller.busy !== true) {
                controller.discardPartial();
            }
        }
        tryVerify(() => !StickJobs.running, 30000, "every backup has ended");
        for (const item of StickJobs.items) {
            item.dismiss();
        }
        tryVerify(() => StickJobs.items.length === 0 || StickJobs.items.every(item => item.hasPage), 5000,
                  "no result left over for the next test");
    }

    // The backup page of a new stick in the window, its preview back.
    function openBackupPage(win, label) {
        const stick = controllerFixture.jobStick(label);
        verify(stick.length > 0, "the stick is made");
        const page = win.openStickBackup({stickLabel: label, rekordboxPath: stick + "/PIONEER", enginePath: ""});
        verify(page !== null);
        tryVerify(() => page.controller.previewing === false && page.controller.lastBackup.exists !== undefined
                  && findChild(page, "backUpButton").enabled, 30000, "the preview is back and Back Up Now offered");
        return {stick: stick, page: page, controller: page.controller};
    }

    // Back Up Now, held running at a read (once `afterFiles` are in).
    function startHeldBackup(page, afterFiles) {
        controllerFixture.holdBackupRuns(true, afterFiles || 0);
        findChild(page, "backUpButton").clicked();
        tryVerify(() => controllerFixture.backupRunHeld(), 30000, "the backup runs");
        tryCompare(StickJobs, "running", true, 5000);
    }

    function leave(win, page) {
        const stackView = findChild(win, "stackView");
        findChild(page, "backButton").clicked();
        tryVerify(() => stackView.currentItem !== page && !stackView.busy, 5000, "the page is left");
    }

    // The bar's row of this controller, once it shows.
    function jobRow(win, controller) {
        const bar = findChild(win, "backgroundSaveBar");
        let found = null;
        tryVerify(() => {
            found = null;
            for (const child of bar.children) {
                if (child.objectName === "stickJobRow" && child.job === controller && child.running) {
                    found = child;
                }
            }
            return found !== null;
        }, 5000, "the bar shows the job");
        return found;
    }
    function rowGone(win, controller) {
        const bar = findChild(win, "backgroundSaveBar");
        for (const child of bar.children) {
            if (child.objectName === "stickJobRow" && child.job === controller && child.running) {
                return false;
            }
        }
        return true;
    }
    function actionKeys(row) {
        const keys = [];
        for (const action of row.actions) {
            keys.push(action.key);
        }
        return keys.join(",");
    }
    function button(row, key) {
        laidOut(row);
        const found = findChild(row, "passiveProgressAction_" + key);
        verify(found !== null && found.visible, key + " is on the row");
        return found;
    }
    // The bar laid out and drawn, before a click goes to where it shows.
    function laidOut(row) {
        waitForPolish(row.parent);
        waitForRendering(row);
    }
    function isA(item, type) {
        return String(item).indexOf(type) === 0;
    }
    function ancestorIsA(item, type, stop) {
        for (let at = item.parent; at !== null && at !== stop; at = at.parent) {
            if (isA(at, type)) {
                return true;
            }
        }
        return false;
    }
    // Every ProgressTrack under `item`.
    function progressTracks(item, into) {
        for (const child of item.children) {
            if (isA(child, "ProgressTrack")) {
                into.push(child);
            }
            progressTracks(child, into);
        }
        return into;
    }

    function test_a_aBackupOnAnotherPageIsAPanelThatMinimisesAndCancels() {
        const win = makeWindow();
        const opened = openBackupPage(win, "BARA");
        // Held once a file is in: a cancel then has something to keep.
        startHeldBackup(opened.page, 1);
        const bar = findChild(win, "backgroundSaveBar");
        verify(rowGone(win, opened.controller), "not on the bar while its own page is in front");
        leave(win, opened.page);
        compare(opened.controller.backingUp, true, "the backup runs on");

        const row = jobRow(win, opened.controller);
        verify(isA(row, "PassiveProgress"), "the row is the analyzer's PassiveProgress: " + String(row));
        const tracks = progressTracks(bar, []);
        verify(tracks.length > 0, "the row has its bar");
        for (const track of tracks) {
            verify(ancestorIsA(track, "PassiveProgress", bar), "no ProgressTrack of the bar's own");
        }
        tryCompare(row, "expanded", true, 5000, "it opens as a panel when it starts");
        verify(row.summary.indexOf("Backing up USB Stick BARA: ") === 0, row.summary);
        const steps = findChild(row, "passiveProgressActivity");
        verify(steps.visible, "the steps show");
        compare(JSON.stringify(row.steps.map(step => step.label)),
                JSON.stringify(["Scanning stick", "Reading stick", "Capturing database", "Writing index", "Verifying"]));
        compare(row.steps[1].state, "now", "reading now");
        compare(row.steps[0].state, "done");
        compare(row.detail, opened.controller.currentFile, "the file in hand");

        laidOut(row);
        mouseClick(findChild(row, "passiveProgressMinimise"));
        tryCompare(row, "expanded", false, 5000, "minimised to a strip");
        verify(row.visible && row.height > 0, "the strip stays");
        verify(findChild(row, "passiveProgressToggle").visible, "a running strip offers More");
        laidOut(row);
        mouseClick(findChild(row, "passiveProgressArea"), 600, 5);
        tryCompare(row, "expanded", true, 5000, "and opens again");

        const cancel = findChild(row, "passiveProgressCancel");
        verify(cancel.visible, "Cancel is on the panel");
        laidOut(row);
        mouseClick(cancel);
        tryCompare(opened.controller, "pendingCancelDecision", true, 30000, "Cancel on the bar stopped the backup");
        compare(opened.controller.busy, false);
        tryCompare(row, "summary", "The backup of USB Stick BARA stopped. Keep what was copied?", 5000);
        compare(row.expanded, true, "the question is in the open panel");
        compare(actionKeys(row), "keep,discard");
        compare(button(row, "keep").text, "Keep what was copied");
        compare(button(row, "discard").text, "Discard");
        compare(row.cancellable, false, "nothing to cancel any more");
        opened.controller.discardPartial();
        tryCompare(opened.controller, "pendingCancelDecision", false, 30000);
    }

    function test_b_keepOnTheBarKeeps() {
        const win = makeWindow();
        const opened = openBackupPage(win, "BARK");
        startHeldBackup(opened.page, 1);
        leave(win, opened.page);
        const row = jobRow(win, opened.controller);
        opened.controller.cancel();
        tryCompare(row, "deciding", true, 30000);
        mouseClick(button(row, "keep"));
        tryCompare(row, "summary", "Cancelled. What was copied is kept.", 30000);
        compare(opened.controller.statusMessage, "Kept. The next backup continues from here.", "kept, not discarded");
        compare(row.expanded, false, "one line");
        compare(actionKeys(row), "close");
        mouseClick(button(row, "close"));
        tryVerify(() => rowGone(win, opened.controller), 5000, "Close removes it");
        tryVerify(() => StickJobs.jobs.indexOf(opened.controller) < 0, 5000, "and the job is let go of");
    }

    function test_c_discardOnTheBarDiscards() {
        const win = makeWindow();
        const opened = openBackupPage(win, "BARD");
        startHeldBackup(opened.page, 1);
        leave(win, opened.page);
        const row = jobRow(win, opened.controller);
        opened.controller.cancel();
        tryCompare(row, "deciding", true, 30000);
        mouseClick(button(row, "discard"));
        tryCompare(row, "summary", "Cancelled. What was copied is discarded.", 30000);
        compare(opened.controller.pendingCancelDecision, false);
        verify(opened.controller.statusMessage !== "Kept. The next backup continues from here.", "not kept");
        compare(actionKeys(row), "close");
    }

    // The page open behind: the bar's answer closes the page's question,
    // so it is not asked twice.
    function test_c2_theBarsAnswerClosesThePagesQuestion() {
        const win = makeWindow();
        const opened = openBackupPage(win, "BARQ");
        startHeldBackup(opened.page, 1);
        opened.controller.cancel();
        const dialog = findChild(opened.page, "cancelDecisionDialog");
        tryCompare(dialog, "opened", true, 30000, "the page in front asks");
        verify(rowGone(win, opened.controller), "and the bar does not, beside it");
        opened.controller.keepPartial();
        tryCompare(dialog, "opened", false, 30000, "answered elsewhere: the page's question goes");
    }

    function test_d_doneSaysSoAndThePageDoesNotSayItAgain() {
        const win = makeWindow();
        const toast = findChild(win, "windowToast");
        const opened = openBackupPage(win, "BARE");
        startHeldBackup(opened.page);
        leave(win, opened.page);
        const row = jobRow(win, opened.controller);
        toast.text = "";
        controllerFixture.holdBackupRuns(false);
        tryCompare(row, "summary", "Backup of USB Stick BARE is done.", 30000);
        compare(row.expanded, false, "one line");
        laidOut(row);
        compare(findChild(row, "passiveProgressToggle").visible, false, "a result line offers no More");
        compare(actionKeys(row), "showInFolder,close");
        compare(button(row, "showInFolder").text, "Show in Folder");
        compare(button(row, "close").text, "Close");
        compare(toast.text, "", "no popup");

        // The title opens the page, with the same controller; what the bar
        // said is not said again there.
        const stackView = findChild(win, "stackView");
        laidOut(row);
        mouseClick(findChild(row, "passiveProgressTitleArea"), 5, 5);
        tryVerify(() => stackView.currentItem.showsStickJob === true && !stackView.busy, 5000, "the page opens");
        compare(stackView.currentItem.controller, opened.controller, "with the job's controller");
        wait(300);
        compare(toast.text, "", "the page does not say it again");
        verify(rowGone(win, opened.controller), "off the bar: the page says it inline");
        compare(stackView.currentItem.controller.statusMessage.length > 0, true, "inline, as before");
    }

    function test_e_clickingTheTitleOpensThePageWithTheLiveController() {
        const win = makeWindow();
        const opened = openBackupPage(win, "BART");
        startHeldBackup(opened.page);
        leave(win, opened.page);
        const row = jobRow(win, opened.controller);
        const stackView = findChild(win, "stackView");
        laidOut(row);
        mouseClick(findChild(row, "passiveProgressTitleArea"), 5, 5);
        tryVerify(() => stackView.currentItem.showsStickJob === true && !stackView.busy, 5000, "the page opens");
        const page = stackView.currentItem;
        compare(page.controller, opened.controller, "the live controller");
        compare(page.controller.backingUp, true, "still running");
        verify(findChild(page, "backupProgress").visible, "its progress on the page");
        tryVerify(() => rowGone(win, opened.controller), 5000, "and off the bar while the page is in front");
    }

    function test_f_failedSaysTheMessageAndOpensThePage() {
        const win = makeWindow();
        const opened = openBackupPage(win, "BARF");
        startHeldBackup(opened.page);
        leave(win, opened.page);
        const row = jobRow(win, opened.controller);
        verify(controllerFixture.finishBackupWith(opened.controller, "failed"));
        tryCompare(row, "summary", "The backup file could not be written: the disk is full.", 5000);
        compare(actionKeys(row), "open,close");
        compare(button(row, "open").text, "Open Full Stick Backup");
        const stackView = findChild(win, "stackView");
        mouseClick(button(row, "open"));
        tryVerify(() => stackView.currentItem.showsStickJob === true && !stackView.busy, 5000, "the page opens");
        compare(stackView.currentItem.controller, opened.controller);
    }

    function test_g_aStickRemovedDuringTheBackupKeepsWhatWasCopied() {
        const win = makeWindow();
        const opened = openBackupPage(win, "BARR");
        startHeldBackup(opened.page, 1);
        leave(win, opened.page);
        const row = jobRow(win, opened.controller);
        for (const path of ["/Contents/a.mp3", "/Contents", "/PIONEER/rekordbox/export.pdb", "/PIONEER/rekordbox",
                            "/PIONEER", ""]) {
            verify(stickFixture.removePath(opened.stick + path), "the stick goes: " + path);
        }
        controllerFixture.holdBackupRuns(false);
        tryCompare(row, "summary", "USB Stick BARR was removed during the backup. What was copied is kept; "
                   + "back up again when it is back.", 30000);
        compare(actionKeys(row), "close");
        compare(opened.controller.busy, false, "nothing runs again by itself");
        mouseClick(button(row, "close"));
        tryVerify(() => rowGone(win, opened.controller), 5000, "Close removes it");
    }

    // #495: the message about the pulled stick closes by itself when the
    // backup goes on again, as the other messages about a pulled stick do.
    function test_g1_theMessageAboutAPulledStickClosesWhenTheBackupGoesOn() {
        const win = makeWindow();
        const opened = openBackupPage(win, "BARG");
        verify(controllerFixture.finishBackupWith(opened.controller, "removed"));
        const popup = findChild(opened.page, "messagePopup");
        tryVerify(() => popup.opened, 5000, "the message about the pulled stick is up");
        controllerFixture.holdBackupRuns(true, 0);
        verify(controllerFixture.rerunBackup(opened.controller));
        tryVerify(() => controllerFixture.backupRunHeld(), 30000, "the backup goes on by itself");
        tryVerify(() => !popup.opened, 5000, "and the message is gone");
        controllerFixture.holdBackupRuns(false);
    }

    function test_g2_aStickRemovedDuringAnUpdateLeavesTheBackup() {
        const win = makeWindow();
        const opened = openBackupPage(win, "BARU");
        startHeldBackup(opened.page);
        leave(win, opened.page);
        const row = jobRow(win, opened.controller);
        verify(controllerFixture.finishBackupWith(opened.controller, "removedUnchanged"));
        tryCompare(row, "summary", "USB Stick BARU was removed during the backup. The backup is as it was; "
                   + "back up again when it is back.", 5000);
        compare(actionKeys(row), "close");
    }

    function test_h_aRestoresStickRemovedSaysItsOwnWordsAndOpensThePage() {
        const win = makeWindow();
        const controller = StickJobs.openRestore("");
        StickJobs.close(controller);
        verify(controllerFixture.finishRestoreWith(controller, "driveRemoved"));
        const row = jobRow(win, controller);
        compare(row.summary, "The stick was removed during the restore. Its library may be half restored. "
                + "Plug it in and restore again.");
        compare(row.expanded, false, "one line");
        compare(actionKeys(row), "open,close");
        compare(button(row, "open").text, "Open Restore a Stick Backup");
        const stackView = findChild(win, "stackView");
        mouseClick(button(row, "open"));
        tryVerify(() => stackView.currentItem.showsStickJob === true && !stackView.busy, 5000, "the restore page opens");
        compare(stackView.currentItem.controller.restoring, false, "and nothing restores by itself");
        tryVerify(() => rowGone(win, controller), 5000, "its line leaves the bar");
    }

    // Pulled before the restore wrote anything: the stick is as it was,
    // and nothing is said to be half restored.
    function test_h2_aRestoresStickRemovedBeforeWritingIsAsItWas() {
        const win = makeWindow();
        const controller = StickJobs.openRestore("");
        StickJobs.close(controller);
        verify(controllerFixture.finishRestoreWith(controller, "driveRemovedBeforeWriting"));
        const row = jobRow(win, controller);
        compare(row.summary, "The stick was removed before the restore wrote anything. The stick is as it was; "
                + "restore again when it is back.");
        compare(actionKeys(row), "close");
    }

    // Pulled while the first file was written: nothing counted as written,
    // but the stick was touched, so it may be half restored.
    function test_h3_aRestoresStickRemovedDuringTheFirstFileMayBeHalfRestored() {
        const win = makeWindow();
        const controller = StickJobs.openRestore("");
        StickJobs.close(controller);
        verify(controllerFixture.finishRestoreWith(controller, "driveRemovedDuringFirstFile"));
        const row = jobRow(win, controller);
        compare(row.summary, "The stick was removed during the restore. Its library may be half restored. Plug it "
                + "in and restore again.");
        compare(actionKeys(row), "open,close");
    }

    // A cancelled restore says the files restored are complete only when
    // its last flush came back; stopped while comparing, nothing was
    // written.
    function test_h4_aCancelledRestoreSaysOnlyWhatIsKnown_data() {
        return [
            {tag: "flushed", kind: "cancelled",
             summary: "The restore onto the stick was cancelled. The files already restored are complete; restore "
                      + "again to finish."},
            {tag: "flush failed", kind: "cancelledUnflushed",
             summary: "The restore onto the stick was cancelled. The files restored so far may not all be on the "
                      + "drive; restore again."},
            {tag: "while comparing", kind: "cancelledComparing",
             summary: "The restore onto the stick was cancelled before anything was written. The stick is as it "
                      + "was."},
        ];
    }
    function test_h4_aCancelledRestoreSaysOnlyWhatIsKnown(data) {
        const win = makeWindow();
        const controller = StickJobs.openRestore("");
        StickJobs.close(controller);
        verify(controllerFixture.finishRestoreWith(controller, data.kind));
        const row = jobRow(win, controller);
        compare(row.summary, data.summary);
    }

    // Finished, but files could not be read: not "done", the count, what
    // to do next, and the page.
    function test_f2_aBackupWithFilesUnreadSaysSo() {
        const win = makeWindow();
        const opened = openBackupPage(win, "BARN");
        startHeldBackup(opened.page);
        leave(win, opened.page);
        const row = jobRow(win, opened.controller);
        verify(controllerFixture.finishBackupWith(opened.controller, "unread"));
        tryCompare(row, "summary", "Backup of USB Stick BARN finished with 3 files unread. Open Full Stick Backup "
                   + "for details, and back up again.", 5000);
        compare(actionKeys(row), "open,close");
        compare(button(row, "open").text, "Open Full Stick Backup");
        verify(controllerFixture.finishBackupWith(opened.controller, "filesUnread"));
        tryCompare(row, "summary", "Backup of USB Stick BARN finished, but some files could not be read. "
                   + "Open Full Stick Backup for details, and back up again.", 5000);
        compare(actionKeys(row), "open,close");
        verify(controllerFixture.finishBackupWith(opened.controller, "partNotRead"));
        tryCompare(row, "summary", "Backup of USB Stick BARN finished, but part of the stick could not be read. "
                   + "Open Full Stick Backup for details, and back up again.", 5000);
        compare(actionKeys(row), "open,close");
    }

    // Keep on the bar while another Seabass window holds the stick's lock:
    // the row says why nothing happened, and Keep works once it is free.
    function test_c4_aKeepRefusedByAnotherWindowsLockIsSaid() {
        const win = makeWindow();
        const opened = openBackupPage(win, "BARL");
        startHeldBackup(opened.page, 1);
        leave(win, opened.page);
        const row = jobRow(win, opened.controller);
        opened.controller.cancel();
        tryCompare(row, "deciding", true, 30000);
        controllerFixture.holdLibraryAsAnotherInstance(EditSessionRegistry.libraryIdForPath(opened.stick));
        mouseClick(button(row, "keep"));
        tryCompare(row, "summary", "Not kept yet: another program or Seabass window holds the stick's lock. "
                   + "Close it there, then press Keep what was copied again.", 5000);
        compare(opened.controller.pendingCancelDecision, true, "still to decide");
        compare(actionKeys(row), "keep,discard");
        controllerFixture.releaseOtherInstanceHold();
        mouseClick(button(row, "keep"));
        tryCompare(row, "summary", "Cancelled. What was copied is kept.", 30000);
    }

    // The title is a link by keyboard too: a Tab stop after the strip, with
    // its focus ring, and Return opens the page with the live controller.
    function test_e2_theTitleOpensThePageByKeyboard() {
        const win = makeWindow();
        const opened = openBackupPage(win, "BARY");
        startHeldBackup(opened.page);
        leave(win, opened.page);
        const row = jobRow(win, opened.controller);
        laidOut(row);
        // The keys go to the active window: the app's, not the test's.
        win.requestActivate();
        tryCompare(win, "active", true, 5000);
        row.forceActiveFocus(Qt.TabFocusReason);
        verify(row.activeFocus, "the strip has the keyboard");
        keyClick(Qt.Key_Tab);
        const link = findChild(row, "passiveProgressTitleLink");
        tryCompare(link, "activeFocus", true, 5000, "Tab from the strip reaches the title");
        verify(findChild(row, "passiveProgressTitleFocusRing").visible, "with its focus ring");
        const stackView = findChild(win, "stackView");
        keyClick(Qt.Key_Return);
        tryVerify(() => stackView.currentItem.showsStickJob === true && !stackView.busy, 5000, "the page opens");
        compare(stackView.currentItem.controller, opened.controller, "the live controller");
    }

    function test_i_aDedupSaveAndABackupShowTogether() {
        const win = makeWindow();
        const opened = openBackupPage(win, "BARS");
        startHeldBackup(opened.page);
        leave(win, opened.page);
        const saveStick = controllerFixture.jobStick("SAVE");
        verify(stickFixture.holdBackgroundSave(saveStick), "the clean-up saves");
        const row = jobRow(win, opened.controller);
        const bar = findChild(win, "backgroundSaveBar");
        let saveRow = null;
        tryVerify(() => {
            for (const child of bar.children) {
                if (child.objectName === "backgroundSaveRow" && child.visible) {
                    saveRow = child;
                }
            }
            return saveRow !== null;
        }, 5000, "the clean-up's row");
        verify(isA(saveRow, "PassiveProgress"), "also a PassiveProgress");
        compare(saveRow.compact, true, "the clean-up's row is compact: line and bar");
        compare(button(saveRow, "cancel").text, "Cancel");
        verify(saveRow.summary.indexOf("Cleaning up duplicates on ") === 0, saveRow.summary);
        verify(row.visible && saveRow.visible, "both show");
        stickFixture.releaseAllBackgroundSaves();
    }
}
