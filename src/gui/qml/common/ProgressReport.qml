// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// What a long operation says about itself while it runs, for every
// operation in the app: the phase it is in, how far along it is, how
// fast, how much longer, what it is working on right now, and how to
// stop it.
//
// One component because the answer should not depend on which page you
// happen to be looking at. Before this, a full stick backup showed
// phases, bytes, a rate and an ETA; a duplicate scan showed a count and
// nothing else; and the two were drawn by different code that happened
// to look similar.
//
// Everything past the bar is optional and hides itself when it has
// nothing to say, so a caller that only knows "3 of 40" passes two
// numbers and gets a sensible strip, while one that also knows bytes and
// a rate gets the fuller version without a second component existing.
ColumnLayout {
    id: report

    // The phases this operation moves through, and which one it is in.
    // Empty means it has no phases worth naming, and the strip vanishes.
    property var phases: []
    property string phase: ""
    property var phaseLabel: function(id) { return id; }
    // Phases whose total is meaningful. In any other phase the bar
    // sweeps rather than claiming a position it does not know -- a bar
    // that reads 0% for a minute is worse than one that admits it is
    // counting.
    property var determinatePhases: []

    // Countable work: files, tracks, rows, whatever this operation does.
    property double unitsDone: 0
    property double unitsTotal: 0
    property string unitName: ""       // "files", "tracks"; blank prints just the numbers
    // "%" prints how far along the work is instead of the numbers: for a
    // count of nothing a person counts, such as Sync Cue Points' scan,
    // whose passes are weighed by what they cost. Rounded down, so 100%
    // is the end and nothing before it.
    readonly property bool showsShare: report.unitName === "%"

    // Byte-denominated work, when the operation moves data.
    property double bytesDone: 0
    property double bytesTotal: 0
    property double bytesPerSecond: 0
    property int etaSeconds: -1
    // True when nothing at all has moved for a whole window: the label says
    // so instead of showing a time.
    property bool waiting: false
    // The share of the work done (bytes and files together), 0 to 1, when
    // the caller knows it; below 0 it is not known and the bar goes by the
    // bytes. Many small files take time that bytes alone do not show.
    property real workFraction: -1

    // The time left, worded coarsely: the controllers already round and hold
    // it steady, and a guess to the second would promise more than we know.
    function etaText(seconds, isWaiting) {
        if (isWaiting)
            return "Waiting for the stick"
        if (seconds < 0)
            return ""
        if (seconds < 10)
            return "a few seconds remaining"
        if (seconds < 120)
            return "about " + (Math.round(seconds / 10) * 10) + " seconds remaining"
        const minutes = seconds / 60
        if (minutes < 10) {
            const halves = Math.round(minutes * 2) / 2
            return "about " + (halves % 1 === 0 ? halves : halves.toFixed(1)) + " minutes remaining"
        }
        return "about " + Math.round(minutes) + " minutes remaining"
    }

    // The one item being worked on, if naming it helps.
    property string currentItem: ""

    property bool cancellable: false
    property bool cancelEnabled: true
    property string cancelButtonObjectName: "cancelButton"
    // What Cancel does, said on the button's tooltip when hovered rather
    // than as text beside it ("Stops after the current file."). Empty shows
    // no tooltip.
    property string cancelToolTip: ""
    signal cancelRequested()

    // How much longer, already worded ("~2m 10s remaining"), for a caller
    // that works it out itself; said beside Cancel. Empty says nothing.
    property string remainingText: ""
    // Keep the line it goes on from the start even with no Cancel, so the
    // time coming in does not grow the report.
    property bool reserveRemainingLine: false

    // Bytes win when both are known: they are the finer measure, and a
    // file count jumps in steps a person can see stalling.
    readonly property bool hasBytes: report.bytesTotal > 0
    readonly property bool hasUnits: report.unitsTotal > 0
    readonly property bool phaseIsDeterminate:
        report.phases.length === 0 || report.determinatePhases.length === 0
            || report.determinatePhases.indexOf(report.phase) >= 0
    readonly property bool indeterminate: !phaseIsDeterminate || (!report.hasBytes && !report.hasUnits)
    readonly property real fraction: report.workFraction >= 0 ? Math.min(1, report.workFraction)
        : report.hasBytes ? report.bytesDone / report.bytesTotal
        : report.hasUnits ? report.unitsDone / report.unitsTotal : 0

    spacing: 8

    // A toast keeps clear of it (#122).
    Component.onCompleted: ProgressAreas.add(report)
    Component.onDestruction: ProgressAreas.remove(report)

    // A Flow, not a row: four steps in a narrow dialog ran off its edge
    // ("Checking t..." on Restore onto a stick). They wrap instead.
    Flow {
        objectName: "phaseStrip"
        Layout.fillWidth: true
        spacing: 8
        visible: report.phases.length > 0
        Repeater {
            model: report.phases
            delegate: Rectangle {
                required property string modelData
                readonly property bool current: modelData === report.phase
                radius: 3
                color: current ? Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.15) : "transparent"
                border.color: current ? Theme.accent : "transparent"
                implicitWidth: phaseText.implicitWidth + 16
                implicitHeight: phaseText.implicitHeight + 6
                SelectableText {
                    id: phaseText
                    anchors.centerIn: parent
                    wrapMode: TextEdit.NoWrap
                    text: report.phaseLabel(parent.modelData)
                    color: parent.current ? Theme.accent : Theme.textMuted
                    font.bold: parent.current
                }
            }
        }
    }

    ProgressTrack {
        objectName: "progressTrack"
        Layout.fillWidth: true
        indeterminate: report.indeterminate
        value: report.indeterminate ? 0 : report.fraction
    }

    RowLayout {
        Layout.fillWidth: true
        spacing: 8
        visible: report.hasUnits || report.hasBytes || report.bytesPerSecond > 0 || report.etaSeconds >= 0 || report.waiting

        SelectableText {
            objectName: "unitsLabel"
            Layout.fillWidth: false
            color: Theme.text
            wrapMode: TextEdit.NoWrap
            visible: report.hasUnits
            font.family: Theme.dataFamily
            text: report.showsShare
                ? Math.floor(100 * report.unitsDone / report.unitsTotal) + "%"
                : report.unitsDone + " / " + report.unitsTotal
                    + (report.unitName.length > 0 ? " " + report.unitName : "")
        }
        Label { textFormat: Text.PlainText; visible: report.hasUnits && report.hasBytes; text: "·"; color: Theme.textMuted }
        SelectableText {
            objectName: "bytesLabel"
            Layout.fillWidth: false
            color: Theme.text
            wrapMode: TextEdit.NoWrap
            visible: report.hasBytes
            font.family: Theme.dataFamily
            text: Theme.humanBytes(report.bytesDone) + " of " + Theme.humanBytes(report.bytesTotal)
        }
        Label { textFormat: Text.PlainText; visible: report.bytesPerSecond > 0; text: "·"; color: Theme.textMuted }
        SelectableText {
            objectName: "rateLabel"
            Layout.fillWidth: false
            color: Theme.text
            wrapMode: TextEdit.NoWrap
            visible: report.bytesPerSecond > 0
            font.family: Theme.dataFamily
            text: (report.bytesPerSecond / (1024 * 1024)).toFixed(1) + " MiB/s"
        }
        Item { Layout.fillWidth: true }
        SelectableText {
            objectName: "etaLabel"
            Layout.fillWidth: false
            wrapMode: TextEdit.NoWrap
            visible: report.etaSeconds >= 0 || report.waiting
            color: Theme.textMuted
            text: report.etaText(report.etaSeconds, report.waiting)
        }
    }

    SelectableLine {
        objectName: "currentItemLabel"
        visible: report.currentItem.length > 0
        Layout.fillWidth: true
        elide: Text.ElideMiddle
        color: Theme.textMuted
        font.pointSize: Theme.fontSmall
        text: report.currentItem
    }

    // The remaining time and Cancel share one line, the time on the left
    // and the button on the right (#118). The line is there from the
    // start, so the time coming in moves nothing; it used to be a line of
    // its own under Cancel, and in a centred column its arrival pushed
    // the title, the bar and the button up. A caller that will say a
    // remaining time and has no Cancel sets reserveRemainingLine to keep
    // the line's height from the start all the same.
    RowLayout {
        objectName: "cancelRow"
        Layout.fillWidth: true
        spacing: Theme.rowSpacing
        visible: report.cancellable || report.reserveRemainingLine || report.remainingText.length > 0

        SelectableLine {
            id: remainingLabel
            objectName: "remainingLabel"
            Layout.fillWidth: true
            Layout.alignment: Qt.AlignLeft | Qt.AlignVCenter
            // One line high even while empty, and the same height with a
            // time in it: the reserved height. Measured on a line that
            // holds text, as the font metrics alone came out a pixel or
            // two short of a filled line in the MinGW build (#218), and
            // the time coming in then moved the centred column after all.
            Layout.minimumHeight: Math.max(remainingMetrics.height, remainingProbe.implicitHeight)
            Layout.preferredHeight: Math.max(remainingMetrics.height, remainingProbe.implicitHeight)
            elide: Text.ElideRight
            color: Theme.textMuted
            font.pointSize: Theme.fontSmall
            text: report.remainingText
            Accessible.role: Accessible.StaticText
            Accessible.name: text
            Accessible.ignored: text.length === 0
            FontMetrics {
                id: remainingMetrics
                font: remainingLabel.font
            }
            SelectableLine {
                id: remainingProbe
                visible: false
                font: remainingLabel.font
                text: "about 10 minutes remaining"
            }
        }

        Button {
            objectName: report.cancelButtonObjectName
            Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
            visible: report.cancellable
            enabled: report.cancelEnabled
            text: "Cancel"
            // The tooltip is also the accessible description, so the hint
            // is not lost to a screen reader with the text gone (#389).
            Accessible.description: report.cancelToolTip
            // A HoverHandler rather than the Control's own hovered:
            // hovered is false where Qt.styleHints.useHoverEffects is
            // false, and the tooltip must show there too.
            HoverHandler { id: cancelHover }
            // Hover, and keyboard focus too: a tooltip that only the mouse
            // can reach leaves a keyboard user without the hint.
            ToolTip.visible: (cancelHover.hovered || visualFocus) && report.cancelToolTip.length > 0
            ToolTip.delay: 400
            ToolTip.text: report.cancelToolTip
            onClicked: report.cancelRequested()
        }
    }
}
