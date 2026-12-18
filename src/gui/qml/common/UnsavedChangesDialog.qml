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
    // No Save for the moment: the page is working out anew what is staged,
    // and it would write what was staged before. Stay is there meanwhile,
    // so that nobody has to discard to get out of a wait that drags on.
    property bool saveHeld: false
    // Held at some time since it opened: Stay remains then, or it would go
    // from under the hand about to press it.
    property bool waited: false
    onAboutToShow: dialog.waited = dialog.saveHeld
    // The wait ended with nothing staged any more: there is nothing to save
    // or discard, only to stay or to go on.
    readonly property bool nothingLeft: dialog.waited && !dialog.saveHeld && !dialog.saveOffered
    property string goOnText: "Leave"

    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }

    signal saveRequested()
    signal discardRequested()

    severity: SeabassDialog.Warning
    closePolicy: Popup.NoAutoClose
    title: "Unsaved changes"
    headline: dialog.nothingLeft ? "Nothing is waiting to be saved any more." : dialog.message
    detailText: dialog.saveHeld ? "Seabass is still working out what your last answer changes. You can save in a moment."
        : dialog.pendingCount > 0
        ? dialog.plural(dialog.pendingCount, "change is staged and not on the stick yet.",
                        "changes are staged and not on the stick yet.") : ""

    footer: DialogButtonBox {
        Button {
            id: saveButton
            objectName: "saveButton"
            visible: dialog.saveOffered
            enabled: !dialog.saveHeld
            text: dialog.saveText
            highlighted: true
            DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
        }
        Button {
            id: stayButton
            objectName: "stayButton"
            visible: !dialog.saveOffered || dialog.saveHeld || dialog.waited
            text: "Stay"
            highlighted: !dialog.saveOffered
            DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
        }
        Button {
            objectName: "discardButton"
            text: dialog.nothingLeft ? dialog.goOnText : dialog.discardText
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
    onSaveOfferedChanged: {
        dialog.markOwnDefault();
        Qt.callLater(dialog.focusDefault);
    }
    // Save stays the default while it is held, and Return presses nothing
    // then. Once the wait is over the default gets the focus a disabled or
    // hidden button could not have, unless the person put it somewhere
    // meanwhile or another dialog is on top: Return would save unmeant.
    onSaveHeldChanged: {
        dialog.waited = dialog.waited || dialog.saveHeld;
        Qt.callLater(dialog.focusDefault);
    }
    // The wait can end while another window is in use: nothing here has the
    // focus then, so it is looked at again when this window is back.
    Connections {
        target: dialog.footer.Window.window
        function onActiveChanged() {
            if (dialog.waited) {
                Qt.callLater(dialog.focusDefault);
            }
        }
    }
    function focusDefault() {
        const button = dialog.footerDefaultButton;
        if (!dialog.opened || dialog.saveHeld) {
            return;
        }
        if (button !== null && dialog.focusIsIdle()) {
            dialog.focusFooterButton(button);
            return;
        }
        // A button picked keeps the focus, and is shown as what Return does.
        const picked = dialog.footerButtons().find((one) => one.activeFocus);
        if (picked !== undefined) {
            dialog.markFooterDefault(picked, true);
        }
    }
    Component.onCompleted: dialog.markOwnDefault()
}
