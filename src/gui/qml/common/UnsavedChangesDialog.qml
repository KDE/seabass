// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Blocks leaving a page (or the app) with staged changes. Only two ways
// out, by design: save them or throw them away.
SeabassDialog {
    id: dialog
    property string message: "You have made changes to your library. Please save these changes to your library first."
    property string saveText: "Save Changes"
    property string discardText: "Discard Changes"
    property int pendingCount: 0
    // False where a Save would do nothing: the dialog then offers Stay
    // beside Discard instead.
    property bool saveOffered: true

    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }

    signal saveRequested()
    signal discardRequested()

    severity: SeabassDialog.Warning
    closePolicy: Popup.NoAutoClose
    title: "Unsaved changes"
    headline: dialog.message
    detailText: dialog.pendingCount > 0
        ? dialog.plural(dialog.pendingCount, "change is staged and not on the stick yet.",
                        "changes are staged and not on the stick yet.") : ""

    footer: DialogButtonBox {
        Button {
            id: saveButton
            objectName: "saveButton"
            visible: dialog.saveOffered
            text: dialog.saveText
            highlighted: true
            DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
        }
        Button {
            id: stayButton
            objectName: "stayButton"
            visible: !dialog.saveOffered
            text: "Stay"
            highlighted: true
            DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
        }
        Button {
            objectName: "discardButton"
            text: dialog.discardText
            DialogButtonBox.buttonRole: DialogButtonBox.DestructiveRole
            onClicked: {
                dialog.close();
                dialog.discardRequested();
            }
        }
    }
    onAccepted: dialog.saveRequested()

    // Return answers the default: Save, or Stay where there is nothing to
    // save. Marked, so that every opening starts from it (resetFooterDefault).
    function markOwnDefault() {
        dialog.markFooterDefault(dialog.saveOffered ? saveButton : stayButton);
    }
    onSaveOfferedChanged: dialog.markOwnDefault()
    Component.onCompleted: dialog.markOwnDefault()
}
