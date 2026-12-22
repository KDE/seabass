// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// The game as a component, with a scratch data directory.
TestCase {
    id: testCase
    name: "GameView"
    width: 640
    height: 360
    visible: true
    when: windowShown

    property string scratch: ""

    Component {
        id: viewComponent
        GameView {
            anchors.fill: parent
        }
    }

    function makeView(dir) {
        const view = createTemporaryObject(viewComponent, testCase, { dataDirectory: dir });
        verify(view !== null);
        view.forceActiveFocus();
        return view;
    }

    function init() {
        scratch = "/tmp/seabass-game-view-" + Math.floor(Math.random() * 1e9);
    }

    function test_titleOffersContinueOnlyWithASave() {
        const view = makeView(scratch + "-a");
        compare(view.mode, "title");
        compare(view.gameStore.hasSave, false);
        compare(view.menuItems[0].id, "new");

        view.gameStore.saveProgress(1, 5, 4, ["shallows", "kelp"]);
        verify(view.gameStore.hasSave);
        compare(view.menuItems[0].id, "continue");
    }

    function test_enterStartsAGameAndPauseSaves() {
        const view = makeView(scratch + "-b");
        keyClick(Qt.Key_Return);
        compare(view.mode, "playing");
        keyClick(Qt.Key_P);
        compare(view.mode, "paused");
        verify(view.gameStore.hasSave, "pausing did not save");
    }

    function test_muteKeyToggles() {
        const view = makeView(scratch + "-c");
        const before = view.gameStore.muted;
        keyClick(Qt.Key_M);
        compare(view.gameStore.muted, !before);
        compare(view.gameAudio.muted, !before);
        keyClick(Qt.Key_M);
        compare(view.gameStore.muted, before);
        verify(findChild(view, "muteButton") !== null);
    }
}
