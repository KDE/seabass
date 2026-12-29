// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui
import "common/SaveSummary.js" as SaveSummary

// Device Profile: rekordbox's player/mixer preference files on the
// stick. Picking a value stages it (UNSAVED, with an Undo); the floating
// Save writes every staged field, each backed up first.
//
// Laid out by what a setting is about -- the player's DJ settings, its
// lights, the mixer's faders -- rather than by the three .DAT files the
// bytes happen to live in. Every setting says what it does behind its
// own (i): "Needle lock", "Slip flashing" and "Waveform divisions" are
// the hardware's words, and the only way to find out what they meant was
// to go and find the player's manual.
Page {
    id: root
    required property string stickLabel
    required property string pioneerRoot

    // The width of the name column, so every control on the page starts
    // on one line. Scaled like AppSettingsPage's settingIndent rather
    // than measured off the longest label: a German or Japanese label is
    // not what this column is sized for, and it elides instead of pushing
    // the controls out of line.
    readonly property real labelColumnWidth: Theme.scaled(150)
    // The width every control gets, switch or drop-down, so the (i)
    // after it lands on one line down the whole page. Sized to the
    // drop-down; a switch sits at the start of the same slot. Letting
    // each control take its own width put the (i) of every off/on
    // setting a couple of hundred pixels left of its neighbours'.
    // Less in a narrow window, so that a changed setting's Undo fits (#616).
    readonly property real controlColumnWidth: Theme.scaled(root.width < Theme.scaled(720) ? 150 : 200)

    SettingsController {
        id: settingsController
        objectName: "settingsController"
    }

    // Edit mode for this library: session, Save button, leave guard.
    EditSessionHost {
        id: editHost
        objectName: "settingsEditHost"
        feature: "settings"
        // A save that landed whole is said with the toast below; only one
        // that failed, was cancelled or came back with a warning opens the
        // summary dialog, which has to be read.
        quietCleanSaves: true
        anchors.fill: parent
        libraryId: root.registryLibraryId()
        stickLabel: root.stickLabel
        rekordboxPath: root.pioneerRoot
    }
    function registryLibraryId() {
        return typeof EditSessionRegistry !== "undefined" ? EditSessionRegistry.libraryIdForPath(root.pioneerRoot) : "";
    }

    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }

    Component.onCompleted: settingsController.load(root.pioneerRoot)

    // A save that landed whole, said on the window's card (#546) in the
    // summary's own words ("6 settings saved"), as the other pages do.
    Connections {
        target: editHost.session
        ignoreUnknownSignals: true
        function onSaveFinished(summary) {
            // The page may be gone by the time this runs (a save finishing
            // as the user leaves), and root is null then.
            Qt.callLater(() => { if (root) { root.sayWholeSave(summary); } });
        }
    }
    function sayWholeSave(summary) {
        if (!summary || !(summary.written > 0) || !editHost.landsQuietly(summary)) {
            return;
        }
        // Left on Save in the unsaved-changes dialog: the host says it
        // where the user now is.
        if (root.StackView.view && root.StackView.status !== StackView.Active) {
            return;
        }
        WindowToast.say(root, SaveSummary.wholeSaveText(summary), {savedTo: root.pioneerRoot});
    }

    header: ToolBar {
        // Every side zeroed so the header's inset is Theme.pageMargin
        // and nothing else. `padding` alone does not do it: styles set
        // horizontalPadding or leftPadding of their own on top of it,
        // 4px under Breeze and 6 under the default style, and that is
        // exactly how far right of the body the breadcrumb used to sit.
        leftPadding: 0
        rightPadding: 0
        topPadding: 0
        bottomPadding: Theme.headerBottomPadding
        // Opaque background override -- see AppSettingsPage.qml's header
        // for why (KDE's Breeze style bleeds the window behind Seabass
        // through an unstyled ToolBar).
        background: Rectangle { color: Theme.surface }

        RowLayout {
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            spacing: Theme.rowSpacing
            BackBreadcrumb {
                stack: root.StackView.view
                middleLabel: root.stickLabel
                title: "Device Profile"
                backEnabled: !settingsController.busy && !editHost.writing
                backWhileBackgroundSave: editHost.backgroundSaveRunning && !(settingsController?.busy ?? false)
                onHomeRequested: editHost.requestLeave(() => root.StackView.view.pop(null))
                onBackRequested: editHost.requestLeave(() => root.StackView.view.pop())
            }
            InfoButton {
                objectName: "pageInfoButton"
                explanationTitle: "Device Profile"
                summaryText: "The player and mixer preferences rekordbox keeps on this stick: tempo range, quantize, "
                    + "auto cue level, fader curves and the rest."
                explanationText: "A Pioneer player picks these up when you load My Settings from the stick, so a "
                    + "stick set up here behaves the same on every CDJ and DJM you plug it into.\n\n"
                    + "## Where they live\n\n"
                    + "Three files in the PIONEER folder: MYSETTING.DAT and MYSETTING2.DAT for the player, "
                    + "DJMMYSETTING.DAT for the mixer. A fourth, DEVSETTING.DAT, is on the stick too, but its "
                    + "layout is not known well enough to change safely, so it is not shown.\n\n"
                    + "## Nothing is written until you press Save\n\n"
                    + "Every change is staged first, and each file is backed up before it is written."
            }
            Item { Layout.fillWidth: true }
            SeabassBusyIndicator {
                visible: settingsController.busy
                running: settingsController.busy
                implicitWidth: Theme.iconSizeSmall
                implicitHeight: Theme.iconSizeSmall
            }
        }
    }

    PageScrollView {
        id: scroller
        objectName: "settingsScroll"
        anchors.fill: parent
        anchors.margins: Theme.pageMargin

        ColumnLayout {
            objectName: "settingsColumn"
            // The Flickable's content container already takes the page's
            // width minus the scrollbar gutter. PageScrollView is not a
            // ScrollView and has no availableWidth; binding to that left
            // the column at its implicit width, where no label could elide.
            //
            // Capped and centred: on a wide window the page used to put
            // every control far left under the breadcrumb and leave the
            // rest of the window empty. The cap is on the column, not the
            // scroll view, so the scroll bar stays on the window's edge.
            readonly property int maxWidth: 640
            width: Math.min(parent.width, maxWidth)
            x: Math.round(Math.max(0, (parent.width - width) / 2))
            spacing: Theme.sectionSpacing

            Label {
                textFormat: Text.PlainText
                objectName: "errorLabel"
                visible: settingsController.errorMessage.length > 0
                text: settingsController.errorMessage
                color: Theme.danger
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            // What the stick coming back changed (a staged setting it no
            // longer has, or already holds), or why the page was not read
            // again (a stick that may be a different one).
            Label {
                textFormat: Text.PlainText
                objectName: "statusLabel"
                visible: settingsController.statusMessage.length > 0
                text: settingsController.statusMessage
                color: Theme.warnText
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            Label {
                textFormat: Text.PlainText
                visible: settingsController.pendingCount > 0
                text: root.plural(settingsController.pendingCount, "setting changed and not saved yet. Nothing is written ",
                                  "settings changed and not saved yet. Nothing is written ")
                    + "to the stick until you press Save; each file is backed up first."
                color: Theme.warnText
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }

            Repeater {
                model: settingsController.groups
                delegate: ColumnLayout {
                    id: group
                    objectName: "settingsGroup"
                    required property var modelData
                    Layout.fillWidth: true
                    spacing: Theme.tightSpacing

                    // A heading, not a box. A GroupBox drew a border and
                    // indented everything inside it by its own padding,
                    // which put the controls on a different left line in
                    // every group -- and its title was a file name.
                    Subtitle {
                        objectName: "groupHeading"
                        text: group.modelData.title
                        Layout.fillWidth: true
                        elide: Text.ElideRight
                    }

                    Repeater {
                        model: group.modelData.fields
                        delegate: RowLayout {
                            id: fieldRow
                            objectName: "settingRow"
                            required property var modelData
                            readonly property string shownValue: modelData.unsaved ? modelData.pendingValue : modelData.value
                            readonly property bool editable: modelData.options.length > 0
                                && !settingsController.busy && !editHost.writing
                            Layout.fillWidth: true
                            spacing: Theme.rowSpacing

                            Label {
                                textFormat: Text.PlainText
                                objectName: "settingLabel"
                                text: fieldRow.modelData.label
                                color: Theme.text
                                elide: Text.ElideRight
                                Layout.preferredWidth: root.labelColumnWidth
                                Layout.maximumWidth: root.labelColumnWidth
                            }

                            // Off/on settings get a switch, because that is
                            // the one question they ask. Everything else
                            // keeps its drop-down. Both sit in one slot of a
                            // fixed width and height, so a switch row is as
                            // tall as a drop-down row and every (i) lines up.
                            Item {
                                Layout.preferredWidth: root.controlColumnWidth
                                Layout.preferredHeight: valueCombo.implicitHeight

                            Switch {
                                // A screen reader ticks it as a click does (see SeabassCheckBox).
                                Accessible.onToggleAction: click()
                                Accessible.onPressAction: click()
                                id: valueSwitch
                                objectName: "settingSwitch"
                                anchors.left: parent.left
                                anchors.verticalCenter: parent.verticalCenter
                                visible: fieldRow.modelData.isSwitch === true
                                checked: fieldRow.shownValue === "on"
                                enabled: fieldRow.editable
                                onToggled: {
                                    // Staged, not written: the floating Save does that.
                                    settingsController.setField(fieldRow.modelData.fileName, fieldRow.modelData.label,
                                                                valueSwitch.checked ? "on" : "off");
                                    // A refused change (no session, a lock held by
                                    // another page) leaves groups untouched, so the
                                    // delegate is not rebuilt -- and a Switch clicked
                                    // by hand has dropped its binding. Put it back, so
                                    // it shows the stick, not the click.
                                    valueSwitch.checked = Qt.binding(() => fieldRow.shownValue === "on");
                                }
                                ToolTip.visible: hovered
                                ToolTip.delay: 400
                                ToolTip.text: fieldRow.modelData.label + ": " + fieldRow.shownValue
                            }
                            ComboBox {
                                id: valueCombo
                                objectName: "settingCombo"
                                visible: fieldRow.modelData.isSwitch !== true
                                anchors.fill: parent
                                model: fieldRow.modelData.options
                                // Falls back to -1 (nothing selected) for a byte value outside
                                // every known option -- e.g. "unknown (0x..)" -- rather than
                                // guess, since that value isn't one setField() could write back.
                                currentIndex: fieldRow.modelData.options.indexOf(fieldRow.shownValue)
                                enabled: fieldRow.editable
                                onActivated: (index) => {
                                    settingsController.setField(fieldRow.modelData.fileName, fieldRow.modelData.label,
                                                                valueCombo.textAt(index));
                                    // Same reason as the switch: a refusal must not
                                    // leave the combo showing a value that was never
                                    // staged.
                                    valueCombo.currentIndex = Qt.binding(
                                        () => fieldRow.modelData.options.indexOf(fieldRow.shownValue));
                                }
                            }
                            }

                            InfoButton {
                                objectName: "settingInfoButton"
                                explanationTitle: fieldRow.modelData.label
                                summaryText: fieldRow.modelData.explanation
                                explanationText: "Values: " + fieldRow.modelData.options.join(", ") + ".\n\n"
                                    + "Stored in " + fieldRow.modelData.fileName + " on this stick."
                            }

                            Rectangle {
                                visible: fieldRow.modelData.unsaved === true
                                radius: 3
                                color: Theme.warnBg
                                border.color: Theme.warnBorder
                                implicitWidth: unsavedText.implicitWidth + 2 * Theme.tightSpacing
                                implicitHeight: unsavedText.implicitHeight + Theme.tightSpacing
                                Label {
                                    textFormat: Text.PlainText
                                    id: unsavedText
                                    anchors.centerIn: parent
                                    text: "UNSAVED"
                                    font.pointSize: Theme.fontTiny
                                    font.bold: true
                                    color: Theme.warnText
                                }
                            }
                            Label {
                                textFormat: Text.PlainText
                                objectName: "settingWas"
                                visible: fieldRow.modelData.unsaved === true
                                text: "was " + fieldRow.modelData.value
                                color: Theme.textMuted
                                font.pointSize: Theme.fontSmall
                            }
                            ToolButton {
                                objectName: "settingUndo"
                                visible: fieldRow.modelData.unsaved === true
                                text: "Undo"
                                enabled: !editHost.writing
                                onClicked: settingsController.unstageField(fieldRow.modelData.fileName,
                                                                           fieldRow.modelData.label)
                            }
                            Item { Layout.fillWidth: true }
                        }
                    }
                }
            }
        }
    }
}
