// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// The categories of Preferences: a column down the left, or in a narrow
// window (compact) a row of chips on top that wraps where it must. The
// entries are the home screen's (HomeRail), so a chosen category looks like
// a chosen tool there, and the accent frame says the keyboard is here.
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

    function pickRow(index, clicked) {
        if (index < 0 || index >= root.categories.length) {
            return;
        }
        const row = rows.itemAt(index);
        row.clicked = clicked;
        // Before the switch: a number still being typed in a spin box is
        // taken when the box loses the focus.
        row.forceActiveFocus(clicked ? Qt.MouseFocusReason : Qt.TabFocusReason);
        root.picked(root.categories[index]);
    }
    // The same without a switch: the focus to the current row and back.
    function takeTypedNumber() {
        const item = root.Window.window ? root.Window.window.activeFocusItem : null;
        const row = rows.itemAt(root.categories.indexOf(root.current));
        if (item !== null && row !== null && item !== row) {
            row.forceActiveFocus();
            item.forceActiveFocus(item.focusReason ?? Qt.OtherFocusReason);
        }
    }

    // A chip is as wide as its name in the chosen one's weight, so choosing
    // one moves none of the others.
    FontMetrics {
        id: chosenMetrics
        font.pointSize: Theme.fontNormal
        font.weight: Font.DemiBold
    }

    Flow {
        id: flow
        width: root.width
        spacing: root.compact ? Theme.tightSpacing : 0

        Repeater {
            id: rows
            model: root.categories

            delegate: HomeRail.RailEntry {
                id: row
                required property int index
                required property var modelData
                readonly property bool changed: root.isChanged(modelData)
                // Has the focus from a click, which gets no frame. Until the
                // row loses `focus`, not activeFocus: that one also goes
                // while another window is in front.
                property bool clicked: false
                onFocusChanged: if (!focus) row.clicked = false

                objectName: "preferencesCategory:" + modelData.key
                text: modelData.title
                fontSize: Theme.fontNormal
                verticalPadding: Theme.crumbTextInset
                compact: root.compact
                columnWidth: root.compact
                    ? Math.min(flow.width, Math.ceil(chosenMetrics.advanceWidth(modelData.title)) + 2
                                           + 2 * Theme.crumbTextInset + mark.width)
                    : flow.width
                selected: modelData === root.current
                hasCursor: row.activeFocus && !row.clicked
                onActivated: root.pickRow(row.index, true)

                // Qt refuses to take this from the row that has the focus.
                activeFocusOnTab: row.selected || row.activeFocus
                Accessible.role: Accessible.ListItem
                Accessible.description: row.changed ? mark.meaning : ""
                Accessible.focusable: true
                Accessible.selectable: true
                Accessible.selected: row.selected

                Keys.onPressed: event => {
                    const back = event.key === Qt.Key_Up || (root.compact && event.key === Qt.Key_Left);
                    const on = event.key === Qt.Key_Down || (root.compact && event.key === Qt.Key_Right);
                    if (back || on) {
                        row.clicked = false;
                        root.pickRow(row.index + (on ? 1 : -1), false);
                        event.accepted = true;
                    }
                }

                Rectangle {
                    id: mark
                    objectName: "preferencesCategoryChanged"
                    readonly property string meaning: "Changed since you opened Preferences"
                    anchors.right: parent.right
                    anchors.rightMargin: Theme.crumbTextInset / 2
                    anchors.verticalCenter: parent.verticalCenter
                    width: Theme.scaled(6)
                    height: width
                    radius: width / 2
                    color: Theme.accent
                    visible: row.changed
                }

                HoverHandler { id: hover }
                ToolTip.visible: hover.hovered && row.changed
                ToolTip.text: mark.meaning
            }
        }
    }
}
