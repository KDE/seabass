// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

.pragma library

// All pictures of the game, drawn by code or as rows of letters. Each
// sprite becomes a list of rectangles [x, y, w, h, colour] so the canvas
// paints a sprite with a few fillRect calls and no image files.

const fishColours = { k: "#0d1822", d: "#3c5367", m: "#7f97ab", l: "#c3d3de", w: "#eef4f7",
                      f: "#5d7790", e: "#ffffff", p: "#0d1822", r: "#c0565f",
                      g: "#0a0d12", s: "#1e2a36", h: "#9fd4f0", x: "#0d1822" }

function toRects(grid, palette, unit) {
    const u = unit || 1
    const rects = []
    for (let y = 0; y < grid.length; y++) {
        const row = grid[y]
        let x = 0
        while (x < row.length) {
            const c = row[x]
            if (c === "." || c === " " || !palette[c]) {
                x++
                continue
            }
            let end = x
            while (end + 1 < row.length && row[end + 1] === c) {
                end++
            }
            rects.push(u === 1 ? [x, y, end - x + 1, 1, palette[c]] : [x * u, y * u, (end - x + 1) * u, u, palette[c]])
            x = end + 1
        }
    }
    return rects
}

function blank(w, h) {
    const grid = []
    for (let y = 0; y < h; y++) {
        grid.push(new Array(w).fill("."))
    }
    return grid
}

function outline(grid, letter) {
    const h = grid.length
    const w = grid[0].length
    const marks = []
    for (let y = 0; y < h; y++) {
        for (let x = 0; x < w; x++) {
            if (grid[y][x] !== ".") {
                continue
            }
            if ((y > 0 && grid[y - 1][x] !== ".") || (y < h - 1 && grid[y + 1][x] !== ".")
                    || (x > 0 && grid[y][x - 1] !== ".") || (x < w - 1 && grid[y][x + 1] !== ".")) {
                marks.push([x, y])
            }
        }
    }
    for (const m of marks) {
        grid[m[1]][m[0]] = letter
    }
}

// The fish: 30 x 16, the tail swings with the phase.
function fishFrame(phase, dead) {
    const W = 30
    const H = 16
    const px = blank(W, H)
    const cx = 17
    const cy = 8
    for (let y = 0; y < H; y++) {
        for (let x = 0; x < W; x++) {
            const ry = x > cx + 5 ? 4.4 * 0.82 : 4.4
            const dx = (x - cx) / 10.5
            const dy = (y - cy) / ry
            if (dx * dx + dy * dy <= 1) {
                const t = y - cy
                let c = "w"
                if (t < -2.2) {
                    c = "d"
                } else if (t < -0.6) {
                    c = "m"
                } else if (t < 0.4) {
                    c = "l"
                }
                if (Math.abs(t + 0.6) < 0.5 && x >= 10 && x <= 23) {
                    c = "f"
                }
                px[y][x] = c
            }
        }
    }
    const sw = Math.round(Math.sin(phase) * 1.5)
    for (let x = 1; x <= 7; x++) {
        const spread = (8 - x) * 0.75 + 0.6
        for (let y = 0; y < H; y++) {
            const o = y - cy - sw * (8 - x) / 7
            if (Math.abs(o) <= spread && !(Math.abs(o) < (7 - x) * 0.35 && x < 5)) {
                px[y][x] = "f"
            }
        }
    }
    for (const p of [[12, 2], [14, 2], [16, 2], [18, 3], [13, 3], [15, 3], [17, 3], [20, 3], [15, 13], [16, 13], [20, 13]]) {
        px[p[1]][p[0]] = "f"
    }
    for (const p of [[22, 6], [22, 7], [22, 8], [23, 9]]) {
        px[p[1]][p[0]] = "r"
    }
    if (dead) {
        // The shades have come off: a crossed out eye.
        for (const p of [[24, 5], [26, 5], [25, 6], [24, 7], [26, 7]]) {
            px[p[1]][p[0]] = "x"
        }
        outline(px, "k")
        return px
    }
    // Sunglasses: a dark lens with a glint, the temple running back toward the gill.
    for (const p of [[21, 5], [22, 5], [23, 5]]) {
        px[p[1]][p[0]] = "s"
    }
    for (const p of [[24, 5], [25, 5], [26, 5], [27, 5], [24, 6], [25, 6], [26, 6], [27, 6], [25, 7], [26, 7]]) {
        px[p[1]][p[0]] = "g"
    }
    px[6][25] = "h"
    outline(px, "k")
    return px
}

// The hi-bit fish: the same 30 x 16 units, drawn on a grid of half units
// (60 x 32) so it has room for shading, scales, a gill and a bigger pair
// of sunglasses. Digits 0..9 are the ramp from the dark back to the belly.
const hiRamp = ["#1c2c3b", "#2b4054", "#3c5367", "#4f6a82", "#6a849b", "#869fb3", "#a6bccb", "#c3d3de", "#dde8ef", "#f3f8fb"]
const hiFishColours = { k: "#0a1119", r: "#c0565f", R: "#e08088", e: "#ffffff", p: "#0d1822", x: "#0d1822",
                        g: "#0c1220", G: "#27406a", B: "#4a86e0", F: "#e9eff4", h: "#ffffff", m: "#5d7189", s: "#b4c8de", t: "#1c2c3b" }
hiRamp.forEach((c, i) => { hiFishColours[String(i)] = c })
const hiShadesColours = { g: "#0c1220", G: "#27406a", B: "#4a86e0", F: "#e9eff4", h: "#ffffff", k: "#0a1119", s: "#b4c8de", m: "#5d7189" }

