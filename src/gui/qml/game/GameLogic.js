// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

.pragma library
.import "GameLevels.js" as Levels

// The rules of the game, with no drawing and no clock: newState() makes a
// level, step() moves it by one tick (the view calls it 30 times a second)
// and returns the events of that tick as names, which the view turns into
// sounds. Because nothing here touches the screen, the tests drive it by
// hand.

const maxAir = 9
const startAir = 5
const fishWidth = 30
const fishHeight = 16
const powerupTicks = { shield: 300, fin: 300, magnet: 360, rapid: 300 }

// The three difficulties as one table. Normal is the game as first made;
// the others only change numbers.
//   startAir, maxAir   air a new game starts with, and the most the fish holds
//   hurtTicks          grace after a hit (a shielded hit always gives 30)
//   powerupScale       multiplies the powerup durations above
//   minHp              the least hits any enemy takes (Hard: jelly and eel too)
//   enemySpeed         multiplies how fast the enemies move
//   current            multiplies the push of the level's current
//   pearlRefill        one air back for every this many pearls
//   airPickup          air given by an air bubble powerup
const difficulties = {
    easy: { startAir: 7, maxAir: 9, hurtTicks: 90, powerupScale: 1.5, minHp: 1,
            enemySpeed: 0.75, current: 0.6, pearlRefill: 8, airPickup: 3 },
    normal: { startAir: 5, maxAir: 9, hurtTicks: 60, powerupScale: 1, minHp: 1,
              enemySpeed: 1, current: 1, pearlRefill: 10, airPickup: 2 },
    hard: { startAir: 3, maxAir: 5, hurtTicks: 25, powerupScale: 0.5, minHp: 2,
            enemySpeed: 1.4, current: 1.5, pearlRefill: 25, airPickup: 1 }
}

// Anything that is not a known name is Normal.
function normalizeDifficulty(name) {
    return (typeof name === "string" && Object.prototype.hasOwnProperty.call(difficulties, name)) ? name : "normal"
}

function startAirFor(name) {
    return difficulties[normalizeDifficulty(name)].startAir
}

function powerupTicksFor(name, type) {
    return Math.round(powerupTicks[type] * difficulties[normalizeDifficulty(name)].powerupScale)
}

function newState(levelIndex, pearls, air, difficulty) {
    const level = Levels.levels[levelIndex]
    const mode = normalizeDifficulty(difficulty)
    const ceiling = difficulties[mode].maxAir
    const state = {
        difficulty: mode,
        levelIndex: levelIndex,
        level: level,
        status: "playing",    // playing | levelend | over
        t: 0,
        cam: 0,
        fish: { x: 30, y: 70, vx: 0, vy: 0, face: 1 },
        air: Math.max(1, Math.min(ceiling, air)),
        pearls: pearls,       // carried in plus picked up here
        carryPearls: pearls,
        carryAir: Math.max(1, Math.min(ceiling, air)),
        score: pearls * 10,
        hurt: 0,
        fireCooldown: 0,
        timers: { shield: 0, fin: 0, magnet: 0, rapid: 0 },
        shots: [],
        popups: [],           // what a pickup did: {text, x, y, age in ticks}
        items: level.pearls.map(p => ({ x: p[0], y: p[1], got: false })),
        powerups: level.powerups.map(p => ({ type: p.type, x: p.x, y: p.y, got: false })),
        enemies: level.enemies.map((e, i) => makeEnemy(e, i, mode))
    }
    return state
}

function makeEnemy(e, i, difficulty) {
    const enemy = { type: e.type, x: e.x, y: e.y, homeX: e.x, homeY: e.y, phase: i * 17, hp: 1, w: 10, h: 9,
                    dead: false, state: "idle", swollen: false }
    if (e.type === "crab") {
        enemy.hp = 2
        enemy.w = 12
        enemy.h = 8
        enemy.y = Levels.floorTop - 8
    } else if (e.type === "eel") {
        enemy.w = 16
        enemy.h = 6
        enemy.state = "hidden"
    } else if (e.type === "puffer") {
        enemy.hp = 2
        enemy.w = 12
        enemy.h = 12
    }
    enemy.hp = Math.max(enemy.hp, difficulties[normalizeDifficulty(difficulty)].minHp)
    return enemy
}

