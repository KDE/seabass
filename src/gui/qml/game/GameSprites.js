// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

.pragma library

// All pictures of the game, drawn by code or as rows of letters. Each
// sprite becomes a list of rectangles [x, y, w, h, colour] so the canvas
// paints a sprite with a few fillRect calls and no image files.

const fishColours = { k: "#0d1822", d: "#3c5367", m: "#7f97ab", l: "#c3d3de", w: "#eef4f7",
                      f: "#5d7790", e: "#ffffff", p: "#0d1822", r: "#c0565f",
                      g: "#0a0d12", s: "#1e2a36", h: "#9fd4f0" }

function toRects(grid, palette) {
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
            rects.push([x, y, end - x + 1, 1, palette[c]])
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
function fishFrame(phase) {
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
    // Sunglasses: a dark lens over the eye with a glint, the temple running back to the gill.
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

// The finished set, built once.
const fish = [0, 1.6, 3.2, 4.8].map(p => toRects(fishFrame(p).map(r => r.join("")), fishColours))
const jelly = jellyFrames.map(f => toRects(f, jellyColours))
const pearl = toRects(pearlGrid, pearlColours)
const crab = crabFrames.map(f => toRects(f, crabColours))
const eel = eelFrames.map(f => toRects(f, eelColours))
const pufferSmall = toRects(pufferGrid(12, false).map(r => r.join("")), pufferColours)
const pufferBig = toRects(pufferGrid(18, true).map(r => r.join("")), pufferColours)
const powerups = {}
for (const k of ["shield", "fin", "magnet", "air", "rapid"]) {
    powerups[k] = powerupRects(k)
}
