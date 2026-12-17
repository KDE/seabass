// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// Asked before an analysis file that cannot be read is replaced: what
// is in it may be lost (#362). `tracks` is how many it is about.
SeabassDialog {
    id: dialog
    property int tracks: 0
    severity: SeabassDialog.Warning
    title: qsTr("Repair analysis files")
    headline: dialog.tracks === 1 ? qsTr("Make a new analysis file for 1 track?")
        : qsTr("Make new analysis files for %n tracks?", "", dialog.tracks)
    detailText: qsTr("The old file cannot be read, so cue points that are only in it may be lost. Seabass takes "
                     + "what it finds elsewhere on the stick, and names the tracks where some may be missing.")
        + "\n\n" + qsTr("The old file stays on the stick under another name, and Undo puts it back. Nothing is "
                        + "written until you save.")
        + "\n\n" + qsTr("A file that cannot be read can mean that the stick is wearing out or that its file "
                        + "system is damaged. Make a backup, and do not rely on this stick for a gig.")
    footer: DialogButtonBox {
        Button {
            objectName: "replaceUnreadableCancelButton"
            text: qsTr("Cancel")
            DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
        }
        Button {
            objectName: "replaceUnreadableConfirmButton"
            text: qsTr("Make new")
            highlighted: true
            DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
        }
    }
}
