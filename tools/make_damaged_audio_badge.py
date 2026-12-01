#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

"""The damaged-audio badge (src/gui/qml/icons/damaged_audio.svg).

A white badge with a near-black ring holding a red waveform, snapped
through the middle along a zigzag: the left half moved by (-1.6, -1.1)
and turned -6 degrees about (18, 12), the right half moved by
(+1.6, +1.1) and turned +6 degrees. Each half is edged in near-black on
every side, the break included (1.3 units, as the ring). Damaged audio as
a broken wave; deliberately not a cross.

The design as drawn uses <clipPath>: each half is the whole badge clipped
to its side of the zigzag, and the break's edge is the zigzag stroked at
2.6 and clipped to the half and to the half's badge. Qt's SVG renderer
(behind Qt Quick's Image) does not apply <clipPath> (see flatten_logo.py),
so this script bakes the clipping into the geometry instead: each half is
two polygons, near-black (the badge grown by half the ring, cut to the
half) and white (the badge shrunk by half the ring, cut to the half less
1.3 units along the break), and its own wave stroked over them. Curves are
flattened to short lines. Run it and commit its output:

    tools/make_damaged_audio_badge.py > src/gui/qml/icons/damaged_audio.svg
"""

import math

RED = "#e74c3c"  # Theme.dangerBorder
INK = "#111"
WHITE = "#fff"
CENTRE = (18.0, 12.0)
HALVES = [
    # (offset, degrees, the zigzag of the break, which side is this half's,
    #  the half's own wave)
    ((-1.6, -1.1), -6.0, [(18.6, -4.0), (16.0, 5.4), (19.2, 8.8), (16.0, 13.0), (18.6, 25.0)], -1,
     "M4 12h2l1.8-5 2.4 10 1.8-6.4 1.6 3"),
    ((1.6, 1.1), 6.0, [(20.4, -4.0), (17.8, 5.4), (21.0, 8.8), (17.8, 13.0), (20.4, 25.0)], 1,
     "M22.4 12.4l1.6-4 2 7.6 2-6 1.6 2h2.4"),
]
# The badge: rect x=1 y=1.5 34 x 21, rx 7, ringed 1.3 wide on its edge.
BODY = (1.0, 1.5, 35.0, 22.5, 7.0)
RING = 1.3
EDGE = 1.3


def rounded_rect(x0, y0, x1, y1, r, steps=24):
    """Clockwise in SVG's y-down coordinates."""
    corners = [(x1 - r, y0 + r, -90), (x1 - r, y1 - r, 0), (x0 + r, y1 - r, 90), (x0 + r, y0 + r, 180)]
    points = []
    for cx, cy, start in corners:
        for i in range(steps + 1):
            a = math.radians(start + 90 * i / steps)
            points.append((cx + r * math.cos(a), cy + r * math.sin(a)))
    return points


def moved(points, offset, degrees):
    a = math.radians(degrees)
    cx, cy = CENTRE
    out = []
    for x, y in points:
        dx, dy = x - cx, y - cy
        out.append((cx + dx * math.cos(a) - dy * math.sin(a) + offset[0],
                    cy + dx * math.sin(a) + dy * math.cos(a) + offset[1]))
    return out


def cross(o, a, b):
    return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])


def area(points):
    return sum(p[0] * q[1] - q[0] * p[1] for p, q in zip(points, points[1:] + points[:1])) / 2


def clip(subject, convex):
    """Sutherland-Hodgman: `subject` (any simple polygon) cut to `convex`."""
    turn = 1 if area(convex) > 0 else -1
    out = subject
    for i in range(len(convex)):
        a, b = convex[i], convex[(i + 1) % len(convex)]
        inside = lambda p, a=a, b=b: turn * cross(a, b, p) >= 0
        source, out = out, []
        for j in range(len(source)):
            p, q = source[j], source[(j + 1) % len(source)]
            if inside(q):
                if not inside(p):
                    out.append(meet(p, q, a, b))
                out.append(q)
            elif inside(p):
                out.append(meet(p, q, a, b))
    return out


def meet(p, q, a, b):
    d1 = (q[0] - p[0], q[1] - p[1])
    d2 = (b[0] - a[0], b[1] - a[1])
    den = d1[0] * d2[1] - d1[1] * d2[0]
    t = ((a[0] - p[0]) * d2[1] - (a[1] - p[1]) * d2[0]) / den
    return (p[0] + t * d1[0], p[1] + t * d1[1])


