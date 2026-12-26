// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Save on quit (Main.qml's quit question): the window closes only
// when every save it started saved. A save that fails or is
// cancelled keeps Seabass open with the changes still staged, says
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

    Component {
        id: editPageComponent
        EditSessionHost {}
    }

    property var sticks: []
    property var win: null

    function init() {
        stickFixture.letQuitChangesGo(false);
        testCase.sticks = [];
    }

    function cleanup() {
        stickFixture.letQuitChangesGo(true);
        for (const stick of testCase.sticks) {
            const id = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
            const session = EditSessionRegistry.sessionFor(id);
            if (session) {
                tryVerify(() => !session.writing, 30000, "the session's save ended");
                session.discard();
            }
            EditSessionRegistry.closeSession(id);
        }
        EditSessionRegistry.quitAfterSave = false;
        stickFixture.letQuitChangesGo(false);
    }

    function stick(label, mode) {
        const root = stickFixture.stickCopy(testCase.fixtureRoot);
        testCase.sticks.push(root);
        verify(stickFixture.stageForQuit(root, label, mode), "a change staged on " + label);
        return root;
    }

    // Whether two stick copies are two libraries here. 1.0.7 takes a
    // folder's library id from its volume, so on a Mac, where both copies
    // lie on one APFS volume, they are one library and one change replaces
    // the other (master tells them apart since #189). Real sticks are each
    // a volume of their own.
    function twoLibraries(a, b, what) {
        const id = EditSessionRegistry.libraryIdForPath(a + "/PIONEER");
        if (id !== EditSessionRegistry.libraryIdForPath(b + "/PIONEER")) {
            return true;
        }
        console.log("not checked here: " + what + ": both stick copies are one library (" + id
                    + "), as they lie on one volume");
        return false;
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
        verify(!w.quitting, "Seabass stays open");
        compare(EditSessionRegistry.quitAfterSave, false, "no later save closes the window");
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000, "the window says so");
        for (const label of notSaved) {
            verify(dialog.detailText.indexOf("USB stick " + label) >= 0,
                   "it names " + label + ": " + dialog.headline + " / " + dialog.detailText);
        }
        for (const label of saved) {
            verify(dialog.detailText.indexOf("USB stick " + label) < 0, "not the stick that saved: " + dialog.detailText);
        }
        verify(dialog.detailText.indexOf("The changes are still staged. To try again, close the window and choose Save. "
                                         + "To close Seabass without them, close the window and choose Discard Changes.") >= 0,
               dialog.detailText);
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
        verify(!w.quitting, "a later save of a page does not close the window");
    }

    function test_oneStickFails() {
        const a = stick("STICKA", "fail");
        const w = openWindow();
        saveOnQuit(w);
        verify(sessionOf(a).dirty, "the change is still staged");
        staysOpen(w, ["STICKA"], []);
        verify(findChild(w, "quitNotSavedDialog").detailText.indexOf("USB stick STICKA: ") >= 0
               && findChild(w, "quitNotSavedDialog").detailText.indexOf("could not write the test change") >= 0,
               "and why: " + findChild(w, "quitNotSavedDialog").detailText);
        laterSaveStaysOpen(w, a);
    }

    // One skipped its change and one failed: what was skipped is read
    // first, with its stick's name, and the window still stays open.
    function test_aSkippedChangeIsSaidToo() {
        const a = stick("STICKA", "skip");
        const b = stick("STICKB", "fail");
        if (!twoLibraries(a, b, "a skipped change is said too")) {
            return;
        }
        const w = openWindow();
        saveOnQuit(w);
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "the skipped change is said");
        const count = findChild(w, "countLabel");
        verify(count.text.indexOf("USB stick STICKA: ") === 0, count.text);
        summary.accept();
        staysOpen(w, ["STICKB"], ["STICKA"]);
        verify(sessionOf(b).dirty, "B still staged");
    }

    function test_oneOfTwoFails() {
        const a = stick("STICKA", "ok");
        const b = stick("STICKB", "fail");
        if (!twoLibraries(a, b, "one of two fails")) {
            return;
        }
        const w = openWindow();
        saveOnQuit(w);
        verify(!sessionOf(a).dirty && sessionOf(b).dirty, "A saved, B still staged");
        staysOpen(w, ["STICKB"], ["STICKA"]);
        laterSaveStaysOpen(w, b);
    }

    function test_aCancelledSaveOnQuit() {
        const a = stick("STICKA", "held");
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        verify(sessionOf(a).writing, "A saves");
        sessionOf(a).cancelWrite();
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !EditSessionRegistry.anyWriting, 30000, "the save ends");
        wait(50);
        verify(sessionOf(a).dirty, "the change is still staged");
        staysOpen(w, ["STICKA"], []);
        verify(findChild(w, "quitNotSavedDialog").detailText.indexOf("USB stick STICKA: ") >= 0,
               findChild(w, "quitNotSavedDialog").detailText);
        laterSaveStaysOpen(w, a);
    }

    // An editing page is open, as it is nearly always: the result is said
    // once, by the window.
    function test_anOpenPageSaysNothing_data() {
        return [{tag: "saved", mode: "ok"}, {tag: "failed", mode: "fail"}];
    }
    function test_anOpenPageSaysNothing(data) {
        const root = stick("STICKA", data.mode);
        const w = openWindow();
        const page = createTemporaryObject(editPageComponent, testCase, {
            width: 800, height: 600, stickLabel: "STICKA", rekordboxPath: root + "/PIONEER",
            libraryId: EditSessionRegistry.libraryIdForPath(root + "/PIONEER")
        });
        verify(page.session === sessionOf(root), "the page has the stick's session");
        const ofPage = findChild(page, "summaryDialog");
        verify(ofPage !== null);
        saveOnQuit(w);
        const ofWindow = findChild(w, data.mode === "ok" ? "quitSummaryDialog" : "quitNotSavedDialog");
        tryVerify(() => ofWindow.opened, 5000, "the window says how it went");
        verify(!ofPage.visible, "and the page does not say it too");
        ofWindow.close();
    }

    function test_allSavedQuits_data() {
        return [{tag: "one stick", count: 1}, {tag: "two sticks", count: 2}];
    }
    function test_allSavedQuits(data) {
        const roots = [stick("STICKA", "ok")];
        if (data.count > 1) {
            roots.push(stick("STICKB", "ok"));
        }
        const w = openWindow();
        saveOnQuit(w);
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "what was saved is said");
        verify(!w.quitting);
        summary.accept();
        tryVerify(() => w.quitting, 5000, "everything saved: Seabass closes");
        for (const root of roots) {
            verify(!sessionOf(root).dirty, "saved");
        }
    }
}
