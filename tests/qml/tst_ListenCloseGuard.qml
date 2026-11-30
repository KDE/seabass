// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Closing the window while Matching listens (Main.qml's close handling):
// driven by a fake set of passes, the guard asks only while one runs,
// Keep listening changes nothing, and Cancel listening cancels and asks
// the window to close once the pass has ended, not before.
TestCase {
    id: testCase
    name: "ListenCloseGuard"
    width: 800
    height: 600
    visible: true
    when: windowShown

    Component {
        id: passesComponent
        QtObject {
            property bool running: false
            property int cancelCalls: 0
            function cancelAll() { ++cancelCalls; }
        }
    }

    Component {
        id: guardComponent
        ListenCloseGuard {}
    }

    function findByObjectName(item, name) {
        if (!item) return null;
        if (item.objectName === name) return item;
        const kids = item.contentItem ? [item.contentItem] : [];
        if (item.footer) kids.push(item.footer);
        const children = item.children ? item.children : [];
        for (let i = 0; i < children.length; ++i) kids.push(children[i]);
        for (let j = 0; j < kids.length; ++j) {
            const found = findByObjectName(kids[j], name);
            if (found) return found;
        }
        return null;
    }

    function made() {
        const passes = createTemporaryObject(passesComponent, testCase);
        const guard = createTemporaryObject(guardComponent, testCase, {passes: passes});
        const spy = createTemporaryObject(spyComponent, testCase, {target: guard, signalName: "closeRequested"});
        return {passes: passes, guard: guard, spy: spy};
    }

    Component {
        id: spyComponent
        SignalSpy {}
    }

    function test_nothingAskedWithoutAPass() {
        const t = made();
        verify(!t.guard.askIfListening(), "no pass: not this guard's write");
        wait(50);
        verify(!t.guard.opened, "no question");
    }

    function test_keepListeningChangesNothing() {
        const t = made();
        t.passes.running = true;
        verify(t.guard.askIfListening(), "a pass: asked");
        tryCompare(t.guard, "opened", true);
        const keep = findByObjectName(t.guard, "keepListeningButton");
        verify(keep !== null);
        compare(keep.text, "Keep listening");
        mouseClick(keep);
        tryCompare(t.guard, "opened", false);
        compare(t.passes.cancelCalls, 0, "not cancelled");
        t.passes.running = false;
        wait(50);
        compare(t.spy.count, 0, "the window stays");
    }

    function test_cancelListeningClosesOnceEnded() {
        const t = made();
        t.passes.running = true;
        t.guard.askIfListening();
        tryCompare(t.guard, "opened", true);
        const label = findByObjectName(t.guard, "messageLabel");
        const dashes = [String.fromCharCode(0x2014), String.fromCharCode(0x2013), "--"];
        verify(dashes.every(d => label.text.indexOf(d) < 0 && t.guard.title.indexOf(d) < 0), label.text);
        const cancel = findByObjectName(t.guard, "cancelListeningButton");
        compare(cancel.text, "Cancel listening");
        mouseClick(cancel);
        compare(t.passes.cancelCalls, 1, "the pass is cancelled");
        wait(50);
        compare(t.spy.count, 0, "the window waits while the tracks in hand finish");
        t.passes.running = false;
        tryCompare(t.spy, "count", 1);
    }
}
