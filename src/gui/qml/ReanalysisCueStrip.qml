// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// One cue of Analyse again's cue review, where it was and where it would
// go: the new analysis's waveform a few beats either side of it, the old
// grid's beat lines and the new grid's, and the cue's old and new place
// (a loop's two ends as well). Everything comes from the controller on
// one timeline, in ms from the strip's start (TrackImportController::
// cueReview); this only draws it.
//
// Old and new are told apart by more than colour: the old grid's lines
// are dashed and grey, the new grid's solid in the accent; the old cue is
// an open marker labelled "old", the new one a filled marker labelled
// "new" (a loop's two ends as well, labelled "old end" and "new end").
Item {
    id: root

    // {spanMs, columns, oldBeats, newBeats, oldCueMs, newCueMs,
    //  oldEndMs, newEndMs}.
    property var strip: ({})
    readonly property real spanMs: strip.spanMs ?? 0
    readonly property var oldBeats: strip.oldBeats ?? []
    readonly property var newBeats: strip.newBeats ?? []
    readonly property real oldCueMs: strip.oldCueMs ?? -1
    readonly property real newCueMs: strip.newCueMs ?? -1
    readonly property bool isLoop: strip.oldEndMs !== undefined
    readonly property real oldEndMs: strip.oldEndMs ?? -1
    readonly property real newEndMs: strip.newEndMs ?? -1
    readonly property color oldColor: Theme.textMuted
    readonly property color newColor: Theme.accent

    implicitHeight: Theme.scaled(58) + root.topPad

    function xOf(ms) {
        return root.spanMs > 0 ? ms / root.spanMs * root.width : 0;
    }

    WaveformView {
        id: bars
        objectName: "cueStripWaveform"
        anchors.fill: parent
        anchors.topMargin: root.topPad
        waveformData: root.strip.columns ?? []
        trackDurationMs: root.spanMs
        opacity: 0.8
    }

    Canvas {
        id: marks
        objectName: "cueStripMarks"
        anchors.fill: parent
        onPaint: {
            const ctx = getContext("2d");
            ctx.reset();
            const top = root.topPad;
            const h = height;
            ctx.lineWidth = 1;
            // The old grid: dashed.
            ctx.strokeStyle = String(root.oldColor);
            ctx.setLineDash([3, 3]);
            for (const ms of root.oldBeats) {
                const x = Math.round(root.xOf(ms)) + 0.5;
                ctx.beginPath();
                ctx.moveTo(x, top);
                ctx.lineTo(x, h);
                ctx.stroke();
            }
            // The new grid: solid.
            ctx.strokeStyle = String(root.newColor);
            ctx.setLineDash([]);
            for (const ms of root.newBeats) {
                const x = Math.round(root.xOf(ms)) + 0.5;
                ctx.beginPath();
                ctx.moveTo(x, top);
                ctx.lineTo(x, h);
                ctx.stroke();
            }
            // The cue's places: an open marker where it was, a filled one
            // where it would go, each with a line through the waveform.
            const marker = (ms, filled, color) => {
                const x = root.xOf(ms);
                const size = Theme.scaled(6);
                ctx.lineWidth = 2;
                ctx.strokeStyle = String(color);
                ctx.fillStyle = String(color);
                ctx.setLineDash(filled ? [] : [2, 2]);
                ctx.beginPath();
                ctx.moveTo(x, top);
                ctx.lineTo(x, h);
                ctx.stroke();
                ctx.setLineDash([]);
                ctx.beginPath();
                ctx.moveTo(x - size, top - size);
                ctx.lineTo(x + size, top - size);
                ctx.lineTo(x, top);
                ctx.closePath();
                if (filled) {
                    ctx.fill();
                } else {
                    ctx.stroke();
                }
                ctx.lineWidth = 1;
            };
            marker(root.oldCueMs, false, root.oldColor);
            marker(root.newCueMs, true, root.newColor);
            if (root.isLoop) {
                marker(root.oldEndMs, false, root.oldColor);
                marker(root.newEndMs, true, root.newColor);
            }
        }
        Connections {
            target: root
            function onStripChanged() { marks.requestPaint(); }
            function onWidthChanged() { marks.requestPaint(); }
            function onTopPadChanged() { marks.requestPaint(); }
            // The colours follow Theme (a light or dark scheme picked
            // while the review is open).
            function onOldColorChanged() { marks.requestPaint(); }
            function onNewColorChanged() { marks.requestPaint(); }
        }
    }

    // The words beside the markers, so neither depends on colour. A label
    // that would overlap one already placed stacks in a row of its own
    // (the four are checked against each other: on a short loop the end
    // labels sit by the start labels), and a loop end outside the strip
    // has no label, as it has no marker; a loop's ends are labelled like
    // the cue's own places.
    readonly property real labelGap: Theme.scaled(8)
    readonly property bool oldEndShown: root.isLoop && root.oldEndMs >= 0 && root.oldEndMs <= root.spanMs
    readonly property bool newEndShown: root.isLoop && root.newEndMs >= 0 && root.newEndMs <= root.spanMs

    function clash(a, b) {
        return a.x < b.x + b.width && b.x < a.x + a.width;
    }
    // The first row where `label` overlaps none of the shown labels
    // already placed there ({label, row}).
    function firstFreeRow(label, placed) {
        for (let row = 0; row < 4; ++row) {
            if (!placed.some(p => p.label.visible && p.row === row && root.clash(label, p.label))) {
                return row;
            }
        }
        return 0;
    }
    readonly property int oldRow: 0
    readonly property int newRow: firstFreeRow(newLabel, [{label: oldLabel, row: oldRow}])
    readonly property int oldEndRow: firstFreeRow(oldEndLabel, [{label: oldLabel, row: oldRow}, {label: newLabel, row: newRow}])
    readonly property int newEndRow: firstFreeRow(newEndLabel, [{label: oldLabel, row: oldRow}, {label: newLabel, row: newRow},
                                                               {label: oldEndLabel, row: oldEndRow}])
    // The waveform and the grid lines start below the label rows.
    readonly property real topPad: Theme.scaled(14)
        + Math.max(newRow, oldEndShown ? oldEndRow : 0, newEndShown ? newEndRow : 0) * oldLabel.height

    function sideAway(ms, otherMs, labelWidth) {
        // On the side away from the other place, kept inside the strip.
        return Math.max(0, Math.min(root.width - labelWidth, otherMs >= ms
            ? root.xOf(ms) - labelWidth - root.labelGap : root.xOf(ms) + root.labelGap));
    }

    Label {
        textFormat: Text.PlainText
        id: oldLabel
        objectName: "cueStripOldLabel"
        text: qsTr("old")
        color: Theme.textMuted
        font.pointSize: Theme.fontSmall
        y: 0
        x: root.sideAway(root.oldCueMs, root.newCueMs, width)
    }
    Label {
        textFormat: Text.PlainText
        id: newLabel
        objectName: "cueStripNewLabel"
        text: qsTr("new")
        color: Theme.text
        font.bold: true
        font.pointSize: Theme.fontSmall
        y: root.newRow * height
        x: root.sideAway(root.newCueMs, root.oldCueMs, width)
    }
    Label {
        textFormat: Text.PlainText
        id: oldEndLabel
        objectName: "cueStripOldEndLabel"
        visible: root.oldEndShown
        text: qsTr("old end")
        color: Theme.textMuted
        font.pointSize: Theme.fontSmall
        y: root.oldEndRow * height
        x: root.sideAway(root.oldEndMs, root.newEndMs, width)
    }
    Label {
        textFormat: Text.PlainText
        id: newEndLabel
        objectName: "cueStripNewEndLabel"
        visible: root.newEndShown
        text: qsTr("new end")
        color: Theme.text
        font.bold: true
        font.pointSize: Theme.fontSmall
        y: root.newEndRow * height
        x: root.sideAway(root.newEndMs, root.oldEndMs, width)
    }
}
