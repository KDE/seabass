// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtTest
import SeabassGui

// The end of a page next to the player bar. Main.qml stacks the pages and
// the bar in one ColumnLayout, so a page ends where the bar starts; this
// shell is built the same way (FadeStackView over a bar-high item). Every
// scrolling page keeps a small fixed cushion (Theme.pageEndCushion) under
// its last item, so scrolled to the end, that item sits clear of the bar,
// and a page that fits does not scroll for it. The cushion has nothing to
// do with the bar's height: the bar never lies over a page.
TestCase {
    id: testCase
    name: "PageEndCushion"
    width: 600
    height: 480
    visible: true
    when: windowShown

    readonly property real barHeight: 80

    Component {
        id: shellComponent
        Item {
            anchors.fill: parent
            property alias stack: stack
            property alias bar: bar
            ColumnLayout {
                anchors.fill: parent
                spacing: 0
                FadeStackView {
                    id: stack
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                }
                Rectangle {
                    id: bar
                    Layout.fillWidth: true
                    implicitHeight: testCase.barHeight
                    color: "#222"
                }
            }
        }
    }

    // A form page: rows, then the Save button last.
    Component {
        id: formPage
        Page {
            property int rows: 20
            property alias scroll: scroll
            property alias saveButton: save
            PageScrollView {
                id: scroll
                anchors.fill: parent
                contentHeight: column.implicitHeight
                Column {
                    id: column
                    width: parent ? parent.width : 0
                    Repeater {
                        model: rows
                        Rectangle { width: 100; height: 40; color: "#333" }
                    }
                    Button { id: save; text: "Save" }
                }
            }
        }
    }

    // A page whose content is exactly as high as the page: it fits, but not with the cushion added to it.
    // The running restore's dialog is one (its scroller is as high as its body).
    Component {
        id: exactPage
        Page {
            property alias scroll: scroll
            PageScrollView {
                id: scroll
                anchors.fill: parent
                contentHeight: height
                Item { width: 100; height: 10 }
            }
        }
    }

    Component {
        id: listPage
        Page {
            property alias list: list
            TabListView {
                id: list
                anchors.fill: parent
                model: 50
                delegate: Rectangle { width: 100; height: 30; color: "#333" }
            }
        }
    }

    function makeShell(page, properties) {
        const shell = createTemporaryObject(shellComponent, testCase);
        const item = shell.stack.push(page, properties || {}, StackView.Immediate);
        waitForPolish(shell.stack);
        waitForRendering(shell);
        return {shell: shell, page: item};
    }

    function scrollToEnd(view) {
        view.contentY = view.contentHeight + view.bottomMargin - view.height + view.originY;
        waitForRendering(view);
    }

    // The page ends where the bar starts, as in Main.qml.
    function test_thePageEndsWhereTheBarStarts() {
        const t = makeShell(formPage);
        const pageBottom = t.page.mapToItem(t.shell, 0, t.page.height).y;
        compare(pageBottom, t.shell.bar.y);
    }

    function test_theLastButtonOfALongFormEndsClearOfTheBar() {
        const t = makeShell(formPage);
        verify(t.page.scroll.interactive, "the form is longer than the page");
        verify(t.page.scroll.ScrollBar.vertical.visible, "and shows its scroll bar");
        scrollToEnd(t.page.scroll);
        const saveBottom = t.page.saveButton.mapToItem(t.shell, 0, t.page.saveButton.height).y;
        verify(t.shell.bar.y - saveBottom > 0, "Save does not end flush on the bar: " + saveBottom + " vs " + t.shell.bar.y);
        compare(t.shell.bar.y - saveBottom, Theme.pageEndCushion,
                "Save ends the cushion above the bar: " + saveBottom + " vs " + t.shell.bar.y);
    }

    function test_theLastRowOfAListEndsClearOfTheBar() {
        const t = makeShell(listPage);
        const list = t.page.list;
        list.positionViewAtEnd();
        list.forceLayout();
        tryVerify(() => list.itemAtIndex(49) !== null, 2000, "the last row is made");
        scrollToEnd(list);
        const row = list.itemAtIndex(49);
        const rowBottom = row.mapToItem(t.shell, 0, row.height).y;
        verify(t.shell.bar.y - rowBottom > 0, "the last row does not end flush on the bar: " + rowBottom + " vs " + t.shell.bar.y);
        compare(t.shell.bar.y - rowBottom, Theme.pageEndCushion,
                "the last row ends the cushion above the bar: " + rowBottom + " vs " + t.shell.bar.y);
    }

    // A page that fits does not scroll, bar or no bar: the cushion is
    // not a bar's height of blank room.
    function test_aPageThatFitsDoesNotScroll() {
        // Nearly full: it fits with the cushion, not with a bar's height.
        const t = makeShell(formPage, {rows: 8});
        verify(t.page.scroll.contentHeight + Theme.pageEndCushion < t.page.scroll.height, "eight rows fit");
        verify(t.page.scroll.contentHeight + testCase.barHeight > t.page.scroll.height,
               "but not with a bar's height under them");
        verify(!t.page.scroll.interactive, "nothing to scroll with the bar shown");
        // And no scroll bar either: the cushion is margin, not content, and a bar sized by it would show on
        // every page that fits (the running restore's short dialog among them).
        verify(!t.page.scroll.ScrollBar.vertical.visible, "a page that fits shows no scroll bar");
        t.shell.bar.visible = false;
        waitForPolish(t.shell.stack);
        verify(!t.page.scroll.interactive, "nor with it hidden");
        compare(t.page.scroll.bottomMargin, Theme.pageEndCushion, "the cushion does not follow the bar");
    }

    // The cushion is margin, not content: a page that fits exactly neither scrolls nor shows a scroll bar
    // for it (the bar's size counts the margin, so it has to be asked for only where there is scrolling).
    function test_aPageThatFitsExactlyShowsNoScrollBar() {
        const t = makeShell(exactPage);
        const scroll = t.page.scroll;
        verify(scroll.height > 0);
        compare(scroll.contentHeight, scroll.height);
        verify(!scroll.interactive, "it does not scroll");
        verify(!scroll.ScrollBar.vertical.visible, "and shows no scroll bar: size " + scroll.ScrollBar.vertical.size);
    }

    // The cushion is small: it is room to breathe, not a bar's height.
    function test_theCushionIsSmall() {
        verify(Theme.pageEndCushion > 0);
        verify(Theme.pageEndCushion < testCase.barHeight / 2);
    }
}
