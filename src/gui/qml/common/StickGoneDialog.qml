// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// A stick was pulled out from under a page that was reading it. What it
// says depends on whether a write to THIS stick was running or had just
// ended (EditSessionRegistry.writeWhenPulled). "Nothing is damaged" is
// only said when none was (issue #287). An edit-session save is not
// handled here: it raises StickRemovedDialog, and the window closes this
// one then.
MessageDialog {
    id: dialog
    objectName: "stickGoneDialog"

    property string stickLabel: ""
    // "direct" when a write was running, else "".
    property string pulledWrite: ""
    // Not pulled: a restore onto the stick began (#342), and nothing on it
    // is read until it is done. What happened, why and what next, as
    // EditSessionRegistry.readRefusal(path, "leave") says it; empty for a
    // stick that was pulled.
    property string restoreSentence: ""

    // Another stick is where this page's was (#626): what the page shows is
    // not on it, and the only way on is the stick list.
    property bool anotherStick: false

    severity: dialog.restoreSentence.length > 0 ? SeabassDialog.Info : SeabassDialog.Warning
    closePolicy: Popup.NoAutoClose
    title: dialog.restoreSentence.length > 0 ? "USB stick being restored"
        : dialog.anotherStick ? "Another USB stick" : "USB stick removed"
    headline: dialog.restoreSentence.length > 0 ? dialog.restoreSentence
        : (dialog.stickLabel.length > 0 ? "USB stick " + dialog.stickLabel : "The USB stick")
        + (dialog.anotherStick ? " this page is reading has been removed, and another stick is in its place."
                               : " this page is reading has been removed.")
    detailText: dialog.restoreSentence.length > 0
        ? "The bar at the bottom of the window shows how far the restore has got."
        : dialog.pulledWrite === "direct"
        ? "Seabass was writing to the stick when it was removed, so what it was writing may be incomplete. "
            + "Plug the stick back in, then open the page that was writing to it and run it again, or "
            + "check its result there."
        : dialog.anotherStick
        ? "What this page shows is not on the stick that is there now, so nothing can be changed from here. Go back "
            + "to the stick list and open that stick from there. Or plug the first one back in to carry on."
        : "Nothing was being written, so nothing is damaged. Plug the stick back in to carry "
            + "on, or go back to the stick list."
    acceptText: "Back to the stick list"
    showReject: false
}
