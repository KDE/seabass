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

    // ---- Difficulty -------------------------------------------------

    function game(difficulty) {
        const s = Logic.newState(0, 0, Logic.startAirFor(difficulty), difficulty);
        clearField(s);
        return s;
    }

    function jellyOnFish(s) {
        return Logic.makeEnemy({ type: "jelly", x: s.fish.x + 10, y: s.fish.y + 4 }, 0, s.difficulty);
    }

    function test_difficultyStartAir_data() {
        return [
            { tag: "easy", mode: "easy", air: 7 },
            { tag: "normal", mode: "normal", air: 5 },
            { tag: "hard", mode: "hard", air: 3 }
        ];
    }

    function test_difficultyStartAir(data) {
        compare(Logic.startAirFor(data.mode), data.air);
        compare(game(data.mode).air, data.air);
    }

    function test_difficultyMaxAir_data() {
        return [
            { tag: "easy", mode: "easy", max: 9 },
            { tag: "normal", mode: "normal", max: 9 },
            { tag: "hard", mode: "hard", max: 5 }
        ];
    }

    function test_difficultyMaxAir(data) {
        // A carried-in 9 is clamped to the mode's own ceiling.
        const s = Logic.newState(0, 0, 9, data.mode);
        compare(s.air, data.max);
        compare(s.carryAir, data.max);
        verify(s.air >= 1);
    }

    function test_difficultyUnknownIsNormal() {
        compare(Logic.normalizeDifficulty("brutal"), "normal");
        compare(Logic.normalizeDifficulty(undefined), "normal");
        compare(Logic.normalizeDifficulty("hard"), "hard");
        compare(Logic.newState(0, 0, 5, "brutal").difficulty, "normal");
        compare(Logic.newState(0, 0, 5).difficulty, "normal");
    }

    function test_difficultyHurtInvulnerability_data() {
        return [
            { tag: "easy", mode: "easy", ticks: 90 },
            { tag: "normal", mode: "normal", ticks: 60 },
            { tag: "hard", mode: "hard", ticks: 25 }
        ];
    }

    function test_difficultyHurtInvulnerability(data) {
        const s = game(data.mode);
        s.air = 4;
        s.enemies = [jellyOnFish(s)];
        const events = Logic.step(s, idle);
        verify(events.indexOf("hit") >= 0);
        compare(s.hurt, data.ticks);
        compare(s.air, 3);
    }

    function test_shieldedHurtStaysThirty_data() {
        return [{ tag: "easy", mode: "easy" }, { tag: "normal", mode: "normal" }, { tag: "hard", mode: "hard" }];
    }

    function test_shieldedHurtStaysThirty(data) {
        const s = game(data.mode);
        s.timers.shield = 100;
        s.enemies = [jellyOnFish(s)];
        Logic.step(s, idle);
        compare(s.hurt, 30);
    }

    function test_difficultyEnemyHealth_data() {
        return [
            { tag: "normal jelly", mode: "normal", type: "jelly", hp: 1 },
            { tag: "normal eel", mode: "normal", type: "eel", hp: 1 },
            { tag: "normal crab", mode: "normal", type: "crab", hp: 2 },
            { tag: "normal puffer", mode: "normal", type: "puffer", hp: 2 },
            { tag: "easy jelly", mode: "easy", type: "jelly", hp: 1 },
            { tag: "easy crab", mode: "easy", type: "crab", hp: 2 },
            { tag: "hard jelly", mode: "hard", type: "jelly", hp: 2 },
            { tag: "hard eel", mode: "hard", type: "eel", hp: 2 },
            { tag: "hard crab", mode: "hard", type: "crab", hp: 2 },
            { tag: "hard puffer", mode: "hard", type: "puffer", hp: 2 }
        ];
    }

    function test_difficultyEnemyHealth(data) {
        compare(Logic.makeEnemy({ type: data.type, x: 100, y: 50 }, 0, data.mode).hp, data.hp);
    }

    function test_hardJellyNeedsTwoBubbles() {
        const s = game("hard");
        // A jelly parked right in front of the mouth; hold it still.
        const enemy = Logic.makeEnemy({ type: "jelly", x: s.fish.x + 60, y: s.fish.y + 8 }, 0, "hard");
        s.enemies = [enemy];
        let hits = 0;
        for (let i = 0; i < 400 && !enemy.dead; ++i) {
            enemy.x = s.fish.x + 60;
            enemy.y = s.fish.y + 8;
            enemy.homeY = enemy.y;
            const before = enemy.hp;
            Logic.step(s, { ax: 0, ay: 0, fire: true });
            enemy.x = s.fish.x + 60;
            if (enemy.hp < before) {
                ++hits;
            }
            s.hurt = 99;
        }
        verify(enemy.dead, "the jelly never died");
        compare(hits, 2);
    }

    function test_normalJellyNeedsOneBubble() {
        const s = game("normal");
        const enemy = Logic.makeEnemy({ type: "jelly", x: s.fish.x + 60, y: s.fish.y + 8 }, 0, "normal");
        s.enemies = [enemy];
        let hits = 0;
        for (let i = 0; i < 400 && !enemy.dead; ++i) {
            enemy.x = s.fish.x + 60;
            enemy.y = s.fish.y + 8;
            enemy.homeY = enemy.y;
            const before = enemy.hp;
            Logic.step(s, { ax: 0, ay: 0, fire: true });
            if (enemy.hp < before || enemy.dead) {
                ++hits;
            }
            s.hurt = 99;
        }
        verify(enemy.dead);
        compare(hits, 1);
    }

    function test_difficultyAirPickup_data() {
        return [
            { tag: "easy", mode: "easy", start: 4, after: 7 },
            { tag: "normal", mode: "normal", start: 4, after: 6 },
            { tag: "hard", mode: "hard", start: 3, after: 4 },
            { tag: "hard capped", mode: "hard", start: 5, after: 5 }
        ];
    }

    function test_difficultyAirPickup(data) {
        const s = game(data.mode);
        s.air = data.start;
        s.powerups = [{ type: "air", x: s.fish.x + 15, y: s.fish.y + 8, got: false }];
        Logic.step(s, idle);
        compare(s.air, data.after);
    }

    function test_difficultyPearlRefill_data() {
        return [
            { tag: "easy", mode: "easy", every: 8 },
            { tag: "normal", mode: "normal", every: 10 },
            { tag: "hard", mode: "hard", every: 25 }
        ];
    }

    function test_difficultyPearlRefill(data) {
        const s = game(data.mode);
        s.air = 2;
        s.pearls = data.every - 1;
        s.items = [{ x: s.fish.x + 15, y: s.fish.y + 8, got: false }];
        Logic.step(s, idle);
        compare(s.pearls, data.every);
        compare(s.air, 3);
        // One pearl short of the mark gives nothing.
        const t = game(data.mode);
        t.air = 2;
        t.pearls = data.every - 2;
        t.items = [{ x: t.fish.x + 15, y: t.fish.y + 8, got: false }];
        Logic.step(t, idle);
        compare(t.air, 2);
    }

    function test_difficultyPowerupDuration_data() {
        return [
            { tag: "easy shield", mode: "easy", type: "shield", ticks: 450 },
            { tag: "easy magnet", mode: "easy", type: "magnet", ticks: 540 },
            { tag: "normal shield", mode: "normal", type: "shield", ticks: 300 },
            { tag: "normal magnet", mode: "normal", type: "magnet", ticks: 360 },
            { tag: "normal rapid", mode: "normal", type: "rapid", ticks: 300 },
            { tag: "hard shield", mode: "hard", type: "shield", ticks: 150 },
            { tag: "hard magnet", mode: "hard", type: "magnet", ticks: 180 }
        ];
    }

    function test_difficultyPowerupDuration(data) {
        const s = game(data.mode);
        s.powerups = [{ type: data.type, x: s.fish.x + 15, y: s.fish.y + 8, got: false }];
        Logic.step(s, idle);
        compare(s.timers[data.type], data.ticks);
        const hud = Logic.activeTimers(s);
        compare(hud.length, 1);
        compare(hud[0].total, data.ticks);
    }

    function test_difficultyEelSpeed_data() {
        return [
            { tag: "easy", mode: "easy", speed: 2.6 * 0.75 },
            { tag: "normal", mode: "normal", speed: 2.6 },
            { tag: "hard", mode: "hard", speed: 2.6 * 1.4 }
        ];
    }

    function test_difficultyEelSpeed(data) {
        const s = game(data.mode);
        const eel = Logic.makeEnemy({ type: "eel", x: 400, y: 40 }, 0, data.mode);
        eel.state = "dart";
        s.enemies = [eel];
        s.cam = 0;
        Logic.step(s, idle);
        fuzzyCompare(400 - eel.x, data.speed, 0.0001);
    }

    function test_difficultyJellyDrift_data() {
        return [
            { tag: "easy", mode: "easy", speed: 0.3 * 0.75 },
            { tag: "normal", mode: "normal", speed: 0.3 },
            { tag: "hard", mode: "hard", speed: 0.3 * 1.4 }
        ];
    }

    function test_difficultyJellyDrift(data) {
        const s = game(data.mode);
        const jelly = Logic.makeEnemy({ type: "jelly", x: 400, y: 40 }, 0, data.mode);
        s.enemies = [jelly];
        Logic.step(s, idle);
        fuzzyCompare(400 - jelly.x, data.speed, 0.0001);
    }

    function test_difficultyCurrent_data() {
        return [
            { tag: "easy", mode: "easy", scale: 0.6 },
            { tag: "normal", mode: "normal", scale: 1 },
            { tag: "hard", mode: "hard", scale: 1.5 }
        ];
    }

    function test_difficultyCurrent(data) {
        const s = game(data.mode);
        s.level = { current: -0.1, length: s.level.length, pearls: [], powerups: [], enemies: [] };
        s.fish.vx = 0;
        Logic.step(s, idle);
        // vx = (0 + current) * 0.94
        fuzzyCompare(s.fish.vx, -0.1 * data.scale * 0.94, 0.0001);
    }

    function test_everyModeValidAgainstLevels() {
        compare(Levels.validateAll(), "");
        for (const mode of ["easy", "normal", "hard"]) {
            const s = Logic.newState(0, 0, Logic.startAirFor(mode), mode);
            verify(s.air >= 1 && s.air <= 9);
        }
    }

    // What a pickup says, drawn by the view where it happened.
    function pickPowerup(difficulty, type, air) {
        const s = Logic.newState(0, 0, air, difficulty);
        clearField(s);
        s.powerups = [{ type: type, x: s.fish.x + 15, y: s.fish.y + 8, got: false }];
        Logic.step(s, idle);
        return s;
    }

    function test_pearlPopupSaysPlusTen() {
        const s = fresh();
        clearField(s);
        s.items = [{ x: s.fish.x + 10, y: s.fish.y + 4, got: false }];
        Logic.step(s, idle);
        compare(s.popups.length, 1);
        compare(s.popups[0].text, "+10");
        compare(s.popups[0].age, 0);
        verify(Math.abs(s.popups[0].x - (s.fish.x + 10)) < 3);
    }

    function test_airPopup_data() {
        return [
            { tag: "easy", mode: "easy", air: 3, text: "Air +3" },
            { tag: "normal", mode: "normal", air: 3, text: "Air +2" },
            { tag: "hard", mode: "hard", air: 3, text: "Air +1" },
            { tag: "capped", mode: "normal", air: 9, text: "Air full" },
            { tag: "partly", mode: "normal", air: 8, text: "Air +1" }
        ];
    }

    function test_airPopup(data) {
        const s = pickPowerup(data.mode, "air", data.air);
        compare(s.popups.length, 1);
        compare(s.popups[0].text, data.text);
    }

    function test_powerupPopups_data() {
        return [
            { tag: "shield", type: "shield", text: "Shield" },
            { tag: "fin", type: "fin", text: "Speed up" },
            { tag: "magnet", type: "magnet", text: "Magnet" },
            { tag: "rapid", type: "rapid", text: "Rapid fire" }
        ];
    }

    function test_powerupPopups(data) {
        const s = pickPowerup("normal", data.type, 5);
        compare(s.popups.length, 1);
        compare(s.popups[0].text, data.text);
    }

    function test_popupAgesAndExpires() {
        const s = pickPowerup("normal", "shield", 5);
        for (let i = 0; i < 10; i++) {
            Logic.step(s, idle);
        }
        compare(s.popups[0].age, 10);
        for (let i = 0; i < 20; i++) {
            Logic.step(s, idle);
        }
        compare(s.popups.length, 0);
    }

    function test_fewPopupsAtOnce() {
        const s = fresh();
        clearField(s);
        for (let i = 0; i < 8; i++) {
            s.items.push({ x: s.fish.x + 10, y: s.fish.y + 4, got: false });
        }
        Logic.step(s, idle);
        compare(s.pearls, 8);
        verify(s.popups.length <= 4, "too many popups: " + s.popups.length);
    }
}
