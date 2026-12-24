// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

.pragma library
.import "GameLevels.js" as Levels
.import "GameScenery.js" as Scenery

// The ending: a rescue dash to Verne's Nautilus, the ride, Atlantis with the
// pearls counted into the treasure hall, the captain's salute and the credits.
// Everything here is plain data and drawing on the 320x180 picture; the view
// decides when each stage starts and when the high-score entry comes in.

const width = Levels.width
const height = Levels.height

const dashBreath = 660          // ticks of breath for the dash (22 s, very generous)
const hatchAppears = 50         // ticks until the Nautilus shows its hatch
const hatchX = 262
const hatchY = 118
const rideTicks = 420
const skipAfter = 30            // ticks before a cutscene may be skipped
const pearlsPerTick = 2
const cityHold = 150            // the counting never ends before this many ticks
const nemoTicks = 330
const creditsSpeed = 0.5        // pixels per tick

const creditLines = [
    "SEABASS", "",
    "A deep sea escape", "",
    "You: the seabass",
    "The reef, the kelp, the deep",
    "and the wreck: your friends and foes", "",
    "Thanks for playing", "",
    "The sea keeps what it loves", "",
    "A Seabass game"
]

const atlantisTheme = {
    bands: ["#0b4f5e", "#0f6b73", "#138582", "#1a9d8d", "#27b39a", "#3cc9a8"],
    ray: "rgba(255, 236, 160, 0.16)",
    shimmer: "rgba(255, 244, 200, 0.12)",
    farRock: "#0a3d4a",
    plankton: "#ffe9a0",
    kelp: "#1d8f6c",
    kelpCount: 0,
    floor: "#d8b75a",
    floorSpeckles: "#fff0b0",
    rock: "#8c6d2a",
    floorDecor: "none",
    scenery: "none"
}

function newEnding(pearls, score, cavesFound) {
    return {
        stage: "dash",          // dash | ride | city | hall | nemo | credits | done
        t: 0,
        pearls: Math.max(0, pearls | 0),
        score: Math.max(0, score | 0),
        shown: 0,
        secret: cavesFound >= 4,
        breath: dashBreath,
        fish: { x: 36, y: 60, vx: 0, vy: 0 },
        saved: false,
        retries: 0,
        scroll: 0
    }
}

function setStage(e, stage) {
    e.stage = stage
    e.t = 0
}

function restartDash(e) {
    e.breath = dashBreath
    e.fish = { x: 36, y: 60, vx: 0, vy: 0 }
    e.t = 0
    e.retries += 1
}

function hatchPosition(e) {
    // The Nautilus glides in from the right and stops with its hatch open.
    const arrive = Math.min(1, Math.max(0, (e.t - hatchAppears) / 70))
    return { x: hatchX + (1 - arrive) * 90, y: hatchY, open: arrive >= 1 }
}

// One logic tick. Returns a list of events:
// "failed" (the dash ran out of breath), "saved", "counted" (the pearl count is done),
// "pearl" (one more pearl counted), "creditsdone".
function step(e, input) {
    const events = []
    e.t += 1
    e.scroll += 5
    if (e.stage === "dash") {
        const f = e.fish
        const ax = input ? input.ax : 0
        const ay = input ? input.ay : 0
        // The wreck's drag pulls the fish down and back. The fish is much faster.
        f.vx = ax * 2.6 - 0.35
        f.vy = ay * 2.4 + 0.9
        f.x = Math.max(6, Math.min(width - 34, f.x + f.vx))
        f.y = Math.max(8, Math.min(height - 20, f.y + f.vy))
        // Deeper than the safe water, the breath goes faster.
        e.breath -= f.y > height - 40 ? 2 : 1
        const h = hatchPosition(e)
        if (h.open && f.x + 30 >= h.x - 4 && f.x <= h.x + 36 && f.y + 16 >= h.y - 14 && f.y <= h.y + 16) {
            e.saved = true
            setStage(e, "ride")
            events.push("saved")
        } else if (e.breath <= 0) {
            events.push("failed")
        }
    } else if (e.stage === "ride") {
        if (e.t >= rideTicks) {
            setStage(e, "city")
        }
    } else if (e.stage === "city") {
        if (e.shown < e.pearls) {
            e.shown = Math.min(e.pearls, e.shown + pearlsPerTick)
            events.push("pearl")
        }
        if (e.shown >= e.pearls && e.t >= cityHold) {
            events.push("counted")
        }
    } else if (e.stage === "nemo") {
        if (e.t >= nemoTicks) {
            setStage(e, "credits")
        }
    } else if (e.stage === "credits") {
        if (creditsDone(e)) {
            setStage(e, "done")
            events.push("creditsdone")
        }
    }
    return events
}