// The sunglasses, like the mascot's: big, black, a straight flat top bar,
// two wide lenses that narrow toward the bottom, a short bridge, a blue
// strip and a diagonal glint on each lens, and a light rim on the top
// edge so the black still reads on dark water. Painted at (ox, oy), 16 x 8.
const hiShadesRows = [
    "mmmmmmmmmmmmmmmm",
    "kkkkkkkkkkkkkkkk",
    "kBBBhBBkkBBBhBBk",
    "kBBhBBGkkBBhBBGk",
    "kBhGGGGkkBhGGGGk",
    "kGGGGGGkkGGGGGGk",
    ".kggggkkkkggggk.",
    "..kkkk....kkkk.."
]
function hiShadesInto(px, ox, oy) {
    for (let y = 0; y < hiShadesRows.length; y++) {
        const row = hiShadesRows[y]
        for (let x = 0; x < row.length; x++) {
            if (row[x] !== ".") {
                px[oy + y][ox + x] = row[x]
            }
        }
    }
}

// The arm running back from the shades, and the headphones behind it: an
// ear cup with a rim and a band arching over the head.
function hiHeadphonesInto(px, cx, cy) {
    // the band: a curve from the top of the ear cup over the head
    const set = (x, y, c) => {
        if (y >= 0 && x >= 0 && y < px.length && x < px[0].length) {
            px[y][x] = c
        }
    }
    for (let i = 0; i <= 40; i++) {
        const t = i / 40
        const x = Math.round((1 - t) * (1 - t) * -1 + 2 * (1 - t) * t * -2 + t * t * 12)
        const y = Math.round((1 - t) * (1 - t) * -4 + 2 * (1 - t) * t * -17 + t * t * -7)
        set(cx + x, cy + y, "m")
        set(cx + x, cy + y + 1, "g")
        set(cx + x + 1, cy + y + 1, "g")
        set(cx + x, cy + y + 2, "g")
    }
    // the ear cup: a dark disc with a light rim and a glint
    for (let y = -5; y <= 5; y++) {
        for (let x = -4; x <= 4; x++) {
            const d = (x * x) / 17 + (y * y) / 28
            if (d <= 1) {
                set(cx + x, cy + y, d > 0.62 ? "m" : "g")
            }
        }
    }
    set(cx - 1, cy - 2, "s")
    set(cx, cy - 3, "s")
    set(cx - 1, cy - 3, "s")
}

function hiFishFrame(phase, dead) {
    const W = 60
    const H = 32
    const px = blank(W, H)
    const cx = 34
    const cy = 16
    const bayer = [[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]]
    for (let y = 0; y < H; y++) {
        for (let x = 0; x < W; x++) {
            const rx = 21.5
            const ry = x > cx + 10 ? 8.4 * 0.84 : 8.8
            const dx = (x + 0.5 - cx) / rx
            const dy = (y + 0.5 - cy) / ry
            if (dx * dx + dy * dy > 1) {
                continue
            }
            // tone 0 at the back, 1 at the belly, a little lighter toward the head
            const tone = (dy + 1) / 2
            let v = tone * 9.4 + (dx > 0 ? 0 : dx * 0.5) - 0.35
            v += (bayer[y & 3][x & 3] / 16 - 0.5) * 0.9
            let i = Math.max(0, Math.min(9, Math.round(v)))
            // scales on the flank: a lattice one step darker
            if (tone > 0.3 && tone < 0.68 && x >= 22 && x <= 50 && (x + (y >> 1) * 2) % 4 === 0 && (y & 1) === 0) {
                i = Math.max(0, i - 1)
            }
            // the lateral line
            if (Math.abs(tone - 0.46) < 0.03 && x >= 22 && x <= 46) {
                i = 2
            }
            px[y][x] = String(i)
        }
    }
    const sw = Math.round(Math.sin(phase) * 3)
    // the forked tail with fin rays
    for (let x = 1; x <= 16; x++) {
        const spread = (17 - x) * 0.78 + 1.2
        for (let y = 0; y < H; y++) {
            const o = y - cy - sw * (17 - x) / 16
            if (Math.abs(o) <= spread && !(Math.abs(o) < (14 - x) * 0.7 && x < 10)) {
                const ray = ((y + x) & 3) === 0
                px[y][x] = ray ? "1" : "3"
            }
        }
    }
    // dorsal fin: two spikes, pelvic, anal and pectoral fins
    for (const sp of [[24, 6], [30, 5], [36, 7]]) {
        for (let k = 0; k < sp[1]; k++) {
            const x = sp[0] + (k >> 2)
            const y = 8 - (k >> 0) * 0.5 | 0
            if (y >= 0 && px[y][x] === ".") {
                px[y][x] = k & 1 ? "1" : "2"
            }
        }
    }
    for (const p of [[40, 24], [41, 25], [42, 25], [30, 25], [31, 26], [32, 26], [33, 26], [29, 24], [30, 24]]) {
        px[p[1]][p[0]] = "2"
    }
    for (let k = 0; k < 6; k++) {
        px[17 + k][33 - (k >> 1)] = k % 3 === 0 ? "3" : "4"    // the pectoral fin
    }
    // gill: a red curve behind the head
    for (const p of [[44, 12], [43, 13], [43, 14], [43, 15], [43, 16], [44, 17], [45, 18]]) {
        px[p[1]][p[0]] = "r"
    }
    for (const p of [[45, 13], [44, 14], [44, 15], [44, 16]]) {
        px[p[1]][p[0]] = "R"
    }
    // the mouth
    for (const p of [[53, 17], [54, 17], [55, 17]]) {
        px[p[1]][p[0]] = "t"
    }
    if (dead) {
        // The shades have come off: a crossed out eye.
        for (const p of [[47, 9], [51, 9], [48, 10], [50, 10], [49, 11], [48, 12], [50, 12], [47, 13], [51, 13]]) {
            px[p[1]][p[0]] = "x"
        }
        outline(px, "k")
        return px
    }
    hiHeadphonesInto(px, 38, 14)
    // the arm runs back from the frame to the ear cup
    for (let x = 39; x < 43; x++) {
        px[10][x] = "k"
        px[11][x] = "k"
    }
    hiShadesInto(px, 43, 7)
    outline(px, "k")
    return px
}

