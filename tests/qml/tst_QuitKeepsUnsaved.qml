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
    property var win: null

    function init() {
        stickFixture.setSavesFindTheStickRoomy();
        stickFixture.letQuitChangesGo(false);
        testCase.sticks = [];
    }

    function cleanup() {
        stickFixture.letQuitChangesGo(true);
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
        verify(dialog.detailText.indexOf("They are still staged. To try again, close the window and choose Save. "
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
        verify(findChild(w, "quitNotSavedDialog").detailText.indexOf("USB Stick STICKA: ") >= 0,
               findChild(w, "quitNotSavedDialog").detailText);
        laterSaveStaysOpen(w, a);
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
}
