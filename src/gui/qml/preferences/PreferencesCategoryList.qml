// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// The categories of Preferences: a column down the left, or in a narrow
// window (compact) a row of chips on top that wraps where it must. A row
// looks like a playlist in Browse Library (PlaylistRowDelegate).
//
// The current row is the list's one tab stop, and Up and Down move to the
// next and show it. The rows take the focus themselves, so a screen reader
// reads each one out.
Item {
    id: root
    objectName: "preferencesCategoryList"
    // PreferencesCategory items.
    required property var categories
    required property var current
    // Whether a category has a setting changed on this visit.
    required property var isChanged
    property bool compact: false
    signal picked(var category)

    implicitWidth: Theme.scaled(180)
    implicitHeight: flow.implicitHeight

    Accessible.role: Accessible.List
    Accessible.name: "Categories"

    function pickRow(index, reason) {
        if (index < 0 || index >= root.categories.length) {
            return;
        }
        // Before the switch: a number still being typed in a spin box is
        // taken when the box loses the focus.
        rows.itemAt(index).forceActiveFocus(reason);
        root.picked(root.categories[index]);
    }

    Flow {
        id: flow
        width: root.width
        spacing: root.compact ? Theme.tightSpacing : 0

        Repeater {
            id: rows
            model: root.categories

            delegate: Rectangle {
                id: row
                required property int index
                required property var modelData
                readonly property bool isCurrent: modelData === root.current
                readonly property bool changed: root.isChanged(modelData)

                objectName: "preferencesCategory:" + modelData.key
                width: root.compact ? Math.min(implicitWidth, flow.width) : flow.width
                height: Math.max(Theme.compactControlHeight, name.implicitHeight + Theme.tightSpacing)
                // The mark's room on both sides, so the name stands in the
                // middle of a chip and does not move when the mark comes.
                implicitWidth: Math.ceil(name.implicitWidth) + 2 * (Theme.crumbTextInset + mark.width)
                radius: Theme.cornerRadius
                color: pointer.pressed || row.activeFocus ? Theme.rowPressed
                    : hover.hovered ? Theme.rowHover
                    : index % 2 === 0 || root.compact ? Theme.rowEven : Theme.rowOdd
                border.color: row.isCurrent ? Theme.accent : root.compact ? Theme.border : "transparent"
                border.width: row.isCurrent ? 2 : root.compact ? 1 : 0

                // Qt refuses to take this from the row that has the focus.
                activeFocusOnTab: row.isCurrent || row.activeFocus
                Accessible.role: Accessible.ListItem
                Accessible.name: modelData.title
                Accessible.description: row.changed ? "Has changed settings" : ""
                Accessible.focusable: true
                Accessible.selectable: true
                Accessible.selected: row.isCurrent
                Accessible.onPressAction: root.pickRow(row.index, Qt.OtherFocusReason)

                Keys.onPressed: event => {
                    const back = event.key === Qt.Key_Up || (root.compact && event.key === Qt.Key_Left);
                    const on = event.key === Qt.Key_Down || (root.compact && event.key === Qt.Key_Right);
                    if (back || on) {
                        root.pickRow(row.index + (on ? 1 : -1), Qt.TabFocusReason);
                        event.accepted = true;
                    }
                }

                Label {
                    id: name
                    objectName: "preferencesCategoryName"
                    anchors.left: parent.left
                    anchors.leftMargin: Theme.crumbTextInset + (root.compact ? mark.width : 0)
                    anchors.right: mark.left
                    anchors.verticalCenter: parent.verticalCenter
                    text: row.modelData.title
                    color: Theme.text
                    elide: Text.ElideRight
                }
                Rectangle {
                    id: mark
                    objectName: "preferencesCategoryChanged"
                    anchors.right: parent.right
                    anchors.rightMargin: Theme.crumbTextInset
                    anchors.verticalCenter: parent.verticalCenter
                    width: Theme.scaled(6)
                    height: width
                    radius: width / 2
                    color: Theme.accent
                    visible: row.changed
                }

                HoverHandler { id: hover }
                MouseArea {
                    id: pointer
                    anchors.fill: parent
                    onClicked: root.pickRow(row.index, Qt.MouseFocusReason)
                }
                ToolTip.visible: hover.hovered && row.changed
                ToolTip.text: "Has changed settings"
            }
        }
    }
}
