// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui
import "../../src/gui/qml/game/GameLogic.js" as Logic
import "../../src/gui/qml/game/GameEnding.js" as Ending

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

    // Stands in for WaitingJob: state 0 running, 1 done, 2 failed.
    Component {
        id: jobComponent
        QtObject {
            property string title: "Backup"
            property real progress: -1
            property int state: 0
            property string message: ""
        }
    }

    Component {
        id: padComponent
        GameController {}
    }

    SignalSpy {
        id: exitSpy
        signalName: "exitRequested"
    }

    function makeJobView(dir, job) {
        const view = createTemporaryObject(viewComponent, testCase, { dataDirectory: dir, job: job });
        verify(view !== null);
        view.forceActiveFocus();
        exitSpy.target = view;
        exitSpy.clear();
        return view;
    }

    // Counts pixels near the boat's hull colour in the top strip of the frame.
    function boatPixels(view) {
        view.tick();
        wait(50);
        const img = grabImage(view);
        verify(img !== null, "could not grab the view");
        const scale = view.pixelScale;
        let n = 0;
        for (let y = 0; y < 14 * scale; ++y) {
            for (let x = 0; x < img.width; ++x) {
                if (Math.abs(img.red(x, y) - 0x8a) < 4 && Math.abs(img.green(x, y) - 0x6a) < 4
                    && Math.abs(img.blue(x, y) - 0x3a) < 4) {
                    ++n;
                }
            }
        }
        return n;
    }

    function makeView(dir) {
        const view = createTemporaryObject(viewComponent, testCase, { dataDirectory: dir });
        verify(view !== null);
        view.forceActiveFocus();
        return view;
    }

    function init() {
        // In the test's own folder, which goes with the fixture.
        const dir = stickFixture.scratchDirectory();
        verify(dir.length > 0, "a scratch folder");
        scratch = dir + "/game";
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

    // The world slides by screen pixels: every painted frame sits within one
    // screen pixel of where the fractional camera puts it, so a steady camera
    // moves the picture in even steps and not in jumps of a whole pixel scale.
    function test_scrollingMovesByScreenPixels() {
        const view = makeView(scratch + "-smooth");
        keyClick(Qt.Key_Return);
        compare(view.mode, "playing");
        view.paintLog = [];
        view.recordPaints = true;
        view.held = { left: false, right: true, up: false, down: false, fire: false, harpoon: false };
        let moved = false;
        for (let i = 0; i < 120; ++i) {
            const before = view.paintCount;
            view.tick();
            tryVerify(function () { return view.paintCount > before; }, 2000);
        }
        view.recordPaints = false;
        view.held = { left: false, right: false, up: false, down: false, fire: false, harpoon: false };
        const log = view.paintLog;
        verify(log.length >= 100, "too few painted frames: " + log.length);
        const scale = view.pixelScale;
        let shifted = 0;
        for (let i = 0; i < log.length; ++i) {
            const want = -log[i].cam * scale;
            verify(Math.abs(log[i].x - want) <= 1, "frame " + i + " is at " + log[i].x + ", camera says " + want);
            if (log[i].shift !== 0) {
                shifted += 1;
            }
            if (i > 0 && log[i].cam !== log[0].cam) {
                moved = true;
            }
        }
        verify(moved, "the camera never moved");
        verify(shifted > 0, "the canvas never slid by a fraction of a pixel");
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
        // The view's own count: its animation ticks too while this waits,
        // the more often the slower the machine draws.
        const before = view.ticks;
        while (view.mode === "playing" && view.ticks - before < 600) {
            view.tick();
            wait(0);
        }
        const frames = view.ticks - before;
        verify(frames > 120, "game over after only " + frames + " frames");
        verify(view.mode === "over" || view.mode === "entry", "mode " + view.mode);
    }

    // Plays a little on level 2, pauses and leaves for the title: that
    // suspends the game. Returns the view, sitting on the title.
    function suspendOnLevelTwo(dir) {
        const view = makeView(dir);
        view.gameStore.saveProgress(1, 5, 40, ["shallows", "kelp"]);
        view.chooseMenu("continue");
        compare(view.mode, "playing");
        compare(view.game.levelIndex, 1);
        view.game.score = 4321;
        view.game.fish.x = 700;
        view.game.fish.y = 123;
        keyClick(Qt.Key_P);
        compare(view.mode, "paused");
        keyClick(Qt.Key_Escape);
        compare(view.mode, "title");
        return view;
    }

    function test_leavingMidLevelSuspendsAndTheTitleOffersIt() {
        const view = suspendOnLevelTwo(scratch + "-susp");
        verify(view.gameStore.hasSuspended, "nothing was suspended");
        compare(view.menuItems[0].id, "resume");
        compare(view.menuItems[0].label, "Continue where you left off");
        compare(view.menuItems[1].id, "continue");
        compare(view.selected, 0);
    }

    function test_returnResumesPausedWhereTheFishWas() {
        const view = suspendOnLevelTwo(scratch + "-resume");
        keyClick(Qt.Key_Return);
        compare(view.mode, "paused");
        compare(view.game.levelIndex, 1);
        compare(view.game.score, 4321);
        compare(view.game.fish.x, 700);
        compare(view.game.fish.y, 123);
        compare(view.game.status, "playing");
        // It is single use.
        compare(view.gameStore.hasSuspended, false);
        keyClick(Qt.Key_P);
        compare(view.mode, "playing");
    }

    function test_theJoystickResumesTheSuspendedGame() {
        const view = suspendOnLevelTwo(scratch + "-padresume");
        view.padPressed("down");
        view.padPressed("up");
        compare(view.selected, 0);
        view.padPressed("choose");
        compare(view.mode, "paused");
        compare(view.game.score, 4321);
        view.padPressed("pause");
        compare(view.mode, "playing");
    }

    function test_aNewGameDiscardsTheSuspendedOne() {
        const view = suspendOnLevelTwo(scratch + "-newgame");
        view.chooseMenu("new");
        compare(view.mode, "playing");
        compare(view.game.levelIndex, 0);
        compare(view.gameStore.hasSuspended, false);
    }

    function test_dyingDiscardsTheSuspendedGame() {
        failOnWarning(/.*/);
        const view = suspendOnLevelTwo(scratch + "-die");
        keyClick(Qt.Key_Return);
        compare(view.mode, "paused");
        keyClick(Qt.Key_P);
        compare(view.mode, "playing");
        // Pausing writes a suspend again; the death must remove it.
        keyClick(Qt.Key_P);
        compare(view.mode, "paused");
        verify(view.gameStore.hasSuspended);
        keyClick(Qt.Key_P);
        compare(view.mode, "playing");
        const g = view.game;
        g.hurt = 0;
        g.timers.shield = 0;
        g.air = 1;
        Logic.hurtFish(g, []);
        compare(g.status, "over");
        view.tick();
        compare(view.gameStore.hasSuspended, false, "a dead game stayed suspended");
        view.destroy();
    }

    function test_nothingIsSuspendedFromTheTitleOrAfterGameOver() {
        const view = makeView(scratch + "-none");
        view.saveNow();
        compare(view.gameStore.hasSuspended, false);
        view.chooseMenu("new");
        view.game.status = "over";
        view.saveNow();
        compare(view.gameStore.hasSuspended, false);
    }

    function test_aDamagedSuspendFallsBackToTheTitle() {
        const view = suspendOnLevelTwo(scratch + "-damaged");
        // Break the saved state behind the store's back: the version is unknown.
        const json = view.gameStore.takeSuspended();
        const saved = JSON.parse(json);
        saved.version = 99;
        view.gameStore.suspendGame(JSON.stringify(saved));
        verify(view.gameStore.hasSuspended);
        keyClick(Qt.Key_Return);
        compare(view.mode, "title");
        compare(view.gameStore.hasSuspended, false);
    }

    // Typing the secret word in time gives unlimited lives; the letters
    // still steer the fish (S and A are movement keys).
    function typeWord(word) {
        for (const c of word) {
            keyClick(c.toUpperCase().charCodeAt(0), Qt.NoModifier, 0, c);
        }
    }

    function test_secretWordOpensTheCheatScreen() {
        const view = makeView(scratch + "-cheat");
        keyClick(Qt.Key_Return);
        compare(view.mode, "playing");
        compare(view.cheat, false);
        typeWord("sebas");
        compare(view.mode, "cheats");
        compare(view.cheat, false, "nothing is ticked yet");
        // Escape closes it and the game goes on.
        keyClick(Qt.Key_Escape);
        compare(view.mode, "playing");
    }

    function test_unlimitedLivesCanBeTicked() {
        const view = makeView(scratch + "-cheatlives");
        keyClick(Qt.Key_Return);
        typeWord("sebas");
        keyClick(Qt.Key_Return);
        compare(view.cheat, true);
        compare(view.game.cheat, true);
        keyClick(Qt.Key_Escape);
        const g = view.game;
        g.hurt = 0;
        g.timers.shield = 0;
        g.air = 1;
        Logic.hurtFish(g, []);
        compare(g.status, "playing", "died with unlimited lives");
        verify(g.air >= 1);
    }

    function test_severalOptionsAndTheirEffects() {
        const view = makeView(scratch + "-cheatmany");
        keyClick(Qt.Key_Return);
        typeWord("sebas");
        keyClick(Qt.Key_Down);
        keyClick(Qt.Key_Return);  // speed
        keyClick(Qt.Key_Down);
        keyClick(Qt.Key_Down);
        keyClick(Qt.Key_Return);  // shield
        keyClick(Qt.Key_Down);
        keyClick(Qt.Key_Return);  // magnet
        compare(view.cheatOptions.lives, false);
        compare(view.cheatOptions.speed, true);
        compare(view.cheatOptions.harpoons, false);
        compare(view.cheatOptions.shield, true);
        compare(view.cheatOptions.magnet, true);
        keyClick(Qt.Key_Escape);
        compare(view.mode, "playing");
        const g = view.game;
        compare(g.cheats.speed, true);
        compare(g.cheat, false);
        for (let i = 0; i < 40; i++) {
            Logic.step(g, { left: false, right: false, up: false, down: false, fire: false });
        }
        verify(g.timers.fin > 0 && g.timers.shield > 0 && g.timers.magnet > 0, "an endless power-up ran out");
        // Unticking one takes it back.
        typeWord("sebas");
        keyClick(Qt.Key_Down);
        keyClick(Qt.Key_Return);
        compare(view.cheatOptions.speed, false);
        compare(view.game.cheats.speed, false);
    }

    function test_endlessHarpoonsNeverRunOut() {
        const view = makeView(scratch + "-cheatharp");
        keyClick(Qt.Key_Return);
        typeWord("sebas");
        for (let i = 0; i < 2; i++) { keyClick(Qt.Key_Down); }
        keyClick(Qt.Key_Return);
        keyClick(Qt.Key_Escape);
        const g = view.game;
        g.harpoons = 0;
        for (let i = 0; i < 30; i++) {
            Logic.step(g, { left: false, right: false, up: false, down: false, fire: true });
        }
        verify(g.harpoons >= 1, "harpoons ran out");
    }

    function test_cheatsSurviveASuspend() {
        const view = makeView(scratch + "-cheatsave");
        keyClick(Qt.Key_Return);
        typeWord("sebas");
        keyClick(Qt.Key_Down);
        keyClick(Qt.Key_Return);
        keyClick(Qt.Key_Escape);
        keyClick(Qt.Key_P);
        compare(view.mode, "paused");
        const saved = JSON.parse(JSON.stringify(view.game));
        compare(saved.cheats.speed, true);
        verify(Logic.fitsState(Logic.newState(0, 0, 3, "normal"), saved));
    }

    function test_theCheatScreenWorksWithTheMouseAndPad() {
        const view = makeView(scratch + "-cheatmouse");
        keyClick(Qt.Key_Return);
        typeWord("sebas");
        const row = findChild(view, "cheat_magnet");
        verify(row, "no magnet row");
        mouseClick(row);
        compare(view.cheatOptions.magnet, true);
        view.padPressed("choose");
        compare(view.cheatOptions.magnet, false, "pad toggles the selected row");
        view.padPressed("back");
        compare(view.mode, "playing");
    }

    function test_aCheatedGameNeverEntersTheHighScores() {
        const view = makeView(scratch + "-cheatnoscore");
        keyClick(Qt.Key_Return);
        typeWord("sebas");
        keyClick(Qt.Key_Return);
        keyClick(Qt.Key_Escape);
        // Switch it off again: one cheat at any point is enough.
        typeWord("sebas");
        keyClick(Qt.Key_Return);
        keyClick(Qt.Key_Escape);
        compare(view.cheat, false);
        compare(view.cheated, true);
        const before = view.gameStore.highScores.length;
        view.game.score = 5000;
        view.finishGame();
        verify(view.gameStore.qualifies(5000), "the score would have qualified");
        compare(view.mode, "over");
        compare(view.gameStore.highScores.length, before);
        verify(view.endMessage.indexOf("Cheats were on") >= 0, view.endMessage);
    }

    function test_aCleanGameStillEntersTheHighScores() {
        const view = makeView(scratch + "-cleanscore");
        keyClick(Qt.Key_Return);
        compare(view.cheated, false);
        view.game.score = 5000;
        view.finishGame();
        compare(view.mode, "entry");
        view.submitName("Ann");
        compare(view.gameStore.highScores[0].name, "Ann");
        verify(view.endMessage.indexOf("Cheats") < 0);
    }

    function test_theCheatedFlagSurvivesASuspend() {
        const view = makeView(scratch + "-cheatedsave");
        keyClick(Qt.Key_Return);
        typeWord("sebas");
        keyClick(Qt.Key_Return);
        keyClick(Qt.Key_Escape);
        keyClick(Qt.Key_P);
        const saved = JSON.parse(JSON.stringify(view.game));
        compare(saved.cheated, true);
        verify(Logic.fitsState(Logic.newState(0, 0, 3, "normal"), saved));
    }

    function test_secretWordTypedTooSlowlyDoesNothing() {
        const view = makeView(scratch + "-slow");
        keyClick(Qt.Key_Return);
        typeWord("seb");
        view.ticks += 151;
        typeWord("as");
        compare(view.mode, "playing");
    }

    function test_secretWordNeedsTheRightOrder() {
        const view = makeView(scratch + "-order");
        keyClick(Qt.Key_Return);
        typeWord("sebsa");
        compare(view.mode, "playing");
        typeWord("sebas");
        compare(view.mode, "cheats");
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
        keyClick(Qt.Key_Escape);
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
        view.padPressed("back");
        compare(view.mode, "paused");
        view.padPressed("back");
        compare(view.mode, "title");
    }

    // Help has two pages: the controls, then the story.
    function test_helpHasTwoPages() {
        const view = makeView(scratch + "-helppages");
        keyClick(Qt.Key_Question, Qt.ShiftModifier);
        compare(view.mode, "help");
        compare(view.helpPage, 0);
        keyClick(Qt.Key_Right);
        compare(view.helpPage, 1);
        keyClick(Qt.Key_Left);
        compare(view.helpPage, 0);
        keyClick(Qt.Key_Return);
        compare(view.helpPage, 1, "Enter goes on to the story");
        keyClick(Qt.Key_Return);
        compare(view.mode, "title", "Enter on the last page closes");
        keyClick(Qt.Key_Question, Qt.ShiftModifier);
        compare(view.helpPage, 0, "help always opens on the controls");
        keyClick(Qt.Key_Escape);
        compare(view.mode, "title", "Escape closes from the first page");
        keyClick(Qt.Key_Question, Qt.ShiftModifier);
        keyClick(Qt.Key_Right);
        keyClick(Qt.Key_Escape);
        compare(view.mode, "title", "Escape closes from the second page");
        view.padPressed("help");
        view.padPressed("right");
        compare(view.helpPage, 1);
        view.padPressed("left");
        compare(view.helpPage, 0);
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

    function test_aBoatIsPaintedOnlyWithAJob() {
        const plain = makeView(scratch + "-noboat");
        keyClick(Qt.Key_Return);
        compare(plain.mode, "playing");
        compare(boatPixels(plain), 0, "a boat without a job");
        plain.destroy();

        const job = createTemporaryObject(jobComponent, testCase, { progress: 0.5 });
        const view = makeJobView(scratch + "-boat", job);
        keyClick(Qt.Key_Return);
        compare(view.mode, "playing");
        verify(boatPixels(view) > 20, "no boat on the water");
    }

    function test_theBoatMovesWithProgress() {
        const job = createTemporaryObject(jobComponent, testCase, { progress: 0.1 });
        const view = makeJobView(scratch + "-move", job);
        keyClick(Qt.Key_Return);
        const before = Logic.boatPos(view.game).x;
        job.progress = 0.9;
        const after = Logic.boatPos(view.game).x;
        verify(after > before + 100, "the boat did not follow the progress");
    }

    function test_aFailedJobPausesAtOnceAndEscapeLeaves() {
        const job = createTemporaryObject(jobComponent, testCase, { progress: 0.4 });
        const view = makeJobView(scratch + "-fail", job);
        keyClick(Qt.Key_Return);
        compare(view.mode, "playing");
        job.message = "The stick was removed";
        job.state = 2;
        compare(view.mode, "paused");
        compare(view.jobFailed, true);
        verify(view.gameStore.hasSave, "the failure did not save");
        compare(exitSpy.count, 0);
        keyClick(Qt.Key_Escape);
        compare(exitSpy.count, 1);
    }

    function test_aDoneJobOpensTheRingAndEscapeLeavesAndSaves() {
        const job = createTemporaryObject(jobComponent, testCase, { progress: 0.9 });
        const view = makeJobView(scratch + "-done", job);
        keyClick(Qt.Key_Return);
        job.progress = 1;
        job.state = 1;
        compare(view.mode, "playing", "done must not interrupt the game");
        view.tick();
        verify(view.game.job.ring !== null);
        compare(exitSpy.count, 0);
        keyClick(Qt.Key_Escape);
        compare(exitSpy.count, 1);
        verify(view.gameStore.hasSave);
    }

    function test_swimmingIntoTheRingLeaves() {
        const job = createTemporaryObject(jobComponent, testCase, { progress: 1, state: 1 });
        const view = makeJobView(scratch + "-ring", job);
        keyClick(Qt.Key_Return);
        view.tick();
        const ring = view.game.job.ring;
        verify(ring !== null);
        view.game.fish.x = ring.x + 4;
        view.game.fish.y = ring.y + 4;
        view.tick();
        compare(exitSpy.count, 1);
        verify(view.gameStore.hasSave);
    }

    function test_noJobMeansEscapeStillPauses() {
        const view = makeJobView(scratch + "-plain", null);
        keyClick(Qt.Key_Return);
        keyClick(Qt.Key_Escape);
        compare(view.mode, "paused");
        compare(exitSpy.count, 0);
    }

    // A hidden game does not run: the tick, the drawing and the controller
    // polling all hang on `shown`, and hiding pauses the game.
    function test_aHiddenGameStopsAndPauses() {
        const job = createTemporaryObject(jobComponent, testCase, { progress: 0.3 });
        const view = makeJobView(scratch + "-hidden", job);
        keyClick(Qt.Key_Return);
        compare(view.mode, "playing");
        verify(view.shown);
        view.visible = false;
        compare(view.shown, false);
        compare(view.mode, "paused");
        view.visible = true;
        verify(view.shown);
    }

    // A stick plugged in from outside presses fire on the title menu, which
    // chooses "New game". Returns the view's mode afterwards, or "" without
    // SDL3, where the game has no stick input at all.
    function fireFromAStick(dir, mode) {
        const probe = createTemporaryObject(padComponent, testCase);
        compare(probe.available, virtualStick.available);
        if (!virtualStick.available) {
            return "";
        }
        virtualStick.setSwitch(mode);
        try {
            const view = makeView(dir);
            compare(view.mode, "title");
            verify(view.shown);
            verify(virtualStick.attach(), "no virtual stick");
            wait(150);
            virtualStick.button(1, true);
            wait(150);
            virtualStick.button(1, false);
            wait(150);
            return view.mode;
        } finally {
            virtualStick.detach();
            virtualStick.setSwitch("virtual");
        }
    }

    // The suite's own sticks reach the game: what makes the next test mean
    // something.
    function test_aStickTheGameOpensStartsAGame() {
        const mode = fireFromAStick(scratch + "-ownstick", "virtual");
        if (virtualStick.available) {
            compare(mode, "playing");
        }
    }

    // A stick the game must not open (a real one plugged into the machine
    // running the tests, here a virtual one taken for real) moves nothing.
    function test_aStickTheGameMustNotOpenMovesNothing() {
        const mode = fireFromAStick(scratch + "-foreignstick", "virtual-counts-as-real");
        if (virtualStick.available) {
            compare(mode, "title");
        }
    }

    function test_aFailedDashCostsNoAirWithUnlimitedLives() {
        const view = makeView(scratch + "-endinglives");
        keyClick(Qt.Key_Return);
        compare(view.mode, "playing");
        view.cheatOptions = { lives: true, speed: false, harpoons: false, shield: false, magnet: false };
        view.game.levelIndex = 3;
        view.finishLevel();
        compare(view.mode, "ending");
        compare(view.ending.stage, "dash");
        for (let n = 1; n <= 2; ++n) {
            view.game.air = 1;
            view.ending.breath = 1;
            view.tick();
            view.tick();
            compare(view.mode, "ending", "an empty dash ended a run with unlimited lives");
            compare(view.ending.stage, "dash");
            compare(view.game.air, 1);
        }
    }

    function test_theEndingWalksFromTheDashToTheCredits() {
        const view = makeView(scratch + "-ending");
        keyClick(Qt.Key_Return);
        compare(view.mode, "playing");
        view.game.levelIndex = 3;
        view.finishLevel();
        compare(view.mode, "ending");
        compare(view.ending.stage, "dash");
        // Esc does nothing during the dash, and a fair failure restarts it.
        keyClick(Qt.Key_Escape);
        compare(view.mode, "ending");
        view.game.air = 3;
        view.ending.breath = 1;
        view.tick();
        view.tick();
        compare(view.ending.stage, "dash");
        compare(view.ending.retries, 1);
        compare(view.game.air, 2);
        // Out of air: the run is over instead.
        view.ending.breath = 1;
        view.game.air = 1;
        view.tick();
        verify(view.mode !== "ending", "an empty dash did not end the run");
        // A saved fish rides, counts the pearls, then Nemo and the credits.
        view.mode = "ending";
        view.ending = Ending.newEnding(5, 400, 4);
        Ending.setStage(view.ending, "ride");
        for (let i = 0; i < 40; ++i) { view.tick(); }
        keyClick(Qt.Key_Return);
        compare(view.ending.stage, "city");
        for (let i = 0; i < 400 && view.mode === "ending"; ++i) { view.tick(); }
        verify(view.mode === "entry" || view.mode === "won", "pearls were not counted: " + view.mode);
        compare(view.ending.stage, "city");
        if (view.mode === "entry") {
            view.mode = "won";
        }
        keyClick(Qt.Key_Return);
        compare(view.mode, "ending");
        compare(view.ending.stage, "nemo");
        for (let i = 0; i < 40; ++i) { view.tick(); }
        keyClick(Qt.Key_Return);
        compare(view.ending.stage, "credits");
        for (let i = 0; i < 40; ++i) { view.tick(); }
        keyClick(Qt.Key_Return);
        compare(view.mode, "scores");
        compare(view.ending, null);
    }
}
