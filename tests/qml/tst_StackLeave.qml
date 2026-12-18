// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import "../../src/gui/qml/common/StackLeave.js" as StackLeave

// The player bar's details button goes back to Browse past every page
// over it. Each of those pages is asked, as its own Back asks it, top
// first: one in the middle with changes waiting for Save must not lose
// them because only the top page was asked.
TestCase {
    id: testCase
    name: "StackLeave"
    width: 400
    height: 300
    visible: true
    when: windowShown

    // A page that asks before it goes, through a child like the pages'
    // EditSessionHost. answer: "yes" lets it go at once, "no" keeps it
    // (Cancel), "later" holds the leave until release() (a save running).
    Component {
        id: askingPage
        Item {
            property alias host: host
            property string answer: "yes"
            Item {
                id: host
                property int asked: 0
                property var held: null
                function requestLeave(leaveFn) {
                    asked++;
                    if (parent.answer === "yes") {
                        leaveFn();
                    } else if (parent.answer === "later") {
                        held = leaveFn;
                    }
                }
                function release() {
                    const fn = held;
                    held = null;
                    fn();
                }
            }
        }
    }
    // A page with requestLeave() of its own (MetadataBackupPage).
    Component {
        id: selfAskingPage
        Item {
            property int asked: 0
            function requestLeave(leaveFn) {
                asked++;
                leaveFn();
            }
        }
    }
    Component {
        id: plainPage
        Item {}
    }
    Component {
        id: stackComponent
        StackView {
            anchors.fill: parent
            // No transitions: the test reads the stack right after a pop.
            popEnter: null; popExit: null; pushEnter: null; pushExit: null
        }
    }

    function makeStack(pages) {
        const stack = createTemporaryObject(stackComponent, testCase);
        const items = pages.map(component => component.createObject(stack));
        for (const item of items) {
            stack.push(item, {}, StackView.Immediate);
        }
        return {stack: stack, items: items};
    }

    function test_asksEveryPageOverTheTarget() {
        const t = makeStack([plainPage, askingPage, askingPage, askingPage]);
        const [browse, a, b, c] = t.items;
        let shown = 0;
        StackLeave.leaveDownTo(t.stack, browse, () => shown++);
        compare(c.host.asked, 1, "the top page is asked");
        compare(b.host.asked, 1, "a page in the middle is asked too");
        compare(a.host.asked, 1, "and the one just over the target");
        compare(t.stack.currentItem, browse);
        compare(shown, 1);
    }

    function test_noInTheMiddleStopsThere() {
        const t = makeStack([plainPage, askingPage, askingPage, askingPage]);
        const [browse, a, b, c] = t.items;
        b.answer = "no";
        let shown = 0;
        StackLeave.leaveDownTo(t.stack, browse, () => shown++);
        compare(c.host.asked, 1);
        compare(b.host.asked, 1);
        compare(a.host.asked, 0, "nothing below the page that said no is asked");
        compare(t.stack.currentItem, b, "left on the page that said no, as its Back would");
        compare(shown, 0, "the details are not shown");
    }

    function test_waitsForAPageThatIsWriting() {
        const t = makeStack([plainPage, askingPage, askingPage]);
        const [browse, a, b] = t.items;
        b.answer = "later";
        let shown = 0;
        StackLeave.leaveDownTo(t.stack, browse, () => shown++);
        compare(a.host.asked, 0, "the next page waits for the top one");
        compare(shown, 0);
        b.host.release();
        compare(a.host.asked, 1);
        compare(t.stack.currentItem, browse);
        compare(shown, 1);
    }

    function test_pagesWithoutAHostAndPagesThatAskThemselves() {
        const t = makeStack([plainPage, selfAskingPage, plainPage]);
        const [browse, own] = t.items;
        let shown = 0;
        StackLeave.leaveDownTo(t.stack, browse, () => shown++);
        compare(own.asked, 1, "a page's own requestLeave() is asked");
        compare(t.stack.currentItem, browse);
        compare(shown, 1);
    }

    function test_targetOnTopShowsAtOnce() {
        const t = makeStack([plainPage, askingPage]);
        const [first, top] = t.items;
        let shown = 0;
        StackLeave.leaveDownTo(t.stack, top, () => shown++);
        compare(top.host.asked, 0, "the target itself is not asked");
        compare(shown, 1);
    }

    function test_targetGoneMeanwhileDoesNothing() {
        const t = makeStack([plainPage, askingPage, askingPage]);
        const [browse, a, b] = t.items;
        b.answer = "later";
        let shown = 0;
        StackLeave.leaveDownTo(t.stack, a, () => shown++);
        // Home pressed meanwhile: the target leaves the stack.
        t.stack.pop(null, StackView.Immediate);
        b.host.release();
        compare(shown, 0, "nothing shown on a page no longer there");
        compare(t.stack.currentItem, browse);
    }
}
