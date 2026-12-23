// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// What the tests of Save on quit share: the sticks they stage changes on,
// the window, and what every unhappy case checks.
TestCase {
    id: testCase
    width: 1000
    height: 800
    visible: true
    when: windowShown

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    readonly property Component signalSpyComponent: SignalSpy {}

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
}
