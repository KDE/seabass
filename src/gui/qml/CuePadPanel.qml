// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// All that can be done with one hot cue pad (#102, #498), over the pad: its
// name to type in, its colours, one click each, and Move Here, Clear, Set in
// Every Library and Take Back, each only where it applies.
//
// A pad that holds a hot cue and a loop, as a Sync of Engine's separate
// lists leaves it (#516), says so and offers to move the loop to a free pad
// or to keep one of the two; its other actions wait for that.
//
// A colour is staged with its click. The name is with Enter, with a click
// elsewhere, in the panel or beside it; Escape leaves the name as it was.
PanelPopup {
    id: root
    objectName: "cuePadPanel"

    // CuePadController.
    property var cuePads: null
    property int number: 0
    // The pad as the bar shows it.
    property var pad: null
    property bool holds: false
    // Why its cue cannot be changed now, empty where it can.
    property string refusal: ""
    property string moveText: "Move Here"

    signal moveAsked()
    signal clearAsked()
    // A pad with a hot cue and a loop (#516): "move", "hot" or "loop".
    signal splitAsked(string how)
    signal everywhereAsked()
    signal takeBackAsked()
    // It closed with a name typed that could not be kept.
    signal nameLost()

    // Where the page's Save button is while this is open.
    readonly property Item savePlace: SavePlace { popup: root }

    readonly property bool usable: root.holds && root.refusal.length === 0
    readonly property bool pair: !!root.pad && root.pad.pair === true
    readonly property bool nameChanged: nameField.changed
    property string color: ""
    // The colour the arrows are at, which Enter takes.
    property int colorAt: 0
    // Default, the colour the cue has if it is none of Engine's eight, and
    // those.
    property var choices: []
    property string refusedText: ""

    readonly property var colorNames: ["Yellow", "Orange", "Purple", "Red", "Lime", "Green", "Teal", "Blue"]

    function same(a, b) {
        return a.toUpperCase() === b.toUpperCase();
    }
    // `number` and with it `pad` are set.
    function openOver(item) {
        const color = root.pad.chosenColor;
        const eight = root.cuePads.pads.map((pad, i) => ({color: pad.defaultColor, name: root.colorNames[i]}));
        const other = color.length > 0 && !eight.some((choice) => root.same(choice.color, color));
        root.choices = [{color: "", name: "Default"}]
            .concat(other ? [{color: color, name: "The colour it has"}] : [], eight);
        root.parent = item;
        root.color = color;
        root.colorAt = Math.max(0, root.choices.findIndex((choice) => root.same(choice.color, color)));
        root.refusedText = "";
        nameField.begin(root.pad.name);
        root.open();
    }
    // Closes with nothing kept: the track is another one.
    function leave() {
        nameField.text = nameField.before;
        root.close();
    }
    function keepName() {
        if (!nameField.changed) {
            return true;
        }
        if (!root.usable) {
            root.refusedText = "The name was not kept.";
            return false;
        }
        const kept = root.cuePads.rename(root.number, nameField.name);
        root.refusedText = kept ? "" : root.cuePads.message;
        if (kept) {
            nameField.before = nameField.name;
        }
        return kept;
    }
    function pick(at) {
        root.colorAt = at;
        const color = root.choices[at].color;
        if (!root.usable || root.same(color, root.color)) {
            return;
        }
        const kept = root.cuePads.recolor(root.number, color);
        root.refusedText = kept ? "" : root.cuePads.message;
        if (kept) {
            root.color = color;
        }
    }
    function step(by) {
        root.colorAt = Math.max(0, Math.min(root.colorAt + by, root.choices.length - 1));
    }
    // An action goes with the panel; a name typed before it is kept first.
    function act(asked) {
        if (root.keepName()) {
            root.close();
            asked();
        }
    }

    // Over the pad, and inside the window.
    x: 0
    y: -height - Theme.tightSpacing
    margins: Theme.tightSpacing
    width: {
        const wanted = Theme.scaled(500) + leftPadding + rightPadding;
        return Overlay.overlay ? Math.min(wanted, Overlay.overlay.width - 2 * margins) : wanted;
    }
    // The waveform behind it stays bright, and a click there closes the panel
    // alone. Not on a release: the one that ends a long press comes after it
    // opened.
    modal: true
    dim: false
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    focus: true
    // No opening animation (Fluent's clips it).
    enter: Transition {}
    onOpened: (root.usable ? nameField
               : root.pair && root.pad.canSplit ? ([moveLoopButton, keepHotButton, keepLoopButton].find((b) => b.visible) || root.contentItem)
               : root.pad && root.pad.unsaved ? takeBackButton : root.contentItem).forceActiveFocus()
    onAboutToShow: OpenWaveform.editor = root
    onAboutToHide: {
        OpenWaveform.leave(root);
        if (!root.keepName()) {
            root.nameLost();
        }
    }
    Component.onDestruction: OpenWaveform.leave(root)

    component Action: Button {
        id: action
        // One that cannot be used is greyed, and the line above says why.
        property bool offered: root.holds
        visible: action.offered
        enabled: action.offered && root.usable
        signal chosen()
        onClicked: root.act(() => action.chosen())
        Keys.onReturnPressed: action.clicked()
        Keys.onEnterPressed: action.clicked()
    }
    component Note: Label {
        Layout.fillWidth: true
        visible: text.length > 0
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        color: Theme.textMuted
    }

    contentItem: ColumnLayout {
        spacing: Theme.rowSpacing

        Label {
            textFormat: Text.PlainText
            objectName: "cuePadPanelTitle"
            Layout.fillWidth: true
            text: "Hot cue " + root.number
            font.bold: true
            color: Theme.text
        }
        Note {
            objectName: "cuePadLibraries"
            text: !root.pad ? "" : (root.pad.unsaved
                ? ["Not saved yet: " + root.pad.change].concat(root.pad.libraries.length > 0 ? ["On the stick:"] : [])
                : []).concat(root.pad.libraries).join("\n")
        }
        Note {
            objectName: "cuePadRefusal"
            // A pair's own words are below, with what can be done.
            text: root.pair && root.pad.canSplit ? "" : root.refusal
        }
        Note {
            objectName: "cuePadPair"
            visible: root.pair && root.pad.canSplit
            // A line of its own: the words begin a sentence here.
            text: root.pair && root.pad.pairText.length > 0 ? root.pad.pairText.charAt(0).toUpperCase() + root.pad.pairText.slice(1) : ""
            color: Theme.text
        }
        Note {
            objectName: "cuePadNoFreePad"
            visible: root.pair && root.pad.canSplit && text.length > 0
            text: root.pair ? root.pad.noFreeText : ""
        }
        Note {
            // Why a choice is not offered: what Engine or OneLibrary's table
            // has there, each said once.
            objectName: "cuePadSplitRefusal"
            visible: root.pair && root.pad.canSplit && text.length > 0
            text: {
                if (!root.pair) {
                    return "";
                }
                const said = [];
                for (const why of [root.pad.moveLoopRefusal, root.pad.keepHotRefusal, root.pad.keepLoopRefusal]) {
                    if (why && why.length > 0 && !said.includes(why)) {
                        said.push(why);
                    }
                }
                return said.map((why) => why.charAt(0).toUpperCase() + why.slice(1)).join("\n");
            }
        }
        Flow {
            objectName: "cuePadSplit"
            Layout.fillWidth: true
            visible: root.pair && root.pad.canSplit
            spacing: Theme.tightSpacing
            Button {
                id: moveLoopButton
                objectName: "cuePadMoveLoop"
                visible: root.pair && root.pad.loopTo > 0 && !root.pad.moveLoopRefusal
                // The one that loses nothing.
                highlighted: true
                text: root.pair ? "Move the Loop to Pad " + root.pad.loopTo : ""
                onClicked: root.act(() => root.splitAsked("move"))
                Keys.onReturnPressed: moveLoopButton.clicked()
                Keys.onEnterPressed: moveLoopButton.clicked()
            }
            Button {
                id: keepHotButton
                objectName: "cuePadKeepHot"
                visible: root.pair && !root.pad.keepHotRefusal
                text: "Keep Only the Hot Cue"
                onClicked: root.act(() => root.splitAsked("hot"))
                Keys.onReturnPressed: keepHotButton.clicked()
                Keys.onEnterPressed: keepHotButton.clicked()
            }
            Button {
                id: keepLoopButton
                objectName: "cuePadKeepLoop"
                visible: root.pair && !root.pad.keepLoopRefusal
                text: "Keep Only the Loop"
                onClicked: root.act(() => root.splitAsked("loop"))
                Keys.onReturnPressed: keepLoopButton.clicked()
                Keys.onEnterPressed: keepLoopButton.clicked()
            }
        }
        CuePadNameField {
            id: nameField
            objectName: "cuePadNameField"
            Layout.fillWidth: true
            visible: root.holds
            enabled: root.usable
            focus: true
            Accessible.name: "Name of hot cue " + root.number
            onKeepAsked: {
                if (root.keepName()) {
                    root.close();
                }
            }
            onGivenUp: root.close()
            popupItem: root.contentItem.parent
            onMovedOn: root.keepName()
        }
        // One stop of the Tab key; the arrows go along, Enter takes.
        Flow {
            id: colorRow
            objectName: "cuePadColors"
            Layout.fillWidth: true
            visible: root.holds
            enabled: root.usable
            opacity: root.usable ? 1 : 0.45
            spacing: Theme.tightSpacing
            activeFocusOnTab: true
            Accessible.role: Accessible.Grouping
            Accessible.name: "Colour"
            Keys.onLeftPressed: root.step(-1)
            Keys.onRightPressed: root.step(1)
            Keys.onReturnPressed: root.pick(root.colorAt)
            Keys.onEnterPressed: root.pick(root.colorAt)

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
                    onClicked: {
                        // A name typed goes with it, as with every click.
                        if (root.keepName()) {
                            root.pick(choice.index);
                        }
                    }
                    contentItem: Item {
                        Label {
                            textFormat: Text.PlainText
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
                        visible: choice.index === root.colorAt && colorRow.activeFocus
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
        Note {
            objectName: "cuePadPanelRefused"
            text: root.refusedText
            color: Theme.text
        }
        Flow {
            objectName: "cuePadActions"
            Layout.fillWidth: true
            spacing: Theme.tightSpacing
            Action {
                objectName: "cuePadMove"
                text: root.moveText
                onChosen: root.moveAsked()
            }
            Action {
                objectName: "cuePadClear"
                text: "Clear"
                onChosen: root.clearAsked()
            }
            Action {
                objectName: "cuePadEverywhere"
                offered: root.holds && !!root.pad && root.pad.differs
                text: "Set in Every Library"
                onChosen: root.everywhereAsked()
            }
            Button {
                id: takeBackButton
                objectName: "cuePadTakeBack"
                visible: !!root.pad && root.pad.unsaved
                // With a cue that is not on the stick, the whole cue goes (#497).
                text: root.pad && root.pad.isNew ? "Take Back New Cue" : "Take Back"
                // A name typed goes with the rest.
                onClicked: {
                    root.leave();
                    root.takeBackAsked();
                }
                Keys.onReturnPressed: takeBackButton.clicked()
                Keys.onEnterPressed: takeBackButton.clicked()
            }
        }
    }
}
