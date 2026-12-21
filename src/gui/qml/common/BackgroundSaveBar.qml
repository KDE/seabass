// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// A save that runs in the background for a page that may be gone (Clean Up
// Duplicates, #387): one line per such save at the foot of the window, on
// whatever page is open. What it is doing, how far it is, and the Cancel
// that stops it after the group being written. The refusals that say "press
// Cancel on the bar at the bottom of the window" point here.
ColumnLayout {
    id: root
    // EditSessionRegistry.backgroundSaves: the sessions saving this way.
    property var saves: []
    spacing: 0
    visible: root.saves.length > 0

    Repeater {
        model: root.saves
        Rectangle {
            id: row
            required property var modelData
            objectName: "backgroundSaveRow"
            Layout.fillWidth: true
            implicitHeight: rowLayout.implicitHeight + 2 * Theme.rowSpacing
            color: Theme.surface
            border.color: Theme.borderSubtle
            readonly property bool stopping: row.modelData.cancelRequested === true

            RowLayout {
                id: rowLayout
                anchors.fill: parent
                anchors.margins: Theme.rowSpacing
                spacing: Theme.rowSpacing

                Label {
                    objectName: "backgroundSaveLabel"
                    text: "Cleaning up duplicates on " + (row.modelData.stickLabel.length > 0
                        ? "USB Stick " + row.modelData.stickLabel : "the stick") + ". Do not remove the stick."
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                    Layout.preferredWidth: 1
                }
                ProgressTrack {
                    objectName: "backgroundSaveProgress"
                    barHeight: Theme.scaled(8)
                    Layout.preferredWidth: Theme.scaled(160)
                    indeterminate: row.modelData.writeTotal <= 0
                    from: 0
                    to: Math.max(1, row.modelData.writeTotal)
                    value: row.modelData.writeCurrent
                }
                Button {
                    objectName: "backgroundSaveCancel"
                    text: row.modelData.waitingToPutBack === true ? "Putting back..."
                        : row.stopping ? "Stopping after this group..." : "Cancel"
                    enabled: !row.stopping && row.modelData.waitingToPutBack !== true
                    onClicked: row.modelData.cancelWrite()
                }
            }
        }
    }
}