function hiShadesGrid() {
    const px = blank(22, 10)
    for (let x = 0; x < 6; x++) {
        px[3][x] = "k"
        px[4][x] = "k"
    }
    hiShadesInto(px, 5, 1)
    outline(px, "k")
    return px
}

const jellyTop = ["...kkkk...", "..kppppk..", ".kpwpppppk", "kpppppppppk", "kkpkpkpkpk"]
const jellyFrames = [
    jellyTop.concat([".p.p.p.p..", ".p.p..p...", "..p..p..p.", "...p...p."]),
    jellyTop.concat(["..p.p.p.p.", "..p..p.p..", ".p..p...p.", "..p...p..."])
]
const jellyColours = { k: "#5a2a7a", p: "#c77dff", w: "#f3dcff" }

const pearlGrid = [".kkk.", "kwyyk", "kyyyk", "kyyok", ".kkk."]
const pearlColours = { k: "#7a5a10", w: "#fffbe0", y: "#ffd84a", o: "#e0a020" }

const crabColours = { r: "#d0603a", w: "#ffffff", k: "#7a2a18" }
const crabFrames = [
    ["rr........rr", "r..rrrrrr..r", "..rrwrrwrr..", ".rrrrrrrrrr.", "rrrrrrrrrrrr", ".rrrrrrrrrr.", "r.r.r..r.r.r", ".r.r....r.r."],
    ["rr........rr", "r..rrrrrr..r", "..rrwrrwrr..", ".rrrrrrrrrr.", "rrrrrrrrrrrr", ".rrrrrrrrrr.", ".r.r.rr.r.r.", "r.r.r..r.r.r"]
]

const eelColours = { g: "#4a9a5a", d: "#2a5a3a", w: "#ffffff", k: "#0d1822", y: "#c8d860" }
const eelFrames = [
    ["..........dd....", ".wkgggggggggdddd", "ggggggggggggddd.", ".yyyyyyyyyyddd..", "................", "................"],
    ["................", "..wkggggggggddd.", ".ggggggggggdddd.", "..yyyyyyyyyddd..", "...........d....", "................"]
]

const pufferColours = { b: "#e0b050", d: "#a8782a", w: "#ffffff", k: "#0d1822", s: "#ffe9a8" }

function pufferGrid(size, swollen) {
    const r = size / 2
    const grid = blank(size, size)
    for (let y = 0; y < size; y++) {
        for (let x = 0; x < size; x++) {
            const dx = x + 0.5 - r
            const dy = y + 0.5 - r
            const d = Math.sqrt(dx * dx + dy * dy)
            if (d <= r - (swollen ? 2 : 0.5)) {
                grid[y][x] = dy > r * 0.3 ? "s" : (dy < -r * 0.4 ? "d" : "b")
            }
        }
    }
    if (swollen) {
        for (let a = 0; a < 16; a++) {
            const ang = a * Math.PI / 8
            const x = Math.round(r - 0.5 + Math.cos(ang) * (r - 0.8))
            const y = Math.round(r - 0.5 + Math.sin(ang) * (r - 0.8))
            grid[y][x] = "k"
        }
    }
    const ex = Math.round(size * 0.3)
    const ey = Math.round(size * 0.38)
    grid[ey][ex] = "w"
    grid[ey][ex - 1] = "k"
    return grid
}

const powerupColours = { shield: "#6fd3ff", fin: "#ffa040", magnet: "#e0505a", air: "#bfe9f7", rapid: "#ffd84a" }
const powerupGlyphs = {
    shield: ["wwwww", "w...w", "w...w", ".w.w.", "..w.."],
    fin: ["..w..", ".ww..", "wwww.", ".ww..", "..w.."],
    magnet: ["ww.ww", "w...w", "w...w", "w...w", ".www."],
    air: ["..w..", ".w.w.", "w...w", ".w.w.", "..w.."],
    rapid: ["w.w.w", ".w.w.", "w.w.w", ".w.w.", "w.w.w"]
}

function powerupRects(type) {
    const c = powerupColours[type]
    const grid = blank(11, 11)
    for (let y = 0; y < 11; y++) {
        for (let x = 0; x < 11; x++) {
            const d = Math.sqrt((x - 5) * (x - 5) + (y - 5) * (y - 5))
            if (d <= 5.2 && d >= 4.0) {
                grid[y][x] = "c"
            } else if (d < 4.0) {
                grid[y][x] = "b"
            }
        }
    }
    const g = powerupGlyphs[type]
    for (let y = 0; y < 5; y++) {
        for (let x = 0; x < 5; x++) {
            if (g[y][x] === "w") {
                grid[y + 3][x + 3] = "w"
            }
        }
    }
    return toRects(grid.map(r => r.join("")), { c: c, b: "#0d1822", w: "#ffffff" })
}

const sharkColours = { d: "#4a6a86", l: "#b8cddb", w: "#ffffff", k: "#0d1822", r: "#c0565f" }
const sharkFrames = [
    ["........dd..........", ".......ddd........dd.", "..kdddddddddddd..ddd.", ".kddddddddddddddddddd", "kdwdddddddddddddddddd", "kkrlllllllllllllllll.", ".kllllllllllllllllll.", "..lllllllllll..lll...", "..........ll.........", "....................."],
    ["........dd..........", ".......ddd...........", "..kdddddddddddd..dd..", ".kddddddddddddddddddd", "kdwdddddddddddddddddd", "kkrlllllllllllllllll.", ".kllllllllllllllllll.", "..lllllllllll..lll.ll", "..........ll.......l.", "....................."]
]

