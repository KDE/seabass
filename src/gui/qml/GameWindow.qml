// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Window
import SeabassGui
import "game"

// `seabass --justplay`: a window with only the game. No stick, no library.

Window {
    id: root

    width: 960
    height: 540
    minimumWidth: 320
    minimumHeight: 180
    visible: true
    title: "Seabass Game"
    color: "#04121e"

    property alias dataDirectory: view.dataDirectory
    // The long operation the player waits for, or null.
    property var job: null
    readonly property alias view: view

    GameView {
        id: view
        anchors.fill: parent
        job: root.job
        onExitRequested: root.close()
    }

    onClosing: view.saveNow()
}
