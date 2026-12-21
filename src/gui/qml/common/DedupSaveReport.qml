// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// What the window says when a Clean Up Duplicates save that ran in the
// background has ended (#387), the page it started on gone or not. A save
// that landed whole asks whether to go on to Clean Up, where the files it
// made unneeded are deleted; anything else shows the usual summary.
Item {
    id: root
    // The edit registry: finds the stick again by its library id.
    required property var registry
    // Open the Clean Up page of this stick.
    signal openCleanUpRequested(string stickLabel, string rekordboxPath, string enginePath)

    // The whole saves waiting to be told, one per stick: the first is on
    // the dialog. {libraryId, strongId}; a second save that ends while the
    // first is on screen does not take its place.
    property var waiting: []
    readonly property var current: root.waiting.length > 0 ? root.waiting[0] : null

    function landedWhole(summary) {
        return summary !== undefined && summary !== null
            && !(summary.error && summary.error.length > 0)
            && !(summary.warning && summary.warning.length > 0)
            && summary.cancelled !== true && !(summary.skipped > 0)
            && summary.written > 0 && summary.written === summary.total;
    }
    function saveEnded(libraryId, summary) {
        if (!root.landedWhole(summary)) {
            // Part of it may have landed: what it cleaned is still there to be
            // deleted in Clean Up, which the summary alone does not say.
            const said = summary !== undefined && summary !== null && summary.written > 0
                ? Object.assign({}, summary, {notes: ((summary.notes && summary.notes.length > 0 ? summary.notes + "\n" : "")
                    + "What was cleaned up leaves files Clean Up can delete.")})
                : summary;
            summaryDialog.show(said);
            return;
        }
        root.waiting = root.waiting.concat([{libraryId: libraryId, strongId: summary.backgroundStrongId || ""}]);
        root.showNext();
    }
    function showNext() {
        if (root.current !== null && !doneDialog.opened) {
            doneDialog.open();
        }
    }
    function finishCurrent() {
        root.waiting = root.waiting.slice(1);
        Qt.callLater(root.showNext);
    }
    // To the Clean Up page of the stick that was cleaned: found by the strong
    // id taken when the save started, so a look-alike that took its place
    // (same label and size, a cloned UUID) is not opened; and a stick that
    // is gone says so instead of opening an empty page.
    function openCleanUp(entry) {
        const stick = root.registry.mountedStickFor(entry.libraryId, entry.strongId);
        if (stick.stickLabel === undefined) {
            goneDialog.open();
            return;
        }
        root.openCleanUpRequested(stick.stickLabel, stick.rekordboxPath, stick.enginePath);
    }

    MessageDialog {
        id: doneDialog
        objectName: "dedupDoneDialog"
        title: "Deduplication Done"
        headline: "Deduplication done. Head over to Clean Up to actually delete the now-unneeded files."
        acceptText: "Go to Clean Up"
        acceptObjectName: "dedupGoToCleanUpButton"
        rejectText: "Later"
        onAccepted: {
            const entry = root.current;
            root.finishCurrent();
            if (entry !== null) {
                root.openCleanUp(entry);
            }
        }
        onRejected: root.finishCurrent()
    }
    MessageDialog {
        id: goneDialog
        objectName: "dedupGoneDialog"
        severity: SeabassDialog.Warning
        title: "Stick Not Connected"
        headline: "The stick that was cleaned up is not connected any more. Plug it back in, then open Clean Up "
            + "from its page to delete the now-unneeded files."
        showReject: false
        acceptText: "Understood"
    }
    OperationSummaryDialog {
        id: summaryDialog
        objectName: "dedupSummaryDialog"
    }
}
