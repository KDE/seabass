// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Save on quit (Main.qml's quit question): the window closes by itself
// only when every save it started saved. A save that fails, is refused or
// is cancelled keeps Seabass open with the changes still staged, says
// which stick was not saved, why and what next, and a later save of a page
// does not close the window. Nothing is discarded but by Discard Changes.
TestCase {
    id: testCase
    name: "QuitKeepsUnsaved"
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

    property var sticks: []

    property var heldSticks: []
    property var win: null

    function init() {
        stickFixture.setSavesFindTheStickRoomy();
        stickFixture.letQuitChangesGo(false);
        testCase.sticks = [];
        testCase.heldSticks = [];
    }

    function cleanup() {
        stickFixture.letQuitChangesGo(true);
        for (const held of testCase.heldSticks) {
            stickFixture.endBackgroundSave(held, false);
            const session = sessionOf(held);
            if (session) {
                tryVerify(() => !session.writing, 30000, "the background save ended");
                session.discard();
            }
            stickFixture.releaseBackgroundSave(held);
        }
        for (const stick of testCase.sticks) {
            controllerFixture.releaseStickJob(stick);
            const id = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
            const session = EditSessionRegistry.sessionFor(id);
            if (session) {
                tryVerify(() => !session.writing, 30000, "the session's save ended");
                session.discard();
            }
            EditSessionRegistry.closeSession(id);
        }
        EditSessionRegistry.quitAfterSave = false;
        EditSessionRegistry.quitting = false;
        stickFixture.letQuitChangesGo(false);
        stickFixture.setSavesFindTheStickTight(false);
    }

    function stick(label, mode) {
        const root = stickFixture.stickCopy(testCase.fixtureRoot);
        testCase.sticks.push(root);
        verify(stickFixture.stageForQuit(root, label, mode), "a change staged on " + label);
        return root;
    }

    function sessionOf(root) {
        return EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(root + "/PIONEER"));
    }

    function openWindow() {
        const comp = Qt.createComponent("qrc:/qt/qml/SeabassGui/src/gui/qml/Main.qml");
        compare(comp.status, Component.Ready, comp.errorString());
        const w = createTemporaryObject(comp, null, {});
        verify(w !== null);
        return w;
    }

    // Save in the quit question, then wait until nothing writes.
    function saveOnQuit(w) {
        findChild(w, "quitDialog").saveRequested();
        tryVerify(() => !EditSessionRegistry.anyWriting, 30000, "the saves end");
        wait(50);
    }

    // What every unhappy case checks: open, staged, said, and no later
    // save of a page closes the window.
    function staysOpen(w, notSaved, saved) {
        verify(!w.quitting && !EditSessionRegistry.quitting, "Seabass stays open");
        compare(EditSessionRegistry.quitAfterSave, false, "no later save closes the window");
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000, "the window says so");
        for (const label of notSaved) {
            verify(dialog.headline.indexOf("USB Stick " + label) >= 0 || dialog.detailText.indexOf("USB Stick " + label) >= 0,
                   "it names " + label + ": " + dialog.headline + " / " + dialog.detailText);
        }
        for (const label of saved) {
            verify(dialog.detailText.indexOf("USB Stick " + label) < 0, "not the stick that saved: " + dialog.detailText);
        }
        verify(/still staged/.test(dialog.detailText)
               && dialog.detailText.indexOf("To close Seabass without them, close the window and choose Discard Changes.") >= 0,
               dialog.detailText);
        // Its OK throws nothing away (the old summary's OK discarded all).
        pressOk(w);
        for (const label of notSaved) {
            verify(testCase.sticks.concat(testCase.heldSticks).some(root => sessionOf(root) && sessionOf(root).stickLabel === label && sessionOf(root).dirty),
                   label + "'s changes are still there after OK");
        }
        verify(!w.quitting && !EditSessionRegistry.quitting, "OK does not close Seabass");
    }

    // OK on whatever the window shows after Save on quit, one after the
    // other, as a person would.
    function pressOk(w) {
        for (let i = 0; i < 10; ++i) {
            const shown = ["quitNotSavedDialog", "quitSummaryDialog"].map(name => findChild(w, name)).filter(d => d && d.opened);
            if (shown.length === 0) {
                break;
            }
            shown[0].accept();
            wait(50);
        }
    }

    // Save in the quit question, and press OK on what follows: with
    // master's window the summary's OK discarded every change.
    function test_okKeepsWhatWasNotSaved_data() {
        return [{tag: "one stick fails", two: false}, {tag: "one of two fails", two: true}];
    }
    function test_okKeepsWhatWasNotSaved(data) {
        const a = stick("STICKA", "fail");
        if (data.two) {
            stick("STICKB", "ok");
        }
        const w = openWindow();
        saveOnQuit(w);
        wait(100);
        pressOk(w);
        verify(sessionOf(a).dirty, "STICKA's change is still staged after OK");
        verify(!w.quitting && !EditSessionRegistry.quitting, "and Seabass is still open");
    }

    // A page of the stick is open: the window says it, the page does not
    // say it too.
    Component {
        id: hostPageComponent
        Page {
            property alias host: pageHost
            property alias libraryId: pageHost.libraryId
            property alias stickLabel: pageHost.stickLabel
            property alias rekordboxPath: pageHost.rekordboxPath
            EditSessionHost {
                id: pageHost
                anchors.fill: parent
                libraryId: ""
            }
        }
    }
    function test_anOpenPageShowsNoSecondMessage() {
        const a = stick("STICKA", "fail");
        const w = openWindow();
        const page = findChild(w, "stackView").push(hostPageComponent, {
            libraryId: EditSessionRegistry.libraryIdForPath(a + "/PIONEER"), stickLabel: "STICKA",
            rekordboxPath: a + "/PIONEER"});
        verify(page !== null && page.host.session === sessionOf(a), "the page has the stick's session");
        tryVerify(() => findChild(w, "stackView").busy === false, 5000);
        saveOnQuit(w);
        tryVerify(() => findChild(w, "quitNotSavedDialog").opened, 5000, "the window says it");
        wait(300);
        const own = findChild(page, "summaryDialog");
        verify(!own.opened && !own.visible, "the page does not show its own summary as well");
        findChild(w, "quitNotSavedDialog").close();
    }

    // Two sticks, one save skipping its change: what it skipped is said,
    // named, before Seabass closes, whichever save ends last.
    function test_aSkippedChangeIsSaidBeforeQuitting_data() {
        return [{tag: "the skipping save ends first", skip: "skip", other: "held"},
                {tag: "the skipping save ends last", skip: "heldskip", other: "ok"}];
    }
    function test_aSkippedChangeIsSaidBeforeQuitting(data) {
        stick("STICKA", data.skip);
        stick("STICKB", data.other);
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        wait(100);
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !EditSessionRegistry.anyWriting, 30000, "the saves end");
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "a result is shown");
        verify(!w.quitting, "not closed before it is read");
        verify(summary.headline.indexOf("USB Stick STICKA: ") === 0 && summary.skipped === 1,
               "the skipping stick's result, named: " + summary.headline);
        summary.accept();
        tryVerify(() => w.quitting, 5000, "then Seabass closes");
    }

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

    // Discard Changes in the stick-removed dialog while the save waited:
    // said as discarded, not as still staged.
    function test_discardedWhileTheSaveWaited() {
        const a = stick("STICKA", "ok");
        const id = EditSessionRegistry.libraryIdForPath(a + "/PIONEER");
        const w = openWindow();
        EditSessionRegistry.quitAfterSave = true;
        // As the session's end says it (prefetch_yield_test case 8): the
        // changes go only after it.
        sessionOf(a).discard();
        EditSessionRegistry.saveFinished(id, {written: 0, total: 1, cancelled: true, discarded: true, error: ""});
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000, "the window says it");
        compare(dialog.headline, "Seabass is still open: the changes to USB Stick STICKA were discarded.");
        verify(dialog.detailText.indexOf("USB Stick STICKA: its changes were discarded, as you chose while the save "
                                         + "waited for the stick. Nothing of them was saved.") >= 0, dialog.detailText);
        verify(!/still staged/.test(dialog.detailText), "not called still staged: " + dialog.detailText);
        verify(!w.quitting);
        dialog.close();
    }

    // A stick without a label is "The stick" at the start of its line.
    function test_aStickWithoutALabel() {
        stick("", "fail");
        const w = openWindow();
        saveOnQuit(w);
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000);
        verify(dialog.detailText.indexOf("The stick: could not write the test change.") === 0, dialog.detailText);
        compare(dialog.headline, "Seabass is still open: the changes to the stick were not saved.");
        dialog.close();
    }

    function laterSaveStaysOpen(w, root) {
        const session = sessionOf(root);
        stickFixture.letQuitChangesGo(true);
        session.discard();
        verify(stickFixture.stageForQuit(root, session.stickLabel, "ok"), "a change staged again");
        const finished = createTemporaryObject(signalSpyComponent, testCase, {target: session, signalName: "saveFinished"});
        session.save();
        tryCompare(finished, "count", 1, 30000);
        wait(100);
        verify(!w.quitting && !EditSessionRegistry.quitting, "a later save of a page does not close the window");
    }

    function test_oneStickFails() {
        const a = stick("STICKA", "fail");
        const w = openWindow();
        saveOnQuit(w);
        verify(sessionOf(a).dirty, "the change is still staged");
        staysOpen(w, ["STICKA"], []);
        verify(findChild(w, "quitNotSavedDialog").detailText.indexOf("USB Stick STICKA: ") >= 0
               && findChild(w, "quitNotSavedDialog").detailText.indexOf("could not write the test change") >= 0,
               "and why: " + findChild(w, "quitNotSavedDialog").detailText);
        laterSaveStaysOpen(w, a);
    }

    function test_oneOfTwoRefusedWhileTheOtherSaves() {
        const a = stick("STICKA", "held");
        const b = stick("STICKB", "ok");
        verify(controllerFixture.holdStickJob(b, "backup"), "a backup holds stick B");
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        verify(sessionOf(a).writing, "A saves");
        verify(sessionOf(b).dirty && !sessionOf(b).writing, "B is refused at once");
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !EditSessionRegistry.anyWriting, 30000, "the save ends");
        wait(50);
        verify(!sessionOf(a).dirty && sessionOf(b).dirty, "A saved, B still staged");
        staysOpen(w, ["STICKB"], ["STICKA"]);
        controllerFixture.releaseStickJob(b);
        laterSaveStaysOpen(w, b);
    }

    function test_oneOfTwoFails() {
        const a = stick("STICKA", "ok");
        const b = stick("STICKB", "fail");
        const w = openWindow();
        saveOnQuit(w);
        verify(!sessionOf(a).dirty && sessionOf(b).dirty, "A saved, B still staged");
        staysOpen(w, ["STICKB"], ["STICKA"]);
        laterSaveStaysOpen(w, b);
    }

    // A cancel is taken between changes: the one being written still lands.
    function test_aCancelledSaveOnQuit() {
        const a = stick("STICKA", "held");
        verify(stickFixture.stageForQuit(a, "STICKA", "ok"), "one behind the change that waits");
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        verify(sessionOf(a).writing, "A saves");
        tryVerify(() => stickFixture.quitChangeIsHeld(), 30000, "the first change is being written");
        sessionOf(a).cancelWrite();
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !EditSessionRegistry.anyWriting, 30000, "the save ends");
        wait(50);
        verify(sessionOf(a).dirty, "the change is still staged");
        staysOpen(w, ["STICKA"], []);
        verify(findChild(w, "quitNotSavedDialog").detailText.indexOf("USB Stick STICKA: ") >= 0,
               findChild(w, "quitNotSavedDialog").detailText);
        laterSaveStaysOpen(w, a);
    }

    // Cancel during the last change is too late to stop anything: the save
    // completes, but whoever pressed it wants to stay. One line for all
    // sticks says so: a toast per stick would replace the one before.
    function test_cancelTooLateStaysOpen_data() {
        return [{tag: "one stick", modes: ["held"]},
                {tag: "two sticks", modes: ["held", "held"]},
                {tag: "cancelled on one of two", modes: ["held", "ok"]},
                // The playlist tree is saved after the other changes (#384).
                {tag: "during the tree edit", modes: ["ok"], tree: true}];
    }
    function test_cancelTooLateStaysOpen(data) {
        const roots = data.modes.map((mode, i) => stick("STICK" + "AB"[i], mode));
        if (data.tree) {
            verify(stickFixture.stageForQuit(roots[0], "STICKA", "heldtree"), "and a folder move");
        }
        const w = openWindow();
        const said = [];
        findChild(w, "quitSummaryDialog").toastSink = {sayDone: text => said.push(text)};
        findChild(w, "quitDialog").saveRequested();
        tryVerify(() => stickFixture.quitChangeIsHeld(), 30000, "the last change is being written");
        wait(100);
        for (let i = 0; i < roots.length; ++i) {
            if (data.modes[i] === "held" || data.tree) {
                sessionOf(roots[i]).cancelWrite();
            }
        }
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !EditSessionRegistry.anyWriting, 30000, "the saves end");
        wait(100);
        for (const root of roots) {
            verify(!sessionOf(root).dirty, "everything was saved");
        }
        verify(!w.quitting && !EditSessionRegistry.quitting, "Seabass stays open");
        compare(EditSessionRegistry.quitAfterSave, false, "no later save closes the window");
        const toast = findChild(w, "windowToast");
        tryVerify(() => toast.showing, 5000, "it is said");
        compare(toast.text, "Everything was already saved when you pressed Cancel. Seabass stays open.");
        compare(said.length, 0, "not a count per stick as well: " + said);
        verify(!findChild(w, "quitNotSavedDialog").opened && !findChild(w, "quitSummaryDialog").opened);
        laterSaveStaysOpen(w, roots[0]);
    }

    function test_allSavedQuitsByItself_data() {
        return [{tag: "one stick", count: 1}, {tag: "two sticks", count: 2}];
    }
    function test_allSavedQuitsByItself(data) {
        const roots = [stick("STICKA", "ok")];
        if (data.count > 1) {
            roots.push(stick("STICKB", "ok"));
        }
        const w = openWindow();
        saveOnQuit(w);
        tryVerify(() => w.quitting, 5000, "everything saved: Seabass closes by itself");
        for (const root of roots) {
            verify(!sessionOf(root).dirty, "saved");
        }
    }
    // Once decided, only the results are left to read: a stateChanged
    // meanwhile (a stick plugged in, a page's session) neither drops the
    // next result nor closes the window under the open one.
    function test_stateChangedWhileResultsAreShown() {
        stick("STICKA", "skip");
        stick("STICKB", "skip");
        const w = openWindow();
        saveOnQuit(w);
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "the first result is shown");
        const first = summary.headline;
        EditSessionRegistry.stateChanged();
        wait(200);
        verify(!w.quitting && summary.opened && summary.headline === first, "still shown, Seabass still open");
        summary.accept();
        tryVerify(() => summary.opened, 5000, "the second result follows");
        verify(summary.headline !== first && /^USB Stick STICK[AB]: /.test(summary.headline), summary.headline);
        verify(!w.quitting, "not closed before it is read");
        summary.accept();
        tryVerify(() => w.quitting, 5000, "then Seabass closes");
    }

    // A change staged while a result is read: after the last OK the window
    // asks about it, as any close does, and nothing is lost.
    function test_aChangeStagedWhileAResultIsShown() {
        const a = stick("STICKA", "skip");
        const w = openWindow();
        saveOnQuit(w);
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "the result is shown");
        verify(stickFixture.stageForQuit(a, "STICKA", "ok"), "a page stages a change meanwhile");
        EditSessionRegistry.stateChanged();
        wait(100);
        summary.accept();
        // The window's close runs once the result has closed.
        tryVerify(() => findChild(w, "quitDialog").opened, 5000, "the window asks about it");
        verify(!w.quitting && !EditSessionRegistry.quitting, "Seabass is still open");
        verify(sessionOf(a).dirty, "the new change is still staged");
        findChild(w, "quitDialog").close();
    }

    // A stick that skipped a change and then was cancelled: its line says
    // the cancel, and its result, with what it skipped, follows. (A save
    // that fails goes back whole: nothing of it is skipped then.)
    function test_aStickThatSkippedAndWasCancelled() {
        const a = stick("STICKA", "skip");
        verify(stickFixture.stageForQuit(a, "STICKA", "held"), "a change that waits");
        verify(stickFixture.stageForQuit(a, "STICKA", "ok"), "and one the cancel does not reach");
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        verify(sessionOf(a).writing, "A saves");
        tryVerify(() => stickFixture.quitChangeIsHeld(), 30000, "the change that waits is being written");
        sessionOf(a).cancelWrite();
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !EditSessionRegistry.anyWriting, 30000, "the save ends");
        wait(100);
        verify(sessionOf(a).dirty, "not all saved");
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000, "the window says it");
        verify(dialog.detailText.indexOf("USB Stick STICKA: ") >= 0, dialog.detailText);
        dialog.accept();
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "then its result, with what it skipped");
        verify(summary.headline.indexOf("USB Stick STICKA: ") === 0 && summary.skipped > 0,
               summary.headline + " skipped " + summary.skipped);
        summary.accept();
        tryVerify(() => !summary.visible, 5000, "the result closes");
        wait(100);
        verify(!w.quitting, "and Seabass stays open");
    }
    // A save started while a result is read: the last OK does not close
    // the window over it, and its end does not close it either.
    function test_aSaveStartedWhileAResultIsShown() {
        const a = stick("STICKA", "skip");
        const w = openWindow();
        saveOnQuit(w);
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "the result is shown");
        verify(stickFixture.stageForQuit(a, "STICKA", "held"), "a page stages a change");
        sessionOf(a).save();
        verify(sessionOf(a).writing, "and saves it");
        summary.accept();
        tryVerify(() => !summary.visible, 5000, "the result closes");
        wait(200);
        verify(!w.quitting && !EditSessionRegistry.quitting, "not closed while it saves");
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !sessionOf(a).writing, 30000, "the save ends");
        wait(200);
        verify(!w.quitting && !EditSessionRegistry.quitting, "nor when it ends");
        verify(!sessionOf(a).dirty, "and it saved");
    }
    // Escape on the message goes through reject(): the results queued
    // behind it still show.
    function test_escapeOnTheMessageStillShowsTheResults() {
        stick("STICKA", "fail");
        stick("STICKB", "skip");
        const w = openWindow();
        saveOnQuit(w);
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000, "the window says it");
        dialog.reject();
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "STICKB's result follows all the same");
        verify(summary.headline.indexOf("USB Stick STICKB: ") === 0, summary.headline);
        summary.reject();
        wait(200);
        verify(!summary.opened && !w.quitting, "one close shows nothing twice, and Seabass stays open");
    }

    // While the results are read Seabass is on its way out: new work (an
    // import's queue, which reads this) holds back. If the window stays
    // after all, it may start again.
    function test_newWorkHoldsBackWhileResultsAreRead() {
        const a = stick("STICKA", "skip");
        const w = openWindow();
        saveOnQuit(w);
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "the result is shown");
        compare(EditSessionRegistry.quitting, true, "new work holds back while it is read");
        verify(!w.quitting, "but the window still asks if anything comes up");
        verify(stickFixture.stageForQuit(a, "STICKA", "ok"), "a page stages a change meanwhile");
        summary.accept();
        tryVerify(() => findChild(w, "quitDialog").opened, 5000, "the window asks about it");
        compare(EditSessionRegistry.quitting, false, "and new work may start again");
        findChild(w, "quitDialog").close();
    }

    // Close pressed while a result is read: the results are read to the
    // end first.
    function test_closeWhileAResultIsShown() {
        stick("STICKA", "skip");
        stick("STICKB", "skip");
        const w = openWindow();
        saveOnQuit(w);
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "the first result is shown");
        w.show();
        w.close();
        wait(100);
        verify(w.visible && !w.quitting && summary.opened, "not closed with a result unread");
        summary.accept();
        tryVerify(() => summary.opened, 5000, "the second follows");
        summary.accept();
        tryVerify(() => w.quitting, 5000, "then Seabass closes");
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
        compare(findChild(w, "windowToast").text, "A save has started. Seabass closes once it is done.",
                "and the window says what happens");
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

    // Save clicked in the open question, as a person does: the toast for
    // a save starting behind the question is not shown on the way.
    function test_saveClickedInTheQuestion() {
        stick("STICKA", "ok");
        const w = openWindow();
        w.show();
        w.close();
        const question = findChild(w, "quitDialog");
        tryVerify(() => question.opened, 5000, "the window asks");
        const save = findChild(question, "saveButton");
        verify(save !== null && save.visible);
        mouseClick(save);
        tryVerify(() => w.quitting, 30000, "saved: Seabass closes by itself");
        verify(findChild(w, "windowToast").text.indexOf("A save") !== 0,
               "no toast about a save behind the question: " + findChild(w, "windowToast").text);
    }

    // A reason that says to discard keeps "try again" from its own stick
    // only.
    function test_tryAgainPerStick() {
        stick("STICKA", "faildiscard");
        stick("STICKB", "fail");
        const w = openWindow();
        saveOnQuit(w);
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000);
        verify(dialog.detailText.indexOf("To try again for USB Stick STICKB, close the window and choose Save.") >= 0,
               dialog.detailText);
        verify(dialog.detailText.indexOf("To try again, close") < 0, dialog.detailText);
        dialog.close();
    }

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