const anglerColours = { b: "#5a3a70", d: "#3a2450", y: "#ffe070", w: "#ffffff", k: "#0d1822", t: "#e8e8e8" }
const anglerFrames = [
    ["........yy....", ".......y..y...", "......y...y...", "....bbbbb.y...", "..bbbbbbbbbb..", ".bbwkbbbbbbbb.", ".bbbbbbbbbbbbd", ".btbtbtbbbbbdd", ".bbbbbbbbbbbd.", "..dbbbbbbbdd..", "...dddddddd...", "....d....d...."],
    ["........yy....", "........y.y...", ".......y..y...", "....bbbbb.y...", "..bbbbbbbbbb..", ".bbwkbbbbbbbb.", ".bbbbbbbbbbbbd", ".btbtbtbbbbbdd", ".bbbbbbbbbbbd.", "..dbbbbbbbdd..", "...dddddddd...", "...d.....d...."]
]

const squidColours = { b: "#e07a9a", d: "#a8456a", w: "#ffffff", k: "#0d1822" }
const squidFrames = [
    ["....bb....", "...bbbb...", "..bbbbbb..", "..bwkbwkb.", "..bbbbbbb.", "...bbbbb..", "..d.d.d.d.", "..d.d.d.d.", "..d.d.d.d.", "...d.d.d..", "...d...d..", ".........."],
    ["....bb....", "...bbbb...", "..bbbbbb..", "..bwkbwkb.", "..bbbbbbb.", "...bbbbb..", "...ddddd..", "...d.d.d..", "....d.d...", "....d.d...", "...........", ".........."]
]

// The nautilus faces left: a striped coiled shell behind, tentacles and
// one eye in front. Shell: s cream, r rust stripe, t tentacle.
const nautilusColours = { s: "#f2e2bc", r: "#a8501f", t: "#e8a88a", w: "#ffffff", k: "#0d1822" }
const nautilusFrames = [
    ["......rsss....", "....rsrssrs...", "...rssrsrsrs..", "..tsrsrssrrs..", ".twkssrsrsrs..", "tttssrsrsrs...", ".tt.rsrssrs...", "t.t..rssrs....", "......rss....."],
    ["......rsss....", "....rsrssrs...", "...rssrsrsrs..", "..tsrsrssrrs..", ".twkssrsrsrs..", "tttssrsrsrs...", "..t.rsrssrs...", ".t.t.rssrs....", "......rss....."]
]
// Pulled in: just the shell, a closed spiral.
const nautilusShellGrid = ["....rsss......", "..rsrssrs.....", ".rssrsrsrs....", ".rsrrssrsrs...", ".rsrsssrsrs...", ".rssrrsrsrs...", "..rsrsssrs....", "...rsrsrs.....", "....rrs......."]

// The kraken's body, 56 x 50: a dome, two angry eyes, a beak. The
// tentacles are drawn by the view so they can wave.
function krakenGrid() {
    const W = 56
    const H = 50
    const px = blank(W, H)
    for (let y = 0; y < 38; y++) {
        for (let x = 0; x < W; x++) {
            const dx = (x - 27.5) / 27
            const dy = (y - 22) / 22
            if (dx * dx + dy * dy <= 1) {
                px[y][x] = y < 14 ? "d" : (y < 28 ? "m" : "l")
                if ((x * 7 + y * 3) % 11 === 0 && y < 24) {
                    px[y][x] = "s"
                }
            }
        }
    }
    for (const ex of [14, 33]) {
        for (let y = 20; y < 29; y++) {
            for (let x = ex; x < ex + 9; x++) {
                px[y][x] = "w"
            }
        }
        for (let y = 23; y < 28; y++) {
            for (let x = ex + 2; x < ex + 7; x++) {
                px[y][x] = "k"
            }
        }
        for (let x = ex; x < ex + 9; x++) {
            px[18 + (ex === 14 ? Math.floor((x - ex) / 3) : 2 - Math.floor((x - ex) / 3))][x] = "k"
        }
    }
    for (let y = 31; y < 38; y++) {
        for (let x = 22 + (y - 31) / 2; x < 34 - (y - 31) / 2; x++) {
            px[y][Math.floor(x)] = "r"
        }
    }
    outline(px, "k")
    return px
}
// The orca, 64 x 30, facing left: black back, white belly, a white eye patch,
// a tall fin and tail flukes.
function orcaGrid() {
    const W = 64
    const H = 30
    const px = blank(W, H)
    for (let y = 6; y < 28; y++) {
        for (let x = 2; x < 58; x++) {
            const dx = (x - 30) / 28
            const dy = (y - 17) / 11
            if (dx * dx + dy * dy <= 1) {
                px[y][x] = y > 19 + (x < 14 ? 2 : 0) ? "w" : (y < 11 ? "d" : "m")
            }
        }
    }
    for (let y = 1; y < 8; y++) {
        for (let x = 30 + (y - 1) / 2; x < 40 - (y - 1) * 1.2; x++) {
            px[y][Math.floor(x)] = "d"
        }
    }
    for (let y = 8; y < 24; y++) {
        const half = Math.abs(y - 16) / 2.5
        for (let x = 56; x < 64; x++) {
            if (x - 56 > 1 && Math.abs(y - 16) < 1 + (x - 56) * 1.6 && Math.abs(y - 16) < 8 && (x - 56) * 1.4 > half) {
                px[y][x] = "d"
            }
        }
    }
    for (let y = 14; y < 21; y++) {
        for (let x = 52; x < 58; x++) {
            px[y][x] = "d"
        }
    }
    for (let y = 9; y < 13; y++) {
        for (let x = 12; x < 20; x++) {
            px[y][x] = "w"
        }
    }
    px[10][15] = "k"
    px[10][16] = "k"
    px[11][15] = "k"
    px[11][16] = "k"
    for (let x = 4; x < 14; x++) {
        px[19][x] = "k"
    }
    for (let x = 6; x < 12; x += 2) {
        px[20][x] = "w"
    }
    outline(px, "k")
    return px
}

