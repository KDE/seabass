// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The player bar must never hide the end of a page. Main.qml sets
// PlayerBarSpace.height to the bar's height while it is shown; every
// page's scrolling view keeps that much room under its last item, so
// scrolled to the end, the last item (a Save button, say) sits above the
// bar. Here the bar's height is set directly, as Main.qml would.
TestCase {
    id: testCase
    name: "PlayerBarSpace"
    width: 600
    height: 400
    visible: true
    when: windowShown

    readonly property real barHeight: 80

    Component {
        id: formComponent
        PageScrollView {
            property alias saveButton: save
            Column {
                width: parent ? parent.width : 0
                Repeater {
                    model: 20
                    Rectangle { width: 100; height: 40; color: "#222" }
                }
                Button { id: save; text: "Save" }
            }
        }
    }

    Component {
        id: listComponent
        TabListView {
            model: 50
            delegate: Rectangle { width: 100; height: 30; color: "#333" }
        }
    }

    Component {
        id: aboutComponent
        AboutPage {}
    }

    function cleanup() {
        PlayerBarSpace.height = 0;
    }

    // How far the item's bottom edge sits from the view's top, scrolled
    // to the very end.
    function bottomAtEnd(view, item) {
        view.contentY = view.contentHeight + view.bottomMargin - view.height + view.originY;
        waitForRendering(view);
        return item.mapToItem(view, 0, 0).y + item.height;
    }

    function test_theLastButtonOfAFormScrollsAboveTheBar() {
        PlayerBarSpace.height = testCase.barHeight;
        const form = createTemporaryObject(formComponent, testCase, {width: 600, height: 400});
        verify(form !== null);
        tryVerify(() => form.contentHeight > form.height, 2000, "the form is longer than its view");
        const bottom = bottomAtEnd(form, form.saveButton);
        verify(bottom <= form.height - testCase.barHeight,
               "Save ends at " + bottom + ", the bar starts at " + (form.height - testCase.barHeight));
    }

    function test_theLastRowOfAListScrollsAboveTheBar() {
        PlayerBarSpace.height = testCase.barHeight;
        const list = createTemporaryObject(listComponent, testCase, {width: 600, height: 400});
        verify(list !== null);
        list.positionViewAtEnd();
        list.forceLayout();
        tryVerify(() => list.itemAtIndex(49) !== null, 2000, "the last row is made");
        const bottom = bottomAtEnd(list, list.itemAtIndex(49));
        verify(bottom <= list.height - testCase.barHeight,
               "the last row ends at " + bottom + ", the bar starts at " + (list.height - testCase.barHeight));
    }

    // A page that fits without the bar but not with it can still be
    // scrolled: otherwise its end would be stuck under the bar.
    function test_aPageThatOnlyFitsWithoutTheBarScrolls() {
        const form = createTemporaryObject(formComponent, testCase, {width: 600});
        verify(form !== null);
        tryVerify(() => form.contentHeight > 0, 2000);
        form.height = form.contentHeight + 10;
        verify(!form.interactive, "it fits with no bar");
        PlayerBarSpace.height = testCase.barHeight;
        verify(form.interactive, "with the bar shown, there is something to scroll");
    }

    // A real page with its own Flickable keeps the room too.
    function test_theAboutPageKeepsRoomForTheBar() {
        PlayerBarSpace.height = testCase.barHeight;
        const page = createTemporaryObject(aboutComponent, testCase,
            {width: 600, height: 400, updateChecker: {currentVersion: "1.0", currentChannel: "dev", currentCommit: ""}});
        verify(page !== null);
        const scroll = findChild(page, "aboutScroll");
        compare(scroll.bottomMargin, testCase.barHeight);
        PlayerBarSpace.height = 0;
        compare(scroll.bottomMargin, 0, "no room kept while no bar is shown");
    }
}