function overlaps(ax, ay, aw, ah, bx, by, bw, bh) {
    return ax < bx + bw && bx < ax + aw && ay < by + bh && by < ay + ah
}

// The part of the fish that can be hit or can pick things up.
function fishBox(fish) {
    return { x: fish.x + 4, y: fish.y + 3, w: 22, h: 10 }
}

function enemyBox(e) {
    if (e.type === "puffer" && e.swollen) {
        return { x: e.x - 3, y: e.y - 3, w: 18, h: 18 }
    }
    return { x: e.x, y: e.y, w: e.w, h: e.h }
}

// An enemy that cannot be popped right now: an eel still in its rock, a
// puffer while it is swollen.
function untouchable(e) {
    return e.state === "hidden" || (e.type === "puffer" && e.swollen)
}

function updateEnemy(state, e) {
    const fish = state.fish
    const speed = difficulties[normalizeDifficulty(state.difficulty)].enemySpeed
    const t = state.t + e.phase
    if (e.type === "jelly") {
        e.x -= 0.3 * speed
        e.y = e.homeY + Math.sin(t / 20) * 12
    } else if (e.type === "crab") {
        e.x = e.homeX + Math.sin(t * speed / 55) * 40
        e.y = Levels.floorTop - e.h
    } else if (e.type === "eel") {
        if (e.state === "hidden") {
            if (fish.x < e.x && e.x - fish.x < 110) {
                e.state = "dart"
            }
        } else {
            e.x -= 2.6 * speed
            if (e.x < state.cam - 40) {
                e.dead = true
            }
        }
    } else if (e.type === "puffer") {
        e.x -= 0.2 * speed
        e.y = e.homeY + Math.sin(t / 30) * 8
        const near = Math.abs(fish.x - e.x) < 90 && Math.abs(fish.y - e.y) < 70
        e.swollen = near && (t % 120) < 70
    }
}

// A pickup shows what it did for popupTicks ticks (0.8 s), at most
// maxPopups at a time; the view lifts the text popupRise pixels meanwhile.
const popupTicks = 24
const popupRise = 12
const maxPopups = 4

function addPopup(state, text, x, y) {
    state.popups.push({ text: text, x: x, y: y, age: 0 })
    while (state.popups.length > maxPopups) {
        state.popups.shift()
    }
}

function powerupText(type, gained) {
    if (type === "air") {
        return gained > 0 ? "Air +" + gained : "Air full"
    }
    return { shield: "Shield", fin: "Speed up",
             magnet: "Magnet", rapid: "Rapid fire" }[type]
}

function collectPowerup(state, p, events) {
    p.got = true
    let gained = 0
    if (p.type === "air") {
        const mode = difficulties[normalizeDifficulty(state.difficulty)]
        const before = state.air
        state.air = Math.min(mode.maxAir, state.air + mode.airPickup)
        gained = state.air - before
    } else {
        state.timers[p.type] = powerupTicksFor(state.difficulty, p.type)
    }
    addPopup(state, powerupText(p.type, gained), p.x, p.y)
    events.push("powerup")
}

function hurtFish(state, events) {
    if (state.hurt > 0) {
        return
    }
    if (state.timers.shield > 0) {
        state.hurt = 30
        state.fish.vx = -2
        events.push("pop")
        return
    }
    state.air -= 1
    state.hurt = difficulties[normalizeDifficulty(state.difficulty)].hurtTicks
    state.fish.vx = -2.5
    events.push("hit")
    if (state.air <= 0) {
        state.air = 0
        state.status = "over"
        events.push("gameover")
    }
}