function creditsDone(e) {
    return e.t * creditsSpeed > height + creditLines.length * 14 + 20
}

function canSkip(e) {
    return e.t >= skipAfter && (e.stage === "ride" || e.stage === "city" || e.stage === "nemo" || e.stage === "credits")
}

// Skip the current cutscene: returns true when it did something.
function skip(e) {
    if (!canSkip(e)) {
        return false
    }
    if (e.stage === "ride") {
        setStage(e, "city")
    } else if (e.stage === "city") {
        e.shown = e.pearls
        e.t = Math.max(e.t, cityHold)
    } else if (e.stage === "nemo") {
        setStage(e, "credits")
    } else if (e.stage === "credits") {
        setStage(e, "done")
    }
    return true
}

function displayScore(e) {
    if (e.pearls <= 0) {
        return e.score
    }
    return Math.round(e.score * e.shown / e.pearls)
}

// ---------------------------------------------------------------- drawing

// Like box, but on the half unit grid of the 2x canvas (the hi-bit details).
function hbox(ctx, x, y, w, h, c) {
    ctx.fillStyle = c
    ctx.fillRect(Math.round(x * 2) / 2, Math.round(y * 2) / 2, w, h)
}

function box(ctx, x, y, w, h, c) {
    ctx.fillStyle = c
    ctx.fillRect(Math.round(x), Math.round(y), w, h)
}

function disc(ctx, cx, cy, r, c) {
    ctx.fillStyle = c
    for (let dy = -r; dy <= r; dy++) {
        const w = Math.floor(Math.sqrt(r * r - dy * dy))
        ctx.fillRect(Math.round(cx) - w, Math.round(cy) + dy, 2 * w + 1, 1)
    }
}

function water(ctx, bands, t) {
    const n = bands.length
    const bh = Math.ceil(height / n)
    for (let i = 0; i < n; i++) {
        box(ctx, 0, i * bh, width, bh, bands[i])
    }
    ctx.fillStyle = "rgba(255, 244, 200, 0.07)"
    for (let i = 0; i < 4; i++) {
        const rx = ((i * 83 + t * 0.2) % (width + 60)) - 30
        ctx.beginPath()
        ctx.moveTo(rx, 0)
        ctx.lineTo(rx + 24, 0)
        ctx.lineTo(rx + 70, height)
        ctx.lineTo(rx + 20, height)
        ctx.closePath()
        ctx.fill()
    }
}

function bubbles(ctx, t, color) {
    ctx.fillStyle = color
    for (let i = 0; i < 9; i++) {
        const x = (i * 37 + 11) % width
        const y = height - ((t * (0.4 + (i % 3) * 0.25) + i * 29) % (height + 10))
        ctx.fillRect(x, Math.round(y), 2, 2)
    }
}