def offset_line(line, side, by, steps=12):
    """The polyline moved `by` towards `side` (-1: smaller x), its joins
    round where it opens and cut where it folds, as a stroke's edge."""
    segments = []
    for p, q in zip(line, line[1:]):
        dx, dy = q[0] - p[0], q[1] - p[1]
        n = math.hypot(dx, dy)
        nx, ny = (-dy / n, dx / n) if side < 0 else (dy / n, -dx / n)
        segments.append(((p[0] + nx * by, p[1] + ny * by), (q[0] + nx * by, q[1] + ny * by), (nx, ny)))
    out = [segments[0][0]]
    for (p0, p1, n0), (q0, q1, n1), vertex in zip(segments, segments[1:], line[1:]):
        d1 = (p1[0] - p0[0], p1[1] - p0[1])
        d2 = (q1[0] - q0[0], q1[1] - q0[1])
        den = d1[0] * d2[1] - d1[1] * d2[0]
        t = ((q0[0] - p0[0]) * d2[1] - (q0[1] - p0[1]) * d2[0]) / den
        u = ((q0[0] - p0[0]) * d1[1] - (q0[1] - p0[1]) * d1[0]) / den
        if 0 <= t <= 1 and 0 <= u <= 1:
            out.append((p0[0] + t * d1[0], p0[1] + t * d1[1]))
            continue
        a0 = math.atan2(n0[1], n0[0])
        a1 = math.atan2(n1[1], n1[0])
        sweep = (a1 - a0 + math.pi) % (2 * math.pi) - math.pi
        for i in range(steps + 1):
            a = a0 + sweep * i / steps
            out.append((vertex[0] + by * math.cos(a), vertex[1] + by * math.sin(a)))
    out.append(segments[-1][1])
    return out


def half_region(line, side):
    """This half's side of `line`, out to x = -10 (or 46 for the right),
    as a polygon; the line's ends reach past the badge already."""
    edge = -10.0 if side < 0 else 46.0
    return line + [(edge, line[-1][1]), (edge, line[0][1])]


def stretched(line, by=6.0):
    """The zigzag with its first and last segments longer, past the badge."""
    def extend(p, q):
        dx, dy = p[0] - q[0], p[1] - q[1]
        n = math.hypot(dx, dy)
        return (p[0] + dx / n * by, p[1] + dy / n * by)
    return [extend(line[0], line[1])] + line[1:-1] + [extend(line[-1], line[-2])]


def path(points):
    return "M" + "L".join(f"{x:.3f} {y:.3f}" for x, y in points) + "Z"


def main():
    x0, y0, x1, y1, r = BODY
    outer = rounded_rect(x0 - RING / 2, y0 - RING / 2, x1 + RING / 2, y1 + RING / 2, r + RING / 2)
    inner = rounded_rect(x0 + RING / 2, y0 + RING / 2, x1 - RING / 2, y1 - RING / 2, r - RING / 2)
    parts = []
    for offset, degrees, line, side, wave in HALVES:
        line = stretched(line)
        ring = clip(half_region(line, side), moved(outer, offset, degrees))
        inside = offset_line(line, side, EDGE)
        body = clip(half_region(inside, side), moved(inner, offset, degrees))
        parts.append(f'  <path d="{path(ring)}" fill="{INK}"/>\n'
                     f'  <path d="{path(body)}" fill="{WHITE}"/>\n'
                     f'  <path d="{wave}" transform="translate({offset[0]:g} {offset[1]:g}) '
                     f'rotate({degrees:g} {CENTRE[0]:g} {CENTRE[1]:g})" fill="none" stroke="{RED}" '
                     f'stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"/>\n')
    print('<svg xmlns="http://www.w3.org/2000/svg" viewBox="-2.5 -2.5 41 29">\n'
          '  <!--\n'
          '    The patch on a track whose audio Seabass found damaged: a waveform in\n'
          '    a white badge, snapped through the middle, each half edged in\n'
          '    near-black on every side, the break included. Damaged audio as a\n'
          '    broken wave; deliberately not a cross. Red is Theme.dangerBorder.\n'
          '    Made by tools/make_damaged_audio_badge.py, clipping baked in (Qt\n'
          '    does not apply clipPath). The halves span x -1.6 to 37.6 and y -0.45\n'
          '    to 25.3 of the box (common/DamagedAudioBadge.qml places it by that).\n'
          '  -->\n' + "".join(parts) + '</svg>')


if __name__ == "__main__":
    main()