// The ghost ship, 64 x 44: a green-grey hull with glowing portholes, two masts
// with tattered sails and a skull flag.
function shipGrid() {
    const W = 64
    const H = 44
    const px = blank(W, H)
    for (let y = 28; y < 40; y++) {
        const inset = Math.floor((y - 28) * 0.7)
        for (let x = 2 + inset; x < 62 - inset; x++) {
            px[y][x] = y < 31 ? "l" : (y < 36 ? "m" : "d")
        }
    }
    for (let x = 6; x < 58; x += 5) {
        px[33][x] = "s"
        px[33][x + 1] = "s"
    }
    for (const gx of [14, 26, 38, 50]) {
        px[32][gx] = "g"
        px[32][gx + 1] = "g"
        px[33][gx] = "g"
        px[33][gx + 1] = "g"
    }
    for (let y = 26; y < 28; y++) {
        for (let x = 0; x < 12; x++) {
            px[y][x] = "m"
        }
    }
    for (const mx of [22, 42]) {
        for (let y = 8; y < 28; y++) {
            px[y][mx] = "s"
        }
        const top = mx === 22 ? 10 : 13
        for (let y = top; y < 25; y++) {
            for (let x = mx - 9; x < mx + 9; x++) {
                if (x === mx) {
                    continue
                }
                const ragged = (x * 5 + y * 3) % 7 === 0 && y > 20
                const hole = (x * 3 + y * 7) % 23 === 0
                if (!ragged && !hole && y < 25 - ((x * 11) % 4)) {
                    px[y][x] = y < 17 ? "w" : "p"
                }
            }
        }
    }
    for (let y = 1; y < 8; y++) {
        for (let x = 43; x < 55; x++) {
            px[y][x] = "k"
        }
    }
    for (const e of [[45, 3], [46, 3], [50, 3], [51, 3], [48, 5], [49, 5]]) {
        px[e[1]][e[0]] = "w"
    }
    outline(px, "k")
    return px
}

const krakenColours = { d: "#6a2a8a", m: "#8e45b0", l: "#b070d0", s: "#52206e", w: "#fff2c0", k: "#1a0a26", r: "#d04050" }
const krakenFlashColours = { d: "#ffffff", m: "#ffffff", l: "#ffffff", s: "#e8e8e8", w: "#ffffff", k: "#ffffff", r: "#ffffff" }

const harpoonColours = { w: "#e8eef2", s: "#9fb3c2", k: "#0d1822", h: "#c8d0d8", r: "#c0565f" }
const harpoonShotGrid = ["..........h.", "rssssssshhh.", "..........h."]

function harpoonPickup() {
    const c = "#d8e4ee"
    const grid = blank(11, 11)
    for (let y = 0; y < 11; y++) {
        for (let x = 0; x < 11; x++) {
            const d = Math.sqrt((x - 5) * (x - 5) + (y - 5) * (y - 5))
            if (d <= 5.2 && d >= 4.0) {
                grid[y][x] = "c"
            } else if (d < 4.0) {
                grid[y][x] = "b"
            }
        }
    }
    for (const p of [[2, 8], [3, 7], [4, 6], [5, 5], [6, 4], [7, 3], [7, 4], [7, 5], [6, 3], [5, 3], [8, 2], [8, 3], [8, 4]]) {
        grid[p[1]][p[0]] = "w"
    }
    return toRects(grid.map(r => r.join("")), { c: c, b: "#0d1822", w: "#ffffff" })
}


// ---- Hi-bit enemies and pickups: half-unit grids, shaded, same footprints.

function hexMix(a, b, t) {
    const pa = [1, 3, 5].map(i => parseInt(a.substr(i, 2), 16))
    const pb = [1, 3, 5].map(i => parseInt(b.substr(i, 2), 16))
    return "#" + pa.map((v, i) => Math.round(v + (pb[i] - v) * t).toString(16).padStart(2, "0")).join("")
}

// Rectangles from a grid of colour strings (or null), runs merged, at half units.
function colourRects(cells) {
    const rects = []
    for (let y = 0; y < cells.length; y++) {
        let x = 0
        while (x < cells[y].length) {
            const c = cells[y][x]
            if (!c) {
                x++
                continue
            }
            let end = x
            while (end + 1 < cells[y].length && cells[y][end + 1] === c) {
                end++
            }
            rects.push([x * 0.5, y * 0.5, (end - x + 1) * 0.5, 0.5, c])
            x = end + 1
        }
    }
    return rects
}

// A 1x sprite doubled, then lit from above: the top edge catches light, the
// bottom edge falls dark, and the rows next to them fade between. Letters in
// `shaded` are shaded; the rest (outline, eyes) stay as they are.
function hiUpscale(grid, palette, shaded, light, dark) {
    const h = grid.length * 2
    const w = grid[0].length * 2
    const at = (x, y) => (x < 0 || y < 0 || x >= w || y >= h) ? "." : grid[y >> 1][x >> 1]
    const cells = []
    for (let y = 0; y < h; y++) {
        const row = []
        for (let x = 0; x < w; x++) {
            const c = at(x, y)
            if (c === "." || c === " " || !palette[c]) {
                row.push(null)
                continue
            }
            let colour = palette[c]
            if (shaded.indexOf(c) >= 0) {
                let up = 0
                while (up < 3 && at(x, y - 1 - up) === c) {
                    up++
                }
                let down = 0
                while (down < 2 && at(x, y + 1 + down) === c) {
                    down++
                }
                if (down === 0) {
                    colour = hexMix(colour, dark, 0.45)
                } else if (down === 1) {
                    colour = hexMix(colour, dark, 0.2)
                } else if (up === 0) {
                    colour = hexMix(colour, light, 0.5)
                } else if (up === 1) {
                    colour = hexMix(colour, light, 0.25)
                }
            }
            row.push(colour)
        }
        cells.push(row)
    }
    return colourRects(cells)
}

