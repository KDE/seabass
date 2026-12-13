// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// A stick was pulled out from under a page that was reading it. What it
// says depends on what was being written to THIS stick when it went
// (EditSessionRegistry.writeWhenPulled): nothing, a save of an edit
// session (the only write that notes itself on the stick, so the only one
// Undo Last Save knows), or another write. "Nothing is damaged" is only
// said for nothing (issue #287).
MessageDialog {
    id: dialog
    objectName: "stickGoneDialog"

    property string stickLabel: ""
    // "", "session" or "direct", as EditSessionRegistry.writeWhenPulled().
    property string pulledWrite: ""

    severity: SeabassDialog.Warning
    closePolicy: Popup.NoAutoClose
    title: "USB stick removed"
    headline: (dialog.stickLabel.length > 0 ? "USB stick " + dialog.stickLabel : "The USB stick")
        + " this page is reading has been removed."
    detailText: dialog.pulledWrite === "session"
        ? "A save was under way when the stick was removed, so the library on it may be half written. "
            + "Plug the stick back in and open one of its editing pages: Seabass will offer Undo Last Save "
            + "to put the library back as it was before that save. Manage Backups on the stick list can "
            + "do the same."
        : dialog.pulledWrite === "direct"
        ? "Seabass was writing to the stick when it was removed, so what it was writing may be incomplete. "
            + "Plug the stick back in and check it. If anything looks wrong, Manage Backups on the stick "
            + "list shows the backups Seabass made before it wrote."
        : "Nothing was being written, so nothing is damaged. Plug the stick back in to carry "
            + "on, or go back to the stick list."
    acceptText: "Back to the stick list"
    showReject: false
}
