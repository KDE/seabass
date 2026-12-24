// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import "../../src/gui/qml/game/GameLogic.js" as Logic
import "../../src/gui/qml/game/GameLevels.js" as Levels
import "../../src/gui/qml/game/GameEnding.js" as Ending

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

    function test_cheatKeepsTheFishAlive() {
        const s = fresh();
        clearField(s);
        s.cheat = true;
        s.air = 1;
        s.enemies = [Logic.makeEnemy({ type: "jelly", x: s.fish.x + 10, y: s.fish.y + 4 }, 0)];
        const events = Logic.step(s, idle);
        verify(events.indexOf("hit") >= 0);
        compare(s.status, "playing");
        verify(s.air >= 1);
    }

    function test_withoutTheCheatTheLastAirKills() {
        const s = fresh();
        clearField(s);
        s.air = 1;
        s.enemies = [Logic.makeEnemy({ type: "jelly", x: s.fish.x + 10, y: s.fish.y + 4 }, 0)];
        Logic.step(s, idle);
        compare(s.status, "over");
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
        for (let i = 0; i < 60; ++i) {
            verify(Logic.step(s, { ax: 1, ay: 0, fire: false }).indexOf("levelend") < 0);
        }
        // Reaching the end starts the kraken, it does not win the level.
        compare(s.status, "playing");
        verify(s.boss !== null);
        Logic.hitBoss(s, 9999, []);
        let ended = false;
        for (let i = 0; i < 200 && !ended; ++i) {
            ended = Logic.step(s, idle).indexOf("levelend") >= 0;
        }
        verify(ended, "no levelend event after the kraken died");
        compare(s.status, "levelend");

        const d = fresh();
        clearField(d);
        d.air = 1;
        d.enemies = [Logic.makeEnemy({ type: "jelly", x: d.fish.x + 10, y: d.fish.y + 4 }, 0)];
        const events = Logic.step(d, idle);
        verify(events.indexOf("gameover") >= 0);
        compare(d.status, "over");
    }

    // The last hit starts a death of about three and a half seconds: the shades
    // fall off, the fish sinks a little, lets out a last big bubble and floats up.
    function test_crabCanBeShotFromTheLowestFish() {
        const d = fresh();
        clearField(d);
        for (let i = 0; i < 80; ++i)
            Logic.step(d, { ax: 0, ay: 1, fire: false });
        const crab = Logic.makeEnemy({ type: "crab", x: d.fish.x + 80, y: 0 }, 0);
        crab.homeX = crab.x;
        d.enemies = [crab];
        let steps = 0;
        while (d.enemies.indexOf(crab) >= 0 && crab.hp > 0 && steps < 120) {
            d.air = 100;
            Logic.step(d, { ax: 0, ay: 1, fire: steps % 12 === 0 });
            ++steps;
        }
        verify(crab.hp <= 0 || d.enemies.indexOf(crab) < 0, "the bubbles never hit the crab (hp " + crab.hp + ")");
    }

    function test_deathTakesItsTime() {
        const d = fresh();
        clearField(d);
        d.air = 1;
        d.enemies = [Logic.makeEnemy({ type: "jelly", x: d.fish.x + 10, y: d.fish.y + 4 }, 0)];
        Logic.step(d, idle);
        compare(d.status, "over");
        verify(d.dying > 0);
        verify(d.deathBubbles.length > 0, "no bubbles at the moment of death");
        verify(!Logic.deathDone(d));

        const xAtDeath = d.fish.x;
        let lowest = d.fish.y;
        let blub = false;
        let shadesSeen = false;
        let shadesStart = 0;
        let shadesEnd = 0;
        let steps = 0;
        while (!Logic.deathDone(d) && steps < 400) {
            // Input does nothing while the fish is dying.
            const events = Logic.step(d, { ax: 1, ay: -1, fire: true });
            ++steps;
            if (events.indexOf("blub") >= 0)
                blub = true;
            if (d.shades && !shadesSeen) {
                shadesSeen = true;
                shadesStart = d.shades.y;
            }
            if (d.shades)
                shadesEnd = d.shades.y;
            lowest = Math.max(lowest, d.fish.y);
        }
        // The dead fish floats all the way up before the game ends.
        verify(steps > 120 && steps < 420, "death took " + steps + " steps");
        verify(d.fish.y <= 8, "the fish ended at y " + d.fish.y + ", not at the surface");
        compare(d.fish.x, xAtDeath);
        verify(blub, "no blub");
        verify(shadesSeen, "the shades never came off");
        verify(shadesEnd > shadesStart, "the shades did not fall");
        verify(d.fish.y < lowest, "the fish did not float up at the end");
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
            { tag: "hard", mode: "hard", air: 4 }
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
            { tag: "hard", mode: "hard", max: 6 }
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
            { tag: "easy", mode: "easy", ticks: 90, cost: 1 },
            { tag: "normal", mode: "normal", ticks: 45, cost: 1 },
            { tag: "hard", mode: "hard", ticks: 20, cost: 2 }
        ];
    }

    function test_difficultyHurtInvulnerability(data) {
        const s = game(data.mode);
        s.air = 4;
        s.enemies = [jellyOnFish(s)];
        const events = Logic.step(s, idle);
        verify(events.indexOf("hit") >= 0);
        compare(s.hurt, data.ticks);
        compare(s.air, 4 - data.cost);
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
            { tag: "hard capped", mode: "hard", start: 6, after: 6 }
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
            { tag: "normal", mode: "normal", every: 12 },
            { tag: "hard", mode: "hard", every: 30 }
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
            { tag: "normal", mode: "normal", speed: 2.6 * 1.1 },
            { tag: "hard", mode: "hard", speed: 2.6 * 1.5 }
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
            { tag: "normal", mode: "normal", speed: 0.3 * 1.1 },
            { tag: "hard", mode: "hard", speed: 0.3 * 1.5 }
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

    // ---- Enemies, kraken, harpoons ---------------------------------

    function bossState(difficulty, level) {
        const s = Logic.newState(level, 0, 9, difficulty);
        clearField(s);
        s.harpoonItems = [];
        s.fish.x = s.level.length - 200;
        s.fish.y = 80;
        s.cam = s.level.length - Levels.width;
        Logic.step(s, idle);
        return s;
    }

    function test_hardHasMoreEnemies() {
        for (let li = 0; li < Levels.levels.length; ++li) {
            const e = Logic.newState(li, 0, 5, "easy").enemies.length;
            const n = Logic.newState(li, 0, 5, "normal").enemies.length;
            const h = Logic.newState(li, 0, 5, "hard").enemies.length;
            compare(e, n);
            verify(h > n * 1.4, "hard has too few enemies on level " + li);
        }
    }

    function test_hardHasFewerHarpoons() {
        const e = Logic.newState(0, 0, 5, "easy");
        const h = Logic.newState(0, 0, 5, "hard");
        verify(h.harpoonItems.length < e.harpoonItems.length);
        compare(h.harpoons, 0);
        verify(e.harpoons > 0);
    }

    function test_sharkChargesAtTheFish() {
        const s = Logic.newState(0, 0, 9, "normal");
        clearField(s);
        s.fish.x = 100;
        s.fish.y = 80;
        const e = Logic.makeEnemy({ type: "shark", x: 200, y: 80 }, 0, "normal");
        s.enemies = [e];
        const x0 = e.x;
        Logic.step(s, idle);
        Logic.step(s, idle);
        verify(x0 - e.x > 4, "shark does not charge");
    }

    function test_anglerLunges() {
        const s = Logic.newState(0, 0, 9, "normal");
        clearField(s);
        s.fish.x = 100;
        s.fish.y = 80;
        const e = Logic.makeEnemy({ type: "angler", x: 150, y: 80 }, 0, "normal");
        s.enemies = [e];
        let moved = 0;
        for (let i = 0; i < 10; ++i) {
            const x = e.x;
            Logic.step(s, idle);
            moved += Math.abs(e.x - x);
        }
        verify(moved > 5, "angler does not lunge");
    }

    function test_squidShootsInk() {
        const s = Logic.newState(0, 0, 9, "normal");
        clearField(s);
        s.fish.x = 100;
        s.fish.y = 80;
        s.enemies = [Logic.makeEnemy({ type: "squid", x: 200, y: 80 }, 0, "normal")];
        for (let i = 0; i < 150 && s.inks.length === 0; ++i) {
            s.fish.air = 9;
            Logic.step(s, idle);
        }
        verify(s.inks.length > 0, "squid never shot ink");
    }

    function nautilusAhead(s, state) {
        s.fish.x = 100;
        s.fish.y = 80;
        const n = Logic.makeEnemy({ type: "nautilus", x: 140, y: 80 }, 0, "normal");
        n.state = state;
        n.timer = 100000;
        n.homeY = 80;
        n.y = 80;
        s.enemies = [n];
        s.shots = [{ x: 138, y: 84, life: 40 }];
        return n;
    }

    function test_nautilusShellShrugsOffBubbles() {
        const s = Logic.newState(2, 0, 9, "normal");
        clearField(s);
        const n = nautilusAhead(s, "shell");
        s.shots = [{ x: n.x + 5, y: n.y + 5, life: 40 }];
        const events = Logic.step(s, idle);
        compare(n.hp, 2);
        verify(!n.dead);
        compare(s.shots.length, 0);
        verify(events.indexOf("tink") >= 0);
        s.shots = [{ x: n.x + 5, y: n.y + 5, life: 40, harpoon: true }];
        Logic.step(s, idle);
        verify(n.dead, "a harpoon must still hurt a nautilus in its shell");
    }

    function test_nautilusOutOfItsShellTakesBubbles() {
        const s = Logic.newState(2, 0, 9, "normal");
        clearField(s);
        const n = nautilusAhead(s, "out");
        s.shots = [{ x: n.x + 5, y: n.y + 5, life: 40 }];
        Logic.step(s, idle);
        compare(n.hp, 1);
        s.shots = [{ x: n.x + 5, y: n.y + 5, life: 40 }];
        Logic.step(s, idle);
        verify(n.dead);
    }

    function test_nautilusPullsIntoItsShellAndJets() {
        const s = Logic.newState(2, 0, 9, "normal");
        clearField(s);
        s.fish.x = 100;
        s.fish.y = 140;
        const n = Logic.makeEnemy({ type: "nautilus", x: 600, y: 60 }, 0, "normal");
        s.enemies = [n];
        let shell = false;
        let jetted = false;
        let last = n.x;
        for (let i = 0; i < 400; ++i) {
            s.air = 9;
            Logic.step(s, idle);
            shell = shell || n.state === "shell";
            jetted = jetted || n.x > last;
            last = n.x;
        }
        verify(shell, "never pulled into its shell");
        verify(jetted, "never jetted backwards");
    }

    function test_bossAppearsAndLocksTheCamera() {
        const s = bossState("normal", 0);
        verify(s.boss !== null);
        compare(s.status, "playing");
        const cam = s.cam;
        for (let i = 0; i < 30; ++i) {
            s.air = 9;
            Logic.step(s, { ax: 1, ay: 0, fire: false });
        }
        fuzzyCompare(s.cam, cam, 1.5);
        verify(s.fish.x < s.boss.x);
    }

    function test_bossGrowsWithLevelAndDifficulty() {
        const hp = (d, l) => Logic.newState(l, 0, 5, d).level && bossState(d, l).boss.maxHp;
        verify(hp("easy", 0) < hp("normal", 0));
        verify(hp("normal", 0) < hp("hard", 0));
        verify(hp("normal", 0) < hp("normal", 1));
        verify(hp("normal", 1) < hp("normal", 2));
        verify(bossState("hard", 2).boss.rate < bossState("easy", 0).boss.rate);
    }

    // Each level has its own boss, and each can be made and hurt.
    function test_eachLevelHasItsOwnBoss() {
        const want = ["orca", "ship", "kraken"];
        for (let l = 0; l < want.length; ++l) {
            const b = bossState("normal", l).boss;
            compare(b.type, want[l]);
            verify(b.name.length > 0);
            verify(b.hp > 0);
        }
    }

    function test_bubbleAndHarpoonHurtEveryBoss_data() {
        return [{ tag: "orca", level: 0 }, { tag: "ship", level: 1 }, { tag: "kraken", level: 2 }];
    }

    function test_bubbleAndHarpoonHurtEveryBoss(data) {
        const s = bossState("normal", data.level);
        const b = s.boss;
        const hp = b.hp;
        s.harpoons = 0;
        // a bubble straight into the body
        s.shots = [{ x: b.x + 10, y: b.y + 20, life: 30 }];
        Logic.step(s, idle);
        compare(b.hp, hp - 1);
        s.harpoons = 1;
        s.shots = [{ x: b.x + 10, y: b.y + 20, life: 30, harpoon: true }];
        Logic.step(s, idle);
        compare(b.hp, hp - 1 - Logic.harpoonDamage);
        verify(b.flash > 0);
    }

    function test_harpoonPickupFireAndEmpty() {
        const s = Logic.newState(0, 0, 9, "normal");
        clearField(s);
        s.harpoons = 0;
        s.harpoonItems = [{ x: s.fish.x + 10, y: s.fish.y + 4, got: false }];
        Logic.step(s, idle);
        compare(s.harpoons, 1);
        compare(s.popups[s.popups.length - 1].text, "Harpoon");
        const fire = { ax: 0, ay: 0, fire: false, harpoon: true };
        const events = Logic.step(s, fire);
        verify(events.indexOf("shoot") >= 0);
        compare(s.harpoons, 0);
        compare(s.shots.filter(x => x.harpoon).length, 1);
        // empty: nothing flies
        s.shots = [];
        s.harpoonCooldown = 0;
        const again = Logic.step(s, fire);
        compare(s.shots.length, 0);
        compare(again.indexOf("shoot"), -1);
        compare(s.harpoons, 0);
    }

    function test_harpoonKillsAnEnemy() {
        const s = Logic.newState(0, 0, 9, "hard");
        clearField(s);
        s.harpoons = 1;
        const e = Logic.makeEnemy({ type: "shark", x: s.fish.x + 60, y: s.fish.y + 4 }, 0, "hard");
        s.enemies = [e];
        s.fish.y = e.y - 4;
        let fired = false;
        for (let i = 0; i < 40 && e.hp > 0; ++i) {
            s.air = 9;
            s.hurt = 100;
            Logic.step(s, { ax: 0, ay: 0, fire: false, harpoon: !fired });
            fired = true;
        }
        verify(e.hp <= 0, "a harpoon should kill a shark");
    }

    // Every boss can be beaten with bubbles alone, in every mode and level.
    function test_bossBeatableWithBubbles_data() {
        const rows = [];
        for (const m of ["easy", "normal", "hard"]) {
            for (let l = 0; l < Levels.levels.length; ++l) {
                rows.push({ tag: m + "-" + l, mode: m, level: l });
            }
        }
        return rows;
    }

    function test_bossBeatableWithBubbles(data) {
        const s = bossState(data.mode, data.level);
        let ended = false;
        for (let i = 0; i < 4000 && !ended; ++i) {
            s.air = 9;
            s.hurt = 100;
            s.harpoons = 0;
            s.fish.y = Math.max(20, Math.min(140, s.boss.y + s.boss.h / 2 - 4));
            s.fish.x = s.boss.x - 80;
            ended = Logic.step(s, { ax: 0, ay: 0, fire: true, harpoon: false }).indexOf("levelend") >= 0;
        }
        verify(ended, "boss never fell: " + data.tag + " hp left " + s.boss.hp);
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

    // ---- The treasure cave ------------------------------------------

    function caveState(difficulty, level) {
        const s = Logic.newState(level === undefined ? 0 : level, 0, 9, difficulty);
        clearField(s);
        s.fish.x = s.level.cave.x - Logic.fishWidth / 2;
        s.fish.y = Logic.fishLowest;
        s.cam = s.fish.x - 110;
        Logic.step(s, idle);
        return s;
    }

    function test_enteringTheCaveStartsTheTimer_data() {
        return [
            { tag: "easy", difficulty: "easy", ticks: 600 },
            { tag: "normal", difficulty: "normal", ticks: 420 },
            { tag: "hard", difficulty: "hard", ticks: 270 }
        ];
    }

    function test_enteringTheCaveStartsTheTimer(data) {
        const s = caveState(data.difficulty);
        verify(s.cave && s.cave.active);
        compare(s.cave.ticks, data.ticks);
        Logic.step(s, idle);
        compare(s.cave.ticks, data.ticks - 1);
    }

    function test_leavingTheCaveInTimeKeepsTheFishAndThePearls() {
        const s = caveState("normal");
        s.cave.items = [{ x: s.fish.x + 10, y: s.fish.y + 4, got: false }];
        Logic.step(s, idle);
        compare(s.pearls, 1);
        // Swim out through the gap on the left.
        const left = { ax: -1, ay: 0, fire: false };
        for (let i = 0; i < 200 && s.cave.active; ++i) {
            Logic.step(s, left);
        }
        verify(!s.cave.active);
        verify(s.cave.done);
        compare(s.status, "playing");
        compare(s.pearls, 1);
        verify(Math.abs(s.fish.x + Logic.fishWidth / 2 - s.level.cave.x) < 30);
    }

    function test_theWholeMouthOfTheCaveWorks_data() {
        return [
            { tag: "left edge", dx: -11, rise: 0, enters: true },
            { tag: "right edge", dx: 11, rise: 0, enters: true },
            { tag: "a little above the floor", dx: 0, rise: 12, enters: true },
            { tag: "beside the mouth", dx: 14, rise: 0, enters: false },
            { tag: "high above it", dx: 0, rise: 30, enters: false }
        ];
    }

    function test_theWholeMouthOfTheCaveWorks(data) {
        const s = Logic.newState(0, 0, 9, "normal");
        clearField(s);
        s.fish.x = s.level.cave.x + data.dx - Logic.fishWidth / 2;
        s.fish.y = Logic.fishLowest - data.rise;
        s.cam = s.level.cave.x - 160;
        Logic.step(s, idle);
        compare(!!(s.cave && s.cave.active), data.enters);
    }

    function test_theHintComesOnceWhenTheCaveScrollsIntoView() {
        const s = Logic.newState(0, 0, 9, "normal");
        clearField(s);
        s.fish.x = 20;
        s.cam = 0;
        Logic.step(s, idle);
        verify(!s.caveHinted);
        const hinted = () => s.popups.filter(q => q.text.indexOf("glints") >= 0).length;
        compare(hinted(), 0);
        s.cam = s.level.cave.x - 200;
        s.fish.x = s.cam + 40;
        Logic.step(s, idle);
        verify(s.caveHinted);
        compare(hinted(), 1);
        compare(s.popups.filter(q => q.text.indexOf("glints") >= 0)[0].x, s.level.cave.x);
        // Scrolling away and back says nothing more.
        s.popups = [];
        s.cam = 0;
        s.fish.x = 20;
        Logic.step(s, idle);
        s.cam = s.level.cave.x - 200;
        s.fish.x = s.cam + 40;
        Logic.step(s, idle);
        compare(hinted(), 0);
    }

    function test_aPopupLivesAsLongAsItWasGiven() {
        const s = Logic.newState(0, 0, 9, "normal");
        clearField(s);
        Logic.addPopup(s, "long", 100, 100, 60);
        Logic.addPopup(s, "short", 100, 100);
        for (let i = 0; i < Logic.popupTicks + 2; ++i) {
            Logic.step(s, idle);
        }
        compare(s.popups.length, 1);
        compare(s.popups[0].text, "long");
    }

    function test_theCaveIsEnteredOnlyOnce() {
        const s = caveState("normal");
        s.cave.active = false;
        s.cave.done = true;
        s.fish.x = s.level.cave.x - Logic.fishWidth / 2;
        s.fish.y = Logic.fishLowest;
        Logic.step(s, idle);
        verify(!s.cave.active);
    }

    function test_stayingTooLongInTheCaveKills() {
        const s = caveState("hard");
        for (let i = 0; i < s.cave.total + 2 && s.status === "playing"; ++i) {
            Logic.step(s, idle);
        }
        compare(s.status, "over");
    }

    function test_theChestGivesMorePearls() {
        const s = caveState("normal");
        const before = s.cave.items.length;
        s.fish.x = s.cave.chest.x;
        s.fish.y = s.cave.chest.y - 4;
        const events = Logic.step(s, idle);
        verify(s.cave.chest.open);
        verify(s.cave.items.length > before);
        verify(events.indexOf("powerup") >= 0);
    }

    function test_easyCaveGivesMoreTimeThanHard() {
        verify(caveState("easy").cave.total > caveState("normal").cave.total);
        verify(caveState("normal").cave.total > caveState("hard").cave.total);
    }

    // A state with the trawler already sweeping from the left of the screen.
    function trawlerState() {
        const s = Logic.newState(0, 0, 9, "normal");
        clearField(s);
        s.harpoonItems = [];
        s.cam = 400;
        s.fish.x = 700;
        s.fish.y = 40;
        s.trawler.phase = "sweep";
        s.trawler.from = 330;
        s.trawler.x = 330;
        return s;
    }

    function test_trawlerAnnouncesItself() {
        const s = Logic.newState(0, 0, 9, "normal");
        clearField(s);
        s.trawler.phase = "idle";
        s.trawler.at = 100;
        s.fish.x = 120;
        const events = Logic.step(s, idle);
        compare(s.trawler.phase, "warn");
        verify(s.popups.some(p => p.text === "Trawler!"));
        verify(events.indexOf("blub") >= 0);
    }

    function test_trawlerSweepsEnemiesAndPearls() {
        const s = trawlerState();
        s.enemies = [Logic.makeEnemy({ type: "crab", x: 360, y: Levels.floorTop - 14 }, 0),
                     Logic.makeEnemy({ type: "jelly", x: 360, y: 30 }, 1)];
        s.items = [{ x: 350, y: Levels.floorTop - 20, got: false }, { x: 350, y: 30, got: false }];
        for (let i = 0; i < 30; ++i) {
            Logic.step(s, idle);
        }
        verify(s.enemies.every(e => e.type !== "crab"));
        verify(s.enemies.some(e => e.type === "jelly"));
        verify(s.items[0].got);
        verify(!s.items[1].got);
        compare(s.pearls, 0);
    }

    function test_trawlerNetCatchesTheFishBelowIt() {
        const s = trawlerState();
        s.fish.y = Levels.floorTop - 30;
        s.fish.x = 320;
        s.cam = 210;
        const events = Logic.step(s, idle);
        compare(s.status, "over");
        verify(events.indexOf("gameover") >= 0);
    }

    function test_trawlerNetSparesTheFishAboveIt() {
        const s = trawlerState();
        s.fish.x = 320;
        s.cam = 210;
        s.fish.y = 40;
        for (let i = 0; i < 20; ++i) {
            Logic.step(s, idle);
        }
        compare(s.status, "playing");
    }

    function test_trawlerNeverStartsDuringABossFight() {
        const s = Logic.newState(0, 0, 9, "normal");
        clearField(s);
        s.harpoonItems = [];
        s.trawler.phase = "idle";
        s.trawler.at = 10;
        s.fish.x = s.level.length - 200;
        s.fish.y = 80;
        s.cam = s.level.length - Levels.width;
        for (let i = 0; i < 5; ++i) {
            Logic.step(s, idle);
        }
        verify(s.boss !== null);
        verify(s.trawler.phase !== "warn" && s.trawler.phase !== "sweep");
    }

    function test_trawlerFinishesAndLeavesABarrenStretch() {
        const s = trawlerState();
        for (let i = 0; i < 200 && s.trawler.phase === "sweep"; ++i) {
            s.cam = s.fish.x - 100;
            Logic.step(s, idle);
        }
        compare(s.trawler.phase, "done");
        verify(s.trawler.x > s.trawler.from + 200);
    }

    // ---- the U-boat level
    function uboatState() {
        const s = Logic.newState(3, 0, 9, "normal");
        clearField(s);
        s.harpoonItems = [];
        s.mines = [];
        s.cam = 300;
        s.fish.x = 410;
        s.fish.y = 80;
        return s;
    }

    function torpedoes(s) {
        return s.inks.filter(k => k.kind === "torpedo");
    }

    function test_sonarPingThatTouchesTheFishLaunchesATorpedo() {
        const s = uboatState();
        s.t = 149;
        let seen = false;
        let launched = false;
        for (let i = 0; i < 400 && !launched; ++i) {
            Logic.step(s, idle);
            seen = seen || s.sonar.ring !== null;
            launched = torpedoes(s).length > 0;
        }
        verify(seen, "a ring went out");
        verify(launched, "the ring found the fish and a torpedo followed");
    }

    function test_sonarMissesAFishThatIsFarAway() {
        const s = uboatState();
        s.t = 149;
        s.fish.y = 170;
        s.sonar.pings = 0;           // the ring starts at y 40, x at the right edge
        s.fish.x = s.cam + 4;
        s.fish.vx = 0;
        for (let i = 0; i < 100; ++i) {
            s.fish.x = s.cam + 4;
            s.fish.y = 80;
            Logic.step(s, idle);
        }
        // the fish is 300 px from the origin: the ring has not reached it yet
        compare(torpedoes(s).length, 0);
    }

    function test_torpedoHurtsTheFish() {
        const s = uboatState();
        s.t = 1;
        const air = s.air;
        Logic.shootTorpedo(s, s.fish.x + 40, s.fish.y + 6, s.fish.x, s.fish.y + 6, 2.4);
        for (let i = 0; i < 40 && s.air === air; ++i) {
            Logic.step(s, idle);
        }
        verify(s.air < air);
    }

    function test_aMineBlastsNearbyEnemiesAndTheFish() {
        const s = uboatState();
        s.t = 1;
        s.mines = [{ x: s.fish.x + 60, y: s.fish.y + 6, loose: false }];
        s.enemies = [Logic.makeEnemy({ type: "shark", x: s.fish.x + 70, y: s.fish.y }, 0, "normal")];
        s.shots = [{ x: s.fish.x + 50, y: s.fish.y + 6, life: 10, harpoon: false }];
        const air = s.air;
        for (let i = 0; i < 6; ++i) {
            Logic.step(s, idle);
        }
        compare(s.mines.length, 0);
        compare(s.enemies.length, 0);
        compare(s.air, air);          // the fish was out of reach
    }

    function test_touchingAMineHurts() {
        const s = uboatState();
        s.t = 1;
        s.mines = [{ x: s.fish.x + 6, y: s.fish.y + 6, loose: false }];
        const air = s.air;
        Logic.step(s, idle);
        compare(s.mines.length, 0);
        verify(s.air < air);
    }

    function test_depthChargesDropInBursts() {
        const s = uboatState();
        s.t = 209;
        s.fish.y = 160;
        Logic.step(s, idle);
        compare(s.charges.length, 3);
        s.charges.forEach(c => verify(c.y < 10));
    }

    function test_uboatWeakSpotTakesDouble() {
        const hit = (y) => {
            const s = bossState("normal", 3);
            const b = s.boss;
            b.intro = 0;
            b.timer = 9999;
            const hp = b.hp;
            const bb = Logic.bossBox(b);
            s.fish.y = 80;
            s.shots = [{ x: bb.x - 2, y: y(bb), life: 10, harpoon: false }];
            Logic.step(s, idle);
            return hp - b.hp;
        };
        const top = hit(bb => bb.y + 3);
        const bottom = hit(bb => bb.y + bb.h - 3);
        compare(top, 2 * bottom);
    }

    function test_uboatFiresATelegraphedTorpedo() {
        const s = bossState("normal", 3);
        const b = s.boss;
        compare(b.type, "uboat");
        b.intro = 0;
        b.attacks = 0;
        b.timer = 1;
        Logic.step(s, idle);
        verify(b.warn > 0, "it warns first");
        let fired = false;
        for (let i = 0; i < 40 && !fired; ++i) {
            s.fish.y = 80;
            Logic.step(s, idle);
            fired = torpedoes(s).length > 0;
        }
        verify(fired);
    }

    // ---- A long operation the player waits for ----

    function fishBox(s) {
        return { x: s.fish.x, y: s.fish.y, w: Logic.fishWidth, h: Logic.fishHeight };
    }

    function test_noJobMeansNoBoatAndNoRing() {
        const s = fresh();
        clearField(s);
        compare(Logic.boatPos(s), null);
        for (let i = 0; i < 30; ++i) {
            const events = Logic.step(s, idle);
            compare(events.indexOf("jobexit"), -1);
        }
        compare(s.job, null);
    }

    function test_boatFollowsProgress() {
        const s = fresh();
        Logic.setJob(s, 0, "running", "", true);
        const start = Logic.boatPos(s).x;
        Logic.setJob(s, 0.5, "running", "", true);
        const middle = Logic.boatPos(s).x;
        Logic.setJob(s, 1, "running", "", true);
        const end = Logic.boatPos(s).x;
        compare(start, 0);
        compare(middle, Math.round(0.5 * (Levels.width - Logic.boatWidth)));
        compare(end, Levels.width - Logic.boatWidth);
    }

    function test_boatBobsInPlaceWhenProgressIsUnknown() {
        const s = fresh();
        Logic.setJob(s, -1, "running", "", true);
        const xs = new Set();
        const ys = new Set();
        for (let i = 0; i < 120; ++i) {
            clearField(s);
            Logic.step(s, idle);
            const b = Logic.boatPos(s);
            xs.add(b.x);
            ys.add(b.y);
        }
        compare(xs.size, 1, "an unknown progress must not move the boat sideways");
        verify(ys.size > 1, "it should bob");
    }

    function test_progressStyleFollowsTheLevel() {
        const s = fresh();
        compare(Logic.progressStyleOf(s), "boat");
        s.level = Levels.levels[2];
        compare(Logic.progressStyleOf(s), "lantern");
        s.level = Levels.levels[3];
        compare(Logic.progressStyleOf(s), "minisub");
    }

    function test_progressPosIsNullWithoutJob() {
        const s = fresh();
        compare(Logic.progressPos(s, "lantern"), null);
    }

    function test_progressPosRunsLeftToRight() {
        for (const style of ["lantern", "minisub"]) {
            const s = fresh();
            Logic.setJob(s, 0, "running", "", true);
            const p0 = Logic.progressPos(s, style);
            Logic.setJob(s, 0.5, "running", "", true);
            const p5 = Logic.progressPos(s, style);
            Logic.setJob(s, 1, "running", "", true);
            const p1 = Logic.progressPos(s, style);
            compare(p0.x, 0, style);
            verify(p5.x > p0.x && p5.x < p1.x, style);
            compare(p1.x + p1.width, p1.end, style);
            verify(p1.end <= Levels.width - 50, style + " stops short of the sound button");
            verify(!p1.unknown && p1.dir === 1);
        }
    }

    function test_progressPosWandersOnScreenWhenUnknown() {
        for (const style of ["lantern", "minisub"]) {
            const s = fresh();
            Logic.setJob(s, -1, "running", "", true);
            const dirs = new Set();
            let lo = 1e9, hi = -1e9;
            for (let i = 0; i < 600; ++i) {
                s.t = i;
                const p = Logic.progressPos(s, style);
                verify(p.unknown);
                verify(p.x >= 0 && p.x + p.width <= p.end, style + " stays on the track");
                dirs.add(p.dir);
                lo = Math.min(lo, p.x);
                hi = Math.max(hi, p.x);
            }
            compare(dirs.size, 2, "it turns around");
            verify(hi - lo > 100, "it really wanders");
        }
    }

    function test_ringOpensOnlyWhenDone() {
        const s = fresh();
        clearField(s);
        Logic.setJob(s, 0.7, "running", "", true);
        for (let i = 0; i < 10; ++i) {
            Logic.step(s, idle);
        }
        compare(s.job.ring, null);
        const events = Logic.setJob(s, 1, "done", "Backup done", true);
        verify(events.indexOf("jobdone") >= 0);
        verify(s.popups.some(p => p.text === "Backup done"));
        Logic.step(s, idle);
        verify(s.job.ring !== null);
        const r = Logic.ringBox(s.job.ring);
        const f = fishBox(s);
        const apart = r.x >= f.x + f.w || f.x >= r.x + r.w || r.y >= f.y + f.h || f.y >= r.y + r.h;
        verify(apart, "the ring must open near the fish, not on it");
    }

    function test_enteringTheRingAsksToLeaveOnce() {
        const s = fresh();
        clearField(s);
        Logic.setJob(s, 1, "done", "Backup done", true);
        Logic.step(s, idle);
        const ring = s.job.ring;
        s.fish.x = ring.x + 4;
        s.fish.y = ring.y + 4;
        let events = Logic.step(s, idle);
        verify(events.indexOf("jobexit") >= 0);
        events = Logic.step(s, idle);
        compare(events.indexOf("jobexit"), -1, "asked twice");
    }

    function test_theGameIsNotInterruptedWhileTheRingWaits() {
        const s = fresh();
        clearField(s);
        Logic.setJob(s, 1, "done", "Backup done", true);
        for (let i = 0; i < 200; ++i) {
            s.fish.x = 20;
            s.fish.y = 40;
            const events = Logic.step(s, idle);
            compare(events.indexOf("jobexit"), -1);
        }
        compare(s.status, "playing");
        verify(s.job.ring !== null, "the ring stays open");
    }

    function test_aFinishedJobIsSilentWhenAnnouncingIsOff() {
        const s = fresh();
        const events = Logic.setJob(s, 1, "done", "Backup done", false);
        compare(events.indexOf("jobdone"), -1);
        compare(s.popups.length, 0);
    }

    function test_aJobEndsOnce() {
        const s = fresh();
        Logic.setJob(s, 0.3, "running", "", true);
        Logic.setJob(s, 1, "failed", "The stick was removed", true);
        const events = Logic.setJob(s, 1, "done", "Backup done", true);
        compare(events.length, 0);
        compare(s.job.status, "failed");
        compare(s.job.ring, null);
    }

    // Suspending: a copy through JSON text, as the store keeps it, must play on exactly like the original.
    function suspendCopy(s) {
        const saved = JSON.parse(JSON.stringify(Logic.serialize(s)));
        const target = Logic.savedLevel(saved);
        verify(target !== null);
        const t = Logic.newState(target.levelIndex, 0, 5, target.difficulty);
        verify(Logic.restore(t, saved), "restore accepts what serialize made");
        return t;
    }

    function playBoth(a, b, ticks, inputs) {
        for (let i = 0; i < ticks; ++i) {
            const input = inputs(i);
            const ea = Logic.step(a, input);
            const eb = Logic.step(b, input);
            compare(JSON.stringify(eb), JSON.stringify(ea), "events of tick " + i);
        }
        compare(JSON.stringify(Logic.serialize(b)), JSON.stringify(Logic.serialize(a)));
    }

    function test_aSuspendedGameWithEnemiesPlaysOnIdentically() {
        for (const difficulty of ["easy", "normal", "hard"]) {
            const a = Logic.newState(1, 0, 9, difficulty);
            a.air = 9999;
            const run = i => ({ ax: 1, ay: Math.sin(i / 20), fire: i % 7 === 0 });
            for (let i = 0; i < 400; ++i) {
                Logic.step(a, run(i));
            }
            compare(a.status, "playing");
            compare(a.dying, 0);
            verify(a.enemies.some(e => e.x > a.cam - 50 && e.x < a.cam + 400), "enemies are near");
            const b = suspendCopy(a);
            playBoth(a, b, 300, i => run(i + 400));
        }
    }

    function test_aSuspendedBossFightPlaysOnIdentically() {
        for (let level = 0; level < Levels.levels.length; ++level) {
            const a = bossState("normal", level);
            verify(a.boss !== null);
            const run = i => ({ ax: i % 40 < 20 ? 1 : -1, ay: i % 60 < 30 ? 0.5 : -0.5, fire: true });
            for (let i = 0; i < 90; ++i) {
                Logic.step(a, run(i));
            }
            const b = suspendCopy(a);
            playBoth(a, b, 200, i => run(i + 90));
        }
    }

    function test_aSuspendedCavePlaysOnIdentically() {
        const a = Logic.newState(0, 0, 9, "normal");
        clearField(a);
        Logic.enterCave(a);
        verify(a.cave !== null);
        for (let i = 0; i < 50; ++i) {
            Logic.step(a, { ax: 1, ay: 0, fire: false });
        }
        const b = suspendCopy(a);
        playBoth(a, b, 100, i => ({ ax: 0.5, ay: 0, fire: false }));
    }

    function test_suspendKeepsScoreLivesAndCheat() {
        const a = fresh();
        a.cheat = true;
        a.score = 1234;
        a.air = 3;
        a.harpoons = 4;
        a.timers.fin = 77;
        const b = suspendCopy(a);
        compare(b.cheat, true);
        compare(b.score, 1234);
        compare(b.air, 3);
        compare(b.harpoons, 4);
        compare(b.timers.fin, 77);
        verify(b.level === Levels.levels[b.levelIndex], "the level is the shared one, not a copy");
    }

    function test_restoreRefusesWhatItDoesNotKnow() {
        const a = fresh();
        const good = JSON.parse(JSON.stringify(Logic.serialize(a)));
        const wrongVersion = JSON.parse(JSON.stringify(good));
        wrongVersion.version = 2;
        const noVersion = JSON.parse(JSON.stringify(good));
        delete noVersion.version;
        const badFish = JSON.parse(JSON.stringify(good));
        badFish.state.fish.x = "far";
        const badEnemies = JSON.parse(JSON.stringify(good));
        badEnemies.state.enemies = "none";
        const missing = JSON.parse(JSON.stringify(good));
        delete missing.state.pearls;
        const wrongLevel = JSON.parse(JSON.stringify(good));
        wrongLevel.state.levelIndex = 2;
        const ended = JSON.parse(JSON.stringify(good));
        ended.state.status = "over";
        const tooShort = JSON.parse(JSON.stringify(good));
        tooShort.state.items = [5];
        const junk = [null, undefined, 5, "text", [], {}, { version: 1 }, { version: 1, state: 7 },
                      wrongVersion, noVersion, badFish, badEnemies, missing, wrongLevel, ended, tooShort];
        for (let i = 0; i < junk.length; ++i) {
            const s = fresh();
            const before = JSON.stringify(Logic.serialize(s));
            compare(Logic.restore(s, junk[i]), false, "junk " + i);
            compare(JSON.stringify(Logic.serialize(s)), before, "junk " + i + " changed the state");
        }
        compare(Logic.restore(fresh(), good), true);
    }

    function test_savedLevelRefusesGarbage() {
        const good = Logic.serialize(fresh());
        verify(Logic.savedLevel(good) !== null);
        compare(Logic.savedLevel(null), null);
        compare(Logic.savedLevel("x"), null);
        compare(Logic.savedLevel({ version: 2, state: good.state }), null);
        compare(Logic.savedLevel({ version: 1, state: { levelIndex: 99 } }), null);
        compare(Logic.savedLevel({ version: 1, state: { levelIndex: 0.5 } }), null);
    }

    // A player who heads for the hatch.
    function chase(e) {
        const events = [];
        for (let i = 0; i < 2000 && e.stage === "dash"; i++) {
            const h = Ending.hatchPosition(e);
            const dx = h.x - e.fish.x;
            const dy = h.y - e.fish.y;
            const input = { ax: dx > 2 ? 1 : (dx < -2 ? -1 : 0), ay: dy > 2 ? 1 : (dy < -2 ? -1 : 0), fire: false, harpoon: false };
            for (const ev of Ending.step(e, input)) { events.push(ev); }
        }
        return events;
    }

    function test_theRescueDashCanBeReached() {
        const e = Ending.newEnding(10, 500, 0);
        const events = chase(e);
        verify(events.indexOf("saved") >= 0);
        compare(e.stage, "ride");
        verify(e.breath > 200);
    }

    function test_theDashDrainsAirAndFailsFairly() {
        const e = Ending.newEnding(10, 500, 0);
        const before = e.breath;
        Ending.step(e, null);
        verify(e.breath < before);
        let failed = false;
        for (let i = 0; i < 1000 && !failed; i++) {
            failed = Ending.step(e, null).indexOf("failed") >= 0;
        }
        verify(failed);
        compare(e.stage, "dash");
        Ending.restartDash(e);
        compare(e.breath, Ending.dashBreath);
        compare(e.retries, 1);
        verify(chase(e).indexOf("saved") >= 0);
    }

    function test_thePearlsAreCountedOneRunAtATime() {
        const e = Ending.newEnding(7, 900, 0);
        Ending.setStage(e, "city");
        let pearls = 0;
        let counted = false;
        for (let i = 0; i < 1000 && !counted; i++) {
            const events = Ending.step(e, null);
            pearls += events.filter(x => x === "pearl").length;
            counted = events.indexOf("counted") >= 0;
        }
        verify(counted);
        compare(e.shown, 7);
        verify(pearls >= 1);
        verify(e.t >= Ending.cityHold);
    }

    function test_cutscenesSkipOnlyAfterAMoment() {
        const e = Ending.newEnding(3, 100, 4);
        verify(e.secret);
        verify(!Ending.newEnding(3, 100, 3).secret);
        Ending.setStage(e, "ride");
        compare(Ending.skip(e), false);
        for (let i = 0; i < Ending.skipAfter; i++) { Ending.step(e, null); }
        compare(Ending.skip(e), true);
        compare(e.stage, "city");
    }

    function test_theCreditsEndByThemselves() {
        const e = Ending.newEnding(0, 0, 0);
        Ending.setStage(e, "credits");
        let done = false;
        for (let i = 0; i < 5000 && !done; i++) {
            done = Ending.step(e, null).indexOf("creditsdone") >= 0;
        }
        verify(done);
        compare(e.stage, "done");
    }
}
