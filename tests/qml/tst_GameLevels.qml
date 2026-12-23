// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import "../../src/gui/qml/game/GameLevels.js" as Levels
import "../../src/gui/qml/game/GameSprites.js" as Sprites

// The level data of the game: data-driven, so a new level is only data.
TestCase {
    name: "GameLevels"

    function test_atLeastThreeLevelsAllValid() {
        verify(Levels.levels.length >= 4);
        compare(Levels.validateAll(), "");
    }

    function test_everyEnemyTypeIsUsed() {
        const seen = {};
        for (const level of Levels.levels) {
            for (const e of level.enemies) {
                seen[e.type] = true;
            }
        }
        for (const t of Levels.enemyTypes) {
            verify(seen[t] === true, "enemy type never used: " + t);
        }
        verify(Levels.enemyTypes.length >= 7);
        for (const n of ["shark", "angler", "squid"]) {
            verify(Levels.enemyTypes.indexOf(n) >= 0, n);
        }
    }

    function test_everyLevelHasHarpoons() {
        for (const level of Levels.levels) {
            verify(level.harpoons.length >= 2);
        }
    }

    function test_badLevelIsRejected() {
        verify(Levels.validate(null) !== "");
        verify(Levels.validate({}) !== "");
        const broken = JSON.parse(JSON.stringify(Levels.levels[0]));
        broken.current = 0.5;
        verify(Levels.validate(broken) !== "");
        const noHarpoons = JSON.parse(JSON.stringify(Levels.levels[0]));
        noHarpoons.harpoons = [];
        verify(Levels.validate(noHarpoons) !== "");
        const drowned = JSON.parse(JSON.stringify(Levels.levels[0]));
        drowned.harpoons[0].y = 400;
        verify(Levels.validate(drowned) !== "");
        const unknown = JSON.parse(JSON.stringify(Levels.levels[0]));
        unknown.enemies.push({ type: "dragon", x: 500, y: 60 });
        verify(Levels.validate(unknown) !== "");
    }

    function test_everyLevelHasACave() {
        for (const level of Levels.levels) {
            verify(level.cave && level.cave.x > 200 && level.cave.x < level.length - 350);
        }
        const bad = JSON.parse(JSON.stringify(Levels.levels[0]));
        delete bad.cave;
        verify(Levels.validate(bad) !== "");
        bad.cave = { x: -5, style: "rock" };
        verify(Levels.validate(bad) !== "");
        bad.cave = { x: 800 };
        verify(Levels.validate(bad) !== "");
        bad.cave = { x: 800, style: "wreck" };
        compare(Levels.validate(bad), "");
    }

    function test_kelpCaveIsAWreck() {
        compare(Levels.levels[0].cave.style, "rock");
        compare(Levels.levels[1].cave.style, "wreck");
        compare(Levels.levels[2].cave.style, "rock");
    }

    function test_everyLevelHasABoss() {
        const want = ["orca", "ship", "kraken", "uboat"];
        for (let i = 0; i < Levels.levels.length; ++i) {
            compare(Levels.levels[i].boss, want[i]);
        }
        const bad = JSON.parse(JSON.stringify(Levels.levels[0]));
        bad.boss = "dragon";
        verify(Levels.validate(bad) !== "");
    }

    function test_everyLevelHasACompleteTheme() {
        const colour = /^(#[0-9a-f]{6}|rgba\(\d+,\d+,\d+,[0-9.]+\))$/i
        const decor = ["sand", "moss", "silt", "steel"]
        const sets = []
        const themes = Levels.levels.map(l => l.theme).concat([Levels.defaultTheme])
        for (const th of themes) {
            verify(th !== undefined)
            for (const f of Levels.themeFields) {
                verify(th[f] !== undefined, "theme field " + f)
            }
            compare(th.bands.length, 6)
            for (const c of th.bands.concat(th.kelp, th.floorSpeckles, [th.ray, th.shimmer, th.farRock, th.plankton, th.floor, th.rock])) {
                verify(colour.test(c), "colour " + c)
            }
            compare(th.kelp.length, 2)
            compare(th.floorSpeckles.length, 2)
            verify(th.kelpCount > 0)
            verify(decor.indexOf(th.floorDecor) >= 0)
            verify(["reef", "kelp", "rocky", "steel", "naval"].indexOf(th.scenery) >= 0, "scenery " + th.scenery)
        }
        compare(Levels.levels[0].theme.scenery, "reef")
        compare(Levels.levels[1].theme.scenery, "kelp")
        compare(Levels.levels[2].theme.scenery, "rocky")
        compare(Levels.levels[3].theme.scenery, "naval")
        for (const l of Levels.levels) {
            verify(["boat", "lantern", "minisub"].indexOf(l.progressStyle) >= 0, l.id + " progress style")
        }
        compare(Levels.levels[0].progressStyle, "boat")
        compare(Levels.levels[1].progressStyle, "boat")
        compare(Levels.levels[2].progressStyle, "lantern")
        compare(Levels.levels[3].progressStyle, "minisub")
        const bad = JSON.parse(JSON.stringify(Levels.levels[0]))
        bad.progressStyle = "zeppelin"
        verify(Levels.validate(bad) !== "", "an unknown progress style must be refused")
        compare(Levels.levels[0].theme.floorDecor, "sand")
        for (const l of Levels.levels) {
            const key = l.theme.bands.join()
            verify(sets.indexOf(key) < 0, "two levels share their water")
            sets.push(key)
        }
    }

    function test_spritesHaveRects() {
        for (const name of ["jelly", "pearl", "crab", "eel", "pufferSmall", "pufferBig"]) {
            verify(Sprites[name].length > 0, name);
        }
        for (const name of ["shark", "angler", "squid"]) {
            verify(Sprites[name].length === 2, name);
            verify(Sprites[name][0].length > 0, name);
        }
        for (const name of ["uboat", "uboatFlash", "kraken", "krakenFlash", "orca", "orcaFlash", "ship", "shipFlash", "harpoonShot", "harpoonItem"]) {
            verify(Sprites[name].length > 0, name);
        }
        verify(Sprites.fish.length === 4);
        for (const t of Levels.powerupTypes) {
            verify(Sprites.powerups[t].length > 0, "powerup sprite " + t);
        }
    }
}
