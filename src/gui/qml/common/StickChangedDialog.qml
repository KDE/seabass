// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// A stick's libraries were written by something else since its pages read
// them: a player it was in, or rekordbox (#627). What those pages show is
// old, so they close, and this says why. With changes staged it asks
// first: they are dropped by its button and by nothing else.
//
// Waits while anything is being written, while a page has the stick away
// on purpose (Check and Repair) and while another stick dialog is up.
// `registry` is untyped so tests can pass a fake.
MessageDialog {
    id: root
    objectName: "stickChangedDialog"

    property var registry: typeof EditSessionRegistry !== "undefined" ? EditSessionRegistry : null
    // The window's page stack; its first page is the stick list.
    required property var pages
    property bool stickAwayExpected: false

    // The changed stick this dialog is about, as it was when it opened.
    property var changed: ({})
    // It asks, and has no answer yet.
    property bool asking: false
    readonly property int pending: root.changed.pending ?? 0
    readonly property bool due: root.registry !== null && root.registry.changedStick.libraryId !== undefined
        && root.registry.anyWriting !== true && root.registry.quitAfterSave !== true
        && !root.registry.stickRemovedSession && !root.stickAwayExpected
    // Check and Repair ran on the page in front: a file it mended is no
    // reason to take its result away.
    property bool repairedHere: false

    // The lowest page in the stack that shows this library, or -1.
    function lowestPage(libraryId) {
        for (let i = 1; i < root.pages.depth; ++i) {
            const page = root.pages.get(i);
            if (!page) {
                continue;
            }
            for (const path of [page.rekordboxPath, page.enginePath, page.pioneerRoot, page.sourceRekordboxPath]) {
                if (typeof path === "string" && path.length > 0
                        && root.registry.libraryIdForPath(path) === libraryId) {
                    return i;
                }
            }
        }
        return -1;
    }

    function closePages(lowest) {
        if (lowest > 0) {
            root.pages.pop(root.pages.get(lowest - 1));
        }
    }

    function look() {
        if (!root.due || root.visible) {
            return;
        }
        const now = root.registry.changedStick;
        if (now.pending > 0) {
            root.changed = now;
            root.asking = true;
            root.open();
            return;
        }
        const lowest = root.lowestPage(now.libraryId);
        const stays = lowest < 0 || root.repairedHere;
        root.repairedHere = false;
        if (!stays) {
            root.closePages(lowest);
        }
        root.registry.dropChangedStick();
        if (!stays) {
            root.changed = now;
            root.open();
        }
    }

    onDueChanged: Qt.callLater(root.look)
    onStickAwayExpectedChanged: if (root.stickAwayExpected) root.repairedHere = true
    onClosed: Qt.callLater(root.look)
    Connections {
        target: root.registry
        function onChangedStickChanged() { Qt.callLater(root.look); }
    }
    Connections {
        target: root.pages
        function onCurrentItemChanged() { root.repairedHere = root.stickAwayExpected; }
    }

    severity: SeabassDialog.Warning
    title: "The stick has changed"
    headline: {
        const what = root.changed.what ?? "";
        const label = root.changed.label ?? "";
        return (label.length > 0 ? "USB stick " + label + ": " + what : what.charAt(0).toUpperCase() + what.slice(1)) + ".";
    }
    detailText: (root.pending > 0
            ? "Seabass has not written over it. " + (root.pending === 1 ? "The change that is not saved was"
                                                                    : "The " + root.pending + " changes that are not saved were")
                + " made for the library as it was before, and saving could replace something newer. Go back to the stick list to "
                + "drop " + (root.pending === 1 ? "it" : "them") + ". A page reads the stick again when you open it."
            : "Seabass has not written over it. The page showed the library as it was before, so it was closed. It reads the stick "
                + "again when you open it.")
        + " This is normal after a gig, as a player writes to the stick too, at least what was played, and after an "
        + "export from rekordbox."
    destructive: root.pending > 0
    showReject: root.pending > 0
    acceptText: root.pending === 0 ? "OK"
        : root.pending === 1 ? "Drop 1 Change and Go Back" : "Drop " + root.pending + " Changes and Go Back"
    rejectText: "Not Now"

    onAccepted: {
        if (!root.asking) {
            return;
        }
        root.asking = false;
        const libraryId = root.changed.libraryId;
        // Only what this dialog named.
        if (root.registry.changedStick.libraryId === libraryId) {
            const lowest = root.lowestPage(libraryId);
            root.registry.dropChangedStick();
            root.closePages(lowest);
        }
    }
    onRejected: {
        if (!root.asking) {
            return;
        }
        root.asking = false;
        if (root.registry.changedStick.libraryId === root.changed.libraryId) {
            root.registry.keepChangedStick();
        }
    }
}
