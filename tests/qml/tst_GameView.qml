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

    function test_settingsChangesTheDifficulty() {
        const view = makeView(scratch + "-d");
        const ids = view.menuItems.map(item => item.id);
        verify(ids.indexOf("settings") >= 0, "no Settings item");
        compare(view.gameStore.difficulty, "normal");
        view.selected = ids.indexOf("settings");
        keyClick(Qt.Key_Return);
        compare(view.mode, "settings");
        compare(view.selected, 1, "the current mode is not preselected");
        keyClick(Qt.Key_Down);
        keyClick(Qt.Key_Return);
        compare(view.gameStore.difficulty, "hard");
        keyClick(Qt.Key_Up);
        keyClick(Qt.Key_Up);
        keyClick(Qt.Key_Space);
        compare(view.gameStore.difficulty, "easy");
        keyClick(Qt.Key_Escape);
        compare(view.mode, "title");
        compare(view.menuItems[view.selected].id, "settings");
    }

    function test_newGameUsesTheDifficulty() {
        const view = makeView(scratch + "-e");
        view.gameStore.difficulty = "hard";
        view.selected = view.menuItems.findIndex(item => item.id === "new");
        keyClick(Qt.Key_Return);
        compare(view.mode, "playing");
        compare(view.game.air, 3);
        compare(view.game.difficulty, "hard");
    }

    function test_highScoresShowTheDifficulty() {
        const view = makeView(scratch + "-f");
        view.gameStore.difficulty = "hard";
        view.gameStore.submitScore("ABC", 100);
        compare(view.gameStore.highScores[0].difficulty, "hard");
        compare(view.difficultyLabel("hard"), qsTr("Hard"));
    }
}