// The seabass in profile, facing right, shaded on the half unit grid like the
// hero: a lit back, scales, a white belly, a gill line and a glinting eye.
function drawFish(ctx, x, y, t, shades) {
    const body = "#6f93b0"
    const lit = "#93b4cc"
    const belly = "#e4eef4"
    const dark = "#3e6280"
    const deep = "#2c4a64"
    const wag = Math.floor(t / 6) % 2
    // the tail fin with two rays
    hbox(ctx, x, y + 3 + wag, 4, 3, dark)
    hbox(ctx, x, y + 10 - wag, 4, 3, dark)
    hbox(ctx, x + 1, y + 4 + wag, 3, 0.5, deep)
    hbox(ctx, x + 1, y + 11.5 - wag, 3, 0.5, deep)
    hbox(ctx, x + 3, y + 5, 3, 6, body)
    // the body, stepped in half units for a rounded outline
    hbox(ctx, x + 6, y + 3, 18, 10, body)
    hbox(ctx, x + 7, y + 2.5, 14, 0.5, body)
    hbox(ctx, x + 24, y + 4, 2, 8, body)
    hbox(ctx, x + 26, y + 5, 1.5, 6, body)
    hbox(ctx, x + 27.5, y + 6, 1, 4, body)
    // light on the back, shadow under the lit belly
    hbox(ctx, x + 7, y + 3, 16, 1, lit)
    hbox(ctx, x + 8, y + 4, 10, 0.5, lit)
    hbox(ctx, x + 7, y + 9.5, 17, 0.5, dark)
    hbox(ctx, x + 8, y + 10, 15, 3, belly)
    hbox(ctx, x + 8, y + 12.5, 14, 0.5, "#b4c9d6")
    // scales: little arcs in two rows
    for (let i = 0; i < 5; i++) {
        hbox(ctx, x + 8 + i * 3, y + 6 + (i % 2 ? 0 : 1.5), 1.5, 0.5, dark)
        hbox(ctx, x + 9 + i * 3, y + 7 + (i % 2 ? 0 : 1.5), 0.5, 0.5, dark)
    }
    // fins: dorsal with rays, pelvic and the tail stem
    hbox(ctx, x + 10, y, 8, 3, dark)
    hbox(ctx, x + 11, y + 0.5, 6, 0.5, lit)
    hbox(ctx, x + 12, y + 1, 0.5, 2, deep)
    hbox(ctx, x + 14, y + 1, 0.5, 2, deep)
    hbox(ctx, x + 16, y + 1, 0.5, 2, deep)
    hbox(ctx, x + 12, y + 13, 4, 2, dark)
    hbox(ctx, x + 13, y + 14.5, 2, 0.5, deep)
    hbox(ctx, x + 26, y + 6, 4, 4, dark)
    hbox(ctx, x + 29, y + 5.5, 1, 5, dark)
    // the gill line
    hbox(ctx, x + 18, y + 5.5, 0.5, 4, "#c0565f")
    if (shades) {
        hbox(ctx, x + 14, y + 5, 5, 1, "#e9eff4")
        hbox(ctx, x + 18, y + 3, 8, 6, "#0a1119")
        hbox(ctx, x + 19, y + 3.5, 6, 5, "#e9eff4")
        hbox(ctx, x + 19.5, y + 4, 5, 4, "#0c1220")
        hbox(ctx, x + 19.5, y + 6, 5, 2, "#27406a")
        hbox(ctx, x + 20, y + 4.5, 2, 1, "#ffffff")
        hbox(ctx, x + 23, y + 5.5, 1, 0.5, "#9fc0e8")
    } else {
        hbox(ctx, x + 20.5, y + 4.5, 3.5, 3.5, "#ffffff")
        hbox(ctx, x + 22, y + 5.5, 2, 2.5, "#0a1119")
        hbox(ctx, x + 22, y + 5.5, 1, 1, "#ffffff")
    }
}

// Jules Verne's Nautilus from the side: long iron hull, lit round portholes,
// a serrated ram on the bow (facing right) and a wheelhouse on top.
function drawNautilus(ctx, x, y, t, open) {
    const hull = "#3c4a58"
    const light = "#5d7183"
    const rivet = "#27323d"
    box(ctx, x + 10, y + 8, 120, 26, hull)
    box(ctx, x + 4, y + 12, 6, 18, hull)
    box(ctx, x + 130, y + 12, 6, 18, hull)
    box(ctx, x + 14, y + 8, 112, 3, light)
    box(ctx, x + 14, y + 31, 112, 3, rivet)
    // the serrated bow
    for (let i = 0; i < 5; i++) {
        box(ctx, x + 136, y + 13 + i * 4, 10 - (i % 2) * 4, 3, light)
    }
    box(ctx, x + 136, y + 12, 3, 20, hull)
    // the wheelhouse and a fin
    box(ctx, x + 56, y, 22, 9, hull)
    box(ctx, x + 58, y + 1, 18, 2, light)
    box(ctx, x + 64, y + 3, 6, 5, "#ffe8a0")
    box(ctx, x - 2, y + 14, 8, 14, rivet)
    // hi-bit: a shaded hull, plate seams and rivets on the half unit grid
    hbox(ctx, x + 14, y + 11, 112, 1, "#4d5f70")
    hbox(ctx, x + 14, y + 12, 112, 0.5, "#46566a")
    hbox(ctx, x + 14, y + 27, 112, 4, "#33414f")
    hbox(ctx, x + 14, y + 30.5, 112, 0.5, "#2c3844")
    for (let i = 0; i < 8; i++) {
        hbox(ctx, x + 22 + i * 14, y + 12.5, 0.5, 18, "#2f3b47")
        hbox(ctx, x + 23 + i * 14, y + 14, 1, 1, light)
        hbox(ctx, x + 23 + i * 14, y + 28, 1, 1, light)
    }
    hbox(ctx, x + 57, y + 0.5, 20, 0.5, "#7d91a3")
    // lit portholes
    for (let i = 0; i < 6; i++) {
        const px = x + 24 + i * 17
        disc(ctx, px, y + 21, 4, "#27323d")
        disc(ctx, px, y + 21, 3, (Math.floor(t / 20) + i) % 7 === 0 ? "#fff6c8" : "#ffd870")
        hbox(ctx, px - 2, y + 19, 1.5, 0.5, "#fff6c8")
    }
    // the hatch on the back
    if (open !== undefined) {
        box(ctx, x + 86, y + 6, 22, 4, open ? "#10161c" : light)
        if (open) {
            box(ctx, x + 88, y + 2, 18, 3, "#ffe8a0")
            ctx.fillStyle = "rgba(255, 240, 180, 0.35)"
            ctx.fillRect(Math.round(x + 86), Math.round(y - 14), 22, 14)
        }
    }
}

