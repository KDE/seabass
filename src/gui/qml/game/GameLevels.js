// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

.pragma library

// The levels of the little seabass game, as data. The screen is 320 x 180
// game pixels; x runs from the start (0) to the end (`length`), y from the
// surface (0) down to the sea floor (164).
//
//   id        short name, kept in the savegame's list of opened levels
//   title     shown when the level starts (translated where it is shown)
//   length    where the level ends, in game pixels
//   current   push on the fish each tick, negative = against it
//   pearls    [x, y]
//   enemies   {type: jelly | crab | eel | puffer | shark | angler | squid | nautilus, x, y}
//   powerups  {type: shield | fin | magnet | air | rapid, x, y}
//   harpoons  {x, y} pickups; at least two, they are what hurts the kraken most
//   rocks     [x, width, height] on the sea floor (decoration, eel homes)
//   boss      orca | ship | kraken | uboat: the enemy at the end of the level
//   sonar     true: a ring sweeps in every few seconds; if it touches the fish a torpedo follows
//   charges   true: depth charges drop from above in bursts
//   mines     [x, y] floating mines on chains
//   cave      {x, style}: a hidden hole in the sea floor, just behind a rock; inside
//             is a treasure room, left again against a time limit
//   theme     the look of the level (see `defaultTheme`, which the title screen and the
//             menus use): bands (6 water colours, top to bottom), ray (colour of the light
//             rays, may be transparent), shimmer (the surface), farRock, plankton,
//             kelp (two colours) and kelpCount, floor, floorSpeckles (two colours),
//             rock (rocks on the floor, cave walls) and floorDecor
//             (sand | moss | silt | steel: what lies on the floor) and scenery
//             (reef | kelp | rocky | steel | naval: which backdrop is painted: coral and
//             schools of small fish, a dense kelp forest, rock spires and a far
//             wreck, the plain steel look, or the U-boat battleground with a pen,
//             a net and sonar buoys; "steel" is also the default)
//   progressStyle  what shows the progress of a job (a backup) while the fish plays:
//             boat (a boat on the surface) | lantern (a lantern fish and lit
//             plankton, for the deep) | minisub (a mini-sub laying a cable)
//
// Add a level by adding an entry here: nothing else needs to change. The
// tune of a level is picked by its number (chiptune.cpp).

const width = 320
const height = 180
const floorTop = 164
const powerupTypes = ["shield", "fin", "magnet", "air", "rapid"]
const enemyTypes = ["jelly", "crab", "eel", "puffer", "shark", "angler", "squid", "nautilus"]

// The look of the title screen and the menus: the dark sea.
const defaultTheme = {
    bands: ["#0e3a52", "#0b3047", "#09273c", "#071f31", "#051827", "#04121e"],
    ray: "rgba(191,239,255,0.07)",
    shimmer: "#4fb3cf",
    farRock: "#0a2233",
    plankton: "#6fa7bf",
    kelp: ["#3f9a5c", "#2f7a4a"],
    kelpCount: 12,
    floor: "#16303f",
    floorSpeckles: ["#21485b", "#1a3a4b"],
    rock: "#0f2531",
    floorDecor: "silt",
    scenery: "steel"
}

const themeFields = ["bands", "ray", "shimmer", "farRock", "plankton", "kelp", "kelpCount",
                     "floor", "floorSpeckles", "rock", "floorDecor", "scenery"]

function row(from, to, step, y, wobble) {
    const out = []
    let i = 0
    for (let x = from; x <= to; x += step) {
        out.push([x, y + Math.round(Math.sin(i * 0.9) * wobble)])
        i += 1
    }
    return out
}