function hiPearl() {
    const n = 10
    const cells = []
    for (let y = 0; y < n; y++) {
        const row = []
        for (let x = 0; x < n; x++) {
            const d = Math.hypot(x + 0.5 - 5, y + 0.5 - 5)
            if (d > 5) {
                row.push(null)
            } else if (d > 4) {
                row.push("#7a5a10")
            } else {
                const l = Math.hypot(x + 0.5 - 3.4, y + 0.5 - 3.2)
                row.push(l < 1.1 ? "#ffffff" : l < 2.2 ? "#fffbe0" : l < 3.4 ? "#ffd84a" : l < 4.6 ? "#e8b030" : "#c88a18")
            }
        }
        cells.push(row)
    }
    return colourRects(cells)
}

function hiPuffer(size, swollen) {
    const n = size * 2
    const r = size
    const cells = []
    for (let y = 0; y < n; y++) {
        const row = []
        for (let x = 0; x < n; x++) {
            const dx = x + 0.5 - r
            const dy = y + 0.5 - r
            const d = Math.hypot(dx, dy)
            const edge = r - (swollen ? 4 : 1)
            if (d > edge) {
                row.push(null)
            } else if (d > edge - 1.2) {
                row.push("#5a3a10")
            } else {
                const l = Math.hypot(dx + r * 0.35, dy + r * 0.4) / r
                let c = l < 0.3 ? "#fff1c0" : l < 0.6 ? "#f4cc70" : l < 0.95 ? "#e0b050" : l < 1.2 ? "#c89038" : "#a8782a"
                if (dy > r * 0.35 && l > 0.5) {
                    c = dy > r * 0.6 ? "#ffe9a8" : "#f8d890"
                }
                row.push(c)
            }
        }
        cells.push(row)
    }
    if (swollen) {
        for (let a = 0; a < 20; a++) {
            const ang = a * Math.PI / 10
            const at = (rr) => [Math.round(r - 0.5 + Math.cos(ang) * rr), Math.round(r - 0.5 + Math.sin(ang) * rr)]
            const a0 = at(r - 3.8)
            const a1 = at(r - 1.2)
            const am = at(r - 2.5)
            cells[a0[1]][a0[0]] = "#fff1c0"
            cells[am[1]][am[0]] = "#6a4a18"
            cells[a1[1]][a1[0]] = "#3a2408"
        }
    }
    const ex = Math.round(n * 0.3)
    const ey = Math.round(n * 0.38)
    for (let dy = -2; dy <= 2; dy++) {
        for (let dx = -2; dx <= 2; dx++) {
            const d = Math.hypot(dx, dy)
            if (d <= 2.3) {
                cells[ey + dy][ex + dx] = d > 1.5 ? "#0d1822" : "#ffffff"
            }
        }
    }
    cells[ey][ex - 1] = "#0d1822"
    cells[ey][ex] = "#0d1822"
    cells[ey + 1][ex - 1] = "#0d1822"
    cells[ey - 1][ex + 1] = "#ffffff"
    const my = Math.round(n * 0.62)
    for (let i = 0; i < 3; i++) {
        cells[my][Math.round(n * 0.12) + i] = "#5a3a10"
    }
    const fx = Math.round(n * 0.62)
    const fy = Math.round(n * 0.56)
    for (let i = 0; i < 4; i++) {
        for (let j = 0; j <= i; j++) {
            cells[fy + j][fx + i] = j === i ? "#a8782a" : "#d49a40"
        }
    }
    return colourRects(cells)
}

function hiDisc(c) {
    const n = 22
    const cells = []
    for (let y = 0; y < n; y++) {
        const row = []
        for (let x = 0; x < n; x++) {
            const d = Math.hypot(x + 0.5 - 11, y + 0.5 - 11)
            if (d > 10.8) {
                row.push(null)
            } else if (d > 9.4) {
                row.push(y + 0.5 < 11 ? hexMix(c, "#ffffff", 0.4) : hexMix(c, "#0d1822", 0.2))
            } else if (d > 8.2) {
                row.push(y + 0.5 < 11 ? c : hexMix(c, "#0d1822", 0.45))
            } else {
                row.push(hexMix("#1c3a50", "#08141e", y / n))
            }
        }
        cells.push(row)
    }
    return cells
}

function hiPowerup(type) {
    const c = powerupColours[type]
    const cells = hiDisc(c)
    const g = powerupGlyphs[type]
    for (let y = 0; y < 5; y++) {
        for (let x = 0; x < 5; x++) {
            if (g[y][x] === "w") {
                for (let j = 0; j < 2; j++) {
                    for (let i = 0; i < 2; i++) {
                        cells[6 + y * 2 + j][6 + x * 2 + i] = j === 0 ? "#ffffff" : hexMix(c, "#ffffff", 0.35)
                    }
                }
            }
        }
    }
    return colourRects(cells)
}

function hiHarpoonItem() {
    const cells = hiDisc("#d8e4ee")
    for (let i = 0; i < 12; i++) {
        cells[16 - i][5 + i] = "#ffffff"
        cells[17 - i][5 + i] = "#9fb3c2"
    }
    for (const q of [[14, 3], [15, 3], [16, 3], [17, 3], [17, 4], [17, 5], [16, 4], [15, 4], [16, 5], [17, 6]]) {
        cells[q[1]][q[0]] = "#e8eef2"
    }
    return colourRects(cells)
}

function hiHarpoonShot() {
    // Thicker shaft, a gold barbed tip and fletching, so it reads on any water.
    const rows = [
        "....................hh..",
        "...................hhhh.",
        "..r.................hhh",
        "rrr.ssssssssssssssshhhhh",
        "rrr.bbbbbbbbbbbbbbbhhhhh",
        "..r.................hhh",
        "...................hhhh.",
        "....................hh.."
    ]
    return toRects(rows, { r: "#ff7a6a", s: "#ffffff", b: "#a9c4d4", h: "#ffe066" }, 0.5)
}

