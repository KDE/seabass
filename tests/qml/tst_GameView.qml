// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui
import "../../src/gui/qml/game/GameLogic.js" as Logic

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

    // The death plays out on screen before the game is over, and cannot be
    // paused into a save with no air.
    function test_deathPlaysBeforeGameOver() {
        failOnWarning(/.*/);
        const view = makeView(scratch + "-death");
        keyClick(Qt.Key_Return);
        compare(view.mode, "playing");
        const g = view.game;
        g.hurt = 0;
        g.timers.shield = 0;
        g.air = 1;
        Logic.hurtFish(g, []);
        compare(g.status, "over");
        compare(view.mode, "playing");
        keyClick(Qt.Key_P);
        compare(view.mode, "playing", "paused while dying");
        let frames = 0;
        while (view.mode === "playing" && frames < 600) {
            view.tick();
            wait(0);
            ++frames;
        }
        verify(frames > 120, "game over after only " + frames + " frames");
        verify(view.mode === "over" || view.mode === "entry", "mode " + view.mode);
    }

    // Typing the secret word in time gives unlimited lives; the letters
    // still steer the fish (S and A are movement keys).
    function typeWord(word) {
        for (const c of word) {
            keyClick(c.toUpperCase().charCodeAt(0), Qt.NoModifier, 0, c);
        }
    }

    function test_secretWordGivesUnlimitedLives() {
        const view = makeView(scratch + "-cheat");
        keyClick(Qt.Key_Return);
        compare(view.mode, "playing");
        compare(view.cheat, false);
        typeWord("sebas");
        compare(view.cheat, true);
        compare(view.game.cheat, true);
        verify(view.game.popups.some(p => p.text === "Unlimited lives!"));
        const g = view.game;
        g.hurt = 0;
        g.timers.shield = 0;
        g.air = 1;
        Logic.hurtFish(g, []);
        compare(g.status, "playing", "died with unlimited lives");
        verify(g.air >= 1);
    }

    function test_secretWordTypedTooSlowlyDoesNothing() {
        const view = makeView(scratch + "-slow");
        keyClick(Qt.Key_Return);
        typeWord("seb");
        view.ticks += 151;
        typeWord("as");
        compare(view.cheat, false);
        compare(view.game.cheat, false);
    }

    function test_secretWordNeedsTheRightOrder() {
        const view = makeView(scratch + "-order");
        keyClick(Qt.Key_Return);
        typeWord("sebsa");
        compare(view.cheat, false);
        typeWord("sebas");
        compare(view.cheat, true);
    }

    // F toggles fullscreen on the window; Escape then leaves it and does
    // nothing else. The window may refuse (offscreen platforms), so the
    // routing is checked through the state the view reports.
    function test_fullScreenKey() {
        const view = makeView(scratch + "-fs");
        const w = testCase.Window.window;
        verify(w);
        const before = w.visibility;
        keyClick(Qt.Key_Return);
        compare(view.mode, "playing");
        keyClick(Qt.Key_F);
        tryCompare(w, "visibility", Window.FullScreen);
        compare(view.mode, "playing");
        keyClick(Qt.Key_Escape);
        tryCompare(w, "visibility", before);
        compare(view.mode, "playing", "Escape paused instead of leaving fullscreen");
        keyClick(Qt.Key_F);
        tryCompare(w, "visibility", Window.FullScreen);
        keyClick(Qt.Key_F);
        tryCompare(w, "visibility", before);
    }

    function test_fullScreenKeyIsIgnoredInNameEntry() {
        const view = makeView(scratch + "-fsentry");
        const w = testCase.Window.window;
        const before = w.visibility;
        view.mode = "entry";
        keyClick(Qt.Key_F);
        wait(50);
        compare(w.visibility, before);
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
        compare(view.game.air, 4);
        compare(view.game.difficulty, "hard");
    }

    function test_highScoresShowTheDifficulty() {
        const view = makeView(scratch + "-f");
        view.gameStore.difficulty = "hard";
        view.gameStore.submitScore("ABC", 100);
        compare(view.gameStore.highScores[0].difficulty, "hard");
        compare(view.difficultyLabel("hard"), qsTr("Hard"));
    }

    function test_questionMarkShowsHelp() {
        const view = makeView(scratch + "-g");
        keyClick(Qt.Key_Question, Qt.ShiftModifier);
        compare(view.mode, "help");
        keyClick(Qt.Key_Escape);
        compare(view.mode, "title");
        view.selected = view.menuItems.findIndex(item => item.id === "new");
        keyClick(Qt.Key_Return);
        compare(view.mode, "playing");
        keyClick(Qt.Key_Question, Qt.ShiftModifier);
        compare(view.mode, "help");
        compare(view.previousMode, "paused", "a running game must pause under the help");
        keyClick(Qt.Key_Return);
        compare(view.mode, "paused");
        keyClick(Qt.Key_P);
        compare(view.mode, "playing");
    }

    // The joystick drives the same menus as the keys (the controller itself
    // is tested in game_controller_test).
    function test_padNavigatesAndPlays() {
        const view = makeView(scratch + "-pad");
        view.padPressed("down");
        compare(view.selected, 1);
        view.padPressed("up");
        compare(view.selected, 0);
        view.padPressed("choose");
        compare(view.mode, "playing");
        view.padPressed("pause");
        compare(view.mode, "paused");
        view.padPressed("help");
        compare(view.mode, "help");
        view.padPressed("choose");
        compare(view.mode, "paused");
        view.padPressed("back");
        compare(view.mode, "title");
    }

    function test_padEntersAName() {
        const view = makeView(scratch + "-padname");
        view.finalScore = 500;
        view.mode = "entry";
        view.padPressed("up");
        view.padPressed("up");
        view.padPressed("right");
        view.padPressed("down");
        view.padPressed("choose");
        compare(view.mode, "scores");
        compare(view.gameStore.highScores[0].name, "BA");
    }
}