const levels = [
    {
        id: "shallows",
        progressStyle: "boat",
        title: "The Coral Reef",
        length: 2400,
        current: -0.012,
        pearls: [].concat(row(180, 420, 24, 70, 14), row(560, 800, 24, 110, 18), row(980, 1220, 24, 60, 20),
                          row(1400, 1640, 24, 100, 16), row(1800, 2100, 30, 80, 24)),
        enemies: [
            { type: "jelly", x: 330, y: 60 }, { type: "jelly", x: 640, y: 90 }, { type: "jelly", x: 900, y: 50 },
            { type: "crab", x: 760, y: 0 }, { type: "crab", x: 1300, y: 0 },
            { type: "jelly", x: 1150, y: 100 }, { type: "jelly", x: 1500, y: 70 },
            { type: "crab", x: 1900, y: 0 }, { type: "jelly", x: 2050, y: 90 },
            { type: "squid", x: 480, y: 55 }, { type: "crab", x: 560, y: 0 }, { type: "jelly", x: 1000, y: 110 },
            { type: "squid", x: 1450, y: 45 }, { type: "shark", x: 1700, y: 90 }, { type: "squid", x: 1900, y: 50 },
            { type: "shark", x: 2000, y: 100 }
        ],
        harpoons: [{ x: 850, y: 80 }, { x: 1550, y: 110 }, { x: 2150, y: 70 }],
        powerups: [
            { type: "shield", x: 500, y: 95 }, { type: "air", x: 1100, y: 120 },
            { type: "fin", x: 1700, y: 60 }, { type: "rapid", x: 2000, y: 110 }
        ],
        boss: "orca",
        theme: {
            bands: ["#8fd6f0", "#7cc7e6", "#6fc2e4", "#61bde0", "#4fb0d8", "#3fa3cf"],
            ray: "rgba(255,255,230,0.22)",
            shimmer: "#d8f4ff",
            farRock: "#6fb0c8",
            plankton: "#e6f7ff",
            kelp: ["#4ea66a", "#3b8a52"],
            kelpCount: 4,
            floor: "#e8cf8f",
            floorSpeckles: ["#cdb070", "#f4e2ae"],
            rock: "#b08a5a",
            floorDecor: "sand",
            scenery: "reef"
        },
        cave: { x: 1068, style: "rock" },
        rocks: [[120, 30, 14], [380, 44, 20], [700, 36, 16], [1000, 50, 24], [1280, 30, 14], [1650, 46, 20], [2000, 38, 18]]
    },
    {
        id: "kelp",
        progressStyle: "boat",
        title: "The Kelp Forest",
        length: 3000,
        current: -0.02,
        pearls: [].concat(row(200, 500, 25, 90, 30), row(700, 1000, 25, 50, 20), row(1150, 1450, 25, 120, 16),
                          row(1650, 1950, 25, 70, 28), row(2200, 2600, 25, 100, 24)),
        enemies: [
            { type: "eel", x: 420, y: 140 }, { type: "jelly", x: 560, y: 60 }, { type: "crab", x: 700, y: 0 },
            { type: "puffer", x: 880, y: 80 }, { type: "eel", x: 1080, y: 148 }, { type: "jelly", x: 1250, y: 100 },
            { type: "puffer", x: 1500, y: 60 }, { type: "crab", x: 1620, y: 0 }, { type: "eel", x: 1820, y: 140 },
            { type: "jelly", x: 2000, y: 50 }, { type: "puffer", x: 2250, y: 100 }, { type: "crab", x: 2450, y: 0 },
            { type: "eel", x: 2650, y: 146 },
            { type: "angler", x: 500, y: 140 }, { type: "squid", x: 760, y: 60 }, { type: "shark", x: 960, y: 100 },
            { type: "angler", x: 1350, y: 140 }, { type: "squid", x: 1700, y: 50 }, { type: "shark", x: 2100, y: 80 },
            { type: "angler", x: 2350, y: 140 }, { type: "jelly", x: 2550, y: 70 }, { type: "squid", x: 2400, y: 90 },
            { type: "nautilus", x: 1150, y: 110 }, { type: "nautilus", x: 2200, y: 120 }
        ],
        harpoons: [{ x: 650, y: 100 }, { x: 1400, y: 70 }, { x: 2050, y: 110 }, { x: 2550, y: 60 }],
        powerups: [
            { type: "magnet", x: 450, y: 70 }, { type: "shield", x: 1050, y: 90 }, { type: "air", x: 1550, y: 110 },
            { type: "fin", x: 2100, y: 70 }, { type: "rapid", x: 2500, y: 120 }
        ],
        boss: "ship",
        theme: {
            bands: ["#3f8a6e", "#37806a", "#2f7564", "#286a5c", "#22615a", "#1d5a4c"],
            ray: "rgba(200,255,210,0.10)",
            shimmer: "#7ccaa0",
            farRock: "#1f4a3c",
            plankton: "#a8d8a0",
            kelp: ["#2f7a3a", "#4fa84a"],
            kelpCount: 28,
            floor: "#3c4a2c",
            floorSpeckles: ["#566640", "#2c3a20"],
            rock: "#2a3a26",
            floorDecor: "moss",
            scenery: "kelp"
        },
        cave: { x: 1452, style: "wreck" },
        rocks: [[300, 40, 22], [400, 30, 28], [800, 50, 20], [1060, 36, 30], [1400, 44, 18], [1800, 40, 32], [2300, 50, 20], [2630, 40, 34]]
    },
    {
        id: "deep",
        progressStyle: "lantern",
        title: "The Deep",
        length: 3600,
        current: -0.03,
        pearls: [].concat(row(220, 520, 28, 100, 40), row(760, 1100, 28, 60, 30), row(1300, 1700, 30, 110, 22),
                          row(1900, 2300, 28, 80, 40), row(2500, 2900, 28, 120, 20), row(3050, 3350, 30, 70, 30)),
        enemies: [
            { type: "puffer", x: 380, y: 70 }, { type: "eel", x: 560, y: 146 }, { type: "jelly", x: 700, y: 100 },
            { type: "crab", x: 820, y: 0 }, { type: "puffer", x: 1000, y: 110 }, { type: "eel", x: 1180, y: 140 },
            { type: "jelly", x: 1320, y: 60 }, { type: "jelly", x: 1420, y: 120 }, { type: "puffer", x: 1600, y: 80 },
            { type: "crab", x: 1760, y: 0 }, { type: "eel", x: 1940, y: 148 }, { type: "puffer", x: 2150, y: 60 },
            { type: "jelly", x: 2350, y: 90 }, { type: "crab", x: 2520, y: 0 }, { type: "eel", x: 2700, y: 142 },
            { type: "puffer", x: 2900, y: 100 }, { type: "jelly", x: 3050, y: 60 }, { type: "eel", x: 3250, y: 146 },
            { type: "crab", x: 3380, y: 0 },
            { type: "shark", x: 450, y: 90 }, { type: "angler", x: 650, y: 140 }, { type: "squid", x: 900, y: 60 },
            { type: "shark", x: 1100, y: 90 }, { type: "squid", x: 1250, y: 40 }, { type: "angler", x: 1500, y: 140 },
            { type: "shark", x: 1850, y: 110 }, { type: "squid", x: 2050, y: 70 }, { type: "angler", x: 2250, y: 140 },
            { type: "shark", x: 2450, y: 60 }, { type: "squid", x: 2600, y: 100 }, { type: "angler", x: 2800, y: 140 },
            { type: "shark", x: 3000, y: 90 }, { type: "squid", x: 3150, y: 50 },
            { type: "nautilus", x: 700, y: 100 }, { type: "nautilus", x: 1400, y: 70 }, { type: "nautilus", x: 1950, y: 120 },
            { type: "nautilus", x: 2350, y: 90 }, { type: "nautilus", x: 2950, y: 110 }
        ],
        harpoons: [{ x: 800, y: 90 }, { x: 1450, y: 60 }, { x: 2000, y: 100 }, { x: 2650, y: 70 }, { x: 3250, y: 110 }],
        powerups: [
            { type: "shield", x: 650, y: 80 }, { type: "air", x: 1250, y: 100 }, { type: "magnet", x: 1850, y: 90 },
            { type: "fin", x: 2450, y: 110 }, { type: "air", x: 2950, y: 70 }, { type: "shield", x: 3200, y: 100 }
        ],
        boss: "kraken",
        theme: {
            bands: ["#2a2450", "#231e46", "#1c173c", "#161232", "#0e0b22", "#05040f"],
            ray: "rgba(195,123,224,0.025)",
            shimmer: "#3a3270",
            farRock: "#8a3fb0",
            plankton: "#fff59a",
            kelp: ["#5a2a80", "#8a3fb0"],
            kelpCount: 6,
            floor: "#14102a",
            floorSpeckles: ["#c37be0", "#241c44"],
            rock: "#1a1434",
            floorDecor: "silt",
            scenery: "rocky"
        },
        cave: { x: 1768, style: "rock" },
        rocks: [[500, 44, 26], [900, 50, 22], [1150, 40, 30], [1700, 56, 24], [1900, 40, 32], [2680, 44, 30], [3230, 50, 34]]
    },
    {
        id: "uboat",
        progressStyle: "minisub",
        title: "The U-boat",
        length: 3800,
        current: -0.034,
        pearls: [].concat(row(220, 540, 28, 90, 30), row(760, 1120, 30, 120, 25), row(1300, 1680, 30, 70, 30),
                          row(1950, 2350, 30, 100, 35), row(2550, 2950, 30, 60, 25), row(3150, 3500, 30, 110, 30)),
        enemies: [
            { type: "shark", x: 420, y: 90 }, { type: "angler", x: 620, y: 140 }, { type: "squid", x: 840, y: 60 },
            { type: "nautilus", x: 980, y: 100 }, { type: "shark", x: 1180, y: 110 }, { type: "angler", x: 1400, y: 140 },
            { type: "squid", x: 1560, y: 50 }, { type: "nautilus", x: 1700, y: 80 }, { type: "shark", x: 1900, y: 70 },
            { type: "angler", x: 2080, y: 140 }, { type: "squid", x: 2250, y: 90 }, { type: "nautilus", x: 2400, y: 120 },
            { type: "shark", x: 2620, y: 100 }, { type: "angler", x: 2800, y: 140 }, { type: "squid", x: 2980, y: 60 },
            { type: "nautilus", x: 3150, y: 90 }, { type: "shark", x: 3300, y: 80 }, { type: "angler", x: 3450, y: 140 }
        ],
        harpoons: [{ x: 700, y: 90 }, { x: 1500, y: 100 }, { x: 2200, y: 70 }, { x: 2900, y: 100 }, { x: 3400, y: 80 }],
        powerups: [
            { type: "air", x: 800, y: 100 }, { type: "shield", x: 1450, y: 90 }, { type: "magnet", x: 2100, y: 100 },
            { type: "air", x: 2700, y: 80 }, { type: "fin", x: 3250, y: 100 }
        ],
        boss: "uboat",
        theme: {
            bands: ["#3b5a6c", "#365365", "#304b5c", "#2a4454", "#253d4c", "#203645"],
            ray: "rgba(190,215,230,0.06)",
            shimmer: "#6c8a9a",
            farRock: "#2a4150",
            plankton: "#8aa6b4",
            kelp: ["#4a5a4a", "#3a4a3a"],
            kelpCount: 3,
            floor: "#2b3a40",
            floorSpeckles: ["#8e989f", "#6c757b"],
            rock: "#4a5860",
            floorDecor: "steel",
            scenery: "naval"
        },
        cave: { x: 1900, style: "rock" },
        sonar: true,
        charges: true,
        mines: [[600, 110], [900, 80], [1250, 120], [1600, 100], [2000, 90], [2350, 115], [2750, 95], [3100, 105], [3350, 85]],
        rocks: [[450, 60, 20], [1050, 48, 30], [1800, 70, 24], [2500, 54, 28], [3000, 60, 32]]
    }
]