function drawWreckDragger(ctx, e) {
    // The U-boat's wreck below, hooking the fish down into the dark.
    const sink = Math.min(60, e.t * 0.5)
    ctx.fillStyle = "rgba(0, 0, 0, 0.35)"
    ctx.fillRect(0, 0, width, 0)
    box(ctx, 50, height - 24 + sink * 0.1, 110, 30, "#2b3320")
    box(ctx, 90, height - 34 + sink * 0.1, 26, 12, "#232a19")
    box(ctx, 160, height - 18, 40, 12, "#2b3320")
    box(ctx, 52, height - 22, 108, 2, "#4a5638")
}

function drawDash(ctx, e) {
    const t = e.t
    const dark = ["#06182a", "#051524", "#041120", "#030d19", "#020912", "#01050b"]
    water(ctx, dark, t)
    // the dark gets heavier toward the bottom
    ctx.fillStyle = "rgba(0, 0, 0, 0.4)"
    ctx.fillRect(0, height - 60, width, 60)
    drawWreckDragger(ctx, e)
    bubbles(ctx, t, "rgba(180, 220, 240, 0.35)")
    const h = hatchPosition(e)
    if (t > hatchAppears - 20) {
        drawNautilus(ctx, h.x - 86, h.y - 14, t, h.open)
        if (h.open) {
            // a lantern pulse on the hatch so it can be seen from far away
            const pulse = 6 + Math.round(Math.sin(t * 0.2) * 2)
            ctx.fillStyle = "rgba(255, 232, 150, 0.30)"
            ctx.fillRect(Math.round(h.x), Math.round(h.y - 14 - pulse), 22, pulse)
        }
    }
    drawFish(ctx, e.fish.x, e.fish.y, t, false)
    // the breath, as a thin bar on top
    const frac = Math.max(0, e.breath / dashBreath)
    box(ctx, 8, 6, 104, 6, "#0a1620")
    box(ctx, 9, 7, Math.round(102 * frac), 4, frac > 0.3 ? "#79d6ff" : "#ff7a6b")
    ctx.font = "bold 8px monospace"
    ctx.textAlign = "left"
    ctx.fillStyle = "#cfe9f6"
    ctx.fillText("AIR", 116, 12)
    if (t < 90) {
        ctx.textAlign = "center"
        ctx.fillStyle = "#ffe8a0"
        ctx.fillText(h.open || t > hatchAppears - 10 ? "Swim to the Nautilus!" : "The wreck drags you down!", width / 2, 40)
    }
}

// The world rushing past the porthole: the real level scenery at speed, one
// stretch per level (reef, kelp, the deep with its wreck and the empty lair,
// the naval waters). Far and near layers move at different speeds.
const stretchTicks = 105

function rideWorld(ctx, index, t, k) {
    const lv = Levels.levels[index % Levels.levels.length]
    const th = lv.theme
    const top = Levels.floorTop
    const cam = 400 + k * 7 + index * 900
    Scenery.setWidth(width)
    for (let i = 0; i < th.bands.length; i++) {
        box(ctx, 0, i * 30, width, 30, th.bands[i])
    }
    ctx.fillStyle = th.ray
    for (let i = 0; i < 5; i++) {
        const rx = ((i * 90 - cam * 0.2) % 450 + 450) % 450 - 60
        ctx.beginPath()
        ctx.moveTo(rx, 0)
        ctx.lineTo(rx + 24, 0)
        ctx.lineTo(rx + 64, top)
        ctx.lineTo(rx + 28, top)
        ctx.closePath()
        ctx.fill()
    }
    ctx.fillStyle = th.shimmer
    for (let x = 0; x < width; x += 4) {
        ctx.fillRect(x, 3 + Math.round(Math.sin((x + cam * 0.5 + t) / 12) * 1.5), 2, 1)
    }
    ctx.fillStyle = th.farRock
    if (th.scenery === "rocky") {
        Scenery.deepWreck(ctx, cam, top)
        Scenery.deepRocks(ctx, cam, top)
    } else if (th.scenery === "reef") {
        Scenery.reefFar(ctx, cam, top)
    } else if (th.scenery === "naval") {
        Scenery.navalFar(ctx, cam, t, top)
    } else if (th.scenery === "kelp") {
        Scenery.kelpBack(ctx, cam, t, top, th)
    }
    if (th.scenery === "naval") {
        Scenery.navalNet(ctx, cam, t, top)
    }
    box(ctx, 0, top, width, height - top, th.floor)
    if (th.scenery === "reef") {
        Scenery.reefFront(ctx, cam, t, top)
        Scenery.npcFish(ctx, cam, t)
    } else if (th.scenery === "rocky") {
        Scenery.deepFloor(ctx, cam, top)
    } else if (th.scenery === "naval") {
        Scenery.navalFloor(ctx, cam, top)
    } else if (th.scenery === "kelp") {
        Scenery.kelpFront(ctx, cam * 1.3, t, top, -99999)
    }
}

