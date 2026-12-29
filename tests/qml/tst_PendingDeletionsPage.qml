// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "TabWalk.js" as TabWalk
import "NarrowWindow.js" as NarrowWindow

// Free Up Space, on a real stick copy with real records and orphaned
// files: the page lists the automatic backups nothing in Seabass can
// restore from, never one Undo still needs or one the user made, and the
// files earlier cleanups left. It saves as the other saving pages do
// (#388): a tick stages, untick unstages, Select All and Select None tick
// or untick everything, and Save writes what is ticked, after a question
// naming what cannot be undone. Leaving with something staged asks; a
// stick swapped before Save has nothing written to it (#383).
TestCase {
    id: testCase
    name: "PendingDeletionsPage"
    width: 1000
    height: 800
    visible: true
    when: windowShown

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: signalSpyComponent
        SignalSpy {}
    }

    Component {
        id: pageComponent
        PendingDeletionsPage {
            width: 980
            height: 760
            stickLabel: "TESTSTICK"
        }
    }

    // Three automatic records and one of the user's, with an interrupted
    // save's note naming the newest automatic one: two are stale.
    function plantedStick() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const planted = backupFixture.plantRecords(stick, 3, 1);
        compare(planted.automatic.length, 3);
        compare(planted.user.length, 1);
        verify(backupFixture.noteInProgress(stick, [planted.automatic[0]]), "the note is written");
        return {stick: stick, planted: planted};
    }

    function makePage(stick) {
        const page = createTemporaryObject(pageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null, "the page must instantiate");
        return page;
    }

    // A save on a nearly full disk releases automatic backups, which these
    // tests count: every save finds the stick roomy.
    function init() {
        stickFixture.setSavesFindTheStickRoomy();
    }
    function cleanup() {
        SystemFontMetrics.generalPointSizeOverride = 0;
        stickFixture.setSavesFindTheStickTight(false);
        stickFixture.measureBytesFreeAgain();
        controllerFixture.restoreStickIdentityProbe();
    }

    function sessionOf(page) {
        const host = findChild(page, "editHost");
        verify(host !== null && host.libraryId.length > 0, "the page knows its library");
        const session = EditSessionRegistry.sessionFor(host.libraryId);
        verify(session !== null, "the stick has an edit session");
        return session;
    }

    // Presses the floating Save, answers the question with Remove, and
    // waits for the save. Returns {question, summary}.
    function saveFromThePage(page) {
        const session = sessionOf(page);
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        const button = findChild(page, "saveButton");
        tryVerify(() => button.visible && button.enabled, 5000, "Save is offered");
        mouseClick(button);
        const confirm = findChild(page, "saveConfirmDialog");
        tryVerify(() => confirm.opened, 5000, "Save asks first");
        compare(summary, null, "nothing is written before the answer");
        const question = confirm.headline;
        mouseClick(findChild(confirm, "confirmSaveButton"));
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        return {question: question, summary: summary};
    }

    function listedIds(list) {
        const ids = [];
        for (const entry of list.model) {
            ids.push(entry.id);
        }
        return ids;
    }

    function test_a_listsOnlyWhatUndoCannotUse() {
        const s = plantedStick();
        const page = makePage(s.stick);
        const list = findChild(page, "staleBackupsList");
        tryCompare(list, "count", 2, 10000);
        compare(findChild(page, "staleBackupCountLabel").text,
                "2 backups from earlier saves are no longer needed");
        const ids = listedIds(list);
        verify(ids.indexOf(s.planted.automatic[1]) >= 0, "the middle automatic one is listed");
        verify(ids.indexOf(s.planted.automatic[2]) >= 0, "the oldest automatic one is listed");
        verify(ids.indexOf(s.planted.automatic[0]) < 0, "the one the interrupted save names is not");
        verify(ids.indexOf(s.planted.user[0]) < 0, "the user's own backup is not");
        verify(!findChild(page, "staleBackupsEmptyState").visible);
        // Nothing ticked: nothing staged, Select All offered.
        for (let r = 0; r < list.count; ++r) {
            compare(findChild(list.itemAtIndex(r), "backupTick").checked, false, "row " + r + " starts unticked");
        }
        tryVerify(() => findChild(page, "selectAllButton").enabled, 10000);
        verify(!findChild(page, "selectNoneButton").enabled, "nothing to untick");
        verify(!findChild(page, "saveButton").visible, "nothing to save");
    }

    // Ticking stages, Save asks, naming what goes for good, and writes:
    // exactly the stale ones are deleted.
    function test_b_tickedBackupsGoAtSave() {
        const s = plantedStick();
        const page = makePage(s.stick);
        const list = findChild(page, "staleBackupsList");
        tryCompare(list, "count", 2, 10000);
        // The list is made again on every tick: each row looked up afresh.
        const tickOf = (r) => findChild(list.itemAtIndex(r), "backupTick");
        for (let r = 0; r < 2; ++r) {
            tryVerify(() => tickOf(r) !== null && tickOf(r).enabled, 5000);
            mouseClick(tickOf(r));
            tryVerify(() => tickOf(r) !== null && tickOf(r).checked, 2000,
                      "row " + r + " ticked: " + page.cleanupController.errorMessage);
        }
        compare(page.cleanupController.staleBackupsIncludedCount, 2);
        compare(sessionOf(page).pendingCount, 1, "the ticks are staged, as one change");
        compare(sessionOf(page).editorOwner, "free-up-space");
        verify(backupFixture.recordExists(s.stick, s.planted.automatic[1]), "nothing deleted by a tick");

        const result = saveFromThePage(page);
        verify(/^2 backups from earlier saves, .+, removed for good\.$/.test(result.question), result.question);
        compare(result.summary.error, "", JSON.stringify(result.summary));
        compare(result.summary.written, 2);
        verify(result.summary.notes.indexOf("2 backups from earlier saves, ") >= 0
               && result.summary.notes.indexOf("removed for good.") >= 0,
               "the summary says the same: " + result.summary.notes);

        verify(!backupFixture.recordExists(s.stick, s.planted.automatic[1]), "the middle one is gone");
        verify(!backupFixture.recordExists(s.stick, s.planted.automatic[2]), "the oldest one is gone");
        verify(backupFixture.recordExists(s.stick, s.planted.automatic[0]), "the noted one is still there");
        verify(backupFixture.recordExists(s.stick, s.planted.user[0]), "the user's is still there");
        tryVerify(() => listedIds(list).indexOf(s.planted.automatic[1]) < 0
                  && listedIds(list).indexOf(s.planted.automatic[2]) < 0, 10000, "and no longer listed");
    }

    // Untick unstages; Select All and Select None are alike and tick or
    // untick everything on the page.
    function test_e_selectAllAndNone() {
        const s = plantedStick();
        verify(backupFixture.orphanFile(s.stick, "rekordbox", "Contents/orphan-rb.mp3", "Left Behind", "RB"));
        const page = makePage(s.stick);
        const files = findChild(page, "pendingListView");
        const backups = findChild(page, "staleBackupsList");
        tryCompare(files, "count", 1, 10000);
        tryCompare(backups, "count", 2, 10000);
        const all = findChild(page, "selectAllButton");
        const none = findChild(page, "selectNoneButton");
        compare(all.flat, none.flat, "the two buttons look alike");
        compare(all.highlighted, none.highlighted, "the two buttons look alike");
        compare(all.implicitHeight, none.implicitHeight);
        tryVerify(() => all.enabled, 5000);
        mouseClick(all);
        tryCompare(page, "stagedCount", 3, 5000, "every file and backup ticked");
        verify(findChild(files.itemAtIndex(0), "includeTick").checked);
        compare(sessionOf(page).pendingCount, 2, "the files' change and the backups' change");
        verify(!all.enabled, "nothing left to tick");
        const tick = findChild(files.itemAtIndex(0), "includeTick");
        mouseClick(tick);
        tryCompare(page, "stagedCount", 2, 5000, "untick unstages");
        compare(sessionOf(page).pendingCount, 1, "the file's change is gone");
        mouseClick(none);
        tryCompare(page, "stagedCount", 0, 5000);
        compare(sessionOf(page).pendingCount, 0, "nothing staged");
        verify(stickFixture.fileExists(s.stick + "/Contents/orphan-rb.mp3"), "nothing deleted");
    }

    // #616: in a narrow window the rows above the two lists wrap or stack,
    // and nothing in them runs past the page's edge. One page and one stick
    // for all the widths: each copy costs seconds.
    function test_e_controlsFitANarrowWindow() {
        const s = plantedStick();
        verify(backupFixture.orphanFile(s.stick, "rekordbox", "Contents/orphan-rb.mp3", "Left Behind", "RB"));
        const page = makePage(s.stick);
        tryCompare(findChild(page, "pendingListView"), "count", 1, 10000);
        tryCompare(findChild(page, "staleBackupsList"), "count", 2, 10000);
        tryVerify(() => findChild(page, "selectAllButton").enabled, 5000);
        mouseClick(findChild(page, "selectAllButton"));
        tryCompare(page, "stagedCount", 3, 5000);
        const names = ["freeUpSpaceIntro", "selectAllButton", "selectNoneButton", "pendingCountLabel", "pendingTotalLabel",
                       "pendingSelectedLabel", "staleBackupCountLabel", "staleBackupTotalLabel"];
        for (const data of NarrowWindow.windows()) {
            NarrowWindow.show(testCase, page, SystemFontMetrics, data);
            compare(NarrowWindow.settledProblems(testCase, page, names, Theme.pageMargin), "", data.tag);
            for (const name of ["freeUpSpaceIntro", "pendingCountLabel", "staleBackupCountLabel"]) {
                compare(findChild(page, name).mapToItem(page, 0, 0).x, Theme.pageMargin, data.tag + ": " + name + " is on the left line");
            }
            if (data.width === 340) {
                compare(findChild(page, "pendingRow").fits, false, data.tag);
                compare(findChild(page, "introRow").fits, false, data.tag);
                compare(findChild(page, "selectAllButton").mapToItem(page, 0, 0).x, Theme.pageMargin, data.tag + ": and the buttons");
                compare(findChild(page, "pendingTotalLabel").mapToItem(page, 0, 0).x, Theme.pageMargin, data.tag + ": and the total");
            }
            if (data.width < 620 && typeof screenshotDir !== "undefined" && screenshotDir && screenshotDir.length > 0) {
                grabImage(page).save(screenshotDir + "/PendingDeletionsPage-narrow-" + data.width + (data.points > 0 ? "-large" : "") + ".png");
            }
        }
    }

    // A ticked file goes at Save; the question names how many files and
    // how much, removed for good, before anything is written.
    function test_f_tickedFilesGoAtSave() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(backupFixture.orphanFile(stick, "rekordbox", "Contents/orphan-a.mp3", "Left Behind", "RB"));
        verify(backupFixture.orphanFile(stick, "engine", "Music/orphan-b.mp3", "Left Behind Too", "EN"));
        const page = makePage(stick);
        const list = findChild(page, "pendingListView");
        tryCompare(list, "count", 2, 10000);
        mouseClick(findChild(page, "selectAllButton"));
        tryCompare(page.cleanupController, "pendingDeletionsIncludedCount", 2, 5000);

        // The question's detail: what Undo cannot do, and nothing it can.
        const detail = findChild(page, "editHost").saveConfirmDetail;
        verify(detail.startsWith("Undo Last Save cannot bring these back.\n\n"), detail);
        verify(detail.indexOf("save made before it") < 0, "no word of the save before: " + detail);

        // Declined: nothing written, still staged.
        const button = findChild(page, "saveButton");
        tryVerify(() => button.visible && button.enabled, 5000);
        mouseClick(button);
        const confirm = findChild(page, "saveConfirmDialog");
        tryVerify(() => confirm.opened, 5000);
        mouseClick(findChild(confirm, "keepEditingBeforeSaveButton"));
        tryVerify(() => !confirm.visible, 5000, "the question is gone, its closing too");
        verify(stickFixture.fileExists(stick + "/Contents/orphan-a.mp3"), "declined: nothing deleted");
        compare(sessionOf(page).pendingCount, 1, "declined: still staged");

        const result = saveFromThePage(page);
        verify(/^2 files, .+, removed for good\.$/.test(result.question), result.question);
        compare(result.summary.error, "", JSON.stringify(result.summary));
        compare(result.summary.written, 2);
        verify(result.summary.notes.indexOf("2 files, ") >= 0 && result.summary.notes.indexOf("removed for good.") >= 0,
               result.summary.notes);
        verify(!stickFixture.fileExists(stick + "/Contents/orphan-a.mp3"), "the first file is deleted");
        verify(!stickFixture.fileExists(stick + "/Music/orphan-b.mp3"), "the second file is deleted");
        tryCompare(list, "count", 0, 10000, "and no longer listed");
        // Undo Last Save puts the list back without the files already
        // removed, and says so.
        const session = sessionOf(page);
        verify(session.canUndo, "Undo Last Save is offered");
        {
            let undone = null;
            const done = (result) => { undone = result; };
            session.saveFinished.connect(done);
            session.undoLastSave();
            tryVerify(() => undone !== null, 120000, "the undo finishes");
            session.saveFinished.disconnect(done);
            compare(undone.error, "", JSON.stringify(undone));
            verify(undone.notes.indexOf("2 entries for files already removed were left out.") >= 0, undone.notes);
            page.cleanupController.refreshPendingDeletions();
        }
        tryCompare(list, "count", 0, 10000, "after Undo too, no deleted file is listed again");
    }

    // Confirmed while an import copies its tracks to the stick, Free Up
    // Space waits for that (#650): nothing can be ticked meanwhile, and the
    // page says what it waits for. Changed all the same, the Save is taken
    // back and has to be asked again.
    function test_f_ticksStayWhileAnImportOwesTheSave() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(backupFixture.orphanFile(stick, "rekordbox", "Contents/orphan-a.mp3", "Left Behind", "RB"));
        verify(backupFixture.orphanFile(stick, "rekordbox", "Contents/orphan-b.mp3", "Left Behind Too", "RB"));
        const page = makePage(stick);
        const list = findChild(page, "pendingListView");
        tryCompare(list, "count", 2, 10000);
        verify(page.cleanupController.setPendingDeletionIncluded(0, true), "one file is ticked");
        const intro = findChild(page, "freeUpSpaceIntro");
        const session = sessionOf(page);
        verify(stickFixture.holdSavesForQuit(stick), "an import holds the stick");

        const button = findChild(page, "saveButton");
        tryVerify(() => button.visible && button.enabled, 5000);
        mouseClick(button);
        const confirm = findChild(page, "saveConfirmDialog");
        tryVerify(() => confirm.opened, 5000);
        mouseClick(findChild(confirm, "confirmSaveButton"));
        tryVerify(() => session.saveOwed === true, 5000, "the Save is owed");
        verify(intro.text.indexOf("Waits until the import has copied its tracks.") === 0, intro.text);
        const otherBox = findChild(list.itemAtIndex(1), "includeTick");
        compare(otherBox.enabled, false, "no other file can be ticked");
        compare(findChild(page, "selectAllButton").enabled, false, "nor all");
        compare(findChild(page, "selectNoneButton").enabled, false, "nor none");
        compare(button.enabled, false, "and it is not pressed twice");

        verify(page.cleanupController.setPendingDeletionIncluded(1, true), "ticked past the page");
        compare(session.saveOwed, false, "the Save is taken back");
        verify(intro.text.indexOf("What is ticked changed after you confirmed it, so nothing was removed.") === 0, intro.text);
        compare(otherBox.enabled, true, "the ticks can be changed again");

        // The import ends: nothing goes until it is asked again.
        stickFixture.dropHeldSave(stick, "");
        wait(200);
        verify(stickFixture.fileExists(stick + "/Contents/orphan-a.mp3")
               && stickFixture.fileExists(stick + "/Contents/orphan-b.mp3"), "nothing is removed");
        const result = saveFromThePage(page);
        compare(result.summary.error, "", JSON.stringify(result.summary));
        compare(result.summary.written, 2);
    }

    // With no room for the undo copy the question says so before the click,
    // once, and nothing of it when there is room or nobody can tell (#471).
    function test_f_saysBeforehandThatThereIsNoUndoCopy() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(backupFixture.orphanFile(stick, "rekordbox", "Contents/orphan-a.mp3", "Left Behind", "RB"));
        const page = makePage(stick);
        const list = findChild(page, "pendingListView");
        tryCompare(list, "count", 1, 10000);
        const session = sessionOf(page);
        tryVerify(() => session.stickSpaceMeasured, 10000);
        mouseClick(findChild(page, "selectAllButton"));
        tryCompare(page.cleanupController, "pendingDeletionsIncludedCount", 1, 5000);
        const confirm = findChild(page, "saveConfirmDialog");
        const button = findChild(page, "saveButton");
        tryVerify(() => button.visible && button.enabled, 5000);
        const looked = createTemporaryObject(signalSpyComponent, testCase,
                                             {target: session, signalName: "undoCopyLeftOutChanged"});
        const usual = "Undo Last Save cannot bring these back.\n\n";
        // Asks, waits for the look at the room, and declines.
        const detailOnceLooked = () => {
            looked.clear();
            mouseClick(button);
            tryVerify(() => confirm.opened, 5000, "Save asks first");
            tryVerify(() => looked.count > 0, 5000, "and looks at the room");
            const detail = confirm.detailText;
            mouseClick(findChild(confirm, "keepEditingBeforeSaveButton"));
            tryVerify(() => !confirm.visible, 5000);
            return detail;
        };
        stickFixture.setBytesFree(64 * 1024 * 1024);
        let detail = detailOnceLooked();
        verify(detail.startsWith(usual), "with room: " + detail);
        stickFixture.setBytesFree(0);
        detail = detailOnceLooked();
        verify(detail.startsWith("Undo Last Save cannot bring these back, and this time it is not offered afterwards: "
                                 + "the stick has no room for the copy it needs.\n\n"), "full: " + detail);
        compare(detail.split("Undo Last Save").length, 2, "said once: " + detail);
        stickFixture.setBytesFreeCannotBeMeasured();
        detail = detailOnceLooked();
        verify(detail.startsWith(usual), "not measured: " + detail);

        // And as it says, so it is.
        stickFixture.setBytesFree(0);
        const result = saveFromThePage(page);
        compare(result.summary.error, "", JSON.stringify(result.summary));
        verify(!stickFixture.fileExists(stick + "/Contents/orphan-a.mp3"), "the file is deleted");
        verify(!session.canUndo, "and Undo Last Save is not offered");
    }

    // Where the last save did not finish, a save without an undo copy ends
    // the offer to repair it: said before the click, and only then.
    function test_f_saysThatTheUnfinishedSaveCannotBeRepairedAfter() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(backupFixture.orphanFile(stick, "rekordbox", "Contents/orphan-a.mp3", "Left Behind", "RB"));
        verify(backupFixture.noteInProgress(stick, backupFixture.plantRecords(stick, 1, 0).automatic));
        const page = makePage(stick);
        const list = findChild(page, "pendingListView");
        tryCompare(list, "count", 1, 10000);
        const session = sessionOf(page);
        tryVerify(() => session.interruptedSave, 5000, "the last save did not finish");
        tryVerify(() => session.stickSpaceMeasured, 10000);
        mouseClick(findChild(page, "selectAllButton"));
        tryCompare(page.cleanupController, "pendingDeletionsIncludedCount", 1, 5000);
        const confirm = findChild(page, "saveConfirmDialog");
        const button = findChild(page, "saveButton");
        tryVerify(() => button.visible && button.enabled, 5000);
        const looked = createTemporaryObject(signalSpyComponent, testCase,
                                             {target: session, signalName: "undoCopyLeftOutChanged"});
        const sentence = "The last save may not be complete on this stick. Undo Last Save cannot repair it after this: "
            + "undo it first if you want that.";
        for (const full of [false, true]) {
            stickFixture.setBytesFree(full ? 0 : 64 * 1024 * 1024);
            looked.clear();
            mouseClick(button);
            tryVerify(() => confirm.opened, 5000, "Save asks first");
            tryVerify(() => looked.count > 0, 5000, "and looks at the room");
            compare(confirm.detailText.split("\n\n").indexOf(sentence) >= 0, full,
                    (full ? "full: " : "with room: ") + confirm.detailText);
            mouseClick(findChild(confirm, "keepEditingBeforeSaveButton"));
            tryVerify(() => !confirm.visible, 5000);
        }
    }

    // Leaving with something staged asks, and does not leave.
    function test_g_leavingWithSomethingStagedAsks() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(backupFixture.orphanFile(stick, "rekordbox", "Contents/orphan-a.mp3", "Left Behind", "RB"));
        const page = makePage(stick);
        const list = findChild(page, "pendingListView");
        tryCompare(list, "count", 1, 10000);
        mouseClick(findChild(list.itemAtIndex(0), "includeTick"));
        tryCompare(page.cleanupController, "pendingDeletionsIncludedCount", 1, 5000);
        let left = false;
        findChild(page, "editHost").requestLeave(() => { left = true; });
        const dialog = findChild(page, "unsavedDialog");
        tryVerify(() => dialog.opened, 5000, "leaving asks");
        verify(!left, "and does not leave");
        // Its Save asks the same question before it writes.
        dialog.saveRequested();
        const confirm = findChild(page, "saveConfirmDialog");
        tryVerify(() => confirm.opened, 5000, "the dialog's Save asks first too");
        verify(/^1 file, .+, removed for good\.$/.test(confirm.headline), confirm.headline);
        mouseClick(findChild(confirm, "keepEditingBeforeSaveButton"));
        tryVerify(() => !confirm.visible, 5000, "the question is gone, its closing too");
        verify(!left, "declined: still here");
        verify(stickFixture.fileExists(stick + "/Contents/orphan-a.mp3"), "and nothing deleted");
        sessionOf(page).discard();
    }

    // Closing the window with something staged: the question's Save does
    // not ask again, so the question itself names what goes for good.
    function test_i_quitQuestionNamesWhatGoesForGood() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(backupFixture.orphanFile(stick, "rekordbox", "Contents/orphan-a.mp3", "Left Behind", "RB"));
        const comp = Qt.createComponent("qrc:/qt/qml/SeabassGui/src/gui/qml/Main.qml");
        compare(comp.status, Component.Ready, comp.errorString());
        const win = createTemporaryObject(comp, null, {});
        verify(win !== null);
        const page = findChild(win, "stackView").push("qrc:/qt/qml/SeabassGui/src/gui/qml/PendingDeletionsPage.qml",
            {stickLabel: "TESTSTICK", rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"},
            StackView.Immediate);
        verify(page !== null);
        const list = findChild(page, "pendingListView");
        tryCompare(list, "count", 1, 10000);
        const dialog = findChild(win, "quitDialog");
        verify(dialog.message.indexOf("removed for good") < 0, "nothing staged, nothing named: " + dialog.message);
        verify(page.cleanupController.setPendingDeletionIncluded(0, true));
        verify(/Save means: 1 file, .+, removed for good\./.test(dialog.message), dialog.message);
        sessionOf(page).discard();
        win.close();
    }

    // A save cut off by a pull, the stick back (#232): the quit question
    // says its Save puts that save back first and names what Seabass could
    // not see, and its Save is the one that carries on, as asked.
    function test_j_quitQuestionAfterACutOffSave() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        controllerFixture.setStickStrongIdAt(stick, "uuid-cut");
        const comp = Qt.createComponent("qrc:/qt/qml/SeabassGui/src/gui/qml/Main.qml");
        compare(comp.status, Component.Ready, comp.errorString());
        const win = createTemporaryObject(comp, null, {});
        verify(win !== null);
        const dialog = findChild(win, "quitDialog");
        verify(dialog.message.indexOf("did not finish") < 0, "no cut-off save, none named: " + dialog.message);
        verify(stickFixture.cutOffSave(stick), "the pull leaves a save to carry on with");
        compare(stickFixture.cutOffSaveLines(stick), "1 0", "the cut-off save wrote the first file only");
        verify(dialog.message.indexOf("The last save to the stick did not finish: Save first puts back what it had "
                                      + "written, checks the stick, and then saves your changes.") >= 0, dialog.message);
        verify(dialog.message.indexOf("It is put back as it was before that save too: changes a player made to it "
                                      + "since then are lost.") >= 0, dialog.message);
        verify(dialog.message.indexOf("Seabass cannot tell whether something else changed the rekordbox library since then") >= 0,
               dialog.message);
        verify(dialog.message.indexOf("cut-stand-in") < 0 && dialog.message.indexOf("cut.db") < 0,
               "no file names: " + dialog.message);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
        const finished = createTemporaryObject(signalSpyComponent, testCase, {target: session, signalName: "saveFinished"});
        // Save without the question's yes is refused: this one carries on.
        dialog.saveRequested();
        tryCompare(finished, "count", 1, 30000);
        const summary = finished.signalArguments[0][0];
        compare(summary.error ?? "", "", "the question's Save carries on: " + JSON.stringify(summary));
        compare(stickFixture.cutOffSaveLines(stick), "1 1", "each file carries the change once");
        verify(!EditSessionRegistry.carryOnBeforeSave, "nothing left to carry on with");
        EditSessionRegistry.quitAfterSave = false;
        controllerFixture.restoreStickIdentityProbe();
        EditSessionRegistry.closeSession(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
    }

    // #383: another stick at the same place between the read and Save:
    // nothing is written to it.
    function test_h_swappedStickBeforeSaveWritesNothing() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(backupFixture.orphanFile(stick, "rekordbox", "Contents/orphan-a.mp3", "Left Behind", "RB"));
        controllerFixture.setStickStrongIdAt(stick, "uuid-A");
        const page = makePage(stick);
        const list = findChild(page, "pendingListView");
        tryCompare(list, "count", 1, 10000);
        mouseClick(findChild(list.itemAtIndex(0), "includeTick"));
        tryCompare(page.cleanupController, "pendingDeletionsIncludedCount", 1, 5000);
        controllerFixture.setStickStrongIdAt(stick, "uuid-B");
        // A tick on the other stick is refused, and says why.
        verify(!page.cleanupController.setPendingDeletionIncluded(0, false), "the untick is refused");
        verify(page.cleanupController.errorMessage.indexOf("another stick is there now") >= 0,
               page.cleanupController.errorMessage);
        compare(page.cleanupController.pendingDeletionsIncludedCount, 1, "the tick shows what is staged");
        const result = saveFromThePage(page);
        controllerFixture.restoreStickIdentityProbe();
        verify(result.summary.error.indexOf("another stick is there now") >= 0, JSON.stringify(result.summary));
        verify(stickFixture.fileExists(stick + "/Contents/orphan-a.mp3"), "nothing deleted on the other stick");
        sessionOf(page).discard();
    }

    // The list is the stick's: a file orphaned by a rekordbox cleanup and
    // one by an Engine cleanup are both listed, each saying which, with
    // no format to choose on the page.
    function test_d_listsFilesOrphanedByEitherCleanup() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        verify(backupFixture.orphanFile(stick, "rekordbox", "Contents/orphan-rb.mp3", "Left Behind", "RB"));
        verify(backupFixture.orphanFile(stick, "engine", "Music/orphan-engine.mp3", "Left Behind Too", "EN"));
        const page = makePage(stick);
        const list = findChild(page, "pendingListView");
        tryCompare(list, "count", 2, 10000);
        const seen = [];
        for (let r = 0; r < list.count; ++r) {
            const row = list.itemAtIndex(r);
            verify(row !== null, "row " + r + " is built");
            seen.push(findChild(row, "orphanedByLabel").text);
        }
        seen.sort();
        compare(seen, ["Engine cleanup", "rekordbox cleanup"]);
    }

    // A file a change staged on another page needs when it is saved (#471):
    // its row says so in place of its path, it cannot be ticked, and Select
    // All leaves it out.
    function test_k_aFileAStagedChangeNeedsSaysSo() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        verify(backupFixture.orphanFile(stick, "rekordbox", "Contents/orphan-a.mp3", "Left Behind", "RB"));
        verify(backupFixture.orphanFile(stick, "rekordbox", "Contents/orphan-b.mp3", "Left Behind Too", "RB"));
        const page = makePage(stick);
        const list = findChild(page, "pendingListView");
        tryCompare(list, "count", 2, 10000);
        const session = sessionOf(page);
        verify(stickFixture.stageNeeding(session, [stick + "/Contents/orphan-a.mp3"]), "the other page's change is staged");
        let needed = null;
        let free = null;
        for (let r = 0; r < list.count; ++r) {
            const row = list.itemAtIndex(r);
            verify(row !== null, "row " + r + " is built");
            if (row.filePath.endsWith("orphan-a.mp3")) {
                needed = row;
            } else {
                free = row;
            }
        }
        verify(needed !== null && free !== null);
        tryCompare(findChild(needed, "pendingPathLabel"), "text", page.neededText, 5000);
        compare(findChild(needed, "includeTick").enabled, false, "the needed file cannot be ticked");
        verify(findChild(free, "pendingPathLabel").text.endsWith("orphan-b.mp3"), "the other row shows its path");
        compare(findChild(free, "includeTick").enabled, true);
        mouseClick(findChild(page, "selectAllButton"));
        tryCompare(page.cleanupController, "pendingDeletionsIncludedCount", 1, 5000);
        compare(findChild(needed, "includeTick").checked, false, "Select All leaves it out");
        session.discard();
    }

    function test_c_nothingStaleNothingToPrune() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const page = makePage(stick);
        const list = findChild(page, "staleBackupsList");
        tryVerify(() => findChild(page, "staleBackupsEmptyState").visible, 10000);
        compare(list.count, 0);
        verify(!findChild(page, "selectAllButton").enabled, "nothing to tick");
        compare(findChild(page, "staleBackupCountLabel").text,
                "0 backups from earlier saves are no longer needed");
    }

    // Only what the page reads, for a long list of rows to tab through.
    Component {
        id: fakeControllerComponent
        QtObject {
            property bool busy: false
            property bool writing: false
            property bool listingStaleBackups: false
            property int scanCurrent: 0
            property int scanTotal: 0
            property int pendingDeletionsCount: 0
            property int pendingDeletionsIncludedCount: 0
            property int staleBackupCount: 0
            property int staleBackupsIncludedCount: 0
            property string includedPendingBytesHuman: "0 B"
            property string totalPendingBytesHuman: "0 B"
            property string staleBackupBytesHuman: "0 B"
            property string errorMessage: ""
            property string statusMessage: ""
            property var pendingDeletions: ListModel {}
            property var staleBackups: [{id: "b1", when: "Yesterday", label: "save", sizeHuman: "1 MB",
                                         included: false}]
            function loadPendingDeletionsOnly(format, path) {}
            function setPendingDeletionIncluded(i, s) { return true; }
            function setAllPendingDeletionIncluded(s) { return true; }
            function setStaleBackupIncluded(i, s) { return true; }
            function setAllStaleBackupsIncluded(s) { return true; }
            function cannotBeUndone(keptCount, keptBytes) { return []; }
        }
    }

    // Tab and Shift+Tab reach every row of a list longer than the page,
    // in order, with the focused control checked after every key press
    // and fully in view, and at either end the focus leaves the list
    // (#268).
    function test_tabWalksEveryRowOfALongList() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.pendingDeletions.append({title: "Track " + i, artist: "An artist",
                                          filePath: "/nowhere/" + i + ".mp3", sizeHuman: "1 MB",
                                          included: false, format: "engine"});
        }
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controllerForTesting: fake,
                                            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
                                            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "pendingListView");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const expected = [];
        for (let i = 0; i < 60; ++i) {
            expected.push({row: i, name: "includeTick"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.tabOut(testCase, list, 1, "Tab after the last row leaves the list");
        TabWalk.walkSequence(testCase, list, expected.slice().reverse(), -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first row leaves the list");
        page.destroy();
        wait(0);
    }

    // Coming in from outside: Tab from the control above the list lands
    // on the first row and Shift+Tab from the control below the list on
    // the last, wherever the list is scrolled to (#268).
    function test_tabEntersTheListFromOutsideAtEitherEnd() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.pendingDeletions.append({title: "Track " + i, artist: "An artist",
                                          filePath: "/nowhere/" + i + ".mp3", sizeHuman: "1 MB",
                                          included: false, format: "engine"});
        }
        fake.staleBackupCount = 1;
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controllerForTesting: fake,
                                            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
                                            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "pendingListView");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const above = findChild(page, "selectAllButton");
        verify(above !== null && above.visible && above.enabled, "the control above the list");
        const backups = findChild(page, "staleBackupsList");
        tryVerify(() => backups.itemAtIndex(0) !== null, 2000, "the backup row is made");
        const below = findChild(backups.itemAtIndex(0), "backupTick");
        verify(below !== null && below.visible && below.enabled, "the control below the list");
        const firstBox = () => findChild(list.itemAtIndex(0), "includeTick");
        const lastBox = () => findChild(list.itemAtIndex(59), "includeTick");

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

    // #387: while a clean-up saves in the background the page's Back and Home
    // stay usable (they were greyed until the save ended), and a real click
    // on Back goes back.
    Component {
        id: stackComponent
        StackView { width: 1000; height: 800 }
    }
    function test_z_backStaysUsableDuringABackgroundCleanUp() {
        const s = plantedStick();
        const view = createTemporaryObject(stackComponent, testCase);
        view.push(pageComponent, {rekordboxPath: s.stick + "/PIONEER", enginePath: s.stick + "/Engine Library"},
                  StackView.Immediate);
        const page = view.push(pageComponent, {rekordboxPath: s.stick + "/PIONEER", enginePath: s.stick + "/Engine Library"},
                               StackView.Immediate);
        waitForRendering(page);
        const back = findChild(page, "backButton");
        verify(back !== null);
        tryCompare(back, "enabled", true, 5000, "nothing running: usable");
        verify(stickFixture.holdBackgroundSave(s.stick), "the clean-up is saving in the background");
        // Let go whatever happens: a held save left running would hold the rest of the file.
        try {
            wait(100);
            verify(back.enabled, "Back is usable while it saves");
            compare(view.depth, 2);
            mouseClick(back);
            tryCompare(view, "depth", 1, 5000, "a real click on Back went back");
        } finally {
            stickFixture.releaseBackgroundSave(s.stick);
        }
    }

    // Back is freed only by a clean-up saving on the page's OWN stick: another
    // stick's does not free it, and a page that is itself writing keeps it
    // shut. Stick B's page is writing (a held save of its own); stick A is the
    // one cleaning up. Space and Enter on Back do nothing.
    function test_z_anotherSticksCleanUpDoesNotFreeBack() {
        const a = plantedStick();
        const b = plantedStick();
        const view = createTemporaryObject(stackComponent, testCase);
        view.push(pageComponent, {rekordboxPath: b.stick + "/PIONEER", enginePath: b.stick + "/Engine Library"},
                  StackView.Immediate);
        const page = view.push(pageComponent, {rekordboxPath: b.stick + "/PIONEER", enginePath: b.stick + "/Engine Library"},
                               StackView.Immediate);
        waitForRendering(page);
        const back = findChild(page, "backButton");
        verify(back !== null);
        try {
            verify(stickFixture.holdBackgroundSave(b.stick, false), "stick B is writing on its own");
            verify(stickFixture.holdBackgroundSave(a.stick), "stick A is cleaning up");
            wait(100);
            verify(!back.enabled, "A's clean-up does not free B's page");
            back.forceActiveFocus();
            keyClick(Qt.Key_Space);
            keyClick(Qt.Key_Return);
            wait(100);
            compare(view.depth, 2, "Space and Enter did nothing");
        } finally {
            stickFixture.releaseAllBackgroundSaves();
        }
    }

    // A backup of the stick (#342), held as the real job holds it: Save
    // shows a padlock and why, on hover and to a screen reader; a click
    // writes nothing and asks nothing. What is staged stays staged, and
    // nothing is saved by itself once the backup is done.
    function test_z_aBackupLocksSaveAndNothingSavesAfterIt() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(backupFixture.orphanFile(stick, "rekordbox", "Contents/orphan-a.mp3", "Left Behind", "RB"));
        const page = makePage(stick);
        const list = findChild(page, "pendingListView");
        tryCompare(list, "count", 1, 10000);
        mouseClick(findChild(page, "selectAllButton"));
        tryCompare(page.cleanupController, "pendingDeletionsIncludedCount", 1, 5000);
        const session = sessionOf(page);
        const button = findChild(page, "saveButton");
        tryVerify(() => button.visible && button.enabled, 5000, "Save is offered");
        const icon = findChild(page, "saveLockedIcon");
        compare(icon.visible, false, "no padlock before the backup");
        let writes = 0;
        const counted = () => { if (session.state === "writing") { ++writes; } };
        session.stateChanged.connect(counted);
        const reason = "Seabass is backing up TESTSTICK right now. Your changes stay staged; press Save when the "
            + "backup is done, or cancel the backup.";
        verify(controllerFixture.holdStickJob(stick, "backup"), "the backup holds the stick");
        try {
            tryCompare(icon, "visible", true, 5000, "a padlock on Save");
            compare(findChild(page, "saveLockedLabel").text, "Waits for the backup");
            compare(button.ToolTip.text, reason);
            compare(button.Accessible.description, reason);
            verify(button.enabled, "hoverable, for the reason");
            mouseClick(button);
            wait(300);
            compare(findChild(page, "saveConfirmDialog").opened, false, "nothing is asked");
            compare(writes, 0, "nothing is written");
        } finally {
            controllerFixture.releaseStickJob(stick);
        }
        tryCompare(icon, "visible", false, 5000, "the padlock goes with the backup");
        wait(1500);
        session.stateChanged.disconnect(counted);
        compare(writes, 0, "nothing saves by itself after the backup");
        compare(session.pendingCount, 1, "still staged");
        verify(stickFixture.fileExists(stick + "/Contents/orphan-a.mp3"), "nothing deleted");
        verify(button.enabled, "Save is offered again");
    }

    // A backup of another stick that writes its archive onto this one
    // (#371, "backup-archive"): Save waits for the backup, and says so,
    // not for a restore.
    function test_z_aBackupWritingHereLocksSaveAsABackup() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(backupFixture.orphanFile(stick, "rekordbox", "Contents/orphan-a.mp3", "Left Behind", "RB"));
        const page = makePage(stick);
        const list = findChild(page, "pendingListView");
        tryCompare(list, "count", 1, 10000);
        mouseClick(findChild(page, "selectAllButton"));
        tryCompare(page.cleanupController, "pendingDeletionsIncludedCount", 1, 5000);
        const button = findChild(page, "saveButton");
        tryVerify(() => button.visible && button.enabled, 5000, "Save is offered");
        const icon = findChild(page, "saveLockedIcon");
        verify(controllerFixture.holdStickJob(stick, "backup-archive"), "a backup writes onto the stick");
        try {
            tryCompare(icon, "visible", true, 5000, "a padlock on Save");
            compare(findChild(page, "saveLockedLabel").text, "Waits for the backup");
            verify(button.ToolTip.text.indexOf("writing a backup to") >= 0, button.ToolTip.text);
        } finally {
            controllerFixture.releaseStickJob(stick);
        }
        tryCompare(icon, "visible", false, 5000, "the padlock goes with the backup");
    }
}
