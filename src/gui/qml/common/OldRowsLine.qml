// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Said above a page whose stick was changed elsewhere since the page read it
// (#628): pulled, used on a player or in rekordbox, and back. The page keeps
// what it shows, ticks and place included, until this button is pressed.
//
// A page that can read its stick again has readAgain(). One that is about a
// single track or a list handed to it has leaveForStart() instead, which asks
// about unsaved changes as its own way home does. A page that edits names its
// EditSessionHost in ownEdits: reading again discards that page's part, as its
// own Discard does, and never what waits for Save on another page.
WarningBanner {
    id: root
    // The page in front.
    property Item page: null
    readonly property bool readsAgain: root.page !== null && typeof root.page.readAgain === "function"
    readonly property bool leaves: root.page !== null && typeof root.page.leaveForStart === "function"
    property bool old: false
    // Nobody could compare: the stick went, or was written to, too soon.
    property bool unsure: false
    property var session: null
    property var edits: null
    readonly property int part: root.edits?.ownsStagedChanges === true ? root.edits.ownPendingCount : 0
    // Of those, another page's that this one cannot tell from its own.
    readonly property int others: Math.min(root.part, root.page?.stagedByOthers ?? 0)
    readonly property int staged: root.part > root.others ? root.part : 0

    function look() {
        root.unsure = root.page !== null && EditSessionRegistry.rowsMayBeOld(root.page);
        root.old = root.unsure || (root.page !== null && EditSessionRegistry.rowsAreOld(root.page));
        const path = root.old ? (root.page.rekordboxPath || root.page.enginePath || root.page.libraryPath || "") : "";
        root.session = path.length > 0 ? EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(path)) : null;
        root.edits = root.page?.ownEdits ?? null;
    }
    onPageChanged: root.look()
    Component.onCompleted: root.look()
    Connections {
        target: EditSessionRegistry
        function onOldRowsChanged() { root.look(); }
        function onSessionsChanged() { root.look(); }
    }

    function readAgain() {
        const page = root.page;
        const read = () => {
            EditSessionRegistry.pageReadsAgain(page);
            page.readAgain();
        };
        if (root.staged === 0) {
            read();
        } else if (root.others > 0) {
            root.edits.discardThen(read);  // asks
        } else if (root.edits.discardOwn()) {
            read();
        }
    }

    visible: root.old && (root.readsAgain || root.leaves)
    text: (root.unsure ? "This stick was away and may have been changed since this page read it."
                       : "This stick was changed since this page read it.")
        + (root.readsAgain && root.staged > 0
           ? " Your " + (root.staged === 1 ? "unsaved change is" : root.staged + " unsaved changes are")
             + " discarded when you read again"
             + (root.others > 0 ? ", " + root.others + " of them from " + root.edits.pageNameFor(root.edits.feature) : "")
             + ". If you save first, tracks that changed since are left alone."
           : "")

    Button {
        objectName: "oldRowsButton"
        text: !root.readsAgain ? "Back to the stick list" : root.staged > 0 ? "Discard and Read Again" : "Read Again"
        enabled: root.session?.writing !== true
        onClicked: {
            if (root.readsAgain) {
                root.readAgain();
            } else {
                root.page.leaveForStart();
            }
        }
    }
}
