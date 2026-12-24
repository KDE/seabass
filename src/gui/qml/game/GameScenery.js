// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

.pragma library

// The scenery of the levels: what makes the coral reef, the kelp forest, the
// rocky deep and the steam wreck look different. Everything here is drawing
// only. Nothing is remembered between frames: every picture is worked out from
// the tick t and the camera cam, and things that stand on the floor are placed
// from their world x so they stay put while the camera scrolls. The canvas is
// 320 x 180 game pixels and repainted every tick, so only fillRect and a few
// small paths are used.

let W = 320

// The width of the picture: a scrolling world is drawn one pixel wider than
// the screen so it can slide by a fraction of a pixel without a gap.
function setWidth(w) {
    W = w
}
const H = 180

function hash(n) {
    let h = Math.imul(n | 0, 374761393) + 668265263
    h = Math.imul(h ^ (h >>> 13), 1274126177)
    return (h ^ (h >>> 16)) >>> 0
}

function wrap(v, period) {
    return ((v % period) + period) % period
}

function disc(ctx, cx, cy, r, colour) {
    ctx.fillStyle = colour
    for (let dy = -r; dy <= r; dy++) {
        const hw = Math.round(Math.sqrt(r * r + 0.5 - dy * dy))
        ctx.fillRect(cx - hw, cy + dy, hw * 2 + 1, 1)
    }
}

// ---------------------------------------------------------------- coral reef

// One coral colony standing on the floor at x, its base at y.
function coral(ctx, kind, x, y, h, sway, pal) {
    const c = pal[kind % pal.length]
    const dark = c[1]
    const light = c[2]
    ctx.fillStyle = dark
    if (kind === 0) {
        // Staghorn: a trunk with forking branches.
        ctx.fillRect(x, y - h, 3, h)
        ctx.fillStyle = c[0]
        for (let b = 0; b < 3; b++) {
            const by = y - Math.round(h * (0.35 + b * 0.25))
            const dir = b % 2 ? 1 : -1
            const bx = x + (dir > 0 ? 3 : -5) + (b === 1 ? dir : 0)
            ctx.fillRect(bx, by, 5, 2)
            ctx.fillRect(bx + (dir > 0 ? 3 : 0), by - 6 - b, 2, 7 + b)
            ctx.fillStyle = light
            ctx.fillRect(bx + (dir > 0 ? 3 : 0), by - 7 - b, 2, 1)
            ctx.fillStyle = c[0]
        }
        ctx.fillRect(x, y - h - 2, 3, 3)
        ctx.fillStyle = light
        ctx.fillRect(x, y - h - 3, 3, 1)
    } else if (kind === 1) {
        // Brain coral: a round dome with winding ridges.
        const r = Math.max(5, Math.round(h * 0.55))
        for (let dy = 0; dy < r; dy++) {
            const hw = Math.round(Math.sqrt(r * r - dy * dy) * 1.25)
            ctx.fillStyle = c[0]
            ctx.fillRect(x - hw, y - dy, hw * 2, 1)
        }
        ctx.fillStyle = dark
        for (let dy = 1; dy < r - 1; dy += 2) {
            const hw = Math.round(Math.sqrt(r * r - dy * dy) * 1.25)
            for (let k = -hw + 2 + (dy % 4); k < hw - 1; k += 4) {
                ctx.fillRect(x + k, y - dy, 2, 1)
            }
        }
        ctx.fillStyle = light
        ctx.fillRect(x - Math.round(r * 0.5), y - r + 1, Math.round(r * 0.9), 1)
    } else if (kind === 2) {
        // Sea fan: a lattice that fans out from a short stem.
        ctx.fillRect(x, y - 4, 2, 4)
        const fw = Math.max(6, Math.round(h * 0.55))
        for (let s = 0; s < h - 4; s += 2) {
            const half = Math.round(2 + (s / (h - 4)) * fw)
            const o = Math.round(Math.sin(s / 7 + sway) * 1)
            ctx.fillStyle = c[0]
            ctx.fillRect(x - half + o, y - 4 - s, half * 2, 1)
            ctx.fillStyle = light
            for (let k = -half + 1; k < half; k += 3) {
                ctx.fillRect(x + k + o, y - 5 - s, 1, 1)
            }
        }
    } else if (kind === 3) {
        // Tube sponges: a bunch of open tubes.
        const widths = [4, 5, 4]
        const heights = [h, Math.round(h * 0.7), Math.round(h * 0.5)]
        for (let k = 0; k < 3; k++) {
            const tx = x + (k - 1) * 5
            ctx.fillStyle = c[0]
            ctx.fillRect(tx, y - heights[k], widths[k], heights[k])
            ctx.fillStyle = dark
            ctx.fillRect(tx + 1, y - heights[k], widths[k] - 2, 2)
            ctx.fillStyle = light
            ctx.fillRect(tx, y - heights[k] + 2, 1, heights[k] - 2)
        }
    } else {
        // Anemone: a fat base with swaying tentacles.
        ctx.fillStyle = dark
        ctx.fillRect(x - 3, y - 4, 7, 4)
        for (let k = -3; k <= 3; k++) {
            const th = 6 + ((k * k) % 4) + Math.round(h / 6)
            for (let s = 0; s < th; s += 2) {
                const o = Math.round(Math.sin(sway + k * 0.8 + s / 3) * (s / 4))
                ctx.fillStyle = s > th - 3 ? light : c[0]
                ctx.fillRect(x + k + o, y - 4 - s, 1, 2)
            }
        }
    }
}

const reefColours = [
    ["#e8607a", "#a83a58", "#ffb0bc"],   // pink staghorn
    ["#e89a3a", "#a8641e", "#ffd08a"],   // orange brain coral
    ["#a05cc8", "#6c3a90", "#d8a8f0"],   // purple fan
    ["#f0d24a", "#b8962a", "#fff0a0"],   // yellow tubes
    ["#ff7a8a", "#c04a66", "#ffc0c8"],   // pink anemone
]

const farReefColours = ["#86b4cf", "#9aa8cf", "#b4a0c4"]

// A dim coral layer far behind, for depth.
function reefFar(ctx, cam, top) {
    for (let i = 0; i < 11; i++) {
        const x = wrap(i * 67 - cam * 0.45, 737) - 60
        if (x < -40 || x > W + 10) {
            continue
        }
        const h = 16 + (i * 13) % 20
        ctx.fillStyle = farReefColours[i % 3]
        if (i % 3 === 0) {
            for (let b = -2; b <= 2; b++) {
                ctx.fillRect(Math.round(x + b * 5), top - h + Math.abs(b) * 5, 3, h - Math.abs(b) * 5)
            }
        } else if (i % 3 === 1) {
            for (let dy = 0; dy < h * 0.6; dy += 2) {
                const hw = Math.round(Math.sqrt(h * h * 0.36 - dy * dy) * 1.2)
                ctx.fillRect(Math.round(x) - hw, top - dy, hw * 2, 2)
            }
        } else {
            for (let s = 0; s < h; s += 2) {
                const half = 2 + Math.round(s * 0.6)
                ctx.fillRect(Math.round(x) - half, top - s, half * 2, 2)
            }
        }
    }
}

