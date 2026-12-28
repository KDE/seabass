// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// The speeds of one stick over time (#352): MB/s against the date, a line
// per port and kind (reads with round marks, writes with square ones), the
// port's usual write speed as a thin dashed line, the band below half of it
// shaded, and a mark at the date it got slower. Drawn on a Canvas, like the
// pie beside it (CueCoveragePie), so the offscreen suites can sample it.
// Colour never carries it alone: kinds differ by mark, ports by the legend
// above the graph (SpeedGraphCard).
//
// `series` is StickPerformanceController.speedSeries.
Item {
    id: root

    property var series: ({})

    readonly property var lines: root.series.lines || []
    readonly property real usual: root.series.usualWriteMbps !== undefined ? root.series.usualWriteMbps : -1
    readonly property real band: root.series.bandBelowMbps !== undefined ? root.series.bandBelowMbps : -1
    readonly property string slowSince: root.series.slowSinceUtc || ""
    readonly property var ports: root.series.ports || []

    // The plot's inner margins: room for the axis labels.
    readonly property real leftMargin: Theme.scaled(52)
    readonly property real bottomMargin: Theme.scaled(24)
    readonly property real topMargin: Theme.scaled(8)
    readonly property real rightMargin: Theme.scaled(8)
    readonly property real plotWidth: Math.max(1, width - leftMargin - rightMargin)
    readonly property real plotHeight: Math.max(1, height - topMargin - bottomMargin)

    // The time and speed ranges of what is drawn.
    readonly property var extent: {
        let first = Infinity, last = -Infinity, top = 0;
        for (const line of root.lines) {
            for (const p of line.points) {
                const t = Date.parse(p.atUtc);
                if (!isNaN(t)) {
                    first = Math.min(first, t);
                    last = Math.max(last, t);
                }
                top = Math.max(top, p.mbps);
            }
        }
        if (root.usual > 0) {
            top = Math.max(top, root.usual);
        }
        if (first === Infinity) {
            return {first: 0, last: 0, top: 0, empty: true};
        }
        return {first: first, last: last, top: niceCeiling(top), empty: false};
    }
    // The top of the speed axis: three round steps that reach above the highest figure, so the ticks read well.
    function niceCeiling(value) {
        if (value <= 0) {
            return 30;
        }
        const magnitude = Math.pow(10, Math.floor(Math.log(value) / Math.LN10) - 1);
        for (const step of [1, 2, 2.5, 3, 4, 5, 6, 8, 10, 20, 25, 30, 40, 50, 60, 80, 100]) {
            if (3 * step * magnitude >= value * 1.05) {
                return 3 * step * magnitude;
            }
        }
        return 3 * 100 * magnitude;
    }
    function xOf(isoStamp) {
        const t = Date.parse(isoStamp);
        const span = root.extent.last - root.extent.first;
        return root.leftMargin + (span > 0 ? (t - root.extent.first) / span : 0.5) * root.plotWidth;
    }
    function yOf(mbps) {
        return root.topMargin + root.plotHeight * (1 - mbps / Math.max(1, root.extent.top));
    }
    // Reads blue, writes green: two colours that read well on dark and apart
    // from the amber band. The round and square marks say the same without colour.
    function colourOfKind(write) {
        return write ? Theme.good : Theme.info;
    }
    // With several ports in one graph a port is told by its dashes: the first is
    // solid, the next ones dashed in a pattern each of their own.
    function dashOfPort(port) {
        const patterns = [[], [6, 4], [2, 3], [8, 3, 2, 3]];
        const at = root.ports.indexOf(port);
        return patterns[(at < 0 ? 0 : at) % patterns.length];
    }
    function dateText(isoStamp) {
        return Qt.formatDate(new Date(isoStamp), "d MMM");
    }

    // The points that can be hovered, in pixels, for the tooltip.
    readonly property var marks: {
        const out = [];
        for (const line of root.lines) {
            for (const p of line.points) {
                out.push({x: root.xOf(p.atUtc), y: root.yOf(p.mbps), write: line.write, port: line.port, mbps: p.mbps, at: p.atUtc});
            }
        }
        return out;
    }

    implicitHeight: Theme.scaled(200)
    Accessible.role: Accessible.Graphic
    Accessible.name: "Speed over time"

    // The speed axis: three ticks and the baseline, as labels.
    Repeater {
        model: root.extent.empty ? [] : [0, 1, 2, 3]
        delegate: Label {
            textFormat: Text.PlainText
            required property int modelData
            objectName: "speedTick" + modelData
            readonly property real value: root.extent.top * modelData / 3
            x: 0
            width: root.leftMargin - Theme.scaled(6)
            y: root.yOf(value) - height / 2
            horizontalAlignment: Text.AlignRight
            font.pointSize: Theme.fontSmall
            color: Theme.textMuted
            text: Math.round(value) + " MB/s"
        }
    }
    Label {
        textFormat: Text.PlainText
        objectName: "speedFirstDate"
        visible: !root.extent.empty
        x: root.leftMargin
        y: root.height - height
        font.pointSize: Theme.fontSmall
        color: Theme.textMuted
        text: root.extent.empty ? "-" : root.dateText(new Date(root.extent.first).toISOString())
    }
    Label {
        textFormat: Text.PlainText
        objectName: "speedLastDate"
        visible: !root.extent.empty && root.extent.last > root.extent.first
        x: root.width - root.rightMargin - width
        y: root.height - height
        font.pointSize: Theme.fontSmall
        color: Theme.textMuted
        text: root.extent.empty ? "-" : root.dateText(new Date(root.extent.last).toISOString())
    }
    Label {
        textFormat: Text.PlainText
        objectName: "speedEmpty"
        visible: root.extent.empty
        anchors.centerIn: parent
        color: Theme.textMuted
        text: "-"
    }

    Canvas {
        id: canvas
        objectName: "speedCanvas"
        anchors.fill: parent

        property int paintedCount: 0
        onPainted: canvas.paintedCount += 1

        Connections {
            target: root
            function onSeriesChanged() { canvas.requestPaint(); }
            function onWidthChanged() { canvas.requestPaint(); }
            function onHeightChanged() { canvas.requestPaint(); }
        }
        Connections {
            target: Theme
            function onTextChanged() { canvas.requestPaint(); }
        }

        onPaint: {
            const ctx = getContext("2d");
            ctx.reset();
            if (root.extent.empty) {
                return;
            }
            const left = root.leftMargin, right = root.width - root.rightMargin;
            // Grid: the three ticks and the baseline.
            ctx.strokeStyle = Qt.rgba(Theme.text.r, Theme.text.g, Theme.text.b, 0.12);
            ctx.lineWidth = 1;
            for (let i = 0; i <= 3; ++i) {
                const y = Math.round(root.yOf(root.extent.top * i / 3)) + 0.5;
                ctx.beginPath();
                ctx.moveTo(left, y);
                ctx.lineTo(right, y);
                ctx.stroke();
            }
            // The band below half the usual speed: where "Writes slowly" is said.
            if (root.band > 0) {
                const topOfBand = root.yOf(root.band);
                const base = root.yOf(0);
                ctx.fillStyle = Qt.rgba(Theme.warnIcon.r, Theme.warnIcon.g, Theme.warnIcon.b, 0.16);
                ctx.fillRect(left, topOfBand, right - left, base - topOfBand);
            }
            // The usual write speed: thin and dashed.
            if (root.usual > 0) {
                const y = Math.round(root.yOf(root.usual)) + 0.5;
                ctx.setLineDash([5, 4]);
                ctx.strokeStyle = Theme.textMuted;
                ctx.beginPath();
                ctx.moveTo(left, y);
                ctx.lineTo(right, y);
                ctx.stroke();
                ctx.setLineDash([]);
            }
            // The date it got slower.
            if (root.slowSince.length > 0) {
                const x = Math.round(root.xOf(root.slowSince)) + 0.5;
                ctx.strokeStyle = Theme.warnIcon;
                ctx.lineWidth = 2;
                ctx.beginPath();
                ctx.moveTo(x, root.topMargin);
                ctx.lineTo(x, root.yOf(0));
                ctx.stroke();
                ctx.lineWidth = 1;
            }
            // The lines: reads round, writes square.
            for (const line of root.lines) {
                ctx.strokeStyle = root.colourOfKind(line.write);
                ctx.fillStyle = root.colourOfKind(line.write);
                ctx.lineWidth = 1.5;
                ctx.setLineDash(root.dashOfPort(line.port));
                ctx.beginPath();
                line.points.forEach((p, i) => {
                    const x = root.xOf(p.atUtc), y = root.yOf(p.mbps);
                    if (i === 0) { ctx.moveTo(x, y); } else { ctx.lineTo(x, y); }
                });
                ctx.stroke();
                ctx.setLineDash([]);
                for (const p of line.points) {
                    const x = root.xOf(p.atUtc), y = root.yOf(p.mbps);
                    if (line.write) {
                        ctx.fillRect(x - 3.5, y - 3.5, 7, 7);
                    } else {
                        ctx.beginPath();
                        ctx.arc(x, y, 3.5, 0, 2 * Math.PI);
                        ctx.fill();
                    }
                }
            }
        }
    }

    // The nearest point under the pointer says what it is.
    HoverHandler {
        id: hover
        onPointChanged: root.hovered = root.nearest(hover.point.position.x, hover.point.position.y)
        onHoveredChanged: if (!hover.hovered) { root.hovered = null; }
    }
    property var hovered: null
    function nearest(px, py) {
        let best = null, bestDistance = Theme.scaled(14);
        for (const m of root.marks) {
            const d = Math.hypot(m.x - px, m.y - py);
            if (d < bestDistance) {
                best = m;
                bestDistance = d;
            }
        }
        return best;
    }
    function describe(m) {
        return (m.write ? "Write " : "Read ") + Math.round(m.mbps) + " MB/s, " + root.dateText(m.at)
            + (m.port.length > 0 ? ", port " + m.port : "");
    }
    ToolTip {
        objectName: "speedTooltip"
        visible: root.hovered !== null
        x: root.hovered ? root.hovered.x + Theme.scaled(8) : 0
        y: root.hovered ? root.hovered.y - height - Theme.scaled(4) : 0
        text: root.hovered ? root.describe(root.hovered) : ""
    }
}
