// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Templates as T
import QtQuick.Layouts
import SeabassGui

// Write mode: up for exactly as long as a session is saving. Shows what
// is being written right now, the progress, the "do not remove the
// stick" warning, and a Cancel that stops at the next consistent point.
SeabassDialog {
    id: dialog
    required property var session

    readonly property bool hasSession: dialog.session !== null && dialog.session !== undefined
    // Not for a save in the background (saveInBackground): its page shows
    // the progress, and the person carries on meanwhile.
    readonly property bool writing: dialog.hasSession && dialog.session.writing === true
        && dialog.session.writingPassively !== true

    showBadge: false   // progress, not a severity
    closePolicy: Popup.NoAutoClose
    title: "Saving changes" + (dialog.hasSession && dialog.session.stickLabel.length > 0
        ? " to " + dialog.session.stickLabel : "")

    function sync() {
        if (dialog.writing && !dialog.opened) {
            dialog.open();
        } else if (!dialog.writing && dialog.opened) {
            dialog.close();
        }
    }
    onWritingChanged: sync()
    // The open takes 220 ms of animation, and a save can be over sooner:
    // nine rows that all skip finish in a few milliseconds. `writing` then
    // went false while `opened` was still false, the close above was not
    // taken, and nothing closed the dialog afterwards -- a modal dialog
    // with no close policy, stuck over the page, which read as Seabass
    // having frozen (macOS round 8, filling sample rates). Checked again
    // once the open has finished, so a save that ended meanwhile closes it.
    onOpenedChanged: sync()
    Component.onCompleted: sync()

    footer: DialogButtonBox {
        Button {
            objectName: "cancelButton"
            text: dialog.hasSession && dialog.session.waitingToPutBack === true ? "Putting back..."
                : dialog.hasSession && dialog.session.cancelRequested ? "Stopping after the current item..." : "Cancel"
            enabled: dialog.hasSession && !dialog.session.cancelRequested && dialog.session.waitingToPutBack !== true
            DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            onClicked: dialog.session.cancelWrite()
        }
    }

    ColumnLayout {
        Layout.fillWidth: true
        spacing: 12

        // One line, always: the phase ("Backing up", "Committing changes
        // to the stick") or the track being written. It used to wrap to a
        // second line for a long title, and the whole dialog jumped up and
        // down as a save went from track to track. The preferred width of
        // 1 keeps a long title from widening the dialog instead: the
        // layout gives the line the dialog's width and the text elides.
        SelectableLine {
            objectName: "writeLabel"
            color: Theme.text
            Layout.fillWidth: true
            Layout.preferredWidth: 1
            elide: Text.ElideRight
            text: dialog.hasSession && dialog.session.writeLabel.length > 0 ? dialog.session.writeLabel : " "
        }
        // T.ProgressBar: see ProgressTrack.
        T.ProgressBar {
            id: bar
            Layout.fillWidth: true
            Layout.preferredHeight: 14
            indeterminate: !dialog.hasSession || dialog.session.writeTotal <= 0
            value: dialog.hasSession && dialog.session.writeTotal > 0
                ? dialog.session.writeCurrent / dialog.session.writeTotal : 0
            background: Rectangle {
                implicitHeight: 14
                radius: height / 2
                color: Theme.surface
                border.color: Theme.borderSubtle
            }
            contentItem: Item {
                implicitHeight: 14
                clip: true
                Rectangle {
                    visible: !bar.indeterminate
                    height: parent.height
                    width: bar.visualPosition * parent.width
                    radius: height / 2
                    color: Theme.accent
                }
                Rectangle {
                    visible: bar.indeterminate
                    width: Theme.snap(parent.width * 0.3)
                    height: parent.height
                    radius: height / 2
                    color: Theme.accent
                    SequentialAnimation on x {
                        running: bar.indeterminate && dialog.opened
                        loops: Animation.Infinite
                        NumberAnimation { from: -parent.width * 0.3; to: parent.width; duration: 1100; easing.type: Easing.InOutQuad }
                    }
                }
            }
        }
        SelectableText {
            objectName: "countLabel"
            // Always there, empty during a phase with nothing to count, so
            // the dialog keeps its height when the count comes and goes.
            readonly property bool counting: dialog.hasSession && dialog.session.writeTotal > 0
            color: Theme.textMuted
            // A percentage, not "5 / 31": the one bar counts files backed
            // up, items written and the commit together (#58), so its
            // units are mixed and a count would name nothing the user
            // recognises.
            text: counting ? Math.floor(100 * dialog.session.writeCurrent / dialog.session.writeTotal) + "%" : " "
        }
        // There from the start to the end of the save, so nothing jumps.
        SelectableText {
            objectName: "deletesTogetherLabel"
            readonly property int count: dialog.hasSession ? dialog.session.deletesTogether ?? 0 : 0
            visible: count > 1
            Layout.fillWidth: true
            Layout.preferredWidth: 1
            color: Theme.textMuted
            text: "The " + count + " tracks are deleted in one go. Cancel before that keeps all of them; once it has begun, "
                + "all of them are deleted, and Undo Last Save brings them back."
        }
        StickWriteWarning {
            objectName: "stickWarning"
            visible: true
            // Or what the save waits for (writeNotice).
            text: dialog.hasSession && dialog.session.writeNotice ? dialog.session.writeNotice
                : "Do not remove your USB stick until this finishes."
        }
    }
}
