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
//   hitCost            air one hit takes away
//   hurtTicks          grace after a hit (a shielded hit always gives 30)
//   powerupScale       multiplies the powerup durations above
//   minHp              the least hits any enemy takes (Hard: jelly and eel too)
//   enemySpeed         multiplies how fast the enemies move and bob
//   current            multiplies the push of the level's current
//   pearlRefill        one air back for every this many pearls
//   airPickup          air given by an air bubble powerup
//   startHarpoons      harpoons in hand at the start of a game
//   harpoonEvery       only every this many-th harpoon of a level is there
//   extraEvery         every this many-th enemy has a twin 110 px further on (0: none)
//   krakenHp           hits the kraken of the first level takes (more in later levels)
//   krakenRate         ticks between its attacks (fewer in later levels)
//   krakenWarn         ticks the tentacle sweep shows before it strikes
//   caveTicks          ticks the fish may stay in the treasure cave (30 ticks are one second)
//   krakenWash         ticks between harpoons that wash into the arena, at most krakenWashMax
const difficulties = {
    easy: { startAir: 7, maxAir: 9, hitCost: 1, hurtTicks: 90, powerupScale: 1.5, minHp: 1,
            enemySpeed: 0.75, current: 0.6, pearlRefill: 8, airPickup: 3,
            startHarpoons: 2, harpoonEvery: 1, extraEvery: 0,
            caveTicks: 600, krakenHp: 12, krakenRate: 130, krakenWarn: 30, krakenWash: 180, krakenWashMax: 6 },
    normal: { startAir: 5, maxAir: 9, hitCost: 1, hurtTicks: 45, powerupScale: 1, minHp: 1,
              enemySpeed: 1.1, current: 1, pearlRefill: 12, airPickup: 2,
              startHarpoons: 1, harpoonEvery: 1, extraEvery: 0,
              caveTicks: 420, krakenHp: 20, krakenRate: 90, krakenWarn: 22, krakenWash: 300, krakenWashMax: 4 },
    hard: { startAir: 4, maxAir: 6, hitCost: 2, hurtTicks: 20, powerupScale: 0.5, minHp: 2,
            enemySpeed: 1.5, current: 1.5, pearlRefill: 30, airPickup: 1,
            startHarpoons: 0, harpoonEvery: 2, extraEvery: 2,
            caveTicks: 270, krakenHp: 32, krakenRate: 55, krakenWarn: 14, krakenWash: 600, krakenWashMax: 2 }
}

// The kraken waits at the end of every level. The fish meets it
// arenaStart pixels before the end; the camera stops there.
const arenaStart = 250
const bossWidth = 56
const bossHeight = 50
const harpoonDamage = 5
const defeatTicks = 45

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

// The trawler. Now and then (about one level in three) a fishing boat crosses
// the surface and drags a net over the sea floor. It announces itself first.
// The net takes the pearls and enemies in its way and the fish below its top
// edge; the stretch it swept stays barren. Never in the cave or the boss arena.
// phase: none (not this level) | idle | warn | sweep | done
const trawlerChance = 0.34
const trawlerWarnTicks = 60
const trawlerSpeed = 4
const trawlerHullAhead = 70     // the hull is this far in front of the net
const trawlerNetWidth = 12
const trawlerNetTop = Levels.floorTop - 60

function newTrawler(level) {
    const comes = Math.random() < trawlerChance
    return {
        phase: comes ? "idle" : "none",
        at: Math.round(level.length * (0.3 + 0.25 * Math.random())),   // the fish passing this x calls it
        warn: 0,
        x: 0,                 // the net's front edge
        from: 0,              // the swept, barren stretch is from..x
        top: trawlerNetTop
    }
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
        cheats: { speed: false, harpoons: false, shield: false, magnet: false }, // endless power-ups, set from the cheat screen
        cheat: false,         // unlimited lives: a hit never takes the last air
        cheated: false,       // any cheat was on at any point: the run never enters the high scores
        fireCooldown: 0,
        timers: { shield: 0, fin: 0, magnet: 0, rapid: 0 },
        shots: [],            // bubbles and harpoons: {x, y, life, harpoon}
        inks: [],             // ink pellets of squids and the kraken
        harpoons: difficulties[mode].startHarpoons,
        harpoonCooldown: 0,
        caveHinted: false,    // the first glimpse of the cave has been announced (see caveHint)
        cave: null,           // the treasure cave, once the fish has found it (see enterCave)
        boss: null,           // the end of level boss, once the fish is near the end
        trawler: newTrawler(level),
        sonar: level.sonar ? { ring: null, warns: [], pings: 0 } : null,   // see stepHazards
        mines: (level.mines || []).map(m => ({ x: m[0], y: m[1], loose: false })),
        charges: [],          // depth charges falling: {x, y, fuse}
        blasts: [],           // explosions for the view: {x, y, r, age}
        popups: [],           // what a pickup did: {text, x, y, age in ticks, life in ticks}
        job: null,            // a long operation of the application the player waits for (see setJob)
        dying: 0,             // ticks left of the death sequence once air ran out (goes negative while it floats up)
        floating: 0,          // ticks the dead fish has lain at the surface
        shades: null,         // the sunglasses after they come off: {x, y, vx, vy}
        deathBubbles: [],     // air escaping the dying fish: {x, y, r, life}
        items: level.pearls.map(p => ({ x: p[0], y: p[1], got: false })),
        powerups: level.powerups.map(p => ({ type: p.type, x: p.x, y: p.y, got: false })),
        harpoonItems: (level.harpoons || []).filter((h, i) => i % difficulties[mode].harpoonEvery === 0)
                                              .map(h => ({ x: h.x, y: h.y, got: false })),
        enemies: []
    }
    const every = difficulties[mode].extraEvery
    level.enemies.forEach((e, i) => {
        state.enemies.push(makeEnemy(e, i, mode))
        // Hard: a twin further on, a bit higher or lower.
        if (every > 0 && i % every === 1 && e.x + 110 <= level.length - 380) {
            const y = Math.max(20, Math.min(Levels.floorTop - 30, e.y + (i % 4 < 2 ? 25 : -25)))
            state.enemies.push(makeEnemy({ type: e.type, x: e.x + 110, y: y }, level.enemies.length + i, mode))
        }
    })
    return state
}

