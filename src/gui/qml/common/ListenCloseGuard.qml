// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// Closing the window while Matching listens to a stick's tracks, and
// nothing else writes: asks whether to cancel listening (Cancel listening
// / Keep listening) instead of the silent refusal every other running
// write gets. Cancel listening stops the pass after the tracks in hand and
// asks the window to close once it has ended (closeRequested); Keep
// listening forgets that. A pass already stopping is not asked about
// again: the window closes when it has ended.
MessageDialog {
    id: guard
    objectName: "listenCloseDialog"
    // The passes running (ListenPasses); a test hands in its own.
    property var passes: ListenPasses
    // Another write runs beside the passes (the registry counts more than
    // the passes' own holds): the window cannot promise to close when they
    // end, and keeps quiet as for any write.
    property bool otherWritesRunning: EditSessionRegistry.writesRunning > (guard.passes ? guard.passes.count : 0)
    property bool closeWhenEnded: false
    signal closeRequested()

    // Asked by the window's close handling while a write runs: true when
    // the write is a listen pass and the question is shown.
    function askIfListening() {
        if (guard.passes === null || !guard.passes.running || guard.otherWritesRunning) {
            return false;
        }
        if (guard.passes.stopping) {
            guard.closeWhenEnded = true;
            return true;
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
    onRejected: guard.closeWhenEnded = false
    onAccepted: {
        guard.closeWhenEnded = true;
        guard.passes.cancelAll();
        if (!guard.passes.running) {
            guard.closeWhenEnded = false;
            guard.closeRequested();
        }
    }

    // Bound rather than connected: the passes' change signal has another
    // name in C++ than a test's stand-in has.
    readonly property bool passesRunning: guard.passes !== null && guard.passes.running
    // When the passes end the close asked is done, or, with another write
    // still running, dropped: it is not carried over to a later pass (the
    // window closed again gets that write's own answer).
    onPassesRunningChanged: {
        if (guard.passesRunning) {
            return;
        }
        const close = guard.closeWhenEnded && !guard.otherWritesRunning;
        guard.closeWhenEnded = false;
        if (close) {
            guard.closeRequested();
        }
    }
    onOtherWritesRunningChanged: {
        if (guard.closeWhenEnded && !guard.passesRunning && !guard.otherWritesRunning) {
            guard.closeWhenEnded = false;
            guard.closeRequested();
        }
    }
}