// The finished set, built once.
const shark = sharkFrames.map(f => toRects(f, sharkColours))
const angler = anglerFrames.map(f => toRects(f, anglerColours))
const squid = squidFrames.map(f => toRects(f, squidColours))
const nautilus = nautilusFrames.map(f => toRects(f, nautilusColours))
const nautilusShell = toRects(nautilusShellGrid, nautilusColours)
// The hi-bit bosses: the old grids doubled, lit on top and shaded below, with
// a few half-unit details on top (glints, rivets, teeth). Same footprints as
// before, so the hit boxes do not move. Flashes are flat white.
const bossRows = g => g.map(r => r.join(""))
const krakenRows = bossRows(krakenGrid())
const kraken = hiUpscale(krakenRows, krakenColours, ["d", "m", "l"], "#e0b8f0", "#2a1040").concat([
    // Glints in the eyes, a lit crown, suckers on the beak.
    [18.5, 24, 1, 1, "#ffffff"], [37.5, 24, 1, 1, "#ffffff"],
    [20, 12, 6, 1, "#c890e0"], [30, 10, 5, 1, "#c890e0"],
    [25, 33, 1, 1, "#f08090"], [29, 35, 1, 1, "#f08090"]])
const krakenFlash = hiUpscale(krakenRows, krakenFlashColours, [], "#ffffff", "#ffffff")

// The U-boat, 72 x 32, facing left: a long grey hull, a conning tower with a
// periscope and a hatch on top (the weak spot), a propeller at the back. No
// marks of any kind.
function uboatGrid() {
    const W = 72
    const H = 32
    const px = blank(W, H)
    for (let y = 14; y < 30; y++) {
        for (let x = 2; x < 70; x++) {
            const dx = (x - 36) / 34
            const dy = (y - 22) / 8
            if (dx * dx + dy * dy <= 1) {
                px[y][x] = y < 18 ? "l" : (y > 25 ? "d" : "m")
            }
        }
    }
    for (let y = 6; y < 15; y++) {
        for (let x = 30; x < 50; x++) {
            px[y][x] = y < 9 ? "l" : "m"
        }
    }
    for (let y = 1; y < 7; y++) {
        px[y][34] = "d"
        if (y < 3) {
            px[y][33] = "d"
            px[y][32] = "d"
        }
    }
    for (let x = 40; x < 46; x++) {
        px[6][x] = "h"
        px[7][x] = "h"
    }
    for (let x = 33; x < 47; x += 4) {
        px[11][x] = "w"
        px[11][x + 1] = "w"
    }
    for (let x = 8; x < 62; x += 6) {
        px[24][x] = "d"
        px[25][x] = "d"
    }
    for (let y = 16; y < 29; y++) {
        px[y][68] = "d"
        px[y][69] = "d"
    }
    for (let y = 12; y < 18; y++) {
        px[y][70] = "d"
    }
    for (let y = 27; y < 31; y++) {
        px[y][70] = "d"
    }
    outline(px, "k")
    return px
}
function uboatRows() { return bossRows(uboatGrid()) }
const uboatColours = { l: "#8d9ba8", m: "#66758a", d: "#445066", h: "#e0b030", w: "#bfe9f7", k: "#10161e" }
const orcaColours = { d: "#14161c", m: "#262a36", w: "#f4f6f8", k: "#05060a" }
const shipColours = { d: "#2c3d38", m: "#46605a", l: "#6a8a80", s: "#1e2a27", w: "#b8d0c8", p: "#8fa8a0",
                      g: "#f0e060", k: "#0a1210" }
const whiteAll = { d: "#ffffff", m: "#ffffff", l: "#ffffff", s: "#e8e8e8", w: "#ffffff", p: "#ffffff", g: "#ffffff", k: "#ffffff" }
const orcaRows = bossRows(orcaGrid())
const orca = hiUpscale(orcaRows, orcaColours, ["d", "m", "w"], "#6a7488", "#7c8a9c").concat([
    // A glint in the eye, a pale sheen along the back, a row of teeth.
    [15, 10, 1, 1, "#ffffff"],
    [18, 7, 14, 0.5, "#4a5468"], [34, 5, 4, 0.5, "#4a5468"],
    [4, 19, 0.5, 1, "#ffffff"], [6, 19, 0.5, 1, "#ffffff"], [8, 19, 0.5, 1, "#ffffff"], [10, 19, 0.5, 1, "#ffffff"]])
const orcaFlash = hiUpscale(orcaRows, whiteAll, [], "#ffffff", "#ffffff")
const shipRows = bossRows(shipGrid())
const ship = hiUpscale(shipRows, shipColours, ["l", "m", "d", "w", "p"], "#a8c4bc", "#101c19").concat([
    // Planks, and a warm glow round each porthole.
    [4, 34.5, 56, 0.5, "#1e2a27"], [6, 37, 52, 0.5, "#1e2a27"],
    [13.5, 31.5, 3, 0.5, "#fff8b0"], [25.5, 31.5, 3, 0.5, "#fff8b0"],
    [37.5, 31.5, 3, 0.5, "#fff8b0"], [49.5, 31.5, 3, 0.5, "#fff8b0"],
    [21.5, 8, 1, 17, "#46605a"], [41.5, 8, 1, 17, "#46605a"]])
const uboat = hiUpscale(uboatRows(), uboatColours, ["l", "m", "d"], "#d0dbe4", "#202a3a").concat([
    // Rivets along the hull, lit portholes in the tower, a glint on the hatch.
    [8, 19, 0.5, 0.5, "#c0ccd8"], [14, 19, 0.5, 0.5, "#c0ccd8"], [20, 19, 0.5, 0.5, "#c0ccd8"],
    [26, 19, 0.5, 0.5, "#c0ccd8"], [46, 19, 0.5, 0.5, "#c0ccd8"], [52, 19, 0.5, 0.5, "#c0ccd8"],
    [58, 19, 0.5, 0.5, "#c0ccd8"], [62, 19, 0.5, 0.5, "#c0ccd8"],
    [41, 6, 3, 0.5, "#fff0a0"]])
