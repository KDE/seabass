// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// One listed cue point of an open row on Align Cue Points (#203): four
// beats of the track's own grid round the cue's beat (one beat zoomed),
// the cue where it is, how far off it is, and where a staged change puts
// it. A click places the cue on the beat under the pointer, its own or up
// to two either side, staged with the page's Save like every other edit.
//
// The keyboard, while the tile has the focus: Left and Right pick a beat,
// Enter places the cue on it, Delete takes the placement back, Z zooms,
// Escape gives the focus back to the row (backRequested). Tab goes to
// the next tile, or from the last one to the next row's tick; Shift+Tab goes
// back, from the first tile to the row's tick (tabRequested).
FocusScope {
    id: tile
    // One entry of the row's cuePoints (CueAlignmentListModel).
    required property var point
    required property int rowIndex
    required property string format
    required property string libraryPath
    required property string sourceId
    required property real durationMs
    property var playbackController: null
    property QtObject controller: null
    // A held row's cues are shown and never placed.
    property bool placeable: true

    // The beat picked, in beats from the cue's own (-2 to 2).
    property int picked: 0
    // "Zoom:" 4 beats or 1 beat (#225).
    readonly property bool zoomed: zoomBox.currentIndex === 1

    signal backRequested()
    signal tabRequested(bool forward)

    readonly property bool hasPoint: !!tile.point
    readonly property string name: tile.point ? tile.point.name : ""
    readonly property var beats: tile.point ? tile.point.beats : []
    readonly property int own: tile.point ? tile.point.nearest : 0
    readonly property int earliest: -tile.own
    readonly property int latest: tile.beats.length - 1 - tile.own
    readonly property real beatLength: tile.beats.length > 1
        ? (tile.beats[tile.beats.length - 1] - tile.beats[0]) / (tile.beats.length - 1) : 500
    // Round the cue's own beat, four beats or (zoomed) one, where the
    // milliseconds it is off can be seen.
    readonly property real centreMs: tile.beats.length === 0 ? 0 : tile.beats[tile.own]
    readonly property real spanMs: tile.zoomed ? tile.beatLength : 4 * tile.beatLength
    // A click needs a length; a track whose length was not read is drawn
    // against its last beat shown.
    readonly property real lengthMs: Math.max(tile.durationMs,
        tile.beats.length > 0 ? tile.beats[tile.beats.length - 1] + tile.beatLength : 0)

    implicitWidth: Theme.scaled(360)
    implicitHeight: column.implicitHeight
    activeFocusOnTab: false

    onPointChanged: {
        if (tile.point && tile.point.placed) {
            tile.picked = tile.point.placedBeats;
        }
    }
    Component.onCompleted: {
        if (tile.point && tile.point.placed) {
            tile.picked = tile.point.placedBeats;
        }
    }

    function beatWords(n) {
        if (n === 0) return "onto its beat";
        const count = Math.abs(n) === 1 ? "1 beat" : Math.abs(n) + " beats";
        return count + (n > 0 ? " later" : " earlier");
    }
    function timeText(ms) {
        const s = Math.max(0, Math.floor(ms / 1000));
        return Math.floor(s / 60) + ":" + String(s % 60).padStart(2, "0");
    }
    function offText(offMs) {
        const ms = Math.max(1, Math.round(Math.abs(offMs)));
        return ms + " ms " + (offMs > 0 ? "late" : "early");
    }
    // The beat nearest a time, in beats from the cue's own.
    function beatAt(ms) {
        let best = 0;
        for (let i = 1; i < tile.beats.length; ++i) {
            if (Math.abs(tile.beats[i] - ms) < Math.abs(tile.beats[best] - ms)) {
                best = i;
            }
        }
        return best - tile.own;
    }
    function place(beats) {
        if (!tile.placeable || !tile.controller || !tile.point) {
            return;
        }
        tile.picked = beats;
        tile.controller.placeCue(tile.rowIndex, tile.point.point, beats);
    }

    Keys.onPressed: (event) => {
        if (event.key === Qt.Key_Left) {
            tile.picked = Math.max(tile.earliest, tile.picked - 1);
        } else if (event.key === Qt.Key_Right) {
            tile.picked = Math.min(tile.latest, tile.picked + 1);
        } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
            tile.place(tile.picked);
        } else if (event.key === Qt.Key_Delete || event.key === Qt.Key_Backspace) {
            if (tile.controller && tile.point) {
                tile.controller.unplaceCue(tile.rowIndex, tile.point.point);
            }
        } else if (event.key === Qt.Key_Z) {
            zoomBox.currentIndex = zoomBox.currentIndex === 1 ? 0 : 1;
        } else if (event.key === Qt.Key_Escape) {
            tile.backRequested();
        } else if (event.key === Qt.Key_Tab) {
            tile.tabRequested(true);
        } else if (event.key === Qt.Key_Backtab) {
            tile.tabRequested(false);
        } else {
            return;
        }
        event.accepted = true;
    }

    ColumnLayout {
        id: column
        anchors.left: parent.left
        anchors.right: parent.right
        spacing: 2

        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.tightSpacing
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                elide: Text.ElideRight
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
                text: tile.point ? tile.name + " at " + tile.timeText(tile.point.positionMs) + ", "
                                   + tile.offText(tile.point.offMs) : ""
            }
            Label {
                textFormat: Text.PlainText
                objectName: "tileZoomLabel"
                text: "Zoom:"
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
            }
            ComboBox {
                id: zoomBox
                objectName: "tileZoom"
                focusPolicy: Qt.NoFocus
                model: ["4 beats", "1 beat"]
                font.pointSize: Theme.fontSmall
                Accessible.name: "Zoom"
                ToolTip.visible: hovered && !popup.visible
                // Not at once: it opens over the waveform, where the next
                // click goes.
                ToolTip.delay: 400
                ToolTip.text: "1 beat shows the milliseconds between the cue point and its beat (Z)"
            }
        }

        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: Theme.scaled(100)

            WaveformView {
                id: wave
                objectName: "tileWaveform"
                anchors.fill: parent
                gridStyle: "ruler"
                overview: false
                format: tile.format
                pointerShape: tile.placeable ? Qt.PointingHandCursor : Qt.ArrowCursor
                trackDurationMs: tile.lengthMs
                viewStartMs: tile.centreMs - tile.spanMs / 2
                viewSpanMs: tile.spanMs
                // The same reads as every other view of the track; asked
                // again when a write ends (analysisRevision).
                waveformData: tile.playbackController && tile.playbackController.analysisRevision !== -1
                    ? tile.playbackController.waveformFor(tile.format, tile.libraryPath, tile.sourceId) : []
                look: tile.playbackController && tile.playbackController.analysisRevision !== -1
                    ? tile.playbackController.waveformLookFor(tile.format, tile.libraryPath, tile.sourceId) : ""
                beatsSelected: true
                // Every beat of the grid at this zoom: laid out for the
                // whole track at the width it would take at this scale.
                beatData: tile.playbackController && tile.playbackController.analysisRevision !== -1 && width > 0
                    ? tile.playbackController.beatTicksFor(tile.format, tile.libraryPath, tile.sourceId, tile.lengthMs,
                                                           width * tile.lengthMs / tile.spanMs)
                    : tile.beats.map(ms => ({timeMs: ms, downbeat: false}))
                cueData: tile.point ? [{positionMs: tile.point.positionMs, kind: tile.point.hot ? "hot" : "memory",
                                        hotCueNumber: tile.point.hotCueNumber, color: tile.point.color,
                                        isLoop: false}] : []
                onPositionClicked: (ms) => {
                    tile.forceActiveFocus();
                    // Zoomed, the one beat shown is the cue's own.
                    tile.place(tile.zoomed ? 0 : tile.beatAt(ms));
                }
            }

            // Over the bars, under the ruler: what is picked, hovered and
            // staged. Nothing here takes a click; the waveform does.
            Item {
                id: marks
                anchors.fill: parent
                anchors.topMargin: wave.rulerHeight
                function xOf(ms) {
                    return wave.xAt(ms);
                }
                HoverHandler {
                    id: hover
                    enabled: tile.placeable
                }
                readonly property int hoveredBeat: hover.hovered && !tile.zoomed
                    ? tile.beatAt(wave.timeAtX(hover.point.position.x)) : (hover.hovered ? 0 : 99)

                // The beat under the pointer, or the one picked by keys.
                Rectangle {
                    readonly property int beat: marks.hoveredBeat !== 99 ? marks.hoveredBeat
                        : tile.activeFocus ? tile.picked : 99
                    visible: beat !== 99 && tile.beats.length > 0
                    x: visible ? marks.xOf(tile.beats[tile.own + beat]) - width / 2 : 0
                    width: Theme.scaled(16)
                    height: parent.height
                    radius: 2
                    color: Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.2)
                    border.color: Theme.accent
                }
                // The cue's own beat, dashed: where aligning puts it.
                Repeater {
                    model: tile.point ? Math.floor(marks.height / 6) : 0
                    Rectangle {
                        required property int index
                        x: marks.xOf(tile.point.beatMs) - 1
                        y: index * 6
                        width: 2
                        height: 3
                        color: Theme.accent
                    }
                }
                // Where the staged change puts it.
                Rectangle {
                    visible: tile.hasPoint && tile.point.targetMs >= 0
                    x: visible ? marks.xOf(tile.point.targetMs) - 1 : 0
                    width: 3
                    height: parent.height
                    color: Theme.good
                }
                // The offset, as a bracket from the cue to its beat.
                Rectangle {
                    visible: tile.hasPoint
                    x: tile.point ? Math.min(marks.xOf(tile.point.positionMs), marks.xOf(tile.point.beatMs)) : 0
                    width: tile.point ? Math.max(1, Math.abs(marks.xOf(tile.point.positionMs) - marks.xOf(tile.point.beatMs))) : 0
                    y: parent.height - Theme.scaled(10)
                    height: 2
                    color: Theme.accent
                }
            }
            Rectangle {
                anchors.fill: parent
                color: "transparent"
                radius: 2
                border.width: tile.activeFocus ? 2 : 1
                border.color: tile.activeFocus ? Theme.accent : Theme.border
            }
        }

        Label {
            textFormat: Text.PlainText
            objectName: "tileState"
            Layout.fillWidth: true
            elide: Text.ElideRight
            font.pointSize: Theme.fontTiny
            color: tile.point && tile.point.targetMs >= 0 ? Theme.good : Theme.textMuted
            text: !tile.point ? ""
                : tile.point.placed ? "Staged: " + tile.beatWords(tile.point.placedBeats)
                : tile.point.targetMs >= 0 ? "Staged: onto its beat"
                : !tile.placeable ? "Not moved here"
                : marks.hoveredBeat !== 99 ? "Click: place it " + tile.beatWords(marks.hoveredBeat)
                : "Click a beat to place the cue point on it"
        }
    }
}
