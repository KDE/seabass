// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// A track row's menu's "Restore original analysis": the one track given
// back what Analyse again kept of it, through the same prepare and the
// same change as the playlist menu's (OriginalAnalysisController::
// restoreOriginalAnalysisOfTrack), and the same dialog after it. Named by
// whose original it is: rekordbox's alone, or rekordbox's with the
// player's ("both"), as the kept record says. Decided once each time the
// menu opens, from the names Browse warmed when it loaded the stick
// (keptOriginalOf(), nothing read from the stick), so the menu neither
// waits nor changes under the pointer; absent while nothing is known or
// nothing is kept. Only with the Experimental switch on: the playlist
// menu's item stays the way back for everyone.
MenuItem {
    id: item
    objectName: "restoreTrackAnalysisItem"

    required property var controller
    required property string rekordboxPath
    required property string enginePath
    required property string filePath
    property bool experimental: false

    // What this opening of the menu goes by: "rekordbox", "both" or "".
    property string whose: ""

    function prepare() {
        item.whose = item.experimental && item.filePath.length > 0
            ? item.controller.keptOriginalOf(item.rekordboxPath, item.enginePath, item.filePath) : "";
    }
    Connections {
        target: item.menu
        function onAboutToShow() { item.prepare(); }
    }

    visible: whose.length > 0
    height: visible ? implicitHeight : 0
    // Never reached by the keyboard while hidden.
    enabled: visible && controller.busy !== true
    text: whose === "both" ? qsTr("Restore original analysis") : qsTr("Restore original rekordbox analysis")
    onTriggered: item.controller.restoreOriginalAnalysisOfTrack(item.rekordboxPath, item.enginePath, item.filePath)
}