// The colonies on the floor, placed from the world x.
function reefFront(ctx, cam, t, top) {
    for (let x = -30; x < W + 30; x += 6) {
        const wx = Math.floor((x + cam) / 6)
        if (wx % 4 !== 0) {
            continue
        }
        const h = hash(wx)
        if (h % 6 === 0) {
            continue
        }
        const kind = (h >>> 3) % 5
        const height = 10 + (h >>> 7) % 13
        coral(ctx, kind, x + (h >>> 11) % 8, top + 2, height, t / 25, reefColours)
    }
}

const fishSchools = [
    { body: "#ffd84a", fin: "#e0a020", stripe: "" },       // yellow tang
    { body: "#2a6fe0", fin: "#163f9a", stripe: "" },       // blue
    { body: "#ff8a2a", fin: "#c85a10", stripe: "#ffffff" }, // clownfish like
    { body: "#f0f4f8", fin: "#8aa0b0", stripe: "#1a2a3a" }, // striped
    { body: "#e0508a", fin: "#a02a60", stripe: "" },       // pink
    { body: "#38c8b0", fin: "#1a8a78", stripe: "" },       // teal
    { body: "#ffb347", fin: "#d98020", stripe: "#ffffff" },
    { body: "#6c4ad0", fin: "#3e2a90", stripe: "" },       // violet
]

// Many small harmless fish in schools, behind everything that plays. They are
// half see-through and have no eye, so they sink into the water and never
// read as something to shoot or dodge.
function npcFish(ctx, cam, t) {
    ctx.save()
    ctx.globalAlpha = 0.45
    for (let s = 0; s < 14; s++) {
        const sc = fishSchools[s % fishSchools.length]
        const dir = s % 2 ? 1 : -1
        const par = 0.18 + 0.1 * (s % 3)
        const baseX = wrap(s * 83 + dir * t * (0.12 + 0.03 * (s % 4)) - cam * par, 460) - 70
        const baseY = 22 + (s * 31) % 110 + Math.sin(t / 55 + s) * 6
        const n = 5 + s % 4
        for (let i = 0; i < n; i++) {
            const h = hash(s * 31 + i)
            const fx = Math.round(baseX + (h % 40) - 20 + Math.sin(t / 37 + i) * 3)
            const fy = Math.round(baseY + ((h >>> 6) % 17) - 8 + Math.sin(t / 9 + i * 2) * 1.2)
            if (fx < -6 || fx > W + 2) {
                continue
            }
            const tail = (t >> 3) + i & 1
            ctx.fillStyle = sc.body
            ctx.fillRect(fx, fy, 4, 2)
            ctx.fillRect(fx + (dir > 0 ? 1 : 0), fy - 1, 3, 1)
            ctx.fillStyle = sc.fin
            ctx.fillRect(dir > 0 ? fx - 1 : fx + 4, fy + (tail ? 0 : 1), 1, 1)
            if (sc.stripe) {
                ctx.fillStyle = sc.stripe
                ctx.fillRect(fx + 2, fy - 1, 1, 3)
            }
        }
    }
    ctx.restore()
}

// ------------------------------------------------------------- kelp forest

// One kelp stalk: stacked segments that sway more towards the tip, with leaf
// blades on both sides.
function stalk(ctx, x, top, h, t, seed, w, cols, leaf) {
    const seg = 5
    for (let s = 0; s < h; s += seg) {
        const sway = Math.sin(t / 45 + seed + s / 22) * (s / 14)
        const px = Math.round(x + sway)
        ctx.fillStyle = (s / seg) % 2 ? cols[0] : cols[1]
        ctx.fillRect(px, top - s, w, seg)
        // A lit edge down the left of the stem and a dark one on the right.
        ctx.fillStyle = "rgba(255,255,255,0.16)"
        ctx.fillRect(px, top - s, 0.5, seg)
        ctx.fillStyle = "rgba(0,0,0,0.2)"
        ctx.fillRect(px + w - 0.5, top - s, 0.5, seg)
        if (leaf && (s / seg) % 3 === 1) {
            const side = ((s / seg + seed) | 0) % 2 ? 1 : -1
            // A leaf that rises and thins towards a lighter tip, in half units.
            for (let k = 0; k < leaf * 2; k++) {
                const lx = side > 0 ? px + w + k * 0.5 : px - 0.5 - k * 0.5
                const ly = top - s - k * 0.5 - (k > 1 ? 0.5 : 0)
                ctx.fillStyle = k === leaf * 2 - 1 ? "rgba(200,255,200,0.55)" : cols[0]
                ctx.fillRect(lx, ly, 0.5, k < leaf ? 1.5 : 1)
            }
        }
    }
}

// A layer of stalks: n of them over a repeating stretch of the world.
function kelpLayer(ctx, cam, t, top, n, period, par, minH, maxH, w, cols, leaf, seed) {
    for (let i = 0; i < n; i++) {
        const x = wrap(i * (period / n) + (hash(seed + i) % 17) - cam * par, period) - 40
        if (x < -12 || x > W + 6) {
            continue
        }
        const h = minH + (hash(seed + i * 7) % (maxH - minH))
        stalk(ctx, x, top, h, t, i + seed, w, cols, leaf)
    }
}

// The three back layers of the forest, farthest first, with the sunbeams
// between them.
function kelpBack(ctx, cam, t, top, th) {
    kelpLayer(ctx, cam, t, top, 18, 700, 0.3, 90, 150, 2, ["#1e5a44", "#194c3a"], 0, 100)
    kelpLayer(ctx, cam, t, top, 14, 640, 0.5, 70, 150, 3, ["#24694a", "#1d583e"], 3, 200)
    // Sunbeams slanting down between the stalks.
    for (let i = 0; i < 6; i++) {
        const bx = wrap(i * 97 - cam * 0.25, 580) - 120
        const wdt = 12 + (i * 7) % 12
        const a = 0.13 + 0.07 * Math.sin(t / 70 + i * 2)
        ctx.fillStyle = "rgba(255,250,200," + a.toFixed(3) + ")"
        ctx.beginPath()
        ctx.moveTo(bx, 0)
        ctx.lineTo(bx + wdt, 0)
        ctx.lineTo(bx + wdt + 80, top)
        ctx.lineTo(bx + 52, top)
        ctx.closePath()
        ctx.fill()
        ctx.fillStyle = "rgba(255,252,220," + (a * 0.7).toFixed(3) + ")"
        ctx.beginPath()
        ctx.moveTo(bx + 3, 0)
        ctx.lineTo(bx + wdt - 3, 0)
        ctx.lineTo(bx + wdt + 66, top)
        ctx.lineTo(bx + 62, top)
        ctx.closePath()
        ctx.fill()
    }
    kelpLayer(ctx, cam, t, top, 12, 620, 0.8, 60, 150, 3, th.kelp, 4, 300)
}

