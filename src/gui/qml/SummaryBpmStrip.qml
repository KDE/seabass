// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Where a playlist's or folder's tempos sit, as a strip from the lowest
// BPM at the left to the highest: bins from the summary
// (ScanController.playlistSummary()), coloured from a faint tone to the
// accent by how full they are, the range named at its ends and the
// fullest bin below. The hover card and the summary page both show this
// one.
//
// An empty bin keeps the faint tone, so the strip reads as one bar; a bin
// with anything in it is never fainter than a quarter of the way, so one
// track among many shows.
ColumnLayout {
    id: heat
    objectName: "bpmHeat"

    property var summary: ({})
    property real stripWidth: Theme.scaled(160)
    property real stripHeight: Theme.scaled(12)
    property real labelPointSize: Theme.fontSmall
    // The pointer, from a HoverHandler of the owner's: whether it is in,
    // and where, in `hoverItem`'s coordinates. Not a handler of the
    // strip's own: under org.kde.desktop one on the strip never heard the
    // pointer, while one on an ancestor of the labels always does.
    property bool hoverActive: false
    property Item hoverItem: null
    property point hoverPosition: Qt.point(-1, -1)

    readonly property var bins: heat.summary.bpmBins || []
    readonly property int binWidth: heat.summary.bpmBinWidth || 1
    readonly property int binMax: heat.bins.reduce((most, bin) => Math.max(most, bin.count), 0)
    readonly property color emptyBinColor: Theme.mix(Theme.surface, Theme.text, 0.14)
    readonly property bool oneValue: heat.formatBpm(heat.summary.bpmMin || 0)
        === heat.formatBpm(heat.summary.bpmMax || 0)

    function binColor(count) {
        if (count <= 0 || heat.binMax <= 0) {
            return heat.emptyBinColor;
        }
        return Theme.mix(heat.emptyBinColor, Theme.accent, 0.25 + 0.75 * count / heat.binMax);
    }
    function binLabel(edge) {
        return heat.binWidth === 1 ? String(edge) : qsTr("%1 to %2").arg(edge).arg(edge + heat.binWidth - 1);
    }
    // Mirrors ScanPage.qml's own formatBpm().
    function formatBpm(bpm) {
        if (bpm <= 0) {
            return "";
        }
        const oneDecimal = bpm.toFixed(1);
        return oneDecimal.endsWith(".0") ? oneDecimal.slice(0, -2) : oneDecimal;
    }

    visible: heat.bins.length > 0
    spacing: Theme.tightSpacing / 2

    RowLayout {
        spacing: Theme.tightSpacing
        Label {
            objectName: "bpmMinLabel"
            text: heat.formatBpm(heat.summary.bpmMin || 0)
            font.family: Theme.dataFamily
            font.pointSize: heat.labelPointSize
        }
        Item {
            id: bpmStrip
            objectName: "bpmStrip"
            Layout.alignment: Qt.AlignVCenter
            implicitWidth: heat.stripWidth
            implicitHeight: heat.stripHeight
            Repeater {
                model: heat.bins
                delegate: Rectangle {
                    required property var modelData
                    required property int index
                    objectName: "bpmBin"
                    readonly property int count: modelData.count
                    x: Math.round(index * bpmStrip.width / heat.bins.length)
                    width: Math.round((index + 1) * bpmStrip.width / heat.bins.length) - x
                    height: bpmStrip.height
                    color: heat.binColor(count)
                }
            }
            // The pointer over the strip: the bin under it is outlined,
            // and a label just above the pointer gives its tempo and how
            // many tracks sit there. At once and following the pointer,
            // not a ToolTip with its delay.
            readonly property point pointer: heat.hoverActive && heat.hoverItem
                ? bpmStrip.mapFromItem(heat.hoverItem, heat.hoverPosition.x, heat.hoverPosition.y)
                : Qt.point(-1, -1)
            readonly property bool pointerOn: heat.bins.length > 0
                && pointer.x >= 0 && pointer.x < bpmStrip.width
                && pointer.y >= 0 && pointer.y < bpmStrip.height
            readonly property int hoveredBin: bpmStrip.pointerOn
                ? Math.max(0, Math.min(heat.bins.length - 1,
                                       Math.floor(pointer.x / bpmStrip.width * heat.bins.length)))
                : -1
            Rectangle {
                objectName: "bpmBinOutline"
                visible: bpmStrip.hoveredBin >= 0
                readonly property int bin: bpmStrip.hoveredBin
                x: Math.round(Math.max(0, bin) * bpmStrip.width / Math.max(1, heat.bins.length))
                width: Math.round((Math.max(0, bin) + 1) * bpmStrip.width / Math.max(1, heat.bins.length)) - x
                height: bpmStrip.height
                color: "transparent"
                border.color: Theme.text
                border.width: 1
            }
            Rectangle {
                objectName: "bpmHoverLabel"
                visible: bpmStrip.hoveredBin >= 0
                z: 1
                readonly property var bin: bpmStrip.hoveredBin >= 0 ? heat.bins[bpmStrip.hoveredBin] : null
                readonly property string text: bin === null ? ""
                    : bin.count === 0 ? qsTr("%1, none").arg(heat.binLabel(bin.bpm))
                    : bin.count === 1 ? qsTr("%1, 1 track").arg(heat.binLabel(bin.bpm))
                    : qsTr("%1, %2 tracks").arg(heat.binLabel(bin.bpm)).arg(bin.count)
                x: Math.round(bpmStrip.pointer.x - width / 2)
                y: -height - Theme.tightSpacing / 2
                width: hoverText.implicitWidth + Theme.tightSpacing * 2
                height: hoverText.implicitHeight + Theme.tightSpacing
                radius: Theme.cornerRadius
                color: Theme.groupBackground
                border.color: Theme.border
                border.width: 1
                Label {
                    id: hoverText
                    anchors.centerIn: parent
                    text: parent.text
                    font.family: Theme.dataFamily
                    font.pointSize: Theme.fontSmall
                }
            }
        }
        Label {
            objectName: "bpmMaxLabel"
            visible: !heat.oneValue
            text: heat.formatBpm(heat.summary.bpmMax || 0)
            font.family: Theme.dataFamily
            font.pointSize: heat.labelPointSize
        }
    }
    Label {
        objectName: "bpmPeakLabel"
        visible: heat.bins.length > 1
        text: qsTr("Most at %1").arg(heat.binLabel(heat.summary.bpmPeak || 0))
        color: Theme.textMuted
        font.pointSize: heat.labelPointSize
    }
}
