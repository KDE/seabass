// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Closing the window while Matching listens (Main.qml's close handling):
// driven by a fake set of passes, the guard asks only while one runs and
// nothing else writes, Keep listening changes nothing (and forgets an
// earlier Cancel listening), Cancel listening cancels and asks the window
// to close once the pass has ended, not before, and a pass already
// stopping is not asked about again.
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
            property int count: running ? 1 : 0
            property bool stopping: false
            property int cancelCalls: 0
            function cancelAll() { ++cancelCalls; }
        }
    }

    Component {
        id: guardComponent
        ListenCloseGuard {}
    }
    // As the window has it: the writes the real registry counts against
    // the passes.
    Component {
        id: windowGuardComponent
        ListenCloseGuard {
            otherWritesRunning: EditSessionRegistry.writesRunning > (passes ? passes.count : 0)
        }
    }

    function madeWithTheRegistry() {
        const passes = createTemporaryObject(passesComponent, testCase);
        const guard = createTemporaryObject(windowGuardComponent, testCase, {passes: passes});
        const spy = createTemporaryObject(spyComponent, testCase, {target: guard, signalName: "closeRequested"});
        return {passes: passes, guard: guard, spy: spy};
    }

    // A pass's hold and another write, as the real registry counts them.
    function hold(id) {
        verify(EditSessionRegistry.tryEnterDirectWrite(id, "T"), "held " + id);
    }
    function letGo(id) {
        EditSessionRegistry.leaveDirectWrite(id);
    }

    // The pass whose controller went: its hold is given back, then the
    // window is told it ended. A close asked meanwhile closes the window.
    function test_aDetachedPassEndingClosesTheWindow() {
        const t = madeWithTheRegistry();
        hold("lib-close-guard-pass");
        t.passes.running = true;
        verify(t.guard.askIfListening(), "asked, the pass the only write");
        tryCompare(t.guard, "opened", true);
        mouseClick(findByObjectName(t.guard, "cancelListeningButton"));
        compare(t.spy.count, 0);
        t.passes.stopping = true;
        letGo("lib-close-guard-pass");
        compare(t.spy.count, 0, "not before the window is told");
        t.passes.running = false;
        tryCompare(t.spy, "count", 1);
        verify(!EditSessionRegistry.anyWriting, "and nothing writes then");
    }

    // A pass that ends while another write runs does not carry the close
    // over: a later pass ending does not close the window unasked.
    function test_aCloseIsNotCarriedPastAnotherWrite() {
        const t = madeWithTheRegistry();
        hold("lib-close-guard-pass");
        t.passes.running = true;
        t.guard.askIfListening();
        tryCompare(t.guard, "opened", true);
        mouseClick(findByObjectName(t.guard, "cancelListeningButton"));
        hold("lib-close-guard-other");
        letGo("lib-close-guard-pass");
        t.passes.running = false;
        wait(50);
        compare(t.spy.count, 0, "another write still runs: no close");
        letGo("lib-close-guard-other");
        wait(50);
        compare(t.spy.count, 0, "nor when it ends: the close was not carried over");
        // A later pass, never asked about, ending.
        hold("lib-close-guard-later");
        t.passes.running = true;
        letGo("lib-close-guard-later");
        t.passes.running = false;
        wait(50);
        compare(t.spy.count, 0, "a later pass ending does not close the window unasked");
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

    function test_besideAnotherWriteNothingIsPromised() {
        const t = made();
        t.passes.running = true;
        t.guard.otherWritesRunning = true;
        verify(!t.guard.askIfListening(), "another write runs: the window keeps quiet");
        wait(50);
        verify(!t.guard.opened, "no question");
    }

    function test_keepListeningForgetsAnEarlierCancel() {
        const t = made();
        t.passes.running = true;
        t.guard.askIfListening();
        tryCompare(t.guard, "opened", true);
        mouseClick(findByObjectName(t.guard, "cancelListeningButton"));
        compare(t.passes.cancelCalls, 1);
        tryCompare(t.guard, "opened", false);
        // The pass not stopping (a cancel that did not take): asked again,
        // and this time kept.
        t.guard.askIfListening();
        tryCompare(t.guard, "opened", true);
        mouseClick(findByObjectName(t.guard, "keepListeningButton"));
        tryCompare(t.guard, "opened", false);
        t.passes.running = false;
        wait(50);
        compare(t.spy.count, 0, "Keep listening: the window stays when the pass ends");
    }

    function test_aStoppingPassIsNotAskedAboutAgain() {
        const t = made();
        t.passes.running = true;
        t.passes.stopping = true;
        verify(t.guard.askIfListening(), "this guard's to answer");
        wait(50);
        verify(!t.guard.opened, "no question about a pass already stopping");
        compare(t.passes.cancelCalls, 0);
        t.passes.running = false;
        tryCompare(t.spy, "count", 1);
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