// A few thin stalks in front of the fish. Translucent, so play stays readable.
// None stand over the treasure cave (caveX is its world x, or far away), or
// the hole would be hidden just where the player has to find it.
function kelpFront(ctx, cam, t, top, caveX) {
    for (let i = 0; i < 4; i++) {
        const x = wrap(i * 231 + 90 - cam * 1.25, 920) - 60
        if (x < -10 || x > W + 4) {
            continue
        }
        if (Math.abs(x - (caveX - cam)) < 50) {
            continue
        }
        const h = 70 + (hash(500 + i) % 70)
        ctx.globalAlpha = 0.5
        stalk(ctx, x, top + 6, h, t, i * 3 + 1, 3, ["#0e3a28", "#0a2e20"], 4)
        ctx.globalAlpha = 1
    }
}

// ----------------------------------------------------------------- rocky deep

// A ruined hull far away: broken bow, a snapped mast, a tilted funnel.
function deepWreck(ctx, cam, top) {
    const x = Math.round(wrap(cam * -0.2 + 300, 900)) - 180
    if (x < -200 || x > W + 10) {
        return
    }
    const y = top - 16
    ctx.fillStyle = "#2c2570"
    ctx.beginPath()
    ctx.moveTo(x, y)
    ctx.lineTo(x + 4, y - 24)
    ctx.lineTo(x + 14, y - 46)
    ctx.lineTo(x + 30, y - 52)
    ctx.lineTo(x + 70, y - 48)
    ctx.lineTo(x + 84, y - 44)
    ctx.lineTo(x + 92, y - 50)
    ctx.lineTo(x + 100, y - 40)
    ctx.lineTo(x + 112, y - 44)
    ctx.lineTo(x + 124, y - 30)
    ctx.lineTo(x + 150, y - 22)
    ctx.lineTo(x + 160, y)
    ctx.closePath()
    ctx.fill()
    // Mast with a spar and a bit of rigging, snapped at the top.
    ctx.fillStyle = "#2c2570"
    ctx.fillRect(x + 46, y - 108, 3, 62)
    ctx.fillRect(x + 32, y - 98, 32, 2)
    ctx.fillRect(x + 62, y - 98, 1, 20)
    ctx.fillRect(x + 36, y - 98, 1, 14)
    ctx.fillRect(x + 44, y - 110, 2, 3)
    // Funnel, tilted over.
    ctx.beginPath()
    ctx.moveTo(x + 94, y - 46)
    ctx.lineTo(x + 104, y - 48)
    ctx.lineTo(x + 124, y - 76)
    ctx.lineTo(x + 114, y - 80)
    ctx.closePath()
    ctx.fill()
    // Broken planking and lit portholes in the hull.
    ctx.fillStyle = "#3d358c"
    ctx.fillRect(x + 16, y - 44, 60, 1)
    for (let k = 0; k < 6; k++) {
        ctx.fillRect(x + 12 + k * 12, y - 40, 2, 38)
    }
    ctx.fillStyle = "#6a60b8"
    for (let k = 0; k < 4; k++) {
        ctx.fillRect(x + 22 + k * 14, y - 30, 3, 3)
    }
    ctx.fillStyle = "#3d358c"
    ctx.fillRect(x + 94, y - 46, 8, 1)
}

// Jagged spires and cliffs, two layers.
function deepRocks(ctx, cam, top) {
    for (let layer = 0; layer < 2; layer++) {
        const par = layer ? 0.5 : 0.3
        const n = layer ? 8 : 9
        const period = layer ? 780 : 840
        const body = layer ? "#2a2058" : "#201a48"
        const edge = layer ? "#3c3080" : "#2e2662"
        for (let i = 0; i < n; i++) {
            const cx = wrap(i * (period / n) - cam * par, period) - 90
            if (cx < -80 || cx > W + 80) {
                continue
            }
            const h = (layer ? 50 : 70) + (hash(i + layer * 40) % 50)
            const bw = 24 + (hash(i * 3 + layer) % 22)
            const lean = (hash(i * 5 + 1 + layer) % 18) - 9
            ctx.fillStyle = body
            ctx.beginPath()
            ctx.moveTo(cx - bw, top + 2)
            ctx.lineTo(cx - bw + 4, top - h * 0.35)
            ctx.lineTo(cx - bw * 0.45 + lean * 0.3, top - h * 0.55)
            ctx.lineTo(cx - 5 + lean, top - h * 0.8)
            ctx.lineTo(cx + lean, top - h)
            ctx.lineTo(cx + 4 + lean, top - h * 0.7)
            ctx.lineTo(cx + bw * 0.4, top - h * 0.62)
            ctx.lineTo(cx + bw * 0.7, top - h * 0.3)
            ctx.lineTo(cx + bw, top + 2)
            ctx.closePath()
            ctx.fill()
            // A lit ridge down the left side.
            ctx.fillStyle = edge
            ctx.beginPath()
            ctx.moveTo(cx + lean, top - h)
            ctx.lineTo(cx - 5 + lean, top - h * 0.8)
            ctx.lineTo(cx - bw * 0.45 + lean * 0.3, top - h * 0.55)
            ctx.lineTo(cx - bw * 0.45 + 4 + lean * 0.3, top - h * 0.5)
            ctx.lineTo(cx - 2 + lean, top - h * 0.78)
            ctx.closePath()
            ctx.fill()
        }
    }
    // A low cliff wall with a ragged top, between the spires.
    ctx.fillStyle = "#1a1540"
    for (let x = -8; x < W + 8; x += 6) {
        const wx = Math.floor((x + cam * 0.4) / 6)
        const h = 14 + (hash(wx) % 16) + (hash(wx >> 2) % 12)
        ctx.fillRect(x, top - h, 6, h + 2)
    }
}

// Boulders and rubble on the floor, from the world x.
function deepFloor(ctx, cam, top) {
    for (let x = -30; x < W + 30; x += 3) {
        const wx = Math.floor((x + cam) / 3)
        const h = hash(wx * 5 + 2)
        if (wx % 10 === 0 && h % 3 !== 0) {
            const bw = 8 + (h >>> 4) % 12
            const bh = 5 + (h >>> 9) % 8
            ctx.fillStyle = "#2a2152"
            for (let s = 0; s < bh; s += 2) {
                const inset = Math.round(s * bw / (bh * 2.4))
                ctx.fillRect(x + inset, top - s + 1, bw - inset * 2, 2)
            }
            ctx.fillStyle = "#3d3178"
            ctx.fillRect(x + 2, top - bh + 3, Math.max(2, bw - 6), 1)
            ctx.fillStyle = "#17122f"
            ctx.fillRect(x + 1, top + 1, bw, 1)
        } else if (wx % 3 === 1 && h % 4 === 0) {
            ctx.fillStyle = (h >>> 3) % 2 ? "#2a2152" : "#3d3178"
            const rw = 2 + (h >>> 5) % 3
            ctx.fillRect(x, top + 3 - (h >>> 8) % 3, rw, 2)
            ctx.fillRect(x + 1, top + 2 - (h >>> 8) % 3, Math.max(1, rw - 2), 1)
        }
    }
}

// ------------------------------------------------------------ steam wreck