// input: {ax, ay, fire}, ax and ay between -1 and 1. Returns the events.
function step(state, input) {
    const events = []
    state.t += 1
    const fish = state.fish
    const level = state.level

    if (state.status === "over") {
        fish.vy = -0.6
        fish.y = Math.max(8, fish.y + fish.vy)
        return events
    }
    if (state.status === "levelend") {
        return events
    }

    for (const q of state.popups) {
        q.age += 1
    }
    state.popups = state.popups.filter(q => q.age < popupTicks)

    for (const k of ["shield", "fin", "magnet", "rapid"]) {
        if (state.timers[k] > 0) {
            state.timers[k] -= 1
        }
    }
    if (state.hurt > 0) {
        state.hurt -= 1
    }
    if (state.fireCooldown > 0) {
        state.fireCooldown -= 1
    }

    // Swimming, against the current.
    const boost = state.timers.fin > 0 ? 1.6 : 1
    const mode = difficulties[normalizeDifficulty(state.difficulty)]
    fish.vx = (fish.vx + input.ax * 0.18 * boost + level.current * mode.current) * 0.94
    fish.vy = (fish.vy + input.ay * 0.16 * boost) * 0.92 + 0.004
    if (input.ax !== 0) {
        fish.face = input.ax > 0 ? 1 : -1
    }
    fish.x += fish.vx
    fish.y += fish.vy
    fish.y = Math.max(14, Math.min(Levels.height - 34, fish.y))
    fish.x = Math.max(state.cam + 4, Math.min(state.cam + Levels.width - fishWidth - 4, fish.x))
    fish.x = Math.max(0, Math.min(level.length, fish.x))

    state.cam += ((fish.x - 110) - state.cam) * 0.06
    state.cam = Math.max(0, Math.min(level.length - Levels.width, state.cam))

    // Bubbles out of the fish's mouth.
    if (input.fire && state.fireCooldown === 0) {
        state.fireCooldown = state.timers.rapid > 0 ? 5 : 12
        state.shots.push({ x: fish.x + 28, y: fish.y + 8, life: 40 })
        events.push("shoot")
    }
    const box = fishBox(fish)

    for (const s of state.shots) {
        s.x += 3.2
        s.life -= 1
        for (const e of state.enemies) {
            if (e.dead || s.life <= 0) {
                continue
            }
            const b = enemyBox(e)
            if (overlaps(s.x - 2, s.y - 2, 4, 4, b.x, b.y, b.w, b.h)) {
                s.life = 0
                if (!untouchable(e)) {
                    e.hp -= 1
                    if (e.hp <= 0) {
                        e.dead = true
                        state.score += 50
                        events.push("pop")
                    }
                }
            }
        }
    }
    state.shots = state.shots.filter(s => s.life > 0)

    for (const e of state.enemies) {
        if (e.dead) {
            continue
        }
        updateEnemy(state, e)
        if (e.dead || e.state === "hidden") {
            continue
        }
        const b = enemyBox(e)
        if (overlaps(box.x, box.y, box.w, box.h, b.x, b.y, b.w, b.h)) {
            hurtFish(state, events)
        }
    }
    state.enemies = state.enemies.filter(e => !e.dead)
    if (state.status === "over") {
        return events
    }

    for (const p of state.items) {
        if (p.got) {
            continue
        }
        if (state.timers.magnet > 0) {
            const dx = box.x + box.w / 2 - p.x
            const dy = box.y + box.h / 2 - p.y
            if (Math.abs(dx) < 70 && Math.abs(dy) < 70) {
                p.x += Math.sign(dx) * Math.min(2.5, Math.abs(dx))
                p.y += Math.sign(dy) * Math.min(2.5, Math.abs(dy))
            }
        }
        if (overlaps(box.x, box.y, box.w, box.h, p.x - 5, p.y - 5, 10, 10)) {
            p.got = true
            state.pearls += 1
            state.score += 10
            events.push("pearl")
            addPopup(state, "+10", p.x, p.y)
            if (state.pearls % mode.pearlRefill === 0 && state.air < mode.maxAir) {
                state.air += 1
            }
        }
    }
    for (const p of state.powerups) {
        if (!p.got && overlaps(box.x, box.y, box.w, box.h, p.x - 6, p.y - 6, 12, 12)) {
            collectPowerup(state, p, events)
        }
    }

    if (fish.x >= level.length - 40) {
        state.status = "levelend"
        events.push("levelend")
    }
    return events
}

// What the HUD shows as timers: [{type, ticks, total}], the ones running.
function activeTimers(state) {
    const out = []
    for (const k of ["shield", "fin", "magnet", "rapid"]) {
        if (state.timers[k] > 0) {
            out.push({ type: k, ticks: state.timers[k], total: powerupTicksFor(state.difficulty, k) })
        }
    }
    return out
}

function hasNextLevel(state) {
    return state.levelIndex + 1 < Levels.levels.length
}
