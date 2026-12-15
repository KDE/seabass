// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import SeabassGui

// Closing the window while imports wait their turn (TrackImportController's
// queue): they would go without a word, so the window asks first. Close
// anyway asks the window to close again (closeRequested) with only this
// question left out: unsaved changes and running writes are still asked
// about, as an offer prepared meanwhile may have staged tracks. The count
// is the one the question was asked with, not the queue running on below.
MessageDialog {
    id: guard
    objectName: "queueCloseDialog"
    // Imports waiting; a test hands in its own.
    property int count: EditSessionRegistry.queuedImports
    // True only while Close anyway closes the window again.
    property bool closeAnyway: false
    signal closeRequested()

    function textFor(n) {
        return n === 1 ? "One import is waiting its turn. It is not imported if the window closes."
                       : "%1 imports are waiting their turn. They are not imported if the window closes.".arg(n);
    }

    // Asked by the window's close handling: true when imports wait and the
    // question is shown.
    function askIfQueued() {
        if (guard.closeAnyway || guard.count <= 0) {
            return false;
        }
        if (!guard.opened) {
            guard.headline = guard.textFor(guard.count);
            guard.open();
        }
        return true;
    }

    severity: SeabassDialog.Warning
    title: "Imports waiting"
    headline: ""
    acceptText: "Close anyway"
    acceptObjectName: "closeAnywayButton"
    rejectText: "Keep open"
    rejectObjectName: "keepOpenButton"
    onAccepted: {
        guard.closeAnyway = true;
        guard.closeRequested();
        guard.closeAnyway = false;
    }
}