function gear(ctx, cx, cy, r, teeth, rot, body, dark) {
    for (let k = 0; k < teeth; k++) {
        const a = rot + k * Math.PI * 2 / teeth
        ctx.fillStyle = body
        ctx.fillRect(Math.round(cx + Math.cos(a) * (r + 1)) - 1, Math.round(cy + Math.sin(a) * (r + 1)) - 1, 3, 3)
    }
    disc(ctx, cx, cy, r, body)
    disc(ctx, cx, cy, Math.max(2, r - 3), dark)
    ctx.fillStyle = body
    for (let k = 0; k < 4; k++) {
        const a = rot + k * Math.PI / 2
        for (let d = 0; d < r - 2; d += 1) {
            ctx.fillRect(Math.round(cx + Math.cos(a) * d), Math.round(cy + Math.sin(a) * d), 1, 1)
        }
    }
    disc(ctx, cx, cy, 2, "#d8a850")
}

function gauge(ctx, cx, cy, value) {
    disc(ctx, cx, cy, 8, "#c08a30")
    disc(ctx, cx, cy, 6, "#16140e")
    ctx.fillStyle = "#6a5a30"
    for (let k = 0; k < 7; k++) {
        const a = -2.4 + k * 0.6
        ctx.fillRect(Math.round(cx + Math.cos(a) * 5), Math.round(cy + Math.sin(a) * 5), 1, 1)
    }
    ctx.fillStyle = "#e84030"
    ctx.fillRect(cx + 3, cy - 5, 2, 1)
    const a = -2.4 + value * 3.6
    ctx.fillStyle = "#f0e8c0"
    for (let d = 0; d < 5; d++) {
        ctx.fillRect(Math.round(cx + Math.cos(a) * d), Math.round(cy + Math.sin(a) * d), 1, 1)
    }
    disc(ctx, cx, cy, 1, "#c08a30")
}

function porthole(ctx, cx, cy, r, t, phase) {
    // A cone of greenish light falls from it.
    ctx.fillStyle = "rgba(90,230,170," + (0.05 + 0.02 * Math.sin(t / 40 + phase)).toFixed(3) + ")"
    ctx.beginPath()
    ctx.moveTo(cx - r + 2, cy + r - 2)
    ctx.lineTo(cx + r - 2, cy + r - 2)
    ctx.lineTo(cx + r + 26, cy + 70)
    ctx.lineTo(cx - r + 6, cy + 70)
    ctx.closePath()
    ctx.fill()
    disc(ctx, cx, cy, r + 2, "#7a5420")
    disc(ctx, cx, cy, r, "#c08a30")
    disc(ctx, cx, cy, r - 2, "#0c3a32")
    disc(ctx, cx, cy, r - 4, "#2a8a6c")
    ctx.fillStyle = "rgba(200,255,225,0.55)"
    ctx.fillRect(cx - r + 4, cy - r + 4, 2, 1)
    ctx.fillRect(cx - r + 3, cy - r + 5, 1, 2)
    // Bolts around the rim.
    ctx.fillStyle = "#4a3210"
    for (let k = 0; k < 8; k++) {
        const a = k * Math.PI / 4 + 0.4
        ctx.fillRect(Math.round(cx + Math.cos(a) * (r + 1)), Math.round(cy + Math.sin(a) * (r + 1)), 1, 1)
    }
}

