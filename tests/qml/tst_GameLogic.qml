// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import "../../src/gui/qml/game/GameLogic.js" as Logic
import "../../src/gui/qml/game/GameLevels.js" as Levels

// The rules of the game, without any drawing.
TestCase {
    name: "GameLogic"

    readonly property var idle: ({ ax: 0, ay: 0, fire: false })

    function fresh(level) {
        return Logic.newState(level === undefined ? 0 : level, 0, Logic.startAir);
    }

    function clearField(s) {
        s.enemies = [];
        s.items = [];
        s.powerups = [];
    }

    function test_pearlPickupScores() {
        const s = fresh();
        clearField(s);
        s.items = [{ x: s.fish.x + 10, y: s.fish.y + 4, got: false }];
        const events = Logic.step(s, idle);
        verify(events.indexOf("pearl") >= 0);
        compare(s.pearls, 1);
    }

    function test_hitCostsAirAndGivesGrace() {
        const s = fresh();
        clearField(s);
        s.enemies = [Logic.makeEnemy({ type: "jelly", x: s.fish.x + 10, y: s.fish.y + 4 }, 0)];
        const air = s.air;
        const events = Logic.step(s, idle);
        verify(events.indexOf("hit") >= 0);
        compare(s.air, air - 1);
        verify(s.hurt > 0);
    }

    function test_shieldBlocksTheHit() {
        const s = fresh();
        clearField(s);
        s.timers.shield = 100;
        s.enemies = [Logic.makeEnemy({ type: "jelly", x: s.fish.x + 10, y: s.fish.y + 4 }, 0)];
        const air = s.air;
        const events = Logic.step(s, idle);
        compare(events.indexOf("hit"), -1);
        compare(s.air, air);
    }

    function test_bubbleKillsAnEnemy() {
        const s = fresh();
        clearField(s);
        const enemy = Logic.makeEnemy({ type: "jelly", x: s.fish.x + 80, y: s.fish.y + 4 }, 0);
        s.enemies = [enemy];
        // The jelly bobs up and down, so keep firing until a bubble meets it.
        const first = Logic.step(s, { ax: 0, ay: 0, fire: true });
        verify(first.indexOf("shoot") >= 0);
        let popped = false;
        for (let i = 0; i < 120 && !popped; ++i) {
            popped = Logic.step(s, { ax: 0, ay: 0, fire: true }).indexOf("pop") >= 0;
        }
        verify(popped, "bubble never popped the jelly");
        verify(enemy.dead);
    }

    function test_powerupStartsATimer() {
        const s = fresh();
        clearField(s);
        s.powerups = [{ type: "shield", x: s.fish.x + 10, y: s.fish.y + 4, got: false }];
        const events = Logic.step(s, idle);
        verify(events.indexOf("powerup") >= 0);
        verify(s.timers.shield > 0);
        verify(Logic.activeTimers(s).length === 1);
    }

    function test_levelEndAndGameOver() {
        const s = fresh();
        clearField(s);
        s.fish.x = s.level.length - 10;
        s.cam = s.level.length - Levels.width;
        let ended = false;
        for (let i = 0; i < 60 && !ended; ++i) {
            ended = Logic.step(s, { ax: 1, ay: 0, fire: false }).indexOf("levelend") >= 0;
        }
        verify(ended, "no levelend event at the end of the level");
        compare(s.status, "levelend");

        const d = fresh();
        clearField(d);
        d.air = 1;
        d.enemies = [Logic.makeEnemy({ type: "jelly", x: d.fish.x + 10, y: d.fish.y + 4 }, 0)];
        const events = Logic.step(d, idle);
        verify(events.indexOf("gameover") >= 0);
        compare(d.status, "over");
    }
}