// Bubbles and specks streaking past the glass, right to left.
function streaks(ctx, t) {
    for (let i = 0; i < 26; i++) {
        const speed = 5 + (i * 7) % 9
        const x = (((i * 61 + 300) - t * speed) % 360 + 360) % 360 - 20
        const y = 14 + (i * 37) % 150
        const len = 3 + speed
        ctx.fillStyle = i % 3 ? "rgba(230, 245, 255, 0.35)" : "rgba(255, 255, 255, 0.6)"
        ctx.fillRect(Math.round(x), y, len, 1)
        if (i % 4 === 0) {
            ctx.fillRect(Math.round(x) + 1, y - 1, 2, 3)
        }
    }
}

function rivets(ctx, x0, y0, x1, y1, n) {
    for (let i = 0; i <= n; i++) {
        const x = Math.round(x0 + (x1 - x0) * i / n)
        const y = Math.round(y0 + (y1 - y0) * i / n)
        box(ctx, x, y, 2, 2, "#8a6c2c")
        box(ctx, x, y, 1, 1, "#f0d788")
    }
}

function drawSalonDetail(ctx, t) {
    // (the wall planking is laid by drawRide, around the window)
    // the chart on the left wall
    box(ctx, 12, 28, 62, 44, "#5a3f1c")
    box(ctx, 14, 30, 58, 40, "#d9c48f")
    ctx.strokeStyle = "#7a5a2a"
    ctx.lineWidth = 1
    ctx.beginPath()
    ctx.moveTo(18, 58)
    ctx.lineTo(30, 44)
    ctx.lineTo(44, 52)
    ctx.lineTo(58, 36)
    ctx.lineTo(68, 46)
    ctx.stroke()
    box(ctx, 52, 56, 12, 8, "#a8946a")
    box(ctx, 22, 36, 3, 3, "#b03030")
    box(ctx, 40, 48, 3, 3, "#b03030")
    rivets(ctx, 12, 28, 72, 28, 5)
    rivets(ctx, 12, 71, 72, 71, 5)
    // the organ on the right wall
    box(ctx, 244, 108, 62, 12, "#5a3f1c")
    box(ctx, 246, 106, 58, 3, "#c9a24a")
    for (let i = 0; i < 7; i++) {
        const h = 36 + ((i * 5) % 4) * 8 - Math.abs(i - 3) * 2
        box(ctx, 247 + i * 8, 106 - h, 6, h, "#c9a24a")
        box(ctx, 248 + i * 8, 106 - h, 1, h, "#f0d788")
        box(ctx, 251 + i * 8, 106 - h, 1, h, "#7a5f24")
        box(ctx, 248 + i * 8, 106 - h + 4, 4, 2, "#3a2a10")
    }
    for (let i = 0; i < 12; i++) {
        box(ctx, 248 + i * 4, 112, 3, 6, i % 3 === 1 ? "#222" : "#e8e0c8")
    }
    // gauge and a hanging lamp above the window
    box(ctx, 264, 30, 30, 30, "#7a5f24")
    disc(ctx, 279, 45, 13, "#1b2a33")
    disc(ctx, 279, 45, 11, "#c8d6d0")
    const a = -2.2 + Math.sin(t / 25) * 0.3
    ctx.strokeStyle = "#a02020"
    ctx.lineWidth = 1
    ctx.beginPath()
    ctx.moveTo(279, 45)
    ctx.lineTo(279 + Math.cos(a) * 9, 45 + Math.sin(a) * 9)
    ctx.stroke()
    // floor boards with a brass skirting
    box(ctx, 0, height - 18, width, 18, "#10171e")
    box(ctx, 0, height - 18, width, 2, "#c9a24a")
    for (let x = 6; x < width; x += 22) {
        box(ctx, x, height - 12, 1, 12, "#0a0f14")
    }
}