// The inside of a sunken steam ship: riveted iron, brass and copper pipes with
// valves, gears that turn slowly, a boiler, portholes with greenish light, a
// swaying lantern, a hanging chain and puffs of steam.
function steamWreck(ctx, t, top) {
    // Iron plates with riveted seams.
    ctx.fillStyle = "#13100e"
    ctx.fillRect(0, 0, W, H)
    for (let y = 8; y < top; y += 26) {
        ctx.fillStyle = (y / 26 | 0) % 2 ? "#1a1613" : "#17130f"
        ctx.fillRect(0, y, W, 25)
        ctx.fillStyle = "#0a0807"
        ctx.fillRect(0, y + 25, W, 1)
        ctx.fillStyle = "#3a3128"
        for (let x = 4; x < W; x += 9) {
            ctx.fillRect(x, y + 23, 2, 1)
        }
    }
    // Hull ribs and cross beams.
    for (let x = 30; x < W; x += 52) {
        ctx.fillStyle = "#28221d"
        ctx.fillRect(x, 8, 6, top - 8)
        ctx.fillStyle = "#4a4036"
        ctx.fillRect(x, 8, 1, top - 8)
        ctx.fillStyle = "#0a0807"
        ctx.fillRect(x + 5, 8, 1, top - 8)
        ctx.fillStyle = "#6a5c4a"
        for (let y = 14; y < top - 6; y += 12) {
            ctx.fillRect(x + 3, y, 1, 1)
        }
    }
    for (const by of [62, 122]) {
        ctx.fillStyle = "#231e1a"
        ctx.fillRect(4, by, W - 10, 4)
        ctx.fillStyle = "#4a4036"
        ctx.fillRect(4, by, W - 10, 1)
        ctx.fillStyle = "#6a5c4a"
        for (let x = 8; x < W - 8; x += 12) {
            ctx.fillRect(x, by + 2, 1, 1)
        }
    }
    // Greenish portholes.
    porthole(ctx, 156, 40, 9, t, 0)
    porthole(ctx, 292, 96, 8, t, 2)
    // The boiler, with a firebox and a chimney pipe.
    const bx = 166
    const bw = 70
    ctx.fillStyle = "#6a3a22"
    ctx.fillRect(bx, top - 46, bw, 46)
    ctx.fillRect(bx + 8, top - 52, bw - 16, 6)
    ctx.fillStyle = "#8f5430"
    ctx.fillRect(bx, top - 46, bw, 3)
    ctx.fillRect(bx + 8, top - 52, bw - 16, 2)
    ctx.fillStyle = "#4a2614"
    for (let x = bx + 12; x < bx + bw - 6; x += 14) {
        ctx.fillRect(x, top - 46, 3, 46)
    }
    ctx.fillStyle = "#b07a50"
    for (let x = bx + 12; x < bx + bw - 6; x += 14) {
        for (let y = top - 42; y < top - 4; y += 8) {
            ctx.fillRect(x + 1, y, 1, 1)
        }
    }
    const flick = 0.55 + 0.25 * Math.sin(t / 3) + 0.2 * Math.sin(t / 7.3)
    ctx.fillStyle = "#1a0e08"
    ctx.fillRect(bx + 8, top - 24, 20, 18)
    ctx.fillStyle = "rgba(255,150,40," + flick.toFixed(3) + ")"
    ctx.fillRect(bx + 10, top - 22, 16, 14)
    ctx.fillStyle = "rgba(255,230,120," + (flick * 0.8).toFixed(3) + ")"
    ctx.fillRect(bx + 13, top - 18, 10, 8)
    ctx.fillStyle = "rgba(255,150,40," + (0.06 * flick).toFixed(3) + ")"
    ctx.fillRect(bx - 14, top - 46, 46, 46)
    gauge(ctx, bx + 50, top - 30, 0.5 + 0.4 * Math.sin(t / 55))
    ctx.fillStyle = "#6a3a22"
    ctx.fillRect(bx + 30, 24, 6, top - 52 - 24)
    ctx.fillStyle = "#8f5430"
    ctx.fillRect(bx + 30, 24, 1, top - 52 - 24)
    // Brass pipe along the top with flanges, and a copper pipe down the wall.
    ctx.fillStyle = "#a8742a"
    ctx.fillRect(0, 22, W, 5)
    ctx.fillStyle = "#e0b050"
    ctx.fillRect(0, 22, W, 1)
    ctx.fillStyle = "#5c3c12"
    ctx.fillRect(0, 26, W, 1)
    for (const jx of [48, 120, 200, 276]) {
        ctx.fillStyle = "#7a5018"
        ctx.fillRect(jx, 19, 7, 11)
        ctx.fillStyle = "#d8a850"
        ctx.fillRect(jx + 1, 19, 1, 11)
        ctx.fillStyle = "#3a2608"
        ctx.fillRect(jx + 3, 20, 1, 1)
        ctx.fillRect(jx + 3, 28, 1, 1)
    }
    ctx.fillStyle = "#a8532e"
    ctx.fillRect(268, 27, 5, top - 27)
    ctx.fillStyle = "#d88060"
    ctx.fillRect(268, 27, 1, top - 27)
    ctx.fillStyle = "#5c2812"
    ctx.fillRect(272, 27, 1, top - 27)
    // A valve with a red wheel on the copper pipe.
    ctx.fillStyle = "#7a5018"
    ctx.fillRect(265, 104, 11, 6)
    ctx.fillStyle = "#b02a22"
    ctx.fillRect(263, 100, 15, 2)
    ctx.fillRect(270, 102, 1, 3)
    ctx.fillStyle = "#e05a48"
    ctx.fillRect(263, 100, 15, 1)
    // A brass pipe along the floor, elbowing up the left side.
    ctx.fillStyle = "#a8742a"
    ctx.fillRect(10, top - 6, 150, 4)
    ctx.fillStyle = "#e0b050"
    ctx.fillRect(10, top - 6, 150, 1)
    ctx.fillStyle = "#7a5018"
    ctx.fillRect(40, top - 8, 6, 8)
    ctx.fillRect(100, top - 8, 6, 8)
    // Gears, turning slowly against each other.
    const rot = t / 90
    gear(ctx, 282, 52, 13, 9, rot, "#8a6a2a", "#14110d")
    gear(ctx, 262, 66, 8, 6, -rot * 13 / 8 + 0.3, "#6a5030", "#14110d")
    gear(ctx, 24, 56, 9, 7, rot * 1.2, "#6a5a3a", "#14110d")
    // Gauges.
    gauge(ctx, 214, 56, 0.45 + 0.45 * Math.sin(t / 40 + 1))
    gauge(ctx, 236, 72, 0.5 + 0.4 * Math.sin(t / 65))
    // A hanging chain, with a hook.
    const cwx = 232
    for (let y = 8; y < 76; y += 4) {
        const sway = Math.round(Math.sin(t / 50 + y / 30) * (y / 30))
        ctx.fillStyle = (y / 4) % 2 ? "#6a6458" : "#403c34"
        ctx.fillRect(cwx + sway, y, 3, 3)
    }
    ctx.fillStyle = "#6a6458"
    ctx.fillRect(cwx + Math.round(Math.sin(t / 50 + 2.5) * 2.5) - 1, 76, 5, 2)
    ctx.fillRect(cwx + Math.round(Math.sin(t / 50 + 2.5) * 2.5) - 1, 78, 2, 4)
    // The lantern swings on a chain from the ceiling.
    const lx = 96 + Math.round(Math.sin(t / 30) * 2)
    ctx.fillStyle = "rgba(255,200,90," + (0.10 + 0.04 * Math.sin(t / 5)).toFixed(3) + ")"
    ctx.fillRect(lx - 20, 24, 44, 44)
    for (let y = 8; y < 24; y += 3) {
        ctx.fillStyle = (y / 3) % 2 ? "#6b6050" : "#463e30"
        ctx.fillRect(96 + Math.round(Math.sin(t / 30) * 2 * (y - 8) / 16), y, 2, 2)
    }
    ctx.fillStyle = "#7a5018"
    ctx.fillRect(lx - 3, 24, 8, 1)
    ctx.fillRect(lx - 3, 32, 8, 1)
    ctx.fillStyle = "#ffd070"
    ctx.fillRect(lx - 2, 25, 6, 7)
    ctx.fillStyle = "#fff0b0"
    ctx.fillRect(lx, 27, 2, 3)
    // Steam and bubble puffs leaking out of the pipe joints.
    for (let k = 0; k < 8; k++) {
        const jx = [51, 123, 203, 279][k % 4] + (k >= 4 ? 2 : 0)
        const age = (t * 0.7 + k * 17) % 56
        const a = 0.5 * (1 - age / 56)
        ctx.fillStyle = "rgba(225,235,228," + a.toFixed(3) + ")"
        const sz = 1 + Math.floor(age / 18)
        const py = Math.round(30 + age * 1.2)
        ctx.fillRect(Math.round(jx + Math.sin(age / 7 + k) * 2), 19 - Math.round(age * 0.35), sz, sz)
        if (k % 2 === 0 && py < top - 20) {
            ctx.fillRect(Math.round(jx + 3 + Math.sin(age / 5 + k) * 2), py, 1, 1)
        }
    }
    // Walls, ceiling and floor of iron over it all.
    ctx.fillStyle = "#2e2823"
    ctx.fillRect(0, 0, W, 8)
    ctx.fillRect(0, top, W, H - top)
    ctx.fillRect(W - 6, 0, 6, H)
    ctx.fillRect(0, 0, 4, top - 40)
    ctx.fillStyle = "#4a4036"
    ctx.fillRect(0, 7, W, 1)
    ctx.fillRect(0, top, W, 1)
    ctx.fillRect(W - 6, 0, 1, top)
    ctx.fillStyle = "#6a5c4a"
    for (let x = 6; x < W; x += 10) {
        ctx.fillRect(x, 3, 2, 1)
        ctx.fillRect(x, top + 6, 2, 1)
    }
    for (let y = 8; y < top; y += 14) {
        ctx.fillRect(W - 4, y, 1, 1)
    }
}

// ------------------------------------------------------------ the U-boat level
//
// Cold grey-blue water over a battleground: a broken destroyer and the walls
// of a submarine pen far behind, searchlights sweeping down from patrol boats,
// an anti-submarine net with floats and sonar buoys, and steel on the floor.
// All of it stays darker and duller than the mines, torpedoes and depth
// charges, which are the brightest things on this level.

