// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// Save on quit (Main.qml's quit question): the window waits for a save
// still owed, and for a write already running on another stick.
QuitTestCase {
    id: testCase
    name: "QuitWaitsForSaves"

    // An import copying ahead takes the Save and runs it later: the
    // window waits for that save's end, whichever it is.
    function test_aSaveAnImportStillOwes_data() {
        return [{tag: "it saves", end: "save", mode: "ok"},
                {tag: "it fails", end: "save", mode: "fail"},
                {tag: "it is refused", end: "refused", mode: "ok"},
                {tag: "the copy is dropped without a save", end: "drop", mode: "ok"}];
    }
    function test_aSaveAnImportStillOwes(data) {
        const a = stick("STICKA", data.mode);
        verify(stickFixture.holdSavesForQuit(a));
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        wait(200);
        verify(EditSessionRegistry.anySaveOwed, "the Save is owed");
        verify(!findChild(w, "quitNotSavedDialog").opened && !w.quitting, "nothing decided while it is owed");
        compare(EditSessionRegistry.quitAfterSave, true, "Save on quit still waits");
        if (data.end === "drop") {
            stickFixture.dropHeldSave(a, "the copy ahead was cancelled");
        } else {
            if (data.end === "refused") {
                verify(controllerFixture.holdStickJob(a, "backup"), "a backup holds the stick");
            }
            stickFixture.runHeldSave(a);
        }
        tryVerify(() => !EditSessionRegistry.anyWriting && !EditSessionRegistry.anySaveOwed, 30000, "the save ends");
        if (data.end === "save" && data.mode === "ok") {
            tryVerify(() => w.quitting, 5000, "saved: Seabass closes by itself");
            return;
        }
        verify(sessionOf(a).dirty, "still staged");
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000, "the window says it");
        if (data.end === "drop") {
            verify(dialog.detailText.indexOf("USB Stick STICKA: it was not saved: the copy ahead was cancelled.") >= 0,
                   dialog.detailText);
        } else if (data.mode === "fail") {
            verify(dialog.detailText.indexOf("could not write the test change") >= 0, dialog.detailText);
        }
        staysOpen(w, ["STICKA"], []);
    }

    // A write that is no session's save still runs when the last save
    // ends: decided once it is over, not never.
    function test_anotherWriteStillRunning() {
        const a = stick("STICKA", "held");
        const b = stickFixture.stickCopy(testCase.fixtureRoot);
        testCase.sticks.push(b);
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        verify(sessionOf(a).writing, "A saves");
        verify(controllerFixture.holdStickJob(b, "restore"), "a restore writes another stick");
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !sessionOf(a).writing, 30000, "A's save ends");
        wait(200);
        verify(EditSessionRegistry.anyWriting, "the restore still counts as a write");
        verify(!w.quitting, "not while the other write runs");
        controllerFixture.releaseStickJob(b);
        tryVerify(() => w.quitting, 5000, "once it is over, Seabass closes");
    }

    // Close pressed again while an import still owes its Save: once that
    // save starts writing, the quit question goes, since Discard Changes
    // could not take it back.
    function test_closeAgainWhileASaveIsOwed() {
        const a = stick("STICKA", "ok");
        verify(stickFixture.holdSavesForQuit(a));
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        wait(100);
        verify(EditSessionRegistry.anySaveOwed, "owed");
        w.close();
        const question = findChild(w, "quitDialog");
        tryVerify(() => question.opened, 5000, "the window asks again");
        stickFixture.letQuitChangesGo(false);
        verify(stickFixture.stageForQuit(a, "STICKA", "held"), "a change that keeps the save writing");
        stickFixture.runHeldSave(a);
        tryVerify(() => sessionOf(a).writing, 5000, "the owed save writes");
        tryVerify(() => !question.opened, 5000, "the question goes");
        compare(findChild(w, "toastHost").text, "A save has started. Seabass closes once it is done.",
                "and the window says what happens");
        compare(findChild(w, "toastHost").kind, "info", "a notice (#546)");
        compare(findChild(w, "toastHost").showing, true, "up");
        tryCompare(findChild(w, "toastHost").cardItem, "opacity", 1, 3000, "and seen");
        verify(!w.quitting, "not while it writes");
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !sessionOf(a).writing, 30000, "the save ends");
        tryVerify(() => w.quitting, 5000, "then Seabass closes, as the toast said");
    }

    // The second question's answer replaces the first. Stay: Save on quit
    // is over, and the owed save, when it runs, does not close Seabass.
    function test_stayWhileASaveIsOwed() {
        const a = stick("STICKA", "ok");
        verify(stickFixture.holdSavesForQuit(a));
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        wait(100);
        w.show();
        w.close();
        const question = findChild(w, "quitDialog");
        tryVerify(() => question.opened, 5000, "the window asks again");
        question.reject();
        compare(EditSessionRegistry.quitAfterSave, false, "Stay ends Save on quit");
        stickFixture.runHeldSave(a);
        tryVerify(() => !EditSessionRegistry.anyWriting && !EditSessionRegistry.anySaveOwed, 30000, "the owed save runs");
        wait(200);
        verify(!sessionOf(a).dirty, "it saved, as an ordinary save");
        verify(!w.quitting && w.visible, "and Seabass stays open, as answered");
    }

    // Save in the second question: it waits on for the owed save, keeps
    // the result already in, and runs the owed save once.
    function test_saveAgainWhileASaveIsOwed() {
        stick("STICKA", "skip");
        const b = stick("STICKB", "ok");
        verify(stickFixture.holdSavesForQuit(b));
        const w = openWindow();
        const ends = createTemporaryObject(signalSpyComponent, testCase, {target: sessionOf(b), signalName: "saveFinished"});
        findChild(w, "quitDialog").saveRequested();
        tryVerify(() => !EditSessionRegistry.anyWriting, 30000, "A's save ends");
        verify(EditSessionRegistry.anySaveOwed, "B's is owed");
        w.show();
        w.close();
        const question = findChild(w, "quitDialog");
        tryVerify(() => question.opened, 5000, "the window asks again");
        question.accept();
        wait(100);
        stickFixture.runHeldSave(b);
        tryVerify(() => !EditSessionRegistry.anyWriting && !EditSessionRegistry.anySaveOwed, 30000, "B's save runs");
        compare(ends.count, 1, "once");
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "A's result, already in before, is shown");
        verify(summary.headline.indexOf("USB Stick STICKA: ") === 0, summary.headline);
        summary.accept();
        tryVerify(() => w.quitting, 5000, "then Seabass closes");
    }

    // Save on quit while a long save already runs in the background on
    // another stick: Seabass waits for both, in either order. Both saved:
    // it closes. The background save failing: it stays open and says so
    // once, in its message, not also on the bar behind it.
    function test_aBackgroundSaveOnAnotherStick_data() {
        return [
            {tag: "background ends first, saved", backgroundFirst: true, fails: false},
            {tag: "background ends last, saved", backgroundFirst: false, fails: false},
            {tag: "background ends first, fails", backgroundFirst: true, fails: true},
            {tag: "background ends last, fails", backgroundFirst: false, fails: true},
        ];
    }
    function test_aBackgroundSaveOnAnotherStick(data) {
        const a = stick("STICKA", "held");
        const b = stickFixture.stickCopy(testCase.fixtureRoot);
        testCase.heldSticks.push(b);
        verify(stickFixture.holdBackgroundSave(b, "sync", "STICKB"), "a sync saves STICKB in the background");
        const idB = EditSessionRegistry.libraryIdForPath(b + "/PIONEER");
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        verify(sessionOf(a).writing && sessionOf(b).writing, "both save");
        const ends = [() => stickFixture.endBackgroundSave(b, data.fails), () => stickFixture.letQuitChangesGo(true)];
        if (!data.backgroundFirst) {
            ends.reverse();
        }
        ends[0]();
        tryVerify(() => !(data.backgroundFirst ? sessionOf(b) : sessionOf(a)).writing, 30000, "the first ends");
        wait(200);
        verify(!w.quitting && !findChild(w, "quitNotSavedDialog").opened && !findChild(w, "quitSummaryDialog").opened,
               "nothing decided while the other still saves");
        ends[1]();
        tryVerify(() => !EditSessionRegistry.anyWriting, 30000, "both ended");
        verify(!sessionOf(a).dirty, "STICKA saved");
        if (!data.fails) {
            tryVerify(() => w.quitting, 5000, "both saved: Seabass closes by itself");
            return;
        }
        verify(sessionOf(b).dirty, "STICKB's changes went back whole, still staged");
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000, "the window says so");
        verify(dialog.detailText.indexOf("The test stick stopped answering.") >= 0, "its reason: " + dialog.detailText);
        verify(!EditSessionRegistry.backgroundResults.some(r => r.libraryId === idB),
               "said once: not also on the bar behind the message");
        staysOpen(w, ["STICKB"], ["STICKA"]);
        wait(200);
        verify(!w.quitting && !findChild(w, "quitSummaryDialog").opened, "nothing said twice, Seabass stays open");
    }

    // A long save already runs in the background on STICKB, and STICKA's
    // changes copy from STICKB: Save on quit waits for STICKB's save, then
    // saves STICKA, and closes. STICKA is neither refused nor started
    // while STICKB is written. Also when STICKB's save fails (its changes
    // go back whole, so STICKB is as it was): STICKA is saved then too.
    function test_aCopyFromAStickWithABackgroundSaveWaitsForIt_data() {
        return [{tag: "background saved", fails: false}, {tag: "background fails", fails: true}];
    }
    function test_aCopyFromAStickWithABackgroundSaveWaitsForIt(data) {
        const b = stickFixture.stickCopy(testCase.fixtureRoot);
        testCase.heldSticks.push(b);
        verify(stickFixture.holdBackgroundSave(b, "sync", "STICKB"), "a sync saves STICKB in the background");
        const a = stickFixture.stickCopy(testCase.fixtureRoot);
        testCase.sticks.push(a);
        verify(stickFixture.stageForQuitReading(a, "STICKA", "ok", b), "STICKA copies from STICKB");
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        wait(300);
        verify(!sessionOf(a).writing && sessionOf(a).dirty, "STICKA waits for STICKB's save");
        verify(EditSessionRegistry.savingAll, "Save All is still going");
        verify(!findChild(w, "quitNotSavedDialog").opened && !w.quitting, "nothing refused, nothing decided");
        stickFixture.endBackgroundSave(b, data.fails);
        tryVerify(() => !EditSessionRegistry.anyWriting && !EditSessionRegistry.savingAll, 30000, "both saves ended");
        verify(!sessionOf(a).dirty, "then STICKA is saved");
        if (!data.fails) {
            tryVerify(() => w.quitting, 5000, "and Seabass closes");
            return;
        }
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000, "STICKB's failure is said");
        staysOpen(w, ["STICKB"], ["STICKA"]);
    }

    // STICKA's save was cut off by a pull and its changes are still staged
    // (#371 review): STICKB's, which copy from it, are refused until Carry
    // On has put STICKA back and saved them.
    function test_aCopyFromAStickWithACutOffSave() {
        const a = stickFixture.stickCopy(testCase.fixtureRoot);
        const b = stickFixture.stickCopy(testCase.fixtureRoot);
        testCase.sticks.push(a, b);
        controllerFixture.setStickStrongIdAt(a, "uuid-cut");
        verify(stickFixture.cutOffSave(a), "a save of stick A is cut off");
        verify(stickFixture.stageForQuitReading(b, "STICKB", "ok", a), "STICKB copies from it");
        const ends = createTemporaryObject(signalSpyComponent, testCase, {target: sessionOf(b), signalName: "saveFinished"});
        sessionOf(b).save();
        tryCompare(ends, "count", 1, 30000);
        compare(ends.signalArguments[0][0].error,
                "Not saved: these changes copy tracks with their cue points and analysis from TESTSTICK, and the last save "
                + "to TESTSTICK did not finish, so its library may be half written. Nothing was written: open TESTSTICK, "
                + "press Carry On or Undo Last Save there, then save again.");
        verify(sessionOf(b).dirty, "still staged");
        sessionOf(a).confirmCarryOn();
        sessionOf(a).save();
        tryVerify(() => !sessionOf(a).writing && !sessionOf(a).dirty, 30000, "Carry On saves STICKA");
        sessionOf(b).save();
        tryCompare(ends, "count", 2, 30000);
        verify(!sessionOf(b).dirty, "then STICKB is saved: " + ends.signalArguments[1][0].error);
        controllerFixture.restoreStickIdentityProbe();
    }

    // Save on quit that waits for a background save, reached as a person
    // would: STICKC's save, first in line, is still owed by an import, and
    // meanwhile a sync of STICKA starts. STICKB copies from both.
    function windowWaitingForA() {
        const a = stickFixture.stickCopy(testCase.fixtureRoot);
        const b = stickFixture.stickCopy(testCase.fixtureRoot);
        testCase.heldSticks.push(a);
        testCase.sticks.push(b);
        const c = stick("STICKC", "ok");
        verify(stickFixture.holdSavesForQuit(c), "an import copies ahead on STICKC");
        verify(stickFixture.stageForQuitReading(b, "STICKB", "ok", a), "STICKB copies from STICKA");
        verify(stickFixture.stageForQuitReading(b, "STICKB", "ok too", c), "and from STICKC");
        const w = openWindow();
        w.show();
        w.close();
        const question = findChild(w, "quitDialog");
        tryVerify(() => question.opened, 5000, "the window asks");
        question.accept();
        tryVerify(() => !question.opened && EditSessionRegistry.anySaveOwed, 5000, "Save: STICKC's is owed");
        verify(stickFixture.holdBackgroundSave(a, "sync", "STICKA"), "a sync of STICKA starts");
        stickFixture.runHeldSave(c);
        tryVerify(() => !sessionOf(c).dirty && !sessionOf(c).writing, 30000, "STICKC is saved");
        wait(200);
        verify(EditSessionRegistry.savingAll && !sessionOf(b).writing && sessionOf(b).dirty, "STICKB waits for STICKA");
        return {w: w, a: a, b: b, question: question};
    }

    // The window closed again meanwhile: it says what it waits for, and
    // each answer does what it says.
    function test_closeAgainWhileItWaits_data() {
        return [{tag: "keep working", button: "keepWorkingButton"},
                {tag: "close when done", button: "closeWhenDoneButton"},
                {tag: "stop and close", button: "stopAndCloseButton"}];
    }
    function test_closeAgainWhileItWaits(data) {
        const s = windowWaitingForA();
        s.w.close();
        const dialog = findChild(s.w, "stickJobCloseDialog");
        tryVerify(() => dialog.opened, 5000, "the window asks about the sync");
        compare(dialog.headline, "Seabass is syncing cue points on USB Stick STICKA. Close the window when the sync is "
                + "done, or stop it now?");
        compare(dialog.detailText, "Waiting for USB Stick STICKA to finish saving. Then USB Stick STICKB is saved and "
                + "Seabass closes. Stop and close stops after the item in hand. What was saved is kept; the changes not "
                + "written yet are dropped. Keep working leaves what is not saved yet staged, and Seabass stays open.");
        const asked = createTemporaryObject(signalSpyComponent, testCase, {target: s.question, signalName: "opened"});
        findChild(dialog, data.button).clicked();
        const keeps = data.button === "keepWorkingButton";
        compare(EditSessionRegistry.quitAfterSave, !keeps, "Save on quit goes on unless the person keeps working");
        compare(EditSessionRegistry.savingAll, !keeps);
        stickFixture.endBackgroundSave(s.a, false);
        tryVerify(() => !EditSessionRegistry.anyWriting && !EditSessionRegistry.savingAll, 30000, "the saves end");
        if (keeps) {
            wait(300);
            verify(!s.w.quitting && s.w.visible, "Seabass stays open");
            verify(!sessionOf(s.a).dirty, "STICKA's sync went on");
            verify(sessionOf(s.b).dirty, "STICKB is still staged");
            verify(!findChild(s.w, "quitNotSavedDialog").opened && !findChild(s.w, "quitSummaryDialog").opened,
                   "and nothing more is said of the quit");
            compare(EditSessionRegistry.saveAllWaitText, "");
        } else {
            tryVerify(() => { pressOk(s.w); return s.w.quitting; }, 10000, "then Seabass closes");
            verify(!sessionOf(s.b).dirty, "with STICKB saved");
        }
        compare(asked.count, 0, "the quit question is not asked again");
    }

    // Nobody closes the window again: it closes by itself once STICKA's
    // save, and then STICKB's, are in; with STICKB still saved when
    // STICKA's failed.
    function test_itWaitsAndClosesByItself_data() {
        return [{tag: "STICKA saved", fails: false}, {tag: "STICKA fails", fails: true}];
    }
    function test_itWaitsAndClosesByItself(data) {
        const s = windowWaitingForA();
        verify(!s.w.quitting && !findChild(s.w, "quitNotSavedDialog").opened, "nothing decided while it waits");
        stickFixture.endBackgroundSave(s.a, data.fails);
        tryVerify(() => !EditSessionRegistry.anyWriting && !EditSessionRegistry.savingAll, 30000, "the saves end");
        verify(!sessionOf(s.b).dirty, "STICKB is saved");
        if (data.fails) {
            tryVerify(() => findChild(s.w, "quitNotSavedDialog").opened, 5000, "STICKA's failure is said");
            staysOpen(s.w, ["STICKA"], ["STICKB"]);
        } else {
            tryVerify(() => s.w.quitting, 5000, "Seabass closes by itself");
        }
    }
}
