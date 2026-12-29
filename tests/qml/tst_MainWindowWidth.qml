// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// The main window is never narrower than its pages' controls need (#616).
TestCase {
    id: testCase
    name: "MainWindowWidth"
    width: 400
    height: 300
    visible: true
    when: windowShown

    function cleanup() {
        SystemFontMetrics.generalPointSizeOverride = 0;
    }

    function makeWindow(props) {
        const comp = Qt.createComponent("qrc:/qt/qml/SeabassGui/src/gui/qml/Main.qml");
        compare(comp.status, Component.Ready, comp.errorString());
        const win = createTemporaryObject(comp, null, props);
        verify(win !== null);
        waitForRendering(win.contentItem);
        return win;
    }

    // The screen's room: an offscreen one is 800 wide.
    function leastWidth(win) {
        const screen = win.contentItem.Screen;
        verify(screen.width > 0 && screen.desktopAvailableWidth > 0, "there is a screen");
        return Math.min(Theme.scaled(640), screen.width, screen.desktopAvailableWidth);
    }

    function test_itHasALeastWidth_data() {
        return [{tag: "normal font", points: 10}, {tag: "larger font", points: 14}];
    }
    function test_itHasALeastWidth(data) {
        SystemFontMetrics.generalPointSizeOverride = data.points;
        const win = makeWindow({});
        verify(leastWidth(win) >= 640, "the screen has room for it: " + leastWidth(win));
        compare(win.minimumWidth, leastWidth(win));
        verify(win.width >= win.minimumWidth, "and it opens no narrower: " + win.width);
    }

    // Started narrower, it is widened.
    function test_aNarrowerStartIsWidened() {
        const win = makeWindow({width: 400, height: 600});
        tryVerify(() => win.width >= win.minimumWidth, 3000, "widened to " + win.width + " of " + win.minimumWidth);
    }

    // The font can change while it is open.
    function test_itGrowsWithTheFont() {
        SystemFontMetrics.generalPointSizeOverride = 10;
        const win = makeWindow({width: 640, height: 600});
        const before = win.minimumWidth;
        SystemFontMetrics.generalPointSizeOverride = 14;
        tryVerify(() => win.minimumWidth === leastWidth(win) && win.minimumWidth > before, 3000,
                  "from " + before + " to " + win.minimumWidth);
        tryVerify(() => win.width >= win.minimumWidth, 3000, "and the window with it: " + win.width);
    }
}