const uboatFlash = hiUpscale(uboatRows(), whiteAll, [], "#ffffff", "#ffffff")
const shipFlash = hiUpscale(shipRows, whiteAll, [], "#ffffff", "#ffffff")
const harpoonShot = hiHarpoonShot()

// The boat of a long operation, crossing the surface: 24 wide, hull below
// the waterline. And the ring of bubbles that leaves the game, in two frames
// so the shimmer travels round it.
const boatGrid = [
    "..........m.............",
    "..........mww...........",
    "..........mwwww.........",
    "..........mwwwwww.......",
    "..........mww...........",
    "..........m.............",
    "rrrrrrrrrrrrrrrrrrrrrrrr",
    ".rrrrrrrrrrrrrrrrrrrrrr.",
    "..dddddddddddddddddddd.."
]
const boatColours = { m: "#8a6a3a", w: "#e8f1f6", r: "#a63d3d", d: "#5a2222" }
const boat = toRects(boatGrid, boatColours)

function ringGrid(size, frame) {
    const rows = []
    const c = (size - 1) / 2
    for (let y = 0; y < size; y++) {
        let row = ""
        for (let x = 0; x < size; x++) {
            const d = Math.hypot(x - c, y - c)
            if (d > c + 0.5 || d < c - 2) {
                row += "."
            } else {
                const a = Math.atan2(y - c, x - c) + Math.PI
                row += Math.floor(a / (Math.PI / 4) + frame * 0.5) % 2 === 0 ? "h" : "b"
            }
        }
        rows.push(row)
    }
    return rows
}
const ringColours = { b: "#6fd3ff", h: "#e8fbff" }
const ring = [0, 1].map(f => toRects(ringGrid(22, f), ringColours))
const harpoonItem = hiHarpoonItem()

const fish = [0, 1.6, 3.2, 4.8].map(p => toRects(hiFishFrame(p).map(r => r.join("")), hiFishColours, 0.5))

// Dying: a white flash at the hit, then the fish blanches to grey with its
// shades gone, and the shades sink on their own.
const fishFlashColours = { k: "#ffffff", d: "#ffffff", m: "#ffffff", l: "#ffffff", w: "#ffffff", f: "#ffffff",
                           r: "#ffffff", g: "#ffffff", s: "#ffffff", h: "#ffffff" }
const fishPaleColours = { k: "#2a3036", d: "#8a9097", m: "#aab0b5", l: "#ccd0d3", w: "#e4e6e8", f: "#9da3a8",
                          r: "#c9a5a8", x: "#2a3036" }
const hiFlash = {}
const hiPale = {}
for (const k of Object.keys(hiFishColours)) {
    hiFlash[k] = "#ffffff"
    hiPale[k] = hiFishColours[k]
}
const hiPaleRamp = ["#2a3036", "#5a6068", "#8a9097", "#9da3a8", "#aab0b5", "#bbc0c4", "#ccd0d3", "#d8dbdd", "#e4e6e8", "#f0f1f2"]
hiPaleRamp.forEach((c, i) => { hiPale[String(i)] = c })
const fishFlash = toRects(hiFishFrame(0).map(r => r.join("")), hiFlash, 0.5)
const fishDead = toRects(hiFishFrame(0, true).map(r => r.join("")), hiFishColours, 0.5)
const fishPale = toRects(hiFishFrame(0, true).map(r => r.join("")), hiPale, 0.5)
const shades = toRects(hiShadesGrid().map(r => r.join("")), hiShadesColours, 0.5)
const jelly = jellyFrames.map(f => hiUpscale(f, jellyColours, "p", "#f3dcff", "#5a2a7a"))
const pearl = hiPearl()
const crab = crabFrames.map(f => hiUpscale(f, crabColours, "r", "#ffb080", "#7a2a18"))
const eel = eelFrames.map(f => hiUpscale(f, eelColours, "gdy", "#d8f0a0", "#0d2a1a"))
const pufferSmall = hiPuffer(12, false)
const pufferBig = hiPuffer(18, true)
const powerups = {}
for (const k of ["shield", "fin", "magnet", "air", "rapid"]) {
    powerups[k] = hiPowerup(k)
}

// The trawler: a hull seen from the side, 70 wide, its waterline at y 16, and
// the net it drags. Both are plain rectangle lists, [x, y, w, h, colour].
const trawlerHull = [
    [0, 10, 70, 6, "#7a2b2b"],       // hull
    [0, 8, 70, 2, "#d8d8d0"],        // rail
    [2, 16, 66, 2, "#4a1a1a"],       // below the waterline
    [10, 2, 22, 6, "#e4e4dc"],       // wheelhouse
    [13, 4, 4, 2, "#2a4a60"], [20, 4, 4, 2, "#2a4a60"], [27, 4, 3, 2, "#2a4a60"],
    [18, 0, 3, 2, "#555555"],        // funnel
    [44, 0, 2, 8, "#555555"],        // mast
    [44, 0, 14, 2, "#555555"],       // boom
    [58, 2, 1, 8, "#aaaaaa"],        // cable
    [0, 8, 6, 2, "#b03a3a"]          // bow
]
// The cable from the hull to the net is drawn by the view, as it changes length.
const trawlerNet = [
    [0, 0, 12, 2, "#8a7a55"],        // headrope
    [0, 0, 2, 66, "#8a7a55"],        // front rope
    [10, 0, 2, 66, "#8a7a55"],
    [2, 2, 8, 2, "#6a5e42"], [2, 8, 8, 2, "#6a5e42"], [2, 14, 8, 2, "#6a5e42"],
    [2, 20, 8, 2, "#6a5e42"], [2, 26, 8, 2, "#6a5e42"], [2, 32, 8, 2, "#6a5e42"],
    [2, 38, 8, 2, "#6a5e42"], [2, 44, 8, 2, "#6a5e42"], [2, 50, 8, 2, "#6a5e42"],
    [2, 56, 8, 2, "#6a5e42"], [0, 64, 12, 3, "#c8b070"]   // the heavy footrope
]
