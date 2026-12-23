// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// Save on quit (Main.qml's quit question): a stick another stick's changes
// copy from is saved before it, one save at a time (#371).
QuitTestCase {
    id: testCase
    name: "QuitSavesInOrder"

    // Saves that depend on each other (#371): a stick whose library
    // another session's changes copy from is saved first, the other
    // after it, and Seabass closes only once both saved.
    function test_dependentSavesOneAfterTheOther_data() {
        return [{tag: "copied stick staged first", readerFirst: false}, {tag: "copying stick staged first", readerFirst: true}];
    }
    function test_dependentSavesOneAfterTheOther(data) {
        const a = stickFixture.stickCopy(testCase.fixtureRoot);
        const b = stickFixture.stickCopy(testCase.fixtureRoot);
        testCase.sticks.push(a, b);
        if (data.readerFirst) {
            verify(stickFixture.stageForQuitReading(b, "STICKB", "ok", a));
            verify(stickFixture.stageForQuit(a, "STICKA", "held"));
        } else {
            verify(stickFixture.stageForQuit(a, "STICKA", "held"));
            verify(stickFixture.stageForQuitReading(b, "STICKB", "ok", a));
        }
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        verify(sessionOf(a).writing && !sessionOf(b).writing, "A first, B waits for it");
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => w.quitting, 30000, "both saved: Seabass closes by itself");
        verify(!sessionOf(a).dirty && !sessionOf(b).dirty, "both saved");
    }

    function test_twoCopyingFromEachOther() {
        const a = stickFixture.stickCopy(testCase.fixtureRoot);
        const b = stickFixture.stickCopy(testCase.fixtureRoot);
        testCase.sticks.push(a, b);
        verify(stickFixture.stageForQuitReading(a, "STICKA", "ok", b));
        verify(stickFixture.stageForQuitReading(b, "STICKB", "ok", a));
        const w = openWindow();
        saveOnQuit(w);
        verify(sessionOf(a).dirty !== sessionOf(b).dirty, "one saved, the other still staged");
        const notSaved = sessionOf(a).dirty ? "STICKA" : "STICKB";
        staysOpen(w, [notSaved], []);
        verify(findChild(w, "quitNotSavedDialog").detailText.indexOf("so the two cannot be saved in one go") >= 0,
               findChild(w, "quitNotSavedDialog").detailText);
    }

    function test_theFirstDoesNotFinishTheSecondIsNotStarted_data() {
        return [{tag: "fails", refused: false}, {tag: "refused, a backup holds it", refused: true}];
    }
    function test_theFirstDoesNotFinishTheSecondIsNotStarted(data) {
        const a = stickFixture.stickCopy(testCase.fixtureRoot);
        const b = stickFixture.stickCopy(testCase.fixtureRoot);
        testCase.sticks.push(a, b);
        verify(stickFixture.stageForQuit(a, "STICKA", data.refused ? "ok" : "fail"));
        verify(stickFixture.stageForQuitReading(b, "STICKB", "ok", a));
        if (data.refused) {
            verify(controllerFixture.holdStickJob(a, "backup"), "a backup holds stick A");
        }
        const w = openWindow();
        saveOnQuit(w);
        verify(sessionOf(a).dirty && sessionOf(b).dirty, "both still staged");
        verify(findChild(w, "quitNotSavedDialog").detailText.indexOf("USB Stick STICKB: Not saved: the save of ") >= 0,
               findChild(w, "quitNotSavedDialog").detailText);
        staysOpen(w, ["STICKA", "STICKB"], []);
    }

    // A save owed (an import copying ahead takes it) on a stick another
    // stick's changes copy from: Save on quit waits for it before it
    // starts the other, neither calls it refused. Run: both save and
    // Seabass closes. Dropped: the other is not started and says why.
    function test_anOwedSaveBeforeOneCopyingFromIt_data() {
        return [{tag: "runs", drop: false}, {tag: "dropped", drop: true}];
    }
    function test_anOwedSaveBeforeOneCopyingFromIt(data) {
        const a = stick("STICKA", "ok");
        const b = stickFixture.stickCopy(testCase.fixtureRoot);
        testCase.sticks.push(b);
        verify(stickFixture.stageForQuitReading(b, "STICKB", "ok", a), "STICKB copies from STICKA");
        verify(stickFixture.holdSavesForQuit(a));
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        wait(200);
        verify(EditSessionRegistry.anySaveOwed && !sessionOf(b).writing, "A's Save is owed, B waits for it");
        verify(sessionOf(b).dirty && EditSessionRegistry.savingAll, "B neither saved nor given up");
        verify(!findChild(w, "quitNotSavedDialog").opened && !w.quitting, "nothing decided yet");
        if (data.drop) {
            stickFixture.dropHeldSave(a, "the copy ahead was cancelled");
        } else {
            stickFixture.runHeldSave(a);
        }
        tryVerify(() => !EditSessionRegistry.anyWriting && !EditSessionRegistry.anySaveOwed
                  && !EditSessionRegistry.savingAll, 30000, "Save All ends");
        if (!data.drop) {
            verify(!sessionOf(a).dirty && !sessionOf(b).dirty, "both saved");
            tryVerify(() => w.quitting, 5000, "then Seabass closes");
            return;
        }
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000, "the window says it");
        verify(dialog.detailText.indexOf("USB Stick STICKB: Not saved: the save of USB Stick STICKA before it did not finish") >= 0,
               dialog.detailText);
        staysOpen(w, ["STICKA", "STICKB"], []);
    }
}
