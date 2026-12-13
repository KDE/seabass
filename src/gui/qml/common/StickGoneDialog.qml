// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// A stick was pulled out from under a page that was reading it. What it
// says depends on one fact: was a save under way when the stick went? If
// one was, the stick may hold a half-written library, and "nothing is
// damaged" would be untrue (issue #287).
MessageDialog {
    id: dialog
    objectName: "stickGoneDialog"

    property string stickLabel: ""
    // True when a save had started on this stick before it was pulled.
    property bool saveWasUnderWay: false

    severity: SeabassDialog.Warning
    closePolicy: Popup.NoAutoClose
    title: "USB stick removed"
    headline: (dialog.stickLabel.length > 0 ? "USB stick " + dialog.stickLabel : "The USB stick")
        + " this page is reading has been removed."
    detailText: dialog.saveWasUnderWay
        ? "A save was under way when the stick was removed, so the library on it may be half written. "
            + "Plug the stick back in and open it again: Seabass will offer Undo Last Save to put the "
            + "library back as it was before that save."
        : "Nothing was being written, so nothing is damaged. Plug the stick back in to carry "
            + "on, or go back to the stick list."
    acceptText: "Back to the stick list"
    showReject: false
}
