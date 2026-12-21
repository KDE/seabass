// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// A direct writer (backup, clone, restore, format, ...) was refused.
// Shown at the window's level, registry-wide, because the refusal can
// come from any page. The words differ per kind of refusal: a browsed
// backup is read-only, with "Nothing was changed." under the reason; a
// library another Seabass task of this window is using is busy, and the
// reason already ends with "Nothing was written.", so no second "nothing"
// line is added.
MessageDialog {
    id: dialog
    objectName: "directWriteRefusedDialog"
    property string reason: ""
    // "readOnly", "held", "oneAtATime" (a second backup or restore,
    // #342) or "waits" (nothing holds the stick, but a task on its backup
    // has to end first, #342), as directWriteRefused() says.
    property string kind: "readOnly"
    severity: SeabassDialog.Warning
    closePolicy: Popup.NoAutoClose
    title: dialog.kind === "oneAtATime" ? "One at a time"
        : dialog.kind === "waits" ? "Wait for it to finish"
        : (dialog.kind === "held" ? "This stick is busy" : "This library is read-only")
    headline: dialog.reason
    detailText: dialog.kind === "readOnly" ? "Nothing was changed." : ""
    showReject: false
    acceptText: "Understood"

    Connections {
        target: EditSessionRegistry
        function onDirectWriteRefused(libraryId, reason, kind) {
            dialog.reason = reason;
            dialog.kind = kind;
            dialog.open();
        }
    }
}