function makeEnemy(e, i, difficulty) {
    const enemy = { type: e.type, x: e.x, y: e.y, homeX: e.x, homeY: e.y, phase: i * 17, hp: 1, w: 10, h: 9,
                    dead: false, state: "idle", swollen: false, timer: 0 }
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
    } else if (e.type === "shark") {
        enemy.hp = 3
        enemy.w = 22
        enemy.h = 10
    } else if (e.type === "angler") {
        enemy.hp = 3
        enemy.w = 14
        enemy.h = 12
    } else if (e.type === "squid") {
        enemy.hp = 2
        enemy.w = 10
        enemy.h = 12
        enemy.timer = 40 + (i * 7) % 30
    } else if (e.type === "nautilus") {
        enemy.hp = 2
        enemy.w = 14
        enemy.h = 12
        enemy.timer = 90 + (i * 11) % 60   // ticks until the next change
        enemy.state = "out"
        enemy.jet = 0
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
// puffer while it is swollen, a nautilus pulled into its shell.
function untouchable(e) {
    return e.state === "hidden" || e.state === "shell" || (e.type === "puffer" && e.swollen)
}

function updateEnemy(state, e) {
    const fish = state.fish
    const speed = difficulties[normalizeDifficulty(state.difficulty)].enemySpeed
    const t = state.t + e.phase
    if (e.type === "jelly") {
        e.x -= 0.3 * speed
        e.y = e.homeY + Math.sin(t * speed / 20) * 12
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
        e.y = e.homeY + Math.sin(t * speed / 30) * 8
        const near = Math.abs(fish.x - e.x) < 90 && Math.abs(fish.y - e.y) < 70
        e.swollen = near && (t % 120) < 70
    } else if (e.type === "shark") {
        // Drifts along, then charges when the fish is ahead of it in its lane.
        if (e.state === "idle") {
            e.x -= 0.4 * speed
            e.y = e.homeY + Math.sin(t / 25) * 4
            if (fish.x < e.x && e.x - fish.x < 150 && Math.abs(fish.y - e.y) < 30) {
                e.state = "charge"
            }
        } else {
            e.x -= 3.4 * speed
        }
        if (e.x < state.cam - 40) {
            e.dead = true
        }
    } else if (e.type === "angler") {
        // Sways low down, lunges at the fish that comes close, then rests.
        if (e.state === "idle") {
            e.x = e.homeX + Math.sin(t / 40) * 10
            e.y = e.homeY
            if (e.timer > 0) {
                e.timer -= 1
            } else if (Math.abs(fish.x - e.x) < 70 && Math.abs(fish.y - e.y) < 60) {
                e.state = "lunge"
                e.timer = 24
            }
        } else if (e.state === "lunge") {
            e.x += Math.sign(fish.x - e.x) * 2.4 * speed
            e.y += Math.sign(fish.y - e.y) * 1.5
            e.timer -= 1
            if (e.timer <= 0) {
                e.state = "rest"
                e.timer = 60
            }
        } else {
            e.x += Math.sign(e.homeX - e.x) * Math.min(1, Math.abs(e.homeX - e.x))
            e.y += Math.sign(e.homeY - e.y) * Math.min(1, Math.abs(e.homeY - e.y))
            e.timer -= 1
            if (e.timer <= 0) {
                e.state = "idle"
                e.timer = 20
            }
        }
    } else if (e.type === "nautilus") {
        // Drifts slowly with a bob, jets backwards now and then, and
        // pulls into its shell for a while, safe from bubbles.
        e.timer -= 1
        if (e.timer <= 0) {
            if (e.state === "out") {
                e.state = "shell"
                e.timer = Math.round(70 / speed)
            } else {
                e.state = "out"
                e.timer = Math.round(130 / speed)
            }
        }
        if (e.state === "out" && e.jet <= 0 && (state.t + e.phase) % 110 === 0) {
            e.jet = 14
        }
        let dx = -0.25 * speed
        if (e.jet > 0) {
            e.jet -= 1
            dx = 1.8 * speed
        }
        e.x += dx
        e.homeY += 0
        e.y = e.homeY + Math.sin(t * speed / 18) * 8
    } else if (e.type === "squid") {
        // Hovers and spits ink at the fish when it is in range.
        e.x -= 0.15 * speed
        e.y = e.homeY + Math.sin(t * speed / 25) * 10
        e.timer -= 1
        if (e.timer <= 0 && Math.abs(fish.x - e.x) < 150 && e.x - fish.x > -30 && e.x < state.cam + Levels.width) {
            e.timer = Math.round(100 / speed)
            shootInk(state, e.x + 5, e.y + 6, fish.x + 15, fish.y + 8, 1.6)
        }
    }
}

// An ink pellet from (x, y) flying at (tx, ty).
function shootInk(state, x, y, tx, ty, speed) {
    const dx = tx - x
    const dy = ty - y
    const d = Math.max(1, Math.sqrt(dx * dx + dy * dy))
    state.inks.push({ x: x, y: y, vx: dx / d * speed, vy: dy / d * speed, life: 200 })
}

// A pickup shows what it did for popupTicks ticks (0.8 s), at most
// maxPopups at a time; the view lifts the text popupRise pixels meanwhile.
const popupTicks = 24
const popupRise = 12
const maxPopups = 4

// A long operation outside the game (a backup, say) that the player waits
// for. The view hands its progress in through setJob(); the game shows it as
// a boat crossing the surface and, once the job is done, opens a ring of
// bubbles near the fish that leaves the game. Without a job none of this
// exists: state.job stays null.
const boatWidth = 24
const ringSize = 22
const ringDistance = 90

// progress is 0..1, or negative when nobody knows; status is "running",
// "done" or "failed". Returns the events it caused. announce false is for a
// new level of a job that was already done: the ring comes back, the popup
// and the jingle do not.
function setJob(state, progress, status, message, announce) {
    const events = []
    if (!state.job) {
        state.job = { progress: -1, status: "running", message: "", ring: null, left: false }
    }
    const job = state.job
    job.progress = progress < 0 ? -1 : Math.min(1, progress)
    job.message = message
    if (job.status !== "running" || status === "running") {
        return events
    }
    job.status = status
    if (status === "done" && announce !== false) {
        addPopup(state, message, state.fish.x + 15, state.fish.y - 6)
        events.push("jobdone")
    }
    return events
}

// Where the boat is drawn on the screen (not the level): its x follows the
// progress, and with no progress to show it bobs in the middle.
function boatPos(state) {
    const job = state.job
    if (!job) {
        return null
    }
    const room = Levels.width - boatWidth
    if (job.progress < 0) {
        return { x: Math.round(room / 2), y: Math.round(Math.sin(state.t / 12) * 2) }
    }
    return { x: Math.round(job.progress * room), y: Math.round(Math.sin(state.t / 25)) }
}

// The progress indicator of a level is one of these (level.progressStyle):
// the boat on the surface, a lantern fish in the deep, a mini-sub with a cable.
const lanternWidth = 14
const minisubWidth = 20
// The track ends short of the right edge: the sound button sits there.
const progressTrackEnd = Levels.width - 56

function progressStyleOf(state) {
    const style = state.level ? state.level.progressStyle : ""
    return style === "lantern" || style === "minisub" ? style : "boat"
}

// Where the lantern or the mini-sub is for the job of this state: x is the left
// edge, y a small bob, dir 1 going right and -1 going left, and unknown is set
// while the progress is not known: then it wanders to and fro in the middle
// part of the screen instead of advancing. end is where the track stops.
function progressPos(state, style) {
    const job = state.job
    if (!job) { return null }
    const width = style === "minisub" ? minisubWidth : lanternWidth
    const room = progressTrackEnd - width
    if (job.progress < 0) {
        const phase = state.t / 70
        return { x: Math.round(room / 2 + Math.sin(phase) * room * 0.38), y: Math.round(Math.sin(state.t / 12)),
                 dir: Math.cos(phase) >= 0 ? 1 : -1, unknown: true, width: width, end: progressTrackEnd }
    }
    return { x: Math.round(job.progress * room), y: Math.round(Math.sin(state.t / 25)), dir: 1, unknown: false,
             width: width, end: progressTrackEnd }
}

function ringBox(ring) {
    return { x: ring.x + 3, y: ring.y + 3, w: ringSize - 6, h: ringSize - 6 }
}

// Near the fish, on the side it faces, but never on it.
function placeRing(state) {
    const fish = state.fish
    const y = Math.max(24, Math.min(fishLowest - ringSize, fish.y - 6))
    const sides = fish.face > 0 ? [1, -1] : [-1, 1]
    let x = fish.x
    for (const side of sides) {
        const wanted = fish.x + side * ringDistance
        x = Math.max(state.cam + 16, Math.min(state.cam + Levels.width - ringSize - 16, wanted))
        x = Math.max(0, Math.min(state.level.length - ringSize, x))
        if (Math.abs(x - fish.x) >= ringDistance * 0.6) {
            break
        }
    }
    return { x: x, y: y }
}

function stepJob(state, events) {
    const job = state.job
    const cave = state.cave && state.cave.active
    if (!job || job.status !== "done" || cave) {
        return
    }
    if (!job.ring) {
        job.ring = placeRing(state)
    }
    const f = fishBox(state.fish)
    const r = ringBox(job.ring)
    if (!job.left && overlaps(f.x, f.y, f.w, f.h, r.x, r.y, r.w, r.h)) {
        job.left = true
        events.push("jobexit")
    }
}

function addPopup(state, text, x, y, life) {
    state.popups.push({ text: text, x: x, y: y, age: 0, life: life || popupTicks })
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

function collectHarpoon(state, h, events) {
    h.got = true
    state.harpoons += 1
    addPopup(state, "Harpoon", h.x, h.y)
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
    const mode = difficulties[normalizeDifficulty(state.difficulty)]
    state.air -= mode.hitCost
    state.hurt = mode.hurtTicks
    state.fish.vx = -2.5
    events.push("hit")
    if (state.cheat && state.air < 1) {
        state.air = 1
    }
    if (state.air <= 0) {
        dieFish(state, events)
    }
}

// The fish is out of air: the death sequence starts (see stepDeath).
function dieFish(state, events) {
    state.air = 0
    state.status = "over"
    state.dying = deathTicks
    state.hurt = 0
    state.fish.vx = 0
    state.fish.vy = 0
    for (let i = 0; i < 7; ++i) {
        addDeathBubble(state, (i * 37) % 9 - 4, 1 + i % 3)
    }
    events.push("gameover")
}

// The treasure cave. Its mouth is a hole in the sea floor at level.cave.x;
// the fish enters by sinking into it. Inside is a room of one screen with a
// chest and pearls, and a gap in the left wall. Staying longer than
// caveTicks of the difficulty is the end of the fish, unless it is out in time.
// The mouth is about 24 px wide: anywhere over it works, as long as the fish
// is low enough, so it has to be close to the floor but need not touch it.
const caveEntry = 12
const caveEntryHeight = 14
// Seen from this far away (in screen px) the cave glints; the first time it
// scrolls into view a popup says so.
const caveHintTicks = 72
const caveExitX = 6
const caveChestX = 262

function enterCave(state) {
    const mode = difficulties[normalizeDifficulty(state.difficulty)]
    const items = []
    for (let i = 0; i < 14; ++i) {
        items.push({ x: 60 + i * 14, y: 80 + Math.round(Math.sin(i * 0.8) * 24), got: false })
    }
    state.cave = {
        active: true,
        done: false,
        ticks: mode.caveTicks,
        total: mode.caveTicks,
        items: items,
        chest: { x: caveChestX, y: Levels.floorTop - 14, open: false },
        outsideX: state.level.cave.x
    }
    state.fish.x = 44
    state.fish.y = fishLowest - 6
    state.fish.vx = 0
    state.fish.vy = 0
    state.fish.face = 1
    state.shots = []
    state.inks = []
}

// The first time the cave comes into view in a level, a short popup at the hole.
function caveHint(state) {
    const level = state.level
    if (state.caveHinted || !level.cave || state.boss || (state.cave && state.cave.done)) {
        return
    }
    const sx = level.cave.x - state.cam
    if (sx > 24 && sx < Levels.width - 24) {
        state.caveHinted = true
        addPopup(state, "Something glints below…", level.cave.x, Levels.floorTop - 6, caveHintTicks)
    }
}

function leaveCave(state) {
    state.cave.active = false
    state.cave.done = true
    state.fish.x = state.cave.outsideX - 12
    state.fish.y = fishLowest - 30
    state.fish.vx = 0
    state.fish.vy = 0
    state.cam = Math.max(0, Math.min(state.level.length - Levels.width, state.fish.x - 110))
}

function collectPearl(state, p, events) {
    const mode = difficulties[normalizeDifficulty(state.difficulty)]
    p.got = true
    state.pearls += 1
    state.score += 10
    events.push("pearl")
    addPopup(state, "+10", p.x, p.y)
    if (state.pearls % mode.pearlRefill === 0 && state.air < mode.maxAir) {
        state.air += 1
    }
}

// One tick inside the cave: just swimming, no enemies and no current.
function stepCave(state, input, events) {
    const cave = state.cave
    const fish = state.fish
    const boost = state.timers.fin > 0 ? 1.6 : 1
    fish.vx = (fish.vx + input.ax * 0.18 * boost) * 0.94
    fish.vy = (fish.vy + input.ay * 0.16 * boost) * 0.92 + 0.004
    if (input.ax !== 0) {
        fish.face = input.ax > 0 ? 1 : -1
    }
    fish.x += fish.vx
    fish.y += fish.vy
    fish.y = Math.max(14, Math.min(fishLowest, fish.y))
    fish.x = Math.max(0, Math.min(Levels.width - fishWidth - 4, fish.x))

    if (fish.x <= caveExitX && fish.y >= fishLowest - 34) {
        leaveCave(state)
        return
    }
    const box = fishBox(fish)
    for (const p of cave.items) {
        if (!p.got && overlaps(box.x, box.y, box.w, box.h, p.x - 5, p.y - 5, 10, 10)) {
            collectPearl(state, p, events)
        }
    }
    const chest = cave.chest
    if (!chest.open && overlaps(box.x, box.y, box.w, box.h, chest.x - 10, chest.y - 8, 20, 16)) {
        chest.open = true
        events.push("powerup")
        addPopup(state, "Treasure!", chest.x, chest.y - 10)
        // The pearls fly out in an arc.
        for (let i = 0; i < 10; ++i) {
            cave.items.push({ x: chest.x - 36 + i * 8, y: chest.y - 14 - Math.round(Math.sin(i / 9 * Math.PI) * 30), got: false })
        }
    }
    cave.ticks -= 1
    if (cave.ticks <= 0) {
        if (state.cheat) {
            cave.ticks = cave.total
            state.air = difficulties[normalizeDifficulty(state.difficulty)].maxAir
        } else {
            events.push("hit")
            dieFish(state, events)
        }
    }
}

// How a fish dies: a jolt, it blanches, rolls belly up, its air escapes
// and the gas in its swim bladder carries it up. deathTicks is 3.5 s.
const deathTicks = 105
const deathFlashTicks = 12
const deathRollTicks = 30
const deathPaleTicks = 58
const deathRiseAt = 42
// After the sequence the fish keeps rising: the game ends once it has lain
// at the surface a moment, or after deathMaxTicks whatever happens.
const deathSurface = 8
const deathFloatTicks = 25
const deathMaxTicks = 420
// The lowest the fish swims: low enough that its bubbles hit a crab.
const fishLowest = Levels.floorTop - 15
const shadesFallAt = 14
const blubAt = 64

function deathElapsed(state) {
    return state.status === "over" ? deathTicks - state.dying : 0
}

function deathDone(state) {
    return state.status === "over" && state.dying <= 0
        && (state.floating >= deathFloatTicks || deathElapsed(state) >= deathMaxTicks)
}

// 0 upright, 1 belly up.
function deathRoll(state) {
    const p = (deathElapsed(state) - deathFlashTicks) / deathRollTicks
    const c = Math.max(0, Math.min(1, p))
    return c * c * (3 - 2 * c)
}

// 0 coloured, 1 grey.
function deathPale(state) {
    return Math.max(0, Math.min(1, (deathElapsed(state) - deathFlashTicks) / deathPaleTicks))
}

function deathFlash(state) {
    return state.status === "over" && deathElapsed(state) < deathFlashTicks
}

// How dark the water turns around the fish, 0 to 0.55.
function deathDarkness(state) {
    return state.status === "over" ? Math.min(0.55, 0.55 * deathElapsed(state) / 60) : 0
}

function addDeathBubble(state, dx, r) {
    const f = state.fish
    state.deathBubbles.push({ x: f.x + 23 + dx, y: f.y + 7, r: r, life: 70 })
}

function stepDeath(state, events) {
    const fish = state.fish
    const elapsed = deathTicks - state.dying
    state.dying -= 1
    for (const q of state.popups) {
        q.age += 1
    }
    state.popups = state.popups.filter(q => q.age < q.life)

    if (elapsed === shadesFallAt) {
        state.shades = { x: fish.x + 21.5, y: fish.y + 2.5, vx: 0.5, vy: -1.4 }
    }
    if (state.shades) {
        const sh = state.shades
        sh.vy = Math.min(1.1, sh.vy + 0.07)
        sh.vx *= 0.96
        sh.x += sh.vx + Math.sin(state.t * 0.25) * 0.4
        sh.y = Math.min(Levels.floorTop - 3, sh.y + sh.vy)
    }

    if (elapsed < deathRiseAt) {
        // The jolt sinks it a little before the roll.
        fish.vy = Math.min(0.5, fish.vy + 0.04)
    } else {
        fish.vy = Math.max(-1.1, fish.vy - 0.03)
    }
    fish.y = Math.max(deathSurface, Math.min(fishLowest, fish.y + fish.vy))
    if (fish.y <= deathSurface) {
        fish.vy = 0
        state.floating += 1
    }

    if (elapsed > deathFlashTicks && elapsed < blubAt && elapsed % 7 === 0) {
        addDeathBubble(state, elapsed % 3 - 1, 1)
    }
    if (elapsed === blubAt) {
        addDeathBubble(state, 0, 4)
        events.push("blub")
    }
    for (const b of state.deathBubbles) {
        b.life -= 1
        b.y -= 0.6 + b.r * 0.25
        b.x += Math.sin((state.t + b.life) * 0.3) * 0.35
    }
    state.deathBubbles = state.deathBubbles.filter(b => b.life > 0 && b.y > -8)
}

// input: {ax, ay, fire}, ax and ay between -1 and 1. Returns the events.
function step(state, input) {
    const events = []
    state.t += 1
    const fish = state.fish
    const level = state.level

    if (state.status === "over") {
        stepDeath(state, events)
        return events
    }
    if (state.status === "levelend") {
        return events
    }

    for (const q of state.popups) {
        q.age += 1
    }
    state.popups = state.popups.filter(q => q.age < q.life)

    // A ticked cheat keeps its power-up full: it never runs down.
    const endless = { fin: state.cheats.speed, shield: state.cheats.shield, magnet: state.cheats.magnet }
    for (const k of ["shield", "fin", "magnet", "rapid"]) {
        if (endless[k]) {
            state.timers[k] = powerupTicksFor(state.difficulty, k)
        } else if (state.timers[k] > 0) {
            state.timers[k] -= 1
        }
    }
    if (state.hurt > 0) {
        state.hurt -= 1
    }
    if (state.fireCooldown > 0) {
        state.fireCooldown -= 1
    }

    stepJob(state, events)

    if (state.cave && state.cave.active) {
        stepCave(state, input, events)
        return events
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
    fish.y = Math.max(14, Math.min(fishLowest, fish.y))
    fish.x = Math.max(state.cam + 4, Math.min(state.cam + Levels.width - fishWidth - 4, fish.x))
    fish.x = Math.max(0, Math.min(level.length, fish.x))

    if (state.boss) {
        // The arena: the camera stops at the end and the fish stays in front of the boss.
        state.cam += ((level.length - Levels.width) - state.cam) * 0.15
        fish.x = Math.max(level.length - Levels.width + 4, Math.min(bossHome(state) - fishWidth - 2, fish.x))
    } else {
        state.cam += ((fish.x - 110) - state.cam) * 0.06
    }
    state.cam = Math.max(0, Math.min(level.length - Levels.width, state.cam))

    // Bubbles out of the fish's mouth.
    if (input.fire && state.fireCooldown === 0) {
        state.fireCooldown = state.timers.rapid > 0 ? 5 : 12
        state.shots.push({ x: fish.x + 28, y: fish.y + 8, life: 40 })
        events.push("shoot")
    }
    // Harpoons: few, fast and heavy.
    if (state.harpoonCooldown > 0) {
        state.harpoonCooldown -= 1
    }
    if (state.cheats.harpoons && state.harpoons < 1) {
        state.harpoons = 1
    }
    if (input.harpoon && state.harpoonCooldown === 0 && state.harpoons > 0) {
        if (!state.cheats.harpoons) {
            state.harpoons -= 1
        }
        state.harpoonCooldown = 20
        state.shots.push({ x: fish.x + 28, y: fish.y + 6, life: 90, harpoon: true })
        events.push("shoot")
    }
    const box = fishBox(fish)

    for (const s of state.shots) {
        s.x += s.harpoon ? 4.5 : 3.2
        s.life -= 1
        if (state.boss && state.boss.dying === 0 && s.life > 0) {
            const bb = bossBox(state.boss)
            if (overlaps(s.x - 3, s.y - 2, 6, 4, bb.x, bb.y, bb.w, bb.h)) {
                s.life = 0
                // The U-boat's weak spot is the conning tower and hatch, the top of it.
                const weak = state.boss.type === "uboat" && s.y < bb.y + bb.h * 0.4 ? 2 : 1
                hitBoss(state, (s.harpoon ? harpoonDamage : 1) * weak, events)
            }
        }
        for (const e of state.enemies) {
            if (e.dead || s.life <= 0) {
                continue
            }
            const b = enemyBox(e)
            if (overlaps(s.x - 2, s.y - 2, 4, 4, b.x, b.y, b.w, b.h)) {
                s.life = 0
                if (s.harpoon || !untouchable(e)) {
                    e.hp -= s.harpoon ? 99 : 1
                    if (e.hp <= 0) {
                        e.dead = true
                        state.score += 50
                        events.push("pop")
                    }
                } else if (e.state === "shell") {
                    events.push("tink")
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
    updateInks(state, box, events)
    if (state.boss) {
        updateBoss(state, box, events)
    }
    if (state.status === "over") {
        return events
    }
    stepHazards(state, box, events)
    if (state.status === "over") {
        return events
    }

    stepTrawler(state, box, events)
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
            collectPearl(state, p, events)
        }
    }
    for (const p of state.powerups) {
        if (!p.got && overlaps(box.x, box.y, box.w, box.h, p.x - 6, p.y - 6, 12, 12)) {
            collectPowerup(state, p, events)
        }
    }

    for (const h of state.harpoonItems) {
        if (!h.got && overlaps(box.x, box.y, box.w, box.h, h.x - 6, h.y - 6, 12, 12)) {
            collectHarpoon(state, h, events)
        }
    }

    // The cave: sink into its mouth on the sea floor.
    if (level.cave && !state.boss && !(state.cave && state.cave.done) && state.status === "playing"
            && Math.abs(fish.x + fishWidth / 2 - level.cave.x) < caveEntry && fish.y >= fishLowest - caveEntryHeight) {
        enterCave(state)
        return events
    }
    caveHint(state)
    if (!state.boss && fish.x >= level.length - arenaStart) {
        state.boss = makeBoss(state)
    }
    return events
}

function stepTrawler(state, box, events) {
    const tr = state.trawler
    if (tr.phase === "none" || tr.phase === "done") {
        return
    }
    if (state.boss) {
        tr.phase = "done"
        return
    }
    const fish = state.fish
    if (tr.phase === "idle") {
        if (fish.x >= tr.at) {
            tr.phase = "warn"
            tr.warn = trawlerWarnTicks
            addPopup(state, "Trawler!", fish.x, fish.y - 12)
            events.push("blub")
        }
        return
    }
    if (tr.phase === "warn") {
        tr.x = state.cam - trawlerHullAhead + 4      // the hull shows at the left edge
        tr.warn -= 1
        if (tr.warn % 20 === 0) {
            events.push("blub")
        }
        if (tr.warn <= 0) {
            tr.phase = "sweep"
            tr.from = Math.max(0, tr.x)
        }
        return
    }
    tr.x += trawlerSpeed
    const nx = tr.x - trawlerNetWidth
    const ny = tr.top
    const nh = Levels.floorTop + 10 - ny
    for (const e of state.enemies) {
        if (!e.dead) {
            const b = enemyBox(e)
            if (overlaps(nx, ny, trawlerNetWidth, nh, b.x, b.y, b.w, b.h)) {
                e.dead = true
            }
        }
    }
    state.enemies = state.enemies.filter(e => !e.dead)
    for (const p of state.items) {
        if (!p.got && p.y + 5 >= ny && p.x > tr.from - 20 && p.x - 5 <= tr.x) {
            p.got = true      // swept up, nobody scores it
        }
    }
    for (const p of state.powerups) {
        if (!p.got && p.y + 6 >= ny && p.x - 6 <= tr.x && p.x > tr.from - 20) {
            p.got = true
        }
    }
    if (overlaps(nx, ny, trawlerNetWidth, nh, box.x, box.y, box.w, box.h)) {
        events.push("hit")
        if (state.cheat) {
            fish.y = ny - fishHeight - 4       // hauled up and out of the net
            state.hurt = 40
        } else {
            dieFish(state, events)
            return
        }
    }
    if (tr.x - nx > 0 && tr.x > state.cam + Levels.width + trawlerHullAhead) {
        tr.phase = "done"
    }
}

function bossBox(b) {
    return { x: b.x + 4, y: b.y + 4, w: b.w - 8, h: b.h - 8 }
}

// The end of level bosses. hp scales the difficulty's krakenHp; name is what the arena
// announces and what the defeat popup says. Every boss has its own attack pattern.
const bossTypes = {
    orca: { name: "Orca", w: 64, h: 30, hp: 0.85 },
    ship: { name: "Ghost ship", w: 64, h: 44, hp: 1.0 },
    uboat: { name: "U-boat", w: 72, h: 32, hp: 0.8 },
    kraken: { name: "Kraken", w: bossWidth, h: bossHeight, hp: 1.0 }
}

// Where a boss waits, and the fish may not pass.
function bossHome(state) {
    return state.level.length - 90
}

// The boss of this level and difficulty: tougher with every level.
function makeBoss(state) {
    const mode = difficulties[normalizeDifficulty(state.difficulty)]
    const li = state.levelIndex
    const type = bossTypes[state.level.boss] ? state.level.boss : "kraken"
    const t = bossTypes[type]
    const hp = Math.round(mode.krakenHp * t.hp * (1 + 0.35 * li))
    return { type: type, name: t.name, w: t.w, h: t.h, x: bossHome(state), y: 50, hp: hp, maxHp: hp,
             flash: 0, dying: 0, intro: 90,
             rate: Math.round(mode.krakenRate * (1 - 0.12 * li)), timer: 60, attacks: 0,
             sweep: { y: 0, warn: 0, active: 0 }, washTimer: mode.krakenWash, washed: 0,
             phase: "idle", warn: 0, warnY: 0 }
}

function hitBoss(state, damage, events) {
    const b = state.boss
    b.hp -= damage
    b.flash = 4
    events.push("pop")
    if (b.hp <= 0) {
        b.hp = 0
        b.dying = defeatTicks
        b.sweep.warn = 0
        b.sweep.active = 0
        b.warn = 0
        state.inks = []
        state.score += 500 * (state.levelIndex + 1)
        addPopup(state, b.name + " defeated", Math.max(state.cam + 20, b.x - 40), b.y)
        events.push("powerup")
    }
}

function updateInks(state, box, events) {
    for (const k of state.inks) {
        k.x += k.vx
        k.y += k.vy
        k.life -= 1
        const r = k.kind === "torpedo" ? 4 : 2
        if (overlaps(box.x, box.y, box.w, box.h, k.x - r, k.y - r, 2 * r, 2 * r)) {
            k.life = 0
            hurtFish(state, events)
        }
        for (const s of state.shots) {
            if (s.life > 0 && !s.harpoon && overlaps(s.x - 2, s.y - 2, 4, 4, k.x - r - 1, k.y - r - 1, 2 * r + 2, 2 * r + 2)) {
                s.life = 0
                k.life = 0
            }
        }
    }
    state.inks = state.inks.filter(k => k.life > 0 && k.y > -10 && k.y < Levels.height + 10)
}

// A torpedo is an ink pellet that is bigger and slower to dodge: bubbles still stop it.
function shootTorpedo(state, x, y, tx, ty, speed) {
    shootInk(state, x, y, tx, ty, speed)
    const k = state.inks[state.inks.length - 1]
    k.kind = "torpedo"
    k.life = 320
}

// ---- The U-boat level: sonar, mines on chains and depth charges. Everything is
// driven by state.t, so it is the same every run.
const sonarEvery = 150
const sonarSpeed = 2.4
const sonarReach = 340
const sonarWarn = 30
const chargeEvery = 210

// A blast at (x, y): enemies within r are lost, the fish is hurt within r too.
function detonate(state, x, y, r, events) {
    state.blasts.push({ x: x, y: y, r: r, age: 0 })
    events.push("pop")
    for (const e of state.enemies) {
        if (e.dead) {
            continue
        }
        const b = enemyBox(e)
        if (Math.abs(b.x + b.w / 2 - x) < r && Math.abs(b.y + b.h / 2 - y) < r) {
            e.dead = true
            state.score += 50
        }
    }
    const f = fishBox(state.fish)
    if (Math.abs(f.x + f.w / 2 - x) < r * 0.8 && Math.abs(f.y + f.h / 2 - y) < r * 0.8) {
        hurtFish(state, events)
    }
}

function stepHazards(state, box, events) {
    const level = state.level
    const quiet = !!state.boss
    const cx = box.x + box.w / 2
    const cy = box.y + box.h / 2

    const sn = state.sonar
    if (sn && !quiet) {
        if (state.t >= 90 && state.t % sonarEvery === 0) {
            sn.ring = { x: state.cam + Levels.width, y: 40 + (sn.pings % 4) * 30, r: 0, hit: false }
            sn.pings += 1
        }
        const ring = sn.ring
        if (ring) {
            ring.r += sonarSpeed
            const d = Math.sqrt((cx - ring.x) * (cx - ring.x) + (cy - ring.y) * (cy - ring.y))
            if (!ring.hit && Math.abs(d - ring.r) < 5) {
                ring.hit = true
                sn.warns.push({ x: cx, y: cy, ox: ring.x, oy: ring.y, age: 0 })
            }
            if (ring.r > sonarReach) {
                sn.ring = null
            }
        }
    }
    if (sn) {
        for (const w of sn.warns) {
            w.age += 1
            if (w.age === sonarWarn) {
                shootTorpedo(state, w.ox, w.oy, w.x, w.y, 2.4)
            }
        }
        sn.warns = sn.warns.filter(w => w.age < sonarWarn)
    }

    for (const m of state.mines) {
        if (m.loose) {
            m.x -= 0.3
            m.y = Math.min(Levels.floorTop - 6, m.y + 0.2)
        }
        let boom = overlaps(box.x, box.y, box.w, box.h, m.x - 6, m.y - 6, 12, 12)
        for (const s of state.shots) {
            if (!boom && s.life > 0 && overlaps(s.x - 2, s.y - 2, 4, 4, m.x - 6, m.y - 6, 12, 12)) {
                s.life = 0
                boom = true
            }
        }
        if (boom) {
            m.gone = true
            detonate(state, m.x, m.y, 40, events)
        }
    }
    state.mines = state.mines.filter(m => !m.gone)

    if (level.charges && !quiet && !(state.cave && state.cave.active)
            && state.t >= 120 && state.t % chargeEvery === 0) {
        const burst = Math.floor(state.t / chargeEvery)
        for (let i = 0; i < 3; i++) {
            state.charges.push({ x: state.cam + 40 + (burst * 97) % 160 + i * 45, y: -8,
                                 fuse: 60 + (burst * 37 + i * 23) % 80 })
        }
    }
    for (const c of state.charges) {
        c.y += 1.4
        const hitFish = overlaps(box.x, box.y, box.w, box.h, c.x - 4, c.y - 4, 8, 8)
        if (hitFish || c.y >= c.fuse || c.y >= Levels.floorTop) {
            c.gone = true
            detonate(state, c.x, c.y, 30, events)
        }
    }
    state.charges = state.charges.filter(c => !c.gone)

    for (const b of state.blasts) {
        b.age += 1
    }
    state.blasts = state.blasts.filter(b => b.age < 10)
    state.enemies = state.enemies.filter(e => !e.dead)
}

function updateBoss(state, box, events) {
    const b = state.boss
    const mode = difficulties[normalizeDifficulty(state.difficulty)]
    if (b.flash > 0) {
        b.flash -= 1
    }
    if (b.intro > 0) {
        b.intro -= 1
    }
    if (b.dying > 0) {
        b.dying -= 1
        if (b.dying === 0) {
            state.status = "levelend"
            events.push("levelend")
        }
        return
    }

    if (b.type === "orca") {
        updateOrca(state, box, events)
    } else if (b.type === "ship") {
        updateShip(state, events)
    } else if (b.type === "uboat") {
        updateUboat(state, events)
    } else {
        updateKraken(state, box, events)
    }

    // Harpoons wash into the arena.
    b.washTimer -= 1
    if (b.washTimer <= 0 && b.washed < mode.krakenWashMax) {
        b.washTimer = mode.krakenWash
        b.washed += 1
        state.harpoonItems.push({ x: state.cam + 70 + (state.t * 7) % 120,
                                  y: 30 + (state.t * 13) % 90, got: false })
    }

    if (overlaps(box.x, box.y, box.w, box.h, b.x + 4, b.y + 4, b.w - 8, b.h - 8)) {
        hurtFish(state, events)
    }
}

// The kraken: ink, a tentacle sweep that follows the fish and strikes, jellies later on.
function updateKraken(state, box, events) {
    const b = state.boss
    const mode = difficulties[normalizeDifficulty(state.difficulty)]
    const fish = state.fish
    b.y = 50 + Math.sin(state.t / 25) * 20

    // The tentacle sweep follows the fish, then locks and strikes.
    const sw = b.sweep
    if (sw.warn > 0) {
        if (sw.warn > 6) {
            sw.y = fish.y + 8
        }
        sw.warn -= 1
        if (sw.warn === 0) {
            sw.active = 20
        }
    } else if (sw.active > 0) {
        sw.active -= 1
        if (overlaps(box.x, box.y, box.w, box.h, b.x - 200, sw.y - 5, 200, 10)) {
            hurtFish(state, events)
        }
    }

    b.timer -= 1
    if (b.timer <= 0) {
        b.timer = b.rate
        const kind = b.attacks % 3
        b.attacks += 1
        const cy = b.y + b.h / 2
        if (kind === 1 && sw.warn === 0 && sw.active === 0) {
            sw.y = fish.y + 8
            sw.warn = mode.krakenWarn
        } else if (kind === 2 && state.levelIndex >= 1) {
            const alive = state.enemies.filter(e => !e.dead).length
            if (alive < 4) {
                state.enemies.push(makeEnemy({ type: "jelly", x: b.x - 20, y: cy }, 40 + b.attacks,
                                             state.difficulty))
            }
        } else {
            for (const d of [-22, 0, 22]) {
                shootInk(state, b.x, cy, fish.x + 15, fish.y + 8 + d, 1.8)
            }
        }
    }
}

const orcaChargeSpeed = 5.5
const orcaReturnSpeed = 3

// The orca: waits level with the fish, shows a red line where it will go, then charges
// straight across the arena, comes back in from the right, and spits water in between.
function updateOrca(state, box, events) {
    const b = state.boss
    const mode = difficulties[normalizeDifficulty(state.difficulty)]
    const fish = state.fish
    const home = bossHome(state)
    const follow = () => {
        const want = Math.max(14, Math.min(Levels.floorTop - b.h - 2, fish.y + 8 - b.h / 2))
        b.y += (want - b.y) * 0.08
    }
    if (b.phase === "idle") {
        b.x = home
        follow()
        b.timer -= 1
        if (b.timer <= 0) {
            b.timer = b.rate
            const kind = b.attacks % 3
            b.attacks += 1
            if (kind === 1) {
                for (const d of [-22, 0, 22]) {
                    shootInk(state, b.x, b.y + b.h / 2, fish.x + 15, fish.y + 8 + d, 2)
                }
            } else {
                b.phase = "warn"
                b.warn = mode.krakenWarn
                b.warnY = b.y + b.h / 2
            }
        }
    } else if (b.phase === "warn") {
        if (b.warn > 6) {
            follow()
            b.warnY = b.y + b.h / 2
        }
        b.warn -= 1
        if (b.warn <= 0) {
            b.phase = "charge"
        }
    } else if (b.phase === "charge") {
        b.x -= orcaChargeSpeed
        if (b.x < state.cam - b.w - 10) {
            b.phase = "return"
            b.x = state.cam + Levels.width + 20
        }
    } else {
        b.x -= orcaReturnSpeed
        follow()
        if (b.x <= home) {
            b.x = home
            b.phase = "idle"
        }
    }
}

// The ghost ship: rolls on the surface, lets barrels fall from the sky above the fish,
// fires its ghost cannon in a spread, and floats a ghost (a jelly) out of the hull.
function updateShip(state, events) {
    const b = state.boss
    const fish = state.fish
    b.y = 14 + Math.sin(state.t / 30) * 4
    b.timer -= 1
    if (b.timer <= 0) {
        b.timer = b.rate
        const kind = b.attacks % 3
        b.attacks += 1
        const alive = state.enemies.filter(e => !e.dead).length
        if (kind === 1) {
            for (const d of [-22, 0, 22]) {
                shootInk(state, b.x, b.y + b.h / 2, fish.x + 15, fish.y + 8 + d, 2.2)
            }
        } else if (kind === 2 && alive < 4) {
            state.enemies.push(makeEnemy({ type: "jelly", x: b.x - 20, y: b.y + b.h }, 40 + b.attacks,
                                         state.difficulty))
        } else {
            for (const d of [-40, 0, 40]) {
                const x = Math.max(state.cam + 10, fish.x + 15 + d)
                shootInk(state, x, 8, x, 200, 1.8)
            }
        }
    }
}

// The U-boat: glides up and down, telegraphs a torpedo (or two), drops mines.
function updateUboat(state, events) {
    const b = state.boss
    const fish = state.fish
    b.y = 50 + Math.sin(state.t / 70) * 40
    b.x = bossHome(state) + 5 + Math.sin(state.t / 90) * 5
    b.timer -= 1
    if (b.timer <= 0) {
        b.timer = b.rate
        const kind = b.attacks % 3
        b.attacks += 1
        if (kind === 1) {
            const loose = state.mines.filter(m => m.loose).length
            if (loose < 4) {
                state.mines.push({ x: b.x + 10, y: b.y + b.h, loose: true })
            }
        } else {
            b.warn = 30
            b.warnY = fish.y + 8
            b.volley = kind === 2 ? 2 : 1
        }
    }
    if (b.warn > 0) {
        b.warn -= 1
        if (b.warn === 0) {
            const spread = b.volley === 2 ? [-18, 18] : [0]
            for (const d of spread) {
                shootTorpedo(state, b.x, b.y + b.h / 2, b.x - 200, b.warnY + d, 2.4)
            }
        }
    }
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

// Suspending a game: serialize() makes a plain object that survives
// JSON.stringify, restore() puts it back into a state that newState() made
// for the same level. Not carried: the level itself (it is found again from
// levelIndex), the popups (a text that was fading anyway), the job (the view
// asks the application for it again), and the death effects (shades and
// deathBubbles: a dying game is never suspended).
const suspendVersion = 1
const suspendSkipped = ["level", "popups", "job", "shades", "deathBubbles"]

function serialize(state) {
    const copy = {}
    for (const k of Object.keys(state)) {
        if (suspendSkipped.indexOf(k) < 0) {
            copy[k] = state[k]
        }
    }
    return { version: suspendVersion, state: JSON.parse(JSON.stringify(copy)) }
}

function sameKind(a, b) {
    if (a === null || b === null) {
        return a === b
    }
    if (Array.isArray(a) || Array.isArray(b)) {
        return Array.isArray(a) && Array.isArray(b)
    }
    return typeof a === typeof b
}

// Whether the saved state fits the fresh one: same keys, same kinds of
// values, same number of pearls, powerups and so on.
function fitsState(fresh, saved) {
    for (const k of Object.keys(fresh)) {
        if (suspendSkipped.indexOf(k) >= 0) {
            continue
        }
        if (!(k in saved)) {
            return false
        }
        const f = fresh[k]
        const s = saved[k]
        if (f === null && k !== "boss" && k !== "cave" && k !== "sonar") {
            continue
        }
        if (f === null || s === null) {
            // boss, cave and sonar may be there or not
            if (s !== null && (typeof s !== "object" || Array.isArray(s))) {
                return false
            }
            continue
        }
        if (!sameKind(f, s)) {
            return false
        }
        if (typeof f === "number" && !isFinite(s)) {
            return false
        }
        if (Array.isArray(s)) {
            for (const e of s) {
                if (e === null || typeof e !== "object" || (typeof e.x !== "number" && k !== "warns")) {
                    return false
                }
            }
        } else if (typeof f === "object") {
            for (const kk of Object.keys(f)) {
                if (!(kk in s) || !sameKind(f[kk], s[kk])) {
                    return false
                }
            }
        }
    }
    return true
}

// Puts a suspended game into state, which newState() made for the same
// level and difficulty (see savedLevel). Returns false and leaves state
// alone when the data is of another version or does not fit.
function restore(state, saved) {
    try {
        if (!saved || typeof saved !== "object" || saved.version !== suspendVersion
                || !saved.state || typeof saved.state !== "object") {
            return false
        }
        const data = saved.state
        if (data.levelIndex !== state.levelIndex || data.difficulty !== state.difficulty
                || data.status !== "playing" || !fitsState(state, data)) {
            return false
        }
        for (const k of Object.keys(state)) {
            if (suspendSkipped.indexOf(k) < 0) {
                state[k] = data[k]
            }
        }
        state.popups = []
        state.shades = null
        state.deathBubbles = []
        return true
    } catch (e) {
        return false
    }
}

// The level and difficulty a suspended game is of, or null if it is not one:
// what the view needs to make the state restore() fills.
function savedLevel(saved) {
    if (!saved || typeof saved !== "object" || saved.version !== suspendVersion
            || !saved.state || typeof saved.state !== "object") {
        return null
    }
    const i = saved.state.levelIndex
    if (!Number.isInteger(i) || i < 0 || i >= Levels.levels.length) {
        return null
    }
    return { levelIndex: i, difficulty: saved.state.difficulty }
}
