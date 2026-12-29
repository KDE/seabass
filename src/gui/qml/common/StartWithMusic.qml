// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick

// Just a music player (#553): Seabass starts in the music folder that was
// open last. Once, at the start, and only when that folder answers right
// away: one that is gone, or on a drive that does not answer, leaves the
// start page as it is, and so does whoever has gone on from there. A save or a
// restore that did not finish on a plugged-in stick is told on the start page,
// so that stays too; until the sticks have answered nobody knows.
Item {
    id: root
    required property var appSettingsController
    required property var mediaController
    // Nothing else is open, over the start page or in front of it.
    required property bool atHome
    // The plugged-in sticks are known, and what is to be said about them.
    required property bool sticksKnown
    required property bool stickComesFirst
    signal openRequested(string folderPath)

    property int patience: 1000
    property bool waits: false

    readonly property string folder: root.mediaController.startMusicFolder ?? ""
    // Later, once everything that follows from the same answer has changed.
    function settleSoon() { Qt.callLater(root.settle); }
    function settle() {
        if (!root.waits) {
            return;
        }
        if (!root.atHome || root.stickComesFirst) {
            root.waits = false;
        } else if (root.folder.length > 0 && root.sticksKnown) {
            root.waits = false;
            root.openRequested(root.folder);
        }
    }
    onFolderChanged: root.settleSoon()
    onSticksKnownChanged: root.settleSoon()
    onStickComesFirstChanged: root.settleSoon()
    // At once: who left the start page may be back before "later".
    onAtHomeChanged: {
        if (!root.atHome) {
            root.waits = false;
        }
    }
    Timer {
        interval: root.patience
        running: root.waits
        onTriggered: root.waits = false
    }
    Component.onCompleted: {
        root.waits = root.appSettingsController.justPlayer === true;
        root.settleSoon();
    }
}
