// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick

// Just a music player (#553): Seabass starts in the music folder that was
// open last. Once, at the start, and only when that folder answers right
// away: one that is gone, or on a drive that does not answer, leaves the
// start page as it is, and so does whoever has gone on from there.
Item {
    id: root
    required property var appSettingsController
    required property var mediaController
    // Nothing else is open, over the start page or in front of it.
    required property bool atHome
    signal openRequested(string folderPath)

    property int patience: 1000
    property bool waits: false

    readonly property string folder: root.mediaController.startMusicFolder ?? ""
    function settle() {
        if (!root.waits) {
            return;
        }
        if (!root.atHome) {
            root.waits = false;
        } else if (root.folder.length > 0) {
            root.waits = false;
            root.openRequested(root.folder);
        }
    }
    onFolderChanged: root.settle()
    onAtHomeChanged: root.settle()
    Timer {
        interval: root.patience
        running: root.waits
        onTriggered: root.waits = false
    }
    Component.onCompleted: {
        root.waits = root.appSettingsController.justPlayer === true;
        root.settle();
    }
}
