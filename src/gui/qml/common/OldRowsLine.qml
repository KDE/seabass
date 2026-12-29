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
// about unsaved changes as its own way home does.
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
    readonly property int staged: root.session?.pendingCount ?? 0

    function look() {
        root.unsure = root.page !== null && EditSessionRegistry.rowsMayBeOld(root.page);
        root.old = root.unsure || (root.page !== null && EditSessionRegistry.rowsAreOld(root.page));
        const path = root.old ? (root.page.rekordboxPath || root.page.enginePath || root.page.libraryPath || "") : "";
        root.session = path.length > 0 ? EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(path)) : null;
    }
    onPageChanged: root.look()
    Component.onCompleted: root.look()
    Connections {
        target: EditSessionRegistry
        function onOldRowsChanged() { root.look(); }
        function onSessionsChanged() { root.look(); }
    }

    function readAgain() {
        if (root.staged > 0) {
            root.session.discard();
            if (root.staged > 0) {
                return;
            }
        }
        const page = root.page;
        EditSessionRegistry.pageReadsAgain(page);
        page.readAgain();
    }

    visible: root.old && (root.readsAgain || root.leaves)
    text: (root.unsure ? "This stick was away and may have been changed since this page read it."
                       : "This stick was changed since this page read it.")
        + (root.readsAgain && root.staged > 0
           ? " Your " + (root.staged === 1 ? "unsaved change is" : root.staged + " unsaved changes are")
             + " discarded when you read again. If you save first, tracks that changed since are left alone."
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