function drawRide(ctx, e) {
    const t = e.t
    const cx = width / 2
    const cy = 86
    const r = 70
    const idx = Math.floor(t / stretchTicks) % 4
    // the world seen through the glass; it is painted over the whole picture
    // and the wall is then laid around the round window row by row (the canvas
    // does not give the clip back on restore, so no clip is used at all)
    rideWorld(ctx, idx, t, t)
    // a quick dive through the dark between two stretches
    const into = t % stretchTicks
    const edge = Math.min(into, stretchTicks - 1 - into)
    if (edge < 8) {
        ctx.fillStyle = "rgba(4, 12, 20, " + ((8 - edge) / 8 * 0.7).toFixed(2) + ")"
        ctx.fillRect(0, 0, width, height)
    }
    streaks(ctx, t)
    // a soft glass shimmer
    ctx.fillStyle = "rgba(255, 255, 255, 0.06)"
    ctx.beginPath()
    ctx.moveTo(cx - 52, cy - 44)
    ctx.lineTo(cx - 30, cy - 58)
    ctx.lineTo(cx - 6, cy + 20)
    ctx.lineTo(cx - 28, cy + 30)
    ctx.closePath()
    ctx.fill()
    // wall planking: a row of boards, painted only where the glass is not
    for (let y = 0; y < height; y++) {
        const dy = y + 0.5 - cy
        const plank = y >= 22 && y < height - 18 && (y - 22) % 20 === 0
        const wall = plank ? "#101820" : "#17212b"
        const dx = Math.abs(dy) >= r ? 0 : Math.round(Math.sqrt(r * r - dy * dy))
        const spans = dx === 0 ? [[0, width]] : [[0, cx - dx], [cx + dx, width]]
        for (const sp of spans) {
            box(ctx, sp[0], y, sp[1] - sp[0], 1, wall)
            if (y < height - 18 && !plank) {
                for (let x = Math.ceil(sp[0] / 40) * 40; x < sp[1]; x += 40) {
                    box(ctx, x, y, 1, 1, "#141d26")
                }
            }
        }
    }
    drawSalonDetail(ctx, t)
    // brass frame: heavy ring, inner shadow, rivets
    ctx.strokeStyle = "#7a5f24"
    ctx.lineWidth = 8
    ctx.beginPath()
    ctx.arc(cx, cy, r + 5, 0, Math.PI * 2)
    ctx.stroke()
    ctx.strokeStyle = "#c9a24a"
    ctx.lineWidth = 5
    ctx.beginPath()
    ctx.arc(cx, cy, r + 4, 0, Math.PI * 2)
    ctx.stroke()
    ctx.strokeStyle = "#f0d788"
    ctx.lineWidth = 1
    ctx.beginPath()
    ctx.arc(cx, cy, r + 6, 0, Math.PI * 2)
    ctx.stroke()
    ctx.strokeStyle = "#3a2a10"
    ctx.beginPath()
    ctx.arc(cx, cy, r + 1, 0, Math.PI * 2)
    ctx.stroke()
    for (let i = 0; i < 24; i++) {
        const an = i * Math.PI / 12
        const rx = cx + Math.cos(an) * (r + 4)
        const ry = cy + Math.sin(an) * (r + 4)
        disc(ctx, rx, ry, 2, "#8a6c2c")
        box(ctx, Math.round(rx) - 1, Math.round(ry) - 1, 1, 1, "#fff0b0")
    }
    ctx.fillStyle = "rgba(255, 220, 140, 0.08)"
    ctx.fillRect(0, 0, width, height)
    drawFish(ctx, 40, height - 40, t, false)
    caption(ctx, t < 140 ? "Safe aboard the Nautilus" : t > rideTicks - 120 ? "Down, below the deepest floor..." : "", 174)
}

function caption(ctx, text, y) {
    if (!text) {
        return
    }
    ctx.font = "bold 8px monospace"
    ctx.textAlign = "center"
    ctx.fillStyle = "#04121e"
    ctx.fillText(text, width / 2 + 1, (y || 16) + 1)
    ctx.fillStyle = "#ffe8a0"
    ctx.fillText(text, width / 2, y || 16)
}

