// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// Closing the window while Matching listens to a stick's tracks: asks
// whether to cancel listening (Cancel listening / Keep listening) instead
// of the silent refusal every other running write gets. Cancel listening
// stops the pass after the tracks in hand and asks the window to close
// once it has ended (closeRequested).
MessageDialog {
    id: guard
    objectName: "listenCloseDialog"
    // The passes running (ListenPasses); a test hands in its own.
    property var passes: ListenPasses
    property bool closeWhenEnded: false
    signal closeRequested()

    // Asked by the window's close handling while a write runs: true when
    // the write is a listen pass and the question is shown.
    function askIfListening() {
        if (guard.passes === null || !guard.passes.running) {
            return false;
        }
        if (!guard.opened) {
            guard.open();
        }
        return true;
    }

    severity: SeabassDialog.Question
    title: "Seabass is listening"
    headline: "Seabass is listening to this stick's tracks. Cancel listening to close the window?"
    detailText: "What was measured so far is kept. The window closes once the tracks in hand are done."
    acceptText: "Cancel listening"
    acceptObjectName: "cancelListeningButton"
    rejectText: "Keep listening"
    rejectObjectName: "keepListeningButton"
    onAccepted: {
        guard.closeWhenEnded = true;
        guard.passes.cancelAll();
        if (!guard.passes.running) {
            guard.closeWhenEnded = false;
            guard.closeRequested();
        }
    }

    Connections {
        target: guard.passes
        function onRunningChanged() {
            if (guard.closeWhenEnded && !guard.passes.running) {
                guard.closeWhenEnded = false;
                guard.closeRequested();
            }
        }
    }
}
