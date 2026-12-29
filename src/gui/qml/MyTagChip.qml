// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// One of rekordbox's My Tags (#369) as a small button: in the track details a
// click shows the tag's tracks, over the track list (`removable`) it takes the
// tag out of those the list is narrowed to.
AbstractButton {
    id: chip
    required property string name
    // Said before the name where the category is not on screen already.
    property string category: ""
    property bool removable: false
    readonly property string what: chip.removable ? qsTr("Take this tag out") : qsTr("Show the tracks with this tag")

    implicitWidth: contentItem.implicitWidth + leftPadding + rightPadding
    implicitHeight: contentItem.implicitHeight + topPadding + bottomPadding
    leftPadding: Theme.rowSpacing
    rightPadding: Theme.rowSpacing
    topPadding: Theme.tightSpacing / 2
    bottomPadding: Theme.tightSpacing / 2
    Accessible.name: (chip.category.length > 0 ? chip.category + ": " : "") + chip.name
    Accessible.description: chip.what

    background: Rectangle {
        radius: height / 2
        color: chip.down ? Theme.rowPressed : chipHover.hovered ? Theme.rowHover : Theme.surface
        border.color: chip.visualFocus || chip.removable ? Theme.accent : Theme.border
        border.width: chip.visualFocus ? 2 : 1
    }
    contentItem: RowLayout {
        spacing: Theme.tightSpacing
        Label {
            textFormat: Text.PlainText
            objectName: "myTagChipCategory"
            visible: chip.category.length > 0
            text: chip.category
            color: Theme.textMuted
            font.pointSize: Theme.fontSmall
            elide: Text.ElideRight
            Layout.maximumWidth: Theme.scaled(120)
        }
        Label {
            textFormat: Text.PlainText
            objectName: "myTagChipName"
            text: chip.name
            color: Theme.text
            font.pointSize: Theme.fontSmall
            elide: Text.ElideRight
            Layout.maximumWidth: Theme.scaled(220)
        }
        SeabassIcon {
            visible: chip.removable
            iconName: "window-close"
            size: Theme.iconSizeSmall * 0.75
            color: Theme.textMuted
        }
    }
    HoverHandler {
        id: chipHover
        cursorShape: Qt.PointingHandCursor
    }
    ToolTip.visible: chipHover.hovered
    ToolTip.delay: 400
    ToolTip.text: chip.what
}