// The drowned city: the one bright place in the whole game.
function drawCity(ctx, t, secret, gateOpen) {
    water(ctx, atlantisTheme.bands, t)
    // a golden glow from below
    const glow = ctx.createLinearGradient(0, height * 0.4, 0, height)
    glow.addColorStop(0, "rgba(255, 220, 120, 0)")
    glow.addColorStop(1, "rgba(255, 220, 120, 0.35)")
    ctx.fillStyle = glow
    ctx.fillRect(0, 0, width, height)
    // far towers
    for (let i = 0; i < 7; i++) {
        const tx = 10 + i * 46
        const th = 40 + (i * 37) % 40
        box(ctx, tx, height - 40 - th, 12, th, "#117c80")
        box(ctx, tx - 2, height - 42 - th, 16, 3, "#2fb7a4")
        box(ctx, tx + 3, height - 50 - th, 6, 8, "#ffe9a0")
    }
    // domes
    for (let i = 0; i < 3; i++) {
        const dx = 50 + i * 110
        const dr = 22 + (i % 2) * 6
        disc(ctx, dx, height - 34, dr, "#e2bd5a")
        disc(ctx, dx - 4, height - 38, dr - 7, "#f6dc8a")
        box(ctx, dx - dr, height - 34, dr * 2 + 1, 14, "#b78f2e")
        for (let w = 0; w < 4; w++) {
            box(ctx, dx - dr + 6 + w * (dr / 2), height - 30, 4, 8, "#7fe3d0")
        }
        box(ctx, dx - 1, height - 34 - dr - 5, 3, 7, "#fff3b0")
    }
    // pillars
    for (let i = 0; i < 9; i++) {
        const px = 4 + i * 38
        box(ctx, px, height - 70, 8, 52, "#f0d890")
        box(ctx, px - 2, height - 72, 12, 3, "#fff0b8")
        box(ctx, px - 2, height - 20, 12, 3, "#c9a24a")
    }
    box(ctx, 0, height - 18, width, 18, atlantisTheme.floor)
    for (let i = 0; i < 24; i++) {
        box(ctx, (i * 29) % width, height - 14 + (i % 3) * 4, 3, 1, atlantisTheme.floorSpeckles)
    }
    // the gate: half shut, or wide open when all four caves were found
    const gx = width / 2 - 20
    box(ctx, gx, height - 62, 40, 44, "#a67c20")
    box(ctx, gx + 4, height - 58, 32, 40, "#2a1c05")
    if (secret) {
        const sparkle = Math.floor(t / 8) % 3
        box(ctx, gx + 6, height - 54, 28, 36, "#ffe8a0")
        for (let i = 0; i < 9; i++) {
            box(ctx, gx + 8 + (i * 7) % 24, height - 52 + ((i * 11 + sparkle * 5) % 30), 2, 2, i % 2 ? "#ffffff" : "#ffcc3a")
        }
    } else {
        box(ctx, gx + 4, height - 58, 32, 20, "#c9a24a")
        box(ctx, gx + 4, height - 38, 32, 2, "#7a5f24")
    }
    // fish of the four levels swim by
    for (let i = 0; i < 5; i++) {
        const fx = ((i * 90 + t * (0.5 + i * 0.12)) % (width + 40)) - 20
        const fy = 30 + i * 18 + Math.round(Math.sin(t * 0.04 + i) * 4)
        box(ctx, fx, fy, 8, 4, ["#f2a65a", "#e8607a", "#7ac7ff", "#c8e86a", "#d6a0ff"][i])
        box(ctx, fx - 3, fy + 1, 3, 2, "#ffe0b0")
    }
    bubbles(ctx, t, "rgba(255, 244, 200, 0.5)")
}

function drawPearlHeap(ctx, n, t) {
    // The treasure hall: a heap of pearls growing with the count.
    const rows = Math.min(14, Math.ceil(Math.sqrt(n)) + 1)
    const total = Math.min(n, 220)
    let placed = 0
    for (let row = 0; row < rows && placed < total; row++) {
        const inRow = Math.max(1, rows * 2 - row * 2)
        for (let i = 0; i < inRow && placed < total; i++) {
            const px = width / 2 - inRow * 3 + i * 6
            const py = height - 20 - row * 5
            disc(ctx, px, py, 2, "#fdfdfa")
            box(ctx, px - 1, py - 1, 1, 1, "#ffffff")
            placed += 1
        }
    }
    if (n > 0) {
        const sp = Math.floor(t / 6) % 6
        box(ctx, width / 2 - 14 + sp * 5, height - 20 - rows * 5, 2, 2, "#ffffff")
    }
}

// Readable text on any background: a dark plate, a dark outline all round, then the colour.
function label(ctx, text, y, colour, size) {
    ctx.font = "bold " + size + "px monospace"
    ctx.textAlign = "center"
    const w = ctx.measureText(text).width + 8
    ctx.fillStyle = "rgba(4, 18, 30, 0.62)"
    ctx.fillRect(Math.round(width / 2 - w / 2), y - size, Math.round(w), size + 3)
    ctx.fillStyle = "#04121e"
    for (const d of [[-1, 0], [1, 0], [0, -1], [0, 1], [1, 1], [-1, -1], [1, -1], [-1, 1]]) {
        ctx.fillText(text, width / 2 + d[0], y + d[1])
    }
    ctx.fillStyle = colour
    ctx.fillText(text, width / 2, y)
}

