// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// The whole track in one strip above the zoomed waveform (WaveformZoomPopup):
// its overview, the part already played tinted, a rectangle for the stretch
// the zoomed view shows, the hot cues as marks with their letters, the time
// played at the left end and the time left at the right end. A click or a
// drag on the strip asks to seek there (seekRequested); the popup does the
// seeking, the strip only says where.
Item {
    id: root
    objectName: "waveformMinimap"

    // The overview's bars, as WaveformView takes them, and their look.
    property var waveform: []
    // Where the track has no overview: the finer columns instead (WaveformView.columnBytes).
    property var columns: null
    property real columnMs: 0
    property real columnStartMs: 0
    property string look: ""
    // The track's hot cues (the side's, as the popup draws them).
    property var cues: []
    property real durationMs: 0
    property real positionMs: 0
    // The stretch the zoomed view shows, in track time. It may reach past
    // either end of the track (the line sits left of the middle); only the
    // part on the track is drawn.
    property real windowStartMs: 0
    property real windowSpanMs: 0

    // How far the zoomed view's fixed line is from its left edge, in track
    // time: a drag moves the window by it before the seek is made.
    property real lineOffsetMs: 0
    // Where a drag in progress is, or -1: the window, the tint and the
    // played time move with it, and one seek is made on release.
    property real dragMs: -1
    readonly property bool dragging: root.dragMs >= 0
    readonly property real shownMs: root.dragging ? root.dragMs : root.positionMs
    readonly property real shownStartMs: root.dragging ? root.dragMs - root.lineOffsetMs : root.windowStartMs

    signal seekRequested(real ms)

    readonly property real stripHeight: Theme.scaled(52)
    readonly property bool known: root.durationMs > 0 && strip.width > 0
    readonly property real pxPerMs: root.known ? strip.width / root.durationMs : 0
    readonly property real windowX: root.known ? Theme.snap(Math.max(0, root.shownStartMs) * root.pxPerMs) : 0
    readonly property real windowRight: root.known
        ? Theme.snap(Math.min(root.durationMs, root.shownStartMs + root.windowSpanMs) * root.pxPerMs) : 0
    readonly property real playedX: root.known ? Theme.snap(Math.max(0, Math.min(root.durationMs, root.shownMs)) * root.pxPerMs) : 0
    readonly property string playedText: Theme.trackTime(Math.max(0, Math.min(root.durationMs, root.shownMs)))
    readonly property string leftText: "-" + Theme.trackTime(Math.max(0, root.durationMs - Math.max(0, root.shownMs)))

    // Hot cue 1 is A, 2 is B, and so on.
    function cueLetter(cue) {
        const n = cue.hotCueNumber;
        return n >= 1 && n <= 26 ? String.fromCharCode(64 + n) : String(n);
    }
    function cueColor(cue) {
        return cue.color && cue.color.length > 0 && cue.color.charAt(0) === "#" ? cue.color : "#ffcc00";
    }
    function msAt(x) {
        // Not quite the end: a drag to the edge must not end the track.
        return root.pxPerMs > 0 ? Math.round(Math.max(0, Math.min(root.durationMs - 1, x / root.pxPerMs))) : 0;
    }

    implicitHeight: root.stripHeight + Theme.tightSpacing / 2 + timeRow.implicitHeight
    // Keeps its height without a length, so the popup does not jump.
    opacity: root.durationMs > 0 ? 1 : 0
    enabled: root.durationMs > 0
    // Arrow keys seek by this much, Shift by the larger step.
    readonly property real keyStepMs: 5000
    readonly property real keyBigStepMs: 30000
    function seekBy(ms) {
        root.seekRequested(Math.round(Math.max(0, Math.min(root.durationMs - 1, root.positionMs + ms))));
    }

    Item {
        id: strip
        objectName: "minimapStrip"
        width: parent.width
        height: root.stripHeight
        clip: true

        Accessible.role: Accessible.Slider
        Accessible.name: "Track overview"
        Accessible.description: "Click or drag to seek. Played " + root.playedText + ", left " + root.leftText
        Accessible.focusable: true
        Accessible.onIncreaseAction: root.seekBy(root.keyStepMs)
        Accessible.onDecreaseAction: root.seekBy(-root.keyStepMs)
        activeFocusOnTab: true
        Keys.onRightPressed: (event) => root.seekBy(event.modifiers & Qt.ShiftModifier ? root.keyBigStepMs : root.keyStepMs)
        Keys.onLeftPressed: (event) => root.seekBy(event.modifiers & Qt.ShiftModifier ? -root.keyBigStepMs : -root.keyStepMs)
        Rectangle {
            anchors.fill: parent
            z: 10
            visible: strip.activeFocus
            color: "transparent"
            border.width: Math.max(1, Theme.snap(1))
            border.color: Theme.text
        }

        Rectangle {
            anchors.fill: parent
            color: Theme.background
        }
        WaveformView {
            id: overview
            anchors.fill: parent
            enabled: false
            overview: true
            look: root.look
            waveformData: root.waveform
            columnBytes: root.columns
            columnMs: root.columnMs
            columnStartMs: root.columnStartMs
            trackDurationMs: root.durationMs
            progress: root.durationMs > 0 ? root.shownMs / root.durationMs : -1
            gridStyle: "none"
        }
        // The part already played.
        Rectangle {
            objectName: "minimapPlayed"
            width: root.playedX
            height: parent.height
            color: Theme.accent
            opacity: 0.22
        }
        // The stretch the zoomed view shows.
        Rectangle {
            objectName: "minimapWindow"
            x: root.windowX
            width: Math.max(Theme.snap(2), root.windowRight - root.windowX)
            height: parent.height
            color: Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.18)
            border.width: Math.max(1, Theme.snap(1))
            border.color: Theme.accent
        }
        Repeater {
            model: root.known ? root.cues.filter((cue) => cue.kind === "hot") : []
            delegate: Item {
                id: mark
                required property var modelData
                objectName: "minimapCue"
                readonly property string letter: root.cueLetter(mark.modelData)
                readonly property real ms: mark.modelData.positionMs
                x: Theme.snap(mark.ms * root.pxPerMs)
                height: strip.height
                width: Theme.scaled(2)
                Rectangle {
                    anchors.fill: parent
                    color: root.cueColor(mark.modelData)
                }
                Rectangle {
                    id: flag
                    // At the line's right, flipped to its left at the end of
                    // the strip so the letter stays on it.
                    x: mark.x + flag.width + Theme.scaled(2) > strip.width ? -flag.width : mark.width
                    width: Theme.scaled(12)
                    height: Theme.scaled(12)
                    color: root.cueColor(mark.modelData)
                    Text {
                        anchors.centerIn: parent
                        text: mark.letter
                        color: "#000"
                        font.pixelSize: Theme.scaled(10)
                        font.bold: true
                    }
                }
            }
        }

        MouseArea {
            objectName: "minimapSeek"
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onPressed: (mouse) => {
                strip.forceActiveFocus();
                root.dragMs = root.msAt(mouse.x);
            }
            onPositionChanged: (mouse) => {
                if (pressed) {
                    root.dragMs = root.msAt(mouse.x);
                }
            }
            onReleased: (mouse) => {
                const ms = root.msAt(mouse.x);
                root.dragMs = -1;
                root.seekRequested(ms);
            }
            onCanceled: root.dragMs = -1
        }
    }

    Item {
        id: timeRow
        anchors.top: strip.bottom
        anchors.topMargin: Theme.tightSpacing / 2
        width: parent.width
        implicitHeight: playedLabel.implicitHeight
        Label {
            id: playedLabel
            objectName: "minimapPlayedTime"
            text: root.playedText
            color: Theme.textMuted
            font.pixelSize: Theme.scaled(11)
        }
        Label {
            objectName: "minimapLeftTime"
            anchors.right: parent.right
            text: root.leftText
            color: Theme.textMuted
            font.pixelSize: Theme.scaled(11)
        }
    }
}
