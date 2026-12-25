// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// The name and the colour of one hot cue pad (#102), over the pad. Enter or
// Keep stages what was changed in it, and only that; Escape or Cancel closes
// it and nothing else.
PanelPopup {
    id: root
    objectName: "cuePadPanel"

    // CuePadController.
    property var cuePads: null
    property int number: 0

    // As the pad was when the panel opened. No colour is the default.
    property string nameBefore: ""
    property string colorBefore: ""
    property string color: ""
    // Default, the colour the cue has if it is none of Engine's eight, and
    // those.
    property var choices: []
    property string refusedText: ""

    readonly property int nameLimit: 60
    readonly property var colorNames: ["Yellow", "Orange", "Purple", "Red", "Lime", "Green", "Teal", "Blue"]

    function same(a, b) {
        return a.toUpperCase() === b.toUpperCase();
    }
    function openFor(item, number, name, color) {
        const eight = root.cuePads.pads.map((pad, i) => ({color: pad.defaultColor, name: root.colorNames[i]}));
        const other = color.length > 0 && !eight.some((choice) => root.same(choice.color, color));
        root.choices = [{color: "", name: "Default"}]
            .concat(other ? [{color: color, name: "The colour it has"}] : [], eight);
        root.parent = item;
        root.number = number;
        root.nameBefore = name;
        root.colorBefore = color;
        root.color = color;
        root.refusedText = "";
        // Room first: a longer name on the stick would be cut.
        nameField.maximumLength = Math.max(root.nameLimit, name.length);
        nameField.text = name;
        nameField.selectAll();
        root.open();
    }
    function keep() {
        // Half of a character cut in two at the limit is left out.
        const name = nameField.text.replace(/[\uD800-\uDBFF](?![\uDC00-\uDFFF])/g, "");
        const named = name !== root.nameBefore;
        const coloured = !root.same(root.color, root.colorBefore);
        const kept = named && coloured ? root.cuePads.label(root.number, name, root.color)
            : named ? root.cuePads.rename(root.number, name)
            : coloured ? root.cuePads.recolor(root.number, root.color) : true;
        if (kept) {
            root.close();
        } else {
            root.refusedText = root.cuePads.message;
        }
    }
    function step(by) {
        const at = root.choices.findIndex((choice) => root.same(choice.color, root.color));
        root.color = root.choices[Math.max(0, Math.min(at + by, root.choices.length - 1))].color;
    }

    // Over the pad, and inside the window.
    x: 0
    y: -height - Theme.tightSpacing
    margins: Theme.tightSpacing
    width: {
        const wanted = Theme.scaled(500) + leftPadding + rightPadding;
        return Overlay.overlay ? Math.min(wanted, Overlay.overlay.width - 2 * margins) : wanted;
    }
    // The waveform behind it stays bright, and a click there does not lose
    // what was typed.
    modal: true
    dim: false
    closePolicy: Popup.CloseOnEscape
    focus: true
    onOpened: nameField.forceActiveFocus()

    contentItem: ColumnLayout {
        spacing: Theme.rowSpacing

        Label {
            objectName: "cuePadPanelTitle"
            Layout.fillWidth: true
            text: "Hot cue " + root.number
            font.bold: true
            color: Theme.text
        }
        TextField {
            id: nameField
            objectName: "cuePadNameField"
            Layout.fillWidth: true
            focus: true
            placeholderText: "Name"
            Accessible.name: "Name of hot cue " + root.number
            // A longer name can be made shorter, not longer.
            onTextEdited: nameField.maximumLength = Math.max(root.nameLimit, nameField.text.length)
            onAccepted: root.keep()
        }
        // One stop of the Tab key; the arrows choose.
        Flow {
            id: colorRow
            objectName: "cuePadColors"
            Layout.fillWidth: true
            spacing: Theme.tightSpacing
            activeFocusOnTab: true
            Accessible.role: Accessible.Grouping
            Accessible.name: "Colour"
            Keys.onLeftPressed: root.step(-1)
            Keys.onRightPressed: root.step(1)
            Keys.onReturnPressed: root.keep()
            Keys.onEnterPressed: root.keep()

            Repeater {
                model: root.choices
                delegate: AbstractButton {
                    id: choice
                    required property var modelData
                    required property int index
                    readonly property bool isDefault: choice.modelData.color.length === 0
                    readonly property bool chosen: root.same(choice.modelData.color, root.color)
                    readonly property color ground: choice.isDefault ? (choice.chosen ? Theme.accent : Theme.surface)
                                                                     : choice.modelData.color
                    objectName: "cuePadColor" + choice.index
                    implicitWidth: choice.isDefault ? defaultLabel.implicitWidth + 2 * Theme.rowSpacing : Theme.iconSizeNormal
                    implicitHeight: Theme.iconSizeNormal
                    hoverEnabled: true
                    focusPolicy: Qt.NoFocus
                    text: choice.modelData.name
                    Accessible.role: Accessible.RadioButton
                    Accessible.name: choice.text
                    Accessible.checkable: true
                    Accessible.checked: choice.chosen
                    onClicked: root.color = choice.modelData.color
                    contentItem: Item {
                        Label {
                            id: defaultLabel
                            visible: choice.isDefault
                            anchors.centerIn: parent
                            text: choice.text
                            color: choice.chosen ? Theme.accentInk : Theme.text
                        }
                        SeabassIcon {
                            objectName: "cuePadColorTick"
                            visible: choice.chosen && !choice.isDefault
                            anchors.centerIn: parent
                            iconName: "checkmark"
                            size: Theme.iconSizeSmall * 0.6
                            color: Theme.mostReadableOn(choice.ground)
                        }
                    }
                    background: Rectangle {
                        radius: Theme.scaled(4)
                        color: choice.ground
                        border.width: Math.max(1, Theme.snap(choice.hovered ? 2 : 1))
                        border.color: choice.hovered ? Theme.text : Theme.border
                    }
                    // The keyboard's ring, as a pad's.
                    Rectangle {
                        visible: choice.chosen && colorRow.activeFocus
                        anchors.fill: parent
                        anchors.margins: -Theme.snap(2)
                        color: "transparent"
                        radius: Theme.scaled(5)
                        border.width: Theme.snap(2)
                        border.color: Theme.accent
                    }
                    HoverHandler { id: choiceHover }
                    ToolTip.visible: choiceHover.hovered
                    ToolTip.delay: 600
                    ToolTip.text: choice.isDefault ? "Each library's own colour for this pad" : choice.text
                }
            }
        }
        Label {
            objectName: "cuePadPanelRefused"
            Layout.fillWidth: true
            visible: root.refusedText.length > 0
            text: root.refusedText
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: Theme.text
        }
        RowLayout {
            Layout.alignment: Qt.AlignRight
            spacing: Theme.rowSpacing
            Button {
                objectName: "cuePadPanelCancel"
                text: "Cancel"
                onClicked: root.close()
                Keys.onReturnPressed: root.close()
                Keys.onEnterPressed: root.close()
            }
            Button {
                objectName: "cuePadPanelKeep"
                text: "Keep"
                highlighted: true
                onClicked: root.keep()
                Keys.onReturnPressed: root.keep()
                Keys.onEnterPressed: root.keep()
            }
        }
    }
}