function drawCityStage(ctx, e) {
    drawCity(ctx, e.t, e.secret, e.secret)
    drawPearlHeap(ctx, e.shown, e.t)
    label(ctx, "Atlantis", 16, "#ffd75a", 10)
    label(ctx, "Pearls " + e.shown + "   Score " + displayScore(e), 31, "#ffffff", 8)
    if (e.secret) {
        label(ctx, "All four caves found: the gate is open", 44, "#ffe8a0", 8)
    }
}

function drawNemo(ctx, e) {
    const t = e.t
    box(ctx, 0, 0, width, height, "#141d26")
    for (let i = 0; i < 6; i++) {
        box(ctx, i * 54, 0, 2, height, "#1d2a36")
    }
    // the round window onto Atlantis
    const cx = width / 2
    const cy = 70
    const r = 52
    ctx.save()
    ctx.beginPath()
    ctx.arc(cx, cy, r, 0, Math.PI * 2)
    ctx.clip()
    ctx.translate(cx - width / 2, cy - 90)
    drawCity(ctx, t, false, false)
    ctx.restore()
    ctx.strokeStyle = "#c9a24a"
    ctx.lineWidth = 4
    ctx.beginPath()
    ctx.arc(cx, cy, r + 2, 0, Math.PI * 2)
    ctx.stroke()
    // the helm, the wheel and the captain: a silhouette with beard and cap
    box(ctx, 0, height - 30, width, 30, "#0e151c")
    box(ctx, 0, height - 30, width, 2, "#c9a24a")
    const nx = 170
    const ny = height - 94
    box(ctx, nx, ny + 14, 22, 50, "#0a0f14")
    box(ctx, nx + 2, ny, 18, 16, "#0a0f14")
    box(ctx, nx + 1, ny - 4, 20, 5, "#0a0f14")
    box(ctx, nx + 18, ny + 8, 8, 12, "#0a0f14")
    box(ctx, nx + 20, ny + 4, 4, 3, "#0a0f14")
    box(ctx, nx + 12, ny + 6, 3, 2, "#e8c070")
    // the salute: the arm comes up after a second
    const salute = t > 60
    if (salute) {
        box(ctx, nx - 6, ny + 14, 8, 4, "#0a0f14")
        box(ctx, nx - 10, ny + 6, 4, 12, "#0a0f14")
        box(ctx, nx - 6, ny + 4, 5, 3, "#0a0f14")
    } else {
        box(ctx, nx - 4, ny + 18, 6, 16, "#0a0f14")
    }
    // the wheel
    disc(ctx, 130, height - 44, 10, "#7a5f24")
    disc(ctx, 130, height - 44, 7, "#141d26")
    for (let i = 0; i < 8; i++) {
        const a = i * Math.PI / 4 + t * 0.01
        box(ctx, 130 + Math.cos(a) * 12 - 1, height - 44 + Math.sin(a) * 12 - 1, 3, 3, "#c9a24a")
    }
    // the seabass with sunglasses, beside the captain
    drawFish(ctx, 118, height - 76 + Math.round(Math.sin(t * 0.08) * 2), t, true)
    caption(ctx, t > 60 ? "The captain salutes you" : "Captain Nemo at the helm")
}

function drawCredits(ctx, e) {
    drawCity(ctx, e.t + 600, e.secret, e.secret)
    ctx.fillStyle = "rgba(2, 18, 28, 0.55)"
    ctx.fillRect(40, 0, width - 80, height)
    ctx.font = "bold 8px monospace"
    ctx.textAlign = "center"
    const y0 = height + 10 - e.t * creditsSpeed
    for (let i = 0; i < creditLines.length; i++) {
        const line = creditLines[i]
        const y = y0 + i * 14
        if (line.length === 0 || y < -10 || y > height + 10) {
            continue
        }
        const big = i === 0 || i === creditLines.length - 1
        ctx.fillStyle = big ? "#ffe8a0" : "#e8f6ff"
        ctx.fillText(line, width / 2, y)
    }
    // a trawler above that cannot follow down here
    const bx = ((e.t * 0.4) % (width + 80)) - 40
    box(ctx, bx, 4, 30, 5, "#5a4632")
    box(ctx, bx + 10, 0, 8, 5, "#8a6a44")
    box(ctx, bx + 14, 9, 1, 14, "rgba(255, 255, 255, 0.35)")
}

function paint(ctx, e) {
    ctx.imageSmoothingEnabled = false
    if (e.stage === "dash") {
        drawDash(ctx, e)
    } else if (e.stage === "ride") {
        drawRide(ctx, e)
    } else if (e.stage === "city" || e.stage === "hall") {
        drawCityStage(ctx, e)
    } else if (e.stage === "nemo") {
        drawNemo(ctx, e)
    } else {
        drawCredits(ctx, e)
    }
}
