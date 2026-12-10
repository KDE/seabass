// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// The "type the drive's name to confirm" dialog in front of every
// operation that overwrites a drive. The warning block and the typed
// field appear only when `needsTypedConfirmation` is set (a blank drive
// needs neither); the page puts its own summary rows (a GridLayout,
// usually) inside as children.
SeabassDialog {
    id: dialog

    property string confirmTarget: ""          // what has to be typed, and what the warning names
    property bool needsTypedConfirmation: true
    property string acceptText: "Confirm"
    property string acceptObjectName: "acceptButton"
    property bool showWarning: dialog.needsTypedConfirmation
    property string warningTitle: ""
    property string warningText: ""
    // The drive is not reported as removable media (see
    // DetectedStick::reportedFixed): before anything else, the user ticks
    // that it is a drive they use as a stick. Empty driveName: no check.
    property bool needsDriveCheck: false
    property string driveName: ""
    default property alias summary: summaryColumn.data

    severity: SeabassDialog.Warning
    // It draws its own, deliberately heavier warning block below; a second
    // badge beside it would just be two warning icons.
    showBadge: false

    footer: DialogButtonBox {
        Button {
            objectName: dialog.acceptObjectName
            text: dialog.acceptText
            DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            enabled: (!dialog.needsTypedConfirmation || confirmField.text === dialog.confirmTarget)
                && (!dialog.needsDriveCheck || driveCheck.checked)
        }
        Button { text: "Cancel"; DialogButtonBox.buttonRole: DialogButtonBox.RejectRole }
    }
    // Before it shows, not once its entrance has finished: the box must
    // never be seen, or pressed, still ticked from the last time, and
    // letters typed during the entrance stay.
    onAboutToShow: {
        driveCheck.checked = false;
        confirmField.text = "";
    }
    // The typed field takes the keyboard focus as the dialog opens, so
    // the name can be typed right away. SeabassDialog's own onOpened
    // runs as well and hands the focus to the default button; a focus
    // picked in the body during the entrance is left alone (#237), and
    // with the field focused that check is what keeps the focus here.
    onOpened: {
        if (dialog.needsTypedConfirmation && !dialog.bodyFocusPicked()) {
            confirmField.forceActiveFocus();
        }
    }

    ColumnLayout {
        Layout.fillWidth: true
        spacing: 14
        Rectangle {
            Layout.fillWidth: true
            visible: dialog.showWarning
            implicitHeight: warnColumn.implicitHeight + 24
            radius: Theme.cornerRadius
            color: Theme.dangerBg
            border.color: Theme.dangerBorder
            RowLayout {
                anchors.fill: parent
                anchors.margins: 12
                spacing: 10
                SeabassIcon { iconName: "dialog-warning"; size: Theme.iconSizeSmall; color: Theme.dangerText; Layout.alignment: Qt.AlignTop }
                ColumnLayout {
                    id: warnColumn
                    Layout.fillWidth: true
                    spacing: 4
                    SelectableText {
                        Layout.fillWidth: true
                        wrapMode: TextEdit.WordWrap
                        color: Theme.dangerText
                        font.family: Theme.titleFamily
                        font.weight: Font.Bold
                        font.pointSize: Theme.fontMedium
                        text: dialog.warningTitle
                    }
                    SelectableText {
                        Layout.fillWidth: true
                        wrapMode: TextEdit.WordWrap
                        color: Theme.dangerText
                        text: dialog.warningText
                    }
                }
            }
        }
        ColumnLayout {
            id: summaryColumn
            Layout.fillWidth: true
            spacing: 4
        }
        FixedDriveCheck {
            id: driveCheck
            objectName: "driveCheck"
            visible: dialog.needsDriveCheck
            Layout.fillWidth: true
            driveName: dialog.driveName
        }
        SelectableText {
            visible: dialog.needsTypedConfirmation
            Layout.fillWidth: true
            wrapMode: TextEdit.WordWrap
            color: Theme.textMuted
            text: "Type " + dialog.confirmTarget + " to confirm"
        }
        TextField {
            id: confirmField
            objectName: "confirmField"
            visible: dialog.needsTypedConfirmation
            Layout.fillWidth: true
        }
    }
}
