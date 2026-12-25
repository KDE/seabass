// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// One of the eight hot cue pads under the zoomed waveform (#102). It only
// shows a pad and says what was asked of it: CuePadBar knows what a press
// does.
//
//   free       outline and number
//   taken      filled in its colour, with number and name
//   elsewhere  outline in its colour: only in another library than the one
//              playing
//   loop       filled, with the loop mark
//   cleared    as free, not saved yet
//   unknown    as free, dimmed: it could not be read, so it is not called free
//
// The dot is an edit not saved, whatever else the pad shows.
AbstractButton {
    id: root

    required property int number
    property string padState: "free"
    property string name: ""
    property color cueColor: Theme.textMuted
    property bool unsaved: false
    // Cannot be changed now.
    property bool dimmed: false
    property string toolTipText: ""
    // The cue's place, for a screen reader: "1:02.500".
    property string placeText: ""
    // There is a menu for this pad: a long press opens it, and does not press
    // the pad as well.
    property bool hasMenu: false
    // The pad last used, which Delete and the Menu key are for.
    property bool ringed: false

    // The pad went down: the moment a press is taken at.
    signal pressBegan()
    // Clicked, tapped, or Return on it.
    signal activated()
    // Right click or long press.
    signal menuRequested()

    readonly property bool filled: root.padState === "taken" || root.padState === "loop"
    readonly property bool holdsCue: root.filled || root.padState === "elsewhere"
    readonly property color ink: root.filled ? Theme.mostReadableOn(root.cueColor) : Theme.text
    property bool menuHeld: false

    implicitWidth: Theme.scaled(76)
    implicitHeight: Theme.iconSizeNormal
    leftPadding: Theme.tightSpacing
    rightPadding: Theme.tightSpacing
    topPadding: 0
    bottomPadding: 0
    hoverEnabled: true
    // A click leaves the keyboard with the waveform, as the popup's other
    // buttons do.
    focusPolicy: Qt.TabFocus
    text: "Hot cue " + root.number
    Accessible.name: root.text + (root.padState === "free" ? ", free"
        : root.padState === "cleared" ? ", cleared"
        : root.padState === "unknown" ? ", not known"
        : (root.padState === "loop" ? ", loop" : "") + (root.name.length > 0 ? ", " + root.name : "")
          + (root.placeText.length > 0 ? ", at " + root.placeText : "")
          + (root.padState === "elsewhere" ? ", only in another library" : ""))
        + (root.unsaved ? ", not saved" : "")
    Accessible.description: root.toolTipText

    onPressed: {
        root.menuHeld = false;
        root.pressBegan();
    }
    onClicked: {
        if (!root.menuHeld) {
            root.activated();
        }
    }
    Keys.onReturnPressed: (event) => root.pressedByKey(event)
    Keys.onEnterPressed: (event) => root.pressedByKey(event)
    function pressedByKey(event) {
        if (!event.isAutoRepeat) {
            root.pressBegan();
            root.activated();
        }
    }
    Timer {
        interval: Qt.styleHints.mousePressAndHoldInterval
        running: root.pressed && root.hasMenu
        onTriggered: {
            root.menuHeld = true;
            root.menuRequested();
        }
    }
    TapHandler {
        acceptedButtons: Qt.RightButton
        // A finger has no buttons, and would open the menu with every tap.
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
        onPressedChanged: {
            if (pressed) {
                root.pressBegan();
            }
        }
        onTapped: root.menuRequested()
    }

    contentItem: Item {
        opacity: root.dimmed ? 0.45 : 1
        Label {
            id: numberLabel
            objectName: "cuePadNumber"
            anchors.verticalCenter: parent.verticalCenter
            text: root.number
            font.bold: true
            color: root.ink
        }
        SeabassIcon {
            id: loopMark
            objectName: "cuePadLoopMark"
            visible: root.padState === "loop"
            anchors.left: numberLabel.right
            anchors.leftMargin: Theme.tightSpacing
            anchors.verticalCenter: parent.verticalCenter
            iconName: "view-refresh"
            size: numberLabel.implicitHeight
            color: root.ink
        }
        Label {
            objectName: "cuePadName"
            visible: root.holdsCue
            anchors.left: loopMark.visible ? loopMark.right : numberLabel.right
            anchors.right: parent.right
            anchors.leftMargin: Theme.tightSpacing
            anchors.verticalCenter: parent.verticalCenter
            text: root.name
            textFormat: Text.PlainText
            font.pointSize: Theme.fontSmall
            elide: Text.ElideRight
            color: root.ink
        }
    }

    background: Rectangle {
        objectName: "cuePadGround"
        radius: Theme.scaled(4)
        opacity: root.dimmed ? 0.45 : 1
        color: root.filled ? (root.down ? Qt.darker(root.cueColor, 1.25) : root.cueColor)
            : root.down ? Theme.rowPressed
            : root.hovered ? Theme.rowHover : "transparent"
        border.width: Math.max(1, Theme.snap(root.padState === "elsewhere" ? 2 : 1))
        border.color: root.holdsCue ? (root.filled && root.hovered ? Theme.text : root.cueColor) : Theme.border
    }

    // Off the pad's own colour.
    Rectangle {
        objectName: "cuePadRing"
        visible: root.ringed || root.visualFocus
        anchors.fill: parent
        anchors.margins: -Theme.snap(2)
        color: "transparent"
        radius: Theme.scaled(5)
        border.width: Theme.snap(2)
        border.color: Theme.accent
    }

    // With an edge of the page's own colour, so it is seen on every colour a
    // pad can have.
    Rectangle {
        objectName: "cuePadUnsavedDot"
        visible: root.unsaved
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: Theme.scaled(3)
        width: Theme.scaled(10)
        height: width
        radius: width / 2
        color: Theme.warnText
        border.width: Math.max(1, Theme.snap(2))
        border.color: Theme.surface
    }

    HoverHandler { id: padHover }
    ToolTip.visible: padHover.hovered && !root.pressed && root.toolTipText.length > 0
    ToolTip.delay: 600
    ToolTip.text: root.toolTipText
}
