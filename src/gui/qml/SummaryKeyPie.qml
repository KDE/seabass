// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import SeabassGui

// The keys of a playlist or folder as a pie in the Camelot wheel's
// colours (Theme.colorForKey, as KeyBadge paints them), round the wheel
// from twelve o'clock. The hover card and the summary page both show this
// one; each names the commonest keys beside it, so nothing rests on
// colour alone.
Canvas {
    id: keyPie
    objectName: "keyPie"

    // The summary's keys: [{camelot, key, count}].
    property var keys: []

    // [{count, color}], round the wheel from twelve o'clock.
    readonly property var slices: keyPie.keys.map(entry => ({count: entry.count,
                                                           color: Theme.colorForKey(entry.camelot)}))
    readonly property int total: slices.reduce((sum, slice) => sum + slice.count, 0)
    // Tests wait on this: a Canvas paints a frame or more after it is
    // asked to.
    property int paintedCount: 0
    onPainted: keyPie.paintedCount += 1
    onSlicesChanged: requestPaint()
    onWidthChanged: requestPaint()
    onHeightChanged: requestPaint()

    // As CueCoveragePie draws its two slices: filled wedges, and the
    // edges between them cut out of the disc rather than painted over.
    onPaint: {
        const ctx = getContext("2d");
        ctx.reset();
        const cx = width / 2;
        const cy = height / 2;
        const r = Math.max(0, Math.min(width, height) / 2 - 1);
        if (r <= 0 || keyPie.total === 0) {
            return;
        }
        const top = -Math.PI / 2;
        const edges = [];
        let from = top;
        for (const slice of keyPie.slices) {
            const to = from + 2 * Math.PI * slice.count / keyPie.total;
            ctx.beginPath();
            ctx.moveTo(cx, cy);
            ctx.arc(cx, cy, r, from, to, false);
            ctx.closePath();
            ctx.fillStyle = slice.color;
            ctx.fill();
            edges.push(from);
            from = to;
        }
        if (keyPie.slices.length < 2) {
            return;
        }
        ctx.globalCompositeOperation = "destination-out";
        ctx.strokeStyle = "black";
        ctx.lineWidth = Theme.chartSliceGap;
        ctx.lineCap = "butt";
        for (const angle of edges) {
            ctx.beginPath();
            ctx.moveTo(cx, cy);
            ctx.lineTo(cx + (r + 1) * Math.cos(angle), cy + (r + 1) * Math.sin(angle));
            ctx.stroke();
        }
        ctx.globalCompositeOperation = "source-over";
    }
}