// Far layer: a destroyer broken in two, the pen with its arches, searchlights.
function navalFar(ctx, cam, t, top) {
    // Searchlight beams from the surface, slowly sweeping. Faint on purpose.
    for (let k = 0; k < 2; k++) {
        const sx = 70 + k * 170 + Math.round(Math.sin(t / 140 + k * 2.1) * 22)
        const reach = 70 + Math.sin(t / 90 + k) * 24
        ctx.fillStyle = "rgba(200,225,235,0.06)"
        ctx.beginPath()
        ctx.moveTo(sx - 2, 6)
        ctx.lineTo(sx + 2, 6)
        ctx.lineTo(sx + 2 + reach * 0.55 * (k ? -1 : 1) + 14, top - 10)
        ctx.lineTo(sx - 2 + reach * 0.55 * (k ? -1 : 1) - 14, top - 10)
        ctx.closePath()
        ctx.fill()
        ctx.fillStyle = "rgba(200,225,235,0.05)"
        ctx.fillRect(sx - 3, 4, 6, 2)
    }
    // The submarine pen: a long concrete wall with three arched bays.
    const px = Math.round(wrap(cam * -0.18 + 120, 1100)) - 330
    if (px > -300 && px < W + 10) {
        ctx.fillStyle = "#1f3342"
        ctx.fillRect(px, top - 44, 230, 44)
        ctx.fillRect(px - 6, top - 50, 242, 6)
        ctx.fillStyle = "#162733"
        for (let b = 0; b < 3; b++) {
            const bx = px + 14 + b * 72
            ctx.fillRect(bx, top - 26, 52, 26)
            ctx.fillRect(bx + 4, top - 31, 44, 5)
            ctx.fillRect(bx + 10, top - 34, 32, 3)
        }
        // A cracked corner and a gap where the roof fell in.
        ctx.fillStyle = "#1a2d3b"
        ctx.fillRect(px + 150, top - 50, 26, 6)
        ctx.fillRect(px + 216, top - 40, 14, 8)
        ctx.fillRect(px + 90, top - 49, 1, 5)
    }
    // A destroyer snapped in two, bow up, stern low, far behind.
    const dx = Math.round(wrap(cam * -0.1 + 600, 1500)) - 380
    if (dx > -240 && dx < W + 10) {
        const y = top - 4
        ctx.fillStyle = "#223a4a"
        ctx.beginPath()
        ctx.moveTo(dx, y)
        ctx.lineTo(dx + 6, y - 14)
        ctx.lineTo(dx + 70, y - 22)
        ctx.lineTo(dx + 76, y - 12)
        ctx.lineTo(dx + 90, y)
        ctx.closePath()
        ctx.fill()
        // Bridge, funnel and a gun barrel.
        ctx.fillRect(dx + 26, y - 32, 18, 12)
        ctx.fillRect(dx + 30, y - 38, 6, 6)
        ctx.fillRect(dx + 50, y - 36, 5, 15)
        ctx.fillRect(dx + 10, y - 22, 12, 2)
        ctx.fillRect(dx + 2, y - 26, 12, 1)
        // Stern half, lying on its side further right.
        ctx.beginPath()
        ctx.moveTo(dx + 110, y)
        ctx.lineTo(dx + 116, y - 10)
        ctx.lineTo(dx + 170, y - 6)
        ctx.lineTo(dx + 188, y - 16)
        ctx.lineTo(dx + 196, y)
        ctx.closePath()
        ctx.fill()
        ctx.fillRect(dx + 140, y - 18, 8, 12)
        ctx.fillStyle = "#2c4757"
        ctx.fillRect(dx + 30, y - 28, 10, 1)
        ctx.fillRect(dx + 20, y - 16, 40, 1)
    }
}

// Middle layer: the anti-submarine net hanging from floats, mooring chains
// down to the floor, and sonar buoys with a slow blinking light.
function navalNet(ctx, cam, t, top) {
    const step = 36
    const base = Math.floor(cam * 0.55 / step)
    const netY = 15
    for (let i = base - 1; i < base + Math.ceil(W / step) + 2; i++) {
        const x = Math.round(i * step - cam * 0.55)
        const h = hash(i * 7 + 5)
        // Float on the surface line, a cord down to the net.
        ctx.fillStyle = "#3e5d6e"
        ctx.fillRect(x, netY - 3, 3, 3)
        ctx.fillStyle = "#566f7c"
        ctx.fillRect(x, netY - 3, 3, 1)
        ctx.fillStyle = "#2c4757"
        ctx.fillRect(x + 1, netY, 1, 8 + h % 8)
        // Sonar buoy every few floats: a small can on a tether and a blink.
        if (h % 5 === 0) {
            const by = netY + 22 + (h >>> 5) % 14
            ctx.fillStyle = "#2a4150"
            ctx.fillRect(x - 1, netY + 8, 1, by - netY - 8)
            ctx.fillStyle = "#3e5d6e"
            ctx.fillRect(x - 3, by, 6, 5)
            ctx.fillStyle = "#2a4150"
            ctx.fillRect(x - 3, by + 4, 6, 1)
            if ((Math.floor(t / 30) + i) % 4 === 0) {
                ctx.fillStyle = "#7fa890"
                ctx.fillRect(x - 1, by - 1, 2, 2)
            }
        }
    }
    // The net itself: a sagging mesh in two shades, rows of diamonds.
    const x0 = -Math.round(wrap(cam * 0.55, 6))
    ctx.fillStyle = "#27404f"
    for (let row = 0; row < 4; row++) {
        const y = netY + 4 + row * 6
        for (let x = x0; x < W; x += 6) {
            ctx.fillRect(x + (row % 2) * 3, y, 1, 1)
            ctx.fillRect(x + (row % 2) * 3 + 1, y + 1, 1, 1)
            ctx.fillRect(x + (row % 2) * 3 - 1, y + 1, 1, 1)
            ctx.fillRect(x + (row % 2) * 3, y + 2, 1, 1)
        }
    }
    // Mooring chains from the pen floor up into the dark.
    const cstep = 190
    const cbase = Math.floor(cam * 0.7 / cstep)
    for (let i = cbase - 1; i < cbase + 3; i++) {
        const x = Math.round(i * cstep + 40 + (hash(i + 3) % 60) - cam * 0.7)
        const len = 40 + hash(i + 11) % 40
        ctx.fillStyle = "#2c4352"
        for (let s = 0; s < len; s += 3) {
            const sway = Math.round(Math.sin(t / 60 + s / 9 + i) * 1.2)
            ctx.fillRect(x + sway, top - s, 1, 2)
            ctx.fillRect(x + sway + 1, top - s - 1, 1, 1)
        }
        ctx.fillRect(x - 2, top - 2, 6, 3)
    }
}

