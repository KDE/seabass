// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Closing the window while imports wait their turn (Main.qml's close
// handling): asked only while some wait, the count frozen as asked, Keep
// open changes nothing, and Close anyway asks the window to close again
// with only this question left out, so the window's other questions
// (unsaved changes, running writes) are asked as ever.
TestCase {
    id: testCase
    name: "QueueCloseGuard"
    width: 800
    height: 600
    visible: true
    when: windowShown

    Component {
        id: guardComponent
        QueueCloseGuard {}
    }
    Component {
        id: spyComponent
        SignalSpy {}
    }

    function made(count) {
        const guard = createTemporaryObject(guardComponent, testCase, {count: count});
        const spy = createTemporaryObject(spyComponent, testCase, {target: guard, signalName: "closeRequested"});
        return {guard: guard, spy: spy};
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

    function test_nothingAskedWithoutAQueue() {
        const t = made(0);
        verify(!t.guard.askIfQueued(), "nothing waits: no question");
        wait(50);
        verify(!t.guard.opened);
    }

    function test_theCountIsTheOneAsked() {
        const t = made(2);
        verify(t.guard.askIfQueued());
        tryCompare(t.guard, "opened", true);
        const label = findByObjectName(t.guard, "messageLabel");
        compare(label.text, "2 imports are waiting their turn. They are not imported if the window closes.");
        // The queue runs on below the question.
        t.guard.count = 0;
        wait(50);
        compare(label.text, "2 imports are waiting their turn. They are not imported if the window closes.",
                "never \"0 imports are waiting\"");
        const dashes = [String.fromCharCode(0x2014), String.fromCharCode(0x2013), "--"];
        verify(dashes.every(d => label.text.indexOf(d) < 0 && t.guard.title.indexOf(d) < 0), label.text);
    }

    function test_keepOpenChangesNothing() {
        const t = made(1);
        verify(t.guard.askIfQueued());
        tryCompare(t.guard, "opened", true);
        const keep = findByObjectName(t.guard, "keepOpenButton");
        compare(keep.text, "Keep open");
        mouseClick(keep);
        tryCompare(t.guard, "opened", false);
        compare(t.spy.count, 0, "the window stays");
        verify(t.guard.askIfQueued(), "asked again next time");
    }

    function test_closeAnywayAsksTheWindowAgain() {
        const t = made(1);
        // The window's close handling, run again by closeRequested: this
        // guard keeps quiet then, and only then.
        const answers = [];
        t.guard.closeRequested.connect(() => answers.push(t.guard.askIfQueued()));
        verify(t.guard.askIfQueued());
        tryCompare(t.guard, "opened", true);
        const anyway = findByObjectName(t.guard, "closeAnywayButton");
        compare(anyway.text, "Close anyway");
        mouseClick(anyway);
        tryCompare(t.guard, "opened", false);
        compare(t.spy.count, 1, "the window is asked to close again, not quit past its other questions");
        compare(answers, [false], "the close asked again does not ask this again");
        verify(t.guard.askIfQueued(), "a later close still asks");
    }
}