// "" when the level is well formed, otherwise what is wrong with it.
function validate(level) {
    if (!level || typeof level !== "object") {
        return "not a level"
    }
    if (typeof level.id !== "string" || level.id.length === 0) {
        return "no id"
    }
    if (typeof level.title !== "string" || level.title.length === 0) {
        return "no title"
    }
    if (!(level.length >= width * 3)) {
        return "too short"
    }
    if (!(level.current < 0)) {
        return "no current against the fish"
    }
    const inside = (p, y0, y1) => p.x >= 40 && p.x <= level.length - 60 && p.y >= y0 && p.y <= y1
    if (!Array.isArray(level.pearls) || level.pearls.length < 10) {
        return "too few pearls"
    }
    for (const p of level.pearls) {
        if (!inside({ x: p[0], y: p[1] }, 10, floorTop - 14)) {
            return "pearl out of the water at " + p[0]
        }
    }
    if (!Array.isArray(level.enemies) || level.enemies.length < 3) {
        return "too few enemies"
    }
    for (const e of level.enemies) {
        if (enemyTypes.indexOf(e.type) < 0) {
            return "unknown enemy " + e.type
        }
        if (!inside(e, 0, floorTop)) {
            return "enemy outside the level at " + e.x
        }
    }
    if (!Array.isArray(level.powerups) || level.powerups.length < 1) {
        return "no powerups"
    }
    for (const p of level.powerups) {
        if (powerupTypes.indexOf(p.type) < 0) {
            return "unknown powerup " + p.type
        }
        if (!inside(p, 10, floorTop - 14)) {
            return "powerup out of the water at " + p.x
        }
    }
    if (!Array.isArray(level.harpoons) || level.harpoons.length < 2) {
        return "too few harpoons"
    }
    for (const h of level.harpoons) {
        if (!inside(h, 10, floorTop - 14)) {
            return "harpoon out of the water at " + h.x
        }
    }
    if (["orca", "ship", "kraken", "uboat"].indexOf(level.boss) < 0) {
        return "unknown boss " + level.boss
    }
    if (!level.cave || (level.cave.style !== "rock" && level.cave.style !== "wreck")) {
        return "no cave, or it has no style"
    }
    if (typeof level.cave.x !== "number" || level.cave.x < 200
            || level.cave.x > level.length - 350) {
        return "no cave, or it is out of place"
    }
    if (!Array.isArray(level.rocks)) {
        return "no rocks list"
    }
    if (!level.theme || level.theme.bands.length !== 6) {
        return "no theme, or not six water bands"
    }
    if (["boat", "lantern", "minisub"].indexOf(level.progressStyle) < 0) {
        return "no progress style"
    }
    return ""
}

function validateAll() {
    const seen = {}
    for (let i = 0; i < levels.length; ++i) {
        const problem = validate(levels[i])
        if (problem !== "") {
            return "level " + i + ": " + problem
        }
        if (seen[levels[i].id]) {
            return "level " + i + ": duplicate id"
        }
        seen[levels[i].id] = true
    }
    return ""
}