// Near layer, drawn over the floor: oil drums, torpedo casings, hull plates,
// a rusty anchor and loose cable. Placed from world x so they stay put.
function navalFloor(ctx, cam, top) {
    const step = 26
    const first = Math.floor((cam - 40) / step)
    for (let i = first; i < first + Math.ceil((W + 80) / step); i++) {
        const h = hash(i * 13 + 1)
        const x = Math.round(i * step + (h % 12) - cam)
        const kind = (h >>> 4) % 9
        if (kind === 0) {
            // Oil drum, ribbed, one lying over.
            ctx.fillStyle = "#4b5f6b"
            ctx.fillRect(x, top - 7, 6, 8)
            ctx.fillStyle = "#6a7f8b"
            ctx.fillRect(x, top - 7, 6, 1)
            ctx.fillRect(x, top - 4, 6, 1)
            ctx.fillStyle = "#33454f"
            ctx.fillRect(x + 5, top - 7, 1, 8)
        } else if (kind === 1) {
            // Torpedo casing lying on the floor, empty, with a broken tail.
            ctx.fillStyle = "#3b4f5a"
            ctx.fillRect(x, top - 4, 22, 4)
            ctx.fillRect(x + 22, top - 3, 2, 2)
            ctx.fillStyle = "#566d7a"
            ctx.fillRect(x + 1, top - 4, 20, 1)
            ctx.fillStyle = "#2a3a43"
            ctx.fillRect(x + 8, top - 4, 1, 4)
            ctx.fillRect(x + 15, top - 4, 1, 4)
            ctx.fillRect(x - 3, top - 7, 3, 1)
            ctx.fillRect(x - 3, top - 2, 3, 1)
        } else if (kind === 2) {
            // Hull plate leaning on a rock, with rivet rows.
            const ph = 12 + (h >>> 9) % 8
            ctx.fillStyle = "#3b4f5a"
            for (let s = 0; s < ph; s += 2) {
                ctx.fillRect(x + (s >> 2), top - s - 2, 11, 2)
            }
            ctx.fillStyle = "#566d7a"
            for (let s = 3; s < ph - 2; s += 4) {
                ctx.fillRect(x + (s >> 2) + 2, top - s - 2, 1, 1)
                ctx.fillRect(x + (s >> 2) + 5, top - s - 2, 1, 1)
                ctx.fillRect(x + (s >> 2) + 8, top - s - 2, 1, 1)
            }
        } else if (kind === 3) {
            // A coil of cable and a bit running off.
            ctx.fillStyle = "#22323c"
            ctx.fillRect(x, top - 2, 8, 3)
            ctx.fillRect(x + 1, top - 3, 6, 1)
            ctx.fillStyle = "#33454f"
            ctx.fillRect(x + 2, top - 1, 4, 1)
            ctx.fillStyle = "#22323c"
            ctx.fillRect(x + 8, top, 9, 1)
            ctx.fillRect(x + 16, top + 1, 6, 1)
        } else if (kind === 4) {
            // Rusty anchor, the one warm colour on the floor, still dull.
            ctx.fillStyle = "#6b4a36"
            ctx.fillRect(x + 4, top - 10, 2, 11)
            ctx.fillRect(x + 1, top - 9, 8, 1)
            ctx.fillRect(x, top - 2, 3, 2)
            ctx.fillRect(x + 7, top - 2, 3, 2)
            ctx.fillRect(x + 1, top, 8, 1)
            ctx.fillStyle = "#4d3426"
            ctx.fillRect(x + 4, top - 12, 2, 2)
        } else if (kind === 5) {
            // Pen rubble: broken concrete blocks with rebar.
            ctx.fillStyle = "#3a4a54"
            ctx.fillRect(x, top - 5, 9, 6)
            ctx.fillRect(x + 7, top - 8, 6, 9)
            ctx.fillStyle = "#4e606b"
            ctx.fillRect(x, top - 5, 9, 1)
            ctx.fillRect(x + 7, top - 8, 6, 1)
            ctx.fillStyle = "#6b4a36"
            ctx.fillRect(x + 11, top - 13, 1, 5)
            ctx.fillRect(x + 4, top - 8, 1, 3)
        }
    }
}

// ------------------------------------------------------------ progress indicators
//
// For the levels where a boat on the surface makes no sense. Both run along the
// top of the screen from left to right, like the boat, and are given the
// position worked out by Logic.progressPos: pos.x (left edge), pos.y (a small
// bob), pos.dir (1 right, -1 left), pos.unknown, pos.width.

// The deep: a small anglerfish with a glowing lure, leaving a trail of lit
// plankton. The lit trail is what is done; dim specks ahead show what is left.
// While the length is not known it wanders to and fro, the trail fading behind.
function lanternProgress(ctx, t, pos) {
    const cx = pos.x + (pos.width >> 1)
    const cy = 7 + pos.y
    for (let x = 3; x < pos.end - 3; x += 5) {
        const h = hash(x * 3 + 1)
        const y = 6 + (h % 5) - 2
        if (pos.unknown) {
            const behind = (cx - x) * pos.dir
            if (behind < 6 || behind > 56) {
                continue
            }
            ctx.globalAlpha = Math.max(0.1, 1 - behind / 56) * (0.55 + 0.45 * Math.sin(t / 7 + h))
            ctx.fillStyle = (h >>> 3) % 3 ? "#7fe8ff" : "#d8fff4"
            ctx.fillRect(x, y, 1, 1)
        } else if (x < cx - 4) {
            const tw = 0.55 + 0.45 * Math.sin(t / (6 + h % 7) + h)
            ctx.globalAlpha = tw
            ctx.fillStyle = (h >>> 3) % 3 ? "#7fe8ff" : "#d8fff4"
            ctx.fillRect(x, y, 1, 1)
            if (h % 4 === 0) {
                ctx.globalAlpha = tw * 0.4
                ctx.fillRect(x - 1, y, 3, 1)
                ctx.fillRect(x, y - 1, 1, 3)
            }
        } else if (x > cx + 8) {
            ctx.globalAlpha = 0.28
            ctx.fillStyle = "#3f6c82"
            ctx.fillRect(x, y, 1, 1)
        }
    }
    ctx.globalAlpha = 1
    // The fish: a dark body, a fin, an eye, and the lure on its stalk.
    const d = pos.dir
    const px = (dx, w) => d > 0 ? cx + dx : cx - dx - w + 1
    ctx.fillStyle = "#4f7aa8"
    ctx.fillRect(px(-4, 8), cy - 1, 8, 4)
    ctx.fillRect(px(-3, 6), cy - 2, 6, 6)
    ctx.fillStyle = "#3a5c86"
    ctx.fillRect(px(-7, 3), cy - (Math.floor(t / 8) % 2), 3, 3)
    ctx.fillStyle = "#7fa6cc"
    ctx.fillRect(px(-3, 6), cy - 2, 6, 1)
    ctx.fillStyle = "#e8fbff"
    ctx.fillRect(px(2, 1), cy, 1, 1)
    ctx.fillStyle = "#c9f0ff"
    ctx.fillRect(px(2, 3), cy + 2, 3, 1)
    // Stalk and lure with a soft halo.
    const lx = px(5, 1)
    ctx.fillStyle = "#4f7aa8"
    ctx.fillRect(px(1, 3), cy - 3, 3, 1)
    ctx.fillRect(px(4, 1), cy - 4, 1, 1)
    const pulse = 0.5 + 0.5 * Math.sin(t / 10)
    ctx.globalAlpha = 0.18 + 0.12 * pulse
    disc(ctx, lx, cy - 4, 5, "#fff2a0")
    ctx.globalAlpha = 0.25 + 0.2 * pulse
    disc(ctx, lx, cy - 4, 3, "#fff2a0")
    ctx.globalAlpha = 1
    ctx.fillStyle = "#fffbe0"
    ctx.fillRect(lx - 1, cy - 5, 2, 2)
}

// The U-boat: a small yellow rescue bathyscaphe with a searchlight. The cable
// it lays behind it is what is done; a dotted line ahead is what is left. While
// the length is not known it patrols to and fro and pings with sonar rings.
function minisubProgress(ctx, t, pos) {
    const d = pos.dir
    const x0 = pos.x
    const cy = 6 + pos.y
    const cx = x0 + (pos.width >> 1)
    const px = (dx, w) => d > 0 ? x0 + dx : x0 + pos.width - dx - w
    const tail = px(0, 1)
    // Cable and the dots of what is left.
    if (!pos.unknown) {
        ctx.fillStyle = "#dfe9ee"
        for (let x = 0; x < tail; x += 1) {
            ctx.fillRect(x, cy + 3, 1, 1)
        }
        ctx.fillStyle = "#ffd24a"
        for (let x = 6; x < tail; x += 16) {
            ctx.fillRect(x, cy + 2, 1, 3)
        }
        ctx.fillStyle = "rgba(190,215,230,0.35)"
        for (let x = x0 + pos.width + 6; x < pos.end; x += 4) {
            ctx.fillRect(x, cy + 3, 1, 1)
        }
    } else {
        // Patrol: the cable lies as a faint line behind, fading.
        for (let k = 3; k < 50; k += 2) {
            const x = Math.round(d > 0 ? tail - k : tail + k)
            ctx.globalAlpha = Math.max(0.08, 0.7 - k / 60)
            ctx.fillStyle = "#dfe9ee"
            ctx.fillRect(x, cy + 3, 1, 1)
        }
        ctx.globalAlpha = 1
    }
    // Sonar ping rings from the belly, slow and thin.
    const cycle = pos.unknown ? 36 : 90
    const age = t % cycle
    const ping = Math.min(cycle, 36)
    if (age < ping) {
        const r = 3 + age * 0.4
        ctx.strokeStyle = "rgba(160,235,255," + (0.5 * (1 - age / ping)).toFixed(2) + ")"
        ctx.lineWidth = 1
        ctx.beginPath()
        ctx.arc(cx + 0.5, cy + 3.5, r, 0.15 * Math.PI, 0.85 * Math.PI)
        ctx.stroke()
    }
    // Searchlight cone ahead and down.
    ctx.fillStyle = "rgba(255,240,170,0.16)"
    ctx.beginPath()
    const nose = px(pos.width, 1)
    ctx.moveTo(nose, cy + 1)
    ctx.lineTo(nose + d * 24, cy - 2)
    ctx.lineTo(nose + d * 24, cy + 9)
    ctx.closePath()
    ctx.fill()
    // Propeller, hull, tower, window, lamp.
    const spin = Math.floor(t / 3) % 2
    ctx.fillStyle = "#8a6a14"
    ctx.fillRect(px(0, 2), cy + 1 - spin, 2, 2 + spin * 2)
    ctx.fillStyle = "#a07a10"
    ctx.fillRect(px(2, 16), cy + 1, 16, 5)
    ctx.fillStyle = "#f2c230"
    ctx.fillRect(px(3, 14), cy, 14, 5)
    ctx.fillRect(px(2, 16), cy + 1, 16, 3)
    ctx.fillStyle = "#ffe27a"
    ctx.fillRect(px(4, 11), cy, 11, 1)
    ctx.fillStyle = "#f2c230"
    ctx.fillRect(px(7, 6), cy - 2, 6, 3)
    ctx.fillStyle = "#a07a10"
    ctx.fillRect(px(9, 1), cy - 4, 1, 2)
    ctx.fillRect(px(9, 3), cy - 4, 3, 1)
    ctx.fillStyle = "#bfeaff"
    ctx.fillRect(px(8, 2), cy - 1, 2, 2)
    ctx.fillRect(px(13, 2), cy + 1, 2, 2)
    ctx.fillStyle = "#fff6c0"
    ctx.fillRect(px(17, 2), cy + 1, 2, 2)
    const blink = Math.floor(t / 20) % 2
    ctx.fillStyle = blink ? "#ff6a5a" : "#7a2a24"
    ctx.fillRect(px(10, 1), cy - 5, 1, 1)
}

// ------------------------------------------------------------- hi-bit helpers

// A Bayer-dithered blend between two stacked water bands: a strip of
// half-unit checker rows, thicker rows first, so the join reads as a gradient.
function ditherBands(ctx, bands, bandH, width) {
    ctx.save()
    ctx.setLineDash([0.5, 0.5])
    ctx.lineWidth = 0.5
    for (let i = 1; i < bands.length; i++) {
        const y = i * bandH
        // Three rows each side: sparse above the join, dense below.
        for (let r = 0; r < 4; r++) {
            ctx.strokeStyle = bands[i]
            ctx.lineDashOffset = (r % 2) * 0.5
            ctx.beginPath()
            ctx.moveTo(0, y - 3 + r * 0.5 + 0.25)
            ctx.lineTo(width, y - 3 + r * 0.5 + 0.25)
            ctx.stroke()
        }
        for (let r = 0; r < 4; r++) {
            ctx.strokeStyle = bands[i - 1]
            ctx.lineDashOffset = (r % 2) * 0.5
            ctx.beginPath()
            ctx.moveTo(0, y + 1 + r * 0.5 + 0.25)
            ctx.lineTo(width, y + 1 + r * 0.5 + 0.25)
            ctx.stroke()
        }
    }
    ctx.restore()
}

// The floor's lit top edge, pebble dashes and a few round stones with a
// highlight, all from the world x so they stand still while the camera moves.
function floorDetail(ctx, cam, top, speckles, rock) {
    ctx.fillStyle = "rgba(255,255,255,0.12)"
    ctx.fillRect(0, top, W, 1)
    ctx.fillStyle = "rgba(0,0,0,0.12)"
    ctx.fillRect(0, top + 1, W, 0.5)
    for (let x = 0; x < W; x += 3) {
        const wx = Math.floor(x + cam)
        const h = hash(wx * 5 + 11)
        if (h % 5 < 2) {
            ctx.fillStyle = h % 2 ? speckles[0] : speckles[1]
            ctx.fillRect(x, top + 3 + h % 15, 1 + h % 2 * 0.5, 0.5)
        }
    }
    for (let x = 0; x < W; x += 5) {
        const wx = Math.floor(x + cam)
        const h = hash(wx * 3 + 7)
        if (h % 9 === 0) {
            const y = top + 4 + (h >> 3) % 12
            ctx.fillStyle = "rgba(0,0,0,0.25)"
            ctx.fillRect(x - 0.5, y + 1.5, 4, 0.5)
            ctx.fillStyle = rock
            ctx.fillRect(x, y, 3, 2)
            ctx.fillRect(x - 0.5, y + 0.5, 4, 1)
            ctx.fillStyle = "rgba(255,255,255,0.25)"
            ctx.fillRect(x + 0.5, y, 1.5, 0.5)
        }
    }
}

// A ridge of the far hills, one unit per step, with a lit rim along the slopes.
function ridge(ctx, cx, top, rh, fill) {
    for (let s = 0; s < rh; s += 1) {
        const half = Math.round((rh - s) * 0.9 + 6)
        ctx.fillStyle = fill
        ctx.fillRect(cx - half, top - s, half * 2, 1)
        ctx.fillStyle = "rgba(150,200,230,0.16)"
        ctx.fillRect(cx - half, top - s, 1.5, 1)
        ctx.fillRect(cx + half - 1.5, top - s, 1.5, 1)
    }
    ctx.fillStyle = "rgba(150,200,230,0.2)"
    ctx.fillRect(cx - 6, top - rh, 12, 0.5)
}
